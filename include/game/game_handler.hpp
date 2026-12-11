#pragma once

#include "game/world_pvp_queue.hpp"
#include "game/item_book.hpp"
#include "game/stat_tables.hpp"
#include "game/reputation_tree.hpp"
#include "game/achievement_list.hpp"
#include "game/macro_list.hpp"
#include "game/pet_action.hpp"
#include "game/achievement_tracking.hpp"
#include "game/npc_interaction.hpp"
#include "game/soft_interact.hpp"
#include "game/unit_pointer.hpp"
#include "game/tutorials.hpp"
#include "game/item_text.hpp"   // ItemLinkInstance - the numbers an item link carries
#include "game/visible_item_fields.hpp"   // the visible-item pair as the client's record reads it
#include "game/mirror_image.hpp"
#include "game/wdb_cache.hpp"
#include "game/rune_state.hpp"
#include "game/spell_history.hpp"
#include "game/quest_giver_status.hpp"
#include "game/spell_mods.hpp"
#include "game/ground_target.hpp"
#include "game/unit_reaction.hpp"
#include "game/item_requirements.hpp"
#include "game/calendar_data.hpp"
#include "game/currency_categories.hpp"
#include "game/lfg_update.hpp"
#include "game/latest_criteria.hpp"
#include "game/game_interfaces.hpp"
#include "game/world_packets.hpp"
#include "game/character.hpp"
#include "game/opcode_table.hpp"
#include "game/corpse_look.hpp"
#include "game/vehicle.hpp"
#include "game/unit_cast_visual.hpp"
#include "game/shapeshift_forms.hpp"
#include "game/update_field_table.hpp"
#include "game/go_interaction_anim.hpp"
#include "game/game_object_use.hpp"
#include "game/click_to_move.hpp"
#include "game/inventory.hpp"
#include "game/spell_defines.hpp"
#include "game/group_defines.hpp"
#include "game/handler_types.hpp"
#include "game/combat_handler.hpp"
#include "game/combat_log_feed.hpp"
#include "game/arena_opponents.hpp"
#include "game/spell_handler.hpp"
#include "game/reactive_spell.hpp"
#include "game/trade_skill_list.hpp"
#include "game/quest_handler.hpp"
#include "game/movement_handler.hpp"
#include "game/entity_controller.hpp"
#include "game/skill_ups.hpp"
#include "game/dialog_emotes.hpp"
#include "game/game_services.hpp"
#include "network/packet_reads.hpp"
#include "network/packet.hpp"
#include "core/logger.hpp"
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <deque>
#include <array>
#include <functional>
#include <cstdint>
#include <utility>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "game/spell_description_eval.hpp"
#include "game/game_clock.hpp"
#include <map>
#include <optional>
#include "game/guild_emblem.hpp"
#include "game/world_state_ui.hpp"
#include "game/server_notices.hpp"
#include <algorithm>
#include <chrono>
#include <future>

namespace wowee::game {
    class TransportManager;
    class WardenCrypto;
    class WardenMemory;
    class WardenModule;
    class PacketParsers;
    class ChatHandler;
    class MovementHandler;
    class InventoryHandler;
    class SocialHandler;
    class WardenHandler;
    namespace tabard { struct Design; }
    namespace pet { struct DismissContext; }
}

namespace wowee {
namespace network { class WorldSocket; class Packet; }
namespace audio { enum class PlayerErrorSpeech : uint8_t; }
namespace pipeline { class DBCFile; }

namespace game {

struct PlayerSkill {
    uint32_t skillId = 0;
    uint16_t value = 0;        // base + permanent item bonuses
    uint16_t maxValue = 0;
    uint16_t bonusTemp = 0;    // temporary buff bonus (food, potions, etc.)
    uint16_t bonusPerm = 0;    // permanent spec/misc bonus (rarely non-zero)
    uint16_t step = 0;         // the skill's tier, the id word's high half (0x00594760)
    [[nodiscard]] uint16_t effectiveValue() const { return value + bonusTemp + bonusPerm; }
};

/**
 * Quest giver status values (WoW 3.3.5a)
 */
/**
 * A single contact list entry (friend, ignore, or mute).
 */
struct ContactEntry {
    uint64_t    guid     = 0;
    std::string name;
    std::string note;
    uint32_t    flags    = 0;   // 0x1=friend, 0x2=ignore, 0x4=mute
    /// AzerothCore's FriendStatus, and a bitmask rather than a number:
    /// 0x01 online, 0x02 away, 0x04 do-not-disturb, 0x08 recruit-a-friend.
    /// An away friend is 0x03 - online *and* away - which is why this cannot
    /// be compared for equality. It used to be documented as 0/1/2/3 and read
    /// that way, so an away friend was shown as busy.
    uint8_t     status   = 0;
    uint32_t    areaId   = 0;
    uint32_t    level    = 0;
    uint32_t    classId  = 0;
    /// The row's 'deleted' bit per list (0x1 friend, 0x2 ignore, 0x4 mute):
    /// set when a name asked for the row's guid came back as nobody, the
    /// client then asking the realm to drop the row (0x006b6760 / 0x006b68b0
    /// -> 0x006b38d0 / 0x006b3ea0). The realm's removal of such a row says
    /// ERR_FRIEND_DELETED / ERR_IGNORE_DELETED at once (0x006b73a0 5 / 0x10).
    uint8_t     deleted  = 0;

    [[nodiscard]] bool isFriend() const { return (flags & 0x1) != 0; }
    [[nodiscard]] bool isIgnored() const { return (flags & 0x2) != 0; }
    /// The third list that mask carries. The client keeps it as its own array
    /// (FriendList +0xd7c0, fifty rows) beside the friend and ignore arrays, and
    /// the mute tab of the friends panel, IsMuted and the raid UI's speaker icon
    /// all read it. It is the voice mute list - the wire asks for it by name and
    /// takes it back by GUID - which is why text chat keeps going through the
    /// ignore list and never looks at this bit.
    [[nodiscard]] bool isMuted() const { return (flags & 0x4) != 0; }
    [[nodiscard]] bool isOnline()  const { return (status & 0x01) != 0; }
};

/**
 * World connection state
 */
enum class WorldState {
    DISCONNECTED,           // Not connected
    CONNECTING,             // TCP connection in progress
    CONNECTED,              // Connected, waiting for challenge
    CHALLENGE_RECEIVED,     // Received SMSG_AUTH_CHALLENGE
    AUTH_SENT,              // Sent CMSG_AUTH_SESSION, encryption initialized
    AUTHENTICATED,          // Received SMSG_AUTH_RESPONSE success
    READY,                  // Ready for character/world operations
    CHAR_LIST_REQUESTED,    // CMSG_CHAR_ENUM sent
    CHAR_LIST_RECEIVED,     // SMSG_CHAR_ENUM received
    ENTERING_WORLD,         // CMSG_PLAYER_LOGIN sent
    IN_WORLD,               // In game world
    FAILED                  // Connection or authentication failed
};

/// The state's own name, for a log line.
///
/// Four files kept an identical copy of this in their own anonymous namespace -
/// the three GameHandler was split into and the entity controller - so adding a
/// state meant remembering four switches, and a switch that was not updated
/// answers "UNKNOWN" for the new one rather than failing to compile.
///
/// Beside the enum, so the two are read together. No default case, so adding a
/// state to the list above is a warning here rather than a silent "UNKNOWN".
inline const char* worldStateName(WorldState state) {
    switch (state) {
        case WorldState::DISCONNECTED:        return "DISCONNECTED";
        case WorldState::CONNECTING:          return "CONNECTING";
        case WorldState::CONNECTED:           return "CONNECTED";
        case WorldState::CHALLENGE_RECEIVED:  return "CHALLENGE_RECEIVED";
        case WorldState::AUTH_SENT:           return "AUTH_SENT";
        case WorldState::AUTHENTICATED:       return "AUTHENTICATED";
        case WorldState::READY:               return "READY";
        case WorldState::CHAR_LIST_REQUESTED: return "CHAR_LIST_REQUESTED";
        case WorldState::CHAR_LIST_RECEIVED:  return "CHAR_LIST_RECEIVED";
        case WorldState::ENTERING_WORLD:      return "ENTERING_WORLD";
        case WorldState::IN_WORLD:            return "IN_WORLD";
        case WorldState::FAILED:              return "FAILED";
    }
    return "UNKNOWN";
}

/**
 * World connection callbacks
 */
using WorldConnectSuccessCallback = std::function<void()>;
using WorldConnectFailureCallback = std::function<void(const std::string& reason)>;

class GameHandler;
/// The keys the calendar's invite list is ordered by that the event does not
/// hold (0x005f1720): names and classes from the name cache, the group.
CalendarInviteSortKeys calendarSortKeys(const GameHandler& gh);

/**
 * GameHandler - Manages world server connection and game protocol
 *
 * Handles:
 * - Connection to world server
 * - Authentication with session key from auth server
 * - RC4 header encryption
 * - Character enumeration
 * - World entry
 * - Game packets
 */
class GameHandler : public IConnectionState,
                     public ITargetingState,
                     public IEntityAccess,
                     public ISocialState,
                     public IPvpState {
    /// tests/game_replay.hpp: hands this handler server packets the way the
    /// socket would, and puts it in the world without a login.
    friend struct GameHandlerTestAccess;

public:
    // Talent data structures (aliased from handler_types.hpp)
    using TalentEntry = game::TalentEntry;
    using TalentTabEntry = game::TalentTabEntry;

    explicit GameHandler(GameServices& services);
    ~GameHandler() override;

    const GameServices& services() const { return services_; }

    /** Access the active opcode table (wire ↔ logical mapping). */
    const OpcodeTable& getOpcodeTable() const { return opcodeTable_; }
    OpcodeTable& getOpcodeTable() { return opcodeTable_; }
    const UpdateFieldTable& getUpdateFieldTable() const { return updateFieldTable_; }
    UpdateFieldTable& getUpdateFieldTable() { return updateFieldTable_; }
    PacketParsers* getPacketParsers() { return packetParsers_.get(); }
    void setPacketParsers(std::unique_ptr<PacketParsers> parsers);

    /**
     * Connect to world server
     *
     * @param host World server hostname/IP
     * @param port World server port (default 8085)
     * @param sessionKey 40-byte session key from auth server
     * @param accountName Account name (will be uppercased)
     * @param build Client build number (default 12340 for 3.3.5a)
     * @return true if connection initiated
     */
    bool connect(const std::string& host,
                 uint16_t port,
                 const std::vector<uint8_t>& sessionKey,
                 const std::string& accountName,
                 uint32_t build = 12340,
                 uint32_t realmId = 0);

    /**
     * Disconnect from world server
     */
    void disconnect();

    /// The realm list name of the realm being connected to - the client's
    /// realmName cvar, "Last realm connected to" (0x006b0dc0), which
    /// GetRealmName answers (0x00510e00).
    void setRealmName(const std::string& name) { realmName_ = name; }
    /// The chosen realm's type byte from the realm list (its "icon": 0 normal,
    /// 1 PvP, 6 RP, 8 RP-PvP), which 0x00405540 matches against Cfg_Configs.
    void setRealmType(uint8_t type) { realmType_ = type; }
    uint8_t getRealmType() const { return realmType_; }
    const std::string& getRealmName() const { return realmName_; }
    const std::string& getAccountName() const { return accountName; }

    /**
     * Check if connected to world server
     */
    bool isConnected() const override;
    bool isInWorld() const override { return state == WorldState::IN_WORLD && socket; }

    /**
     * Get current connection state
     */
    WorldState getState() const override { return state; }

    /**
     * Request character list from server
     * Must be called when state is READY or AUTHENTICATED
     */
    void requestCharacterList();

    /**
     * Get list of characters (available after CHAR_LIST_RECEIVED state)
     */
    const std::vector<Character>& getCharacters() const { return characters; }

    void createCharacter(const CharCreateData& data);
    void deleteCharacter(uint64_t characterGuid);

    using CharCreateCallback = std::function<void(bool success, const std::string& message)>;
    void setCharCreateCallback(CharCreateCallback cb) { charCreateCallback_ = std::move(cb); }

    using CharDeleteCallback = std::function<void(bool success, const std::string& message)>;
    void setCharDeleteCallback(CharDeleteCallback cb) { charDeleteCallback_ = std::move(cb); }
    uint8_t getLastCharDeleteResult() const { return lastCharDeleteResult_; }

    using CharLoginFailCallback = std::function<void(const std::string& reason)>;
    void setCharLoginFailCallback(CharLoginFailCallback cb) { charLoginFailCallback_ = std::move(cb); }

    /**
     * Select and log in with a character
     * @param characterGuid GUID of character to log in with
     */
    void selectCharacter(uint64_t characterGuid);
    void setActiveCharacterGuid(uint64_t guid) { activeCharacterGuid_ = guid; }
    uint64_t getActiveCharacterGuid() const { return activeCharacterGuid_; }
    const Character* getActiveCharacter() const;

    /**
     * Get current player movement info
     */
    const MovementInfo& getMovementInfo() const { return movementInfo; }
    uint32_t getCurrentMapId() const { return currentMapId_; }
    /// Map.dbc InstanceType of the current map, -1 without its row.
    int currentMapInstanceType() const;
    /// Map.dbc InstanceType for a map, -1 for one it does not have.
    int mapInstanceType(uint32_t mapId) const;
    /// What GetSavedInstanceInfo gives for a save's size and difficulty name
    /// (0x004ff2c0): MapDifficulty.dbc's MaxPlayers for the map and
    /// difficulty, else Map.dbc's; and that row's Difficultystring, empty
    /// where there is no row.
    uint32_t savedInstanceMaxPlayers(uint32_t mapId, uint32_t difficulty) const;
    std::string savedInstanceDifficultyName(uint32_t mapId, uint32_t difficulty) const;
    bool getHomeBind(uint32_t& mapId, glm::vec3& pos) const {
        if (!hasHomeBind_) return false;
        mapId = homeBindMapId_;
        pos = homeBindPos_;
        return true;
    }
    uint32_t getHomeBindZoneId() const { return homeBindZoneId_; }

    /**
     * Send a movement packet
     * @param opcode Movement opcode (MSG_MOVE_START_FORWARD, etc.)
     */
    void sendMovement(Opcode opcode);

    /// StopCinematic (0x00524980): the cinematic player's stop - the camera's
    /// sound, black, then the end - or, with none, the end at once.
    void stopCinematic();
    /// InCinematic (0x00516760, DAT_00bd07fc).
    [[nodiscard]] bool inCinematic() const { return inCinematic_; }
    void setInCinematic(bool in) { inCinematic_ = in; }
    /// A cinematic waits for the world to load (DAT_00c9eaac, 0x006cf290).
    [[nodiscard]] bool cinematicWaiting() const { return deferredCinematic_ != 0; }
    /// What plays a cinematic (game/cinematic.hpp): its start with the
    /// sequence SMSG_TRIGGER_CINEMATIC names (0x00528af0), and StopCinematic.
    using CinematicStartCallback = std::function<void(uint32_t sequenceId)>;
    using CinematicStopCallback = std::function<void()>;
    void setCinematicCallbacks(CinematicStartCallback start, CinematicStopCallback stop) {
        cinematicStartCallback_ = std::move(start);
        cinematicStopCallback_ = std::move(stop);
    }
    /// The world gone under a cinematic still playing (0x00528c30): its
    /// camera and sounds let go, nothing said to the server.
    void setCinematicAbandonCallback(std::function<void()> abandon) {
        cinematicAbandonCallback_ = std::move(abandon);
    }
    /// Whether the world is loading, when a cinematic waits for it (the
    /// client keeps it in DAT_00c9eaac while its connection's +0x2f54 says
    /// the world has not entered, 0x006e2e90).
    void setWorldLoadingProbe(std::function<bool()> probe) { worldLoadingProbe_ = std::move(probe); }
    /// The world entered: the cinematic that waited for it, now
    /// (0x006e8190 -> 0x00528af0).
    void startDeferredCinematic();
    /// CMSG_NEXT_CINEMATIC_CAMERA, as each camera starts (0x00526370).
    void sendNextCinematicCamera();
    /// CMSG_COMPLETE_CINEMATIC, as the cinematic ends (0x0051d7c0).
    void sendCompleteCinematic();

    /// ToggleRun (0x005faae0): flip the mover's walk mode, as the binding does.
    void toggleRun();
    /// The mover walks rather than runs (movement flag WALKING, 0x0098b0e0).
    [[nodiscard]] bool isWalkMode() const;

    /**
     * Update player position
     * @param x X coordinate
     * @param y Y coordinate
     * @param z Z coordinate
     */
    void setPosition(float x, float y, float z);

    /**
     * Update player orientation
     * @param orientation Facing direction in radians
     */
    void setOrientation(float orientation);

    /**
     * Get entity manager (for accessing entities in view)
     */
    /// The quest window's own unit, the interface's "questnpc" (0x006081b0):
    /// the player sharing the quest (0x00c0d650), else the giver (0x00c0d648).
    /// "npc" is getInteractionObject().
    uint64_t questNpcGuid() const;
    /// The innkeeper whose bind confirmation is open, and the trainer whose
    /// talent-wipe confirmation is. Both dialogs close themselves when the
    /// player walks out of range, which is the only thing these answer.
    uint64_t getBinderGuid() const { return binderGuid_; }
    uint64_t getTalentWipeNpcGuid() const;

    /// What another player is visibly wearing, by ItemDisplayInfo id and
    /// inventory type, indexed by equipment slot. False when nothing is known
    /// yet - which is not the same as wearing nothing.
    bool getOtherPlayerEquipment(uint64_t guid,
                                 std::array<uint32_t, 19>& displayIds,
                                 std::array<uint8_t, 19>& invTypes) const;
    /// Whether another player's visible-item fields name anything, and
    /// whether an item of them is still being asked about
    /// (CMSG_ITEM_QUERY_SINGLE sent, no answer yet): what its first dress
    /// waits for (core::player_dress_wait, T661).
    void otherPlayerDressState(uint64_t guid, bool& wearsAnything, bool& itemsAsked) const;

    /// How a player in the world looks: race, gender, the packed appearance
    /// bytes and the facial-feature byte. False for anything that is not a
    /// player, or a player whose fields have not arrived.
    bool getPlayerAppearance(uint64_t guid, uint8_t& race, uint8_t& gender,
                             uint32_t& appearanceBytes, uint8_t& facial) const {
        return entityController_->getPlayerAppearance(guid, race, gender,
                                                      appearanceBytes, facial);
    }
    /// The same as it is shown: the race and sex of a display it wears its own
    /// things in, which is what a portrait or a model view of it is made from
    /// (0x005975e0 duplicates the unit's model).
    bool getShownPlayerAppearance(uint64_t guid, uint8_t& race, uint8_t& gender,
                                  uint32_t& appearanceBytes, uint8_t& facial) const {
        if (!getPlayerAppearance(guid, race, gender, appearanceBytes, facial)) return false;
        if (const auto body = getShownBody(guid)) {
            race = body->race;
            gender = body->sex;
        }
        return true;
    }
    EntityManager& getEntityManager() override { return entityController_->getEntityManager(); }
    const EntityManager& getEntityManager() const override { return entityController_->getEntityManager(); }

    /**
     * Send a chat message
     * @param type Chat type (SAY, YELL, WHISPER, etc.)
     * @param message Message text
     * @param target Target name (for whispers, empty otherwise)
     */
    void sendChatMessage(ChatType type, const std::string& message, const std::string& target = "",
                         uint32_t language = 0, bool linePrepared = false);
    void sendAddonMessage(ChatType type, const std::string& message, const std::string& target = "");
    /// 0x006dd9e0: false when the client sends nothing.
    bool sendTextEmote(uint32_t textEmoteId, uint64_t targetGuid = 0);
    void joinChannel(const std::string& channelName, const std::string& password = "");
    void leaveChannel(const std::string& channelName);
    void requestChannelList(const std::string& channelName);
    /// One guild bank tab's log; tab six is the money log.
    void requestGuildBankLog(uint8_t tab);
    const std::vector<GuildBankLogEntry>& getGuildBankLog(uint8_t tab) const;
    /// Tell the server whether to pass on every loot roll for us.
    void sendOptOutOfLoot(bool optOut);
    /// HearthAndResurrectFromArea (0x0054c7a0): CMSG_HEARTH_AND_RESURRECT,
    /// empty, and nothing kept.
    void sendHearthAndResurrect();
    /// ChannelVoiceOn / ChannelVoiceOff and their display-row twins
    /// (0x004fe460, 0x004fe530): CMSG_CHANNEL_VOICE_ON or _OFF, the name.
    void sendChannelVoice(const std::string& channel, bool on);
    /// AcceptLevelGrant (0x00523360 -> 0x00521b00): with a proposal pending,
    /// CMSG_ACCEPT_LEVEL_GRANT naming its mentor (packed), and none pending.
    void acceptLevelGrant();
    /// DeclineLevelGrant (0x00517d20): none pending, and nothing sent.
    void declineLevelGrant() { levelGrantMentorGuid_ = 0; }
    /// IsVoiceChatAllowedByServer (0x004fccb0): the realm's last SMSG_VOICE_CHAT_STATUS.
    bool isVoiceChatAllowedByServer() const { return voiceChatAllowedByServer_; }
    /// Ask an area spirit healer when the next mass resurrection is.
    void queryAreaSpiritHealer(uint64_t guid);
    /// 0x00524010, every frame: a ghost's battleground spirit guide, taken within 20 yards and let
    /// go past 22 or with the ghost.
    void stepSpiritGuide();
    /// 0x00523eb0: another guide, or none: one that had answered is given up - Waiting to
    /// Resurrect (0x0051f710) -, and the new one is asked.
    void takeSpiritGuide(uint64_t guid);
    /// Join that resurrection. Nothing happens without it.
    void queueAreaSpiritHeal();
    bool resurrectHasSickness() const { return resurrectHasSickness_; }
    bool resurrectHasTimer() const { return resurrectHasTimer_; }
    /// Seconds until the next one, and the healer it belongs to.
    /// The whole seconds until then (0x00516b90): 0 when over, or none was answered.
    int getAreaSpiritHealerTime() const;
    uint64_t getAreaSpiritHealerGuid() const { return areaSpiritHealerGuid_; }
    /// RUNE_POWER_UPDATE for each rune the client says it of (0x0081b530
    /// 0x256): its slot from 1, and "1" when usable.
    void fireRunePowerUpdates(const std::array<runes::PowerUpdate, runes::kMax>& updates, int n);
    const std::vector<std::string>& getJoinedChannels() const;
    /// Whether the player owns this chat channel. See ChatHandler.
    bool ownsChatChannel(const std::string& name) const;
    /// Who sent the chat line with this id, or zero. See ChatHandler.
    uint64_t chatLineSender(uint32_t lineId) const;
    /// PLAYER_BYTES_2 byte 3: 1 rested, 2 normal, 6 Refer-a-Friend; -1 unseen.
    [[nodiscard]] int getPlayerRestState() const;

    /// The addons CMSG_AUTH_SESSION names (0x005f5440), set by whoever found
    /// them before the world connection is made.
    void setAuthAddons(std::vector<AuthSessionPacket::Addon> addons) { authAddons_ = std::move(addons); }
    /// What SMSG_ADDON_INFO said of one addon (0x005f79a0): banned - its
    /// state 0, or named in the ban list - and the url to keep beside it.
    struct AddonVerdict {
        bool banned = false;
        bool secureCapable = false;   ///< state 2 (+0x29)
        uint32_t revision = 0;
        std::string url;
    };
    [[nodiscard]] const AddonVerdict* addonVerdict(const std::string& name) const {
        auto it = addonVerdicts_.find(name);
        return it == addonVerdicts_.end() ? nullptr : &it->second;
    }
    [[nodiscard]] const std::unordered_map<std::string, AddonVerdict>& addonVerdicts() const {
        return addonVerdicts_;
    }
    /// Run once SMSG_ADDON_INFO has been read.
    void setAddonInfoCallback(std::function<void()> cb) { addonInfoCallback_ = std::move(cb); }
    /// The members of a chat channel, as of the last list requested for it.
    const std::vector<ChannelMember>& getChannelRoster(const std::string& channel) const;
    std::string getChannelByIndex(int index) const;
    int getChannelIndex(const std::string& channelName) const;

    // Chat auto-join settings (aliased from handler_types.hpp)
    using ChatAutoJoin = game::ChatAutoJoin;
    ChatAutoJoin chatAutoJoin;
    void autoJoinDefaultChannels();

    /// A chat bubble over a speaker (0x00720010): its line and the line's chat type.
    using ChatBubbleCallback = std::function<void(uint64_t, const std::string&, uint8_t chatType)>;
    void setChatBubbleCallback(ChatBubbleCallback cb) { chatBubbleCallback_ = std::move(cb); }

    // Addon chat event callback: fires when any chat message is received (for Lua event dispatch)

    // Generic addon event callback: fires named events with string args
    using AddonEventCallback = std::function<void(const std::string&, const std::vector<std::string>&)>;
    /// The events 12340 only ever queues (0x006143f0 / 0x00615020) are held
    /// here, each name and argument list once, until the frame raises them
    /// (raiseQueuedAddonEvents, 0x00614760); every other event goes through.
    void setAddonEventCallback(AddonEventCallback cb);
    /// 0x00614760, once a frame: the queued events in the order first asked.
    void raiseQueuedAddonEvents();
    /// Whether 12340 raises `event` only through its once-a-frame queue.
    [[nodiscard]] static bool isQueuedAddonEvent(const std::string& event);
    /// 0x006147b0: the queue emptied unraised, after PLAYER_LOGOUT on the way
    /// out of the world (0x00528f00).
    void clearQueuedAddonEvents() { queuedAddonEvents_.clear(); }
    /// An event raised at once past the queue, for a site 12340 raises
    /// directly although the same event is queued elsewhere (0x00616e80: a
    /// waiting portrait's UNIT_PORTRAIT_UPDATE / UNIT_MODEL_CHANGED).
    void fireAddonEventNow(const std::string& event, const std::vector<std::string>& args = {}) {
        if (addonEventSink_) addonEventSink_(event, args);
    }
    /// The other way round: an event, without arguments, put in the
    /// once-a-frame queue (0x00615020 -> 0x006143f0) for a site 12340 queues
    /// although the same event is raised at once elsewhere (0x0052d6e0's
    /// PLAYER_ROLES_ASSIGNED). Waiting once, however often asked.
    void queueAddonEvent(const std::string& event) {
        if (!addonEventSink_) return;
        std::pair<std::string, std::vector<std::string>> entry{event, {}};
        if (std::find(queuedAddonEvents_.begin(), queuedAddonEvents_.end(), entry) == queuedAddonEvents_.end())
            queuedAddonEvents_.push_back(std::move(entry));
    }

    /// Something of a unit a tooltip tells has changed (0x00512ab0).
    using UnitTooltipCallback = std::function<void(uint64_t guid)>;
    void setUnitTooltipCallback(UnitTooltipCallback cb) { unitTooltipCallback_ = std::move(cb); }
    void noteUnitTooltip(uint64_t guid) const {
        if (unitTooltipCallback_ && guid != 0) unitTooltipCallback_(guid);
    }

    /// One combat log entry announced (0x0074f910): its arguments, and
    /// whether a filter took it - COMBAT_LOG_EVENT then, and
    /// COMBAT_LOG_EVENT_UNFILTERED always.
    using CombatLogEventCallback = std::function<void(const std::vector<combat_log::Arg>&, bool filtered)>;
    void setCombatLogEventCallback(CombatLogEventCallback cb) { combatLogEventCallback_ = std::move(cb); }
    /// The combat log and what fills it.
    CombatLogFeed& combatLogFeed() { return *combatLogFeed_; }
    /// The arena's opponents, the units arena1..5 and arenapet1..5 name.
    [[nodiscard]] const arena::Roster& arenaRoster() const { return arenaRoster_; }
    /// A player or a pet come into sight (CGPlayer_C / CGUnit_C PostInit,
    /// 0x0054d100 and 0x0054d1c0): an opponent in an arena, of the other
    /// arena faction or a pet hostile to the player.
    void noteArenaUnitSeen(const Entity& entity);
    /// SMSG_ARENA_UNIT_DESTROYED (0x0054b5e0), and the roster emptied where the
    /// battlefield is (0x0054ca50).
    void noteArenaUnitDestroyed(uint64_t guid);
    void clearArenaRoster() { arenaRoster_.clear(); }

    /// Run a line of the interface's own Lua.
    ///
    /// The keys this client binds are its own, and the windows they open are
    /// its own too - so with an element handed over the key toggled a window
    /// that is no longer drawn and FrameXML never heard about it. Pressing C
    /// with the character sheet handed over did nothing at all for that
    /// reason. This is how a key reaches the frame that replaced it.
    using InterfaceCommand = std::function<void(const std::string&)>;
    void setInterfaceCommandCallback(InterfaceCommand cb) {
        interfaceCommand_ = std::move(cb);
    }
    void runInterfaceCommand(const std::string& lua) const;

    /// An interface command whose answer decides what happens next.
    ///
    /// Escape is the case: FrameXML knows whether it has a panel open and this
    /// client does not, so whether the key closed something is its answer to
    /// give. False when there is no interface, which is the right default -
    /// the client's own handling then runs as it always did.
    using InterfaceQuery = std::function<bool(const std::string&)>;
    void setInterfaceQueryCallback(InterfaceQuery cb) {
        interfaceQuery_ = std::move(cb);
    }
    bool askInterface(const std::string& expression) const {
        return interfaceQuery_ ? interfaceQuery_(expression) : false;
    }

    // Spell icon path resolver: spellId -> texture path string (e.g., "Interface\\Icons\\Spell_Fire_Fireball01")
    using SpellIconPathResolver = std::function<std::string(uint32_t)>;
    void setSpellIconPathResolver(SpellIconPathResolver r) { spellIconPathResolver_ = std::move(r); }
    std::string getSpellIconPath(uint32_t spellId) const {
        return spellIconPathResolver_ ? spellIconPathResolver_(spellId) : std::string{};
    }

    /// The picture a spell is shown with: weapon_icon.hpp.
    [[nodiscard]] std::string getShownSpellIcon(uint32_t spellId) const;

    // The same SpellIcon.dbc, reached by icon id rather than through a spell.
    // SkillLine.dbc names an icon directly, so a spellbook tab has one without
    // any spell standing between it and the picture.
    using IconPathResolver = std::function<std::string(uint32_t)>;
    void setIconPathResolver(IconPathResolver r) { iconPathResolver_ = std::move(r); }
    std::string getIconPath(uint32_t iconId) const {
        return iconPathResolver_ ? iconPathResolver_(iconId) : std::string{};
    }

    // Spell data resolver: spellId -> {castTimeMs, minRange, maxRange}
    struct SpellDataInfo {
        uint32_t castTimeMs = 0; float minRange = 0; float maxRange = 0; uint32_t manaCost = 0; uint8_t powerType = 0;
        /// Spell.dbc ManaPerSecond (44): a channel's cost each second.
        uint32_t manaPerSecond = 0;
    };
    using SpellDataResolver = std::function<SpellDataInfo(uint32_t)>;
    void setSpellDataResolver(SpellDataResolver r) { spellDataResolver_ = std::move(r); }
    SpellDataInfo getSpellData(uint32_t spellId) const {
        return spellDataResolver_ ? spellDataResolver_(spellId) : SpellDataInfo{};
    }

    // Item icon path resolver: displayInfoId -> texture path (e.g., "Interface\\Icons\\INV_Sword_04")
    using ItemIconPathResolver = std::function<std::string(uint32_t)>;
    void setItemIconPathResolver(ItemIconPathResolver r) { itemIconPathResolver_ = std::move(r); }
    std::string getItemIconPath(uint32_t displayInfoId) const {
        return itemIconPathResolver_ ? itemIconPathResolver_(displayInfoId) : std::string{};
    }

    // Random property/suffix name resolver: randomPropertyId -> suffix name (e.g., "of the Eagle")
    // Positive IDs → ItemRandomProperties.dbc; negative IDs → ItemRandomSuffix.dbc (abs value)
    using RandomPropertyNameResolver = std::function<std::string(int32_t)>;
    void setRandomPropertyNameResolver(RandomPropertyNameResolver r) { randomPropertyNameResolver_ = std::move(r); }
    std::string getRandomPropertyName(int32_t id) const {
        return randomPropertyNameResolver_ ? randomPropertyNameResolver_(id) : std::string{};
    }
    /// The spell a macro shows as 0x005a89f0 answers for 0x005a8c30: none
    /// (0) for a macro showing an item (+0x568) or a pet's spell (+0x56c).
    /// The interface keeps what macros show, so it answers.
    using MacroShownSpellResolver = std::function<uint32_t(uint32_t)>;
    void setMacroShownSpellResolver(MacroShownSpellResolver r) { macroShownSpellResolver_ = std::move(r); }
    uint32_t macroShownSpell(uint32_t macroId) const {
        return macroShownSpellResolver_ ? macroShownSpellResolver_(macroId) : 0;
    }

    /// What an item is *called* wherever a rolled property is known: the plain
    /// name with the property beside it through ITEM_SUFFIX_TEMPLATE.  The
    /// client has one routine for this - 0x00706d70, which is handed the same
    /// property id that 0x0061e290 puts at a link's seventh number, so the
    /// number in a link and the words around it are read from one place.  A
    /// property the tables cannot name leaves the name alone, as it does there.
    std::string itemNameWithProperty(const std::string& name, int32_t randomPropertyId) const;

    // Random-suffix/property stat bonuses. Given the item's signed randomPropertyId and its
    // suffixFactor (ITEM_FIELD_PROPERTY_SEED), returns the rolled {statType, value} pairs a
    // green/blue item gains from "of the Bear" etc. statType uses the ITEM_MOD codes shared
    // with ItemDef::ExtraStat (4=Str, 7=Sta, 45=SpellPower, ...). Suffix stats scale as
    // AllocationPct*suffixFactor/10000; positive properties use the enchant's fixed amount.
    struct RandomStatBonus { uint32_t statType = 0; int32_t value = 0; };
    /// The points a random suffix's stats are a share of (0x007075a0): the
    /// RandPropPoints row of the item's level, the column of its quality
    /// (good, superior, epic) and its slot's category (0x00707500's table
    /// over InventoryType). Nothing for an item or quality that has none.
    std::optional<uint32_t> randomSuffixPoints(uint32_t itemId) const;
    using RandomStatResolver = std::function<std::vector<RandomStatBonus>(int32_t, uint32_t)>;
    void setRandomStatResolver(RandomStatResolver r) { randomStatResolver_ = std::move(r); }
    std::vector<RandomStatBonus> getRandomStatBonuses(int32_t id, uint32_t suffixFactor) const {
        return randomStatResolver_ ? randomStatResolver_(id, suffixFactor)
                                   : std::vector<RandomStatBonus>{};
    }

    // Emote animation callback: (entityGuid, animationId)
    // guid, animId, isState. isState marks persistent STATE_ emotes (from
    // UNIT_NPC_EMOTESTATE or state-type SMSG_EMOTE) that loop until cleared;
    // one-shots play once and return to the prior state.
    using EmoteAnimCallback = std::function<void(uint64_t, uint32_t, bool)>;
    void setEmoteAnimCallback(EmoteAnimCallback cb) { emoteAnimCallback_ = std::move(cb); }

    /// A unit's mount rears: animation 94 of the unit (0x0073ad60), the
    /// player's own or another's (SMSG_MOUNTSPECIAL_ANIM).
    using MountSpecialCallback = std::function<void(uint64_t guid)>;
    void setMountSpecialCallback(MountSpecialCallback cb) { mountSpecialCallback_ = std::move(cb); }
    /// The player's, and the server told (CMSG_MOUNTSPECIAL_ANIM).
    void mountSpecial();

    // An emote's voice line (SMSG_TEXT_EMOTE): (senderGuid, EmotesText id).
    // Which clip, if any, the emote asks for is EmotesTextSound's answer, and
    // it is asked of the unit - which is why this only hands the ask along.
    using EmoteSoundCallback = std::function<void(uint64_t, uint32_t)>;
    void setEmoteSoundCallback(EmoteSoundCallback cb) { emoteSoundCallback_ = std::move(cb); }

    // A unit's reaction changing (SMSG_AI_REACTION): its guid and the reaction,
    // which is all the packet gives - 0x00716b10 asks the unit itself for the
    // HATE slot ask and for the UNFRIENDLY line, and gives it no position.
    using UnitReactionSoundCallback = std::function<void(uint64_t, uint32_t)>;
    void setUnitReactionSoundCallback(UnitReactionSoundCallback cb) { unitReactionSoundCallback_ = std::move(cb); }

    // The order a pet was just given (SMSG_PET_ACTION_SOUND): its guid and the
    // packet's value, 0 the order asked of it and 1 its target set on it. What
    // it says back is its own, which is why only the ask comes here.
    using PetActionSoundCallback = std::function<void(uint64_t, uint32_t)>;
    void setPetActionSoundCallback(PetActionSoundCallback cb) { petActionSoundCallback_ = std::move(cb); }

    // A pet being sent off (SMSG_PET_DISMISS_SOUND): a model and a position,
    // which is all 0x00716c00 reads - the line is that model's own, so no unit
    // of the pet's is asked for it.
    using PetDismissSoundCallback = std::function<void(uint32_t, glm::vec3)>;
    void setPetDismissSoundCallback(PetDismissSoundCallback cb) { petDismissSoundCallback_ = std::move(cb); }

    // Another unit's stand state changed (UNIT_FIELD_BYTES_1 byte 0):
    // guid, old state, new state. The local player uses StandStateCallback.
    using UnitStandStateCallback = std::function<void(uint64_t, uint8_t, uint8_t)>;
    void setUnitStandStateCallback(UnitStandStateCallback cb) { unitStandStateCallback_ = std::move(cb); }

    /**
     * Get chat history (recent messages)
     * @param maxMessages Maximum number of messages to return (0 = all)
     * @return Vector of chat messages
     */
    const std::deque<MessageChatData>& getChatHistory() const;
    void clearChatHistory();

    /**
     * Add a locally-generated chat message (e.g., emote feedback)
     */
    void addLocalChatMessage(const MessageChatData& msg);

    // Money (copper)
    uint64_t getMoneyCopper() const { return playerMoneyCopper_; }

    // PvP currency (TBC/WotLK only)
    uint32_t getHonorPoints() const { return playerHonorPoints_; }
    uint32_t getArenaPoints() const { return playerArenaPoints_; }

    // Server-authoritative armor (UNIT_FIELD_RESISTANCES[0])
    int32_t getArmorRating() const { return playerArmorRating_; }

    // Server-authoritative elemental resistances (UNIT_FIELD_RESISTANCES[1-6]).
    // school: 1=Holy, 2=Fire, 3=Nature, 4=Frost, 5=Shadow, 6=Arcane. Returns 0 if not received.
    int32_t getResistance(int school) const {
        if (school < 1 || school > 6) return 0;
        return playerResistances_[school - 1];
    }

    // Server-authoritative primary stats (UNIT_FIELD_STAT0-4: STR, AGI, STA, INT, SPI).
    // Returns -1 if the server hasn't sent the value yet.
    int32_t getPlayerStat(int idx) const {
        if (idx < 0 || idx > 4) return -1;
        return playerStats_[idx];
    }

    /// What a unit's stats give it by the game tables (stat_tables.hpp): the
    /// crit percent of its agility and of its intellect, and the health and the
    /// mana its spirit regenerates a second. Without a unit, the player's.
    float getMeleeCritFromAgility() const { return getMeleeCritFromAgility(playerStats()); }
    float getSpellCritFromIntellect() const { return getSpellCritFromIntellect(playerStats()); }
    float getHealthRegenFromSpirit() const { return getHealthRegenFromSpirit(playerStats()); }
    float getManaRegenFromSpirit() const { return getManaRegenFromSpirit(playerStats()); }
    float getMeleeCritFromAgility(const UnitStats& unit) const;
    float getSpellCritFromIntellect(const UnitStats& unit) const;
    float getHealthRegenFromSpirit(const UnitStats& unit) const;
    float getManaRegenFromSpirit(const UnitStats& unit) const;
    [[nodiscard]] UnitStats playerStats() const;
    /// A unit's own, off its fields.
    [[nodiscard]] static UnitStats statsOf(const Unit& unit);
    /// The percent a combat rating grants - dodge, parry, haste, defense and the
    /// rest of the rating-based stats the flyout shows. rating × (class scalar ÷
    /// the level's coefficient), from gtCombatRatings and the class scalar table,
    /// exactly as AzerothCore's GetRatingBonusValue reads it. Zero for an
    /// out-of-range index or a rating the player has none of.
    float getCombatRatingBonus(int cr) const;

    // Server-authoritative attack power (WotLK: UNIT_FIELD_ATTACK_POWER / RANGED).
    // Returns -1 if not yet received.
    int32_t getMeleeAttackPower()  const { return playerMeleeAP_; }
    int32_t getRangedAttackPower() const { return playerRangedAP_; }

    // Server-authoritative spell damage / healing bonus (WotLK: PLAYER_FIELD_MOD_*).
    // getSpellPower returns the max damage bonus across magic schools 1-6 (Holy/Fire/Nature/Frost/Shadow/Arcane).
    // Returns -1 if not yet received.
    int32_t getSpellPower() const {
        int32_t sp = -1;
        for (int i = 1; i <= 6; ++i) {
            if (playerSpellDmgBonus_[i] > sp) sp = playerSpellDmgBonus_[i];
        }
        return sp;
    }
    int32_t getHealingPower() const { return playerHealBonus_; }

    // Server-authoritative combat chance percentages (WotLK: PLAYER_* float fields).
    // Returns -1.0f if not yet received.
    float getDodgePct()  const { return playerDodgePct_; }
    float getParryPct()  const { return playerParryPct_; }
    float getBlockPct()  const { return playerBlockPct_; }
    /// Expertise in points, main hand and off hand. Zero until the server
    /// says otherwise, which is also the right answer for a class that has
    /// none - unlike the percentages above, where -1 has to mean "not told".
    int32_t getExpertise() const { return playerExpertise_; }
    int32_t getOffhandExpertise() const { return playerOffhandExpertise_; }
    /// Mana regen per second, not-casting and while-casting - the server sends
    /// both already computed. GetManaRegen returns them for the mana-regen stat.
    float getManaRegen() const { return playerManaRegen_; }
    float getManaRegenCasting() const { return playerManaRegenCasting_; }
    float getCritPct()   const { return playerCritPct_; }
    float getRangedCritPct() const { return playerRangedCritPct_; }
    // Spell crit by school (0=Physical,1=Holy,2=Fire,3=Nature,4=Frost,5=Shadow,6=Arcane)
    float getSpellCritPct(int school = 1) const {
        if (school < 0 || school > 6) return -1.0f;
        return playerSpellCritPct_[school];
    }

    // Server-authoritative combat ratings (WotLK: PLAYER_FIELD_COMBAT_RATING_1+idx).
    // Returns -1 if not yet received. Indices match AzerothCore CombatRating enum.
    int32_t getCombatRating(int cr) const {
        if (cr < 0 || cr > 24) return -1;
        return playerCombatRatings_[cr];
    }

    // Inventory
    Inventory& getInventory() { return inventory; }
    const Inventory& getInventory() const { return inventory; }
    bool consumeOnlineEquipmentDirty() { bool d = onlineEquipDirty_; onlineEquipDirty_ = false; return d; }
    /// Ask for the equipment visuals to be rebuilt - the helm toggle changes what
    /// is drawn without any item moving.
    void markOnlineEquipmentDirty() { onlineEquipDirty_ = true; }
    void resetEquipmentDirtyTracking() { lastEquipDisplayIds_ = {}; onlineEquipDirty_ = true; }
    /// Every known entity handed to the spawn callbacks again, with the other
    /// players' equipment and the player's own mount, for a world whose
    /// render instances were all discarded while the session went on (see
    /// EntityController::respawnKnownEntities).
    void respawnKnownEntities();
    void unequipToBackpack(EquipSlot equipSlot);

    // Targeting
    void setTarget(uint64_t guid) override;
    /// "Target this unit" as the interface asks it (0x00524bf0): offered to
    /// a spell waiting for a unit instead, while one is (false then).
    bool targetUnit(uint64_t guid);
    void clearTarget() override;
    uint64_t getTargetGuid() const override { return targetGuid; }
    std::shared_ptr<Entity> getTarget() const override;
    bool hasTarget() const override { return targetGuid != 0; }
    void tabTarget(float playerX, float playerY, float playerZ);

    // Focus targeting
    void setFocus(uint64_t guid) override;
    void clearFocus() override;
    uint64_t getFocusGuid() const override { return focusGuid; }
    std::shared_ptr<Entity> getFocus() const;
    bool hasFocus() const override { return focusGuid != 0; }

    // Mouseover targeting - set each frame by the nameplate renderer
    void setMouseoverGuid(uint64_t guid) override;
    uint64_t getMouseoverGuid() const override { return mouseoverGuid_; }
    /// Whether the interface is shown (0x00ac80a8, SetUIVisibility
    /// 0x00517c20): hidden, the world draws no nameplates, raid icons or
    /// selection circle, and no mouseover highlight unless unitHighlights.
    [[nodiscard]] bool isUiVisible() const { return uiVisible_; }
    void setUiVisible(bool visible) { uiVisible_ = visible; }

    // Advanced targeting
    void targetLastTarget();
    void targetEnemy(bool reverse = false);
    void targetFriend(bool reverse = false);
    void targetNearestEnemyPlayer(bool reverse = false);
    void targetNearestFriendPlayer(bool reverse = false);
    void targetNearestPartyMember(bool reverse = false);
    void targetNearestRaidMember(bool reverse = false);
    /// TargetNearest([reverse]) (0x00525a90): the nearest unit of any kind,
    /// 0x00524fc0 with no filter (0x00518e40 mode 0).
    void targetNearest(bool reverse = false);
    /// AttackTarget() (0x0051a650 -> 0x0072c2b0 with no unit): the swing
    /// stopped where one is running, else started at the target.
    void attackTarget();
    void targetLastEnemy();
    void targetLastFriend();

    // Inspection
    void inspectTarget();
    /// Inspect any player by guid, which is what FrameXML's unit menus name.
    void inspectUnit(uint64_t guid);
    /// See SocialHandler: the honour tab asks for these separately.
    void requestInspectHonorData(uint64_t guid);
    /// 0x00c24220, see SocialHandler::inspectTarget.
    [[nodiscard]] uint64_t inspectTargetGuid() const;
    /// ClearInspectPlayer (0x005e7890).
    void clearInspectPlayer();
    /// 0x005e7a00: the player or the inspect target - the only units whose
    /// worn items GetInventoryItem* and SetInventoryItem answer for.
    [[nodiscard]] bool inventoryReadableFor(uint64_t guid) const {
        return guid != 0 && (guid == playerGuid || guid == inspectTargetGuid());
    }

    using InspectArenaTeam = game::InspectArenaTeam;
    using InspectResult = game::InspectResult;
    const InspectResult* getInspectResult() const;
    /// SocialHandler::getInspectHonorResult: the inspect target's honour and
    /// arena figures, with or without its talent answer.
    const InspectResult* getInspectHonorResult() const;
    /// SocialHandler::arenaTeamQuery: a team's name, size and banner, asked
    /// for once when not known.
    const ArenaTeamQueryData* arenaTeamQuery(uint32_t teamId);
    /// The cached record for a team, without asking for it.
    const ArenaTeamQueryData* knownArenaTeam(uint32_t teamId) const;
    const std::array<uint32_t, 19>* getOtherPlayerVisibleEquipment(uint64_t guid) const {
        auto it = otherPlayerVisibleItemEntries_.find(guid);
        return (it != otherPlayerVisibleItemEntries_.end()) ? &it->second : nullptr;
    }
    /// The PLAYER_VISIBLE_ITEM_n_ENCHANTMENT dwords beside those entries.
    const std::array<uint32_t, 19>* getOtherPlayerVisibleEnchants(uint64_t guid) const {
        auto it = otherPlayerVisibleItemEnchants_.find(guid);
        return (it != otherPlayerVisibleItemEnchants_.end()) ? &it->second : nullptr;
    }

    // Server info commands
    void queryServerTime(bool announce = false);
    /// CMSG_ZONEUPDATE: the zone the player has come into, u32 (0x0078ee30).
    void sendZoneUpdate(uint32_t zoneId);
    /// GetQuestResetTime's answer: SocialHandler::questResetTimeLeft.
    double questResetTimeLeft() const;
    /// SocialHandler::reAskServerTimeIfDue (DAT_00c23af8).
    void reAskServerTimeIfDue();
    /// GetQuestResetTime (0x005e6de0): with the re-ask due, the whole quest
    /// log rebuild 0x005e6940(1) - so nothing while quest records are still
    /// awaited, and the POIs owed go out with the clock.
    void runQuestLogRebuildIfClockDue();
    void requestPlayedTime(bool forChat = true);
    void queryWho(const std::string& playerName = "");
    uint32_t getTotalTimePlayed() const;
    /// 0x006cf440: played time now, -1 before SMSG_PLAYED_TIME has come.
    int64_t playedTimeNow() const;
    uint32_t getLevelTimePlayed() const;

    using WhoEntry = game::WhoEntry;
    const std::vector<WhoEntry>& getWhoResults() const;
    uint32_t getWhoOnlineCount() const;
    /// Whether the interface is showing the who panel, and so whether a /who
    /// answer belongs there rather than in the chat.
    void setWhoToUI(bool toUI);
    std::string getWhoAreaName(uint32_t zoneId) const { return getAreaName(zoneId); }
    /// ChrRaces' and ChrClasses' localized names (SocialHandler).
    std::string getWhoRaceName(uint32_t raceId) const;
    std::string getWhoClassName(uint32_t classId) const;

    // Social commands
    void addFriend(const std::string& playerName, const std::string& note = "") override;
    void removeFriend(const std::string& playerName) override;
    void setFriendNote(const std::string& playerName, const std::string& note);
    void addIgnore(const std::string& playerName) override;
    void removeIgnore(const std::string& playerName) override;
    const std::unordered_map<std::string, uint64_t>& getIgnoreCache() const override { return ignoreCache; }
    // The voice mute list, which the wire names "voice ignore" (CMSG 0x3DB and
    // 0x3DC) while the interface calls every binding around it Mute.
    void addVoiceIgnore(const std::string& playerName);
    void removeVoiceIgnore(const std::string& playerName);

    // Random roll
    void randomRoll(uint32_t minRoll = 1, uint32_t maxRoll = 100);

    // Battleground queue slot (aliased from handler_types.hpp)
    using BgQueueSlot = game::BgQueueSlot;

    // Available BG list (aliased from handler_types.hpp)
    using AvailableBgInfo = game::AvailableBgInfo;

    // Battleground
    bool hasPendingBgInvite() const override;
    void acceptBattlefield(uint32_t queueSlot = 0xFFFFFFFF) override;
    void declineBattlefield(uint32_t queueSlot = 0xFFFFFFFF) override;
    void leaveBattlefield();
    void requestBattlefieldList(uint32_t bgTypeId);
    void reportPvpAfk(uint64_t playerGuid);
    void joinBattlefield(uint64_t battlemasterGuid, uint32_t bgTypeId,
                         uint32_t instanceId, bool asGroup);
    /// CMSG_BATTLEMASTER_JOIN_ARENA (0x0054cc70's arena branch).
    void joinArena(uint64_t battlemasterGuid, uint32_t bgTypeId, uint8_t bracket, bool asGroup, bool rated);
    const std::array<BgQueueSlot, 3>& getBgQueues() const override;
    /// Whole seconds a queue slot's invitation still has, 0 when none is running.
    int32_t battlefieldPortExpirationSec(size_t slot) const;
    /// A running battleground's own two timers in ms, 0 when there is no
    /// instance - see SocialHandler's declarations for why ms.
    int64_t battlefieldInstanceExpirationMs() const;
    int64_t battlefieldInstanceRunTimeMs() const;
    const std::vector<AvailableBgInfo>& getAvailableBgs() const override;
    /// The last battleground list the server sent (the battlemaster panel's).
    const BattlefieldListData* lastBattlefieldList() const;

    // BG scoreboard (aliased from handler_types.hpp)
    using BgPlayerScore = game::BgPlayerScore;
    using ArenaTeamScore = game::ArenaTeamScore;
    using BgScoreboardData = game::BgScoreboardData;
    void requestPvpLog();
    const BgScoreboardData* getBgScoreboard() const override;
    /// SetBattlefieldScoreFaction's filter (0x00acd170): -1 both, 0, 1.
    int& battlefieldScoreFactionRef();
    /// Set/GetSelectedBattlefield's instance id (0x00bea538), cleared with the
    /// score on a world load (0x0054ca50).
    uint32_t& selectedBattlefieldRef();
    /// 0x00528010 -> 0x0054ca50: the score state cleared on a world load.
    void clearBattlefieldScore();

    // BG flag carrier positions (aliased from handler_types.hpp)
    using BgPlayerPosition = game::BgPlayerPosition;
    const std::vector<BgPlayerPosition>& getBgPlayerPositions() const;

    // Network latency (milliseconds, updated each PONG response)
    uint32_t getLatencyMs() const { return lastLatency; }

    // Logout commands. exitAfterLogout: /quit and /exit leave the game; /logout and
    // /camp drop back to character select.
    void requestLogout(bool exitAfterLogout = false);

    /// Turn the character to face a canonical yaw, and tell the server.
    ///
    /// Setting movementInfo.orientation and sending MSG_MOVE_SET_FACING is not
    /// enough on its own: the frame loop resyncs orientation from the renderer's
    /// character facing every frame and re-sends it once it differs by more than
    /// three degrees, so a facing that exists only in the packet is undone
    /// before anything with a cast time completes. Turning the character makes
    /// the two agree, and keeps them agreeing.
    void faceCanonicalYaw(float canonicalYaw);
    void cancelLogout();
    /// A new world drops a logout asked (0x00403b70 -> 0x006b1840).
    void dropLogoutForNewWorld();

    // Instance difficulty
    void sendSetDifficulty(uint32_t difficulty, bool raid = false);
    bool  isLoggingOut() const;
    float getLogoutCountdown() const;

    // Stand state
    void setStandState(uint8_t state);  // 0=stand, 1=sit, 2=sit_chair, 3=sleep, 4=sit_low_chair, 5=sit_medium_chair, 6=sit_high_chair, 7=dead, 8=kneel, 9=submerged
    uint8_t getStandState() const { return standState_; }
    bool isSitting() const { return standState_ >= 1 && standState_ <= 6; }
    bool isDead() const { return standState_ == 7; }
    bool isKneeling() const { return standState_ == 8; }
    /// Tells the server the player's sheath state (CMSG_SET_SHEATHED, as
    /// 0x00736d30 sends it when the client changes its own).
    void requestSheathState(uint8_t state);

    // Display toggles
    void toggleHelm();
    void toggleCloak();
    bool isHelmVisible() const { return helmVisible_; }
    bool isCloakVisible() const { return cloakVisible_; }

    // Follow/Assist
    void followTarget();
    void followGuid(uint64_t guid);   // a named unit, not the current target
    void cancelFollow();   // Stop following current target
    void assistTarget();

    // PvP
    void togglePvp();
    /// SetPVP (0x005168b0): the PvP flag set to `state`, not toggled.
    void setPvpState(uint8_t state);

    // Minimap ping (Ctrl+click on minimap; wowX/wowY in canonical WoW coords)
    void sendMinimapPing(float wowX, float wowY);
    /// 0x0057eb80: a ping at a canonical place, by `sender` - kept as the last
    /// one (0xbeba8c) and announced as MINIMAP_PING with its offset.
    void announceMinimapPing(uint64_t sender, float wowX, float wowY);
    /// Minimap:GetPingPosition (0x0057efe0): the last ping's offset from the
    /// player, as MINIMAP_PING gives it; zero with no player.
    [[nodiscard]] glm::vec2 minimapPingPosition() const;

    // Guild commands
    void requestGuildInfo();
    void requestGuildRoster();
    void requestGuildRosterThrottled();
    void setGuildInfoText(const std::string& text);
    void takeInboxTextItem(uint32_t mailId);
    void setGuildMotd(const std::string& motd);
    void promoteGuildMember(const std::string& playerName);
    void demoteGuildMember(const std::string& playerName);
    void leaveGuild();
    void inviteToGuild(const std::string& playerName);
    void kickGuildMember(const std::string& playerName);
    void disbandGuild();
    void setGuildLeader(const std::string& name);
    void setGuildPublicNote(const std::string& name, const std::string& note);
    void setGuildOfficerNote(const std::string& name, const std::string& note);
    void acceptGuildInvite();
    void declineGuildInvite();

    // GM Ticket
    /// NewTicket text, whether the player asked for a reply, and whether this
    /// is the "I need more help" variant - the two callers of one sender
    /// (0x005ad080 forwards the argument it was given, 0x005ad150 presses both
    /// of them), both through 0x005ac8f0.
    void submitGmTicket(const std::string& text, bool needResponse, bool needMoreHelp);
    /// The GM survey's answers (0x005ac260, 0x005ac2d0) and their submit
    /// (0x005acd50).
    void setGmSurveyAnswer(uint32_t question, uint8_t rank, const std::string& comment);
    void setGmSurveyComment(const std::string& comment);
    void submitGmSurvey();
    /// The survey GMSurveyCurrentSurvey names for the client's locale, and
    /// its ten question ids (0 = none); id 0 when there is no such survey.
    struct GmSurvey { uint32_t id = 0; bool present = false; std::array<uint32_t, 10> questions{}; };
    GmSurvey currentGmSurvey() const;
    /// GMSurveyQuestion / GMSurveyAnswer / GMSurveyNumAnswers (0x005ac530,
    /// 0x005ac5b0, 0x005ac680); question is 1-10.
    std::optional<std::string> gmSurveyQuestion(int32_t question) const;
    std::optional<std::string> gmSurveyAnswer(int32_t question, int32_t answer) const;
    int32_t gmSurveyNumAnswers(int32_t question) const;
    void updateGmTicket(const std::string& text);
    void deleteGmTicket();
    void requestGmTicket();          ///< Send CMSG_GMTICKET_GETTICKET to query open ticket
    void requestGmSystemStatus();    ///< Send CMSG_GMTICKET_SYSTEMSTATUS to query the queue
    void requestGuildEventLog();
    const std::vector<GuildEventLogEntry>& getGuildEventLog() const;

    // GM ticket status accessors
    bool hasActiveGmTicket() const { return gmTicketActive_; }
    const std::string& getGmTicketText() const { return gmTicketText_; }
    /// The open ticket's id (0x00c1e8d0) and the GM response's (0x00c1e8d4),
    /// 0 for none: what the ticket calls are gated on.
    uint32_t gmTicketId() const { return gmTicketId_; }
    uint32_t gmResponseId() const { return gmResponseId_; }
    bool isGmSupportAvailable() const { return gmSupportAvailable_; }

    // Battlefield Manager (Wintergrasp)
    bool hasBfMgrInvite()  const { return bfMgrInvitePending_; }
    bool isInBfMgrZone()   const { return bfMgrActive_; }
    uint32_t getBfMgrZoneId() const { return bfMgrZoneId_; }
    uint32_t getBfMgrBattleId() const { return bfMgrBattleId_; }
    const world_pvp_queue::State& worldPvpQueue() const { return worldPvpQueue_; }
    void respondBfMgrEntryInvite(uint32_t battleId, bool accept);
    void respondBfMgrQueueInvite(uint32_t battleId, bool accept);
    void requestBfMgrExit(uint32_t battleId);
    void requestBfMgrQueue(uint32_t battleId);
    void silenceGroupMember(const std::string& name, uint64_t target, bool silence);

    // WotLK Calendar
    /// CalendarGetNumPendingInvites (0x005bec70): invitations from anyone
    /// on the ignore list are not counted.
    uint32_t getCalendarPendingInvites() const {
        return calendarData_.pendingInviteCount(
            [this](uint64_t guid) { return ignoreListGuids_.count(guid) != 0; });
    }
    /// CalendarIsActionPending: a calendar request is out and unanswered
    /// (0x00c207f3).
    bool isCalendarActionPending() const { return calendarActionPending_; }
    /// CalendarCanSendInvite (0x005b8b30): no calendar request pending, and
    /// the last invitation two seconds gone.
    bool calendarCanSendInvite() const;
    /// CalendarCanAddEvent (0x005b8ba0): no calendar request pending, and the
    /// last event added five seconds gone.
    bool calendarCanAddEvent() const;
    /// CalendarEventCanEdit (0x005b8a50): an event open, and for a guild
    /// announcement the rank's 0x100000 right (0x005cbca0), else whether
    /// the player may invite to it (0x005f1b30).
    bool calendarCanEditOpenEvent() const;
    /// CalendarEventSelectInvite (0x005b8ae0 -> 0x005f1a00): the open
    /// event's row `index` (from 0) becomes the selected one; an index past
    /// the list changes nothing.
    void calendarSelectInvite(size_t index);
    /// CalendarEventSortInvites (0x005b8570 -> 0x005f1980): the open event's
    /// invite list by `criterion` (0-5), its reversal turned over where
    /// `toggle`; then CALENDAR_UPDATE_INVITE_LIST. Nothing with none open.
    void calendarSortOpenInvites(uint8_t criterion, bool toggle);
    /// The player's answer to the open event: CalendarEventAvailable (1),
    /// CalendarEventDecline (2) and CalendarEventTentative (8) (0x005bd6e0,
    /// 0x005bd760, 0x005bd750 -> 0x005bc3e0). A guild event of the player's
    /// own guild takes a sign-up instead - tentative only, the other two
    /// nothing.
    void calendarRespondToOpenEvent(uint8_t status);
    /// CalendarEventSignUp (0x005bd7d0 -> 0x005bc460): a guild event the
    /// player is not yet listed on, signed up to (CMSG_CALENDAR_EVENT_SIGNUP).
    void calendarSignUpToOpenEvent();
    /// CalendarEventSetLocked / ClearLocked / SetAutoApprove /
    /// ClearAutoApprove (0x005bb870, 0x005bb8b0, 0x005bb8f0, 0x005bb930):
    /// the open event's flag 0x10 or 0x20 set or cleared, where the player
    /// may edit it - the guild right 0x100000 for an announcement
    /// (0x005cbca0), else 0x005f1b30. True when it may.
    bool calendarSetOpenEventFlag(uint32_t flag, bool on);
    /// CalendarEventRemoveInvite (0x005bb0c0 -> 0x005b9780 -> 0x005f2220):
    /// row `index` (from 0) off the open event's list - asked of the server
    /// for one already made, taken off at once for a new one.
    void calendarRemoveOpenInvite(size_t index);
    /// CalendarContextInviteRemove (0x005bd040 -> 0x005bc4d0): the player's
    /// own invitation to a calendar row's event taken back, for a player or
    /// guild event (flags 0x401) - CMSG_CALENDAR_EVENT_REMOVE_INVITE.
    void calendarContextRemoveInvite(uint64_t eventId);
    /// CalendarContextEventSignUp (0x005bd130 -> 0x005bc5e0(row, 0)): a
    /// guild event (0x400) signed up for, where the row says not signed up.
    /// `tentative`: the byte after the event (0x005bc5e0's second argument) -
    /// 0 to sign up, 1 for CalendarContextInviteTentative on a guild row.
    void calendarContextSignUp(uint64_t eventId, uint8_t tentative = 0);
    /// CalendarEventHasPendingInvite (0x005bdd90): the open event among the
    /// invitations still waiting on an answer (0x005bd850).
    bool calendarOpenEventHasPendingInvite() const;
    /// CalendarContextEventClipboard (0x005b8540): an event copied to paste.
    bool calendarHasCopiedEvent() const { return calendarClipboard_.eventId != 0; }
    /// One of the textures CalendarEventGetTextures lists (0x005bb970): an
    /// LFGDungeons row's name, texture and expansion, and for a raid its
    /// difficulty's name.
    struct CalendarEventTexture {
        uint32_t dungeonId = 0;  ///< the LFGDungeons row the list holds
        std::string name;
        std::string texture;
        uint32_t expansion = 0;
        std::string difficulty;
    };
    /// The raids (interface event type 1) or dungeons (2) the event editor
    /// offers a texture for (0x005be3e5 builds them, 0x005b8e50 orders them):
    /// LFGDungeons rows of that TypeID for both factions or the player's,
    /// the newest expansion first, then by name. Empty for any other type.
    std::vector<CalendarEventTexture> calendarEventTextures(int eventType) const;
    /// CalendarNewEvent / CalendarNewGuildAnnouncement / CalendarNewGuildEvent
    /// (0x005bbe50, 0x005bbf20, 0x005bc030): a new event, made by
    /// calendarNewEvent (0x005f2a20), takes the open one's place (0x00c207ec)
    /// - the player's, invited to before it exists, keeping invite id 1 -
    /// until SMSG_CALENDAR_SEND_EVENT opens another. The guild's two need a
    /// guild (PLAYER_GUILDID): without one the error dialog,
    /// ERR_GUILD_PLAYER_NOT_IN_GUILD, and nothing opened (false). The
    /// player's own says its invite list is new (CALENDAR_UPDATE_INVITE_LIST
    /// true).
    bool openCalendarNewEvent(CalendarNewKind kind);
    /// Whether an event is open (0x00c207ec): a new one, or the one last sent
    /// in full while its id stands.
    /// A new event is being made (CalendarNewEvent and siblings, 0x005bbe50)
    /// and not yet sent.
    bool isCalendarDraftOpen() const { return calendarDraftOpen_; }
    bool isCalendarEventOpen() const {
        return calendarDraftOpen_ || calendarEventDetail_.eventId != 0;
    }
    /// CalendarEventIsModerator (0x005b88b0 -> 0x005f1b30): an event open
    /// that the player may invite to - one kept with an invite id for them,
    /// or of their making.
    bool calendarIsModerator() const;
    /// CalendarEventCanModerate(index) (0x005b88e0 -> 0x005f16e0): a row of
    /// the open event's list that may be made a moderator - any, except on
    /// a guild event one not of the guild, which says
    /// CALENDAR_ERROR_NO_MODERATOR.
    bool calendarCanModerate(size_t index);
    /// The calendar's error dialog (0x005b9960), for a call of the
    /// interface's that refuses.
    void calendarSayError(const char* key, const char* enUS) { calendarErrorDialog(key, enUS); }
    /// Set it and say so, CALENDAR_ACTION_PENDING (0x005b7e20).
    void setCalendarActionPending(bool pending);
    /// A player's name has arrived: an open event may have been waiting on
    /// it (0x005f1b10).
    void onCalendarNameKnown(uint64_t guid);
    /// A name query answered, found or not: the contact lists' waits
    /// (SocialHandler::contactNameAnswered).
    void onContactNameAnswered(uint64_t guid, bool found = true);
    /// A name the calendar's lists show (CalendarGetDayEvent's invitedBy,
    /// CalendarGetEventInfo's creator): known, or "" and asked for, its
    /// arrival then queueing CALENDAR_UPDATE_EVENT_LIST (0x0067d770 with the
    /// callback 0x005b78d0 -> 0x00615020(0x23f)).
    const std::string& calendarListName(uint64_t guid);
    /// Who a calendar row says sent it (the record's +0xb8, 0x005c29c0):
    /// the invite's sender where the row has an invite, else the maker.
    uint64_t calendarRowSender(uint64_t eventId) const;
    /// CalendarOpenEvent (0x005b9310) of a row the server is not asked about:
    /// the open one from now on, and said so; nothing while a request is out.
    void openCalendarRow(const CalendarOpenRow& row, const char* type);
    /// CalendarCloseEvent (0x005b84a0): no row is the open one.
    void closeCalendarRow() { calendarOpenRow_ = {}; }
    const CalendarOpenRow& getCalendarOpenRow() const { return calendarOpenRow_; }
    void requestCalendar(); ///< Send CMSG_CALENDAR_GET_CALENDAR to the server
    /// The calendar the server last sent, empty until it has answered one.
    const CalendarData& getCalendarData() const { return calendarData_; }
    /// The open event: the one the server last sent in full, or a new one
    /// (id 0) with its invite list.
    const CalendarEventDetail& getCalendarEventDetail() const {
        return calendarEventDetail_;
    }
    /// CalendarEventInvite (0x005bc360 -> 0x005f2070): invite someone to the
    /// open event.
    void calendarEventInvite(const std::string& name);
    /// CalendarEventSetStatus (0x005b8730 -> 0x005b7d60 -> 0x005f2750): row
    /// `index` (from 0) of the open event given wire status `status`.
    void calendarSetOpenInviteStatus(int index, int status);
    /// CalendarEventSetModerator / ClearModerator (0x005b87d0 / 0x005b8840
    /// -> 0x005b7dc0 -> 0x005f2860): row `index` (from 0) given `rank`.
    void calendarSetOpenInviteModerator(int index, int rank);
    /// Edit an existing event, and delete one.
    void updateCalendarEvent(uint64_t eventId, uint64_t inviteId,
                             const CalendarEventDraft& draft);
    /// CalendarRemoveEvent (0x005b96a0): the open event deleted by one who
    /// may edit it (0x005f1e30), else the player's own invitation removed
    /// (0x005f23b0 -> 0x005f2220).
    void removeOpenCalendarEvent();
    /// 0x005bc6d0: a calendar row's event deleted - its id, the row's invite
    /// id and its flags - while nothing is pending.
    void removeCalendarEventRow(uint64_t eventId, uint64_t inviteId, uint32_t flags);
    /// Invite the guild by level and rank filter.
    void massInviteGuildToCalendarEvent(uint32_t minLevel, uint32_t maxLevel,
                                        uint32_t minRank);
    /// Invite one of the player's arena teams (0x005bc240), by 0-2.
    void massInviteArenaTeamToCalendarEvent(uint32_t teamIndex);
    /// The open event is new and neither a guild announcement nor a guild
    /// event - what both mass invitations need.
    [[nodiscard]] bool calendarTakesMassInvite() const;
    /// Ask the server for one event's detail: CMSG_CALENDAR_GET_EVENT.
    void requestCalendarEvent(uint64_t eventId);
    /// CalendarAddEvent (0x005bbd60): send the new event to the server.
    void createCalendarEvent(const CalendarEventDraft& draft);
    /// CalendarContextEventCopy (0x005bd340 -> 0x005bc7c0): keep an event on
    /// the calendar to paste, when the player may - a guild event or
    /// announcement with the rank's 0x100000 right (0x005cbca0), any other
    /// as its maker or a moderator - else CALENDAR_ERROR_PERMISSIONS.
    void calendarCopyEvent(uint64_t eventId);
    /// CalendarContextEventCanComplain (0x005bd4f0 -> 0x005bc9d0): nothing
    /// pending, complaints on (SMSG_FEATURE_SYSTEM_STATUS, 0xbceffc), an
    /// event that is not a guild event, announcement or the like (flags
    /// 0x6cc), made by another who is not ignored.
    bool calendarCanComplain(uint64_t eventId) const;
    /// CalendarContextEventComplain (0x005bd600 -> 0x005bca50): the maker
    /// reported once (CMSG_CALENDAR_COMPLAIN) - a second time, COMPLAINT_ADDED
    /// and the player's own invitation removed instead.
    void calendarComplain(uint64_t eventId);
    /// CalendarContextEventPaste (0x005bd460 -> 0x005bc870): the copied event
    /// onto day `day` (from 1) of `month`/`year`, which has `numDays` days,
    /// at its own hour - nothing pending, something copied, the add throttle
    /// (CALENDAR_ERROR_EVENT_THROTTLED), a day in the month and a date that
    /// may be added (0x005b7c00), then CMSG_CALENDAR_COPY_EVENT, restarting
    /// the add wait.
    void calendarPasteEvent(int month, int year, int day, int numDays);
    /// The game clock's date (0x00d37f98), run on from the server's time;
    /// none before the server has given one.
    std::optional<WowDate> getGameDate() const;
    /// The realm's time zone in hours, the last field of SMSG_LOGIN_SETTIMESPEED,
    /// SMSG_GAMETIME_SET and SMSG_GAMETIME_UPDATE (the game clock's +0x1c,
    /// DAT_00d37fb4); 0 when the realm names none.
    int32_t realmZoneHours() const { return realmZoneHours_; }
    /// What a holiday date with Holidays.dbc Flags bit 0 is moved by, in
    /// seconds (0x0076cba0): 0 while the zone is 0; else, worked out once for
    /// the run (DAT_00cac11c), the zone's hours plus the machine's offset
    /// from UTC.
    int64_t holidayZoneShift() const;
    /// Answer an invitation. Status is a CalendarInviteStatus.
    void respondToCalendarInvite(uint64_t eventId, uint64_t inviteId,
                                 uint32_t status);
    void queryGuildInfo(uint32_t guildId);
    void createGuild(const std::string& guildName);
    void addGuildRank(const std::string& rankName);
    void delGuildRank();
    void deleteGuildRank();
    void requestPetitionShowlist(uint64_t npcGuid);
    void buyPetition(uint64_t npcGuid, const std::string& guildName,
                     uint32_t clientIndex = 1);

    // Guild state accessors
    bool isInGuild() const override;
    const std::string& getGuildName() const override;
    const GuildRosterData& getGuildRoster() const override;
    /// The name completion's guild names (SocialHandler::guildCompletionNames):
    /// name, guid, online.
    void forEachGuildCompletionName(
        const std::function<void(const std::string&, uint64_t, bool)>& fn) const;

    /// Where the player sits in the guild: PLAYER_GUILDRANK, as the client
    /// reads it. Rank zero is the guild master, which is what IsGuildLeader
    /// asks. 0xFFFFFFFF with no player or no guild - distinct from rank zero,
    /// which is the opposite answer.
    uint32_t getPlayerGuildRankIndex() const;
    /// PLAYER_GUILDRANK whether or not in a guild, for the readers that do not
    /// ask (0x005a67f0, 0x005cc290); 0xFFFFFFFF with no player.
    uint32_t getPlayerGuildRankField() const;
    /// A row of the rank table (0x00c21e60), null past the tenth.
    const GuildRankInfo* getGuildRankRow(uint32_t rank) const;
    bool hasGuildRoster() const override;
    const std::vector<std::string>& getGuildRankNames() const;
    uint32_t getPlayerGuildRankRights() const;
    /// Which rank the guild control panel is editing. Client-side only - the
    /// panel picks it from a dropdown and asks for its rights with a call that
    /// takes no argument, so the choice has to be remembered here.
    int  getSelectedGuildRank() const { return selectedGuildRank_; }
    void setSelectedGuildRank(int index);

    /// What the guild rank editor has staged but not yet sent.
    ///
    /// The panel edits by parts - a checkbox stages one right, the gold box
    /// stages the allowance, each bank tab stages three more - and only then
    /// commits with one packet carrying all of it. Seeded from the rank's
    /// current values when a rank is selected, so anything the panel does not
    /// touch is sent back exactly as it arrived rather than as a zero.
    struct PendingGuildRank {
        uint32_t rights = 0;
        uint32_t goldLimit = 0;
        std::array<uint32_t, 6> tabRights{};
        std::array<uint32_t, 6> tabSlots{};
    };
    PendingGuildRank& pendingGuildRankRef() { return pendingGuildRank_; }
    const PendingGuildRank& getPendingGuildRank() const { return pendingGuildRank_; }
    void saveGuildRank(const std::string& rankName);
    bool hasPendingGuildInvite() const;
    const std::string& getPendingGuildInviterName() const;
    const std::string& getPendingGuildInviteGuildName() const;
    const GuildInfoData& getGuildInfoData() const;
    const GuildQueryResponseData& getGuildQueryData() const;
    bool hasGuildInfoData() const;
    bool hasPetitionShowlist() const;
    void closePetitionVendor();
    /// ClosePetitionVendor (0x005a24f0, the arena registrar's 0x00c0f7c8,
    /// PETITION_VENDOR_CLOSED) and CloseGuildRegistrar (0x00599f00, the guild
    /// registrar's 0x00c0e570, GUILD_REGISTRAR_CLOSED) each close only their
    /// own window.
    void closeRegistrarWindow(bool guildRegistrar);
    void acceptArenaTeamInvite();
    void declineArenaTeamInvite();
    void arenaTeamInvite(uint32_t teamId, const std::string& name);
    void arenaTeamLeave(uint32_t teamId);
    void arenaTeamRemove(uint32_t teamId, const std::string& name);
    void arenaTeamSetLeader(uint32_t teamId, const std::string& name);
    void disbandArenaTeam(uint32_t teamId);
    void reportMailSpam(uint64_t senderGuid, uint32_t mailId);
    /// Whether the realm runs the complaint system at all: the byte of
    /// SMSG_FEATURE_SYSTEM_STATUS (0xbceffc), which the client's report verbs
    /// refuse without.
    [[nodiscard]] bool complaintsEnabled() const { return complaintSystemStatus_ != 0; }
    /// The report list every report verb shares (read at 0x006b3700, written at
    /// 0x006b3750): has this player been reported already this session, and if
    /// not, that they now have been - newest first, thirty-two deep, the oldest
    /// dropped. True when they had been, which is the point where each verb
    /// prints COMPLAINT_ADDED and sends nothing instead. The list sits beside
    /// the ignore roster in the client (FriendList +0xdaf0 and +0xd490) but is
    /// not part of it: the two ignore walks consult it only under a report mode
    /// (0x006b52e0, 0x006b5350 with DAT_00bceffc == 2) this client has never had.
    bool reportedBeforeOrNote(uint64_t guid);
    /// Take the glyph out of a socket. Zero-based slot, as the server counts.
    void removeGlyphFromSocket(uint32_t slot);
    /// Rename a charter the player is carrying. The petition is an item, so it
    /// is named by its item guid.
    void renamePetition(uint64_t petitionGuid, const std::string& newName);
    /// Tell the server the GM's reply has been read and closed. Empty packet;
    /// the server answers by deciding whether to offer a survey.
    void resolveGMResponse();
    /// Clears the petition list the social handler is holding.
    ///
    /// This set a flag of its own, which nothing read: hasPetitionShowlist
    /// beside it forwards to SocialHandler. The social panel reads through
    /// that forward and cleared this one two lines later, so the petition
    /// dialog could not be dismissed.
    void clearPetitionDialog();
    uint32_t getPetitionCost() const;
    uint64_t getPetitionNpcGuid() const;
    /// SocialHandler::petitionVendorShows.
    uint32_t petitionVendorShows() const;
    /// name, icon and cost of the nth charter a petition vendor is offering.
    /// False when the vendor offered no such charter.
    bool getPetitionCharter(int index, uint32_t& itemId, uint32_t& displayId,
                            uint32_t& cost) const;

    // Petition signatures (guild charter signing flow)
    using PetitionSignature = game::PetitionSignature;
    using PetitionInfo = game::PetitionInfo;
    const PetitionInfo& getPetitionInfo() const;
    bool hasPetitionSignaturesUI() const;
    void closePetition();
    void signPetition(uint64_t petitionGuid, uint8_t slot = 1);
    /// CMSG_TURN_IN_PETITION. With blankDesign the five tabard words follow
    /// at -1, as TurnInPetition sends them (0x005a2600).
    void turnInPetition(uint64_t petitionGuid, bool blankDesign = false);
    void turnInArenaPetition(uint64_t petitionGuid, const std::array<uint32_t, 5>& design);
    void offerPetition(uint64_t petitionGuid, uint64_t targetGuid, uint32_t leadWord = 0);

    // Guild name lookup for other players' nameplates
    // Returns the guild name for a given guildId, or empty if unknown.
    // Automatically queries the server for unknown guild IDs.
    const std::string& lookupGuildName(uint32_t guildId);
    /// GetGuildInfo's ask for an unknown guild (SocialHandler::askGuildInfoFor).
    void askGuildInfoFor(uint32_t guildId, uint64_t playerGuid);
    std::string guildRankNameById(uint32_t guildId, uint32_t rank) const;
    // Returns the guildId for a player entity (from PLAYER_GUILDID update field).
    uint32_t getEntityGuildId(uint64_t guid) const;
    /// A guild's tabard design, asked of the server when not known yet.
    std::optional<GuildEmblem> lookupGuildEmblem(uint32_t guildId);

    // --- The tabard vendor (TabardModelFrame.cpp, Player_C) ---
    /// The vendor the designer is open with (0xc0e518), 0 when it is not.
    [[nodiscard]] uint64_t getTabardVendorGuid() const { return tabardVendorGuid_; }
    /// CloseTabardCreation, the vendor let go (0x00598ec0).
    void closeTabardVendor();
    /// GetTabardInfo (0x0059a1f0), the guild registrar's way to the designer:
    /// MSG_TABARDVENDOR_ACTIVATE to the registrar (0x006d2500) and then
    /// CloseGuildRegistrar's own steps.
    void tabardFromGuildRegistrar();
    /// The design painted on the player's own tabard while it is designed
    /// (0x004ec1c0 on the player's component).
    void previewTabard(const GuildEmblem& emblem);
    /// The player's guild (PLAYER_GUILDID, else the character list's).
    [[nodiscard]] uint32_t getPlayerGuildId() const;
    /// The player's guild's design in the cache, nullopt while not known.
    std::optional<GuildEmblem> getPlayerGuildEmblem();
    /// What the player's tabard is painted with: the designer's design while
    /// one is shown, else the guild's.
    std::optional<GuildEmblem> getPlayerTabardEmblem();
    /// CanSaveTabardNow (0x006de1c0).
    bool canSaveTabardNow();
    /// TabardModel:Save (0x006db320): refused with a game error, or
    /// MSG_SAVE_GUILD_EMBLEM sent and TABARD_SAVE_PENDING.
    void saveGuildEmblem(const tabard::Design& design);
    /// Changes each time a guild's design arrives.
    uint32_t guildEmblemGeneration() const;
    /// A player's PLAYER_GUILD_TIMESTAMP as seen (0x006e1c60).
    void noteGuildTimestamp(uint32_t guildId, uint32_t timestamp);

    using ReadyCheckResult = game::ReadyCheckResult;
    void initiateReadyCheck();
    void respondToReadyCheck(bool ready);
    bool hasPendingReadyCheck() const;
    /// Clears the ready check the social handler is holding.
    ///
    /// This wrote a flag of its own, which nothing read: the reader
    /// beside it forwards to SocialHandler and always did. Dismissing a
    /// ready check therefore cleared nothing the client asks about, and
    /// hasPendingReadyCheck went on answering true.
    void dismissReadyCheck();
    const std::string& getReadyCheckInitiator() const;
    const std::vector<ReadyCheckResult>& getReadyCheckResults() const;
    /// GetReadyCheckTimeLeft (0x00572c80) and GetReadyCheckStatus
    /// (0x00574180); see SocialHandler.
    uint32_t getReadyCheckSecondsLeft() const;
    const char* getReadyCheckStatus(uint64_t guid) const;

    // Duel
    void forfeitDuel();

    // AFK/DND status
    void toggleAfk(const std::string& message = "");
    void toggleDnd(const std::string& message = "");
    bool isAfk() const { return afkStatus_; }
    /// The player moves: no longer away, where autoClearAFK says so (0x006d52d0).
    void clearAfkMoving();
    /// Thirty minutes without a key or the mouse: IDLE_MESSAGE, and out (0x0052af40).
    void logoutIdle();
    bool isDnd() const { return dndStatus_; }
    void replyToLastWhisper(const std::string& message);
    std::string getLastWhisperSender() const {
        if (!lastWhisperSender_.empty()) return lastWhisperSender_;
        // Name may not have been cached when whisper arrived - resolve from GUID
        if (lastWhisperSenderGuid_ != 0) {
            const auto& cache = getPlayerNameCache();
            auto it = cache.find(lastWhisperSenderGuid_);
            if (it != cache.end()) return it->second;
        }
        return "";
    }
    void setLastWhisperSender(const std::string& name) { lastWhisperSender_ = name; }

    // Party/Raid management
    /// The info text on a guild bank tab. Tab is zero-based, as stored.
    void setGuildBankTabText(uint8_t tab, const std::string& text);

    /// Channel moderation: invite, kick, ban, unban, mute, unmute and the
    /// moderator pair, which are one packet shape with eight opcodes.
    void channelModeration(Opcode op, const std::string& channelName,
                           const std::string& targetName,
                           bool allowEmptyTarget = false);

    /// Hand party leadership to another member.
    void promoteToLeader(uint64_t guid);
    /// Kick a member out; `reason` goes to the realm with the kick (UninviteUnit's
    /// second argument). Optional because a typed /kick has no reason to give.
    void uninvitePlayer(const std::string& playerName, const std::string& reason = {});
    void uninviteGuid(uint64_t guid, const std::string& reason);
    void setLootMethod(uint8_t method, uint64_t masterGuid, uint8_t threshold);
    void setPartyAssignment(uint8_t assignment, uint64_t guid, bool apply);
    void setRaidSubgroup(const std::string& playerName, uint8_t group);
    void swapRaidSubgroup(const std::string& firstName, const std::string& secondName);
    void leaveParty();
    void setMainTank(uint64_t targetGuid);
    void setMainAssist(uint64_t targetGuid);
    void clearMainTank();
    void clearMainAssist();
    void requestRaidInfo();
    /// Hold a raid lockout past its reset, or let it go. Raid binds only.
    void setSavedInstanceExtend(uint32_t mapId, uint32_t difficulty, bool extend);

    // Combat and Trade
    void proposeDuel(uint64_t targetGuid);
    void initiateTrade(uint64_t targetGuid);
    /// ComplainChat (0x0050ed00 -> 0x0050dfd0): the remembered line that
    /// matches (0x004fb300) reported as spam - see the definition for the
    /// refusals.
    void complainChat(const std::string& name, const std::string& text, uint32_t lineId);
    void stopCasting();
    void resetCastState();       // force-clear all cast/craft/queue state without sending packets
    void clearUnitCaches();      // clear per-unit cast states and aura caches

    void queryPlayerName(uint64_t guid) override;
    /// A name query for this guid is out without its answer yet.
    [[nodiscard]] bool playerNameQueryPending(uint64_t guid) const;

    /// Who a piece of mail is from, resolved from its GUID or entry depending on
    /// the mail type. Resolved on demand so a late name query still shows.
    std::string getMailSenderName(const MailMessage& mail) const;
    void queryCreatureInfo(uint32_t entry, uint64_t guid) override;
    /// A creature template entry turned into something that can be drawn, by
    /// asking the server if it has not already.
    ///
    /// Model:SetCreature is handed an *entry* - a summon spell's EffectMiscValue
    /// for a companion, which is what GetCompanionInfo answers with - and every
    /// model path in this client is found by CreatureDisplayInfo id. The two are
    /// separate number spaces, and treating one as the other looks up a real row
    /// belonging to something else: a wrong model, wearing the skins of a third
    /// creature or none at all. Only the server knows the mapping, so this
    /// answers zero the first time and the query fills the cache for the next
    /// frame to find.
    uint32_t getCreatureDisplayIdForEntry(uint32_t entry);
    void queryGameObjectInfo(uint32_t entry, uint64_t guid);
    /// Names, creatures, game objects, pets and items asked for and not yet answered,
    /// asked for again: the server drops what comes while it moves the player from map to
    /// map. 12340 asks for none of them in that time - its load takes the thread its
    /// packets are handled on (0x00403b70) - and knows most from its WDB files
    /// (0x0067ba40); a query lost left an entry of the combat log waiting for it, and all
    /// after it behind that (0x0074f910).
    void askUnansweredAgain();
    const GameObjectQueryResponseData* getCachedGameObjectInfo(uint32_t entry) const override {
        return entityController_->getCachedGameObjectInfo(entry);
    }
    std::string getCachedPlayerName(uint64_t guid) const override;
    std::string getCachedCreatureName(uint32_t entry) const override;
    // Read-only cache access forwarded from EntityController
    const std::unordered_map<uint64_t, std::string>& getPlayerNameCache() const override {
        return entityController_->getPlayerNameCache();
    }
    const std::unordered_map<uint32_t, CreatureQueryResponseData>& getCreatureInfoCache() const override {
        return entityController_->getCreatureInfoCache();
    }
    // Returns the creature subname/title (e.g. "<Warchief of the Horde>"), empty if not cached
    std::string getCachedCreatureSubName(uint32_t entry) const {
        return entityController_->getCachedCreatureSubName(entry);
    }
    // Returns the creature rank (0=Normal,1=Elite,2=RareElite,3=Boss,4=Rare)
    // or -1 if not cached yet
    int getCreatureRank(uint32_t entry) const {
        return entityController_->getCreatureRank(entry);
    }
    // Returns creature type (1=Beast,2=Dragonkin,...,7=Humanoid,...) or 0 if not cached
    uint32_t getCreatureType(uint32_t entry) const {
        return entityController_->getCreatureType(entry);
    }
    // Returns creature family (e.g. pet family for beasts) or 0
    uint32_t getCreatureFamily(uint32_t entry) const {
        return entityController_->getCreatureFamily(entry);
    }

    /// False where the player may not start one now (0x0072bdb0).
    bool startAutoAttack(uint64_t targetGuid);
    void stopAutoAttack();
    bool isAutoAttacking() const;
    /// The player's UNIT_FLAG_IN_COMBAT, as UnitAffectingCombat (0x0060f860) and
    /// the macros' [combat] ask it; the fight of its own swings and those seen
    /// against it is CombatHandler's (isInCombatWith).
    bool isInCombat() const;
    bool isInCombatWith(uint64_t guid) const;
    uint64_t getAutoAttackTargetGuid() const;
    /// Another unit's melee target from its SMSG_ATTACKSTART (CGUnit_C
    /// +0xa20); 0 for none.
    uint64_t getUnitMeleeTarget(uint64_t guid) const;
    // Timestamp (ms since epoch) of the most recent player melee auto-attack.
    // Zero if no swing has occurred this session.
    uint64_t getLastMeleeSwingMs() const;
    const std::vector<CombatTextEntry>& getCombatText() const;
    /// CombatHandler::combatTextOurs.
    [[nodiscard]] bool combatTextOurs(uint64_t src, uint64_t dst) const;
    /// Hits that did the player damage so far (CombatHandler::playerDamageHits).
    uint32_t numPlayerDamageHits() const;
    void clearCombatText();
    void updateCombatText(float deltaTime);
    void clearHostileAttackers();

    // Combat log (persistent rolling history, max MAX_COMBAT_LOG entries)
    const std::deque<CombatLogEntry>& getCombatLog() const;
    void clearCombatLog();

    // Area trigger messages (SMSG_AREA_TRIGGER_MESSAGE) - drained by UI each frame
    bool hasAreaTriggerMsg() const { return !areaTriggerMsgs_.empty(); }
    std::string popAreaTriggerMsg() {
        if (areaTriggerMsgs_.empty()) return {};
        std::string msg = areaTriggerMsgs_.front();
        areaTriggerMsgs_.pop_front();
        return msg;
    }

    // Threat
    [[nodiscard]] const ThreatTable* getThreatTable(uint64_t unit) const;
    [[nodiscard]] CombatHandler::ThreatSituation threatSituation(uint64_t victim, uint64_t unit) const;
    [[nodiscard]] uint8_t threatStatus(uint64_t victim) const;

    void castSpell(uint32_t spellId, uint64_t targetGuid = 0);
    void cancelCast();

    // A spell held on the cursor until a place on the ground is clicked
    // (SpellHandler; Spell_C.cpp 0x0080c790, 0x0080c340).
    [[nodiscard]] bool isGroundTargeting() const;
    [[nodiscard]] uint32_t groundTargetSpellId() const;
    bool cancelGroundTargeting();
    /// A right click on the world while a spell waits for a place, or for a
    /// unit (0x0051fb00).
    bool turnOrCancelGroundTargeting();
    // A spell held on the cursor until a unit is clicked (SpellHandler;
    // 0x0080cce0, 0x0080bc80): the click or SpellTargetUnit, and whether
    // the unit under the pointer would do (0x00803a50).
    [[nodiscard]] bool isUnitTargeting() const;
    void spellTargetUnit(uint64_t unitGuid);
    [[nodiscard]] bool spellCanTargetUnit(uint64_t unitGuid) const;
    /// The world frame's pick flags (0x004f7650) and its filter of what its
    /// ray pick may take (0x004f7530) - SpellHandler::worldPickFlags.
    [[nodiscard]] uint32_t worldPickFlags() const;
    [[nodiscard]] bool worldPickTakes(uint64_t guid, uint32_t flags) const;
    void placeGroundTarget(const ground_target::Place& place);
    [[nodiscard]] std::optional<ground_target::Place> groundTargetCursor() const;
    /// The game object whose model the cursor's place shows, 0 for none, and
    /// the facing it takes (canonical yaw): the player's, or for effect 81
    /// its own (0x007fff60).
    [[nodiscard]] uint32_t groundTargetObjectEntry() const;
    [[nodiscard]] float groundTargetObjectFacing() const;
    /// The pointer's place on the ground this frame (canonical; none when it
    /// is over no ground), remembered for CameraOrSelectOrMoveStop. Answers
    /// what the place is to the spell (0x00803ee0: 0 acceptable, 1 not, 2 too
    /// far for any circle) and the circle's radius there (0x004f66c0).
    struct GroundTargetAim {
        int placement = 1;
        float circleRadius = 0.0f;
    };
    std::optional<GroundTargetAim> aimGroundTarget(std::optional<ground_target::Place> place);
    void cancelAura(uint32_t spellId);
    void cancelOpenStableAuras();
    /// A game object's lock's LockType CursorName and id; empty without.
    std::pair<std::string, uint32_t> lockCursor(const GameObject& go, const GameObjectQueryResponseData* info) const;
    /// What a cast bar reads while the spell opens a game object (0x00611df0):
    /// for each OPEN_LOCK effect, the object's lock slot of skill type (2) and
    /// that kind - Action 0/1 the template's castBarCaption, 2 the string after
    /// it. Empty when the target is no such object or names nothing.
    std::string openingCastBarText(uint32_t spellId, uint64_t targetGuid) const;
    /// The picture of the cursor over a game object (0x0070ce10), empty for the
    /// pointer as it is.
    std::string gameObjectCursorArt(uint64_t guid);
    /// 0x00725bf0's ring: the player's charm, else its summon, and the
    /// milliseconds since its UNIT_FIELD_TARGET was written, while that is
    /// under a second.
    std::optional<std::pair<uint64_t, int>> petPulse() const;
    void dismissPet();
    void renamePet(const std::string& newName);
    bool hasPet() const { return petGuid_ != 0; }
    /// Whether the pet is held to be attacking (0x00c234dc): set by its
    /// UNIT_FLAG_PET_IN_COMBAT (0x005d30a0) and by an attack command,
    /// cleared by PetStopAttack.
    bool isPetAttacking() const { return petAttacking_; }
    void setPetAttacking(bool attacking) { petAttacking_ = attacking; }
    /// PetStopAttack() (0x005d5640 -> 0x005d4650): while the pet attacks,
    /// CMSG_PET_STOP_ATTACK for it, and it is held to have stopped.
    void petStopAttack();
    /// ClearTutorials (0x00530820 -> 0x00530510): CMSG_TUTORIAL_CLEAR, the
    /// server's word for every tutorial seen.
    void sendTutorialClear();
    /// The tutorial pop-outs (game/tutorials.hpp), ids counted from 0.
    TutorialState& tutorials() { return tutorials_; }
    /// 0x00530450: flagged once, with CMSG_TUTORIAL_FLAG (u32 id).
    void flagTutorial(uint32_t id);
    /// 0x00530840: TUTORIAL_TRIGGER and the TutorialPopup sound, once; with
    /// showTutorials off, flagged instead.
    void triggerTutorial(uint32_t id);
    /// 0x00530510: every one set, CMSG_TUTORIAL_CLEAR.
    void clearTutorials();
    /// 0x00530630: every one forgotten, CMSG_TUTORIAL_RESET.
    void resetTutorials();
    /// 0x00528010's four (0x29, 1, 2, 0).
    void triggerEntryTutorials();
    /// 0x00528010's queue questions: CMSG_BATTLEFIELD_STATUS (0x0054ca50),
    /// CMSG_LFG_GET_STATUS and the player's lock list (0x00557240). Asked on
    /// every way into the world once the interface is there to hear the
    /// answers - see setInterfaceLoaded.
    void requestEntryQueueStatus();
    /// 0x00528010, the world-entry list: once per world entry (its guard
    /// DAT_00bd0792), run from the active player's creation (0x006e6150)
    /// and after the load (0x006e7f50, 0x0052a980), whichever comes first
    /// with the player there. Here also only once the interface exists, so
    /// its answers find their listeners (see setInterfaceLoaded).
    void runWorldEntryList();
    /// 0x00528c30: the guard let go - SMSG_NEW_WORLD (0x00528f00) and the
    /// active player's end - so the next entry runs the list again.
    void forgetWorldEntryList() { worldEntryListRun_ = false; }
    bool worldEntryListRun() const { return worldEntryListRun_; }
    /// The interface (FrameXML and the addons) is loaded and has been told
    /// PLAYER_ENTERING_WORLD. The client loads it before the world, so the
    /// answers to 0x00528010's questions always find LFDFrame listening; here
    /// the first world entry comes before it, and the questions asked then are
    /// asked again from here, where their events can be heard.
    void setInterfaceLoaded(bool loaded);
    /// What was said while no interface was loaded, said again once and in
    /// the order it came: UPDATE_WORLD_STATES (the login's
    /// SMSG_INIT_WORLD_STATES, V829 (c)) and the login's contact list's
    /// events (V840). 12340 has FrameXML loaded before the world entry.
    void sayWorldStatesUnheard();
    /// An argument-less event just said: kept for sayWorldStatesUnheard when
    /// no interface was there to hear it.
    void oweToInterface(const char* event);
    /// CMSG_SET_ACTIONBAR_TOGGLES: the multi-bars shown, bits 0 to 3, u8
    /// (0x005a8290).
    void sendActionBarToggles(uint8_t mask);
    /// A commentator's request, as CommentatorFrame.cpp builds it
    /// (CMSG_COMMENTATOR_*): sent in the world.
    void sendCommentatorRequest(network::Packet& packet);
    /// A request an interface function builds whole, the way the client's
    /// own Lua functions put theirs on the wire: sent in the world, and only
    /// when the expansion has the opcode.
    void sendInterfaceRequest(network::Packet& packet);
    // Returns true once after SMSG_PET_RENAMEABLE; consuming the flag clears it.
    bool consumePetRenameablePending() { bool v = petRenameablePending_; petRenameablePending_ = false; return v; }
    /// The same flag without taking it. The unit menu asks whether a rename is
    /// offered every time it is built, and consuming there would spend the one
    /// answer this client's own naming dialog is waiting for.
    bool isPetRenameable() const { return petRenameablePending_; }
    uint64_t getPetGuid() const { return petGuid_; }
    /// Who "pet" is: the player's charm, else its summon (UNIT_FIELD_CHARM,
    /// UNIT_FIELD_SUMMON: 0x0060abf0, 0x0060bb70) - not the pet of
    /// SMSG_PET_SPELLS, which comes before those fields.
    [[nodiscard]] uint64_t petUnitGuid() const;
    /// The player's UNIT_FIELD_CHARM alone: a creature it holds for a while
    /// (an enslaved demon, a mind control), 0 for none.
    [[nodiscard]] uint64_t playerCharmGuid() const;

    // ---- Pet state (populated by SMSG_PET_SPELLS / SMSG_PET_MODE) ----
    // 10 action bar slots; each entry is a packed uint32:
    //   bits 0-23  = spell ID (or 0 for empty)
    //   bits 24-31 = action type (0x00=cast, 0xC0=autocast on, 0x40=autocast off)
    static constexpr int PET_ACTION_BAR_SLOTS = 10;
    uint32_t getPetActionSlot(int idx) const {
        if (idx < 0 || idx >= PET_ACTION_BAR_SLOTS) return 0;
        return petActionSlots_[idx];
    }
    /// 0x005d6020: `action` onto pet bar slot `idx` the client's way
    /// (game/pet_action_bar.hpp), CMSG_PET_SET_ACTION and PET_BAR_UPDATE.
    /// Answers the action the slot gives up to the cursor, 0 for none.
    uint32_t placePetAction(int idx, uint32_t action);
    /// 0x005d64a0: a spell taken off the bar leaves the slot empty.
    void clearPetActionSlot(int idx);
    /// Whether the pet's bar may be changed: a pet, and not one with
    /// UNIT_FIELD_FLAGS 0x01000000 (0x005d65c0).
    bool petBarEditable() const;
    /// What 0x005d3e80 reads of the player, its pet and its seat.
    [[nodiscard]] pet::DismissContext petDismissContext() const;
    /// GetPetActionsUsable (0x005d53c0): the pet answers its actions - the
    /// player's own pet in view, neither charmed nor stunned, fleeing or
    /// confused (0x005d3e80).
    [[nodiscard]] bool petActionsUsable() const;
    // Pet command/react state from SMSG_PET_MODE or SMSG_PET_SPELLS
    uint8_t getPetCommand() const { return petCommand_; }   // 0=stay,1=follow,2=attack,3=dismiss
    uint8_t getPetReact()   const { return petReact_; }     // 0=passive,1=defensive,2=aggressive
    // A pet's own stats and resistances, off the pet unit's fields. Armor is
    // resistance index 0, as it is for the player.
    const std::array<int32_t, 5>& getPetStats() const { return petStats_; }
    const std::array<int32_t, 7>& getPetResistances() const { return petResistances_; }
    std::array<int32_t, 5>& petStatsRef() { return petStats_; }
    std::array<int32_t, 7>& petResistancesRef() { return petResistances_; }

    // What the pet hits for, and with how much attack power.
    int32_t getPetAttackPower() const { return petAttackPower_; }
    float getPetMinDamage() const { return petMinDamage_; }
    float getPetMaxDamage() const { return petMaxDamage_; }
    int32_t& petAttackPowerRef() { return petAttackPower_; }
    float& petMinDamageRef() { return petMinDamage_; }
    float& petMaxDamageRef() { return petMaxDamage_; }

    // A hunter pet's experience, off the pet unit's own fields.
    uint32_t getPetExperience() const { return petExperience_; }
    uint32_t getPetNextLevelExp() const { return petNextLevelExp_; }
    uint32_t& petExperienceRef() { return petExperience_; }
    uint32_t& petNextLevelExpRef() { return petNextLevelExp_; }

    // Spells the pet knows (from SMSG_PET_SPELLS spell list)
    const std::vector<uint32_t>& getPetSpells() const { return petSpellList_; }
    /// The pet's spellbook (0x00542ee0, sorted by 0x0053c8b0): its spells
    /// without the hidden ones - Attributes 0x80 or AttributesEx4 0x8000, the
    /// scaling and "(DND)" passives - in name then rank order. What the pet
    /// book's slots count, HasPetSpells and GetSpellName(i, "pet") read.
    [[nodiscard]] std::vector<uint32_t> getPetBookSpells() const;
    /// The spell a name stands for, as the client's name list answers it
    /// (0x00540200 -> 0x0053f5e0, spell_rank::spellByName): the player's
    /// spells in that list (spell_rank::inNameList - no spell hidden from
    /// the book, no recipe), then the pet's book; `pet` says which. 0 for
    /// none.
    [[nodiscard]] uint32_t spellByName(std::string_view text, bool* pet = nullptr) const;
    /// The one a spell function's arguments name (0x00540670): by `rank`, or
    /// with none as spellByName; 0 as well for one that has no place in the
    /// player's book or the pet's (0x0053b4e0).
    [[nodiscard]] uint32_t bookSpellByName(std::string_view name, std::string_view rank, bool* pet) const;
    /// Whether a spell the player knows has a place in the spellbook
    /// (0x00542030): spell_rank::inPlayerBook and not a companion or mount.
    /// A spell this client has no row of keeps its place.
    [[nodiscard]] bool spellInPlayerBook(uint32_t spellId) const;
    // Pet autocast set (spellIds that have autocast enabled)
    bool isPetSpellAutocast(uint32_t spellId) const {
        return petAutocastSpells_.count(spellId) != 0;
    }
    /// A pet spell that can be cast automatically: its entry's top bit
    /// (0x80 of the state byte) in SMSG_PET_SPELLS' spell list (0x00c23538).
    bool isPetSpellAutocastable(uint32_t spellId) const {
        return petAutocastableSpells_.count(spellId) != 0;
    }
    // Send CMSG_PET_ACTION to issue a pet command
    void sendPetAction(uint32_t action, uint64_t targetGuid = 0);
    /// The pet bar's slot used (0x005d4210) at a unit, or none for the
    /// target's place.
    void usePetSlot(uint32_t packed, uint64_t targetGuid);
    /// The attack command (0x005d4210 case 7, id 2): sent only where the pet
    /// may attack now (0x0072bdb0 asked silently of it) or is attacking
    /// already. `named` is PetAttack's unit argument (its param_3): without
    /// one the unit asked, else the target, becomes the target - a friendly
    /// one or none gives way to the nearest enemy (0x00524fc0).
    void petAttackAt(uint32_t packed, uint64_t asked, bool named);
    /// CastSpellByName of a pet's spell (0x00540310): with "!" as
    /// CastSpellByID does; else its book entry (0x0053bc40) or its bar's slot
    /// (0x005d3560) through 0x005d4210. False when the pet has neither.
    bool castPetSpellByName(uint32_t spell, bool outright, uint64_t targetGuid);
    /// CastSpellByID of a spell the player does not know (0x0053e060): the
    /// pet's, where its bar or its book has it - nothing otherwise.
    void castSpellByIdThroughPet(uint32_t spell, uint64_t targetGuid);
    /// A pet spell's autocast turned over by the spell (0x005d5e10): only
    /// one the pet may cast by itself, every bar slot holding it along, then
    /// CMSG_PET_SPELL_AUTOCAST and PET_BAR_UPDATE. `state` 1 / 0 puts it on
    /// or off (sent even when it already is), below 0 turns it over.
    void togglePetSpellAutocast(uint32_t spellId, int state = -1);
    /// The same by a bar slot, 0-based (0x005d5d20): only a slot whose
    /// action carries the autocastable bit (0x80000000) - its autocast bit
    /// (0x40000000) turned over in the slot and in the pet's spell list,
    /// CMSG_PET_SET_ACTION for the slot, then PET_BAR_UPDATE.
    void togglePetSlotAutocast(int idx);
    /// Whether a pet spell is in effect on the pet, so that its button takes
    /// it off rather than casting it and shows its ActiveIconID (0x00802cb0).
    [[nodiscard]] bool petSpellInEffect(uint32_t spellId);
    /// The same for any unit, with its auras (0x00802cb0).
    [[nodiscard]] bool unitSpellInEffect(uint64_t guid, uint32_t spellId, const std::vector<AuraSlot>& auras) const;
    const std::unordered_set<uint32_t>& getKnownSpells() const {
        static const std::unordered_set<uint32_t> empty;
        return spellHandler_ ? spellHandler_->getKnownSpells() : empty;
    }

    // Spell book tabs - groups known spells by class skill line for Lua API
    using SpellBookTab = SpellHandler::SpellBookTab;
    const std::vector<SpellBookTab>& getSpellBookTabs();

    // ---- Pet Stable ----
    struct StabledPet {
        uint32_t petNumber  = 0;   // server-side pet number (used for unstable/swap)
        uint32_t entry      = 0;   // creature entry ID
        uint32_t level      = 0;
        std::string name;
        // No display id: MSG_LIST_STABLED_PETS carries only the entry, and a
        // model frame wants a display id. SetPetStablePaperdoll resolves it
        // from `entry` at the moment it draws, so a query still in flight
        // answers on the next read rather than being frozen at zero.
        bool     isActive   = false;  // true = the pet that is out, not stabled
    };
    bool isStableWindowOpen() const { return stableWindowOpen_; }
    /// 0x005a0f10(forced) / 0x005a1160: with a stable master held (0x00c0f6c0,
    /// set by the list 0x005a11a0 - an Open Stable aura's list names none),
    /// or forced - an Open Stable aura (292) taken off the player (0x0071e930)
    /// - the master let go and PET_STABLE_CLOSED.
    void closeStableWindow(bool forced = false) {
        const bool held = stableWindowOpen_ && stableMasterGuid_ != 0;
        stableWindowOpen_ = false;
        stableMasterGuid_ = 0;
        // The stable window hides on this and nothing else.
        if ((held || forced) && addonEventCallback_) addonEventCallback_("PET_STABLE_CLOSED", {});
    }
    uint64_t getStableMasterGuid() const { return stableMasterGuid_; }
    uint8_t  getStableSlots() const { return stableNumSlots_; }
    const std::vector<StabledPet>& getStabledPets() const { return stabledPets_; }
    void requestStabledPetList();          // CMSG MSG_LIST_STABLED_PETS
    void stablePet();                      // CMSG_STABLE_PET (the active pet into a free slot)
    void unstablePet(uint32_t petNumber);  // CMSG_UNSTABLE_PET (retrieve to active)
    void swapStablePet(uint32_t petNumber);  // CMSG_STABLE_SWAP_PET (that pet out, the active one in)
    void buyStableSlot();                  // CMSG_BUY_STABLE_SLOT (next slot from the open stable master)
    void abandonPet();                     // CMSG_PET_ABANDON (give a hunter pet up for good)
    /// Forget a primary profession. The server refuses anything that is not
    /// one, so the skill panel's unlearn button is the only sensible caller.
    void unlearnSkill(uint32_t skillId);
    /// Reset every instance this player, or their group, is saved to. The
    /// server does the whole set at once; there is nothing to name.
    void resetInstances();

    // Player proficiency bitmasks (from SMSG_SET_PROFICIENCY)
    // itemClass 2 = Weapon (subClassMask bits: 0=Axe1H,1=Axe2H,2=Bow,3=Gun,4=Mace1H,5=Mace2H,6=Polearm,7=Sword1H,8=Sword2H,10=Staff,13=Fist,14=Misc,15=Dagger,16=Thrown,17=Crossbow,18=Wand,19=Fishing)
    // itemClass 4 = Armor (subClassMask bits: 1=Cloth,2=Leather,3=Mail,4=Plate,6=Shield)
    uint32_t getWeaponProficiency() const { return weaponProficiency_; }
    uint32_t getArmorProficiency()  const { return armorProficiency_; }
    bool canUseWeaponSubclass(uint32_t subClass) const { return (weaponProficiency_ >> subClass) & 1u; }
    bool canUseArmorSubclass(uint32_t subClass)  const { return (armorProficiency_  >> subClass) & 1u; }
    /// Whether the player knows a spell with the DUAL_WIELD effect (40), which
    /// is what the client keeps as "may dual wield" (0x006ceb00).
    bool playerCanDualWield() const;
    /// Which of an item's requirements the player meets (item_requirements.hpp):
    /// the tooltip's red lines and the merchant's isUsable.
    ItemRequirementVerdict judgeItemRequirements(const ItemQueryResponseData& item) const;
    /// Whether the item teaches a spell its learner already knows - the red
    /// "Already known" of a recipe (0x006277f0): its first spell learns one
    /// (Effect[0] 36), the spell taught being that effect's trigger spell or
    /// the item's learn-trigger spell, known by the pet when the effect is
    /// aimed at the pet (implicit target 5) and by the player otherwise.
    [[nodiscard]] bool itemSpellAlreadyKnown(const ItemQueryResponseData& item) const;
    /// The item a recipe's lesson makes, which a dressing room shows for it
    /// (0x005980d0), or 0: something never worn, the first of whose spells
    /// that teaches (Effect[0] 36) teaches one that creates (Effect[0] 24).
    [[nodiscard]] uint32_t itemMadeByRecipe(const ItemQueryResponseData& item) const;
    /// 0x007082b0 with the off hand's slot (game/dressing_room.hpp).
    [[nodiscard]] bool itemFitsOffHand(uint32_t itemId) const;
    /// 0x007082b0 of any of the player's item places (game/item_slot_rules.hpp).
    [[nodiscard]] bool itemFitsPlace(uint32_t itemId, int place, bool relics) const;
    /// A learnt spell names such a weapon for the other hand (0x006e7d24).
    [[nodiscard]] bool weaponGripAllows(uint32_t itemClass, uint32_t subClass) const;

    // Minimap pings from party members
    struct MinimapPing {
        uint64_t senderGuid = 0;
        float    wowX       = 0.0f;  // canonical WoW X (north)
        float    wowY       = 0.0f;  // canonical WoW Y (west)
        float    age        = 0.0f;  // seconds since received
        static constexpr float LIFETIME = 5.0f;
        [[nodiscard]] bool isExpired() const { return age >= LIFETIME; }
    };
    const std::vector<MinimapPing>& getMinimapPings() const { return minimapPings_; }
    /// CapturePointUIManager's check (0x005284d0, every frame): inside a
    /// world PvP capture point's radius (GAMEOBJECT_TYPE_CAPTURE_POINT, data[0])
    /// while not flagged for PvP and not on a taxi, PVP_REQUIRED_FOR_CAPTURE is
    /// said, then nothing for five minutes.
    void tickCapturePointWarning();
    /// A capture point leaving (0x0070ca30 -> 0x00529550 -> 0x005285f0): when
    /// its world state (GAMEOBJECT_TYPE_CAPTURE_POINT data[2], worldState1) is
    /// set and no other capture point in view shows the same one, the client
    /// puts it to 0 and raises UPDATE_WORLD_STATES, so its capture bar goes.
    void capturePointGone(uint64_t guid);
    int64_t capturePointWarnAfterMs_ = 0;
    void tickMinimapPings(float dt) {
        for (auto& p : minimapPings_) p.age += dt;
        minimapPings_.erase(
            std::remove_if(minimapPings_.begin(), minimapPings_.end(),
                           [](const MinimapPing& p){ return p.isExpired(); }),
            minimapPings_.end());
    }

    bool isCasting() const { return spellHandler_ ? spellHandler_->isCasting() : false; }
    bool isChanneling() const { return spellHandler_ ? spellHandler_->isChanneling() : false; }
    uint32_t getCurrentCastSpellId() const { return spellHandler_ ? spellHandler_->getCurrentCastSpellId() : 0; }
    float getCastProgress() const { return spellHandler_ ? spellHandler_->getCastProgress() : 0.0f; }
    float getCastTimeRemaining() const { return spellHandler_ ? spellHandler_->getCastTimeRemaining() : 0.0f; }
    float getCastTimeTotal() const { return spellHandler_ ? spellHandler_->getCastTimeTotal() : 0.0f; }

    // Repeat-craft queue
    void startCraftQueue(uint32_t spellId, int count);
    void cancelCraftQueue();
    int getCraftQueueRemaining() const;
    uint32_t getCraftQueueSpellId() const;

    // Crafting window (opened client-side by casting a profession spell)
    bool isCraftingWindowOpen() const { return spellHandler_ ? spellHandler_->isCraftingWindowOpen() : false; }
    uint32_t getCraftingSkillLine() const { return spellHandler_ ? spellHandler_->getCraftingSkillLine() : 0; }
    uint32_t getCraftingSpellId() const { return spellHandler_ ? spellHandler_->getCraftingSpellId() : 0; }
    void closeCraftingWindow() { if (spellHandler_) spellHandler_->closeCraftingWindow(); }

    // Unit cast state (aliased from handler_types.hpp)
    using UnitCastState = game::UnitCastState;
    // Returns cast state for any unit by GUID (delegates to SpellHandler)
    const UnitCastState* getUnitCastState(uint64_t guid) const {
        if (spellHandler_) return spellHandler_->getUnitCastState(guid);
        return nullptr;
    }
    const game::UnitCastEnd* getUnitCastEnd(uint64_t guid) const {
        return spellHandler_ ? spellHandler_->getUnitCastEnd(guid) : nullptr;
    }
    // Convenience helpers for the current target
    bool isTargetCasting() const { return spellHandler_ ? spellHandler_->isTargetCasting() : false; }
    uint32_t getTargetCastSpellId() const { return spellHandler_ ? spellHandler_->getTargetCastSpellId() : 0; }
    float getTargetCastProgress() const { return spellHandler_ ? spellHandler_->getTargetCastProgress() : 0.0f; }
    float getTargetCastTimeRemaining() const { return spellHandler_ ? spellHandler_->getTargetCastTimeRemaining() : 0.0f; }
    bool isTargetCastInterruptible() const { return spellHandler_ ? spellHandler_->isTargetCastInterruptible() : true; }
    /// 0x0071ab20: whether the unit's cast shows as one the player cannot
    /// interrupt.
    bool isCastNotInterruptible(uint64_t guid) const {
        return spellHandler_ && spellHandler_->castNotInterruptible(guid);
    }

    // Talents - delegate to SpellHandler as canonical authority
    uint8_t getActiveTalentSpec() const { return spellHandler_ ? spellHandler_->getActiveTalentSpec() : 0; }
    /// The realm's count of this player's talent specs; zero before the packet
    /// that carries the talents themselves arrives.
    uint8_t getTalentGroupCount() const { return spellHandler_ ? spellHandler_->getTalentGroupCount() : 0; }
    uint8_t getUnspentTalentPoints() const { return spellHandler_ ? spellHandler_->getUnspentTalentPoints() : 0; }
    uint8_t getUnspentTalentPoints(uint8_t spec) const { return spellHandler_ ? spellHandler_->getUnspentTalentPoints(spec) : 0; }
    const std::unordered_map<uint32_t, uint8_t>& getLearnedTalents() const {
        if (spellHandler_) return spellHandler_->getLearnedTalents();
        static const std::unordered_map<uint32_t, uint8_t> empty;
        return empty;
    }
    const std::unordered_map<uint32_t, uint8_t>& getLearnedTalents(uint8_t spec) const {
        if (spellHandler_) return spellHandler_->getLearnedTalents(spec);
        static const std::unordered_map<uint32_t, uint8_t> empty;
        return empty;
    }

    // Glyphs (WotLK): up to 6 glyph slots per spec (3 major + 3 minor)
    static constexpr uint8_t MAX_GLYPH_SLOTS = 6;
    const std::array<uint16_t, MAX_GLYPH_SLOTS>& getGlyphs() const {
        if (spellHandler_) return spellHandler_->getGlyphs();
        static const std::array<uint16_t, MAX_GLYPH_SLOTS> empty{};
        return empty;
    }
    const std::array<uint16_t, MAX_GLYPH_SLOTS>& getGlyphs(uint8_t spec) const {
        if (spellHandler_) return spellHandler_->getGlyphs(spec);
        static const std::array<uint16_t, MAX_GLYPH_SLOTS> empty{};
        return empty;
    }
    uint8_t getTalentRank(uint32_t talentId) const {
        return spellHandler_ ? spellHandler_->getTalentRank(talentId) : 0;
    }
    uint8_t getTalentRank(uint8_t spec, uint32_t talentId) const {
        return spellHandler_ ? spellHandler_->getTalentRank(spec, talentId) : 0;
    }
    void learnTalent(uint32_t talentId, uint32_t requestedRank);
    void learnPreviewTalents(const std::vector<std::pair<uint32_t, uint32_t>>& talentRanks);
    // The pet's talents (SpellHandler).
    uint8_t getPetTalentRank(uint32_t talentId) const;
    uint32_t getPetUnspentTalentPoints() const;
    const std::unordered_map<uint32_t, uint8_t>& getPetTalents() const;
    const TalentTabEntry* getPetTalentTab() const;
    void learnPetTalent(uint32_t talentId, uint32_t requestedRank);
    void learnPreviewPetTalents(const std::vector<std::pair<uint32_t, uint32_t>>& talentRanks);
    void switchTalentSpec(uint8_t newSpec);

    // Talent DBC access
    const TalentEntry* getTalentEntry(uint32_t talentId) const {
        if (spellHandler_) return spellHandler_->getTalentEntry(talentId);
        auto it = talentCache_.find(talentId);
        return (it != talentCache_.end()) ? &it->second : nullptr;
    }
    const TalentTabEntry* getTalentTabEntry(uint32_t tabId) const {
        if (spellHandler_) return spellHandler_->getTalentTabEntry(tabId);
        auto it = talentTabCache_.find(tabId);
        return (it != talentTabCache_.end()) ? &it->second : nullptr;
    }
    const std::unordered_map<uint32_t, TalentEntry>& getAllTalents() const;
    const std::unordered_map<uint32_t, TalentTabEntry>& getAllTalentTabs() const;
    void loadTalentDbc();

    // Action bar - 12 pages × 12 slots = 144 total.
    // The first 6 pages match FrameXML action pages:
    // Page 1: main bar, pages 2-6: scrollable main pages / fixed multi-bars.
    // TBC sends 132 slots; WotLK sends 144.  Keep the full WotLK-sized array so
    // later pages are not discarded when loading server action buttons.
    static constexpr int SLOTS_PER_BAR    = 12;
    static constexpr int ACTION_BARS      = 12;
    static constexpr int ACTION_BAR_SLOTS = SLOTS_PER_BAR * ACTION_BARS;   // 144
    std::array<ActionBarSlot, ACTION_BAR_SLOTS>& getActionBar() { return actionBar; }
    const std::array<ActionBarSlot, ACTION_BAR_SLOTS>& getActionBar() const { return actionBar; }
    void setActionBarSlot(int slot, ActionBarSlot::Type type, uint32_t id);
    /// SMSG_ACTION_BUTTONS mode 2 (0x006d8750) sets +0x1954 on the player
    /// object, mode 1 clears it: while set, the slot setters 0x005aae80 and
    /// 0x005aaa90 change nothing. A new player object starts without it.
    [[nodiscard]] bool actionBarLocked() const;

    // Client-side macro text storage (server sends only macro index; text is stored locally)
    const std::string& getMacroText(uint32_t macroId) const;
    void setMacroText(uint32_t macroId, const std::string& text);
    /// A macro's name and icon, which the text alone never carried. Stored
    /// beside it under their own keys, so a config written before this still
    /// loads - the name simply comes back empty and is shown as "Macro".
    const std::string& getMacroName(uint32_t macroId) const;
    const std::string& getMacroIcon(uint32_t macroId) const;
    void setMacroMeta(uint32_t macroId, const std::string& name,
                      const std::string& icon);
    /// Every macro id in use, ascending. The interface's own numbers are
    /// another thing: macroList() and game/macro_list.hpp.
    std::vector<uint32_t> getMacroIds() const;
    /// A macro has a name or a body.
    bool macroExists(uint32_t macroId) const;
    std::vector<macro_list::Entry> macroList() const;
    /// A macro gone: its text, name and icon, and the action slots that held
    /// it (0x00566d50 -> 0x005aadd0). The others keep their ids.
    void deleteMacro(uint32_t macroId);

    void saveCharacterConfig();
    void loadCharacterConfig();
    static std::string getCharacterConfigDir();

    // Auras - delegate to SpellHandler as canonical authority
    /// Whether the player is currently carrying this spell's aura.
    ///
    /// The reliable way to ask "am I already riding the mount this button
    /// summons": the mount you are on put its own aura on you, and no other
    /// mount's aura is there. mountAuraSpellId_ is a guess by comparison - it
    /// is whatever the client could work out at the moment the mount appeared,
    /// and when the player did not cast it themselves (a login already mounted,
    /// a taxi, a server-applied aura) the blind scan behind it can land on a
    /// racial or a tracking buff instead.
    [[nodiscard]] bool playerCarriesAura(uint32_t spellId) const {
        if (spellId == 0) return false;
        for (const auto& aura : getPlayerAuras()) {
            if (!aura.isEmpty() && aura.spellId == spellId) return true;
        }
        return false;
    }

    const std::vector<AuraSlot>& getPlayerAuras() const {
        if (spellHandler_) return spellHandler_->getPlayerAuras();
        static const std::vector<AuraSlot> empty;
        return empty;
    }
    const std::vector<AuraSlot>& getTargetAuras() const {
        if (spellHandler_) return spellHandler_->getTargetAuras();
        static const std::vector<AuraSlot> empty;
        return empty;
    }
    // Per-unit aura cache (populated for party members and any unit we receive updates for)
    const std::vector<AuraSlot>* getUnitAuras(uint64_t guid) const {
        if (spellHandler_) return spellHandler_->getUnitAuras(guid);
        return nullptr;
    }

    // Completed quests (populated from SMSG_QUERY_QUESTS_COMPLETED_RESPONSE)
    const std::unordered_set<uint32_t>& getCompletedQuests() const { return completedQuests_; }
    /// QueryQuestsCompleted (0x005b1bb0): CMSG_QUERY_QUESTS_COMPLETED, empty
    /// - the only place the client asks for the list.
    void queryQuestsCompleted();

    // NPC death callback (for animations)
    using NpcDeathCallback = std::function<void(uint64_t guid)>;
    void setNpcDeathCallback(NpcDeathCallback cb) { npcDeathCallback_ = std::move(cb); }
    /// A unit seen dying - its health running out or its dead flag going up
    /// on an update, not a unit or corpse that comes into view already dead:
    /// what asks its death line (0x0073c5d0 asks it on the dead state's
    /// change only). Before the death callback, so the line comes first.
    void setUnitDiedCallback(NpcDeathCallback cb) { unitDiedCallback_ = std::move(cb); }

    // Resolves a unit GUID to its CharacterRenderer instance id (0 = not
    // rendered). Wired by AnimationCallbackHandler; used to bone-attach spell
    // visuals to the actual caster instead of the local player.
    using UnitRenderInstanceResolver = std::function<uint32_t(uint64_t guid)>;
    void setUnitRenderInstanceResolver(UnitRenderInstanceResolver cb) { unitRenderInstanceResolver_ = std::move(cb); }
    uint32_t resolveUnitRenderInstance(uint64_t guid) const {
        return unitRenderInstanceResolver_ ? unitRenderInstanceResolver_(guid) : 0;
    }
    /// Where a unit with no model drawn here sits while it rides a drawn
    /// vehicle's seat (a helper's - a Salvaged Demolisher's mechanic seat),
    /// in the render frame; none otherwise. Wired by AnimationCallbackHandler.
    using ModellessSeatResolver = std::function<std::optional<glm::vec3>(uint64_t guid)>;
    void setModellessSeatResolver(ModellessSeatResolver cb) { modellessSeatResolver_ = std::move(cb); }
    std::optional<glm::vec3> resolveModellessSeat(uint64_t guid) const {
        return modellessSeatResolver_ ? modellessSeatResolver_(guid) : std::nullopt;
    }
    /// The length in ms of an animation on a unit's model (0x0082ced0's
    /// sequence), 0 where it has none. Wired by AnimationCallbackHandler.
    using UnitAnimationLengthResolver = std::function<uint32_t(uint64_t guid, uint32_t animId)>;
    void setUnitAnimationLengthResolver(UnitAnimationLengthResolver cb) {
        unitAnimationLengthResolver_ = std::move(cb);
    }
    /// 0x0071a260: the (delay, emote) pairs an NPC's dialog carries, queued
    /// on it to play one after another (0x0073adc0, updateDialogEmotes).
    void queueDialogEmotes(uint64_t guid, const std::vector<DialogEmote>& pairs);
    /// A unit's model built again from what it now is (vtable +0x1c).
    void rebuildUnitModel(uint64_t guid);
    /// The display aura 233 draws a unit as, 0 for its own (+0x9d4).
    uint32_t humanoidMorphDisplay(uint64_t guid) const;

    // NPC respawn callback (health 0 → >0, resets animation to idle)
    using NpcRespawnCallback = std::function<void(uint64_t guid)>;
    void setNpcRespawnCallback(NpcRespawnCallback cb) { npcRespawnCallback_ = std::move(cb); }

    // Stand state animation callback - fired when SMSG_STANDSTATE_UPDATE confirms a new state
    // standState: 0=stand, 1-6=sit variants, 7=dead, 8=kneel
    using StandStateCallback = std::function<void(uint8_t standState)>;
    void setStandStateCallback(StandStateCallback cb) { standStateCallback_ = std::move(cb); }

    /// The character is out of the world and the connection stays
    /// (0x00406510(1, 1, 0)): what goes with the world goes, and the
    /// character list is asked for again. False, with nothing done, where
    /// there is no world or no connection to keep.
    bool leaveWorldForCharacterList();

    // Logout complete callback - fired when SMSG_LOGOUT_COMPLETE says the character
    // is out of the world. exiting is true for /quit and /exit (leave the game),
    // false for /logout and /camp (back to character select).
    using LogoutCompleteCallback = std::function<void(bool exiting)>;
    void setLogoutCompleteCallback(LogoutCompleteCallback cb) { logoutCompleteCallback_ = std::move(cb); }
    auto& logoutCompleteCallbackRef() { return logoutCompleteCallback_; }

    // The loading screen a player difficulty change puts up: shown for the
    // current map (SMSG_CHANGEPLAYER_DIFFICULTY_RESULT 6, 0x0040ab70) and
    // taken down when the change is done (9, 0x00409550).
    using DifficultyLoadingScreenCallback = std::function<void(bool show, uint32_t mapId)>;
    void setDifficultyLoadingScreenCallback(DifficultyLoadingScreenCallback cb) {
        difficultyLoadingScreenCallback_ = std::move(cb);
    }

    // Appearance changed callback - fired when PLAYER_BYTES or facial features update (barber shop, etc.)
    using AppearanceChangedCallback = std::function<void()>;
    void setAppearanceChangedCallback(AppearanceChangedCallback cb) { appearanceChangedCallback_ = std::move(cb); }

    // Player model rebuild callback - fired alongside the appearance change so the
    // in-world 3D character can be respawned with the new hair/facial hair without
    // requiring a game restart.
    using PlayerModelRebuildCallback = std::function<void()>;
    void setPlayerModelRebuildCallback(PlayerModelRebuildCallback cb) { playerModelRebuildCallback_ = std::move(cb); }

    /// Whether a unit's model is drawn (0x0077f0b0: not culled), which the
    /// target keys ask. Without a renderer everything is.
    using UnitDrawnCallback = std::function<bool(uint64_t guid)>;
    void setUnitDrawnCallback(UnitDrawnCallback cb) { unitDrawnCallback_ = std::move(cb); }
    [[nodiscard]] bool unitDrawn(uint64_t guid) const { return !unitDrawnCallback_ || unitDrawnCallback_(guid); }
    /// CreatureType.dbc's flags for a type: 1 for critters, companions, gas
    /// clouds - those no target key picks.
    [[nodiscard]] uint32_t creatureTypeFlags(uint32_t creatureType) const;

    // Snap the character to face the camera's current look direction and return the
    // resulting canonical orientation. Used by fishing so the bobber lands in front of
    // where the player is looking: while standing still the character yaw does not track
    // the free-look camera, so without this the bobber would drop toward a stale heading.
    using FaceCameraProvider = std::function<float()>;
    void setFaceCameraProvider(FaceCameraProvider cb) { faceCameraProvider_ = std::move(cb); }
    float faceCameraDirection() {
        return faceCameraProvider_ ? faceCameraProvider_() : getMovementInfo().orientation;
    }

    /// A spell's cast beginning on a unit (SMSG_SPELL_START, or
    /// SMSG_SPELL_GO), where 0x00805330 calls 0x007fa2e0.
    using SpellCastBeginCallback = std::function<void(uint64_t casterGuid, uint32_t spellId)>;
    /// 0x007206a0 asked of a unit: its ammunition shown - an ItemDisplayInfo
    /// id from a ranged spell's start (`ask` 0x1e), or the player's
    /// PLAYER_AMMO_ID item entry changing (`ask` 24, `isItemEntry`).
    using UnitAmmoCallback = std::function<void(uint64_t guid, uint32_t value, uint32_t ask, bool isItemEntry)>;
    void setUnitAmmoCallback(UnitAmmoCallback cb) { unitAmmoCallback_ = std::move(cb); }
    auto& unitAmmoCallbackRef() { return unitAmmoCallback_; }
    void setSpellCastBeginCallback(SpellCastBeginCallback cb) { spellCastBeginCallback_ = std::move(cb); }
    /// Any unit's melee swing (SMSG_ATTACKERSTATEUPDATE, 0x00756800).
    using UnitAttackSwingCallback = std::function<void(uint64_t attackerGuid)>;
    void setUnitAttackSwingCallback(UnitAttackSwingCallback cb) { unitAttackSwingCallback_ = std::move(cb); }
    /// Any unit's melee hit as it arrives (0x00756800 case 0x14a), to be kept
    /// on its attacker until its model lands it; and any attack stopping
    /// (SMSG_ATTACKSTOP, 0x00756770), which settles the one kept.
    using MeleeHitCallback = std::function<void(const AttackerStateUpdateData& hit)>;
    void setMeleeHitCallback(MeleeHitCallback cb) { meleeHitCallback_ = std::move(cb); }
    using AttackStopCallback = std::function<void(uint64_t attackerGuid)>;
    void setAttackStopCallback(AttackStopCallback cb) { attackStopCallback_ = std::move(cb); }
    /// A spell missing a target, for each of SMSG_SPELL_GO's miss entries
    /// (0x0080e1b0 -> 0x00755850 on the target): its caster as the client
    /// takes it - the cast's caster where that is a unit or game object,
    /// else its unit - and the SpellMissInfo.
    using SpellMissCallback =
        std::function<void(uint64_t casterGuid, uint64_t targetGuid, uint8_t missType, uint32_t spellId)>;
    void setSpellMissCallback(SpellMissCallback cb) { spellMissCallback_ = std::move(cb); }
    /// The active player sending a text emote (0x006dd9e0): whether it is
    /// sent, refused, or refused with ERR_NOEMOTEWHILERUNNING.
    enum class TextEmoteGate : uint8_t { Send, Refuse, RefuseWhileMoving };
    using TextEmoteGateCallback = std::function<TextEmoteGate(uint32_t textEmoteId)>;
    void setTextEmoteGateCallback(TextEmoteGateCallback cb) { textEmoteGateCallback_ = std::move(cb); }

    // Spell cast animation callbacks - true=start cast/channel, false=finish/cancel
    // guid: caster (may be player or another unit), isChannel: channel vs regular cast
    // castType: DIRECTED (unit target), OMNI (self/no target), AREA (ground AoE)
    using SpellCastAnimCallback = std::function<void(uint64_t guid, bool start, bool isChannel,
                                                      SpellCastType castType)>;
    void setSpellCastAnimCallback(SpellCastAnimCallback cb) { spellCastAnimCallback_ = std::move(cb); }

    // Fired when the player's own spell cast fails (spellId of the failed spell).
    using SpellCastFailedCallback = std::function<void(uint32_t spellId)>;
    void setSpellCastFailedCallback(SpellCastFailedCallback cb) { spellCastFailedCallback_ = std::move(cb); }

    /// Another unit jumped (ReportedJump::Launch), came down from a jump or
    /// a long fall (ReportedJump::Land), or took off into flight or landed
    /// from it (TakeOff, FlightLand); see Entity::reportMoveFlags.
    using UnitJumpCallback = std::function<void(uint64_t guid, ReportedJump jump)>;
    void setUnitJumpCallback(UnitJumpCallback cb) { unitJumpCallback_ = std::move(cb); }

    /// A monster move that takes a unit into or out of a vehicle's seat is
    /// held while the vehicle plays the seat's enter or exit animation
    /// (0x0073f590 -> 0x0074c040): asked with the unit, the transport the move
    /// takes it to and the seat; true holds it, and releaseVehicleMove plays
    /// it out (0x00748230 -> 0x00747990).
    using VehicleMoveHoldCallback = std::function<bool(uint64_t mover, uint64_t transport, uint8_t seat)>;
    /// SMSG_OVERRIDE_LIGHT (0x00526530): the area light, its override (0 to
    /// fade the override back out) and the transition in milliseconds.
    using OverrideLightCallback = std::function<void(uint32_t areaLight, uint32_t overrideLight, uint32_t ms)>;
    /// The placed fall queued for the player (0x006eccf0, event 9).
    using PlacedFallCallback = std::function<void()>;
    /// What the cursor holds is put down (0x005194c0), as the map changes.
    void setCursorDropCallback(std::function<void()> cb) { cursorDropCallback_ = std::move(cb); }
    void dropCursor() const {
        if (cursorDropCallback_) cursorDropCallback_();
    }
    void setPlacedFallCallback(PlacedFallCallback cb) { placedFallCallback_ = std::move(cb); }
    PlacedFallCallback& placedFallCallbackRef() { return placedFallCallback_; }
    /// The active mover's fall is over (0x006e9980 -> 0x00988490): a spline
    /// takes it.
    void setFallEndsCallback(PlacedFallCallback cb) { fallEndsCallback_ = std::move(cb); }
    PlacedFallCallback& fallEndsCallbackRef() { return fallEndsCallback_; }
    /// A vehicle unit went away (0x007576e0): its riders let go of it.
    void vehicleGone(uint64_t vehicleGuid);
    /// The camera's unit taken off its transport: the camera lets go of the
    /// transport's frame (0x00604a70(0, 0)), with the transport it held.
    using CameraTransportClearedCallback = std::function<void(uint64_t transportGuid)>;
    void setCameraTransportClearedCallback(CameraTransportClearedCallback cb) {
        cameraTransportClearedCallback_ = std::move(cb);
    }
    void setOverrideLightCallback(OverrideLightCallback cb) { overrideLightCallback_ = std::move(cb); }
    void setVehicleMoveHoldCallback(VehicleMoveHoldCallback cb) { vehicleMoveHoldCallback_ = std::move(cb); }
    [[nodiscard]] const VehicleMoveHoldCallback& vehicleMoveHoldCallback() const { return vehicleMoveHoldCallback_; }
    /// A unit's packet has put it into a seat, out of one or into another.
    void setVehicleSeatMovedCallback(std::function<void(uint64_t)> cb) { vehicleSeatMovedCallback_ = std::move(cb); }
    void vehicleSeatMoved(uint64_t guid) const {
        if (vehicleSeatMovedCallback_) vehicleSeatMovedCallback_(guid);
    }
    /// A party member's stats name another vehicle seat (0x006cf740, flag
    /// 0x80000): its seat events from the seat record alone (0x00749fb0).
    void setPartySeatMovedCallback(std::function<void(uint64_t, uint32_t)> cb) {
        partySeatMovedCallback_ = std::move(cb);
    }
    void partySeatMoved(uint64_t guid, uint32_t seatId) const {
        if (partySeatMovedCallback_) partySeatMovedCallback_(guid, seatId);
    }
    void releaseVehicleMove(uint64_t mover);

    // Unit move-flags callback: fired on every MSG_MOVE_* for other players with the raw flags field.
    // Drives Walk(4) vs Run(5) selection and swim state initialization from heartbeat packets.
    /// A unit's movement flags changed.
    ///
    /// `mask` says which flags this update actually speaks about, because most
    /// of the opcodes that reach here speak about one. A full movement block
    /// is authoritative and passes ~0u; SMSG_SPLINE_MOVE_START_SWIM knows only
    /// about swimming and passes SWIMMING, so it cannot take the flying
    /// animation off a creature that is doing both.
    using UnitMoveFlagsCallback =
        std::function<void(uint64_t guid, uint32_t moveFlags, uint32_t mask)>;
    void setUnitMoveFlagsCallback(UnitMoveFlagsCallback cb) { unitMoveFlagsCallback_ = std::move(cb); }

    /// A melee hit the victim bleeds from (0x00755e40 -> 0x00755380): who was
    /// hit, by whom, and whether the blow crushed (HITINFO 0x8000).
    using BloodSpurtCallback = std::function<void(uint64_t victimGuid, uint64_t attackerGuid, bool crushing)>;
    void setBloodSpurtCallback(BloodSpurtCallback cb) { bloodSpurtCallback_ = std::move(cb); }
    auto& bloodSpurtCallbackRef() { return bloodSpurtCallback_; }

    /// The models the client puts on a unit of itself (0x006f9260's table at 0x00ada764).
    enum class UnitEffect : uint8_t { LevelUp, Reputation, Achievement, MountPoof };
    using UnitEffectCallback = std::function<void(uint64_t guid, UnitEffect effect)>;
    void setUnitEffectCallback(UnitEffectCallback cb) { unitEffectCallback_ = std::move(cb); }
    void playUnitEffect(uint64_t guid, UnitEffect effect) {
        if (unitEffectCallback_) unitEffectCallback_(guid, effect);
    }

    /// A unit's lines: of a click (0x0072a680), of a window opening with it and of
    /// its closing (0x00720860).
    enum class NpcLine : uint8_t { Click, Hello, Farewell };
    using NpcLineCallback = std::function<void(uint64_t guid, NpcLine line, const glm::vec3& position)>;
    void setNpcLineCallback(NpcLineCallback cb) { npcLineCallback_ = std::move(cb); }
    /// 0x0072a680: a click at a unit has it say something, where both regard each
    /// other as neutral or better.
    void clickVoice(uint64_t guid);

    // XP tracking
    uint32_t getPlayerXp() const { return playerXp_; }
    uint32_t getPlayerNextLevelXp() const { return playerNextLevelXp_; }
    uint32_t getPlayerRestedXp() const { return playerRestedXp_; }
    bool isPlayerResting() const { return isResting_; }
    uint32_t getPlayerLevel() const { return serverPlayerLevel_; }
    /// The level the realm says this character stops gaining experience at - a
    /// field the realm sends, not a constant this client gets to pick. Zero when no
    /// layout names it, which is every layout before this one was read off a
    /// serializer; callers then have to decide for themselves what "no cap" means.
    uint32_t getPlayerMaxLevel() const;
    const std::vector<uint32_t>& getPlayerExploredZoneMasks() const { return playerExploredZones_; }
    bool hasPlayerExploredZoneMasks() const { return hasPlayerExploredZones_; }
    static uint32_t killXp(uint32_t playerLevel, uint32_t victimLevel);

    // Server game time, in HOURS since midnight (0.0-24.0).
    //
    // The unit is stated because four things disagreed about it: the wire
    // format is a packed bitfield, the sky divided by 86400 as though it were
    // seconds, GetGameTime split it as hours, and SMSG_SERVERTIME wrote a unix
    // timestamp into the same field.
    //
    // Run on from the server's time at the server's speed, as the client's
    // clock does (0x0076cff0); see game_clock.hpp.
    float getGameTime() const {
        if (gameTime_ < 0.0f) return gameTime_;
        const double elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - gameTimeSetAt_).count();
        return advanceGameClockHours(gameTime_, elapsed, timeSpeed_);
    }
    float getTimeSpeed() const { return timeSpeed_; }

    /// 0x00809000 for the player's spell (SpellHandler::playerCooldown):
    /// start and length in milliseconds of GetTime()'s clock.
    spell_history::History::Cooldown playerSpellCooldown(uint32_t spellId) const;
    /// The same of the pet's history (0x00809000 with 1).
    spell_history::History::Cooldown petSpellCooldown(uint32_t spellId) const;
    /// 0x00809030: an item's, its use spell's as cast from it.
    spell_history::History::Cooldown itemCooldown(uint32_t itemId) const;
    /// 0x005a86b0 -> 0x008090c0 for an item without a use spell of its own:
    /// the copy the player wears (0x00754a20 with 0xa1, then 0x81 - the
    /// equipment slots, one whose spell is there first), or the one with
    /// `guid`, and the spell 0x00707c60 finds on it - the first of its
    /// enchantments that is used (SpellItemEnchantment type 7), 0 for none
    /// or with the item's record not cached. Nothing when none is worn.
    std::optional<uint32_t> wornItemEnchantUseSpell(uint32_t itemId, uint64_t guid = 0) const;
    /// 0x00707c60(0) past the item's own use spell, on the copy `guid` of
    /// `itemId`: its first enchantment of type 7's spell; 0 for none, or
    /// with the item's record not cached.
    uint32_t itemCopyEnchantUseSpell(uint32_t itemId, uint64_t guid) const;
    /// 0x00708c20's arena test before 0x006dc3f0: on an arena map, the copy
    /// `guid` of `item` may not be used (ERR_CANT_USE_ITEM_IN_ARENA, 0xaa).
    bool itemRefusedInArena(const ItemQueryResponseData& item, uint64_t guid) const;
    /// 0x00807980: a spell's cooldown as cast from the item `itemId`.
    spell_history::History::Cooldown itemSpellCooldown(uint32_t spellId, uint32_t itemId) const;

    // Weather state (updated by SMSG_WEATHER)
    // weatherType: the Weather.dbc row id (the server's WeatherState)
    uint32_t getWeatherType() const { return weatherType_; }
    float getWeatherIntensity() const { return weatherIntensity_; }
    /// SMSG_WEATHER's last byte: cut straight to the new weather (0x007846a0).
    bool isWeatherAbrupt() const { return weatherAbrupt_; }
    /// Counts SMSG_WEATHER packets, so a repeat of the same weather is seen.
    uint32_t getWeatherSerial() const { return weatherSerial_; }
    bool isRaining() const { return weatherType_ == 1 && weatherIntensity_ > 0.05f; }
    bool isSnowing() const { return weatherType_ == 2 && weatherIntensity_ > 0.05f; }
    uint32_t getOverrideLightId() const { return overrideLightId_; }
    uint32_t getOverrideLightTransMs() const { return overrideLightTransMs_; }

    // Player skills
    const std::unordered_map<uint32_t, PlayerSkill>& getPlayerSkills() const { return playerSkills_; }
    /// The skill-point purchase (SkillUps): what a skill's row in the
    /// skills window says about it - GetSkillLineInfo's numTempPoints,
    /// stepCost, rankCost, minLevel and skillCostType (0x005cde20).
    struct SkillPurchaseInfo {
        uint32_t pending = 0;
        uint32_t stepCost = 0;   ///< 0: none for sale
        uint32_t rankCost = 0;   ///< 0: none
        uint32_t minLevel = 0;
        uint32_t costType = 0;   ///< SkillCostIndex + 1
        bool heldAtOne = false;  ///< the race/class row's 0x400
        /// May be unlearned (0x005cde20): a step taken and the row's 0x20.
        bool abandonable = false;
    };
    SkillPurchaseInfo getSkillPurchaseInfo(uint32_t skillId);
    /// 0x00812410 for the player's race and class: the skill line a spell is
    /// listed under, 0 for none.
    uint32_t spellSkillLine(uint32_t spellId);
    /// The skill's SkillRaceClassInfo row for this race and class, the
    /// tables read first (0x00810ed0).
    const SkillUps::RaceClassInfo* skillRaceClassInfo(uint32_t skillId);
    /// Whether the skill is on the skills tab (SkillUps::listed). Every one is
    /// before WotLK, whose tables were not looked into, and where the table
    /// cannot be read.
    bool skillListed(uint32_t skillId);
    /// The player's skill points, PLAYER_CHARACTER_POINTS2 (0x005cd970(1)).
    uint32_t getSkillPoints() const;
    /// GetAdjustedSkillPoints (0x005ce540): the points less those pending.
    int32_t getAdjustedSkillPoints() const;
    void addSkillUp(uint32_t skillId);
    void removeSkillUp(uint32_t skillId);
    void acceptSkillUps();
    void cancelSkillUps();
    void buySkillTier(uint32_t skillId);
    const std::string& getSkillName(uint32_t skillId) const;
    /// The heading a skill is filed under, and that heading's name and place.
    /// Zero and empty for a skill the file does not categorise.
    const std::string& getSkillCategoryName(uint32_t categoryId) const;
    uint32_t getSkillCategorySortIndex(uint32_t categoryId) const;
    bool isSkillCategoryCollapsed(uint32_t categoryId) const {
        return collapsedSkillCategories_.count(categoryId) > 0;
    }
    void setSkillCategoryCollapsed(uint32_t categoryId, bool collapsed);
    uint32_t getSkillCategory(uint32_t skillId) const;
    bool isProfessionSpell(uint32_t spellId) const;

    // World entry callback (online mode - triggered when entering world)
    // Parameters: mapId, x, y, z (canonical WoW coords), isInitialEntry=true on first login or reconnect
    using WorldEntryCallback = std::function<void(uint32_t mapId, float x, float y, float z, bool isInitialEntry)>;
    void setWorldEntryCallback(WorldEntryCallback cb) { worldEntryCallback_ = std::move(cb); }
    /// Whether a world the callback was told of is still to be read in: what came behind it
    /// waits for it (processQueuedIncomingPackets).
    void setWorldEntryPendingQuery(std::function<bool()> query) { worldEntryPending_ = std::move(query); }

    // Knockback callback: called when server sends SMSG_MOVE_KNOCK_BACK for the player.
    // Parameters: vcos, vsin (2D direction vector in server/wire coord space - the
    //   server→canonical→render swaps cancel, so the consumer can use them directly
    //   in render space, see CameraController::applyKnockBack),
    //   hspeed, vspeed (raw from packet; vspeed is negative when the server intends
    //   an upward launch - negate before applying as initial Y velocity).
    /// The active mover's forward/back move stopped, its keys as they are
    /// (0x0071ae10 -> 0x006ecde0, MSG_MOVE_STOP).
    using MoverStopCallback = std::function<void()>;
    void setMoverStopCallback(MoverStopCallback cb) { moverStopCallback_ = std::move(cb); }
    void stopMover() {
        if (moverStopCallback_) moverStopCallback_();
    }
    using KnockBackCallback = std::function<void(float vcos, float vsin, float hspeed, float vspeed)>;
    void setKnockBackCallback(KnockBackCallback cb) { knockBackCallback_ = std::move(cb); }
    // An event of the player's own movement as the client handles it for the
    // unit it moves (0x00741xxx): the opcode, and the movement flags and
    // whether it had been launched (a jump's vertical speed) before it.
    using MoverEventCallback = std::function<void(Opcode op, uint32_t flagsBefore, bool launchedBefore)>;
    void setMoverEventCallback(MoverEventCallback cb) { moverEventCallback_ = std::move(cb); }

    // SMSG_CAMERA_SHAKE: its SpellEffectCameraShakes and SoundEntries ids.
    using CameraShakeCallback = std::function<void(uint32_t spellEffectCameraShakesId, uint32_t soundId)>;
    void setCameraShakeCallback(CameraShakeCallback cb) { cameraShakeCallback_ = std::move(cb); }

    // A SoundEntries sound the client plays at the player itself, as the form
    // field's handler does on leaving a form (0x006da130).
    using PlayerSoundCallback = std::function<void(uint32_t soundId)>;
    void setPlayerSoundCallback(PlayerSoundCallback cb) { playerSoundCallback_ = std::move(cb); }

    // Auto-follow callback: pass render-space position pointer to start, nullptr to cancel.

    // Unstuck callback (resets player Z to floor height)
    using UnstuckCallback = std::function<void()>;
    void setUnstuckCallback(UnstuckCallback cb) { unstuckCallback_ = std::move(cb); }
    void unstuck();
    void setUnstuckGyCallback(UnstuckCallback cb) { unstuckGyCallback_ = std::move(cb); }
    void unstuckGy();
    void setUnstuckHearthCallback(UnstuckCallback cb) { unstuckHearthCallback_ = std::move(cb); }
    void unstuckHearth();
    using BindPointCallback = std::function<void(uint32_t mapId, float x, float y, float z)>;
    void setBindPointCallback(BindPointCallback cb) { bindPointCallback_ = std::move(cb); }

    // Called when the player starts casting Hearthstone so terrain at the bind
    // point can be pre-loaded during the cast time.
    // Parameters: mapId and canonical (x, y, z) of the bind location.
    using HearthstonePreloadCallback = std::function<void(uint32_t mapId, float x, float y, float z)>;
    void setHearthstonePreloadCallback(HearthstonePreloadCallback cb) { hearthstonePreloadCallback_ = std::move(cb); }

    // Creature spawn callback (online mode - triggered when creature enters view)
    // Parameters: guid, displayId, x, y, z (canonical), orientation, scale (OBJECT_FIELD_SCALE_X)
    using CreatureSpawnCallback = std::function<void(uint64_t guid, uint32_t displayId, float x, float y, float z, float orientation, float scale)>;
    void setCreatureSpawnCallback(CreatureSpawnCallback cb) { creatureSpawnCallback_ = std::move(cb); }

    // Creature despawn callback (online mode - triggered when creature leaves view)
    using CreatureDespawnCallback = std::function<void(uint64_t guid)>;
    void setCreatureDespawnCallback(CreatureDespawnCallback cb) { creatureDespawnCallback_ = std::move(cb); }

    // Player spawn callback (online mode - triggered when a player enters view).
    // Players need appearance data so the renderer can build the right body/hair textures.
    using PlayerSpawnCallback = std::function<void(uint64_t guid,
                                                   uint32_t displayId,
                                                   uint8_t raceId,
                                                   uint8_t genderId,
                                                   uint32_t appearanceBytes,
                                                   uint8_t facialFeatures,
                                                   float x, float y, float z, float orientation)>;
    void setPlayerSpawnCallback(PlayerSpawnCallback cb) { playerSpawnCallback_ = std::move(cb); }

    using PlayerDespawnCallback = std::function<void(uint64_t guid)>;
    void setPlayerDespawnCallback(PlayerDespawnCallback cb) { playerDespawnCallback_ = std::move(cb); }

    // Online player equipment visuals callback.
    // Sends a best-effort view of equipped items for players in view using ItemDisplayInfo IDs.
    // Arrays are indexed by EquipSlot (0..18). Values are 0 when unknown/unavailable.
    using PlayerEquipmentCallback = std::function<void(uint64_t guid,
                                                      const std::array<uint32_t, 19>& displayInfoIds,
                                                      const std::array<uint8_t, 19>& inventoryTypes)>;
    void setPlayerEquipmentCallback(PlayerEquipmentCallback cb) { playerEquipmentCallback_ = std::move(cb); }

    /// The look of a unit drawn as a player character (SMSG_MIRRORIMAGE_DATA,
    /// game/mirror_image.hpp).
    using MirrorImageCallback = std::function<void(const MirrorImageLook& look)>;
    void setMirrorImageCallback(MirrorImageCallback cb) { mirrorImageCallback_ = std::move(cb); }

    /// A CORPSE object to draw, from its fields (0x00705670, 0x00705b20).
    /// Removed through the player despawn callback.
    using CorpseSpawnCallback = std::function<void(uint64_t guid, const CorpseLook& look,
                                                   float x, float y, float z, float orientation)>;
    void setCorpseSpawnCallback(CorpseSpawnCallback cb) { corpseSpawnCallback_ = std::move(cb); }
    /// A corpse's lootable bit changed (0x007061e0).
    using CorpseLootableCallback = std::function<void(uint64_t guid, bool lootable)>;
    void setCorpseLootableCallback(CorpseLootableCallback cb) { corpseLootableCallback_ = std::move(cb); }

    // GameObject spawn callback (online mode - triggered when gameobject enters view)
    // Parameters: guid, entry, displayId, x, y, z (canonical), orientation, scale (OBJECT_FIELD_SCALE_X)
    using GameObjectSpawnCallback = std::function<void(uint64_t guid, uint32_t entry, uint32_t displayId, float x, float y, float z, float orientation, float scale)>;
    void setGameObjectSpawnCallback(GameObjectSpawnCallback cb) { gameObjectSpawnCallback_ = std::move(cb); }

    // GameObject move callback (online mode - triggered when gameobject position updates)
    // Parameters: guid, x, y, z (canonical), orientation
    using GameObjectMoveCallback = std::function<void(uint64_t guid, float x, float y, float z, float orientation)>;
    void setGameObjectMoveCallback(GameObjectMoveCallback cb) { gameObjectMoveCallback_ = std::move(cb); }

    // GameObject metadata callback (triggered when a GAMEOBJECT_QUERY_RESPONSE is
    // cached). A game object's model is spawned from its display id, which arrives
    // before its type does, so anything that depends on the type - such as whether
    // the model should animate - has to be revisited when this fires.
    using GameObjectInfoCallback = std::function<void(uint32_t entry)>;
    void setGameObjectInfoCallback(GameObjectInfoCallback cb) { gameObjectInfoCallback_ = std::move(cb); }

    // GameObject despawn callback (online mode - triggered when gameobject leaves view)
    /// A game object's GAMEOBJECT_FLAGS changed (a destructible building's
    /// state, 0x0070e0d0).
    using GameObjectFlagsCallback = std::function<void(uint64_t guid)>;
    void setGameObjectFlagsCallback(GameObjectFlagsCallback cb) { gameObjectFlagsCallback_ = std::move(cb); }
    auto& gameObjectFlagsCallbackRef() { return gameObjectFlagsCallback_; }
    using GameObjectDespawnCallback = std::function<void(uint64_t guid)>;
    void setGameObjectDespawnCallback(GameObjectDespawnCallback cb) { gameObjectDespawnCallback_ = std::move(cb); }
    /// The server took a game object away (SMSG_DESTROY_OBJECT 0x004d7610,
    /// out of range 0x004d7230), which the client keeps while an animation
    /// holds it. Without one, the despawn callback.
    void setGameObjectDestroyCallback(GameObjectDespawnCallback cb) { gameObjectDestroyCallback_ = std::move(cb); }

    /// A dynamic object come into view (DynamicObject_C, 0x00705230): its
    /// DYNAMICOBJECT_SPELLID, CASTER and CASTTIME (the cast, 0x00804cc0),
    /// BYTES' low byte (its type), RADIUS and OBJECT_FIELD_SCALE_X, where it
    /// is (canonical) and its facing, and the transport it rides, 0 for
    /// none or one not yet known (0x004f4230).
    using DynamicObjectSpawnCallback =
        std::function<void(uint64_t guid, uint32_t spellId, uint64_t caster, uint32_t castTime, uint8_t type,
                           float radius, float scale, float x, float y, float z, float orientation,
                           uint64_t transportGuid)>;
    void setDynamicObjectSpawnCallback(DynamicObjectSpawnCallback cb) { dynamicObjectSpawnCallback_ = std::move(cb); }
    /// A dynamic object gone: `destroyed` by SMSG_DESTROY_OBJECT (0x004d7610
    /// passes 1 to 0x00704a70), else out of range or the world unloaded.
    using DynamicObjectDespawnCallback = std::function<void(uint64_t guid, bool destroyed)>;
    void setDynamicObjectDespawnCallback(DynamicObjectDespawnCallback cb) {
        dynamicObjectDespawnCallback_ = std::move(cb);
    }

    /// A custom animation the server plays on a game object: the client's
    /// animation state for it (go_interaction_anim.hpp), Custom0..3 from
    /// SMSG_GAMEOBJECT_CUSTOM_ANIM (0x0070be90) and Despawn from
    /// SMSG_GAMEOBJECT_DESPAWN_ANIM (0x0070bef0).
    using GameObjectCustomAnimCallback = std::function<void(uint64_t guid, uint8_t animState)>;
    void setGameObjectCustomAnimCallback(GameObjectCustomAnimCallback cb) { gameObjectCustomAnimCallback_ = std::move(cb); }

    // GameObject state change callback (triggered when GAMEOBJECT_BYTES_1 updates - state byte changes)
    // goState: 0=READY(closed), 1=OPEN, 2=DESTROYED
    using GameObjectStateCallback = std::function<void(uint64_t guid, uint8_t goState)>;
    void setGameObjectStateCallback(GameObjectStateCallback cb) { gameObjectStateCallback_ = std::move(cb); }

    /// A game object became the interaction object (open) or stopped being
    /// it: its type's OPEN (0x0051fce0 -> 0x0070bab0) or CLOSE (0x00512e60 ->
    /// 0x0070bac0).
    using GameObjectInteractionCallback = std::function<void(uint64_t guid, bool open)>;
    void setGameObjectInteractionCallback(GameObjectInteractionCallback cb) { gameObjectInteractionCallback_ = std::move(cb); }
    /// A game object's model box in its own frame, as the renderer has it:
    /// the model's bounds, or with `playingSequence` those of the animation it
    /// plays (0x00824f00/0x004f5e20, 0x008266b0/0x0082ced0). Nothing where no
    /// M2 model of it is loaded.
    using GameObjectBoundsCallback =
        std::function<std::optional<std::pair<glm::vec3, glm::vec3>>(uint64_t guid, bool playingSequence)>;
    void setGameObjectBoundsCallback(GameObjectBoundsCallback cb) { gameObjectBoundsCallback_ = std::move(cb); }

    // Faction hostility map (populated from FactionTemplate.dbc by Application)
    void setFactionHostileMap(std::unordered_map<uint32_t, bool> map) { factionHostileMap_ = std::move(map); }
    void setFactionFriendlyMap(std::unordered_map<uint32_t, bool> map) { factionFriendlyMap_ = std::move(map); }
    /// The templates whose faction the player has a standing with, by that
    /// standing's index in the server's list. See factionAtWarLive.
    void setFactionTemplateRepList(std::unordered_map<uint32_t, uint32_t> map) {
        factionTemplateRepList_ = std::move(map);
    }
    /// The templates that regard the player as an enemy from their own side
    /// of FactionTemplate (0x00715440 asked with the template first), for
    /// those whose faction carries no standing. See factionReactionToPlayer.
    void setFactionRegardsPlayerHostileMap(std::unordered_map<uint32_t, bool> map) {
        factionRegardsPlayerHostile_ = std::move(map);
    }
    /// How a faction template regards the player (0x0071f770 with the player
    /// as the other side), numbered as UnitReaction numbers it. For a faction
    /// the player has a standing with, that standing; otherwise 2 when the
    /// template names the player's side as an enemy, else 4. No template at
    /// all is neutral, as the client's 3 is.
    ///
    /// Asked from the template's side, and not the same as isHostileFaction,
    /// which is the player's side: Dalaran's fountain belongs to "Creature"
    /// (114), which counts the player among its enemies while the player has
    /// nothing against it.
    [[nodiscard]] int factionReactionToPlayer(uint32_t factionTemplateId) const;
    /// Whether a beneficial spell may be aimed at this faction.
    ///
    /// Not the negation of isHostileFaction: a faction can be neither, and most
    /// wildlife is. Unknown answers false, so a spell falls back to the caster
    /// rather than being sent at something the server will refuse.
    bool isFriendlyFaction(uint32_t factionTemplateId) const {
        if (const int atWar = factionAtWarLive(factionTemplateId); atWar >= 0) return atWar == 0;
        auto it = factionFriendlyMap_.find(factionTemplateId);
        return it != factionFriendlyMap_.end() ? it->second : false;
    }
    /// Re-judge every unit's hostility, after what it comes from - the
    /// player, the standings, the forced reactions - has changed. A unit's is
    /// worked out when it appears and kept.
    void refreshUnitHostility();
    /// How `asker` regards `unit` as the client works it out (0x007251c0,
    /// unit_reaction.hpp): 0 hated to 7 exalted, UnitReaction less one.
    [[nodiscard]] int unitReaction(const Entity& asker, const Entity& unit) const;
    /// How an NPC regards the player for what it sells (0x007279a0): 0 hated to
    /// 7 exalted; 3 for one that is not there or of a faction without standing.
    [[nodiscard]] int discountStanding(uint64_t npcGuid) const;
    /// unitReaction(a, b) and unitReaction(b, a), each side worked out once.
    [[nodiscard]] std::pair<int, int> unitReactionsBothWays(const Entity& a, const Entity& b) const;
    /// How a unit regards the player, numbered as UnitReaction numbers it:
    /// 1 hated to 8 exalted - unitReaction(unit, player) + 1.
    [[nodiscard]] int unitReactionToPlayer(const Unit& unit) const;
    /// How the player regards a unit - unitReaction(player, unit) + 1, what
    /// deciding to attack asks.
    [[nodiscard]] int playerReactionTo(const Unit& unit) const;
    /// The player regards the unit as hostile or worse (0x007251c0 1 or
    /// below): what Unit::isHostile keeps.
    [[nodiscard]] bool playerRegardsHostile(const Unit& unit) const;
    /// FactionTemplate.dbc, row by id, as 0x007251c0 reads it.
    void setFactionTemplates(std::unordered_map<uint32_t, reaction::FactionTemplate> rows) {
        factionTemplates_ = std::move(rows);
    }
    /// 0x00729740 for any two units by guid, `attacker` asking: what
    /// UnitCanAttack, the enemy target cycles and the last enemy target ask
    /// with the player attacking. False when either is not a unit here.
    [[nodiscard]] bool unitMayAttack(uint64_t attacker, uint64_t victim) const;
    /// 0x007293d0 (its last argument 0), `helper` asking: UnitCanAssist, the
    /// friendly player cycle and the last friendly target.
    [[nodiscard]] bool unitMayAssist(uint64_t helper, uint64_t unit) const;
    /// 0x00512a30: the player, the player's pet, a member of the player's
    /// party (0x0052d310) or raid (0x00573200), or a member's pet - a pet
    /// being a unit's UNIT_FIELD_CHARM, else its UNIT_FIELD_SUMMON.
    [[nodiscard]] bool isPlayerOrGroupUnit(uint64_t guid) const;
    /// 0x00729b30, `a` asking (reaction::sameSide): not one unit, neither
    /// charmed, of one faction group, and `a` may not attack `b`. False
    /// when either is not a unit here.
    [[nodiscard]] bool unitsCooperate(uint64_t a, uint64_t b) const;
    /// The same, with unitMayAttack(a, b) already in hand: it is the whole
    /// of the cost, and the names over heads ask it of every unit a frame
    /// just before they ask this.
    [[nodiscard]] bool unitsCooperate(uint64_t a, uint64_t b, bool aMayAttackB) const;

    // Creature move callback (online mode - triggered by SMSG_MONSTER_MOVE)
    // Parameters: guid, x, y, z (canonical), duration_ms (0 = instant)
    using CreatureMoveCallback = std::function<void(uint64_t guid, float x, float y, float z, uint32_t durationMs)>;
    void setCreatureMoveCallback(CreatureMoveCallback cb) { creatureMoveCallback_ = std::move(cb); }

    // Transport move callback (online mode - triggered when transport position updates)
    // Parameters: guid, x, y, z (canonical), orientation
    using TransportMoveCallback = std::function<void(uint64_t guid, float x, float y, float z, float orientation)>;
    void setTransportMoveCallback(TransportMoveCallback cb) { transportMoveCallback_ = std::move(cb); }

    // Transport spawn callback (online mode - triggered when transport GameObject is first detected)
    // Parameters: guid, entry, displayId, x, y, z (canonical), orientation
    using TransportSpawnCallback = std::function<void(uint64_t guid, uint32_t entry, uint32_t displayId, float x, float y, float z, float orientation)>;
    void setTransportSpawnCallback(TransportSpawnCallback cb) { transportSpawnCallback_ = std::move(cb); }

    // Notify that a transport has been spawned (called after WMO instance creation)
    void notifyTransportSpawned(uint64_t guid, uint32_t entry, uint32_t displayId, float x, float y, float z, float orientation) {
        if (transportSpawnCallback_) {
            transportSpawnCallback_(guid, entry, displayId, x, y, z, orientation);
        }
    }

    // Transport state for player-on-transport
    bool isOnTransport() const { return playerTransportGuid_ != 0; }
    uint64_t getPlayerTransportGuid() const { return playerTransportGuid_; }
    glm::vec3 getPlayerTransportOffset() const { return playerTransportOffset_; }

    // Check if a GUID is a known transport
    bool isTransportGuid(uint64_t guid) const { return entityController_->isTransportGuid(guid); }
    bool hasServerTransportUpdate(uint64_t guid) const { return entityController_->hasServerTransportUpdate(guid); }
    glm::vec3 getComposedWorldPosition();  // Compose transport transform * local offset
    TransportManager* getTransportManager() { return transportManager_.get(); }
    // Client-side transport board/disembark: onto the GO_FLAG_TRANSPORT object
    // whose floor is underfoot, off onto the world's ground (0x006ec7b0).
    void updateM2TransportBoarding(const glm::vec3& playerCanonical);
    void setPlayerOnTransport(uint64_t transportGuid, const glm::vec3& localOffset) {
        // Validate transport is registered before attaching player
        // (defer if transport not yet registered to prevent desyncs)
        if (transportGuid != 0 && !isTransportGuid(transportGuid)) {
            // Said, rather than dropped in silence.
            //
            // This is the one decision between the server saying the player
            // has boarded and the client agreeing, and taking it means the
            // player stands still while the transport leaves without them -
            // with nothing logged, nothing raised, and no retry. If the
            // zeppelin sails off and the player does not, this line is the
            // first place to look.
            static uint64_t saidFor = 0;
            if (saidFor != transportGuid) {
                saidFor = transportGuid;
                LOG_WARNING("Transport attach refused: guid=0x", std::hex,
                            transportGuid, std::dec,
                            " is not a registered transport yet - the player "
                            "will not move with it");
            }
            return;  // Transport not yet registered; skip attachment
        }
        playerTransportGuid_ = transportGuid;
        playerTransportOffset_ = localOffset;
        playerTransportStickyGuid_ = transportGuid;
        playerTransportStickyTimer_ = 8.0f;
        movementInfo.transportGuid = transportGuid;
        sayTransportInMovement();
    }
    void setPlayerTransportOffset(const glm::vec3& offset) {
        playerTransportOffset_ = offset;
    }
    void clearPlayerTransport() {
        if (playerTransportGuid_ != 0) {
            playerTransportStickyGuid_ = playerTransportGuid_;
            playerTransportStickyTimer_ = std::max(playerTransportStickyTimer_, 1.5f);
        }
        playerTransportGuid_ = 0;
        playerTransportOffset_ = glm::vec3(0.0f);
        movementInfo.transportGuid = 0;
        sayTransportInMovement();
    }
    /// The player's movement's flag 0x200 and place on its transport, with the
    /// transport (0x006ec400), not with the movement's next packet.
    void sayTransportInMovement();
    // Preserve an authoritative on-deck offset while a continent transfer tears
    // down the origin map's transport and constructs its destination instance.
    void beginPlayerTransportWorldTransfer(uint32_t destinationMapId,
                                           const glm::vec3& wireOffset);
    /// SMSG_TRANSFER_PENDING named transport `entry` leaving map `fromMap`,
    /// the one the player rides (0x0040ad50): its taxi path is the crossing
    /// the next loading screen draws. Entry 0 clears it.
    void armLoadingScreenCrossing(uint32_t entry, uint32_t fromMap);
    /// The same for a passenger moved along a route that stays on one map
    /// (MSG_MOVE_TELEPORT with the transport in it): the transport of entry
    /// `entry` the player is now on, and where they were (wire X and Y) -
    /// 0x007134a0 shows the transport's screen (0x0040ae30) when its leg
    /// changes under the player.
    void armTransportLegCrossing(uint32_t entry, uint32_t mapId, const glm::vec2& leftFromWire);
    struct LoadingScreenCrossing {
        uint32_t taxiPathId = 0;
        uint32_t fromMapId = 0;
        std::optional<glm::vec2> leftFromWire;  ///< the leg left, for a one-map route
    };
    /// The crossing armed for the loading screen, once.
    std::optional<LoadingScreenCrossing> takeLoadingScreenCrossing() {
        auto c = loadingScreenCrossing_;
        loadingScreenCrossing_.reset();
        return c;
    }
    bool hasPendingPlayerTransportWorldTransfer() const {
        return pendingPlayerTransportTransfer_;
    }
    /// The server has the player on a transport whose model is not here yet (a login on a ship):
    /// kept on it by its guid (0x004f4460 asks for the object, not for its model), the offset as the
    /// wire has it, until it is registered (completePlayerTransportWorldTransfer).
    void awaitPlayerTransport(uint64_t transportGuid, const glm::vec3& wireOffset, float facingOnIt);
    /// The player is on no transport any more: none is waited for.
    void forgetPendingPlayerTransport();
    /// The one waited for, by its guid or - on another map - by its entry.
    bool awaitsTransport(uint64_t guid, uint32_t entry) const {
        return pendingPlayerTransportTransfer_ &&
               (guid == pendingPlayerTransportGuid_ ||
                (pendingPlayerTransportEntry_ != 0 && entry == pendingPlayerTransportEntry_));
    }
    /// The transport a continent transfer carries the player on, and the
    /// offset SMSG_NEW_WORLD gave on it as the wire has it - what the player's
    /// movement says until the transport is known on the new map.
    uint64_t pendingPlayerTransportGuid() const { return pendingPlayerTransportGuid_; }
    /// Once, after a transfer on a transport has put the player back on it:
    /// the first ride on the new map places the rider afresh.
    bool takeTransportTransferArrival() { return std::exchange(transportTransferArrived_, false); }
    /// A same-map move on the transport (a leg change on a one-map route,
    /// rebuilt as a world load): the rider is placed afresh on the deck too.
    void markTransportArrival() { transportTransferArrived_ = true; }
    const glm::vec3& pendingPlayerTransportWireOffset() const { return pendingPlayerTransportOffset_; }
    bool completePlayerTransportWorldTransfer(uint64_t transportGuid,
                                              glm::vec3& worldPosition);

    // Player GUID
    uint64_t getPlayerGuid() const { return playerGuid; }

    // Look up class/race for a player GUID from name query cache. Returns 0 if unknown.
    uint8_t lookupPlayerClass(uint64_t guid) const {
        return entityController_->lookupPlayerClass(guid);
    }
    uint8_t lookupPlayerRace(uint64_t guid) const {
        return entityController_->lookupPlayerRace(guid);
    }
    uint8_t lookupPlayerGender(uint64_t guid) const {
        return entityController_->lookupPlayerGender(guid);
    }

    // Look up a display name for any guid: checks playerNameCache then entity manager.
    // Returns empty string if unknown. Used by chat display to resolve names at render time.
    /// A unit's name as the client gives it (0x0072a000): a Mirror Image's
    /// (aura 279) is its caster's.
    std::string shownUnitName(const Unit& unit);
    /// The caster of the unit's aura 279, 0 for none (0x0072a000).
    uint64_t getCloneCasterGuid(const Unit& unit) const;
    const std::string& lookupName(uint64_t guid) const {
        return entityController_->lookupName(guid);
    }
    /// The realm a name query gave for a player of another server, else empty.
    const std::string& getCachedPlayerRealm(uint64_t guid) const {
        return entityController_->getCachedPlayerRealm(guid);
    }

    uint8_t getPlayerClass() const {
        const Character* ch = getActiveCharacter();
        return ch ? static_cast<uint8_t>(ch->characterClass) : 0;
    }
    uint8_t getPlayerRace() const {
        const Character* ch = getActiveCharacter();
        return ch ? static_cast<uint8_t>(ch->race) : 0;
    }
    // Horde races: Orc, Undead, Tauren, Troll, Goblin, Blood Elf. Everything
    // else (including an unknown/zero race) defaults to Alliance.
    bool isPlayerAlliance() const {
        switch (static_cast<Race>(getPlayerRace())) {
            case Race::ORC: case Race::UNDEAD: case Race::TAUREN:
            case Race::TROLL: case Race::GOBLIN: case Race::BLOOD_ELF:
                return false;
            default:
                return true;
        }
    }
    void setPlayerGuid(uint64_t guid) { playerGuid = guid; }

    // Player death state
    bool isPlayerDead() const { return playerDead_; }
    bool isPlayerGhost() const { return releasedSpirit_; }
    bool showDeathDialog() const { return playerDead_ && !releasedSpirit_; }
    /// What GetReleaseTimeRemaining answers: a countdown in seconds, -1 for
    /// "nothing will force a release", or nought for "nothing has decided yet".
    /// The reference's UIParent shows the death popup on `> 0 or == -1`, so
    /// nought is the one answer that shows no popup at all.
    int32_t releaseTimeRemainingSec() const;
    /// Re-decide that, which is what the reference does at the death and at
    /// nothing else: see GameHandler::decideReleaseTimer in the .cpp for what
    /// it reads. This runs wherever this client notices the player becoming
    /// dead, and the state it writes survives a resurrect exactly as the
    /// original's does - the interface only ever asks it while dead.
    void decideReleaseTimer();
    /// The graveyard a release would send the player to, in canonical space.
    /// False when the server has not named one, or has withdrawn it.
    bool getDeathReleaseLocation(uint32_t& mapId, glm::vec3& canonical) const {
        if (!deathReleaseValid_) return false;
        mapId = deathReleaseMapId_;
        canonical = deathReleaseCanonical_;
        return true;
    }
    bool showResurrectDialog() const { return resurrectRequestPending_; }
    /// True when this client can pick its own body back up: either the realm has
    /// put a self-resurrect spell on it - a soulstone, which arrives as
    /// PLAYER_SELF_RES_SPELL and is announced by nothing else - or
    /// SMSG_PRE_RESURRECT said a Reincarnation / Twisting Nether is ready.
    bool canSelfRes() const { return selfResAvailable_ || getSelfResSpellId() != 0; }
    /// The spell the realm would resurrect this client with, 0 for none.
    uint32_t getSelfResSpellId() const;
    /** Send CMSG_SELF_RES to use Reincarnation / Twisting Nether. */
    void useSelfRes();
    const std::string& getResurrectCasterName() const { return resurrectCasterName_; }
    bool showTalentWipeConfirmDialog() const;
    uint32_t getTalentWipeCost() const;
    void confirmTalentWipe();
    void cancelTalentWipe();
    // Pet talent respec confirm
    bool showPetUnlearnDialog() const;
    uint32_t getPetUnlearnCost() const;
    void confirmPetUnlearn();
    void cancelPetUnlearn();

    // Barber shop
    bool isBarberShopOpen() const { return barberShopOpen_; }
    /// 0x0052e9f0: the window's end, and the player stands up out of the chair.
    void closeBarberShop(bool standUp = true);
    /// Whether the chair was left with the window open: its choices are to be
    /// put back. Once.
    [[nodiscard]] bool takeBarberLeft() { return std::exchange(barberLeft_, false); }
    void sendAlterAppearance(uint32_t hairStyleEntry, uint32_t hairColor,
                             uint32_t facialHairEntry, uint32_t skinColorEntry);

    /// The instance's difficulty (0xbd0894), from 0: SMSG_INSTANCE_DIFFICULTY's
    /// and nothing else's.
    uint32_t getInstanceDifficulty() const;
    /// GetDungeonDifficulty's two answers (0x00515790): the dungeon difficulty
    /// in force - the party's in a party, the player's own otherwise - and the
    /// player's own, both from 0.
    std::pair<uint32_t, uint32_t> getDungeonDifficulty() const;
    /// SetDungeonDifficulty (0x00526050): kept and asked for, `difficulty`
    /// from 0. False where a party's member who does not lead it is refused.
    bool setDungeonDifficulty(uint32_t difficulty);
    bool setRaidDifficulty(uint32_t difficulty);
    /// What GetInstanceInfo answers (0x0051a8c0): the map's name and
    /// InstanceType, the instance's difficulty and its MapDifficulty.dbc row's
    /// name and size, the player's difficulty and whether the map is dynamic.
    /// `known` is false where Map.dbc has no row for the map.
    struct InstanceInfo {
        bool known = false;
        std::string name;
        std::string type = "none";
        uint32_t difficulty = 0;  ///< from 0
        std::string difficultyName;
        uint32_t maxPlayers = 0;
        uint32_t playerDifficulty = 0;
        bool dynamic = false;
    };
    InstanceInfo getInstanceInfo() const;
    /// GetRaidDifficulty's two answers (0x00515810): the raid difficulty in
    /// force - the group's in a group, the player's own out of one - and the
    /// player's own, both from 0.
    std::pair<uint32_t, uint32_t> getRaidDifficulty() const;
    /// The raid difficulty spells are swapped by (0x00519680).
    uint32_t raidDifficultyInForce() const;

    /// The bind-or-leave prompt raised on entering an instance in progress.
    /// False when nothing is pending, in which case the out-params are
    /// untouched.
    bool getInstanceLockPrompt(float& secondsLeft, bool& previouslySaved,
                               uint32_t& completedMask) const;
    void respondInstanceLock(bool accept);
    bool isInInstance() const;
    /// The current map can switch between normal and heroic (Map.dbc Flags
    /// 0x100; GetInstanceInfo's isDynamicInstance, 0x0051a8c0).
    bool isDynamicDifficultyMap() const;
    /// Whether a DUNGEON_DIFFICULTY game object (type 31) for map `mapId` and
    /// difficulty `difficulty` (its template's data0/data1) is shown now
    /// (0x00710a50; difficulty_change::difficultyObjectShown).
    bool difficultyObjectShown(uint32_t mapId, uint32_t difficulty) const;
    /// What difficultyObjectShown depends on that changes during play, as one
    /// number: a change means the shown ones must be asked again.
    uint64_t difficultyObjectsKey() const;
    /// 0x0052cbc0: the player leads a raid group on such a map.
    bool canChangePlayerDifficulty() const;
    /// 0xbd1984: a difficulty change's cooldown still runs.
    bool isPlayerDifficultyCoolingDown() const;
    /// 0x0052d8d0: CMSG_CHANGEPLAYER_DIFFICULTY with the difficulty, or the
    /// cooldown's error while it runs.
    void changePlayerDifficulty(uint32_t difficulty);
    /// CMSG_CHANGEPLAYER_DIFFICULTY with the difficulty and nothing asked
    /// first - the console's changePlayerDifficulty (0x0052d060).
    void sendChangePlayerDifficulty(uint32_t difficulty);

    /** Seconds remaining on the PvP corpse-reclaim delay, or 0 if the reclaim is available now. */
    float getCorpseReclaimDelaySec() const;
    /** Corpse position in canonical WoW coords (X=north, Y=west).
     *  Returns false if no corpse data or on a different map. */
    bool getCorpseCanonicalPos(float& outX, float& outY) const {
        if (!corpsePositionValid_ || currentMapId_ != corpseMapId_) return false;
        const glm::vec3 corpse = corpseServerPos();
        outX = corpse.y;  // server Y = canonical X (north)
        outY = corpse.x;  // server X = canonical Y (west)
        return true;
    }
    /// The same wherever the player is: its map (0x00bd0818) and its place
    /// there, canonical. False without a corpse.
    bool getCorpsePlace(uint32_t& mapId, glm::vec3& canonical) const {
        if (!corpsePositionValid_) return false;
        const glm::vec3 corpse = corpseServerPos();
        mapId = corpseMapId_;
        canonical = glm::vec3(corpse.y, corpse.x, corpse.z);
        return true;
    }
    /// The corpse where it lies in the world, server coordinates (0x0051f430):
    /// the place as kept, or for a corpse on a transport that place in the
    /// transport's frame - the transport's own where it is in sight, else
    /// the one SMSG_CORPSE_MAP_POSITION_QUERY_RESPONSE gave, asked for at most
    /// every thirty seconds.
    [[nodiscard]] glm::vec3 corpseServerPos() const;
    /** CMSG_RECLAIM_CORPSE (0x0051b800). */
    void reclaimCorpse();
    void releaseSpirit();
    void acceptResurrect();
    void declineResurrect();

    // ---- Group ----
    void inviteToGroup(const std::string& playerName, uint32_t roles = 0);
    void acceptGroupInvite(uint32_t roles = 0);
    void declineGroupInvite();
    void leaveGroup();
    /// SocialHandler::forgetLfgDungeonOnWorldport (0x0052cc30).
    void forgetLfgDungeonOnWorldport(uint32_t mapId);
    void convertToRaid();
    void sendSetLootMethod(uint32_t method, uint32_t threshold, uint64_t masterLooterGuid);
    bool isInGroup() const;
    /// A summoning stone's refusals before it is used (0x00712270); true when
    /// the use may go ahead.
    bool meetingStoneAllowsUse(const GameObjectQueryResponseData* goInfo);
    const GroupListData& getPartyData() const;
    /// The player's own group outside a battleground (SocialHandler::RealGroup);
    /// a default one before the social handler exists.
    uint64_t realGroupLeader() const;
    uint32_t realGroupPartyCount() const;
    uint32_t realGroupRaidCount() const;
    const std::vector<ContactEntry>& getContacts() const override { return contacts_; }
    bool hasPendingGroupInvite() const;
    const std::string& getPendingInviterName() const;

    // ---- Item text (books / readable items) ----
    bool isItemTextOpen() const;
    const std::string& getItemText() const;
    void closeItemText();
    void queryItemText(uint64_t itemGuid);

    // ---- Shared Quest ----
    bool hasPendingSharedQuest() const;
    uint32_t getSharedQuestId() const;
    const std::string& getSharedQuestTitle() const;
    const std::string& getSharedQuestSharerName() const;
    void acceptSharedQuest();
    void declineSharedQuest();

    // ---- Summon ----
    bool hasPendingSummonRequest() const { return pendingSummonRequest_; }
    const std::string& getSummonerName() const { return summonerName_; }
    /// The cast request's guid, kept so a name that arrived after the request can
    /// still be read - the client's binding reads its name store on every call.
    uint64_t getSummonerGuid() const { return summonerGuid_; }
    /// The AreaTable id of the place the summon would land the player in, as the
    /// request named it; 0 when the popup has no destination to show.
    uint32_t getSummonAreaId() const { return summonAreaId_; }
    float getSummonTimeoutSec() const { return summonTimeoutSec_; }
    void acceptSummon();
    /// A player gone from the world here (0x006e6020): a group member's stats are asked
    /// for, a charter it owns is closed (SocialHandler::playerLeftSight).
    void playerLeftSight(uint64_t guid);
    void declineSummon();
    void tickSummonTimeout(float dt) {
        if (!pendingSummonRequest_) return;
        summonTimeoutSec_ -= dt;
        if (summonTimeoutSec_ <= 0.0f) {
            pendingSummonRequest_ = false;
            summonTimeoutSec_ = 0.0f;
        }
    }

    // ---- Trade ----
    enum class TradeStatus : uint8_t {
        None = 0, PendingIncoming, Open, Accepted, Complete
    };

    // 7 slots total: 0-5 are transferred, slot 6 (TRADE_SLOT_NONTRADED) is the
    // "will not be traded" slot used for enchanting/crafting on the partner's item.
    static constexpr int TRADE_SLOT_COUNT        = 7;
    static constexpr int TRADE_SLOT_NONTRADED    = 6;

    struct TradeSlot {
        uint32_t itemId      = 0;
        uint32_t displayId   = 0;
        uint32_t stackCount  = 0;
        uint64_t itemGuid    = 0;
        uint8_t  bag         = 0xFF;   // 0xFF = not set
        uint8_t  bagSlot     = 0xFF;
        bool     occupied    = false;
        /// The offer's own words about this copy: enchant, gems, rolled
        /// property and its seed.  See InventoryHandler::TradeSlot.
        ItemLinkInstance inst;
        /// And what its tooltip says of it (0x0062f1e0): who made it, who gave it where it is
        /// wrapped, its charges and its durability.
        uint64_t creatorGuid = 0, giftCreatorGuid = 0;
        uint32_t wrapped = 0, charges = 0, maxDurability = 0, durability = 0;
    };

    TradeStatus getTradeStatus() const;
    bool hasPendingTradeRequest() const;
    bool isTradeOpen() const;
    const std::string& getTradePeerName() const;
    /// Who the open trade is with, 0 without one.
    uint64_t getTradePeerGuid() const;
    /// DropItemOnUnit's pet leg (0x0080dcf0): the known Feed Pet spell (the
    /// one with effect 101) cast at the item; false without one.
    bool feedPetWithItem(uint64_t itemGuid);

    // My trade slots (what I'm offering)
    const std::array<TradeSlot, TRADE_SLOT_COUNT>& getMyTradeSlots() const;
    const std::array<TradeSlot, TRADE_SLOT_COUNT>& getPeerTradeSlots() const;
    uint64_t getMyTradeGold() const;
    uint64_t getPeerTradeGold() const;
    /// The enchant spell one side's offer names, keyed by the extended packet's
    /// own discriminator (true = this player's own offer).
    uint32_t getTradeEnchantSpell(bool ownSide) const;

    void acceptTradeRequest();   // respond to incoming SMSG_TRADE_STATUS(1) with CMSG_BEGIN_TRADE
    /// Take back an acceptance, leaving the trade open.
    void unacceptTrade();
    void declineTradeRequest();  // respond with CMSG_CANCEL_TRADE
    void acceptTrade();          // lock in offer: CMSG_ACCEPT_TRADE
    void cancelTrade();          // CMSG_CANCEL_TRADE
    void sendCancelTrade();      // CancelTrade(): the packet alone (0x00704040)
    void sendBeginTrade();       // BeginTrade(): the packet alone (0x00703e00)
    void closeTrade();           // CloseTrade() (0x00587940)
    void setTradeItem(uint8_t tradeSlot, uint8_t bag, uint8_t bagSlot);
    void clearTradeItem(uint8_t tradeSlot);
    void setTradeGold(uint64_t copper);

    // ---- Duel ----
    bool hasPendingDuelRequest() const;
    const std::string& getDuelChallengerName() const;
    void acceptDuel();
    // forfeitDuel() already declared at line ~399
    // Returns remaining duel countdown seconds, or 0 if no active countdown
    float getDuelCountdownRemaining() const;

    // Instance lockouts (aliased from handler_types.hpp)
    using InstanceLockout = game::InstanceLockout;
    const std::vector<InstanceLockout>& getInstanceLockouts() const;

    // Boss encounter unit tracking (SMSG_UPDATE_INSTANCE_ENCOUNTER_UNIT)
    static constexpr uint32_t kMaxEncounterSlots = 5;
    // Returns boss unit guid for the given encounter slot (0 if none).
    // The slots live on SocialHandler, which is what the packet writes to; the
    // array that used to sit here was never written and answered zero for
    // every slot, so the boss frames drawn from it were always empty.
    uint64_t getEncounterUnitGuid(uint32_t slot) const;

    // Raid target markers (MSG_RAID_TARGET_UPDATE)
    // Icon indices 0-7: Star, Circle, Diamond, Triangle, Moon, Square, Cross, Skull
    static constexpr uint32_t kRaidMarkCount = game::kRaidMarkCount;
    // Both read SocialHandler's marks - the state MSG_RAID_TARGET_UPDATE writes.
    // Returns the GUID marked with the given icon (0 = no mark)
    uint64_t getRaidMarkGuid(uint32_t icon) const;
    // Returns the raid mark icon for a given guid (0xFF = no mark)
    uint8_t getEntityRaidMark(uint64_t guid) const;
    // Set or clear a raid mark on a guid (icon 0-7, or 0xFF to clear)
    void setRaidMark(uint64_t guid, uint8_t icon);

    // ---- LFG / Dungeon Finder ----
    // LFG state (aliased from handler_types.hpp)
    using LfgState = game::LfgState;

    /// The local join record and what changes it - see SocialHandler.
    const LfgLocalJoin* getLfgLocalJoin() const;
    const std::vector<uint32_t>* getLfgQueuedSlots() const;
    /// The server's queue record for the side the player is on (see
    /// SocialHandler::getLfgServerRecord), or null without a handler.
    const LfgUpdateBody* getLfgServerRecord() const;
    double   getLfgQueuedSince() const;
    uint32_t getLfgQueueStatusDungeon() const;
    void lfgAddSlot(uint32_t slot);
    void lfgRemoveSlot(uint32_t slot);
    void lfgClearSlots();
    void lfgJoinLocal(uint8_t roles);
    void lfgStartBackfill(uint32_t entry, uint8_t roles);
    int lfgCompleteRoleCheck(bool accept);
    void lfgLeaveLocal();
    void lfgSetComment(const std::string& comment);
    /// Ask the server to re-send which dungeons are locked and what they pay.
    /// The ready popup asks for both as it opens.
    void requestLfgPlayerLockInfo();
    void requestLfgPartyLockInfo();
    void lfgSetRoles(uint8_t roles);
    void lfgAcceptProposal(uint32_t proposalId, bool accept);
    void lfgSetBootVote(bool vote);
    void lfgTeleport(bool toLfgDungeon = true);
    LfgState getLfgState() const;
    /// What the last finished dungeon-finder run paid out.
    const LfgCompletionReward& getLfgCompletionReward() const;
    bool isLfgQueued() const;
    bool isLfgInDungeon() const;
    uint32_t getLfgDungeonId() const;
    /// The raid browser: the list joined (type<<24 | id, zero when not listed)
    /// and the two requests that change it.
    uint32_t getLfgJoinedListId() const;
    void lfgSearchJoin(uint32_t typeId, uint32_t lfgId);
    void lfgSearchLeave();
    void refreshLfgList();
    /// The rows of the raid browser's list, for SearchLFGGetNumResults and
    /// SearchLFGGetResults; the row pointer is null past the end.
    uint32_t getLfgListRowCount() const;
    const LfgListRow* getLfgListRow(uint32_t index) const;
    /// Those rows as the browse panel sees them: paired into a player record and
    /// its listing (0x00553530). The count is SearchLFGGetNumResults' answer, and
    /// the pair's index fields name rows of getLfgListRow.
    uint32_t getLfgBrowserRowCount() const;
    uint32_t getLfgBrowserTotal() const;
    const LfgBrowserRow* getLfgBrowserRow(uint32_t index) const;
    std::string getCurrentLfgDungeonName() const;
    std::string getMapName(uint32_t mapId) const;

    /// DungeonEncounter.dbc's rows, in the order the file stores them, which is
    /// the order the client walks them for a boss list, a tooltip and the
    /// "%d of %d bosses" line - countLfgEncounters and lfgEncounterAt do that
    /// walk. The total of a map/difficulty pair lives in no message: the server
    /// says which bosses are done, as a mask, and counting the pair's rows is
    /// the only way to a total - so the rows are what is kept rather than a
    /// per-pair tally, which is also what makes both numbers come from one walk.
    const std::vector<LfgEncounterRow>& getDungeonEncounters() const {
        loadDungeonEncounterDbc();
        return dungeonEncounters_;
    }
    /// The list the browse panel is holding, packed type<<24 | id: the id of the
    /// last list packet actually read, which is what the rows below belong to. The
    /// client masks its low twenty-four bits off 0x00beab20 - the id the join
    /// request set, 0x00553c30:3228 - to name the dungeon those rows' bosses live
    /// in; the two are the same id whenever rows are held at all. Zero when none is.
    uint32_t getLfgSearchListId() const;
    /// A browse-panel column header click, by the word that header carries
    /// (SearchLFGSort) — see SocialHandler::sortLfgBrowser for what it does.
    void sortLfgBrowser(std::string_view word);
    /// A name answer landed for that guid, and a raid browser row may have been
    /// waiting on it — see SocialHandler::onLfgNameAnswered for what it does.
    void onLfgNameAnswered(uint64_t guid);
    /// The name cache's ask with a callback (0x0067d770 handed a function):
    /// the name when it is known; otherwise the query goes out and `event` is
    /// raised when the answer comes - only for an answer that found the name
    /// when `onlyFound`. One wait per guid and event.
    const std::string& nameOrAsk(uint64_t guid, const char* event, bool onlyFound);
    /// The same ask with any callback, which the answer runs with whether it
    /// found the name and the name; one wait per guid and key.
    void askNameThen(uint64_t guid, const std::string& key,
                     std::function<void(bool found, const std::string& name)> then);
    /// The answer for those waits (from the name query response).
    void onNameAnsweredForWaits(uint64_t guid, bool found);
    /// The creature and game object caches' asks with a callback (0x0067b6a0,
    /// 0x0067bd40): the query goes out and `then` runs with whether the
    /// answer found the entry. One wait per entry and key.
    void askEntryThen(bool gameObject, uint32_t entry, const std::string& key,
                      std::function<void(bool found)> then);
    void onEntryAnsweredForWaits(bool gameObject, uint32_t entry, bool found);
    /// The item cache's (0x0067ca30), the same way.
    void askItemThen(uint32_t itemId, const std::string& key, std::function<void(bool found)> then);
    void onItemAnsweredForWaits(uint32_t itemId, bool found);
    uint32_t getLfgProposalId() const;
    /// The proposal's dungeon and the bosses of it already done, both read off
    /// the proposal packet itself - see SocialHandler's two fields for why they
    /// are kept apart from getLfgDungeonId().
    uint32_t getLfgProposalDungeonId() const;
    uint32_t getLfgProposalEncountersDone() const;
    uint8_t  getLfgOfferedRoles() const;
    const std::vector<LfgProposalMember>& getLfgProposalMembers() const;
    const std::unordered_map<uint32_t, uint32_t>& getLfgLocks() const;
    /// The party's locks in the server's order, and whether the party's and
    /// the player's own have arrived.
    const std::vector<LfgMemberLocks>& getLfgPartyLocks() const;
    bool hasLfgPartyLocks() const;
    bool hasLfgPlayerLocks() const;
    const std::vector<LfgReward>& getLfgRewards() const;
    int32_t  getLfgAvgWaitSec() const;
    int32_t  getLfgMyWaitSec() const;
    uint32_t getLfgQueuedSeconds() const;
    int32_t  getLfgWaitTank() const;
    int32_t  getLfgWaitHealer() const;
    int32_t  getLfgWaitDps() const;
    uint8_t  getLfgNeedTank() const;
    uint8_t  getLfgNeedHealer() const;
    uint8_t  getLfgNeedDps() const;
    uint32_t getLfgBootVotes() const;
    uint32_t getLfgBootTotal() const;
    uint32_t getLfgBootTimeLeft() const;
    uint32_t getLfgBootNeeded() const;
    const std::string& getLfgBootTargetName() const;
    uint64_t getLfgBootVictimGuid() const;
    const std::string& getLfgBootReason() const;
    using LfgRoleCheckDungeon = game::LfgRoleCheckDungeon;
    const std::vector<LfgRoleCheckDungeon>& getLfgRoleCheckDungeons() const;
    uint8_t getLfgRoleCheckMembers() const;
    const std::vector<LfgRoleCheckMember>& getLfgRoleCheckMemberList() const;
    bool isLfgBootInProgress() const;
    bool hasLfgBootVoted() const;
    bool getLfgBootMyVote() const;

    // Arena team stats (aliased from handler_types.hpp)
    using ArenaTeamStats = game::ArenaTeamStats;
    const std::vector<ArenaTeamStats>& getArenaTeamStats() const override;
    void requestArenaTeamRoster(uint32_t teamId);
    /// ArenaTeamRoster's request (0x005a3600): see SocialHandler.
    void requestArenaTeamRosterOfSlot(uint32_t slot);
    /// The player's arena team fields changed (0x005a3700(1)).
    void onArenaTeamFieldsChanged();
    /// GetArenaTeam's cache look (0x00680170): the record or a query.
    const ArenaTeamQueryData* ownArenaTeamQuery(uint32_t teamId);

    // Arena team roster (aliased from handler_types.hpp)
    using ArenaTeamMember = game::ArenaTeamMember;
    using ArenaTeamRoster = game::ArenaTeamRoster;
    // Returns roster for the given teamId, or nullptr if not yet received
    /// Reorder every stored arena roster by one of the details frame's
    /// columns: "name", "class", "played", "won", "rating", "seasonplayed" or
    /// "seasonwon". Clicking the same column again reverses it.
    ///
    /// Every roster rather than one, because the interface asks for a sort
    /// without saying which team - it sorts what it is showing, and it only
    /// ever shows one at a time.
    void sortArenaTeamRosters(const std::string& key);

    /// The roster SMSG_ARENA_TEAM_ROSTER brought, which the social handler
    /// keeps. GameHandler kept a second list of its own that nothing filled,
    /// so every roster the server sent was stored where this never looked.
    const ArenaTeamRoster* getArenaTeamRoster(uint32_t teamId) const;

    /// Whether the arena team rosters list offline members among the online
    /// ones (0x00acf834, on until SetArenaTeamRosterShowOffline turns it off).
    /// Off, each roster is kept online first and GetNumArenaTeamMembers
    /// counts only the online.
    bool arenaRosterShowOffline() const;
    void setArenaRosterShowOffline(bool show);
    /// The arena side the last in-progress battlefield status gave
    /// (GetBattlefieldArenaFaction, 0x0054a280), 0 before one has come.
    uint8_t battlefieldArenaFaction() const;
    /// The map of the battle the last in-progress status named (0x00bea564).
    uint32_t battlefieldMapId() const;
    /// The battlemaster whose list was opened last (0x00bea568), and letting
    /// it go (CloseBattlefield).
    uint64_t battlemasterGuid() const;
    /// CombatTextSetActiveUnit's unit (0x0074d580 -> 0x00ca1380).
    uint64_t combatTextUnit() const { return combatTextUnit_; }
    void setCombatTextUnit(uint64_t guid) { combatTextUnit_ = guid; }
    void clearBattlemasterGuid();

    // ---- Loot ----
    void lootTarget(uint64_t guid);
    /// A dead unit right-clicked (0x006dad90): nothing while moving, the
    /// mount left first, else lootTarget. `clickToMove` (0x00721f50 asked by
    /// the caller): out of reach, walked to first and looted on arrival.
    void lootCorpse(uint64_t guid, bool clickToMove = false);
    void lootItem(uint8_t slotIndex, bool confirmed = false);
    void confirmPendingLoot();
    void confirmBindOnUse();
    void lootMoney();
    void cancelTempEnchantment(uint8_t handIndex);
    void closeLoot();

    /// What the pointer makes of a game object: whether it may rest on it -
    /// a tooltip, a highlight (0x0070f580, with the quest it is kept for in
    /// the log) - and whether a click on it is a use (the type handler's
    /// slot +0x18, 0x00711140).
    struct GameObjectPointer {
        bool tracked = false;
        bool interactive = false;
    };
    GameObjectPointer gameObjectPointer(uint64_t guid);
    /// Whether the object may be used now (its type handler's +0x1c, asked
    /// without a word).
    bool gameObjectUseAllowed(uint64_t guid);
    void activateSpiritHealer(uint64_t npcGuid);
    /// 0x006db010: a ghost asked by the spirit healer `named` (remembered in
    /// 0x00c9eb10, CONFIRM_XP_LOSS), or with 0 the one remembered accepted at
    /// once - each only beside it. Kept apart from a resurrect offer
    /// (0x00c9eab8), which AcceptResurrect answers (0x006d1d30).
    void confirmSpiritHealer(uint64_t named);
    /// 0x006d1fc0 (CheckSpiritHealerDist): the remembered spirit healer in
    /// sight within its combat reach plus 4 yards.
    bool spiritHealerInReach() const;
    uint64_t spiritHealerConfirmGuid() const { return spiritHealerConfirmGuid_; }
    bool isLootWindowOpen() const;
    /// Starting to move, turning or jumping lets go of the loot (0x0072e5d0
    /// and its like -> 0x00523640(1, 1, 0)) - not of an item's, which comes
    /// along.
    void closeLootByMoving();
    const LootResponseData& getCurrentLoot() const;
    void setAutoLoot(bool enabled);
    /// 0x00513700: whether a click auto loots - autoLootDefault, the other
    /// way round while AUTOLOOTTOGGLE's modifier is held.
    bool clickAutoLoots() const;
    bool isAutoLoot() const;
    /// Turn the player to face the target when an attack or a targeted spell
    /// starts. Off by default, as the original client has it: a target behind
    /// the player has to be faced first, and the server says so. A debugging
    /// aid, set from the Combat page.
    void setAutoFaceTarget(bool enabled) { autoFaceTarget_ = enabled; }
    [[nodiscard]] bool isAutoFaceTarget() const { return autoFaceTarget_; }
    void setAutoSellGrey(bool enabled);
    bool isAutoSellGrey() const;
    void setAutoRepair(bool enabled);
    bool isAutoRepair() const;

    /// Whether a friendly spell cast with nothing friendly selected falls back
    /// to the caster. On by default, as the real client is, and turned off
    /// through the interface's autoSelfCast option - which offered the choice
    /// while the behaviour was unconditional.
    void setAutoSelfCast(bool enabled) { autoSelfCast_ = enabled; }
    bool isAutoSelfCast() const { return autoSelfCast_; }

    // Master loot candidates (from SMSG_LOOT_MASTER_LIST)
    const std::vector<uint64_t>& getMasterLootCandidates() const;
    bool hasMasterLootCandidates() const;
    void lootMasterGive(uint8_t lootSlot, uint64_t targetGuid);

    // Group loot roll (aliased from handler_types.hpp)
    using LootRollEntry = game::LootRollEntry;
    /// One open loot roll by the id the interface knows it by, or null when
    /// that roll has closed.
    const LootRollEntry* getLootRoll(int rollId) const;
    void sendLootRoll(uint64_t objectGuid, uint32_t slot, uint8_t rollType);
    // rollType: 0=need, 1=greed, 2=disenchant, 96=pass

    // Equipment Sets (aliased from handler_types.hpp)
    using EquipmentSetInfo = game::EquipmentSetInfo;
    const std::vector<EquipmentSetInfo>& getEquipmentSets() const;
    /// The items a saved set holds, by slot, as the item guids the server sent.
    const std::array<uint64_t, 19>* getEquipmentSetItems(uint32_t setId) const;
    uint32_t getEquipmentSetIgnoreMask(uint32_t setId) const;
    /// How many of an item the player's currency-token slots hold (inventory
    /// slots 118..149, the player's field pairs from INV_SLOT_HEAD + 236): where
    /// the realms keep the currency items, and the only place the client counts
    /// a currency (0x005b0680, 0x005b0a90 walk 0x76..0x95). The first slot
    /// holding the item answers with its stack, as the client's walk does.
    uint32_t currencyTokenCount(uint32_t itemId) const;
    /// The item an online guid refers to, or zero when it is not known here.
    uint32_t getItemIdByGuid(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return it == onlineItems_.end() ? 0u : it->second.entry;
    }
    /// Who made an item this client has seen: the guid off its creator field,
    /// captured when the item's block arrived. Zero for an item it does not
    /// know, for one the realm wrote no creator into, and in the layouts that
    /// do not name the field.
    uint64_t getItemCreatorByGuid(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return it == onlineItems_.end() ? 0u : it->second.creatorGuid;
    }
    /// Who wrapped it, by the same.
    uint64_t getItemGiftCreatorByGuid(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return it == onlineItems_.end() ? 0u : it->second.giftCreatorGuid;
    }
    /// What a charter's tooltip says of it (0x006277f0, 0x0067ef70): nothing for what is none, or
    /// while its petition is asked for.
    struct CharterFacts {
        std::string title;
        uint64_t ownerGuid = 0;
        bool arena = false;
        uint32_t signatures = 0;
    };
    std::optional<CharterFacts> charterFacts(uint64_t itemGuid, uint32_t itemId);
    [[nodiscard]] const network::PacketReads& packetReads() const { return packetReads_; }
    bool supportsEquipmentSets() const;
    bool useEquipmentSet(const std::string& name, bool itemOnCursor);
    /// ignoredSlotMask: bit i set leaves equipment slot i out of the set.
    void saveEquipmentSet(const std::string& name, const std::string& iconName, uint32_t ignoredSlotMask);
    void renameEquipmentSet(const std::string& oldName, const std::string& newName, uint32_t ignoredSlotMask);
    void deleteEquipmentSet(const std::string& name);

    // NPC Gossip
    /// 0x006ddbb0. `clickToMove`: out of reach, walked to first (kind 5).
    void interactWithNpc(uint64_t guid, bool clickToMove = false);
    /// What 0x006ddbb0 does past the NPC hellos: a spell click
    /// (CMSG_SPELLCLICK) or a group member's vehicle entered
    /// (CMSG_PLAYER_VEHICLE_ENTER). False when it is neither.
    bool clickUnitBeyondHellos(uint64_t guid);
    /// What 0x006ddbb0 reads of a unit to choose the hello.
    npc_interaction::Unit npcInteractionFacts(uint64_t guid) const;
    /// 0x00729620: whether the client offers this unit's services - its
    /// service cursor - at all.
    bool npcServiceOffered(uint64_t guid) const;
    /// 0x00729530: whether the player may speak to the unit.
    bool mayInteractWith(uint64_t guid) const;
    /// The picture of the cursor over a unit (0x004f7a50), empty for the
    /// pointer as it is; and what a right click on it does (0x00731260).
    std::string unitCursorArt(uint64_t guid);
    unit_pointer::Click unitClick(uint64_t guid);
    /// 0x006d5a60's questions of the player, the same for every object.
    soft_interact::LootCheck playerLootCheck() const;
    /// 0x005220b0: the object the client makes the mouseover while its cursor
    /// is turned off - the best in front of the mover by 0x00519e80's gates
    /// (game/soft_interact.hpp); 0 for none.
    uint64_t softInteractTarget();
    /// 0x00408520: on a loading screen, CMSG_KEEP_ALIVE every thirty seconds.
    /// Starting (0x0040a990) sets the first one thirty seconds out; each
    /// progress step after sends one once that time has come.
    void loadingKeepAlive(bool starting);
    void interactWithGameObject(uint64_t guid);

    // ---- Click-to-move (autoInteract) ----
    /// The CVar autoInteract, default on only for koKR (0x0051d990).
    bool autoInteractOn() const;
    /// 0x00721f50: the player alive, the active mover, and autoInteract on.
    bool clickToMoveAllowed() const;
    /// 0x00721f90.
    bool clickToMoveUnderWay() const { return ctm_.kind != click_to_move::Kind::None; }
    /// 0x00721f90: a click-to-move under way for the player.
    bool isClickToMoving() const;
    /// 0x007272c0: given up or done; the mover stops moving forward. With
    /// `stopMoving`, for a kind that goes anywhere (0x00adaab8), 0x0071aee0:
    /// the mover's own moving stopped (MSG_MOVE_STOP) and its autorun let go
    /// - whatever ended it: a key, a teleport, a facing set.
    void stopClickToMove(bool faceSubject = false, bool stopMoving = true);
    /// Who carries 0x0071aee0 out: the camera, which moves the mover.
    using ClickToMoveStopMover = std::function<void()>;
    void setClickToMoveStopMover(ClickToMoveStopMover hook) { ctmStopMover_ = std::move(hook); }
    /// A follow (kind 3) under way ended as 0x007272c0 ends it.
    void stopClickToMoveFollow();
    /// 0x0072b4a0: toward a unit or corpse for kind 3 (/follow), 5, 6 or 9.
    bool clickToMoveApproach(uint64_t guid, click_to_move::Kind kind,
                             std::optional<float> spellRange = std::nullopt);
    /// 0x0072b6d0: to a place on the ground (canonical).
    void clickToMoveTo(const glm::vec3& canonicalAt);
    /// 0x0072b660: turn to a facing (server yaw).
    void clickToMoveFace(float facing);
    /// 0x0072f040: turn toward a direction clicked into nothing, and go.
    void clickToMoveFaceDirection(const glm::vec3& canonicalDir);
    /// 0x0072ee20: into melee reach of a unit just attacked, or face it;
    /// with autoRangedCombat and a ranged attack, into nine tenths of its
    /// reach instead (kind 11).
    void clickToMoveAttack(uint64_t guid);
    /// 0x006d71e0: with autoRangedCombat on, the ranged attack the spell
    /// book noted (0x00be5d84); else 0.
    uint32_t autoRangedAttackSpell() const;
    /// 0x0053bce0: the spell the book noted for what this corpse gives - a
    /// player's or a corpse object's insignia (0x00be5d7c), a creature's
    /// skin, herbs, ore or parts by its type flags (0x00715e50); 0 for none.
    uint32_t skinSpellFor(uint64_t guid) const;
    /// 0x00731260 for a dead unit right-clicked by the player as the mover:
    /// looted where it may be (0x00717b60), else skinned where it is
    /// skinnable (UNIT_FLAG 0x4000000) and the player's skill is enough -
    /// a player's corpse only where the player may not help them - else
    /// nothing. `clickToMove` is 0x00721f50.
    void clickDeadUnit(uint64_t guid, bool clickToMove);
    /// 0x006d6f40: the skinning spell cast at the corpse, or, out of its
    /// reach with click-to-move, walked to first (kind 9); `setAutoLoot`
    /// sets whether its loot is taken at once (0x00513700).
    void skinCorpse(uint64_t guid, bool clickToMove, bool setAutoLoot);
    /// 0x0072b730: to an object out of reach, `reach` being its use reach.
    bool clickToMoveToObject(uint64_t guid, float reach);
    /// What the camera is to do this frame (0x007317a0): a facing to take,
    /// and to start or stop moving forward. Not active once over.
    struct ClickToMoveSteer {
        bool active = false;
        std::optional<float> facingYawDeg;
        std::optional<bool> forward;
        /// 0x0071aee0 ran: a mover going forward or back is stopped, and its
        /// autorun (input control 0x1000) is let go.
        bool stopForward = false;
        /// A follow with autoInteract off: the camera reads its Track as
        /// Move (0x00602760, camera +0x9c bit 1 from 0x005fe6a0).
        bool trackAsMove = false;
        /// A swimmer's or flyer's pitch set (0x0072ead0), radians up.
        std::optional<float> pitchRad;
        /// One that can fly takes to the air (0x006ef230(t, 1)).
        bool takeOff = false;
    };
    /// What the camera knows of the mover that the step needs.
    struct ClickToMoveMoverIn {
        float pitchRad = 0.0f;                 ///< its pitch now
        std::optional<float> liquidAbove;      ///< a liquid's surface over its feet
        float swimDepth = 0.0f;                ///< three quarters of its height
    };
    ClickToMoveSteer stepClickToMove(float facingYawDeg, float dtSeconds, bool mouseSteering,
                                     const ClickToMoveMoverIn& mover);
    /// 0x0071b1e0: the player stopped at rest; an arrival's action is taken.
    void clickToMoveMoverStopped();
    /// 0x00806700 for the active player's cast the server started: a spell
    /// with Attributes 0x400000 (it tracks its target) turns the player to
    /// the unit it is cast at, else the target, all through the cast (kind 0).
    void clickToMoveCastStarted(uint32_t spellId, std::optional<uint32_t> targetFlags, uint64_t targetGuid);
    /// A cast ending on its caster (0x007fecc0): castVisuals().ended, and
    /// where that was the cast shown, 0x0072e430 - the caster not
    /// channeling and the active mover, a kind 0 left turns to face its
    /// unit once and stops (kind 2).
    void castVisualEnded(uint64_t caster, uint8_t castCount, uint32_t spellId);
    /// 0x0072bc70 and 0x0073a520 for the active player: channeling a spell
    /// with AttributesEx 0x4000 (it tracks its target) at a unit turns the
    /// player to that unit throughout (kind 1). Asked every frame.
    void clickToMoveWatchChannel();
    /// 0x007fa2e0 as the player's own cast is made (0x00805330): a spell with
    /// Attributes 0x400000 at a unit faces it (0x0072b4a0 kind 0) - with
    /// FacingCasterFlags 0x1 only when the unit is already before the player
    /// (0x0071bce0).
    void clickToMoveCastSent(uint32_t spellId, uint64_t targetGuid);
    /// 0x007275c0: where the ring goes (canonical) and its radius.
    std::optional<std::pair<glm::vec3, float>> clickToMoveMarker() const;
    /// The world's surface at a place (canonical in, canonical height out):
    /// what 0x0072ee20 asks of 0x00783a40 to put an enemy's place on the
    /// ground - the plane of the first facet a box of no size there reaches.
    /// None where there is nothing there.
    using GroundHeightQuery = std::function<std::optional<float>(const glm::vec3& canonical)>;
    void setGroundHeightQuery(GroundHeightQuery q) { groundHeightQuery_ = std::move(q); }
    uint64_t getHookedFishingBobberGuid() const { return hookedFishingBobberGuid_; }
    void selectGossipOption(uint32_t optionId, const std::string& code = "");
    void selectGossipQuest(uint32_t questId);
    void acceptQuest();
    void declineQuest(bool announce = true);
    void leaveQuestPage();
    void closeGossip();
    void closeQuestGreeting();
    // Quest-starting items: right-click triggers quest offer dialog via questgiver protocol
    void offerQuestFromItem(uint64_t itemGuid, uint32_t questId);
    uint64_t getBagItemGuid(int bagIndex, int slotIndex) const;
    /// The item in a bank slot, and in a bank bag's slot (all 0-based).
    uint64_t getBankSlotGuid(int slot) const;
    uint64_t getBankBagItemGuid(int bag, int slot) const;
    bool isGossipWindowOpen() const;
    const GossipMessageData& getCurrentGossip() const;
    /// The gossip tables the Lua calls read (QuestHandler::gossipTables).
    const GossipMessageData& gossipTables() const;
    /// GetGossipText's buffer (QuestHandler::gossipText).
    const std::string& gossipText() const;
    /// What a quest giver says over its list of quests, when the window came
    /// from SMSG_QUESTGIVER_QUEST_LIST rather than from gossip.
    const std::string& getQuestGreeting() const;
    /// The quest window's texts, which outlive the window (QuestFrameTexts).
    const QuestFrameTexts& questFrameTexts() const;
    /// ...and its item slots and numbers (QuestFrameRewards).
    const QuestFrameRewards& questFrameRewards() const;
    bool isQuestDetailsOpen();
    /// Whether the reward item names asked for when the details arrived have
    /// had time to come back. Only this client's own quest window asks - see
    /// QuestHandler::questDetailsItemInfoReady.
    bool questDetailsItemInfoReady() const;
    const QuestDetailsData& getQuestDetails() const;

    // Gossip POI (aliased from handler_types.hpp)
    using GossipPoi = game::GossipPoi;
    const std::vector<GossipPoi>& getGossipPois() const;

    // Quest turn-in
    bool isQuestRequestItemsOpen() const;
    const QuestRequestItemsData& getQuestRequestItems() const;
    void completeQuest();       // Send CMSG_QUESTGIVER_COMPLETE_QUEST
    void closeQuestRequestItems(bool announce = true);

    bool isQuestOfferRewardOpen() const;
    const QuestOfferRewardData& getQuestOfferReward() const;
    void chooseQuestReward(uint32_t rewardIndex);  // Send CMSG_QUESTGIVER_CHOOSE_REWARD
    void closeQuestOfferReward(bool announce = true);

    // Quest log
    using QuestLogEntry = QuestHandler::QuestLogEntry;
    const std::vector<QuestLogEntry>& getQuestLog() const;
    // Seconds left on each timed quest, paired with its quest id.
    std::vector<std::pair<uint32_t, uint32_t>> getQuestTimers() const;
    // Reconcile collect-item quest objectives against current bag contents.
    // Forwards to QuestHandler; called by InventoryHandler after each rebuild.
    void reconcileQuestItemObjectives(const std::unordered_map<uint32_t, uint32_t>& carriedCounts);
    // QuestSort.dbc name for negative ZoneOrSort values (class/profession/seasonal)
    const std::string& getQuestSortName(uint32_t sortId) const;
    const std::string& questTagName(uint32_t questId) const;
    uint32_t questSuggestedPlayers(uint32_t questId) const;
    /// The quest cache's record for a quest whose query answered (0x0067de90),
    /// null otherwise.
    const QuestLogEntry* questCacheRecord(uint32_t questId) const;
    /// The quest log's selection, which is a quest and not a row
    /// (QuestHandler::selectQuestLogRow).
    int getSelectedQuestLogIndex() const;
    const QuestLogEntry* getSelectedQuest() const;
    void selectQuestLogRow(int index);
    void abandonQuest(uint32_t questId);
    void shareQuestWithParty(uint32_t questId);  // CMSG_PUSHQUESTTOPARTY
    bool requestQuestQuery(uint32_t questId, bool force = false);
    bool isQuestTracked(uint32_t questId) const { return trackedQuestIds_.count(questId) > 0; }
    /// The tracker never holds more than this many quests: 0x005e64d0 appends
    /// only while its count is under 0x19, and MAX_WATCHABLE_QUESTS says 25.
    static constexpr size_t kMaxQuestWatches = 25;
    /// Returns whether the tracker's membership changed, which is what decides
    /// the announcement below -- a watch getting a new expiry is not a change.
    bool setQuestTracked(uint32_t questId, bool tracked) {
        bool changed = false;
        if (tracked) {
            changed = trackedQuestIds_.size() < kMaxQuestWatches
                   && trackedQuestIds_.insert(questId).second;
            if (changed) questWatchOrder_.push_back(questId);
        } else if (trackedQuestIds_.erase(questId)) {
            questWatchExpiry_.erase(questId);
            std::erase(questWatchOrder_, questId);
            changed = true;
        }
        if (changed) {
            saveCharacterConfig();
            // WatchFrame is purely event-driven and never polls native state,
            // so a change here is invisible to it until something else happens
            // to fire QUEST_LOG_UPDATE (e.g. the quest log's own track/untrack
            // button, which calls WatchFrame_Update() directly).
            fireAddonEvent("QUEST_LOG_UPDATE", {});
        }
        return changed;
    }
    /// AddQuestWatch with its second argument (0x005e67c0 hands the duration
    /// to 0x005e64d0): the quest comes back off the tracker this many seconds
    /// from now. QuestLogFrame passes MAX_QUEST_WATCH_TIME, which is 300, when
    /// AUTO_QUEST_PROGRESS is on -- a quest tracked from the log untracks
    /// itself five minutes later. A call without the argument, which is what
    /// every other caller of AddQuestWatch makes, watches it as long as it
    /// stays in the log.
    ///
    /// On an already-watched quest the client's three rules, in its order: a
    /// watch with no expiry keeps it whatever the new duration says, an
    /// expiring one takes the new stamp, and a duration-less re-add is what
    /// clears the expiry and makes the watch permanent.
    void addQuestWatch(uint32_t questId, int32_t durationSeconds);
    /// 0x005dfef0, which the client runs off its periodic player update: every
    /// watch whose stamp has been reached comes off, one QUEST_LOG_UPDATE per
    /// dropped quest rather than one for the sweep. Returns how many came off.
    size_t expireQuestWatches();
    const std::unordered_set<uint32_t>& getTrackedQuestIds() const;
    /// The watch list in its own order (0x00c23680, 0xc bytes an entry): a
    /// new watch goes on the end (0x005e64d0), ShiftQuestWatches moves one,
    /// and SortQuestWatches reorders the lot. GetQuestIndexForWatch and the
    /// tracker read it in this order, not the log's.
    const std::vector<uint32_t>& getQuestWatchOrder() const { return questWatchOrder_; }
    /// 0x005def60: the watch at `from` taken out and put back at `to`, the
    /// ones between moving up or down one; nothing when either is off the
    /// end or they are the same.
    void shiftQuestWatch(size_t from, size_t to) {
        if (from == to || from >= questWatchOrder_.size() || to >= questWatchOrder_.size()) return;
        const auto first = questWatchOrder_.begin();
        if (from < to) std::rotate(first + from, first + from + 1, first + to + 1);
        else std::rotate(first + to, first + from, first + from + 1);
    }
    /// SortQuestWatches' result: the same watches in a new order.
    void reorderQuestWatches(std::vector<uint32_t> order) {
        if (order.size() == questWatchOrder_.size()) questWatchOrder_ = std::move(order);
    }
    /// The quests whose objective areas the world map shades.
    ///
    /// Set by WorldMapBlobFrame:DrawQuestBlob, which FrameXML calls with false
    /// for every quest as it rebuilds the map's list and with true for the one
    /// the player selected. View state, so it is not saved: the map decides it
    /// again the moment it opens.
    bool isQuestBlobShown(uint32_t questId) const {
        return blobQuestIds_.count(questId) > 0;
    }
    /// How WorldMapBlobFrame draws a quest's area (QuestPOIFrame's
    /// SetFillTexture, SetFillAlpha, SetBorderTexture, SetBorderAlpha and
    /// SetBorderScalar): the textures, their alphas (0-255) and the border's
    /// width in hundredths (0-10).
    struct QuestBlobStyle {
        std::string fillTexture;
        std::string borderTexture;
        uint8_t fillAlpha = 255;
        uint8_t borderAlpha = 255;
        float borderScalar = 1.0f;
    };
    const QuestBlobStyle& questBlobStyle() const { return questBlobStyle_; }
    QuestBlobStyle& questBlobStyleRef() { return questBlobStyle_; }
    void setQuestBlobShown(uint32_t questId, bool shown) {
        if (shown) blobQuestIds_.insert(questId);
        else       blobQuestIds_.erase(questId);
    }
    bool isQuestQueryPending(uint32_t questId) const {
        return pendingQuestQueryIds_.count(questId) > 0;
    }
    void clearQuestQueryPending(uint32_t questId) { pendingQuestQueryIds_.erase(questId); }
    const std::unordered_map<uint32_t, uint32_t>& getWorldStates() const { return worldStates_; }
    std::optional<uint32_t> getWorldState(uint32_t key) const {
        auto it = worldStates_.find(key);
        if (it == worldStates_.end()) return std::nullopt;
        return it->second;
    }
    uint32_t getWorldStateMapId() const { return worldStateMapId_; }
    uint32_t getWorldStateZoneId() const { return worldStateZoneId_; }
    /// The world state frame's lines from WorldStateUI.dbc (0x005487d0) -
    /// nullopt where this install has no such file to read.
    std::optional<std::vector<const world_state_ui::Row*>> worldStateUiLines();
    /// WorldStateUI.dbc's rows, for a test that has no files.
    void setWorldStateUiRows(std::vector<world_state_ui::Row> rows);
    /// The scoreboard's battleground columns (0x0054ae40 at a running status,
    /// read by GetNumBattlefieldStats 0x00549f20 / GetBattlefieldStatInfo
    /// 0x0054c170): the first unbroken run of WorldStateUI.dbc rows, in file
    /// order, whose map is the running battle's (or -1) and whose type is 2.
    std::vector<const world_state_ui::Row*> battlefieldStatColumns();
    /// 0x005488f0, every frame of the world: WORLD_STATE_UI_TIMER_UPDATE (event 0x28b) once a
    /// second while a timed row is shown, and the server's time asked for every twenty.
    void tickWorldStateUi();
    /// The client's time for a world state that counts down: now, moved by
    /// what SMSG_WORLD_STATE_UI_TIMER_UPDATE said the server's is (0x00548700).
    [[nodiscard]] int64_t worldStateNow() const;
    uint64_t getActiveCritterGuid() const { return activeCritterGuid_; }
    uint32_t getActiveCritterSpellId() const { return activeCritterSpellId_; }
    void setActiveCritter(uint64_t guid, uint32_t spellId) {
        activeCritterGuid_ = guid;
        activeCritterSpellId_ = spellId;
    }
    /// Send the active companion away. No-op when none is out or the expansion
    /// has no opcode for it.
    void dismissCritter();

    // Mirror timers (0=fatigue, 1=breath, 2=feigndeath)
    //
    // The interface names its timers rather than numbering them, and the name
    // is a table key twice over: MirrorTimerColors is keyed by it, and
    // MirrorTimer_Show reads color.r straight off the result, so a name that
    // misses raises rather than merely losing the colour. MirrorTimer_Hide then
    // matches the running dialog by the same name, which is why start and stop
    // have to agree - they are one table here for that reason. Four copies of
    // this list had accumulated across three files and the fourth said
    // "FATIGUE", which is not one of the four keys mirrortimer.lua defines.
    static constexpr const char* kMirrorTimerNames[3] =
        {"EXHAUSTION", "BREATH", "FEIGNDEATH"};
    /// The interface's own wording of those labels, "<NAME>_LABEL" as
    /// 0x005199a0 builds the key (EXHAUSTION_LABEL, BREATH_LABEL - "Erschöpfung",
    /// "Atem" on a German client). A key the interface lacks (FEIGNDEATH_LABEL
    /// and UNKNOWN_LABEL are in 12340's GlobalStrings.lua nowhere - the lava
    /// timer) leaves the label empty, as FrameScript_GetText (0x00819d40)
    /// answers "" for it. Used only when the timer's spell has no name.
    static constexpr const char* kMirrorTimerLabelKeys[4] =
        {"EXHAUSTION_LABEL", "BREATH_LABEL", "FEIGNDEATH_LABEL", "UNKNOWN_LABEL"};

    /// One of the three slots at 0x00bd0b80, as SMSG_START_MIRROR_TIMER
    /// fills it (0x00519a50): the type (3 - "UNKNOWN" - while stopped), the
    /// value, maximum, scale and pause flag as sent, the spell, and the moment
    /// it arrived. Nothing counts it down; GetMirrorTimerProgress works the
    /// current value out from the start (0x00517aa0), and a pause changes
    /// nothing here (0x1da only raises MIRROR_TIMER_PAUSE).
    struct MirrorTimer {
        uint32_t type     = 3;
        int32_t  value    = 0;
        int32_t  maxValue = 0;
        int32_t  scale    = 0;     // +1 = counting up, -1 = counting down
        int32_t  paused   = 0;
        uint32_t spellId  = 0;
        int64_t  startMs  = 0;     // on the clock GetTime() reads
        [[nodiscard]] bool active() const { return type < 3; }
        /// (now - start) * scale + value, unclamped, as 0x00517aa0 answers.
        [[nodiscard]] int64_t progress(int64_t nowMs) const {
            return (nowMs - startMs) * scale + value;
        }
    };
    /// The label a timer is shown with (0x005199a0): its spell's name, or
    /// else the interface's "<NAME>_LABEL" string.
    /// GMReportLag (0x005acf30): CMSG_GM_REPORT_LAG with the type, the map
    /// and where the player stands.
    void reportLag(uint32_t type);
    /// A name the client refused, worded on the error line (0x005218c0).
    void showNameError(uint32_t reason);
    std::string mirrorTimerLabel(uint32_t type, uint32_t spellId);
    const MirrorTimer& getMirrorTimer(int type) const {
        static MirrorTimer empty;
        return (type >= 0 && type < 3) ? mirrorTimers_[type] : empty;
    }

    // Combo points
    uint8_t  getComboPoints() const { return comboPoints_; }
    /// The form in effect (0x0071af70): none while a cancelled form waits on
    /// the server (+0x9f4).
    uint8_t  getShapeshiftFormId() const { return shapeshiftFormPending_ ? 0 : shapeshiftFormId_; }
    /// The player cancelled the form's aura and the server has not yet
    /// changed the form field (+0x9f4: set by 0x00721cf0, cleared by 0x006da130).
    bool shapeshiftFormPending() const { return shapeshiftFormPending_; }
    void setShapeshiftFormPending() { shapeshiftFormPending_ = true; }
    /// The player's object made anew: CGUnit_C's constructor (0x0073f660)
    /// starts +0x9f4 clear, so no cancel carries over to it.
    void clearShapeshiftFormPending() { shapeshiftFormPending_ = false; }
    /// 0x00802cb0 for the player: whether a spell is in effect - a form, an
    /// aura or a presence, the mount ridden, the companion out.
    bool formSpellInEffect(uint32_t spellId) const;
    /// 0x00802cb0 for the player on a companion's spell: the critter out (by
    /// UNIT_FIELD_CRITTER's entry) or the mount ridden.
    [[nodiscard]] bool companionInEffect(uint32_t spellId) const;
    /// The player's UNIT_FIELD_CHARMEDBY is set (0x00802f80 takes nothing off then).
    [[nodiscard]] bool playerCharmed() const;
    /// The stance bar's spells, in bar order (0x00be8e2c): what
    /// GetNumShapeshiftForms counts and every index of the bar means.
    std::vector<uint32_t> stanceBarSpells() const;
    /// CastShapeshiftForm (0x0053c0f0 -> 0x0080da80): the spell of that place
    /// on the bar, from 0, cast - or, in effect, taken off.
    void castStanceBarSpell(size_t index);
    /// A spell pressed, as the action bar (0x005abbc0), the spellbook
    /// (0x0053bc40), CastSpellByName without "!" (0x00540310) and the stance
    /// bar press one: 0x0080da80. One in effect - of those with an icon for
    /// it, 0x00802cb0 - is taken off, any other cast. CastSpellByID, the
    /// tracking menu and CallCompanion cast outright (0x0080da40).
    void useSpell(uint32_t spellId, uint64_t targetGuid);
    /// Whether a spell is current (0x00806030): IsCurrentSpell and the spell
    /// leg of IsCurrentAction (0x005aa240).
    bool isCurrentSpell(uint32_t spellId) const;
    /// Whether an item is being used (0x00805fc0): a spell in progress cast
    /// from that item.
    bool isCurrentItem(uint32_t itemId) const;
    /// Which extra action bar the current form or stance uses, or 0 for none.
    ///
    /// SpellShapeshiftForm.dbc carries it per form - cat 1, bear 3, moonkin 4,
    /// the three warrior stances 1 to 3, and 0 for the travel forms, which have
    /// no bar of their own. Read from the file rather than written out here,
    /// because a table of class-and-form guesses is not checkable.
    uint32_t getBonusActionBarOffset() const;
    /// The form's SpellShapeshiftForm.dbc row, nothing for none or unknown.
    const ShapeshiftFormRow* shapeshiftFormRow(uint8_t form) const;
    /// 0x0071b130: whether the player would leave its form for an action -
    /// autoUnshift on, not UNIT_FLAG 0x100000, not flying unless
    /// autoDismountFlying, and a form not flagged 0x100.
    bool wouldAutoUnshift() const;
    /// 0x00726ce0: cancel each positive aura (0x10) whose shapeshift effect
    /// (aura 36) names the form in effect.
    void leaveShapeshiftForm();
    /// 0x00721da0: whether the player may mount as it is shown now.
    bool mayMountAsShown() const;
    /// 0x00726f30: before a mount spell or item where 0x00721da0 fails and
    /// autoUnshift lets it - the form left (0x00726ce0), and, shown as
    /// another display, each positive aura cancelled that shapeshifts into a
    /// form one of whose displays' models is not flagged 0x80.
    void leaveFormForMount();
    /// A spell about to be cast or used from an item: one applying aura 78
    /// leaves the form first where 0x00721da0 fails and 0x0071b130 lets it
    /// (0x0080ac90, 0x00708c20).
    void unshiftForMountSpell(uint32_t spellId);
    /// CreatureModelData Flags of a display's model, none where a table or
    /// row is missing.
    std::optional<uint32_t> displayModelFlags(uint32_t displayId) const;
    /// The body a player is shown in under a display other than its own.
    struct ShownBody {
        uint32_t displayId = 0;
        uint8_t race = 0;
        uint8_t sex = 0;
    };
    /// What a display makes of a player that is dressed as itself in it
    /// (wearsOwnEquipment), none for a display that is not such a one.
    std::optional<ShownBody> ownEquipmentDisplay(uint32_t displayId) const;
    /// The same for the player's display as it is now; none while that is its
    /// own (UNIT_FIELD_NATIVEDISPLAYID) or one that is worn as it is.
    std::optional<ShownBody> getShownBody(uint64_t guid) const;
    /// The player's character in the body it is shown in.
    Character getShownCharacter(const Character& character) const;
    /// The player's UNIT_FIELD_BYTES_2 byte 3 changed (0x006da130): the
    /// form, its preset spells, and the events to fire, in order.
    std::vector<const char*> setPlayerShapeshiftForm(uint8_t form);
    /// 0x00518d50 on the object the player has a window open with
    /// (0xbd07a8): a living creature says farewell (0x00720860), then its
    /// window closes (0x00512e60).
    void closeNpcInteraction();
    /// A unit's UNIT_NPC_FLAGS went from `before` to `after` (0x0071a0b0).  Each
    /// flag that opened a window keeps it open, so a flag going away closes the
    /// window it opened - and only the one open with this very unit: the gossip
    /// frame, the quest windows, the flight map, the trainer, the bank, the guild
    /// bank and the mailbox.  Each of those closes names its own event
    /// (GOSSIP_CLOSED, QUEST_FINISHED, TAXIMAP_CLOSED, TRAINER_CLOSED,
    /// BANKFRAME_CLOSED, GUILDBANKFRAME_CLOSED, MAIL_CLOSED); a merchant, an
    /// auction house, a stable, a registrar or a tabard vendor keeps its window
    /// open, because the client leaves those alone.
    void npcFlagsChanged(uint64_t guid, uint32_t before, uint32_t after);
    /// Leaving the world (0x00528c30), on every worldport and at logout: the
    /// mirror timers stop, loot is released, every window the player had
    /// open with an object closes, the trade is cancelled, and the target,
    /// focus and remembered units go unless they are of the group.
    /// PLAYER_LEAVING_WORLD with it on a worldport.
    void onLeaveWorld(bool worldport);
    /// The player's UNIT_FLAG_IN_COMBAT, and the interface told of a fight the
    /// player comes into the world in (0x00528010, event 0x98).
    [[nodiscard]] bool playerFights() const;
    void sayFightOnEntry();
    /// The key binding set's mode bit 1 (0x005206e0 -> 0x0055e550(1, on)):
    /// on while the player fights (`fights`), its Auto Shot or wand repeats
    /// (+0x1858 & 2) or it swings at a unit (+0xa20, 0x0071af90). Whether it
    /// changed; UPDATE_BINDINGS (0x177) is said for a change.
    [[nodiscard]] bool moveBindingMode(bool fights);
    /// moveBindingMode with the player's own fight flag, saying
    /// UPDATE_BINDINGS for a change - at an attack's start or stop, a repeat's
    /// start or stop and a world entry in a fight.
    void judgeBindingMode();
    /// The vehicle part of the world entry list (0x00528010 -> 0x00757180):
    /// VEHICLE_ANGLE_SHOW and VEHICLE_POWER_SHOW with nothing (0x0074c5a0(0,
    /// 0)), then, while the player is itself a vehicle, PLAYER_GAINS_VEHICLE_DATA
    /// for each of its tokens with the row's indicator (0x0074bbd0).
    void sayVehicleOnEntry();
    /// What goes with the world on a way out of it to the character selection
    /// or the login screen (0x00406510); the socket is the caller's.
    void leaveWorldState(bool wasInWorld, const char* why);
    /// The object the player has a window open with (0xbd07a8), set as one
    /// opens (0x0051fce0): the one before is let go first (0x00518d50 ->
    /// 0x00512e60, a game object's CLOSE, and the window open with it
    /// closes - not `opening`), and a game object plays its OPEN.
    /// Let go once no window is open with it any more.
    void setInteractionObject(uint64_t guid, std::optional<go_interaction::Window> opening = std::nullopt);
    uint64_t getInteractionObject() const { return interactionObject_; }
    void sayNpcLine(const Unit& unit, NpcLine line);
    /// Once a frame: lets it go when its window has closed.
    void settleInteractionObject();
    /// A quest window sets it too (0x0058c5a0), but not over a game object
    /// that already is it.
    void setQuestInteractionObject(uint64_t guid, go_interaction::Window opening = go_interaction::Window::Quest);
    /// Whether the bonus bar holds the pet's actions - the vehicle the
    /// player drives, or a unit it possesses (DAT_00c1e5a0 0x1, 0x005d4ad0).
    /// Slots 121..132 are then the pet bar's ten and two empty ones
    /// (0x005ab800 with 0x005d3240), the offset is 5 (0x005a83c0) and the
    /// page reads 1 (0x005a7fd0).
    bool petActionsOnBonusBar() const { return petActionsOnBonusBar_; }
    /// PetHasActionBar() (0x005d3720).
    [[nodiscard]] bool petHasActionBar() const;
    /// Whether a pet belongs to a hunter (0x0071b630).
    [[nodiscard]] bool isHuntersPet(const Unit& pet) const;
    /// The override bar (DAT_00c1e5a0 0x4, 0x005abb40): PLAYER_FIELD_BYTES2's
    /// low word names an OverrideSpellData row - an aura of type 332 sets it -
    /// and while that row names a spell its ten fill slots 121..130, 131 and
    /// 132 empty; the offset is 5 and the page 1 as for the pet's bar.
    bool overrideBarActive() const { return overrideBarActive_; }
    /// The OverrideSpellData row PLAYER_FIELD_BYTES2 names, whether or not
    /// it fills the bar: its ten spells and Flags - 0x1 items may be used,
    /// 0x2 macros, 0x4 any spell (0x005a9e20, 0x0080cce0).
    struct OverrideSpellRow {
        std::array<uint32_t, 10> spells{};
        uint32_t flags = 0;
        [[nodiscard]] bool holds(uint32_t spell) const {
            for (const uint32_t s : spells) if (s == spell) return true;
            return false;
        }
    };
    const std::optional<OverrideSpellRow>& overrideSpellRow() const { return overrideSpellRow_; }
    /// Asked again as the player's PLAYER_FIELD_BYTES2 changes (0x006d1c5d).
    void updateOverrideSpellBar();
    static constexpr int kBonusPetSlotFirst = 120;
    /// 0x005d4ad0: on where the player looks through its pet (PLAYER_FARSIGHT)
    /// and the pet lives, and - where the pet is the vehicle it sits in - its
    /// seat's VehicleAbilityDisplay is 1.
    void updatePetActionBar();
    /// The spell the possess bar is for (0xc234e0, IsPossessBarVisible
    /// 0x005a8820), 0 for none. Asked again when the unit the player looks
    /// through changes (0x006e4fd0): none there is none (0x005d30e0(0)),
    /// else the player's auras say (0x005d62a0, pet::possessBarSpell).
    /// Each change is UPDATE_BONUS_ACTIONBAR.
    uint32_t getPossessSpellId() const { return possessSpellId_; }
    void updatePossessSpell();
    uint64_t getComboTarget() const { return comboTarget_; }

    /// The death knight's runes as the client keeps them (runes::Runes).
    const runes::Runes& getPlayerRunes() const { return playerRunes_; }
    /// A cast's rune list (SMSG_SPELL_GO flag 0x200000 -> 0x005ee240): the
    /// runes ready before and after it, and how far along each one it put on
    /// cooldown is, out of 255.
    void runeListChanged(uint8_t before, uint8_t after, const std::array<uint8_t, runes::kMax>& progress);
    /// PLAYER_RUNE_REGEN by rune type, per second (+0x1008 +0x1214).
    std::array<float, 4> runeRegen() const;
    /// 0x006da8f0: PLAYER_RUNE_REGEN of type `t` moved from `was` (the
    /// fields hold the new rate already). The cooling runes of that type are
    /// put on the new rate; returns how many (each its
    /// ACTIONBAR_UPDATE_COOLDOWN, which the caller raises).
    int runeRegenChanged(uint8_t t, float was);

    /// 0x0071c2e0: a unit's power of `type` as UnitPower and the cast see it -
    /// the predicted one while the CVar predictedPower is on, else its field.
    int32_t unitPower(const Unit& unit, int type) const;
    /// 0x00722c50: the prediction of `type` set to `value`, no more than the
    /// maximum.
    void setPredictedPower(Unit& unit, int type, int32_t value);
    /// 0x0071c260 on the unit `guid` names, when it is in the world: the
    /// combat log's damage (negative) or healing on its predicted health.
    void addPredictedHealth(uint64_t guid, int32_t delta);
    /// 0x00722cf0: the prediction moved by an energize (+) or a drain (-).
    void addPredictedPower(uint64_t guid, int type, int32_t delta);
    /// What a unit's update said of its powers: its power type changed
    /// (0x00723620), the POWER fields of `powers` (0x007234d0) and the
    /// MAXPOWER fields of `maxes` (0x007235c0), a bit by type.
    void powerFieldsChanged(Unit& unit, uint64_t guid, bool typeChanged, uint8_t powers, uint8_t maxes);
    /// 0x0071c390: a mana cost holds mana regeneration for five seconds.
    void startFiveSecondRule(Unit& unit);
    /// The CVar predictedPower (0x0051d9b0 registers it "1").
    void setPredictedPowerEnabled(bool on) { predictedPowerOn_ = on; }

    // Talent-driven spell modifiers (SMSG_SET_FLAT_SPELL_MODIFIER / SMSG_SET_PCT_SPELL_MODIFIER)
    // SpellModOp matches WotLK SpellModOp enum (server-side).
    enum class SpellModOp : uint8_t {
        Damage            =  0,
        Duration          =  1,
        Threat            =  2,
        Effect1           =  3,
        Charges           =  4,
        Range             =  5,
        Radius            =  6,
        CritChance        =  7,
        AllEffects        =  8,
        NotLoseCastingTime =  9,
        CastingTime       = 10,
        Cooldown          = 11,
        Effect2           = 12,
        IgnoreArmor       = 13,
        Cost              = 14,
        CritDamageBonus   = 15,
        ResistMissChance  = 16,
        JumpTargets       = 17,
        ChanceOfSuccess   = 18,
        ActivationTime    = 19,
        // From here the list was the modern one - Efficiency, MultipleValue,
        // ResistPushback and the rest are Cataclysm names - grafted onto a
        // 3.3.5 head. Nothing read them, because only Cost and CastingTime are
        // consumed, but the numbers are what the server sends: a talent that
        // modifies a periodic effect arrives as op 22, and a table calling
        // that ResistDispelChance would have applied it to dispel resistance.
        DamageMultiplier  = 20,
        GlobalCooldown    = 21,
        Dot               = 22,
        Effect3           = 23,
        BonusMultiplier   = 24,
        // 25 is not used by this client version.
        ProcPerMinute     = 26,
        ValueMultiplier   = 27,
        ResistDispelChance = 28,
        CritDamageBonus2  = 29,
        SpellCostRefundOnFail = 30,
    };
    static constexpr int SPELL_MOD_OP_COUNT = 32;

    // Key: (SpellModOp, groupIndex) - value: accumulated flat or pct modifier
    // pct values are stored in integer percent (e.g. -20 means -20% reduction).
    struct SpellModKey {
        SpellModOp op;
        uint8_t    group;
        bool operator==(const SpellModKey& o) const {
            return op == o.op && group == o.group;
        }
    };
    struct SpellModKeyHash {
        std::size_t operator()(const SpellModKey& k) const {
            return std::hash<uint32_t>()(
                (static_cast<uint32_t>(static_cast<uint8_t>(k.op)) << 8) | k.group);
        }
    };

    /// The modifiers a spell of the player's takes for an op (0x007fd970):
    /// those of the SpellFamilyFlags bits it has, where its family is the
    /// class's. spell_mods::apply makes the value.
    [[nodiscard]] spell_mods::Sum getSpellModifiers(uint32_t spellId, SpellModOp op) const;
    /// The least and the most effect `index` (0-2) of the player's spell
    /// makes, as 0x008016c0's callers ask 0x007ff770 for them (level 0, the
    /// eighth argument 0): at the player's level, through the talents'
    /// modifiers, to the nearest 128th and, for a damage or healing kind,
    /// the least down and the most up. False for an unknown spell or index.
    bool playerSpellEffectRange(uint32_t spellId, int index, float& min, float& max) const;

    struct FactionStandingInit {
        uint8_t flags = 0;
        int32_t standing = 0;
    };
    // Faction flag bitmask constants (from Faction.dbc ReputationFlags / SMSG_INITIALIZE_FACTIONS)
    static constexpr uint8_t FACTION_FLAG_VISIBLE    = 0x01; // shown in reputation list
    static constexpr uint8_t FACTION_FLAG_AT_WAR     = 0x02; // player is at war
    static constexpr uint8_t FACTION_FLAG_HIDDEN      = 0x04; // never shown
    static constexpr uint8_t FACTION_FLAG_INVISIBLE_FORCED = 0x08;
    static constexpr uint8_t FACTION_FLAG_PEACE_FORCED     = 0x10;
    static constexpr uint8_t FACTION_FLAG_INACTIVE         = 0x20; // moved to the inactive list

    /// A faction the player has a standing with, as the reputation panel lists
    /// it.
    ///
    /// The server sends standings by *reputation index* - a dense numbering
    /// that is not the faction id - and only Faction.dbc knows which faction
    /// each index belongs to. Resolved here rather than in a window, because
    /// the original interface asks the same question through GetFactionInfo.
    using ReputationEntry = reputation_tree::Entry;
    /// Visible factions in the server's own order, as their flags are now:
    /// one the player meets joins them, one put away or at war says so. Empty
    /// until the standings arrive.
    const std::vector<ReputationEntry>& getReputationList() const;
    /// The player's current standing with a faction, which moves after the
    /// list is built and so is not stored in it.
    int32_t getFactionStanding(uint32_t factionId) const;

    /// One line of the reputation panel as it is drawn: the flat list above
    /// grouped under the headers Faction.dbc's parent chain describes.
    ///
    /// The server sends standings and nothing else - no categories, no order
    /// beyond its own list. Both the headers and the nesting come from
    /// ParentFactionID, and a header is simply a faction that some visible
    /// faction descends from. A header may have a standing of its own (Alliance
    /// does), which is why hasRep is a separate answer from isHeader.
    using ReputationRow = reputation_tree::Row;
    /// The rows currently on screen: headers, plus the children of every header
    /// that is not collapsed. This is what GetNumFactions counts and what
    /// GetFactionInfo indexes, so every binding taking a "faction index" must
    /// resolve it through here rather than through the flat list.
    const std::vector<ReputationRow>& getReputationRows() const;
    bool isFactionCollapsed(uint32_t factionId) const {
        return collapsedFactionIds_.count(factionId) > 0;
    }
    void setFactionCollapsed(uint32_t factionId, bool collapsed);
    /// The faction this one is grouped under, or 0 for a top-level one.
    uint32_t getFactionParentId(uint32_t factionId) const;
    /// What Faction.dbc says of it (+0x60 of the client's row), "" for nothing.
    const std::string& getFactionDescription(uint32_t factionId) const;
    /// Faction.dbc's rows: names, descriptions, parents, the reputation list.
    void readFactionTable(const pipeline::DBCFile& dbc) const;

    const std::vector<FactionStandingInit>& getInitialFactions() const { return initialFactions_; }
    const std::unordered_map<uint32_t, int32_t>& getFactionStandings() const { return factionStandings_; }

    // Returns true if the player has "at war" toggled for the faction at repListId
    bool isFactionAtWar(uint32_t repListId) const {
        if (repListId >= initialFactions_.size()) return false;
        return (initialFactions_[repListId].flags & FACTION_FLAG_AT_WAR) != 0;
    }
    // Returns true if the faction is visible in the reputation list
    bool isFactionVisible(uint32_t repListId) const {
        if (repListId >= initialFactions_.size()) return false;
        const uint8_t f = initialFactions_[repListId].flags;
        if (f & FACTION_FLAG_HIDDEN) return false;
        if (f & FACTION_FLAG_INVISIBLE_FORCED) return false;
        return (f & FACTION_FLAG_VISIBLE) != 0;
    }
    // Returns true if the faction has been set inactive (hidden from the active list)
    bool isFactionInactive(uint32_t repListId) const {
        if (repListId >= initialFactions_.size()) return false;
        return (initialFactions_[repListId].flags & FACTION_FLAG_INACTIVE) != 0;
    }
    // Returns true if war cannot be declared on this faction (peace forced by the server)
    bool isFactionPeaceForced(uint32_t repListId) const {
        if (repListId >= initialFactions_.size()) return false;
        return (initialFactions_[repListId].flags & FACTION_FLAG_PEACE_FORCED) != 0;
    }
    // Returns the faction ID for a given repListId (0 if unknown)
    uint32_t getFactionIdByRepListId(uint32_t repListId) const;
    /// Where this character's standing with a faction starts, by race and
    /// class, from Faction.dbc.
    ///
    /// The part of every standing the server leaves out. SMSG_INITIALIZE_FACTIONS
    /// and SMSG_SET_FACTION_STANDING carry what has been earned, and the client
    /// adds this - the server's own total is the two together. Read as the
    /// whole, every faction with a starting value came out wrong: an Alliance
    /// character starts at -1200 with the Kurenai, so 900 earned showed as
    /// Neutral while the server held them at Unfriendly and Telaar would not
    /// speak to them.
    int32_t factionBaseReputation(uint32_t factionId) const;
    // Returns the repListId for a given faction ID (0xFFFFFFFF if not found)
    uint32_t getRepListIdByFactionId(uint32_t factionId) const;
    // Shaman totems (4 slots: 0=Earth, 1=Fire, 2=Water, 3=Air)
    struct TotemSlot {
        uint32_t spellId     = 0;
        uint32_t durationMs  = 0;
        uint64_t guid        = 0;  ///< 0x00bd0b08: what TargetTotem takes
        std::chrono::steady_clock::time_point placedAt{};
        [[nodiscard]] bool active() const { return spellId != 0 && remainingMs() > 0; }
        /// Whole milliseconds left: placed + duration - now, zero once past
        /// (0x00513f50).
        [[nodiscard]] int64_t remainingMs() const {
            if (spellId == 0 || durationMs == 0) return 0;
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - placedAt).count();
            const int64_t rem = static_cast<int64_t>(durationMs) - elapsed;
            return rem > 0 ? rem : 0;
        }
    };
    static constexpr int NUM_TOTEM_SLOTS = 4;
    /// Pull down a totem by the slot it stands in.
    void destroyTotem(int slot);

    const TotemSlot& getTotemSlot(int slot) const {
        static TotemSlot empty;
        return (slot >= 0 && slot < NUM_TOTEM_SLOTS) ? activeTotemSlots_[slot] : empty;
    }

    const std::string& getFactionNamePublic(uint32_t factionId) const;
    // Which faction the interface draws under the experience bar.  The realm
    // owns that answer: it comes out of PLAYER_FIELD_WATCHED_FACTION_INDEX, and
    // the last one this client asked for is only a fallback for a layout that
    // has no such field to read.
    uint32_t getWatchedFactionId() const;
    void setWatchedFactionId(uint32_t factionId);
    // Declare war / make peace with a faction (CMSG_SET_FACTION_ATWAR). No-op on
    // peace-forced factions. Updates the local flag optimistically.
    void setFactionAtWar(uint32_t repListId, bool atWar);
    // Move a faction to / from the inactive list (CMSG_SET_FACTION_INACTIVE).
    void setFactionInactive(uint32_t repListId, bool inactive);
    uint32_t getLastContactListMask() const { return lastContactListMask_; }
    uint32_t getLastContactListCount() const { return lastContactListCount_; }
    bool isServerMovementAllowed() const;
    /// The player object is there and has control, or rides a taxi (0x00bcfb8c
    /// with UNIT_FIELD_FLAGS 0x100000; game::handsFree).
    [[nodiscard]] bool playerHandsFree() const;
    /// The player object is there and has control - a taxi does not do here
    /// (0x005e8c30 PickupBagFromSlot, 0x005e8d30 PutItemInBag/Backpack).
    [[nodiscard]] bool playerInControl() const;

    // Quest giver status (! and ? markers)
    QuestGiverStatus getQuestGiverStatus(uint64_t guid) const;
    const std::unordered_map<uint64_t, QuestGiverStatus>& getNpcQuestStatuses() const;

    // Level-up callback - fires when the player gains a level (newLevel > 1)
    using LevelUpCallback = std::function<void(uint32_t newLevel)>;
    void setLevelUpCallback(LevelUpCallback cb) { levelUpCallback_ = std::move(cb); }

    // Stat deltas from the last SMSG_LEVELUP_INFO (valid until next level-up)
    struct LevelUpDeltas {
        uint32_t hp   = 0;
        uint32_t mana = 0;
        uint32_t str = 0, agi = 0, sta = 0, intel = 0, spi = 0;
    };
    const LevelUpDeltas& getLastLevelUpDeltas() const { return lastLevelUpDeltas_; }

    // An item's enchantment run-out times, as SMSG_ITEM_ENCHANT_TIME_UPDATE
    // gives them: per item, per enchantment slot (the item's +0x3a4 array).
    static constexpr uint32_t kEnchantmentSlots = 12;
    /// 0x007070e0: the slot runs out `seconds` from now; 0 or less clears it.
    void setItemEnchantExpiry(uint64_t itemGuid, uint32_t slot, int32_t seconds);
    /// 0x00707120: the ms left on the slot, 0 for none or run out.
    [[nodiscard]] uint32_t itemEnchantTimeLeft(uint64_t itemGuid, uint32_t slot) const;
    /// 0x006e6330 for an item not yet known: kept (0x006e61b0) until the item
    /// comes (0x006e6250 hands it to 0x007070e0 then).
    void holdItemEnchantExpiry(uint64_t itemGuid, uint32_t slot, int32_t seconds) {
        pendingEnchantExpiry_.push_back({itemGuid, slot, seconds});
    }
    /// The item came: what was held for it is applied.
    void itemEnchantExpiryArrived(uint64_t itemGuid);
    /// The item object went, and its times with it.
    void forgetItemEnchantExpiry(uint64_t itemGuid) { itemEnchantExpiry_.erase(itemGuid); }

    // ---- Readable text (books / scrolls / notes) ----
    // Populated by handlePageTextQueryResponse(); multi-page items chain via nextPageId.
    [[nodiscard]] const ItemBook& book() const { return book_; }
    ItemBook& bookRef() { return book_; }
    /// Opened at its first page, which is asked for or shown.
    void openBook(uint32_t firstPage, uint64_t object);
    /// Turned on or back by a page (0x0058a150, 0x0058a110).
    void turnBookPage(bool on);
    /// True while a kept (WDB) record is handled as an answer: 12340 holds
    /// those in its cache already, so no arrival callback runs for them.
    [[nodiscard]] bool answeringFromWdb() const { return answeringFromWdb_; }
    /// 0x00589e90 for SMSG_READ_ITEM_OK / _FAILED: only the item being read
    /// (DAT_00bfc948), only while this client holds it, and only with its
    /// page here - then the page is drawn again (ITEM_TEXT_READY, 0x116).
    /// `withSkill` is 0x00589e90's second argument: READ_ITEM_FAILED's
    /// translation case draws the page at no skill in its language.
    void refreshReadItemPage(uint64_t itemGuid, bool withSkill = true);
    /// The open book's page as 0x00589e90 draws it (ItemTextGetText): an
    /// item's pages in its LanguageID (proto +0x184) through 0x00505930 until
    /// ITEM_FIELD_FLAGS 0x2 says it is read; a letter or a game object's as
    /// they are.
    std::string bookPageShown();
    /// 0x00707060: ITEM_FIELD_FLAGS 0x2 (read) on an item this client holds;
    /// false for one it does not.
    bool markItemRead(uint64_t itemGuid) {
        auto it = onlineItems_.find(itemGuid);
        if (it == onlineItems_.end()) return false;
        it->second.flags |= 0x2u;
        return true;
    }
    void clearBook() {
        book_.close();
        bookTitle_.clear();
        bookMaterial_ = 0;
        bookObjectGuid_ = 0;
        bookPageWithSkill_ = true;
    }
    /// The object a book being read is from - a game object or an item - which
    /// the reading window opens with (0x0058a1a0 -> 0x0051fce0).
    void setBookObject(uint64_t guid) { bookObjectGuid_ = guid; setInteractionObject(guid, go_interaction::Window::Book); }
    uint64_t getBookObject() const { return bookObjectGuid_; }

    /// What is being read, for the heading over the page. Known at every point
    /// a book is opened - the game object's name from its query cache, or the
    /// item's from the inventory - and set there, because none of it survives
    /// into the page text response itself: that carries the words and the id of
    /// the page after it, and nothing about what the pages belong to.
    const std::string& getBookTitle() const { return bookTitle_; }
    void setBookTitle(std::string title) { bookTitle_ = std::move(title); }
    /// The backing the open book's pages are drawn on, set from the same place
    /// as the title and for the same reason: the page text response says
    /// nothing about what the pages belong to.
    uint32_t getBookMaterial() const { return bookMaterial_; }
    void setBookMaterial(uint32_t material) { bookMaterial_ = material; }
    /// PageTextMaterial.dbc's name for a material id, empty for none. The
    /// interface wants the word, not the number - it picks a texture and a
    /// text colour by it.
    const std::string& getPageTextMaterialName(uint32_t materialId) const;
    /// Languages.dbc's name for a language id - "Common", "Orcish", and the
    /// fourteen others. Zero is Universal, which the file does not carry
    /// because it is not a language anyone speaks.
    ///
    /// The interface wants the word: ChatFrame_MessageEventHandler compares
    /// the third chat argument against GetDefaultLanguage() and prefixes
    /// "[<it>] " when they differ, so a number there is printed verbatim.
    const std::string& getLanguageName(uint32_t languageId) const;
    /// Languages.dbc's id for a name, compared without case (0x004fe2d0);
    /// zero when the file names no such language.
    uint32_t languageIdByName(const std::string& name) const;

    const std::unordered_set<uint32_t>& getEarnedAchievements() const { return earnedAchievements_; }

    // Title system - earned title bits and the currently displayed title
    const std::unordered_set<uint32_t>& getKnownTitleBits() const { return knownTitleBits_; }
    int32_t getChosenTitleBit() const { return chosenTitleBit_; }
    /// Returns the formatted title string for a given bit (replaces %s with player name), or empty.
    std::string getFormattedTitle(uint32_t bit) const;
    /// The title's row in the local player's form, its name hole still in it;
    /// nullopt for a bit no row carries (0x0051b4e0).
    std::optional<std::string> getTitleTemplate(uint32_t bit) const;
    /// A title by its CharTitles.dbc id (what a quest reward carries), formatted
    /// with the player's name where the "%s" sits - "%s the Explorer". Empty
    /// when the id is unknown.
    std::string getFormattedTitleById(uint32_t id) const;

    /// One player's title, decorated with that player's own name.
    ///
    /// getFormattedTitle above answers for the local player, because the row
    /// it reads is a sentence with the reader's name in it. Anyone else needs
    /// their own name in that hole, and their own form of the words: which of
    /// the two the row says them in follows that unit's gender byte, exactly as
    /// it does in the original client's GetTitleName. Pass 1 for a female unit
    /// and anything else - 0, or 0xFF when the fields have not arrived - for the
    /// male form, which is what the client itself falls back to.
    std::string getFormattedTitleFor(uint32_t bit, const std::string& name,
                                     uint8_t gender) const;
    /// Send CMSG_SET_TITLE to activate a title (bit >= 0) or clear it (bit = -1).
    void sendSetTitle(int32_t bit);
    /// How many rows CharTitles.dbc has, or 0 when the table has not been read.
    ///
    /// This is a table bound, not a reach: what the original client's
    /// GetNumTitles answers is this count plus one (0x005165e0 pushes
    /// `DAT_00ad337c + 1`, and that same global is what its CharTitles row scans
    /// run `<` against). The paperdoll title list loops 1..GetNumTitles, so on
    /// that client a bit set above the row count is never even asked about,
    /// however wide the known-titles mask is.
    uint32_t charTitlesRowCount() const {
        loadTitleNameCache();
        return charTitlesRows_;
    }


    // Quest objective progress callback - fires on SMSG_QUESTUPDATE_ADD_KILL / ADD_ITEM
    // questTitle: name of the quest; objectiveName: creature/item name; current/required counts
    using QuestProgressCallback = std::function<void(const std::string& questTitle,
                                                     const std::string& objectiveName,
                                                     uint32_t current, uint32_t required)>;
    void setQuestProgressCallback(QuestProgressCallback cb) { questProgressCallback_ = std::move(cb); }
    const std::unordered_map<uint32_t, uint64_t>& getCriteriaProgress() const { return criteriaProgress_; }
    /// When each last moved, in this computer's seconds.
    const std::unordered_map<uint32_t, uint32_t>& getCriteriaTimes() const { return criteriaTimes_; }
    /// The achievement data has come (SMSG_ALL_ACHIEVEMENT_DATA): what
    /// CanShowAchievementUI answers (DAT_00c1f454).
    bool achievementDataReceived() const { return achievementDataReceived_; }
    /// Returns the WoW PackedTime earn date for an achievement, or 0 if unknown.
    uint32_t getAchievementDate(uint32_t id) const {
        auto it = achievementDates_.find(id);
        return (it != achievementDates_.end()) ? it->second : 0u;
    }
    /// Returns the name of an achievement by ID, or empty string if unknown.
    /// What a vendor wants besides coin: honor, arena points, or up to five
    /// items of a given count. ItemExtendedCost.dbc, keyed by the id a vendor
    /// item carries.
    struct ExtendedCostEntry {
        uint32_t honorPoints = 0;
        uint32_t arenaPoints = 0;
        uint32_t itemId[5] = {};
        uint32_t itemCount[5] = {};
        /// The arena bracket (+0xc: 0 two, 1 three, 2 five) and the personal and
        /// team rating it asks for (+0x38), which the tooltip states (0x006277f0).
        uint32_t arenaBracket = 0;
        uint32_t requiredArenaRating = 0;
        /// ItemPurchaseGroup.dbc id (+0x3c): the vendor item also wants the
        /// player to own one of that group's items (ITEM_REQ_PURCHASE_GROUP).
        uint32_t purchaseGroup = 0;
    };
    /// 0x005a37b0: whether one of the player's arena teams at least the
    /// bracket's size (2, 3, 5) has both the player's personal rating and the
    /// team's rating at `rating` or more.
    [[nodiscard]] bool meetsArenaRating(uint32_t rating, uint32_t bracket) const;
    /// Null when the id is unknown or the DBC is not there.
    ///
    /// Lives here rather than in the window that draws vendors, because the
    /// original interface asks for the same thing through
    /// GetMerchantItemCostItem and cannot reach into this client's UI.
    const ExtendedCostEntry* getExtendedCost(uint32_t extendedCostId) const;

    const std::string& getAchievementName(uint32_t id) const {
        auto it = achievementNameCache_.find(id);
        if (it != achievementNameCache_.end()) return it->second;
        static const std::string kEmpty;
        return kEmpty;
    }
    void ensureAchievementNamesLoaded() { loadAchievementNameCache(); }

    struct AchievementCategoryInfo {
        std::string name;
        int32_t     parentId = -1;  // -1 is a top-level category, as WoW reports it
        uint32_t    uiOrder  = 0;   // where it sits among its siblings
        bool        isStatistic = false;  // lives in the Statistics tree
    };
    struct AchievementCriterion {
        uint32_t    id = 0;
        std::string description;
        uint32_t    type = 0;
        uint32_t    assetId = 0;
        uint32_t    quantity = 0;
        /// Seconds the player has, once the criteria's timer starts. Zero for
        /// all but fifty-nine of the seven and a half thousand criteria - the
        /// ones whose own description names the limit, "Win Warsong Gulch in
        /// under 7 minutes" against 420 and "Kill Maexxna within 20 minutes"
        /// against 1200. That agreement is how field 29 was identified; it is
        /// not in dbc_layouts.json.
        uint32_t    timeLimit = 0;
        /// Achievement_Criteria.dbc field 26. Bit one is
        /// ACHIEVEMENT_CRITERIA_PROGRESS_BAR, which is what makes the panel
        /// draw a bar instead of a tick - "Complete 2000 quests" carries it,
        /// "Axes" at four hundred does not, which is how WoW draws those two.
        uint32_t    flags = 0;
    };

    /// Where a criteria lives, by its own id. SMSG_CRITERIA_UPDATE names a
    /// criteria and nothing else, and everything about it - which achievement
    /// it belongs to, whether it is timed - is in the DBC under that id.
    struct AchievementCriterionIndex {
        uint32_t achievementId = 0;
        uint32_t timeLimit = 0;
    };

    // ---- Battlegrounds (BattlemasterList.dbc) ----
    // Thirteen rows: ID=0, MapID=1, Name=11, MaxGroupSize=28, MinLevel=30,
    // MaxLevel=31. Verified against the file rather than inferred - the name
    // sits past sixteen locale slots, so a field either side of it reads as a
    // fragment of the previous string.
    struct BattlemasterEntry {
        uint32_t    id = 0;
        std::string name;
        uint32_t    maxGroupSize = 0;
        uint32_t    minLevel = 0;
        uint32_t    maxLevel = 0;
        /// HolidayWorldState (column 29, +0x34): the world state whose value
        /// says the battleground is this weekend's holiday (0x00548d10).
        uint32_t    holidayWorldState = 0;
        /// 3 = battleground, 4 = arena. The two share this table and the
        /// battleground list must not offer arenas.
        uint32_t    instanceType = 0;
        /// How many maps the row names. Every real battleground names one; the
        /// two rows that stand for a pool of them - Random Battleground, All
        /// Arenas - name several, which is how a random entry is told apart
        /// without hardcoding its id.
        uint32_t    mapCount = 0;
        /// The maps themselves, which is what says whether the world the player
        /// just entered is a battleground.
        std::vector<uint32_t> mapIds;
    };
    const BattlemasterEntry* getBattlemasterInfo(uint32_t bgTypeId);

    /// BattlemasterList's "Random Battleground" row.
    static constexpr uint32_t kRandomBattleground = 32;
    /// Every battleground in BattlemasterList.dbc, arenas excluded, in the
    /// client's order (see sortBattlegroundTypes).
    const std::vector<BattlemasterEntry>& getBattlegroundTypes();
    /// SortBGList (0x0054c9f0), also run when the list is built (0x0054e720):
    /// the random battleground first, then one whose holiday world state is
    /// set, then by lowest level, then by id (0x0054a650).
    void sortBattlegroundTypes();

    /// Whether a map id belongs to a battleground, from the same table.
    bool isBattlegroundMap(uint32_t mapId);
    /// Ask the battleground for everyone's position; throttled, and a no-op
    /// outside one. See SocialHandler::requestBattlefieldPositions.
    void requestBattlefieldPositions();
    /// Ask for the friend, ignore and mute lists again. See SocialHandler.
    void requestContactList();
    /// Give or take raid assistant, by guid.
    void setGroupAssistant(uint64_t guid, bool apply);
    /// Whether a map id belongs to an arena. Same table, the other instance
    /// type - the rows are loaded either way and only the battleground ones
    /// are kept in the queue list.
    bool isArenaMap(uint32_t mapId);

    // ---- Currencies (CurrencyTypes.dbc, CurrencyCategory.dbc) ----
    // In 3.3.5a a currency is a row pointing at an item, and the amount held is
    // that item's stack count in the bags - there is no separate store to read.
    struct CurrencyType {
        // The id the known/watched/unused masks are keyed by, which is the record's
        // fourth field; see known_currencies.hpp for which client routine reads
        // which field and for why the record's first field is not it.
        uint32_t id = 0;
        uint32_t itemId = 0;
        // Which category the row is filed under - and a row whose category names no
        // CurrencyCategory.dbc record has no row at all, because the client's list
        // walk goes category by category and never reaches it.
        uint32_t categoryId = 0;
    };
    const std::vector<CurrencyType>& getCurrencyTypes();

    /// The categories themselves, in the order the client's store comparator puts
    /// them in - name order, with the unused bucket last. See
    /// currency_categories.hpp for what that order decides.
    const std::vector<CurrencyCategory>& getCurrencyCategories();

    // ---- Achievement categories and criteria (Achievement_Category.dbc,
    // Achievement_Criteria.dbc). The panel is a tree of categories, so it needs
    // all of this before it can draw a single row.
    void ensureAchievementCategoriesLoaded();

    /// The spell a glyph is, by GlyphProperties.dbc id.
    ///
    /// The server sends glyph *properties* ids in the update fields, and every
    /// caller wants the spell: its name, its icon and its tooltip are the
    /// spell's. Verified rather than assumed - field 1 resolves to a real spell
    /// for 361 of the 362 rows, and those spells are named "Glyph of Moonfire"
    /// and the like.
    void ensureGlyphPropertiesLoaded();
    uint32_t getGlyphSpellId(uint32_t glyphPropertiesId) const {
        auto it = glyphSpellCache_.find(glyphPropertiesId);
        return it != glyphSpellCache_.end() ? it->second : 0u;
    }
    /// GlyphProperties.dbc's TypeFlags (+0x08) and SpellIconID (+0x0c), and
    /// GlyphSlot.dbc's Type (+0x04): false when there is no such row. Loaded
    /// by ensureGlyphPropertiesLoaded.
    bool getGlyphPropertiesType(uint32_t glyphPropertiesId, uint32_t& type) const {
        auto it = glyphRowCache_.find(glyphPropertiesId);
        if (it == glyphRowCache_.end()) return false;
        type = it->second.type;
        return true;
    }
    uint32_t getGlyphPropertiesIconId(uint32_t glyphPropertiesId) const {
        auto it = glyphRowCache_.find(glyphPropertiesId);
        return it != glyphRowCache_.end() ? it->second.iconId : 0u;
    }
    bool getGlyphSlotType(uint32_t glyphSlotId, uint32_t& type) const {
        auto it = glyphSlotTypeCache_.find(glyphSlotId);
        if (it == glyphSlotTypeCache_.end()) return false;
        type = it->second;
        return true;
    }
    /// The player's glyph sockets as the three update fields hold them
    /// (PLAYER_FIELD_GLYPH_SLOTS_1, PLAYER_FIELD_GLYPHS_1,
    /// PLAYER_GLYPHS_ENABLED). False without a player entity.
    bool getGlyphSocketFields(std::array<uint32_t, 6>& slotIds, std::array<uint32_t, 6>& glyphs,
                              uint32_t& enabledMask) const;
    /// The spell power the realm says the pet has, straight out of
    /// PLAYER_FIELD_PET_SPELL_POWER (+0x1008 +0x1264). GetPetSpellBonusDamage
    /// reads that one dword and nothing else (0x0060e410), signed - a negative
    /// bonus is shown in red - and answers 0 when there is no player object.
    int32_t getPetSpellBonusDamage() const;
    void ensureAchievementCriteriaLoaded();
    /// Category ids in the order the panel shows them. The two tabs are
    /// disjoint sets, not one list filtered at the call site: GetCategoryList
    /// and GetStatisticsCategoryList are separate accessors in WoW because a
    /// statistic is not a thing that can be earned, and showing the Statistics
    /// tree under Achievements offers rows nothing can complete.
    const std::vector<uint32_t>& getAchievementCategoryOrder() const { return achievementCategoryOrder_; }
    const std::vector<uint32_t>& getStatisticCategoryOrder() const { return statisticCategoryOrder_; }
    const AchievementCategoryInfo* getAchievementCategoryInfo(uint32_t categoryId) const {
        auto it = achievementCategoryInfo_.find(categoryId);
        return it != achievementCategoryInfo_.end() ? &it->second : nullptr;
    }
    uint32_t getAchievementCategory(uint32_t achievementId) const {
        auto it = achievementCategoryCache_.find(achievementId);
        return it != achievementCategoryCache_.end() ? it->second : 0u;
    }

    /// The achievement this one supersedes, or zero - Achievement.dbc's
    /// Supercedes column, which chains "Level 20" behind "Level 10" and
    /// "Expert Cook" behind "Journeyman Cook". The achievement panel walks it
    /// backwards to build a completed chain; forwards, GetNextAchievement
    /// walks the rows in their order (0x005b3ef0).
    /// Achievement.dbc in its own order (ensureAchievementCategoriesLoaded).
    const std::vector<AchievementRow>& getAchievementRows() const { return achievementRows_; }
    uint32_t getAchievementSupercedes(uint32_t achievementId) const {
        auto it = achievementSupercedes_.find(achievementId);
        return it != achievementSupercedes_.end() ? it->second : 0u;
    }
    const std::unordered_map<uint32_t, std::vector<AchievementCriterion>>& getAchievementCriteriaMap() const {
        return achievementCriteria_;
    }
    /// The achievement a criteria belongs to and its time limit, or nulls if
    /// the DBC has no such criteria.
    AchievementCriterionIndex getAchievementCriterionIndex(uint32_t criteriaId) const {
        auto it = achievementCriterionById_.find(criteriaId);
        return it != achievementCriterionById_.end() ? it->second : AchievementCriterionIndex{};
    }

    const std::vector<AchievementCriterion>& getAchievementCriteria(uint32_t achievementId) const {
        auto it = achievementCriteria_.find(achievementId);
        static const std::vector<AchievementCriterion> kEmpty;
        return it != achievementCriteria_.end() ? it->second : kEmpty;
    }
    /// Points from every achievement the player has earned.
    uint32_t getTotalAchievementPoints() const {
        uint32_t total = 0;
        for (uint32_t id : earnedAchievements_) total += getAchievementPoints(id);
        return total;
    }
    /// The watched achievements in the order they were added (0x005b2040).
    const std::vector<uint32_t>& getTrackedAchievements() const { return trackedAchievements_; }
    bool isAchievementTracked(uint32_t id) const {
        return std::find(trackedAchievements_.begin(), trackedAchievements_.end(), id) !=
               trackedAchievements_.end();
    }
    /// Track one (0x005b23e0): on the end of the list, at most ten; true when
    /// the client raises TRACKED_ACHIEVEMENT_UPDATE, which it does for one
    /// already tracked too, but not when the list is full.
    bool trackAchievement(uint32_t id) {
        return achievement_tracking::track(trackedAchievements_, id) !=
               achievement_tracking::TrackResult::Full;
    }
    /// Stop tracking one (0x005b24d0); true when it was tracked.
    bool untrackAchievement(uint32_t id) {
        return achievement_tracking::untrack(trackedAchievements_, id);
    }
    void clearTrackedAchievements() { trackedAchievements_.clear(); }
    /// An achievement's reward line (Achievement.dbc Reward), or empty.
    const std::string& getAchievementRewardText(uint32_t id) const {
        auto it = achievementRewardCache_.find(id);
        if (it != achievementRewardCache_.end()) return it->second;
        static const std::string kEmpty;
        return kEmpty;
    }
    /// Returns the description of an achievement by ID, or empty string if unknown.
    const std::string& getAchievementDescription(uint32_t id) const {
        auto it = achievementDescCache_.find(id);
        if (it != achievementDescCache_.end()) return it->second;
        static const std::string kEmpty;
        return kEmpty;
    }
    /// Returns the point value of an achievement by ID, or 0 if unknown.
    uint32_t getAchievementPoints(uint32_t id) const {
        auto it = achievementPointsCache_.find(id);
        return (it != achievementPointsCache_.end()) ? it->second : 0u;
    }
    /// Returns the SpellIcon.dbc ID for an achievement's icon, or 0 if unknown.
    /// Achievement.dbc's Flags column. FrameXML reads bit 0x80 to decide
    /// whether a row draws as a progress bar instead of a list of criteria -
    /// the Loremaster and zone-quest achievements, twenty-two of them.
    uint32_t getAchievementFlags(uint32_t id) const {
        auto it = achievementFlagsCache_.find(id);
        return (it != achievementFlagsCache_.end()) ? it->second : 0u;
    }
    /// The achievement whose criteria it counts, 0 its own (field 61, +0x34), and
    /// how many of them do (field 60, +0x30).
    uint32_t getAchievementShared(uint32_t id) const {
        const auto it = achievementSharedCache_.find(id);
        return it != achievementSharedCache_.end() ? it->second : 0u;
    }
    uint32_t getAchievementMinimum(uint32_t id) const {
        const auto it = achievementMinimumCache_.find(id);
        return it != achievementMinimumCache_.end() ? it->second : 0u;
    }
    /// Achievement.dbc's Faction (field 1): -1 either side, 0 Horde, 1 Alliance.
    int32_t getAchievementFaction(uint32_t id) const {
        auto it = achievementFactionCache_.find(id);
        return it != achievementFactionCache_.end() ? it->second : -1;
    }
    /// Achievement.dbc's UI order (field 40, +0x20 of the client's record).
    uint32_t getAchievementUiOrder(uint32_t id) const {
        auto it = achievementUiOrderCache_.find(id);
        return it != achievementUiOrderCache_.end() ? it->second : 0u;
    }
    uint32_t getAchievementIconId(uint32_t id) const {
        auto it = achievementIconCache_.find(id);
        return (it != achievementIconCache_.end()) ? it->second : 0u;
    }
    /// What an inspected player has earned, from SMSG_RESPOND_INSPECT_ACHIEVEMENTS:
    /// achievement id to the packed date it was earned. Null when nothing has
    /// come back for that guid.
    ///
    /// The date is kept because the comparison tab prints it beside each row -
    /// it was being read off the wire to stay in step and then dropped, which
    /// is the same thing as not reading it.
    const std::unordered_map<uint32_t, uint32_t>* getInspectedPlayerAchievements(uint64_t guid) const {
        auto it = inspectedPlayerAchievements_.find(guid);
        return (it != inspectedPlayerAchievements_.end()) ? &it->second : nullptr;
    }

    /// How far the comparison unit has got in each statistic, criteria id to the
    /// counter, from the second half of SMSG_RESPOND_INSPECT_ACHIEVEMENTS. Null
    /// when no reply named that guid.
    ///
    /// The reference keeps these on one list (0x00acfdc4) holding the comparison
    /// unit's criteria records, and a record only reaches it when the guid the
    /// packet starts with is the comparison unit's - 0x005b34a0 passes that
    /// header guid to 0x005b2cb0, which tests it against DAT_00c1f458 /
    /// DAT_00c1f45c first and returns without storing when it differs. Keyed
    /// by that guid: a lookup asks for the comparison unit and can never pick
    /// up another player's numbers.
    const std::unordered_map<uint32_t, uint64_t>* getComparisonCriteriaProgress(uint64_t guid) const {
        auto it = comparisonCriteriaProgress_.find(guid);
        return (it != comparisonCriteriaProgress_.end()) ? &it->second : nullptr;
    }

    /// The statistics most recently updated, newest first: the player's
    /// (0x00acfda8) and the comparison unit's (0x00acfdcc) - see
    /// game/latest_criteria.hpp.
    const LatestCriteriaList& getLatestUpdatedStats() const { return latestUpdatedStats_; }
    const LatestCriteriaList& getLatestUpdatedComparisonStats() const {
        return latestUpdatedComparisonStats_;
    }
    /// ClearAchievementComparisonUnit (0x005b4760 -> 0x005b2fb0): the
    /// comparison's criteria lists emptied.
    void clearAchievementComparisonLists() { latestUpdatedComparisonStats_.clear(); }
    /// Logout (0x005b4f00): both lists emptied.
    void clearLatestUpdatedStats() {
        latestUpdatedStats_.clear();
        latestUpdatedComparisonStats_.clear();
    }
    /// 0x005b0de0: a criteria of an achievement whose category is the
    /// Statistics tree's (category 1, or one below it).
    bool isStatisticCriteria(uint32_t criteriaId);

    /// Who the achievement comparison tab is looking at, or zero.
    /// When a timed pet runs out (SMSG_PET_SPELLS' duration); none for a
    /// permanent one.
    void setPetExpiry(std::chrono::steady_clock::time_point t) { petExpiry_ = t; }
    std::chrono::steady_clock::time_point petExpiry() const { return petExpiry_; }
    uint64_t getAchievementComparisonGuid() const { return achievementComparisonGuid_; }
    void setAchievementComparisonGuid(uint64_t guid) { achievementComparisonGuid_ = guid; }
    /// CMSG_QUERY_INSPECT_ACHIEVEMENTS for a player (0x005b1ab0).
    void queryInspectAchievements(uint64_t guid);

    // Server-triggered music callback - fires when SMSG_PLAY_MUSIC is received.
    // The soundId corresponds to a SoundEntries.dbc record. The receiver is
    // responsible for looking up the file path and forwarding to MusicManager.
    using PlayMusicCallback = std::function<void(uint32_t soundId)>;
    void setPlayMusicCallback(PlayMusicCallback cb) { playMusicCallback_ = std::move(cb); }

    // Server-triggered 2-D sound effect callback - fires when SMSG_PLAY_SOUND is received.
    // The soundId corresponds to a SoundEntries.dbc record.
    using PlaySoundCallback = std::function<void(uint32_t soundId)>;
    void setPlaySoundCallback(PlaySoundCallback cb) { playSoundCallback_ = std::move(cb); }

    // Server-triggered 3-D positional sound callback - fires for SMSG_PLAY_OBJECT_SOUND and
    // SMSG_PLAY_SPELL_IMPACT. Includes sourceGuid so the receiver can look up world position.
    using PlayPositionalSoundCallback = std::function<void(uint32_t soundId, uint64_t sourceGuid)>;
    void setPlayPositionalSoundCallback(PlayPositionalSoundCallback cb) { playPositionalSoundCallback_ = std::move(cb); }

    /// A SoundEntries row's sound where a unit is (0x004c6a40).
    using SoundAtUnitCallback = std::function<void(uint32_t soundId, uint64_t unitGuid)>;
    void setSoundAtUnitCallback(SoundAtUnitCallback cb) { soundAtUnitCallback_ = std::move(cb); }
    void playSoundAtUnit(uint32_t soundId, uint64_t unitGuid) const {
        if (soundAtUnitCallback_) soundAtUnitCallback_(soundId, unitGuid);
    }

    // UI error frame: prominent on-screen error messages (spell can't be cast, etc.)
    // Nothing for an empty text: 0x005216f0 raises UI_ERROR_MESSAGE /
    // UI_INFO_MESSAGE only when the worded line has a first character, so a
    // game error whose string the interface lacks says nothing at all.
    void addUIError(const std::string& msg) {
        if (msg.empty()) return;
        fireAddonEvent("UI_ERROR_MESSAGE", {msg});
    }
    /// A script that failed, shown on screen without telling any script about it.
    ///
    /// Deliberately not addUIError. That fires UI_ERROR_MESSAGE, which is a Lua
    /// event, and UIErrorsFrame is registered for it - so reporting a script
    /// error ran script, and if that script errored it was reported the same
    /// way. One broken handler fed itself as fast as the frame loop allowed
    /// until the process died, which is not what a Lua error looks like from
    /// outside and cost a long hunt through the renderer.
    ///
    /// UI_ERROR_MESSAGE is also the wrong event for this: it carries the game's
    /// own refusals - out of range, not enough mana - and the real client
    /// reports script errors somewhere else entirely.
    /// A Lua error in the interface. Logged where it is caught, and nothing
    /// more: the UI error callback this went through only plays the error
    /// sound - the interface draws error text itself - so every script error
    /// beeped as a failed cast does. The original client makes no sound for
    /// them, and a chat line that raised one beeped on every emote.
    void addScriptError([[maybe_unused]] const std::string& msg) {}
    void addUIInfoMessage(const std::string& msg) {
        if (msg.empty()) return;
        fireAddonEvent("UI_INFO_MESSAGE", {msg});
    }
    /// SMSG_TRIGGER_MOVIE (0x005235b0): PLAY_MOVIE with the file for this
    /// screen, or the complete at once when there is none.
    void triggerMovie(uint32_t movieId);
    /// GameMovieFinished (0x0051d590 -> 0x00518870): CMSG_COMPLETE_MOVIE,
    /// only while a server's movie is playing.
    void gameMovieFinished();
    void fireAddonEvent(const std::string& event, const std::vector<std::string>& args = {}) {
        if (addonEventCallback_) addonEventCallback_(event, args);
    }
    /// This client's own notices to the interface for the action bars'
    /// usability store, which lives with the Lua API (macros are shown
    /// there). Sent down the event route so they keep their place among the
    /// events around them; the interface takes them in and raises no event of
    /// that name. kNoticeActionUsability: the whole rewrite (0x005aa470,
    /// ACTIONBAR_UPDATE_USABLE when a slot's answer moved);
    /// kNoticeActionPower: its power leg (0x005a8d30).
    static constexpr const char* kNoticeActionUsability = "WOWEE_ACTION_USABILITY";
    static constexpr const char* kNoticeActionPower = "WOWEE_ACTION_POWER";
    /// kNoticeCastCheck: the whole cast check 0x0053cf10 (castCheckRescan),
    /// in its place among the field events.
    static constexpr const char* kNoticeCastCheck = "WOWEE_CAST_CHECK";
    /// 0x005aa470 asked for, where the client asks for it outside 0x0053cf10.
    void rewriteActionUsability() { fireAddonEvent(kNoticeActionUsability); }
    /// The same, with arguments that keep the type the client's format string
    /// gives them. It matters for an event the interface *compares*:
    /// COMBAT_TEXT_UPDATE's payload is tested as `arg3 > 0`, and Lua 5.1
    /// raises rather than coerces when a string meets a number there, so
    /// sending "120" where the client pushed %d would turn a fight into a
    /// script error on every hit.
    using AddonEventValuesCallback =
        std::function<void(const std::string&, const std::vector<combat_log::Arg>&)>;
    void setAddonEventValuesCallback(AddonEventValuesCallback cb) {
        addonEventValuesCallback_ = std::move(cb);
    }
    void fireAddonEventValues(const std::string& event, const std::vector<combat_log::Arg>& args) {
        if (addonEventValuesCallback_) addonEventValuesCallback_(event, args);
    }
    // Convenience: invoke a callback with a sound manager obtained from the renderer.
    template<typename ManagerGetter, typename Callback>
    void withSoundManager(ManagerGetter getter, Callback cb) {
        if (auto* ac = services_.audioCoordinator) {
            if (auto* mgr = (ac->*getter)()) cb(mgr);
        }
    }
    // Play the player character's spoken error response ("Not enough mana", ...)
    // using the active character's race/gender. Gated by the Character Speech setting.
    void playErrorSpeech(audio::PlayerErrorSpeech type);
    /// What a game error sounds like, by its GlobalStrings key, as the
    /// client's table of them says (0x005216f0): the character's line where
    /// it gives one (0x00986d00), else the SoundEntries row it names
    /// (0x004c74a0); nothing for the rest. ERR_BAG_FULL also triggers
    /// tutorial 0x39 there.
    void playGameErrorSound(std::string_view gameErrorKey);

    // Reputation change toast: factionName, delta, new standing
    using RepChangeCallback = std::function<void(const std::string& factionName, int32_t delta, int32_t standing)>;
    void setRepChangeCallback(RepChangeCallback cb) { repChangeCallback_ = std::move(cb); }

    // PvP honor credit callback (honorable kill or BG reward)
    using PvpHonorCallback = std::function<void(uint32_t honorAmount, uint64_t victimGuid, uint32_t victimRank)>;
    void setPvpHonorCallback(PvpHonorCallback cb) { pvpHonorCallback_ = std::move(cb); }

    // Item looted / received callback (SMSG_ITEM_PUSH_RESULT when showInChat is set)
    using ItemLootCallback = std::function<void(uint32_t itemId, uint32_t count, uint32_t quality, const std::string& name)>;
    void setItemLootCallback(ItemLootCallback cb) { itemLootCallback_ = std::move(cb); }


    // Quest turn-in completion callback
    using QuestCompleteCallback = std::function<void(uint32_t questId, const std::string& questTitle)>;
    void setQuestCompleteCallback(QuestCompleteCallback cb) { questCompleteCallback_ = std::move(cb); }

    // Mount state
    using MountCallback = std::function<void(uint32_t mountDisplayId)>;  // 0 = dismount
    void setMountCallback(MountCallback cb) { mountCallback_ = std::move(cb); }

    // Mount display changes for visible units other than the local character:
    // other players and creatures, which ride alike (0x00740450).
    using OtherPlayerMountCallback = std::function<void(uint64_t guid, uint32_t mountDisplayId)>;
    void setOtherPlayerMountCallback(OtherPlayerMountCallback cb) { otherPlayerMountCallback_ = std::move(cb); }

    // A player unit's OBJECT_FIELD_SCALE_X changed (0x0072d070, with the
    // old value): answers whether it no longer fits where it stands, so
    // CMSG_CANCEL_GROWTH_AURA is due (0x0072a560). See collision_fit.hpp.
    using GrowthFitCallback = std::function<bool(uint64_t guid, float oldScale)>;
    void setGrowthFitCallback(GrowthFitCallback cb) { growthFitCallback_ = std::move(cb); }
    /// Whether there is no room over the player for a mount of this display.
    using MountRoomCallback = std::function<bool(uint32_t mountDisplay)>;
    void setMountRoomCallback(MountRoomCallback cb) { mountRoomCallback_ = std::move(cb); }
    /// A mount come onto the player in the world, not with its creation: with
    /// no room over it, it gets down again (0x0073d5d0 -> 0x007412e0).
    void checkMountRoom(uint32_t mountDisplay);

    // Taxi terrain precaching callback

    // Taxi orientation callback (for mount rotation: yaw, pitch, roll in radians)
    using TaxiOrientationCallback = std::function<void(float yaw, float pitch, float roll)>;
    void setTaxiOrientationCallback(TaxiOrientationCallback cb) { taxiOrientationCallback_ = std::move(cb); }

    // Taxi landing position correction callback (canonical x, y, z). Application's
    // per-frame render-position sync only pulls from game state while onTaxi (see
    // its "Sync character render position" block) - once finishClientTaxiFlight()
    // clears onTaxiFlight_/taxiMountActive_, that sync stops, so a position
    // correction applied only to movementInfo/the entity (e.g. snapping to the
    // known-correct TaxiNodes.dbc position instead of a short-landed spline) never
    // reaches the renderer, which then stays authoritative at its last (wrong)
    // value. Live-confirmed: the landing clamp reads renderer->getCharacterPosition()
    // directly and kept computing from the pre-correction position even after
    // finishClientTaxiFlight() had already fixed movementInfo/the entity. This
    // callback lets MovementHandler push the corrected position straight to the
    // renderer at the same moment, without MovementHandler needing direct access
    // to rendering types.
    using PlayerPositionCorrectionCallback = std::function<void(float x, float y, float z)>;
    void setPlayerPositionCorrectionCallback(PlayerPositionCorrectionCallback cb) { playerPositionCorrectionCallback_ = std::move(cb); }

    // Callback for when taxi flight is about to start (after mounting delay, before movement begins)
    using TaxiFlightStartCallback = std::function<void()>;
    void setTaxiFlightStartCallback(TaxiFlightStartCallback cb) { taxiFlightStartCallback_ = std::move(cb); }

    // Callback fired when server sends SMSG_OPEN_LFG_DUNGEON_FINDER (open dungeon finder UI)
    using OpenLfgCallback = std::function<void()>;
    void setOpenLfgCallback(OpenLfgCallback cb) { openLfgCallback_ = std::move(cb); }

    bool isMounted() const { return currentMountDisplayId_ != 0; }
    bool isHostileAttacker(uint64_t guid) const;
    float getServerRunSpeed() const;
    /// The active mover's speeds: the player's, or a driven unit's own.
    MovementSpeeds moverSpeeds() const;
    float getServerWalkSpeed() const;
    float getServerSwimSpeed() const;
    float getServerSwimBackSpeed() const;
    float getServerFlightSpeed() const;
    float getServerFlightBackSpeed() const;
    float getServerRunBackSpeed() const;
    float getServerTurnRate() const;
    bool isPlayerRooted() const { return movementInfo.isPlayerRooted(); }
    bool isGravityDisabled() const { return movementInfo.isGravityDisabled(); }
    bool isFeatherFalling() const { return movementInfo.isFeatherFalling(); }
    bool isWaterWalking() const { return movementInfo.isWaterWalking(); }
    bool isPlayerFlying() const { return movementInfo.isPlayerFlying(); }
    // The player is *allowed* to fly (CAN_FLY set by a flying mount or .gm fly).
    // Drives flight-mode physics: FLYING is only set once actually airborne, so
    // gating flight on isPlayerFlying() left .gm fly unable to take off.
    bool canFly() const {
        return (movementInfo.flags & static_cast<uint32_t>(MovementFlags::CAN_FLY)) != 0;
    }
    bool isHovering() const { return movementInfo.isHovering(); }
    bool isSwimming() const { return movementInfo.isSwimming(); }
    // Set the character pitch angle (radians) for movement packets (flight / swimming).
    // Positive = nose up, negative = nose down.
    void setMovementPitch(float radians) { movementInfo.pitch = radians; }
    void dismount();
    /// In the air on a flying mount or not - see MovementHandler::setFlightAirborne.
    void setFlightAirborne(bool airborne);

    /// Accept the innkeeper's offer to make this the player's home. The prompt
    /// arrives as SMSG_BINDER_CONFIRM and this is the reply.
    void confirmBinder();
    /// An innkeeper's bind asked (0x006d2120): CONFIRM_BINDER with the area.
    void askBinder(uint64_t guid);
    /// ReportBug / ReportSuggestion (0x006b22a0): CMSG_BUG, type 0 a bug and
    /// 1 a suggestion, with the client's report in front of the text.
    void sendBugReport(uint32_t type, const std::string& text);

    /// The loading screen into the world has a tip (0x004d9c00): entered from the
    /// character selection, by a character that has been in it before. Asked once.
    bool takeLoadingTip() { return std::exchange(loadingTipDue_, false); }

    /// On a phone the first entry's DBC pre-load runs behind the loading
    /// screen (the world loader calls this), not in SMSG_LOGIN_VERIFY_WORLD's
    /// handler on the character selection, where nothing is drawn and no
    /// input answered meanwhile. A no-op when none is due (desktop).
    void runPendingDbcPreload() {
        if (std::exchange(dbcPreloadPending_, false)) preloadDBCCaches();
    }

    /// Account data (AccountData.cpp): the eight copies the realm keeps.
    static constexpr uint32_t kAccountDataTypes = 8;
    /// What the interface layer gives the sync for the copies it owns: the
    /// CVars (0, 1), the key bindings (2, 3) and the chat windows (7), each
    /// as text and taken back from text.
    struct AccountDataBridge {
        std::function<std::string(bool perCharacter)> config;
        std::function<void(bool perCharacter, const std::string&)> applyConfig;
        /// The character's CVars, of the file kept for it; whether there is one.
        std::function<bool(const std::string& path, bool keepWithout)> beginCharacterConfig;
        std::function<std::string(bool perCharacter)> bindings;
        std::function<void(bool perCharacter, const std::string&)> applyBindings;
        std::function<std::string()> chat;
        std::function<void(const std::string&)> applyChat;
    };
    void setAccountDataBridge(AccountDataBridge bridge) { accountDataBridge_ = std::move(bridge); }
    /// CMSG_READY_FOR_ACCOUNT_DATA_TIMES (0x004de390).
    void sendReadyForAccountDataTimes();
    /// Once a second: a copy changed here goes up.
    void tickAccountData(float dt);
    /// The report 0x006b22a0 writes: the machine, then the realm, account
    /// and character, map, zone, position, target and auras.
    std::string bugReportText() const;
    /// 0x007202c0: whether the player's model can show a tabard.
    [[nodiscard]] bool canShowTabard() const;
    /// 0x006d2500: the tabard designer asked for, refused where no tabard shows.
    void activateTabardVendor(uint64_t npc);

    // Taxi / Flight Paths
    bool isTaxiWindowOpen() const;
    void closeTaxi();
    void activateTaxi(uint32_t destNodeId);
    bool isOnTaxiFlight() const;
    bool isTaxiMountActive() const;
    bool isTaxiActivationPending() const;
    void forceClearTaxiAndMovementState();
    const std::string& getTaxiDestName() const;
    const ShowTaxiNodesData& getTaxiData() const;
    uint32_t getTaxiCurrentNode() const;

    using TaxiNode = MovementHandler::TaxiNode;
    using TaxiPathEdge = MovementHandler::TaxiPathEdge;
    using TaxiPathNode = MovementHandler::TaxiPathNode;
    const std::unordered_map<uint32_t, TaxiNode>& getTaxiNodes() const;
    bool isKnownTaxiNode(uint32_t nodeId) const;
    const TaxiMap& getTaxiMap() const;
    std::pair<float, float> taxiLegPosition(uint32_t nodeId) const;
    uint32_t getTaxiCostTo(uint32_t destNodeId) const;
    bool hasTaxiRouteTo(uint32_t destNodeId) const;
    std::vector<uint32_t> getTaxiRouteTo(uint32_t destNodeId) const;
    bool taxiNpcHasRoutes(uint64_t guid) const {
        auto it = taxiNpcHasRoutes_.find(guid);
        return it != taxiNpcHasRoutes_.end() && it->second;
    }
    /// What SMSG_TAXINODE_STATUS said of each flight master.
    const std::unordered_map<uint64_t, bool>& taxiNodeStatuses() const { return taxiNpcHasRoutes_; }
    /// A flight master SMSG_TAXINODE_STATUS said the player has not learned
    /// (0x006d5fc0: status 0 sets the unit's +0x94, which the minimap marks
    /// with ObjectIcons' cell 13).
    bool isTaxiNodeUnknown(uint64_t guid) const {
        auto it = taxiNpcHasRoutes_.find(guid);
        return it != taxiNpcHasRoutes_.end() && !it->second;
    }

    /// The minimap tracking menu's own entry chosen, an index into
    /// minimap_tracking::kOther, -1 for none (0xbeba64).
    int minimapOtherTracking() const { return minimapOtherTracking_; }
    void setMinimapOtherTracking(int index) { minimapOtherTracking_ = index; }

    // Vehicle (WotLK)
    bool isInVehicle() const { return vehicleId_ != 0; }
    uint32_t getVehicleId() const { return vehicleId_; }
    void sendRequestVehicleExit();
    void sendRequestVehicleSeatStep(bool next);
    void sendRequestVehicleSwitchSeat(uint64_t vehicleGuid, uint8_t seat);
    void sendEjectPassenger(uint64_t passengerGuid);
    /// The vehicle's aim: the unit it is read from and set on (0x005f9d20),
    /// a unit's pitch, a unit's Vehicle.dbc row, a pitch asked of a unit
    /// (0x005fb3a0), the events that show the aim (0x0074c5a0), and the
    /// power VehicleAimSetNormPower keeps (0x005f9f10).
    uint64_t vehicleAimUnit() const;
    /// The unit the client moves (DAT_00ca1238): the player, a vehicle it
    /// drives, or none.
    uint64_t activeMover() const;
    /// The unit the player possesses (0x006dd060): the one PLAYER_FARSIGHT names, once that has
    /// been said (CMSG_FAR_SIGHT), possessed (UNIT_FLAG 0x1000000) and charmed by the player, else
    /// made by it (0x004f7250); 0 for none. A vehicle's that the server has taken the moving of
    /// is this, and not the mover.
    uint64_t possessedUnit() const;
    /// Whether the active mover is a unit the player possesses (an Eye of
    /// Kilrogg, a mind-controlled unit) rather than a vehicle it rides: the
    /// keys move that unit while the player stays where it stood.
    bool moverPossessed() const;
    /// The player's own movement, kept aside while another unit moves.
    const MovementInfo& playerMovementInfo() const;
    /// The unit the camera looks at: the player, or its PLAYER_FARSIGHT
    /// object where that is in view.
    uint64_t cameraTarget() const;
    /// The object the listener is (0x007450b0): the active mover where it
    /// is a unit, else the player - and for the player, with far sight on
    /// (+0x1858 0x1), the PLAYER_FARSIGHT object where it is there.
    uint64_t listenerObject() const;
    /// Whether a server move spline carries the unit (+0xbc): SMSG_MONSTER_MOVE
    /// moves any unit so, the player among them (0x0073c8e0).
    bool onMoveSpline(uint64_t guid);
    /// The flags of a unit's running move spline (MoveSplineFlags).
    std::optional<uint32_t> moveSplineFlags(uint64_t guid);
    /// The unit's kept move spline's flags, 0x400 once run out (+0xbc).
    std::optional<uint32_t> keptMoveSplineFlags(uint64_t guid) const;
    /// A spell's AttributesEx (Spell.dbc +0x14).
    [[nodiscard]] uint32_t getSpellAttributesEx(uint32_t spellId) const;
    /// A spell's AttributesEx2.
    [[nodiscard]] uint32_t getSpellAttributesEx2(uint32_t spellId) const;
    /// A spell's AttributesEx7 (column 11, +0x2c).
    [[nodiscard]] uint32_t getSpellAttributesEx7(uint32_t spellId) const;
    /// An auto-repeating ranged spell of the player's going (+0xa38 0x200):
    /// set by a cast of one with AttributesEx2 0x20 (0x007fa2e0), cleared
    /// by SMSG_CANCEL_AUTO_REPEAT (0x00807560).
    [[nodiscard]] bool isAutoRepeating() const { return autoRepeating_; }
    /// Whether a change to this skill is said in chat (0x006da4a0): the race
    /// and class have a SkillRaceClassInfo row for it, without 0x402.
    [[nodiscard]] bool skillChangeAnnounced(uint32_t skillId) {
        const auto* rci = skillRaceClassInfo(skillId);
        return rci != nullptr && (rci->flags & 0x402u) == 0;
    }
    void setAutoRepeating(bool on) { autoRepeating_ = on; if (!on) autoRepeatSpellId_ = 0; }
    /// The repeating spell started (0x007fe130 answers it), which
    /// IsAutoRepeatSpell compares against.
    /// 0x006e4950 sets +0x1858 bit 2 and judges the binding mode.
    /// 0x00800a00: START_AUTOREPEAT_SPELL (0x1ad) only when the repeat spell
    /// (0x00d397d0) changes - the ranged-attack request beside it
    /// (0x00d397cc, 0x007fe140) is never set here.
    void startAutoRepeat(uint32_t spellId) {
        const bool changed = autoRepeatSpellId() != spellId;
        autoRepeating_ = true;
        autoRepeatSpellId_ = spellId;
        if (changed) fireAddonEvent("START_AUTOREPEAT_SPELL", {});
        judgeBindingMode();
    }
    [[nodiscard]] uint32_t autoRepeatSpellId() const { return autoRepeating_ ? autoRepeatSpellId_ : 0; }
    /// 0x00807560: a running auto-repeat spell (Auto Shot, Shoot) stopped -
    /// CMSG_CANCEL_AUTO_REPEAT_SPELL first when `tellServer`, then
    /// STOP_AUTOREPEAT_SPELL (event 0x1ae). Nothing when none is running.
    void stopAutoRepeat(bool tellServer);
    /// VEHICLE_ANGLE_UPDATE for the mover's row (0x005fa910).
    void fireVehicleAngleUpdate(float pitch);
    /// VehicleAimUp/DownStart/Stop (0x005fc8e0 -> 0x005fa170, 0x005fb1a0).
    void setVehicleAimKey(bool up, bool held);
    /// What VehicleAimIncrement steps from (0x005fb4b0).
    float vehicleAimBasePitch() const;
    float unitPitch(uint64_t guid) const;
    const vehicle::VehicleRecord* vehicleRowOf(uint64_t guid) const;
    void requestVehicleAim(uint64_t unit, float pitch);
    /// Whether a pitch was asked for (0x005fb3a0 -> 0x006fbf80, DAT_00ca0ab4)
    /// since the aim preview last looked; looking clears it (0x006fda20).
    bool takeVehicleAimAsked() {
        const bool asked = vehicleAimAsked_;
        vehicleAimAsked_ = false;
        return asked;
    }
    void announceVehicleAim();
    /// 0x00747fa0, before the driver asks for a seat change: the seat
    /// change is marked asked for the seated player.
    void askVehicleSeatChange();
    /// 0x0074ba40 for the active mover: its seat - or its driver's - is on
    /// the way or has a move held for the vehicle's animation, or its
    /// driver asked for a seat change.
    [[nodiscard]] bool moverHeldBySeat() const { return heldBySeat(activeMover()); }
    /// 0x0074ba40 for a unit: what holds the mover (its keys, 0x005fa060)
    /// also refuses the unit's casts (0x0080cce0).
    [[nodiscard]] bool heldBySeat(uint64_t unit) const;
    /// 0x0071d1f0: the SummonProperties Flags of what made the unit.
    [[nodiscard]] uint32_t summonPropertiesFlagsOf(uint64_t unitGuid);
    float vehicleAimPower() const { return vehicleAimPower_; }
    void setVehicleAimPower(float power) { vehicleAimPower_ = vehicle::clampAimPower(power); }
    /// Which units are vehicles and who sits in them (game/vehicle.hpp).
    vehicle::VehicleRoster& vehicleRoster() { return vehicleRoster_; }
    /// The cast each unit shows (+0xa5c, +0xa60, +0xa38 0x400 and 0x200,
    /// game/unit_cast_visual.hpp).
    cast_visual::Roster& castVisuals() { return castVisuals_; }
    const cast_visual::Roster& castVisuals() const { return castVisuals_; }
    /// What 0x00805330 and 0x007fa2e0 read of a spell: its attributes and
    /// whether its SpellVisual's PrecastKit animates.
    cast_visual::Spell castVisualSpell(uint32_t spellId) const;
    const vehicle::VehicleRoster& vehicleRoster() const { return vehicleRoster_; }

    // Vendor
    void openVendor(uint64_t npcGuid);
    void closeVendor();
    void buyItem(uint64_t vendorGuid, uint32_t itemId, uint32_t slot, uint32_t count);
    void buyItemInSlot(uint64_t vendorGuid, uint32_t itemId, uint32_t vendorSlot,
                       uint8_t wireBag, uint8_t wireSlot, uint32_t count);
    /// Gift wrapping (InventoryHandler): paper taken up, the item it wraps,
    /// and the end of it.
    bool wrappingItem() const;
    void wrapItemAt(uint8_t wireBag, uint8_t wireSlot);
    void cancelWrapping();
    void sellItem(uint64_t vendorGuid, uint64_t itemGuid, uint32_t count);
    void sellItemBySlot(int backpackIndex);
    void sellItemInBag(int bagIndex, int slotIndex);
    using BuybackItem = game::BuybackItem;
    /// `row` is the row number the buyback tab used.
    void buyBackItem(uint32_t row);
    void repairItem(uint64_t vendorGuid, uint64_t itemGuid);
    void repairAll(uint64_t vendorGuid, bool useGuildBank = false);
    uint32_t estimateRepairAllCost() const;
    /// What a tooltip says repairing one item costs (0x00584b20): its cost,
    /// less the open merchant's discount where the merchant's faction keeps
    /// a reputation - 5% friendly, 10% honored, 15% revered, 20% exalted, by
    /// how it regards the player (0x007279a0) - rounded.
    uint32_t itemRepairCostShown(uint64_t itemGuid) const;
    /// GetRepairAllCost (0x00585990): with a merchant that repairs (its
    /// UNIT_NPC_FLAGS 0x1000), the sum of itemRepairCostShown (0x00584b20:
    /// each item's cost less the merchant's discount, rounded) over what is
    /// worn (slots 0-18), the backpack and the bags' contents - not the bank,
    /// the keyring or an item with ITEM_FIELD_FLAGS 0x8 - and whether any of
    /// them is damaged. None without such a merchant.
    struct RepairAllCost {
        uint32_t cost = 0;
        bool damaged = false;
    };
    [[nodiscard]] std::optional<RepairAllCost> repairAllCost() const;
    /// The money an item tooltip offers for one held item (0x006277f0 ->
    /// OnTooltipAddMoney): its SellPrice less its repair cost (0x00708540),
    /// 1 where the repair would cost as much or more, times the stack.
    uint32_t itemSellPriceShown(uint64_t itemGuid, uint32_t itemId, uint32_t stackCount) const;
    /// The sale mirror, ring slots and all.  The interface's list is
    /// buybackRowCount / buybackRowAt - a row the realm has not confirmed into
    /// the ring is in this one and not in that.
    const std::deque<BuybackItem>& getBuybackItems() const;
    /// The realm's price for a buyback ring slot (74..85), from
    /// PLAYER_FIELD_BUYBACK_PRICE_1.  What the buyback row shows.  0 for a slot
    /// outside the ring, as the client answers 0 for an index past its twelve.
    uint32_t buybackFieldPrice(uint32_t wireSlot) const;
    /// The rows the buyback tab numbers, and the row it numbered - ring slots
    /// the realm confirmed, in publish order.  See InventoryHandler.
    uint32_t buybackRowCount() const;
    const BuybackItem* buybackRowAt(uint32_t row) const;
    /// Equip a held item into a named equipment slot. See InventoryHandler.
    void equipItemToSlot(uint64_t itemGuid, uint8_t equipSlot, bool confirmed = false);
    void autoEquipItemBySlot(int backpackIndex, bool confirmed = false);
    /// CMSG_SET_AMMO: put this entry in as the ammunition, or take it off with 0.
    void setAmmo(uint32_t itemId);
    /// The ammunition put in (PLAYER_AMMO_ID), zero for none.
    [[nodiscard]] uint32_t getAmmoId() const;
    void autoEquipItemInBag(int bagIndex, int slotIndex, bool confirmed = false);
    /// Would equipping this bind it? Asked by both interfaces before they put
    /// their own prompt up.
    bool equipWouldBindFromBackpack(int backpackIndex) const;
    bool equipWouldBindFromBag(int bagIndex, int slotIndex) const;
    void equipPendingItem(int index);
    void cancelPendingEquip(int index);
    void useItemBySlot(int backpackIndex, bool confirmed = false,
                       uint64_t unitTarget = 0);
    void useKeyringItem(int index, bool confirmed = false, uint64_t unitTarget = 0);
    /// What is worn in an equipment slot (0-based), used where it is worn.
    void useEquippedItem(int equipSlot, bool confirmed = false, uint64_t unitTarget = 0);
    void useItemInBag(int bagIndex, int slotIndex, bool confirmed = false,
                      uint64_t unitTarget = 0);

    // Item-targeted item use: sharpening stones, weightstones and weapon oils enchant
    // another item, so using one arms a targeting cursor instead of casting immediately.
    bool isAwaitingItemTarget() const;
    /// True while a used item is waiting for the player to click a unit.
    bool isAwaitingUnitTarget() const;
    uint32_t getPendingUnitTargetSourceItemId() const;
    void cancelUnitTargeting();
    void completeItemUseOnUnit(uint64_t targetUnitGuid);
    /// Arm the item-picking cursor for a spell that must be cast at an item.
    void beginSpellItemTargeting(uint32_t spellId, const std::string& spellName);
    uint32_t getPendingItemTargetSourceItemId() const;
    void cancelItemTargeting();
    void completeItemUseOnItem(uint64_t targetItemGuid, bool confirmed = false);
    void replaceEnchant();
    /// BindEnchant / EndRefund(1) / EndBoundTradeable("itemenchant"):
    /// 0x005210d0(item, 1), REPLACE_ENCHANT still asked.
    void bindEnchant();
    /// EndBoundTradeable("spellenchant"): the weapon spell that asked, cast
    /// again answered (0x005233d0 -> 0x0080da40).
    void endBoundTradeableSpell();

    /// Seconds until the server teleports the player out of an instance they
    /// are not valid for, or 0 when no such timer is running. The server sends
    /// the whole countdown once and then says nothing until it stops, so the
    /// remainder is worked out from when it arrived.
    int getInstanceBootTimeRemaining() const;

    // CMSG_OPEN_ITEM - for locked containers (lockboxes); server checks keyring automatically
    void openItemBySlot(int backpackIndex);
    void openItemInBag(int bagIndex, int slotIndex);
    void readItemBySlot(int backpackIndex);
    void readItemInBag(int bagIndex, int slotIndex);
    void destroyItem(uint8_t bag, uint8_t slot, uint8_t count = 1);
    void splitItem(uint8_t srcBag, uint8_t srcSlot, uint32_t count);
    void splitItemTo(uint8_t srcBag, uint8_t srcSlot,
                     uint8_t dstBag, uint8_t dstSlot, uint32_t count);
    void swapContainerItems(uint8_t srcBag, uint8_t srcSlot, uint8_t dstBag,
                            uint8_t dstSlot, bool applyLocally = true, bool confirmed = false);
    /// Tell every frame that draws from a bag to read it again.
    ///
    /// For a change made straight to the model rather than arriving from the
    /// server: nothing on screen holds bag contents of its own, so a layout
    /// that changes without this is correct and invisible.
    void notifyBagsChanged();

    /// Merge partial stacks, then order every bag slot, and send the moves.
    ///
    /// Lives here rather than in the window that used to own it because two
    /// things ask for it now: this client's own bag screen and the interface's
    /// SortBags(). One queue, drained a swap per tick - the server refuses a
    /// burst of them, and a sort is dozens.
    void sortBags();
    /// Send these one per tick rather than all at once.
    ///
    /// The server's flood protection drops a burst, which for a sequence of
    /// dot-commands means most of it silently does not happen. Same reason
    /// sortBags has a queue, and the same drain beside it.
    void queuePacedChat(std::vector<std::string> lines);
    /// How many of those are still waiting, so a caller can say so.
    size_t pacedChatRemaining() const { return pacedChatQueue_.size(); }

    /// Whether a sort is still sending. The button reads it to disable itself.
    /// One item sort at a time, whichever container it is over.
    ///
    /// Bags and the bank both move items with CMSG_SWAP_ITEM and the server
    /// takes them one at a time, so they share a queue rather than racing two.
    bool isSortingItems() const { return !sortSwapQueue_.empty(); }
    /// The bank, main slots and bank bags together. Mirrors sortBags: merge
    /// partial stacks, plan the swaps against the merged layout, show the
    /// result at once locally, and let the queue tell the server over the
    /// following ticks.
    void sortBank(int mainSlotCount);
    /// One bank bag, leaving the rest of the bank alone. No stack merging:
    /// pouring partials together across the bank is what Sort All is for, and
    /// doing it here would move items out of the bag being sorted.
    void sortBankBag(int bagIndex);
    void swapBagSlots(int srcBagIndex, int dstBagIndex);
    void useItemById(uint32_t itemId, uint64_t unitTarget = 0);
    /// A used glyph waiting for its socket, and putting it in one (counted
    /// from zero) - see InventoryHandler.
    bool isAwaitingGlyphTarget() const;
    uint32_t getPendingGlyphSpellId() const;
    void cancelGlyphTargeting();
    bool placePendingGlyph(uint32_t socketIndex);
    uint32_t getItemIdForSpell(uint32_t spellId) const;
    bool isVendorWindowOpen() const;
    const ListInventoryData& getVendorItems() const;
    void setVendorCanRepair(bool v);

    // Mail
    // ---- Item socketing ----
    // Flat accessors rather than the session struct: InventoryHandler is only
    // forward-declared here, and a nested type cannot cross that.
    bool isSocketingOpen() const;
    uint64_t getSocketItemGuid() const;
    uint32_t getSocketItemId() const;
    uint32_t getSocketPendingGemItemId(int index) const;
    uint64_t getSocketPendingGemGuid(int index) const;
    void openSocketing(uint64_t itemGuid);
    void closeSocketing();
    bool setSocketGem(int index, uint64_t gemGuid, uint32_t gemItemId);
    void acceptSockets();

    bool isMailboxOpen() const;
    const std::vector<MailMessage>& getMailInbox() const;
    std::string getMailDisplaySubject(const MailMessage& mail);
    /// The mature-language filter over a text that is no chat line
    /// (0x00509a50): a letter's subject and text.
    void filterMatureLanguage(std::string& text);
    int getSelectedMailIndex() const;
    void setSelectedMailIndex(int idx);
    bool isMailComposeOpen() const;
    void openMailCompose();
    void closeMailCompose();
    /// Whether the compose frame is showing, without clearing the draft.
    void setMailComposeShowing(bool showing);
    bool hasNewMail() const;
    void openMailbox(uint64_t guid);
    void closeMailbox();
    void sendMail(const std::string& recipient, const std::string& subject,
                  const std::string& body, uint64_t money, uint64_t cod = 0);

    // Mail attachments (max 12 per WotLK)
    static constexpr int MAIL_MAX_ATTACHMENTS = 12;
    struct MailAttachSlot {
        uint64_t itemGuid = 0;
        game::ItemDef item;
        uint8_t srcBag = 0xFF;   // source container for return
        uint8_t srcSlot = 0;
        [[nodiscard]] bool occupied() const { return itemGuid != 0; }
    };
    /// The row of the letter the item goes into, or -1 for "the first row with
    /// room" - the same choice InventoryHandler::attachAt makes.
    bool attachItemFromBackpack(int backpackIndex, int attachIndex = -1);
    bool attachItemFromBag(int bagIndex, int slotIndex, int attachIndex = -1);
    bool detachMailAttachment(int attachIndex);
    void clearMailAttachments();
    const std::array<MailAttachSlot, 12>& getMailAttachments() const;
    int getMailAttachmentCount() const;
    /// Attachments this realm's mail packet can actually carry - one on Vanilla,
    /// twelve from TBC on. The compose window used to offer twelve regardless
    /// and quietly send the first.
    void mailTakeMoney(uint32_t mailId);
    void mailTakeItem(uint32_t mailId, uint32_t itemGuidLow);
    void autoLootMail(uint32_t mailId);
    void mailDelete(uint32_t mailId);
    /// Send a letter back where it came from, with whatever is still attached.
    void mailReturnToSender(uint32_t mailId);
    void mailMarkAsRead(uint32_t mailId);
    void refreshMailList();
    /// CheckInbox (0x0056e440): the list at most once a minute.
    void checkInbox();
    /// GetInboxNumItems' second value: the mailbox's letters, shown or not.
    uint32_t getMailTotalCount() const;
    /// GetLatestThreeSenders (0x0056f3a0): the letters already at the
    /// mailbox among the server's latest three (a sender guid or entry set,
    /// no delay left), as letters for the inbox's sender name (0x0056d960):
    /// type, sender guid or entry and paper. A calendar letter's (5) sender
    /// is its guid here, so it comes back as type 0.
    std::vector<MailMessage> latestMailLetters() const;

    // Bank
    void openBank(uint64_t guid);
    void closeBank();
    void buyBankSlot();
    // Copper cost of the bank bag slot at the given 0-based index (BankBagSlotPrices.dbc).
    uint32_t getBankBagSlotPrice(int slotIndex) const;
    void depositItem(uint8_t srcBag, uint8_t srcSlot);
    void withdrawItem(uint8_t srcBag, uint8_t srcSlot);
    bool isBankOpen() const;
    uint64_t getBankerGuid() const;
    int getEffectiveBankSlots() const;
    int getEffectiveBankBagSlots() const;

    // Guild Bank
    void openGuildBank(uint64_t guid);
    void closeGuildBank();
    void queryGuildBankTab(uint8_t tabId);
    void buyGuildBankTab();
    void depositGuildBankMoney(uint32_t amount);
    void withdrawGuildBankMoney(uint32_t amount);
    void guildBankWithdrawItem(uint8_t tabId, uint8_t bankSlot, uint8_t destBag,
                               uint8_t destSlot, uint32_t splitCount = 0);
    bool guildBankDepositItem(uint8_t tabId, uint8_t bankSlot, uint8_t srcBag, uint8_t srcSlot, uint32_t split = 0);
    /// Rename a guild bank tab and pick its icon.
    void setGuildBankTabInfo(uint8_t tabId, const std::string& name, const std::string& icon);
    /// Ask for a tab's info text, and read back what arrived.
    void queryGuildBankText(uint8_t tabId);
    const std::string& getGuildBankTabText(uint8_t tabId) const;
    void guildBankDepositFromInventory(uint8_t srcBag, uint8_t srcSlot);
    bool isGuildBankOpen() const;
    const GuildBankData& getGuildBankData() const;
    /// The bank's balance as SMSG_GUILD_EVENT reports it, for guild members
    /// who are not the one standing at the banker.
    void setGuildBankMoney(uint64_t money);
    /// MSG_GUILD_BANK_MONEY_WITHDRAWN: ask for, and read back, the money the
    /// player may still take from the guild bank today (-1 is no limit).
    void requestGuildBankWithdrawMoney();
    int32_t getGuildBankWithdrawMoney() const;
    /// 0x005caa40: MSG_GUILD_PERMISSIONS, then MSG_GUILD_BANK_MONEY_WITHDRAWN.
    void requestGuildPermissions();
    /// The tabs the guild has bought (0x00c1dc0c), and setting it.
    uint8_t getGuildBankTabCount() const;
    void setGuildBankTabCount(uint8_t count);
    /// Guild event 0x10 (0x005a4220): a tab's new name and icon.
    void storeGuildBankTabInfo(uint8_t tab, const std::string& name, const std::string& icon);
    uint8_t getGuildBankActiveTab() const;
    void setGuildBankActiveTab(uint8_t tab);

    // Auction House
    void openAuctionHouse(uint64_t guid);
    void closeAuctionHouse();
    void auctionSearch(const std::string& name, uint8_t levelMin, uint8_t levelMax,
                       uint32_t quality, uint32_t itemClass, uint32_t itemSubClass,
                       uint32_t invTypeMask, uint8_t usableOnly, uint32_t offset = 0,
                       const std::vector<AuctionSortKey>& sort = {}, bool getAll = false);
    void auctionSellItem(int backpackIndex, uint32_t bid,
                         uint32_t buyout, uint32_t duration);
    void auctionSellItems(const std::vector<std::pair<uint64_t, uint32_t>>& sources, uint32_t bid,
                          uint32_t buyout, uint32_t duration);
    void auctionSellItemByGuid(uint64_t itemGuid, uint32_t stackCount, uint32_t bid,
                               uint32_t buyout, uint32_t duration);
    /// See InventoryHandler::auctionMultisellStart (0x0059f990/0x0059ba80).
    void auctionMultisellStart(std::vector<std::pair<uint64_t, uint32_t>> sources, uint32_t stackSize,
                               uint32_t stacks, uint32_t bid, uint32_t buyout, uint32_t duration);
    /// PlaceAuctionBid's checks and request (0x0059da40).
    void auctionBid(const AuctionEntry& auction, uint32_t bid);
    void auctionCancelItem(uint32_t auctionId);
    void auctionListOwnerItems(uint32_t offset = 0);
    void auctionListBidderItems(uint32_t offset = 0);
    void requestOwnerAuctions();
    void requestBidderAuctions(uint32_t page);
    [[nodiscard]] bool auctionListMayBeAsked(int list) const;
    bool isAuctionHouseOpen() const;
    /// The open auction house's AuctionHouse.dbc row (0x00c0f3f0), 0 when none.
    uint32_t getAuctionHouseId() const;
    uint64_t getAuctioneerGuid() const;
    const AuctionListResult& getAuctionBrowseResults() const;
    const AuctionListResult& getAuctionOwnerResults() const;
    const AuctionListResult& getAuctionBidderResults() const;
    /// Writable, for the one thing that reorders a result set in place: the
    /// panel's own column sort. The server sends a list and the client sorts
    /// it, which is what the real client does too, there is no re-query.
    ///
    /// These forward exactly as the const getters above do. They used to hand
    /// out this class's own copy while every reader took the inventory
    /// handler's, so the sort ran on a list nothing displayed and clicking a
    /// column header did nothing at all.
    AuctionListResult& auctionBrowseResultsRef();
    AuctionListResult& auctionOwnerResultsRef();
    AuctionListResult& auctionBidderResultsRef();
    int getAuctionActiveTab() const;
    void setAuctionActiveTab(int tab);
    float getAuctionSearchDelay() const;

    /// The recipes of the profession whose window is open, without an order: the known
    /// ones of its skill line, or those of the link it shows. Those whose item is not
    /// known yet are among them with `unknownItems` saying which items those are.
    std::vector<trade_skill::Recipe> getCraftingRecipes(std::vector<uint32_t>* unknownItems = nullptr) const;
    /// The rank a profession's window shows, and the most of it (0x005db810): the
    /// player's with the lasting bonus, or the link's. False where no window is open.
    bool getCraftingRank(int& rank, int& maxRank) const;
    /// Whose window is open where that is not the player's own (0x00c235e4), 0 otherwise.
    uint64_t getCraftingLinkGuid() const { return spellHandler_ ? spellHandler_->getCraftingLinkGuid() : 0; }
    /// A profession's link opened (0x005de300), what follows its "trade:".
    void openCraftingLink(const std::string& data) { if (spellHandler_) spellHandler_->openCraftingLink(data); }
    /// How many of an item the backpack and equipped bags hold together.
    uint32_t countItemInBags(uint32_t itemId) const;

    // Trainer
    bool isTrainerWindowOpen() const;
    /// 0x00596b00: with a trainer open, its services worked out again and
    /// TRAINER_UPDATE raised (the list restates itself when next read).
    void trainerServicesChanged();
    const TrainerListData& getTrainerSpells() const;
    void trainSpell(uint32_t spellId);
    void closeTrainer();
    const std::string& getSpellName(uint32_t spellId) const;
    const std::string& getSpellRank(uint32_t spellId) const;
    /// Returns the tooltip/description text from Spell.dbc (empty if unknown or has no text).
    const std::string& getSpellDescription(uint32_t spellId) const;
    /// Fill the $-tokens of a description as 0x00579e50 does, for the player:
    /// every letter of its switch, "$/N;" and "$*N;", another spell's number,
    /// "${...}" (0x00579980), "$<name>" and "$?" choices. What it cannot use
    /// is left behind a "$", as 0x0057aaf0 leaves it. `selfSpellId` supplies
    /// the spell an index-only token like $s1 means.
    /// The evaluator's window onto this client, for $<name> and ${}.
    SpellDescriptionContext descriptionContext(uint32_t spellId,
                                               const std::string* declarations) const;
    /// The same for a description worked out with `stacks` and, for an aura's
    /// tooltip (`aura`), without the talents' modifiers on its values.
    SpellDescriptionContext descriptionContext(uint32_t spellId, const std::string* declarations,
                                               int stacks, bool aura) const;
    /// A variable of 0x005782d0's table other than the magnitudes, $d and
    /// $t ("a1", "h", "AP", "SPH", "MWS" ...) for a spell of the player's.
    bool descriptionVariable(uint32_t spellId, const std::string& name, int stacks, bool aura,
                             double& out) const;
    std::string formatSpellDescription(uint32_t selfSpellId, const std::string& raw) const;
    /// An aura's description as 0x00625350 has it written (0x0057abc0 with
    /// the aura's level and stack count): $s, $m, $M and $o at the level the
    /// aura was cast at - for the spell's own tokens not held to its
    /// MaxLevel - and times `stacks`.
    /// `aura` false is the spell tooltip's own (formatSpellDescription), which
    /// the talents' modifiers reach.
    std::string formatAuraDescription(uint32_t selfSpellId, const std::string& raw, int auraLevel,
                                      int stacks, bool aura = true) const;
    // SpellFocusObject.dbc name ("Anvil", "Cooking Fire", ...) for
    // requires-spell-focus cast failures; empty if unknown.
    const std::string& getSpellFocusName(uint32_t focusId) const;
    /// SpellMechanic.dbc's name for a mechanic, null when it has no row.
    const std::string* getSpellMechanicName(uint32_t mechanicId) const;
    /// The mechanic of the player's first aura of those types (0x00804430).
    uint32_t playerAuraMechanic(std::initializer_list<uint32_t> auraTypes) const;
    // TotemCategory.dbc name ("Blacksmith Hammer", "Mining Pick", ...) for
    // totem-category cast failures; empty if unknown.
    const std::string& getTotemCategoryName(uint32_t categoryId) const;
    const int32_t* getSpellEffectBasePoints(uint32_t spellId) const;
    float getSpellDuration(uint32_t spellId) const;
    std::string getEnchantName(uint32_t enchantId) const;
    /// SpellItemEnchantment Flags & 1: an enchant that binds the item.
    bool enchantSoulbinds(uint32_t enchantId) const;
    /// The gem item an enchantment came out of; 0 when it is not a gem.
    uint32_t getEnchantGemItem(uint32_t enchantId) const;
    /// The template entry of an item this client is holding, by guid. Zero when
    /// the guid names nothing in the player's own inventory or bank.
    /// Has this item already bound to its owner? ITEM_FIELD_FLAGS bit 0x1.
    /// What was paid for an item, and how long is left to hand it back.
    ///
    /// The server answers CMSG_ITEM_REFUND_INFO with this and nothing keeps
    /// it until asked - so the whole record is a reply to a question, and the
    /// question is only worth asking about an item the player is looking at.
    struct ItemRefundInfo {
        uint32_t money = 0;
        uint32_t honor = 0;
        uint32_t arena = 0;
        std::array<std::pair<uint32_t, uint32_t>, 5> items{};  ///< id, count
        /// The player's played time at the purchase (record +0x38, the
        /// answer's last field: the realm's total played time less the
        /// item's age). The window is two hours of played time after it, so
        /// logging out does not run it down.
        uint32_t playedAtPurchase = 0;
    };
    /// The seconds left to hand an item back; 0 past the two hours (0x1c20) or without a record.
    [[nodiscard]] uint32_t itemRefundLeft(uint64_t itemGuid) const;
    /// Ask the server what an item cost. The answer arrives asynchronously and
    /// lands in the map below.
    void requestItemRefundInfo(uint64_t itemGuid);
    /// An item object of the player's created (0x0070aa40): one whose
    /// template carries flag 0x1000 (refundable) asks for its refund record
    /// at once, or as soon as the template arrives.
    void noteItemObjectCreated(uint64_t itemGuid, uint32_t entry, uint64_t ownerGuid);
    /// The item template `entry` arrived: the items created while it was
    /// unknown are looked at now.
    void itemTemplateArrivedForRefund(uint32_t entry);
    /// Any item object made (0x0070aa40, once its template is known): its
    /// name - with its random property unless wrapped (0x00706d70) - is filed
    /// for its entry in the name table (0x00ca1168) unless the name is there.
    void noteItemObjectName(uint32_t entry, int32_t randomPropertyId, bool wrapped);
    /// 0x00709de0: an item named by its exact name, case-blind (0x0053f3b0)
    /// - only items whose objects were made, not every cached template; 0
    /// for none.
    [[nodiscard]] uint32_t itemEntryByName(const std::string& name) const;
    /// 0x00709e20: a name the spell list takes (0x00541df0) leaves the item
    /// name table.
    void forgetItemName(const std::string& name);
    /// Hand an item back for what was paid for it.
    void refundItem(uint64_t itemGuid);
    const ItemRefundInfo* getItemRefundInfo(uint64_t itemGuid) const {
        auto it = itemRefundInfo_.find(itemGuid);
        return (it != itemRefundInfo_.end()) ? &it->second : nullptr;
    }
    /// True once the request has gone out, so the interface asks once per item
    /// rather than once per frame it is hovered.
    bool refundInfoRequested(uint64_t itemGuid) const {
        return itemRefundAsked_.count(itemGuid) != 0;
    }

    /// 0x00708520: ITEM_FIELD_FLAGS 0x1, or an enchant that binds it
    /// (0x007073e0: not a charter, one of the twelve enchant slots holding a
    /// SpellItemEnchantment row with Flags 0x1).
    bool isItemSoulbound(uint64_t guid) const;
    /// The durability alerts' pass (0x005e90d0): each of the twelve worked
    /// out again, UPDATE_INVENTORY_ALERTS when one moved,
    /// UPDATE_INVENTORY_DURABILITY always, and the low and broken tutorials.
    void updateInventoryAlerts();
    /// The alert GetInventoryAlertStatus answers, held since the last pass;
    /// `index` from 1.
    [[nodiscard]] int inventoryAlert(int index) const {
        return index >= 1 && index <= static_cast<int>(inventoryAlerts_.size())
                   ? inventoryAlerts_[static_cast<size_t>(index - 1)] : 0;
    }
    /// ITEM_FIELD_FLAGS of an item this client holds: 0x1 soulbound, 0x100
    /// bound but still tradeable. 0 for one it does not.
    uint32_t getItemFieldFlags(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return it != onlineItems_.end() ? it->second.flags : 0u;
    }
    /// What an item's lock says on its tooltip (0x007086b0): whether one of
    /// the player's spells opens locks of its kind, that spell's value and
    /// what the lock wants of it, and whether it is encrypted (kind 20).
    struct ItemLockShown {
        bool hasSpell = false;
        bool encrypted = false;
        int32_t value = 0;
        int32_t required = 0;
    };
    std::optional<ItemLockShown> itemLockShown(uint32_t lockId, int32_t itemLevel);
    /// What a game object's world tooltip says (0x00626720): its name, the
    /// LOCKED line where GAMEOBJECT_FLAGS says locked, coloured by the lock
    /// walk (0x0070f160), and what its lock's first slot asks for when that
    /// slot's Action fits the object as it is (0x0070ef30, 0x0070ef90).
    struct GameObjectTooltipFacts {
        uint32_t entry = 0;
        std::string name;
        bool flaggedLocked = false;
        /// The lock walk: nothing opens it, the spell and its value against
        /// what the slot wants, the key carried.
        bool locked = false;
        uint32_t spell = 0;
        int32_t value = 0;
        int32_t required = 0;
        uint32_t keyItem = 0;
        /// The first slot's Type (1 item, 2 skill, 3 spell) where it fits,
        /// else 0, with its Index.
        uint32_t requirementType = 0;
        uint32_t requirementIndex = 0;
        /// LockType.dbc's name for a skill slot, "UNKNOWN" for none.
        std::string lockTypeName;
        /// For a spell slot: the spell's reagents.
        uint32_t reagentItem[8] = {};
        uint32_t reagentCount[8] = {};
        /// The template's six quest items (after its size).
        std::array<uint32_t, 6> questItems{};
        /// A destructible building's (type 33) health, GAMEOBJECT_BYTES_1
        /// byte 3 out of 255; -1 for any other object.
        int destructibleHealth = -1;
    };
    std::optional<GameObjectTooltipFacts> gameObjectTooltipFacts(uint64_t guid);
    /// What an item this client holds has left by SMSG_ITEM_TIME_UPDATE, in
    /// seconds (0x007070b0: the time at +0x3a0 that 0x00707070 set, less
    /// now; 0 when none came or it has run out). The tooltip's ITEM_DURATION.
    uint32_t itemTimeLeft(uint64_t guid) const;
    /// SMSG_ITEM_TIME_UPDATE (0x006e6330 -> 0x00707070): the item's end is
    /// now plus the seconds, none at 0; nothing for an item not held.
    void noteItemTimeUpdate(uint64_t guid, int32_t seconds);
    /// ITEM_FIELD_DURATION of an item this client holds, 0 when unknown.
    uint32_t getItemDurationByGuid(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return it != onlineItems_.end() ? it->second.duration : 0u;
    }
    /// ITEM_FIELD_SPELL_CHARGES[index] of an item this client holds, 0 when
    /// unknown.
    int32_t getItemSpellCharges(uint64_t guid, int index = 0) const {
        auto it = onlineItems_.find(guid);
        if (it == onlineItems_.end() || index < 0 || index >= 5) return 0;
        return it->second.spellCharges[static_cast<size_t>(index)];
    }
    uint32_t getItemEntryByGuid(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return (it != onlineItems_.end()) ? it->second.entry : 0;
    }
    /// The skill's own name, by SkillLine.dbc id.
    const std::string& getSkillLineName(uint32_t skillLineId) const;
    /// Returns the DispelType for a spell (0=none,1=magic,2=curse,3=disease,4=poison,5+=other)
    uint8_t getSpellDispelType(uint32_t spellId) const;
    /// Returns true if the spell can be interrupted by abilities like Kick/Counterspell.
    /// False for spells with SPELL_ATTR_EX_NOT_INTERRUPTIBLE (attrEx bit 4 = 0x10).
    bool isSpellInterruptible(uint32_t spellId) const;
    /// True for a spell that is never cast - a talent's passive effect, a
    /// permanent aura. The spell book draws these without a cast border and
    /// refuses to put them on the action bar.
    bool isSpellPassive(uint32_t spellId) const;
    /// Spell.dbc Attributes, the base word; nothing for a spell not in it.
    std::optional<uint32_t> getSpellAttributes(uint32_t spellId) const;
    /// The SpellVisual the client shows for a spell (0x007fa290, see
    /// spell_visual_choice.hpp); 0 for none.
    uint32_t getSpellVisualId(uint32_t spellId) const;
    /// The visual a unit's cast of the spell shows: for a ranged spell
    /// (Attributes 0x2) the spell's own completed from the caster's ranged
    /// weapon's ItemDisplayInfo SpellVisualID (0x00720f80).
    uint32_t getUnitSpellVisualId(uint64_t casterGuid, uint32_t spellId) const;
    /// The ItemDisplayInfo id of the unit's ranged weapon (vfunc +0x134(2)), 0 for none.
    /// The display and inventory type of the item a unit shows in a hand, 2 its
    /// ranged slot (vfunc +0x134, +0x12c); zeros for none.
    struct HeldItemDisplay {
        uint32_t displayId = 0;
        uint32_t inventoryType = 0;
    };
    [[nodiscard]] HeldItemDisplay heldItemDisplay(uint64_t unitGuid, uint32_t hand) const;
    uint32_t rangedWeaponDisplayId(uint64_t unitGuid) const;
    /// 0x00804cc0: whether a missile of the cast a dynamic object carries
    /// (DYNAMICOBJECT_CASTER, SPELLID, CASTTIME) still flies.
    bool isSpellMissileInFlight(uint64_t caster, uint32_t spellId, uint32_t castTime) const;
    /// What a spell is aimed at (0x007fe1b0): 2 enemies, 1 friends, 0 neither.
    uint32_t getSpellTargetKind(uint32_t spellId) const;
    /// Whether one of a spell's effects shapeshifts (aura 36) into `form`
    /// (0x00726ce0).
    bool spellShapeshiftsInto(uint32_t spellId, uint8_t form) const;
    /// What cancelling the player's aura of a spell does about the form in
    /// effect (0x00802f80).
    FormAuraCancel formAuraCancelFor(uint32_t spellId) const;
    /// The creature a spell mounts its caster on: the misc value of its first
    /// effect applying aura 78 (0x006f9670); 0 for none.
    uint32_t getSpellMountCreature(uint32_t spellId) const;
    /// Whether any of a spell's effects applies aura 78, Mounted
    /// (0x00724820 reads EffectApplyAuraName alone).
    bool spellAppliesMountedAura(uint32_t spellId) const;
    /// The aura vision a spell's aura on a unit asks of the player, and the
    /// player's own (PLAYER_FIELD_BYTES2's high byte): game::aura_vision.
    uint32_t spellRequiredVision(uint32_t spellId) const;
    uint32_t playerAuraVision() const;
    /// Whether any of a spell's effects applies the given aura (0x007fde50).
    bool spellAppliesAura(uint32_t spellId, uint32_t auraType) const;
    /// Spell.dbc EffectApplyAuraName of effect k (0-2), 0 for none.
    uint32_t spellEffectAuraType(uint32_t spellId, int k) const;
    /// Spell.dbc Effect of effect k (0-2), 0 for none.
    uint32_t spellEffectType(uint32_t spellId, int k) const;
    /// Recruit-a-friend. 0x006de9e0: whether the player may grant that unit a
    /// level, 0 or the SMSG_REFER_A_FRIEND_FAILURE reason (8, 4, 1, 5, 7, 2, 6, 3).
    int referAFriendGrantCheck(uint64_t guid) const;
    /// 0x006d7590: the recruit-a-friend link - the player object's
    /// UNIT_DYNAMIC_FLAGS 0x40, else the party/raid stats record's status
    /// 0x100, else the friend row's status 0x08.
    bool referAFriendLinked(uint64_t guid) const;
    /// 0x006d7630: whether the player may summon that unit (8, 1, 9, 13, 10, 11).
    int referAFriendSummonCheck(uint64_t guid) const;
    /// 0x005219e0: a reason said as its ERR_ line (9 with the name).
    void sayReferAFriendError(int reason, const std::string& name);
    /// SummonFriend (0x00523260): a refusal said - 9 and 13 with the name
    /// from the cache, or once it arrives (0x0067d770 / 0x00523210) - or
    /// CMSG_SET_SELECTION to the friend (0x00518dc0, the target itself
    /// untouched), the summon spell cast at them and the selection back.
    void summonFriend(uint64_t guid);
    /// A name query answered: SummonFriend refusals waiting for it are said.
    void onReferAFriendNameKnown(uint64_t guid, const std::string& name);
    /// GrantLevel's send (0x00523160): CMSG_GRANT_LEVEL with the packed guid.
    void grantLevel(uint64_t guid);
    /// The learned spell with effect 152 (SUMMON_RAF_FRIEND, 0x00542030 case
    /// 0x98 keeps it at 0x00be7d88), 0 for none.
    uint32_t summonFriendSpell() const;
    /// Returns the school bitmask for the spell from Spell.dbc
    /// (0x01=Physical, 0x02=Holy, 0x04=Fire, 0x08=Nature, 0x10=Frost, 0x20=Shadow, 0x40=Arcane).
    /// Returns 0 if unknown.
    uint32_t getSpellSchoolMask(uint32_t spellId) const;
    /// Returns the Spell.dbc Targets bitmask (SpellCastTargetFlags) for the spell.
    /// 0x10 = TARGET_FLAG_ITEM, meaning the spell must be cast onto another item.
    uint32_t getSpellTargetFlags(uint32_t spellId) const;
    /// Spell.dbc's EffectImplicitTargetA - what the spell aims at.
    ///
    /// Not the same question as getSpellTargetFlags: that column is zero for
    /// most spells, bandages included, so it cannot say whether one needs a
    /// target. This one carries it.
    uint32_t getSpellImplicitTargetA(uint32_t spellId) const;
    bool isSpellKnownToClient(uint32_t spellId) const;
    // Spell.dbc TargetAuraState (aura state the target must be in; 0 = no requirement).
    uint32_t getSpellTargetAuraState(uint32_t spellId) const;

    struct TrainerTab {
        std::string name;
        std::vector<const TrainerSpell*> spells;
    };
    const std::vector<TrainerTab>& getTrainerTabs() const;
    const ItemQueryResponseData* getItemInfo(uint32_t itemId) const {
        auto it = itemInfoCache_.find(itemId);
        return (it != itemInfoCache_.end()) ? &it->second : nullptr;
    }
    const std::unordered_map<uint32_t, ItemQueryResponseData>& getItemInfoCache() const { return itemInfoCache_; }
    /// Where the WDB caches go (<folder>/<locale>/itemcache.wdb, as 12340's
    /// Cache\WDB). Empty: nothing is kept between runs.
    void setWdbFolder(std::string folder) { wdbFolder_ = std::move(folder); }
    /// An item answer's record after its id, kept for the next run; a
    /// not-found answer (empty) drops the kept one (0x0067cbd0).
    void keepItemRecord(uint32_t entry, std::vector<uint8_t> payload) {
        keepWdbRecord(WdbKind::Item, entry, std::move(payload));
    }
    void dropItemRecord(uint32_t entry) { dropWdbRecord(WdbKind::Item, entry); }
    /// The same for the other answer caches: the payload as the file holds it
    /// (WdbCache::payloadHoldsId).
    void keepWdbRecord(WdbKind kind, uint32_t id, std::vector<uint8_t> payload);
    void dropWdbRecord(WdbKind kind, uint32_t id);
    /// An answer just handled, kept as its record (the bytes from start to
    /// end, less the id where the file does not hold it) - or, not found,
    /// its kept record dropped.
    void keepWdbAnswer(WdbKind kind, const network::Packet& packet, size_t start, size_t end, uint32_t id,
                       bool found);
    /// The cache files read, the first time only (0x0067ba40..0x0067f1c0
    /// read each once, at start-up).
    void readWdbOnce();
    /// The kept item answers put into the item cache as if they had just come.
    void loadItemWdb();
    /// A query the client would send, answered from its kept record instead
    /// (12340's caches hand a held record out without asking): the answer is
    /// handled on the next update as the server's would be. False when no
    /// record is kept - the caller asks the server.
    bool answerFromWdb(WdbKind kind, uint32_t id);
    /// The answers answerFromWdb queued, handled now.
    void answerKeptQueries();
    /// Every cache file written whose answers changed (0x0066a980 and its
    /// siblings).
    void saveWdbCaches();
    /// What the game's caches hold, for /mem: one row per cache (its name with
    /// the entry count in brackets, and an estimate of its bytes - node,
    /// struct and strings, core/memory_estimate.hpp). Query answers (item,
    /// creature, game object, quest), the WDB records kept for the files,
    /// player names, spell names and the other DBC lookups. Main thread.
    void cacheMemory(std::vector<std::pair<std::string, uint64_t>>& out) const;
    /// A trainer service's description waiting on the item it makes
    /// (0x005959d0 asks with 0x00593ca0 as the answer's callback), which
    /// says TRAINER_DESCRIPTION_UPDATE when the item arrives.
    void awaitTrainerDescriptionItem(uint32_t entry) {
        if (entry == 0) return;
        trainerDescriptionItems_.insert(entry);
        ensureItemInfo(entry);
    }
    /// Whether that was waiting, and no longer is.
    bool takeTrainerDescriptionItem(uint32_t entry) { return trainerDescriptionItems_.erase(entry) > 0; }
    /// A quest reward item said in chat as the turn-in does (0x006d0e10 ->
    /// 0x006cd8c0): ERR_QUEST_REWARD_ITEM_S with its link, or
    /// ERR_QUEST_REWARD_ITEM_MULT_IS with the count above one - once the item
    /// is known, asked for when it is not.
    void announceQuestRewardItem(uint32_t itemId, uint32_t count);
    /// The item a waiting reward line wanted has arrived.
    void questRewardItemArrived(uint32_t itemId);
    // Request item info from server if not already cached/pending
    void ensureItemInfo(uint32_t entry) {
        if (entry == 0 || itemInfoCache_.count(entry) || pendingItemQueries_.count(entry)) return;
        queryItemInfo(entry, 0);
    }
    /// 12340's item-name cache (0x0067c3e0 / 0x0067c570, itemnamecache.wdb),
    /// apart from the item cache: the name and inventory type of an item, as
    /// SMSG_ITEM_NAME_QUERY_RESPONSE carries them. The tooltip's set block
    /// counts and names the set's pieces from it (0x006277f0).
    struct ItemNameRecord {
        std::string name;
        uint32_t inventoryType = 0;
    };
    /// The record held for an item - from this run's answers or kept from an
    /// earlier run - or null.
    const ItemNameRecord* getItemNameRecord(uint32_t itemId);
    /// CMSG_ITEM_NAME_QUERY for an item with no record, once while it is out
    /// (0x0067c3e0 with a callback -> 0x00668ad0: id, then the callback's
    /// guid, none here). WOWEE_ITEM_NAME_RECEIVED says when it came.
    void queryItemName(uint32_t itemId);
    void handleItemNameQueryResponse(network::Packet& packet);
    uint64_t getBackpackItemGuid(int index) const {
        if (index < 0 || index >= static_cast<int>(backpackSlotGuids_.size())) return 0;
        return backpackSlotGuids_[index];
    }
    uint64_t getEquipSlotGuid(int slot) const {
        if (slot < 0 || slot >= static_cast<int>(equipSlotGuids_.size())) return 0;
        return equipSlotGuids_[slot];
    }
    // Returns the permanent and temporary enchant IDs for an item by GUID (0 if unknown).
    std::pair<uint32_t, uint32_t> getItemEnchantIds(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        if (it == onlineItems_.end()) return {0, 0};
        return {it->second.permanentEnchantId, it->second.temporaryEnchantId};
    }
    /// The same of the first such item carried.
    [[nodiscard]] std::pair<uint32_t, uint32_t> carriedItemEnchants(uint32_t itemId) const {
        const auto item = findCarriedItem(itemId);
        return item ? getItemEnchantIds(item->guid) : std::pair<uint32_t, uint32_t>{};
    }
    /// The temporary enchant's ms left - the run-out time
    /// SMSG_ITEM_ENCHANT_TIME_UPDATE set for the item's slot 1 (0x00707120),
    /// not the duration field run down - and its charges (0x005e82c0).
    std::pair<uint32_t, uint32_t> getItemTempEnchantTime(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        if (it == onlineItems_.end()) return {0, 0};
        return {itemEnchantTimeLeft(guid, 1), it->second.temporaryEnchantCharges};
    }
    /// Whether the temporary enchant's duration field is set: 0x005eaca0 pushes
    /// nil for the time left when it is 0 (0x005e8290 reads the field itself).
    bool itemTempEnchantHasDuration(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return it != onlineItems_.end() && it->second.temporaryEnchantMs != 0;
    }
    // Returns the socket gem enchant IDs (3 slots; 0 = empty socket) for an item by GUID.
    /// The enchant in the item's prismatic slot (ITEM_FIELD_ENCHANTMENT 6):
    /// a socket added to it, a belt buckle's (0x006277f0's walk).
    uint32_t getItemPrismaticEnchant(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        return it != onlineItems_.end() ? it->second.enchantIds[6] : 0u;
    }
    /// 0x00708ac0: an item that is not a charter (template flag 0x2000) with
    /// an enchant in ITEM_FIELD_ENCHANTMENT slot 0, 2, 3 or 6 - the slots it
    /// reads (+0x40, +0x58, +0x64, +0x88). Such an item's refund window no
    /// longer counts (mail 0x0056fff0, tooltip 0x006277f0, socketing 0x005c50e0).
    bool itemCarriesEnchant(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        if (it == onlineItems_.end()) return false;
        if (const auto info = itemInfoCache_.find(it->second.entry);
            info != itemInfoCache_.end() && (info->second.itemFlags & 0x2000u) != 0)
            return false;
        const auto& e = it->second.enchantIds;
        return e[0] != 0 || e[2] != 0 || e[3] != 0 || e[6] != 0;
    }
    std::array<uint32_t, 3> getItemSocketEnchantIds(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        if (it == onlineItems_.end()) return {};
        return it->second.socketEnchantIds;
    }
    /// The six instance numbers a link for this item carries, as the client
    /// reads them off the item **object** (0x0061e3a0; the offsets and the field
    /// names are written out beside itemChatLink).  Empty for an item WoWee has
    /// never had a field block for - a template link, which is what the client
    /// builds through 0x0061e360 for its ammo square and for a unit it is
    /// looking at rather than its own character.
    ///
    /// The realm's flag bit 3 is the client's own test, applied here rather than
    /// in the formatter so that a link built from a record which never carried
    /// flags - a guild bank slot, a mail attachment - is not gated on a bit it
    /// was never sent.  What that flag means is not pinned; what it does is:
    /// with it set the client writes zero for the enchant, all three gems, the
    /// property and the seed.
    ItemLinkInstance itemLinkInstance(uint64_t guid) const {
        auto it = onlineItems_.find(guid);
        if (it == onlineItems_.end()) return {};
        const auto& item = it->second;
        if (item.flags & 0x8u) return {};
        ItemLinkInstance inst;
        inst.enchantId        = item.permanentEnchantId;
        inst.gems             = item.socketEnchantIds;
        inst.randomPropertyId = item.randomPropertyId;
        inst.seed             = item.suffixFactor;   // ITEM_FIELD_PROPERTY_SEED
        return inst;
    }
    /// The row for one slot of another player's gear, out of the visible-item
    /// fields alone: 0x006de360's **fallback** record, which the client builds
    /// whenever its inspected-record cache is not for the unit being asked about
    /// - which is every player in range who is not the one in the inspect window.
    /// So a link, a tooltip and a model for a passing player are answered from
    /// these fields with no inspect request at all, and the two numbers the pair
    /// can name are the entry and the permanent enchant; the gems, the property
    /// and the seed stay zero because the fields do not carry them (see
    /// visible_item_fields.hpp for the pair and the record layout).
    ///
    /// False for a slot the fields say is empty, which is what the client's own
    /// callers test - `record+0x08 != 0` - before they read anything else.
    /// Inspected gear is the richer row and asks for
    /// inspectedPlayerItemInstancesRef() instead; the two are never mixed, just
    /// as the client uses one record or the other.
    bool visibleItemRecord(uint64_t guid, int slot, uint32_t& entry,
                           ItemLinkInstance& inst) const {
        if (slot < 0 || slot >= 19) return false;
        const auto it = otherPlayerVisibleItemEntries_.find(guid);
        if (it == otherPlayerVisibleItemEntries_.end()) return false;
        entry = visibleItemEntryField(it->second[static_cast<size_t>(slot)]);
        if (entry == 0) return false;
        ItemLinkInstance row;
        const auto eit = otherPlayerVisibleItemEnchants_.find(guid);
        if (eit != otherPlayerVisibleItemEnchants_.end()) {
            row.enchantId = visibleItemEnchantField(eit->second[static_cast<size_t>(slot)]);
        }
        inst = row;
        return true;
    }
    /// The inspected unit's row for a slot: the entry the inspect stream named
    /// and the instance numbers that came in the same block.  Empty entry when
    /// nothing has been inspected for that unit.
    uint32_t inspectedItemRecord(uint64_t guid, int slot, ItemLinkInstance& inst) const {
        if (slot < 0 || slot >= 19) return 0;
        const auto it = inspectedPlayerItemEntries_.find(guid);
        if (it == inspectedPlayerItemEntries_.end()) return 0;
        const auto instIt = inspectedPlayerItemInstances_.find(guid);
        if (instIt != inspectedPlayerItemInstances_.end()) inst = instIt->second[static_cast<size_t>(slot)];
        return it->second[static_cast<size_t>(slot)];
    }
    uint64_t getVendorGuid() const;

    /**
     * Set callbacks
     */
    void setOnSuccess(WorldConnectSuccessCallback callback) { onSuccess = std::move(callback); }
    void setOnFailure(WorldConnectFailureCallback callback) { onFailure = std::move(callback); }

    /**
     * Update - call regularly (e.g., each frame)
     *
     * @param deltaTime Time since last update in seconds
     */
    void update(float deltaTime);
    void updateNetworking();
    void updateTimers(float deltaTime);
    void updateEntityInterpolation(float deltaTime);
    /// The time now, for the next update: it goes by the clock's time since
    /// the last one - its timers, the taxi, the units on their moves. The
    /// client runs a unit's spline by the clock - its elapsed time is now less
    /// the time it started (FUN_0098ca00: spline +0x28 = now - +0x24, +0x24
    /// set to the world time by FUN_0098c770) - so a long frame moves it as
    /// far as the time that passed. Without it, the update's own delta is used.
    void setUnitClock(std::chrono::steady_clock::time_point now) { unitClockNow_ = now; }
    /// How long ago by the clock the units' moves stand where they do: since
    /// the time they were last moved on to (updateEntityInterpolation). 0
    /// where nothing gives the updates a clock.
    [[nodiscard]] float sinceUnitsAdvanced() const;
    void updateTaxiAndMountState(float deltaTime);
    void updateAutoAttack();

    /**
     * Reset DBC-backed caches so they reload from new expansion data.
     * Called by Application when the expansion profile changes.
     */
    void resetDbcCaches();

    // ═══════════════════════════════════════════════════════════════════
    //  Domain handler access - public accessors for friend-class elimination
    // ═══════════════════════════════════════════════════════════════════

    // ── Handler & Subsystem Accessors (unique_ptr → raw pointer) ─────
    network::WorldSocket* getSocket() override { return socket.get(); }
    const network::WorldSocket* getSocket() const { return socket.get(); }
    ChatHandler* getChatHandler() { return chatHandler_.get(); }
    CombatHandler* getCombatHandler() { return combatHandler_.get(); }
    MovementHandler* getMovementHandler() { return movementHandler_.get(); }
    SpellHandler* getSpellHandler() { return spellHandler_.get(); }
    const SpellHandler* getSpellHandler() const { return spellHandler_.get(); }
    QuestHandler* getQuestHandler() { return questHandler_.get(); }
    InventoryHandler* getInventoryHandler() { return inventoryHandler_.get(); }

    // ── Mutable Accessors for Members with Existing Const Getters ────
    void setTargetGuidRaw(uint64_t g) { targetGuid = g; }
    uint64_t& lastTargetGuidRef() { return lastTargetGuid; }
    uint64_t& focusGuidRef() { return focusGuid; }
    uint64_t& mouseoverGuidRef() { return mouseoverGuid_; }
    MovementInfo& movementInfoRef() { return movementInfo; }
    Inventory& inventoryRef() { return inventory; }

    // ── Core / Session ───────────────────────────────────────────────
    uint32_t getBuild() const { return build; }
    const std::vector<uint8_t>& getSessionKey() const override { return sessionKey; }
    auto& charactersRef() { return characters; }
    /// Show an appearance on the player's own model without telling the server.
    ///
    /// The barber shop's preview: the styles are cycled locally and only the
    /// Accept button sends anything. The character record is what the model is
    /// built from, so this writes there and asks for the rebuild - the same
    /// path a confirmed change takes, which is why the preview and the result
    /// cannot look different.
    /// False when there is no record to write to, which is the one way this can
    /// quietly do nothing.
    bool previewPlayerAppearance(uint32_t appearanceBytes, uint8_t facialFeatures) {
        // Keyed the way the reader is keyed. The model is rebuilt from
        // getActiveCharacter(), which finds the record by activeCharacterGuid_,
        // so writing to any other record is a change nothing draws.
        const uint64_t guid = activeCharacterGuid_ != 0 ? activeCharacterGuid_ : playerGuid;
        for (auto& ch : characters) {
            if (ch.guid != guid) continue;
            ch.appearanceBytes = appearanceBytes;
            ch.facialFeatures = facialFeatures;
            if (playerModelRebuildCallback_) playerModelRebuildCallback_();
            return true;
        }
        return false;
    }
    /// What the player's unit wears now, as the realm set it: PLAYER_BYTES
    /// and PLAYER_BYTES_2's first byte (a field a block left out is zero).
    /// False before the player's fields have arrived. The barber starts from
    /// these and puts them back when the chair is left (0x0052e9f0), so a
    /// paid style stays whatever the character record held.
    bool getPlayerAppearanceFromFields(uint32_t& appearanceBytes, uint8_t& facialFeatures) const;
    auto& updateFieldTableRef() { return updateFieldTable_; }
    auto& lastPlayerFieldsRef() { return lastPlayerFields_; }
    auto& timeSinceLastPingRef() { return timeSinceLastPing; }
    auto& activeCharacterGuidRef() { return activeCharacterGuid_; }

    // ── Character & Appearance ───────────────────────────────────────
    auto& chosenTitleBitRef() { return chosenTitleBit_; }
    auto& cloakVisibleRef() { return cloakVisible_; }
    auto& helmVisibleRef() { return helmVisible_; }
    /// The four extra action bars as the realm keeps them for the character:
    /// PLAYER_FIELD_BYTES byte 2, bits 0-3 (bottom left, bottom right, right,
    /// right 2), which GetActionBarToggles reads (0x005a8790). Empty until the
    /// player's fields have arrived.
    [[nodiscard]] std::optional<uint8_t> getActionBarToggles() const { return actionBarToggles_; }
    auto& actionBarTogglesRef() { return actionBarToggles_; }
    using ActionBarTogglesCallback = std::function<void(uint8_t)>;
    void setActionBarTogglesCallback(ActionBarTogglesCallback cb) { actionBarTogglesCallback_ = std::move(cb); }
    auto& actionBarTogglesCallbackRef() { return actionBarTogglesCallback_; }
    auto& currentMountDisplayIdRef() { return currentMountDisplayId_; }
    auto& mountAuraSpellIdRef() { return mountAuraSpellId_; }
    /// Spell of the aura currently keeping the player mounted, 0 when on foot.
    /// Pressing this one again is a dismount, not a second mount.
    uint32_t getMountAuraSpellId() const { return mountAuraSpellId_; }
    auto& shapeshiftFormIdRef() { return shapeshiftFormId_; }
    auto& playerRaceRef() { return playerRace_; }
    auto& serverPlayerLevelRef() { return serverPlayerLevel_; }

    // ── AFK / DND ────────────────────────────────────────────────────
    auto& afkMessageRef() { return afkMessage_; }
    auto& afkStatusRef() { return afkStatus_; }
    auto& dndMessageRef() { return dndMessage_; }
    auto& dndStatusRef() { return dndStatus_; }

    // ── Movement & Transport ─────────────────────────────────────────
    auto& onTaxiFlightRef() { return onTaxiFlight_; }
    auto& taxiLandingCooldownRef() { return taxiLandingCooldown_; }
    auto& taxiMountActiveRef() { return taxiMountActive_; }
    auto& taxiStartGraceRef() { return taxiStartGrace_; }
    auto& vehicleIdRef() { return vehicleId_; }
    auto& playerTransportGuidRef() { return playerTransportGuid_; }
    auto& playerTransportOffsetRef() { return playerTransportOffset_; }
    auto& playerTransportStickyGuidRef() { return playerTransportStickyGuid_; }
    auto& playerTransportStickyTimerRef() { return playerTransportStickyTimer_; }
    auto& transportAttachmentsRef() { return transportAttachments_; }

    // ── Inventory & Equipment ────────────────────────────────────────
    auto& actionBarRef() { return actionBar; }
    auto& backpackSlotGuidsRef() { return backpackSlotGuids_; }
    auto& equipSlotGuidsRef() { return equipSlotGuids_; }
    auto& keyringSlotGuidsRef() { return keyringSlotGuids_; }
    auto& containerContentsRef() { return containerContents_; }
    auto& invSlotBaseRef() { return invSlotBase_; }
    auto& packSlotBaseRef() { return packSlotBase_; }
    auto& visibleItemEntryBaseRef() { return visibleItemEntryBase_; }
    auto& visibleItemLayoutVerifiedRef() { return visibleItemLayoutVerified_; }
    auto& visibleItemStrideRef() { return visibleItemStride_; }
    auto& itemInfoCacheRef() { return itemInfoCache_; }
    auto& lastEquipDisplayIdsRef() { return lastEquipDisplayIds_; }
    auto& onlineEquipDirtyRef() { return onlineEquipDirty_; }
    auto& onlineItemsRef() { return onlineItems_; }
    auto& inspectedPlayerItemEntriesRef() { return inspectedPlayerItemEntries_; }
    auto& inspectedPlayerItemInstancesRef() { return inspectedPlayerItemInstances_; }
    auto& otherPlayerVisibleDirtyRef() { return otherPlayerVisibleDirty_; }
    auto& otherPlayerVisibleItemEntriesRef() { return otherPlayerVisibleItemEntries_; }
    auto& otherPlayerVisibleItemEnchantsRef() { return otherPlayerVisibleItemEnchants_; }
    auto& otherPlayerMoveTimeMsRef() { return otherPlayerMoveTimeMs_; }
    auto& pendingItemPushNotifsRef() { return pendingItemPushNotifs_; }
    auto& pendingItemQueriesRef() { return pendingItemQueries_; }
    auto& pendingMoneyDeltaRef() { return pendingMoneyDelta_; }
    auto& pendingMoneyDeltaTimerRef() { return pendingMoneyDeltaTimer_; }
    auto& localLootStateRef() { return localLootState_; }

    // ── Combat & Player Stats ────────────────────────────────────────
    auto& comboPointsRef() { return comboPoints_; }
    auto& comboTargetRef() { return comboTarget_; }
    auto& petComboPointsRef() { return petComboPoints_; }
    auto& petComboTargetRef() { return petComboTarget_; }
    /// The pet's combo points on a unit, the player's target for none
    /// (0x005d3520).
    uint8_t petComboPointsOn(uint64_t unit) const {
        if (unit == 0) unit = targetGuid;
        return unit == petComboTarget_ ? petComboPoints_ : 0;
    }
    auto& isRestingRef() { return isResting_; }
    /// The account block of the last SMSG_AUTH_RESPONSE, for the three
    /// bindings that read it (GetBillingTimeRemaining, GetBillingPlan and
    /// GetBillingTimeRested). Empty - all zero, `present` false - until a
    /// response carried one.
    auto& accountStateRef() { return accountState_; }
    const AccountState& accountState() const { return accountState_; }
    /// The PvP flag's decay deadline (0 = none), the client's object+0x1940.
    auto& pvpFlagDeadlineMsRef() { return pvpFlagDeadlineMs_; }
    int64_t pvpFlagDeadlineMs() const { return pvpFlagDeadlineMs_; }
    auto& playerArenaPointsRef() { return playerArenaPoints_; }
    auto& playerArmorRatingRef() { return playerArmorRating_; }
    auto& playerBlockPctRef() { return playerBlockPct_; }
    auto& playerExpertiseRef() { return playerExpertise_; }
    auto& playerOffhandExpertiseRef() { return playerOffhandExpertise_; }
    auto& playerManaRegenRef() { return playerManaRegen_; }
    auto& playerManaRegenCastingRef() { return playerManaRegenCasting_; }
    auto& playerCombatRatingsRef() { return playerCombatRatings_; }
    auto& playerCritPctRef() { return playerCritPct_; }
    auto& playerDodgePctRef() { return playerDodgePct_; }
    auto& playerHealBonusRef() { return playerHealBonus_; }
    auto& playerHonorPointsRef() { return playerHonorPoints_; }
    auto& playerMeleeAPRef() { return playerMeleeAP_; }
    auto& playerMoneyCopperRef() { return playerMoneyCopper_; }
    auto& playerNextLevelXpRef() { return playerNextLevelXp_; }
    auto& playerParryPctRef() { return playerParryPct_; }
    auto& playerRangedAPRef() { return playerRangedAP_; }
    auto& playerRangedCritPctRef() { return playerRangedCritPct_; }
    auto* playerResistancesArr() { return playerResistances_; }
    auto& playerRestedXpRef() { return playerRestedXp_; }
    auto* playerSpellCritPctArr() { return playerSpellCritPct_; }
    auto* playerSpellDmgBonusArr() { return playerSpellDmgBonus_; }
    auto& playerStatsArr() { return playerStats_; }
    auto& playerXpRef() { return playerXp_; }

    /// 0x0053cf10's usability rescan, the half the stealth and aura-state
    /// watchers run: every form the player knows asked again whether it can be
    /// cast at all. Not the question predictedPowerUsability asks - that one is
    /// only whether there is the power for the form. True when one of the bar's
    /// buttons changed its mind, which is when the client names
    /// UPDATE_SHAPESHIFT_USABLE - once for the bar, not once per button.
    bool shapeshiftCastabilityChanged();
    /// The same rescan's other half: the reactive spells that can be cast now and could
    /// not before, by their names (COMBAT_TEXT_UPDATE "SPELL_ACTIVE").
    std::vector<std::string> reactiveSpellsRescan();
    /// The whole rescan 0x0053cf10 with its events, raised at once: the
    /// reactive spells, the forms, SPELL_UPDATE_USABLE.
    void castCheckRescan();

    // ── Skills ───────────────────────────────────────────────────────
    auto& playerSkillsRef() { return playerSkills_; }
    auto& skillLineAbilityLoadedRef() { return skillLineAbilityLoaded_; }
    auto& skillLineCategoriesRef() { return skillLineCategories_; }
    auto& skillCategoryNamesRef() { return skillCategoryNames_; }
    auto& skillCategorySortRef() { return skillCategorySort_; }
    auto& skillLineIconsRef() { return skillLineIcons_; }
    auto& skillLineDescriptionsRef() { return skillLineDescriptions_; }
    const std::string& getSkillDescription(uint32_t skillId) const {
        static const std::string kNone;
        auto it = skillLineDescriptions_.find(skillId);
        return it != skillLineDescriptions_.end() ? it->second : kNone;
    }
    auto& skillLineDbcLoadedRef() { return skillLineDbcLoaded_; }
    auto& skillLineNamesRef() { return skillLineNames_; }
    auto& spellToSkillLineRef() { return spellToSkillLine_; }

    // ── Spells & Talents ─────────────────────────────────────────────
    auto& spellFlatModsRef() { return spellFlatMods_; }
    auto& spellPctModsRef() { return spellPctMods_; }
    auto& spellNameCacheRef() { return spellNameCache_; }
    const auto& spellNameCacheRef() const { return spellNameCache_; }
    /// The $name=expression declarations a spell's description draws on, or
    /// empty. Keyed by SpellDescriptionVariables.dbc id.
    auto& spellDescriptionVariablesRef() { return spellDescriptionVariables_; }
    auto& spellNameCacheLoadedRef() { return spellNameCacheLoaded_; }

    // ── Quests & Achievements ────────────────────────────────────────
    auto& completedQuestsRef() { return completedQuests_; }
    auto& npcQuestStatusRef() { return npcQuestStatus_; }
    auto& achievementDatesRef() { return achievementDates_; }
    auto& achievementNameCacheRef() { return achievementNameCache_; }
    auto& achievementCriterionByIdRef() { return achievementCriterionById_; }
    auto& achievementSharedCacheRef() { return achievementSharedCache_; }
    auto& earnedAchievementsRef() { return earnedAchievements_; }

    // ── Social, Chat & Contacts ──────────────────────────────────────
    auto& contactsRef() { return contacts_; }
    auto& friendGuidsRef() { return friendGuids_; }
    auto& friendsCacheRef() { return friendsCache; }
    auto& ignoreCacheRef() { return ignoreCache; }
    auto& ignoreListGuidsRef() { return ignoreListGuids_; }
    auto& lastContactListCountRef() { return lastContactListCount_; }
    auto& lastContactListMaskRef() { return lastContactListMask_; }
    auto& lastWhisperSenderRef() { return lastWhisperSender_; }
    auto& lastWhisperSenderGuidRef() { return lastWhisperSenderGuid_; }
    std::vector<MailMessage>& mailInboxRef();

    // ── World, Map & Zones ───────────────────────────────────────────
    auto& currentMapIdRef() { return currentMapId_; }
    auto& mapInstanceTypeCacheRef() { return mapInstanceTypeCache_; }
    auto& inInstanceRef() { return inInstance_; }
    auto& playerDifficultyRef() { return playerDifficulty_; }
    auto& worldStateMapIdRef() { return worldStateMapId_; }
    auto& worldStatesRef() { return worldStates_; }
    auto& worldStateZoneIdRef() { return worldStateZoneId_; }
    auto& minimapPingsRef() { return minimapPings_; }
    /// Drops the points of interest the quest handler is holding.
    ///
    /// This handed out a reference to a list of its own. getGossipPois
    /// forwards to QuestHandler, so clearing through the reference left
    /// the markers the map draws exactly where they were.
    /// The point SMSG_GOSSIP_POI named last, for the eight minutes the client
    /// keeps it (0x007f4870) and until it is reached (dropGossipPoint).
    [[nodiscard]] const GossipPoi* gossipPoint() const;
    void dropGossipPoint();
    void clearGossipPois();
    auto& playerExploredZonesRef() { return playerExploredZones_; }
    auto& hasPlayerExploredZonesRef() { return hasPlayerExploredZones_; }
    auto& factionStandingsRef() { return factionStandings_; }
    auto& initialFactionsRef() { return initialFactions_; }

    // ── Corpse & Home Bind ───────────────────────────────────────────
    auto& corpseGuidRef() { return corpseGuid_; }
    /// 0x00524a30, as the ghost flag changes (0x006df710) and as a world is
    /// entered (0x00528010): where the corpse lies is forgotten, and a ghost
    /// asks for it (MSG_CORPSE_QUERY). Whether the player was at it, which
    /// CORPSE_OUT_OF_RANGE follows.
    bool refreshCorpsePlace();
    /// 0x00523db0 with no map: no corpse on the map or the minimap. The same.
    bool forgetCorpsePlace();
    /// 0x0051f690 with no map: no graveyard named, as the ghost comes back to
    /// life (0x006df710) and as a world is entered.
    void forgetDeathRelease() { deathReleaseValid_ = false; }
    auto& corpseReclaimAvailableMsRef() { return corpseReclaimAvailableMs_; }
    auto& hasHomeBindRef() { return hasHomeBind_; }
    auto& homeBindMapIdRef() { return homeBindMapId_; }
    auto& homeBindPosRef() { return homeBindPos_; }

    // ── Area Triggers ────────────────────────────────────────────────
    auto& areaTriggerDbcLoadedRef() { return areaTriggerDbcLoaded_; }
    auto& areaTriggerMsgsRef() { return areaTriggerMsgs_; }
    auto& areaTriggersRef() { return areaTriggers_; }

    // ── Death & Resurrection ─────────────────────────────────────────
    auto& playerDeadRef() { return playerDead_; }
    auto& releasedSpiritRef() { return releasedSpirit_; }
    auto& repopPendingRef() { return repopPending_; }
    auto& lastRepopRequestMsRef() { return lastRepopRequestMs_; }
    auto& pendingSpiritHealerGuidRef() { return pendingSpiritHealerGuid_; }
    auto& resurrectCasterGuidRef() { return resurrectCasterGuid_; }
    auto& resurrectPendingRef() { return resurrectPending_; }
    auto& resurrectRequestPendingRef() { return resurrectRequestPending_; }
    auto& selfResAvailableRef() { return selfResAvailable_; }

    // ── Summon & Battlefield ─────────────────────────────────────────
    auto& pendingSummonRequestRef() { return pendingSummonRequest_; }
    auto& summonerGuidRef() { return summonerGuid_; }
    auto& summonerNameRef() { return summonerName_; }
    auto& summonAreaIdRef() { return summonAreaId_; }
    auto& summonTimeoutSecRef() { return summonTimeoutSec_; }
    auto& bfMgrInvitePendingRef() { return bfMgrInvitePending_; }

    // ── Pet & Stable ─────────────────────────────────────────────────
    auto& petActionSlotsRef() { return petActionSlots_; }
    auto& petAutocastSpellsRef() { return petAutocastSpells_; }
    auto& petAutocastableSpellsRef() { return petAutocastableSpells_; }
    auto& petCommandRef() { return petCommand_; }
    auto& petGuidRef() { return petGuid_; }
    /// The player's controlled units as the client lists them (0x00c23500,
    /// 0x005d3390(i)); the pet is the first. SMSG_PET_GUIDS sets the list
    /// (0x005d6550); the pet SMSG_PET_SPELLS names moves to its front, a
    /// list of its own when it is not on it, and none empties it (0x005d6900).
    void setActivePet(uint64_t guid) {
        if (guid != petGuid_) petPossessed_ = false;   // 0x005d6900
        if (guid == 0) {
            petGuidList_.clear();
        } else if (auto it = std::find(petGuidList_.begin(), petGuidList_.end(), guid); it != petGuidList_.end()) {
            std::iter_swap(petGuidList_.begin(), it);
        } else {
            petGuidList_.assign(1, guid);
        }
        petGuid_ = petGuidList_.empty() ? 0 : petGuidList_.front();
    }
    void setPetGuidList(std::vector<uint64_t> guids) {
        petGuidList_ = std::move(guids);
        petGuid_ = petGuidList_.empty() ? 0 : petGuidList_.front();
    }
    auto& petReactRef() { return petReact_; }
    auto& petSpellListRef() { return petSpellList_; }
    auto& stabledPetsRef() { return stabledPets_; }
    auto& stableMasterGuidRef() { return stableMasterGuid_; }
    auto& stableNumSlotsRef() { return stableNumSlots_; }
    auto& stableWindowOpenRef() { return stableWindowOpen_; }
    /// The stable pet clicked (0x00c0f6d0): -1 the pet that is out, else the
    /// stabled pet's number, 0 none. Every stable list clears it (0x005a11a0).
    auto& stableSelectionRef() { return stableSelection_; }

    // ── Trainer, GM & Misc ───────────────────────────────────────────
    auto& gmTicketActiveRef() { return gmTicketActive_; }
    auto& gmTicketTextRef() { return gmTicketText_; }
    auto& activeTotemSlotsRef() { return activeTotemSlots_; }
    /// The per-unit aura lists SpellHandler keeps, which the interface reads.
    std::unordered_map<uint64_t, std::vector<AuraSlot>>& unitAurasCacheRef();

    // ── Tab Cycling ──────────────────────────────────────────────────
    auto& tabCycleIndexRef() { return tabCycleIndex; }
    auto& tabCycleListRef() { return tabCycleList; }
    auto& tabCycleStaleRef() { return tabCycleStale; }

    // ── UI & Event Callbacks ─────────────────────────────────────────
    auto& addonEventCallbackRef() { return addonEventCallback_; }
    auto& combatLogEventCallbackRef() { return combatLogEventCallback_; }
    auto& appearanceChangedCallbackRef() { return appearanceChangedCallback_; }
    auto& playerModelRebuildCallbackRef() { return playerModelRebuildCallback_; }
    auto& chatBubbleCallbackRef() { return chatBubbleCallback_; }
    auto& creatureDespawnCallbackRef() { return creatureDespawnCallback_; }
    auto& creatureMoveCallbackRef() { return creatureMoveCallback_; }
    auto& creatureSpawnCallbackRef() { return creatureSpawnCallback_; }
    auto& emoteAnimCallbackRef() { return emoteAnimCallback_; }
    auto& emoteSoundCallbackRef() { return emoteSoundCallback_; }
    auto& unitReactionSoundCallbackRef() { return unitReactionSoundCallback_; }
    auto& petActionSoundCallbackRef() { return petActionSoundCallback_; }
    auto& petDismissSoundCallbackRef() { return petDismissSoundCallback_; }
    auto& unitStandStateCallbackRef() { return unitStandStateCallback_; }
    auto& gameObjectDespawnCallbackRef() { return gameObjectDespawnCallback_; }
    /// The destroy callback, or the despawn one where there is none.
    auto& gameObjectDestroyCallbackRef() {
        return gameObjectDestroyCallback_ ? gameObjectDestroyCallback_ : gameObjectDespawnCallback_;
    }
    auto& gameObjectInfoCallbackRef() { return gameObjectInfoCallback_; }
    auto& dynamicObjectSpawnCallbackRef() { return dynamicObjectSpawnCallback_; }
    auto& dynamicObjectDespawnCallbackRef() { return dynamicObjectDespawnCallback_; }
    auto& gameObjectMoveCallbackRef() { return gameObjectMoveCallback_; }
    auto& gameObjectSpawnCallbackRef() { return gameObjectSpawnCallback_; }
    auto& gameObjectStateCallbackRef() { return gameObjectStateCallback_; }
    auto& hearthstonePreloadCallbackRef() { return hearthstonePreloadCallback_; }
    auto& itemLootCallbackRef() { return itemLootCallback_; }
    auto& knockBackCallbackRef() { return knockBackCallback_; }
    auto& moverEventCallbackRef() { return moverEventCallback_; }
    auto& spellCastBeginCallbackRef() { return spellCastBeginCallback_; }
    auto& unitAttackSwingCallbackRef() { return unitAttackSwingCallback_; }
    auto& meleeHitCallbackRef() { return meleeHitCallback_; }
    auto& attackStopCallbackRef() { return attackStopCallback_; }
    auto& spellMissCallbackRef() { return spellMissCallback_; }
    auto& mountCallbackRef() { return mountCallback_; }
    auto& npcDeathCallbackRef() { return npcDeathCallback_; }
    auto& unitDiedCallbackRef() { return unitDiedCallback_; }
    auto& npcRespawnCallbackRef() { return npcRespawnCallback_; }
    auto& openLfgCallbackRef() { return openLfgCallback_; }
    auto& otherPlayerMountCallbackRef() { return otherPlayerMountCallback_; }
    auto& growthFitCallbackRef() { return growthFitCallback_; }
    auto& playerDespawnCallbackRef() { return playerDespawnCallback_; }
    auto& playerEquipmentCallbackRef() { return playerEquipmentCallback_; }
    auto& playerSpawnCallbackRef() { return playerSpawnCallback_; }
    auto& corpseSpawnCallbackRef() { return corpseSpawnCallback_; }
    auto& corpseLootableCallbackRef() { return corpseLootableCallback_; }
    auto& pvpHonorCallbackRef() { return pvpHonorCallback_; }
    auto& questCompleteCallbackRef() { return questCompleteCallback_; }
    auto& questProgressCallbackRef() { return questProgressCallback_; }
    auto& repChangeCallbackRef() { return repChangeCallback_; }
    auto& spellCastAnimCallbackRef() { return spellCastAnimCallback_; }
    auto& spellCastFailedCallbackRef() { return spellCastFailedCallback_; }
    auto& taxiFlightStartCallbackRef() { return taxiFlightStartCallback_; }
    auto& taxiOrientationCallbackRef() { return taxiOrientationCallback_; }
    auto& playerPositionCorrectionCallbackRef() { return playerPositionCorrectionCallback_; }
    auto& transportMoveCallbackRef() { return transportMoveCallback_; }
    auto& unitJumpCallbackRef() { return unitJumpCallback_; }
    auto& unitMoveFlagsCallbackRef() { return unitMoveFlagsCallback_; }
    auto& worldEntryCallbackRef() { return worldEntryCallback_; }

    // ── Methods moved from private (domain handler use) ──────────────
    void addCombatText(CombatTextEntry::Type type, int32_t amount, uint32_t spellId,
                       bool isPlayerSource, uint8_t powerType = 0,
                       uint64_t srcGuid = 0, uint64_t dstGuid = 0, bool spellFlag = false, bool periodic = false);
    bool shouldLogSpellstealAura(uint64_t casterGuid, uint64_t victimGuid, uint32_t spellId);
    /// Packets carried inside another, handled next in their order, each
    /// through the whole message table (0x007169a0 -> 0x00631fe0).
    void handleCarriedPacketsNext(std::vector<network::Packet>&& packets);
    void addSystemChatMessage(const std::string& message);
    /// A chat line of a given kind - money looted, experience gained, a
    /// reputation change. These are chat messages and must be added as such:
    /// see ChatHandler::addLocalChatLine.
    void addLocalChatLine(game::ChatType type, const std::string& message);

    /// An error the player should see: "Target is too far away", "You have no
    /// target", and their kind.
    ///
    /// On screen only, through addUIError - UIErrorsFrame is the red text above
    /// the middle of the screen, and addons watch UI_ERROR_MESSAGE to catch
    /// failures. That is where the real client puts these and nowhere else.
    ///
    /// It used to write the chat log as well, because the sites converted to it
    /// had been chat-only. In a fight that scrolls the log past everything that
    /// mattered: "Not ready", "Not enough rage" and "You can't do that right
    /// now" arrive once per rejected keypress.
    void raiseUiError(const std::string& message);
    /// A row of the client's game error table, worded with its arguments and
    /// put on the line the row names (0x005216f0).
    void sayGameError(const server_notice::GameError& error, const std::vector<std::string>& args = {});
    void raiseDifficultyCooldownError(uint32_t ms);
    void sendPing();
    /// The app came back from the background (a phone's home screen): the
    /// connection may have died meanwhile without a word - the network
    /// changed, or the server gave up on a client that did not answer - and
    /// a half-open socket reads as one that is merely quiet. The server is
    /// pinged now; with nothing from it within kResumeAnswerSeconds the
    /// connection is closed, and the closed socket goes the way any other
    /// does (update: "Server closed connection", disconnect, the login).
    void noteResumedFromBackground();
    static constexpr float kResumeAnswerSeconds = 10.0f;
    /// Test hook (with WOWEE_AUTO_LUA only, through __WoweeTestDeafen): every
    /// packet from now on is dropped as it arrives, which is what a link
    /// that died in the background looks like from this side.
    void setDeafForTest(bool deaf) { deafForTest_ = deaf; }
    /// For a scripted run (__WoweeTestWeather): the weather as if SMSG_WEATHER
    /// had named it, here only - the server's next one replaces it.
    void setWeatherForTest(uint32_t row, float intensity, bool abrupt) {
        weatherType_ = row;
        weatherIntensity_ = intensity;
        weatherAbrupt_ = abrupt;
        ++weatherSerial_;
    }
    void setTransportAttachment(uint64_t childGuid, ObjectType type,
                                uint64_t transportGuid, const glm::vec3& localOffset,
                                bool hasLocalOrientation, float localOrientation,
                                bool offsetNeedsTransportResolution = false);
    void clearTransportAttachment(uint64_t childGuid);
    std::string guidToUnitId(uint64_t guid) const;
    /// Every unit token that names this guid (0x0060bb70's walk), in its
    /// order: player, vehicle, pet, partyN/partypetN, raidN/raidpetN,
    /// arenaN/arenapetN, bossN,
    /// target, focus, npc - a unit event the client raises per unit goes once
    /// to each.
    std::vector<std::string> unitTokensForGuid(uint64_t guid) const;
    /// A unit's name may have changed (0x00512b00): the tooltip that shows the
    /// unit is filled again (0x00512ab0) and UNIT_NAME_UPDATE goes to every
    /// token it has (0x0060bf10). A name query's, a creature query's and a pet
    /// name's answer, and aura 279 (a Mirror Image's) set or taken off.
    void announceUnitName(uint64_t guid);
    /// partypetN (0x00512a70 -> 0x0052c6e0), slot 1-4; zero when empty.
    uint64_t partyPetGuid(int slot) const;
    /// raidpetN (0x00518ce0), index 1-40; zero when empty.
    uint64_t raidPetGuid(int index) const;
    /// The raid's roster as the client keeps it: the group list's members and,
    /// past them, the player itself (0x006d8870 -> 0x00574f10). How many, 0
    /// outside a raid, and the `index`-th from 1, none past the end.
    [[nodiscard]] int raidRosterSize() const;
    [[nodiscard]] std::optional<GroupMember> raidRosterMember(int index) const;
    [[nodiscard]] uint64_t raidRosterGuid(int index) const;
    /// Where in it someone is, from 1; 0 nowhere.
    [[nodiscard]] int raidRosterIndex(uint64_t guid) const;
    /// UNIT_COMBAT for every token of the unit (0x005132c0).
    void fireUnitCombat(uint64_t guid, const char* action, int32_t amount, int32_t school, uint32_t hitInfo);
    /// A spell missile has landed for a unit its cast missed (0x00702fc0,
    /// 0x00700e20), when the client still knows the unit: its combat text
    /// (0x0071f990) and UNIT_COMBAT with the miss reason (0x00513410) when the
    /// spell's log is not hidden, and the combat log's line (0x00751b80).
    void fireSpellMissileMiss(uint32_t spellId, uint64_t casterGuid, uint64_t unitGuid, uint32_t missReason);
    Unit* getUnitByGuid(uint64_t guid);
    uint64_t resolveOnlineItemGuid(uint32_t itemId) const;
    void rebuildOnlineInventory();
    void maybeDetectVisibleItemLayout();
    void updateOtherPlayerVisibleItems(uint64_t guid, const FlatFieldMap& fields);
    /// Inspected gear, cached by slot: the entries and - where the realm sent
    /// them in the inspect block - what each of those items is wearing.  Rows
    /// without instances are the older shape (Classic's SMSG_INSPECT, and the
    /// cores whose payload is fixed-size records), which is why the second
    /// argument can be left out.
    void cacheInspectedPlayerEquipment(uint64_t guid, const std::array<uint32_t, 19>& itemEntries,
                                       const std::array<ItemLinkInstance, 19>& instances = {});
    void detectInventorySlotBases(const FlatFieldMap& fields);
    bool applyInventoryFields(const FlatFieldMap& fields, bool initial = false);
    void extractContainerFields(uint64_t containerGuid, const FlatFieldMap& fields);
    void extractSkillFields(const FlatFieldMap& fields);
    void extractExploredZoneFields(const FlatFieldMap& fields);
    void applyQuestStateFromFields(const FlatFieldMap& fields);
    void sanitizeMovementForTaxi();
    void loadSpellNameCache() const;
    void loadFactionNameCache() const;
    void loadAchievementNameCache();
    void loadSkillLineDbc() const;
    void loadSkillLineAbilityDbc();
    std::string getFactionName(uint32_t factionId) const;
    std::string getLfgDungeonName(uint32_t dungeonId) const;
    /// The mounts and critters the player knows, as the pet tab lists them.
    ///
    /// Both are spells in the spellbook; what tells them apart is what the
    /// spell does, read from Spell.dbc. A mount applies aura 78; a critter
    /// summons with SummonProperties 41. Rebuilt when the spellbook changes,
    /// because that is the only thing that can change the answer.
    const std::vector<Companion>& getCompanions(bool mounts) const;
    /// Fire COMPANION_UPDATE if a mount or critter has come out or gone away.
    ///
    /// Called from every place the player's auras change, and it has to filter:
    /// a player's auras move constantly in combat and the pet tab cares about
    /// two of them.
    void announceCompanionChange();

    /// Every row of LFGDungeons.dbc worth offering, in the order it should be
    /// listed. Built once; the file does not change while the client runs.
    const std::vector<LfgDungeon>& getLfgDungeons() const {
        loadLfgDungeonDbc();
        return lfgDungeons_;
    }
    /// A dungeon's level ranges as the client shows and sorts them: the
    /// LfgDungeonExpansion row for this account's expansion where there is one
    /// (its hard and target ranges, 0x006349f0 as 0x00554e60 reads it), else
    /// the dungeon's own.
    struct LfgLevels { uint32_t minLevel = 0, maxLevel = 0, minRecLevel = 0, maxRecLevel = 0; };
    struct LfgGroupRow { std::string name; uint32_t orderIndex = 0; uint32_t typeId = 0; };
    const std::unordered_map<uint32_t, LfgGroupRow>& lfgGroups() const {
        loadLfgDungeonDbc();
        return lfgGroups_;
    }
    LfgLevels lfgDungeonLevels(const LfgDungeon& d) const;
    /// LfgDungeonGroup.dbc: a category's name and its place in the list.
    const std::string& lfgGroupName(uint32_t groupId) const;
    uint32_t lfgGroupOrder(uint32_t groupId) const;
    void queryItemInfo(uint32_t entry, uint64_t guid);

    // --- Inner types exposed for former friend classes ---
    struct TransportAttachment {
        ObjectType type = ObjectType::OBJECT;
        uint64_t transportGuid = 0;
        glm::vec3 localOffset{0.0f};
        float localOrientation = 0.0f;  // the wire's, as transport_local keeps it
        bool hasLocalOrientation = false;
        bool offsetNeedsTransportResolution = false;
        // Where a monster move under way on the transport set out from, in
        // its frame; localOffset is where it ends. The spline is the
        // movement's own, on the transport (0x0098c770), and placed through
        // the transport as it is each frame (0x004f4460).
        std::optional<glm::vec3> moveFromLocal;
        // The transport's facing when its passenger was last carried: the
        // deck's turn turns the passenger's drawn facing with it.
        std::optional<float> carriedFacing;
    };
    struct AreaTriggerEntry {
        uint32_t id = 0;
        uint32_t mapId = 0;
        float x = 0, y = 0, z = 0;
        float radius = 0;
        float boxLength = 0, boxWidth = 0, boxHeight = 0;
        float boxYaw = 0;
    };
    struct SpellReagent { uint32_t itemId = 0; uint32_t count = 0; };
    struct SpellNameEntry {
        std::string name; std::string rank; std::string description;
        /// Spell.dbc's ToolTip: what an aura of this spell says it does while
        /// it is on someone, which the aura tooltip shows (0x00625350).
        std::string auraDescription;
        uint32_t schoolMask = 0; uint8_t dispelType = 0; uint32_t attrEx = 0;
        /// Spell.dbc Attributes, the base word. Bit 6 (0x40) is passive.
        uint32_t attr = 0;
        /// Spell.dbc AttributesEx3 (+0x1c), SpellFamilyName (+0x240) and
        /// SpellFamilyFlags (+0x244): which modifiers it takes (0x007fd970).
        uint32_t attrEx3 = 0;
        /// AttributesEx4 (+0x20) and AttributesEx7 (+0x2c): a pet's spell it
        /// casts itself (0x005d4210), and one that ends vehicle control
        /// (0x0080ac90).
        uint32_t attrEx4 = 0;
        uint32_t attrEx7 = 0;
        /// Spell.dbc modalNextSpell (field 48, +0xc0): what follows the
        /// player's cast when it ends (0x008054f0).
        uint32_t modalNextSpell = 0;
        /// AttributesEx2 (+0x18) and TargetCreatureType (+0x44): a spell at
        /// the dead (0x1), and the creature types it may be cast at
        /// (0x0080bc80).
        uint32_t attrEx2 = 0;
        uint32_t targetCreatureType = 0;
        /// AttributesEx5 (+0x24): usable with the caster stunned (0x8),
        /// fleeing (0x20000) or confused (0x40000) (0x005d4210); and
        /// AttributesEx6 (+0x28) 0x40000: cast by the caster's charmer
        /// (0x0080cce0).
        uint32_t attrEx5 = 0;
        uint32_t attrEx6 = 0;
        /// Spell.dbc StackAmount (+0xc4): an aura that stacks, whose doses
        /// the combat log reports (0x00752860).
        uint32_t stackAmount = 0;
        /// Spell.dbc ActiveIconID (+0x218): a spell shown as in effect,
        /// which its button turns off (0x00802cb0).
        uint32_t activeIconId = 0;
        /// Spell.dbc StanceBarOrder (+0x25c): its place on the stance bar
        /// (0x0053c680), -1 for last.
        int32_t stanceBarOrder = 0;
        uint32_t spellFamily = 0;
        uint32_t spellFamilyFlags[3] = {0, 0, 0};
        // Spell.dbc Targets bitmask (SpellCastTargetFlags) - 0x10 = TARGET_FLAG_ITEM
        uint32_t targetFlags = 0;
        /// FacingCasterFlags (Spell.dbc +0x4c): 0x1, the caster must face
        /// the target.
        uint32_t facingCasterFlags = 0;
        // Spell.dbc RangeIndex resolved against SpellRange.dbc. A max range of 0
        // means "Self Only" (shouts, self-buffs); negative means SpellRange.dbc
        // was unavailable, so callers should not infer anything from it.
        float maxRange = -1.0f;
        /// Spell.dbc SpellDescriptionVariableID: which row of
        /// SpellDescriptionVariables.dbc defines the $<name> tokens this
        /// spell's description uses. Zero for the great majority, which use
        /// none.
        uint32_t descriptionVariableId = 0;
        int32_t effectBasePoints[3] = {0, 0, 0};
        /// Spell.dbc EffectDieSides and EffectRealPointsPerLevel (+0x128,
        /// +0x134): with the base points, an effect's value (0x007ff770).
        int32_t effectDieSides[3] = {0, 0, 0};
        float effectPointsPerLevel[3] = {0.0f, 0.0f, 0.0f};
        uint32_t effectIds[3] = {0, 0, 0};
        // Spell.dbc EffectApplyAuraName - which aura an APPLY_AURA effect
        // applies. The effect id above only says that one is applied; this
        // says which, and it is the only thing that distinguishes a tracking
        // spell (44 creatures, 45 resources) from any other buff.
        uint32_t effectAuraIds[3] = {0, 0, 0};
        /// Spell.dbc EffectMiscValue: an aura's or a summon's creature.
        uint32_t effectMiscValues[3] = {0, 0, 0};
        /// Spell.dbc EffectMiscValueB: a summon's SummonProperties row.
        uint32_t effectMiscValuesB[3] = {0, 0, 0};
        /// The Slot (+0x10) of the SummonProperties row the first
        /// EffectMiscValueB names, 0 without one: 5 is a companion's
        /// (0x008009b0, 0x00802cb0 read it so).
        uint32_t summonSlot0 = 0;
        /// Bit k: the SummonProperties row EffectMiscValueB[k] names has a
        /// Control (+4) other than 0 (0x0080cce0's seat test, 0x0065c290
        /// over 0x00ad4b50).
        uint8_t summonControlledMask = 0;
        /// Spell.dbc EffectSpellClassMask, three words an effect (+0x1e8):
        /// the spells an effect's aura reaches (0x007fdec0).
        uint32_t effectClassMask[3][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
        // Spell.dbc EffectImplicitTargetA - what the spell expects to be aimed
        // at. 21 means a friendly unit, which is how heals and buffs are told
        // apart from damage that shares the same effect and school.
        uint32_t implicitTargetA = 0;
        /// Every effect's ImplicitTargetA and ImplicitTargetB, which with
        /// Targets say what the spell is aimed at (0x007fe1b0).
        uint32_t implicitTargetsA[3] = {0, 0, 0};
        uint32_t implicitTargetsB[3] = {0, 0, 0};
        /// Spell.dbc EffectRadiusIndex resolved against SpellRadius.dbc: each
        /// effect's radius and its growth per caster level (0x008019c0 reads
        /// the first two).
        float effectRadius[3] = {0.0f, 0.0f, 0.0f};
        float effectRadiusPerLevel[3] = {0.0f, 0.0f, 0.0f};
        /// SpellRange.dbc's minimum and maximum, hostile [0] and friendly [1]
        /// (0x007ff480 picks by what the spell is aimed at). Negative when
        /// unknown.
        float rangeMin[2] = {-1.0f, -1.0f};
        float rangeMax[2] = {-1.0f, -1.0f};
        /// Spell.dbc RangeIndex, kept for the two above.
        uint32_t rangeIndex = 0;
        /// Its SpellRange row's Flags (+0x14): 1 melee, 2 ranged (0x007ff480);
        /// whether there is a row at all.
        uint32_t rangeFlags = 0;
        bool hasRangeRow = false;
        /// Spell.dbc EffectRadiusIndex, kept for the radius above.
        uint32_t effectRadiusIndex[3] = {0, 0, 0};
        float durationSec = 0.0f;
        /// Its SpellDuration.dbc row as it stands - base, growth per level
        /// and maximum, in milliseconds, -1 for "until cancelled" - which
        /// 0x00800a70 works the tooltip's $d out of. All zero without a row.
        int32_t durationBaseMs = 0;
        int32_t durationPerLevelMs = 0;
        int32_t durationMaxMs = 0;
        /// Spell.dbc EffectAmplitude (+0x188): each effect's period in
        /// milliseconds, for $t and $o.
        int32_t effectAmplitudeMs[3] = {0, 0, 0};
        /// Spell.dbc ProcFlags (+0x88): bit 0 makes $t five seconds
        /// (0x00579e50).
        uint32_t procFlags = 0;
        uint32_t spellVisualId = 0;
        /// Spell.dbc's second SpellVisual (+0x210), shown under violenceLevel
        /// 2 (0x007fa290).
        uint32_t spellVisualId2 = 0;
        // Spell.dbc Speed: yards per second the spell's missile flies at, the
        // client's CMissile speed (FUN_00732ff0). Zero - most spells - means
        // it lands at once and sends no missile.
        float missileSpeed = 0.0f;
        // Spell.dbc SpellMissileID: the SpellMissile row an ADJUST_MISSILE
        // cast's arc takes its gravity from (0x00700880). 0 = none.
        uint32_t spellMissileId = 0;
        /// Spell.dbc PowerDisplayId (+0x290): the PowerDisplay row a vehicle's
        /// spell names its power by, whose NO_POWER says nothing aloud
        /// (0x00808200). 0 = none.
        uint32_t powerDisplayId = 0;
        uint32_t recoveryMs = 0;
        uint32_t categoryRecoveryMs = 0;
        /// Spell.dbc Category (+0x4), StartRecoveryCategory (+0x234),
        /// StartRecoveryTime (+0x238) and DmgClass (+0x254): what the spell
        /// history keeps of a cast (0x00805d70).
        uint32_t category = 0;
        uint32_t startRecoveryCategory = 0;
        uint32_t startRecoveryMs = 0;
        uint32_t dmgClass = 0;
        uint32_t createdItemId = 0;
        /// Spell.dbc EffectItemType[0] as it stands: the item a trade spell's
        /// tooltip appends (0x006238a0 -> 0x006277f0).
        uint32_t effectItemType0 = 0;
        SpellReagent reagents[8] = {};
        uint32_t trivialSkillHigh = 0;
        uint32_t trivialSkillLow = 0;
        uint32_t minSkillRank = 0;
        // Spell.dbc TargetAuraState: the aura state the target must be in for the spell
        // to be castable (e.g. Execute → AURA_STATE_HEALTHLESS_20_PERCENT). 0 = none.
        uint32_t targetAuraState = 0;
        /// What 0x00739650 and the functions it calls read besides
        /// (cast_check::Spell): Mechanic, Stances/StancesNot (64 bits
        /// each), CasterAuraState/Not, CasterAuraSpell and its exclusion,
        /// the three interrupt masks, the power cost (0x008012f0: PowerType,
        /// ManaCost, ManaCostPerLevel, ManaCostPercentage, BaseLevel,
        /// MaxLevel), CastingTimeIndex (0x007ff180), each effect's
        /// mechanic and trigger spell, PreventionType, MinFactionId,
        /// MinReputation and AreaGroupId.
        uint32_t mechanic = 0;
        uint32_t stances[2] = {0, 0};
        uint32_t stancesNot[2] = {0, 0};
        uint32_t casterAuraState = 0;
        uint32_t casterAuraStateNot = 0;
        uint32_t casterAuraSpell = 0;
        uint32_t excludeCasterAuraSpell = 0;
        uint32_t interruptFlags = 0;
        uint32_t auraInterruptFlags = 0;
        uint32_t channelInterruptFlags = 0;
        uint32_t powerType = 0;
        int32_t manaCost = 0;
        int32_t manaCostPerLevel = 0;
        int32_t manaCostPct = 0;
        /// Spell.dbc ManaPerSecond and ManaPerSecondPerLevel (0x007ff100).
        int32_t manaPerSecond = 0;
        int32_t manaPerSecondPerLevel = 0;
        int32_t baseLevel = 0;
        int32_t maxLevel = 0;
        /// Spell.dbc SpellLevel (+0x9c): what orders the ranks of one name
        /// where the rank text has no number (0x0053c8b0, 0x00541df0).
        uint32_t spellLevel = 0;
        uint32_t castingTimeIndex = 0;
        uint32_t effectMechanic[3] = {0, 0, 0};
        uint32_t effectTriggerSpell[3] = {0, 0, 0};
        uint32_t preventionType = 0;
        uint32_t minFactionId = 0;
        uint32_t minReputation = 0;
        /// Spell.dbc RequiredAuraVision (+0x274): the aura vision a player
        /// needs to see the aura on a unit (game::aura_vision).
        uint32_t requiredAuraVision = 0;
        uint32_t areaGroupId = 0;
        int32_t equippedItemClass = -1;
        uint32_t equippedItemSubClassMask = 0;
        uint32_t equippedItemInventoryTypes = 0;   ///< Spell.dbc's next column
        uint32_t runeCostId = 0;
        /// What 0x0080b5d0 reads beside 0x00739650's: TargetAuraStateNot
        /// [23], TargetAuraSpell [25], ExcludeTargetAuraSpell [27], Totem
        /// [50] and TotemCategory [158] (0x008091d0).
        uint32_t targetAuraStateNot = 0;
        uint32_t targetAuraSpell = 0;
        uint32_t excludeTargetAuraSpell = 0;
        /// Spell.dbc SpellDifficultyID [233]: its SpellDifficulty row, the
        /// spell an instance's difficulty swaps it for (0x00802850).
        uint32_t spellDifficultyId = 0;
        uint32_t totems[2] = {0, 0};
        uint32_t totemCategories[2] = {0, 0};
        /// RequiresSpellFocus: the SpellFocusObject the spell needs nearby.
        uint32_t requiresSpellFocus = 0;
        /// What the description's tokens read besides (0x00579e50,
        /// 0x005782d0): ProcChance (+0x8c, $h), ProcCharges (+0x90, $n),
        /// EffectMultipleValue (+0x194, $e), EffectChainTarget (+0x1a0, $x),
        /// EffectPointsPerComboPoint (+0x1dc, $b), MaxTargetLevel (+0x23c,
        /// $v), MaxAffectedTargets (+0x250, $i), EffectDamageMultiplier
        /// (+0x260, $f) and EffectBonusMultiplier (+0x294, $bc).
        uint32_t procChance = 0;
        uint32_t procCharges = 0;
        float effectMultipleValue[3] = {0.0f, 0.0f, 0.0f};
        uint32_t effectChainTarget[3] = {0, 0, 0};
        float effectPointsPerComboPoint[3] = {0.0f, 0.0f, 0.0f};
        uint32_t maxTargetLevel = 0;
        uint32_t maxAffectedTargets = 0;
        float effectDamageMultiplier[3] = {0.0f, 0.0f, 0.0f};
        float effectBonusMultiplier[3] = {0.0f, 0.0f, 0.0f};
    };
    static constexpr size_t PLAYER_EXPLORED_ZONES_COUNT = 128;
    std::string getAreaName(uint32_t areaId) const;
    /// An AreaTable row's Flags, zero for one it does not have.
    uint32_t getAreaFlags(uint32_t areaId) const {
        (void)getAreaName(areaId);
        auto it = areaPvpCache_.find(areaId);
        return it != areaPvpCache_.end() ? it->second.flags : 0u;
    }
    /// The name of the row that stands for every capital - "Hauptstädte",
    /// "City" - which a city's Trade channel is named after: the last row
    /// with flag 0x200, as 0x0050edd0 finds it. Empty where there is none.
    std::string getCapitalsAreaName() const {
        loadAreaNameCache();
        return capitalsAreaId_ != 0 ? getAreaName(capitalsAreaId_) : std::string{};
    }

    /// AreaTable's Flags and FactionGroupMask for an area, if it has a row.
    std::optional<std::pair<uint32_t, uint32_t>> getAreaPvpFields(uint32_t areaId) const {
        if (areaId == 0) return std::nullopt;
        (void)getAreaName(areaId);
        auto it = areaPvpCache_.find(areaId);
        if (it == areaPvpCache_.end()) return std::nullopt;
        return std::make_pair(it->second.flags, it->second.team);
    }
    struct OnlineItemInfo {
        uint32_t entry = 0;
        uint32_t stackCount = 1;
        uint32_t curDurability = 0;
        uint32_t maxDurability = 0;
        uint32_t permanentEnchantId = 0;
        uint32_t temporaryEnchantId = 0;
        /// The temporary enchant's duration field and its charges
        /// (ITEM_FIELD_ENCHANTMENT slot 1's second and third words). The time
        /// left is not run down from it: it is SMSG_ITEM_ENCHANT_TIME_UPDATE's
        /// (itemEnchantTimeLeft, 0x00707120).
        uint32_t temporaryEnchantMs = 0;
        uint32_t temporaryEnchantCharges = 0;
        std::array<uint32_t, 3> socketEnchantIds{};
        uint32_t flags = 0;              // ITEM_FIELD_FLAGS (bit 0x1 = soulbound)
        /// ITEM_FIELD_SPELL_CHARGES, all five (STACK_COUNT + 2..6): what is
        /// left of each template spell's charges, by the spell's place
        /// (0x00707dc0 reads the use spell's, +0x28 + index * 4).
        std::array<int32_t, 5> spellCharges{};
        /// ITEM_FIELD_DURATION (STACK_COUNT + 1): seconds the item has left,
        /// for one that lasts a while.
        uint32_t duration = 0;
        /// All twelve ITEM_FIELD_ENCHANTMENT slots' ids (STACK_COUNT + 8, three apart).
        std::array<uint32_t, 12> enchantIds{};
        /// ITEM_FIELD_CREATE_PLAYED_TIME (MAXDURABILITY + 1): the owner's played
        /// time when the item was made.
        uint32_t createPlayedTime = 0;
        int32_t  randomPropertyId = 0;   // ITEM_FIELD_RANDOM_PROPERTIES_ID (signed)
        uint32_t suffixFactor = 0;       // ITEM_FIELD_PROPERTY_SEED (random-suffix stat scale)
        /// ITEM_FIELD_CREATOR: who made the item, as a guid. Zero when the realm
        /// wrote no creator - which is most items - and in the layouts older than
        /// WotLK, which do not name the field.
        uint64_t creatorGuid = 0;
        uint64_t giftCreatorGuid = 0;     ///< ITEM_FIELD_GIFTCREATOR
        /// The second word of its first enchant (STACK_COUNT + 9): a charter's signatures,
        /// as the first is its petition.
        uint32_t signatures = 0;
    };
    bool isHostileFaction(uint32_t factionTemplateId) const {
        if (const int atWar = factionAtWarLive(factionTemplateId); atWar >= 0) return atWar == 1;
        auto it = factionHostileMap_.find(factionTemplateId);
        return it != factionHostileMap_.end() ? it->second : true;
    }
    /// For a template whose faction carries a standing: 1 while the server
    /// says the player is at war with it, 0 when not, and -1 when it is not
    /// such a template or the standings have not arrived - the maps above,
    /// built from the starting standings, answer until then.
    int factionAtWarLive(uint32_t factionTemplateId) const {
        auto it = factionTemplateRepList_.find(factionTemplateId);
        if (it == factionTemplateRepList_.end() || it->second >= initialFactions_.size()) return -1;
        return isFactionAtWar(it->second) ? 1 : 0;
    }

private:
    /// SummonFriend refusals (guid, reason 9 or 13) said once the name comes.
    std::vector<std::pair<uint64_t, int>> rafRefusalsAwaitingName_;
    /// setUnitClock, until an update takes it, and the last one taken.
    std::function<void()> cursorDropCallback_;
    std::optional<std::chrono::steady_clock::time_point> unitClockNow_;
    std::optional<std::chrono::steady_clock::time_point> unitClockTaken_;
    /// The time of it the units' moves were last run to.
    std::optional<std::chrono::steady_clock::time_point> unitsAdvancedTo_;
    float takeUnitClock(float deltaTime);
    /// unitsCooperate, with unitMayAttack(a, b) asked only when not given.
    [[nodiscard]] bool unitsCooperateGiven(uint64_t a, uint64_t b, std::optional<bool> aMayAttackB) const;
    bool autoRepeating_ = false;
    uint32_t autoRepeatSpellId_ = 0;
    /// The binding set's mode bit 1 (+0x134 & 2), kept across world loads
    /// as the binding set is.
    bool bindingModeFight_ = false;
    // Dead: autoTargetAttacker moved to CombatHandler

    /**
     * Handle incoming packet from world server
     */
    void handlePacket(network::Packet& packet);
    void registerOpcodeHandlers();

    /// The opcodes this handler answers itself, grouped by subject.
    void registerCoreOpcodes();

    /// Everything else - inspects, auctions, calendars, voice, and a long tail
    /// that is consumed and ignored. Named for what it is.
    void registerRemainingOpcodes();
    /// MSG_TABARDVENDOR_ACTIVATE and MSG_SAVE_GUILD_EMBLEM (game_handler_tabard.cpp).
    void registerTabardOpcodes();
    /// SMSG_CORPSE_MAP_POSITION_QUERY_RESPONSE (game_handler_corpse.cpp).
    void registerCorpseOpcodes();
    /// SMSG_SET_PHASE_SHIFT and SMSG_WORLD_STATE_UI_TIMER_UPDATE
    /// (game_handler_world_state_ui.cpp).
    void registerWorldStateUiOpcodes();
    /// 0x00598e60.
    void openTabardVendor(uint64_t vendor);
    /// 0x006d9230.
    void guildEmblemSaved(uint32_t result);

    /// The domain handlers registering their own. Disjoint from the two above,
    /// so the order between them carries no meaning.
    void registerDomainOpcodes();
    void registerSkipHandler(LogicalOpcode op);
    void registerHandler(LogicalOpcode op, void (GameHandler::*handler)(network::Packet&));
    void enqueueIncomingPacket(const network::Packet& packet);
    void enqueueIncomingPacketFront(network::Packet&& packet);
    void processQueuedIncomingPackets();

    /**
     * Handle SMSG_AUTH_CHALLENGE from server
     */
    void handleAuthChallenge(network::Packet& packet);

    /**
     * Handle SMSG_AUTH_RESPONSE from server
     */
    void handleAuthResponse(network::Packet& packet);

    /**
     * Handle SMSG_CHAR_ENUM from server
     */
    void handleCharEnum(network::Packet& packet);

    /**
     * Handle SMSG_CHARACTER_LOGIN_FAILED from server
     */
    void handleCharLoginFailed(network::Packet& packet);

    /**
     * Handle SMSG_LOGIN_VERIFY_WORLD from server
     */
    void handleLoginVerifyWorld(network::Packet& packet);

    /**
     * Handle SMSG_CLIENTCACHE_VERSION from server
     */
    void handleClientCacheVersion(network::Packet& packet);

    /**
     * Handle SMSG_TUTORIAL_FLAGS from server
     */
    void handleTutorialFlags(network::Packet& packet);

    /**
     * Handle SMSG_WARDEN_DATA gate packet from server.
     * We do not implement anti-cheat exchange for third-party realms.
     */

    /**
     * Handle SMSG_ACCOUNT_DATA_TIMES from server
     */
    void handleAccountDataTimes(network::Packet& packet);
    void handleUpdateAccountData(network::Packet& packet);
    /// The rate a unit's model chases its facing at (0x00735f60), 0 for the
    /// four-sample halving.
    float facingChaseRate(const Entity& entity);
    std::unordered_map<uint32_t, float> creatureMovementInfo_;   // CreatureMovementInfo.dbc
    bool creatureMovementInfoLoaded_ = false;
    std::string accountDataKey(uint32_t type) const;
    uint32_t accountDataLocalTime(uint32_t type) const;
    void setAccountDataLocalTime(uint32_t type, uint32_t time);
    bool accountDataSynced(uint32_t type) const;
    std::string accountDataText(uint32_t type) const;
    void applyAccountDataText(uint32_t type, const std::string& text);
    std::string accountDataMacros(bool perCharacter) const;
    void applyAccountDataMacros(bool perCharacter, const std::string& text);
    /// One half of the macros as a macros-cache.txt has them.
    void putMacros(bool perCharacter, const std::string& cacheText);
    /// The account's macros, every character's, out of a file of the account's
    /// own, as the client keeps them (WTF\\Account\\<name>\\macros-cache.txt).
    /// Read once an account; false where there is no such file yet.
    bool loadAccountMacros();
    /// Written where they have changed.
    void saveAccountMacros();
    std::string accountMacrosOf_;        // whose account's the macros are
    std::string accountMacrosWritten_;   // what the file has of them
    bool accountMacrosKept_ = false;     // there is a file
    uint64_t characterConfigOf_ = 0;     // whose own file is read; none is written before
    void requestAccountData(uint32_t type);
    void uploadAccountData(uint32_t type);
    void holdAccountData(uint32_t type, const std::string& text);
    /// The times of what is not sent up, as they were: by accountDataKey.
    std::unordered_map<std::string, uint32_t> accountDataHeldTimes_;
    AccountDataBridge accountDataBridge_;
    uint32_t accountDataClock_ = 0;
    float accountDataCheckTimer_ = 0.0f;
    std::array<bool, kAccountDataTypes> accountDataKnown_{};
    std::array<bool, kAccountDataTypes> accountDataAwaited_{};
    std::array<std::string, kAccountDataTypes> accountDataLastText_{};
    std::string accountDataCharacter_;   // whose per-character copies are known
    bool loadingTipDue_ = false;

    /**
     * Handle SMSG_MOTD from server
     */
    void handleMotd(network::Packet& packet);

    /** Handle SMSG_NOTIFICATION (vanilla/classic server notification string) */
    void handleNotification(network::Packet& packet);

    /**
     * Handle SMSG_PONG from server
     */
    void handlePong(network::Packet& packet);
    /// SMSG_ADDON_INFO (0x005f79a0): the server's word on each addon sent.
    void handleAddonInfo(network::Packet& packet);

    void emitOtherPlayerEquipment(uint64_t guid);
    void emitAllOtherPlayerEquipment();

    // handleAttackStart, handleAttackStop, handleAttackerStateUpdate,
    // handleSpellDamageLog, handleSpellHealLog removed

    // ---- Equipment set handler ----
    void handleUpdateAuraDuration(uint8_t slot, uint32_t durationMs);
    // handleSetForcedReactions - dispatched via CombatHandler

    // ---- Guild handlers ----
    void handlePetSpells(network::Packet& packet);

    // ---- Character creation handler ----
    void handleCharCreateResponse(network::Packet& packet);

    // ---- XP handler ----
    void handleXpGain(network::Packet& packet);

    // ---- Creature movement handler ----

    // ---- Other player movement (MSG_MOVE_* from server) ----

    void clearPendingQuestAccept(uint32_t questId);
    void triggerQuestAcceptResync(uint32_t questId, const char* reason);
    bool hasQuestInLog(uint32_t questId) const;
    int findQuestLogSlotIndexFromServer(uint32_t questId) const;
    void addQuestToLocalLogIfMissing(uint32_t questId, const std::string& title, const std::string& objectives);
    bool resyncQuestLogFromServerSlots(bool forceQueryMetadata);
    void addMoneyCopper(uint32_t amount);

    // ---- Teleport handler ----

    // ---- Movement ACK handlers ----

    // ---- Area trigger detection ----
    void loadAreaTriggerDbc();
    void checkAreaTriggers();

    // ---- Instance lockout handler ----
    void handleSummonRequest(network::Packet& packet);
    void resetTradeState();
    void handleDuelRequested(network::Packet& packet);
    void handleDuelComplete(network::Packet& packet);
    void handleDuelWinner(network::Packet& packet);

    // ---- LFG / Dungeon Finder handlers ----

    // ---- Arena / Battleground handlers ----

    // ---- Bank handlers ----

    // ---- Guild Bank handlers ----

    // ---- Auction House handlers ----

    // ---- Mail handlers ----

    // ---- Taxi handlers ----

    // ---- Server info handlers ----

    // ---- Social handlers ----

    // ---- Logout handlers ----



    /**
     * Send CMSG_AUTH_SESSION to server
     */
    void sendAuthSession();
    std::vector<AuthSessionPacket::Addon> authAddons_;
    std::vector<AuthSessionPacket::Addon> sentAuthAddons_;
    std::unordered_map<std::string, AddonVerdict> addonVerdicts_;
    std::function<void()> addonInfoCallback_;

    /**
     * Generate random client seed
     */
    uint32_t generateClientSeed();

    /**
     * Change state with logging
     */
    void setState(WorldState newState);

    /**
     * Fail connection with reason
     */
    void fail(const std::string& reason);
    void updateAttachedTransportChildren(float deltaTime);

    // Explicit service dependencies (owned by Application)
    GameServices& services_;

    // Domain handlers - each manages a specific concern extracted from GameHandler
    std::unique_ptr<ChatHandler>      chatHandler_;
    std::unique_ptr<MovementHandler>  movementHandler_;
    std::unique_ptr<CombatHandler>    combatHandler_;
    std::unique_ptr<SpellHandler>     spellHandler_;
    std::unique_ptr<InventoryHandler> inventoryHandler_;
    std::unique_ptr<SocialHandler>    socialHandler_;
    std::unique_ptr<QuestHandler>     questHandler_;
    std::unique_ptr<WardenHandler>    wardenHandler_;
    std::unique_ptr<CombatLogFeed>    combatLogFeed_;
    arena::Roster arenaRoster_;
    void announceArena(const std::vector<arena::OpponentUpdate>& updates);

    // Opcode dispatch table - built once in registerOpcodeHandlers(), called by handlePacket()
    using PacketHandler = std::function<void(network::Packet&)>;
    std::unordered_map<LogicalOpcode, PacketHandler> dispatchTable_;

    // Opcode translation table (expansion-specific wire ↔ logical mapping)
    OpcodeTable opcodeTable_;

    // Update field table (expansion-specific field index mapping)
    UpdateFieldTable updateFieldTable_;

    // Packet parsers (expansion-specific binary format handling)
    std::unique_ptr<PacketParsers> packetParsers_;

    // Network
    std::unique_ptr<network::WorldSocket> socket;
    std::deque<network::Packet> pendingIncomingPackets_;

    // State
    WorldState state = WorldState::DISCONNECTED;

    // Authentication data
    std::vector<uint8_t> sessionKey;    // 40-byte session key from auth server
    std::string accountName;             // Account name
    uint32_t build = 12340;              // Client build (3.3.5a)
    uint32_t realmId_ = 0;               // Realm ID from auth REALM_LIST (used in WotLK AUTH_SESSION)
    uint8_t realmType_ = 0;
    std::string realmName_;              // the realm list name chosen (realmName)
    uint32_t clientSeed = 0;             // Random seed generated by client
    uint32_t serverSeed = 0;             // Seed from SMSG_AUTH_CHALLENGE

    // Characters
    std::vector<Character> characters;       // Character list from SMSG_CHAR_ENUM

    // Movement
    MovementInfo movementInfo;               // Current player movement state
    uint32_t movementTime = 0;               // Movement timestamp counter

    // Fall/jump tracking for movement packet correctness.
    // fallTime must be the elapsed ms since the FALLING flag was set; the server
    // uses it for fall-damage calculations and anti-cheat validation.

    // Inventory
    Inventory inventory;

    // Entity tracking (delegated to EntityController)
    std::unique_ptr<EntityController> entityController_;

    // Chat (state lives in ChatHandler; callbacks remain here for cross-domain access)
    ChatBubbleCallback chatBubbleCallback_;
    AddonEventCallback addonEventCallback_;
    /// What setAddonEventCallback was given; addonEventCallback_ queues in
    /// front of it.
    AddonEventCallback addonEventSink_;
    /// 0x00c25a00: the queued events, each (name, arguments) once.
    std::vector<std::pair<std::string, std::vector<std::string>>> queuedAddonEvents_;
    network::PacketReads packetReads_;
    UnitTooltipCallback unitTooltipCallback_;
    /// A server's movie is playing (DAT_00bd0800).
    bool moviePlaying_ = false;
    AddonEventValuesCallback addonEventValuesCallback_;
    CombatLogEventCallback combatLogEventCallback_;
    InterfaceCommand   interfaceCommand_;
    InterfaceQuery     interfaceQuery_;
    SpellIconPathResolver spellIconPathResolver_;
    IconPathResolver iconPathResolver_;
    ItemIconPathResolver itemIconPathResolver_;
    SpellDataResolver spellDataResolver_;
    RandomPropertyNameResolver randomPropertyNameResolver_;
    MacroShownSpellResolver macroShownSpellResolver_;
    RandomStatResolver randomStatResolver_;
    EmoteAnimCallback emoteAnimCallback_;
    MountSpecialCallback mountSpecialCallback_;
    EmoteSoundCallback emoteSoundCallback_;
    UnitReactionSoundCallback unitReactionSoundCallback_;
    PetActionSoundCallback petActionSoundCallback_;
    PetDismissSoundCallback petDismissSoundCallback_;
    UnitStandStateCallback unitStandStateCallback_;

    // Targeting
    uint64_t targetGuid = 0;
    uint64_t focusGuid = 0;              // Focus target
    uint64_t lastTargetGuid = 0;         // Previous target
    uint64_t mouseoverGuid_ = 0;         // Committed once a frame (GameScreen::commitMouseover)
    bool uiVisible_ = true;              // SetUIVisibility (0x00ac80a8)
    std::vector<uint64_t> tabCycleList;
    int tabCycleIndex = -1;
    bool tabCycleStale = true;

    // Heartbeat
    uint32_t pingSequence = 0;               // Ping sequence number (increments)
    float timeSinceLastPing = 0.0f;          // Time since last ping sent (seconds)
    float pingInterval = 30.0f;              // Ping interval (30 seconds)
    uint32_t lastLatency = 0;                // Last measured latency (milliseconds)
    std::chrono::steady_clock::time_point pingTimestamp_;  // Time CMSG_PING was sent
    /// When the instance boot timer runs out. Unset while none is running.
    std::optional<std::chrono::steady_clock::time_point> instanceBootDeadline_;

    // Player GUID and map
    uint64_t playerGuid = 0;
    uint32_t currentMapId_ = 0;
    /// The player's difficulty, 0 normal and 1 heroic (0xbd1980): from
    /// SMSG_INSTANCE_DIFFICULTY's second field and
    /// SMSG_CHANGEPLAYER_DIFFICULTY_RESULT 0. Names the difficulty a change
    /// says it set (PLAYER_DIFFICULTY<n+1>).
    uint32_t playerDifficulty_ = 0;
    /// When a difficulty change's cooldown ends, in time() seconds (0xbd1984,
    /// set by SMSG_CHANGEPLAYER_DIFFICULTY_RESULT 6); 0 for none.
    int64_t playerDifficultyCooldownEnd_ = 0;
    bool hasHomeBind_ = false;
    uint32_t homeBindMapId_ = 0;
    uint32_t homeBindZoneId_ = 0;
    glm::vec3 homeBindPos_{0.0f};


    // ---- Friend/contact list cache ----
    std::unordered_map<std::string, uint64_t> friendsCache;  // name -> guid
    std::unordered_set<uint64_t> friendGuids_;               // all known friend GUIDs (for name backfill)
    uint32_t lastContactListMask_ = 0;
    uint32_t lastContactListCount_ = 0;
    std::vector<ContactEntry> contacts_;                     // structured contact list (friends + ignores)

    // ---- World state and faction initialization snapshots ----
    uint32_t worldStateMapId_ = 0;
    uint32_t worldStateZoneId_ = 0;
    /// WorldStateUI.dbc (0xad4f78), read once; the place and phases its lines
    /// are for and which lines those are (0xbe8f88).
    std::vector<world_state_ui::Row> worldStateUiRows_;
    bool worldStateUiLoaded_ = false;
    world_state_ui::Place worldStateUiPlace_;
    std::vector<size_t> worldStateUiShown_;
    int64_t worldStateTimeOffset_ = 0;  ///< 0xbe8f44
    void loadWorldStateUi();
    /// 0x00548970 / 0x00513960: the place or the phases moved, the lines
    /// chosen again. True when anything moved.
    bool setWorldStateUiPlace(const world_state_ui::Place& place);
    /// UPDATE_WORLD_STATES (0x1d0), owed when no interface hears it.
    void sayWorldStates();
    std::vector<std::string> unheardEvents_;
    // The active non-combat companion and the spell that called it. Re-casting
    // that spell dismisses rather than re-summons, which is how a companion is
    // put away: it has no aura to cancel from the buff bar, so this toggle is
    // the only way to send it back.
    uint64_t activeCritterGuid_ = 0;
    uint32_t activeCritterSpellId_ = 0;
    std::unordered_map<uint32_t, uint32_t> worldStates_;
    std::vector<FactionStandingInit> initialFactions_;

    // ---- Ignore list cache ----
    std::unordered_map<std::string, uint64_t> ignoreCache;  // name -> guid (UI display)
    std::unordered_set<uint64_t> ignoreListGuids_;            // authoritative GUID set from server

    // ---- Logout state ----
    bool  loggingOut_        = false;

    // ---- Display state ----
    bool helmVisible_ = true;
    std::optional<uint8_t> actionBarToggles_;
    ActionBarTogglesCallback actionBarTogglesCallback_;
    bool cloakVisible_ = true;
    uint8_t standState_ = 0;  // 0=stand, 1=sit, ..., 7=dead, 8=kneel (server-confirmed)

    // ---- Click-to-move (Unit_C statics 0x00ca11a8..0x00ca1270) ----
    click_to_move::State ctm_;
    click_to_move::Pending ctmPending_;
    float ctmObjectReach_ = 0.0f;               // 0x00ca11e8
    GroundHeightQuery groundHeightQuery_;
    ClickToMoveStopMover ctmStopMover_;
    std::optional<float> ctmPitchOnce_;         // 0x0072f040's pitch, for the next steer
    uint32_t ctmChannelSpellSeen_ = 0;          // UNIT_CHANNEL_SPELL as last seen
    uint64_t ctmChannelObjectSeen_ = 0;         // UNIT_FIELD_CHANNEL_OBJECT as last seen
    std::optional<float> ctmFaceOnStop_;        // 0x00ca11d8 for 0x007272c0's turn
    std::optional<glm::vec3> clickToMoveSubject(uint64_t guid) const;
    bool playerAliveAsMover() const;
    bool startClickToMove(click_to_move::Kind kind, uint64_t guid, const glm::vec3& canonicalAt, float facing,
                          std::optional<float> spellRange = std::nullopt);

    // ---- Follow state ----

    // ---- AFK/DND status ----
    bool afkStatus_ = false;
    bool dndStatus_ = false;
    std::string afkMessage_;
    std::string dndMessage_;
    std::string lastWhisperSender_;
    uint64_t lastWhisperSenderGuid_ = 0;
    /// The mentor of the level grant on offer (0x00bd08b8): kept from the
    /// first SMSG_PROPOSE_LEVEL_GRANT while none is (0x00513fd0).
    uint64_t levelGrantMentorGuid_ = 0;
    /// Whether the realm allows voice chat (0x00bcf004), from SMSG_VOICE_CHAT_STATUS.
    bool voiceChatAllowedByServer_ = false;

    // ---- Online item tracking ----
    std::unordered_map<uint64_t, OnlineItemInfo> onlineItems_;
    std::unordered_map<uint64_t, int64_t> itemTimeEnds_;   ///< +0x3a0 of items: time() it runs out
    std::unordered_map<uint64_t, ItemRefundInfo> itemRefundInfo_;
    std::set<uint64_t> itemRefundAsked_;
    /// Items created before their template was known, by template entry.
    std::unordered_map<uint32_t, std::vector<uint64_t>> refundCheckAwaitingTemplate_;
    /// 0x00ca1168: folded item name -> entry (see noteItemObjectName).
    std::unordered_map<std::string, uint32_t> itemNameEntries_;
    /// Item objects made before their template: property id and wrapped.
    std::unordered_map<uint32_t, std::vector<std::pair<int32_t, bool>>> itemNamesAwaitingTemplate_;
    std::unordered_map<uint32_t, ItemQueryResponseData> itemInfoCache_;
    /// The item answers kept between runs (itemcache.wdb, see wdb_cache.hpp):
    /// every answer's record as it came, read once from the file and written
    /// back on leaving the world. Nothing is read or written while
    /// wdbFolder_ is empty (tests, tools).
    /// The same for the creature, game object, quest, npc text and page text
    /// answers (one file each, WdbKind order).
    std::vector<WdbCache> wdbCaches_ = {WdbCache::itemCache(), WdbCache::creatureCache(),
                                        WdbCache::gameObjectCache(), WdbCache::questCache(),
                                        WdbCache::npcCache(), WdbCache::pageTextCache(),
                                        WdbCache::itemNameCache()};
    std::vector<std::string> wdbPaths_ = std::vector<std::string>(wdbCaches_.size());
    std::string wdbFolder_;
    bool wdbRead_ = false;
    uint32_t wdbLocale_ = 0;
    /// Queries answered from a kept record: the answer, as the server sent
    /// it, handled on the next update as if it had just come.
    std::vector<network::Packet> wdbAnswers_;
    bool answeringFromWdb_ = false;
    std::unordered_set<uint32_t> pendingItemQueries_;
    /// The item-name cache (see getItemNameRecord) and its queries out.
    std::unordered_map<uint32_t, ItemNameRecord> itemNames_;
    std::unordered_set<uint32_t> pendingItemNameQueries_;
    std::unordered_set<uint32_t> trainerDescriptionItems_;
    std::vector<std::pair<uint32_t, uint32_t>> pendingQuestRewardItems_;

    // Deferred SMSG_ITEM_PUSH_RESULT notifications for items whose info wasn't
    // cached at arrival time; emitted once the query response arrives.
    struct PendingItemPushNotif {
        uint32_t itemId = 0;
        uint32_t count  = 1;
        /// The bag button the item landed in, in the interface's numbering:
        /// 0 for the backpack and 20-23 for the four worn bags. Carried so the
        /// deferred path can fire ITEM_PUSH with the same arguments the
        /// immediate one does.
        int bagButtonId = 0;
        /// The packet's flags and receiver, for the line it is announced
        /// with once the name is known (0x00523900).
        bool self = true;
        bool received = false;
        bool created = false;
        bool showInChat = true;
        int32_t randomProp = 0;
        std::string who;
        /// The receiver and where the item went, for its tutorials (0x00523900).
        uint64_t receiver = 0;
        uint8_t bagSlot = 0;
        uint32_t slot = 0;
        /// The stack total after the push, for the quest progress line.
        uint32_t totalCount = 0;
    };
    std::vector<PendingItemPushNotif> pendingItemPushNotifs_;
    std::array<uint64_t, 23> equipSlotGuids_{};
    std::array<uint64_t, 16> backpackSlotGuids_{};
    std::array<uint64_t, 32> keyringSlotGuids_{};
    // Container (bag) contents: containerGuid -> array of item GUIDs per slot
    struct ContainerInfo {
        uint32_t numSlots = 0;
        std::array<uint64_t, 36> slotGuids{};  // max 36 slots
    };
    std::unordered_map<uint64_t, ContainerInfo> containerContents_;
    int invSlotBase_ = -1;
    int packSlotBase_ = -1;
    FlatFieldMap lastPlayerFields_;
    /// The innkeeper that asked "make this your home?". SMSG_BINDER_CONFIRM
    /// names it and the answer has to go back to the same one.
    uint64_t binderGuid_ = 0;
    bool onlineEquipDirty_ = false;
    std::array<uint32_t, 19> lastEquipDisplayIds_{};

    // Visible equipment for other players: detect the update-field layout (base + stride)
    // using the local player's own equipped items, then decode other players by index.
    // WotLK 3.3.5a (AzerothCore/ChromieCraft): visible item entries appear at field
    // WotLK 3.3.5a: PLAYER_VISIBLE_ITEM_1_ENTRYID = field 283, stride 2.
    // Confirmed by RAW FIELDS dump: base=283 gives 17/19 valid item IDs,
    // base=284 reads enchant values instead.
    // Slots: HEAD=0, NECK=1, SHOULDERS=2, BODY=3, CHEST=4, WAIST=5, LEGS=6,
    //        FEET=7, WRISTS=8, HANDS=9, FINGER1=10, FINGER2=11, TRINKET1=12,
    //        TRINKET2=13, BACK=14, MAINHAND=15, OFFHAND=16, RANGED=17, TABARD=18
    int visibleItemEntryBase_ = 283;
    int visibleItemStride_ = 2;
    bool visibleItemLayoutVerified_ = false;  // true once heuristic confirms/overrides default
    std::unordered_map<uint64_t, std::array<uint32_t, 19>> otherPlayerVisibleItemEntries_;
    // The dword beside each entry - PLAYER_VISIBLE_ITEM_n_ENCHANTMENT, read at
    // base + slot*2 + 1.  0x006de360 splits it in half: the low halfword is the
    // permanent enchant the item link carries second, the high halfword the
    // temporary one the record keeps at +0x10.
    std::unordered_map<uint64_t, std::array<uint32_t, 19>> otherPlayerVisibleItemEnchants_;
    std::unordered_set<uint64_t> otherPlayerVisibleDirty_;
    std::unordered_map<uint64_t, uint32_t> otherPlayerMoveTimeMs_;

    // Inspect fallback (when visible item fields are missing/unreliable)
    std::unordered_map<uint64_t, std::array<uint32_t, 19>> inspectedPlayerItemEntries_;
    // What that gear is wearing, in the same nineteen slots.  The inspect
    // stream carries it (readInspectEnchantments) and 0x006cdf30 writes it into
    // the same record the visible-item fields are read into, so the numbers are
    // not an addition to the entry but part of the one row.
    std::unordered_map<uint64_t, std::array<ItemLinkInstance, 19>> inspectedPlayerItemInstances_;

    // ---- Combat ----
    std::deque<std::string>    areaTriggerMsgs_;

    WorldEntryCallback worldEntryCallback_;
    std::function<bool()> worldEntryPending_;
    KnockBackCallback knockBackCallback_;
    MoverEventCallback moverEventCallback_;
    MoverStopCallback moverStopCallback_;
    CameraShakeCallback cameraShakeCallback_;
    PlayerSoundCallback playerSoundCallback_;
    UnstuckCallback unstuckCallback_;
    UnstuckCallback unstuckGyCallback_;
    UnstuckCallback unstuckHearthCallback_;
    BindPointCallback bindPointCallback_;
    HearthstonePreloadCallback hearthstonePreloadCallback_;
    CreatureSpawnCallback creatureSpawnCallback_;
    CreatureDespawnCallback creatureDespawnCallback_;
    PlayerSpawnCallback playerSpawnCallback_;
    CorpseSpawnCallback corpseSpawnCallback_;
    CorpseLootableCallback corpseLootableCallback_;
    PlayerDespawnCallback playerDespawnCallback_;
    PlayerEquipmentCallback playerEquipmentCallback_;
    MirrorImageCallback mirrorImageCallback_;
    CreatureMoveCallback creatureMoveCallback_;
    TransportMoveCallback transportMoveCallback_;
    TransportSpawnCallback transportSpawnCallback_;
    GameObjectSpawnCallback gameObjectSpawnCallback_;
    GameObjectMoveCallback gameObjectMoveCallback_;
    GameObjectDespawnCallback gameObjectDespawnCallback_;
    GameObjectFlagsCallback gameObjectFlagsCallback_;
    GameObjectDespawnCallback gameObjectDestroyCallback_;
    DynamicObjectSpawnCallback dynamicObjectSpawnCallback_;
    DynamicObjectDespawnCallback dynamicObjectDespawnCallback_;
    GameObjectInfoCallback gameObjectInfoCallback_;
    GameObjectCustomAnimCallback gameObjectCustomAnimCallback_;
    GameObjectStateCallback gameObjectStateCallback_;
    GameObjectInteractionCallback gameObjectInteractionCallback_;
    GameObjectBoundsCallback gameObjectBoundsCallback_;
    uint64_t interactionObject_ = 0;
    uint64_t tabardVendorGuid_ = 0;            ///< 0xc0e518
    bool tabardSavePending_ = false;           ///< 0xc9eacc
    std::optional<GuildEmblem> tabardPreview_; ///< the design on the player's component
    /// 0x00512e60 for the interaction object: a game object's CLOSE. With
    /// farewell, 0x00518d50's for a window that closed with nothing after it:
    /// a living creature says farewell first (0x00720860).
    void releaseInteractionObject(bool farewell = false);
    /// What each window that sets the interaction object is open with, 0
    /// for one that is not, in 0x00512e60's order.
    std::array<uint64_t, go_interaction::kWindowCount> interactionWindowObjects();
    /// Whether a window that sets the interaction object is open with guid.
    bool interactionWindowOpen(uint64_t guid);
    /// Whether what a window is open with has been walked away from, or is gone (0x0051fde0).
    bool interactionLeft(uint64_t guid);
    void closeLeftInteractions();
    /// Closes one of them, as 0x00512e60 does.
    void closeInteractionWindow(go_interaction::Window window);

    // Transport tracking
    std::unordered_map<uint64_t, TransportAttachment> transportAttachments_;
    // Transport GUID tracking moved to EntityController
    uint64_t playerTransportGuid_ = 0;             // Transport the player is riding (0 = none)
    glm::vec3 playerTransportOffset_ = glm::vec3(0.0f); // Player offset on transport
    uint64_t playerTransportStickyGuid_ = 0;       // Last transport player was on (temporary retention)
    float playerTransportStickyTimer_ = 0.0f;      // Seconds to keep sticky transport alive after transient clears
    bool pendingPlayerTransportTransfer_ = false;
    bool transportTransferArrived_ = false;
    uint64_t pendingPlayerTransportGuid_ = 0;
    uint32_t pendingPlayerTransportEntry_ = 0;
    std::optional<LoadingScreenCrossing> loadingScreenCrossing_;
    uint32_t pendingPlayerTransportMapId_ = 0xFFFFFFFFu;
    glm::vec3 pendingPlayerTransportOffset_ = glm::vec3(0.0f);  ///< as the wire has it
    std::optional<float> pendingPlayerTransportFacing_;         ///< on it, once it was said
    std::optional<std::chrono::steady_clock::time_point> pendingPlayerTransportSince_;  ///< waited for in the world
    std::unique_ptr<TransportManager> transportManager_;  // Transport movement manager
    uint32_t weaponProficiency_ = 0;  // bitmask from SMSG_SET_PROFICIENCY itemClass=2
    uint32_t armorProficiency_  = 0;  // bitmask from SMSG_SET_PROFICIENCY itemClass=4
    std::vector<MinimapPing> minimapPings_;
    /// The last ping's canonical place (0xbeba8c), the world origin before one.
    glm::vec2 lastMinimapPing_{0.0f, 0.0f};
    /// The offset of a canonical place from the player over the map, turned
    /// with it (0x0057eb80, 0x0057efe0).
    [[nodiscard]] glm::vec2 minimapPingOffset(float wowX, float wowY) const;
    // Owned fishing bobber whose bite animation has fired. Keeping this explicit
    // lets the UI target/reel it even while GAMEOBJECT_QUERY metadata is pending.
    uint64_t hookedFishingBobberGuid_ = 0;

    // Talents (dual-spec support)
    std::unordered_map<uint32_t, TalentEntry> talentCache_;      // talentId -> entry
    std::unordered_map<uint32_t, TalentTabEntry> talentTabCache_; // tabId -> entry

    // ---- Area trigger detection ----
    bool areaTriggerDbcLoaded_ = false;
    std::vector<AreaTriggerEntry> areaTriggers_;
    float areaTriggerCheckTimer_ = 0.0f;

    // Craft queue: seconds the expired cast bar has waited for SMSG_SPELL_GO
    // (which re-casts the next queued item) before giving up
    float craftCastGoGraceSec_ = 0.0f;

    std::array<ActionBarSlot, ACTION_BAR_SLOTS> actionBar{};
    std::weak_ptr<Entity> actionBarLockedOn_;  ///< the player object +0x1954 is set on
    std::unordered_map<uint32_t, std::string> macros_;  // client-side macro text (persisted in char config)
    std::unordered_map<uint32_t, std::string> macroNames_;
    std::unordered_map<uint32_t, std::string> macroIcons_;
    std::vector<AuraSlot> playerAuras;
    std::vector<AuraSlot> targetAuras;
    uint64_t petGuid_ = 0;
    std::vector<uint64_t> petGuidList_;
    uint32_t petActionSlots_[10] = {};   // SMSG_PET_SPELLS action bar (10 slots)
    uint8_t  petCommand_ = 1;            // 0=stay,1=follow,2=attack,3=dismiss
    uint8_t  petReact_   = 1;            // 0=passive,1=defensive,2=aggressive
    bool     petRenameablePending_ = false;  // set by SMSG_PET_RENAMEABLE, consumed by UI
    std::vector<uint32_t> petSpellList_; // known pet spells
    std::unordered_set<uint32_t> petAutocastSpells_;  // spells with autocast on
    std::unordered_set<uint32_t> petAutocastableSpells_;  // spells autocast can be turned on for
    std::array<int32_t, 5> petStats_{};
    int32_t petAttackPower_ = 0;
    float petMinDamage_ = 0.0f;
    float petMaxDamage_ = 0.0f;
    std::array<int32_t, 7> petResistances_{};
    uint32_t petExperience_ = 0;
    uint32_t petNextLevelExp_ = 0;

    // ---- Pet Stable ----
    bool stableWindowOpen_    = false;
    uint64_t stableMasterGuid_ = 0;
    uint8_t  stableNumSlots_   = 0;
    int32_t  stableSelection_  = 0;
    std::vector<StabledPet> stabledPets_;
    void handleListStabledPets(network::Packet& packet);

    // ---- Battleground queue state ----
    std::array<BgQueueSlot, 3> bgQueues_{};

    // ---- Available battleground list (SMSG_BATTLEFIELD_LIST) ----

    // Instance difficulty
    bool inInstance_ = false;

    // Mirror timers (0=fatigue, 1=breath, 2=feigndeath)
    MirrorTimer mirrorTimers_[3];

    // Shapeshift form: UNIT_FIELD_BYTES_2 byte 3 in WotLK (+0x1d3, 0x0071af70)
    uint8_t  shapeshiftFormId_ = 0;
    bool     shapeshiftFormPending_ = false;
    mutable std::unordered_map<uint8_t, std::optional<ShapeshiftFormRow>> shapeshiftFormRows_;
    // Combo points (rogues/druids)
    uint8_t  comboPoints_ = 0;
    uint64_t comboTarget_ = 0;
    /// SMSG_PET_UPDATE_COMBO_POINTS for the pet (0x00c234e4, 0x00c234e8).
    uint8_t  petComboPoints_ = 0;
    uint64_t petComboTarget_ = 0;

    // Instance / raid lockouts

    // Arena team stats (indexed by team slot, updated by SMSG_ARENA_TEAM_STATS)

    // BG scoreboard (MSG_PVP_LOG_DATA)

    // BG flag carrier / player positions (MSG_BATTLEGROUND_PLAYER_POSITIONS)

    // Instance encounter boss units (slots 0-4 from SMSG_UPDATE_INSTANCE_ENCOUNTER_UNIT)

    // LFG / Dungeon Finder state

    // Ready check state

    // Faction standings (factionId → absolute standing value)
    std::unordered_map<uint32_t, int32_t> factionStandings_;
    // Faction name cache (factionId → name), populated lazily from Faction.dbc
    mutable std::unordered_map<uint32_t, std::string> factionNameCache_;
    mutable std::unordered_map<uint32_t, std::string> factionDescriptions_;
    // repListId → factionId mapping (populated with factionNameCache)
    mutable std::unordered_map<uint32_t, uint32_t> factionRepListToId_;
    // factionId → repListId reverse mapping
    mutable std::unordered_map<uint32_t, uint32_t> factionIdToRepList_;
    // factionId → Faction.dbc's four race masks, four class masks and four
    // starting values, in that order. See factionBaseReputation.
    mutable std::unordered_map<uint32_t, std::array<int32_t, 12>> factionRepBase_;
    mutable bool factionNameCacheLoaded_ = false;

    // ---- Group ----
    GroupListData partyData;
    bool pendingGroupInvite = false;
    std::string pendingInviterName;

    // Item text state
    bool        itemTextOpen_   = false;
    std::string itemText_;

    // Shared quest state

    // Summon state
    bool        pendingSummonRequest_ = false;
    uint64_t    summonerGuid_         = 0;
    std::string summonerName_;
    uint32_t    summonAreaId_         = 0;
    float       summonTimeoutSec_     = 0.0f;

    // Who results (last SMSG_WHO response)

    // Trade state
    TradeStatus tradeStatus_  = TradeStatus::None;
    std::string tradePeerName_;
    std::array<TradeSlot, TRADE_SLOT_COUNT> myTradeSlots_{};
    std::array<TradeSlot, TRADE_SLOT_COUNT> peerTradeSlots_{};
    uint64_t myTradeGold_   = 0;
    uint64_t peerTradeGold_ = 0;

    // Shaman totem state
    TotemSlot activeTotemSlots_[NUM_TOTEM_SLOTS];

    // Duel state
    std::chrono::steady_clock::time_point duelCountdownStartedAt_{};

    // ---- Guild state ----
    std::unordered_map<uint32_t, std::string> guildNameCache_;  // guildId → guild name
    std::unordered_set<uint32_t> pendingGuildNameQueries_;      // in-flight guild queries

    uint64_t activeCharacterGuid_ = 0;
    Race playerRace_ = Race::HUMAN;

    // Barber shop
    bool barberShopOpen_ = false;
    bool barberLeft_ = false;

    // ---- Loot ----
    bool lootWindowOpen = false;
    bool autoLoot_ = false;
    bool autoFaceTarget_ = false;
    bool autoSelfCast_ = true;
    bool autoSellGrey_ = false;
    bool autoRepair_ = false;
    LootResponseData currentLoot;
    std::vector<uint64_t> masterLootCandidates_;  // from SMSG_LOOT_MASTER_LIST

    // Group loot roll state
    struct LocalLootState {
        LootResponseData data;
        bool moneyTaken = false;
        bool itemAutoLootSent = false;
    };
    std::unordered_map<uint64_t, LocalLootState> localLootState_;
    std::unordered_map<uint64_t, float> recentLootMoneyAnnounceCooldowns_;
    uint64_t playerMoneyCopper_ = 0;
    uint32_t playerHonorPoints_ = 0;
    uint32_t playerArenaPoints_ = 0;
    int32_t playerArmorRating_ = 0;
    int32_t playerResistances_[6] = {};  // [0]=Holy,[1]=Fire,[2]=Nature,[3]=Frost,[4]=Shadow,[5]=Arcane
    // Server-authoritative primary stats: [0]=STR [1]=AGI [2]=STA [3]=INT [4]=SPI; -1 = not received yet
    int32_t playerStats_[5] = {-1, -1, -1, -1, -1};
    // WotLK secondary combat stats (-1 = not yet received)
    int32_t playerMeleeAP_    = -1;
    int32_t playerRangedAP_   = -1;
    int32_t playerSpellDmgBonus_[7] = {-1,-1,-1,-1,-1,-1,-1}; // per school 0-6
    int32_t playerHealBonus_  = -1;
    float playerDodgePct_     = -1.0f;
    float playerParryPct_     = -1.0f;
    float playerBlockPct_     = -1.0f;
    int32_t playerExpertise_        = 0;
    int32_t playerOffhandExpertise_ = 0;
    float playerManaRegen_          = 0.0f;  // per second, while not casting
    float playerManaRegenCasting_   = 0.0f;  // per second, during the five-second rule
    float playerCritPct_      = -1.0f;
    float playerRangedCritPct_ = -1.0f;
    float playerSpellCritPct_[7] = {-1.0f,-1.0f,-1.0f,-1.0f,-1.0f,-1.0f,-1.0f};
    int32_t playerCombatRatings_[25] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    // Some servers/custom clients shift update field indices. We can auto-detect coinage by correlating
    // money-notify deltas with update-field diffs and then overriding UF::PLAYER_FIELD_COINAGE at runtime.
    uint32_t pendingMoneyDelta_ = 0;
    float pendingMoneyDeltaTimer_ = 0.0f;

    // Gossip
    bool gossipWindowOpen = false;
    GossipMessageData currentGossip;

    void performGameObjectInteractionNow(uint64_t guid);
    // Using a game object as the client does (game_handler_object_use.cpp): what of
    // the object the use reads, its type's data fields, its Lock.dbc row,
    // what opens it (0x0070f160), the refusal (0x00711470, 0 for none),
    // whether the player is in its reach (0x0070fa70), and the use
    // (0x007116c0), true when it sent something.
    struct GameObjectFacts {
        uint32_t type = 0;
        uint32_t state = 0;
        uint32_t flags = 0;
        int32_t level = 0;
        const GameObjectQueryResponseData* info = nullptr;
    };
    struct CarriedItem {
        uint8_t bag = 0xFF;
        uint8_t slot = 0;
        uint64_t guid = 0;
    };
    GameObjectFacts gameObjectFacts(const GameObject& go, const GameObjectQueryResponseData* info) const;
    uint32_t gameObjectData(const GameObjectFacts& f, go_use::Field which) const;
    const go_use::LockRow* gameObjectLock(const GameObjectFacts& f) const;
    std::optional<CarriedItem> findCarriedItem(uint32_t itemId) const;
    go_use::Opening gameObjectOpening(const GameObjectFacts& f);
    /// 0x008016c0 for an OPEN_LOCK effect of the player's: effect k's value.
    int32_t openLockEffectValue(uint32_t spellId, int k) const;
    bool gameObjectAllowsMounted(const GameObjectFacts& f) const;
    bool gameObjectInReach(const GameObject& go, const GameObjectFacts& f);
    /// 0x0070fa70's reach: the handler's, or the opening spell's range.
    float gameObjectUseReach(const GameObjectFacts& f);
    uint16_t gameObjectRefusal(const GameObject& go, const GameObjectFacts& f, std::string& arg);
    uint16_t gameObjectGenericRefusal(const GameObject& go, const GameObjectFacts& f, std::string& arg);
    float gameObjectScale(const GameObject& go) const;
    glm::quat gameObjectRotation(const GameObject& go) const;
    bool playerInForm() const;
    unit_pointer::Player unitPointerPlayer() const;
    /// 0x00729a70 of the player.
    bool playerMayAttackNow(const Unit& unit) const;
    std::optional<npc_interaction::ServiceAsk> serviceAskOf(uint64_t guid) const;
    bool chairSeatInReach(const GameObject& go, const GameObjectFacts& f) const;
    bool ritualAllows(const GameObject& go, const GameObjectFacts& f);
    int gameObjectReactionToPlayer(const GameObject& go) const;
    bool gameObjectClickable(const GameObject& go, const GameObjectFacts& f);
    bool gameObjectUsableNow(const GameObject& go, const GameObjectFacts& f);
    bool isPlayersBobber(const GameObject& go) const;
    void sayGameObjectError(uint16_t id, const std::vector<std::string>& args);
    bool useGameObjectByLock(const GameObject& go, const GameObjectFacts& f);

    // Quest details
    bool questDetailsOpen = false;
    std::chrono::steady_clock::time_point questDetailsOpenTime{};  // Delayed opening to allow item data to load
    QuestDetailsData currentQuestDetails;

    // Quest turn-in
    // (pending quest accept timeout state lives in QuestHandler)

    // Quest log. The entries and the selection both live in QuestHandler now;
    // the GameHandler selection copy this comment used to describe was dead -
    // written by its setter, read by nobody, while the getter went to the
    // QuestHandler - and has been removed.
    std::unordered_set<uint32_t> pendingQuestQueryIds_;
    std::unordered_set<uint32_t> trackedQuestIds_;
    std::vector<uint32_t> questWatchOrder_;  ///< trackedQuestIds_ in watch order
    /// When each tracked quest stops being tracked, as unix seconds; 0 for
    /// never. This is the third column of the client's watch list (0xc23680
    /// holds quest id, stamp, and a sort key). A watch this client added by
    /// itself -- the auto-track on quest accept -- has no row here at all,
    /// which is the same as a stamp of 0. Not saved with the ids: the stamp is
    /// wall-clock, and one read back days later would drop the tracker as soon
    /// as the world loaded, while the client's own list never outlives a run.
    std::unordered_map<uint32_t, int32_t> questWatchExpiry_;
    float questWatchSweepTimer_ = 0.0f;
    std::unordered_set<uint32_t> blobQuestIds_;
    QuestBlobStyle questBlobStyle_;
    uint64_t combatTextUnit_ = 0;
    /// Events waiting on a player name, by guid: the event and whether only a
    /// found name raises it.
    struct NameWait {
        std::string key;
        std::function<void(bool, const std::string&)> then;
    };
    std::unordered_map<uint64_t, std::vector<NameWait>> nameWaits_;
    struct EntryWait {
        std::string key;
        std::function<void(bool)> then;
    };
    /// Keyed by entry, with bit 32 set for a game object's, bit 33 for an item's.
    std::unordered_map<uint64_t, std::vector<EntryWait>> entryWaits_;
    bool pendingLoginQuestResync_ = false;
    float pendingLoginQuestResyncTimeout_ = 0.0f;

    // Quest giver status per NPC
    std::unordered_map<uint64_t, QuestGiverStatus> npcQuestStatus_;

    // Faction hostility lookup (populated from FactionTemplate.dbc)
    std::unordered_map<uint32_t, bool> factionHostileMap_;
    std::unordered_map<uint32_t, bool> factionFriendlyMap_;
    std::unordered_map<uint32_t, uint32_t> factionTemplateRepList_;
    std::unordered_map<uint32_t, bool> factionRegardsPlayerHostile_;
    std::unordered_map<uint32_t, reaction::FactionTemplate> factionTemplates_;

    // Vehicle (WotLK): non-zero when player is seated in a vehicle
    uint32_t vehicleId_ = 0;
    vehicle::VehicleRoster vehicleRoster_;
    TutorialState tutorials_;
    bool entryTutorialsPending_ = false;
    bool interfaceLoaded_ = false;
    bool worldEntryListRun_ = false;     ///< DAT_00bd0792
    bool worldEntryListFirst_ = true;    ///< DAT_00c207f0: the session's first entry
    std::chrono::steady_clock::time_point nextLoadingKeepAlive_{};  ///< 0xb2fe70
    std::chrono::steady_clock::time_point nextWorldStateTimerQuery_{};  ///< 0xbe8f40
    std::chrono::steady_clock::time_point nextWorldStateTimerEvent_{};  ///< 0xbe8f48
    cast_visual::Roster castVisuals_;
    mutable std::unordered_map<uint32_t, bool> precastKitAnimates_;
    float vehicleAimPower_ = 0.0f;  ///< DAT_00c24958
    bool vehicleAimAsked_ = false;  ///< DAT_00ca0ab4
    std::array<int, 12> inventoryAlerts_{};  ///< DAT_00c24238
    VehicleMoveHoldCallback vehicleMoveHoldCallback_;
    std::function<void(uint64_t)> vehicleSeatMovedCallback_;
    std::function<void(uint64_t, uint32_t)> partySeatMovedCallback_;
    OverrideLightCallback overrideLightCallback_;
    PlacedFallCallback placedFallCallback_;
    PlacedFallCallback fallEndsCallback_;
    CameraTransportClearedCallback cameraTransportClearedCallback_;
    bool petActionsOnBonusBar_ = false;
    bool overrideBarActive_ = false;
    uint32_t overrideSpellsId_ = 0;
    std::optional<OverrideSpellRow> overrideSpellRow_;
    uint32_t possessSpellId_ = 0;
    bool petPossessed_ = false;   ///< possessed since it became the pet (0xc234d8)
    void setPossessSpell(uint32_t spellId);
    [[nodiscard]] pet::PetBarContext petBarContext() const;

    // Taxi / Flight Paths
    std::unordered_map<uint64_t, bool> taxiNpcHasRoutes_;  // guid -> has new/available routes
    int minimapOtherTracking_ = -1;
    std::unordered_map<uint32_t, TaxiNode> taxiNodes_;
    std::vector<TaxiPathEdge> taxiPathEdges_;
    std::unordered_map<uint32_t, std::vector<TaxiPathNode>> taxiPathNodes_;  // pathId -> ordered waypoints
    // No taxiWindowOpen_ or taxiNpcGuid_ here: the movement handler owns both,
    // and the copies this class kept were never written after the split.
    bool onTaxiFlight_ = false;
    bool taxiMountActive_ = false;
    bool taxiActivatePending_ = false;
    float taxiActivateTimer_ = 0.0f;
    bool taxiClientActive_ = false;
    float taxiLandingCooldown_ = 0.0f;  // Prevent re-entering taxi right after landing
    float taxiStartGrace_ = 0.0f;       // Ignore transient landing/dismount checks right after takeoff
    std::vector<glm::vec3> taxiClientPath_;
    bool taxiRecoverPending_ = false;
    uint32_t taxiRecoverMapId_ = 0;
    glm::vec3 taxiRecoverPos_{0.0f};
    uint32_t nextMovementTimestampMs();
    void updateClientTaxi(float deltaTime);

    // Mail
    bool mailboxOpen_ = false;
    std::vector<MailMessage> mailInbox_;
    int selectedMailIndex_ = -1;
    bool showMailCompose_ = false;
    bool hasNewMail_ = false;
    std::array<MailAttachSlot, MAIL_MAX_ATTACHMENTS> mailAttachments_{};

    // Bank
    bool bankOpen_ = false;
    uint64_t bankerGuid_ = 0;
    std::array<uint64_t, 28> bankSlotGuids_{};
    std::array<uint64_t, 7> bankBagSlotGuids_{};
    int effectiveBankSlots_ = 28;     // 24 for Classic, 28 for TBC/WotLK
    int effectiveBankBagSlots_ = 7;   // 6 for Classic, 7 for TBC/WotLK

    // Guild Bank
    bool guildBankOpen_ = false;
    GuildBankData guildBankData_;
    uint8_t guildBankActiveTab_ = 0;

    // Auction House
    bool auctionOpen_ = false;
    uint64_t auctioneerGuid_ = 0;
    AuctionListResult auctionBrowseResults_;
    AuctionListResult auctionOwnerResults_;
    AuctionListResult auctionBidderResults_;
    int auctionActiveTab_ = 0;  // 0=Browse, 1=Bids, 2=Auctions
    // Last search params for re-query (pagination, auto-refresh after bid/buyout)
    struct AuctionSearchParams {
        std::string name;
        uint8_t levelMin = 0, levelMax = 0;
        uint32_t quality = 0xFFFFFFFF;
        uint32_t itemClass = 0xFFFFFFFF;
        uint32_t itemSubClass = 0xFFFFFFFF;
        uint32_t invTypeMask = 0;
        uint8_t usableOnly = 0;
        uint32_t offset = 0;
    };
    // Routing: which result vector to populate from next SMSG_AUCTION_LIST_RESULT

    // Vendor
    bool vendorWindowOpen = false;
    ListInventoryData currentVendorItems;
    std::deque<BuybackItem> buybackItems_;

    // Trainer
    bool trainerWindowOpen_ = false;
    mutable std::unordered_map<uint32_t, SpellNameEntry> spellNameCache_;
    mutable std::unordered_map<uint32_t, std::string> spellDescriptionVariables_;
    mutable bool spellNameCacheLoaded_ = false;

    // Title cache: maps titleBit → title string (lazy-loaded from CharTitles.dbc)
    // The strings use "%s" as a player-name placeholder (e.g. "Commander %s", "%s the Explorer").
    //
    // WotLK's row holds each title twice, and both are kept: the male form and
    // the female one. Which is said is decided per unit by its gender byte, the
    // same test the original client's GetTitleName makes. An expansion whose
    // table names only one column gets that one in both slots.
    struct TitleForms {
        std::string male;
        std::string female;
    };
    /// The form to say for a unit of this gender: 1 is female, and anything
    /// else - including 0xFF, an answer not read from anywhere - is male.
    static const std::string& titleForm(const TitleForms& forms, uint8_t gender);
    /// A unit's gender byte off its own fields, or 0xFF when it is not a player
    /// or its fields have not arrived.
    [[nodiscard]] uint8_t titleGenderOf(uint64_t guid) const;
    mutable std::unordered_map<uint32_t, TitleForms> titleNameCache_;
    mutable std::unordered_map<uint32_t, TitleForms> titleFormatById_;  // CharTitles id -> forms
    mutable bool titleNameCacheLoaded_ = false;
    /// The row count the table itself has, kept apart from the cache: the cache
    /// drops the rows with no name in them, the count says how many there were.
    mutable uint32_t charTitlesRows_ = 0;
    // Combat game tables for the stat flyout: per-class base crit, and the
    // per-class-per-level Agility ratio (11 classes × 100 levels).
    mutable std::vector<float> gtMeleeCritBase_;
    mutable std::vector<float> gtMeleeCrit_;
    mutable bool gtMeleeCritLoaded_ = false;
    mutable std::vector<float> gtSpellCritBase_;
    mutable std::vector<float> gtSpellCrit_;
    mutable bool gtSpellCritLoaded_ = false;
    mutable std::vector<float> gtCombatRatings_;       // 32 ratings × 100 levels
    mutable std::vector<float> gtClassRatingScalar_;   // 11 classes × 32 ratings (ratio column)
    mutable bool gtCombatRatingsLoaded_ = false;
    mutable std::vector<float> gtOctRegenHp_, gtRegenHpPerSpt_, gtRegenMpPerSpt_;
    mutable bool gtRegenLoaded_ = false;
    /// Loads a pair of crit tables on first use.
    void loadCritTables(std::vector<float>& base, std::vector<float>& ratio, bool& loaded, const char* baseDbc,
                        const char* ratioDbc) const;
    // Substitutes the player's name into a title's "%s" slot; shared by the
    // by-bit (worn) and by-id (quest reward) title lookups.
    std::string formatTitleString(const std::string& fmt) const;
    std::string formatTitleStringFor(const std::string& fmt, const std::string& name) const;
    void loadTitleNameCache() const;
    // Set of title bit-indices known to the player (from SMSG_TITLE_EARNED).
    std::unordered_set<uint32_t> knownTitleBits_;
    // Currently selected title bit, or -1 for no title. Updated from PLAYER_CHOSEN_TITLE.
    int32_t chosenTitleBit_ = -1;

    // Achievement caches (lazy-loaded from Achievement.dbc on first earned event)
    std::unordered_map<uint32_t, std::string> achievementNameCache_;
    /// Read once on the first ask, like the other DBC-backed caches here.
    mutable std::unordered_map<uint32_t, ExtendedCostEntry> extendedCostCache_;
    mutable bool extendedCostCacheLoaded_ = false;
    mutable std::vector<ReputationEntry> reputationList_;
    /// The flags reputationList_ was built from, one per repListId.
    mutable std::vector<uint8_t> reputationListFlags_;
    /// factionId → the faction it is grouped under, from Faction.dbc field 18.
    /// Filled by loadFactionNameCache alongside the names and the repList map.
    mutable std::unordered_map<uint32_t, uint32_t> factionParent_;
    /// The drawn rows, rebuilt whenever the list or the collapse set changes
    /// rather than on every ask - the reputation panel calls GetFactionInfo once per row
    /// per redraw.
    mutable std::vector<ReputationRow> reputationRows_;
    mutable bool reputationRowsDirty_ = true;
    /// Headers the player has closed. Client-side only: the server has no
    /// opinion about it, so it is saved with the rest of the character config.
    std::unordered_set<uint32_t> collapsedFactionIds_;
    std::unordered_map<uint32_t, std::string> achievementDescCache_;
    std::unordered_map<uint32_t, std::string> achievementRewardCache_;
    std::unordered_map<uint32_t, uint32_t>    achievementPointsCache_;
    std::unordered_map<uint32_t, uint32_t>    achievementIconCache_;  // achievementId → SpellIcon.dbc ID
    std::unordered_map<uint32_t, uint32_t>    achievementFlagsCache_; // achievementId → Achievement.dbc Flags
    std::unordered_map<uint32_t, int32_t>     achievementFactionCache_;  // only rows not open to both sides
    std::unordered_map<uint32_t, uint32_t>    achievementUiOrderCache_;
    int selectedGuildRank_ = 1;
    PendingGuildRank pendingGuildRank_;
    std::vector<CurrencyType> currencyTypes_;
    bool currencyTypesLoaded_ = false;
    std::vector<CurrencyCategory> currencyCategories_;
    bool currencyCategoriesLoaded_ = false;
    std::unordered_map<uint32_t, BattlemasterEntry> battlemasterList_;
    std::vector<BattlemasterEntry> battlegroundTypes_;  // arenas filtered out, id-ordered
    bool battlemasterListLoaded_ = false;
    std::unordered_map<uint32_t, uint32_t>    achievementCategoryCache_;  // achievementId → Achievement_Category.dbc ID
    // Achievement ids per category, in the DBC's own order - the panel lists a
    // category by index, so the order has to be stable across calls.
    std::unordered_map<uint32_t, AchievementCategoryInfo> achievementCategoryInfo_;
    std::vector<uint32_t> achievementCategoryOrder_;
    std::vector<uint32_t> statisticCategoryOrder_;
    std::vector<AchievementRow> achievementRows_;
    std::unordered_map<uint32_t, uint32_t> achievementSupercedes_;
    bool achievementCategoriesLoaded_ = false;
    bool glyphPropertiesLoaded_ = false;
    std::unordered_map<uint32_t, uint32_t> glyphSpellCache_;
    struct GlyphRow { uint32_t type = 0; uint32_t iconId = 0; };
    std::unordered_map<uint32_t, GlyphRow> glyphRowCache_;
    std::unordered_map<uint32_t, uint32_t> glyphSlotTypeCache_;
    std::unordered_map<uint32_t, std::vector<AchievementCriterion>> achievementCriteria_;
    std::unordered_map<uint32_t, AchievementCriterionIndex> achievementCriterionById_;
    bool achievementCriteriaLoaded_ = false;
    // Client-side, like the quest tracker's set - nothing is sent for it.
    std::vector<uint32_t> trackedAchievements_;
    bool achievementNameCacheLoaded_ = false;
    // Set of achievement IDs earned by the player (populated from SMSG_ALL_ACHIEVEMENT_DATA)
    std::unordered_set<uint32_t> earnedAchievements_;
    // Earn dates: achievementId → WoW PackedTime (from SMSG_ACHIEVEMENT_EARNED / SMSG_ALL_ACHIEVEMENT_DATA)
    std::unordered_map<uint32_t, uint32_t> achievementDates_;
    // Criteria progress: criteriaId → current value (from SMSG_CRITERIA_UPDATE)
    std::unordered_map<uint32_t, uint64_t> criteriaProgress_;
    std::unordered_map<uint32_t, uint32_t> criteriaTimes_;
    std::unordered_map<uint32_t, uint32_t> achievementSharedCache_, achievementMinimumCache_;
    std::chrono::steady_clock::time_point petExpiry_{};
    bool achievementDataReceived_ = false;
    void handleAllAchievementData(network::Packet& packet);

    // Per-player achievement data from SMSG_RESPOND_INSPECT_ACHIEVEMENTS
    // Key: inspected player's GUID; value: set of earned achievement IDs
    std::unordered_map<uint64_t, std::unordered_map<uint32_t, uint32_t>> inspectedPlayerAchievements_;
    // The same reply's criteria records, keyed by the guid each record names:
    // see getComparisonCriteriaProgress.
    std::unordered_map<uint64_t, std::unordered_map<uint32_t, uint64_t>> comparisonCriteriaProgress_;
    LatestCriteriaList latestUpdatedStats_;
    LatestCriteriaList latestUpdatedComparisonStats_;
    /// A criteria record as 0x005b2520 takes it: a statistic not flagged
    /// removed goes on the front of the player's list.
    void noteCriteriaForLatestStats(uint32_t criteriaId, uint32_t flags);
    uint64_t achievementComparisonGuid_ = 0;

    /// Sort moves still to send, one per tick. See sortBags.
    std::deque<Inventory::SwapOp> sortSwapQueue_;

    /// Chat lines still to send, one per tick. See queuePacedChat.
    std::deque<std::string> pacedChatQueue_;

    // Area name cache (lazy-loaded from WorldMapArea.dbc; maps AreaTable ID → display name)
    mutable std::unordered_map<uint32_t, std::string> areaNameCache_;
    /// AreaTable.dbc field 4 (flags) and field 28 (team), filled alongside the
    /// names. Field numbers and the constants below are read off AzerothCore's
    /// DBCStructure.h and DBCEnums.h rather than guessed.
    struct AreaPvpInfo { uint32_t flags = 0; uint32_t team = 0; };
    mutable std::unordered_map<uint32_t, AreaPvpInfo> areaPvpCache_;
    mutable bool areaNameCacheLoaded_ = false;
    mutable uint32_t capitalsAreaId_ = 0;
    void loadAreaNameCache() const;

    // Map metadata cache (lazy-loaded from Map.dbc).
    mutable std::unordered_map<uint32_t, std::string> mapNameCache_;
    mutable std::unordered_map<uint32_t, uint32_t> mapInstanceTypeCache_;
    mutable std::unordered_map<uint32_t, uint32_t> mapFlagsCache_;
    mutable bool mapNameCacheLoaded_ = false;
    /// DungeonEncounter.dbc's rows: the bosses themselves, and the walk the
    /// counts come from.
    mutable std::vector<LfgEncounterRow> dungeonEncounters_;
    mutable bool dungeonEncounterCacheLoaded_ = false;
    void loadDungeonEncounterDbc() const;
    void loadMapNameCache() const;

    // LFG dungeon name cache (lazy-loaded from LFGDungeons.dbc; WotLK only)
    mutable std::unordered_map<uint32_t, std::string> lfgDungeonNameCache_;
    mutable std::vector<LfgDungeon> lfgDungeons_;
    mutable std::unordered_map<uint32_t, LfgGroupRow> lfgGroups_;
    /// LfgDungeonExpansion rows by (dungeon id << 8 | expansion level).
    mutable std::unordered_map<uint64_t, LfgLevels> lfgExpansionLevels_;
    mutable std::vector<Companion> mountSpells_;
    mutable std::vector<Companion> critterSpells_;
    mutable size_t companionsBuiltFromSpellCount_ = static_cast<size_t>(-1);
    uint32_t activeMountSpell_ = 0;
    void rebuildCompanions() const;
    mutable bool lfgDungeonNameCacheLoaded_ = false;
    void loadLfgDungeonDbc() const;
    void preloadDBCCaches() const;
    /// runPendingDbcPreload's: set by the first world entry on a phone.
    bool dbcPreloadPending_ = false;

    // Callbacks
    WorldConnectSuccessCallback onSuccess;
    WorldConnectFailureCallback onFailure;
    CharCreateCallback charCreateCallback_;
    CharDeleteCallback charDeleteCallback_;
    CharLoginFailCallback charLoginFailCallback_;
    uint8_t lastCharDeleteResult_ = 0xFF;
    bool pendingCharDeleteResponse_ = false;
    uint64_t pendingDeleteGuid_ = 0;
    float pendingDeleteTimer_ = 0.0f;
    bool pendingDeleteFallbackEnum_ = false;

    // ---- RX silence detection ----
    std::chrono::steady_clock::time_point lastRxTime_{};
    // noteResumedFromBackground: until when an answer is waited for, and the
    // last packet's time when the wait began.
    std::optional<std::chrono::steady_clock::time_point> resumeAnswerDeadline_;
    std::chrono::steady_clock::time_point resumeRxMark_{};
    bool deafForTest_ = false;
    bool rxSilenceLogged_ = false;
    bool rxSilence15sLogged_ = false;

    // ---- XP tracking ----
    uint32_t playerXp_ = 0;
    uint32_t playerNextLevelXp_ = 0;
    uint32_t playerRestedXp_ = 0;
    bool isResting_ = false;
    /// The account block SMSG_AUTH_RESPONSE sent with the result, which is
    /// what the billing bindings answer from - see AccountState.
    AccountState accountState_;
    /// When the realm's PvP flag stops decaying, in app-clock milliseconds, or
    /// zero for "no timer running" - the client keeps this per object at
    /// object+0x1940 and only the local player's is ever read. See the write in
    /// the PLAYER_FLAGS watch (0x006de750) and the answer in GetPVPTimer.
    int64_t pvpFlagDeadlineMs_ = 0;
    uint32_t serverPlayerLevel_ = 1;

    // ---- Server time tracking (for deterministic celestial/sky systems) ----
    /// Server game time in HOURS since midnight, or negative when the server
    /// has not told us yet.
    ///
    /// The sentinel matters as much as the value. This was 0, which is a
    /// perfectly good time of day - midnight - so "never received" and
    /// "midnight" were the same number. Every consumer tests `>= 0` to decide
    /// whether to trust it, so with 0 they all trusted it, the local-time
    /// fallback in LightingManager became dead code, and the world sat at
    /// midnight for the whole session: stars out, no sun, and nothing moving.
    /// Every call site already passes -1.0f when there is no game handler at
    /// all, so this simply agrees with them.
    ///
    /// The old comment said seconds. The code that assigns it writes hours.
    float gameTime_ = -1.0f;
    /// When gameTime_ was last set, so getGameTime can run the clock on.
    std::chrono::steady_clock::time_point gameTimeSetAt_{};
    /// The whole date the server last gave with gameTime_, for getGameDate.
    std::optional<WowDate> gameDateSet_;
    int32_t realmZoneHours_ = 0;
    /// Game minutes per real second (default 1/60: a game day per real day).
    float timeSpeed_ = kDefaultGameTimeSpeed;
    void handleLoginSetTimeSpeed(network::Packet& packet);

    // ---- Weather state (SMSG_WEATHER) ----
    uint32_t weatherType_ = 0;       // the Weather.dbc row the server names
    float weatherIntensity_ = 0.0f;  // 0.0 to 1.0
    bool weatherAbrupt_ = false;
    uint32_t weatherSerial_ = 0;

    // ---- Light override (SMSG_OVERRIDE_LIGHT) ----
    uint32_t overrideLightId_ = 0;      // 0 = no override
    uint32_t overrideLightTransMs_ = 0;

    // ---- Player skills ----
    std::unordered_map<uint32_t, PlayerSkill> playerSkills_;
    SkillUps skillUps_;
    std::unordered_map<uint32_t, std::string> skillLineNames_;
    std::unordered_map<uint32_t, uint32_t> skillLineCategories_;
    /// The headings the skills tab groups under, from SkillLineCategory.dbc,
    /// with the display order the file itself gives.
    std::unordered_map<uint32_t, std::string> skillCategoryNames_;
    std::unordered_map<uint32_t, uint32_t> skillCategorySort_;
    /// Headings the player has closed. Client-side, like the reputation ones,
    /// and saved with the rest of the character config for the same reason.
    std::unordered_set<uint32_t> collapsedSkillCategories_;
    /// SkillLine.dbc's own icon, which is what gives each spellbook tab down
    /// the side of the book its distinct picture. Read alongside the name
    /// because they come out of the same row of the same file.
    std::unordered_map<uint32_t, uint32_t> skillLineIcons_;
    /// The sentence the skills window prints under a selected skill. Read from
    /// the same row as the name and the icon.
    std::unordered_map<uint32_t, std::string> skillLineDescriptions_;
    std::unordered_map<uint32_t, uint32_t> spellToSkillLine_;      // spellID -> skillLineID
    bool skillLineDbcLoaded_ = false;
    bool skillLineAbilityLoaded_ = false;
    std::vector<uint32_t> playerExploredZones_ =
        std::vector<uint32_t>(PLAYER_EXPLORED_ZONES_COUNT, 0u);
    bool hasPlayerExploredZones_ = false;
    // Apply packed kill counts from player update fields to a quest entry that has
    // already had its killObjectives populated from SMSG_QUEST_QUERY_RESPONSE.
    void applyPackedKillCountsFromFields(QuestLogEntry& quest);

    NpcDeathCallback npcDeathCallback_;
    NpcDeathCallback unitDiedCallback_;
    UnitRenderInstanceResolver unitRenderInstanceResolver_;
    ModellessSeatResolver modellessSeatResolver_;
    UnitAnimationLengthResolver unitAnimationLengthResolver_;
    /// Each unit's dialog emotes waiting to play (+0x9fc).
    std::unordered_map<uint64_t, DialogEmoteQueue> dialogEmotes_;
    /// 0x0073adc0 for each unit with dialog emotes queued, once a frame.
    void updateDialogEmotes();
    NpcRespawnCallback npcRespawnCallback_;
    StandStateCallback standStateCallback_;
    LogoutCompleteCallback logoutCompleteCallback_;
    DifficultyLoadingScreenCallback difficultyLoadingScreenCallback_;
    AppearanceChangedCallback appearanceChangedCallback_;
    PlayerModelRebuildCallback playerModelRebuildCallback_;
    UnitDrawnCallback unitDrawnCallback_;
    mutable std::unordered_map<uint32_t, uint32_t> creatureTypeFlags_;
    mutable bool creatureTypeFlagsLoaded_ = false;
    FaceCameraProvider faceCameraProvider_;
    SpellCastBeginCallback spellCastBeginCallback_;
    UnitAmmoCallback unitAmmoCallback_;
    UnitAttackSwingCallback unitAttackSwingCallback_;
    MeleeHitCallback meleeHitCallback_;
    AttackStopCallback attackStopCallback_;
    SpellMissCallback spellMissCallback_;
    TextEmoteGateCallback textEmoteGateCallback_;
    // lastMeleeSwingMs_ moved to CombatHandler
    SpellCastAnimCallback spellCastAnimCallback_;
    SpellCastFailedCallback spellCastFailedCallback_;
    UnitJumpCallback unitJumpCallback_;
    UnitMoveFlagsCallback unitMoveFlagsCallback_;
    BloodSpurtCallback bloodSpurtCallback_;
    NpcLineCallback npcLineCallback_;
    LevelUpCallback levelUpCallback_;
    LevelUpDeltas lastLevelUpDeltas_;
    std::unordered_map<uint64_t, std::array<uint64_t, kEnchantmentSlots>> itemEnchantExpiry_;  // steady ms, 0 none
    struct PendingEnchantExpiry { uint64_t item; uint32_t slot; int32_t seconds; };
    std::vector<PendingEnchantExpiry> pendingEnchantExpiry_;
    ItemBook book_;                             // what is read in the item text window
    uint64_t bookObjectGuid_ = 0;                // what they are read from, 0 for none
    bool bookPageWithSkill_ = true;              // 0x00589e90's second argument at the last draw
    std::string bookTitle_;                      // name of the object or item those pages belong to
    uint32_t bookMaterial_ = 0;                  // PageTextMaterial.dbc id, 0 for unknown
    /// PageTextMaterial.dbc is seven rows and is read once on the first ask,
    /// like the other DBC-backed caches here.
    mutable std::unordered_map<uint32_t, std::string> pageTextMaterialNames_;
    mutable bool pageTextMaterialsLoaded_ = false;
    /// Languages.dbc, read once on the first ask like the caches beside it.
    mutable std::unordered_map<uint32_t, std::string> languageNames_;
    mutable bool languageNamesLoaded_ = false;
    OtherPlayerMountCallback otherPlayerMountCallback_;
    GrowthFitCallback growthFitCallback_;
    MountRoomCallback mountRoomCallback_;
    UnitEffectCallback unitEffectCallback_;
    QuestProgressCallback questProgressCallback_;
    MountCallback mountCallback_;
    TaxiOrientationCallback taxiOrientationCallback_;
    PlayerPositionCorrectionCallback playerPositionCorrectionCallback_;
    TaxiFlightStartCallback taxiFlightStartCallback_;
    OpenLfgCallback openLfgCallback_;
    uint32_t currentMountDisplayId_ = 0;
    uint32_t mountAuraSpellId_ = 0;       // Spell ID of the aura that caused mounting (for CMSG_CANCEL_AURA fallback)
    bool playerDead_ = false;
    /// DAT_00bd0848: the steady-ms tick a forced release would happen at, 0 when
    /// nothing has promised one. Paired with the byte below, these two are the
    /// whole state behind GetReleaseTimeRemaining - the countdown itself is
    /// never sent, it is a duration stamped at the death.
    uint64_t releaseStampMs_ = 0;
    /// DAT_00bd084c: the client's own "no timer" answer, kept apart from a stamp
    /// because a stamp that has run out and one that was never started have to
    /// stay two different answers (0 and -1).
    bool releaseNoTimer_ = false;
    std::array<uint8_t, 10> gmSurveyRanks_{};        ///< DAT_00c1e8c4
    std::array<std::string, 10> gmSurveyComments_{}; ///< DAT_00c1e8d8
    std::string gmSurveyComment_;                    ///< DAT_00c1e900
    bool inCinematic_ = false;  ///< DAT_00bd07fc, from 0x00528af0 to 0x0051d7c0
    uint32_t deferredCinematic_ = 0;  ///< DAT_00c9eaac
    CinematicStartCallback cinematicStartCallback_;
    CinematicStopCallback cinematicStopCallback_;
    std::function<void()> cinematicAbandonCallback_;
    std::function<bool()> worldLoadingProbe_;
    bool releasedSpirit_ = false;
    uint32_t corpseMapId_ = 0;
    /// The map the corpse itself lies on (MSG_CORPSE_QUERY's second map,
    /// 0x00bd081c); corpseMapId_ is where its coordinates are, the instance's
    /// entrance for a corpse inside one (0x00bd0818).
    uint32_t corpseLiesOnMapId_ = 0;
    bool corpsePositionValid_ = false;
    float corpseX_ = 0.0f, corpseY_ = 0.0f, corpseZ_ = 0.0f;
    /// The transport the corpse lies on, its low guid (0xbd0830), 0 for the
    /// world - MSG_CORPSE_QUERY's last word.
    uint32_t corpseTransportLow_ = 0;
    /// The transport's place and facing as SMSG_CORPSE_MAP_POSITION_QUERY_
    /// RESPONSE gave them (0x00512bd0 -> 0xac8aa0), and when the question may
    /// be asked again (0xbd0824).
    struct CorpseTransportFrame {
        glm::vec3 position{0.0f};
        float facing = 0.0f;
    };
    std::optional<CorpseTransportFrame> corpseTransportFrame_;
    mutable int64_t corpseMapQueryAllowedAt_ = 0;
    uint64_t corpseGuid_ = 0;
    // Absolute time (ms since epoch) when PvP corpse-reclaim delay expires.
    // 0 means no active delay (reclaim allowed immediately upon proximity).
    uint64_t corpseReclaimAvailableMs_ = 0;
    // Last announced corpse proximity. canReclaimCorpse() is a predicate this
    // client's own button polled every frame, so the crossing was never an
    // event; CORPSE_IN_RANGE and CORPSE_OUT_OF_RANGE are edges, and FrameXML
    // raises its reclaim prompt from them.
    bool corpseInRangeAnnounced_ = false;
    // Where the server says the spirit healer is - the graveyard a release
    // would send the player to. SMSG_DEATH_RELEASE_LOC carries it and it used
    // to be read and logged and nothing else, so this client knew exactly where
    // to point a ghost and never pointed anywhere.
    //
    // The server withdraws it by sending map id -1, which is how a resurrect
    // clears the marker.
    bool deathReleaseValid_ = false;
    uint32_t deathReleaseMapId_ = 0;
    glm::vec3 deathReleaseCanonical_{0.0f};
    runes::Runes playerRunes_;
    /// 0x00728a20: a death knight's cooling runes whose time has come are
    /// ready, with the rest of the player's regeneration.
    void updateRunes();
    bool predictedPowerOn_ = true;
    int64_t predictedPowerTick_ = 0;  ///< 0x00bd08a0
    /// 0x005196f0: the player and its pet regenerate, a tenth of a second
    /// or more at a time.
    void updatePredictedPower();
    /// 0x00728a20 for the unit, over `dtMs`.
    void regeneratePower(Unit& unit, uint64_t guid, uint32_t dtMs, int64_t nowMs);
    /// 0x00722c50 past a change: UNIT_<POWER> where it brought the
    /// prediction to its maximum, and the player's or its pet's usability
    /// judged again (0x0053d1b0).
    void predictedPowerSaid(const Unit& unit, uint64_t guid, int type);
    /// 0x0053d1b0: each action slot's spell (0x005a8d30) and each form held
    /// to the power again (0x008017e0); ACTIONBAR_UPDATE_USABLE and
    /// UPDATE_SHAPESHIFT_USABLE where one of them flipped.
    void predictedPowerUsability();
    std::map<uint32_t, reactive_spell::State> reactiveSpells_;   ///< 0x00be8e5c
    std::unordered_map<uint32_t, bool> formShortOfPower_;   ///< 0x00be8e2c's +5
    /// The same stance-bar buttons, as the castability rescan last saw them.
    std::unordered_map<uint32_t, bool> formCastable_;       ///< 0x00be8e2c's +4
    uint64_t pendingSpiritHealerGuid_ = 0;
    bool resurrectPending_ = false;
    bool resurrectRequestPending_ = false;
    bool selfResAvailable_ = false;  // SMSG_PRE_RESURRECT received - Reincarnation/Twisting Nether
    // ---- Talent wipe confirm dialog ----
    // (talent wipe confirm state lives in SpellHandler)
    // ---- Pet talent respec confirm dialog ----
    // (pet unlearn confirm state lives in SpellHandler)
    uint64_t resurrectCasterGuid_ = 0;
    /// The spirit healer SMSG_SPIRIT_HEALER_CONFIRM last named (0x00c9eb10),
    /// which one naming none accepts at once.
    uint64_t spiritHealerConfirmGuid_ = 0;
    std::string resurrectCasterName_;
    bool repopPending_ = false;
    uint64_t lastRepopRequestMs_ = 0;

    // ---- Completed quest IDs (SMSG_QUERY_QUESTS_COMPLETED_RESPONSE) ----
    std::unordered_set<uint32_t> completedQuests_;

    // forcedReactions_ moved to CombatHandler

    // ---- Server-triggered audio ----
    PlayMusicCallback playMusicCallback_;
    PlaySoundCallback playSoundCallback_;
    PlayPositionalSoundCallback playPositionalSoundCallback_;
    SoundAtUnitCallback soundAtUnitCallback_;

    // ---- Reputation change callback ----
    RepChangeCallback repChangeCallback_;
    // The last faction this client asked the realm to watch, kept only for a
    // layout with no PLAYER_FIELD_WATCHED_FACTION_INDEX to read: the field is
    // the answer everywhere else.
    uint32_t watchedFactionId_ = 0;

    // ---- PvP honor credit callback ----
    PvpHonorCallback pvpHonorCallback_;

    // ---- Item loot callback ----
    ItemLootCallback itemLootCallback_;

    // ---- Loot window callback ----

    // ---- Quest completion callback ----
    QuestCompleteCallback questCompleteCallback_;

    // ---- GM Ticket state (SMSG_GMTICKET_GETTICKET / SMSG_GMTICKET_SYSTEMSTATUS) ----
    bool        gmTicketActive_    = false;  ///< True when an open ticket exists on the server
    std::string gmTicketText_;               ///< Text of the open ticket (from SMSG_GMTICKET_GETTICKET)
    uint32_t    gmTicketId_        = 0;      ///< 0x00c1e8d0: GETTICKET 6 / GMRESPONSE_RECEIVED set it
    uint32_t    gmResponseId_      = 0;      ///< 0x00c1e8d4: GMRESPONSE_RECEIVED sets it
    bool        gmSupportAvailable_ = true; ///< GM support system online (SMSG_GMTICKET_SYSTEMSTATUS)

    // ---- Battlefield Manager state (WotLK Wintergrasp / outdoor battlefields) ----
    bool        bfMgrInvitePending_ = false; ///< True when an entry/queue invite is pending acceptance
    bool        bfMgrActive_        = false; ///< True while the player is inside an outdoor battlefield
    uint32_t    bfMgrZoneId_        = 0;     ///< Zone ID of the pending/active battlefield
    /// The battle the invite is for, which is not the zone it is in. Every
    /// handler in the battlefield group opens `local battleID = ...` and passes
    /// it back when the player answers, so the two must not be confused.
    uint32_t    bfMgrBattleId_      = 0;
    /// The world PvP queue GetWorldPVPQueueStatus answers from (0x00bea4a8..).
    world_pvp_queue::State worldPvpQueue_;
    /// What the resurrect offer said about itself: whether accepting brings
    /// resurrection sickness, and whether a reclaim delay applies. Both decide
    /// which of the three dialogs the interface raises.
    bool        resurrectHasSickness_ = false;
    bool        resurrectHasTimer_ = true;
    uint64_t    areaSpiritHealerGuid_ = 0;
    /// When the guide resurrects next, once it has answered (0x00bd0840).
    std::optional<std::chrono::steady_clock::time_point> areaSpiritHealerEnds_;
    /// The conversation last asked for, until the server answers it.
    ///
    /// A server that refuses one says nothing - out of reach, a creature that
    /// regards the player as Unfriendly, one that is busy - and a refusal
    /// looked exactly like a click that never happened. Held so a hello with
    /// no answer can say what it was sent from. See interactWithNpc.
    struct PendingNpcHello {
        uint64_t guid = 0;
        std::string name;
        std::chrono::steady_clock::time_point sentAt{};
        float distance = -1.0f;
        int reaction = 0;
        uint32_t npcFlags = 0;
    };
    PendingNpcHello pendingNpcHello_;
    /// The server answered a conversation: whatever it said, the hello got
    /// through. Called from the dispatch for every packet that opens an NPC's
    /// window.
    void noteNpcAnswered() { pendingNpcHello_.guid = 0; }

    /// One calendar packet, read and applied as 0x005c3fe0 does, and the
    /// events it raises fired.
    void handleCalendarPacket(CalendarPacket which, network::Packet& packet);
    /// Whether a calendar request may go out now: in the world, and none
    /// already pending. Every sender asks first and, having sent, marks it
    /// pending (0x005b9310, 0x005b9860 and the rest).
    bool calendarActionAllowed() const;
    /// 0x005f2530: CMSG_CALENDAR_EVENT_SIGNUP for the open event, not a new
    /// one and not one the player is listed on. True when sent.
    bool calendarSendSignUp(bool tentative);
    bool calendarActionPending_ = false;
    /// SMSG_FEATURE_SYSTEM_STATUS (0x006e2e90 case 0x3c9): the complaint
    /// system (0xbceffc).
    uint8_t complaintSystemStatus_ = 0;
    /// Those already complained about, newest first, at most 32 (0x006b3700,
    /// 0x006b3750).
    std::deque<uint64_t> complainedGuids_;
    /// When the last invitation went, on calendarClockMs (0x00c207f8); 0 for
    /// none yet.
    uint32_t lastCalendarInviteMs_ = 0;
    /// When the last event was added, on calendarClockMs (0x00c207fc); 0 for
    /// none yet.
    uint32_t lastCalendarAddMs_ = 0;
    /// Whether the open event (0x00c207ec) is a new one, not yet made.
    bool calendarDraftOpen_ = false;
    /// Names the calendar's lists asked for (0x0067d770 with 0x005b78d0):
    /// each one's arrival queues CALENDAR_UPDATE_EVENT_LIST.
    std::unordered_set<uint64_t> calendarListNamesAwaited_;
    bool petAttacking_ = false;
    /// The event CalendarContextEventCopy kept (0x00ad0350): its id, the
    /// invite id it had (+0xb0) and its time (+0x88). Id 0 for none.
    struct CalendarClipboard {
        uint64_t eventId = 0;
        uint64_t inviteId = 0;
        WowDate time;
    } calendarClipboard_;
    /// The millisecond clock the invitation throttle is measured on
    /// (0x0086ae20), never 0 so that 0 can mean none sent.
    static uint32_t calendarClockMs();
    /// The calendar's error dialog: CALENDAR_UPDATE_ERROR with the words, then
    /// CALENDAR_ACTION_PENDING false (0x005b9960).
    void calendarErrorDialog(const char* key, const char* enUS,
                             const std::vector<std::string>& args = {});
    /// The whole calendar, as of the server's last answer to a request for it.
    CalendarData calendarData_;
    /// Holidays.dbc's rows that have a name (0x005c23c0), read once.
    const std::vector<CalendarHoliday>& holidayTable();
    std::vector<CalendarHoliday> holidayTable_;
    bool holidayTableRead_ = false;
    /// The reminders armed against that calendar, re-armed by every calendar
    /// packet that lands. The client keeps one scheduled callback per event
    /// record (its handle at `+0xc0`, armed by 0x005b79b0); these are the same
    /// set, recomputed, rather than a timer list.
    std::vector<CalendarAlarm> calendarAlarms_;
    /// Recompute them off `calendarData_` as it now stands, against the game
    /// clock (0x005b79b0, which every path that stores an event record calls).
    void armCalendarAlarms();
    /// Say the reminders that come due at `now`, and forget every one whose
    /// moment has gone past - whether it was said or not.
    void sayCalendarAlarms(const WowDate& now);
    /// One event in full, as of the last one opened.
    CalendarEventDetail calendarEventDetail_;
    CalendarOpenRow calendarOpenRow_;  // 0x00c20f78

    // ---- Spell modifiers (SMSG_SET_FLAT_SPELL_MODIFIER / SMSG_SET_PCT_SPELL_MODIFIER) ----
    // Keyed by (SpellModOp, groupIndex); cleared on logout/character change.
    std::unordered_map<SpellModKey, int32_t, SpellModKeyHash> spellFlatMods_;
    std::unordered_map<SpellModKey, int32_t, SpellModKeyHash> spellPctMods_;
};

} // namespace game
} // namespace wowee
