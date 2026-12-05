#include "game/reaction_refresh.hpp"
#include "game/game_object_use.hpp"
#include "game/pet_action.hpp"
#include "game/reputation_tree.hpp"
#include "game/game_handler.hpp"
#include "game/interface_text.hpp"
#include "game/macro_slots.hpp"
#include "game/reputation_standing.hpp"

#include <map>
#include <set>

#include "game/item_text.hpp"
#include "game/difficulty_change.hpp"
#include "game/dressing_room.hpp"
#include "game/item_slot_rules.hpp"
#include "game/achievement_criteria.hpp"
#include "game/game_utils.hpp"
#include "rendering/world_map/map_resolver.hpp"
#include "game/chat_handler.hpp"
#include "game/movement_handler.hpp"
#include "game/combat_handler.hpp"
#include "game/spell_handler.hpp"
#include "game/inventory_handler.hpp"
#include "game/social_handler.hpp"
#include "game/quest_handler.hpp"
#include "game/warden_handler.hpp"
#include "game/warden_crypto.hpp"
#include "game/warden_memory.hpp"
#include "game/warden_module.hpp"
#include "game/packet_parsers.hpp"
#include "game/transport_local.hpp"
#include "game/transport_manager.hpp"
#include "game/transport_boarding.hpp"
#include "game/opcodes.hpp"
#include "game/update_field_table.hpp"
#include "game/known_currencies.hpp"
#include "game/pvp_flags.hpp"
#include "game/expansion_profile.hpp"
#include "rendering/renderer.hpp"
#include "rendering/spell_visual_system.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/combat_sound_manager.hpp"
#include "audio/ui_sound_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "network/world_socket.hpp"
#include "network/packet.hpp"
#include "auth/crypto.hpp"
#include "core/app_clock.hpp"
#include "core/coordinates.hpp"
#include "core/application.hpp"
#include "core/config_paths.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "core/logger.hpp"
#include "game/protocol_constants.hpp"
#include "rendering/animation/animation_ids.hpp"
#include <glm/gtx/quaternion.hpp>
#include <algorithm>
#include <utility>
#include <string_view>
#include <cmath>
#include <cctype>
#include <ctime>
#include "core/local_time.hpp"
#include <random>
#include <zlib.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include "core/memory_estimate.hpp"
#include <openssl/sha.h>
#include <openssl/hmac.h>

namespace wowee {
namespace game {


// Registration helpers for common dispatch table patterns
void GameHandler::registerSkipHandler(LogicalOpcode op) {
    dispatchTable_[op] = [](network::Packet& packet) { packet.skipAll(); };
}
void GameHandler::registerHandler(LogicalOpcode op, void (GameHandler::*handler)(network::Packet&)) {
    dispatchTable_[op] = [this, handler](network::Packet& packet) { (this->*handler)(packet); };
}
GameHandler::GameHandler(GameServices& services)
    : services_(services) {
    LOG_DEBUG("GameHandler created");

    setActiveOpcodeTable(&opcodeTable_);
    setActiveUpdateFieldTable(&updateFieldTable_);

    // Initialize packet parsers (WotLK default, may be replaced for other expansions)
    packetParsers_ = std::make_unique<WotlkPacketParsers>();

    // Initialize transport manager
    transportManager_ = std::make_unique<TransportManager>();

    // Initialize Warden module manager

    // Initialize domain handlers
    entityController_ = std::make_unique<EntityController>(*this);
    chatHandler_      = std::make_unique<ChatHandler>(*this);
    movementHandler_  = std::make_unique<MovementHandler>(*this);
    combatHandler_    = std::make_unique<CombatHandler>(*this);
    spellHandler_     = std::make_unique<SpellHandler>(*this);
    inventoryHandler_ = std::make_unique<InventoryHandler>(*this);
    socialHandler_    = std::make_unique<SocialHandler>(*this);
    questHandler_     = std::make_unique<QuestHandler>(*this);
    wardenHandler_    = std::make_unique<WardenHandler>(*this);
    combatLogFeed_    = std::make_unique<CombatLogFeed>(*this);

    // Default action bar layout
    actionBar[0].type = ActionBarSlot::SPELL;
    actionBar[0].id = game::SPELL_ID_ATTACK;   // Attack in slot 1
    actionBar[11].type = ActionBarSlot::SPELL;
    actionBar[11].id = game::SPELL_ID_HEARTHSTONE;  // Hearthstone in slot 12

    // Build the opcode dispatch table (replaces switch(*logicalOp) in handlePacket)
    registerOpcodeHandlers();
}

GameHandler::~GameHandler() {
    disconnect();
    // The global table pointer must not outlive the table it points at: a
    // later wireOpcode() read it after this handler was gone (ASan,
    // heap-use-after-free in the replay tests).
    if (getActiveOpcodeTable() == &opcodeTable_) setActiveOpcodeTable(nullptr);
    // The same for the update-field table (fieldIndex()), set in the
    // constructor from this handler's member.
    if (getActiveUpdateFieldTable() == &updateFieldTable_) setActiveUpdateFieldTable(nullptr);
    for (const auto& row : packetReads_.odd()) {
        const auto logical = opcodeTable_.fromWire(row.opcode);
        LOG_INFO("Packets: ", logical ? OpcodeTable::logicalToName(*logical) : "?", " (0x", std::hex, row.opcode,
                 std::dec, "): of ", row.packets, " ", row.past, " read past the end, ", row.leftOver,
                 " with bytes left, ", row.mostLeftOver, " at most");
    }
}

void GameHandler::setPacketParsers(std::unique_ptr<PacketParsers> parsers) {
    packetParsers_ = std::move(parsers);
}

bool GameHandler::connect(const std::string& host,
                          uint16_t port,
                          const std::vector<uint8_t>& sessionKey,
                          const std::string& accountName,
                          uint32_t build,
                          uint32_t realmId) {

    if (sessionKey.size() != 40) {
        LOG_ERROR("Invalid session key size: ", sessionKey.size(), " (expected 40)");
        fail("Invalid session key");
        return false;
    }

    LOG_INFO("========================================");
    LOG_INFO("   CONNECTING TO WORLD SERVER");
    LOG_INFO("========================================");
    LOG_INFO("Host: ", host);
    LOG_INFO("Port: ", port);
    LOG_INFO("Build: ", build);

    // Store authentication data
    this->sessionKey = sessionKey;
    this->accountName = accountName;
    this->build = build;
    this->realmId_ = realmId;

    // The session key is the shared secret the world handshake proves knowledge
    // of and the header cipher is keyed from: anyone holding these 40 bytes can
    // authenticate as this account and decrypt its traffic. It must never reach
    // a log, which is a file users are routinely asked to attach to a bug
    // report. Its length is the only part of it that diagnoses anything.
    LOG_INFO("GameHandler session key received (", sessionKey.size(), " bytes)");
    // Generate random client seed
    this->clientSeed = generateClientSeed();
    LOG_DEBUG("Generated client seed: 0x", std::hex, clientSeed, std::dec);

    // Create world socket
    socket = std::make_unique<network::WorldSocket>();

    // Set up packet callback
    socket->setPacketCallback([this](const network::Packet& packet) {
        enqueueIncomingPacket(packet);
    });

    // Connect to world server
    setState(WorldState::CONNECTING);

    if (!socket->connect(host, port)) {
        LOG_ERROR("Failed to connect to world server");
        fail("Connection failed");
        return false;
    }

    setState(WorldState::CONNECTED);
    LOG_INFO("Connected to world server, waiting for SMSG_AUTH_CHALLENGE...");

    return true;
}

void GameHandler::disconnect() {
    taxiRecoverPending_ = onTaxiFlight_;
    const bool wasInWorld = state == WorldState::IN_WORLD;
    if (socket) {
        socket->disconnect();
        socket.reset();
    }
    leaveWorldState(wasInWorld, "disconnect");
    // Warden state is WardenHandler's; this used to clear a second copy of it
    // that nothing ever filled.
    if (wardenHandler_) wardenHandler_->reset();
    pendingIncomingPackets_.clear();
    setState(WorldState::DISCONNECTED);
    LOG_INFO("Disconnected from world server");
}

bool GameHandler::leaveWorldForCharacterList() {
    if (!socket || !socket->isConnected() || state != WorldState::IN_WORLD) return false;
    leaveWorldState(/*wasInWorld=*/true, "logout");
    setState(WorldState::READY);
    // What the character selection asks for as it shows (CharacterSelect_OnShow:
    // ReadyForAccountDataTimes 0x004de390, GetCharacterListUpdate).
    sendReadyForAccountDataTimes();
    requestCharacterList();
    return true;
}

void GameHandler::leaveWorldState(bool wasInWorld, const char* why) {
    // Leaving the world (0x00406510 -> 0x00529160 -> 0x00528f00): the trade
    // skill window closes (0x005da5a0), and the rest of what goes with the
    // world on any way out of it (0x00528c30). Nothing is sent where the
    // connection is already gone.
    // The combat and chat log files closed and their logging off (0x005072b0).
    if (combatLogFeed_) combatLogFeed_->closeLogFile();
    if (chatHandler_) chatHandler_->closeChatLog();
    // The query answers kept for the next run. 12340 writes its caches at
    // shutdown (0x00402910 -> 0x00635540 -> 0x0066fa60); every way out of
    // the world - shutdown among them, through the destructor's disconnect -
    // writes here, so a run that is killed later still keeps them.
    saveWdbCaches();
    // Answers from them still queued were for the world left.
    wdbAnswers_.clear();
    // A flight is of the world it was in, and so are the splines of its units.
    // The next character in glided on along the last one's way.
    if (movementHandler_) {
        movementHandler_->forgetTaxi();
        movementHandler_->forgetMoveSplines();
    }
    if (wasInWorld) {
        closeCraftingWindow();
        onLeaveWorld(/*worldport=*/false);
        // And the screen effect goes back to none (0x00406510 ->
        // 0x004f7020(0)), its fades with it.
        if (services_.renderer) services_.renderer->resetScreenEffect();
    }
    // The loot rolls go with the world, unanswered and unsaid (0x006fafb0).
    if (inventoryHandler_) inventoryHandler_->dropLootRolls();
    // The letters read from the mailbox (0x00571630).
    if (inventoryHandler_) inventoryHandler_->forgetMailbox();
    activeCharacterGuid_ = 0;
    guildNameCache_.clear();
    pendingGuildNameQueries_.clear();
    // The calendar is asked for again in the next session (0x005c4240).
    if (socialHandler_) socialHandler_->forgetCalendarAsked();
    friendGuids_.clear();
    contacts_.clear();
    if (socialHandler_) socialHandler_->forgetContactNameWaits();
    transportAttachments_.clear();
    // The session's transports go with it.
    if (transportManager_) transportManager_->clearTransports(why);
    // Fire despawn callbacks so the renderer releases M2/character model resources.
    for (const auto& [guid, entity] : entityController_->getEntityManager().getEntities()) {
        if (guid == playerGuid) continue;
        if (entity->getType() == ObjectType::UNIT && creatureDespawnCallback_)
            creatureDespawnCallback_(guid);
        else if (entity->getType() == ObjectType::PLAYER && playerDespawnCallback_)
            playerDespawnCallback_(guid);
        else if (entity->getType() == ObjectType::GAMEOBJECT && gameObjectDespawnCallback_)
            gameObjectDespawnCallback_(guid);
        else if (entity->getType() == ObjectType::DYNAMICOBJECT && dynamicObjectDespawnCallback_)
            dynamicObjectDespawnCallback_(guid, false);
    }
    otherPlayerVisibleItemEntries_.clear();
    otherPlayerVisibleDirty_.clear();
    otherPlayerMoveTimeMs_.clear();
    if (spellHandler_) spellHandler_->clearUnitCastStates();
    if (spellHandler_) spellHandler_->clearUnitAurasCache();
    if (spellHandler_) spellHandler_->clearMissilesInFlight();
    if (combatHandler_) combatHandler_->clearCombatText();
    entityController_->clearAll();
    // The next character starts with no form and its own bar.
    shapeshiftFormId_ = 0;
    shapeshiftFormPending_ = false;
    petActionsOnBonusBar_ = false;
    overrideBarActive_ = false;
    overrideSpellsId_ = 0;
}

void GameHandler::resetDbcCaches() {
    spellNameCacheLoaded_ = false;
    spellNameCache_.clear();
    skillLineDbcLoaded_ = false;
    skillLineNames_.clear();
    skillLineCategories_.clear();
    skillLineAbilityLoaded_ = false;
    spellToSkillLine_.clear();
    taxiNodes_.clear();
    taxiPathEdges_.clear();
    taxiPathNodes_.clear();
    areaTriggerDbcLoaded_ = false;
    areaTriggers_.clear();
    talentCache_.clear();
    talentTabCache_.clear();
    shapeshiftFormRows_.clear();
    // The copies that are actually read live in the sub-handlers - the getters
    // beside these forward there. Clearing only the local ones left the
    // previous expansion's talents and flight points live after a switch.
    if (spellHandler_) spellHandler_->resetTalentDbcCache();
    if (movementHandler_) movementHandler_->resetTaxiDbcCache();
    // Clear the AssetManager DBC file cache so that expansion-specific DBCs
    // (CharSections, ItemDisplayInfo, etc.) are reloaded from the new expansion's
    // MPQ files instead of returning stale data from a previous session/expansion.
    auto* am = services_.assetManager;
    if (am) {
        am->clearDBCCache();
    }
    LOG_INFO("GameHandler: DBC caches cleared for expansion switch");
}

void GameHandler::noteResumedFromBackground() {
    if (!socket || !socket->isConnected() || state == WorldState::DISCONNECTED) return;
    resumeRxMark_ = lastRxTime_;
    resumeAnswerDeadline_ = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(static_cast<int>(kResumeAnswerSeconds * 1000.0f));
    LOG_WARNING("Back from the background: asking the server whether the connection lives");
    if (state == WorldState::IN_WORLD) sendPing();
}

bool GameHandler::isConnected() const {
    return socket && socket->isConnected();
}

void GameHandler::sortBags() {
    if (!sortSwapQueue_.empty()) return;   // one sort at a time
    auto& inv = getInventory();
    // Pour partial stacks together first, so the sort places one stack of
    // twenty rather than two of ten. Merging both plans and applies, so the
    // swaps below are computed from the merged layout.
    auto merges = inv.mergePartialStacks();
    auto swaps = inv.computeSortSwaps();
    // The local layout changes now so the bags read as sorted immediately; the
    // server is told the same thing over the following ticks.
    inv.sortBags();
    // And say so. The layout above is the one the player asked for and it is
    // already in the model, but every bag on screen reads through
    // GetContainerItemInfo and redraws on BAG_UPDATE - so without this the
    // sorted bags sat behind the unsorted picture until something unrelated
    // forced a rebuild, which is most of what "sorting does nothing" looked
    // like. The moves queued below no longer fire it, having stopped touching
    // the model at all.
    notifyBagsChanged();
    for (auto& m : merges) sortSwapQueue_.push_back(m);
    for (auto& s : swaps)  sortSwapQueue_.push_back(s);
}

void GameHandler::sortBank(int mainSlotCount) {
    if (!sortSwapQueue_.empty()) return;   // one sort at a time
    auto& inv = getInventory();
    auto merges = inv.mergeBankPartialStacks(mainSlotCount);
    auto swaps = inv.computeBankSortSwaps(mainSlotCount);
    inv.sortBank(mainSlotCount);
    notifyBagsChanged();
    for (auto& m : merges) sortSwapQueue_.push_back(m);
    for (auto& s : swaps)  sortSwapQueue_.push_back(s);
}

void GameHandler::sortBankBag(int bagIndex) {
    if (!sortSwapQueue_.empty()) return;   // one sort at a time
    auto& inv = getInventory();
    auto swaps = inv.computeBankBagSortSwaps(bagIndex);
    inv.sortBankBag(bagIndex);
    notifyBagsChanged();
    for (auto& s : swaps) sortSwapQueue_.push_back(s);
}

void GameHandler::queuePacedChat(std::vector<std::string> lines) {
    for (std::string& line : lines) pacedChatQueue_.push_back(std::move(line));
}

void GameHandler::updateNetworking() {
    // One queued sort move per tick. A sort is dozens of swaps and the server
    // drops a burst of them, so they go out at the rate anything else does.
    if (!sortSwapQueue_.empty()) {
        const auto op = sortSwapQueue_.front();
        sortSwapQueue_.pop_front();
        // Sent, not applied. The sort put the finished layout into the model
        // before queuing any of this; moving each pair again on the way out
        // permuted that layout a second time - and a merge, which the server
        // answers by combining two stacks, would have been applied here as a
        // swap of the two slots. See swapContainerItems.
        swapContainerItems(op.srcBag, op.srcSlot, op.dstBag, op.dstSlot, false);
    }

    // Reset per-tick monster-move budget tracking (Classic/Turtle flood protection).
    if (movementHandler_) {
        movementHandler_->monsterMovePacketsThisTickRef() = 0;
        movementHandler_->monsterMovePacketsDroppedThisTickRef() = 0;
    }

    // One queued chat line per tick, for the same reason and at the same rate
    // as the sort moves above.
    if (!pacedChatQueue_.empty()) {
        const std::string line = std::move(pacedChatQueue_.front());
        pacedChatQueue_.pop_front();
        sendChatMessage(ChatType::SAY, line, "");
    }

    // Anything still waiting on a name query that never came back. After the
    // socket below would be a tick later than it needs to be; before it means
    // a line waits one extra tick at most.
    if (chatHandler_) chatHandler_->expireChatAwaitingName();
    // A channel roster held its events for names that may never be answered. The
    // client waits as long as it likes (0x00b743d8 is only ever decremented by an
    // answer); a panel that never hears anything is the worse outcome, so past a
    // deadline these go out with the names that are in. See
    // ChatHandler::rosterNameWaits_.
    if (chatHandler_) chatHandler_->expireChannelRosterWaits();
    // The calendar's reminders, fifteen minutes before an event the player has
    // said yes to. On the game clock rather than the app's: what they were
    // armed against were the server's own dates, and a clock that only server
    // packets advance is what those are worth.
    if (!calendarAlarms_.empty()) {
        if (const std::optional<WowDate> now = getGameDate(); now) sayCalendarAlarms(*now);
    }
    // The zone channels, once the player has a zone to name them after.
    if (chatHandler_) chatHandler_->updateLoginChannelJoin();

    // Update socket (processes incoming data and triggers callbacks).
    if (socket) {
        auto socketStart = std::chrono::steady_clock::now();
        socket->update();
        float socketMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - socketStart).count();
        if (socketMs > 3.0f) {
            LOG_WARNING("SLOW socket->update: ", socketMs, "ms");
        }
    }

    {
        auto packetStart = std::chrono::steady_clock::now();
        processQueuedIncomingPackets();
        float packetMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - packetStart).count();
        if (packetMs > 30.0f) {
            LOG_WARNING("SLOW queued packet handling: ", packetMs, "ms");
        }
    }

    // Detect RX silence (server stopped sending packets but TCP still open)
    if (isInWorld() && socket->isConnected() &&
        lastRxTime_.time_since_epoch().count() > 0) {
        auto silenceMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - lastRxTime_).count();
        if (silenceMs > game::RX_SILENCE_WARNING_MS && !rxSilenceLogged_) {
            rxSilenceLogged_ = true;
            LOG_WARNING("RX SILENCE: No packets from server for ", silenceMs, "ms - possible soft disconnect");
        }
        if (silenceMs > game::RX_SILENCE_CRITICAL_MS && !rxSilence15sLogged_) {
            rxSilence15sLogged_ = true;
            LOG_WARNING("RX SILENCE: 15s - server appears to have stopped sending");
        }
    }

    // Back from the background: anything from the server says the connection
    // lived; nothing in time, and it is closed - the check below then takes it
    // the way it takes a connection the server closed.
    if (resumeAnswerDeadline_) {
        if (!socket || !socket->isConnected() || lastRxTime_ > resumeRxMark_) {
            resumeAnswerDeadline_.reset();
        } else if (std::chrono::steady_clock::now() >= *resumeAnswerDeadline_) {
            resumeAnswerDeadline_.reset();
            LOG_WARNING("No answer from the server in ", kResumeAnswerSeconds,
                        " s after coming back from the background; closing the connection");
            socket->disconnect();
        }
    }

    // Detect server-side disconnect (socket closed during update)
    if (socket && !socket->isConnected() && state != WorldState::DISCONNECTED) {
        if (pendingIncomingPackets_.empty() && !entityController_->hasPendingUpdateObjectWork()) {
            LOG_WARNING("Server closed connection in state: ", worldStateName(state));
            disconnect();
            return;
        }
        LOG_DEBUG("World socket closed with ", pendingIncomingPackets_.size(),
                  " queued packet(s) and update-object batch(es) pending dispatch");
    }

}

void GameHandler::updateTaxiAndMountState(float deltaTime) {
// MovementHandler owns the active taxi path state. Always let it advance its
// client path; updateClientTaxi() is a cheap no-op when no taxi is active.
// Gating this on GameHandler's legacy duplicate onTaxiFlight_ flag stranded
// every route at waypoint zero after taxi handling was extracted.
updateClientTaxi(deltaTime);

// Update taxi landing cooldown
if (taxiLandingCooldown_ > 0.0f) {
    taxiLandingCooldown_ -= deltaTime;
}
if (taxiStartGrace_ > 0.0f) {
    taxiStartGrace_ -= deltaTime;
}
if (playerTransportStickyTimer_ > 0.0f) {
    playerTransportStickyTimer_ -= deltaTime;
    if (playerTransportStickyTimer_ <= 0.0f) {
        playerTransportStickyTimer_ = 0.0f;
        playerTransportStickyGuid_ = 0;
    }
}

// Landing detection/cleanup already happens inside MovementHandler::updateClientTaxi()'s
// finishTaxiFlight() (called unconditionally above, using MovementHandler's own real taxi
// state) - mount callback, MSG_MOVE_STOP/HEARTBEAT, state reset, all handled there. Upstream
// independently discovered the same "updateClientTaxi() never called" bug and fixed it by
// making the call above unconditional, but kept this landing-detection duplicate gated on
// GameHandler's onTaxiFlight_ - the same legacy copy noted above, never set true reachably
// (activateTaxi() only sets MovementHandler's copy), so it's dead code here. Dropped rather
// than merged in to avoid double-processing landing every frame a flight completes.

// Safety: if taxi flight ended but mount is still active, force dismount.
// Guard against transient taxi-state flicker.
if (!onTaxiFlight_ && taxiMountActive_) {
    bool serverStillTaxi = false;
    auto playerEntity = entityController_->getEntityManager().getEntity(playerGuid);
    auto playerUnit = std::dynamic_pointer_cast<Unit>(playerEntity);
    if (playerUnit) {
        serverStillTaxi = (playerUnit->getUnitFlags() & game::UNIT_FLAG_TAXI_FLIGHT) != 0;
    }

    if (taxiStartGrace_ > 0.0f || serverStillTaxi || taxiClientActive_ || taxiActivatePending_) {
        onTaxiFlight_ = true;
    } else {
        if (mountCallback_) mountCallback_(0);
        taxiMountActive_ = false;
        currentMountDisplayId_ = 0;
        movementInfo.flags = 0;
        movementInfo.flags2 = 0;
        if (socket) {
            sendMovement(Opcode::MSG_MOVE_STOP);
            sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
        }
        LOG_INFO("Taxi dismount cleanup");
    }
}

// Keep non-taxi mount state server-authoritative.
// Some server paths don't emit explicit mount field updates in lockstep
// with local visual state changes, so reconcile continuously.
if (!(movementHandler_ && movementHandler_->isOnTaxiFlight()) && !taxiMountActive_) {
    auto playerEntity = entityController_->getEntityManager().getEntity(playerGuid);
    auto playerUnit = std::dynamic_pointer_cast<Unit>(playerEntity);
    if (playerUnit) {
        uint32_t serverMountDisplayId = playerUnit->getMountDisplayId();
        if (serverMountDisplayId != currentMountDisplayId_) {
            LOG_INFO("Mount reconcile: server=", serverMountDisplayId,
                     " local=", currentMountDisplayId_);
            currentMountDisplayId_ = serverMountDisplayId;
            if (mountCallback_) {
                mountCallback_(serverMountDisplayId);
            }
        }
    }
}

if (taxiRecoverPending_ && state == WorldState::IN_WORLD) {
    auto playerEntity = entityController_->getEntityManager().getEntity(playerGuid);
    if (playerEntity) {
        playerEntity->setPosition(taxiRecoverPos_.x, taxiRecoverPos_.y,
                                  taxiRecoverPos_.z, movementInfo.orientation);
        movementInfo.x = taxiRecoverPos_.x;
        movementInfo.y = taxiRecoverPos_.y;
        movementInfo.z = taxiRecoverPos_.z;
        if (socket) {
            sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
        }
        taxiRecoverPending_ = false;
        LOG_INFO("Taxi recovery applied");
    }
}

if (taxiActivatePending_) {
    taxiActivateTimer_ += deltaTime;
    if (taxiActivateTimer_ > 5.0f) {
        // If client taxi simulation is already active, server reply may be missing/late.
        // Do not cancel the flight in that case; clear pending state and continue.
        if (onTaxiFlight_ || taxiClientActive_ || taxiMountActive_) {
            taxiActivatePending_ = false;
            taxiActivateTimer_ = 0.0f;
        } else {
        taxiActivatePending_ = false;
        taxiActivateTimer_ = 0.0f;
        if (taxiMountActive_ && mountCallback_) {
            mountCallback_(0);
        }
        taxiMountActive_ = false;
        taxiClientActive_ = false;
        taxiClientPath_.clear();
        onTaxiFlight_ = false;
        LOG_WARNING("Taxi activation timed out");
        }
    }
}
}

void GameHandler::updateAutoAttack() {
    if (combatHandler_) combatHandler_->updateAutoAttack();

// Close NPC windows if player walks too far (15 units)
}

float GameHandler::facingChaseRate(const Entity& entity) {
    // 0x00735f60: a creature whose cache record names a CreatureMovementInfo
    // row with a rate above 1e-5 chases its facing at that rate; otherwise a
    // unit that is player-controlled (UNIT_FLAG 0x8) and not a player chases
    // at 20, or 30 while its pet-in-combat flag (0x800) is up (0x0071afb0);
    // everything else takes the four-sample halving.
    const auto* unit = dynamic_cast<const Unit*>(&entity);
    if (!unit) return 0.0f;
    if (entity.getType() != ObjectType::PLAYER) {
        const auto& cache = getCreatureInfoCache();
        if (const auto it = cache.find(unit->getEntry()); it != cache.end() && it->second.movementId != 0) {
            if (!creatureMovementInfoLoaded_) {
                creatureMovementInfoLoaded_ = true;
                if (auto* am = services().assetManager; am && am->isInitialized()) {
                    if (auto dbc = am->loadDBCOptional("CreatureMovementInfo.dbc"); dbc && dbc->isLoaded()) {
                        for (uint32_t r = 0; r < dbc->getRecordCount(); ++r)
                            creatureMovementInfo_[dbc->getUInt32(r, 0)] = dbc->getFloat(r, 1);
                    }
                }
            }
            if (const auto row = creatureMovementInfo_.find(it->second.movementId);
                row != creatureMovementInfo_.end() && row->second > 1e-5f) {
                return row->second;
            }
        }
        if ((unit->getUnitFlags() & 0x8u) != 0) return (unit->getUnitFlags() & 0x800u) != 0 ? 30.0f : 20.0f;
    }
    return 0.0f;
}

// The clock's time since the last update that was given one. By this clock
// and not by the frames' lengths: a map's load runs updates of its own behind
// the loading screen, and the frame after it is as long as all of them - they
// were counted twice, and the load's whole length, with the part of it before
// the world's units came, was given to their moves. A flight over a map's
// border was four seconds ahead of the server from there to its end.
float GameHandler::takeUnitClock(float deltaTime) {
    const auto now = std::exchange(unitClockNow_, std::nullopt);
    if (!now) return deltaTime;
    const auto since = std::exchange(unitClockTaken_, now);
    if (!since) return deltaTime;
    return std::clamp(std::chrono::duration<float>(*now - *since).count(), 0.0f, 3600.0f);
}

float GameHandler::sinceUnitsAdvanced() const {
    if (!unitsAdvancedTo_) return 0.0f;
    return std::max(std::chrono::duration<float>(core::steadyNow() - *unitsAdvancedTo_).count(), 0.0f);
}

void GameHandler::updateEntityInterpolation(float deltaTime) {
// Advance every server-tracked unit once per frame. This is intentionally not
// selected-target or distance gated: the spatial query is indexed by each
// mover's latest destination, so a creature visibly beside the player could be
// excluded while its destination was outside the query radius. Selecting that
// creature then put it on the unconditional path and made it snap forward.
// Entity interpolation is inexpensive; rendering retains its own distance
// culling and remains the correct place to skip costly visual work.
// By the frame's real length (update), not the capped delta: a stall of a few
// seconds left every moving unit that far behind where the server had it, and
// its next move's start - the server's position - put it right in one frame,
// 13 to 35 yards at a run. By the clock itself where there is one, since a move
// that began after the last of it is told how long after (sinceUnitsAdvanced).
if (unitClockTaken_) {
    if (unitsAdvancedTo_ && *unitClockTaken_ >= *unitsAdvancedTo_)
        deltaTime = std::min(std::chrono::duration<float>(*unitClockTaken_ - *unitsAdvancedTo_).count(), 3600.0f);
    unitsAdvancedTo_ = unitClockTaken_;
}
for (const auto& [guid, entity] : entityController_->getEntityManager().getEntities()) {
    (void)guid;
    if (entity && entity->isUnit()) {
        entity->setFacingChaseRate(facingChaseRate(*entity));
        entity->updateMovement(deltaTime);
    }
}
}

// 0x005e64d0: watch a quest, optionally only until `durationSeconds` from now.
// A stamp of 0 means no expiry, which is also how the client spells a
// permanent watch -- it keeps the column and skips it in the sweep with `0 <`.
void GameHandler::addQuestWatch(uint32_t questId, int32_t durationSeconds) {
    const auto now = static_cast<int32_t>(std::time(nullptr));
    if (isQuestTracked(questId)) {
        // Re-adding a watch never changes the tracker's membership, so it
        // announces nothing; and a watch with no expiry ignores the duration
        // entirely (the client returns as soon as it sees the 0 stamp).
        const auto it = questWatchExpiry_.find(questId);
        if (it != questWatchExpiry_.end())
            it->second = durationSeconds ? now + durationSeconds : 0;
        return;
    }
    if (!setQuestTracked(questId, true)) return;
    if (durationSeconds) questWatchExpiry_[questId] = now + durationSeconds;
}

// 0x005dfef0: drop every watch whose stamp has been reached. The client fires
// its QUEST_LOG_UPDATE inside the loop, so two watches expiring in one sweep
// redraw the tracker twice; going through setQuestTracked gets both halves.
size_t GameHandler::expireQuestWatches() {
    if (questWatchExpiry_.empty()) return 0;
    const auto now = static_cast<int32_t>(std::time(nullptr));
    std::vector<uint32_t> expired;
    for (const auto& [questId, expiry] : questWatchExpiry_)
        if (expiry > 0 && expiry <= now) expired.push_back(questId);
    for (uint32_t questId : expired) setQuestTracked(questId, false);
    return expired.size();
}

void GameHandler::updateTimers(float deltaTime) {
    if (spellHandler_) spellHandler_->updateTimers(deltaTime);

    // Tick InventoryHandler's auction search cooldown (the authoritative
    // timer - GameHandler previously ticked its own never-set duplicate).
    if (inventoryHandler_) inventoryHandler_->tickAuctionSearchDelay(deltaTime);
    if (inventoryHandler_) inventoryHandler_->tickPendingMail(deltaTime);

    // Tick QuestHandler's pending-accept timeouts (the authoritative maps -
    // GameHandler previously ticked its own never-populated copies, so lost
    // or rejected quest accepts were never resynced or unblocked).
    if (questHandler_) {
        auto& acceptTimeouts = questHandler_->pendingQuestAcceptTimeoutsRef();
        auto& acceptNpcGuids = questHandler_->pendingQuestAcceptNpcGuidsRef();
        for (auto it = acceptTimeouts.begin(); it != acceptTimeouts.end();) {
            it->second -= deltaTime;
            if (it->second <= 0.0f) {
                const uint32_t questId = it->first;
                triggerQuestAcceptResync(questId, "timeout");
                it = acceptTimeouts.erase(it);
                acceptNpcGuids.erase(questId);
            } else {
                ++it;
            }
        }
    }

    // Expire the timed quest watches (0x005dfef0, driven by the client's own
    // periodic player update). The stamps are unix seconds, so the sweep runs
    // once a second rather than once a frame; a watch added with
    // MAX_QUEST_WATCH_TIME comes off five minutes later either way.
    questWatchSweepTimer_ += deltaTime;
    if (questWatchSweepTimer_ >= 1.0f) {
        questWatchSweepTimer_ = 0.0f;
        expireQuestWatches();
    }

    // Announce the corpse-proximity crossing. FrameXML answers CORPSE_IN_RANGE
    // with StaticPopup "RECOVER_CORPSE", whose button calls RetrieveCorpse;
    // without the edge that prompt could never appear and this client's own
    // button was the only way back from a corpse run.
    //
    // The edge is the client's (0x0051f5c0 -> 0x00512c40): within 40 yards
    // (squared distance under 1600, 0x00ac8a78) of where the corpse query
    // placed it, whether or not the corpse itself is in sight. Arriving
    // there fires CORPSE_IN_INSTANCE instead when that place is the entrance
    // of the instance the corpse lies in - the two maps differ - and the
    // interface tells the ghost to go in to be resurrected.
    {
        bool inRange = false;
        if (releasedSpirit_ && corpsePositionValid_ && currentMapId_ == corpseMapId_) {
            const glm::vec3 corpse = corpseServerPos();
            const float dx = movementInfo.x - corpse.y;
            const float dy = movementInfo.y - corpse.x;
            const float dz = movementInfo.z - corpse.z;
            inRange = dx * dx + dy * dy + dz * dz < 1600.0f;
        }
        if (inRange != corpseInRangeAnnounced_) {
            corpseInRangeAnnounced_ = inRange;
            if (!inRange) fireAddonEvent("CORPSE_OUT_OF_RANGE", {});
            else fireAddonEvent(corpseLiesOnMapId_ != corpseMapId_ ? "CORPSE_IN_INSTANCE" : "CORPSE_IN_RANGE", {});
        }
    }

    if (pendingMoneyDeltaTimer_ > 0.0f) {
        pendingMoneyDeltaTimer_ -= deltaTime;
        if (pendingMoneyDeltaTimer_ <= 0.0f) {
            pendingMoneyDeltaTimer_ = 0.0f;
            pendingMoneyDelta_ = 0;
        }
    }

    // The quests asked about this frame, their POIs in one query (T491).
    if (questHandler_) questHandler_->flushQuestPoiQueries();
    // The gossip point's 480 s run out (0x007f5ba0).
    if (questHandler_) questHandler_->lapseGossipPoint();

    if (pendingLoginQuestResync_) {
        pendingLoginQuestResyncTimeout_ -= deltaTime;
        if (resyncQuestLogFromServerSlots(true)) {
            pendingLoginQuestResync_ = false;
            pendingLoginQuestResyncTimeout_ = 0.0f;
            // trackedQuestIds_ was restored from the character config earlier
            // at login, before addons were guaranteed loaded, so that restore
            // may never have reached WatchFrame. This is the first point after
            // world entry where both the quest log and the tracked-quest set
            // are known settled, so force the one redraw the tracker needs.
            fireAddonEvent("QUEST_LOG_UPDATE", {});
        } else if (pendingLoginQuestResyncTimeout_ <= 0.0f) {
            pendingLoginQuestResync_ = false;
            pendingLoginQuestResyncTimeout_ = 0.0f;
            // A new character has no quests, and the server leaves zero fields
            // out of the create block, so no quest slot ever arrives. That is
            // an empty log, not a missing one.
            LOG_INFO("Quest login resync: no quest slot fields in the player's update, ",
                     "taking the quest log as empty");
        }
    }

    // Periodically re-query names for players whose initial CMSG_NAME_QUERY was
    // lost (server didn't respond) or whose entity was recreated while the query
    // was still pending. Runs every 5 seconds to keep overhead minimal.
    if (isInWorld()) {
        static float nameResyncTimer = 0.0f;
        nameResyncTimer += deltaTime;
        if (nameResyncTimer >= 5.0f) {
            nameResyncTimer = 0.0f;
            for (const auto& [guid, entity] : entityController_->getEntityManager().getEntities()) {
                if (!entity || entity->getType() != ObjectType::PLAYER) continue;
                if (guid == playerGuid) continue;
                auto player = std::static_pointer_cast<Player>(entity);
                if (!player->getName().empty()) continue;
                // Player entity exists with empty name and no pending query - resend.
                entityController_->queryPlayerName(guid);
            }
        }
    }

    // The fallback for a server that sends no SMSG_LOOT_MONEY_NOTIFY lives
    // with the state it reads - this ticked a copy of its own that nothing
    // ever set, so the fallback never fired.
    if (inventoryHandler_) inventoryHandler_->tickLootMoneyFallback(deltaTime);

    for (auto it = recentLootMoneyAnnounceCooldowns_.begin(); it != recentLootMoneyAnnounceCooldowns_.end();) {
        it->second -= deltaTime;
        if (it->second <= 0.0f) {
            it = recentLootMoneyAnnounceCooldowns_.erase(it);
        } else {
            ++it;
        }
    }

    // No auto-inspect: 12340 sends CMSG_INSPECT only from NotifyInspect
    // (0x00522870 -> 0x005e76b0), never on its own to dress a model. Other
    // players are dressed from their visible-item fields (0x006de360), and an
    // inspect answer for anyone but the inspect target is dropped (0x006ce0c0).
}

namespace {

/// The events 12340 raises through its queue and nowhere else: by id
/// (0x00615020, no unit: raised with no argument) - QUEST_LOG_UPDATE 0x125
/// (11 sites), PARTY_MEMBERS_CHANGED 0xb5, PARTY_LEADER_CHANGED 0xb6,
/// PARTY_MEMBER_ENABLE/DISABLE 0xb7/0xb8, PARTY_LOOT_METHOD_CHANGED 0xb9,
/// MINIMAP_UPDATE_TRACKING 0xaa, UPDATE_SHAPESHIFT_FORMS 0x178,
/// VOICE_STATUS_UPDATE 0x20f, VOICE_SELF_MUTE 0x22d,
/// BARBER_SHOP_APPEARANCE_APPLIED 0x23d, PARTY_CONVERTED_TO_RAID 0x26d,
/// UPDATE_MULTI_CAST_ACTIONBAR 0x281, QUEST_POI_UPDATE 0x297 - and by unit
/// (0x006143f0): UNIT_AURA 0x8e, UNIT_PORTRAIT_UPDATE 0x91 and
/// UNIT_MODEL_CHANGED 0x92 (0x00618110 from a model built 0x00730100, the
/// helm/cloak flags 0x006e0fd0, a mirror image 0x00608540; 0x006144d0). The
/// one direct site of those two, a waiting portrait's (0x00616e80), uses
/// fireAddonEventNow. Events it also raises directly (mail, calendar, roles,
/// threat) are not here.
constexpr std::array<std::string_view, 14> kQueuedWithoutUnit = {
    "QUEST_LOG_UPDATE", "PARTY_MEMBERS_CHANGED", "PARTY_LEADER_CHANGED", "PARTY_MEMBER_ENABLE",
    "PARTY_MEMBER_DISABLE", "PARTY_LOOT_METHOD_CHANGED", "MINIMAP_UPDATE_TRACKING", "UPDATE_SHAPESHIFT_FORMS",
    "VOICE_STATUS_UPDATE", "VOICE_SELF_MUTE", "BARBER_SHOP_APPEARANCE_APPLIED", "PARTY_CONVERTED_TO_RAID",
    "UPDATE_MULTI_CAST_ACTIONBAR", "QUEST_POI_UPDATE",
};

bool queuedWithoutUnit(const std::string& event) {
    return std::find(kQueuedWithoutUnit.begin(), kQueuedWithoutUnit.end(), event) != kQueuedWithoutUnit.end();
}

}  // namespace

bool GameHandler::isQueuedAddonEvent(const std::string& event) {
    return event == "UNIT_AURA" || event == "UNIT_PORTRAIT_UPDATE" || event == "UNIT_MODEL_CHANGED" ||
           queuedWithoutUnit(event);
}

void GameHandler::setAddonEventCallback(AddonEventCallback cb) {
    addonEventSink_ = std::move(cb);
    queuedAddonEvents_.clear();
    if (!addonEventSink_) {
        addonEventCallback_ = {};
        return;
    }
    // 0x006143f0: an entry already waiting is not added again, however often
    // it is asked for in the frame. The unit's events wait with their unit
    // token (0x00614760 -> 0x0060bf10 names every token of the unit); the
    // others with none (0x0081b530(id, 0)).
    addonEventCallback_ = [this](const std::string& event, const std::vector<std::string>& args) {
        if (!isQueuedAddonEvent(event)) {
            addonEventSink_(event, args);
            return;
        }
        std::pair<std::string, std::vector<std::string>> entry{
            event, queuedWithoutUnit(event) ? std::vector<std::string>{} : args};
        if (std::find(queuedAddonEvents_.begin(), queuedAddonEvents_.end(), entry) == queuedAddonEvents_.end())
            queuedAddonEvents_.push_back(std::move(entry));
    };
}

void GameHandler::raiseQueuedAddonEvents() {
    if (queuedAddonEvents_.empty()) return;
    // What a handler of these asks for is raised the frame after.
    const auto events = std::exchange(queuedAddonEvents_, {});
    const AddonEventCallback sink = addonEventSink_;
    if (!sink) return;
    for (const auto& [event, args] : events) sink(event, args);
}

void GameHandler::update(float deltaTime) {
    // The char-create callback used to be deferred to here, out of the packet
    // handler and so out of any render pass. It is not any more: the
    // SMSG_CHAR_CREATE handler calls charCreateCallback_ itself, and nothing
    // had set the flag this waited on for long enough that the three members
    // behind it were never written at all. A block that cannot run, guarding a
    // deferral that no longer happens, reads as though both still do.
    // Everything here goes by the clock (setUnitClock), not the capped frame:
    // the server's clock ran on through a slow frame. A taxi flew a third
    // slower than its 32 yards a second at ten frames, and the server set the
    // player down 1100 yards behind it. Taken before anything returns: a time
    // without a connection is nobody's.
    deltaTime = takeUnitClock(deltaTime);
    if (!socket) {
        return;
    }

    updateNetworking();
    if (!socket) return;  // disconnect() may have been called
    // Queries answered from the WDB caches, as if their answers had come.
    answerKeptQueries();
    if (!socket) return;
    if (state == WorldState::IN_WORLD) updatePredictedPower();
    tickAccountData(deltaTime);
    tickWorldStateUi();

    // Sends a Warden response built off the main thread. Nothing else does:
    // without this the server's check goes unanswered and it drops the
    // connection a few seconds later.
    if (wardenHandler_) wardenHandler_->update(deltaTime);

    // Fallback for CMSG_CHAR_DELETE with no server response: if the server
    // doesn't send SMSG_CHAR_DELETE within 3 seconds, re-request the character
    // list.  Some server cores silently process the delete without responding.
    if (pendingCharDeleteResponse_) {
        pendingDeleteTimer_ += deltaTime;
        if (pendingDeleteTimer_ >= 3.0f) {
            LOG_WARNING("No SMSG_CHAR_DELETE response after 3s - requesting character list to verify");
            pendingCharDeleteResponse_ = false;
            pendingDeleteFallbackEnum_ = true;
            requestCharacterList();
        }
    }

    // After the fallback SMSG_CHAR_ENUM has been processed, check if the
    // character was actually removed and fire the delete callback.
    if (pendingDeleteFallbackEnum_ && state == WorldState::CHAR_LIST_RECEIVED) {
        pendingDeleteFallbackEnum_ = false;
        uint64_t deletedGuid = pendingDeleteGuid_;
        pendingDeleteGuid_ = 0;
        bool found = false;
        for (const auto& ch : characters) {
            if (ch.guid == deletedGuid) { found = true; break; }
        }
        bool deleted = !found;
        LOG_INFO("Char delete fallback: GUID 0x", std::hex, deletedGuid, std::dec,
                 deleted ? " was deleted" : " still exists");
        std::string msg;
        if (deleted) {
            msg = "Character deleted.";
        } else {
            msg = "Delete failed: the server did not respond. "
                  "This usually happens if you recently logged out - "
                  "wait 20-30 seconds and try again.";
        }
        if (charDeleteCallback_) charDeleteCallback_(deleted, msg);
    }

    settleInteractionObject();

    // No check here that the target is still in view: a unit leaving lets
    // itself go (0x00524350, CombatHandler::unitLeavesView), and one of the
    // group stays the target out of view, as in the client.

    // The player's channel, for click-to-move's kind 1 (0x0072bc70,
    // 0x0073a520).
    clickToMoveWatchChannel();


    // Entering and leaving combat is fired from the update block that carries
    // UNIT_FLAG_IN_COMBAT, in EntityController - not from here.
    //
    // Both places used to fire it, so every fight announced itself twice: the
    // combat text showed "Entering Combat" and then "Entering Combat" again,
    // and the same on the way out. The two do not even agree on the question.
    // This one asked isInCombat(), which is `attacking ||
    // !hostileAttackers_.empty()` - the client's own inference from what it has
    // seen swing - while the other reads the flag the *server* sets, which is
    // what PLAYER_REGEN_DISABLED means in WoW and what decides whether a panel
    // may be changed. Two sources, two edges, at slightly different moments.

    updateTimers(deltaTime);

    // Send periodic heartbeat if in world
    if (state == WorldState::IN_WORLD) {
        timeSinceLastPing += deltaTime;
        // The mover's pitch over time and a full-speed pitcher's held start.
        if (movementHandler_) movementHandler_->updateMoverPitch(deltaTime);
        // The world frame's update (0x004fa040 -> 0x005fab70): while the mover
        // pitches (movement flags 0x40 / 0x80), VEHICLE_ANGLE_UPDATE with its
        // pitch every frame - by its vehicle row (0x005fa910), none without.
        if (movementHandler_ && (movementInfo.hasFlag(MovementFlags::PITCH_UP) ||
                                 movementInfo.hasFlag(MovementFlags::PITCH_DOWN)))
            fireVehicleAngleUpdate(movementInfo.pitch);
        // The mover's server-driven spline run out (0x006eae70).
        if (movementHandler_) movementHandler_->updateMoverSplineDone();
        // NPC dialog emotes as they come due (0x0073adc0).
        updateDialogEmotes();
        // The mover held over ground not yet loaded (0x006f1490).
        if (movementHandler_) movementHandler_->updateMoverTimeSkip(deltaTime);

        const float currentPingInterval =
            (isPreWotlk()) ? game::CLASSIC_PING_INTERVAL_SEC : pingInterval;
        if (timeSinceLastPing >= currentPingInterval) {
            if (socket) {
                sendPing();
            }
            timeSinceLastPing = 0.0f;
        }

        if (movementHandler_) movementHandler_->updateHeartbeat();

        // Check area triggers (instance portals, tavern rests, etc.)
        areaTriggerCheckTimer_ += deltaTime;
        if (areaTriggerCheckTimer_ >= AreaTriggerWatch::kIntervalSeconds) {
            areaTriggerCheckTimer_ = 0.0f;
            checkAreaTriggers();
        }

        // Check if client-side cast timer expired (tick-down is in SpellHandler::updateTimers).
        if (spellHandler_ && spellHandler_->isCasting() && spellHandler_->getCastTimeRemaining() <= 0.0f) {
            // A cast whose time is over stays until its SMSG_SPELL_GO or failure
            // ends it, as the client has it (0x007fecc0): letting go of it here
            // dropped the cast pose, and the craft queue, for as long as the
            // server's answer was on its way. The two seconds are for a server
            // that never sends one.
            if (craftCastGoGraceSec_ < 2.0f) craftCastGoGraceSec_ += deltaTime;
            else spellHandler_->resetCastState();
        } else {
            craftCastGoGraceSec_ = 0.0f;
        }

        // Unit cast states are ticked by SpellHandler::updateTimers()
        // (called from GameHandler::updateTimers above). No duplicate tick-down here.

        // Update combat text (Phase 2)
        updateCombatText(deltaTime);
        // The game interface's frame (0x0052af40) raises the queued events
        // after the frame's other work (0x00614760).
        raiseQueuedAddonEvents();
        tickMinimapPings(deltaTime);
        tickCapturePointWarning();

        // Tick logout countdown
        if (socialHandler_) socialHandler_->updateLogoutCountdown(deltaTime);
        if (socialHandler_) socialHandler_->updateReadyCheckTimer();
        if (socialHandler_) socialHandler_->updateDuelCountdown();

        updateTaxiAndMountState(deltaTime);

        // Update transport manager
        if (transportManager_) {
            transportManager_->setRiderTransport(playerTransportGuid_);
            transportManager_->update(deltaTime);
            updateAttachedTransportChildren(deltaTime);
        }

        updateAutoAttack();
        // A hello the server never answered. It says nothing when it refuses,
        // so this is the only place the refusal can be seen.
        if (pendingNpcHello_.guid != 0 &&
            std::chrono::steady_clock::now() - pendingNpcHello_.sentAt > std::chrono::milliseconds(1500)) {
            const int reaction = pendingNpcHello_.reaction;
            // Where the server has the player: the last movement packet sent.
            // Far from the NPC while the client stands beside it means the
            // server never heard the walk over.
            float sentDistance = -1.0f;
            glm::vec3 sent;
            auto npc = entityController_->getEntityManager().getEntity(pendingNpcHello_.guid);
            if (npc && movementHandler_ && movementHandler_->lastSentPosition(sent)) {
                sentDistance = glm::length(sent - glm::vec3(npc->getX(), npc->getY(), npc->getZ()));
            }
            LOG_WARNING("Talk: ", pendingNpcHello_.name.empty() ? "an NPC" : pendingNpcHello_.name,
                        " (guid 0x", std::hex, pendingNpcHello_.guid, std::dec, ")",
                        " did not answer. Asked from ", pendingNpcHello_.distance,
                        " yards here and ", sentDistance,
                        " from the last position sent to the server (3D); npc flags 0x",
                        std::hex, pendingNpcHello_.npcFlags, std::dec,
                        "; movement allowed=", movementHandler_ && movementHandler_->isServerMovementAllowed(),
                        " taxi=", movementHandler_ && movementHandler_->isOnTaxiFlight(),
                        " taxi mount=", movementHandler_ && movementHandler_->isTaxiMountActive(),
                        "; it regards you as ",
                        reaction >= 1 && reaction <= 8 ? kReputationStandings[reaction - 1].name : "?",
                        ". The server refuses in silence when the NPC is out of reach, busy, "
                        "or regards you as Unfriendly or worse");
            pendingNpcHello_.guid = 0;
        }
        closeLeftInteractions();
        stepSpiritGuide();

        updateEntityInterpolation(deltaTime);

    }
}

// ============================================================
// Single-player local combat
// ============================================================

// ============================================================
// XP tracking
// ============================================================

uint32_t GameHandler::killXp(uint32_t playerLevel, uint32_t victimLevel) {
    return CombatHandler::killXp(playerLevel, victimLevel);
}

void GameHandler::handleXpGain(network::Packet& packet) {
    if (combatHandler_) combatHandler_->handleXpGain(packet);
}

void GameHandler::addMoneyCopper(uint32_t amount) {
    if (inventoryHandler_) inventoryHandler_->addMoneyCopper(amount);
}

void GameHandler::addSystemChatMessage(const std::string& message) {
    if (chatHandler_) chatHandler_->addSystemChatMessage(message);
}
void GameHandler::addLocalChatLine(game::ChatType type, const std::string& message) {
    if (chatHandler_) chatHandler_->addLocalChatLine(type, message);
}

void GameHandler::raiseUiError(const std::string& message) {
    // On screen and nowhere else, which is where the real client puts these.
    //
    // This wrote the same line to the chat log as well, on the grounds that
    // these messages had been chat-only before the on-screen line existed and
    // taking them out would lose them. In a fight it loses nothing and costs a
    // great deal: "Not ready", "Not enough rage" and "You can't do that right
    // now" arrive once per rejected keypress, so a few seconds of combat
    // scrolls the log past everything that mattered - the loot, the whispers,
    // the guild chat. UIErrorsFrame is the red line above the middle of the
    // screen and it is transient on purpose.
    //
    // Through addUIError rather than firing the event again here: it already
    // raises UI_ERROR_MESSAGE, which is what addons watch and what
    // UIErrorsFrame is registered for.
    addUIError(message);
}

void GameHandler::sayGameError(const server_notice::GameError& error, const std::vector<std::string>& args) {
    const std::string text = interfaceFormat(error.key, error.enUS, args);
    if (text.empty()) return;
    switch (error.line) {
        case server_notice::Line::Chat:  addSystemChatMessage(text); break;
        case server_notice::Line::Info:  addUIInfoMessage(text); break;
        case server_notice::Line::Error: addUIError(text); break;
    }
}

// ============================================================
// Taxi / Flight Path Handlers
// ============================================================

void GameHandler::updateClientTaxi(float deltaTime) {
    if (movementHandler_) movementHandler_->updateClientTaxi(deltaTime);
}

void GameHandler::closeTaxi() {
    if (movementHandler_) movementHandler_->closeTaxi();
}

uint32_t GameHandler::creatureTypeFlags(uint32_t creatureType) const {
    if (!creatureTypeFlagsLoaded_) {
        auto* am = services_.assetManager;
        if (!am || !am->isInitialized()) return 0;
        creatureTypeFlagsLoaded_ = true;
        if (auto dbc = am->loadDBCOptional("CreatureType.dbc"); dbc && dbc->getFieldCount() >= 2) {
            const uint32_t last = dbc->getFieldCount() - 1;
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                creatureTypeFlags_[dbc->getUInt32(i, 0)] = dbc->getUInt32(i, last);
        }
    }
    const auto it = creatureTypeFlags_.find(creatureType);
    return it != creatureTypeFlags_.end() ? it->second : 0;
}

const TaxiMap& GameHandler::getTaxiMap() const {
    static const TaxiMap empty;
    return movementHandler_ ? movementHandler_->getTaxiMap() : empty;
}

std::pair<float, float> GameHandler::taxiLegPosition(uint32_t nodeId) const {
    return movementHandler_ ? movementHandler_->taxiLegPosition(nodeId) : std::pair<float, float>{0.0f, 0.0f};
}

uint32_t GameHandler::getTaxiCostTo(uint32_t destNodeId) const {
    if (movementHandler_) return movementHandler_->getTaxiCostTo(destNodeId);
    return 0;
}

bool GameHandler::hasTaxiRouteTo(uint32_t destNodeId) const {
    return movementHandler_ && movementHandler_->hasTaxiRouteTo(destNodeId);
}

std::vector<uint32_t> GameHandler::getTaxiRouteTo(uint32_t destNodeId) const {
    if (movementHandler_) return movementHandler_->getTaxiRouteTo(destNodeId);
    return {};
}

void GameHandler::activateTaxi(uint32_t destNodeId) {
    if (movementHandler_) movementHandler_->activateTaxi(destNodeId);
}

// ============================================================
// Server Info Command Handlers
// ============================================================

uint32_t GameHandler::generateClientSeed() {
    // Generate cryptographically random seed
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<uint32_t> dis(1, 0xFFFFFFFF);
    return dis(gen);
}

void GameHandler::setState(WorldState newState) {
    if (state != newState) {
        LOG_DEBUG("World state: ", static_cast<int>(state), " -> ", static_cast<int>(newState));
        state = newState;
    }
}

void GameHandler::fail(const std::string& reason) {
    LOG_ERROR("World connection failed: ", reason);
    setState(WorldState::FAILED);

    if (onFailure) {
        onFailure(reason);
    }
}

// ============================================================
// Player Skills
// ============================================================

static const std::string kEmptySkillName;

const std::string& GameHandler::getSkillName(uint32_t skillId) const {
    // Asked for a name is a reason to read the file. The load used to be
    // driven only from the *write* paths - a player update block carrying
    // skill fields, the spellbook building its tabs - so if every one of those
    // ran before the assets were up, nothing ever went back for it and every
    // skill stayed nameless. getSpellName has always done this; this did not.
    loadSkillLineDbc();
    auto it = skillLineNames_.find(skillId);
    return (it != skillLineNames_.end()) ? it->second : kEmptySkillName;
}

uint32_t GameHandler::getSkillCategory(uint32_t skillId) const {
    // Loaded on the ask, like getSkillName above and for the same reason: the
    // write paths can all have run before the assets were up, and then nothing
    // goes back for the file.
    loadSkillLineDbc();
    auto it = skillLineCategories_.find(skillId);
    return (it != skillLineCategories_.end()) ? it->second : 0;
}

const std::string& GameHandler::getSkillCategoryName(uint32_t categoryId) const {
    loadSkillLineDbc();
    auto it = skillCategoryNames_.find(categoryId);
    return (it != skillCategoryNames_.end()) ? it->second : kEmptySkillName;
}

uint32_t GameHandler::getSkillCategorySortIndex(uint32_t categoryId) const {
    loadSkillLineDbc();
    auto it = skillCategorySort_.find(categoryId);
    // Unknown headings sort last rather than first, so a category this build's
    // file does not name cannot displace the ones it does.
    return (it != skillCategorySort_.end()) ? it->second : 0xFFFFFFFFu;
}

void GameHandler::setSkillCategoryCollapsed(uint32_t categoryId, bool collapsed) {
    if (categoryId == 0) return;
    if (collapsed) collapsedSkillCategories_.insert(categoryId);
    else           collapsedSkillCategories_.erase(categoryId);
}

bool GameHandler::isProfessionSpell(uint32_t spellId) const {
    auto slIt = spellToSkillLine_.find(spellId);
    if (slIt == spellToSkillLine_.end()) return false;
    auto catIt = skillLineCategories_.find(slIt->second);
    if (catIt == skillLineCategories_.end()) return false;
    // Category 11 = profession (Blacksmithing, etc.), 9 = secondary (Cooking, First Aid, Fishing)
    return catIt->second == 11 || catIt->second == 9;
}

void GameHandler::loadSkillLineDbc() const {
    if (spellHandler_) spellHandler_->loadSkillLineDbc();
}

void GameHandler::extractSkillFields(const FlatFieldMap& fields) {
    if (spellHandler_) spellHandler_->extractSkillFields(fields);
}

void GameHandler::extractExploredZoneFields(const FlatFieldMap& fields) {
    if (spellHandler_) spellHandler_->extractExploredZoneFields(fields);
}

std::string GameHandler::getCharacterConfigDir() {
    return core::getConfigRoot() + "/characters";
}

static const std::string EMPTY_MACRO_TEXT;

const std::string& GameHandler::getMacroText(uint32_t macroId) const {
    auto it = macros_.find(macroId);
    return (it != macros_.end()) ? it->second : EMPTY_MACRO_TEXT;
}

uint32_t GameHandler::countItemInBags(uint32_t itemId) const {
    return getInventory().countItem(itemId);
}

bool GameHandler::getCraftingRank(int& rank, int& maxRank) const {
    rank = maxRank = 0;
    const uint32_t line = getCraftingSkillLine();
    if (line == 0 || !spellHandler_) return false;
    if (const auto& link = spellHandler_->getCraftingLink(); link && link->guid != playerGuid) {
        rank = link->rank;
        maxRank = link->maxRank;
        return true;
    }
    if (const auto it = getPlayerSkills().find(line); it != getPlayerSkills().end()) {
        // 0x0051a250, 0x00594710: with the lasting bonus, where there is any.
        const PlayerSkill& sk = it->second;
        rank = sk.value != 0 ? sk.value + sk.bonusPerm : 0;
        maxRank = sk.maxValue != 0 ? sk.maxValue + sk.bonusPerm : 0;
    }
    return true;
}

// 0x005dd5a0
std::vector<trade_skill::Recipe> GameHandler::getCraftingRecipes(std::vector<uint32_t>* unknownItems) const {
    std::vector<trade_skill::Recipe> out;
    const uint32_t line = getCraftingSkillLine();
    if (line == 0 || !spellHandler_) return out;
    const auto& link = spellHandler_->getCraftingLink();
    // The rank the colours go by: the link's, or the player's without a bonus.
    int rank = 0;
    if (link && link->guid != playerGuid) rank = link->rank;
    else if (const auto it = getPlayerSkills().find(line); it != getPlayerSkills().end()) rank = it->second.value;

    const auto add = [&](uint32_t spellId) {
        const auto it = spellNameCache_.find(spellId);
        if (it == spellNameCache_.end() || (it->second.attr & 0x20u) == 0) return;   // a trade spell's attribute
        const SpellNameEntry& se = it->second;
        trade_skill::Recipe r;
        r.spellId = spellId;
        r.name = se.name;
        r.trivialAt = static_cast<int>(se.trivialSkillHigh);
        r.difficulty = trade_skill::difficulty(rank, r.trivialAt, static_cast<int>(se.trivialSkillLow));
        for (const auto& reagent : se.reagents) {
            if (reagent.itemId == 0 || reagent.count == 0) continue;
            const int enough = static_cast<int>(countItemInBags(reagent.itemId) / reagent.count);
            r.canMake = r.canMake < 0 ? enough : std::min(r.canMake, enough);
        }
        const uint32_t effect = se.effectIds[0];
        if ((effect == 24 || effect == 157 || effect == 59) && se.effectItemType0 != 0) {
            if (const auto* item = getItemInfo(se.effectItemType0)) {
                if (item->valid) {
                    r.itemClass = static_cast<int32_t>(item->itemClass);
                    r.itemSubClass = static_cast<int32_t>(item->subClass);
                    r.itemLevel = item->itemLevel;
                    r.slots = trade_skill::itemSlots(item->inventoryType);
                }
            } else if (unknownItems) {
                unknownItems->push_back(se.effectItemType0);
            }
        } else {
            r.slots = trade_skill::enchantSlots(se.equippedItemClass, se.equippedItemSubClassMask,
                                                se.equippedItemInventoryTypes);
        }
        out.push_back(std::move(r));
    };
    if (link) {
        for (const uint32_t spellId : link->spells) add(spellId);
    } else {
        for (const uint32_t spellId : getKnownSpells()) {
            const auto it = spellToSkillLine_.find(spellId);
            if (it != spellToSkillLine_.end() && it->second == line) add(spellId);
        }
    }
    return out;
}

const std::string& GameHandler::getMacroName(uint32_t macroId) const {
    auto it = macroNames_.find(macroId);
    return (it != macroNames_.end()) ? it->second : EMPTY_MACRO_TEXT;
}

const std::string& GameHandler::getMacroIcon(uint32_t macroId) const {
    auto it = macroIcons_.find(macroId);
    return (it != macroIcons_.end()) ? it->second : EMPTY_MACRO_TEXT;
}

void GameHandler::setMacroMeta(uint32_t macroId, const std::string& name,
                               const std::string& icon) {
    if (name.empty()) macroNames_.erase(macroId); else macroNames_[macroId] = name;
    if (icon.empty()) macroIcons_.erase(macroId); else macroIcons_[macroId] = icon;
    saveCharacterConfig();
}

std::vector<uint32_t> GameHandler::getMacroIds() const {
    std::vector<uint32_t> ids;
    ids.reserve(macros_.size());
    for (const auto& [id, text] : macros_) { (void)text; ids.push_back(id); }
    for (const auto& [id, name] : macroNames_)
        if (!name.empty() && !macros_.count(id)) ids.push_back(id);
    std::sort(ids.begin(), ids.end());
    return ids;
}

bool GameHandler::macroExists(uint32_t macroId) const {
    return macroId != 0 && (!getMacroText(macroId).empty() || !getMacroName(macroId).empty());
}

std::vector<macro_list::Entry> GameHandler::macroList() const {
    std::vector<macro_list::Entry> list;
    for (const uint32_t id : getMacroIds()) list.push_back({id, getMacroName(id)});
    return list;
}

void GameHandler::deleteMacro(uint32_t macroId) {
    if (!macroExists(macroId)) return;
    setMacroText(macroId, std::string());
    setMacroMeta(macroId, std::string(), std::string());
    for (int slot = 0; slot < ACTION_BAR_SLOTS; ++slot) {
        const auto& action = actionBar[static_cast<size_t>(slot)];
        if (action.type == ActionBarSlot::MACRO && action.id == macroId)
            setActionBarSlot(slot, ActionBarSlot::EMPTY, 0);
    }
}

void GameHandler::setMacroText(uint32_t macroId, const std::string& text) {
    if (text.empty())
        macros_.erase(macroId);
    else
        macros_[macroId] = text;
    saveCharacterConfig();
}

void GameHandler::saveCharacterConfig() {
    const Character* ch = getActiveCharacter();
    if (!ch || ch->name.empty()) return;
    // Not before this character's own has been read: what is here until then
    // is the one's before.
    if (characterConfigOf_ != playerGuid) return;
    saveAccountMacros();

    std::string dir = getCharacterConfigDir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    std::string path = dir + "/" + ch->name + ".cfg";
    std::ofstream out(path);
    if (!out.is_open()) {
        LOG_WARNING("Could not save character config to ", path);
        return;
    }

    out << "character_guid=" << playerGuid << "\n";
    out << "gender=" << static_cast<int>(ch->gender) << "\n";
    // For male/female, derive from gender; only nonbinary has a meaningful separate choice
    bool saveUseFemaleModel = (ch->gender == Gender::NONBINARY) ? ch->useFemaleModel
                                                                 : (ch->gender == Gender::FEMALE);
    out << "use_female_model=" << (saveUseFemaleModel ? 1 : 0) << "\n";
    for (int i = 0; i < ACTION_BAR_SLOTS; i++) {
        out << "action_bar_" << i << "_type=" << static_cast<int>(actionBar[i].type) << "\n";
        out << "action_bar_" << i << "_id=" << actionBar[i].id << "\n";
    }

    // Macros by the client's ids; before this line was written, the
    // character's were 37 to 54.
    out << "macro_ids=12340\n";
    // Save client-side macro text (escape newlines as \n literal), the
    // character's: the account's have a file of their own
    for (const auto& [id, text] : macros_) {
        if (!text.empty() && macro_list::perCharacter(id)) {
            std::string escaped;
            escaped.reserve(text.size());
            for (char c : text) {
                if (c == '\n') { escaped += "\\n"; }
                else if (c == '\r') { /* skip CR */ }
                else if (c == '\\') { escaped += "\\\\"; }
                else { escaped += c; }
            }
            out << "macro_" << id << "_text=" << escaped << "\n";
        }
    }
    for (const auto& [id, name] : macroNames_) {
        if (!name.empty() && macro_list::perCharacter(id)) out << "macro_" << id << "_name=" << name << "\n";
    }
    for (const auto& [id, icon] : macroIcons_) {
        if (!icon.empty() && macro_list::perCharacter(id)) out << "macro_" << id << "_icon=" << icon << "\n";
    }

    // The quest log itself is not saved: the server sends it on every login,
    // so a stored copy could only ever be staler than what arrives. What is
    // saved below is the tracker selection, which is a client-side choice the
    // server knows nothing about.

    // Save tracked quest IDs so the quest tracker restores on login
    if (!trackedQuestIds_.empty()) {
        std::string ids;
        for (uint32_t qid : questWatchOrder_) {
            if (!ids.empty()) ids += ',';
            ids += std::to_string(qid);
        }
        out << "tracked_quests=" << ids << "\n";
    }

    // Which reputation headers are closed. The server has no opinion about it,
    // so this file is the only place it can survive a logout.
    if (!collapsedFactionIds_.empty()) {
        std::string ids;
        for (uint32_t fid : collapsedFactionIds_) {
            if (!ids.empty()) ids += ',';
            ids += std::to_string(fid);
        }
        out << "collapsed_factions=" << ids << "\n";
    }
    if (!collapsedSkillCategories_.empty()) {
        std::string ids;
        for (uint32_t cid : collapsedSkillCategories_) {
            if (!ids.empty()) ids += ',';
            ids += std::to_string(cid);
        }
        out << "collapsed_skill_categories=" << ids << "\n";
    }

    LOG_INFO("Character config saved to ", path);
}

void GameHandler::loadCharacterConfig() {
    const Character* ch = getActiveCharacter();
    if (!ch || ch->name.empty()) return;

    // These selections are per-character. Clear the previous character's
    // values even when the new character has no saved config yet.
    trackedQuestIds_.clear();
    questWatchOrder_.clear();
    // The watch stamps are wall-clock and are deliberately not saved (see
    // questWatchExpiry_), so a new character starts with none at all.
    questWatchExpiry_.clear();

    // The macros of the character before are not this one's. The account's
    // are in a file of its own; what this character's has of them is from
    // before there was one, and is taken for what that does not have.
    putMacros(true, {});
    (void)loadAccountMacros();
    characterConfigOf_ = playerGuid;

    std::string path = getCharacterConfigDir() + "/" + ch->name + ".cfg";
    std::ifstream in(path);
    if (!in.is_open()) return;
    bool macroIdsAreTheClients = false;
    struct OldMacro { std::string text, name, icon; };
    std::map<uint32_t, OldMacro> oldAccountMacros;

    uint64_t savedGuid = 0;
    std::array<int, ACTION_BAR_SLOTS> types{};
    std::array<uint32_t, ACTION_BAR_SLOTS> ids{};
    bool hasSlots = false;
    int savedGender = -1;
    int savedUseFemaleModel = -1;

    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        if (key == "character_guid") {
            try { savedGuid = std::stoull(val); } catch (...) {}
        } else if (key == "gender") {
            try { savedGender = std::stoi(val); } catch (...) {}
        } else if (key == "use_female_model") {
            try { savedUseFemaleModel = std::stoi(val); } catch (...) {}
        } else if (key == "macro_ids") {
            macroIdsAreTheClients = true;
        } else if (key.rfind("macro_", 0) == 0) {
            // Parse macro_N_text
            size_t firstUnder = 6; // length of "macro_"
            size_t secondUnder = key.find('_', firstUnder);
            if (secondUnder == std::string::npos) continue;
            uint32_t macroId = 0;
            try { macroId = static_cast<uint32_t>(std::stoul(key.substr(firstUnder, secondUnder - firstUnder))); } catch (...) { continue; }
            if (!macroIdsAreTheClients && macroId > macro_list::kAccountMacros) macroId = macro_list::fileId(macroId, true);
            const bool character = macro_list::perCharacter(macroId);
            if (!character && macroIdsAreTheClients) continue;
            OldMacro* old = character ? nullptr : &oldAccountMacros[macroId];
            if (key.substr(secondUnder + 1) == "text" && !val.empty()) {
                // Unescape \n and \\ sequences
                std::string unescaped;
                unescaped.reserve(val.size());
                for (size_t i = 0; i < val.size(); ++i) {
                    if (val[i] == '\\' && i + 1 < val.size()) {
                        if (val[i+1] == 'n')  { unescaped += '\n'; ++i; }
                        else if (val[i+1] == '\\') { unescaped += '\\'; ++i; }
                        else { unescaped += val[i]; }
                    } else {
                        unescaped += val[i];
                    }
                }
                (old ? old->text : macros_[macroId]) = std::move(unescaped);
            } else if (key.substr(secondUnder + 1) == "name" && !val.empty()) {
                (old ? old->name : macroNames_[macroId]) = val;
            } else if (key.substr(secondUnder + 1) == "icon" && !val.empty()) {
                (old ? old->icon : macroIcons_[macroId]) = val;
            }
        } else if ((key == "tracked_quests" || key == "collapsed_factions" ||
                    key == "collapsed_skill_categories") && !val.empty()) {
            // Parse a comma-separated id list into the matching selection.
            // map_visible_quests was a fourth of these and is no longer read:
            // the quests whose objectives the maps draw are the ones in the
            // log and the ones being tracked. An old file still carrying the
            // key falls through to the unknown-key branch.
            auto& destination =
                  key == "tracked_quests"    ? trackedQuestIds_
                : key == "collapsed_factions" ? collapsedFactionIds_
                                              : collapsedSkillCategories_;
            if (key == "collapsed_factions") reputationRowsDirty_ = true;
            destination.clear();
            if (&destination == &trackedQuestIds_) questWatchOrder_.clear();
            size_t tqPos = 0;
            while (tqPos <= val.size()) {
                size_t comma = val.find(',', tqPos);
                std::string idStr = (comma != std::string::npos)
                    ? val.substr(tqPos, comma - tqPos) : val.substr(tqPos);
                try {
                    uint32_t qid = static_cast<uint32_t>(std::stoul(idStr));
                    if (qid != 0 && destination.insert(qid).second &&
                        &destination == &trackedQuestIds_) {
                        questWatchOrder_.push_back(qid);
                    }
                } catch (...) {}
                if (comma == std::string::npos) break;
                tqPos = comma + 1;
            }
        } else if (key.rfind("action_bar_", 0) == 0) {
            // Parse action_bar_N_type or action_bar_N_id
            size_t firstUnderscore = 11; // length of "action_bar_"
            size_t secondUnderscore = key.find('_', firstUnderscore);
            if (secondUnderscore == std::string::npos) continue;
            int slot = -1;
            try { slot = std::stoi(key.substr(firstUnderscore, secondUnderscore - firstUnderscore)); } catch (...) { continue; }
            if (slot < 0 || slot >= ACTION_BAR_SLOTS) continue;
            std::string suffix = key.substr(secondUnderscore + 1);
            try {
                if (suffix == "type") {
                    types[slot] = std::stoi(val);
                    hasSlots = true;
                } else if (suffix == "id") {
                    ids[slot] = static_cast<uint32_t>(std::stoul(val));
                    hasSlots = true;
                }
            } catch (...) {}
        }
    }

    // Validate guid matches current character
    if (savedGuid != 0 && savedGuid != playerGuid) {
        LOG_WARNING("Character config guid mismatch for ", ch->name, ", using defaults");
        putMacros(true, {});
        return;
    }

    // Apply saved gender and body type (allows nonbinary to persist even though server only stores male/female)
    if (savedGender >= 0 && savedGender <= 2) {
        for (auto& character : characters) {
            if (character.guid == playerGuid) {
                character.gender = static_cast<Gender>(savedGender);
                if (character.gender == Gender::NONBINARY) {
                    // Only nonbinary characters have a meaningful body type choice
                    if (savedUseFemaleModel >= 0) {
                        character.useFemaleModel = (savedUseFemaleModel != 0);
                    }
                } else {
                    // Male/female always use the model matching their gender
                    character.useFemaleModel = (character.gender == Gender::FEMALE);
                }
                LOG_INFO("Applied saved gender: ", getGenderName(character.gender),
                         ", body type: ", (character.useFemaleModel ? "feminine" : "masculine"));
                break;
            }
        }
    }

    if (hasSlots) {
        for (int i = 0; i < ACTION_BAR_SLOTS; i++) {
            actionBar[i].type = static_cast<ActionBarSlot::Type>(types[i]);
            actionBar[i].id = ids[i];
        }
        LOG_INFO("Character config loaded from ", path);
    }
    for (auto& [id, old] : oldAccountMacros) {
        if (old.text.empty() && old.name.empty()) continue;
        const uint32_t to = macro_list::mergedId(macroList(), {id, old.name});
        if (to == 0) continue;
        if (!old.text.empty()) macros_[to] = std::move(old.text);
        if (!old.name.empty()) macroNames_[to] = std::move(old.name);
        if (!old.icon.empty()) macroIcons_[to] = std::move(old.icon);
    }
    saveAccountMacros();
    settleMacroSlots(*this);
    // The macros are read with the rest, and the client announces them once
    // its file is read (0x00567c10 -> 0x00566240, UPDATE_MACROS 0x180).
    fireAddonEvent("UPDATE_MACROS", {});
}

void GameHandler::setTransportAttachment(uint64_t childGuid, ObjectType type, uint64_t transportGuid,
                                         const glm::vec3& localOffset, bool hasLocalOrientation,
                                         float localOrientation,
                                         bool offsetNeedsTransportResolution) {
    if (movementHandler_) movementHandler_->setTransportAttachment(
        childGuid, type, transportGuid, localOffset, hasLocalOrientation,
        localOrientation, offsetNeedsTransportResolution);
}

void GameHandler::clearTransportAttachment(uint64_t childGuid) {
    if (movementHandler_) movementHandler_->clearTransportAttachment(childGuid);
}

void GameHandler::updateAttachedTransportChildren(float deltaTime) {
    if (movementHandler_) movementHandler_->updateAttachedTransportChildren(deltaTime);
}

// ============================================================
// Mail System
// ============================================================


void GameHandler::openMailbox(uint64_t guid) {
    if (inventoryHandler_) inventoryHandler_->openMailbox(guid);
}

void GameHandler::closeMailbox() {
    if (inventoryHandler_) inventoryHandler_->closeMailbox();
}

void GameHandler::refreshMailList() {
    if (inventoryHandler_) inventoryHandler_->refreshMailList();
}

void GameHandler::checkInbox() {
    if (inventoryHandler_) inventoryHandler_->checkInbox();
}

uint32_t GameHandler::getMailTotalCount() const {
    return inventoryHandler_ ? inventoryHandler_->mailTotalCount() : 0;
}

std::vector<MailMessage> GameHandler::latestMailLetters() const {
    std::vector<MailMessage> out;
    if (!inventoryHandler_) return out;
    for (const auto& p : inventoryHandler_->pendingMail()) {
        // 0x0056f3a0 skips a slot with neither a guid nor an entry, and one
        // whose letter is still on its way.
        if (p.senderGuid == 0 && p.senderEntry == 0) continue;
        if (p.delay > 0.0f) continue;
        MailMessage m;
        // 0x0056d960 takes a player's (0) and a calendar letter's (5) sender
        // from the guid it is given alike.
        m.messageType = static_cast<uint8_t>(p.messageType == 5 ? 0 : p.messageType);
        m.senderGuid = p.senderGuid;
        m.senderEntry = p.senderEntry;
        m.stationeryId = p.stationery;
        out.push_back(m);
    }
    return out;
}

void GameHandler::sendMail(const std::string& recipient, const std::string& subject,
                           const std::string& body, uint64_t money, uint64_t cod) {
    if (inventoryHandler_) inventoryHandler_->sendMail(recipient, subject, body, money, cod);
}

bool GameHandler::attachItemFromBackpack(int backpackIndex, int attachIndex) {
    return inventoryHandler_ && inventoryHandler_->attachItemFromBackpack(backpackIndex, attachIndex);
}

bool GameHandler::attachItemFromBag(int bagIndex, int slotIndex, int attachIndex) {
    return inventoryHandler_ && inventoryHandler_->attachItemFromBag(bagIndex, slotIndex, attachIndex);
}

bool GameHandler::detachMailAttachment(int attachIndex) {
    return inventoryHandler_ && inventoryHandler_->detachMailAttachment(attachIndex);
}

void GameHandler::clearMailAttachments() {
    if (inventoryHandler_) inventoryHandler_->clearMailAttachments();
}

int GameHandler::getMailAttachmentCount() const {
    if (inventoryHandler_) return inventoryHandler_->getMailAttachmentCount();
    return 0;
}

void GameHandler::mailTakeMoney(uint32_t mailId) {
    if (inventoryHandler_) inventoryHandler_->mailTakeMoney(mailId);
}

void GameHandler::mailTakeItem(uint32_t mailId, uint32_t itemGuidLow) {
    if (inventoryHandler_) inventoryHandler_->mailTakeItem(mailId, itemGuidLow);
}

void GameHandler::autoLootMail(uint32_t mailId) {
    if (inventoryHandler_) inventoryHandler_->autoLootMail(mailId);
}

void GameHandler::mailDelete(uint32_t mailId) {
    if (inventoryHandler_) inventoryHandler_->mailDelete(mailId);
}

void GameHandler::mailReturnToSender(uint32_t mailId) {
    if (inventoryHandler_) inventoryHandler_->mailReturnToSender(mailId);
}

void GameHandler::mailMarkAsRead(uint32_t mailId) {
    if (inventoryHandler_) inventoryHandler_->mailMarkAsRead(mailId);
}

glm::vec3 GameHandler::getComposedWorldPosition() {
    if (playerTransportGuid_ != 0 && transportManager_) {
        auto* tr = transportManager_->getTransport(playerTransportGuid_);
        if (tr) {
            return transportManager_->getPlayerWorldPosition(playerTransportGuid_, playerTransportOffset_);
        }
        // Transport not tracked - fall through to normal position
    }
    // Not on transport, return normal movement position
    return glm::vec3(movementInfo.x, movementInfo.y, movementInfo.z);
}

void GameHandler::beginPlayerTransportWorldTransfer(
    uint32_t destinationMapId, const glm::vec3& wireOffset) {
    if (playerTransportGuid_ == 0) return;

    pendingPlayerTransportTransfer_ = true;
    pendingPlayerTransportGuid_ = playerTransportGuid_;
    pendingPlayerTransportMapId_ = destinationMapId;
    pendingPlayerTransportOffset_ = wireOffset;
    pendingPlayerTransportFacing_.reset();
    pendingPlayerTransportEntry_ = 0;
    if (transportManager_) {
        if (const auto* transport = transportManager_->getTransport(playerTransportGuid_)) {
            pendingPlayerTransportEntry_ = transport->entry;
        }
    }

    LOG_WARNING("Transport world transfer armed: guid=0x", std::hex,
                pendingPlayerTransportGuid_, std::dec,
                " entry=", pendingPlayerTransportEntry_,
                " destinationMap=", destinationMapId,
                " wire offset=(", wireOffset.x, ",", wireOffset.y, ",", wireOffset.z, ")");
}

void GameHandler::awaitPlayerTransport(uint64_t transportGuid, const glm::vec3& wireOffset, float facingOnIt) {
    if (!pendingPlayerTransportTransfer_ || pendingPlayerTransportGuid_ != transportGuid) {
        LOG_WARNING("Transport of the player not here yet: guid=0x", std::hex, transportGuid, std::dec,
                    " wire offset=(", wireOffset.x, ",", wireOffset.y, ",", wireOffset.z, ")");
        pendingPlayerTransportEntry_ = 0;
    }
    pendingPlayerTransportTransfer_ = true;
    pendingPlayerTransportGuid_ = transportGuid;
    pendingPlayerTransportMapId_ = currentMapId_;
    pendingPlayerTransportOffset_ = wireOffset;
    pendingPlayerTransportFacing_ = facingOnIt;
}

void GameHandler::forgetPendingPlayerTransport() {
    pendingPlayerTransportTransfer_ = false;
    pendingPlayerTransportGuid_ = 0;
    pendingPlayerTransportEntry_ = 0;
    pendingPlayerTransportMapId_ = 0xFFFFFFFFu;
    pendingPlayerTransportFacing_.reset();
    pendingPlayerTransportSince_.reset();
}

void GameHandler::armLoadingScreenCrossing(uint32_t entry, uint32_t fromMap) {
    loadingScreenCrossing_.reset();
    if (entry == 0) return;
    // The player's transport is the one named (0x0040ad50 compares its
    // entry), and its template's first datum the taxi path it runs.
    if (pendingPlayerTransportEntry_ != entry) return;
    const auto* info = getCachedGameObjectInfo(entry);
    if (!info || info->type != 15 || !info->hasData || info->data[0] == 0) return;
    loadingScreenCrossing_ = LoadingScreenCrossing{info->data[0], fromMap};
}

void GameHandler::armTransportLegCrossing(uint32_t entry, uint32_t mapId, const glm::vec2& leftFromWire) {
    loadingScreenCrossing_.reset();
    if (entry == 0) return;
    const auto* info = getCachedGameObjectInfo(entry);
    if (!info || info->type != 15 || !info->hasData || info->data[0] == 0) return;
    loadingScreenCrossing_ = LoadingScreenCrossing{info->data[0], mapId, leftFromWire};
}

bool GameHandler::completePlayerTransportWorldTransfer(
    uint64_t transportGuid, glm::vec3& worldPosition) {
    if (!pendingPlayerTransportTransfer_ || !transportManager_ ||
        currentMapId_ != pendingPlayerTransportMapId_) {
        return false;
    }

    auto* transport = transportManager_->getTransport(transportGuid);
    if (!transport) return false;
    const bool matchingTransport = transportGuid == pendingPlayerTransportGuid_ ||
        (pendingPlayerTransportEntry_ != 0 &&
         transport->entry == pendingPlayerTransportEntry_);
    if (!matchingTransport) return false;

    // The wire's offset, put in this ship's axes now its kind is known: it
    // was swapped as canonical, which for a WMO ship - every boat and
    // zeppelin - is not how its offsets are kept, and put the player across
    // the deck from where the server has them.
    const glm::vec3 localOffset =
        transportManager_->serverToTransportLocal(transportGuid, pendingPlayerTransportOffset_);
    setPlayerOnTransport(transportGuid, localOffset);
    worldPosition = transportManager_->getPlayerWorldPosition(transportGuid, localOffset);
    setPosition(worldPosition.x, worldPosition.y, worldPosition.z);
    // Facing the transport's way plus its own on it (0x009872c0 -> 0x004f42a0).
    if (pendingPlayerTransportFacing_) {
        if (const auto facing = transportManager_->transportFacing(transportGuid))
            setOrientation(transport_local::worldYaw(*facing, *pendingPlayerTransportFacing_));
    }

    LOG_WARNING("Transport world transfer restored: guid=0x", std::hex,
                transportGuid, std::dec,
                " entry=", transport->entry,
                " map=", currentMapId_,
                " local=(", localOffset.x, ",", localOffset.y, ",", localOffset.z, ") world=(",
                worldPosition.x, ",", worldPosition.y, ",", worldPosition.z, ")");

    forgetPendingPlayerTransport();
    transportTransferArrived_ = true;
    return true;
}

// Which transport the player is on, from the ground under its feet, as the
// client decides it after every step (transport_boarding.hpp): onto any game
// object flagged GO_FLAG_TRANSPORT whose floor it stands on, off it onto the
// world's ground unless the transport still holds it, and no change in the
// air. Shared between the GUI Application's per-frame update loop and any
// other driver (e.g. a headless harness) that knows the player's current
// canonical world position but has no renderer/camera of its own.
void GameHandler::updateM2TransportBoarding(const glm::vec3& playerCanonical) {
    auto* tm = getTransportManager();
    if (!tm) return;
    // Nothing is known of the ground before the transport the player is on is here. One that
    // does not come - its model is not to be had - is not waited for endlessly.
    if (pendingPlayerTransportTransfer_) {
        const auto now = core::steadyNow();
        if (!pendingPlayerTransportSince_) pendingPlayerTransportSince_ = now;
        if (now - *pendingPlayerTransportSince_ < std::chrono::seconds(60)) return;
        LOG_WARNING("Transport of the player not come within a minute: guid=0x", std::hex, pendingPlayerTransportGuid_,
                    std::dec, " - no longer waited for");
        forgetPendingPlayerTransport();
    }
    // Only a step hands the ground's owner on (0x00762e00), and a mover
    // that stands still takes none: a zeppelin that docks under a standing
    // player passes him by, and he boards with his first step on its deck
    // (T577).
    if (!transport_boarding::stepsMover(movementInfo.flags)) return;
    // A step that changed the transport tells the server so, the player
    // being the active mover (0x00762e00 -> 0x006eb0b0: CMSG_MOVE_CHNG_TRANSPORT,
    // 0x38d) - without it the realm never had the passenger, and the
    // zeppelin it moved to the next map left him behind.
    const uint64_t before = getPlayerTransportGuid();
    const auto sayChange = [this, before] {
        if (getPlayerTransportGuid() == before || activeMover() != playerGuid) return;
        sendMovement(Opcode::CMSG_MOVE_CHNG_TRANSPORT);
    };

    float ownerDeckZ = 0.0f;
    const uint64_t owner = tm->groundTransportUnder(playerCanonical, &ownerDeckZ);
    // A fall attaches to nothing until it lands on something an object owns
    // (0x007612b0), and keeps the transport it is on only while the
    // transport holds it: every step of it asks to be taken off (0x007618b0
    // -> 0x006ec7b0(0, 0)), refused while the mover is within the model
    // (0x0074b5e0 -> vtable +0xf0 -> 0x0070b360 -> 0x0077ffb0), so a jump
    // in a lift's car stays on it and one out of its door does not. An M2's
    // hold is its collision box; a ship's or a zeppelin's its WMO's convex
    // volume (MCVP, 0x007aea10), so a jump off the deck leaves the ship once
    // it is out of the hull's volume. A WMO without that volume keeps its
    // passenger through a fall as before (stillHoldsPassenger).
    if (owner == 0 && movementInfo.hasFlag(MovementFlags::FALLING)) {
        const uint64_t riding = getPlayerTransportGuid();
        const auto* transport = riding != 0 ? tm->getTransport(riding) : nullptr;
        if (transport && tm->hasPassengerHold(riding) &&
            transport_boarding::afterFallStep(riding, tm->stillHoldsPassenger(riding, playerCanonical)) == 0) {
            LOG_DEBUG("Transport left in a fall: guid=0x", std::hex, riding, std::dec,
                      transport->isM2 ? " - outside the model's box" : " - outside the hull's volume");
            static const bool kFallDebug = [] {
                const char* v = std::getenv("WOWEE_FLOOR_DEBUG");
                return v && v[0] && v[0] != '0';
            }();
            if (kFallDebug) {
                LOG_WARNING("FALL TRANSPORT: off 0x", std::hex, riding, std::dec, " at (", playerCanonical.x,
                            ", ", playerCanonical.y, ", ", playerCanonical.z, ") - outside its ",
                            transport->isM2 ? "box" : "convex volume");
            }
            clearPlayerTransport();
            sayChange();
        }
        return;
    }

    const uint64_t current = getPlayerTransportGuid();
    // A hull whose collision is still uploading has no deck to find yet;
    // that says nothing about where the feet are.
    if (owner == 0 && current != 0) {
        const auto* riding = tm->getTransport(current);
        if (riding && !riding->isM2 && !tm->isTransportCollisionReady(current)) return;
    }
    // 0x0074b3f0 -> vtable +0xec (0x00712f20): GAMEOBJECT_FLAGS & GO_FLAG_TRANSPORT.
    bool ownerIsTransport = false;
    if (owner != 0) {
        const uint16_t ufFlags = fieldIndex(UF::GAMEOBJECT_FLAGS);
        const auto object = entityController_->getEntityManager().getEntity(owner);
        ownerIsTransport = object && ufFlags != 0xFFFF &&
                           transport_boarding::isTransportObject(object->getField(ufFlags));
    }
    const bool stillHolds =
        owner == 0 && current != 0 && tm->stillHoldsPassenger(current, playerCanonical);
    const uint64_t next =
        transport_boarding::afterGroundStep(current, owner, ownerIsTransport, stillHolds);
    if (next == current) return;

    if (next == 0) {
        LOG_DEBUG("Transport disembark: guid=0x", std::hex, current, std::dec,
                  " - the ground underfoot is the world's");
        clearPlayerTransport();
        sayChange();
        return;
    }
    // The offset through the inverse of its matrix (0x004f47b0 -> 0x004c2300),
    // of the feet on the floor that made it the ground: a lift running down
    // meets them with its floor a step above them, and an offset taken from
    // the feet left the rider under the floor for the whole ride.
    glm::vec3 standing = playerCanonical;
    if (const auto* riding = tm->getTransport(next); riding && riding->isM2 && next == owner) {
        standing.z = std::max(standing.z, ownerDeckZ);
    }
    const glm::vec3 offset =
        tm->worldToTransportLocal(next, standing).value_or(glm::vec3(0.0f));
    setPlayerOnTransport(next, offset);
    sayChange();
    LOG_DEBUG("Transport boarding: guid=0x", std::hex, next, std::dec,
              " local=(", offset.x, ",", offset.y, ",", offset.z, ")");
}

// ============================================================
// Bank System
// ============================================================

void GameHandler::openBank(uint64_t guid) {
    if (inventoryHandler_) inventoryHandler_->openBank(guid);
}

void GameHandler::closeBank() {
    if (inventoryHandler_) inventoryHandler_->closeBank();
}

void GameHandler::buyBankSlot() {
    if (inventoryHandler_) inventoryHandler_->buyBankSlot();
}

uint32_t GameHandler::getBankBagSlotPrice(int slotIndex) const {
    return InventoryHandler::getBankBagSlotPrice(slotIndex);
}

void GameHandler::depositItem(uint8_t srcBag, uint8_t srcSlot) {
    if (inventoryHandler_) inventoryHandler_->depositItem(srcBag, srcSlot);
}

void GameHandler::withdrawItem(uint8_t srcBag, uint8_t srcSlot) {
    if (inventoryHandler_) inventoryHandler_->withdrawItem(srcBag, srcSlot);
}

// ============================================================
// Guild Bank System
// ============================================================

void GameHandler::openGuildBank(uint64_t guid) {
    if (inventoryHandler_) inventoryHandler_->openGuildBank(guid);
}

void GameHandler::closeGuildBank() {
    if (inventoryHandler_) inventoryHandler_->closeGuildBank();
}

void GameHandler::queryGuildBankTab(uint8_t tabId) {
    if (inventoryHandler_) inventoryHandler_->queryGuildBankTab(tabId);
}

void GameHandler::buyGuildBankTab() {
    if (inventoryHandler_) inventoryHandler_->buyGuildBankTab();
}

void GameHandler::depositGuildBankMoney(uint32_t amount) {
    if (inventoryHandler_) inventoryHandler_->depositGuildBankMoney(amount);
}

void GameHandler::withdrawGuildBankMoney(uint32_t amount) {
    if (inventoryHandler_) inventoryHandler_->withdrawGuildBankMoney(amount);
}

void GameHandler::guildBankWithdrawItem(uint8_t tabId, uint8_t bankSlot, uint8_t destBag,
                                        uint8_t destSlot, uint32_t splitCount) {
    if (inventoryHandler_) inventoryHandler_->guildBankWithdrawItem(tabId, bankSlot, destBag,
                                                                   destSlot, splitCount);
}

bool GameHandler::guildBankDepositItem(uint8_t tabId, uint8_t bankSlot, uint8_t srcBag, uint8_t srcSlot,
                                       uint32_t split) {
    return inventoryHandler_ && inventoryHandler_->guildBankDepositItem(tabId, bankSlot, srcBag, srcSlot, split);
}

void GameHandler::queryGuildBankText(uint8_t tabId) {
    if (inventoryHandler_) inventoryHandler_->queryGuildBankText(tabId);
}

const std::string& GameHandler::getGuildBankTabText(uint8_t tabId) const {
    static const std::string kNone;
    return inventoryHandler_ ? inventoryHandler_->getGuildBankTabText(tabId) : kNone;
}

void GameHandler::setGuildBankTabInfo(uint8_t tabId, const std::string& name,
                                      const std::string& icon) {
    if (inventoryHandler_) inventoryHandler_->setGuildBankTabInfo(tabId, name, icon);
}

void GameHandler::guildBankDepositFromInventory(uint8_t srcBag, uint8_t srcSlot) {
    if (inventoryHandler_) inventoryHandler_->guildBankDepositFromInventory(srcBag, srcSlot);
}

// ============================================================
// Auction House System
// ============================================================

void GameHandler::openAuctionHouse(uint64_t guid) {
    if (inventoryHandler_) inventoryHandler_->openAuctionHouse(guid);
}

void GameHandler::closeAuctionHouse() {
    if (inventoryHandler_) inventoryHandler_->closeAuctionHouse();
}

void GameHandler::auctionSearch(const std::string& name, uint8_t levelMin, uint8_t levelMax,
                                 uint32_t quality, uint32_t itemClass, uint32_t itemSubClass,
                                 uint32_t invTypeMask, uint8_t usableOnly, uint32_t offset,
                                 const std::vector<AuctionSortKey>& sort, bool getAll) {
    if (inventoryHandler_) inventoryHandler_->auctionSearch(name, levelMin, levelMax, quality, itemClass, itemSubClass, invTypeMask, usableOnly, offset, sort, getAll);
}

void GameHandler::auctionSellItem(int backpackIndex, uint32_t bid,
                                    uint32_t buyout, uint32_t duration) {
    if (inventoryHandler_) inventoryHandler_->auctionSellItem(backpackIndex, bid, buyout, duration);
}

void GameHandler::auctionSellItems(const std::vector<std::pair<uint64_t, uint32_t>>& sources,
                                   uint32_t bid, uint32_t buyout, uint32_t duration) {
    if (inventoryHandler_) inventoryHandler_->auctionSellItems(sources, bid, buyout, duration);
}

void GameHandler::auctionMultisellStart(std::vector<std::pair<uint64_t, uint32_t>> sources, uint32_t stackSize,
                                        uint32_t stacks, uint32_t bid, uint32_t buyout, uint32_t duration) {
    if (inventoryHandler_)
        inventoryHandler_->auctionMultisellStart(std::move(sources), stackSize, stacks, bid, buyout, duration);
}

void GameHandler::auctionSellItemByGuid(uint64_t itemGuid, uint32_t stackCount, uint32_t bid,
                                        uint32_t buyout, uint32_t duration) {
    if (inventoryHandler_) inventoryHandler_->auctionSellItemByGuid(itemGuid, stackCount, bid, buyout, duration);
}

void GameHandler::auctionBid(const AuctionEntry& auction, uint32_t bid) {
    if (inventoryHandler_) inventoryHandler_->auctionBid(auction, bid);
}

void GameHandler::auctionCancelItem(uint32_t auctionId) {
    if (inventoryHandler_) inventoryHandler_->auctionCancelItem(auctionId);
}

void GameHandler::auctionListOwnerItems(uint32_t offset) {
    if (inventoryHandler_) inventoryHandler_->auctionListOwnerItems(offset);
}

void GameHandler::requestOwnerAuctions() {
    if (inventoryHandler_) inventoryHandler_->requestOwnerAuctions();
}

void GameHandler::requestBidderAuctions(uint32_t page) {
    if (inventoryHandler_) inventoryHandler_->requestBidderAuctions(page);
}

bool GameHandler::auctionListMayBeAsked(int list) const {
    return inventoryHandler_ && inventoryHandler_->auctionListMayBeAsked(list);
}

void GameHandler::auctionListBidderItems(uint32_t offset) {
    if (inventoryHandler_) inventoryHandler_->auctionListBidderItems(offset);
}

// ---------------------------------------------------------------------------
// Item text (SMSG_ITEM_TEXT_QUERY_RESPONSE)
//   uint64 itemGuid + uint8 isEmpty + string text (when !isEmpty)
// ---------------------------------------------------------------------------

void GameHandler::queryItemText(uint64_t itemGuid) {
    if (inventoryHandler_) inventoryHandler_->queryItemText(itemGuid);
}

// ---------------------------------------------------------------------------
// SMSG_QUEST_CONFIRM_ACCEPT (shared quest from group member)
//   uint32 questId + string questTitle + uint64 sharerGuid
// ---------------------------------------------------------------------------

void GameHandler::acceptSharedQuest() {
    if (questHandler_) questHandler_->acceptSharedQuest();
}

void GameHandler::declineSharedQuest() {
    if (questHandler_) questHandler_->declineSharedQuest();
}

// ---------------------------------------------------------------------------
// SMSG_SUMMON_REQUEST
//   uint64 summonerGuid + uint32 zoneId + uint32 timeoutMs
// ---------------------------------------------------------------------------

void GameHandler::handleSummonRequest(network::Packet& packet) {
    if (socialHandler_) socialHandler_->handleSummonRequest(packet);
}

void GameHandler::playerLeftSight(uint64_t guid) {
    if (socialHandler_) socialHandler_->playerLeftSight(guid);
}

void GameHandler::acceptSummon() {
    if (socialHandler_) socialHandler_->acceptSummon();
}

void GameHandler::declineSummon() {
    if (socialHandler_) socialHandler_->declineSummon();
}

// ---------------------------------------------------------------------------
// Trade (SMSG_TRADE_STATUS / SMSG_TRADE_STATUS_EXTENDED)
// WotLK 3.3.5a status values:
//   0=busy, 1=begin_trade(+guid), 2=open_window, 3=cancelled, 4=accepted,
//   5=busy2, 6=no_target, 7=back_to_trade, 8=complete, 9=rejected,
//   10=too_far, 11=wrong_faction, 12=close_window, 13=ignore,
//   14-19=stun/dead/logout, 20=trial, 21=conjured_only
// ---------------------------------------------------------------------------

void GameHandler::acceptTradeRequest() {
    if (inventoryHandler_) inventoryHandler_->acceptTradeRequest();
}

void GameHandler::declineTradeRequest() {
    if (inventoryHandler_) inventoryHandler_->declineTradeRequest();
}

void GameHandler::acceptTrade() {
    if (inventoryHandler_) inventoryHandler_->acceptTrade();
}

void GameHandler::unacceptTrade() {
    if (inventoryHandler_) inventoryHandler_->unacceptTrade();
}

void GameHandler::cancelTrade() {
    if (inventoryHandler_) inventoryHandler_->cancelTrade();
}

void GameHandler::sendCancelTrade() {
    if (inventoryHandler_) inventoryHandler_->sendCancelTrade();
}

void GameHandler::sendBeginTrade() {
    if (inventoryHandler_) inventoryHandler_->sendBeginTrade();
}

void GameHandler::closeTrade() {
    if (inventoryHandler_) inventoryHandler_->closeTrade();
}

void GameHandler::setTradeItem(uint8_t tradeSlot, uint8_t bag, uint8_t bagSlot) {
    if (inventoryHandler_) inventoryHandler_->setTradeItem(tradeSlot, bag, bagSlot);
}

void GameHandler::clearTradeItem(uint8_t tradeSlot) {
    if (inventoryHandler_) inventoryHandler_->clearTradeItem(tradeSlot);
}

void GameHandler::setTradeGold(uint64_t copper) {
    if (inventoryHandler_) inventoryHandler_->setTradeGold(copper);
}

void GameHandler::resetTradeState() {
    if (inventoryHandler_) inventoryHandler_->resetTradeState();
}

// ---------------------------------------------------------------------------
// Group loot roll (SMSG_LOOT_ROLL / SMSG_LOOT_ROLL_WON / CMSG_LOOT_ROLL)
// ---------------------------------------------------------------------------

void GameHandler::sendLootRoll(uint64_t objectGuid, uint32_t slot, uint8_t rollType) {
    if (inventoryHandler_) inventoryHandler_->sendLootRoll(objectGuid, slot, rollType);
}

// ---------------------------------------------------------------------------
// SMSG_ACHIEVEMENT_EARNED (WotLK 3.3.5a wire 0x468)
//   uint64 guid          - player who earned it (may be another player)
//   uint32 achievementId - Achievement.dbc ID
//   PackedTime date      - uint32 bitfield (seconds since epoch)
//   uint32 realmFirst    - how many on realm also got it (0 = realm first)
// ---------------------------------------------------------------------------
void GameHandler::loadTitleNameCache() const {
    if (titleNameCacheLoaded_) return;

    auto* am = services_.assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    titleNameCacheLoaded_ = true;

    auto dbc = am->loadDBC("CharTitles.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 5) return;

    // The table's own bound, counted before anything below is skipped: this is
    // the number the original client keeps next to its CharTitles rows
    // (`DAT_00ad337c`, compared `<` by its row scans) and the number
    // GetNumTitles pushes plus one.
    charTitlesRows_ = dbc->getRecordCount();

    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("CharTitles") : nullptr;

    // Two name columns, not one. WotLK's CharTitles row carries the same title
    // twice, once per gender, and the original client keeps both: its compiled
    // record (stride 0x14, built from this table at load) holds a male pointer
    // at +0x08 and a female one at +0x0c, and GetTitleName (FUN_0051b4e0) picks
    // between them by the unit's gender byte (`if (cVar7 != '\x01')`). The columns
    // named here are a block's *first* slot in each case, which is where
    // DBCFile::promoteLocalizedStrings has already copied this locale's text to:
    // the male block runs 2..17 with its text at 5 and its flags at 18, the
    // female block 19..34 with its text at 22 and its flags at 35.
    //
    // Reading only the male column is not a missing translation - it is the
    // wrong word. In deDE the two forms differ ("Pirscher %s" and
    // "Pirscherin %s", "Zornerfüllter Gladiator %s" and "Zornerfüllte
    // Gladiatorin %s"), so every female player on screen was named in the
    // masculine.
    uint32_t titleField  = layout ? layout->field("Title")       : 2;
    uint32_t bitField    = layout ? layout->field("TitleBit")    : 36;
    uint32_t femaleField = layout ? layout->tryField("TitleFemale") : 0xFFFFFFFFu;
    if (titleField == 0xFFFFFFFF) titleField = 2;
    if (femaleField == 0xFFFFFFFF) femaleField = titleField;   // one form, as before
    if (bitField   == 0xFFFFFFFF) bitField   = static_cast<uint32_t>(dbc->getFieldCount() - 1);

    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        const uint32_t id = dbc->getUInt32(i, 0);   // the row id a quest reward references
        TitleForms forms;
        forms.male   = dbc->getString(i, titleField);
        forms.female = dbc->getString(i, femaleField);
        if (forms.male.empty()) continue;
        // By id for a quest reward (which carries the id), and by mask bit for
        // the worn title (which is a bit off the player's own fields).
        if (id != 0) titleFormatById_[id] = forms;
        uint32_t bit = dbc->getUInt32(i, bitField);
        if (bit != 0) titleNameCache_[bit] = std::move(forms);
    }
    LOG_INFO("CharTitles: loaded ", titleNameCache_.size(), " title names from DBC");
}

const std::string& GameHandler::titleForm(const TitleForms& forms, uint8_t gender) {
    // The client's own rule, which is a comparison rather than a lookup: the
    // gender byte is 1 for female and anything else takes the male form - so an
    // unknown gender lands on the male form too, which is what the original
    // client answers for a unit whose fields have not arrived.
    return (gender == 1 && !forms.female.empty()) ? forms.female : forms.male;
}

uint8_t GameHandler::titleGenderOf(uint64_t guid) const {
    uint8_t race = 0, gender = 0, facial = 0;
    uint32_t appearanceBytes = 0;
    // The same byte the client reads off the unit object (+0x1008, +0x1c): the
    // unit's own fields, not the name query's answer, which this client has for
    // other players and not for itself.
    if (!getPlayerAppearance(guid, race, gender, appearanceBytes, facial)) return 0xFF;
    return gender;
}

std::string GameHandler::getFormattedTitle(uint32_t bit) const {
    loadTitleNameCache();
    auto it = titleNameCache_.find(bit);
    if (it == titleNameCache_.end()) return {};
    // The local player's own gender: this is the title as they wear it.
    const std::string& fmt = titleForm(it->second, titleGenderOf(playerGuid));
    if (fmt.empty()) return {};
    return formatTitleString(fmt);
}

std::optional<std::string> GameHandler::getTitleTemplate(uint32_t bit) const {
    loadTitleNameCache();
    auto it = titleNameCache_.find(bit);
    if (it == titleNameCache_.end()) return std::nullopt;
    // 0x0051b4e0: the player's form, and the other when that one is empty.
    const bool female = titleGenderOf(playerGuid) == 1;
    const std::string& own   = female ? it->second.female : it->second.male;
    const std::string& other = female ? it->second.male : it->second.female;
    return own.empty() ? other : own;
}

std::string GameHandler::getFormattedTitleById(uint32_t id) const {
    loadTitleNameCache();
    auto it = titleFormatById_.find(id);
    if (it == titleFormatById_.end()) return {};
    // A quest reward carrying a title is being given to the local player, so
    // the row is read in their form - which is what the announce sentence says.
    const std::string& fmt = titleForm(it->second, titleGenderOf(playerGuid));
    if (fmt.empty()) return {};
    return formatTitleString(fmt);
}

namespace {
// A single-column float game table into a flat vector.
void loadFloatColumn(pipeline::AssetManager* am, const char* dbc, std::vector<float>& out) {
    if (auto t = am->loadDBC(dbc); t && t->isLoaded())
        for (uint32_t i = 0; i < t->getRecordCount(); ++i) out.push_back(t->getFloat(i, 0));
}
}  // namespace

void GameHandler::loadCritTables(std::vector<float>& base, std::vector<float>& ratio, bool& loaded,
                                 const char* baseDbc, const char* ratioDbc) const {
    if (loaded) return;
    loaded = true;
    if (auto* am = services_.assetManager; am && am->isInitialized()) {
        loadFloatColumn(am, baseDbc, base);
        loadFloatColumn(am, ratioDbc, ratio);
    }
}

UnitStats GameHandler::playerStats() const {
    UnitStats out;
    out.classId = getPlayerClass();
    out.level = getPlayerLevel();
    out.agility = getPlayerStat(1);
    out.intellect = getPlayerStat(3);
    out.spirit = getPlayerStat(4);
    return out;
}

bool GameHandler::getPlayerAppearanceFromFields(uint32_t& appearanceBytes, uint8_t& facialFeatures) const {
    if (lastPlayerFields_.empty()) return false;
    const uint16_t bytes = fieldIndex(UF::PLAYER_BYTES);
    const uint16_t bytes2 = fieldIndex(UF::PLAYER_BYTES_2);
    if (bytes == 0xFFFF || bytes2 == 0xFFFF) return false;
    const auto value = [this](uint16_t i) {
        const auto it = lastPlayerFields_.find(i);
        return it == lastPlayerFields_.end() ? 0u : it->second;
    };
    appearanceBytes = value(bytes);
    facialFeatures = static_cast<uint8_t>(value(bytes2) & 0xFFu);
    return true;
}

UnitStats GameHandler::statsOf(const Unit& unit) {
    const auto field = [&unit](UF f) {
        const uint16_t i = fieldIndex(f);
        return i == 0xFFFF ? 0u : unit.getField(i);
    };
    UnitStats out;
    out.classId = static_cast<uint8_t>((field(UF::UNIT_FIELD_BYTES_0) >> 8) & 0xFFu);
    out.level = field(UF::UNIT_FIELD_LEVEL);
    out.agility = static_cast<int32_t>(field(UF::UNIT_FIELD_STAT1));
    out.intellect = static_cast<int32_t>(field(UF::UNIT_FIELD_STAT3));
    out.spirit = static_cast<int32_t>(field(UF::UNIT_FIELD_STAT4));
    return out;
}

float GameHandler::getMeleeCritFromAgility(const UnitStats& unit) const {
    loadCritTables(gtMeleeCritBase_, gtMeleeCrit_, gtMeleeCritLoaded_, "gtChanceToMeleeCritBase.dbc",
                   "gtChanceToMeleeCrit.dbc");
    return stat_tables::critPercent(gtMeleeCritBase_, gtMeleeCrit_, unit, unit.agility);
}

float GameHandler::getSpellCritFromIntellect(const UnitStats& unit) const {
    loadCritTables(gtSpellCritBase_, gtSpellCrit_, gtSpellCritLoaded_, "gtChanceToSpellCritBase.dbc",
                   "gtChanceToSpellCrit.dbc");
    return stat_tables::critPercent(gtSpellCritBase_, gtSpellCrit_, unit, unit.intellect);
}

float GameHandler::getHealthRegenFromSpirit(const UnitStats& unit) const {
    if (!gtRegenLoaded_) {
        gtRegenLoaded_ = true;
        if (auto* am = services_.assetManager; am && am->isInitialized()) {
            loadFloatColumn(am, "gtOCTRegenHP.dbc", gtOctRegenHp_);
            loadFloatColumn(am, "gtRegenHPPerSpt.dbc", gtRegenHpPerSpt_);
            loadFloatColumn(am, "gtRegenMPPerSpt.dbc", gtRegenMpPerSpt_);
        }
    }
    return stat_tables::healthRegen(gtOctRegenHp_, gtRegenHpPerSpt_, unit);
}

float GameHandler::getManaRegenFromSpirit(const UnitStats& unit) const {
    if (!gtRegenLoaded_) getHealthRegenFromSpirit(unit);  // shares the same lazy load
    return stat_tables::manaRegen(gtRegenMpPerSpt_, unit);
}

float GameHandler::getCombatRatingBonus(int cr) const {
    const uint8_t pclass = getPlayerClass();
    uint32_t level = getPlayerLevel();
    constexpr uint32_t kGtMaxLevel = 100, kGtMaxRating = 32;
    if (pclass == 0 || pclass > 11 || level == 0 || cr < 0 ||
        cr >= static_cast<int>(kGtMaxRating)) return 0.0f;
    if (level > kGtMaxLevel) level = kGtMaxLevel;
    if (!gtCombatRatingsLoaded_) {
        gtCombatRatingsLoaded_ = true;
        auto* am = services_.assetManager;
        if (am && am->isInitialized()) {
            if (auto t = am->loadDBC("gtCombatRatings.dbc"); t && t->isLoaded())
                for (uint32_t i = 0; i < t->getRecordCount(); ++i)
                    gtCombatRatings_.push_back(t->getFloat(i, 0));
            // The scalar table is id + ratio; the ratio is the second column.
            if (auto s = am->loadDBC("gtOCTClassCombatRatingScalar.dbc"); s && s->isLoaded())
                for (uint32_t i = 0; i < s->getRecordCount(); ++i)
                    gtClassRatingScalar_.push_back(s->getFloat(i, 1));
        }
    }
    const size_t coefIdx   = static_cast<size_t>(cr) * kGtMaxLevel + (level - 1);
    const size_t scalarIdx = static_cast<size_t>(pclass - 1) * kGtMaxRating + cr;
    if (coefIdx >= gtCombatRatings_.size() || scalarIdx >= gtClassRatingScalar_.size()) return 0.0f;
    const float coef = gtCombatRatings_[coefIdx];
    if (coef == 0.0f) return 0.0f;
    const float ratingValue = static_cast<float>(std::max(0, getCombatRating(cr)));
    return ratingValue * (gtClassRatingScalar_[scalarIdx] / coef);
}

std::string GameHandler::formatTitleString(const std::string& fmt) const {
    const auto& ln2 = lookupName(playerGuid);
    static const std::string kUnknown = "unknown";
    return formatTitleStringFor(fmt, ln2.empty() ? kUnknown : ln2);
}

std::string GameHandler::formatTitleStringFor(const std::string& fmt,
                                              const std::string& name) const {
    // A title is a sentence with a hole in it - "%s the Explorer", "Sergeant
    // %s" - so the name goes where the row says and not before it.
    size_t pos = fmt.find("%s");
    if (pos != std::string::npos) {
        return fmt.substr(0, pos) + name + fmt.substr(pos + 2);
    }
    return fmt;
}

std::string GameHandler::getFormattedTitleFor(uint32_t bit,
                                              const std::string& name,
                                              uint8_t gender) const {
    loadTitleNameCache();
    auto it = titleNameCache_.find(bit);
    if (it == titleNameCache_.end()) return {};
    // The form of the words follows the unit wearing the title, and the name in
    // the hole follows them - both of them that player's, not the reader's.
    const std::string& fmt = titleForm(it->second, gender);
    if (fmt.empty()) return {};
    return formatTitleStringFor(fmt, name);
}

void GameHandler::sendSetTitle(int32_t bit) {
    if (!isInWorld()) return;
    auto packet = SetTitlePacket::build(bit);
    socket->send(packet);
    // The title is the realm's answer, PLAYER_CHOSEN_TITLE (0x0051b3b0 reads
    // only the field); -1 here stayed until then, or for good where the
    // field was 0 already.
    LOG_INFO("sendSetTitle: bit=", bit);
}

void GameHandler::loadAchievementNameCache() {
    if (achievementNameCacheLoaded_) return;

    auto* am = services_.assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    achievementNameCacheLoaded_ = true;

    auto dbc = am->loadDBC("Achievement.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 22) return;

    const auto* achL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("Achievement") : nullptr;
    uint32_t titleField = achL ? achL->field("Title") : 4;
    if (titleField == 0xFFFFFFFF) titleField = 4;
    uint32_t descField = achL ? achL->field("Description") : 0xFFFFFFFF;
    uint32_t ptsField  = achL ? achL->field("Points")      : 0xFFFFFFFF;
    // IconID references SpellIcon.dbc for the achievement's artwork. Field 42 in the
    // stock 3.3.5a Achievement.dbc when the layout doesn't name it.
    uint32_t iconField = achL ? achL->field("IconID") : 0xFFFFFFFF;
    const uint32_t rewardField = achL ? achL->tryField("RewardText") : 0xFFFFFFFF;
    if (iconField == 0xFFFFFFFF && dbc->getFieldCount() > 42) iconField = 42;

    uint32_t fieldCount = dbc->getFieldCount();
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        uint32_t id = dbc->getUInt32(i, 0);
        if (id == 0) continue;
        std::string title = dbc->getString(i, titleField);
        if (!title.empty()) achievementNameCache_[id] = std::move(title);
        if (descField != 0xFFFFFFFF && descField < fieldCount) {
            std::string desc = dbc->getString(i, descField);
            if (!desc.empty()) achievementDescCache_[id] = std::move(desc);
        }
        if (rewardField != 0xFFFFFFFF && rewardField < fieldCount) {
            std::string reward = dbc->getString(i, rewardField);
            if (!reward.empty()) achievementRewardCache_[id] = std::move(reward);
        }
        if (ptsField != 0xFFFFFFFF && ptsField < fieldCount) {
            uint32_t pts = dbc->getUInt32(i, ptsField);
            if (pts > 0) achievementPointsCache_[id] = pts;
        }
        if (iconField != 0xFFFFFFFF && iconField < fieldCount) {
            uint32_t iconId = dbc->getUInt32(i, iconField);
            if (iconId > 0) achievementIconCache_[id] = iconId;
        }
        // Field 41 is Flags. Read here rather than in the category loader,
        // which used to read it separately for the statistic bit alone - one
        // pass over the file, one idea of what the column is. Confirmed twice
        // over: bit 0x1 agrees with "does this row's category descend from
        // Statistics" on all 1817 rows, and FrameXML's own constants.lua names
        // that same bit ACHIEVEMENT_FLAGS_STATISTIC.
        if (fieldCount > 41) {
            uint32_t flags = dbc->getUInt32(i, 41);
            if (flags != 0) achievementFlagsCache_[id] = flags;
        }
        // Faction (1) and UI order (40), which the comparison tab counts and
        // orders by (0x005b3dc0, 0x005b2ab0).
        if (const auto faction = static_cast<int32_t>(dbc->getUInt32(i, 1)); faction != -1)
            achievementFactionCache_[id] = faction;
        if (fieldCount > 40) {
            if (const uint32_t order = dbc->getUInt32(i, 40)) achievementUiOrderCache_[id] = order;
        }
        if (fieldCount > 61) {
            if (const uint32_t minimum = dbc->getUInt32(i, 60)) achievementMinimumCache_[id] = minimum;
            if (const uint32_t shared = dbc->getUInt32(i, 61)) achievementSharedCache_[id] = shared;
        }
    }
    LOG_INFO("Achievement: loaded ", achievementNameCache_.size(), " names from Achievement.dbc");
}

const GameHandler::BattlemasterEntry* GameHandler::getBattlemasterInfo(uint32_t bgTypeId) {
    if (!battlemasterListLoaded_) {
        auto* am = services_.assetManager;
        // Checked before the latch, as with the other DBC caches here.
        if (!am || !am->isInitialized()) return nullptr;
        battlemasterListLoaded_ = true;
        auto dbc = am->loadDBC("BattlemasterList.dbc");
        if (dbc && dbc->isLoaded() && dbc->getFieldCount() > 31) {
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                const uint32_t id = dbc->getUInt32(i, 0);
                if (id == 0) continue;
                BattlemasterEntry e;
                e.id           = id;
                e.name         = dbc->getString(i, 11);
                e.maxGroupSize = dbc->getUInt32(i, 28);
                e.holidayWorldState = dbc->getUInt32(i, 29);
                e.minLevel     = dbc->getUInt32(i, 30);
                e.maxLevel     = dbc->getUInt32(i, 31);
                // Fields 1-8 are map ids, 0xFFFFFFFF where unused, and field 9
                // is the instance type - verified against the file rather than
                // taken from a layout table, which does not carry this row.
                e.instanceType = dbc->getUInt32(i, 9);
                for (uint32_t f = 1; f <= 8; ++f) {
                    const uint32_t mapId = dbc->getUInt32(i, f);
                    if (mapId == 0xFFFFFFFFu) continue;
                    e.mapCount++;
                    e.mapIds.push_back(mapId);
                }
                if (e.instanceType == 3 && !e.name.empty()) battlegroundTypes_.push_back(e);
                battlemasterList_[id] = std::move(e);
            }
            sortBattlegroundTypes();
            LOG_INFO("Battleground: ", battlemasterList_.size(), " from BattlemasterList.dbc");
        }
    }
    auto it = battlemasterList_.find(bgTypeId);
    return it != battlemasterList_.end() ? &it->second : nullptr;
}

void GameHandler::sortBattlegroundTypes() {
    auto holiday = [this](const BattlemasterEntry& e) {
        return e.holidayWorldState != 0 && getWorldState(e.holidayWorldState).value_or(0) != 0;
    };
    // 0x0054a650 answers "first" for a holiday whatever the other row is; two
    // holidays at once fall through to the level and the id here, so the
    // order stays a strict one.
    std::sort(battlegroundTypes_.begin(), battlegroundTypes_.end(),
              [&](const BattlemasterEntry& a, const BattlemasterEntry& b) {
                  if (a.id == kRandomBattleground || b.id == kRandomBattleground)
                      return a.id == kRandomBattleground && b.id != kRandomBattleground;
                  const bool ha = holiday(a), hb = holiday(b);
                  if (ha != hb) return ha;
                  if (a.minLevel != b.minLevel) return a.minLevel < b.minLevel;
                  return a.id < b.id;
              });
}

bool GameHandler::isBattlegroundMap(uint32_t mapId) {
    // Only the battleground rows, so an arena does not read as one. The pooled
    // "Random Battleground" row names the same maps the individual rows do, so
    // it costs nothing to walk and cannot answer wrongly.
    for (const auto& bg : getBattlegroundTypes()) {
        for (uint32_t id : bg.mapIds) {
            if (id == mapId) return true;
        }
    }
    return false;
}

bool GameHandler::isArenaMap(uint32_t mapId) {
    getBattlemasterInfo(0);   // latch the load, as isBattlegroundMap does
    for (const auto& [id, e] : battlemasterList_) {
        (void)id;
        if (e.instanceType != 4) continue;   // 4 = arena
        for (uint32_t m : e.mapIds) {
            if (m == mapId) return true;
        }
    }
    return false;
}

const std::vector<GameHandler::BattlemasterEntry>& GameHandler::getBattlegroundTypes() {
    // Through the same accessor, because that is where the load is latched.
    // Asking for the list before anything asked for an entry would otherwise
    // answer empty and latch nothing.
    getBattlemasterInfo(0);
    return battlegroundTypes_;
}

// CurrencyTypes.dbc: the id the realm's masks are keyed by, then the item that
// carries the amount. Everything the currency tab shows about a currency - name,
// icon, how many - comes from that item, so the row itself needs nothing else.
// The id is the record's fourth field, not its first: known_currencies.hpp spells
// out which client routine reads which offset, and the short version is that the
// three currency masks are all keyed on the fourth, while nothing in the client's
// currency code reads the first.
const std::vector<GameHandler::CurrencyType>& GameHandler::getCurrencyTypes() {
    if (currencyTypesLoaded_) return currencyTypes_;
    auto* am = services_.assetManager;
    // Checked before the latch: an early ask would otherwise leave the tab
    // permanently empty for the session.
    if (!am || !am->isInitialized()) return currencyTypes_;
    currencyTypesLoaded_ = true;

    auto dbc = am->loadDBC("CurrencyTypes.dbc");
    if (!dbc || !dbc->isLoaded()) return currencyTypes_;
    // The id has to be there to be asked about at all. A narrower table cannot be
    // read at all rather than read partly: the field the masks key on is the one
    // that would be missing, so every row would be looked up by the wrong id.
    if (dbc->getFieldCount() < kCurrencyTypeFields) {
        LOG_WARNING("Currency: CurrencyTypes.dbc has ", dbc->getFieldCount(),
                 " fields, need ", kCurrencyTypeFields);
        return currencyTypes_;
    }
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        CurrencyType c;
        c.id         = dbc->getUInt32(i, kCurrencyTypeFieldId);
        c.itemId     = dbc->getUInt32(i, kCurrencyTypeFieldItem);
        c.categoryId = dbc->getUInt32(i, kCurrencyTypeFieldCategory);
        if (c.id == 0 || c.itemId == 0) continue;
        currencyTypes_.push_back(c);
    }
    LOG_INFO("Currency: ", currencyTypes_.size(), " types from CurrencyTypes.dbc");
    return currencyTypes_;
}

// CurrencyCategory.dbc: the groups the token tab draws a header for. The order
// back from here is the store's own - currency_categories.hpp spells out that the
// last category is a role, not a name, and that a category no known currency
// reaches draws nothing at all.
const std::vector<CurrencyCategory>& GameHandler::getCurrencyCategories() {
    if (currencyCategoriesLoaded_) return currencyCategories_;
    auto* am = services_.assetManager;
    // Same rule as the currencies above: an early ask must not latch an empty list.
    if (!am || !am->isInitialized()) return currencyCategories_;
    currencyCategoriesLoaded_ = true;

    auto dbc = am->loadDBC("CurrencyCategory.dbc");
    if (!dbc || !dbc->isLoaded()) return currencyCategories_;
    if (dbc->getFieldCount() < kCurrencyCategoryFields) {
        LOG_WARNING("Currency: CurrencyCategory.dbc has ", dbc->getFieldCount(),
                    " fields, need ", kCurrencyCategoryFields);
        return currencyCategories_;
    }
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        CurrencyCategory c;
        c.id    = dbc->getUInt32(i, kCurrencyCategoryFieldId);
        c.flags = dbc->getUInt32(i, kCurrencyCategoryFieldFlag);
        // The locale block's first column, which this build's loader has already
        // filled with the active locale's offset - the way SkillLineCategory.dbc
        // is read for the skills tab's headings.
        c.name  = dbc->getString(i, kCurrencyCategoryFieldName);
        if (c.id == 0) continue;
        currencyCategories_.push_back(std::move(c));
    }
    std::sort(currencyCategories_.begin(), currencyCategories_.end(), currencyCategoryLess);
    LOG_INFO("Currency: ", currencyCategories_.size(), " categories from CurrencyCategory.dbc");
    return currencyCategories_;
}

// Achievement.dbc field 38 is the category. It is not in the layout file, but
// the fields either side of it are - Points at 39, Description at 21, IconID at
// 42 - which is the stock 3.3.5a order, so 38 is where the category sits.
void GameHandler::ensureGlyphPropertiesLoaded() {
    if (glyphPropertiesLoaded_) return;
    auto* am = services_.assetManager;
    // Checked before the latch, like the achievement loader below: one call
    // made before the asset manager is up would disable this for the session.
    if (!am || !am->isInitialized()) return;
    glyphPropertiesLoaded_ = true;

    // GlyphSlot.dbc: ID, Type, Order. The type a socket takes (+0x04),
    // which PlaceGlyphInSocket compares with the glyph's (0x0080c3e0).
    if (auto slots = am->loadDBC("GlyphSlot.dbc"); slots && slots->isLoaded() &&
                                                    slots->getFieldCount() >= 2) {
        for (uint32_t i = 0; i < slots->getRecordCount(); ++i) {
            glyphSlotTypeCache_[slots->getUInt32(i, 0)] = slots->getUInt32(i, 1);
        }
    }
    auto dbc = am->loadDBC("GlyphProperties.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 2) return;
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        const uint32_t id = dbc->getUInt32(i, 0);
        const uint32_t spellId = dbc->getUInt32(i, 1);
        if (id != 0 && spellId != 0) glyphSpellCache_[id] = spellId;
        // GlyphProperties.dbc: ID, SpellID, TypeFlags, SpellIconID.
        if (id != 0 && dbc->getFieldCount() >= 4) {
            glyphRowCache_[id] = GlyphRow{dbc->getUInt32(i, 2), dbc->getUInt32(i, 3)};
        }
    }
    LOG_INFO("Glyphs: ", glyphSpellCache_.size(), " properties mapped to spells");
}

bool GameHandler::getGlyphSocketFields(std::array<uint32_t, 6>& slotIds,
                                       std::array<uint32_t, 6>& glyphs,
                                       uint32_t& enabledMask) const {
    const auto player = entityController_ ? entityController_->getEntityManager().getEntity(playerGuid)
                                          : nullptr;
    if (!player) return false;
    const uint16_t slotsIdx = fieldIndex(UF::PLAYER_FIELD_GLYPH_SLOTS_1);
    const uint16_t glyphsIdx = fieldIndex(UF::PLAYER_FIELD_GLYPHS_1);
    const uint16_t enabledIdx = fieldIndex(UF::PLAYER_GLYPHS_ENABLED);
    for (uint16_t i = 0; i < 6; ++i) {
        slotIds[i] = slotsIdx != 0xFFFF ? player->getField(static_cast<uint16_t>(slotsIdx + i)) : 0u;
        glyphs[i] = glyphsIdx != 0xFFFF ? player->getField(static_cast<uint16_t>(glyphsIdx + i)) : 0u;
    }
    enabledMask = enabledIdx != 0xFFFF ? player->getField(enabledIdx) : 0u;
    return true;
}

// The pet's spell power is not something this client works out: 0x0060e410 hands
// back the int at PLAYER_FIELD_PET_SPELL_POWER as a number, or 0 when the player
// object is missing. Which is why the pet sheet's Spell Bonus Damage line can be
// wrong here in only one way - the realm never wrote the field - and why a
// pre-WotLK realm, which has no such field, answers 0 rather than guessing.
int32_t GameHandler::getPetSpellBonusDamage() const {
    const uint16_t idx = fieldIndex(UF::PLAYER_FIELD_PET_SPELL_POWER);
    if (idx == 0xFFFF) return 0;
    const auto player = entityController_ ? entityController_->getEntityManager().getEntity(playerGuid)
                                          : nullptr;
    if (!player) return 0;
    return static_cast<int32_t>(player->getField(idx));
}

bool GameHandler::isStatisticCriteria(uint32_t criteriaId) {
    ensureAchievementCriteriaLoaded();
    ensureAchievementCategoriesLoaded();
    const uint32_t achievement = getAchievementCriterionIndex(criteriaId).achievementId;
    if (achievement == 0) return false;
    auto cat = achievementCategoryCache_.find(achievement);
    if (cat == achievementCategoryCache_.end()) return false;
    // Up the parents until the Statistics root, id 1.
    int32_t c = static_cast<int32_t>(cat->second);
    for (int guard = 0; c >= 0 && guard < 64; ++guard) {
        if (c == 1) return true;
        auto it = achievementCategoryInfo_.find(static_cast<uint32_t>(c));
        if (it == achievementCategoryInfo_.end()) return false;
        c = it->second.parentId;
    }
    return false;
}

void GameHandler::noteCriteriaForLatestStats(uint32_t criteriaId, uint32_t flags) {
    if ((flags & 1u) != 0 || !isStatisticCriteria(criteriaId)) return;
    latestUpdatedStats_.notePlayer(criteriaId, [this](uint32_t id) {
        return getAchievementCriterionIndex(id).achievementId;
    });
}

void GameHandler::ensureAchievementCategoriesLoaded() {
    if (achievementCategoriesLoaded_) return;
    auto* am = services_.assetManager;
    // Checked before the latch, not after: one call made before the asset
    // manager is up would otherwise disable this for the rest of the session.
    if (!am || !am->isInitialized()) return;
    loadAchievementNameCache();
    achievementCategoriesLoaded_ = true;

    auto dbc = am->loadDBC("Achievement.dbc");
    if (!dbc || !dbc->isLoaded()) return;
    const uint32_t fieldCount = dbc->getFieldCount();
    if (fieldCount <= 38) return;
    // Field 41 is Flags, and bit 0x1 marks a statistic rather than an
    // achievement - verified against all 1817 rows of the 3.3.5a file by the
    // other thing that says the same: whether the row's category descends from
    // the top-level Statistics category. The two agree on every record, and no
    // category holds a mixture, so either signal alone would do; the flag is
    // used because it does not depend on a category being named in English.
    std::unordered_set<uint32_t> statisticCategories;
    const bool haveFlags = fieldCount > 41;
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        const uint32_t id = dbc->getUInt32(i, 0);
        if (id == 0 || achievementNameCache_.find(id) == achievementNameCache_.end()) continue;
        const uint32_t category = dbc->getUInt32(i, 38);
        achievementCategoryCache_[id] = category;
        if (haveFlags && (getAchievementFlags(id) & 0x1u) != 0)
            statisticCategories.insert(category);
        // Field 3 is Supercedes: the achievement this one follows on from.
        // Checked by reading it - "Level 20" points at "Level 10" and "Expert
        // Cook" at "Journeyman Cook", and all 176 non-zero values are ids that
        // exist. Kept both ways round because the panel walks it backwards to
        // list a finished chain and forwards to find the step still open.
        const uint32_t supercedes = dbc->getUInt32(i, 3);
        achievementRows_.push_back({.id = id,
                                    .faction = getAchievementFaction(id),
                                    .previous = supercedes,
                                    .category = category,
                                    .flags = getAchievementFlags(id),
                                    .order = getAchievementUiOrder(id)});
        if (supercedes != 0) {
            achievementSupercedes_[id] = supercedes;
        }
    }

    // Achievement_Category.dbc: id, parent, then the localised names. A parent
    // of -1 (0xFFFFFFFF) means the category sits at the top of the tree.
    auto catDbc = am->loadDBC("Achievement_Category.dbc");
    if (catDbc && catDbc->isLoaded() && catDbc->getFieldCount() >= 3) {
        for (uint32_t i = 0; i < catDbc->getRecordCount(); ++i) {
            const uint32_t id = catDbc->getUInt32(i, 0);
            const uint32_t parent = catDbc->getUInt32(i, 1);
            AchievementCategoryInfo info;
            info.name = catDbc->getString(i, 2);
            info.parentId = (parent == 0xFFFFFFFFu) ? -1 : static_cast<int32_t>(parent);
            // Field 19 is where a category sits among its siblings. Sorted by
            // it, the top level comes out General, Quests, Exploration, Player
            // vs. Player, Dungeons & Raids, Professions, Reputation, World
            // Events, Feats of Strength, Statistics - which is the order the
            // real client shows. Record order is not that, so the tree would
            // otherwise read scrambled.
            if (catDbc->getFieldCount() > 19) info.uiOrder = catDbc->getUInt32(i, 19);
            achievementCategoryInfo_[id] = std::move(info);
            achievementCategoryOrder_.push_back(id);
        }

        // A category holding statistics is one, and so is every category above
        // it: the Statistics root holds no rows of its own, so marking only the
        // leaves would leave the tab with children and no trees to hang them
        // on. Walking up from each marked leaf reaches exactly 34 of the 86
        // categories, all of them descending from the one top-level Statistics
        // category and none of them shared with an achievement category.
        for (uint32_t leaf : statisticCategories) {
            for (int32_t c = static_cast<int32_t>(leaf); c >= 0; ) {
                auto it = achievementCategoryInfo_.find(static_cast<uint32_t>(c));
                if (it == achievementCategoryInfo_.end() || it->second.isStatistic) break;
                it->second.isStatistic = true;
                c = it->second.parentId;
            }
        }
        // Id breaks ties, so the order is total and the same on every load -
        // siblings share a ui_order across different parents.
        std::sort(achievementCategoryOrder_.begin(), achievementCategoryOrder_.end(),
                  [this](uint32_t a, uint32_t b) {
                      const uint32_t oa = achievementCategoryInfo_[a].uiOrder;
                      const uint32_t ob = achievementCategoryInfo_[b].uiOrder;
                      if (oa != ob) return oa < ob;
                      return a < b;
                  });
        // Split into the two lists the two tabs ask for, keeping that order.
        auto split = std::stable_partition(
            achievementCategoryOrder_.begin(), achievementCategoryOrder_.end(),
            [this](uint32_t c) { return !achievementCategoryInfo_[c].isStatistic; });
        statisticCategoryOrder_.assign(split, achievementCategoryOrder_.end());
        achievementCategoryOrder_.erase(split, achievementCategoryOrder_.end());
    }
    LOG_INFO("Achievement: ", achievementCategoryOrder_.size(), " categories, ",
             statisticCategoryOrder_.size(), " statistic categories, ",
             achievementCategoryCache_.size(), " achievements placed");
}

// Achievement_Criteria.dbc: id, achievement, type, asset, quantity, then the
// localised descriptions. Type and asset are what the panel needs to tell a
// "kill N" criterion from a "reach level N" one.
void GameHandler::ensureAchievementCriteriaLoaded() {
    if (achievementCriteriaLoaded_) return;
    auto* am = services_.assetManager;
    if (!am || !am->isInitialized()) return;
    achievementCriteriaLoaded_ = true;

    auto dbc = am->loadDBC("Achievement_Criteria.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 10) return;

    const auto* critL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("AchievementCriteria") : nullptr;
    auto fieldOr = [&](const char* name, uint32_t fallback) {
        const uint32_t f = critL ? critL->field(name) : 0xFFFFFFFFu;
        return (f == 0xFFFFFFFFu) ? fallback : f;
    };
    const uint32_t achField  = fieldOr("AchievementID", 1);
    const uint32_t qtyField  = fieldOr("Quantity", 4);
    const uint32_t descField = fieldOr("Description", 9);
    // Field 29 holds the timer, where there is one. Fifty-nine criteria have a
    // non-zero value and every one is a round number of seconds that the
    // criteria's own description states in words - 420 against "Win Warsong
    // Gulch in under 7 minutes", 1200 against "Kill Maexxna within 20 minutes",
    // 60 against "Kill 100 Risen Zombies in 1 minute". No other field in the
    // record agrees with the text that way.
    const uint32_t limitField = fieldOr("TimeLimit", 29);
    // Field 26, identified the same way field 29 was: the hundred and sixty
    // rows with bit one set are the "Complete N quests" family that WoW draws
    // as bars, and the large-quantity rows without it - weapon skills at four
    // hundred, reputations at forty-two thousand - are the ones it draws as
    // text. Fields 9 to 25 are the sixteen locale strings and their mask, so
    // this is the first word past them.
    const uint32_t flagsField = fieldOr("Flags", 26);
    const uint32_t fieldCount = dbc->getFieldCount();

    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        AchievementCriterion c;
        c.id = dbc->getUInt32(i, 0);
        const uint32_t achId = dbc->getUInt32(i, achField);
        if (achId == 0) continue;
        if (fieldCount > 2) c.type    = dbc->getUInt32(i, 2);
        if (fieldCount > 3) c.assetId = dbc->getUInt32(i, 3);
        if (qtyField  < fieldCount) c.quantity    = dbc->getUInt32(i, qtyField);
        if (descField < fieldCount) c.description = dbc->getString(i, descField);
        if (limitField < fieldCount) c.timeLimit = dbc->getUInt32(i, limitField);
        if (flagsField < fieldCount) c.flags = dbc->getUInt32(i, flagsField);
        achievementCriterionById_[c.id] = {.achievementId = achId, .timeLimit = c.timeLimit};
        achievementCriteria_[achId].push_back(std::move(c));
    }
    LOG_INFO("Achievement: criteria for ", achievementCriteria_.size(), " achievements");
}

// ---------------------------------------------------------------------------
void GameHandler::queryInspectAchievements(uint64_t guid) {
    if (guid == 0 || !isInWorld() || !socket) return;
    socket->send(QueryInspectAchievementsPacket::build(guid));
}

// SMSG_ALL_ACHIEVEMENT_DATA (WotLK 3.3.5a)
//   Achievement records: repeated { uint32 id, uint32 packedDate } until 0xFFFFFFFF sentinel
//   Criteria records:    repeated { uint32 id, uint64 counter, uint32 packedDate, ... } until 0xFFFFFFFF
// ---------------------------------------------------------------------------
void GameHandler::handleAllAchievementData(network::Packet& packet) {
    loadAchievementNameCache();
    earnedAchievements_.clear();
    achievementDates_.clear();

    // Parse achievement entries (id + packedDate pairs, sentinel 0xFFFFFFFF)
    while (packet.hasRemaining(4)) {
        uint32_t id = packet.readUInt32();
        if (id == 0xFFFFFFFF) break;
        if (!packet.hasRemaining(4)) break;
        uint32_t date = packet.readUInt32();
        earnedAchievements_.insert(id);
        achievementDates_[id] = date;
    }

    // Parse the criteria block: records until an id of -1. The record's shape
    // is in readCriteriaProgressTail, which SMSG_CRITERIA_UPDATE reads with too
    // - the server builds both from the same lines.
    criteriaProgress_.clear();
    criteriaTimes_.clear();
    while (packet.hasRemaining(4)) {
        uint32_t id = packet.readUInt32();
        if (id == 0xFFFFFFFF) break;
        CriteriaProgressRecord rec;
        if (!readCriteriaProgressTail(packet, rec)) break;
        criteriaProgress_[id] = rec.counter;
        criteriaTimes_[id] = static_cast<uint32_t>(std::time(nullptr)) - rec.timeElapsed;
        noteCriteriaForLatestStats(id, rec.flags);
        // A timed criteria (Achievement_Criteria time limit, the client row's
        // +0x34) says TRACKED_ACHIEVEMENT_UPDATE as it is read, "%d%d%d%d":
        // achievement, criteria, time into it, limit (0x005b32f0).
        ensureAchievementCriteriaLoaded();
        const auto idx = getAchievementCriterionIndex(id);
        if (idx.timeLimit != 0)
            fireAddonEvent("TRACKED_ACHIEVEMENT_UPDATE",
                           {std::to_string(idx.achievementId), std::to_string(id),
                            std::to_string(rec.timeElapsed), std::to_string(idx.timeLimit)});
    }

    achievementDataReceived_ = true;
    LOG_INFO("SMSG_ALL_ACHIEVEMENT_DATA: loaded ", earnedAchievements_.size(),
             " achievements, ", criteriaProgress_.size(), " criteria");
    // The panel builds its whole tree on this, and it arrives once at login -
    // well before anything opens the panel - so without the event a panel
    // opened later showed the empty state it was built with.
    // CRITERIA_UPDATE, then RECEIVED_ACHIEVEMENT_LIST, both bare (0x005b32f0's
    // tail: events 0x259, 0x25a).
    fireAddonEvent("CRITERIA_UPDATE", {});
    if (addonEventCallback_) addonEventCallback_("RECEIVED_ACHIEVEMENT_LIST", {});
}

// ---------------------------------------------------------------------------
// SMSG_RESPOND_INSPECT_ACHIEVEMENTS (WotLK 3.3.5a)
//   Wire format: packed_guid (inspected player) + same achievement/criteria
//   blocks as SMSG_ALL_ACHIEVEMENT_DATA:
//     Achievement records: repeated { uint32 id, uint32 packedDate } until 0xFFFFFFFF sentinel
//     Criteria records:    repeated { uint32 id, uint64 counter, uint32 date, uint32 unk }
//                          until 0xFFFFFFFF sentinel
//   We store only the earned achievement IDs (not criteria) per inspected player.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Faction name cache (lazily loaded from Faction.dbc)
// ---------------------------------------------------------------------------

void GameHandler::loadFactionNameCache() const {
    if (factionNameCacheLoaded_) return;

    auto* am = services_.assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    factionNameCacheLoaded_ = true;

    auto dbc = am->loadDBC("Faction.dbc");
    if (!dbc || !dbc->isLoaded()) return;
    readFactionTable(*dbc);
}

const std::string& GameHandler::getFactionDescription(uint32_t factionId) const {
    static const std::string kNone;
    loadFactionNameCache();
    const auto it = factionDescriptions_.find(factionId);
    return it != factionDescriptions_.end() ? it->second : kNone;
}

void GameHandler::readFactionTable(const pipeline::DBCFile& table) const {
    const pipeline::DBCFile* dbc = &table;
    // Faction.dbc WotLK 3.3.5a field layout:
    //   0: ID
    //   1: ReputationListID  (-1 / 0xFFFFFFFF = no reputation tracking)
    //   2-5:  ReputationRaceMask[4]
    //   6-9:  ReputationClassMask[4]
    //  10-13: ReputationBase[4]
    //  14-17: ReputationFlags[4]
    //  18:    ParentFactionID
    //  19-20: SpilloverRateIn, SpilloverRateOut (floats)
    //  21-22: SpilloverMaxRankIn, SpilloverMaxRankOut
    //  23:    Name (English locale, string ref)
    //  40:    Description, after the name's sixteen locales and its flags
    constexpr uint32_t DESCRIPTION_FIELD = 40;
    constexpr uint32_t ID_FIELD      = 0;
    constexpr uint32_t REPLIST_FIELD = 1;
    constexpr uint32_t PARENT_FIELD  = 18;
    constexpr uint32_t NAME_FIELD    = 23;  // enUS name string

    // Classic/TBC have fewer fields; fall back gracefully
    const bool hasRepListField = dbc->getFieldCount() > REPLIST_FIELD;
    // The parent chain is what groups the reputation panel into the headers
    // the original interface draws. Read here rather than in a second pass so
    // there is one opinion about which field holds it.
    const bool hasParentField = dbc->getFieldCount() > PARENT_FIELD;
    if (dbc->getFieldCount() <= NAME_FIELD) {
        LOG_WARNING("Faction.dbc: unexpected field count ", dbc->getFieldCount());
        // Don't abort - still try to load names from a shorter layout
    }
    const uint32_t nameField = (dbc->getFieldCount() > NAME_FIELD) ? NAME_FIELD : 22u;

    uint32_t count = dbc->getRecordCount();
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t factionId = dbc->getUInt32(i, ID_FIELD);
        if (factionId == 0) continue;
        if (dbc->getFieldCount() > nameField) {
            std::string name = dbc->getString(i, nameField);
            if (!name.empty()) {
                factionNameCache_[factionId] = std::move(name);
            }
        }
        // 3.3.5's 57 fields: the shorter tables of the older expansions have
        // their own columns there.
        if (dbc->getFieldCount() == 57) {
            std::string description = dbc->getString(i, DESCRIPTION_FIELD);
            if (!description.empty()) factionDescriptions_[factionId] = std::move(description);
        }
        if (hasParentField) {
            const uint32_t parentId = dbc->getUInt32(i, PARENT_FIELD);
            if (parentId != 0 && parentId != factionId) {
                factionParent_[factionId] = parentId;
            }
        }
        // The starting standing by race and class, fields 2 to 13 in every
        // expansion's Faction.dbc.
        if (dbc->getFieldCount() > 13) {
            std::array<int32_t, 12> base{};
            for (uint32_t f = 0; f < 12; ++f) base[f] = dbc->getInt32(i, 2 + f);
            factionRepBase_[factionId] = base;
        }
        // Build repListId ↔ factionId mapping (WotLK field 1)
        if (hasRepListField) {
            uint32_t repListId = dbc->getUInt32(i, REPLIST_FIELD);
            if (repListId != 0xFFFFFFFFu) {
                factionRepListToId_[repListId] = factionId;
                factionIdToRepList_[factionId] = repListId;
            }
        }
    }
    LOG_INFO("Faction.dbc: loaded ", factionNameCache_.size(), " faction names, ",
             factionRepListToId_.size(), " with reputation tracking");
}

namespace {

uint32_t reactionField(const Entity& e, UF f) {
    const uint16_t idx = fieldIndex(f);
    return idx != 0xFFFF ? e.getField(idx) : 0u;
}
uint64_t reactionGuidField(const Entity& e, UF low) {
    const uint16_t idx = fieldIndex(low);
    if (idx == 0xFFFF) return 0;
    return e.getField(idx) | (static_cast<uint64_t>(e.getField(static_cast<uint16_t>(idx + 1))) << 32);
}

/// What 0x007251c0 reads of the player's standings and of the player.
struct ReactionWorld {
    const GameHandler& gh;
    const std::unordered_map<uint32_t, reaction::FactionTemplate>& rows;
    const std::unordered_map<uint32_t, uint8_t>* forcedReactions;
    uint64_t activePlayer = 0;
    uint64_t duelOpponent = 0;

    const reaction::FactionTemplate* factionTemplate(uint32_t id) const {
        auto it = rows.find(id);
        return it != rows.end() ? &it->second : nullptr;
    }
    /// 0x005d06a0: SMSG_SET_FORCED_REACTIONS.
    bool forced(uint32_t faction, int& out) const {
        if (!forcedReactions) return false;
        auto it = forcedReactions->find(faction);
        if (it == forcedReactions->end()) return false;
        out = it->second;
        return true;
    }
    /// 0x00718b30: Faction.dbc's ReputationListID not -1.
    bool tracked(uint32_t faction) const { return gh.getRepListIdByFactionId(faction) != 0xFFFFFFFFu; }
    /// 0x005d04b0, 0x005d0600: the standings of the first 128 indices.
    bool atWar(uint32_t faction) const {
        const uint32_t i = gh.getRepListIdByFactionId(faction);
        return i < 0x80 && gh.isFactionAtWar(i);
    }
    int rank(uint32_t faction) const {
        const uint32_t i = gh.getRepListIdByFactionId(faction);
        if (i >= 0x80) return reaction::kNeutral;
        const auto& all = gh.getInitialFactions();
        return reaction::standingRank(i < all.size() ? all[i].standing : gh.factionBaseReputation(faction));
    }
};

/// 0x0052c680 / 0x00512a00: one of the player's party or raid.
bool inPlayersGroup(const GameHandler& gh, uint64_t guid) {
    if (guid == 0) return false;
    for (const auto& m : gh.getPartyData().members)
        if (m.guid == guid) return true;
    return false;
}

reaction::Player reactionPlayer(const GameHandler& gh, const Entity& p) {
    reaction::Player r;
    r.found = true;
    r.guid = p.getGuid();
    r.duelArbiter = reactionGuidField(p, UF::PLAYER_DUEL_ARBITER);
    r.duelTeam = reactionField(p, UF::PLAYER_DUEL_TEAM);
    r.playerFlags = reactionField(p, UF::PLAYER_FLAGS);
    r.unitFlags2 = reactionField(p, UF::UNIT_FIELD_FLAGS_2);
    r.grouped = inPlayersGroup(gh, r.guid);
    return r;
}

reaction::Who reactionWho(const GameHandler& gh, const Entity& e) {
    reaction::Who w;
    w.guid = e.getGuid();
    w.factionTemplate = reactionField(e, UF::UNIT_FIELD_FACTIONTEMPLATE);
    w.unitFlags = reactionField(e, UF::UNIT_FIELD_FLAGS);
    w.unitFlags2 = reactionField(e, UF::UNIT_FIELD_FLAGS_2);
    w.pvpFlags = unitPvpFlags(!isPreWotlk() && fieldIndex(UF::UNIT_FIELD_BYTES_2) != 0xFFFF,
                              reactionField(e, UF::UNIT_FIELD_BYTES_2), w.unitFlags);
    // 0x004f5f20: the charmer, else the creator.
    const auto up = [](const Entity& x) {
        const uint64_t c = reactionGuidField(x, UF::UNIT_FIELD_CHARMEDBY);
        return c != 0 ? c : reactionGuidField(x, UF::UNIT_FIELD_CREATEDBY);
    };
    w.charmerOrCreator = up(e);
    if (e.getType() == ObjectType::PLAYER) w.self = reactionPlayer(gh, e);
    // 0x00718b70: itself, else its charmer (else creator), when a player;
    // else that one's.
    const auto& em = gh.getEntityManager();
    std::shared_ptr<Entity> u;
    const Entity* at = &e;
    if (w.charmerOrCreator != 0) {
        u = em.getEntity(w.charmerOrCreator);
        at = u.get();
    }
    if (at != nullptr) {
        if (at->getType() == ObjectType::PLAYER) {
            w.behind = reactionPlayer(gh, *at);
        } else if (const uint64_t g = up(*at); g != 0) {
            if (auto v = em.getEntity(g); v && v->getType() == ObjectType::PLAYER) w.behind = reactionPlayer(gh, *v);
        }
    }
    return w;
}

}  // namespace

int GameHandler::unitReaction(const Entity& asker, const Entity& unit) const {
    ReactionWorld w{*this, factionTemplates_,
                    combatHandler_ ? &combatHandler_->getForcedReactions() : nullptr, getPlayerGuid(),
                    socialHandler_ ? socialHandler_->getDuelOpponentGuid() : 0};
    return reaction::unitReaction(w, reactionWho(*this, asker), reactionWho(*this, unit));
}

std::pair<int, int> GameHandler::unitReactionsBothWays(const Entity& a, const Entity& b) const {
    // The same two answers as two calls of unitReaction: what each side is
    // (reactionWho) is read off the same objects either way round.
    ReactionWorld w{*this, factionTemplates_,
                    combatHandler_ ? &combatHandler_->getForcedReactions() : nullptr, getPlayerGuid(),
                    socialHandler_ ? socialHandler_->getDuelOpponentGuid() : 0};
    const reaction::Who whoA = reactionWho(*this, a);
    const reaction::Who whoB = reactionWho(*this, b);
    return {reaction::unitReaction(w, whoA, whoB), reaction::unitReaction(w, whoB, whoA)};
}

int GameHandler::unitReactionToPlayer(const Unit& unit) const {
    // 0x007251c0 asked by the unit about the player.
    if (auto me = getEntityManager().getEntity(getPlayerGuid()); me && !factionTemplates_.empty())
        return unitReaction(unit, *me) + 1;
    // Before the player's own object or FactionTemplate.dbc: the templates
    // as faction_hostility.cpp worked them out.
    const uint32_t ft = unit.getFactionTemplate();
    if (isHostileFaction(ft)) return 2;
    return isFriendlyFaction(ft) ? 5 : 4;
}

int GameHandler::playerReactionTo(const Unit& unit) const {
    // 0x007251c0 asked by the player about the unit.
    if (auto me = getEntityManager().getEntity(getPlayerGuid()); me && !factionTemplates_.empty())
        return unitReaction(*me, unit) + 1;
    const uint32_t ft = unit.getFactionTemplate();
    if (isHostileFaction(ft)) return 2;
    return isFriendlyFaction(ft) ? 5 : 4;
}

bool GameHandler::unitMayAttack(uint64_t attacker, uint64_t victim) const {
    return spellHandler_ && spellHandler_->unitMayAttack(attacker, victim);
}

bool GameHandler::unitMayAssist(uint64_t helper, uint64_t unit) const {
    return spellHandler_ && spellHandler_->unitMayAssist(helper, unit);
}

bool GameHandler::unitsCooperate(uint64_t a, uint64_t b) const {
    return unitsCooperateGiven(a, b, std::nullopt);
}

bool GameHandler::unitsCooperate(uint64_t a, uint64_t b, bool aMayAttackB) const {
    return unitsCooperateGiven(a, b, aMayAttackB);
}

bool GameHandler::unitsCooperateGiven(uint64_t a, uint64_t b, std::optional<bool> aMayAttackB) const {
    if (a == b) return false;
    const auto ea = getEntityManager().getEntity(a);
    const auto eb = getEntityManager().getEntity(b);
    if (!ea || !eb || !ea->isUnit() || !eb->isUnit()) return false;
    const auto row = [this](const Entity& e) -> const reaction::FactionTemplate* {
        auto it = factionTemplates_.find(reactionField(e, UF::UNIT_FIELD_FACTIONTEMPLATE));
        return it != factionTemplates_.end() ? &it->second : nullptr;
    };
    const bool aCharmed = reactionGuidField(*ea, UF::UNIT_FIELD_CHARMEDBY) != 0;
    const bool bCharmed = reactionGuidField(*eb, UF::UNIT_FIELD_CHARMEDBY) != 0;
    if (aCharmed || bCharmed) return false;
    return reaction::sameSide(row(*ea), row(*eb), false, false,
                              aMayAttackB ? *aMayAttackB : unitMayAttack(a, b));
}

bool GameHandler::isPlayerOrGroupUnit(uint64_t guid) const {
    if (guid == 0) return false;
    const auto petOf = [this](uint64_t owner) -> uint64_t {
        auto e = getEntityManager().getEntity(owner);
        if (!e) return 0;
        const uint64_t charm = reactionGuidField(*e, UF::UNIT_FIELD_CHARM);
        return charm != 0 ? charm : reactionGuidField(*e, UF::UNIT_FIELD_SUMMON);
    };
    const uint64_t me = getPlayerGuid();
    if (guid == me || guid == petOf(me)) return true;
    for (const auto& m : getPartyData().members) {
        if (m.guid == 0) continue;
        if (m.guid == guid || guid == petOf(m.guid)) return true;
    }
    return false;
}

int GameHandler::factionReactionToPlayer(uint32_t ft) const {
    // 0x0071f770: the template asked about the player.
    if (ft == 0) return 4;
    if (auto me = getEntityManager().getEntity(getPlayerGuid()); me && !factionTemplates_.empty()) {
        ReactionWorld w{*this, factionTemplates_,
                        combatHandler_ ? &combatHandler_->getForcedReactions() : nullptr, getPlayerGuid(),
                        socialHandler_ ? socialHandler_->getDuelOpponentGuid() : 0};
        return reaction::templateReactionTo(w, ft, reactionWho(*this, *me)) + 1;
    }
    auto it = factionRegardsPlayerHostile_.find(ft);
    return it != factionRegardsPlayerHostile_.end() && it->second ? 2 : 4;
}

bool GameHandler::playerRegardsHostile(const Unit& unit) const { return playerReactionTo(unit) <= 2; }

void GameHandler::refreshUnitHostility() {
    for (const auto& [guid, entity] : getEntityManager().getEntities()) {
        if (!entity || !entity->isUnit()) continue;
        auto* unit = static_cast<Unit*>(entity.get());
        unit->setHostile(playerRegardsHostile(*unit));
    }
}

int32_t GameHandler::factionBaseReputation(uint32_t factionId) const {
    loadFactionNameCache();
    auto it = factionRepBase_.find(factionId);
    if (it == factionRepBase_.end()) return 0;
    const uint8_t race = getPlayerRace();
    const uint8_t cls = getPlayerClass();
    const uint32_t raceMask = raceClassBit(race);
    const uint32_t classMask = raceClassBit(cls);
    const auto& f = it->second;
    // The server's own rule, slot by slot: a slot for this race, or a
    // class-only slot, whose class mask is this class or empty.
    for (int slot = 0; slot < 4; ++slot) {
        const uint32_t slotRaces = static_cast<uint32_t>(f[slot]);
        const uint32_t slotClasses = static_cast<uint32_t>(f[4 + slot]);
        if (((slotRaces & raceMask) != 0 || (slotRaces == 0 && slotClasses != 0)) &&
            ((slotClasses & classMask) != 0 || slotClasses == 0)) {
            return f[8 + slot];
        }
    }
    return 0;
}

uint32_t GameHandler::getFactionIdByRepListId(uint32_t repListId) const {
    loadFactionNameCache();
    auto it = factionRepListToId_.find(repListId);
    return (it != factionRepListToId_.end()) ? it->second : 0u;
}

uint32_t GameHandler::getRepListIdByFactionId(uint32_t factionId) const {
    loadFactionNameCache();
    auto it = factionIdToRepList_.find(factionId);
    return (it != factionIdToRepList_.end()) ? it->second : 0xFFFFFFFFu;
}

uint32_t GameHandler::getWatchedFactionId() const {
    // GetWatchedFactionInfo (0x005d1240) asks the realm, not itself: +0x10e8 of
    // the field blob the player object keeps at +0x1008 is the reputation list
    // index of the faction to watch, rejected below 0 or above 0x7f and turned
    // into a faction through the reputation list.  Nothing here watches a faction
    // on its own, which is what the original client does not do either.
    const uint16_t field = fieldIndex(UF::PLAYER_FIELD_WATCHED_FACTION_INDEX);
    if (field == 0xFFFF) return watchedFactionId_;
    const auto player = getEntityManager().getEntity(getPlayerGuid());
    if (!player) return 0;
    const int32_t repListId = static_cast<int32_t>(player->getField(field));
    if (repListId < 0 || repListId > 0x7f) return 0;
    return getFactionIdByRepListId(static_cast<uint32_t>(repListId));
}

uint32_t GameHandler::getPlayerMaxLevel() const {
    // The level the character stops at is the realm's to say. It sits at blob
    // dword 1131 of the player's field array (+0x11ac, next to the honour and
    // arena counters at 1129/1130, which is where 0x0054e5b0 reads it from), and
    // every reader of it asks the same question against UNIT_FIELD_LEVEL: whether
    // this character still advances. A quest's reward XP is one of them
    // (0x005e49b0 answers none at all at the cap), and the reward panel zeroes its
    // XP line the same way (0x0058dd50), so a client that never reads this field
    // offers experience to a character that cannot take any.
    const uint16_t field = fieldIndex(UF::PLAYER_FIELD_MAX_LEVEL);
    if (field == 0xFFFF) return 0;
    const auto player = getEntityManager().getEntity(getPlayerGuid());
    if (!player) return 0;
    return player->getField(field);
}

// What GetReleaseTimeRemaining (0x00516210) answers was decided before it was
// asked, at the death, and by nobody else: the only writers of the pair are
// FUN_00513a30 and FUN_00513a60, which one routine calls (FUN_006dc070, reached
// from the local-player branch of the player-death handler 0x006dc0f0 and from
// the 0x37a = SMSG_FORCED_DEATH_UPDATE case at 0x006e0000.c:2497), and the
// zeroing of both at the client's own start-up (00520000.c:8083), which is why a
// player who has not died answers nought. What that routine reads is two bits of
// PLAYER_FIELD_BYTES' first byte and one of PLAYER_FLAGS:
//
//   bit 0x10                        the release is immediate: a stamp of now,
//                                   which the binding below turns into nought
//   bit 0x08, with PLAYER_FLAGS     six minutes from the death - and the flags
//   0x4000 (out of bounds) clear    half is why a player the realm has put out
//                                   of bounds gets -1 instead
//   anything else                   nothing will force a release, the -1 answer
//
// The stamp is a tick plus a duration, and a stamp that lands on nought is
// forced to 1 so that "no timer" and "timer spent" stay two answers apart - the
// same trick this file's calendarClockMs copied for the calendar's own stamp.
void GameHandler::decideReleaseTimer() {
    const auto player = getEntityManager().getEntity(getPlayerGuid());
    const uint16_t bytesIndex = fieldIndex(UF::PLAYER_FIELD_BYTES);
    const uint16_t flagsIndex = fieldIndex(UF::PLAYER_FLAGS);
    const uint32_t bytes = (player && bytesIndex != 0xFFFF)
                               ? player->getField(bytesIndex) & 0xFFu : 0u;
    const uint32_t flags = (player && flagsIndex != 0xFFFF)
                               ? player->getField(flagsIndex) : 0u;
    const uint64_t now = static_cast<uint64_t>(TransportManager::nowSteadyMs());

    if (bytes & 0x10) {
        releaseStampMs_ = now == 0 ? 1 : now;
        releaseNoTimer_ = false;
    } else if ((bytes & 0x08) != 0 && (flags & 0x4000) == 0) {
        releaseStampMs_ = now + 360000;
        releaseNoTimer_ = false;
    } else {
        releaseStampMs_ = 0;
        releaseNoTimer_ = true;
    }
}

// The binding's own arithmetic: -1 while the "no timer" byte stands, otherwise
// what is left of the stamp in whole seconds, and nought for a player that has
// no stamp or has spent one (0x00516210 divides after the sign test, so a spent
// stamp answers 0 and never a negative countdown).
int32_t GameHandler::releaseTimeRemainingSec() const {
    if (releaseNoTimer_) return -1;
    if (releaseStampMs_ == 0) return 0;
    const int64_t left = static_cast<int64_t>(releaseStampMs_) -
                         TransportManager::nowSteadyMs();
    return left > 0 ? static_cast<int32_t>(left / 1000) : 0;
}

uint32_t GameHandler::getSelfResSpellId() const {
    // The soulstone is a field, not a message.  HasSoulstone (0x0051acd0) takes
    // the local player and reads +0x106c of its field blob - blob dword 1051,
    // which the client's own descriptor table names PLAYER_SELF_RES_SPELL - and
    // answers the spell's *name* when that dword is not zero; the two other
    // readers of it (0x0051add0, 0x00727860) ask the same question to decide
    // whether the death UI has a second thing to do at all.  No packet announces
    // a soulstone, so a client that does not read this field never learns of one.
    const uint16_t field = fieldIndex(UF::PLAYER_SELF_RES_SPELL);
    if (field == 0xFFFF) return 0;
    const auto player = getEntityManager().getEntity(getPlayerGuid());
    if (!player) return 0;
    return player->getField(field);
}

void GameHandler::setWatchedFactionId(uint32_t factionId) {
    // Kept for the case getWatchedFactionId has no field to read; once the realm
    // answers, the field it sends is what the interface sees.
    watchedFactionId_ = factionId;
    if (!isInWorld()) return;
    // CMSG_SET_WATCHED_FACTION: int32 repListId (-1 = unwatch)
    int32_t repListId = -1;
    if (factionId != 0) {
        uint32_t rl = getRepListIdByFactionId(factionId);
        if (rl != 0xFFFFFFFFu) repListId = static_cast<int32_t>(rl);
    }
    network::Packet pkt(wireOpcode(Opcode::CMSG_SET_WATCHED_FACTION));
    pkt.writeUInt32(static_cast<uint32_t>(repListId));
    socket->send(pkt);
    LOG_DEBUG("CMSG_SET_WATCHED_FACTION: repListId=", repListId, " (factionId=", factionId, ")");
}

void GameHandler::setFactionAtWar(uint32_t repListId, bool atWar) {
    // 0x005d0a10. A faction the reputation list has a row for (its index
    // under 0x80), and making peace only above -3001 standing (Hated stays
    // at war).
    if (repListId >= initialFactions_.size() || repListId >= 0x80) return;
    if (!atWar && getFactionStanding(getFactionIdByRepListId(repListId)) <= -3001) return;
    // Making peace mid-fight is refused with ERR_NOT_IN_COMBAT.
    if (!atWar) {
        const uint16_t flagsIdx = fieldIndex(UF::UNIT_FIELD_FLAGS);
        const auto player = getEntityManager().getEntity(getPlayerGuid());
        if (player && flagsIdx != 0xFFFF && (player->getField(flagsIdx) & UNIT_FLAG_IN_COMBAT) != 0) {
            sayGameError(server_notice::kNotInCombat);
            return;
        }
    }
    // The local at-war bit is set only where the faction's flags allow it -
    // a peace-forced faction (0x10) keeps it clear - but the request goes to
    // the realm either way.
    if (atWar && !isFactionPeaceForced(repListId)) initialFactions_[repListId].flags |= FACTION_FLAG_AT_WAR;
    else initialFactions_[repListId].flags &= ~FACTION_FLAG_AT_WAR;
    if (!isInWorld() || !socket) return;
    // CMSG_SET_FACTION_ATWAR: uint32 repListId + uint8 flag
    network::Packet pkt(wireOpcode(Opcode::CMSG_SET_FACTION_ATWAR));
    pkt.writeUInt32(repListId);
    pkt.writeUInt8(atWar ? 1u : 0u);
    socket->send(pkt);
    LOG_DEBUG("CMSG_SET_FACTION_ATWAR: repListId=", repListId, " atWar=", atWar);
    // Then the units judged again, as SMSG_SET_FACTION_ATWAR does
    // (0x005d0a10 -> 0x0071f8f0(0) with the player's object; T520).
    reactionsChanged(*this);
}

void GameHandler::setFactionInactive(uint32_t repListId, bool inactive) {
    if (repListId >= initialFactions_.size()) return;
    // No SMSG confirmation is sent for inactive, so update the local flag directly.
    // 0x005d1c10: the flag, the request, and then the rows made anew and told
    // of (0x005d1880, event 0x16a).
    if (inactive) initialFactions_[repListId].flags |=  FACTION_FLAG_INACTIVE;
    else          initialFactions_[repListId].flags &= ~FACTION_FLAG_INACTIVE;
    if (isInWorld() && socket) {
        // CMSG_SET_FACTION_INACTIVE: uint32 repListId + uint8 flag
        network::Packet pkt(wireOpcode(Opcode::CMSG_SET_FACTION_INACTIVE));
        pkt.writeUInt32(repListId);
        pkt.writeUInt8(inactive ? 1u : 0u);
        socket->send(pkt);
        LOG_DEBUG("CMSG_SET_FACTION_INACTIVE: repListId=", repListId, " inactive=", inactive);
    }
    fireAddonEvent("UPDATE_FACTION", {});
}

std::string GameHandler::getFactionName(uint32_t factionId) const {
    auto it = factionNameCache_.find(factionId);
    if (it != factionNameCache_.end()) return it->second;
    return "faction #" + std::to_string(factionId);
}

const std::string& GameHandler::getFactionNamePublic(uint32_t factionId) const {
    loadFactionNameCache();
    auto it = factionNameCache_.find(factionId);
    if (it != factionNameCache_.end()) return it->second;
    static const std::string empty;
    return empty;
}

// ---------------------------------------------------------------------------
// Area name cache (lazy-loaded from WorldMapArea.dbc)
// ---------------------------------------------------------------------------

void GameHandler::loadAreaNameCache() const {
    if (areaNameCacheLoaded_) return;

    auto* am = services_.assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    areaNameCacheLoaded_ = true;

    // AreaTable.dbc has the canonical zone/area names keyed by AreaID.
    // Field 0 = ID, field 11 = AreaName (enUS locale).
    auto areaDbc = am->loadDBC("AreaTable.dbc");
    if (areaDbc && areaDbc->isLoaded() && areaDbc->getFieldCount() > 11) {
        for (uint32_t i = 0; i < areaDbc->getRecordCount(); ++i) {
            uint32_t areaId = areaDbc->getUInt32(i, 0);
            if (areaId == 0) continue;
            std::string name = areaDbc->getString(i, 11);
            if (!name.empty()) {
                areaNameCache_[areaId] = std::move(name);
            }
            // Field 4 is the flag word and field 28 the controlling team, which
            // together are the whole of what GetZonePVPInfo answers. Read while
            // the file is open rather than opening it twice.
            if (areaDbc->getFieldCount() > 28) {
                areaPvpCache_[areaId] = AreaPvpInfo{.flags = areaDbc->getUInt32(i, 4),
                                                    .team = areaDbc->getUInt32(i, 28)};
            }
            // The capitals' row, which names a city's Trade channel. The
            // client walks the table from its end and keeps the first row
            // with 0x200 (0x0050edd0); the last in file order is the same row.
            if (areaDbc->getUInt32(i, 4) & 0x200) capitalsAreaId_ = areaId;
        }
    }

    // WorldMapArea.dbc supplements with map-UI area names (different ID space).
    auto dbc = am->loadDBC("WorldMapArea.dbc");
    if (dbc && dbc->isLoaded()) {
        const auto* layout = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("WorldMapArea") : nullptr;
        const uint32_t areaIdField   = layout ? (*layout)["AreaID"]   : 2;
        const uint32_t areaNameField = layout ? (*layout)["AreaName"] : 3;

        if (dbc->getFieldCount() > areaNameField) {
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                uint32_t areaId = dbc->getUInt32(i, areaIdField);
                if (areaId == 0) continue;
                std::string name = dbc->getString(i, areaNameField);
                // Don't overwrite AreaTable names - those are authoritative
                if (!name.empty() && !areaNameCache_.count(areaId)) {
                    areaNameCache_[areaId] = std::move(name);
                }
            }
        }
    }

    LOG_INFO("Area name cache: loaded ", areaNameCache_.size(), " entries");
}

std::string GameHandler::getAreaName(uint32_t areaId) const {
    if (areaId == 0) return {};
    loadAreaNameCache();
    auto it = areaNameCache_.find(areaId);
    return (it != areaNameCache_.end()) ? it->second : std::string{};
}

void GameHandler::loadMapNameCache() const {
    if (mapNameCacheLoaded_) return;

    auto* am = services_.assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    mapNameCacheLoaded_ = true;

    auto dbc = am->loadDBC("Map.dbc");
    if (!dbc || !dbc->isLoaded()) return;

    // Map.dbc layout: 0=ID, 1=InternalName, 2=InstanceType, then the name -
    // at 4 in the older files and 5 in 3.3.5's, which has Flags at 3.
    const uint32_t nameField = rendering::world_map::mapDbcNameField(dbc->getFieldCount());
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        uint32_t id = dbc->getUInt32(i, 0);
        mapInstanceTypeCache_[id] = dbc->getUInt32(i, 2);
        if (nameField == 5) mapFlagsCache_[id] = dbc->getUInt32(i, 3);
        std::string name = dbc->getString(i, nameField);
        if (name.empty()) name = dbc->getString(i, 1); // internal name fallback
        if (!name.empty() && !mapNameCache_.count(id)) {
            mapNameCache_[id] = std::move(name);
        }
    }
    LOG_INFO("Map.dbc: loaded ", mapNameCache_.size(), " map names");
}

std::string GameHandler::getMapName(uint32_t mapId) const {
    loadMapNameCache();
    auto it = mapNameCache_.find(mapId);
    return (it != mapNameCache_.end()) ? it->second : std::string{};
}

void GameHandler::sendOptOutOfLoot(bool optOut) {
    if (!isInWorld() || !getSocket()) return;
    // One uint32, one or zero. The server keeps the state and never sends it
    // back, which is why the interface remembers its own copy.
    network::Packet packet(wireOpcode(Opcode::CMSG_OPT_OUT_OF_LOOT));
    packet.writeUInt32(optOut ? 1u : 0u);
    getSocket()->send(packet);
    LOG_INFO("CMSG_OPT_OUT_OF_LOOT: ", optOut ? "opting out" : "opting in");
}

void GameHandler::sendHearthAndResurrect() {
    if (!getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_HEARTH_AND_RESURRECT));
    getSocket()->send(packet);
}

void GameHandler::sendChannelVoice(const std::string& channel, bool on) {
    if (!getSocket()) return;
    const uint16_t wire = wireOpcode(on ? Opcode::CMSG_CHANNEL_VOICE_ON : Opcode::CMSG_CHANNEL_VOICE_OFF);
    if (wire == 0xFFFF) return;
    network::Packet packet(wire);
    packet.writeString(channel);
    getSocket()->send(packet);
}

void GameHandler::queryQuestsCompleted() {
    if (!getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_QUERY_QUESTS_COMPLETED);
    if (wire == 0xFFFF) return;
    network::Packet packet(wire);
    getSocket()->send(packet);
}

void GameHandler::acceptLevelGrant() {
    if (levelGrantMentorGuid_ == 0) return;
    if (getSocket()) {
        network::Packet packet(wireOpcode(Opcode::CMSG_ACCEPT_LEVEL_GRANT));
        packet.writePackedGuid(levelGrantMentorGuid_);
        getSocket()->send(packet);
    }
    levelGrantMentorGuid_ = 0;
}

void GameHandler::runInterfaceCommand(const std::string& lua) const {
    if (!interfaceCommand_) {
        // A key reaching here before the interface is up does nothing, and does
        // it silently. Said out loud, because "the window did not open" is
        // otherwise indistinguishable from a key that never arrived.
        LOG_WARNING("interface command dropped, no interface yet: ", lua);
        return;
    }
    // At debug level: it is every key and every panel the client opens, and
    // some commands are a dozen lines of Lua. The two lines that matter at
    // warning are the ones either side - dropped for want of an interface, and
    // failed when it ran. WOWEE_LOG_LEVEL=debug separates "the key never
    // arrived" from "it arrived and the interface did nothing with it".
    LOG_DEBUG("interface command: ", lua);
    interfaceCommand_(lua);
}

void GameHandler::requestGuildBankLog(uint8_t tab) {
    // At a banker only (0x005a58c0), which the inventory handler knows.
    if (inventoryHandler_) inventoryHandler_->requestGuildBankLog(tab);
}

const std::vector<GuildBankLogEntry>& GameHandler::getGuildBankLog(uint8_t tab) const {
    static const std::vector<GuildBankLogEntry> empty;
    return socialHandler_ ? socialHandler_->getGuildBankLog(tab) : empty;
}

void GameHandler::requestChannelList(const std::string& channel) {
    if (chatHandler_) chatHandler_->requestChannelList(channel);
}

const std::vector<ChannelMember>&
GameHandler::getChannelRoster(const std::string& channel) const {
    static const std::vector<ChannelMember> empty;
    return chatHandler_ ? chatHandler_->getChannelRoster(channel) : empty;
}

uint64_t GameHandler::getEncounterUnitGuid(uint32_t slot) const {
    return socialHandler_ ? socialHandler_->getEncounterUnitGuid(slot) : 0;
}

bool GameHandler::getInstanceLockPrompt(float& secondsLeft, bool& previouslySaved,
                                        uint32_t& completedMask) const {
    if (!socialHandler_) return false;
    const auto& prompt = socialHandler_->getInstanceLockPrompt();
    if (!prompt.active) return false;
    secondsLeft = prompt.secondsLeft;
    previouslySaved = prompt.previouslySaved;
    completedMask = prompt.completedEncounterMask;
    return true;
}

void GameHandler::respondInstanceLock(bool accept) {
    if (socialHandler_) socialHandler_->respondInstanceLock(accept);
}

void GameHandler::loadDungeonEncounterDbc() const {
    if (dungeonEncounterCacheLoaded_) return;

    auto* am = services_.assetManager;
    // Not an attempt: the assets are not there to read yet, and a caller
    // can reach this before they are.
    if (!am || !am->isInitialized()) return;
    dungeonEncounterCacheLoaded_ = true;

    auto dbc = am->loadDBC("DungeonEncounter.dbc");
    if (dbc && dbc->isLoaded()) {
        // ID, MapID, Difficulty, OrderIndex, Bit, Name[17], SpellIconID.
        // Verified against record 0: id 464, map 33 (Shadowfang Keep),
        // difficulty 0, order 0, bit 0. The name is one localized text field,
        // which is why it spans seventeen columns - the eight locales, their
        // eight flag columns and a language id - and the loader's locale
        // promotion is what puts the active locale's text in the first of them,
        // so column 5 is the one that answers. Read through getString: the
        // Shadowfang rows come out Rotkralle, Klingenklaue der Metzger, Baron
        // Silberlein, in file order, which is the order 0x005538b0 walks them.
        constexpr uint32_t kMapField = 1, kDiffField = 2;
        constexpr uint32_t kBitField = 4, kNameField = 5;
        for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
            const uint64_t map = dbc->getUInt32(i, kMapField);
            const uint64_t diff = dbc->getUInt32(i, kDiffField);
            LfgEncounterRow row;
            row.mapId = static_cast<uint32_t>(map);
            row.difficulty = static_cast<uint32_t>(diff);
            row.bit = dbc->getUInt32(i, kBitField);
            row.name = dbc->getString(i, kNameField);
            dungeonEncounters_.push_back(std::move(row));
        }
        // The spell icon column - the file's last, and the record field
        // 0x005538b0 reads at +0x18 - is zero in every row of this copy, so the
        // client's own store lookup answers nothing and it pushes nothing for the
        // texture. Nothing reads it here for the same reason, and no name has to
        // be guessed at from the icon id.
    }

    LOG_INFO("DungeonEncounter.dbc: ", dungeonEncounters_.size(), " rows");
}

// ---------------------------------------------------------------------------
// The two tables the dungeon list reads beside LFGDungeons (0x005536a0,
// 0x00554e60). LfgDungeonGroup: ID, Name (sixteen locales and flags, 1-17),
// OrderIndex 18, ParentGroupId 19, TypeId 20. LfgDungeonExpansion: ID,
// LfgId 1, ExpansionLevel 2, RandomId 3, HardLevelMin 4, HardLevelMax 5,
// TargetLevelMin 6, TargetLevelMax 7.
namespace {
void loadLfgSideTables(pipeline::AssetManager* am,
                       std::unordered_map<uint32_t, GameHandler::LfgGroupRow>& groups,
                       std::unordered_map<uint64_t, GameHandler::LfgLevels>& levels) {
    if (!am || !am->isInitialized()) return;
    if (auto dbc = am->loadDBC("LfgDungeonGroup.dbc"); dbc && dbc->isLoaded() &&
        dbc->getFieldCount() > 18) {
        for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
            GameHandler::LfgGroupRow row;
            row.name = dbc->getString(i, 1);
            row.orderIndex = dbc->getUInt32(i, 18);
            if (dbc->getFieldCount() > 20) row.typeId = dbc->getUInt32(i, 20);
            groups[dbc->getUInt32(i, 0)] = std::move(row);
        }
    }
    if (auto dbc = am->loadDBC("LfgDungeonExpansion.dbc"); dbc && dbc->isLoaded() &&
        dbc->getFieldCount() >= 8) {
        for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
            GameHandler::LfgLevels l;
            l.minLevel = dbc->getUInt32(i, 4);
            l.maxLevel = dbc->getUInt32(i, 5);
            l.minRecLevel = dbc->getUInt32(i, 6);
            l.maxRecLevel = dbc->getUInt32(i, 7);
            const uint64_t key = (static_cast<uint64_t>(dbc->getUInt32(i, 1)) << 8) |
                                 (dbc->getUInt32(i, 2) & 0xFFu);
            // 0x006349f0 takes the first row for the pair.
            levels.emplace(key, l);
        }
    }
}
}  // namespace

// LFG dungeon name cache (WotLK: LFGDungeons.dbc)
// ---------------------------------------------------------------------------

void GameHandler::loadLfgDungeonDbc() const {
    if (lfgDungeonNameCacheLoaded_) return;

    auto* am = services_.assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    lfgDungeonNameCacheLoaded_ = true;
    loadLfgSideTables(am, lfgGroups_, lfgExpansionLevels_);

    auto dbc = am->loadDBC("LFGDungeons.dbc");
    if (!dbc || !dbc->isLoaded()) return;

    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("LFGDungeons") : nullptr;
    const uint32_t idField   = layout ? (*layout)["ID"]   : 0;
    const uint32_t nameField = layout ? (*layout)["Name"] : 1;

    // Everything past the name, which the layout table does not describe. The
    // WotLK file is 49 fields wide: sixteen name locales and their flags fill
    // 1-17, and the rest follow in this order. Read off the file and checked
    // against rows that can be recognised rather than taken on trust - Wailing
    // Caverns on map 43, Ragefire Chasm the one entry with faction 0, Karazhan
    // grouped with the Burning Crusade raids.
    constexpr uint32_t kMinLevel = 18, kMaxLevel = 19, kTargetLevel = 20;
    constexpr uint32_t kTargetMin = 21, kTargetMax = 22, kMapId = 23;
    constexpr uint32_t kDifficulty = 24, kFlags = 25, kTypeId = 26, kFaction = 27;
    constexpr uint32_t kTexture = 28, kExpansion = 29, kOrderIndex = 30, kGroupId = 31;
    // 32 through 48 are the description in each locale. Only the holiday rows
    // and a handful of others carry one.
    constexpr uint32_t kDescription = 32;
    // Group 11 is the four seasonal bosses - the Headless Horseman, Ahune,
    // Coren Direbrew and the Crown Chemical Co. - and nothing else.
    //
    // This used to read "the file has no holiday flag of its own; the group is
    // the flag", which is wrong: field 25 is a flag column, and bit 2 of it is
    // set on rows 285-288 and on no other row - the very four that group 11
    // names. Both spell the same set here, so the group stays the one the
    // pickers use and the flag is kept for the client's own test, which reads
    // the bit and not the group (0x00554170:3487).
    constexpr uint32_t kHolidayGroup = 11;
    const bool wideEnough = dbc->getFieldCount() > kGroupId;
    if (!wideEnough) {
        LOG_WARNING("LFGDungeons.dbc has only ", dbc->getFieldCount(),
                    " fields - the dungeon finder will list names only");
    }

    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        uint32_t id = dbc->getUInt32(i, idField);
        if (id == 0) continue;
        std::string name = dbc->getString(i, nameField);
        if (name.empty()) continue;
        lfgDungeonNameCache_[id] = name;
        if (!wideEnough) continue;

        LfgDungeon d;
        d.id          = id;
        d.name        = std::move(name);
        d.minLevel    = dbc->getUInt32(i, kMinLevel);
        d.maxLevel    = dbc->getUInt32(i, kMaxLevel);
        d.recLevel    = dbc->getUInt32(i, kTargetLevel);
        d.minRecLevel = dbc->getUInt32(i, kTargetMin);
        d.maxRecLevel = dbc->getUInt32(i, kTargetMax);
        d.mapId       = dbc->getUInt32(i, kMapId);
        d.difficulty  = dbc->getUInt32(i, kDifficulty);
        d.flags       = dbc->getUInt32(i, kFlags);
        d.typeId      = dbc->getUInt32(i, kTypeId);
        d.faction     = static_cast<int32_t>(dbc->getUInt32(i, kFaction));
        d.texture     = dbc->getString(i, kTexture);
        d.expansion   = dbc->getUInt32(i, kExpansion);
        d.orderIndex  = dbc->getUInt32(i, kOrderIndex);
        d.groupId     = dbc->getUInt32(i, kGroupId);
        d.isHoliday   = (d.groupId == kHolidayGroup);
        if (dbc->getFieldCount() > kDescription) {
            d.description = dbc->getString(i, kDescription);
        }
        lfgDungeons_.push_back(std::move(d));
    }
    // The order the picker lists them in: by group, then by the level the
    // dungeon is meant for, so a category reads from lowest to highest.
    std::sort(lfgDungeons_.begin(), lfgDungeons_.end(),
              [](const LfgDungeon& a, const LfgDungeon& b) {
                  if (a.groupId != b.groupId) return a.groupId < b.groupId;
                  if (a.orderIndex != b.orderIndex) return a.orderIndex < b.orderIndex;
                  if (a.recLevel != b.recLevel) return a.recLevel < b.recLevel;
                  return a.id < b.id;
              });
    LOG_INFO("LFGDungeons.dbc: loaded ", lfgDungeonNameCache_.size(), " dungeon names, ",
             lfgDungeons_.size(), " listable entries");
}


GameHandler::LfgLevels GameHandler::lfgDungeonLevels(const LfgDungeon& d) const {
    loadLfgDungeonDbc();
    auto it = lfgExpansionLevels_.find((static_cast<uint64_t>(d.id) << 8) |
                                       accountState().accountExpansion);
    if (it != lfgExpansionLevels_.end()) return it->second;
    return {d.minLevel, d.maxLevel, d.minRecLevel, d.maxRecLevel};
}

const std::string& GameHandler::lfgGroupName(uint32_t groupId) const {
    static const std::string kNone;
    loadLfgDungeonDbc();
    auto it = lfgGroups_.find(groupId);
    return it == lfgGroups_.end() ? kNone : it->second.name;
}

uint32_t GameHandler::lfgGroupOrder(uint32_t groupId) const {
    loadLfgDungeonDbc();
    auto it = lfgGroups_.find(groupId);
    return it == lfgGroups_.end() ? 0u : it->second.orderIndex;
}

// ---------------------------------------------------------------------------
// Mounts and critters
//
// The pet tab lists both, and both are spells the player knows, told apart as
// 12340 does (0x008009b0 with the list builders 0x00542030 / 0x0053fad0, see
// pet::companionKind): a first effect SUMMON (28) whose first EffectMiscValueB
// names a SummonProperties row with Slot 5 is a critter, a first aura MOUNTED
// (78) a mount. The row number is not the test: Slot 5 has rows 41, 307, 668
// and 1341, and the argent squire, the Kirin Tor familiar and five more summon
// by the others. The first EffectMiscValue is the creature, which is what
// GetCompanionInfo reports first.
// ---------------------------------------------------------------------------
void GameHandler::rebuildCompanions() const {
    const auto& known = getKnownSpells();
    // Only the spellbook changing can change the answer, and it changes rarely.
    if (companionsBuiltFromSpellCount_ == known.size()) return;
    loadSpellNameCache();
    // Nothing to tell them apart by yet: asked again once the file is read.
    if (spellNameCache_.empty()) return;
    companionsBuiltFromSpellCount_ = known.size();
    mountSpells_.clear();
    critterSpells_.clear();

    for (uint32_t spellId : known) {
        const auto it = spellNameCache_.find(spellId);
        if (it == spellNameCache_.end() || it->second.name.empty()) continue;
        const auto& e = it->second;
        const auto kind = pet::companionKind(e.effectIds[0], e.summonSlot0, e.effectAuraIds[0]);
        if (kind == pet::CompanionKind::None) continue;
        Companion c;
        c.spellId = spellId;
        c.name = e.name;
        // A summon's and a mount aura's misc value alike are a creature
        // *entry*, not a display id; GetCompanionInfo, the only reader,
        // reports it as the creature and resolves its look from there.
        c.creatureId = e.effectMiscValues[0];
        c.isMount = kind == pet::CompanionKind::Mount;
        (c.isMount ? mountSpells_ : critterSpells_).push_back(std::move(c));
    }

    auto byName = [](const Companion& a, const Companion& b) { return a.name < b.name; };
    std::sort(mountSpells_.begin(), mountSpells_.end(), byName);
    std::sort(critterSpells_.begin(), critterSpells_.end(), byName);
    LOG_INFO("Companions: ", mountSpells_.size(), " mounts, ",
             critterSpells_.size(), " critters from ", known.size(), " known spells");
}

bool GameHandler::playerCharmed() const {
    const uint16_t charmedBy = fieldIndex(UF::UNIT_FIELD_CHARMEDBY);
    const auto self = getEntityManager().getEntity(playerGuid);
    return self && charmedBy != 0xFFFF &&
           (self->getField(charmedBy) | self->getField(static_cast<uint16_t>(charmedBy + 1))) != 0;
}

bool GameHandler::companionInEffect(uint32_t spellId) const {
    // 0x00802cb0 for the player, as GetCompanionInfo (0x0053e2c0) and
    // DismissCompanion (0x0053e6b0) ask it: a critter by the entry the
    // player's UNIT_FIELD_CRITTER guid carries, a mount by its aura.
    return unitSpellInEffect(playerGuid, spellId, getPlayerAuras());
}

const ShapeshiftFormRow* GameHandler::shapeshiftFormRow(uint8_t form) const {
    if (form == 0) return nullptr;
    // Cached per form: the file does not change, and this is asked on every
    // action button update.
    if (auto it = shapeshiftFormRows_.find(form); it != shapeshiftFormRows_.end()) {
        return it->second ? &*it->second : nullptr;
    }
    std::optional<ShapeshiftFormRow> found;
    auto* am = services_.assetManager;
    if (am && am->isInitialized()) {
        if (auto dbc = am->loadDBC("SpellShapeshiftForm.dbc"); dbc && dbc->isLoaded()) {
            const auto* layout = pipeline::getActiveDBCLayout()
                ? pipeline::getActiveDBCLayout()->getLayout("SpellShapeshiftForm") : nullptr;
            const uint32_t idField  = layout ? (*layout)["ID"] : 0;
            const uint32_t barField = layout ? (*layout)["BonusActionBar"] : 1;
            const uint32_t flagsField = layout ? layout->tryField("Flags") : 0xFFFFFFFFu;
            // PresetSpellID[8] (0x008b8c60, +0x2c), where the layout has it.
            const uint32_t presetField = layout ? layout->tryField("PresetSpellID0") : 0xFFFFFFFFu;
            const uint32_t creatureTypeField = layout ? layout->tryField("CreatureType") : 0xFFFFFFFFu;
            const uint32_t roundField = layout ? layout->tryField("CombatRoundTime") : 0xFFFFFFFFu;
            for (uint32_t row = 0; row < dbc->getRecordCount(); ++row) {
                if (dbc->getUInt32(row, idField) != form) continue;
                ShapeshiftFormRow r;
                r.bonusActionBar = dbc->getUInt32(row, barField);
                if (flagsField < dbc->getFieldCount()) r.flags = dbc->getUInt32(row, flagsField);
                if (creatureTypeField < dbc->getFieldCount()) r.creatureType = dbc->getUInt32(row, creatureTypeField);
                if (roundField < dbc->getFieldCount()) r.combatRoundTime = dbc->getUInt32(row, roundField);
                if (const uint32_t f = layout ? layout->tryField("AttackIconID") : 0xFFFFFFFFu; f < dbc->getFieldCount())
                    r.attackIcon = dbc->getUInt32(row, f);
                if (presetField != 0xFFFFFFFFu && presetField + 8 <= dbc->getFieldCount()) {
                    for (uint32_t i = 0; i < 8; ++i) r.presetSpells[i] = dbc->getUInt32(row, presetField + i);
                }
                // CreatureDisplayID[4] (+0x1c), where the layout has it.
                const uint32_t displayField = layout ? layout->tryField("CreatureDisplayID0") : 0xFFFFFFFFu;
                if (displayField != 0xFFFFFFFFu && displayField + 4 <= dbc->getFieldCount()) {
                    for (uint32_t i = 0; i < 4; ++i) r.displays[i] = dbc->getUInt32(row, displayField + i);
                }
                found = r;
                break;
            }
        }
    }
    auto& slot = shapeshiftFormRows_[form];
    slot = found;
    return slot ? &*slot : nullptr;
}

bool GameHandler::formSpellInEffect(uint32_t spellId) const {
    if (shapeshiftFormPending_ && spellAppliesAura(spellId, kAuraModShapeshift)) return false;
    if (isPreWotlk()) return formSpellActive(getPlayerAuras(), spellId);
    return unitSpellInEffect(playerGuid, spellId, getPlayerAuras());
}

std::vector<uint32_t> GameHandler::stanceBarSpells() const {
    if (!isPreWotlk()) return spellHandler_ ? spellHandler_->stanceBarSpells() : std::vector<uint32_t>{};
    std::vector<uint32_t> spells;
    for (const ShapeshiftForm& form : knownShapeshiftForms(getPlayerClass(), getKnownSpells()))
        spells.push_back(form.spellId);
    return spells;
}

void GameHandler::castStanceBarSpell(size_t index) {
    const auto spells = stanceBarSpells();
    if (index >= spells.size()) return;
    useSpell(spells[index], 0);
}

void GameHandler::useSpell(uint32_t spellId, uint64_t targetGuid) {
    const auto it = spellNameCache_.find(spellId);
    if (isPreWotlk() || it == spellNameCache_.end() || !formSpellInEffect(spellId)) {
        castSpell(spellId, targetGuid);
        return;
    }
    // 0x00802f80 gets the player off a mount (0x00740450): castSpell does it.
    const auto& spell = it->second;
    if (spell.effectAuraIds[0] == 78) {
        castSpell(spellId, targetGuid);
        return;
    }
    // 0x0080da80: taken off, not within 1.5 s of its cooldown beginning with
    // secureAbilityToggle on (0x00807d40) - and not cast again either way.
    if (spellHandler_ && spellHandler_->toggleHeld(spellId)) return;
    // 0x00802f80: not while the player is charmed.
    if (playerCharmed()) return;
    // A companion out is sent away (CMSG_DISMISS_CRITTER with the player's
    // critter): a SUMMON effect of SummonProperties slot 5. Only here - a
    // plain cast (CallCompanion, 0x0080da40) summons it again.
    if (spell.effectIds[0] == 0x1c && spell.summonSlot0 == 5) {
        dismissCritter();
        return;
    }
    // Else only a spell that puts an aura on (0x007fdf20, the effects
    // 0x0076be10 names).
    const auto appliesAura = [](uint32_t effect) {
        return effect == 0x06 || effect == 0x23 || effect == 0x41 || effect == 0x77 || effect == 0x80 ||
               effect == 0x81 || effect == 0x8f;
    };
    if (std::none_of(std::begin(spell.effectIds), std::end(spell.effectIds), appliesAura)) return;
    cancelAura(spellId);
}

bool GameHandler::isCurrentSpell(uint32_t spellId) const {
    // 0x00806030. A spell the client has no record of is not current.
    const auto it = spellNameCache_.find(spellId);
    if (spellId == 0 || it == spellNameCache_.end()) return false;
    const auto& spell = it->second;
    // 0x00805f30: one of the spells in progress (the list at 0x00af5254, a
    // spell object's +0x20) - the cast or channel under way, the repeating
    // shot.
    if ((isCasting() && getCurrentCastSpellId() == spellId) || autoRepeatSpellId() == spellId) return true;
    // A spell waiting on the next swing is in that list until it goes off.
    if (spellHandler_ && spellHandler_->pendingSwingSpellId() == spellId) return true;
    // So is the one the cursor holds for a place or a unit (T610): 0x0080cce0
    // made it (0x00805010 puts it in the list) and only its send, its
    // failure or its put-down (0x00806200) takes it out again.
    if (spellHandler_ &&
        (spellHandler_->groundTargetSpellId() == spellId || spellHandler_->unitTargetSpellId() == spellId))
        return true;
    // Effect 0 ATTACK (0x4e): while the player swings (Player_C +0xa20/+0xa24,
    // the auto-attack target).
    // The target is set when the swing is asked for, ahead of the server's
    // SMSG_ATTACKSTART.
    if (spell.effectIds[0] == 0x4e) return isAutoAttacking();
    // Effect 0 TRADE_SKILL (0x2f): while its profession's window is open
    // (0x0071a670, DAT_00c235a4), and not a linked one (DAT_00c235e4).
    if (spell.effectIds[0] == 0x2f) {
        return spellHandler_ && spellHandler_->isCraftingWindowOpen() && !spellHandler_->getCraftingLink() &&
               spellHandler_->getCraftingSpellId() == spellId;
    }
    // A companion - a mount (effect 0's aura 78) or a critter (effect 0
    // SUMMON whose first EffectMiscValueB row has Slot 5), 0x008009b0 - or a
    // shapeshift (any aura 36, 0x007fde50(.., 0x24)): while it is in effect
    // for the player (0x00802cb0: the mount's aura, the critter's entry in
    // UNIT_FIELD_CRITTER).
    if (pet::companionKind(spell.effectIds[0], spell.summonSlot0, spell.effectAuraIds[0]) != pet::CompanionKind::None ||
        spellAppliesAura(spellId, kAuraModShapeshift))
        return formSpellInEffect(spellId);
    return false;
}

bool GameHandler::isCurrentItem(uint32_t itemId) const {
    // 0x00805fc0: a spell in progress whose casting item (the object its
    // +0x8/+0xc names) is this item.
    if (itemId == 0 || !spellHandler_) return false;
    const uint64_t itemGuid = spellHandler_->currentCastItemGuid();
    if (itemGuid == 0) return false;
    const auto item = getEntityManager().getEntity(itemGuid);
    const uint16_t entryField = fieldIndex(UF::OBJECT_FIELD_ENTRY);
    return item && entryField != 0xFFFF && item->getField(entryField) == itemId;
}

uint32_t GameHandler::getBonusActionBarOffset() const {
    // 0x005a83c0 (DAT_00c1e59c).
    return bonusBarOffset(petActionsOnBonusBar_ || overrideBarActive_, shapeshiftFormRow(shapeshiftFormId_));
}

std::vector<const char*> GameHandler::setPlayerShapeshiftForm(uint8_t form) {
    if (form == shapeshiftFormId_) return {};
    // 0x006da130, the handler on UNIT_FIELD_BYTES_2 byte 3 (+0x1d3). The
    // server has answered: a cancelled form is no longer pending (+0x9f4).
    shapeshiftFormPending_ = false;
    const uint32_t before = getBonusActionBarOffset();
    const uint8_t formBefore = shapeshiftFormId_;
    shapeshiftFormId_ = form;
    LOG_INFO("Shapeshift form changed: ", static_cast<int>(form));
    const ShapeshiftFormRow* formRow = shapeshiftFormRow(form);
    // Into a form that keeps no NPC's window (no Flags 0x8): it closes.
    if (formClosesInteraction(form, formRow)) closeNpcInteraction();
    // Out of a druid form into none or a stance: DruidMorph_Impact_Base at
    // the player (0x004c6a40).
    if (formLeaveSound(formBefore, inShapeshiftForm(form, formRow)) && playerSoundCallback_) {
        playerSoundCallback_(kSoundFormLeave);
    }
    // 0x005abac0 -> 0x005ab800: a form's preset spells go to slots 121..132
    // (0x005a7cd0, eight of them, the last four empty), as the bar's own.
    if (!petActionsOnBonusBar_) {
        if (const ShapeshiftFormRow* row = shapeshiftFormRow(form); row && formHasPresetSpells(*row)) {
            for (int i = 0; i < 12; ++i) {
                ActionBarSlot& slot = actionBar[kBonusPetSlotFirst + i];
                const uint32_t spell = i < 8 ? row->presetSpells[static_cast<size_t>(i)] : 0;
                slot = ActionBarSlot{};
                if (spell != 0) {
                    slot.type = ActionBarSlot::SPELL;
                    slot.id = spell;
                }
            }
        }
    }
    return formChangeEvents(before, getBonusActionBarOffset());
}

void GameHandler::setInteractionObject(uint64_t guid, std::optional<go_interaction::Window> opening) {
    // 0x0051fce0. Whatever was set is let go first, even the same object
    // again (0x00518d50 with 0xbd07a8 itself), and the window open with it
    // closes (0x00512e60) - not the one opening now, which wowee has given
    // its object already.
    const uint64_t released = interactionObject_;
    releaseInteractionObject(guid == 0);
    if (const auto window = go_interaction::windowClosedWith(interactionWindowObjects(), released, opening)) {
        closeInteractionWindow(*window);
    }
    interactionObject_ = guid;
    auto entity = guid ? getEntityManager().getEntity(guid) : nullptr;
    // A creature (type mask 0x8, not a player) that was not it already says hello
    // (0x00720860(1)), and its base animation is asked again.
    if (entity && entity->getType() == ObjectType::UNIT && guid != released) {
        sayNpcLine(static_cast<const Unit&>(*entity), NpcLine::Hello);
        entity->requestBaseAnimation();
    }
    // A game object (type mask 0x20) plays its OPEN (0x0070bab0, slot 0x98).
    if (entity && entity->getType() == ObjectType::GAMEOBJECT && gameObjectInteractionCallback_) {
        gameObjectInteractionCallback_(guid, true);
    }
}

void GameHandler::setQuestInteractionObject(uint64_t guid, go_interaction::Window opening) {
    if (guid != 0 && guid == interactionObject_) {
        auto entity = getEntityManager().getEntity(guid);
        if (entity && entity->getType() == ObjectType::GAMEOBJECT) return;
    }
    setInteractionObject(guid, opening);
}

void GameHandler::releaseInteractionObject(bool farewell) {
    const uint64_t guid = interactionObject_;
    if (guid == 0) return;
    auto entity = getEntityManager().getEntity(guid);
    // 0x00518d50 with nothing to follow: a creature (type mask 0x8, not a
    // player) that is alive - health, no UNIT_DYNFLAG_DEAD - says farewell
    // (0x00720860(0)). Not when another object replaces it (0x0051fce0).
    const bool unit = entity && entity->getType() == ObjectType::UNIT;
    if (farewell && unit) sayNpcLine(static_cast<const Unit&>(*entity), NpcLine::Farewell);
    // 0x00512e60: cleared, and a game object plays its CLOSE (0x0070bac0,
    // slot 0x9c).
    interactionObject_ = 0;
    if (unit) entity->requestBaseAnimation();
    if (entity && entity->getType() == ObjectType::GAMEOBJECT && gameObjectInteractionCallback_) {
        gameObjectInteractionCallback_(guid, false);
    }
}

void GameHandler::sayNpcLine(const Unit& unit, NpcLine line) {
    // 0x00720860: not to a dead player, nor one that is dead or lies so
    // (health, UNIT_DYNFLAG_DEAD).
    if (!npcLineCallback_ || isPlayerDead() || isPlayerGhost()) return;
    if (unit.getHealth() == 0 || (unit.getDynamicFlags() & UNIT_DYNFLAG_DEAD) != 0) return;
    npcLineCallback_(unit.getGuid(), line, glm::vec3(unit.getX(), unit.getY(), unit.getZ()));
}

void GameHandler::clickVoice(uint64_t guid) {
    const auto entity = getEntityManager().getEntity(guid);
    if (!npcLineCallback_ || !entity || entity->getType() != ObjectType::UNIT || isPlayerDead() || isPlayerGhost())
        return;
    const auto& unit = static_cast<const Unit&>(*entity);
    // Not dead, feigning it (0x0071f560) or asleep.
    const uint16_t flags2 = fieldIndex(UF::UNIT_FIELD_FLAGS_2);
    if (unit.getHealth() == 0 || (flags2 != 0xFFFF && (unit.getField(flags2) & 0x1u) != 0) ||
        unit.getStandState() == 7 || unit.getStandState() == 3)
        return;
    const auto mover = getEntityManager().getEntity(activeMover());
    if (!mover || !mover->isUnit()) return;
    const auto& moving = static_cast<const Unit&>(*mover);
    if (unitReaction(unit, moving) <= 2 || unitReaction(moving, unit) <= 2) return;
    npcLineCallback_(guid, NpcLine::Click, glm::vec3(unit.getX(), unit.getY(), unit.getZ()));
}

std::array<uint64_t, go_interaction::kWindowCount> GameHandler::interactionWindowObjects() {
    // The windows that set it, by what each is open with: gossip and the
    // quest giver's list (0x0058a550, 0x0058c5a0), the quest windows
    // (0x0058c5a0), a book (0x0058a1a0), the mailbox (0x0056da60) and the
    // guild bank (0x005a7250); the merchant (0x00584500), the trainer
    // (0x005940e0), the flight map (0x005932e0), the bank (0x0057b8d0), the
    // auction house (0x0059f000), the stable (0x005a11a0), the guild and
    // arena registrars (0x00599e00, 0x005a22a0) and a trade (0x005870a0).
    using go_interaction::Window;
    std::array<uint64_t, go_interaction::kWindowCount> with{};
    auto set = [&](Window w, bool open, uint64_t guid) {
        if (open) with[static_cast<size_t>(w)] = guid;
    };
    if (inventoryHandler_) {
        set(Window::Trade, inventoryHandler_->isTradeOpen(), inventoryHandler_->getTradePeerGuid());
        set(Window::Mailbox, inventoryHandler_->isMailboxOpen(), inventoryHandler_->getMailboxGuid());
        set(Window::GuildBank, inventoryHandler_->isGuildBankOpen(), inventoryHandler_->getGuildBankerGuid());
    }
    set(Window::Book, true, bookObjectGuid_);
    set(Window::Gossip, isGossipWindowOpen(), getCurrentGossip().npcGuid);
    set(Window::Quest, isQuestDetailsOpen(), getQuestDetails().npcGuid);
    if (!with[static_cast<size_t>(Window::Quest)]) set(Window::Quest, isQuestRequestItemsOpen(), getQuestRequestItems().npcGuid);
    if (!with[static_cast<size_t>(Window::Quest)]) set(Window::Quest, isQuestOfferRewardOpen(), getQuestOfferReward().npcGuid);
    set(Window::Merchant, isVendorWindowOpen(), getVendorItems().vendorGuid);
    set(Window::Taxi, isTaxiWindowOpen() && movementHandler_, movementHandler_ ? movementHandler_->getTaxiNpcGuid() : 0);
    set(Window::Trainer, isTrainerWindowOpen(), getTrainerSpells().trainerGuid);
    set(Window::Bank, isBankOpen(), getBankerGuid());
    set(Window::Registrar, hasPetitionShowlist(), getPetitionNpcGuid());
    set(Window::Tabard, tabardVendorGuid_ != 0, tabardVendorGuid_);
    set(Window::AuctionHouse, isAuctionHouseOpen(), getAuctioneerGuid());
    set(Window::Stable, isStableWindowOpen(), getStableMasterGuid());
    return with;
}

void GameHandler::settleInteractionObject() {
    // The interaction object is let go once its window has closed
    // (0x00518d50 from each window's close, which a creature says farewell
    // to).
    if (interactionObject_ != 0 && !interactionWindowOpen(interactionObject_)) {
        releaseInteractionObject(/*farewell=*/true);
    }
}

bool GameHandler::interactionWindowOpen(uint64_t guid) {
    // Each lets it go as it closes (0x00518d50); gossip not while a quest
    // window is still open with it, nor that the other way round
    // (0x0058a550, 0x0058ca70).
    if (guid == 0) return false;
    for (uint64_t with : interactionWindowObjects()) {
        if (with == guid) return true;
    }
    // The battlemaster's list (T644): SMSG_BATTLEFIELD_LIST makes the
    // battlemaster the interaction object (0x005496d0 -> 0x0051fce0) after
    // the realm's GOSSIP_COMPLETE let it go, and it stays that until the
    // list closes (CloseBattlefield 0x00549b40) or the reach check
    // (0x0051fde0) closes it - it has no window of the ones above.
    if (guid == battlemasterGuid()) return true;
    return false;
}

bool GameHandler::interactionLeft(uint64_t guid) {
    // 0x0051fde0, with the limits 0x0051fce0 sets. An item is not left, nor
    // the player itself (a quest of its own, the stable a spell opens).
    if (guid == playerGuid || onlineItems_.count(guid) != 0) return false;
    const auto object = getEntityManager().getEntity(guid);
    if (!object) return true;
    // Measured from the player object (0x004038f0, its vfunc +0x2c, at
    // 0x0051feef): a rider is where its seat is, not where the vehicle it
    // drives - the active mover's movement - stands.
    glm::vec3 from;
    if (const auto self = getEntityManager().getEntity(playerGuid)) {
        from = glm::vec3(self->getX(), self->getY(), self->getZ());
    } else {
        const MovementInfo& me = playerMovementInfo();
        from = glm::vec3(me.x, me.y, me.z);
    }
    const glm::vec3 away(from.x - object->getX(), from.y - object->getY(), from.z - object->getZ());
    const float distSq = glm::dot(away, away);
    switch (object->getType()) {
        case ObjectType::PLAYER:
            // 123.4568 (0x00ac8a68); and only of the player's side and
            // peaceable (0x00729b30).
            return distSq > 123.45678f || !unitsCooperate(playerGuid, guid);
        case ObjectType::UNIT: {
            // Its combat reach and four yards, and one that is still
            // spoken to (0x00729530).
            // Descriptor +0xf0 is UNIT_FIELD_COMBATREACH (wire 66; +0x130 is
            // UNIT_NPC_FLAGS, 82), as 0x006db010 reads it too.
            const float limit = static_cast<const Unit&>(*object).getCombatReach() + 4.0f;
            const bool tooFar = distSq > limit * limit;
            const bool refused = !tooFar && !mayInteractWith(guid);
            if (tooFar || refused)
                LOG_WARNING("Interaction: unit 0x", std::hex, guid, std::dec, " left - distance ",
                            std::sqrt(distSq), " limit ", limit, tooFar ? " (too far)" : " (no longer spoken to)");
            return tooFar || refused;
        }
        case ObjectType::GAMEOBJECT: {
            // One with a reach (0x0070bad0): not to a ghost, not from one
            // that is hostile (0x0071f8b0 -> 0x0070edd0), and within it
            // (0x0070ba30 -> 0x0070fa70).
            const auto& go = static_cast<const GameObject&>(*object);
            const GameObjectFacts facts = gameObjectFacts(go, getCachedGameObjectInfo(go.getEntry()));
            if (go_use::handlerFor(facts.type).reach <= 0.0f) return false;
            return isPlayerGhost() || gameObjectReactionToPlayer(go) <= 2 || !gameObjectInReach(go, facts);
        }
        default: return false;
    }
}

void GameHandler::closeLeftInteractions() {
    // 0x0051fde0, every frame: the object a window is open with, walked away
    // from or gone, and the window closes (0x00518d50 -> 0x00512e60). wowee
    // keeps each window's own, so each is asked; the object itself may have
    // no window of these (a battlemaster's list).
    using go_interaction::Window;
    const auto with = interactionWindowObjects();
    for (size_t i = 0; i < with.size(); ++i) {
        const uint64_t guid = with[i];
        if (guid == 0 || !interactionLeft(guid)) continue;
        LOG_WARNING("Interaction: window ", i, " closed, 0x", std::hex, guid, std::dec,
                    " is out of reach or gone");
        if (guid == interactionObject_) releaseInteractionObject(/*farewell=*/true);
        closeInteractionWindow(static_cast<Window>(i));
    }
    if (interactionObject_ != 0 && interactionObject_ == battlemasterGuid() && interactionLeft(interactionObject_)) {
        releaseInteractionObject(/*farewell=*/true);
        clearBattlemasterGuid();
        fireAddonEvent("BATTLEFIELDS_CLOSED", {});
    }
}

void GameHandler::closeInteractionWindow(go_interaction::Window window) {
    using go_interaction::Window;
    switch (window) {
        case Window::Trade:
            // A trade is cancelled - CMSG_CANCEL_TRADE and TRADE_CLOSED
            // (0x005870a0, 0x00704040, event 0x132).
            if (isTradeOpen()) {
                cancelTrade();
                fireAddonEvent("TRADE_CLOSED", {});
            }
            break;
        case Window::Book:
            // ITEM_TEXT_CLOSED (0x0058a1a0, event 0x117), and the book is
            // let go (0xbfc948 = 0); nothing is sent.
            closeItemText();
            break;
        case Window::Quest: {
            // The quest window (0x0058ca70): one a player offered is declined
            // to it - MSG_QUEST_PUSH_RESULT with the sharer (or the player),
            // quest 0 and 3 - then QUEST_FINISHED (event 0x121).
            const bool questDetails = isQuestDetailsOpen();
            if (!questDetails && !isQuestRequestItemsOpen() && !isQuestOfferRewardOpen()) {
                // No page up, but the giver may still be held (a reward
                // chosen, the turn-in not yet come): the world left lets it
                // go with QUEST_FINISHED (0x0058dd30).
                if (questHandler_) questHandler_->releaseQuestGiver();
                break;
            }
            const uint64_t giver = questDetails ? getQuestDetails().npcGuid
                                 : isQuestRequestItemsOpen() ? getQuestRequestItems().npcGuid
                                 : getQuestOfferReward().npcGuid;
            const uint64_t sharer = questDetails ? getQuestDetails().informUnit : 0;
            auto giverEntity = giver ? getEntityManager().getEntity(giver) : nullptr;
            if (giverEntity && giverEntity->getType() == ObjectType::PLAYER && isInWorld()) {
                network::Packet packet(wireOpcode(Opcode::MSG_QUEST_PUSH_RESULT));
                packet.writeUInt64(sharer ? sharer : giver);
                packet.writeUInt32(0);
                packet.writeUInt8(3);
                socket->send(packet);
            }
            if (questDetails) declineQuest(true);
            if (isQuestRequestItemsOpen()) closeQuestRequestItems(true);
            if (isQuestOfferRewardOpen()) closeQuestOfferReward(true);
            break;
        }
        // The quest giver's list is the quest frame's (0x0058c5a0 with 0):
        // let go as a quest page, QUEST_FINISHED (T463).
        case Window::Gossip:
            if (questHandler_ && questHandler_->isQuestGreetingOpen()) closeQuestGreeting();
            else if (isGossipWindowOpen()) closeGossip();
            break;
        case Window::Merchant:     if (isVendorWindowOpen()) closeVendor(); break;
        case Window::Trainer:      if (isTrainerWindowOpen()) closeTrainer(); break;
        case Window::Taxi:         if (isTaxiWindowOpen()) closeTaxi(); break;
        case Window::Bank:         if (isBankOpen()) closeBank(); break;
        case Window::GuildBank:    if (isGuildBankOpen()) closeGuildBank(); break;
        case Window::Mailbox:      if (isMailboxOpen()) closeMailbox(); break;
        case Window::AuctionHouse: if (isAuctionHouseOpen()) closeAuctionHouse(); break;
        case Window::Stable:       if (isStableWindowOpen()) closeStableWindow(); break;
        case Window::Registrar:    if (hasPetitionShowlist()) closePetitionVendor(); break;
        case Window::Tabard:       closeTabardVendor(); break;
        case Window::Count:        break;
    }
}

void GameHandler::npcFlagsChanged(uint64_t guid, uint32_t before, uint32_t after) {
    // 0x0071a0b0 asks each flag in its own order and closes everything that
    // matches, so more than one window can go with one update - a quest giver
    // who stops being a gossip loses the gossip frame and then the quest frame.
    const auto with = interactionWindowObjects();
    for (auto window : go_interaction::npcFlagWindowsLost(before, after, guid, with))
        closeInteractionWindow(window);
}

void GameHandler::closeNpcInteraction() {
    // 0x00518d50 on the interaction object (0xbd07a8), which each window
    // sets as it opens (0x0051fce0): a living creature says farewell
    // (0x00720860), then it is let go - a game object's CLOSE - and the
    // window it opened closes (0x00512e60).
    releaseInteractionObject(/*farewell=*/true);
    // wowee keeps each window's own object, so the windows open are the ones
    // closed.
    using go_interaction::Window;
    for (Window window : {Window::Trade, Window::Book, Window::Quest, Window::Gossip, Window::Merchant,
                          Window::Trainer, Window::Taxi, Window::Bank, Window::GuildBank, Window::Mailbox,
                          Window::AuctionHouse, Window::Stable, Window::Registrar, Window::Tabard}) {
        closeInteractionWindow(window);
    }
    // The battlemaster's list (BATTLEFIELDS_CLOSED), opened from
    // SMSG_BATTLEFIELD_LIST, closes with the rest.
    fireAddonEvent("BATTLEFIELDS_CLOSED", {});
}

void GameHandler::capturePointGone(uint64_t guid) {
    constexpr uint32_t kCapturePoint = 29;
    auto& entities = entityController_->getEntityManager();
    // The capture point's world state (0x00527a30 keeps data index 2 - field
    // 0x43 in the type's table, 0x00746190 - as the node's +0x14).
    const auto worldStateOf = [&](const Entity& e) -> uint32_t {
        if (e.getType() != ObjectType::GAMEOBJECT) return 0;
        const auto* info = getCachedGameObjectInfo(static_cast<const GameObject&>(e).getEntry());
        if (!info || info->type != kCapturePoint || !info->hasData) return 0;
        return info->data[2];
    };
    const auto gone = entities.getEntity(guid);
    if (!gone) return;
    const uint32_t worldState = worldStateOf(*gone);
    if (worldState == 0) return;
    // 0x00548d10: only a world state that is there and set.
    const auto it = worldStates_.find(worldState);
    if (it == worldStates_.end() || it->second == 0) return;
    // Another capture point still showing it keeps it.
    for (const auto& [other, entity] : entities.getEntities()) {
        if (other != guid && entity && worldStateOf(*entity) == worldState) return;
    }
    // 0x00549440(state, 0), the frame's lines again (0x00546310), and
    // UPDATE_WORLD_STATES (0x1d0).
    it->second = 0;
    sayWorldStates();
}

void GameHandler::tickCapturePointWarning() {
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (nowMs < capturePointWarnAfterMs_) return;
    const auto player = entityController_->getEntityManager().getEntity(playerGuid);
    if (!player) return;
    // UNIT_FIELD_BYTES_2's second byte, bit 1: flagged for PvP (+0x1d1); and
    // UNIT_FLAG_TAXI_FLIGHT (0x100000, +0xd4).
    const uint16_t bytes2 = fieldIndex(UF::UNIT_FIELD_BYTES_2);
    const uint16_t flags = fieldIndex(UF::UNIT_FIELD_FLAGS);
    if (bytes2 != 0xFFFF && ((player->getField(bytes2) >> 8) & 0x01u) != 0) return;
    if (flags != 0xFFFF && (player->getField(flags) & 0x00100000u) != 0) return;
    constexpr uint32_t kCapturePoint = 29;
    for (const auto& [guid, entity] : entityController_->getEntityManager().getEntities()) {
        if (!entity || entity->getType() != ObjectType::GAMEOBJECT) continue;
        const auto* go = static_cast<const GameObject*>(entity.get());
        const auto* info = getCachedGameObjectInfo(go->getEntry());
        if (!info || info->type != kCapturePoint || !info->hasData) continue;
        const float radius = static_cast<float>(info->data[0]);
        const float dx = go->getX() - player->getX();
        const float dy = go->getY() - player->getY();
        const float dz = go->getZ() - player->getZ();
        if (dx * dx + dy * dy + dz * dz < radius * radius) {
            addSystemChatMessage(interfaceString("PVP_REQUIRED_FOR_CAPTURE",
                                                 "You must be flagged for PvP to capture this objective."));
            capturePointWarnAfterMs_ = nowMs + 300000;
            return;
        }
    }
}

void GameHandler::sayTransportInMovement() {
    // The unit the keys move in the player's stead has a movement of its own.
    if (const uint64_t mover = activeMover(); mover != playerGuid && mover != 0) return;
    constexpr uint32_t kOnTransport = static_cast<uint32_t>(MovementFlags::ONTRANSPORT);
    if (playerTransportGuid_ == 0) {
        movementInfo.flags &= ~kOnTransport;
        return;
    }
    movementInfo.flags |= kOnTransport;
    movementInfo.transportX = playerTransportOffset_.x;
    movementInfo.transportY = playerTransportOffset_.y;
    movementInfo.transportZ = playerTransportOffset_.z;
}

bool GameHandler::playerFights() const {
    const uint16_t flags = fieldIndex(UF::UNIT_FIELD_FLAGS);
    const auto player = getEntityManager().getEntity(playerGuid);
    return player && flags != 0xFFFF && (player->getField(flags) & UNIT_FLAG_IN_COMBAT) != 0;
}

void GameHandler::sayFightOnEntry() {
    // 0x00528010: event 0x98, then the binding mode judged (0x005206e0).
    if (!playerFights()) return;
    fireAddonEvent("PLAYER_REGEN_DISABLED", {});
    judgeBindingMode();
}

bool GameHandler::moveBindingMode(bool fights) {
    // 0x005206e0: the player's UNIT_FLAG_IN_COMBAT, its repeating shot
    // (+0x1858 & 2) or its swing's unit (+0xa20); 0x0055e550 says 0x177
    // only when the bit's effective state moves.
    const bool on = fights || autoRepeatSpellId() != 0 || isAutoAttacking();
    if (on == bindingModeFight_) return false;
    bindingModeFight_ = on;
    return true;
}

void GameHandler::judgeBindingMode() {
    if (moveBindingMode(playerFights())) fireAddonEvent("UPDATE_BINDINGS", {});
}

void GameHandler::sayVehicleOnEntry() {
    // 0x00757180: 0x0074c5a0(0, 0) - no mover, so neither the aim's angle nor
    // its power shown - and then the player's own vehicle record (+0xf5c,
    // its +0xc row): PLAYER_GAINS_VEHICLE_DATA with VehicleUIIndicatorID.
    fireAddonEvent("VEHICLE_ANGLE_SHOW", {});
    fireAddonEvent("VEHICLE_POWER_SHOW", {});
    const auto* tables = vehicleId_ != 0 ? vehicleRoster_.tables() : nullptr;
    if (const auto* row = tables ? tables->vehicle(vehicleId_) : nullptr)
        for (const auto& token : unitTokensForGuid(playerGuid))
            fireAddonEvent("PLAYER_GAINS_VEHICLE_DATA", {token, std::to_string(row->uiIndicatorId)});
    // 0x00528010's next call, 0x005ac0e0: the bars' usability rewritten
    // (0x005aa470, ACTIONBAR_UPDATE_USABLE where it moved since the last
    // look); its other calls (0x005abac0 / 0x005abb40 preset bar flags,
    // 0x005a83c0 the bonus bar's page) say nothing on a plain entry.
    rewriteActionUsability();
}

void GameHandler::onLeaveWorld(bool worldport) {
    // CGGameUI's leaving of the world (0x00528c30). The client reaches it from
    // the player object's end (0x006e78d0 -> 0x006e5090), so on every
    // worldport - 0x00403b70 destroys every object - and at logout through
    // 0x00528f00. In its order, what wowee has of it:
    //
    // A player in a fight is first told it is over (0x006e5090: the player's
    // UNIT_FLAG_IN_COMBAT, 0x00524600(1) and only then 0x00528c30): the object
    // that comes back has no flags before its own to see it end by, and the
    // interface stayed locked in the fight.
    if (worldport && playerFights()) fireAddonEvent("PLAYER_REGEN_ENABLED", {});
    // A cinematic still playing ends with the world, first (DAT_00bd07fc):
    // CINEMATIC_STOP, its camera and sounds let go, the flag cleared - and
    // nothing sent, where StopCinematic would complete it. It played on into
    // the next world.
    if (inCinematic_) {
        fireAddonEvent("CINEMATIC_STOP");
        if (cinematicAbandonCallback_) cinematicAbandonCallback_();
        inCinematic_ = false;
    }
    // The three mirror timers stop, each said by name (0x00513ea0).
    for (size_t i = 0; i < 3; ++i) {
        mirrorTimers_[i] = MirrorTimer{};
        fireAddonEvent("MIRROR_TIMER_STOP", {kMirrorTimerNames[i]});
    }
    // The loot window is let go, CMSG_LOOT_RELEASE with it (0x00588180 ->
    // 0x00523640(1, 0, 0)).
    if (inventoryHandler_) inventoryHandler_->closeLoot();
    using go_interaction::Window;
    // The book, gossip, the quest window, the flight map, the trainer and the
    // merchant (0x0058a430, 0x0058ab20, 0x0058dd30, 0x00591ac0, 0x005947b0,
    // 0x00585fe0).
    for (Window window : {Window::Book, Window::Gossip, Window::Quest, Window::Taxi, Window::Trainer,
                          Window::Merchant}) {
        closeInteractionWindow(window);
    }
    // The trade (0x005880c0): an open window closes - TRADE_CLOSED - and
    // CMSG_CANCEL_TRADE goes twice whether one was open or not (0x00704040).
    if (inventoryHandler_) {
        if (inventoryHandler_->isTradeOpen()) {
            inventoryHandler_->resetTradeState();
            fireAddonEvent("TRADE_CLOSED", {});
        }
        if (isInWorld()) {
            for (int i = 0; i < 2; ++i) socket->send(CancelTradePacket::build());
        }
    }
    // The possess bar's spell is let go (0x005d3360): UPDATE_BONUS_ACTIONBAR
    // if there was one.
    setPossessSpell(0);
    // The GM survey's answers and comment are let go (0x005ac1f0).
    gmSurveyRanks_.fill(0);
    for (auto& comment : gmSurveyComments_) comment.clear();
    gmSurveyComment_.clear();
    // The bank, the tabard and guild registrar, the mailbox, the auction
    // house, the stable and the petition vendor (0x0057ba90, 0x00598ec0,
    // 0x00599e90, 0x00571be0, 0x0059f150, 0x005a1160, 0x005a2880), and the
    // guild bank with the interaction object below.
    for (Window window : {Window::Bank, Window::Registrar, Window::Tabard, Window::Mailbox,
                          Window::AuctionHouse, Window::Stable, Window::GuildBank}) {
        closeInteractionWindow(window);
    }
    // The socketing window (0x005c4ee0 -> 0x005c4680, SOCKET_INFO_CLOSE).
    if (inventoryHandler_) inventoryHandler_->closeSocketing();
    // The barber's chair (0x0052e9f0, BARBER_SHOP_CLOSE).
    closeBarberShop(/*standUp=*/false);
    // The interaction object, with no farewell (0x00512e60).
    releaseInteractionObject();
    // The target, the focus and the units remembered (0x00512a30, 0xbd07b8,
    // 0xbd07c0, 0xbd07c8).
    if (combatHandler_) combatHandler_->leaveWorld();
    // A level grant offered and not yet answered (0xbd08b8, kept by
    // 0x00513fd0 from SMSG_PROPOSE_LEVEL_GRANT) is forgotten with them.
    levelGrantMentorGuid_ = 0;
    // INSTANCE_LOCK_STOP (0x279) and PLAYER_LEAVING_WORLD (0x100). At logout
    // the interface is taken down with them before this runs
    // (Application::unloadInterface).
    if (worldport) {
        fireAddonEvent("INSTANCE_LOCK_STOP", {});
        fireAddonEvent("PLAYER_LEAVING_WORLD", {});
    }
}

void GameHandler::updatePetActionBar() {
    bool on = false;
    auto player = getEntityManager().getEntity(playerGuid);
    const uint16_t farsightIdx = fieldIndex(UF::PLAYER_FARSIGHT);
    if (player && farsightIdx != 0xFFFF) {
        const uint64_t farsight = (static_cast<uint64_t>(player->getField(static_cast<uint16_t>(farsightIdx + 1))) << 32) |
                                  player->getField(farsightIdx);
        const auto passenger = vehicleRoster_.passenger(playerGuid);
        on = vehicle::petActionsOnBonusBar(farsight, petGuid_, pet::petHasActions(petBarContext()),
                                           passenger && passenger->vehicleGuid == petGuid_,
                                           vehicleRoster_.seatOf(playerGuid));
    }
    const uint32_t before = getBonusActionBarOffset();
    petActionsOnBonusBar_ = on;
    // Put there anew each time (0x005ab800 with 0x005d3240): twelve slots, of
    // which each is said (0x005aae80 -> 0x005aa390). A button redraws for that
    // alone once its number is the one it had - the bonus bar keeps its last.
    for (int i = 0; on && i < 12; ++i)
        fireAddonEvent("ACTIONBAR_SLOT_CHANGED", {std::to_string(kBonusPetSlotFirst + i + 1)});
    // 0x005a83c0: the page changes back from the pet's bar.
    for (const char* event : bonusBarOffsetEvents(before, getBonusActionBarOffset())) {
        fireAddonEvent(event, {});
    }
    fireAddonEvent("PET_BAR_UPDATE", {});
}

void GameHandler::updateOverrideSpellBar() {
    auto player = getEntityManager().getEntity(playerGuid);
    const uint16_t idx = fieldIndex(UF::PLAYER_FIELD_BYTES2);
    if (!player || idx == 0xFFFF) return;
    const uint32_t id = player->getField(idx) & 0xFFFFu;
    if (id == overrideSpellsId_) return;
    overrideSpellsId_ = id;
    // OverrideSpellData: ID, Spells[10], Flags.
    std::array<uint32_t, 10> spells{};
    bool any = false;
    overrideSpellRow_.reset();
    if (id != 0) {
        auto* am = services_.assetManager;
        if (auto dbc = am && am->isInitialized() ? am->loadDBC("OverrideSpellData.dbc") : nullptr;
            dbc && dbc->isLoaded() && dbc->getFieldCount() >= 11) {
            if (const int32_t row = dbc->findRecordById(id); row >= 0) {
                OverrideSpellRow r;
                for (uint32_t i = 0; i < 10; ++i) {
                    spells[i] = dbc->getUInt32(static_cast<uint32_t>(row), 1 + i);
                    any = any || spells[i] != 0;
                }
                r.spells = spells;
                r.flags = dbc->getFieldCount() > 11 ? dbc->getUInt32(static_cast<uint32_t>(row), 11) : 0u;
                overrideSpellRow_ = r;
            }
        }
    }
    // The field's watcher (0x006d1c30, PLAYER_FIELD_BYTES2's low half)
    // starts with the cast check rescan 0x0053cf10: the bars' usability under
    // the new row (0x005aa470), the reactive spells, the forms,
    // SPELL_UPDATE_USABLE.
    castCheckRescan();
    const uint32_t before = getBonusActionBarOffset();
    if (any) {
        // 0x005ab800 with 0x005a7cf0: twelve slots from 121, the row's ten
        // and two empty.
        for (int i = 0; i < 12; ++i) {
            ActionBarSlot& slot = actionBar[kBonusPetSlotFirst + i];
            slot = ActionBarSlot{};
            const uint32_t spell = i < 10 ? spells[static_cast<size_t>(i)] : 0;
            if (spell != 0) {
                slot.type = ActionBarSlot::SPELL;
                slot.id = spell;
            }
        }
    }
    overrideBarActive_ = any;
    for (const char* event : bonusBarOffsetEvents(before, getBonusActionBarOffset())) fireAddonEvent(event, {});
    fireAddonEvent("ACTIONBAR_SLOT_CHANGED", {"0"});
}

void GameHandler::announceCompanionChange() {
    // The mount's, by its aura. A critter's COMPANION_UPDATE is the
    // UNIT_FIELD_CRITTER watcher's alone (0x006cf6c0, EntityController::
    // announceCritterChange): a critter leaves no aura.
    if (!addonEventCallback_) return;
    uint32_t active = 0;
    for (const auto& c : getCompanions(true)) {
        if (companionInEffect(c.spellId)) { active = c.spellId; break; }
    }
    if (activeMountSpell_ == active) return;
    activeMountSpell_ = active;
    addonEventCallback_("COMPANION_UPDATE", {"MOUNT"});
}

const std::vector<Companion>& GameHandler::getCompanions(bool mounts) const {
    rebuildCompanions();
    return mounts ? mountSpells_ : critterSpells_;
}
std::string GameHandler::getLfgDungeonName(uint32_t dungeonId) const {
    if (dungeonId == 0) return {};
    loadLfgDungeonDbc();
    auto it = lfgDungeonNameCache_.find(dungeonId);
    return (it != lfgDungeonNameCache_.end()) ? it->second : std::string{};
}

// ---------------------------------------------------------------------------
// Aura duration update
// ---------------------------------------------------------------------------

void GameHandler::handleUpdateAuraDuration(uint8_t slot, uint32_t durationMs) {
    if (spellHandler_) spellHandler_->handleUpdateAuraDuration(slot, durationMs);
}

// ---------------------------------------------------------------------------
// Equipment set list
// ---------------------------------------------------------------------------

// ---- Battlefield Manager (WotLK Wintergrasp / outdoor battlefields) ----

void GameHandler::respondBfMgrEntryInvite(uint32_t battleId, bool accept) {
    if (socialHandler_) socialHandler_->respondBfMgrEntryInvite(battleId, accept);
}

void GameHandler::respondBfMgrQueueInvite(uint32_t battleId, bool accept) {
    if (socialHandler_) socialHandler_->respondBfMgrQueueInvite(battleId, accept);
}

void GameHandler::silenceGroupMember(const std::string& name, uint64_t target, bool silence) {
    if (socialHandler_) socialHandler_->silenceGroupMember(name, target, silence);
}

void GameHandler::requestBfMgrQueue(uint32_t battleId) {
    if (socialHandler_) socialHandler_->requestBfMgrQueue(battleId);
}

void GameHandler::requestBfMgrExit(uint32_t battleId) {
    if (socialHandler_) socialHandler_->requestBfMgrExit(battleId);
}

// ---- WotLK Calendar ----

void GameHandler::requestCalendar() {
    if (socialHandler_) socialHandler_->requestCalendar();
}

bool GameHandler::calendarActionAllowed() const {
    return socialHandler_ && isInWorld() && !calendarActionPending_;
}

void GameHandler::setCalendarActionPending(bool pending) {
    calendarActionPending_ = pending;
    fireAddonEvent("CALENDAR_ACTION_PENDING", {eventBool(pending)});
}

uint32_t GameHandler::calendarClockMs() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto now = static_cast<uint32_t>(ms);
    return now == 0 ? 1u : now;
}

void GameHandler::calendarErrorDialog(const char* key, const char* enUS,
                                      const std::vector<std::string>& args) {
    fireAddonEvent("CALENDAR_UPDATE_ERROR", {interfaceFormat(key, enUS, args)});
    setCalendarActionPending(false);
}

bool GameHandler::calendarCanSendInvite() const {
    return !calendarActionPending_ &&
           !calendarInviteThrottled(lastCalendarInviteMs_, calendarClockMs());
}

bool GameHandler::calendarCanAddEvent() const {
    return !calendarActionPending_ &&
           !calendarAddThrottled(lastCalendarAddMs_, calendarClockMs());
}

bool GameHandler::calendarCanEditOpenEvent() const {
    if (!isCalendarEventOpen()) return false;
    const CalendarEventDetail& open = calendarEventDetail_;
    if (open.flags & calendar_flag::kAnnouncement) {
        constexpr uint32_t kGuildRightCreateEvent = 0x100000;
        return (getPlayerGuildRankRights() & kGuildRightCreateEvent) != 0;
    }
    const uint64_t ownInviteId = calendarDraftOpen_ ? 1 : calendarOwnInviteId(open, playerGuid);
    return calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid);
}

bool GameHandler::calendarIsModerator() const {
    if (!isCalendarEventOpen()) return false;
    const CalendarEventDetail& open = calendarEventDetail_;
    const uint64_t ownInviteId = calendarDraftOpen_ ? 1 : calendarOwnInviteId(open, playerGuid);
    return calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid);
}

bool GameHandler::calendarCanModerate(size_t index) {
    if (!isCalendarEventOpen()) return false;
    const CalendarEventDetail& open = calendarEventDetail_;
    if (index >= open.invitees.size()) return false;
    if ((open.flags & calendar_flag::kGuildEvent) == 0 || open.invitees[index].isGuildMember) return true;
    calendarErrorDialog("CALENDAR_ERROR_NO_MODERATOR",
                        "Invites to sign up events are not allowed to be moderators.");
    return false;
}

void GameHandler::calendarSelectInvite(size_t index) {
    if (!isCalendarEventOpen()) return;
    auto& open = calendarEventDetail_;
    if (index < open.invitees.size()) open.selectedInviteId = open.invitees[index].inviteId;
}

/// The keys 0x005f1720 sorts the invite list by that live outside the event:
/// the name cache's name and class (0x0067d770, its +0x148 through
/// ChrClasses), and the group list (0x00549670).
CalendarInviteSortKeys calendarSortKeys(const GameHandler& gh) {
    CalendarInviteSortKeys keys;
    keys.name = [&gh](uint64_t guid) { return gh.lookupName(guid); };
    keys.className = [&gh](uint64_t guid) -> std::string {
        const uint8_t cls = gh.lookupPlayerClass(guid);
        return cls == 0 ? std::string() : getClassName(static_cast<Class>(cls));
    };
    keys.inGroup = [&gh](uint64_t guid) {
        for (const auto& m : gh.getPartyData().members)
            if (m.guid == guid) return true;
        return false;
    };
    return keys;
}

void GameHandler::calendarSortOpenInvites(uint8_t criterion, bool toggle) {
    if (!isCalendarEventOpen()) return;
    calendarSortInvites(calendarEventDetail_, criterion, toggle, calendarSortKeys(*this));
    fireAddonEvent("CALENDAR_UPDATE_INVITE_LIST", {});
}

void GameHandler::calendarRespondToOpenEvent(uint8_t status) {
    // 0x005bc3e0: the player in view, nothing pending, an event open.
    if (calendarActionPending_ || !isCalendarEventOpen() || !socket ||
        !entityController_->getEntityManager().getEntity(playerGuid)) return;
    const CalendarEventDetail& open = calendarEventDetail_;
    const bool ownGuildEvent = (open.flags & calendar_flag::kGuildEvent) != 0 &&
                               open.guildId == getEntityGuildId(playerGuid);
    bool sent = false;
    if (ownGuildEvent) {
        // Only Tentative goes on, as a tentative sign-up (0x005f2530(1)).
        if (status != 8) return;
        sent = calendarSendSignUp(true);
    } else if (!calendarDraftOpen_ && (status == 1 || status == 2 || status == 8)) {
        // 0x005f23f0: CMSG_CALENDAR_EVENT_RSVP for the player's own row -
        // none on a guild event where that row is the guild's.
        for (const auto& row : open.invitees) {
            if (row.guid != playerGuid) continue;
            if ((open.flags & calendar_flag::kGuildEvent) && row.isGuildMember) break;
            network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_RSVP));
            packet.writeUInt64(open.eventId);
            packet.writeUInt64(row.inviteId);
            packet.writeUInt32(status);
            socket->send(packet);
            sent = true;
            break;
        }
    }
    if (sent) setCalendarActionPending(true);
}

bool GameHandler::calendarSendSignUp(bool tentative) {
    // 0x005f2530: not for a new event, nor one the player is listed on;
    // CMSG_CALENDAR_EVENT_SIGNUP with the event and whether tentatively.
    if (calendarDraftOpen_ || !socket) return false;
    const CalendarEventDetail& open = calendarEventDetail_;
    for (const auto& row : open.invitees)
        if (row.guid == playerGuid) return false;
    network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_SIGNUP));
    packet.writeUInt64(open.eventId);
    packet.writeUInt8(tentative ? 1 : 0);
    socket->send(packet);
    return true;
}

void GameHandler::calendarSignUpToOpenEvent() {
    // 0x005bc460: nothing pending, a guild event open.
    if (calendarActionPending_ || !isCalendarEventOpen() ||
        (calendarEventDetail_.flags & calendar_flag::kGuildEvent) == 0) return;
    if (calendarSendSignUp(false)) setCalendarActionPending(true);
}

bool GameHandler::calendarSetOpenEventFlag(uint32_t flag, bool on) {
    if (!isCalendarEventOpen()) return false;
    CalendarEventDetail& open = calendarEventDetail_;
    if (open.flags & calendar_flag::kAnnouncement) {
        constexpr uint32_t kGuildRightCreateEvent = 0x100000;
        if ((getPlayerGuildRankRights() & kGuildRightCreateEvent) == 0) return false;
    } else {
        const uint64_t ownInviteId = calendarDraftOpen_ ? 1 : calendarOwnInviteId(open, playerGuid);
        if (!calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid)) return false;
    }
    // 0x005f13b0 / 0x005f13e0.
    if (on) open.flags |= flag;
    else open.flags &= ~flag;
    return true;
}

void GameHandler::calendarRemoveOpenInvite(size_t index) {
    // 0x005b9780: nothing pending, an event open; then 0x005f2220.
    if (calendarActionPending_ || !isCalendarEventOpen()) return;
    CalendarEventDetail& open = calendarEventDetail_;
    if (index >= open.invitees.size()) return;
    const CalendarEventInvitee row = open.invitees[index];
    // Not the owner's row.
    if (row.rank == 2) {
        calendarErrorDialog("CALENDAR_DELETE_CREATOR_FAILED", "CALENDAR_DELETE_CREATOR_FAILED");
        return;
    }
    // Another's only where the player may invite.
    if (entityController_->getEntityManager().getEntity(playerGuid) && row.guid != playerGuid) {
        const uint64_t ownInviteId = calendarDraftOpen_ ? 1 : calendarOwnInviteId(open, playerGuid);
        if (!calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid)) {
            calendarErrorDialog("CALENDAR_ERROR_PERMISSIONS", "You don't have permission to do that.");
            return;
        }
    }
    if (calendarDraftOpen_) {
        // A new event's list is the client's own: the row goes at once.
        open.invitees.erase(open.invitees.begin() + static_cast<std::ptrdiff_t>(index));
        fireAddonEvent("CALENDAR_UPDATE_INVITE_LIST", {});
        return;
    }
    if (!socket) return;
    // CMSG_CALENDAR_EVENT_REMOVE_INVITE: the invitee (packed), their invite,
    // the player's own invite id (+0x28) and the event.
    network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_REMOVE_INVITE));
    packet.writePackedGuid(row.guid);
    packet.writeUInt64(row.inviteId);
    packet.writeUInt64(calendarOwnInviteId(open, playerGuid));
    packet.writeUInt64(open.eventId);
    socket->send(packet);
    setCalendarActionPending(true);
}

namespace {
/// A calendar row's flags (+0x98) and invitation, by its event: the event's
/// own where the list has it, else what the invitation says.
struct CalendarRowOf {
    uint32_t flags = 0;
    const CalendarInvite* invite = nullptr;
};
CalendarRowOf calendarRowOf(const CalendarData& cal, uint64_t eventId) {
    CalendarRowOf row;
    for (const auto& inv : cal.invites)
        if (inv.eventId == eventId) { row.invite = &inv; break; }
    bool found = false;
    for (const auto& ev : cal.events)
        if (ev.eventId == eventId) { row.flags = ev.flags; found = true; break; }
    if (!found && row.invite) row.flags = row.invite->isGuildEvent ? calendar_flag::kGuildEvent : 0x1u;
    return row;
}
}  // namespace

void GameHandler::calendarContextRemoveInvite(uint64_t eventId) {
    // 0x005bd040: only a row with flags 0x401; 0x005bc4d0: nothing pending,
    // the player in view.
    if (eventId == 0 || calendarActionPending_ || !socket ||
        !entityController_->getEntityManager().getEntity(playerGuid)) return;
    const CalendarRowOf row = calendarRowOf(getCalendarData(), eventId);
    if ((row.flags & 0x401u) == 0) return;
    // The player (packed), the row's invite id (+0xb0), 0, the event.
    network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_REMOVE_INVITE));
    packet.writePackedGuid(playerGuid);
    packet.writeUInt64(row.invite ? row.invite->inviteId : 0);
    packet.writeUInt64(0);
    packet.writeUInt64(eventId);
    socket->send(packet);
    setCalendarActionPending(true);
}

void GameHandler::calendarContextSignUp(uint64_t eventId, uint8_t tentative) {
    // 0x005bd130: only a guild event; 0x005bc5e0: nothing pending, and the
    // row's status (+0xa8) 7, not signed up; the player in view.
    if (eventId == 0 || calendarActionPending_ || !socket ||
        !entityController_->getEntityManager().getEntity(playerGuid)) return;
    const CalendarRowOf row = calendarRowOf(getCalendarData(), eventId);
    if ((row.flags & calendar_flag::kGuildEvent) == 0) return;
    constexpr uint8_t kNotSignedUp = 7;
    if (row.invite && row.invite->status != kNotSignedUp) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_SIGNUP));
    packet.writeUInt64(eventId);
    packet.writeUInt8(tentative);
    socket->send(packet);
    setCalendarActionPending(true);
}

bool GameHandler::reportedBeforeOrNote(uint64_t guid) {
    if (std::find(complainedGuids_.begin(), complainedGuids_.end(), guid) !=
        complainedGuids_.end())
        return true;
    complainedGuids_.push_front(guid);
    if (complainedGuids_.size() > 32) complainedGuids_.pop_back();
    return false;
}

namespace {
/// Who a calendar row says sent it (the record's +0xb8, 0x005c29c0): the
/// invite's sender where the row has an invite, else the event's maker.
uint64_t calendarRowSenderOf(const CalendarData& cal, const CalendarEvent& ev) {
    for (const auto& inv : cal.invites)
        if (inv.eventId == ev.eventId) return inv.creatorGuid;
    return ev.creatorGuid;
}
}  // namespace

uint64_t GameHandler::calendarRowSender(uint64_t eventId) const {
    for (const auto& ev : calendarData_.events)
        if (ev.eventId == eventId) return calendarRowSenderOf(calendarData_, ev);
    return 0;
}

const std::string& GameHandler::calendarListName(uint64_t guid) {
    const std::string& known = lookupName(guid);
    if (known.empty() && guid != 0) {
        calendarListNamesAwaited_.insert(guid);
        queryPlayerName(guid);
    }
    return known;
}

bool GameHandler::calendarCanComplain(uint64_t eventId) const {
    // 0x005bc9d0: the row's sender (+0xb8) - who invited the player, not
    // necessarily the event's maker - is not the player and not ignored.
    if (calendarActionPending_ || complaintSystemStatus_ == 0) return false;
    if (!entityController_->getEntityManager().getEntity(playerGuid)) return false;
    for (const auto& ev : calendarData_.events) {
        if (ev.eventId != eventId) continue;
        const uint64_t sender = calendarRowSenderOf(calendarData_, ev);
        return (ev.flags & 0x6cc) == 0 && sender != playerGuid && ignoreListGuids_.count(sender) == 0;
    }
    return false;
}

void GameHandler::calendarComplain(uint64_t eventId) {
    if (!calendarCanComplain(eventId) || !socket) return;
    const CalendarEvent* event = nullptr;
    for (const auto& ev : calendarData_.events)
        if (ev.eventId == eventId) event = &ev;
    if (!event) return;
    uint64_t ownInviteId = 0;
    for (const auto& invite : calendarData_.invites)
        if (invite.eventId == eventId) ownInviteId = invite.inviteId;
    // 0x005bca50: the one complained about is the row's sender (+0xb8).
    const uint64_t sender = calendarRowSenderOf(calendarData_, *event);
    if (!reportedBeforeOrNote(sender)) {
        // CMSG_CALENDAR_COMPLAIN: the sender, the event, the player's invite.
        network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_COMPLAIN));
        packet.writeUInt64(sender);
        packet.writeUInt64(eventId);
        packet.writeUInt64(ownInviteId);
        socket->send(packet);
    } else {
        // Already reported: said so in the calendar's dialog (0x005b9960,
        // which also says CALENDAR_ACTION_PENDING false), and the player's
        // own invitation is taken off the event.
        calendarErrorDialog("COMPLAINT_ADDED", "Complaint Registered.");
        network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_REMOVE_INVITE));
        packet.writePackedGuid(playerGuid);
        packet.writeUInt64(ownInviteId);
        packet.writeUInt64(0);
        packet.writeUInt64(eventId);
        socket->send(packet);
    }
    setCalendarActionPending(true);
}

bool GameHandler::calendarOpenEventHasPendingInvite() const {
    if (!isCalendarEventOpen()) return false;
    const uint64_t eventId = calendarEventDetail_.eventId;
    for (const auto& p : calendarData_.pendingInvites)
        if (p.eventId == eventId) return true;
    return false;
}

std::vector<GameHandler::CalendarEventTexture> GameHandler::calendarEventTextures(int eventType) const {
    // Interface type 1 is a raid, LFGDungeons TypeID 2; type 2 a dungeon, 1.
    std::vector<CalendarEventTexture> out;
    if (eventType != 1 && eventType != 2) return out;
    const uint32_t typeId = eventType == 1 ? 2u : 1u;
    loadLfgDungeonDbc();
    const int32_t faction = isPlayerAlliance() ? 1 : 0;
    std::vector<const LfgDungeon*> rows;
    for (const auto& d : lfgDungeons_)
        if (d.typeId == typeId && (d.faction < 0 || d.faction == faction)) rows.push_back(&d);
    // 0x005b8e50: the newer expansion first, then the name without case.
    std::stable_sort(rows.begin(), rows.end(), [](const LfgDungeon* a, const LfgDungeon* b) {
        if (a->expansion != b->expansion) return a->expansion > b->expansion;
        return calendarCompareCaseless(a->name, b->name) < 0;
    });
    out.reserve(rows.size());
    for (const LfgDungeon* d : rows) {
        CalendarEventTexture t;
        t.dungeonId = d->id;
        t.name = d->name;
        t.texture = d->texture;
        t.expansion = d->expansion;
        if (eventType == 1) t.difficulty = savedInstanceDifficultyName(d->mapId, d->difficulty);
        out.push_back(std::move(t));
    }
    return out;
}

void GameHandler::openCalendarRow(const CalendarOpenRow& row, const char* type) {
    if (calendarActionPending_) return;
    calendarOpenRow_ = row;
    fireAddonEvent("CALENDAR_OPEN_EVENT", {type});
}

bool GameHandler::openCalendarNewEvent(CalendarNewKind kind) {
    if (!isInWorld() || !entityController_->getEntityManager().getEntity(playerGuid)) return false;
    if (kind != CalendarNewKind::Player && getEntityGuildId(playerGuid) == 0) {
        calendarErrorDialog("ERR_GUILD_PLAYER_NOT_IN_GUILD", "You are not in a guild.");
        return false;
    }
    // The old open event goes (0x005f2b70, delete) and the new one takes its
    // place, listing the player unless it is an announcement.
    calendarEventDetail_ = calendarNewEvent(kind, playerGuid,
                                            static_cast<uint8_t>(serverPlayerLevel_));
    calendarDraftOpen_ = true;
    calendarOpenRow_ = {};
    if (kind == CalendarNewKind::Player)
        fireAddonEvent("CALENDAR_UPDATE_INVITE_LIST", {"1"});
    return true;
}

std::optional<WowDate> GameHandler::getGameDate() const {
    if (!gameDateSet_) return std::nullopt;
    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - gameTimeSetAt_).count();
    const double minutes = std::max(0.0, elapsed) * static_cast<double>(clampGameTimeSpeed(timeSpeed_));
    return addMinutes(*gameDateSet_, static_cast<int64_t>(minutes));
}

int64_t GameHandler::holidayZoneShift() const {
    // 0x0076cba0: nothing while the clock's zone (+0x1c) is 0; the shift is
    // worked out the first time and kept for the run (DAT_00cac11c): the
    // zone's hours, less mktime(gmtime(now)), plus now - so the zone plus the
    // machine's own offset from UTC.
    if (realmZoneHours_ == 0) return 0;
    static int64_t shift = 0;
    if (shift == 0) {
        const std::time_t now = std::time(nullptr);
        std::tm utc = core::utcTime(now);
        shift = static_cast<int64_t>(realmZoneHours_) * 3600 - static_cast<int64_t>(std::mktime(&utc)) +
                static_cast<int64_t>(now);
    }
    return shift;
}

// Each request below is one the client sends only while no other is pending,
// and marks pending once sent (0x005b7e20 and the setters beside it); the
// server's answer, or its error, clears it (0x005c3fe0, 0x005b9960).

void GameHandler::calendarEventInvite(const std::string& name) {
    // 0x005bc360: nothing while a request is out or with no event open, and
    // nothing, silently, unless the player may invite to it (0x005f1b30).
    if (!calendarActionAllowed() || !isCalendarEventOpen()) return;
    const bool draft = calendarDraftOpen_;
    const CalendarEventDetail& open = calendarEventDetail_;
    const uint64_t ownInviteId = draft ? 1 : calendarOwnInviteId(open, playerGuid);
    if (!calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid)) return;
    // Within two seconds of the last invitation, the error dialog instead
    // (CALENDAR_ERROR_INVITE_THROTTLED); one sent restarts the wait. The
    // setting at 0x00bd09ac that would lift it is never registered in this
    // build, so it always holds.
    if (calendarInviteThrottled(lastCalendarInviteMs_, calendarClockMs())) {
        calendarErrorDialog("CALENDAR_ERROR_INVITE_THROTTLED",
                            "The number of invites that can be sent is limited, please wait to send another invite.");
        return;
    }
    // 0x005f2070, on the open event: none to a guild announcement, none past
    // a hundred, none to a name already on the list - the name normalised and
    // cut to what its 0x30-byte buffer holds, against each invitee whose name is known.
    // A new event's list is its maker and whoever has been pre-invited since
    // (0x005f2a20, 0x005f32b0).
    const uint32_t flags = open.flags;
    if (flags & calendar_flag::kAnnouncement) {
        calendarErrorDialog("CALENDAR_ERROR_INVITES_DISABLED", "Invites are disabled for this event.");
        return;
    }
    if (open.invitees.size() >= 100) {
        calendarErrorDialog("CALENDAR_ERROR_INVITES_EXCEEDED",
                            "You cannot invite more than %d players to this event.", {"100"});
        return;
    }
    // 0x007e2040: the name as the client writes it - first letter upper
    // case, the rest lower case - is what is checked, shown and sent.
    const std::string who = calendarInviteName(name);
    bool already = false;
    for (const auto& inv : open.invitees) {
        const std::string known = lookupName(inv.guid);
        if (!known.empty() && known == who) { already = true; break; }
    }
    if (already) {
        calendarErrorDialog("CALENDAR_ERROR_ALREADY_INVITED_TO_EVENT_S", "%s has already been invited.", {who});
        return;
    }
    // Its own permission check (CALENDAR_ERROR_PERMISSIONS) is the one passed
    // above. The open event's id, its own invite id, the name, whether it is
    // yet to be made (+0x500) and whether it is the guild's (0x400).
    socialHandler_->inviteToCalendarEvent(draft ? 0 : open.eventId, ownInviteId, who, draft,
                                          (flags & calendar_flag::kGuildEvent) != 0);
    lastCalendarInviteMs_ = calendarClockMs();
    setCalendarActionPending(true);
}

// Whether the open event takes a mass invitation (0x005bc160, 0x005bc240): a
// new one, neither a guild announcement nor a guild event (+0x500, 0x440).
bool GameHandler::calendarTakesMassInvite() const {
    return calendarDraftOpen_ &&
           (calendarEventDetail_.flags & (calendar_flag::kAnnouncement | calendar_flag::kGuildEvent)) == 0;
}

// 0x005bc160: not in a guild is said; otherwise the new event's guild filter.
void GameHandler::massInviteGuildToCalendarEvent(uint32_t minLevel,
                                                 uint32_t maxLevel,
                                                 uint32_t minRank) {
    if (!calendarActionAllowed() || !entityController_->getEntityManager().getEntity(playerGuid)) return;
    if (getEntityGuildId(playerGuid) == 0) {
        calendarErrorDialog("ERR_GUILD_PLAYER_NOT_IN_GUILD", "You are not in a guild.");
        return;
    }
    if (!calendarTakesMassInvite()) return;
    socialHandler_->massInviteGuildToCalendarEvent(minLevel, maxLevel, minRank);
    setCalendarActionPending(true);
}

// CalendarMassInviteArenaTeam(index) (0x005bce60 -> 0x005bc240): the team id
// of arena team 0-2 (PLAYER_FIELD_ARENA_TEAM_INFO_1_1, seven fields each) as
// CMSG_CALENDAR_ARENA_TEAM, onto a new event; nothing for a slot with no team.
void GameHandler::massInviteArenaTeamToCalendarEvent(uint32_t teamIndex) {
    if (!calendarActionAllowed() || teamIndex >= 3) return;
    auto player = entityController_->getEntityManager().getEntity(playerGuid);
    const uint16_t base = fieldIndex(UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1);
    if (!player || base == 0xFFFF) return;
    const uint32_t teamId = player->getField(static_cast<uint16_t>(base + teamIndex * 7));
    if (teamId == 0 || !calendarTakesMassInvite()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_CALENDAR_ARENA_TEAM));
    packet.writeUInt32(teamId);
    socket->send(packet);
    setCalendarActionPending(true);
}

void GameHandler::updateCalendarEvent(uint64_t eventId, uint64_t inviteId,
                                      const CalendarEventDraft& draft) {
    if (!calendarActionAllowed()) return;
    socialHandler_->updateCalendarEvent(eventId, inviteId, draft);
    setCalendarActionPending(true);
}

void GameHandler::removeOpenCalendarEvent() {
    // 0x005b96a0: nothing pending, an event open and not a new one (+0x500).
    if (!calendarActionAllowed() || !isCalendarEventOpen() || calendarDraftOpen_) return;
    const CalendarEventDetail& open = calendarEventDetail_;
    if (!calendarCanEditOpenEvent()) {
        // 0x005f23b0: the player's own row of the list, removed as
        // CalendarEventRemoveInvite removes one (0x005f2220).
        for (size_t i = 0; i < open.invitees.size(); ++i) {
            if (playerGuid != 0 && open.invitees[i].guid == playerGuid) {
                calendarRemoveOpenInvite(i);
                return;
            }
        }
        return;
    }
    // 0x005f1e30: only one who may invite to it (0x005f1b30).
    const uint64_t ownInviteId = calendarOwnInviteId(open, playerGuid);
    if (!calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid)) {
        calendarErrorDialog("CALENDAR_ERROR_PERMISSIONS", "You don't have permission to do that.");
        return;
    }
    const bool guild = (open.flags & (calendar_flag::kAnnouncement | calendar_flag::kGuildEvent)) != 0;
    socialHandler_->removeCalendarEvent(open.eventId, ownInviteId, guild ? 1u : 0u, true);
    setCalendarActionPending(true);
}

void GameHandler::removeCalendarEventRow(uint64_t eventId, uint64_t inviteId, uint32_t flags) {
    if (!calendarActionAllowed() || !entityController_->getEntityManager().getEntity(playerGuid)) return;
    socialHandler_->removeCalendarEvent(eventId, inviteId, flags, false);
    setCalendarActionPending(true);
}

void GameHandler::calendarSetOpenInviteStatus(int index, int status) {
    // 0x005b7d60: an event open that the player may edit (a guild
    // announcement by the rank's 0x100000 right, else 0x005f1b30), and a new
    // one or no request pending. It marks nothing pending itself.
    if (!calendarCanEditOpenEvent()) return;
    if (!calendarDraftOpen_ && calendarActionPending_) return;
    CalendarEventDetail& open = calendarEventDetail_;
    // 0x005f26f0: the player may invite (0x005f1b30), a row of the list, a
    // status below 9 other than 0, 6 and 7 - on a guild event (0x400) not 1
    // or 2 either - and not the row's own (+0x15).
    const uint64_t ownInviteId = calendarDraftOpen_ ? 1 : calendarOwnInviteId(open, playerGuid);
    if (!calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid)) return;
    if (index < 0 || static_cast<size_t>(index) >= open.invitees.size()) return;
    const auto wire = static_cast<uint32_t>(status);
    if (wire >= 9 || wire == 0 || wire == 6 || wire == 7) return;
    if ((open.flags & calendar_flag::kGuildEvent) != 0 && (wire == 1 || wire == 2)) return;
    CalendarEventInvitee& row = open.invitees[static_cast<size_t>(index)];
    if (wire == row.status) return;
    // 0x005f2750: a new event's list is the client's own - the row changes
    // and the list is redrawn; else the realm is asked, with the invite id
    // the event keeps for the player (+0x28).
    if (calendarDraftOpen_) {
        row.status = static_cast<uint8_t>(wire);
        fireAddonEvent("CALENDAR_UPDATE_INVITE_LIST", {});
        return;
    }
    if (!socialHandler_ || !isInWorld()) return;
    socialHandler_->setCalendarInviteStatus(row.guid, open.eventId, row.inviteId, ownInviteId, wire);
}

void GameHandler::calendarSetOpenInviteModerator(int index, int rank) {
    // 0x005b7dc0: the same gate as the status.
    if (!calendarCanEditOpenEvent()) return;
    if (!calendarDraftOpen_ && calendarActionPending_) return;
    CalendarEventDetail& open = calendarEventDetail_;
    // 0x005f2860: one who may not invite is told so.
    const uint64_t ownInviteId = calendarDraftOpen_ ? 1 : calendarOwnInviteId(open, playerGuid);
    if (!calendarMayInvite(ownInviteId, open.creatorGuid, playerGuid)) {
        calendarErrorDialog("CALENDAR_ERROR_PERMISSIONS", "You do not have permission to do that.");
        return;
    }
    // A row of the list, a rank below 2, one that may be a moderator
    // (0x005f16e0, CALENDAR_ERROR_NO_MODERATOR), and not the row's own (+0x16).
    if (index < 0 || static_cast<size_t>(index) >= open.invitees.size() || rank >= 2) return;
    if (!calendarCanModerate(static_cast<size_t>(index))) return;
    CalendarEventInvitee& row = open.invitees[static_cast<size_t>(index)];
    if (static_cast<uint8_t>(rank) == row.rank) return;
    if (calendarDraftOpen_) {
        row.rank = static_cast<uint8_t>(rank);
        fireAddonEvent("CALENDAR_UPDATE_INVITE_LIST", {});
        return;
    }
    if (!socialHandler_ || !isInWorld()) return;
    socialHandler_->setCalendarInviteModerator(row.guid, open.eventId, row.inviteId, ownInviteId,
                                               static_cast<uint32_t>(rank));
}

void GameHandler::requestCalendarEvent(uint64_t eventId) {
    if (!calendarActionAllowed()) return;
    socialHandler_->requestCalendarEvent(eventId);
    setCalendarActionPending(true);
}

void GameHandler::createCalendarEvent(const CalendarEventDraft& draft) {
    // CalendarAddEvent (0x005bcc70) asks the taint check first
    // (0x005191c0(0x13)), which its binding does before calling here; the
    // setting at 0x00bd09ac that would skip the throttle below is never
    // registered in this build. Then 0x005bbd60:
    // nothing while a request is out; with no event open, the error dialog,
    // CALENDAR_ERROR_INTERNAL; within five seconds of the last event added,
    // CALENDAR_ERROR_EVENT_THROTTLED. Only a new event is sent (0x005f1b90
    // returns on +0x500 clear), and sending it restarts the wait.
    if (!calendarActionAllowed()) return;
    if (!isCalendarEventOpen()) {
        calendarErrorDialog("CALENDAR_ERROR_INTERNAL", "Internal calendar error.");
        return;
    }
    if (calendarAddThrottled(lastCalendarAddMs_, calendarClockMs())) {
        calendarErrorDialog("CALENDAR_ERROR_EVENT_THROTTLED",
                            "The number of events that can be created is limited, please wait to create another event.");
        return;
    }
    // 0x005b7c00 on the event's date: one that may not be added sends
    // nothing and says nothing. An unset date passes here (its fields are
    // -1 and every comparison skips them) and is refused below.
    const std::optional<WowDate> now = getGameDate();
    if (draft.hasDate && !calendarDateAddable(draft.eventTime, now ? &*now : nullptr)) return;
    if (!calendarDraftOpen_) return;
    // 0x005f1b90's checks, in its order.
    const CalendarEventDetail& open = calendarEventDetail_;
    if (draft.title.empty()) {
        calendarErrorDialog("CALENDAR_ERROR_NEEDS_TITLE", "Enter a title.");
        return;
    }
    if ((open.flags & (calendar_flag::kAnnouncement | calendar_flag::kGuildEvent)) == 0) {
        // The player's own: a size of none is sent nowhere, silently; past a
        // hundred is too many.
        if (draft.maxInvites == 0) return;
        if (draft.maxInvites > 100) {
            calendarErrorDialog("CALENDAR_ERROR_INVITES_EXCEEDED",
                                "You cannot invite more than %d players to this event.", {"100"});
            return;
        }
    } else if (entityController_->getEntityManager().getEntity(playerGuid) &&
               getEntityGuildId(playerGuid) == 0) {
        calendarErrorDialog("ERR_GUILD_PLAYER_NOT_IN_GUILD", "You are not in a guild.");
        return;
    }
    if (!draft.hasTime) {
        calendarErrorDialog("CALENDAR_ERROR_INVALID_TIME", "Enter a valid time.");
        return;
    }
    if (!draft.hasDate) {
        calendarErrorDialog("CALENDAR_ERROR_INVALID_DATE", "Enter a valid date.");
        return;
    }
    if (calendarTimePassed(draft.eventTime, now ? &*now : nullptr)) {
        calendarErrorDialog("CALENDAR_ERROR_EVENT_TIME_PASSED", "The time for this event has already passed.");
        return;
    }
    socialHandler_->createCalendarEvent(draft, open.flags, open.invitees);
    lastCalendarAddMs_ = calendarClockMs();
    setCalendarActionPending(true);
}

void GameHandler::calendarCopyEvent(uint64_t eventId) {
    const CalendarEvent* ev = nullptr;
    for (const auto& e : calendarData_.events)
        if (e.eventId == eventId) { ev = &e; break; }
    if (!ev) return;
    const CalendarInvite* inv = nullptr;
    for (const auto& i : calendarData_.invites)
        if (i.eventId == eventId) { inv = &i; break; }
    // The row's 0x9c bits 4 (made by the player) and 2 (a moderator's or
    // owner's invite) for the player's own; the rank's right to make guild
    // events for the guild's (0x005cbca0).
    constexpr uint32_t kGuildRightCreateEvent = 0x100000;
    const bool may = (ev->flags & (calendar_flag::kAnnouncement | calendar_flag::kGuildEvent))
        ? (getPlayerGuildRankRights() & kGuildRightCreateEvent) != 0
        : (ev->creatorGuid != 0 && ev->creatorGuid == playerGuid) || (inv && inv->rank != 0);
    if (!may) {
        calendarErrorDialog("CALENDAR_ERROR_PERMISSIONS", "You do not have permission to do that.");
        return;
    }
    calendarClipboard_ = {ev->eventId, inv ? inv->inviteId : 0, ev->eventTime};
}

void GameHandler::calendarPasteEvent(int month, int year, int day, int numDays) {
    if (calendarActionPending_ || calendarClipboard_.eventId == 0) return;
    // The add throttle; the setting at 0x00bd09ac that would lift it is never
    // registered in this build.
    if (calendarAddThrottled(lastCalendarAddMs_, calendarClockMs())) {
        calendarErrorDialog("CALENDAR_ERROR_EVENT_THROTTLED",
                            "The number of events that can be created is limited, please wait to create another event.");
        return;
    }
    if (day < 1 || day > numDays) return;
    // The copied event's hour on the day given, its weekday worked out again.
    WowDate when = calendarClipboard_.time;
    when.day = day;
    when.month = month;
    when.yearSince2000 = year - 2000;
    when = addMinutes(when, 0);
    const std::optional<WowDate> now = getGameDate();
    if (!calendarDateAddable(when, now ? &*now : nullptr)) return;
    if (!socialHandler_ || !isInWorld()) return;
    socialHandler_->copyCalendarEvent(calendarClipboard_.eventId, calendarClipboard_.inviteId,
                                      packWowPackedTime(when));
    lastCalendarAddMs_ = calendarClockMs();
    setCalendarActionPending(true);
}

void GameHandler::respondToCalendarInvite(uint64_t eventId, uint64_t inviteId,
                                          uint32_t status) {
    if (!calendarActionAllowed()) return;
    socialHandler_->respondToCalendarInvite(eventId, inviteId, status);
    setCalendarActionPending(true);
}

// ============================================================
// Delegating getters - SocialHandler owns the canonical state
// ============================================================

int64_t GameHandler::playedTimeNow() const {
    return socialHandler_ ? socialHandler_->playedTimeNow() : -1;
}

uint32_t GameHandler::getTotalTimePlayed() const {
    return socialHandler_ ? socialHandler_->getTotalTimePlayed() : 0;
}

uint32_t GameHandler::getLevelTimePlayed() const {
    return socialHandler_ ? socialHandler_->getLevelTimePlayed() : 0;
}

const std::vector<GameHandler::WhoEntry>& GameHandler::getWhoResults() const {
    if (socialHandler_) return socialHandler_->getWhoResults();
    static const std::vector<WhoEntry> empty;
    return empty;
}

bool GameHandler::isInGroup() const {
    return socialHandler_ ? socialHandler_->isInGroup() : !partyData.isEmpty();
}

uint64_t GameHandler::realGroupLeader() const {
    return socialHandler_ ? socialHandler_->realGroup().leader : 0;
}
uint32_t GameHandler::realGroupPartyCount() const {
    return socialHandler_ ? socialHandler_->realGroup().partyCount : 0;
}
uint32_t GameHandler::realGroupRaidCount() const {
    return socialHandler_ ? socialHandler_->realGroup().raidCount : 0;
}

const GroupListData& GameHandler::getPartyData() const {
    if (socialHandler_) return socialHandler_->getPartyData();
    return partyData;
}

uint32_t GameHandler::getWhoOnlineCount() const {
    return socialHandler_ ? socialHandler_->getWhoOnlineCount() : 0;
}

void GameHandler::setWhoToUI(bool toUI) {
    if (socialHandler_) socialHandler_->setWhoToUI(toUI);
}

std::string GameHandler::getWhoRaceName(uint32_t raceId) const {
    return socialHandler_ ? socialHandler_->getWhoRaceName(raceId) : std::string{};
}

std::string GameHandler::getWhoClassName(uint32_t classId) const {
    return socialHandler_ ? socialHandler_->getWhoClassName(classId) : std::string{};
}

const std::array<GameHandler::BgQueueSlot, 3>& GameHandler::getBgQueues() const {
    if (socialHandler_) return socialHandler_->getBgQueues();
    static const std::array<BgQueueSlot, 3> empty{};
    return empty;
}

int32_t GameHandler::battlefieldPortExpirationSec(size_t slot) const {
    return socialHandler_ ? socialHandler_->battlefieldPortExpirationSec(slot) : 0;
}

int64_t GameHandler::battlefieldInstanceExpirationMs() const {
    return socialHandler_ ? socialHandler_->battlefieldInstanceExpirationMs() : 0;
}

int64_t GameHandler::battlefieldInstanceRunTimeMs() const {
    return socialHandler_ ? socialHandler_->battlefieldInstanceRunTimeMs() : 0;
}

const std::vector<GameHandler::AvailableBgInfo>& GameHandler::getAvailableBgs() const {
    if (socialHandler_) return socialHandler_->getAvailableBgs();
    static const std::vector<AvailableBgInfo> empty;
    return empty;
}

const GameHandler::BgScoreboardData* GameHandler::getBgScoreboard() const {
    return socialHandler_ ? socialHandler_->getBgScoreboard() : nullptr;
}

int& GameHandler::battlefieldScoreFactionRef() {
    static int none = -1;
    return socialHandler_ ? socialHandler_->battlefieldScoreFactionRef() : none;
}

uint32_t& GameHandler::selectedBattlefieldRef() {
    static uint32_t none = 0;
    return socialHandler_ ? socialHandler_->selectedBattlefieldRef() : (none = 0);
}

void GameHandler::clearBattlefieldScore() {
    if (socialHandler_) socialHandler_->clearBattlefieldScore();
}

const std::vector<GameHandler::BgPlayerPosition>& GameHandler::getBgPlayerPositions() const {
    if (socialHandler_) return socialHandler_->getBgPlayerPositions();
    static const std::vector<BgPlayerPosition> empty;
    return empty;
}

bool GameHandler::isLoggingOut() const {
    return socialHandler_ ? socialHandler_->isLoggingOut() : false;
}

float GameHandler::getLogoutCountdown() const {
    return socialHandler_ ? socialHandler_->getLogoutCountdown() : 0.0f;
}

bool GameHandler::isInGuild() const {
    if (socialHandler_) return socialHandler_->isInGuild();
    const Character* ch = getActiveCharacter();
    return ch && ch->hasGuild();
}

bool GameHandler::hasPendingGroupInvite() const {
    return socialHandler_ ? socialHandler_->hasPendingGroupInvite() : pendingGroupInvite;
}
const std::string& GameHandler::getPendingInviterName() const {
    if (socialHandler_) return socialHandler_->getPendingInviterName();
    return pendingInviterName;
}

const std::string& GameHandler::getGuildName() const {
    if (socialHandler_) return socialHandler_->getGuildName();
    static const std::string empty;
    return empty;
}

const GuildRosterData& GameHandler::getGuildRoster() const {
    if (socialHandler_) return socialHandler_->getGuildRoster();
    static const GuildRosterData empty;
    return empty;
}

void GameHandler::forEachGuildCompletionName(
    const std::function<void(const std::string&, uint64_t, bool)>& fn) const {
    if (!socialHandler_) return;
    for (const auto& [name, c] : socialHandler_->guildCompletionNames()) fn(name, c.guid, c.online);
}

bool GameHandler::hasGuildRoster() const {
    return socialHandler_ ? socialHandler_->hasGuildRoster() : false;
}

const std::vector<std::string>& GameHandler::getGuildRankNames() const {
    if (socialHandler_) return socialHandler_->getGuildRankNames();
    static const std::vector<std::string> empty;
    return empty;
}

bool GameHandler::hasPendingGuildInvite() const {
    return socialHandler_ ? socialHandler_->hasPendingGuildInvite() : false;
}

const std::string& GameHandler::getPendingGuildInviterName() const {
    if (socialHandler_) return socialHandler_->getPendingGuildInviterName();
    static const std::string empty;
    return empty;
}

const std::string& GameHandler::getPendingGuildInviteGuildName() const {
    if (socialHandler_) return socialHandler_->getPendingGuildInviteGuildName();
    static const std::string empty;
    return empty;
}

const GuildInfoData& GameHandler::getGuildInfoData() const {
    if (socialHandler_) return socialHandler_->getGuildInfoData();
    static const GuildInfoData empty;
    return empty;
}

const GuildQueryResponseData& GameHandler::getGuildQueryData() const {
    if (socialHandler_) return socialHandler_->getGuildQueryData();
    static const GuildQueryResponseData empty;
    return empty;
}

bool GameHandler::hasGuildInfoData() const {
    return socialHandler_ ? socialHandler_->hasGuildInfoData() : false;
}

bool GameHandler::hasPetitionShowlist() const {
    return socialHandler_ ? socialHandler_->hasPetitionShowlist() : false;
}

void GameHandler::clearPetitionDialog() {
    if (socialHandler_) socialHandler_->clearPetitionDialog();
}

void GameHandler::sortArenaTeamRosters(const std::string& key) {
    if (socialHandler_) socialHandler_->sortArenaTeamRosters(key);
}

const ArenaTeamRoster* GameHandler::getArenaTeamRoster(uint32_t teamId) const {
    return socialHandler_ ? socialHandler_->getArenaTeamRoster(teamId) : nullptr;
}

bool GameHandler::arenaRosterShowOffline() const {
    return !socialHandler_ || socialHandler_->arenaRosterShowOffline();
}

void GameHandler::announceArena(const std::vector<arena::OpponentUpdate>& updates) {
    for (const auto& u : updates) fireAddonEvent("ARENA_OPPONENT_UPDATE", {u.unit, u.state});
}

void GameHandler::noteArenaUnitSeen(const Entity& entity) {
    // DAT_00bea570 == 4: an arena's map.
    if (currentMapInstanceType() != 4 || entity.getGuid() == playerGuid) return;
    if (entity.getType() == ObjectType::PLAYER) {
        // PLAYER_BYTES_3's last byte, the arena faction, not the player's own
        // (0xbea54a, from SMSG_BATTLEFIELD_STATUS).
        const uint16_t idx = fieldIndex(UF::PLAYER_BYTES_3);
        const uint8_t faction = idx != 0xFFFF ? static_cast<uint8_t>(entity.getField(idx) >> 24) : 0;
        if (faction != battlefieldArenaFaction()) announceArena(arenaRoster_.opponentSeen(entity.getGuid(), true));
        return;
    }
    if (!entity.isUnit()) return;
    const uint16_t petIdx = fieldIndex(UF::UNIT_FIELD_PETNUMBER);
    if (petIdx == 0xFFFF || entity.getField(petIdx) == 0 || !getEntityManager().getEntity(playerGuid)) return;
    // The player regards it as hostile or worse (0x007251c0 below 2).
    if (playerReactionTo(static_cast<const Unit&>(entity)) - 1 >= 2) return;
    const auto guidAt = [&entity](UF low) {
        const uint16_t i = fieldIndex(low);
        return i == 0xFFFF ? 0ull
                           : (entity.getField(i) | (static_cast<uint64_t>(entity.getField(static_cast<uint16_t>(i + 1))) << 32));
    };
    const uint64_t charmedBy = guidAt(UF::UNIT_FIELD_CHARMEDBY);
    const uint64_t owner = charmedBy != 0 ? charmedBy : guidAt(UF::UNIT_FIELD_CREATEDBY);
    announceArena(arenaRoster_.petSeen(entity.getGuid(), owner, true));
}

void GameHandler::noteArenaUnitDestroyed(uint64_t guid) {
    if (currentMapInstanceType() != 4) return;
    // An opponent's pet is what it has charmed, else what it has summoned.
    const auto petOf = [this](uint64_t opponent) -> uint64_t {
        const auto e = getEntityManager().getEntity(opponent);
        if (!e) return 0;
        const auto at = [&e](UF low) {
            const uint16_t i = fieldIndex(low);
            return i == 0xFFFF ? 0ull
                               : (e->getField(i) | (static_cast<uint64_t>(e->getField(static_cast<uint16_t>(i + 1))) << 32));
        };
        const uint64_t charm = at(UF::UNIT_FIELD_CHARM);
        return charm != 0 ? charm : at(UF::UNIT_FIELD_SUMMON);
    };
    announceArena(arenaRoster_.destroyed(guid, petOf));
}

uint8_t GameHandler::battlefieldArenaFaction() const {
    return socialHandler_ ? socialHandler_->battlefieldArenaFaction() : 0;
}

uint32_t GameHandler::battlefieldMapId() const {
    return socialHandler_ ? socialHandler_->battlefieldMapId() : 0;
}

uint64_t GameHandler::battlemasterGuid() const {
    return socialHandler_ ? socialHandler_->battlemasterGuid() : 0;
}

void GameHandler::clearBattlemasterGuid() {
    if (socialHandler_) socialHandler_->clearBattlemasterGuid();
}

void GameHandler::setArenaRosterShowOffline(bool show) {
    if (socialHandler_) socialHandler_->setArenaRosterShowOffline(show);
}

void GameHandler::requestItemRefundInfo(uint64_t itemGuid) {
    // 0x007089e0: asked once per item (the item's flag 0x4), CMSG_ITEM_REFUND_INFO(guid).
    if (itemGuid == 0) return;
    if (getState() != WorldState::IN_WORLD || !getSocket()) return;
    if (!itemRefundAsked_.insert(itemGuid).second) return;   // asked already
    network::Packet packet(wireOpcode(Opcode::CMSG_ITEM_REFUND_INFO));
    packet.writeUInt64(itemGuid);
    getSocket()->send(packet);
}

void GameHandler::noteItemObjectCreated(uint64_t itemGuid, uint32_t entry, uint64_t ownerGuid) {
    // 0x0070aa40: only once the world is entered (DAT_00bd0792, set by
    // 0x00528010) and only for an item the active player owns.
    if (!worldEntryListRun_) return;
    if (itemGuid == 0 || entry == 0 || ownerGuid != getPlayerGuid()) return;
    const auto it = itemInfoCache_.find(entry);
    if (it == itemInfoCache_.end()) {
        refundCheckAwaitingTemplate_[entry].push_back(itemGuid);
        return;
    }
    // 0x0070aa40 -> 0x005e1250: an item a quest of the log wants.
    if (questHandler_) questHandler_->questItemMoved(entry);
    // ItemTemplate Flags 0x1000, refundable: CMSG_ITEM_REFUND_INFO (0x007089e0),
    // which asks only once per item.
    constexpr uint32_t kItemFlagRefundable = 0x1000u;
    if ((it->second.itemFlags & kItemFlagRefundable) != 0 && !itemRefundInfo_.count(itemGuid))
        requestItemRefundInfo(itemGuid);
    // Row 93: 0x0070aa40 ends with UNIT_INVENTORY_CHANGED for every token of
    // the item's owner (ITEM_FIELD_OWNER -> 0x0060bf10), wherever the item
    // lies - a looted or bought item in a bag says it too, not only a worn
    // one. 12340 raises it for any owner; the realm makes item objects only
    // for the player's own items, the one owner this is reached for.
    for (const auto& token : unitTokensForGuid(ownerGuid))
        fireAddonEvent("UNIT_INVENTORY_CHANGED", {token});
}

namespace {
// 0x0076f640 / 0x0076ea40 fold as they walk; ASCII letters here, as the
// other case-blind name lookups of this client.
std::string foldItemName(const std::string& name) {
    std::string out = name;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
}  // namespace

void GameHandler::noteItemObjectName(uint32_t entry, int32_t randomPropertyId, bool wrapped) {
    if (entry == 0) return;
    const auto it = itemInfoCache_.find(entry);
    if (it == itemInfoCache_.end() || !it->second.valid) {
        // 0x0070af00: 0x0070aa40 waits for the template (0x0070ae90).
        itemNamesAwaitingTemplate_[entry].emplace_back(randomPropertyId, wrapped);
        return;
    }
    // 0x00706d70 with ITEM_FIELD_RANDOM_PROPERTIES_ID, 0 for a wrapped item
    // (ITEM_FIELD_FLAGS 0x8); the first item of a name keeps it.
    const std::string name = itemNameWithProperty(it->second.name, wrapped ? 0 : randomPropertyId);
    itemNameEntries_.emplace(foldItemName(name), entry);
}

uint32_t GameHandler::itemEntryByName(const std::string& name) const {
    const auto it = itemNameEntries_.find(foldItemName(name));
    return it != itemNameEntries_.end() ? it->second : 0u;
}

void GameHandler::forgetItemName(const std::string& name) {
    itemNameEntries_.erase(foldItemName(name));
}

void GameHandler::itemTemplateArrivedForRefund(uint32_t entry) {
    if (const auto names = itemNamesAwaitingTemplate_.find(entry); names != itemNamesAwaitingTemplate_.end()) {
        const auto made = std::move(names->second);
        itemNamesAwaitingTemplate_.erase(names);
        for (const auto& [property, wrapped] : made) noteItemObjectName(entry, property, wrapped);
    }
    const auto waiting = refundCheckAwaitingTemplate_.find(entry);
    if (waiting == refundCheckAwaitingTemplate_.end()) return;
    const std::vector<uint64_t> guids = std::move(waiting->second);
    refundCheckAwaitingTemplate_.erase(waiting);
    for (const uint64_t guid : guids) {
        // Only items still held: one gone since has nothing to ask about.
        if (onlineItems_.count(guid)) noteItemObjectCreated(guid, entry, getPlayerGuid());
    }
}

uint32_t GameHandler::itemRefundLeft(uint64_t itemGuid) const {
    const ItemRefundInfo* info = getItemRefundInfo(itemGuid);
    if (!info) return 0;
    // 0x005d8d80: record +0x38 less the played time now (0x006cf440, 0 while
    // unknown) plus 0x1c20 - the field is the played time AT the purchase
    // (T522; read as the time since it, every bought item showed none left).
    const int64_t now = std::max<int64_t>(playedTimeNow(), 0);
    const int64_t left = static_cast<int64_t>(info->playedAtPurchase) - now + 0x1c20;
    return left > 0 ? static_cast<uint32_t>(left) : 0u;
}

void GameHandler::refundItem(uint64_t itemGuid) {
    if (itemGuid == 0) return;
    if (getState() != WorldState::IN_WORLD || !getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ITEM_REFUND));
    packet.writeUInt64(itemGuid);
    getSocket()->send(packet);
}

void GameHandler::resolveGMResponse() {
    if (getState() != WorldState::IN_WORLD || !getSocket()) return;
    if (gmResponseId_ == 0) return;   // 0x005acce0: only with a GM response in hand
    network::Packet packet(wireOpcode(Opcode::CMSG_GMRESPONSE_RESOLVE));
    getSocket()->send(packet);
}

void GameHandler::renamePetition(uint64_t petitionGuid, const std::string& newName) {
    if (petitionGuid == 0 || newName.empty()) return;
    if (getState() != WorldState::IN_WORLD || !getSocket()) return;
    // MSG_, not CMSG_: the server answers on the same opcode with the name it
    // accepted, which is why the interface does not redraw from its own text.
    network::Packet packet(wireOpcode(Opcode::MSG_PETITION_RENAME));
    packet.writeUInt64(petitionGuid);
    packet.writeString(newName);
    getSocket()->send(packet);
}

void GameHandler::removeGlyphFromSocket(uint32_t slot) {
    if (slot >= MAX_GLYPH_SLOTS) return;
    if (getState() != WorldState::IN_WORLD || !getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_REMOVE_GLYPH));
    packet.writeUInt32(slot);
    getSocket()->send(packet);
}

void GameHandler::acceptArenaTeamInvite() {
    if (socialHandler_) socialHandler_->acceptArenaTeamInvite();
}

void GameHandler::declineArenaTeamInvite() {
    if (socialHandler_) socialHandler_->declineArenaTeamInvite();
}

void GameHandler::arenaTeamInvite(uint32_t teamId, const std::string& name) {
    if (socialHandler_) socialHandler_->arenaTeamInvite(teamId, name);
}
void GameHandler::arenaTeamLeave(uint32_t teamId) {
    if (socialHandler_) socialHandler_->arenaTeamLeave(teamId);
}
void GameHandler::arenaTeamRemove(uint32_t teamId, const std::string& name) {
    if (socialHandler_) socialHandler_->arenaTeamRemove(teamId, name);
}
void GameHandler::arenaTeamSetLeader(uint32_t teamId, const std::string& name) {
    if (socialHandler_) socialHandler_->arenaTeamSetLeader(teamId, name);
}
void GameHandler::disbandArenaTeam(uint32_t teamId) {
    if (socialHandler_) socialHandler_->disbandArenaTeam(teamId);
}

void GameHandler::reportMailSpam(uint64_t senderGuid, uint32_t mailId) {
    if (socialHandler_) socialHandler_->reportMailSpam(senderGuid, mailId);
}

bool GameHandler::getPetitionCharter(int index, uint32_t& itemId,
                                     uint32_t& displayId, uint32_t& cost) const {
    if (!socialHandler_ || index < 0) return false;
    const auto& charters = socialHandler_->getPetitionCharters();
    if (index >= static_cast<int>(charters.size())) return false;
    itemId    = charters[static_cast<size_t>(index)].itemId;
    displayId = charters[static_cast<size_t>(index)].displayId;
    cost      = charters[static_cast<size_t>(index)].cost;
    return true;
}

void GameHandler::closePetitionVendor() {
    if (socialHandler_) socialHandler_->closePetitionVendor();
}

void GameHandler::closeRegistrarWindow(bool guildRegistrar) {
    if (socialHandler_ && socialHandler_->hasPetitionShowlist() &&
        socialHandler_->isGuildRegistrar() == guildRegistrar)
        socialHandler_->closePetitionVendor();
}

uint32_t GameHandler::getPetitionCost() const {
    return socialHandler_ ? socialHandler_->getPetitionCost() : 0;
}

uint64_t GameHandler::getPetitionNpcGuid() const {
    return socialHandler_ ? socialHandler_->getPetitionNpcGuid() : 0;
}

uint32_t GameHandler::petitionVendorShows() const {
    return socialHandler_ ? socialHandler_->petitionVendorShows() : 0;
}

std::optional<GameHandler::CharterFacts> GameHandler::charterFacts(uint64_t itemGuid, uint32_t itemId) {
    constexpr uint32_t kPetition = 0x2000;   // what can be signed
    const auto* info = getItemInfo(itemId);
    const auto it = onlineItems_.find(itemGuid);
    if (!socialHandler_ || !info || (info->itemFlags & kPetition) == 0 || it == onlineItems_.end()) return std::nullopt;
    const auto* petition = socialHandler_->petition(it->second.permanentEnchantId, itemGuid);
    if (!petition) return std::nullopt;
    return CharterFacts{.title = petition->name,
                        .ownerGuid = petition->ownerGuid,
                        .arena = petition->isArena,
                        .signatures = it->second.signatures};
}

const GameHandler::PetitionInfo& GameHandler::getPetitionInfo() const {
    if (socialHandler_) return socialHandler_->getPetitionInfo();
    static const PetitionInfo empty;
    return empty;
}

bool GameHandler::hasPetitionSignaturesUI() const {
    return socialHandler_ ? socialHandler_->hasPetitionSignaturesUI() : false;
}

bool GameHandler::hasPendingReadyCheck() const {
    return socialHandler_ ? socialHandler_->hasPendingReadyCheck() : false;
}

void GameHandler::dismissReadyCheck() {
    if (socialHandler_) socialHandler_->dismissReadyCheck();
}

const std::string& GameHandler::getReadyCheckInitiator() const {
    if (socialHandler_) return socialHandler_->getReadyCheckInitiator();
    static const std::string empty;
    return empty;
}

uint32_t GameHandler::getReadyCheckSecondsLeft() const {
    return socialHandler_ ? socialHandler_->readyCheckSecondsLeft() : 0;
}

const char* GameHandler::getReadyCheckStatus(uint64_t guid) const {
    return socialHandler_ ? socialHandler_->readyCheckStatus(guid) : nullptr;
}

const std::vector<GameHandler::ReadyCheckResult>& GameHandler::getReadyCheckResults() const {
    if (socialHandler_) return socialHandler_->getReadyCheckResults();
    static const std::vector<ReadyCheckResult> empty;
    return empty;
}

uint32_t GameHandler::getInstanceDifficulty() const {
    return socialHandler_ ? socialHandler_->getInstanceDifficulty() : 0;
}

std::pair<uint32_t, uint32_t> GameHandler::getRaidDifficulty() const {
    if (!socialHandler_) return {0, 0};
    const auto& raid = socialHandler_->getRaidDifficulty();
    // 0x00515810: the group's with a raid roster held (0xbeb608), else the
    // player's own - in a party too.
    return {raid.effective(socialHandler_->raidDifficultyFromGroup()), raid.personal};
}

std::optional<uint32_t> GameHandler::randomSuffixPoints(uint32_t itemId) const {
    const ItemQueryResponseData* info = getItemInfo(itemId);
    if (!info || !info->valid) return std::nullopt;
    // 0x00707500: InventoryType through the jump table at 0x0070757c, to the
    // five categories (head/chest/legs..., shoulders..., wrists..., weapon,
    // ranged), -1 for a type with none.
    static constexpr int8_t kCategory[29] = {-1, 0, 2, 1, 0, 0, 1, 0, 1, 2, 1, 2, 1, 3, 2, 4,
                                             2, 0, -1, -1, 0, 3, 3, 2, -1, 4, 4, -1, -1};
    if (info->inventoryType >= 29) return std::nullopt;
    const int cat = kCategory[info->inventoryType];
    if (cat < 0) return std::nullopt;
    uint32_t base;
    switch (info->quality) {
        case 2: base = 11; break;   // good (+0x2c)
        case 3: base = 6; break;    // superior (+0x18)
        case 4: base = 1; break;    // epic (+0x4)
        default: return std::nullopt;
    }
    auto* am = services_.assetManager;
    const auto dbc = am && am->isInitialized() ? am->loadDBCOptional("RandPropPoints.dbc") : nullptr;
    if (!dbc || dbc->getFieldCount() < 16) return std::nullopt;
    const int32_t row = dbc->findRecordById(info->itemLevel);
    if (row < 0) return std::nullopt;
    return dbc->getUInt32(static_cast<uint32_t>(row), base + static_cast<uint32_t>(cat));
}

uint32_t GameHandler::raidDifficultyInForce() const {
    // 0x00519680: the raid difficulty in force, and on a map that switches
    // difficulty in place (Map flags 0x100) its size bit with the player's
    // heroic difficulty (0xbd1980) on top.
    const uint32_t raid = getRaidDifficulty().first;
    if (!isDynamicDifficultyMap()) return raid;
    return (raid & 1u) + playerDifficulty_ * 2u;
}

std::pair<uint32_t, uint32_t> GameHandler::getDungeonDifficulty() const {
    if (!socialHandler_) return {0, 0};
    const auto& dungeon = socialHandler_->getDungeonDifficulty();
    return {dungeon.effective(socialHandler_->inDungeonParty()), dungeon.personal};
}

bool GameHandler::setDungeonDifficulty(uint32_t difficulty) {
    return socialHandler_ && socialHandler_->setDungeonDifficulty(difficulty);
}

const BattlefieldListData* GameHandler::lastBattlefieldList() const {
    return socialHandler_ ? &socialHandler_->lastBattlefieldList() : nullptr;
}

bool GameHandler::setRaidDifficulty(uint32_t difficulty) {
    return socialHandler_ && socialHandler_->setRaidDifficulty(difficulty);
}

bool GameHandler::isInInstance() const {
    // Difficulty packets advertise the player's preferred dungeon setting and
    // are also sent in the open world, so they cannot establish instance
    // presence. Map.dbc InstanceType is authoritative: 1=party, 2=raid.
    loadMapNameCache();
    auto it = mapInstanceTypeCache_.find(currentMapId_);
    return it != mapInstanceTypeCache_.end() &&
           (it->second == 1 || it->second == 2);
}

std::unordered_map<uint64_t, std::vector<AuraSlot>>& GameHandler::unitAurasCacheRef() {
    // Party member stats wrote their auras to a map of GameHandler's own that
    // nothing read; the interface reads SpellHandler's.
    return spellHandler_->unitAurasCacheRef();
}

int GameHandler::mapInstanceType(uint32_t mapId) const {
    loadMapNameCache();
    auto it = mapInstanceTypeCache_.find(mapId);
    return it != mapInstanceTypeCache_.end() ? static_cast<int>(it->second) : -1;
}

namespace {
/// MapDifficulty.dbc's row for a map and difficulty (0x00634950), or -1.
/// Fields: 1 MapID, 2 Difficulty, 21 MaxPlayers, 22 Difficultystring.
int mapDifficultyRow(const std::shared_ptr<pipeline::DBCFile>& dbc, uint32_t mapId, uint32_t difficulty) {
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() <= 22) return -1;
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        if (dbc->getUInt32(i, 1) == mapId && dbc->getUInt32(i, 2) == difficulty) return static_cast<int>(i);
    }
    return -1;
}
} // namespace

uint32_t GameHandler::savedInstanceMaxPlayers(uint32_t mapId, uint32_t difficulty) const {
    auto* am = services().assetManager;
    if (!am || !am->isInitialized()) return 0;
    auto md = am->loadDBC("MapDifficulty.dbc");
    const int row = mapDifficultyRow(md, mapId, difficulty);
    if (row >= 0) {
        if (const uint32_t n = md->getUInt32(static_cast<uint32_t>(row), 21)) return n;
    }
    // 0x00634ab0 falls back to Map.dbc's MaxPlayers (field 65 in 3.3.5).
    auto map = am->loadDBC("Map.dbc");
    if (!map || !map->isLoaded() || map->getFieldCount() <= 65) return 0;
    for (uint32_t i = 0; i < map->getRecordCount(); ++i) {
        if (map->getUInt32(i, 0) == mapId) return map->getUInt32(i, 65);
    }
    return 0;
}

std::string GameHandler::savedInstanceDifficultyName(uint32_t mapId, uint32_t difficulty) const {
    auto* am = services().assetManager;
    if (!am || !am->isInitialized()) return {};
    auto md = am->loadDBC("MapDifficulty.dbc");
    const int row = mapDifficultyRow(md, mapId, difficulty);
    if (row < 0) return {};
    const std::string key = md->getString(static_cast<uint32_t>(row), 22);
    return key.empty() ? std::string() : interfaceString(key.c_str(), key.c_str());
}

GameHandler::InstanceInfo GameHandler::getInstanceInfo() const {
    InstanceInfo info;
    loadMapNameCache();
    const auto type = mapInstanceTypeCache_.find(currentMapId_);
    if (type == mapInstanceTypeCache_.end()) return info;  // nil, "none", 0, "", 0, 0, nil
    info.known = true;
    info.name = getMapName(currentMapId_);
    static constexpr const char* kTypes[5] = {"none", "party", "raid", "pvp", "arena"};
    info.type = type->second < 5 ? kTypes[type->second] : "none";
    info.difficulty = getInstanceDifficulty();
    // The instance's MapDifficulty row (0x00634950): its name and size, or
    // nothing and nought where there is none.
    if (auto* am = services().assetManager; am && am->isInitialized()) {
        auto md = am->loadDBC("MapDifficulty.dbc");
        if (const int row = mapDifficultyRow(md, currentMapId_, info.difficulty); row >= 0) {
            const std::string key = md->getString(static_cast<uint32_t>(row), 22);
            info.difficultyName = interfaceString(key.c_str(), key.c_str());
            info.maxPlayers = md->getUInt32(static_cast<uint32_t>(row), 21);
        }
    }
    info.playerDifficulty = playerDifficulty_;
    info.dynamic = isDynamicDifficultyMap();
    return info;
}

int GameHandler::currentMapInstanceType() const {
    loadMapNameCache();
    auto it = mapInstanceTypeCache_.find(currentMapId_);
    return it != mapInstanceTypeCache_.end() ? static_cast<int>(it->second) : -1;
}

bool GameHandler::difficultyObjectShown(uint32_t mapId, uint32_t difficulty) const {
    loadMapNameCache();
    difficulty_change::DifficultyObjectInputs in;
    in.mapInstanceType = mapInstanceType(mapId);
    if (auto it = mapFlagsCache_.find(mapId); it != mapFlagsCache_.end()) {
        in.mapDynamic = (it->second & difficulty_change::kMapFlagDynamicDifficulty) != 0;
    }
    in.dungeonDifficulty = getDungeonDifficulty().first;
    in.raidDifficulty = getRaidDifficulty().first;
    in.raidSpellDifficulty = raidDifficultyInForce();
    if (in.mapInstanceType == 2 && !in.mapDynamic && in.raidDifficulty >= 2 &&
        in.raidDifficulty - 2 == difficulty) {
        auto* am = services().assetManager;
        if (am && am->isInitialized()) {
            in.heroicRowExists = mapDifficultyRow(am->loadDBC("MapDifficulty.dbc"), mapId, in.raidDifficulty) >= 0;
        }
    }
    return difficulty_change::difficultyObjectShown(difficulty, in);
}

uint64_t GameHandler::difficultyObjectsKey() const {
    const uint64_t d = getDungeonDifficulty().first & 0xFF;
    const uint64_t r = getRaidDifficulty().first & 0xFF;
    const uint64_t s = raidDifficultyInForce() & 0xFF;
    return d | (r << 8) | (s << 16) | (static_cast<uint64_t>(currentMapId_) << 24);
}

bool GameHandler::isDynamicDifficultyMap() const {
    loadMapNameCache();
    auto it = mapFlagsCache_.find(currentMapId_);
    return it != mapFlagsCache_.end() &&
           (it->second & difficulty_change::kMapFlagDynamicDifficulty) != 0;
}

bool GameHandler::canChangePlayerDifficulty() const {
    loadMapNameCache();
    auto type = mapInstanceTypeCache_.find(currentMapId_);
    auto flags = mapFlagsCache_.find(currentMapId_);
    if (type == mapInstanceTypeCache_.end() || flags == mapFlagsCache_.end()) return false;
    const GroupListData& party = getPartyData();
    return difficulty_change::mayChange(type->second, flags->second,
                                        !party.isEmpty() && groupIsRaid(party.groupType),
                                        party.leaderGuid, playerGuid);
}

bool GameHandler::isPlayerDifficultyCoolingDown() const {
    return difficulty_change::coolingDown(playerDifficultyCooldownEnd_,
                                          static_cast<int64_t>(std::time(nullptr)));
}

bool GameHandler::hasPendingDuelRequest() const {
    return socialHandler_ ? socialHandler_->hasPendingDuelRequest() : false;
}

const std::string& GameHandler::getDuelChallengerName() const {
    if (socialHandler_) return socialHandler_->getDuelChallengerName();
    static const std::string empty;
    return empty;
}

float GameHandler::getDuelCountdownRemaining() const {
    return socialHandler_ ? socialHandler_->getDuelCountdownRemaining() : 0.0f;
}

const std::vector<GameHandler::InstanceLockout>& GameHandler::getInstanceLockouts() const {
    if (socialHandler_) return socialHandler_->getInstanceLockouts();
    static const std::vector<InstanceLockout> empty;
    return empty;
}

GameHandler::LfgState GameHandler::getLfgState() const {
    return socialHandler_ ? socialHandler_->getLfgState() : LfgState::None;
}

const LfgCompletionReward& GameHandler::getLfgCompletionReward() const {
    static const LfgCompletionReward kNone;
    return socialHandler_ ? socialHandler_->getLfgCompletionReward() : kNone;
}

bool GameHandler::isLfgQueued() const {
    return socialHandler_ ? socialHandler_->isLfgQueued() : false;
}

bool GameHandler::isLfgInDungeon() const {
    return socialHandler_ ? socialHandler_->isLfgInDungeon() : false;
}

uint32_t GameHandler::getLfgDungeonId() const {
    return socialHandler_ ? socialHandler_->getLfgDungeonId() : 0;
}

uint32_t GameHandler::getLfgProposalDungeonId() const {
    return socialHandler_ ? socialHandler_->getLfgProposalDungeonId() : 0;
}

uint32_t GameHandler::getLfgProposalEncountersDone() const {
    return socialHandler_ ? socialHandler_->getLfgProposalEncountersDone() : 0;
}

uint32_t GameHandler::getLfgJoinedListId() const {
    return socialHandler_ ? socialHandler_->getLfgJoinedListId() : 0;
}

void GameHandler::lfgSearchJoin(uint32_t typeId, uint32_t lfgId) {
    if (socialHandler_) socialHandler_->lfgSearchJoin(typeId, lfgId);
}

void GameHandler::lfgSearchLeave() {
    if (socialHandler_) socialHandler_->lfgSearchLeave();
}

void GameHandler::refreshLfgList() {
    if (socialHandler_) socialHandler_->refreshLfgList();
}

uint32_t GameHandler::getLfgListRowCount() const {
    return socialHandler_ ? socialHandler_->getLfgListRowCount() : 0;
}

const LfgListRow* GameHandler::getLfgListRow(uint32_t index) const {
    return socialHandler_ ? socialHandler_->getLfgListRow(index) : nullptr;
}

uint32_t GameHandler::getLfgBrowserRowCount() const {
    return socialHandler_ ? socialHandler_->getLfgBrowserRowCount() : 0;
}
uint32_t GameHandler::getLfgBrowserTotal() const {
    return socialHandler_ ? socialHandler_->getLfgBrowserTotal() : 0;
}

const LfgBrowserRow* GameHandler::getLfgBrowserRow(uint32_t index) const {
    return socialHandler_ ? socialHandler_->getLfgBrowserRow(index) : nullptr;
}

uint32_t GameHandler::getLfgSearchListId() const {
    return socialHandler_ ? socialHandler_->getLfgSearchListId() : 0;
}

void GameHandler::sortLfgBrowser(std::string_view word) {
    if (socialHandler_) socialHandler_->sortLfgBrowser(word);
}

const std::string& GameHandler::nameOrAsk(uint64_t guid, const char* event, bool onlyFound) {
    const std::string& name = lookupName(guid);
    if (!name.empty() || guid == 0) return name;
    const std::string ev = event;
    askNameThen(guid, ev, [this, ev, onlyFound](bool found, const std::string&) {
        if (found || !onlyFound) fireAddonEvent(ev, {});
    });
    return name;
}

void GameHandler::askNameThen(uint64_t guid, const std::string& key,
                              std::function<void(bool, const std::string&)> then) {
    if (guid == 0) return;
    auto& waits = nameWaits_[guid];
    const bool waiting = std::any_of(waits.begin(), waits.end(),
                                     [&key](const NameWait& w) { return w.key == key; });
    if (!waiting) waits.push_back({key, std::move(then)});
    queryPlayerName(guid);
}

void GameHandler::askEntryThen(bool gameObject, uint32_t entry, const std::string& key,
                               std::function<void(bool)> then) {
    if (entry == 0) return;
    auto& waits = entryWaits_[(gameObject ? (1ull << 32) : 0ull) | entry];
    const bool waiting = std::any_of(waits.begin(), waits.end(),
                                     [&key](const EntryWait& w) { return w.key == key; });
    if (!waiting) waits.push_back({key, std::move(then)});
    if (gameObject) queryGameObjectInfo(entry, 0);
    else queryCreatureInfo(entry, 0);
}

void GameHandler::askItemThen(uint32_t itemId, const std::string& key, std::function<void(bool)> then) {
    if (itemId == 0) return;
    auto& waits = entryWaits_[(1ull << 33) | itemId];
    const bool waiting = std::any_of(waits.begin(), waits.end(),
                                     [&key](const EntryWait& w) { return w.key == key; });
    if (!waiting) waits.push_back({key, std::move(then)});
    ensureItemInfo(itemId);
}

void GameHandler::onItemAnsweredForWaits(uint32_t itemId, bool found) {
    const auto it = entryWaits_.find((1ull << 33) | itemId);
    if (it == entryWaits_.end()) return;
    const auto waits = std::move(it->second);
    entryWaits_.erase(it);
    for (const auto& w : waits) w.then(found);
}

void GameHandler::onEntryAnsweredForWaits(bool gameObject, uint32_t entry, bool found) {
    const auto it = entryWaits_.find((gameObject ? (1ull << 32) : 0ull) | entry);
    if (it == entryWaits_.end()) return;
    const auto waits = std::move(it->second);
    entryWaits_.erase(it);
    for (const auto& w : waits) w.then(found);
}

void GameHandler::onNameAnsweredForWaits(uint64_t guid, bool found) {
    const auto it = nameWaits_.find(guid);
    if (it == nameWaits_.end()) return;
    const auto waits = std::move(it->second);
    nameWaits_.erase(it);
    const std::string name = lookupName(guid);
    for (const auto& w : waits) w.then(found, name);
}

void GameHandler::onLfgNameAnswered(uint64_t guid) {
    if (socialHandler_) socialHandler_->onLfgNameAnswered(guid);
}

std::string GameHandler::getCurrentLfgDungeonName() const {
    return socialHandler_ ? socialHandler_->getCurrentLfgDungeonName() : std::string{};
}

uint32_t GameHandler::getLfgProposalId() const {
    return socialHandler_ ? socialHandler_->getLfgProposalId() : 0;
}

uint8_t GameHandler::getLfgOfferedRoles() const {
    return socialHandler_ ? socialHandler_->getLfgOfferedRoles() : 0;
}

int32_t GameHandler::getLfgWaitTank() const   { return socialHandler_ ? socialHandler_->getLfgWaitTank()   : -1; }
int32_t GameHandler::getLfgWaitHealer() const { return socialHandler_ ? socialHandler_->getLfgWaitHealer() : -1; }
int32_t GameHandler::getLfgWaitDps() const    { return socialHandler_ ? socialHandler_->getLfgWaitDps()    : -1; }
uint8_t GameHandler::getLfgNeedTank() const   { return socialHandler_ ? socialHandler_->getLfgNeedTank()   : 0; }
uint8_t GameHandler::getLfgNeedHealer() const { return socialHandler_ ? socialHandler_->getLfgNeedHealer() : 0; }
uint8_t GameHandler::getLfgNeedDps() const    { return socialHandler_ ? socialHandler_->getLfgNeedDps()    : 0; }

const std::vector<LfgProposalMember>& GameHandler::getLfgProposalMembers() const {
    static const std::vector<LfgProposalMember> empty;
    return socialHandler_ ? socialHandler_->getLfgProposalMembers() : empty;
}

const std::vector<LfgMemberLocks>& GameHandler::getLfgPartyLocks() const {
    static const std::vector<LfgMemberLocks> empty;
    return socialHandler_ ? socialHandler_->getLfgPartyLocks() : empty;
}

bool GameHandler::hasLfgPartyLocks() const {
    return socialHandler_ && socialHandler_->hasLfgPartyLocks();
}

bool GameHandler::hasLfgPlayerLocks() const {
    return socialHandler_ && socialHandler_->hasLfgPlayerLocks();
}

const std::unordered_map<uint32_t, uint32_t>& GameHandler::getLfgLocks() const {
    static const std::unordered_map<uint32_t, uint32_t> empty;
    return socialHandler_ ? socialHandler_->getLfgLocks() : empty;
}

const std::vector<LfgReward>& GameHandler::getLfgRewards() const {
    static const std::vector<LfgReward> empty;
    return socialHandler_ ? socialHandler_->getLfgRewards() : empty;
}

int32_t GameHandler::getLfgAvgWaitSec() const {
    return socialHandler_ ? socialHandler_->getLfgAvgWaitSec() : -1;
}

int32_t GameHandler::getLfgMyWaitSec() const {
    return socialHandler_ ? socialHandler_->getLfgMyWaitSec() : -1;
}

uint32_t GameHandler::getLfgQueuedSeconds() const {
    return socialHandler_ ? socialHandler_->getLfgQueuedSeconds() : 0;
}

uint32_t GameHandler::getLfgBootVotes() const {
    return socialHandler_ ? socialHandler_->getLfgBootVotes() : 0;
}

const std::vector<GameHandler::LfgRoleCheckDungeon>&
GameHandler::getLfgRoleCheckDungeons() const {
    static const std::vector<LfgRoleCheckDungeon> empty;
    return socialHandler_ ? socialHandler_->getLfgRoleCheckDungeons() : empty;
}

const std::vector<LfgRoleCheckMember>& GameHandler::getLfgRoleCheckMemberList() const {
    static const std::vector<LfgRoleCheckMember> kNone;
    return socialHandler_ ? socialHandler_->getLfgRoleCheckMemberList() : kNone;
}

uint8_t GameHandler::getLfgRoleCheckMembers() const {
    return socialHandler_ ? socialHandler_->getLfgRoleCheckMembers() : 0u;
}

bool GameHandler::isLfgBootInProgress() const {
    return socialHandler_ && socialHandler_->isLfgBootInProgress();
}

bool GameHandler::hasLfgBootVoted() const {
    return socialHandler_ && socialHandler_->hasLfgBootVoted();
}

bool GameHandler::getLfgBootMyVote() const {
    return socialHandler_ && socialHandler_->getLfgBootMyVote();
}

uint32_t GameHandler::getLfgBootTotal() const {
    return socialHandler_ ? socialHandler_->getLfgBootTotal() : 0;
}

uint32_t GameHandler::getLfgBootTimeLeft() const {
    return socialHandler_ ? socialHandler_->getLfgBootTimeLeft() : 0;
}

uint32_t GameHandler::getLfgBootNeeded() const {
    return socialHandler_ ? socialHandler_->getLfgBootNeeded() : 0;
}

const std::string& GameHandler::getLfgBootTargetName() const {
    if (socialHandler_) return socialHandler_->getLfgBootTargetName();
    static const std::string empty;
    return empty;
}

uint64_t GameHandler::getLfgBootVictimGuid() const {
    return socialHandler_ ? socialHandler_->getLfgBootVictimGuid() : 0;
}

const std::string& GameHandler::getLfgBootReason() const {
    if (socialHandler_) return socialHandler_->getLfgBootReason();
    static const std::string empty;
    return empty;
}

const std::vector<GameHandler::ArenaTeamStats>& GameHandler::getArenaTeamStats() const {
    if (socialHandler_) return socialHandler_->getArenaTeamStats();
    static const std::vector<ArenaTeamStats> empty;
    return empty;
}

// ---- SpellHandler delegating getters ----

int GameHandler::getCraftQueueRemaining() const {
    return spellHandler_ ? spellHandler_->getCraftQueueRemaining() : 0;
}
uint32_t GameHandler::getCraftQueueSpellId() const {
    return spellHandler_ ? spellHandler_->getCraftQueueSpellId() : 0;
}
const std::unordered_map<uint32_t, TalentEntry>& GameHandler::getAllTalents() const {
    if (spellHandler_) return spellHandler_->getAllTalents();
    static const std::unordered_map<uint32_t, TalentEntry> empty;
    return empty;
}
const std::unordered_map<uint32_t, TalentTabEntry>& GameHandler::getAllTalentTabs() const {
    if (spellHandler_) return spellHandler_->getAllTalentTabs();
    static const std::unordered_map<uint32_t, TalentTabEntry> empty;
    return empty;
}
spell_history::History::Cooldown GameHandler::playerSpellCooldown(uint32_t spellId) const {
    return spellHandler_ ? spellHandler_->playerCooldown(spellId) : spell_history::History::Cooldown{};
}
spell_history::History::Cooldown GameHandler::petSpellCooldown(uint32_t spellId) const {
    return spellHandler_ ? spellHandler_->historyCooldown(spellId, 0, true) : spell_history::History::Cooldown{};
}
spell_history::History::Cooldown GameHandler::itemCooldown(uint32_t itemId) const {
    return spellHandler_ ? spellHandler_->itemCooldown(itemId) : spell_history::History::Cooldown{};
}
spell_history::History::Cooldown GameHandler::itemSpellCooldown(uint32_t spellId, uint32_t itemId) const {
    return spellHandler_ ? spellHandler_->historyCooldown(spellId, itemId, false) : spell_history::History::Cooldown{};
}
bool GameHandler::showTalentWipeConfirmDialog() const {
    return spellHandler_ ? spellHandler_->showTalentWipeConfirmDialog() : false;
}
uint32_t GameHandler::getTalentWipeCost() const {
    return spellHandler_ ? spellHandler_->getTalentWipeCost() : 0;
}
void GameHandler::cancelTalentWipe() {
    if (spellHandler_) spellHandler_->cancelTalentWipe();
}
bool GameHandler::showPetUnlearnDialog() const {
    return spellHandler_ ? spellHandler_->showPetUnlearnDialog() : false;
}
uint32_t GameHandler::getPetUnlearnCost() const {
    return spellHandler_ ? spellHandler_->getPetUnlearnCost() : 0;
}
void GameHandler::cancelPetUnlearn() {
    if (spellHandler_) spellHandler_->cancelPetUnlearn();
}

// ---- QuestHandler delegating getters ----

bool GameHandler::isGossipWindowOpen() const {
    return questHandler_ ? questHandler_->isGossipWindowOpen() : gossipWindowOpen;
}
const GossipMessageData& GameHandler::gossipTables() const {
    static const GossipMessageData none;
    return questHandler_ ? questHandler_->gossipTables() : none;
}
const GossipMessageData& GameHandler::getCurrentGossip() const {
    if (questHandler_) return questHandler_->getCurrentGossip();
    return currentGossip;
}
uint32_t GameHandler::currencyTokenCount(uint32_t itemId) const {
    if (itemId == 0) return 0;
    const auto player = entityController_ ? entityController_->getEntityManager().getEntity(playerGuid) : nullptr;
    const uint16_t head = fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD);
    if (!player || head == 0xFFFF) return 0;
    constexpr uint32_t kFirstTokenSlot = 0x76;  // 118
    constexpr uint32_t kLastTokenSlot = 0x95;   // 149
    for (uint32_t slot = kFirstTokenSlot; slot <= kLastTokenSlot; ++slot) {
        const uint16_t lo = static_cast<uint16_t>(head + slot * 2);
        const uint64_t guid = (static_cast<uint64_t>(player->getField(lo + 1)) << 32) | player->getField(lo);
        if (guid == 0) continue;
        const auto it = onlineItems_.find(guid);
        if (it != onlineItems_.end() && it->second.entry == itemId) return it->second.stackCount;
    }
    return 0;
}

bool GameHandler::playerCanDualWield() const {
    // The client keeps it (DAT_00c9eac8) from a learned spell with effect 40,
    // SPELL_EFFECT_DUAL_WIELD, and clears it when that spell is unlearned.
    constexpr uint32_t kEffectDualWield = 40;
    for (uint32_t spellId : getKnownSpells()) {
        getSpellName(spellId);  // fills the cache
        const auto it = spellNameCache_.find(spellId);
        if (it == spellNameCache_.end()) continue;
        for (uint32_t e : it->second.effectIds) {
            if (e == kEffectDualWield) return true;
        }
    }
    return false;
}

namespace {
constexpr uint32_t kEffectLearnSpell = 36;

/// The spell an item's teaching spell teaches: the effect's trigger spell,
/// else the item's spell with the learn trigger (6).
uint32_t spellTaughtBy(const GameHandler::SpellNameEntry& lesson, const ItemQueryResponseData& item) {
    constexpr uint32_t kItemSpellTriggerLearn = 6;
    if (lesson.effectTriggerSpell[0] != 0) return lesson.effectTriggerSpell[0];
    for (const auto& s : item.spells) {
        if (s.spellTrigger == kItemSpellTriggerLearn) return s.spellId;
    }
    return 0;
}
}  // namespace

bool GameHandler::weaponGripAllows(uint32_t itemClass, uint32_t subClass) const {
    loadSpellNameCache();
    for (const uint32_t spellId : getKnownSpells()) {
        const auto it = spellNameCache_.find(spellId);
        if (it == spellNameCache_.end()) continue;
        const auto& grip = it->second;
        if (grip.effectIds[0] == SpellEffect::TITAN_GRIP && (grip.attr & 0x20u) == 0 &&
            grip.equippedItemClass == static_cast<int32_t>(itemClass) &&
            (grip.equippedItemSubClassMask & (1u << (subClass & 31u))) != 0)
            return true;
    }
    return false;
}

bool GameHandler::itemFitsOffHand(uint32_t itemId) const {
    const auto* item = itemId != 0 ? getItemInfo(itemId) : nullptr;
    if (!item) return false;
    return dressing_room::itemFitsOffHand(
        item->itemClass, item->subClass, static_cast<uint8_t>(item->inventoryType), item->itemFlags,
        [this](uint32_t itemClass, uint32_t subClass) { return weaponGripAllows(itemClass, subClass); });
}

bool GameHandler::itemFitsPlace(uint32_t itemId, int place, bool relics) const {
    const auto* item = itemId != 0 ? getItemInfo(itemId) : nullptr;
    if (!item || !item->valid) return false;
    return item_slots::fits({.itemClass = item->itemClass,
                             .subClass = item->subClass,
                             .inventoryType = static_cast<uint32_t>(item->inventoryType),
                             .flags = item->itemFlags},
                            place, relics,
                            [this](uint32_t itemClass, uint32_t subClass) { return weaponGripAllows(itemClass, subClass); });
}

uint32_t GameHandler::itemMadeByRecipe(const ItemQueryResponseData& item) const {
    constexpr uint32_t kEffectCreateItem = 24;
    if (item.inventoryType != 0) return 0;
    loadSpellNameCache();
    for (const auto& s : item.spells) {
        const auto lesson = s.spellId != 0 ? spellNameCache_.find(s.spellId) : spellNameCache_.end();
        if (lesson == spellNameCache_.end() || lesson->second.effectIds[0] != kEffectLearnSpell) continue;
        const auto taught = spellNameCache_.find(spellTaughtBy(lesson->second, item));
        if (taught != spellNameCache_.end() && taught->second.effectIds[0] == kEffectCreateItem)
            return taught->second.effectItemType0;
    }
    return 0;
}

bool GameHandler::itemSpellAlreadyKnown(const ItemQueryResponseData& item) const {
    // 0x006277f0, after the skill line: the item's first spell, when it is one
    // that teaches (SPELL_EFFECT_LEARN_SPELL, 36, as its first effect).
    constexpr uint32_t kTargetPet = 5;
    const uint32_t first = item.spells[0].spellId;
    if (first == 0) return false;
    loadSpellNameCache();
    const auto it = spellNameCache_.find(first);
    if (it == spellNameCache_.end() || it->second.effectIds[0] != kEffectLearnSpell) return false;
    const uint32_t taught = spellTaughtBy(it->second, item);
    if (taught == 0) return false;
    // Aimed at the pet, the pet's spells are asked; there being no pet, no line.
    if (it->second.implicitTargetsA[0] == kTargetPet || it->second.implicitTargetsB[0] == kTargetPet) {
        return hasPet() && std::find(petSpellList_.begin(), petSpellList_.end(), taught) != petSpellList_.end();
    }
    return getKnownSpells().count(taught) != 0;
}

ItemRequirementVerdict GameHandler::judgeItemRequirements(const ItemQueryResponseData& item) const {
    ItemRequirementFacts f;
    f.itemClass = item.itemClass;
    f.subClass = item.subClass;
    f.inventoryType = item.inventoryType;
    f.flags = item.itemFlags;
    f.allowableClass = item.allowableClass;
    f.allowableRace = item.allowableRace;
    f.requiredLevel = item.requiredLevel;
    f.requiredSkill = item.requiredSkill;
    f.requiredSkillRank = item.requiredSkillRank;
    f.requiredSpell = item.requiredSpell;
    f.requiredHonorRank = item.requiredHonorRank;
    f.requiredCityRank = item.requiredCityRank;
    f.requiredReputationFaction = item.requiredReputationFaction;
    f.requiredReputationRank = item.requiredReputationRank;

    ItemRequirementPlayer p;
    // The honor and city ranks (WotLK's field table): PLAYER_FIELD_BYTES
    // byte 3 and PLAYER_FIELD_PVP_MEDALS, as 0x006dc3f0 reads them.
    if (const uint16_t bytesIndex = fieldIndex(UF::PLAYER_FIELD_BYTES),
        medalsIndex = fieldIndex(UF::PLAYER_FIELD_PVP_MEDALS);
        bytesIndex != 0xFFFF && medalsIndex != 0xFFFF) {
        p.hasPvpRanks = true;
        if (const auto player = getEntityManager().getEntity(getPlayerGuid())) {
            p.highestPvpRank = (player->getField(bytesIndex) >> 24) & 0xFFu;
            p.pvpMedals = player->getField(medalsIndex);
        }
    }
    p.level = getPlayerLevel();
    p.race = getPlayerRace();
    p.playerClass = getPlayerClass();
    // SMSG_SET_PROFICIENCY's masks; the client keeps one per item class
    // (0x00c9d4f0) and the server sends only weapons and armour.
    p.proficiencyMask = item.itemClass == 2 ? weaponProficiency_ : item.itemClass == 4 ? armorProficiency_ : 0;
    p.canDualWield = item.inventoryType == kInvTypeWeaponOffHand && playerCanDualWield();
    if (item.requiredSkill != 0) {
        const auto it = playerSkills_.find(item.requiredSkill);
        if (it != playerSkills_.end()) p.requiredSkillValue = it->second.value;
    }
    if (item.requiredSpell != 0) p.knowsRequiredSpell = getKnownSpells().count(item.requiredSpell) != 0;
    if (item.requiredReputationFaction != 0) p.requiredFactionValue = getFactionStanding(item.requiredReputationFaction);
    return game::judgeItemRequirements(f, p);
}

int32_t GameHandler::getFactionStanding(uint32_t factionId) const {
    auto it = factionStandings_.find(factionId);
    if (it != factionStandings_.end()) return it->second;
    // Nothing in the by-faction map means nothing has *changed* since login:
    // SMSG_SET_FACTION_STANDING is what writes it, and it only arrives when
    // reputation moves. The standings the character logged in with come in
    // SMSG_INITIALIZE_FACTIONS, indexed by ReputationListID rather than by
    // faction, and the two were never joined - so every faction read zero and
    // the reputation tab drew every bar empty at Neutral, whatever the
    // character had earned, until the next point of reputation with it.
    const uint32_t repListId = getRepListIdByFactionId(factionId);
    if (repListId < initialFactions_.size()) {
        return initialFactions_[repListId].standing;
    }
    return 0;
}

const std::vector<GameHandler::ReputationEntry>& GameHandler::getReputationList() const {
    // Nothing to resolve until the server has sent the standings, and building
    // an empty list once would keep it empty for the session.
    if (initialFactions_.empty()) return reputationList_;

    // Built anew when a flag is another: it was built once, so a faction met
    // in the session was not among them until the next, nor one put away or
    // taken to war said to be.
    const auto flagsAre = [this] {
        if (reputationListFlags_.size() != initialFactions_.size()) return false;
        for (size_t i = 0; i < initialFactions_.size(); ++i)
            if (reputationListFlags_[i] != initialFactions_[i].flags) return false;
        return true;
    };
    if (flagsAre()) return reputationList_;
    reputationListFlags_.clear();
    for (const auto& standing : initialFactions_) reputationListFlags_.push_back(standing.flags);
    reputationList_.clear();
    reputationRowsDirty_ = true;

    // The reputation index to faction id mapping already exists: the faction
    // name cache reads it out of Faction.dbc and keeps both directions. Reading
    // the file a second time here would be a second opinion about which field
    // holds the index, and the two could disagree.
    // getFactionIdByRepListId loads the cache itself on the first ask, so there
    // is nothing to prime here.
    for (size_t repIndex = 0; repIndex < initialFactions_.size(); ++repIndex) {
        const auto& standing = initialFactions_[repIndex];
        // Hidden factions are never shown, and one the player has not met yet
        // is not visible either.
        if ((standing.flags & FACTION_FLAG_HIDDEN) != 0) continue;
        if ((standing.flags & FACTION_FLAG_VISIBLE) == 0) continue;

        const uint32_t factionId =
            getFactionIdByRepListId(static_cast<uint32_t>(repIndex));
        if (factionId == 0) continue;

        ReputationEntry e;
        e.factionId = factionId;
        e.reputationIndex = static_cast<uint32_t>(repIndex);
        e.name = getFactionNamePublic(factionId);
        e.flags = standing.flags;
        reputationList_.push_back(std::move(e));
    }
    // Walked in the server's own order already, so no sort is needed.
    LOG_DEBUG("Reputation: ", reputationList_.size(), " visible factions");
    return reputationList_;
}

const std::string& GameHandler::getLanguageName(uint32_t languageId) const {
    static const std::string kUniversal = "Universal";
    static const std::string kNone;
    // Zero is not in the file: it is the "everyone understands this" language,
    // and it is also the name the interface tests for before deciding whether
    // to print a language header at all.
    if (languageId == 0) return kUniversal;
    if (!languageNamesLoaded_) {
        auto* am = services().assetManager;
        if (am && am->isInitialized()) {
            languageNamesLoaded_ = true;
            if (auto dbc = am->loadDBC("Languages.dbc"); dbc && dbc->isLoaded()) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    const uint32_t id = dbc->getUInt32(i, 0);
                    std::string name = dbc->getString(i, 1);
                    if (id != 0 && !name.empty()) languageNames_[id] = std::move(name);
                }
                LOG_INFO("Languages.dbc: loaded ", languageNames_.size(), " languages");
            }
        }
    }
    auto it = languageNames_.find(languageId);
    return it != languageNames_.end() ? it->second : kNone;
}

uint32_t GameHandler::languageIdByName(const std::string& name) const {
    (void)getLanguageName(1);  // the file, read on the first ask
    auto lower = [](std::string v) {
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v;
    };
    const std::string want = lower(name);
    for (const auto& [id, n] : languageNames_) {
        if (lower(n) == want) return id;
    }
    return 0;
}

const std::string& GameHandler::getPageTextMaterialName(uint32_t materialId) const {
    static const std::string kNone;
    if (!pageTextMaterialsLoaded_) {
        auto* am = services().assetManager;
        // Not an attempt while the assets are down: marking it loaded here
        // would disable the file for the session, the way the faction and
        // skill caches beside it were once caught doing.
        if (am && am->isInitialized()) {
            pageTextMaterialsLoaded_ = true;
            if (auto dbc = am->loadDBC("PageTextMaterial.dbc"); dbc && dbc->isLoaded()) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    const uint32_t id = dbc->getUInt32(i, 0);
                    std::string name = dbc->getString(i, 1);
                    if (id != 0 && !name.empty()) {
                        pageTextMaterialNames_[id] = std::move(name);
                    }
                }
                LOG_INFO("PageTextMaterial.dbc: loaded ",
                         pageTextMaterialNames_.size(), " page materials");
            }
        }
    }
    auto it = pageTextMaterialNames_.find(materialId);
    return it != pageTextMaterialNames_.end() ? it->second : kNone;
}

uint32_t GameHandler::getFactionParentId(uint32_t factionId) const {
    loadFactionNameCache();
    auto it = factionParent_.find(factionId);
    return (it != factionParent_.end()) ? it->second : 0u;
}

void GameHandler::setFactionCollapsed(uint32_t factionId, bool collapsed) {
    if (factionId == 0) return;
    const bool changed = collapsed ? collapsedFactionIds_.insert(factionId).second
                                   : collapsedFactionIds_.erase(factionId) > 0;
    // Rebuilding on a no-op would be harmless but the redraw is not: the
    // reputation panel reads its scroll position back from the row count.
    if (changed) reputationRowsDirty_ = true;
}

const std::vector<GameHandler::ReputationRow>& GameHandler::getReputationRows() const {
    const auto& flat = getReputationList();
    if (!reputationRowsDirty_) return reputationRows_;
    reputationRows_.clear();
    // An empty list means the standings have not arrived, not that there are
    // none - latching that would leave the panel empty for the session.
    if (flat.empty()) return reputationRows_;
    reputationRowsDirty_ = false;

    reputationRows_ = reputation_tree::rows(
        flat, [this](uint32_t id) { return getFactionParentId(id); },
        [this](uint32_t id) {
            if (id == reputation_tree::kInactive) return interfaceString("FACTION_INACTIVE", "Inactive");
            if (id == reputation_tree::kOther) return interfaceString("FACTION_OTHER", "Other");
            return getFactionNamePublic(id);
        },
        [this](uint32_t id) { return isFactionCollapsed(id); });
    return reputationRows_;
}

bool GameHandler::meetsArenaRating(uint32_t rating, uint32_t bracket) const {
    // 0x005a37b0: the player's three PLAYER_FIELD_ARENA_TEAM_INFO slots, seven
    // fields each (id, type, ..., personal rating at +6). A slot whose team is
    // at least the bracket's size (0x00a15abc: 2, 3, 5) and whose personal
    // rating reaches the mark counts when that team's own rating does too.
    static constexpr uint32_t kBracketTeamSize[3] = {2, 3, 5};
    const uint32_t minSize = kBracketTeamSize[bracket < 3 ? bracket : 2];
    const uint16_t base = fieldIndex(UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1);
    const auto player = getEntityManager().getEntity(playerGuid);
    if (!player || base == 0xFFFF) return false;
    for (uint32_t slot = 0; slot < 3; ++slot) {
        const uint32_t type = player->getField(static_cast<uint16_t>(base + slot * 7 + 1));
        const uint32_t personal = player->getField(static_cast<uint16_t>(base + slot * 7 + 6));
        if (type < minSize || personal < rating) continue;
        for (const auto& team : getArenaTeamStats()) {
            if (team.teamType == type && team.rating >= rating) return true;
        }
    }
    return false;
}

const GameHandler::ExtendedCostEntry*
GameHandler::getExtendedCost(uint32_t extendedCostId) const {
    if (!extendedCostCacheLoaded_) {
        extendedCostCacheLoaded_ = true;
        auto* am = services_.assetManager;
        if (am && am->isInitialized()) {
            if (auto dbc = am->loadDBC("ItemExtendedCost.dbc"); dbc && dbc->isLoaded()) {
                // WotLK layout: 0=ID, 1=honorPoints, 2=arenaPoints,
                // 3=arenaSlotRestrictions, 4-8=itemId[5], 9-13=itemCount[5],
                // 14=reqRating, 15=purchaseGroup
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    const uint32_t id = dbc->getUInt32(i, 0);
                    if (id == 0) continue;
                    ExtendedCostEntry e;
                    e.honorPoints = dbc->getUInt32(i, 1);
                    e.arenaPoints = dbc->getUInt32(i, 2);
                    for (int j = 0; j < 5; ++j) {
                        e.itemId[j]    = dbc->getUInt32(i, 4 + j);
                        e.itemCount[j] = dbc->getUInt32(i, 9 + j);
                    }
                    if (dbc->getFieldCount() > 14) {
                        e.arenaBracket = dbc->getUInt32(i, 3);
                        e.requiredArenaRating = dbc->getUInt32(i, 14);
                    }
                    if (dbc->getFieldCount() > 15)
                        e.purchaseGroup = dbc->getUInt32(i, 15);
                    extendedCostCache_[id] = e;
                }
                LOG_INFO("ItemExtendedCost.dbc: loaded ", extendedCostCache_.size(),
                         " entries");
            }
        }
    }
    auto it = extendedCostCache_.find(extendedCostId);
    return it == extendedCostCache_.end() ? nullptr : &it->second;
}

const std::string& GameHandler::getQuestGreeting() const {
    static const std::string empty;
    if (questHandler_) return questHandler_->getQuestGreeting();
    return empty;
}
const QuestFrameTexts& GameHandler::questFrameTexts() const {
    static const QuestFrameTexts none;
    return questHandler_ ? questHandler_->questFrameTexts() : none;
}
const QuestFrameRewards& GameHandler::questFrameRewards() const {
    static const QuestFrameRewards none;
    return questHandler_ ? questHandler_->questFrameRewards() : none;
}
const std::string& GameHandler::gossipText() const {
    static const std::string empty;
    if (questHandler_) return questHandler_->gossipText();
    return empty;
}
bool GameHandler::isQuestDetailsOpen() {
    if (questHandler_) return questHandler_->isQuestDetailsOpen();
    return questDetailsOpen;
}
bool GameHandler::questDetailsItemInfoReady() const {
    if (questHandler_) return questHandler_->questDetailsItemInfoReady();
    return true;
}
const QuestDetailsData& GameHandler::getQuestDetails() const {
    if (questHandler_) return questHandler_->getQuestDetails();
    return currentQuestDetails;
}

const std::vector<GossipPoi>& GameHandler::getGossipPois() const {
    if (questHandler_) return questHandler_->getGossipPois();
    static const std::vector<GossipPoi> empty;
    return empty;
}

const GossipPoi* GameHandler::gossipPoint() const {
    return questHandler_ ? questHandler_->gossipPoint() : nullptr;
}

void GameHandler::dropGossipPoint() {
    if (questHandler_) questHandler_->dropGossipPoint();
}

void GameHandler::clearGossipPois() {
    if (questHandler_) questHandler_->clearGossipPois();
}
const std::unordered_map<uint64_t, QuestGiverStatus>& GameHandler::getNpcQuestStatuses() const {
    if (questHandler_) return questHandler_->getNpcQuestStatuses();
    static const std::unordered_map<uint64_t, QuestGiverStatus> empty;
    return empty;
}
QuestGiverStatus GameHandler::getQuestGiverStatus(uint64_t guid) const {
    if (questHandler_) return questHandler_->getQuestGiverStatus(guid);
    return QuestGiverStatus::NONE;
}
std::vector<std::pair<uint32_t, uint32_t>> GameHandler::getQuestTimers() const {
    if (questHandler_) return questHandler_->getQuestTimers();
    return {};
}

const std::vector<GameHandler::QuestLogEntry>& GameHandler::getQuestLog() const {
    if (questHandler_) return questHandler_->getQuestLog();
    static const std::vector<QuestLogEntry> empty;
    return empty;
}

void GameHandler::reconcileQuestItemObjectives(
    const std::unordered_map<uint32_t, uint32_t>& carriedCounts) {
    if (questHandler_) questHandler_->reconcileItemObjectivesFromInventory(carriedCounts);
}
const std::string& GameHandler::questTagName(uint32_t questId) const {
    static const std::string empty;
    return questHandler_ ? questHandler_->questTagName(questId) : empty;
}

uint32_t GameHandler::questSuggestedPlayers(uint32_t questId) const {
    return questHandler_ ? questHandler_->questSuggestedPlayers(questId) : 0u;
}

const GameHandler::QuestLogEntry* GameHandler::questCacheRecord(uint32_t questId) const {
    return questHandler_ ? questHandler_->questCacheRecord(questId) : nullptr;
}

const std::string& GameHandler::getQuestSortName(uint32_t sortId) const {
    static const std::string empty;
    return questHandler_ ? questHandler_->getQuestSortName(sortId) : empty;
}
bool GameHandler::isQuestOfferRewardOpen() const {
    return questHandler_ ? questHandler_->isQuestOfferRewardOpen() : false;
}
const QuestOfferRewardData& GameHandler::getQuestOfferReward() const {
    if (questHandler_) return questHandler_->getQuestOfferReward();
    static const QuestOfferRewardData empty;
    return empty;
}
bool GameHandler::isQuestRequestItemsOpen() const {
    return questHandler_ ? questHandler_->isQuestRequestItemsOpen() : false;
}
const QuestRequestItemsData& GameHandler::getQuestRequestItems() const {
    if (questHandler_) return questHandler_->getQuestRequestItems();
    static const QuestRequestItemsData empty;
    return empty;
}
int GameHandler::getSelectedQuestLogIndex() const {
    return questHandler_ ? questHandler_->getSelectedQuestLogIndex() : 0;
}
const GameHandler::QuestLogEntry* GameHandler::getSelectedQuest() const {
    return questHandler_ ? questHandler_->selectedQuest() : nullptr;
}
void GameHandler::selectQuestLogRow(int index) {
    if (questHandler_) questHandler_->selectQuestLogRow(index);
}
uint32_t GameHandler::getSharedQuestId() const {
    return questHandler_ ? questHandler_->getSharedQuestId() : 0;
}
const std::string& GameHandler::getSharedQuestSharerName() const {
    if (questHandler_) return questHandler_->getSharedQuestSharerName();
    static const std::string empty;
    return empty;
}
const std::string& GameHandler::getSharedQuestTitle() const {
    if (questHandler_) return questHandler_->getSharedQuestTitle();
    static const std::string empty;
    return empty;
}
const std::unordered_set<uint32_t>& GameHandler::getTrackedQuestIds() const {
    return trackedQuestIds_;
}
bool GameHandler::hasPendingSharedQuest() const {
    return questHandler_ ? questHandler_->hasPendingSharedQuest() : false;
}

// ---- MovementHandler delegating getters ----

float GameHandler::getServerRunSpeed() const {
    return movementHandler_ ? movementHandler_->getServerRunSpeed() : 7.0f;
}
float GameHandler::getServerWalkSpeed() const {
    return movementHandler_ ? movementHandler_->getServerWalkSpeed() : 2.5f;
}
float GameHandler::getServerSwimSpeed() const {
    return movementHandler_ ? movementHandler_->getServerSwimSpeed() : 4.722f;
}
float GameHandler::getServerSwimBackSpeed() const {
    return movementHandler_ ? movementHandler_->getServerSwimBackSpeed() : 2.5f;
}
float GameHandler::getServerFlightSpeed() const {
    return movementHandler_ ? movementHandler_->getServerFlightSpeed() : 7.0f;
}
float GameHandler::getServerFlightBackSpeed() const {
    return movementHandler_ ? movementHandler_->getServerFlightBackSpeed() : 4.5f;
}
float GameHandler::getServerRunBackSpeed() const {
    return movementHandler_ ? movementHandler_->getServerRunBackSpeed() : 4.5f;
}
float GameHandler::getServerTurnRate() const {
    return movementHandler_ ? movementHandler_->getServerTurnRate() : core::coords::PI;
}
bool GameHandler::isTaxiWindowOpen() const {
    return movementHandler_ ? movementHandler_->isTaxiWindowOpen() : false;
}
bool GameHandler::isOnTaxiFlight() const {
    return movementHandler_ ? movementHandler_->isOnTaxiFlight() : false;
}
bool GameHandler::isTaxiMountActive() const {
    return movementHandler_ ? movementHandler_->isTaxiMountActive() : false;
}
bool GameHandler::isTaxiActivationPending() const {
    return movementHandler_ ? movementHandler_->isTaxiActivationPending() : false;
}
const std::string& GameHandler::getTaxiDestName() const {
    if (movementHandler_) return movementHandler_->getTaxiDestName();
    static const std::string empty;
    return empty;
}
const ShowTaxiNodesData& GameHandler::getTaxiData() const {
    if (movementHandler_) return movementHandler_->getTaxiData();
    static const ShowTaxiNodesData empty;
    return empty;
}
uint32_t GameHandler::getTaxiCurrentNode() const {
    if (movementHandler_) return movementHandler_->getTaxiData().nearestNode;
    return 0;
}
const std::unordered_map<uint32_t, GameHandler::TaxiNode>& GameHandler::getTaxiNodes() const {
    if (movementHandler_) return movementHandler_->getTaxiNodes();
    static const std::unordered_map<uint32_t, TaxiNode> empty;
    return empty;
}
bool GameHandler::isKnownTaxiNode(uint32_t nodeId) const {
    // Was reading a GameHandler-local knownTaxiMask_ that nothing ever wrote
    // to (handleShowTaxiNodes only updates MovementHandler's own copy), so
    // this always returned false - broke the world map's discovered-node
    // display and the Lua IsTaxiNodeKnown-equivalent. Delegate like the
    // other taxi accessors above.
    return movementHandler_ && movementHandler_->isKnownTaxiNode(nodeId);
}

void GameHandler::cacheMemory(std::vector<std::pair<std::string, uint64_t>>& out) const {
    namespace me = core::memory_estimate;
    char name[128];
    uint64_t items = me::hashHeap(itemInfoCache_);
    for (const auto& [id, it] : itemInfoCache_) {
        items += me::stringHeap(it.name) + me::stringHeap(it.subclassName) + me::stringHeap(it.description) +
                 me::vectorHeap(it.extraStats) + me::vectorHeap(it.statPairs);
    }
    std::snprintf(name, sizeof(name), "Game cache: item answers (%zu)", itemInfoCache_.size());
    out.emplace_back(name, items);
    if (entityController_) entityController_->cacheMemory(out);
    if (questHandler_) {
        std::snprintf(name, sizeof(name), "Game cache: quest answers (%zu)", questHandler_->queriedQuestCount());
        out.emplace_back(name, questHandler_->queriedQuestBytes());
    }
    // The answers as the WDB files hold them, kept to be written back.
    size_t records = 0;
    uint64_t wdb = 0;
    for (const WdbCache& c : wdbCaches_) {
        records += c.records().size();
        wdb += me::treeHeap(c.records());
        for (const auto& [id, payload] : c.records()) wdb += me::vectorHeap(payload);
    }
    std::snprintf(name, sizeof(name), "Game cache: WDB records (%zu)", records);
    out.emplace_back(name, wdb);
    uint64_t spells = me::hashHeap(spellNameCache_) + me::hashHeap(spellDescriptionVariables_);
    for (const auto& [id, s] : spellNameCache_) {
        spells += me::stringHeap(s.name) + me::stringHeap(s.rank) + me::stringHeap(s.description) +
                  me::stringHeap(s.auraDescription);
    }
    for (const auto& [id, s] : spellDescriptionVariables_) spells += me::stringHeap(s);
    std::snprintf(name, sizeof(name), "Game cache: spell names (%zu)", spellNameCache_.size());
    out.emplace_back(name, spells);
    // The other lookups made from DBC tables and answers.
    size_t entries = 0;
    uint64_t other = 0;
    auto strings = [&](const auto& m) {
        entries += m.size();
        other += me::hashHeap(m);
        for (const auto& [k, s] : m) other += me::stringHeap(s);
    };
    auto plain = [&](const auto& m) {
        entries += m.size();
        other += me::hashHeap(m);
    };
    strings(factionNameCache_);
    strings(guildNameCache_);
    strings(achievementNameCache_);
    strings(achievementDescCache_);
    strings(achievementRewardCache_);
    strings(areaNameCache_);
    strings(mapNameCache_);
    strings(lfgDungeonNameCache_);
    plain(talentCache_);
    plain(talentTabCache_);
    plain(extendedCostCache_);
    plain(achievementPointsCache_);
    plain(achievementIconCache_);
    plain(achievementFlagsCache_);
    plain(achievementFactionCache_);
    plain(achievementUiOrderCache_);
    plain(achievementCategoryCache_);
    plain(achievementSharedCache_);
    plain(achievementMinimumCache_);
    plain(glyphSpellCache_);
    plain(glyphRowCache_);
    plain(glyphSlotTypeCache_);
    plain(areaPvpCache_);
    plain(mapInstanceTypeCache_);
    plain(mapFlagsCache_);
    plain(titleNameCache_);
    for (const auto& [bit, t] : titleNameCache_) other += me::stringHeap(t.male) + me::stringHeap(t.female);
    std::snprintf(name, sizeof(name), "Game cache: other DBC lookups (%zu)", entries);
    out.emplace_back(name, other);
}

} // namespace game
} // namespace wowee
