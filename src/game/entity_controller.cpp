#include "game/unit_field_events.hpp"
#include "game/mirror_image.hpp"
#include "game/quest_status_requery.hpp"
#include "game/reaction_refresh.hpp"
#include "game/entity_controller.hpp"
#include "core/app_clock.hpp"
#include "core/env_flag.hpp"
#include "game/game_handler.hpp"
#include "game/protocol_constants.hpp"
#include "game/text_tokens.hpp"
#include "game/game_utils.hpp"
#include "game/packet_parsers.hpp"
#include "game/entity.hpp"
#include "game/update_field_table.hpp"
#include "game/opcode_table.hpp"
#include "game/chat_handler.hpp"
#include "game/inventory_handler.hpp"
#include "game/transport_manager.hpp"
#include "game/transport_local.hpp"
#include "game/game_object_rotation.hpp"
#include "game/movement_handler.hpp"
#include "game/combat_handler.hpp"
#include "game/spell_unit_target.hpp"
#include "game/known_titles.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/ui_sound_manager.hpp"
#include "core/logger.hpp"
#include "game/interface_text.hpp"
#include "core/coordinates.hpp"
#include "core/memory_estimate.hpp"
#include "network/world_socket.hpp"
#include "rendering/animation_controller.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include <algorithm>
#include <bit>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <cstring>
#include <zlib.h>

namespace wowee {
namespace game {

namespace {

/// What the handlers keep per unit that has no other end: a unit's last
/// movement time and smoothed packet interval (MovementHandler, filled for
/// every moving unit) and a player's helm / cloak switches (InventoryHandler).
/// Let go as the unit leaves the world, out of range or destroyed.
void forgetUnitState(GameHandler& owner, const Entity& entity, uint64_t guid) {
    if (!entity.isUnit()) return;
    if (auto* movement = owner.getMovementHandler()) movement->forgetMover(guid);
    if (entity.getType() == ObjectType::PLAYER) {
        if (auto* inv = owner.getInventoryHandler()) inv->forgetPlayerHideBits(guid);
    }
}

/// The player's PLAYER_FLAGS as last seen, for the PvP flag's change - the
/// one change 0x006e0fd0 speaks about. Taken from the create block without a
/// word, so logging in flagged says nothing.
struct LastPlayerFlags { uint32_t value = 0; bool known = false; };
LastPlayerFlags& lastPlayerFlags() {
    static LastPlayerFlags flags;
    return flags;
}

float slowUpdateObjectBlockLogThresholdMs() {
    static const int thresholdMs =
        core::envIntClamped("WOWEE_NET_SLOW_UPDATE_BLOCK_LOG_MS", 10, 1, 60000);
    return static_cast<float>(thresholdMs);
}

/// A unit's speeds from the movement section of its create or movement
/// block, onto its entity: what another player is moved on at between its
/// packets (Entity::startMoveByFlags). A block without them - a vanilla one
/// has no flight speeds - leaves the base speeds in place.
void applyBlockSpeedsToEntity(const UpdateBlock& block, Entity& entity) {
    // And its movement flags, which the spell reach reads (0x007ff480).
    if (block.hasMovement) entity.setBlockMoveFlags(block.moveFlags);
    if (!block.hasMovement || block.runSpeed <= 0.1f || block.runSpeed >= 100.0f) return;
    auto apply = [](float value, float& destination) {
        if (std::isfinite(value) && value > 0.01f && value < 200.0f) destination = value;
    };
    MovementSpeeds& speeds = entity.movementSpeeds();
    apply(block.walkSpeed, speeds.walk);
    apply(block.runSpeed, speeds.run);
    apply(block.runBackSpeed, speeds.runBack);
    apply(block.swimSpeed, speeds.swim);
    apply(block.swimBackSpeed, speeds.swimBack);
    apply(block.flightSpeed, speeds.flight);
    apply(block.flightBackSpeed, speeds.flightBack);
    apply(block.turnRate, speeds.turnRate);
    apply(block.pitchRate, speeds.pitchRate);
}

} // anonymous namespace

EntityController::EntityController(GameHandler& owner)
    : owner_(owner) { initTypeHandlers(); }

void EntityController::registerOpcodes(DispatchTable& table) {
    // World object updates - accept during ENTERING_WORLD too so that entity
    // packets arriving before SMSG_LOGIN_VERIFY_WORLD are parsed and queued
    // rather than silently dropped (the budget system processes them later once
    // the state transitions to IN_WORLD).
    auto inWorldOrEntering = [this]() {
        auto s = owner_.getState();
        return s == WorldState::IN_WORLD || s == WorldState::ENTERING_WORLD;
    };
    table[Opcode::SMSG_UPDATE_OBJECT] = [this, inWorldOrEntering](network::Packet& packet) {
        LOG_DEBUG("Received SMSG_UPDATE_OBJECT, state=", static_cast<int>(owner_.getState()), " size=", packet.getSize());
        if (inWorldOrEntering()) handleUpdateObject(packet);
    };
    table[Opcode::SMSG_COMPRESSED_UPDATE_OBJECT] = [this, inWorldOrEntering](network::Packet& packet) {
        LOG_DEBUG("Received SMSG_COMPRESSED_UPDATE_OBJECT, state=", static_cast<int>(owner_.getState()), " size=", packet.getSize());
        if (inWorldOrEntering()) handleCompressedUpdateObject(packet);
    };
    table[Opcode::SMSG_DESTROY_OBJECT] = [this, inWorldOrEntering](network::Packet& packet) {
        if (inWorldOrEntering()) handleDestroyObject(packet);
    };

    // Entity queries
    table[Opcode::SMSG_NAME_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handleNameQueryResponse(packet);
    };
    table[Opcode::SMSG_CREATURE_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handleCreatureQueryResponse(packet);
    };
    table[Opcode::SMSG_GAMEOBJECT_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handleGameObjectQueryResponse(packet);
    };
    table[Opcode::SMSG_GAMEOBJECT_PAGETEXT] = [this](network::Packet& packet) {
        handleGameObjectPageText(packet);
    };
    table[Opcode::SMSG_PAGE_TEXT_QUERY_RESPONSE] = [this](network::Packet& packet) {
        handlePageTextQueryResponse(packet);
    };
}

void EntityController::clearAll() {
    pendingUpdateObjectWork_.clear();
    playerNameCache.clear();
    playerRealmCache_.clear();
    playerClassRaceCache_.clear();
    pendingNameQueries.clear();
    creatureInfoCache.clear();
    pendingCreatureQueries.clear();
    gameObjectInfoCache_.clear();
    pendingGameObjectQueries_.clear();
    transportGuids_.clear();
    serverUpdatedTransportGuids_.clear();
    entityManager.clear();
    playerFeigningDeath_ = false;
    auraVisionSeen_ = false;
}

// ============================================================
// Update Object Pipeline
// ============================================================

void EntityController::enqueueUpdateObjectWork(UpdateObjectData&& data) {
    pendingUpdateObjectWork_.push_back(PendingUpdateObjectWork{.data = std::move(data)});
}
void EntityController::processPendingUpdateObjectWork() {
    while (!pendingUpdateObjectWork_.empty()) {
        auto& work = pendingUpdateObjectWork_.front();
        if (!work.outOfRangeProcessed) {
            auto outOfRangeStart = std::chrono::steady_clock::now();
            processOutOfRangeObjects(work.data.outOfRangeGuids);
            float outOfRangeMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - outOfRangeStart).count();
            if (outOfRangeMs > slowUpdateObjectBlockLogThresholdMs()) {
                LOG_WARNING("SLOW update-object out-of-range handling: ", outOfRangeMs,
                            "ms guidCount=", work.data.outOfRangeGuids.size());
            }
            work.outOfRangeProcessed = true;
        }

        while (work.nextBlockIndex < work.data.blocks.size()) {
            const UpdateBlock& block = work.data.blocks[work.nextBlockIndex];
            currentUpdateReceivedMs_ = work.data.receivedMs;
            auto blockStart = std::chrono::steady_clock::now();
            applyUpdateObjectBlock(block, work.newItemCreated);
            float blockMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - blockStart).count();
            if (blockMs > slowUpdateObjectBlockLogThresholdMs()) {
                LOG_WARNING("SLOW update-object block apply: ", blockMs,
                            "ms index=", work.nextBlockIndex,
                            " type=", static_cast<int>(block.updateType),
                            " guid=0x", std::hex, block.guid, std::dec,
                            " objectType=", static_cast<int>(block.objectType),
                            " fieldCount=", block.fields.size(),
                            " hasMovement=", block.hasMovement ? 1 : 0);
            }
            ++work.nextBlockIndex;
        }

        finalizeUpdateObjectBatch(work.newItemCreated);
        pendingUpdateObjectWork_.pop_front();
    }
}
void EntityController::handleUpdateObject(network::Packet& packet) {
    UpdateObjectData data;
    if (!owner_.getPacketParsers()->parseUpdateObject(packet, data)) {
        static int updateObjErrors = 0;
        if (++updateObjErrors <= 5)
            LOG_WARNING("Failed to parse SMSG_UPDATE_OBJECT");
        if (data.blocks.empty()) return;
        // Fall through: process any blocks that were successfully parsed before the failure.
    }

    data.receivedMs = packet.receivedMs();
    enqueueUpdateObjectWork(std::move(data));
}

void EntityController::processOutOfRangeObjects(const std::vector<uint64_t>& guids) {
    // Process out-of-range objects first
    bool inventoryChanged = false;
    for (uint64_t guid : guids) {
        // An item leaving is how the server says it is gone. Selling one, or
        // handing it to a quest, takes it out of range rather than destroying
        // it, and handleDestroyObject is the only path that was clearing the
        // online item tracking - so a sold item stayed in the picture the bags
        // are drawn from and went on being drawn in the slot it left.
        //
        // Before the entity check, because an item need not be in the entity
        // manager at all: the partial updates that carry them are tracked in
        // onlineItems_ alone, which is why the values path has a branch for
        // exactly that case.
        owner_.containerContentsRef().erase(guid);
        owner_.forgetItemEnchantExpiry(guid);
        if (const auto held = owner_.onlineItemsRef().find(guid); held != owner_.onlineItemsRef().end()) {
            const uint32_t entry = held->second.entry;
            // 0x0070afc0 -> 0x005e84c0, where the bags still hold it.
            if (auto* inv = owner_.getInventoryHandler()) inv->announceItemDestroyed(guid);
            owner_.onlineItemsRef().erase(held);
            inventoryChanged = true;
            // 0x0070afc0 -> 0x00806390: each cast the item began is put down.
            if (auto* spells = owner_.getSpellHandler()) spells->cancelCastsOfItem(guid);
            // 0x0070afc0 -> 0x005e1250: an item a quest of the log wants.
            if (auto* quests = owner_.getQuestHandler()) quests->questItemMoved(entry);
        }

        auto entity = entityManager.getEntity(guid);
        if (!entity) continue;

        const bool isKnownTransport = transportGuids_.count(guid) > 0;
        if (isKnownTransport) {
            // Keep transports alive across out-of-range flapping.
            // Boats/zeppelins are global movers and removing them here can make
            // them disappear until a later movement snapshot happens to recreate them.
            const bool playerAboardNow = (owner_.playerTransportGuidRef() == guid);
            const bool stickyAboard = (owner_.playerTransportStickyGuidRef() == guid && owner_.playerTransportStickyTimerRef() > 0.0f);
            const bool movementSaysAboard = (owner_.movementInfoRef().transportGuid == guid);
            // Only the one the player is riding: the client removes whatever
            // the server takes out of range (0x004d7230), and a zeppelin
            // that crossed to its other map is taken out of range for
            // everyone it left behind. Kept, it went on being drawn - hull,
            // machinery, passengers - flying a route it was no longer on.
            if (playerAboardNow || stickyAboard || movementSaysAboard) {
                LOG_INFO("TRANSPORT KEEP guid=0x", std::hex, guid, std::dec,
                         " reason=server out-of-range (SMSG_UPDATE_OBJECT) while the player is aboard",
                         " now=", playerAboardNow,
                         " sticky=", stickyAboard,
                         " movement=", movementSaysAboard);
                continue;
            }
            LOG_INFO("TRANSPORT SERVER REMOVE guid=0x", std::hex, guid, std::dec,
                     " via=SMSG_UPDATE_OBJECT out-of-range list");
        }

        LOG_DEBUG("Entity went out of range: 0x", std::hex, guid, std::dec);
        if (entity->isUnit() && owner_.getCombatHandler()) owner_.getCombatHandler()->unitLeavesView(guid);
        else if (guid == owner_.getTargetGuid()) owner_.setTargetGuidRaw(0);
        // 0x00734fd0: the cast or channel it showed ends with it.
        if (entity->isUnit() && owner_.getSpellHandler()) owner_.getSpellHandler()->unitLeftWorld(guid);
        // The player object's teardown (0x006e6020) whether or not a renderer listens.
        if (entity->getType() == ObjectType::PLAYER) owner_.playerLeftSight(guid);
        forgetUnitState(owner_, *entity, guid);
        // Trigger despawn callbacks before removing entity
        if (entity->getType() == ObjectType::UNIT && owner_.creatureDespawnCallbackRef()) {
            owner_.creatureDespawnCallbackRef()(guid);
        } else if (entity->getType() == ObjectType::PLAYER && owner_.playerDespawnCallbackRef()) {
            owner_.playerDespawnCallbackRef()(guid);
            owner_.otherPlayerVisibleItemEntriesRef().erase(guid);
            owner_.otherPlayerVisibleItemEnchantsRef().erase(guid);
            owner_.otherPlayerVisibleDirtyRef().erase(guid);
            owner_.otherPlayerMoveTimeMsRef().erase(guid);
            owner_.inspectedPlayerItemEntriesRef().erase(guid);
            owner_.inspectedPlayerItemInstancesRef().erase(guid);
        } else if (entity->getType() == ObjectType::GAMEOBJECT && owner_.gameObjectDestroyCallbackRef()) {
            owner_.gameObjectDestroyCallbackRef()(guid);   // 0x004d7230
        } else if (entity->getType() == ObjectType::DYNAMICOBJECT && owner_.dynamicObjectDespawnCallbackRef()) {
            owner_.dynamicObjectDespawnCallbackRef()(guid, false);   // 0x004d7230
        } else if (entity->getType() == ObjectType::CORPSE) {
            corpseGone(guid);
        }
        // The transport's own state goes with the server's word, whether or
        // not a model was ever drawn for it or is still held for an animation.
        if (entity->getType() == ObjectType::GAMEOBJECT) {
            if (auto* tm = owner_.getTransportManager())
                tm->removeTransport(guid, "server out-of-range (SMSG_UPDATE_OBJECT)");
        }
        transportGuids_.erase(guid);
        serverUpdatedTransportGuids_.erase(guid);
        owner_.clearTransportAttachment(guid);
        // 0x007576e0: its riders let go first.
        owner_.capturePointGone(guid);  // 0x0070ca30
        owner_.vehicleGone(guid);
        owner_.vehicleRoster().forget(guid);
        owner_.castVisuals().forget(guid);
        if (owner_.playerTransportGuidRef() == guid) {
            owner_.clearPlayerTransport();
        }
        entityManager.removeEntity(guid);
    }

    // Once, after the whole batch: a vendor sale can take several items out of
    // range together, and rebuilding per item would redraw the bags as many
    // times for one answer.
    if (inventoryChanged) owner_.rebuildOnlineInventory();
}

// ============================================================
// Extracted helper methods
// ============================================================

bool EntityController::getPlayerAppearance(uint64_t guid, uint8_t& outRace,
                                           uint8_t& outGender,
                                           uint32_t& outAppearanceBytes,
                                           uint8_t& outFacial) const {
    auto entity = const_cast<EntityController*>(this)->getEntityManager().getEntity(guid);
    if (!entity) return false;
    // Players only, and this is not a formality. extractPlayerAppearance falls
    // back to scanning the fields for something that *looks* like packed
    // appearance when the named ones are absent, and the test is loose - any
    // field whose four bytes are small enough. On a creature it matches almost
    // immediately, and the answer is race zero with somebody's health for hair.
    //
    // That fallback is safe where it was written, because the spawn path only
    // reaches it after deciding the object is a player. This is a second
    // caller, and it has to decide the same thing for itself.
    if (entity->getType() != ObjectType::PLAYER) return false;
    return extractPlayerAppearance(entity->getFields(), outRace, outGender,
                                   outAppearanceBytes, outFacial);
}

bool EntityController::extractPlayerAppearance(const FlatFieldMap& fields,
                                               uint8_t& outRace,
                                               uint8_t& outGender,
                                               uint32_t& outAppearanceBytes,
                                               uint8_t& outFacial) const {
    outRace = 0;
    outGender = 0;
    outAppearanceBytes = 0;
    outFacial = 0;

    auto readField = [&](uint16_t idx, uint32_t& out) -> bool {
        if (idx == 0xFFFF) return false;
        auto it = fields.find(idx);
        if (it == fields.end()) return false;
        out = it->second;
        return true;
    };

    uint32_t bytes0 = 0;
    uint32_t pbytes = 0;
    uint32_t pbytes2 = 0;

    const uint16_t ufBytes0 = fieldIndex(UF::UNIT_FIELD_BYTES_0);
    const uint16_t ufPbytes = fieldIndex(UF::PLAYER_BYTES);
    const uint16_t ufPbytes2 = fieldIndex(UF::PLAYER_BYTES_2);

    bool haveBytes0 = readField(ufBytes0, bytes0);
    // A field the table names but the map lacks is zero, not unknown. A
    // create block carries only the fields that are set - the update mask
    // skips a zero - over a descriptor the client starts zeroed, so a
    // character whose skin, face, hair style and hair colour are all 0 never
    // receives PLAYER_BYTES, and one with no facial hair and no rest state
    // never receives PLAYER_BYTES_2. Sent to the scan below, each matched the
    // first field small enough - OBJECT_FIELD_GUID's low word - and a player
    // with guid 12 was drawn as skin 12: a skin with no face row and no
    // underwear, so a pink head, and facial hair from the wrong row, so no
    // eye glow. The scan is for a table that does not know the index at all.
    bool havePbytes = readField(ufPbytes, pbytes) || ufPbytes != 0xFFFF;
    bool havePbytes2 = readField(ufPbytes2, pbytes2) || ufPbytes2 != 0xFFFF;

    // Heuristic fallback: Turtle can run with unusual build numbers; if the JSON table is missing,
    // try to locate plausible packed fields by scanning.
    if (!haveBytes0) {
        for (const auto& [idx, v] : fields) {
            uint8_t race = static_cast<uint8_t>(v & 0xFF);
            uint8_t cls = static_cast<uint8_t>((v >> 8) & 0xFF);
            uint8_t gender = static_cast<uint8_t>((v >> 16) & 0xFF);
            uint8_t power = static_cast<uint8_t>((v >> 24) & 0xFF);
            if (race >= 1 && race <= 20 &&
                cls >= 1 && cls <= 20 &&
                gender <= 1 &&
                power <= 10) {
                bytes0 = v;
                haveBytes0 = true;
                break;
            }
        }
    }
    if (!havePbytes) {
        for (const auto& [idx, v] : fields) {
            uint8_t skin = static_cast<uint8_t>(v & 0xFF);
            uint8_t face = static_cast<uint8_t>((v >> 8) & 0xFF);
            uint8_t hair = static_cast<uint8_t>((v >> 16) & 0xFF);
            uint8_t color = static_cast<uint8_t>((v >> 24) & 0xFF);
            if (skin <= 50 && face <= 50 && hair <= 100 && color <= 50) {
                pbytes = v;
                havePbytes = true;
                break;
            }
        }
    }
    if (!havePbytes2) {
        for (const auto& [idx, v] : fields) {
            uint8_t facial = static_cast<uint8_t>(v & 0xFF);
            if (facial <= 100) {
                pbytes2 = v;
                havePbytes2 = true;
                break;
            }
        }
    }

    if (!haveBytes0 || !havePbytes) return false;

    outRace = static_cast<uint8_t>(bytes0 & 0xFF);
    outGender = static_cast<uint8_t>((bytes0 >> 16) & 0xFF);
    outAppearanceBytes = pbytes;
    outFacial = havePbytes2 ? static_cast<uint8_t>(pbytes2 & 0xFF) : 0;
    return true;
}

void EntityController::maybeDetectCoinageIndex(const FlatFieldMap& oldFields,
                                               const FlatFieldMap& newFields) {
    if (owner_.pendingMoneyDeltaRef() == 0 || owner_.pendingMoneyDeltaTimerRef() <= 0.0f) return;
    if (oldFields.empty() || newFields.empty()) return;

    constexpr uint32_t kMaxPlausibleCoinage = 2147483647u;
    std::vector<uint16_t> candidates;
    candidates.reserve(8);

    for (const auto& [idx, newVal] : newFields) {
        auto itOld = oldFields.find(idx);
        if (itOld == oldFields.end()) continue;
        uint32_t oldVal = itOld->second;
        if (newVal < oldVal) continue;
        uint32_t delta = newVal - oldVal;
        if (delta != owner_.pendingMoneyDeltaRef()) continue;
        if (newVal > kMaxPlausibleCoinage) continue;
        candidates.push_back(idx);
    }

    if (candidates.empty()) return;

    uint16_t current = fieldIndex(UF::PLAYER_FIELD_COINAGE);
    uint16_t chosen = candidates[0];
    if (std::find(candidates.begin(), candidates.end(), current) != candidates.end()) {
        chosen = current;
    } else {
        std::sort(candidates.begin(), candidates.end());
        chosen = candidates[0];
    }

    if (chosen != current && current != 0xFFFF) {
        owner_.updateFieldTableRef().setIndex(UF::PLAYER_FIELD_COINAGE, chosen);
        LOG_WARNING("Auto-detected PLAYER_FIELD_COINAGE index: ", chosen, " (was ", current, ")");
    }

    owner_.pendingMoneyDeltaRef() = 0;
    owner_.pendingMoneyDeltaTimerRef() = 0.0f;
}

// ============================================================
// Update type dispatch
// ============================================================

void EntityController::applyUpdateObjectBlock(const UpdateBlock& block, bool& newItemCreated) {
    switch (block.updateType) {
        case UpdateType::CREATE_OBJECT:
        case UpdateType::CREATE_OBJECT2:
            handleCreateObject(block, newItemCreated);
            break;
        case UpdateType::VALUES:
            handleValuesUpdate(block);
            break;
        case UpdateType::MOVEMENT:
            handleMovementUpdate(block);
            break;
        default:
            break;
    }
}

// ============================================================
// Concern-specific helpers
// ============================================================

// Non-player transport child attachment - identical in CREATE/VALUES/MOVEMENT
void EntityController::updateNonPlayerTransportAttachment(const UpdateBlock& block,
                                                           const std::shared_ptr<Entity>& entity,
                                                           ObjectType entityType) {
    // Every unit's vehicle row and seat, the player's own too: the create
    // and movement blocks' UPDATEFLAG_VEHICLE (0x0074c750), and the living
    // movement's transport and seat byte (0x007489c0).
    if (entityType == ObjectType::UNIT || entityType == ObjectType::PLAYER) {
        auto& roster = owner_.vehicleRoster();
        roster.setVehicleId(block.guid, (block.updateFlags & 0x0080) ? block.vehicleId : 0u);
        if (block.updateFlags & 0x0020) {  // UPDATEFLAG_LIVING
            roster.setTransport(block.guid, block.onTransport ? block.transportGuid : 0,
                                block.transportSeat, block.transportO);
            // Its flags2 and pitch, as a movement packet's (+0x7d0, +0x7c0).
            roster.setMoveFlags2(block.guid, block.moveFlags2);
            roster.setPitch(block.guid, block.pitch);
        }
    }
    if (block.guid == owner_.getPlayerGuid()) {
        // Its place in its vehicle, as the others' attachments have theirs.
        if ((block.updateFlags & 0x0020) && block.onTransport && owner_.getMovementHandler())
            owner_.getMovementHandler()->noteSeatOffset(
                block.guid, block.transportGuid, glm::vec3(block.transportX, block.transportY, block.transportZ));
        return;
    }
    // A dynamic object rides one too (UPDATEFLAG_POSITION, 0x004d3890): its
    // place is its offset there (0x00705230 -> 0x004f4230).
    if (entityType != ObjectType::UNIT && entityType != ObjectType::GAMEOBJECT &&
        entityType != ObjectType::DYNAMICOBJECT) {
        return;
    }

    if (block.onTransport && block.transportGuid != 0) {
        const glm::vec3 serverOffset(block.transportX, block.transportY, block.transportZ);
        const bool transportResolved = owner_.getTransportManager() &&
            owner_.getTransportManager()->getTransport(block.transportGuid);
        // Preserve the raw wire offset if the child arrives before its parent
        // transport during a map load. Its coordinate convention depends on
        // whether that parent is an M2 or WMO and can only be decided once the
        // transport has registered.
        glm::vec3 localOffset = transportResolved
            ? owner_.getTransportManager()->serverToTransportLocal(block.transportGuid, serverOffset)
            : serverOffset;
        const bool hasLocalOrientation = (block.updateFlags & 0x0020) != 0; // UPDATEFLAG_LIVING
        // Its facing on the transport as the wire has it (0x009872c0); it
        // was taken negated, the other way round from every other reader.
        owner_.setTransportAttachment(block.guid, entityType, block.transportGuid,
                               localOffset, hasLocalOrientation, block.transportO,
                               !transportResolved);
        if (owner_.getTransportManager() && owner_.getTransportManager()->getTransport(block.transportGuid)) {
            glm::vec3 composed = owner_.getTransportManager()->getPlayerWorldPosition(block.transportGuid, localOffset);
            entity->setPosition(composed.x, composed.y, composed.z, entity->getOrientation());
        }
    } else {
        owner_.clearTransportAttachment(block.guid);
    }
}

//     Rebuild playerAuras from UNIT_FIELD_AURAS (Classic/TBC-era clients).
//     blockFields is used to check if any aura field was updated in this packet.
//     entity->getFields() is used for reading the full accumulated state.
//     Normalises pre-WotLK harmful bit (0x02) to WotLK debuff bit (0x80) so
//     downstream code checking for 0x80 works consistently across expansions.
void EntityController::syncPreWotlkAurasFromFields(const std::shared_ptr<Entity>& entity) {
    if (!isPreWotlk() || !owner_.getSpellHandler()) return;

    const uint16_t ufAuras     = fieldIndex(UF::UNIT_FIELD_AURAS);
    const uint16_t ufAuraFlags = fieldIndex(UF::UNIT_FIELD_AURAFLAGS);
    if (ufAuras == 0xFFFF) return;

    const auto& allFields = entity->getFields();
    bool hasAuraField = false;
    for (const auto& [fk, fv] : allFields) {
        if (fk >= ufAuras && fk < ufAuras + 48) { hasAuraField = true; break; }
    }
    if (!hasAuraField) return;

    owner_.getSpellHandler()->resetPlayerAuras(48);
    uint64_t nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    for (int slot = 0; slot < 48; ++slot) {
        auto it = allFields.find(static_cast<uint16_t>(ufAuras + slot));
        if (it != allFields.end() && it->second != 0) {
            AuraSlot& a = owner_.getSpellHandler()->getPlayerAuraSlotRef(slot);
            a.spellId = it->second;
            // Read aura flag byte: packed 4-per-uint32 at ufAuraFlags
            uint8_t aFlag = 0;
            if (ufAuraFlags != 0xFFFF) {
                auto fit = allFields.find(static_cast<uint16_t>(ufAuraFlags + slot / 4));
                if (fit != allFields.end())
                    aFlag = static_cast<uint8_t>((fit->second >> ((slot % 4) * 8)) & 0xFF);
            }
            // Normalize pre-WotLK harmful bit (0x02) to WotLK debuff bit (0x80)
            // so downstream code checking for 0x80 works consistently.
            if (aFlag & 0x02)
                aFlag = (aFlag & ~0x02) | 0x80;
            a.flags = aFlag;
            a.durationMs = -1;
            a.maxDurationMs = -1;
            a.casterGuid = owner_.getPlayerGuid();
            a.receivedAtMs = nowMs;
        }
    }
    LOG_DEBUG("[pre-WotLK] Rebuilt playerAuras from UNIT_FIELD_AURAS");
    // How many the player actually has, said once. "BuffButton1 - NOT BUILT"
    // means the interface asked UnitAura for the first buff and got nothing,
    // and a character with no buffs is the correct reason for that - this
    // separates it from the interface never having asked.
    static bool saidAuraCount = false;
    if (!saidAuraCount) {
        saidAuraCount = true;
        LOG_WARNING("player auras on first rebuild: ", owner_.getPlayerAuras().size());
    }
    pendingEvents_.emit("UNIT_AURA", {"player"});
    // The 1.12 name for the same news, carrying no unit - which is how a
    // vanilla interface hears that its buffs changed at all.
    pendingEvents_.emit("PLAYER_AURAS_CHANGED", {});
    owner_.announceCompanionChange();
    // Tracking is one of these auras, and the minimap's tracking icon is drawn
    // from whichever tracking spell is active - GetTrackingTexture walks the
    // player's tracking spells and asks exactly this aura list. The icon
    // updates on MINIMAP_UPDATE_TRACKING and nothing else, so it never changed.
    //
    // Here rather than at SetTracking, and that is what makes it complete
    // rather than half: both routes end in the aura arriving, whether the
    // spell was cast from the interface's dropdown or from a button.
    pendingEvents_.emit("MINIMAP_UPDATE_TRACKING", {});
}

// Detect player mount/dismount from UNIT_FIELD_MOUNTDISPLAYID changes
void EntityController::detectPlayerMountChange(uint32_t newMountDisplayId,
                                                const FlatFieldMap& blockFields) {
    // Live-confirmed: CMaNGOS can push a player values-update mid-taxi-flight
    // that zeroes UNIT_FIELD_MOUNTDISPLAYID before the client's own flight
    // simulation actually finishes (same early-completion behavior already
    // seen and guarded for SMSG_DISMOUNT) - obeying it here cut the mount
    // animation while MovementHandler::updateClientTaxi() kept flying the
    // real path for several more seconds. But some cores finalize taxi
    // flights server-side, so a bare "ignore while flying" guard could let
    // the client fly past a genuine server landing if local spline timing
    // ever drifts. Distinguish using the server's own UNIT_FLAG_TAXI_FLIGHT,
    // same as the SMSG_DISMOUNT guard: still set means premature (ignore,
    // let the client spline finish naturally); already cleared means the
    // server considers the flight over (honor it now).
    //
    // A 3.3.5 flight runs on the server's own spline and the mount field is
    // taken as it comes, as the client takes it.
    const bool onRealTaxiFlight = isPreWotlk() && owner_.getMovementHandler() &&
                                  owner_.getMovementHandler()->isOnTaxiFlight();
    if (onRealTaxiFlight && newMountDisplayId == 0) {
        bool serverStillTaxiing = false;
        auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        auto playerUnit = std::dynamic_pointer_cast<Unit>(playerEntity);
        if (playerUnit) {
            serverStillTaxiing = (playerUnit->getUnitFlags() & UNIT_FLAG_TAXI_FLIGHT) != 0;
        }
        const bool nearDestination = owner_.getMovementHandler()->isNearTaxiDestination();
        if (serverStillTaxiing || !nearDestination) {
            owner_.getMovementHandler()->deferServerTaxiCompletion();
            if (!nearDestination) {
                LOG_WARNING("Deferring premature taxi mount clear until landing zone");
            }
            return;
        }
        // Authoritative server completion ahead of our own spline - stop the
        // client flight now rather than snapping to a final waypoint that may
        // not match where the server actually stopped us.
        owner_.getMovementHandler()->finishClientTaxiFlight(/*snapToFinalWaypoint=*/false);
        return;
    }
    uint32_t old = owner_.currentMountDisplayIdRef();

    // A dismount the player just asked for has not reached this field yet: it
    // keeps its old value for a few frames. Taking that at face value put them
    // straight back on the mount, and the restored value then made the server's
    // own SMSG_DISMOUNT read as transient and get discarded - so the mount
    // blinked off, back on, and off again, with the character left holding the
    // seated rider pose in between.
    auto* mh = owner_.getMovementHandler();
    if (newMountDisplayId != 0 && mh && mh->isDismountPending()) {
        return;
    }
    // The server agrees: nothing left to wait for.
    if (newMountDisplayId == 0 && mh) mh->clearDismountPending();

    if (old != 0 && newMountDisplayId == 0) {
        LOG_WARNING("Authoritative mount field cleared: oldDisplay=", old,
                    " casting=", owner_.isCasting(),
                    " channeling=", owner_.isChanneling(),
                    " spell=", owner_.getCurrentCastSpellId());
    }
    owner_.currentMountDisplayIdRef() = newMountDisplayId;
    if (newMountDisplayId != old && owner_.mountCallbackRef()) owner_.mountCallbackRef()(newMountDisplayId);
    // No UNIT_MODEL_CHANGED here: 12340's mount watcher 0x00740450 attaches or
    // drops the mount (0x0073d5d0 / 0x0073d940) without setting the rebuild
    // flag (+0xa30 0x400000) that leads to 0x00730100 -> 0x00618110, the only
    // queued site of the portrait/model events (T573).
    // A flight's mount is no aura's: there is none to look for, nor one to take
    // off the player when the flight is over.
    const uint16_t flagsField = fieldIndex(UF::UNIT_FIELD_FLAGS);
    const auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    const bool flightMount =
        (mh && mh->isOnTaxiFlight()) ||
        (self && flagsField != 0xFFFF && (self->getField(flagsField) & UNIT_FLAG_TAXI_FLIGHT) != 0);
    if (old == 0 && newMountDisplayId != 0 && flightMount) owner_.mountAuraSpellIdRef() = 0;
    if (old == 0 && newMountDisplayId != 0 && !flightMount) {
        // Just mounted - find the mount aura (indefinite duration, self-cast).
        // Prefer the spell the player just cast: the blind scan below keeps the
        // last matching aura, which is as likely to be a racial or a tracking
        // buff as the mount, and the id has to be right or pressing the mount
        // again cannot be recognised as a dismount.
        owner_.mountAuraSpellIdRef() = 0;
        uint32_t justCast = 0;
        if (owner_.getSpellHandler()) {
            justCast = owner_.getSpellHandler()->getLastGroundCastSpellId();
            for (const auto& a : owner_.getSpellHandler()->getPlayerAuras()) {
                if (!a.isEmpty() && a.maxDurationMs < 0 && a.casterGuid == owner_.getPlayerGuid()) {
                    if (justCast != 0 && a.spellId == justCast) {
                        owner_.mountAuraSpellIdRef() = a.spellId;
                        break;
                    }
                    owner_.mountAuraSpellIdRef() = a.spellId;
                }
            }
        }
        // The spell that was cast, before either blind scan gets a turn.
        //
        // Both scans keep whichever indefinite aura they happen to see last,
        // which is as likely to be a racial or a tracking buff as the mount -
        // and on the pre-WotLK path the aura list this checks is often empty, so
        // the cast id was being discarded in favour of a guess. Getting it wrong
        // is not cosmetic: pressing the mount again is recognised as a dismount
        // by comparing against exactly this, so a wrong id dismounted the player
        // and put them straight back on, and the button appeared to do nothing.
        if (justCast != 0) owner_.mountAuraSpellIdRef() = justCast;

        // Pre-WotLK fallback: scan UNIT_FIELD_AURAS from same update block
        if (owner_.mountAuraSpellIdRef() == 0) {
            const uint16_t ufAuras = fieldIndex(UF::UNIT_FIELD_AURAS);
            if (ufAuras != 0xFFFF) {
                for (const auto& [fk, fv] : blockFields) {
                    if (fk >= ufAuras && fk < ufAuras + 48 && fv != 0) {
                        owner_.mountAuraSpellIdRef() = fv;
                        break;
                    }
                }
            }
        }
        LOG_INFO("Mount detected: displayId=", newMountDisplayId, " auraSpellId=", owner_.mountAuraSpellIdRef());
    }
    if (old != 0 && newMountDisplayId == 0) {
        // Only clear the specific mount aura, not all indefinite auras.
        // Previously this cleared every aura with maxDurationMs < 0, which
        // would strip racial passives, tracking, and zone buffs on dismount.
        uint32_t mountSpell = owner_.mountAuraSpellIdRef();
        owner_.mountAuraSpellIdRef() = 0;
        if (mountSpell != 0 && owner_.getSpellHandler()) {
            for (auto& a : owner_.getSpellHandler()->getPlayerAurasMut()) {
                if (!a.isEmpty() && a.spellId == mountSpell) {
                    a = AuraSlot{};
                    break;
                }
            }
        }
    }
}

namespace {
/// A float field arrives as the raw uint32 its bits spell. Named once rather
/// than written out at each of the scale fields -- which two of them still
/// did, in memcpy form, until this was pointed at them.
float bitsToFloat(uint32_t raw) {
    return std::bit_cast<float>(raw);
}

/// The canonical facing a block gives. A game object's is its rotation's
/// (0x0070c310 -> 0x004f4630), which 0x00714250 takes from the block's
/// packed rotation; the stationary orientation beside it is not what the
/// client faces it by.
float blockCanonicalFacing(const UpdateBlock& block) {
    if (block.hasRotation) {
        return core::coords::serverToCanonicalYaw(game_object_rotation::facing(
            game_object_rotation::unpack(block.packedRotation)));
    }
    return core::coords::serverToCanonicalYaw(block.orientation);
}

/// A transport's GAMEOBJECT_PARENTROTATION, when the block touches it - what
/// it is turned by besides its TransportRotation.dbc rows (0x0070dc10).
void applyParentRotation(const UpdateBlock& block, const Entity& entity, TransportManager* tm) {
    const uint16_t first = fieldIndex(UF::GAMEOBJECT_PARENTROTATION);
    if (!tm || first == 0xFFFF) return;
    bool touched = false;
    for (uint16_t i = 0; i < 4; ++i) touched = touched || block.fields.find(static_cast<uint16_t>(first + i)) != block.fields.end();
    if (!touched) return;
    const auto component = [&](uint16_t i) {
        return bitsToFloat(entity.getField(static_cast<uint16_t>(first + i)));
    };
    tm->setParentRotation(block.guid, glm::quat(component(3), component(0), component(1), component(2)));
}

/// A game object keeps the block's rotation for drawing.
void applyBlockRotation(const UpdateBlock& block, Entity& entity) {
    if (block.hasRotation && entity.getType() == ObjectType::GAMEOBJECT) {
        static_cast<GameObject&>(entity).setRotation(
            game_object_rotation::unpack(block.packedRotation));
    }
}
}  // namespace

// Resolve cached field indices once per handler call.
EntityController::UnitFieldIndices EntityController::UnitFieldIndices::resolve() {
    return UnitFieldIndices{
        .health = fieldIndex(UF::UNIT_FIELD_HEALTH),
        .maxHealth = fieldIndex(UF::UNIT_FIELD_MAXHEALTH),
        .powerBase = fieldIndex(UF::UNIT_FIELD_POWER1),
        .maxPowerBase = fieldIndex(UF::UNIT_FIELD_MAXPOWER1),
        .level = fieldIndex(UF::UNIT_FIELD_LEVEL),
        .faction = fieldIndex(UF::UNIT_FIELD_FACTIONTEMPLATE),
        .flags = fieldIndex(UF::UNIT_FIELD_FLAGS),
        .dynFlags = fieldIndex(UF::UNIT_DYNAMIC_FLAGS),
        .auraState = fieldIndex(UF::UNIT_FIELD_AURASTATE),
        .displayId = fieldIndex(UF::UNIT_FIELD_DISPLAYID),
        .mountDisplayId = fieldIndex(UF::UNIT_FIELD_MOUNTDISPLAYID),
        .npcFlags = fieldIndex(UF::UNIT_NPC_FLAGS),
        .npcEmoteState = fieldIndex(UF::UNIT_NPC_EMOTESTATE),
        // In the struct's own order: this is an aggregate initializer, so a
        // pair added in the wrong place here silently assigns two other fields.
        .boundingRadius = fieldIndex(UF::UNIT_FIELD_BOUNDINGRADIUS),
        .combatReach = fieldIndex(UF::UNIT_FIELD_COMBATREACH),
        .bytes0 = fieldIndex(UF::UNIT_FIELD_BYTES_0),
        .bytes1 = fieldIndex(UF::UNIT_FIELD_BYTES_1),
        .petXp = fieldIndex(UF::UNIT_FIELD_PETEXPERIENCE),
        .petNextLevelXp = fieldIndex(UF::UNIT_FIELD_PETNEXTLEVELEXP),
        .stat0 = fieldIndex(UF::UNIT_FIELD_STAT0),
        .resistances = fieldIndex(UF::UNIT_FIELD_RESISTANCES),
        .attackPower = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER),
        .minDamage = fieldIndex(UF::UNIT_FIELD_MINDAMAGE),
        .maxDamage = fieldIndex(UF::UNIT_FIELD_MAXDAMAGE),
        .rangedDamage = fieldIndex(UF::UNIT_FIELD_MINRANGEDDAMAGE),
        .attackTime = fieldIndex(UF::UNIT_FIELD_BASEATTACKTIME),
        .rangedAttackPower = fieldIndex(UF::UNIT_FIELD_RANGED_ATTACK_POWER)
    };
}

EntityController::PlayerFieldIndices EntityController::PlayerFieldIndices::resolve() {
    return PlayerFieldIndices{
        .xp = fieldIndex(UF::PLAYER_XP),
        .nextXp = fieldIndex(UF::PLAYER_NEXT_LEVEL_XP),
        .restedXp = fieldIndex(UF::PLAYER_REST_STATE_EXPERIENCE),
        .level = fieldIndex(UF::UNIT_FIELD_LEVEL),
        .coinage = fieldIndex(UF::PLAYER_FIELD_COINAGE),
        .honor = fieldIndex(UF::PLAYER_FIELD_HONOR_CURRENCY),
        .arena = fieldIndex(UF::PLAYER_FIELD_ARENA_CURRENCY),
        .playerFlags = fieldIndex(UF::PLAYER_FLAGS),
        .armor = fieldIndex(UF::UNIT_FIELD_RESISTANCES),
        .pBytes = fieldIndex(UF::PLAYER_BYTES),
        .pBytes2 = fieldIndex(UF::PLAYER_BYTES_2),
        .chosenTitle = fieldIndex(UF::PLAYER_CHOSEN_TITLE),
        .pFieldBytes = fieldIndex(UF::PLAYER_FIELD_BYTES),
        .stats = {fieldIndex(UF::UNIT_FIELD_STAT0), fieldIndex(UF::UNIT_FIELD_STAT1),
         fieldIndex(UF::UNIT_FIELD_STAT2), fieldIndex(UF::UNIT_FIELD_STAT3),
         fieldIndex(UF::UNIT_FIELD_STAT4)},
        .meleeAP = fieldIndex(UF::UNIT_FIELD_ATTACK_POWER),
        .rangedAP = fieldIndex(UF::UNIT_FIELD_RANGED_ATTACK_POWER),
        .spDmg1 = fieldIndex(UF::PLAYER_FIELD_MOD_DAMAGE_DONE_POS),
        .healBonus = fieldIndex(UF::PLAYER_FIELD_MOD_HEALING_DONE_POS),
        .blockPct = fieldIndex(UF::PLAYER_BLOCK_PERCENTAGE),
        .dodgePct = fieldIndex(UF::PLAYER_DODGE_PERCENTAGE),
        .parryPct = fieldIndex(UF::PLAYER_PARRY_PERCENTAGE),
        .critPct = fieldIndex(UF::PLAYER_CRIT_PERCENTAGE),
        .rangedCritPct = fieldIndex(UF::PLAYER_RANGED_CRIT_PERCENTAGE),
        .sCrit1 = fieldIndex(UF::PLAYER_SPELL_CRIT_PERCENTAGE1),
        .rating1 = fieldIndex(UF::PLAYER_FIELD_COMBAT_RATING_1),
        .expertise = fieldIndex(UF::PLAYER_EXPERTISE),
        .offhandExpertise = fieldIndex(UF::PLAYER_OFFHAND_EXPERTISE),
        // Mana is power index 0, so the flat modifier and its interrupted
        // (while-casting) twin sit at the base of each seven-wide array.
        .manaRegen = fieldIndex(UF::UNIT_FIELD_POWER_REGEN_FLAT_MODIFIER),
        .manaRegenCasting = fieldIndex(UF::UNIT_FIELD_POWER_REGEN_INTERRUPTED_FLAT_MODIFIER)
    };
}

// Create the appropriate Entity subclass from the block's object type.
std::shared_ptr<Entity> EntityController::createEntityFromBlock(const UpdateBlock& block) {
    switch (block.objectType) {
        case ObjectType::PLAYER:
            return std::make_shared<Player>(block.guid);
        case ObjectType::UNIT:
            return std::make_shared<Unit>(block.guid);
        case ObjectType::GAMEOBJECT:
            return std::make_shared<GameObject>(block.guid);
        default: {
            auto entity = std::make_shared<Entity>(block.guid);
            entity->setType(block.objectType);
            return entity;
        }
    }
}

//     Track player-on-transport state from movement blocks.
//     Consolidates near-identical logic from CREATE and MOVEMENT handlers.
//     When updateMovementInfoPos is true (MOVEMENT), movementInfo.x/y/z are set
//     to the raw canonical position when not on a resolved transport.
//     When false (CREATE), movementInfo is only set for resolved transport positions.
void EntityController::applyPlayerTransportState(const UpdateBlock& block,
                                                   const std::shared_ptr<Entity>& entity,
                                                   const glm::vec3& canonicalPos,
                                                   bool updateMovementInfoPos) {
    // Reject server-pushed position corrections to near-origin on map 0.
    // The server stores a corrupted position from a faulty area-trigger
    // destination; accepting it lets heartbeats reinforce the bad save.
    auto positionIsBad = [&](float x, float y, float z) {
        return isCorruptOriginPosition(owner_.getCurrentMapId(), x, y, z);
    };

    // What the server says about the player and transports, when it changes.
    //
    // The attach below is the only way a WMO transport ever picks the player
    // up, and it is gated entirely on this flag. "The zeppelin leaves without
    // me" is either this flag never arriving or the attach being refused
    // underneath it, and neither said anything at all.
    {
        static uint32_t lastFlags = 0xFFFFFFFFu;
        if (block.moveFlags != lastFlags) {
            lastFlags = block.moveFlags;
            LOG_WARNING("Player moveFlags=0x", std::hex, block.moveFlags, std::dec,
                        " onTransport=", block.onTransport ? 1 : 0,
                        " transportGuid=0x", std::hex, block.transportGuid, std::dec);
        }
    }

    if (block.onTransport) {
        // Convert transport offset from server → canonical coordinates
        glm::vec3 serverOffset(block.transportX, block.transportY, block.transportZ);
        glm::vec3 canonicalOffset = owner_.getTransportManager()
            ? owner_.getTransportManager()->serverToTransportLocal(block.transportGuid, serverOffset)
            : core::coords::serverToCanonical(serverOffset);
        owner_.setPlayerOnTransport(block.transportGuid, canonicalOffset);
        // Its model is still to come: the player waits for it.
        if (transport_local::isTransportGuid(block.transportGuid) && owner_.getTransportManager() &&
            !owner_.getTransportManager()->getTransport(block.transportGuid))
            owner_.awaitPlayerTransport(block.transportGuid, serverOffset, block.transportO);
        if (owner_.getTransportManager() && owner_.getTransportManager()->getTransport(owner_.playerTransportGuidRef())) {
            glm::vec3 composed = owner_.getTransportManager()->getPlayerWorldPosition(owner_.playerTransportGuidRef(), owner_.playerTransportOffsetRef());
            // Facing the transport's way plus its own on it (0x009872c0 ->
            // 0x004f42a0), as the heartbeat sends it back.
            const float facing = transport_local::worldYaw(
                *owner_.getTransportManager()->transportFacing(owner_.playerTransportGuidRef()), block.transportO);
            entity->setPosition(composed.x, composed.y, composed.z, facing);
            if (updateMovementInfoPos) owner_.movementInfoRef().orientation = facing;
            owner_.movementInfoRef().x = composed.x;
            owner_.movementInfoRef().y = composed.y;
            owner_.movementInfoRef().z = composed.z;
        } else if (updateMovementInfoPos) {
            if (positionIsBad(canonicalPos.x, canonicalPos.y, canonicalPos.z)) {
                LOG_WARNING("REJECTED player UPDATE_OBJECT to near-origin canonical=(",
                            canonicalPos.x, ", ", canonicalPos.y, ", ", canonicalPos.z, ")");
            } else {
                owner_.movementInfoRef().x = canonicalPos.x;
                owner_.movementInfoRef().y = canonicalPos.y;
                owner_.movementInfoRef().z = canonicalPos.z;
            }
        }
        LOG_INFO("Player on transport: 0x", std::hex, owner_.playerTransportGuidRef(), std::dec,
                " offset=(", owner_.playerTransportOffsetRef().x, ", ", owner_.playerTransportOffsetRef().y,
                ", ", owner_.playerTransportOffsetRef().z, ")");
    } else {
        owner_.forgetPendingPlayerTransport();
        if (updateMovementInfoPos) {
            if (positionIsBad(canonicalPos.x, canonicalPos.y, canonicalPos.z)) {
                LOG_WARNING("REJECTED player UPDATE_OBJECT to near-origin canonical=(",
                            canonicalPos.x, ", ", canonicalPos.y, ", ", canonicalPos.z, ")");
            } else {
                owner_.movementInfoRef().x = canonicalPos.x;
                owner_.movementInfoRef().y = canonicalPos.y;
                owner_.movementInfoRef().z = canonicalPos.z;
            }
        }
        // Don't clear client-detected transport boarding. The server does not know
        // about locally animated M2 trams or TaxiPathNode WMO ships until our next
        // movement heartbeat publishes the attachment.
        bool isClientAnimatedTransport = false;
        if (owner_.playerTransportGuidRef() != 0 && owner_.getTransportManager()) {
            auto* tr = owner_.getTransportManager()->getTransport(owner_.playerTransportGuidRef());
            // The same question the boarding check asks, asked the same way:
            // these three used to spell the condition out separately and a
            // rider admitted by one would be thrown off by another.
            isClientAnimatedTransport = tr && tr->carriesRiders();
        }
        if (owner_.playerTransportGuidRef() != 0 && !isClientAnimatedTransport) {
            LOG_INFO("Player left transport");
            owner_.clearPlayerTransport();
        }
    }
}

//     Apply unit fields during CREATE - sets health/power/level/flags/displayId/etc.
//     Returns true if the entity is initially dead (health=0 or DYNFLAG_DEAD).
bool EntityController::applyUnitFieldsOnCreate(const UpdateBlock& block,
                                                 std::shared_ptr<Unit>& unit,
                                                 const UnitFieldIndices& ufi) {
    bool unitInitiallyDead = false;
    for (const auto& [key, val] : block.fields) {
        // Check all specific fields BEFORE power/maxpower range checks.
        // In Classic, power indices (23-27) are adjacent to maxHealth (28),
        // and maxPower indices (29-33) are adjacent to level (34) and faction (35).
        // A range check like "key >= powerBase && key < powerBase+7" would
        // incorrectly capture maxHealth/level/faction in Classic's tight layout.
        // No unit events here: 12340 puts the field watchers on a unit only
        // after its create (0x00720960 -> 0x00614190 from the create path
        // 0x00730000 / 0x00740000), and a watcher raises only for a value
        // that moves later - the create's own values raise nothing. The
        // portrait and model events come when the model is built (0x00730100).

        if (key == ufi.health) {
            unit->setHealth(val);
            if ((block.objectType == ObjectType::UNIT ||
                 block.objectType == ObjectType::PLAYER) && val == 0) {
                unitInitiallyDead = true;
            }
            if (block.guid == owner_.getPlayerGuid() && val == 0) {
                owner_.playerDeadRef() = true;
                LOG_INFO("Player logged in dead");
            }
        } else if (key == ufi.maxHealth) {
            unit->setMaxHealth(val);
        }
        else if (key == ufi.level) {
            unit->setLevel(val);
        } else if (key == ufi.faction) {
            unit->setFactionTemplate(val);
        }
        else if (key == ufi.flags) {
            unit->setUnitFlags(val);
        }
        else if (ufi.auraState != 0xFFFF && key == ufi.auraState) {
            unit->setAuraState(val);
        }
        else if (key == ufi.bytes0) {
            unit->setPowerType(static_cast<uint8_t>((val >> 24) & 0xFF));
        } else if (key == ufi.boundingRadius) {
            unit->setBoundingRadius(bitsToFloat(val));
        } else if (key == ufi.combatReach) {
            unit->setCombatReach(bitsToFloat(val));
        } else if (key == ufi.displayId) {
            unit->setDisplayId(val);
        }
        else if (key == ufi.npcFlags) { unit->setNpcFlags(val); }
        else if (key == ufi.npcEmoteState) { unit->setNpcEmoteState(val); }
        else if (ufi.bytes1 != 0xFFFF && key == ufi.bytes1) {
            // A unit created sitting, sleeping, kneeling or feigning a corpse
            // (creature_addon.bytes1) - the spawn pose reads it from here.
            unit->setStandState(static_cast<uint8_t>(val & 0xFF));
        }
        else if (key == ufi.dynFlags) {
            unit->setDynamicFlags(val);
            if ((block.objectType == ObjectType::UNIT ||
                 block.objectType == ObjectType::PLAYER) &&
                ((val & UNIT_DYNFLAG_DEAD) != 0 || (val & UNIT_DYNFLAG_LOOTABLE) != 0)) {
                unitInitiallyDead = true;
            }
        }
        // Power/maxpower range checks AFTER all specific fields
        else if (key >= ufi.powerBase && key < ufi.powerBase + 7) {
            const auto powerType = static_cast<uint8_t>(key - ufi.powerBase);
            unit->setPowerByType(powerType, val);
        } else if (key >= ufi.maxPowerBase && key < ufi.maxPowerBase + 7) {
            const auto powerType = static_cast<uint8_t>(key - ufi.maxPowerBase);
            unit->setMaxPowerByType(powerType, val);
        }
        else if (key == ufi.mountDisplayId) {
            if (block.guid == owner_.getPlayerGuid()) {
                detectPlayerMountChange(val, block.fields);
            } else if ((block.objectType == ObjectType::PLAYER || block.objectType == ObjectType::UNIT) &&
                       owner_.otherPlayerMountCallbackRef()) {
                // A creature rides as a player does (0x00740450).
                owner_.otherPlayerMountCallbackRef()(block.guid, val);
            }
            unit->setMountDisplayId(val);
        }
    }
    applyPlayerShapeshiftForm(block);
    notePlayerPvpByte(block, true);
    // The predicted powers start as the fields (0x0071c320).
    unit->resetPredictedPower();
    // Initial update masks commonly omit fields whose value is zero. A dead unit
    // can therefore arrive without UNIT_FIELD_HEALTH even though its default
    // client-side health is zero; the dynamic corpse bits remain authoritative.
    if ((block.objectType == ObjectType::UNIT || block.objectType == ObjectType::PLAYER) &&
        isUnitCorpseState(unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags())) {
        unitInitiallyDead = true;
    }
    return unitInitiallyDead;
}

// The player's form is UNIT_FIELD_BYTES_2 byte 3 in WotLK (+0x1d3, read by
// 0x0071af70); 0x006da130 is the handler the client puts on it.
void EntityController::applyPlayerShapeshiftForm(const UpdateBlock& block) {
    if (block.guid != owner_.getPlayerGuid() || isPreWotlk()) return;
    const uint16_t bytes2 = fieldIndex(UF::UNIT_FIELD_BYTES_2);
    if (bytes2 == 0xFFFF) return;
    const auto it = block.fields.find(bytes2);
    if (it == block.fields.end()) return;
    const auto events = owner_.setPlayerShapeshiftForm(static_cast<uint8_t>(it->second >> 24));
    // A form changed: 0x006da130 ends with the whole 0x0053cf10 (the bars'
    // usability 0x005aa470, the reactive spells, UPDATE_SHAPESHIFT_USABLE,
    // SPELL_UPDATE_USABLE), then the rest of formChangeEvents.
    if (!events.empty()) pendingEvents_.emit(GameHandler::kNoticeCastCheck);
    for (const char* event : events)
        if (std::string_view(event) != "SPELL_UPDATE_USABLE") pendingEvents_.emit(event);
}

void EntityController::notePlayerPvpByte(const UpdateBlock& block, bool isCreate) {
    if (block.guid != owner_.getPlayerGuid() || isPreWotlk()) return;
    const uint16_t bytes2 = fieldIndex(UF::UNIT_FIELD_BYTES_2);
    if (bytes2 == 0xFFFF) return;
    const auto it = block.fields.find(bytes2);
    if (it == block.fields.end()) return;
    const int now = static_cast<int>((it->second >> 8) & 0xFF);
    const int was = lastPlayerPvpByte_;
    lastPlayerPvpByte_ = now;
    if (!isCreate && was >= 0 && was != now && (now & 0x1) != 0) owner_.triggerTutorial(0x1f);
}

// The rest of 0x00614190's table (event id = unit field index below 0x8e):
// UNIT_ATTACK_SPEED 0x38/0x39, UNIT_RANGEDDAMAGE 0x3a and 0x7b/0x7c,
// UNIT_DAMAGE 0x40-0x43, UNIT_PET_EXPERIENCE 0x47/0x48, UNIT_STATS 0x4e-0x52
// and 0x8b, UNIT_RESISTANCES 0x5d-0x71 (the resistances and both buff mod
// runs), UNIT_ATTACK_POWER 0x75-0x77, UNIT_RANGED_ATTACK_POWER 0x78-0x7a, and
// UNIT_MANA on the two power cost runs 0x7d / 0x84, each one watcher of 0x1c
// bytes. Every unit, every token (0x0060c240 -> 0x0060bf10).
static std::vector<UnitEventRun> unitEventRuns() {
    const auto one = [](UF field, const char* event) { return UnitEventRun{fieldIndex(field), 1, event, false}; };
    const auto run = [](UF field, uint16_t count, const char* event, bool whole) {
        return UnitEventRun{fieldIndex(field), count, event, whole};
    };
    return {one(UF::UNIT_FIELD_BASEATTACKTIME, "UNIT_ATTACK_SPEED"),
            one(UF::UNIT_FIELD_OFFHANDATTACKTIME, "UNIT_ATTACK_SPEED"),
            one(UF::UNIT_FIELD_RANGEDATTACKTIME, "UNIT_RANGEDDAMAGE"),
            one(UF::UNIT_FIELD_MINDAMAGE, "UNIT_DAMAGE"),
            one(UF::UNIT_FIELD_MAXDAMAGE, "UNIT_DAMAGE"),
            one(UF::UNIT_FIELD_MINOFFHANDDAMAGE, "UNIT_DAMAGE"),
            one(UF::UNIT_FIELD_MAXOFFHANDDAMAGE, "UNIT_DAMAGE"),
            one(UF::UNIT_FIELD_PETEXPERIENCE, "UNIT_PET_EXPERIENCE"),
            one(UF::UNIT_FIELD_PETNEXTLEVELEXP, "UNIT_PET_EXPERIENCE"),
            one(UF::UNIT_FIELD_STAT0, "UNIT_STATS"),
            one(UF::UNIT_FIELD_STAT1, "UNIT_STATS"),
            one(UF::UNIT_FIELD_STAT2, "UNIT_STATS"),
            one(UF::UNIT_FIELD_STAT3, "UNIT_STATS"),
            one(UF::UNIT_FIELD_STAT4, "UNIT_STATS"),
            run(UF::UNIT_FIELD_RESISTANCES, 7, "UNIT_RESISTANCES", false),
            run(UF::UNIT_FIELD_RESISTANCEBUFFMODSPOSITIVE, 7, "UNIT_RESISTANCES", false),
            run(UF::UNIT_FIELD_RESISTANCEBUFFMODSNEGATIVE, 7, "UNIT_RESISTANCES", false),
            one(UF::UNIT_FIELD_ATTACK_POWER, "UNIT_ATTACK_POWER"),
            one(UF::UNIT_FIELD_ATTACK_POWER_MODS, "UNIT_ATTACK_POWER"),
            one(UF::UNIT_FIELD_ATTACK_POWER_MULTIPLIER, "UNIT_ATTACK_POWER"),
            one(UF::UNIT_FIELD_RANGED_ATTACK_POWER, "UNIT_RANGED_ATTACK_POWER"),
            one(UF::UNIT_FIELD_RANGED_ATTACK_POWER_MODS, "UNIT_RANGED_ATTACK_POWER"),
            one(UF::UNIT_FIELD_RANGED_ATTACK_POWER_MULTIPLIER, "UNIT_RANGED_ATTACK_POWER"),
            one(UF::UNIT_FIELD_MINRANGEDDAMAGE, "UNIT_RANGEDDAMAGE"),
            one(UF::UNIT_FIELD_MAXRANGEDDAMAGE, "UNIT_RANGEDDAMAGE"),
            run(UF::UNIT_FIELD_POWER_COST_MODIFIER, 7, "UNIT_MANA", true),
            run(UF::UNIT_FIELD_POWER_COST_MULTIPLIER, 7, "UNIT_MANA", true),
            one(UF::UNIT_FIELD_MAXHEALTHMODIFIER, "UNIT_STATS")};
}

// Feign Death sets UNIT_DYNFLAG_DEAD and takes it away again with health
// untouched; TBC and later also set UNIT_FLAG2_FEIGN_DEATH beside it. Read as a
// death, it raised the release spirit popup, and its end a resurrection.
static bool isFeigningDeath(const Entity& entity, const Unit& unit) {
    constexpr uint32_t UNIT_FLAG2_FEIGN_DEATH = 0x1;
    const uint16_t flags2 = fieldIndex(UF::UNIT_FIELD_FLAGS_2);
    return (flags2 != 0xFFFF && (entity.getField(flags2) & UNIT_FLAG2_FEIGN_DEATH) != 0) ||
           unit.getHealth() > 0;
}

// The player's death, for the health==0 and the dynFlags UNIT_DYNFLAG_DEAD
// paths both. No corpse yet: there is one to walk to from the release on, and
// MSG_CORPSE_QUERY says where (GameHandler::refreshCorpsePlace).
void EntityController::markPlayerDead(const char* source) {
    owner_.playerDeadRef() = true;
    owner_.releasedSpiritRef() = false;
    // The release countdown is stamped here, not asked for later: the original
    // decides it in the same breath as the death (FUN_006dc070 beside the rest
    // of 0x006dc0f0), and the interface reads it from its PLAYER_DEAD handler,
    // which this fires further out.
    owner_.decideReleaseTimer();
    // The same branch cancels the player's own pending casts (0x00809ac0).
    if (auto* spells = owner_.getSpellHandler()) spells->cancelOwnCasts();
    LOG_INFO("Player died (", source, ")");
}

// 3c: Apply unit fields during VALUES update - tracks health/power/display changes
//     and fires events for transitions (death, resurrect, level up, etc.).
EntityController::UnitFieldUpdateResult EntityController::applyUnitFieldsOnUpdate(
        const UpdateBlock& block, const std::shared_ptr<Entity>& entity,
        std::shared_ptr<Unit>& unit, const UnitFieldIndices& ufi) {
    UnitFieldUpdateResult result;
    result.oldDisplayId = unit->getDisplayId();
    uint32_t oldHealth = unit->getHealth();
    // The pet's (and every unit's) stat, damage, swing, attack power and
    // experience fields raise their events from the field table
    // (unitEventRuns, onValuesUpdate); only the pet caches are kept here.
    bool powerTypeMoved = false;
    uint8_t powersMoved = 0, maxPowersMoved = 0;
    for (const auto& [key, val] : block.fields) {
        if (key == ufi.health) {
            unit->setHealth(val);
            // A unit dying in front of the client is a combat log entry
            // (0x007489c0 -> 0x007561e0), once, as its health runs out.
            if (val == 0 && oldHealth != 0) owner_.combatLogFeed().unitDied(block.guid);
            // The player's pending casts at it fail TARGETS_DEAD
            // (0x00729220 -> 0x008063e0(guid, 0x6d)) - not for a group member
            // flagged dead (dynamic 0x20, 0x00512a30): a resurrection on the
            // way stays.
            if (val == 0 && oldHealth != 0) {
                const auto dyn = block.fields.find(ufi.dynFlags);
                const uint32_t dynFlags = dyn != block.fields.end() ? dyn->second : unit->getDynamicFlags();
                const auto& party = owner_.getPartyData();
                const bool grouped = std::any_of(party.members.begin(), party.members.end(),
                    [&](const GroupMember& m) { return m.guid == block.guid; });
                if (!((dynFlags & 0x20u) != 0 && grouped))
                    if (auto* spells = owner_.getSpellHandler()) spells->cancelCastsAtTarget(block.guid, 0x6d);
            }
            // Then the target dying ends a repeating shot, the server told
            // (0x00729220 -> 0x0071ee70 -> 0x00807560(1)) - after 0x008063e0,
            // so a Shoot still pending at it fails TARGETS_DEAD, not quietly.
            if (val == 0 && oldHealth != 0 && block.guid == owner_.getTargetGuid())
                owner_.stopAutoRepeat(true);
            // A party member dying is said: ERR_PLAYER_DIED_S with the name,
            // a system line (0x00729220 -> 0x006dc0f0) - another player in
            // one of the party's slots (0x0052c680: the player's own
            // subgroup), not one dynamically flagged dead (0x20) already.
            if (val == 0 && oldHealth != 0 && entity->getType() == ObjectType::PLAYER &&
                block.guid != owner_.getPlayerGuid() &&
                (unit->getDynamicFlags() & 0x20u) == 0) {
                const auto& party = owner_.getPartyData();
                const bool inParty = std::any_of(party.members.begin(), party.members.end(),
                    [&](const GroupMember& m) { return m.guid == block.guid && m.subGroup == party.subGroup; });
                if (inParty) {
                    const std::string who = owner_.lookupName(block.guid);
                    if (!who.empty())
                        owner_.addSystemChatMessage(interfaceFormat("ERR_PLAYER_DIED_S", "%s has died.", {who}));
                }
            }
            if (val == 0) {
                if (owner_.getCombatHandler() && block.guid == owner_.getCombatHandler()->getAutoAttackTargetGuid()) {
                    owner_.stopAutoAttack();
                }
                if (owner_.getCombatHandler()) owner_.getCombatHandler()->removeHostileAttacker(block.guid);
                if (block.guid == owner_.getPlayerGuid()) {
                    markPlayerDead("health=0");
                    owner_.stopAutoAttack();
                    pendingEvents_.emit("PLAYER_DEAD", {});
                }
                if ((entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) && owner_.npcDeathCallbackRef()) {
                    if (oldHealth != 0 && owner_.unitDiedCallbackRef()) owner_.unitDiedCallbackRef()(block.guid);
                    owner_.npcDeathCallbackRef()(block.guid);
                    result.npcDeathNotified = true;
                }
            } else if (oldHealth == 0 && val > 0) {
                if (block.guid == owner_.getPlayerGuid()) {
                    // 0x0073d530: health come back, a ghost's included - the
                    // ghost itself is PLAYER_FLAGS' to tell of. A corpse
                    // brought back where it lay ends the resurrection asked
                    // for (T539: it stayed pending till the next map).
                    owner_.playerDeadRef() = false;
                    owner_.resurrectPendingRef() = false;
                    LOG_INFO("Player has health again");
                    pendingEvents_.emit("PLAYER_ALIVE", {});
                }
                if ((entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) && owner_.npcRespawnCallbackRef()) {
                    owner_.npcRespawnCallbackRef()(block.guid);
                    result.npcRespawnNotified = true;
                }
            }
        // Specific fields checked BEFORE power/maxpower range checks
        // (Classic packs maxHealth/level/faction adjacent to power indices)
        } else if (key == ufi.maxHealth) {
            unit->setMaxHealth(val);
        }
        else if (key == ufi.bytes0) {
            uint8_t oldPT = unit->getPowerType();
            unit->setPowerType(static_cast<uint8_t>((val >> 24) & 0xFF));
            if (unit->getPowerType() != oldPT) powerTypeMoved = true;
        } else if (key == ufi.flags) {
            uint32_t oldFlags = unit->getUnitFlags();
            unit->setUnitFlags(val);
            // 0x0073c330: turned not selectable, it is forgotten (0x00524350).
            if (unit_target::forgottenOnFlags(oldFlags, val) && owner_.getCombatHandler())
                owner_.getCombatHandler()->forgetUnit(block.guid);
            // UNIT_FIELD_FLAGS is the server's authoritative combat state. Spell-only
            // attackers do not necessarily produce SMSG_ATTACKSTOP, so retaining them
            // after this bit clears leaves the client permanently "in combat".
            if (block.guid == owner_.getPlayerGuid() &&
                (oldFlags & UNIT_FLAG_IN_COMBAT) != 0 &&
                (val & UNIT_FLAG_IN_COMBAT) == 0 && owner_.getCombatHandler()) {
                owner_.getCombatHandler()->clearHostileAttackers();
            }
            // Entering and leaving combat, which the interface names after the
            // health regeneration that stops and starts with it. Registered for
            // seven times across FrameXML and the addons and fired by nothing:
            // it is how a panel knows to lock itself, and how anything that
            // must not change mid-fight finds out the fight has started.
            if (block.guid == owner_.getPlayerGuid()) {
                const bool was = (oldFlags & UNIT_FLAG_IN_COMBAT) != 0;
                const bool now = (val & UNIT_FLAG_IN_COMBAT) != 0;
                if (was != now) {
                    pendingEvents_.emit(now ? "PLAYER_REGEN_DISABLED"
                                            : "PLAYER_REGEN_ENABLED", {});
                    // 0x00524600: then the key binding mode (0x005206e0),
                    // UPDATE_BINDINGS when it moves.
                    if (owner_.moveBindingMode(now)) pendingEvents_.emit("UPDATE_BINDINGS", {});
                }
            }
            // 0x0073c330: the player's pet (charmed or else summoned by the
            // player) going in and out of combat, UNIT_FLAG_PET_IN_COMBAT
            // (0x800), is PET_ATTACK_START / PET_ATTACK_STOP (0x005d30a0).
            if (((oldFlags ^ val) & 0x800u) != 0) {
                auto guidAt = [&](UF low) -> uint64_t {
                    const uint16_t i = fieldIndex(low);
                    if (i == 0xFFFF) return 0;
                    return unit->getField(i) | (static_cast<uint64_t>(unit->getField(static_cast<uint16_t>(i + 1))) << 32);
                };
                uint64_t master = guidAt(UF::UNIT_FIELD_CHARMEDBY);
                if (master == 0) master = guidAt(UF::UNIT_FIELD_SUMMONEDBY_LO);
                if (master != 0 && master == owner_.getPlayerGuid()) {
                    owner_.setPetAttacking((val & 0x800u) != 0);
                    pendingEvents_.emit((val & 0x800u) ? "PET_ATTACK_START" : "PET_ATTACK_STOP", {});
                }
            }
            // Skinnable, or no longer.
            if (((oldFlags ^ val) & 0x4000000u) != 0) owner_.noteUnitTooltip(block.guid);
        }
        else if (ufi.auraState != 0xFFFF && key == ufi.auraState) {
            const uint32_t oldAuraState = unit->getAuraState();
            unit->setAuraState(val);
            // The client watches this dword - 0x004d5ba0(3,0xdc,4,FUN_00716810,…),
            // and 0xdc is field 61 with the blob running six dwords behind the
            // wire index - and its watcher answers for two units only: the
            // player, and whoever is targeted now (DAT_00bd07b0's pair, the one
            // a new target pushes up into DAT_00bd07b8 as target-of-target).
            // Either way it runs the action usability rescan 0x0053cf10, which
            // leaves SPELL_UPDATE_USABLE (0xf5) behind whatever it found, and
            // then names PET_BAR_UPDATE_USABLE (0x15e). The second is the one
            // with a listener in the shipped interface - petactionbarframe.lua
            // :47 redraws the pet bar's grey on it, and has no other route from
            // a mount or a stance - while the first is one FrameXML ignores and
            // addons do not, so both are fired as the watcher fires them.
            //
            // The dword is the mount / stealth / dead / charm / shape mask, so
            // these are the changes that grey and ungrey a whole action bar
            // without the realm ever touching the spells on it: mounting,
            // dying, a druid's or rogue's stance, a charm landing. WoWee's
            // usability answers already read the state as it is asked
            // (0x0053cf10's equivalent recomputes nothing), so what was missing
            // was the asking - the buttons kept their old answers until some
            // other event happened to walk them.
            if (val != oldAuraState &&
                (block.guid == owner_.getPlayerGuid() || block.guid == owner_.getTargetGuid())) {
                // The rescan goes first, and inside it the stance bar: the
                // client's 0x0053cf10 sets one flag across its whole form loop,
                // names UPDATE_SHAPESHIFT_USABLE (0x17a) if any button changed
                // its mind, and only then SPELL_UPDATE_USABLE (0xf5). The
                // watcher's own 0x15e comes last, after the rescan returns.
                // Ahead of all of it the bars' usability (0x005aa470).
                pendingEvents_.emit(GameHandler::kNoticeActionUsability);
                for (const std::string& name : owner_.reactiveSpellsRescan())
                    pendingEvents_.emit("COMBAT_TEXT_UPDATE", {"SPELL_ACTIVE", name});
                if (owner_.shapeshiftCastabilityChanged())
                    pendingEvents_.emit("UPDATE_SHAPESHIFT_USABLE", {});
                pendingEvents_.emit("SPELL_UPDATE_USABLE", {});
                pendingEvents_.emit("PET_BAR_UPDATE_USABLE", {});
            }
        }
        else if (ufi.bytes1 != 0xFFFF && key == ufi.bytes1) {
            const uint8_t oldVisibilityFlags = unit->getVisibilityFlags();
            const uint8_t newVisibilityFlags = static_cast<uint8_t>((val >> 16) & 0xFF);
            unit->setVisibilityFlags(newVisibilityFlags);

            // Byte 0 is the stand state. Everyone but the sitter hears of a
            // /sit, a chair or a sleep only through this field.
            const uint8_t oldStandState = unit->getStandState();
            const uint8_t newStandState = static_cast<uint8_t>(val & 0xFF);
            unit->setStandState(newStandState);
            if (newStandState != oldStandState && block.guid != owner_.getPlayerGuid() &&
                owner_.unitStandStateCallbackRef()) {
                owner_.unitStandStateCallbackRef()(block.guid, oldStandState, newStandState);
            }

            // The client watches this one byte (0x004d5ba0(3,0x112,1,...), so
            // byte 2 of the field) and its watcher 0x0073c830 looks only at
            // what changed. Stealth (0x2) flipping restates the unit's model
            // and, when the unit is the player, names itself UPDATE_STEALTH
            // (0x20a) and runs the whole action usability rescan (0x0053cf10),
            // which ends by firing SPELL_UPDATE_USABLE (0xf5) whatever it
            // found. The byte's other bit that watcher reads, 0x1, restates the
            // model and says nothing. Restating the model is what WoWee does
            // anyway - the byte is read every frame for the animation and the
            // shimmer - so what was missing was the two names. UPDATE_STEALTH
            // is not decoration either: securestatedriver.lua:178 registers it
            // as one of the events that make a state-driven macro rescan, so a
            // rogue's macro bar kept its old answers across going into or out
            // of stealth. SPELL_UPDATE_USABLE is what the client's rescan
            // leaves behind; FrameXML's buttons re-ask on the numbered
            // ACTIONBAR_UPDATE_USABLE instead, which the same rescan raises
            // first where a slot's answer moved (0x005aa470).
            if (((oldVisibilityFlags ^ newVisibilityFlags) & 0x2) != 0 &&
                block.guid == owner_.getPlayerGuid()) {
                pendingEvents_.emit("UPDATE_STEALTH", {});
                // Going quiet or loud changes what the stance bar can cast -
                // the rescan the client runs answers that too, and names the
                // bar when it changes. Same order as the watcher: the bar
                // first, then SPELL_UPDATE_USABLE - and before both the bars'
                // usability (0x005aa470).
                pendingEvents_.emit(GameHandler::kNoticeActionUsability);
                for (const std::string& name : owner_.reactiveSpellsRescan())
                    pendingEvents_.emit("COMBAT_TEXT_UPDATE", {"SPELL_ACTIVE", name});
                if (owner_.shapeshiftCastabilityChanged())
                    pendingEvents_.emit("UPDATE_SHAPESHIFT_USABLE", {});
                pendingEvents_.emit("SPELL_UPDATE_USABLE", {});
            }

            if (block.guid == owner_.getPlayerGuid()) {
                // Before WotLK. WotLK keeps the form in UNIT_FIELD_BYTES_2
                // byte 3 (applyPlayerShapeshiftForm); this byte is not it.
                uint8_t newForm = static_cast<uint8_t>((val >> 24) & 0xFF);
                if (isPreWotlk() && newForm != owner_.shapeshiftFormIdRef()) {
                    owner_.shapeshiftFormIdRef() = newForm;
                    LOG_INFO("Shapeshift form changed: ", static_cast<int>(newForm));
                    pendingEvents_.emit("UPDATE_SHAPESHIFT_FORM", {});
                    pendingEvents_.emit("UPDATE_SHAPESHIFT_FORMS", {});
                    // The stance bar and the action bar are two different
                    // things. These two move the stance bar; the extra action
                    // bar a form brings with it is shown and hidden by
                    // UPDATE_BONUS_ACTIONBAR, and actionbutton.lua repages on
                    // the same event. Neither was fired, so the bar never
                    // appeared and the buttons kept reading page one.
                    pendingEvents_.emit("UPDATE_BONUS_ACTIONBAR", {});
                    pendingEvents_.emit("ACTIONBAR_PAGE_CHANGED", {});
                }
            }
        }
        else if (key == ufi.dynFlags) {
            uint32_t oldDyn = unit->getDynamicFlags();
            unit->setDynamicFlags(val);
            // 0x00740570: a unit becoming lootable triggers tutorial 6.
            if ((oldDyn & UNIT_DYNFLAG_LOOTABLE) == 0 && (val & UNIT_DYNFLAG_LOOTABLE) != 0)
                owner_.triggerTutorial(6);
            if (block.guid == owner_.getPlayerGuid()) {
                bool wasDead = (oldDyn & UNIT_DYNFLAG_DEAD) != 0;
                bool nowDead = (val & UNIT_DYNFLAG_DEAD) != 0;
                if (!wasDead && nowDead && isFeigningDeath(*entity, *unit)) {
                    playerFeigningDeath_ = true;
                } else if (wasDead && !nowDead && playerFeigningDeath_) {
                    playerFeigningDeath_ = false;
                } else if (!wasDead && nowDead) {
                    markPlayerDead("dynFlags");
                    // And tell the interface, which the health=0 path did and
                    // this one did not. The server marks a death either way -
                    // sometimes by dropping health to zero, sometimes by
                    // setting UNIT_DYNFLAG_DEAD, and not always both - and only
                    // the health path fired PLAYER_DEAD. When death came by the
                    // flag alone, the player was dead in every internal sense
                    // (could not attack, health read zero) but the interface
                    // never heard it: no release-spirit popup, until the server
                    // gave up waiting and pulled the corpse to the graveyard.
                    // FrameXML guards the popup on its own visibility, so a
                    // second PLAYER_DEAD from the health path is harmless.
                    owner_.stopAutoAttack();
                    pendingEvents_.emit("PLAYER_DEAD", {});
                } else if (wasDead && !nowDead) {
                    owner_.playerDeadRef() = false;
                    owner_.releasedSpiritRef() = false;
                    owner_.selfResAvailableRef() = false;
                    LOG_INFO("Player resurrected (dynamic flags)");
                    // The other side of the same signal. PLAYER_ALIVE is what
                    // hides the death popup and restores the interface, and
                    // firing PLAYER_DEAD without ever firing this left the
                    // popup up through a resurrection that came by the flag.
                    pendingEvents_.emit("PLAYER_ALIVE", {});
                }
            } else if (entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) {
                bool wasDead = (oldDyn & UNIT_DYNFLAG_DEAD) != 0;
                bool nowDead = (val & UNIT_DYNFLAG_DEAD) != 0;
                if (!wasDead && nowDead) {
                    if (!result.npcDeathNotified && owner_.npcDeathCallbackRef()) {
                        if (owner_.unitDiedCallbackRef()) owner_.unitDiedCallbackRef()(block.guid);
                        owner_.npcDeathCallbackRef()(block.guid);
                        result.npcDeathNotified = true;
                    }
                } else if (wasDead && !nowDead) {
                    if (!result.npcRespawnNotified && owner_.npcRespawnCallbackRef()) {
                        owner_.npcRespawnCallbackRef()(block.guid);
                        result.npcRespawnNotified = true;
                    }
                }
            }
        } else if (key == ufi.level) {
            uint32_t oldLvl = unit->getLevel();
            unit->setLevel(val);
            // Any unit's, as its level changes (0x00730050 -> 0x0072e3a0); the
            // player's own comes with SMSG_LEVELUP_INFO.
            if (block.guid != owner_.getPlayerGuid() && val != oldLvl && oldLvl > 0)
                owner_.playUnitEffect(block.guid, GameHandler::UnitEffect::LevelUp);
        }
        else if (key == ufi.faction) {
            unit->setFactionTemplate(val);
            // The player's own template moves how everything regards them.
            if (block.guid == owner_.getPlayerGuid()) {
                owner_.refreshUnitHostility();
            }
            else unit->setHostile(owner_.playerRegardsHostile(*unit));
        } else if (key == ufi.boundingRadius) {
            unit->setBoundingRadius(bitsToFloat(val));
        } else if (key == ufi.combatReach) {
            unit->setCombatReach(bitsToFloat(val));
        } else if (key == ufi.displayId) {
            if (val != unit->getDisplayId()) {
                unit->setDisplayId(val);
                result.displayIdChanged = true;
            }
        } else if (key == ufi.mountDisplayId) {
            if (block.guid == owner_.getPlayerGuid()) {
                const uint32_t mountedBefore = owner_.currentMountDisplayIdRef();
                detectPlayerMountChange(val, block.fields);
                // 0x00740450 -> 0x0073d5d0(0, old == 0): the room is tested
                // only when getting on from foot, not from one mount onto
                // another.
                if (mountedBefore == 0 && owner_.currentMountDisplayIdRef() != 0)
                    owner_.checkMountRoom(owner_.currentMountDisplayIdRef());
            } else if ((entity->getType() == ObjectType::PLAYER || entity->getType() == ObjectType::UNIT) &&
                       val != unit->getMountDisplayId() &&
                       owner_.otherPlayerMountCallbackRef()) {
                owner_.otherPlayerMountCallbackRef()(block.guid, val);
            }
            // 0x00740450: a puff of smoke as it gets onto a mount or another.
            if (val != 0 && val != unit->getMountDisplayId())
                owner_.playUnitEffect(block.guid, GameHandler::UnitEffect::MountPoof);
            unit->setMountDisplayId(val);
        } else if (ufi.attackPower != 0xFFFF && key >= ufi.attackPower &&
                   key < ufi.attackPower + 3 && block.guid == owner_.petGuidRef()) {
            // The base of the run of three (base, mods, multiplier,
            // 0x00610b60) is what the rest of WoWee quotes.
            if (key == ufi.attackPower) owner_.petAttackPowerRef() = static_cast<int32_t>(val);
        } else if (ufi.minDamage != 0xFFFF && key == ufi.minDamage &&
                   block.guid == owner_.petGuidRef()) {
            // A float, sent as its bits like every other float field.
            owner_.petMinDamageRef() = bitsToFloat(val);
        } else if (ufi.maxDamage != 0xFFFF && key == ufi.maxDamage &&
                   block.guid == owner_.petGuidRef()) {
            owner_.petMaxDamageRef() = bitsToFloat(val);
        } else if (ufi.stat0 != 0xFFFF && key >= ufi.stat0 && key < ufi.stat0 + 5 &&
                   block.guid == owner_.petGuidRef()) {
            // The pet's own five, not the player's. The paperdoll's pet tab
            // reads them through UnitStat("pet"), which used to answer from the
            // player - so a hunter's pet listed its owner's Strength.
            owner_.petStatsRef()[key - ufi.stat0] = static_cast<int32_t>(val);
        } else if (ufi.resistances != 0xFFFF && key >= ufi.resistances &&
                   key < ufi.resistances + 7 && block.guid == owner_.petGuidRef()) {
            // Armor is index zero and the six schools follow it, the same shape
            // as the player's.
            owner_.petResistancesRef()[key - ufi.resistances] = static_cast<int32_t>(val);
        } else if (ufi.petXp != 0xFFFF && key == ufi.petXp &&
                   block.guid == owner_.petGuidRef()) {
            // Only the player's own pet has an experience bar to draw.
            owner_.petExperienceRef() = val;
        } else if (ufi.petNextLevelXp != 0xFFFF && key == ufi.petNextLevelXp &&
                   block.guid == owner_.petGuidRef()) {
            owner_.petNextLevelExpRef() = val;
        } else if (key == ufi.npcFlags) {
            const uint32_t oldNpcFlags = unit->getNpcFlags();
            // A questgiver is asked for its status when it is created; one
            // that becomes a questgiver later - a seasonal NPC whose event
            // has begun - has to be asked then.
            const bool gained = quest_status_requery::becameQuestGiver(oldNpcFlags, val);
            unit->setNpcFlags(val);
            // 0x0071a0b0: the flags are also what keeps an open window open.
            // A unit that stops being a gossip, a quest giver, a flight master,
            // a trainer, a banker, a guild banker or a postmaster closes the
            // window it had opened, when the window is open with it.
            owner_.npcFlagsChanged(block.guid, oldNpcFlags, val);
            if (gained && owner_.getSocket()) {
                network::Packet qsPkt(wireOpcode(Opcode::CMSG_QUESTGIVER_STATUS_QUERY));
                qsPkt.writeUInt64(block.guid);
                owner_.getSocket()->send(qsPkt);
            }
        }
        else if (key == ufi.npcEmoteState) {
            uint32_t oldEmote = unit->getNpcEmoteState();
            unit->setNpcEmoteState(val);
            // Fire emote animation callback so entity_spawner can update the NPC's idle anim
            if (val != oldEmote && owner_.emoteAnimCallbackRef()) {
                uint32_t animId = val != 0 ? rendering::AnimationController::getEmoteAnimByEmotesId(val) : 0;
                if (val == 0 || animId != 0) {
                    // UNIT_NPC_EMOTESTATE is persistent by definition - a zero
                    // here genuinely clears the state loop.
                    owner_.emoteAnimCallbackRef()(block.guid, animId, /*isState=*/true);
                } else {
                    LOG_DEBUG("UNIT_NPC_EMOTESTATE emoteId=", val, " had no Emotes.dbc animation mapping");
                }
            }
        }
        // Power/maxpower range checks AFTER all specific fields
        else if (key >= ufi.powerBase && key < ufi.powerBase + 7) {
            unit->setPowerByType(static_cast<uint8_t>(key - ufi.powerBase), val);
            powersMoved |= static_cast<uint8_t>(1u << (key - ufi.powerBase));
        } else if (key >= ufi.maxPowerBase && key < ufi.maxPowerBase + 7) {
            unit->setMaxPowerByType(static_cast<uint8_t>(key - ufi.maxPowerBase), val);
            maxPowersMoved |= static_cast<uint8_t>(1u << (key - ufi.maxPowerBase));
        }
    }
    // The fields' handlers (0x00741d00) in field order, once all are written.
    if (powerTypeMoved || powersMoved != 0 || maxPowersMoved != 0)
        owner_.powerFieldsChanged(*unit, block.guid, powerTypeMoved, powersMoved, maxPowersMoved);

    applyPlayerShapeshiftForm(block);
    // The whole cast check 0x0053cf10 where the player's flags, its flags 2,
    // its health or its PLAYER_FLAGS moved one of the bits their watchers ask
    // it for (0x0073c330 / 0x00728f70, 0x0073c5d0, 0x0073f330, 0x006e0fd0;
    // handleValuesUpdate read them): the bars' usability (0x005aa470), the
    // reactive spells, the stance bar, SPELL_UPDATE_USABLE.
    if (block.guid == owner_.getPlayerGuid() && std::exchange(playerCastCheckOwed_, false))
        pendingEvents_.emit(GameHandler::kNoticeCastCheck);
    notePlayerPvpByte(block, false);
    // UNIT_STATS, UNIT_RESISTANCES, UNIT_DAMAGE, UNIT_RANGEDDAMAGE,
    // UNIT_ATTACK_SPEED, UNIT_ATTACK_POWER, UNIT_RANGED_ATTACK_POWER and
    // UNIT_PET_EXPERIENCE are the field table's, for every unit and token and
    // once per moved field (unitEventRuns, 0x00614190): the pet's tab and the
    // player's sheet hear them from there.

    return result;
}

//     Apply player stat fields (XP, coinage, combat stats, etc.).
//     Shared between CREATE and VALUES - isCreate controls event firing differences.
bool EntityController::applyPlayerStatFields(const FlatFieldMap& fields,
                                               const PlayerFieldIndices& pfi,
                                               bool isCreate) {
    // V659: the PLAYER_BYTES writes went to the record whose guid is the
    // player object's, while the model is rebuilt from the active character's
    // (activeCharacterGuid_, as previewPlayerAppearance keys it) - a paid
    // style reached the fields but never the model until a relog.
    auto drawnCharacterRecord = [this]() -> Character* {
        const uint64_t active = owner_.getActiveCharacterGuid();
        const uint64_t guid = active != 0 ? active : owner_.getPlayerGuid();
        for (auto& ch : owner_.charactersRef())
            if (ch.guid == guid) return &ch;
        return nullptr;
    };
    bool slotsChanged = false;
    // Whether anything the character sheet prints actually moved. The sheet
    // refreshes on events, not on a timer, so a stat that changes without one
    // being fired leaves the panel showing the old number until something else
    // happens to redraw it.
    // (The unit fields among these - stats, resistances, attack powers - raise
    // their events from the field table, unitEventRuns.)
    bool spellBonusChanged = false;
    for (const auto& [key, val] : fields) {
        // The extra action bars, which the realm keeps for the character in
        // PLAYER_FIELD_BYTES byte 2 (CMSG_SET_ACTIONBAR_TOGGLES writes them,
        // GetActionBarToggles reads them back, 0x005a8790). On create as well
        // as on change: they arrive with the player, and this client's own bar
        // settings are made to follow them rather than the other way round.
        if (pfi.pFieldBytes != 0xFFFF && key == pfi.pFieldBytes) {
            const uint8_t bars = static_cast<uint8_t>((val >> 16) & 0x0Fu);
            if (owner_.actionBarTogglesRef() != bars) {
                owner_.actionBarTogglesRef() = bars;
                if (owner_.actionBarTogglesCallbackRef()) owner_.actionBarTogglesCallbackRef()(bars);
            }
        }
        // PLAYER_XP (blob 0x798) and PLAYER_NEXT_LEVEL_XP (0x79c) are both
        // watched by 0x006cddd0 with event 0x97, PLAYER_REST_STATE_EXPERIENCE
        // (0xff4) with 0x18e: each raised with "player" (0x006e5180), and only
        // when the value moved.
        if (key == pfi.xp) {
            const bool moved = owner_.playerXpRef() != val;
            owner_.playerXpRef() = val;
            if (!isCreate && moved) {
                LOG_DEBUG("XP updated: ", val);
                pendingEvents_.emit("PLAYER_XP_UPDATE", {"player"});
            }
        }
        else if (key == pfi.nextXp) {
            const bool moved = owner_.playerNextLevelXpRef() != val;
            owner_.playerNextLevelXpRef() = val;
            if (!isCreate && moved) {
                LOG_DEBUG("Next level XP updated: ", val);
                pendingEvents_.emit("PLAYER_XP_UPDATE", {"player"});
            }
        }
        else if (pfi.restedXp != 0xFFFF && key == pfi.restedXp) {
            const bool moved = owner_.playerRestedXpRef() != val;
            owner_.playerRestedXpRef() = val;
            if (!isCreate && moved) pendingEvents_.emit("UPDATE_EXHAUSTION", {"player"});
        }
        else if (key == pfi.level) {
            owner_.serverPlayerLevelRef() = val;
            if (!isCreate) LOG_DEBUG("Level updated: ", val);
            for (auto& ch : owner_.charactersRef()) {
                if (ch.guid == owner_.getPlayerGuid()) { ch.level = val; break; }
            }
        }
        else if (key == pfi.coinage) {
            uint64_t oldMoney = owner_.playerMoneyCopperRef();
            owner_.playerMoneyCopperRef() = val;
            LOG_DEBUG("Money ", isCreate ? "set from update fields: " : "updated via VALUES: ", val, " copper");
            if (val != oldMoney) {
                // Any change of it, either way (0x006da070).
                if (!isCreate) {
                    if (auto* ac = owner_.services().audioCoordinator) {
                        if (auto* sfx = ac->getUiSoundManager()) sfx->playLootCoinSmall();
                    }
                }
                // The trainer's services first (0x00596b00), then event 0xa3.
                if (owner_.isTrainerWindowOpen()) pendingEvents_.emit("TRAINER_UPDATE", {});
                pendingEvents_.emit("PLAYER_MONEY", {});
            }
        }
        else if (pfi.honor != 0xFFFF && key == pfi.honor) {
            owner_.playerHonorPointsRef() = val;
            LOG_DEBUG("Honor points ", isCreate ? "from update fields: " : "updated: ", val);
        }
        else if (pfi.arena != 0xFFFF && key == pfi.arena) {
            owner_.playerArenaPointsRef() = val;
            LOG_DEBUG("Arena points ", isCreate ? "from update fields: " : "updated: ", val);
        }
        else if (pfi.armor != 0xFFFF && key == pfi.armor) {
            const int32_t armorVal = static_cast<int32_t>(val);
            owner_.playerArmorRatingRef() = armorVal;
            if (isCreate) LOG_DEBUG("Armor rating from update fields: ", owner_.playerArmorRatingRef());
        }
        else if (pfi.armor != 0xFFFF && key > pfi.armor && key <= pfi.armor + 6) {
            const int32_t resVal = static_cast<int32_t>(val);
            // Armor is the first of the seven - pfi.armor is
            // UNIT_FIELD_RESISTANCES and the six schools follow it.
            owner_.playerResistancesArr()[key - pfi.armor - 1] = resVal;
        }
        else if (pfi.pBytes2 != 0xFFFF && key == pfi.pBytes2) {
            uint8_t bankBagSlots = static_cast<uint8_t>((val >> 16) & 0xFF);
            // Byte 2: the bank bag slots bought. Its watcher (0x0057b8b0, on
            // player field byte 0x1a from entering the world, 0x0057ba60)
            // raises PLAYERBANKBAGSLOTS_CHANGED as it changes - not
            // SMSG_BUY_BANK_SLOT_RESULT, which says nothing for a purchase.
            const bool bankBagSlotsChanged =
                owner_.inventoryRef().getPurchasedBankBagSlots() != bankBagSlots;
            owner_.inventoryRef().setPurchasedBankBagSlots(bankBagSlots);
            if (!isCreate && bankBagSlotsChanged) pendingEvents_.emit("PLAYERBANKBAGSLOTS_CHANGED", {});
            // Byte 3 (bits 24-31): the rest state - 1 rested, 2 normal - which
            // is the experience bonus, not resting (PLAYER_FLAGS 0x20). Its
            // watcher (0x006da630): UPDATE_EXHAUSTION, and ERR_EXHAUSTION_RESTED
            // with tutorial 0x19 or ERR_EXHAUSTION_NORMAL in chat. A create
            // only notes it.
            const int restState = static_cast<int>((val >> 24) & 0xFF);
            const int wasRestState = lastRestState_;
            lastRestState_ = restState;
            if (!isCreate && wasRestState >= 0 && restState != wasRestState) {
                pendingEvents_.emit("UPDATE_EXHAUSTION", {});
                if (restState == 1) {
                    owner_.addSystemChatMessage(interfaceString("ERR_EXHAUSTION_RESTED", "You feel rested."));
                    owner_.triggerTutorial(0x19);
                } else if (restState == 2) {
                    owner_.addSystemChatMessage(interfaceString("ERR_EXHAUSTION_NORMAL", "You feel normal."));
                }
            }
            if (isCreate) {
                LOG_DEBUG("PLAYER_BYTES_2 (CREATE): raw=0x", std::hex, val, std::dec,
                           " bankBagSlots=", static_cast<int>(bankBagSlots));
            } else {
                // Byte 0 (bits 0-7): facial hair / piercings
                uint8_t facialHair = static_cast<uint8_t>(val & 0xFF);
                // The record the model is built from, keyed as its reader
                // (getActiveCharacter) keys it. BARBER_SHOP_APPEARANCE_APPLIED
                // is raised from the field values in onValuesUpdatePlayer.
                if (auto* ch = drawnCharacterRecord()) ch->facialFeatures = facialHair;
                LOG_DEBUG("PLAYER_BYTES_2 (VALUES): raw=0x", std::hex, val, std::dec,
                           " bankBagSlots=", static_cast<int>(bankBagSlots),
                           " facial=", static_cast<int>(facialHair));
                if (owner_.appearanceChangedCallbackRef())
                    owner_.appearanceChangedCallbackRef()();
                if (owner_.playerModelRebuildCallbackRef())
                    owner_.playerModelRebuildCallbackRef()();
            }
        }
        else if (pfi.chosenTitle != 0xFFFF && key == pfi.chosenTitle) {
            owner_.chosenTitleBitRef() = static_cast<int32_t>(val);
            LOG_DEBUG("PLAYER_CHOSEN_TITLE ", isCreate ? "from update fields: " : "updated: ",
                      owner_.chosenTitleBitRef());
        }
        // VALUES-only fields: PLAYER_BYTES (appearance) and PLAYER_FLAGS (ghost state)
        else if (!isCreate && pfi.pBytes != 0xFFFF && key == pfi.pBytes) {
            // PLAYER_BYTES changed (barber shop, polymorph, etc.)
            if (auto* ch = drawnCharacterRecord()) ch->appearanceBytes = val;
            if (owner_.appearanceChangedCallbackRef())
                owner_.appearanceChangedCallbackRef()();
            if (owner_.playerModelRebuildCallbackRef())
                owner_.playerModelRebuildCallbackRef()();
        }
        else if (key == pfi.playerFlags) {
          // Resting is read on create as well as on change, because a player
          // who logs in inside an inn is already resting and there is no later
          // transition to notice. The ghost handling below stays on updates
          // only: it drives release and resurrection, which are transitions.
          constexpr uint32_t PLAYER_FLAGS_RESTING = 0x00000020;
          const bool nowResting = (val & PLAYER_FLAGS_RESTING) != 0;
          if (nowResting != owner_.isRestingRef()) {
              owner_.isRestingRef() = nowResting;
              pendingEvents_.emit("PLAYER_UPDATE_RESTING", {});
              // 0x006e0fd0: resting coming on triggers tutorials 0x1d, 0x1e.
              if (nowResting && !isCreate) {
                  owner_.triggerTutorial(0x1d);
                  owner_.triggerTutorial(0x1e);
              }
          }
          // The PvP flag (PLAYER_FLAGS_IN_PVP, 0x200) turning on or off:
          // ERR_PVP_TOGGLE_ON/OFF on screen in yellow and
          // PVP_TOGGLE_ON/OFF_VERBOSE in chat, as 0x006e0fd0 says it. This is
          // what answers TogglePVP; the request itself says nothing.
          {
            constexpr uint32_t PLAYER_FLAGS_IN_PVP = 0x00000200;
            auto& last = lastPlayerFlags();
            if (!isCreate && last.known && ((last.value ^ val) & PLAYER_FLAGS_IN_PVP) != 0) {
                const bool on = (val & PLAYER_FLAGS_IN_PVP) != 0;
                owner_.addUIInfoMessage(on
                    ? interfaceString("ERR_PVP_TOGGLE_ON", "PvP flag on")
                    : interfaceString("ERR_PVP_TOGGLE_OFF", "PvP flag off"));
                owner_.addSystemChatMessage(on
                    ? interfaceString("PVP_TOGGLE_ON_VERBOSE",
                                      "You are now flagged for PvP combat and will remain so until toggled off.")
                    : interfaceString("PVP_TOGGLE_OFF_VERBOSE",
                                      "You will be unflagged for PvP combat after five minutes of non-PvP action in friendly territory."));
            }
            // The play-time limits, the next pair of bits the same watcher
            // reads: PLAYER_FLAGS 0x1000 (the tired icon PartialPlayTime puts
            // up) and 0x2000 (the unhealthy one NoPlayTime puts up). 0x006e0fd0
            // fires PLAYTIME_CHANGED for either, with no arguments, and
            // PlayerFrame.lua answers it by re-reading both bindings and
            // switching the icon - so the event is only what tells the frame
            // the realm has moved them, and the answer itself comes from the
            // fields PartialPlayTime and NoPlayTime read.
            constexpr uint32_t PLAYER_FLAGS_PLAYTIME = 0x00003000;
            if (!isCreate && last.known && ((last.value ^ val) & PLAYER_FLAGS_PLAYTIME) != 0)
                pendingEvents_.emit("PLAYTIME_CHANGED", {});
            // Three more families that same watcher turns into events, each one
            // a single bit going one way or the other:
            //
            //   0x20000 - the taxi benchmark. Set fires ENABLE_TAXI_BENCHMARK
            //             (523) and clearing it DISABLE_TAXI_BENCHMARK (524),
            //             which uiparent.lua answers with the framerate
            //             counter and a system line: that pair is what
            //             SetTaxiBenchmarkMode - already sending the request
            //             here - is supposed to look like.
            //   0x2000000 - XP gain, and inverted: the bit *set* is the realm
            //             taking XP away, so it answers DISABLE_XP_GAIN (643)
            //             and its clearing ENABLE_XP_GAIN (642); reputation
            //             frame's watch bar redraws on either. This is not
            //             SMSG_TOGGLE_XP_GAIN - the client's handler for that
            //             (its dispatch's case 0x4ed) only prints "XP Gain
            //             Enabled/Disabled" to its debug console, which is all
            //             the log line here reproduces.
            //   0x10000 - allow low level raid: ENABLE_LOW_LEVEL_RAID (667)
            //             when set, DISABLE (668) when cleared. The shipped
            //             interface listens for neither, and the client fires
            //             them anyway; GetAllowLowLevelRaid answers this bit.
            //
            // Unlike the two above, these do fire for a create block. The
            // client compares against the field it is about to overwrite, and a
            // player object that has only just been built holds zero, so a
            // player who logs in with benchmark mode already on their account
            // gets the counter put up by the create write. Taking zero from
            // isCreate rather than from this cache is also what stops a
            // reconnect from comparing against the previous session's flags.
            const uint32_t prev = isCreate ? 0u : last.value;
            // Away and busy are the server's as they change (0x006e0fd0: 0x00bcefec, and
            // the field's own bit 4).
            constexpr uint32_t PLAYER_FLAGS_AWAY_BITS = 0x0000800e;
            if (!isCreate && last.known && ((prev ^ val) & PLAYER_FLAGS_AWAY_BITS) != 0) {
                owner_.afkStatusRef() = (val & 0x2u) != 0;
                owner_.dndStatusRef() = (val & 0x4u) != 0;
            }
            constexpr uint32_t PLAYER_FLAGS_TAXI_BENCHMARK = 0x00020000;
            constexpr uint32_t PLAYER_FLAGS_XP_GAIN_OFF    = 0x02000000;
            constexpr uint32_t PLAYER_FLAGS_LOW_LEVEL_RAID = 0x00010000;
            if ((prev ^ val) & PLAYER_FLAGS_TAXI_BENCHMARK)
                pendingEvents_.emit((val & PLAYER_FLAGS_TAXI_BENCHMARK) ? "ENABLE_TAXI_BENCHMARK"
                                                                       : "DISABLE_TAXI_BENCHMARK", {});
            if ((prev ^ val) & PLAYER_FLAGS_XP_GAIN_OFF)
                pendingEvents_.emit((val & PLAYER_FLAGS_XP_GAIN_OFF) ? "DISABLE_XP_GAIN"
                                                                    : "ENABLE_XP_GAIN", {});
            if ((prev ^ val) & PLAYER_FLAGS_LOW_LEVEL_RAID)
                pendingEvents_.emit((val & PLAYER_FLAGS_LOW_LEVEL_RAID) ? "ENABLE_LOW_LEVEL_RAID"
                                                                       : "DISABLE_LOW_LEVEL_RAID", {});
            // The same watcher's one non-event leg: 0x006e0fd0 hands the value it
            // is replacing to 0x006de750 whenever 0x100, 0x200 or 0x40000 moved,
            // and that routine is the only writer of the deadline object+0x1940.
            // The realm never sends how long a PvP flag has left; the client makes
            // up five minutes from the moment it sees the flag, and GetPVPTimer
            // counts that down for the text under the player portrait. Two rules,
            // in the client's order: the deadline is cleared while the PvP toggle
            // bit is on, and otherwise armed only when the 0x40000 bit is not set
            // or has only just become set - so a toggle going off without the flag
            // bit moving leaves the countdown exactly where it was, which is the
            // five-minutes-of-quiet-action the toggle-off message promises.
            constexpr uint32_t PLAYER_FLAGS_PVP_TIMER_BITS = 0x00040300;  // 0x100 | 0x200 | 0x40000
            constexpr uint32_t PLAYER_FLAGS_PVP_FLAG       = 0x00040000;  // the decaying flag
            if ((prev ^ val) & PLAYER_FLAGS_PVP_TIMER_BITS) {
                int64_t& deadline = owner_.pvpFlagDeadlineMsRef();
                if (val & PLAYER_FLAGS_IN_PVP)
                    deadline = 0;
                else if ((val & PLAYER_FLAGS_PVP_FLAG) == 0 || (prev & PLAYER_FLAGS_PVP_FLAG) == 0)
                    deadline = static_cast<int64_t>(core::appTimeSeconds() * 1000.0) + 300000;
            }
            // ...and the watcher's 0xc00 leg, the helm and cloak switches, which
            // is not an event of its own but a call to 0x00618110 with mask 3:
            // that marks the unit's model record dirty and fires
            // UNIT_PORTRAIT_UPDATE (145) then UNIT_MODEL_CHANGED (146) for the
            // guid. Nothing in WoWee said either. The model rebuild below is only
            // half of it: the character sheet's 3D preview (paperdollframe.lua)
            // rebuilds on UNIT_MODEL_CHANGED for "player" alone, and six frames -
            // the character sheet's own portrait, the micro-button portrait, the
            // talent, trade-skill, inspect and achievement frames - redraw on
            // UNIT_PORTRAIT_UPDATE. Hiding a helm with the character sheet open
            // left the model and every portrait on screen showing it.
            //
            // Gated on the field bits and not on the cache comparison below,
            // because the client compares the field it is replacing: the local
            // toggle (SocialHandler::toggleHelm) flips the cache on the way out,
            // so by the time the realm's echo arrives "did it change" is already
            // false while the field really did move.
            constexpr uint32_t PLAYER_FLAGS_HELM_CLOAK_BITS = 0x00000c00;  // 0x400 | 0x800
            if ((prev ^ val) & PLAYER_FLAGS_HELM_CLOAK_BITS) {
                // Queued by guid (0x00618110 -> 0x006143f0) and raised for
                // every token naming it (0x00614760 -> 0x0060bf10): "target"
                // too while the player targets themselves.
                for (const auto& token : owner_.unitTokensForGuid(owner_.getPlayerGuid())) {
                    pendingEvents_.emit("UNIT_PORTRAIT_UPDATE", {token});
                    pendingEvents_.emit("UNIT_MODEL_CHANGED", {token});
                }
            }
            last.value = val;
            last.known = true;
          }
          // The helm and cloak switches, which the realm keeps and this client
          // never read back. Both are set by CMSG_SHOWING_HELM/CLOAK and come
          // home in PLAYER_FLAGS, so the realm had them right the whole time -
          // helmVisible_ simply started true every session and was written by
          // nothing but the toggle. Hide the helm, log out, and it was back.
          //
          // On create as well as on change, for the reason resting is: the
          // flags arrive with the player and there is no later transition.
          //
          // The flag says *hide*, so it is inverted here.
          {
            constexpr uint32_t PLAYER_FLAGS_HIDE_HELM  = 0x00000400;
            constexpr uint32_t PLAYER_FLAGS_HIDE_CLOAK = 0x00000800;
            const bool helm  = (val & PLAYER_FLAGS_HIDE_HELM) == 0;
            const bool cloak = (val & PLAYER_FLAGS_HIDE_CLOAK) == 0;
            if (helm != owner_.helmVisibleRef() || cloak != owner_.cloakVisibleRef()) {
                owner_.helmVisibleRef() = helm;
                owner_.cloakVisibleRef() = cloak;
                // The same rebuild the toggle asks for: the flag on its own
                // changes nothing on screen, and the hair under a helm has to
                // come back with it.
                owner_.markOnlineEquipmentDirty();
                LOG_INFO("PLAYER_FLAGS: helm ", helm ? "shown" : "hidden",
                         ", cloak ", cloak ? "shown" : "hidden");
            }
          }
          {
            // Not gated on !isCreate, and that is the whole of a bug: logging
            // in already dead delivers the player as a CREATE block, so the
            // ghost flag it carries was never read. releasedSpirit_ stayed
            // false and a player who logged in standing on their own corpse
            // could not take it back - the one case where the flag arrives
            // without a transition to notice.
            constexpr uint32_t PLAYER_FLAGS_GHOST = 0x00000010;
            bool wasGhost = owner_.releasedSpiritRef();
            bool nowGhost = (val & PLAYER_FLAGS_GHOST) != 0;
            if (!wasGhost && nowGhost) {
                owner_.releasedSpiritRef() = true;
                LOG_INFO("Player entered ghost form (PLAYER_FLAGS)");
                // 0x006df710: the ghost flag coming on triggers tutorial 0x18,
                // and asks where the corpse lies (0x00524a30).
                if (!isCreate) {
                    owner_.triggerTutorial(0x18);
                    if (owner_.refreshCorpsePlace()) pendingEvents_.emit("CORPSE_OUT_OF_RANGE", {});
                }
            } else if (wasGhost && !nowGhost) {
                owner_.releasedSpiritRef() = false;
                owner_.playerDeadRef() = false;
                owner_.repopPendingRef() = false;
                owner_.resurrectPendingRef() = false;
                owner_.selfResAvailableRef() = false;
                owner_.corpseGuidRef() = 0;
                owner_.corpseReclaimAvailableMsRef() = 0;
                LOG_INFO("Player resurrected (PLAYER_FLAGS ghost cleared)");
                // 0x006df710, event 0x188; the graveyard and the corpse are
                // forgotten, however it came back to life.
                owner_.forgetDeathRelease();
                if (!isCreate) pendingEvents_.emit("PLAYER_UNGHOST", {});
                if (owner_.refreshCorpsePlace()) pendingEvents_.emit("CORPSE_OUT_OF_RANGE", {});
            }
            // PLAYER_FLAGS_CHANGED, with the unit token TargetFrame compares
            // against its own, is said before all this for every token of
            // the player (handleValuesUpdate, 0x006e0fd0's 0x0060bf10).
          }
        }
        else if (pfi.meleeAP  != 0xFFFF && key >= pfi.meleeAP && key < pfi.meleeAP + 3)  {
            // Three fields, not one: the base, the mods dword (a positive and a
            // negative signed half) and the float multiplier that every
            // attack-power answer is scaled by (0x00610b60). The cache holds the
            // base because that is the figure the rest of WoWee quotes.
            if (key == pfi.meleeAP) owner_.playerMeleeAPRef() = static_cast<int32_t>(val);
        }
        else if (pfi.rangedAP != 0xFFFF && key >= pfi.rangedAP && key < pfi.rangedAP + 3) {
            // The same three-field run for ranged, 127 and 128.
            if (key == pfi.rangedAP) owner_.playerRangedAPRef() = static_cast<int32_t>(val);
        }
        else if (pfi.spDmg1   != 0xFFFF && key >= pfi.spDmg1 && key < pfi.spDmg1 + 7) {
            const int32_t dmgVal = static_cast<int32_t>(val);
            if (owner_.playerSpellDmgBonusArr()[key - pfi.spDmg1] != dmgVal)
                spellBonusChanged = true;
            owner_.playerSpellDmgBonusArr()[key - pfi.spDmg1] = dmgVal;
        }
        else if (pfi.healBonus != 0xFFFF && key == pfi.healBonus) {
            const int32_t healVal = static_cast<int32_t>(val);
            if (owner_.playerHealBonusRef() != healVal) spellBonusChanged = true;
            owner_.playerHealBonusRef() = healVal;
        }
        // Percentage stats are stored as IEEE 754 floats packed into uint32 update fields.
        // bitsToFloat reinterprets the bits; clamp to [0..100] to guard against NaN/Inf from
        // corrupted packets reaching the UI (display-only, no gameplay logic depends on these).
        // Points, not a percentage, so read straight rather than through the
        // float reinterpretation the lines below need.
        // Mana regen per second, sent already computed by the server (spirit,
        // intellect, mp5 from gear and any while-casting talent are all folded
        // in) as float bits, one figure while not casting and one during the
        // five-second rule. 12340 has no event for these fields (0x22-0x2f
        // are not in 0x00614190's table).
        else if (pfi.manaRegen != 0xFFFF && key == pfi.manaRegen) {
            owner_.playerManaRegenRef() = bitsToFloat(val);
        }
        else if (pfi.manaRegenCasting != 0xFFFF && key == pfi.manaRegenCasting) {
            owner_.playerManaRegenCastingRef() = bitsToFloat(val);
        }
        else if (pfi.expertise != 0xFFFF && key == pfi.expertise) { owner_.playerExpertiseRef() = static_cast<int32_t>(val); }
        else if (pfi.offhandExpertise != 0xFFFF && key == pfi.offhandExpertise) { owner_.playerOffhandExpertiseRef() = static_cast<int32_t>(val); }
        else if (pfi.blockPct != 0xFFFF && key == pfi.blockPct) { owner_.playerBlockPctRef() = bitsToFloat(val); owner_.playerBlockPctRef() = std::clamp(owner_.playerBlockPctRef(), 0.0f, 100.0f); }
        else if (pfi.dodgePct != 0xFFFF && key == pfi.dodgePct) { owner_.playerDodgePctRef() = bitsToFloat(val); owner_.playerDodgePctRef() = std::clamp(owner_.playerDodgePctRef(), 0.0f, 100.0f); }
        else if (pfi.parryPct != 0xFFFF && key == pfi.parryPct) { owner_.playerParryPctRef() = bitsToFloat(val); owner_.playerParryPctRef() = std::clamp(owner_.playerParryPctRef(), 0.0f, 100.0f); }
        else if (pfi.critPct  != 0xFFFF && key == pfi.critPct)  { owner_.playerCritPctRef() = bitsToFloat(val); owner_.playerCritPctRef()  = std::clamp(owner_.playerCritPctRef(),  0.0f, 100.0f); }
        else if (pfi.rangedCritPct != 0xFFFF && key == pfi.rangedCritPct) { owner_.playerRangedCritPctRef() = bitsToFloat(val); owner_.playerRangedCritPctRef() = std::clamp(owner_.playerRangedCritPctRef(), 0.0f, 100.0f); }
        else if (pfi.sCrit1   != 0xFFFF && key >= pfi.sCrit1 && key < pfi.sCrit1 + 7) {
            owner_.playerSpellCritPctArr()[key - pfi.sCrit1] = bitsToFloat(val);
        }
        else if (pfi.rating1  != 0xFFFF && key >= pfi.rating1 && key < pfi.rating1 + 25) {
            // COMBAT_RATING_UPDATE is onValuesUpdatePlayer's (0x006cddf0).
            owner_.playerCombatRatingsRef()[key - pfi.rating1] = static_cast<int32_t>(val);
        }
        else {
            for (int si = 0; si < 5; ++si) {
                if (pfi.stats[si] != 0xFFFF && key == pfi.stats[si]) {
                    owner_.playerStatsArr()[si] = static_cast<int32_t>(val);
                    break;
                }
            }
        }
        // Do not synthesize quest-log entries from raw update-field slots.
        // Slot layouts differ on some classic-family realms and can produce
        // phantom "already accepted" quests that block quest acceptance.
    }
    if (owner_.applyInventoryFields(fields, isCreate)) slotsChanged = true;

    // Announced only on an update, never on the create block: at create the
    // sheet has not been built yet, and every field looks like a change.
    // (UNIT_STATS, UNIT_ATTACK_POWER, UNIT_RANGED_ATTACK_POWER and
    // UNIT_RESISTANCES for "player" are the field table's, onValuesUpdate.)
    if (!isCreate) {
        if (spellBonusChanged)  pendingEvents_.emit("PLAYER_DAMAGE_DONE_MODS", {"player"});
    }
    return slotsChanged;
}

//     Dispatch entity spawn callbacks for units/players.
//     Consolidates player/creature spawn callback invocation from CREATE and VALUES handlers.
//     isDead = unitInitiallyDead (CREATE) or computed isDeadNow && !npcDeathNotified (VALUES).
void EntityController::dispatchEntitySpawn(uint64_t guid, ObjectType objectType,
                                            const std::shared_ptr<Entity>& entity,
                                            const std::shared_ptr<Unit>& unit,
                                            bool isDead) {
    if (objectType == ObjectType::PLAYER && guid == owner_.getPlayerGuid()) {
        return;  // Skip local player - spawned separately via spawnPlayerCharacter()
    }
    // A humanoid the player's aura 233 draws as another creature's display
    // (0x0072e270, +0x9d4) is built as that display.
    const uint32_t morph = owner_.humanoidMorphDisplay(guid);
    const uint32_t shownDisplay = morph != 0 ? morph : unit->getDisplayId();
    if (objectType == ObjectType::PLAYER) {
        // Asked again whenever its display changes: a form or a morph swaps
        // the character for the display's creature and back (0x00717a20).
        if (owner_.playerSpawnCallbackRef()) {
            uint8_t race = 0, gender = 0, facial = 0;
            uint32_t appearanceBytes = 0;
            if (extractPlayerAppearance(entity->getFields(), race, gender, appearanceBytes, facial)) {
                owner_.playerSpawnCallbackRef()(guid, shownDisplay, race, gender,
                                    appearanceBytes, facial,
                                    unit->getX(), unit->getY(), unit->getZ(), unit->getOrientation());
            } else {
                LOG_WARNING("[Spawn] PLAYER guid=0x", std::hex, guid, std::dec,
                          " displayId=", unit->getDisplayId(), " appearance extraction failed - model will not render");
            }
        }
    } else if (owner_.creatureSpawnCallbackRef()) {
        LOG_DEBUG("[Spawn] UNIT guid=0x", std::hex, guid, std::dec,
                  " displayId=", unit->getDisplayId(), " at (",
                  unit->getX(), ",", unit->getY(), ",", unit->getZ(), ")");
        float unitScale = 1.0f;
        uint16_t scaleIdx = fieldIndex(UF::OBJECT_FIELD_SCALE_X);
        if (scaleIdx != 0xFFFF) {
            // raw == 0 means the field was never populated (IEEE 754 0.0f is all-zero bits).
            // Keep the default 1.0f rather than setting scale to 0 and making the entity invisible.
            uint32_t raw = entity->getField(scaleIdx);
            if (raw != 0) {
                unitScale = bitsToFloat(raw);
                if (unitScale <= 0.01f || unitScale > 100.0f) unitScale = 1.0f;
            }
        }
        owner_.creatureSpawnCallbackRef()(guid, shownDisplay,
            unit->getX(), unit->getY(), unit->getZ(), unit->getOrientation(), unitScale);
    }
    if (isDead && owner_.npcDeathCallbackRef()) {
        owner_.npcDeathCallbackRef()(guid);
    }
    // A unit drawn as a player character - a mage's mirror image, the
    // server's player-like bots - is drawn from the look it is asked for
    // (game/mirror_image.hpp), not from its own display.
    if (objectType == ObjectType::UNIT && owner_.getSocket()) {
        const uint16_t flags2Idx = fieldIndex(UF::UNIT_FIELD_FLAGS_2);
        if (flags2Idx != 0xFFFF && (entity->getField(flags2Idx) & kUnitFlag2MirrorImage) != 0) {
            network::Packet miPkt(wireOpcode(Opcode::CMSG_GET_MIRRORIMAGE_DATA));
            miPkt.writeUInt64(guid);
            owner_.getSocket()->send(miPkt);
        }
    }
    // Query quest giver status for NPCs with questgiver flag (0x02)
    if (objectType == ObjectType::UNIT && (unit->getNpcFlags() & NPC_FLAG_QUESTGIVER) &&
        owner_.getSocket()) {
        network::Packet qsPkt(wireOpcode(Opcode::CMSG_QUESTGIVER_STATUS_QUERY));
        qsPkt.writeUInt64(guid);
        owner_.getSocket()->send(qsPkt);
    }
    // Ask whether a flight master's node is known (0x006d5130, from the
    // unit's 0x00729f40 when it is not hostile): the minimap marks one that
    // is not (SMSG_TAXINODE_STATUS, 0x006d5fc0).
    constexpr uint32_t kNpcFlagFlightMaster = 0x2000;
    if (objectType == ObjectType::UNIT && (unit->getNpcFlags() & kNpcFlagFlightMaster) &&
        owner_.getSocket() && owner_.unitReactionToPlayer(*unit) > 2) {
        network::Packet tnPkt(wireOpcode(Opcode::CMSG_TAXINODE_STATUS_QUERY));
        tnPkt.writeUInt64(guid);
        owner_.getSocket()->send(tnPkt);
    }
}

// Track online item/container objects during CREATE.
void EntityController::trackItemOnCreate(const UpdateBlock& block, bool& newItemCreated) {
    auto entryIt = block.fields.find(fieldIndex(UF::OBJECT_FIELD_ENTRY));
    auto stackIt = block.fields.find(fieldIndex(UF::ITEM_FIELD_STACK_COUNT));
    auto durIt   = block.fields.find(fieldIndex(UF::ITEM_FIELD_DURABILITY));
    auto maxDurIt= block.fields.find(fieldIndex(UF::ITEM_FIELD_MAXDURABILITY));
    // Who made the item: two dwords of a guid, low first. The WotLK layout names
    // the pair; the older three answer 0xFFFF here and the lookup is skipped.
    const uint16_t creatorField = fieldIndex(UF::ITEM_FIELD_CREATOR);
    auto creatorLoIt = (creatorField != 0xFFFF)
        ? block.fields.find(creatorField) : block.fields.end();
    auto creatorHiIt = (creatorField != 0xFFFF)
        ? block.fields.find(static_cast<uint16_t>(creatorField + 1u)) : block.fields.end();
    // ITEM_FIELD_FLAGS is 7 fields after STACK_COUNT (DURATION + 5×SPELL_CHARGES = 6, then
    // FLAGS) across every expansion; the enchant block that follows starts at +8.
    const uint16_t flagsField = (fieldIndex(UF::ITEM_FIELD_STACK_COUNT) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 7u) : 0xFFFFu;
    // ITEM_FIELD_RANDOM_PROPERTIES_ID sits just before ITEM_FIELD_DURABILITY: pre-WotLK an
    // ITEM_TEXT_ID field separates them (DUR-2), WotLK dropped that field so it is DUR-1.
    const uint16_t randPropField = (fieldIndex(UF::ITEM_FIELD_DURABILITY) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_DURABILITY) - (isPreWotlk() ? 2u : 1u))
        : 0xFFFFu;
    // ITEM_FIELD_PROPERTY_SEED (the random-suffix stat scale) sits immediately before
    // RANDOM_PROPERTIES_ID; the client multiplies each suffix allocation % by it.
    const uint16_t seedField = (randPropField != 0xFFFF && randPropField > 0)
        ? static_cast<uint16_t>(randPropField - 1u) : 0xFFFFu;
    auto flagsIt    = (flagsField != 0xFFFF)    ? block.fields.find(flagsField)    : block.fields.end();
    // ITEM_FIELD_SPELL_CHARGES[0], two after STACK_COUNT (DURATION between).
    const uint16_t chargesField = (fieldIndex(UF::ITEM_FIELD_STACK_COUNT) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 2u) : 0xFFFFu;
    auto chargesIt  = (chargesField != 0xFFFF)  ? block.fields.find(chargesField)  : block.fields.end();
    // ITEM_FIELD_DURATION, the one between: seconds left on an item that lasts.
    const uint16_t durationField = (fieldIndex(UF::ITEM_FIELD_STACK_COUNT) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 1u) : 0xFFFFu;
    auto durationIt = (durationField != 0xFFFF) ? block.fields.find(durationField) : block.fields.end();
    // ITEM_FIELD_CREATE_PLAYED_TIME, one after MAXDURABILITY on WotLK.
    const uint16_t createdField = (!isPreWotlk() && fieldIndex(UF::ITEM_FIELD_MAXDURABILITY) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_MAXDURABILITY) + 1u) : 0xFFFFu;
    auto createdIt  = (createdField != 0xFFFF)  ? block.fields.find(createdField)  : block.fields.end();
    auto randPropIt = (randPropField != 0xFFFF) ? block.fields.find(randPropField) : block.fields.end();
    auto seedIt     = (seedField != 0xFFFF)     ? block.fields.find(seedField)     : block.fields.end();
    const uint16_t enchBase = (fieldIndex(UF::ITEM_FIELD_STACK_COUNT) != 0xFFFF)
        ? static_cast<uint16_t>(fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 8u) : 0xFFFFu;
    auto permEnchIt  = (enchBase != 0xFFFF) ? block.fields.find(enchBase)       : block.fields.end();
    auto tempEnchIt  = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 3u)  : block.fields.end();
    auto sock1EnchIt = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 6u)  : block.fields.end();
    auto sock2EnchIt = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 9u)  : block.fields.end();
    auto sock3EnchIt = (enchBase != 0xFFFF) ? block.fields.find(enchBase + 12u) : block.fields.end();
    if (entryIt != block.fields.end() && entryIt->second != 0) {
        // Preserve existing info when doing partial updates
        GameHandler::OnlineItemInfo prev = owner_.onlineItemsRef().count(block.guid)
            ? owner_.onlineItemsRef()[block.guid] : GameHandler::OnlineItemInfo{};
        GameHandler::OnlineItemInfo info = prev;
        info.entry = entryIt->second;
        if (stackIt    != block.fields.end()) info.stackCount            = stackIt->second;
        if (durIt      != block.fields.end()) info.curDurability         = durIt->second;
        if (maxDurIt   != block.fields.end()) info.maxDurability         = maxDurIt->second;
        if (permEnchIt != block.fields.end()) info.permanentEnchantId    = permEnchIt->second;
        if (tempEnchIt != block.fields.end()) info.temporaryEnchantId    = tempEnchIt->second;
        if (enchBase != 0xFFFF) {
            if (auto t = block.fields.find(enchBase + 4u); t != block.fields.end())
                info.temporaryEnchantMs = t->second;
            if (auto c = block.fields.find(enchBase + 5u); c != block.fields.end())
                info.temporaryEnchantCharges = c->second;
        }
        if (sock1EnchIt != block.fields.end()) info.socketEnchantIds[0]  = sock1EnchIt->second;
        if (sock2EnchIt != block.fields.end()) info.socketEnchantIds[1]  = sock2EnchIt->second;
        if (sock3EnchIt != block.fields.end()) info.socketEnchantIds[2]  = sock3EnchIt->second;
        if (flagsIt    != block.fields.end()) info.flags                 = flagsIt->second;
        if (chargesIt  != block.fields.end()) info.spellCharges[0]       = static_cast<int32_t>(chargesIt->second);
        // The other four (STACK_COUNT + 3..6), each spell's own (T439).
        for (uint16_t k = 1; chargesField != 0xFFFF && k < 5; ++k) {
            if (const auto c = block.fields.find(static_cast<uint16_t>(chargesField + k)); c != block.fields.end())
                info.spellCharges[k] = static_cast<int32_t>(c->second);
        }
        if (durationIt != block.fields.end()) info.duration              = durationIt->second;
        if (createdIt  != block.fields.end()) info.createPlayedTime      = createdIt->second;
        if (enchBase != 0xFFFF) {
            for (uint16_t e = 0; e < 12; ++e) {
                const auto f = block.fields.find(static_cast<uint16_t>(enchBase + e * 3u));
                if (f != block.fields.end()) info.enchantIds[e] = f->second;
            }
        }
        if (randPropIt != block.fields.end()) info.randomPropertyId      = static_cast<int32_t>(randPropIt->second);
        if (seedIt     != block.fields.end()) info.suffixFactor          = seedIt->second;
        // Both halves out of one block, or neither. A create block carries the
        // guid whole; filling one half from a previous block and the other from
        // this one would write a guid the realm never sent.
        if (creatorLoIt != block.fields.end() && creatorHiIt != block.fields.end())
            info.creatorGuid = creatorLoIt->second
                             | (static_cast<uint64_t>(creatorHiIt->second) << 32);
        if (const uint16_t giver = fieldIndex(UF::ITEM_FIELD_GIFTCREATOR); giver != 0xFFFF) {
            const auto lo = block.fields.find(giver), hi = block.fields.find(static_cast<uint16_t>(giver + 1u));
            if (lo != block.fields.end())
                info.giftCreatorGuid =
                    lo->second | (hi != block.fields.end() ? static_cast<uint64_t>(hi->second) << 32 : 0ull);
        }
        if (enchBase != 0xFFFF) {
            if (const auto f = block.fields.find(static_cast<uint16_t>(enchBase + 1u)); f != block.fields.end())
                info.signatures = f->second;
        }
        auto [itemIt, isNew] = owner_.onlineItemsRef().insert_or_assign(block.guid, info);
        // 0x006e6250: run-out times that came before the item.
        if (isNew) owner_.itemEnchantExpiryArrived(block.guid);
        // A CREATE_OBJECT that re-sends an already-tracked item with a changed stack
        // count (AzerothCore does this when crafting consumes a reagent) must still
        // refresh the built inventory - otherwise bag and crafting-window counts stay
        // stale until some later rebuild. Flag the batch rebuild on any tracked change,
        // not just brand-new items.
        const bool itemChanged = isNew ||
            info.stackCount        != prev.stackCount ||
            info.curDurability     != prev.curDurability ||
            info.maxDurability     != prev.maxDurability ||
            info.entry             != prev.entry ||
            info.flags             != prev.flags ||
            info.randomPropertyId  != prev.randomPropertyId ||
            info.suffixFactor      != prev.suffixFactor ||
            info.permanentEnchantId != prev.permanentEnchantId ||
            info.temporaryEnchantId != prev.temporaryEnchantId ||
            info.socketEnchantIds  != prev.socketEnchantIds;
        if (itemChanged) newItemCreated = true;
        // The item's own handlers run for that create as for a values update
        // (0x00707720 stack, 0x00707f50 enchantments, 0x007078e0 entry): its
        // bag and UNIT_INVENTORY_CHANGED where 0x005e84c0 finds it, once the
        // batch has rebuilt the bags (finalizeUpdateObjectBatch) - a drink
        // from a worn bag is re-sent this way (V891 (b)).
        if (!isNew && (info.stackCount != prev.stackCount || info.entry != prev.entry ||
                       info.permanentEnchantId != prev.permanentEnchantId ||
                       info.temporaryEnchantId != prev.temporaryEnchantId ||
                       info.socketEnchantIds != prev.socketEnchantIds))
            itemsRemadeChanged_.push_back(block.guid);
        // The stack count's callback (0x00707720) runs for that create as for
        // a values update: AzerothCore sends a split's or a merge's source
        // with its new count this way, and its move's lock went only with a
        // values update - the source of a split stayed locked (T420).
        if (!isNew && stackIt != block.fields.end() && info.stackCount != prev.stackCount) {
            if (auto* inv = owner_.getInventoryHandler()) {
                const auto* itemTemplate = owner_.getItemInfo(info.entry);
                inv->itemStackChanged(block.guid, info.entry, itemTemplate && itemTemplate->maxStack > 1);
            }
            if (auto* quests = owner_.getQuestHandler()) quests->questItemMoved(info.entry);   // 0x005e1250
        }
        owner_.queryItemInfo(info.entry, block.guid);
        // 0x0070aa40, as any item object is made: its name goes into the
        // item name table GetItemInfo(name) reads (T560).
        constexpr uint32_t kItemFieldFlagWrapped = 0x8;
        if (isNew) owner_.noteItemObjectName(info.entry, info.randomPropertyId, (info.flags & kItemFieldFlagWrapped) != 0);
        // 0x0070aa40, as the item object is made: a refundable item of the
        // player's asks for its refund record. ITEM_FIELD_OWNER is the pair
        // four fields before ITEM_FIELD_CREATOR in every layout. The new
        // object's descriptor starts zeroed and a create block leaves zero
        // fields out, so a player's owner guid comes without its high half
        // (T559): a half the block lacks is 0, as 0x0070aa40 reads it.
        if (isNew && creatorField != 0xFFFF && creatorField >= 4) {
            const auto ownerLo = block.fields.find(static_cast<uint16_t>(creatorField - 4u));
            const auto ownerHi = block.fields.find(static_cast<uint16_t>(creatorField - 3u));
            const uint64_t ownerGuid =
                (ownerLo != block.fields.end() ? ownerLo->second : 0u) |
                (ownerHi != block.fields.end() ? static_cast<uint64_t>(ownerHi->second) << 32 : 0ull);
            owner_.noteItemObjectCreated(block.guid, info.entry, ownerGuid);
        }
    }
    // Extract container slot GUIDs for bags
    if (block.objectType == ObjectType::CONTAINER) {
        owner_.extractContainerFields(block.guid, block.fields);
    }
}

// Update item stack count / durability / enchants for existing items during VALUES.
void EntityController::updateItemOnValuesUpdate(const UpdateBlock& block,
                                                  const std::shared_ptr<Entity>& entity) {
    bool inventoryChanged = false;
    // Tracked apart from inventoryChanged so the durability events fire on a
    // durability change and not on every stack count that moves.
    bool durabilityChanged = false;
    const uint16_t itemStackField   = fieldIndex(UF::ITEM_FIELD_STACK_COUNT);
    const uint16_t itemDurField     = fieldIndex(UF::ITEM_FIELD_DURABILITY);
    const uint16_t itemMaxDurField  = fieldIndex(UF::ITEM_FIELD_MAXDURABILITY);
    const uint16_t containerNumSlotsField = fieldIndex(UF::CONTAINER_FIELD_NUM_SLOTS);
    const uint16_t containerSlot1Field = fieldIndex(UF::CONTAINER_FIELD_SLOT_1);
    // ITEM_FIELD_ENCHANTMENT starts 8 fields after ITEM_FIELD_STACK_COUNT (fixed offset
    // across all expansions: +DURATION, +5×SPELL_CHARGES, +FLAGS = +8).
    // Slot 0 = permanent (field +0), slot 1 = temp (+3), slots 2-4 = sockets (+6,+9,+12).
    const uint16_t itemEnchBase      = (itemStackField != 0xFFFF) ? (itemStackField + 8u)  : 0xFFFF;
    const uint16_t itemPermEnchField = itemEnchBase;
    const uint16_t itemTempEnchField = (itemEnchBase != 0xFFFF) ? (itemEnchBase + 3u)  : 0xFFFF;
    const uint16_t itemSock1EnchField= (itemEnchBase != 0xFFFF) ? (itemEnchBase + 6u)  : 0xFFFF;
    const uint16_t itemSock2EnchField= (itemEnchBase != 0xFFFF) ? (itemEnchBase + 9u)  : 0xFFFF;
    const uint16_t itemSock3EnchField= (itemEnchBase != 0xFFFF) ? (itemEnchBase + 12u) : 0xFFFF;
    // ITEM_FIELD_FLAGS (STACK+7) carries the soulbound bit that a BoE item gains on equip;
    // RANDOM_PROPERTIES_ID sits before DURABILITY (DUR-2 pre-WotLK, DUR-1 on WotLK).
    const uint16_t itemFlagsField    = (itemStackField != 0xFFFF) ? (itemStackField + 7u) : 0xFFFF;
    const uint16_t itemGiverField    = fieldIndex(UF::ITEM_FIELD_GIFTCREATOR);
    const uint16_t itemChargesField  = (itemStackField != 0xFFFF) ? (itemStackField + 2u) : 0xFFFF;
    const uint16_t itemDurationField = (itemStackField != 0xFFFF) ? (itemStackField + 1u) : 0xFFFF;
    const uint16_t itemCreatedField  = (!isPreWotlk() && itemMaxDurField != 0xFFFF) ? (itemMaxDurField + 1u) : 0xFFFF;
    const uint16_t itemRandPropField = (itemDurField != 0xFFFF)
        ? static_cast<uint16_t>(itemDurField - (isPreWotlk() ? 2u : 1u)) : 0xFFFF;
    const uint16_t itemSeedField = (itemRandPropField != 0xFFFF && itemRandPropField > 0)
        ? static_cast<uint16_t>(itemRandPropField - 1u) : 0xFFFF;

    auto it = owner_.onlineItemsRef().find(block.guid);
    bool isItemInInventory = (it != owner_.onlineItemsRef().end());
    bool enchantMoved = false;
    bool chargesMoved = false;
    // A field one of the item's own watchers that tell the bags and the
    // character sheet sits on (0x00709440): the stack count (0x00707720), the
    // enchantments (0x00708bd0 -> 0x00707f50), the entry (0x00707960). Its
    // wear (0x00707ae0) and flags (0x00707a30) say neither, and its maximum
    // wear and roll have no watcher.
    bool ownWatcherMoved = false;

    const uint16_t itemEntryField = fieldIndex(UF::OBJECT_FIELD_ENTRY);
    for (const auto& [key, val] : block.fields) {
        // Every enchantment slot's id, the five the branches below read
        // included - the bind check walks all twelve (0x007073e0).
        if (isItemInInventory && itemEnchBase != 0xFFFF && key >= itemEnchBase &&
            key < itemEnchBase + 36u && (key - itemEnchBase) % 3u == 0) {
            uint32_t& id = it->second.enchantIds[(key - itemEnchBase) / 3u];
            if (id != val) ownWatcherMoved = true;
            id = val;
        }
        if (key == itemEntryField && isItemInInventory && val != 0) {
            // T569: the realm turns an item into another in place - a wrap
            // makes the item the gift (5042 paper -> 5043 ...), opening it
            // turns it back - by its OBJECT_FIELD_ENTRY. The client's item
            // reads its template from the entry field each time (Item_C
            // +0x8 descriptor), so the bag, the tooltip and the right-click
            // (CMSG_OPEN_ITEM for the gift) follow the new entry at once.
            if (it->second.entry != val) {
                it->second.entry = val;
                owner_.queryItemInfo(val, block.guid);
                inventoryChanged = true;
                ownWatcherMoved = true;
            }
        } else if (key == itemStackField && isItemInInventory) {
            if (it->second.stackCount != val) {
                it->second.stackCount = val;
                inventoryChanged = true;
                ownWatcherMoved = true;
                if (auto* inv = owner_.getInventoryHandler()) {
                    const auto* info = owner_.getItemInfo(it->second.entry);
                    inv->itemStackChanged(block.guid, it->second.entry, info && info->maxStack > 1);
                }
                // 0x00707720 -> 0x005e1250: an item a quest of the log wants.
                if (auto* quests = owner_.getQuestHandler()) quests->questItemMoved(it->second.entry);
            }
        } else if (key == itemDurField && isItemInInventory) {
            if (it->second.curDurability != val) {
                const uint32_t prevDur = it->second.curDurability;
                it->second.curDurability = val;
                inventoryChanged = true;
                durabilityChanged = true;
                LOG_DEBUG("Item durability update: guid=0x", std::hex, block.guid,
                          std::dec, " dur ", prevDur, "->", val, "/", it->second.maxDurability);
                // No warning line: the interface has no string for one. The
                // original shows wear only through the durability figure
                // (UPDATE_INVENTORY_DURABILITY). This printed "X is about to
                // break!" in English, on screen and in chat.
            }
        } else if (key == itemMaxDurField && isItemInInventory) {
            if (it->second.maxDurability != val) {
                it->second.maxDurability = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemPermEnchField != 0xFFFF && key == itemPermEnchField) {
            if (it->second.permanentEnchantId != val) {
                it->second.permanentEnchantId = val;
                inventoryChanged = true;
                enchantMoved = true;
            }
        } else if (isItemInInventory && itemPermEnchField != 0xFFFF && key == itemPermEnchField + 1u) {
            it->second.signatures = val;
        } else if (isItemInInventory && itemGiverField != 0xFFFF && (key == itemGiverField || key == itemGiverField + 1u)) {
            const unsigned shift = key == itemGiverField ? 0u : 32u;
            uint64_t& giver = it->second.giftCreatorGuid;
            giver = (giver & ~(0xFFFFFFFFull << shift)) | (static_cast<uint64_t>(val) << shift);
        } else if (isItemInInventory && itemTempEnchField != 0xFFFF && key == itemTempEnchField) {
            if (it->second.temporaryEnchantId != val) {
                it->second.temporaryEnchantId = val;
                inventoryChanged = true;
                enchantMoved = true;
            }
        } else if (isItemInInventory && itemTempEnchField != 0xFFFF && key == itemTempEnchField + 1u) {
            if (it->second.temporaryEnchantMs != val) ownWatcherMoved = true;
            it->second.temporaryEnchantMs = val;
            inventoryChanged = true;
        } else if (isItemInInventory && itemTempEnchField != 0xFFFF && key == itemTempEnchField + 2u) {
            if (it->second.temporaryEnchantCharges != val) {
                it->second.temporaryEnchantCharges = val;
                inventoryChanged = true;
                ownWatcherMoved = true;
            }
        } else if (isItemInInventory && itemSock1EnchField != 0xFFFF && key == itemSock1EnchField) {
            if (it->second.socketEnchantIds[0] != val) {
                it->second.socketEnchantIds[0] = val;
                inventoryChanged = true;
                enchantMoved = true;
            }
        } else if (isItemInInventory && itemSock2EnchField != 0xFFFF && key == itemSock2EnchField) {
            if (it->second.socketEnchantIds[1] != val) {
                it->second.socketEnchantIds[1] = val;
                inventoryChanged = true;
                enchantMoved = true;
            }
        } else if (isItemInInventory && itemSock3EnchField != 0xFFFF && key == itemSock3EnchField) {
            if (it->second.socketEnchantIds[2] != val) {
                it->second.socketEnchantIds[2] = val;
                inventoryChanged = true;
                enchantMoved = true;
            }
        } else if (isItemInInventory && itemChargesField != 0xFFFF && key >= itemChargesField &&
                   key < itemChargesField + 5u) {
            auto& charges = it->second.spellCharges[static_cast<size_t>(key - itemChargesField)];
            if (charges != static_cast<int32_t>(val)) chargesMoved = true;
            charges = static_cast<int32_t>(val);
        } else if (isItemInInventory && itemDurationField != 0xFFFF && key == itemDurationField) {
            it->second.duration = val;
        } else if (isItemInInventory && itemCreatedField != 0xFFFF && key == itemCreatedField) {
            it->second.createPlayedTime = val;
        } else if (isItemInInventory && itemFlagsField != 0xFFFF && key == itemFlagsField) {
            if (it->second.flags != val) {
                it->second.flags = val;
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemRandPropField != 0xFFFF && key == itemRandPropField) {
            if (it->second.randomPropertyId != static_cast<int32_t>(val)) {
                it->second.randomPropertyId = static_cast<int32_t>(val);
                inventoryChanged = true;
            }
        } else if (isItemInInventory && itemSeedField != 0xFFFF && key == itemSeedField) {
            if (it->second.suffixFactor != val) {
                it->second.suffixFactor = val;
                inventoryChanged = true;
            }
        }
    }
    // The item whose sockets are on screen: the window is drawn with what is in them
    // now (0x005c4ef0).
    if (enchantMoved && owner_.isSocketingOpen() && owner_.getSocketItemGuid() == block.guid)
        pendingEvents_.emit("SOCKET_INFO_UPDATE", {});
    // The item's watch on ITEM_FIELD_SPELL_CHARGES (0x00707880, all five): an
    // item the player owns (ITEM_FIELD_OWNER, four fields before the creator)
    // whose charges moved has the bar's buttons holding it re-read
    // (0x005aa5c0, ACTIONBAR_SLOT_CHANGED for each) and the bags' cooldowns
    // said (0x005d6f10, BAG_UPDATE_COOLDOWN) - a mana gem's count on the bar.
    if (chargesMoved && isItemInInventory && entity) {
        const uint16_t creator = fieldIndex(UF::ITEM_FIELD_CREATOR);
        if (creator != 0xFFFF && creator >= 4) {
            const uint64_t itemOwner =
                entity->getField(static_cast<uint16_t>(creator - 4u)) |
                (static_cast<uint64_t>(entity->getField(static_cast<uint16_t>(creator - 3u))) << 32);
            if (itemOwner != 0 && itemOwner == owner_.getPlayerGuid()) {
                const auto& bar = owner_.getActionBar();
                for (size_t i = 0; i < bar.size(); ++i) {
                    if (bar[i].type == ActionBarSlot::ITEM && bar[i].id == it->second.entry)
                        pendingEvents_.emit("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
                }
                pendingEvents_.emit("BAG_UPDATE_COOLDOWN", {});
            }
        }
    }
    // Whether what changed touches a currency: an item of class 10, the one the
    // client's container-slot handler asks about on either side of a slot
    // change (0x005d9790, before it calls 0x005b0660).
    auto isCurrencyItem = [&](uint64_t itemGuid) {
        if (itemGuid == 0) return false;
        const auto found = owner_.onlineItemsRef().find(itemGuid);
        if (found == owner_.onlineItemsRef().end()) return false;
        const auto* info = owner_.getItemInfo(found->second.entry);
        constexpr uint32_t kItemClassCurrency = 10;
        return info && info->itemClass == kItemClassCurrency;
    };
    bool currencyTouched = inventoryChanged && isItemInInventory && isCurrencyItem(block.guid);
    // The item's own fields moved (its handlers, 0x00707720 / 0x00707f50 /
    // 0x007078e0). A bag's slot fields below are 0x005d9600's: BAG_UPDATE of
    // that bag alone (the rebuild's diff), never 0x005e84c0 - the bag sits in
    // a worn slot, and its contents changing said "player" (V889 (b)). Wear,
    // flags and roll rebuild the model but tell nobody (row 93).
    const bool itemFieldsMoved = ownWatcherMoved;
    // Update container slot GUIDs on bag content changes
    if (entity && entity->getType() == ObjectType::CONTAINER) {
        for (const auto& [key, _] : block.fields) {
            if ((containerNumSlotsField != 0xFFFF && key == containerNumSlotsField) ||
                (containerSlot1Field != 0xFFFF && key >= containerSlot1Field && key < containerSlot1Field + 72)) {
                inventoryChanged = true;
                break;
            }
        }
        const auto before = owner_.containerContentsRef().find(block.guid);
        std::array<uint64_t, 36> was{};
        if (before != owner_.containerContentsRef().end()) was = before->second.slotGuids;
        owner_.extractContainerFields(block.guid, block.fields);
        const auto after = owner_.containerContentsRef().find(block.guid);
        if (after != owner_.containerContentsRef().end()) {
            for (size_t i = 0; i < was.size() && !currencyTouched; ++i) {
                const uint64_t now = after->second.slotGuids[i];
                if (now != was[i] && (isCurrencyItem(was[i]) || isCurrencyItem(now))) currencyTouched = true;
            }
        }
    }
    if (inventoryChanged) {
        // The bags whose slots show something else, and the one the item
        // itself is in (0x00707f50).
        owner_.rebuildOnlineInventory();
        if (auto* inventory = owner_.getInventoryHandler(); itemFieldsMoved && isItemInInventory && inventory)
            inventory->announceItemChanged(block.guid);
        // An item on the action bar shows how many are left, and nothing in
        // FrameXML recomputes that from a bag change: ActionButton_UpdateCount
        // runs only from ActionButton_Update, which BAG_UPDATE does not reach.
        // So a stack of bandages went down and the bar kept the number it had
        // when the button was last drawn - usually the count at login.
        //
        // Slot zero means every button, which is what the interface reads it
        // as. Only sent when something on the bar is an item, so a bag change
        // does not rebuild a hundred and twenty buttons for nothing.
        for (const auto& action : owner_.getActionBar()) {
            if (action.type == ActionBarSlot::ITEM && action.id != 0) {
                pendingEvents_.emit("ACTIONBAR_SLOT_CHANGED", {"0"});
                break;
            }
        }
        // And the token row beside the bags. It counts item stacks out of the
        // bags, and no bag event is what redraws it: MainMenuBar registers
        // BAG_UPDATE, but its branch for that event (mainmenubar.lua:242) only
        // handles the keyring.  The branch that calls TokenFrame_Update and
        // BackpackTokenFrame_Update at all - at 225-227 and 232-234 - is the one
        // answering KNOWN_CURRENCY_TYPES_UPDATE or CURRENCY_DISPLAY_UPDATE
        // (193), which is why a bag whose contents moved has to be said in those
        // terms.  The client says it from the same place this is: its
        // container-slot handler (0x005d9790, asserting against
        // "ContainerFrame.cpp") ends by calling 0x005b0660, and that thunk
        // rebuilds the currency list (0x005b0030) and raises
        // CURRENCY_DISPLAY_UPDATE (605) with no arguments - the very same thunk
        // the list registers as its item-interest callback when a row's item is
        // not loaded yet (0x005b0000.c:92,113).  Without it the number beside
        // the bags stayed whatever the row was drawn with, however much of that
        // currency was looted afterwards. As there, only when the change
        // touched a currency item: every stack, durability or enchant change
        // raising it rebuilt the whole list several times over.
        if (currencyTouched) pendingEvents_.emit("CURRENCY_DISPLAY_UPDATE", {});
    }
    if (durabilityChanged) {
        // The armour indicator is DurabilityFrame, which listens for
        // UPDATE_INVENTORY_ALERTS; the merchant's repair buttons listen for
        // UPDATE_INVENTORY_DURABILITY. Neither was fired anywhere but at world
        // entry, so the indicator showed the durability the player logged in
        // with -- a repair changed nothing on screen, and neither did damage.
        // Through the alerts' pass, which raises both (0x005e90d0).
        owner_.updateInventoryAlerts();
    }
}

// ============================================================
// Object-type handler struct definitions
// ============================================================

struct EntityController::UnitTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit UnitTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override { ctl_.onCreateUnit(block, entity); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdateUnit(block, entity); }
};

struct EntityController::PlayerTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit PlayerTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override { ctl_.onCreatePlayer(block, entity); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdatePlayer(block, entity); }
};

struct EntityController::GameObjectTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit GameObjectTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override { ctl_.onCreateGameObject(block, entity); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdateGameObject(block, entity); }
};

struct EntityController::ItemTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit ItemTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& /*entity*/, bool& newItemCreated) override { ctl_.onCreateItem(block, newItemCreated); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdateItem(block, entity); }
};

struct EntityController::CorpseTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit CorpseTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override { ctl_.onCreateCorpse(block, entity); }
    void onValuesUpdate(const UpdateBlock& block, std::shared_ptr<Entity>& entity) override { ctl_.onValuesUpdateCorpse(block, entity); }
};

struct EntityController::DynamicObjectTypeHandler : EntityController::IObjectTypeHandler {
    EntityController& ctl_;
    explicit DynamicObjectTypeHandler(EntityController& c) : ctl_(c) {}
    void onCreate(const UpdateBlock& block, std::shared_ptr<Entity>& entity, bool&) override {
        if (entity) ctl_.spawnDynamicObjectFromFields(block.guid, *entity);
    }
};

// ============================================================
// Handler registry infrastructure
// ============================================================

void EntityController::initTypeHandlers() {
    typeHandlers_[static_cast<uint8_t>(ObjectType::UNIT)] = std::make_unique<UnitTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::PLAYER)] = std::make_unique<PlayerTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::GAMEOBJECT)] = std::make_unique<GameObjectTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::ITEM)] = std::make_unique<ItemTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::CONTAINER)] = std::make_unique<ItemTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::CORPSE)] = std::make_unique<CorpseTypeHandler>(*this);
    typeHandlers_[static_cast<uint8_t>(ObjectType::DYNAMICOBJECT)] = std::make_unique<DynamicObjectTypeHandler>(*this);
}

EntityController::IObjectTypeHandler* EntityController::getTypeHandler(ObjectType type) const {
    auto it = typeHandlers_.find(static_cast<uint8_t>(type));
    return it != typeHandlers_.end() ? it->second.get() : nullptr;
}

// ============================================================
// Deferred event bus flush
// ============================================================

void EntityController::flushPendingEvents() {
    for (const auto& [name, args] : pendingEvents_.events) {
        owner_.fireAddonEvent(name, args);
    }
    pendingEvents_.clear();
}

// ============================================================
// Type-specific CREATE handlers
// ============================================================

void EntityController::onCreateUnit(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    // Name query for creatures
    auto it = block.fields.find(fieldIndex(UF::OBJECT_FIELD_ENTRY));
    if (it != block.fields.end() && it->second != 0) {
        auto unit = std::static_pointer_cast<Unit>(entity);
        unit->setEntry(it->second);
        std::string cached = getCachedCreatureName(it->second);
        if (!cached.empty()) {
            const std::string* own =
                owner_.getSpellHandler() ? owner_.getSpellHandler()->ownPetName(unit->getGuid()) : nullptr;
            unit->setName(own ? *own : cached);
        }
        queryCreatureInfo(it->second, block.guid);
    }

    // Unit fields
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    bool unitInitiallyDead = applyUnitFieldsOnCreate(block, unit, ufi);

    // Hostility
    unit->setHostile(owner_.playerRegardsHostile(*unit));
    // An arena opponent's pet come into sight (CGUnit_C PostInit, 0x0054d1c0).
    owner_.noteArenaUnitSeen(*unit);

    // Spawn dispatch
    if (unit->getDisplayId() == 0) {
        LOG_WARNING("[Spawn] UNIT guid=0x", std::hex, block.guid, std::dec,
                  " has displayId=0 - no spawn (entry=", unit->getEntry(),
                  " at ", unit->getX(), ",", unit->getY(), ",", unit->getZ(), ")");
    }
    if (unit->getDisplayId() != 0) {
        dispatchEntitySpawn(block.guid, block.objectType, entity, unit, unitInitiallyDead);
        if (block.hasMovement && block.moveFlags != 0 && owner_.unitMoveFlagsCallbackRef() &&
            block.guid != owner_.getPlayerGuid()) {
            owner_.unitMoveFlagsCallbackRef()(block.guid, block.moveFlags, ~0u);
        }
    }
}

void EntityController::emitPlayerGuildNews(uint64_t playerGuid) {
    // TABARD_CANSAVE_CHANGED (0x16e) with no unit, then PLAYER_GUILD_UPDATE
    // (0x150) for each token naming the player - none for a player nothing
    // names.
    pendingEvents_.emit("TABARD_CANSAVE_CHANGED", {});
    for (const auto& token : owner_.unitTokensForGuid(playerGuid))
        pendingEvents_.emit("PLAYER_GUILD_UPDATE", {token});
}

void EntityController::onCreatePlayer(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    static const bool kVerboseUpdateObject = core::envFlagEnabled("WOWEE_LOG_UPDATE_OBJECT_VERBOSE", false);

    // For the local player, capture the full initial field state
    if (block.guid == owner_.getPlayerGuid()) {
        owner_.lastPlayerFieldsRef() = entity->getFields();
        owner_.maybeDetectVisibleItemLayout();
        // ...and 0x00528010 -> 0x0054ca50: the battleground score of the map
        // left behind is gone - no rows, no winner, both factions (T413).
        owner_.clearBattlefieldScore();
        // ...and the old player object's end (0x006e1bb0 -> 0x005a7760): the
        // guild bank's slots and flags start again.
        if (auto* inv = owner_.getInventoryHandler()) {
            inv->resetGuildBankForNewPlayer();
            inv->forgetItemsAwaitingRealm();
        }
        // The time played, asked for quietly (0x006e6b40): what is refundable
        // and what an item says of it count from the answer. The earlier
        // clients' answer has no byte that keeps it from the chat.
        if (!isPreWotlk()) owner_.requestPlayedTime(false);
        // ...and, from the unit's own creation (0x0072e3a0 -> 0x006d66e0),
        // PVPQUEUE_ANYWHERE_UPDATE_AVAILABLE (event 0x26f): the battleground
        // queue can be asked about from anywhere again.
        pendingEvents_.emit("PVPQUEUE_ANYWHERE_UPDATE_AVAILABLE", {});
    }
    // Every player's creation says its guild (0x006e8280 -> 0x006df7a0(0)).
    emitPlayerGuildNews(block.guid);

    // Name query + visible items
    queryPlayerName(block.guid);
    if (block.guid != owner_.getPlayerGuid()) {
        owner_.updateOtherPlayerVisibleItems(block.guid, entity->getFields());
    }

    // Unit fields (PLAYER is a unit)
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    bool unitInitiallyDead = applyUnitFieldsOnCreate(block, unit, ufi);

    // Self-player post-unit-field handling
    if (block.guid == owner_.getPlayerGuid()) {
        // Not GameHandler's legacy onTaxiFlight_: setting it here arms a
        // reconnect recovery that has no position to recover to.
        if ((unit->getUnitFlags() & UNIT_FLAG_TAXI_FLIGHT) != 0 && owner_.taxiLandingCooldownRef() <= 0.0f) {
            owner_.taxiStartGraceRef() = std::max(owner_.taxiStartGraceRef(), 2.0f);
            owner_.sanitizeMovementForTaxi();
            if (isPreWotlk() && owner_.getMovementHandler()) owner_.getMovementHandler()->applyTaxiMountForCurrentNode();
        }
    }
    if (block.guid == owner_.getPlayerGuid()) {
        const bool deadFlag = (unit->getDynamicFlags() & UNIT_DYNFLAG_DEAD) != 0;
        playerFeigningDeath_ = deadFlag && isFeigningDeath(*entity, *unit);
        if (deadFlag && !playerFeigningDeath_) {
            owner_.playerDeadRef() = true;
            LOG_INFO("Player logged in dead (dynamic flags)");
        }
    }
    // Detect ghost state on login via PLAYER_FLAGS
    if (block.guid == owner_.getPlayerGuid()) {
        constexpr uint32_t PLAYER_FLAGS_GHOST = 0x00000010;
        auto pfIt = block.fields.find(fieldIndex(UF::PLAYER_FLAGS));
        if (pfIt != block.fields.end() && (pfIt->second & PLAYER_FLAGS_GHOST) != 0) {
            // T537: a corpse released onto another map (a dungeon's) comes
            // back as a ghost in a new object. Its health is back, which is
            // 0x0073f3xx -> 0x0073d530(0) -> PLAYER_ALIVE as on one map (the
            // health watcher above); UIParent hides DEATH on it.
            const bool releasedHere = owner_.playerDeadRef() && !owner_.releasedSpiritRef() &&
                                      unit->getHealth() > 0;
            owner_.releasedSpiritRef() = true;
            owner_.playerDeadRef() = true;
            LOG_INFO("Player logged in as ghost (PLAYER_FLAGS)");
            if (releasedHere) pendingEvents_.emit("PLAYER_ALIVE", {});
        } else if (unit->getHealth() > 0 && (owner_.playerDeadRef() || owner_.releasedSpiritRef()) &&
                   ((unit->getDynamicFlags() & UNIT_DYNFLAG_DEAD) == 0 || playerFeigningDeath_)) {
            // A death is over where the player's new object has health and is
            // no ghost's: brought back between the maps (0x0073d530 asks the
            // health, whatever the object before it had).
            //
            // And said as the watchers say it (T532): a corpse's health back
            // is 0x0073f3xx -> 0x0073d530(0) -> event 0x101 PLAYER_ALIVE, a
            // ghost's flag gone is 0x00740570 -> PLAYER_UNGHOST (0x006df710).
            // UIParent hides the DEATH popup on PLAYER_ALIVE alone; without
            // it a player brought back by leaving a battleground dead stood
            // alive under 'Geist freilassen'.
            const bool wasGhost = owner_.releasedSpiritRef();
            owner_.playerDeadRef() = false;
            owner_.releasedSpiritRef() = false;
            owner_.selfResAvailableRef() = false;
            LOG_INFO("Player alive again in its new object");
            pendingEvents_.emit(wasGhost ? "PLAYER_UNGHOST" : "PLAYER_ALIVE", {});
        }
        // 0x00528010, a world entered: no corpse and no graveyard, and a ghost
        // asks where its own lies.
        owner_.forgetDeathRelease();
        if (owner_.refreshCorpsePlace()) pendingEvents_.emit("CORPSE_OUT_OF_RANGE", {});
        // The active player made (0x006e6150, its field watchers installed):
        // the world-entry list 0x00528010, once for this entry (T497).
        owner_.runWorldEntryList();
    }
    // Pre-WotLK aura sync on initial object create
    if (block.guid == owner_.getPlayerGuid()) {
        syncPreWotlkAurasFromFields(entity);
    }

    // Hostility, and once the player is here, everything judged without them.
    if (block.guid == owner_.getPlayerGuid()) owner_.refreshUnitHostility();
    else unit->setHostile(owner_.playerRegardsHostile(*unit));
    // An arena opponent come into sight (CGPlayer_C PostInit, 0x0054d100).
    owner_.noteArenaUnitSeen(*unit);

    // Spawn dispatch
    if (unit->getDisplayId() != 0) {
        dispatchEntitySpawn(block.guid, block.objectType, entity, unit, unitInitiallyDead);
        if (block.hasMovement && block.moveFlags != 0 && owner_.unitMoveFlagsCallbackRef() &&
            block.guid != owner_.getPlayerGuid()) {
            owner_.unitMoveFlagsCallbackRef()(block.guid, block.moveFlags, ~0u);
        }
    }

    // Player stat fields (self only)
    if (block.guid == owner_.getPlayerGuid()) {
        // Auto-detect coinage index using the previous snapshot vs this full snapshot.
        maybeDetectCoinageIndex(owner_.lastPlayerFieldsRef(), block.fields);

        owner_.lastPlayerFieldsRef() = block.fields;
        owner_.detectInventorySlotBases(block.fields);
        // An override bar the player comes into the world under (0x005abb40).
        owner_.updateOverrideSpellBar();

        if (kVerboseUpdateObject) {
            uint16_t maxField = 0;
            for (const auto& [key, _val] : block.fields) {
                if (key > maxField) maxField = key;
            }
            LOG_INFO("Player update with ", block.fields.size(),
                     " fields (max index=", maxField, ")");
        }

        PlayerFieldIndices pfi = PlayerFieldIndices::resolve();
        bool slotsChanged = applyPlayerStatFields(block.fields, pfi, true);
        if (slotsChanged) owner_.rebuildOnlineInventory();
        owner_.maybeDetectVisibleItemLayout();
        owner_.extractSkillFields(owner_.lastPlayerFieldsRef());
        owner_.extractExploredZoneFields(owner_.lastPlayerFieldsRef());
        owner_.applyQuestStateFromFields(owner_.lastPlayerFieldsRef());
    }
}

void EntityController::respawnKnownEntities() {
    const uint16_t goScaleIdx = fieldIndex(UF::OBJECT_FIELD_SCALE_X);
    const uint16_t goBytes1Idx = fieldIndex(UF::GAMEOBJECT_BYTES_1);
    size_t units = 0, objects = 0, corpses = 0;
    // Copied first: a callback is free to touch the entity list.
    std::vector<std::shared_ptr<Entity>> known;
    known.reserve(entityManager.getEntities().size());
    for (const auto& [guid, entity] : entityManager.getEntities()) {
        if (entity) known.push_back(entity);
    }
    for (const auto& entity : known) {
        const uint64_t guid = entity->getGuid();
        switch (entity->getType()) {
            case ObjectType::UNIT:
            case ObjectType::PLAYER: {
                if (guid == owner_.getPlayerGuid()) break;  // spawned by the world load
                auto unit = std::static_pointer_cast<Unit>(entity);
                if (unit->getDisplayId() == 0) break;
                // What it rides first, as applyUnitFieldsOnCreate hands it over
                // before the spawn.
                if (unit->getMountDisplayId() != 0 && owner_.otherPlayerMountCallbackRef()) {
                    owner_.otherPlayerMountCallbackRef()(guid, unit->getMountDisplayId());
                }
                const bool dead = isUnitCorpseState(unit->getHealth(), unit->getMaxHealth(),
                                                    unit->getDynamicFlags());
                dispatchEntitySpawn(guid, entity->getType(), entity, unit, dead);
                ++units;
                break;
            }
            case ObjectType::GAMEOBJECT: {
                auto go = std::static_pointer_cast<GameObject>(entity);
                if (goBytes1Idx != 0xFFFF && owner_.gameObjectStateCallbackRef()) {
                    owner_.gameObjectStateCallbackRef()(
                        guid, static_cast<uint8_t>(entity->getField(goBytes1Idx) & 0xFF));
                }
                if (go->getDisplayId() != 0 && owner_.gameObjectSpawnCallbackRef()) {
                    float scale = 1.0f;
                    if (goScaleIdx != 0xFFFF) {
                        const uint32_t raw = entity->getField(goScaleIdx);
                        if (raw != 0) {
                            scale = bitsToFloat(raw);
                            if (scale <= 0.01f || scale > 100.0f) scale = 1.0f;
                        }
                    }
                    owner_.gameObjectSpawnCallbackRef()(guid, go->getEntry(), go->getDisplayId(),
                        go->getX(), go->getY(), go->getZ(), go->getOrientation(), scale);
                    ++objects;
                }
                if (transportGuids_.count(guid) && owner_.transportMoveCallbackRef()) {
                    owner_.transportMoveCallbackRef()(guid,
                        go->getX(), go->getY(), go->getZ(), go->getOrientation());
                }
                break;
            }
            case ObjectType::CORPSE:
                if (spawnCorpseFromFields(guid, *entity)) ++corpses;
                break;
            case ObjectType::DYNAMICOBJECT:
                spawnDynamicObjectFromFields(guid, *entity);
                break;
            default:
                break;
        }
    }
    LOG_WARNING("Respawned the known world: ", units, " units, ", objects,
                " game objects, ", corpses, " corpses");
}

void EntityController::onCreateGameObject(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    if (block.hasTransportTime) {
        if (auto* tm = owner_.getTransportManager())
            tm->noteServerPathTime(block.guid, block.transportTime, RouteClockSource::CreateBlock,
                                   currentUpdateSampleSteadyMs());
    }
    auto go = std::static_pointer_cast<GameObject>(entity);
    auto itDisp = block.fields.find(fieldIndex(UF::GAMEOBJECT_DISPLAYID));
    if (itDisp != block.fields.end()) {
        go->setDisplayId(itDisp->second);
    }
    auto itEntry = block.fields.find(fieldIndex(UF::OBJECT_FIELD_ENTRY));
    if (itEntry != block.fields.end() && itEntry->second != 0) {
        go->setEntry(itEntry->second);
        auto cacheIt = gameObjectInfoCache_.find(itEntry->second);
        if (cacheIt != gameObjectInfoCache_.end()) {
            go->setName(cacheIt->second.name);
        }
        queryGameObjectInfo(itEntry->second, block.guid);
    }
    // What it is doing, which the create block carries as surely as an update
    // does: a door standing open when the player walks into the room says so
    // here and nowhere else. Only the update path read it, so every object came
    // into view in its closed pose and stayed there until something changed it.
    const uint16_t ufBytes1 = fieldIndex(UF::GAMEOBJECT_BYTES_1);
    if (ufBytes1 != 0xFFFF) {
        auto itBytes = block.fields.find(ufBytes1);
        if (itBytes != block.fields.end() && owner_.gameObjectStateCallbackRef()) {
            owner_.gameObjectStateCallbackRef()(
                block.guid, static_cast<uint8_t>(itBytes->second & 0xFF));
        }
    }

    // Detect transport GameObjects via UPDATEFLAG_TRANSPORT (0x0002)
    LOG_DEBUG("GameObject CREATE: guid=0x", std::hex, block.guid, std::dec,
             " entry=", go->getEntry(), " displayId=", go->getDisplayId(),
             " updateFlags=0x", std::hex, block.updateFlags, std::dec,
             " pos=(", go->getX(), ", ", go->getY(), ", ", go->getZ(), ")");
    if (block.updateFlags & 0x0002) {
        transportGuids_.insert(block.guid);
        applyParentRotation(block, *entity, owner_.getTransportManager());
        // And the fields its path time is read by (0x00710640: LEVEL, the
        // stop time, and BYTES_1's state), with the block's own time.
        const auto fieldOr = [&](UF f) -> int64_t {
            const uint16_t i = fieldIndex(f);
            if (i == 0xFFFF) return -1;
            auto it = block.fields.find(i);
            return it == block.fields.end() ? -1 : static_cast<int64_t>(it->second);
        };
        LOG_INFO("Detected transport GameObject: 0x", std::hex, block.guid, std::dec,
                 " entry=", go->getEntry(),
                 " displayId=", go->getDisplayId(),
                 " pos=(", go->getX(), ", ", go->getY(), ", ", go->getZ(), ")",
                 " level=", fieldOr(UF::GAMEOBJECT_LEVEL), " bytes1=0x", std::hex, fieldOr(UF::GAMEOBJECT_BYTES_1),
                 " dynamic=0x", fieldOr(UF::GAMEOBJECT_DYNAMIC), std::dec,
                 " time=", block.hasTransportTime ? static_cast<int64_t>(block.transportTime) : -1);
        // Note: TransportSpawnCallback will be invoked from Application after WMO instance is created
        // Where on its route the server has it, from this block.
        applyTransportRouteClock(block, RouteClockSource::CreateBlock);
    }
    if (go->getDisplayId() != 0 && owner_.gameObjectSpawnCallbackRef()) {
        float goScale = 1.0f;
        {
            uint16_t scaleIdx = fieldIndex(UF::OBJECT_FIELD_SCALE_X);
            if (scaleIdx != 0xFFFF) {
                uint32_t raw = entity->getField(scaleIdx);
                if (raw != 0) {
                    goScale = bitsToFloat(raw);
                    if (goScale <= 0.01f || goScale > 100.0f) goScale = 1.0f;
                }
            }
        }
        owner_.gameObjectSpawnCallbackRef()(block.guid, go->getEntry(), go->getDisplayId(),
            go->getX(), go->getY(), go->getZ(), go->getOrientation(), goScale);
    }
    // Fire transport move callback for transports (position update on re-creation).
    // NOTE: do NOT mark the guid as server-updated here. A CREATE only carries the
    // spawn position, not evidence that the server is authoritatively streaming this
    // transport's motion. Marking it here forces preferServerData=true at spawn
    // resolution, which puts client-animated ships/zeppelins into strict mode and
    // skips the entry->DBC path remap - WotLK ship GO entries don't match
    // TransportAnimation.dbc 1:1, so they were left stationary. Only genuine
    // movement updates (onValuesUpdateGameObject / MOVEMENT blocks) set that flag.
    if (transportGuids_.count(block.guid) && owner_.transportMoveCallbackRef()) {
        owner_.transportMoveCallbackRef()(block.guid,
            go->getX(), go->getY(), go->getZ(), go->getOrientation());
    }
}

void EntityController::onCreateItem(const UpdateBlock& block, bool& newItemCreated) {
    trackItemOnCreate(block, newItemCreated);
}

bool EntityController::spawnCorpseFromFields(uint64_t guid, const Entity& entity) {
    const uint16_t displayField = fieldIndex(UF::CORPSE_FIELD_DISPLAY_ID);
    const uint16_t itemField = fieldIndex(UF::CORPSE_FIELD_ITEM);
    const uint16_t bytes1Field = fieldIndex(UF::CORPSE_FIELD_BYTES_1);
    const uint16_t bytes2Field = fieldIndex(UF::CORPSE_FIELD_BYTES_2);
    const uint16_t flagsField = fieldIndex(UF::CORPSE_FIELD_FLAGS);
    if (displayField == 0xFFFF || itemField == 0xFFFF || bytes1Field == 0xFFFF || bytes2Field == 0xFFFF ||
        flagsField == 0xFFFF) {
        return false;
    }
    if (!owner_.corpseSpawnCallbackRef()) return true;
    // A create block without a position leaves nowhere to draw it.
    if (entity.getX() == 0.0f && entity.getY() == 0.0f && entity.getZ() == 0.0f) return true;
    std::array<uint32_t, 19> items{};
    for (uint16_t i = 0; i < 19; ++i) items[i] = entity.getField(static_cast<uint16_t>(itemField + i));
    CorpseLook look = corpseLook(entity.getField(displayField), items, entity.getField(bytes1Field),
                                       entity.getField(bytes2Field), entity.getField(flagsField));
    const uint16_t dynamicFlagsField = fieldIndex(UF::CORPSE_FIELD_DYNAMIC_FLAGS);
    const uint16_t guildField = fieldIndex(UF::CORPSE_FIELD_GUILD);
    if (dynamicFlagsField != 0xFFFF) look.dynamicFlags = entity.getField(dynamicFlagsField);
    if (guildField != 0xFFFF) look.guildId = entity.getField(guildField);
    owner_.corpseSpawnCallbackRef()(guid, look, entity.getX(), entity.getY(), entity.getZ(),
                                    entity.getOrientation());
    return true;
}

void EntityController::onValuesUpdateCorpse(const UpdateBlock& block, const std::shared_ptr<Entity>& entity) {
    if (!entity) return;
    // 0x007061e0: a change of CORPSE_FIELD_DYNAMIC_FLAGS' lootable bit adds or
    // takes away the loot sparkle.
    const uint16_t dynamicFlagsField = fieldIndex(UF::CORPSE_FIELD_DYNAMIC_FLAGS);
    if (dynamicFlagsField != 0xFFFF && block.fields.find(dynamicFlagsField) != block.fields.end() &&
        owner_.corpseLootableCallbackRef()) {
        owner_.corpseLootableCallbackRef()(
            block.guid, (entity->getField(dynamicFlagsField) & kCorpseDynamicFlagLootable) != 0);
    }
    // 0x00706240: a change of CORPSE_FIELD_FLAGS builds the corpse's model
    // again (0x00706120) - bones, a hidden helm or cloak.
    const uint16_t flagsField = fieldIndex(UF::CORPSE_FIELD_FLAGS);
    if (flagsField == 0xFFFF || block.fields.find(flagsField) == block.fields.end()) return;
    if (owner_.playerDespawnCallbackRef()) owner_.playerDespawnCallbackRef()(block.guid);
    spawnCorpseFromFields(block.guid, *entity);
}

bool EntityController::spawnDynamicObjectFromFields(uint64_t guid, const Entity& entity) {
    const uint16_t bytesIdx = fieldIndex(UF::DYNAMICOBJECT_BYTES);
    const uint16_t spellIdx = fieldIndex(UF::DYNAMICOBJECT_SPELLID);
    const uint16_t radiusIdx = fieldIndex(UF::DYNAMICOBJECT_RADIUS);
    if (bytesIdx == 0xFFFF || spellIdx == 0xFFFF || radiusIdx == 0xFFFF) return false;
    if (!owner_.dynamicObjectSpawnCallbackRef()) return true;
    // The object's own scale (+0x9c), which its model's multiplies
    // (0x00704d90).
    float scale = 1.0f;
    if (const uint16_t scaleIdx = fieldIndex(UF::OBJECT_FIELD_SCALE_X); scaleIdx != 0xFFFF) {
        if (const uint32_t raw = entity.getField(scaleIdx); raw != 0) scale = bitsToFloat(raw);
    }
    // The cast (0x00804cc0): its caster unit and its time; without the
    // fields, none, and the model is never held back.
    uint64_t caster = 0;
    uint32_t castTime = 0;
    if (const uint16_t casterIdx = fieldIndex(UF::DYNAMICOBJECT_CASTER); casterIdx != 0xFFFF) {
        caster = entity.getField(casterIdx) |
                 (static_cast<uint64_t>(entity.getField(static_cast<uint16_t>(casterIdx + 1))) << 32);
    }
    if (const uint16_t timeIdx = fieldIndex(UF::DYNAMICOBJECT_CASTTIME); timeIdx != 0xFFFF)
        castTime = entity.getField(timeIdx);
    // The transport it rides, where that is known: one that is not leaves
    // it in the world (0x004f4230).
    uint64_t transportGuid = 0;
    if (const auto it = owner_.transportAttachmentsRef().find(guid);
        it != owner_.transportAttachmentsRef().end() && !it->second.offsetNeedsTransportResolution) {
        transportGuid = it->second.transportGuid;
    }
    owner_.dynamicObjectSpawnCallbackRef()(guid, entity.getField(spellIdx), caster, castTime,
                                           static_cast<uint8_t>(entity.getField(bytesIdx) & 0xFF),
                                           bitsToFloat(entity.getField(radiusIdx)), scale, entity.getX(),
                                           entity.getY(), entity.getZ(), entity.getOrientation(), transportGuid);
    return true;
}

// 0x00705f30: the player's own is not there to be reclaimed.
void EntityController::corpseGone(uint64_t guid) {
    if (owner_.corpseGuidRef() == guid) owner_.corpseGuidRef() = 0;
    if (owner_.playerDespawnCallbackRef()) owner_.playerDespawnCallbackRef()(guid);
}

void EntityController::onCreateCorpse(const UpdateBlock& block, const std::shared_ptr<Entity>& entity) {
    // Every corpse is drawn from its own fields, the player's own included.
    const bool drawnFromFields = entity && spawnCorpseFromFields(block.guid, *entity);
    // The player's own, and no bones of it (0x00705b20): CMSG_RECLAIM_CORPSE
    // names it while it is in sight. Where it lies is MSG_CORPSE_QUERY's to
    // say, and only to a ghost - this took the place from the object, so the
    // bones of an old death stood on the map as the corpse.
    {
        // CORPSE_FIELD_OWNER is at index 6 (uint64, low word at 6, high at 7)
        uint16_t ownerLowIdx = 6;
        auto ownerLowIt = block.fields.find(ownerLowIdx);
        uint32_t ownerLow = (ownerLowIt != block.fields.end()) ? ownerLowIt->second : 0;
        auto ownerHighIt = block.fields.find(ownerLowIdx + 1);
        uint32_t ownerHigh = (ownerHighIt != block.fields.end()) ? ownerHighIt->second : 0;
        uint64_t ownerGuid = (static_cast<uint64_t>(ownerHigh) << 32) | ownerLow;
        if (ownerGuid == owner_.getPlayerGuid() || ownerLow == static_cast<uint32_t>(owner_.getPlayerGuid())) {
            const auto flagsIt = block.fields.find(fieldIndex(UF::CORPSE_FIELD_FLAGS));
            if (flagsIt == block.fields.end() || (flagsIt->second & kCorpseFlagBones) == 0)
                owner_.corpseGuidRef() = block.guid;

            // Corpse objects carry ownership and position but not a standalone
            // render model. Reuse the owning character's appearance and equipment
            // under the corpse GUID, then force the queued instance into DEATH.
            // A field layout without the corpse's own fields falls back on that.
            auto characterIt = std::find_if(owner_.charactersRef().begin(), owner_.charactersRef().end(),
                [&](const Character& character) { return character.guid == owner_.getPlayerGuid(); });
            if (!drawnFromFields && characterIt != owner_.charactersRef().end() &&
                owner_.playerSpawnCallbackRef()) {
                glm::vec3 canonical = core::coords::serverToCanonical(
                    glm::vec3(block.x, block.y, block.z));
                float orientation = core::coords::serverToCanonicalYaw(block.orientation);
                owner_.playerSpawnCallbackRef()(
                    block.guid, 0,
                    static_cast<uint8_t>(characterIt->race),
                    static_cast<uint8_t>(characterIt->gender),
                    characterIt->appearanceBytes,
                    characterIt->facialFeatures,
                    canonical.x, canonical.y, canonical.z, orientation);

                if (owner_.playerEquipmentCallbackRef()) {
                    std::array<uint32_t, 19> displayInfoIds{};
                    std::array<uint8_t, 19> inventoryTypes{};
                    const size_t count = std::min<size_t>(19, characterIt->equipment.size());
                    for (size_t i = 0; i < count; ++i) {
                        displayInfoIds[i] = characterIt->equipment[i].displayModel;
                        inventoryTypes[i] = characterIt->equipment[i].inventoryType;
                    }
                    owner_.playerEquipmentCallbackRef()(block.guid, displayInfoIds, inventoryTypes);
                }
            }
            if (!drawnFromFields && owner_.npcDeathCallbackRef()) {
                owner_.npcDeathCallbackRef()(block.guid);
            }
            LOG_INFO("Corpse object detected: guid=0x", std::hex, block.guid, std::dec,
                     " server=(", block.x, ", ", block.y, ", ", block.z,
                     ") map=", owner_.currentMapIdRef());
        }
    }
}

// ============================================================
// Type-specific VALUES UPDATE handlers
// ============================================================

void EntityController::handleDisplayIdChange(const UpdateBlock& block,
                                              const std::shared_ptr<Entity>& entity,
                                              const std::shared_ptr<Unit>& unit,
                                              const UnitFieldUpdateResult& result) {
    if (!result.displayIdChanged || unit->getDisplayId() == 0 ||
        unit->getDisplayId() == result.oldDisplayId)
        return;

    bool isDeadNow = isUnitCorpseState(
        unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags());
    dispatchEntitySpawn(block.guid, entity->getType(), entity, unit,
                        isDeadNow && !result.npcDeathNotified);
    if (owner_.addonEventCallbackRef()) {
        for (const auto& token : owner_.unitTokensForGuid(block.guid))
            if (token != "player") pendingEvents_.emit("UNIT_MODEL_CHANGED", {token});
    }
}

void EntityController::forceDisplayUpdate(uint64_t guid) {
    // SMSG_FORCE_DISPLAY_UPDATE (0x00716cd0): the unit's model built again
    // from what it now is (its vtable's +0x1c with 1, 0x0073e410).
    auto entity = entityManager.getEntity(guid);
    if (!entity || !entity->isUnit()) return;
    auto unit = std::static_pointer_cast<Unit>(entity);
    if (guid == owner_.getPlayerGuid()) {
        if (owner_.playerModelRebuildCallbackRef()) owner_.playerModelRebuildCallbackRef()();
        return;
    }
    if (unit->getDisplayId() == 0) return;
    dispatchEntitySpawn(guid, entity->getType(), entity, unit,
                        isUnitCorpseState(unit->getHealth(), unit->getMaxHealth(), unit->getDynamicFlags()));
}

void EntityController::onValuesUpdateUnit(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    UnitFieldUpdateResult result = applyUnitFieldsOnUpdate(block, entity, unit, ufi);
    handleDisplayIdChange(block, entity, unit, result);
}

void EntityController::onValuesUpdatePlayer(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    // Other player visible items
    if (block.guid != owner_.getPlayerGuid()) {
        owner_.updateOtherPlayerVisibleItems(block.guid, entity->getFields());
    }

    // Unit field update (player IS a unit)
    auto unit = std::static_pointer_cast<Unit>(entity);
    UnitFieldIndices ufi = UnitFieldIndices::resolve();
    UnitFieldUpdateResult result = applyUnitFieldsOnUpdate(block, entity, unit, ufi);

    // Pre-WotLK aura sync from UNIT_FIELD_AURAS when those fields are updated
    if (block.guid == owner_.getPlayerGuid()) {
        syncPreWotlkAurasFromFields(entity);
    }

    // Display ID changed - re-spawn/model-change
    handleDisplayIdChange(block, entity, unit, result);

    // Self-player stat/inventory/quest field updates
    if (block.guid == owner_.getPlayerGuid()) {
        const bool needCoinageDetectSnapshot =
            (owner_.pendingMoneyDeltaRef() != 0 && owner_.pendingMoneyDeltaTimerRef() > 0.0f);
        FlatFieldMap oldFieldsSnapshot;
        if (needCoinageDetectSnapshot) {
            oldFieldsSnapshot = owner_.lastPlayerFieldsRef();
        }
        if (block.hasMovement && block.runSpeed > 0.1f && block.runSpeed < 100.0f) {
            // Speed is independent of mount ownership: slows and ordinary movement
            // snapshots may report base-speed values while UNIT_FIELD_MOUNTDISPLAYID
            // still authoritatively says the player is mounted.
            if (auto* movement = owner_.getMovementHandler()) {
                movement->applyServerMovementSpeeds(
                    block.walkSpeed, block.runSpeed, block.runBackSpeed,
                    block.swimSpeed, block.swimBackSpeed, block.flightSpeed,
                    block.flightBackSpeed, block.turnRate, block.pitchRate);
            }
        }
        // PLAYER_GUILDID or PLAYER_GUILDRANK moving (UNIT_END + 3, + 4): the
        // client's watchers on them (0x006e1bb0, 0x006d1ae0, registered at
        // 0x250 + 0xc / + 0x10 and called only on a change, 0x004d5150) ask
        // for the guild rights and the money the player may take
        // (0x005caa40).
        // (Their events, any player's, are applyValuesUpdate's.)
        if (const uint16_t unitEnd = fieldIndex(UF::UNIT_END); unitEnd != 0xFFFF) {
            bool guildMoved = false;
            for (const uint16_t key : {static_cast<uint16_t>(unitEnd + 3),
                                       static_cast<uint16_t>(unitEnd + 4)}) {
                const auto now = block.fields.find(key);
                if (now == block.fields.end()) continue;
                const auto& last = owner_.lastPlayerFieldsRef();
                const auto was = last.find(key);
                if ((was == last.end() ? 0u : was->second) != now->second) guildMoved = true;
            }
            if (guildMoved) owner_.requestGuildPermissions();
        }
        // The glyph sockets, watched one dword each exactly as the client watches
        // them: 0x004d5a80(kind 4, +0x1248 .. +0x125c, 4, 0x006daa80) for the six
        // GlyphProperties ids and (+0x1260, 4, 0x006dab80) for the unlocked
        // bitmask. What a socket field says when it moves depends on what it held
        // before and what it holds now, and the client asks both questions the same
        // way - is the value an id GlyphProperties.dbc has a row for (the range and
        // lookup test at 0x006daa80) - and answers GLYPH_UPDATED (0x265) for
        // glyph->glyph, GLYPH_REMOVED (0x264) for glyph->nothing, GLYPH_ADDED
        // (0x263) for nothing->glyph, and nothing at all when neither side is a
        // glyph. Every one carries the socket's Lua-facing number (index + 1),
        // which is what blizzard_glyphui.lua:337-365 uses to find the
        // GlyphFrameGlyph<index> to redraw, which sound to play and which animation
        // to stop; a glyph event naming no slot reaches no slot. A socket bit
        // gained or lost in the unlocked mask is GLYPH_ENABLED (0x266) /
        // GLYPH_DISABLED (0x267) with the same number, per bit (0x006dab80).
        // Nothing here runs for a create block: the client installs these watchers
        // only once the object is live (0x007158c0), so logging in with glyphs
        // already scribed announces nothing either.
        owner_.ensureGlyphPropertiesLoaded();
        const auto& lastFields = owner_.lastPlayerFieldsRef();
        bool arenaFieldsMoved = false;
        if (const uint16_t arena = fieldIndex(UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1); arena != 0xFFFF) {
            arenaFieldsMoved = std::any_of(block.fields.begin(), block.fields.end(), [&](const auto& f) {
                if (f.first < arena || f.first >= arena + 21) return false;
                const auto was = lastFields.find(f.first);
                return (was == lastFields.end() ? 0u : was->second) != f.second;
            });
        }
        if (const uint16_t glyphsIdx = fieldIndex(UF::PLAYER_FIELD_GLYPHS_1);
            glyphsIdx != 0xFFFF) {
            for (uint16_t i = 0; i < GameHandler::MAX_GLYPH_SLOTS; ++i) {
                const uint16_t key = static_cast<uint16_t>(glyphsIdx + i);
                const auto now = block.fields.find(key);
                if (now == block.fields.end()) continue;      // this socket did not move
                const auto was = lastFields.find(key);
                const uint32_t oldId = was == lastFields.end() ? 0u : was->second;
                if (oldId == now->second) continue;           // the watcher fires on a change
                uint32_t unused = 0;
                const bool hadGlyph = owner_.getGlyphPropertiesType(oldId, unused);
                const bool hasGlyph = owner_.getGlyphPropertiesType(now->second, unused);
                if (!hadGlyph && !hasGlyph) continue;
                pendingEvents_.emit(hadGlyph ? (hasGlyph ? "GLYPH_UPDATED" : "GLYPH_REMOVED")
                                             : "GLYPH_ADDED",
                                    {std::to_string(i + 1)});
            }
        }
        if (const uint16_t enabledIdx = fieldIndex(UF::PLAYER_GLYPHS_ENABLED);
            enabledIdx != 0xFFFF) {
            const auto now = block.fields.find(enabledIdx);
            if (now != block.fields.end()) {
                const auto was = lastFields.find(enabledIdx);
                const uint32_t oldMask = was == lastFields.end() ? 0u : was->second;
                for (uint32_t bit = 0; bit < GameHandler::MAX_GLYPH_SLOTS; ++bit) {
                    const uint32_t mask = 1u << bit;
                    if (((oldMask ^ now->second) & mask) == 0) continue;
                    pendingEvents_.emit((now->second & mask) ? "GLYPH_ENABLED" : "GLYPH_DISABLED",
                                        {std::to_string(bit + 1)});
                }
            }
        }
        // The spell power the realm hands the pet, the dword straight after the
        // unlocked mask (+0x1008 +0x1264). The client watches that one dword too
        // (0x006d1cb0) and answers PET_SPELL_POWER_UPDATE (0x2a2) with no
        // arguments at all; petpaperdollframe.lua:30,184 takes it straight to
        // PetPaperDollFrame_SetSpellBonusDamage, whose number comes back from
        // GetPetSpellBonusDamage (0x0060e410) reading this same field. So the pet
        // sheet's Spell Bonus Damage line is the server's figure, and it only
        // moves when this says it moved.
        if (const uint16_t petPowerIdx = fieldIndex(UF::PLAYER_FIELD_PET_SPELL_POWER);
            petPowerIdx != 0xFFFF) {
            const auto now = block.fields.find(petPowerIdx);
            if (now != block.fields.end()) {
                const auto was = lastFields.find(petPowerIdx);
                if ((was == lastFields.end() ? 0u : was->second) != now->second)
                    pendingEvents_.emit("PET_SPELL_POWER_UPDATE", {});
            }
        }
        // The faction drawn under the experience bar, which is the realm's
        // choice and not this client's: PLAYER_FIELD_WATCHED_FACTION_INDEX holds
        // a reputation list index, and GetWatchedFactionInfo (0x005d1240) reads
        // that field rather than any local selection.  The client has a watch on
        // the same dword - blob 0x10e8, four bytes, event 362 = UPDATE_FACTION
        // (0x006e5180) - so a faction the realm restores at login, or one set
        // from another client, redraws the reputation bar here too, and not only
        // the click that asked for it.
        if (const uint16_t watchedIdx = fieldIndex(UF::PLAYER_FIELD_WATCHED_FACTION_INDEX);
            watchedIdx != 0xFFFF) {
            const auto now = block.fields.find(watchedIdx);
            if (now != block.fields.end()) {
                const auto was = lastFields.find(watchedIdx);
                if ((was == lastFields.end() ? 0u : was->second) != now->second)
                    pendingEvents_.emit("UPDATE_FACTION", {"player"});   // 0x006cddd0: "player"
            }
        }
        // The honour counters, which raise PLAYER_PVP_KILLS_CHANGED (461).  Of
        // the four fields the panels read, the client watches three: +0x10d4
        // **two bytes** wide - the low halfword of PLAYER_FIELD_KILLS, this
        // session's count, and not the yesterday halfword above it - plus
        // today's contribution (+0x10d8) and the lifetime count (+0x10e0)
        // (0x006e5180).  Yesterday's contribution is not watched at all, so the
        // daily reset announces nothing.  honorframe.lua:2 and pvpframe.lua:15
        // refresh from the event, and the numbers they set come through
        // GetPVPSessionStats / GetPVPYesterdayStats / GetPVPLifetimeStats, which
        // answer from these fields - so without the event both panels keep
        // whatever they showed when they were opened, however many kills the
        // realm reports afterwards.
        bool pvpKillsChanged = false;
        for (const std::pair<uint16_t, uint32_t>& probe :
             {std::pair<uint16_t, uint32_t>{fieldIndex(UF::PLAYER_FIELD_KILLS), 0xFFFFu},
              std::pair<uint16_t, uint32_t>{fieldIndex(UF::PLAYER_FIELD_TODAY_CONTRIBUTION), 0xFFFFFFFFu},
              std::pair<uint16_t, uint32_t>{fieldIndex(UF::PLAYER_FIELD_LIFETIME_HONORBALE_KILLS), 0xFFFFFFFFu}}) {
            if (probe.first == 0xFFFF) continue;
            const auto now = block.fields.find(probe.first);
            if (now == block.fields.end()) continue;
            const auto was = lastFields.find(probe.first);
            const uint32_t oldVal = (was == lastFields.end()) ? 0u : was->second;
            if ((oldVal & probe.second) != (now->second & probe.second)) pvpKillsChanged = true;
        }
        if (pvpKillsChanged) pendingEvents_.emit("PLAYER_PVP_KILLS_CHANGED", {"player"});   // 0x006cddd0
        // The rank dword, watched fourth by the very same block: `4, 0x1c, 4`
        // straight after the three honour counters above, and 0x006e5960 puts the
        // identical watch on the identical offset again.  Blob dword 7 of a
        // player's fields is what the client's own descriptor table calls
        // PLAYER_BYTES_3 (the record at 0x00ac6750), and that table numbers the
        // player block from blob dword 0 = the first field past UNIT_END, so dword
        // 7 is wire 155 - the same dword the inebriation code already takes a byte
        // out of at +0x1d.  The callback is the block's shared raiser rather than
        // a body of its own: 0x006cddd0 loads the event number out of its own
        // registration frame ([ebp+0x1c]) and hands it to 0x0081b530 with "%s",
        // "player", so the notice names its unit and nothing else - exactly how
        // the XP (0x97), exhaustion (0x18e) and spell-bonus (0xa4) watches in this
        // block come out, and how PLAYER_DAMAGE_DONE_MODS is raised above.  The
        // number here is 0x1ce = 462 PLAYER_PVP_RANK_CHANGED, and no other place
        // in the client names it - the whole event is left over from the expansion
        // whose realm kept a character's PvP rank in these four bytes.
        //
        // Nothing recomputes a rank because of it, and that part is faithful
        // rather than missing: UnitPVPRank (0x00611c40) resolves its unit token
        // and then pushes 0 whatever it resolved, GetPVPRankProgress (0x00608560)
        // is a bare push of 0, and 12340 has no GetMaxPVPRank at all.  What the
        // three listeners do with the notice is redraw what they can already read:
        // characterframe.lua:80 sets the character name back through
        // UnitPVPName("player"), and honorframe.lua:8 and pvpframe.lua:27 call
        // HonorFrame_Update / PVPHonor_Update, which take their numbers from
        // GetPVPSessionStats, GetPVPYesterdayStats and GetPVPLifetimeStats - so
        // the same panel refresh the kills watch already gives this one gives too,
        // and a realm that moves any of the four bytes - the inebriation byte
        // being the one WotLK really writes - no longer leaves them showing what
        // they did when the panel was opened.
        if (const uint16_t bytes3Idx = fieldIndex(UF::PLAYER_BYTES_3);
            bytes3Idx != 0xFFFF) {
            const auto now = block.fields.find(bytes3Idx);
            if (now != block.fields.end()) {
                const auto was = lastFields.find(bytes3Idx);
                const uint32_t before = was == lastFields.end() ? 0u : was->second;
                if (before != now->second)
                    pendingEvents_.emit("PLAYER_PVP_RANK_CHANGED", {"player"});
                // 0x006da6b0 watches the inebriation byte (4, 0x1d): a target
                // the player may attack (0x00729740) shows its level by how
                // drunk the player is, so UNIT_LEVEL "target" is raised.
                const uint64_t target = owner_.getTargetGuid();
                if (((before >> 8) & 0xFFu) != ((now->second >> 8) & 0xFFu) && target != 0 &&
                    owner_.unitMayAttack(owner_.getPlayerGuid(), target))
                    pendingEvents_.emit("UNIT_LEVEL", {"target"});
            }
        }
        // The two currency counters.  The client watches both dwords whole -
        // "4, 0x11a4, 4" and "4, 0x11a8, 4" in the registration block at
        // 0x006e5180, which its own descriptor table names
        // PLAYER_FIELD_HONOR_CURRENCY (index 1277) and
        // PLAYER_FIELD_ARENA_CURRENCY (1278), both of which this layout already
        // decodes.  The two callbacks it puts on them are one body written twice
        // and aimed at each other's field (0x006da3c0, 0x006da430): whichever of
        // the two moved, it raises HONOR_CURRENCY_UPDATE (497) and
        // CURRENCY_DISPLAY_UPDATE (605) together, naming no arguments.  Those
        // are the client's only two raises of 497, and the only two raises of
        // 605 that come from the player at all - its one other raise
        // (0x005b0660) goes through a rebuild of the token list, which reads the
        // known-currency mask at +0x790 / +0x794 and has no counterpart here.
        //
        // pvpframe.lua:17,42 answers 497 with PVPHonor_Update, whose honor and
        // arena lines are GetHonorCurrency and GetArenaCurrency
        // (pvpframe.lua:515-516) - the two numbers applyPlayerStatFields above
        // stores from exactly these fields - and mainmenubar.lua:177,193 answers
        // 605 by rebuilding the token row, and by turning showTokenFrame on the
        // first time a token is counted at all.  Neither notice was ever sent, so
        // the PvP panel kept the points it had when it opened, however much the
        // realm paid out afterwards, and the row stayed empty however much was
        // held.
        //
        // The counters are probed one after the other rather than tested as a
        // pair because the client watches them one after the other, and each
        // watcher gets its own callback: two counters moving in one block is two
        // coin sounds asked for, not one.
        for (const uint16_t probe : {fieldIndex(UF::PLAYER_FIELD_HONOR_CURRENCY),
                                     fieldIndex(UF::PLAYER_FIELD_ARENA_CURRENCY)}) {
            if (probe == 0xFFFF) continue;  // a layout naming no such counter
            const auto now = block.fields.find(probe);
            if (now == block.fields.end()) continue;
            const auto was = lastFields.find(probe);
            const uint32_t oldVal = (was == lastFields.end()) ? 0u : was->second;
            if (oldVal == now->second) continue;
            // Both callbacks play the loot window's coin, and only when the
            // counter came up (0x006da3c0, 0x006da430): each compares the field
            // as stored against what the watcher was handed, and stores it only
            // in the direction that means an increase.  Which side is which can
            // be read off the watcher mechanism itself - the notify driver
            // (0x004d5550) writes no field storage at all, the comparison inside
            // it (0x004d5150) reads the watcher's own copy at +0x1c against
            // another at +0x20, and the copy at +0x1c is what the commit
            // (0x004d52b0) memcpys into the object afterwards.  So at the moment
            // the callback runs, object storage holds the previous number and the
            // pointer it receives the new one, which is the same pairing this
            // loop has: the snapshot against block.fields.
            if (oldVal < now->second) {
                if (auto* ac = owner_.services().audioCoordinator) {
                    if (auto* sfx = ac->getUiSoundManager()) sfx->playLootCoinSmall();
                }
            }
            // Each watcher raises its own pair: both counters moving in one
            // block is two HONOR_CURRENCY_UPDATE / CURRENCY_DISPLAY_UPDATE.
            pendingEvents_.emit("HONOR_CURRENCY_UPDATE", {});
            pendingEvents_.emit("CURRENCY_DISPLAY_UPDATE", {});
        }
        // A currency token slot (118-149) holding another item or none: the
        // container-slot handler raises CURRENCY_DISPLAY_UPDATE for these
        // slots whatever the items are (0x005d9790: `slot - 0x76 < 0x20` ->
        // 0x005b0660), once per slot that moved. The bag-side check
        // (InventoryHandler's signature) cannot see them: a token's object is
        // destroyed or made in another packet than its slot's change (T611).
        if (const uint16_t head = fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD); head != 0xFFFF) {
            constexpr uint16_t kFirstTokenSlot = 0x76, kTokenSlots = 0x20;
            for (uint16_t slot = kFirstTokenSlot; slot < kFirstTokenSlot + kTokenSlots; ++slot) {
                bool moved = false;
                for (uint16_t half = 0; half < 2; ++half) {
                    const uint16_t idx = static_cast<uint16_t>(head + slot * 2 + half);
                    const auto now = block.fields.find(idx);
                    if (now == block.fields.end()) continue;
                    const auto was = lastFields.find(idx);
                    if ((was == lastFields.end() ? 0u : was->second) != now->second) moved = true;
                }
                if (moved) pendingEvents_.emit("CURRENCY_DISPLAY_UPDATE", {});
            }
        }
        // The two points fields, which the client puts **one** watch over
        // rather than two: 0x005e8470 registers `4, 0xda0, 8` over
        // PLAYER_CHARACTER_POINTS1 and PLAYER_CHARACTER_POINTS2 together, with
        // the callback at 0x005e8330, and 0x005eaf70 re-puts the same pair
        // when the player frame is torn down and rebuilt.  That callback is
        // the only raise of CHARACTER_POINTS_CHANGED (246) anywhere in the
        // client, and it names both fields - each current dword minus the one
        // the watcher was handed - through a "%d%d", whichever of the two
        // moved: the other difference is simply 0.  Both listeners care about
        // the second one: chatframe.lua:2603 prints LEVEL_UP_SKILL_POINTS with
        // `UnitCharacterPoints("player")`'s second value - which 0x00610fb0
        // answers out of this very pair of dwords - and only when the second
        // difference is above 0, and skillframe.lua:10 and paperdollframe.lua:
        // 119 refresh on the event alone.  It was raised with two zeroes, so
        // the line was never printed no matter how many points the realm gave.
        //
        // The watcher's own baseline is what keeps this honest.  The watch is
        // registered with the fields as they already stand, so a character who
        // logs in holding points and slots hears nothing at all; raising the
        // event on the first block seen would print the whole total as a gain.
        // So the create block only sets the baseline - the snapshot is seeded
        // from it before any update block is read - and a field a block leaves
        // out keeps the value the snapshot has rather than counting as a change.
        // A field the snapshot does not hold was never sent, and the realms send
        // a create block's fields only where they are not zero: it is zero, so
        // the usual 0 -> 1 at a level-up is a change like any other.
        //
        // The differences are the object's value less the one the watcher was
        // handed (0x005e8330: +0xda0 - handed[0], +0xda4 - handed[1]). The
        // watcher runs before its copy is committed into the object (0x004d52b0
        // memcpys it there afterwards, the same mechanism the currency
        // watchers above are read by), so the object still holds the previous
        // number and the watcher the new: old less new. So chatframe.lua's
        // `arg2 > 0` is a free profession slot taken, and the line it prints
        // ("you now have %d professions free") follows learning one.
        if (const uint16_t talentIdx = fieldIndex(UF::PLAYER_CHARACTER_POINTS1);
            talentIdx != 0xFFFF && !lastFields.empty()) {
            if (const uint16_t skillIdx = fieldIndex(UF::PLAYER_CHARACTER_POINTS2);
                skillIdx != 0xFFFF) {
                auto was = [&](uint16_t idx) {
                    const auto it = lastFields.find(idx);
                    return it == lastFields.end() ? 0u : it->second;
                };
                auto current = [&](uint16_t idx) {
                    const auto now = block.fields.find(idx);
                    return now == block.fields.end() ? was(idx) : now->second;
                };
                const auto oldTalents = static_cast<int32_t>(was(talentIdx));
                const auto oldSkills = static_cast<int32_t>(was(skillIdx));
                const auto talents = static_cast<int32_t>(current(talentIdx));
                const auto skills = static_cast<int32_t>(current(skillIdx));
                if (talents != oldTalents || skills != oldSkills)
                    pendingEvents_.emit("CHARACTER_POINTS_CHANGED",
                                        {std::to_string(oldTalents - talents),
                                         std::to_string(oldSkills - skills)});
            }
        }
        // The ammunition the realm says is loaded, watched on its own just as the
        // client watches it.  The registration block at 0x005e8470 puts a second
        // watch right after the points pair - `4, 0x1068, 4`, blob dword 1050,
        // which the client's own descriptor table names PLAYER_AMMO_ID (index
        // 1198) - and 0x005eaf70 re-puts the same watch when the player frame is
        // rebuilt.  Its callback at 0x005e83e0 is the client's only raise of
        // UNIT_INVENTORY_CHANGED (147) that comes from that field, and it names
        // "player": before the raise it touches the loaded entry among the item
        // records - 0x006de7e0 finds the record and answers its +0x14, the same
        // dword GetInventoryItemQuality (0x005ea040) answers with - so the notice
        // goes out with the record already in hand and the sheet re-reads the
        // slot.
        //
        // That re-read is the whole point of the event.  paperdollframe.lua:1191
        // refreshes a paperdoll button on UNIT_INVENTORY_CHANGED only when the
        // first argument is "player", and the ammo button is one of those buttons:
        // paperdollframe.xml:1044 defines CharacterAmmoSlot with no id of its own,
        // which leaves GetID() at 0 = INVSLOT_AMMO.  Nothing here ever mentioned
        // the field, so a hunter who walked into a vendor and bought arrows, or
        // whose realm changed what was loaded from anywhere else, kept the square
        // as it was drawn when the sheet was opened.
        //
        // The event carries no arguments other than the unit, so unlike the points
        // pair above there is no baseline to keep: a first block whose field is not
        // zero asks for a redraw, which costs nothing and says nothing false.
        if (const uint16_t ammoIdx = fieldIndex(UF::PLAYER_AMMO_ID); ammoIdx != 0xFFFF) {
            const auto now = block.fields.find(ammoIdx);
            if (now != block.fields.end()) {
                const auto was = lastFields.find(ammoIdx);
                if ((was == lastFields.end() ? 0u : was->second) != now->second) {
                    pendingEvents_.emit("UNIT_INVENTORY_CHANGED", {"player"});
                    // 0x005e83e0: the ammunition's model on the player, at 24.
                    if (owner_.unitAmmoCallbackRef())
                        owner_.unitAmmoCallbackRef()(owner_.getPlayerGuid(), now->second, 24, true);
                }
            }
        }
        // The four rune regen rates, one watcher each (0x006e0000: `4, 0x1214
        // .. 0x1220, 4, 0x006da8f0`; the watcher gets the old value, the fields
        // hold the new one): the cooling runes of that type go on the new
        // rate, each with an ACTIONBAR_UPDATE_COOLDOWN (0x005a7cc0).
        if (const uint16_t regenIdx = fieldIndex(UF::PLAYER_RUNE_REGEN_1); regenIdx != 0xFFFF) {
            for (uint16_t t = 0; t < 4; ++t) {
                const uint16_t key = static_cast<uint16_t>(regenIdx + t);
                const auto now = block.fields.find(key);
                if (now == block.fields.end()) continue;
                const auto was = lastFields.find(key);
                const uint32_t old = was == lastFields.end() ? 0u : was->second;
                if (old == now->second) continue;
                const int moved = owner_.runeRegenChanged(static_cast<uint8_t>(t), std::bit_cast<float>(old));
                for (int k = 0; k < moved; ++k) pendingEvents_.emit("ACTIONBAR_UPDATE_COOLDOWN");
            }
        }
        // What it costs to take the ring back, and when each piece of it was
        // sold, watched as one block: 0x00585f80 puts `4, 0x1074, 0x60` -
        // twenty-four dwords, which the client's own descriptor table names
        // PLAYER_FIELD_BUYBACK_PRICE_1 (1201, covering twelve) and
        // PLAYER_FIELD_BUYBACK_TIMESTAMP_1 (1213, twelve more) - and 0x00585fe0
        // takes it away again; the two are called from the pair of routines at
        // 0x00528010 and 0x00528c30 that set the local player object up and tear
        // it down.  The callback at 0x00585f60 is three moves: rebuild the
        // merchant window's list (0x00584bb0, which walks the twelve ring slots of
        // the player's own item store - the ring's items are ordinary instances
        // there, which is why 1213 is a timestamp and not an item id; the routine
        // counts them from 75 and stores the zero-based 74..85 this file already
        // uses, by subtracting one from its loop variable - keeps the rows in
        // DAT_00bf90f8 and the count in DAT_00bfa3f4, and drops a slot whose
        // price dword is zero), then `FUN_0081b530(0x12f, 0)` -
        // MERCHANT_UPDATE (303) with no arguments at all.
        //
        // This is the only way a ring the realm rewrote on its own ever reaches
        // the window.  WoWee mirrors the ring from its own sell and buyback
        // packets and notifies from that mirror alone, so a login block that
        // arrives with a ring still in it - the realm keeps the twelve slots across
        // a reconnect - or a sale made on another client said nothing, and the tab
        // kept drawing whatever it had listed when it was opened.  The client asks
        // its fields instead: 0x00584b00 answers `+0x1074 + idx*4` with the index
        // bounded at 0xb, and GetBuybackItemInfo (0x00585070) calls it for the
        // third value, so the price printed is the realm's number.
        //
        // The watch is raised unconditionally, as the client's is: a closed
        // merchant window ignores the event, because merchantframe.lua:19-21
        // updates only `if (self:IsVisible())`.  It is worth saying so, because
        // the mirror path in the inventory handler (notifyBuybackChanged) does
        // gate on the window being open, and for its own reason: that one reports
        // an action this client took, while this one reports the realm's own state
        // moving, which has to be recorded whether or not anything is drawing it.
        bool buybackMoved = false;
        for (const uint16_t probe : {fieldIndex(UF::PLAYER_FIELD_BUYBACK_PRICE_1),
                                     fieldIndex(UF::PLAYER_FIELD_BUYBACK_TIMESTAMP_1)}) {
            if (probe == 0xFFFF) continue;   // a layout naming no such array
            for (uint16_t i = 0; i < 12; ++i) {
                const uint16_t key = static_cast<uint16_t>(probe + i);
                const auto now = block.fields.find(key);
                if (now == block.fields.end()) continue;   // this slot did not move
                const auto was = lastFields.find(key);
                if ((was == lastFields.end() ? 0u : was->second) != now->second)
                    buybackMoved = true;
            }
        }
        if (buybackMoved) pendingEvents_.emit("MERCHANT_UPDATE", {});
        // Which currencies the character has met, the pair of masks
        // PLAYER_FIELD_KNOWN_CURRENCIES is read as (blob +0x790 and +0x794).  The
        // client puts one eight-byte watch over the pair (0x006e5180 registers
        // `4, 0x790, 8` with the callback at 0x005b0640), and that callback is
        // three instructions of substance: it rebuilds the token list
        // (0x005b0030) and raises KNOWN_CURRENCY_TYPES_UPDATE (604) naming no
        // arguments.  That is the event's only raise in the whole client, and
        // this is where it belongs: the rows the tab draws are the currencies
        // whose bit stands, so a mask that moves is the token window changing
        // underneath itself - which is what the window's own OnEvent re-asks
        // about.  The pair is watched as one range, so both halves moving in one
        // block is one raise, and a callback that returns 1 is what a watcher
        // keeping itself installed looks like.
        if (const uint16_t knownIdx = fieldIndex(UF::PLAYER_FIELD_KNOWN_CURRENCIES);
            knownIdx != 0xFFFF) {
            bool maskMoved = false;
            for (uint16_t half = 0; half < 2; ++half) {
                const uint16_t key = static_cast<uint16_t>(knownIdx + half);
                const auto now = block.fields.find(key);
                if (now == block.fields.end()) continue;   // this half did not move
                const auto was = lastFields.find(key);
                if ((was == lastFields.end() ? 0u : was->second) != now->second) maskMoved = true;
            }
            if (maskMoved) pendingEvents_.emit("KNOWN_CURRENCY_TYPES_UPDATE", {});
        }
        // The titles the character has earned, which the realm hands over as six
        // dwords - PLAYER_FIELD_KNOWN_TITLES and the five after it, blob +0x778
        // through +0x78f, named three times in the client's own field table as
        // pairs (PLAYER__FIELD_KNOWN_TITLES at 626, _TITLES1 at 628, _TITLES2 at
        // 630).  The client watches those pairs, three watchers eight bytes wide
        // stepping from +0x778 to +0x788 (0x006e5180), and each callback raises
        // KNOWN_TITLES_UPDATE (498) naming no arguments.  That is the event the
        // character sheet's title dropdown is rebuilt from, and the mask itself
        // is what the dropdown asks about - IsTitleKnown (0x0051b410) reads these
        // same six dwords off the player object - so a character arriving with
        // titles already earned had nothing to show: the create block carries the
        // mask, no watcher is installed yet for it to move, and the only raise
        // this client ever made came from SMSG_TITLE_EARNED, which is not a
        // message for a title the character already had.
        //
        // One raise per pair that moved, because the client's watchers are one
        // pair apiece and their callbacks do not coalesce.  A watcher is asked
        // about its eight bytes at once, so a change in either dword of a pair
        // raises once for that pair; a pair the block did not carry at all moved
        // no bytes and raises nothing.
        if (const uint16_t titlesIdx = fieldIndex(UF::PLAYER_FIELD_KNOWN_TITLES);
            titlesIdx != 0xFFFF) {
            for (uint32_t group = 0; group < kKnownTitleGroups; ++group) {
                bool moved = false;
                for (uint32_t half = 0; half < 2; ++half) {
                    const uint16_t key = static_cast<uint16_t>(titlesIdx + group * 2 + half);
                    const auto now = block.fields.find(key);
                    if (now == block.fields.end()) continue;   // this dword did not move
                    const auto was = lastFields.find(key);
                    if ((was == lastFields.end() ? 0u : was->second) != now->second) moved = true;
                }
                if (moved) pendingEvents_.emit("KNOWN_TITLES_UPDATE", {"player"});   // 0x006cddd0
            }
        }
        // The player's own fields the client watches to ask every quest
        // giver's status again (the watchers 0x006e5180 installs, each calling 0x006d50c0):
        // a quest log slot (0x006df370), a quest done today (0x006d9f20), the
        // money (0x006da070) and a skill's value - the low half of its second
        // dword (0x006da4a0). Each watcher asks by itself (0x006d50c0 sends at
        // once), and 0x004d5150 calls a watcher once when anything in its range
        // moved: one ask per moved quest slot (0x14 bytes, 5 fields), per moved
        // daily dword, for the money and per moved profession skill (T584).
        int questStatusAsks = 0;
        bool dailyQuestsMoved = false;
        {
            const auto moved = [&](uint16_t key, uint32_t mask) {
                const auto now = block.fields.find(key);
                if (now == block.fields.end()) return false;
                const auto was = lastFields.find(key);
                return ((was == lastFields.end() ? 0u : was->second) & mask) != (now->second & mask);
            };
            // Watchers of 'width' fields each, 'count' of them from 'first'.
            const auto watchers = [&](UF first, uint16_t count, uint16_t width) {
                const uint16_t base = fieldIndex(first);
                if (base == 0xFFFF) return 0;
                int n = 0;
                for (uint16_t i = 0; i < count; ++i) {
                    for (uint16_t f = 0; f < width; ++f) {
                        if (moved(static_cast<uint16_t>(base + i * width + f), 0xFFFFFFFFu)) {
                            ++n;
                            break;
                        }
                    }
                }
                return n;
            };
            // 0x006da4a0 asks only for a skill whose SkillLine.dbc category
            // (+4) is 9, the secondary skills, or 11, the professions - a
            // weapon or class skill's rise asks nothing.
            const auto professionSkillsMoved = [&]() {
                const uint16_t base = fieldIndex(UF::PLAYER_SKILL_INFO_START);
                if (base == 0xFFFF) return 0;
                int n = 0;
                for (uint16_t i = 0; i < 128; ++i) {
                    const uint16_t idKey = static_cast<uint16_t>(base + i * 3);
                    if (!moved(static_cast<uint16_t>(idKey + 1), 0x0000FFFFu)) continue;
                    const auto now = block.fields.find(idKey);
                    const auto was = lastFields.find(idKey);
                    const uint32_t skillId = (now != block.fields.end()   ? now->second
                                              : was != lastFields.end() ? was->second
                                                                        : 0u) & 0xFFFFu;
                    if (skillId == 0) continue;
                    const uint32_t category = owner_.getSkillCategory(skillId);
                    if (category == 9 || category == 11) ++n;
                }
                return n;
            };
            const int dailyAsks = watchers(UF::PLAYER_FIELD_DAILY_QUESTS_1, kDailyQuests, 1);
            dailyQuestsMoved = dailyAsks > 0;
            questStatusAsks = watchers(UF::PLAYER_QUEST_LOG_START, 25, 5) + dailyAsks +
                              watchers(UF::PLAYER_FIELD_COINAGE, 1, 1) + professionSkillsMoved();
        }

        // The player's appearance bytes, each watched one byte wide (kind 4,
        // registered at 0x006e4780: +0x14 skin -> 0x006da870, +0x16 hair style
        // -> 0x006df530, +0x17 hair colour -> 0x006da7f0, +0x18 facial hair ->
        // 0x006df620; the face byte +0x15 has none). 0x004d5150 calls a
        // watcher only when its byte differs from the field's old value, and
        // each one, for the active player, raises BARBER_SHOP_APPEARANCE_APPLIED
        // (0x0052e4d0, event 0x23d) - once per moved byte. The old value is
        // the field's, not the character record's (the barber's preview
        // writes the record).
        bool appearanceMoved = false;
        {
            const auto& last = owner_.lastPlayerFieldsRef();
            auto movedBytes = [&](UF field, std::initializer_list<int> bytes) {
                const uint16_t idx = fieldIndex(field);
                if (idx == 0xFFFF) return 0;
                const auto now = block.fields.find(idx);
                if (now == block.fields.end()) return 0;
                const auto was = last.find(idx);
                const uint32_t old = was == last.end() ? 0u : was->second;
                int n = 0;
                for (const int b : bytes)
                    if (((old >> (8 * b)) & 0xFFu) != ((now->second >> (8 * b)) & 0xFFu)) ++n;
                return n;
            };
            const int moved = movedBytes(UF::PLAYER_BYTES, {0, 2, 3}) +
                              movedBytes(UF::PLAYER_BYTES_2, {0});
            for (int i = 0; i < moved; ++i)
                pendingEvents_.emit("BARBER_SHOP_APPEARANCE_APPLIED", {});
            appearanceMoved = moved > 0 || movedBytes(UF::PLAYER_BYTES, {1}) > 0;
        }

        // The combat ratings (+0x10ec, 25 dwords), PLAYER_SHIELD_BLOCK
        // (+0xdec) and PLAYER_FIELD_MOD_TARGET_RESISTANCE (+0x105c) are each
        // watched as one range by 0x006cddf0 (0x006e5180): COMBAT_RATING_UPDATE
        // (0x208, no arguments), then the skill list made again (0x005cd9b0:
        // SKILL_LINES_CHANGED) - once for each range that moved. Only the
        // ratings were heard, and without the list.
        {
            const auto& last = owner_.lastPlayerFieldsRef();
            auto rangeMoved = [&](UF first, uint16_t count) {
                const uint16_t idx = fieldIndex(first);
                if (idx == 0xFFFF) return 0;
                return std::any_of(block.fields.begin(), block.fields.end(), [&](const auto& f) {
                    if (f.first < idx || f.first >= idx + count) return false;
                    const auto was = last.find(f.first);
                    return (was == last.end() ? 0u : was->second) != f.second;
                }) ? 1 : 0;
            };
            const int moved = rangeMoved(UF::PLAYER_FIELD_COMBAT_RATING_1, 25) +
                              rangeMoved(UF::PLAYER_SHIELD_BLOCK, 1) +
                              rangeMoved(UF::PLAYER_FIELD_MOD_TARGET_RESISTANCE, 1);
            for (int i = 0; i < moved; ++i) {
                pendingEvents_.emit("COMBAT_RATING_UPDATE", {});
                pendingEvents_.emit("SKILL_LINES_CHANGED", {});
            }
        }

        // Merge block fields into the persistent snapshot. Both are sorted, so
        // a simple insert_or_assign per key keeps the invariant intact.
        for (const auto& [key, val] : block.fields) {
            owner_.lastPlayerFieldsRef().insert_or_assign(key, val);
        }
        // ...and the same watchers put the moved parts on the model (0x004ea6b0
        // / 0x004ea3e0 / 0x004ea2f0 / 0x004ea590) from the fields, whatever the
        // character record held. V659: leaving the barber's chair puts back the
        // fields as they stand, before the realm's update with the paid style
        // has come; that update then has to reach the model.
        if (appearanceMoved) {
            uint32_t bytes = 0;
            uint8_t facial = 0;
            if (owner_.getPlayerAppearanceFromFields(bytes, facial))
                owner_.previewPlayerAppearance(bytes, facial);
        }
        if (questStatusAsks > 0) {
            if (auto* qh = owner_.getQuestHandler()) {
                for (int i = 0; i < questStatusAsks; ++i) qh->queryAllQuestGiverStatuses();
                if (dailyQuestsMoved) qh->dailyQuestsChanged();
            }
        }
        if (needCoinageDetectSnapshot) {
            maybeDetectCoinageIndex(oldFieldsSnapshot, owner_.lastPlayerFieldsRef());
        }
        owner_.maybeDetectVisibleItemLayout();
        owner_.detectInventorySlotBases(block.fields);
        // The aura vision, PLAYER_FIELD_BYTES2's high byte (0x006d7030 ->
        // 0x00727a70): the state kits of the auras a changed bit shows or
        // hides.
        if (auto* spells = owner_.getSpellHandler())
            spells->onPlayerAuraVision(static_cast<uint8_t>(owner_.playerAuraVision()));

        // The override spells (PLAYER_FIELD_BYTES2's low word, 0x006d1c5d ->
        // 0x005abb40).
        if (const uint16_t b2 = fieldIndex(UF::PLAYER_FIELD_BYTES2);
            b2 != 0xFFFF && block.fields.find(b2) != block.fields.end()) {
            owner_.updateOverrideSpellBar();
            // Its high byte, the aura vision (0x006d7030 -> 0x00727a70): each
            // unit with an aura asking for a vision bit that changed is told
            // UNIT_AURA, since which of its auras UnitAura shows has changed.
            const auto vision = static_cast<uint8_t>((entity->getField(b2) >> 24) & 0xFFu);
            const auto changed = static_cast<uint8_t>(vision ^ lastAuraVision_);
            const bool announce = auraVisionSeen_ && changed != 0;
            lastAuraVision_ = vision;
            auraVisionSeen_ = true;
            if (announce) {
                auto tell = [&](uint64_t guid, const std::vector<AuraSlot>& auras) {
                    if (guid == 0) return;
                    const bool affected = std::any_of(auras.begin(), auras.end(), [&](const AuraSlot& a) {
                        return a.spellId != 0 && (owner_.spellRequiredVision(a.spellId) & changed) != 0;
                    });
                    if (!affected) return;
                    for (const auto& uid : owner_.unitTokensForGuid(guid)) pendingEvents_.emit("UNIT_AURA", {uid});
                };
                tell(owner_.getPlayerGuid(), owner_.getPlayerAuras());
                tell(owner_.getTargetGuid(), owner_.getTargetAuras());
                for (const auto& [guid, auras] : owner_.unitAurasCacheRef()) {
                    if (guid != owner_.getPlayerGuid() && guid != owner_.getTargetGuid()) tell(guid, auras);
                }
            }
        }
        // The unit the player looks through (0x006e4fd0): whether the bonus
        // bar holds the pet's actions is asked again (0x005d4ad0).
        if (const uint16_t farsight = fieldIndex(UF::PLAYER_FARSIGHT); farsight != 0xFFFF &&
            (block.fields.find(farsight) != block.fields.end() ||
             block.fields.find(static_cast<uint16_t>(farsight + 1)) != block.fields.end())) {
            if (auto* movement = owner_.getMovementHandler()) {
                const uint64_t looked =
                    (static_cast<uint64_t>(entity->getField(static_cast<uint16_t>(farsight + 1))) << 32) |
                    entity->getField(farsight);
                movement->onFarsightChanged(looked);  // 0x006e2880
            }
            owner_.updatePossessSpell();  // 0x005d30e0 / 0x005d62a0
            owner_.updatePetActionBar();
            // ...and said: PLAYER_FARSIGHT_FOCUS_CHANGED (event 0xa1). A
            // player with no health is told PLAYER_DEAD again (0x00520f70),
            // so the death frames come back to the body's view.
            pendingEvents_.emit("PLAYER_FARSIGHT_FOCUS_CHANGED", {});
            if (const uint16_t health = fieldIndex(UF::UNIT_FIELD_HEALTH);
                health != 0xFFFF && static_cast<int32_t>(entity->getField(health)) < 1)
                pendingEvents_.emit("PLAYER_DEAD", {});
        }
        // The 21 arena team fields moved (0x1150, 0x54 bytes, callback
        // 0x006cdda0 -> 0x005a3700(1)): the rosters asked for,
        // ARENA_TEAM_UPDATE.
        if (arenaFieldsMoved) owner_.onArenaTeamFieldsChanged();
        PlayerFieldIndices pfi = PlayerFieldIndices::resolve();
        bool slotsChanged = applyPlayerStatFields(block.fields, pfi, false);
        if (slotsChanged) {
            // The rebuild is what announces the equipment slots that moved, each
            // with its own Lua slot number - the client's own equipment watcher
            // fires per slot (0x006dedd0), and an event naming no slot reached
            // the frames that redraw one slot.
            owner_.rebuildOnlineInventory();
        }
        owner_.extractSkillFields(owner_.lastPlayerFieldsRef());
        owner_.extractExploredZoneFields(owner_.lastPlayerFieldsRef());
        owner_.applyQuestStateFromFields(owner_.lastPlayerFieldsRef());
    }
}

void EntityController::onValuesUpdateItem(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    updateItemOnValuesUpdate(block, entity);
}

void EntityController::onValuesUpdateGameObject(const UpdateBlock& block, std::shared_ptr<Entity>& entity) {
    if (block.hasMovement) {
        if (transportGuids_.count(block.guid) && owner_.transportMoveCallbackRef()) {
            serverUpdatedTransportGuids_.insert(block.guid);
            owner_.transportMoveCallbackRef()(block.guid, entity->getX(), entity->getY(),
                                   entity->getZ(), entity->getOrientation());
        } else if (owner_.gameObjectMoveCallbackRef()) {
            owner_.gameObjectMoveCallbackRef()(block.guid, entity->getX(), entity->getY(),
                                    entity->getZ(), entity->getOrientation());
        }
    }

    // A new display id is a new model (the client reloads it, and the
    // reload re-dresses it, 0x00713ed0): how a destructible building goes
    // from whole to damaged to rubble when the realm swaps its display.
    if (const uint16_t ufDisplay = fieldIndex(UF::GAMEOBJECT_DISPLAYID); ufDisplay != 0xFFFF) {
        auto itD = block.fields.find(ufDisplay);
        auto go = std::static_pointer_cast<GameObject>(entity);
        // Not a destructible building (type 33): its look follows its flags
        // (0x0070e0d0), not its display field.
        const uint16_t b1 = fieldIndex(UF::GAMEOBJECT_BYTES_1);
        const bool destructible = b1 != 0xFFFF && ((entity->getField(b1) >> 8) & 0xFFu) == 33u;
        if (itD != block.fields.end() && itD->second != 0 && itD->second != go->getDisplayId() &&
            !transportGuids_.count(block.guid) && !destructible) {
            const bool shown = go->getDisplayId() != 0;
            go->setDisplayId(itD->second);
            if (shown && owner_.gameObjectDespawnCallbackRef()) owner_.gameObjectDespawnCallbackRef()(block.guid);
            if (owner_.gameObjectSpawnCallbackRef()) {
                float scale = 1.0f;
                if (const uint16_t sc = fieldIndex(UF::OBJECT_FIELD_SCALE_X); sc != 0xFFFF) {
                    const uint32_t raw = entity->getField(sc);
                    if (raw != 0) {
                        scale = bitsToFloat(raw);
                        if (scale <= 0.01f || scale > 100.0f) scale = 1.0f;
                    }
                }
                owner_.gameObjectSpawnCallbackRef()(block.guid, go->getEntry(), go->getDisplayId(), go->getX(),
                                                    go->getY(), go->getZ(), go->getOrientation(), scale);
            }
        }
    }

    // GAMEOBJECT_FLAGS: a destructible building's state is in them.
    if (const uint16_t ufFlags = fieldIndex(UF::GAMEOBJECT_FLAGS);
        ufFlags != 0xFFFF && block.fields.find(ufFlags) != block.fields.end() && owner_.gameObjectFlagsCallbackRef()) {
        owner_.gameObjectFlagsCallbackRef()(block.guid);
    }

    // Detect GO state changes from GAMEOBJECT_BYTES_1 (packed: byte0=state, byte1=type, byte2=artKit, byte3=animProgress)
    const uint16_t ufGoBytes1 = fieldIndex(UF::GAMEOBJECT_BYTES_1);
    if (ufGoBytes1 != 0xFFFF) {
        auto itB = block.fields.find(ufGoBytes1);
        if (itB != block.fields.end()) {
            uint8_t goState = static_cast<uint8_t>(itB->second & 0xFF);
            if (owner_.gameObjectStateCallbackRef())
                owner_.gameObjectStateCallbackRef()(block.guid, goState);
        }
    }

    if (transportGuids_.count(block.guid)) {
        applyParentRotation(block, *entity, owner_.getTransportManager());
        // The route clock again, as a resync - but a values update carries
        // only DYNAMIC's 16-bit share of the period, which is weak: the
        // client takes a transport's path time from its create block
        // (0x00714250: GO +0x200 = the UPDATEFLAG_TRANSPORT time less the
        // client's), and DYNAMIC once put the Thundercaller back forty seconds
        // at its dock after the create block had it right, so the server took
        // it away before it had left. It anchors a clock that has nothing
        // better and is otherwise only compared (see TransportRouteClock).
        applyTransportRouteClock(block, RouteClockSource::DynamicField);
    }
}

void EntityController::trackActiveCritter(const UpdateBlock& block) {
    // A non-combat companion is announced only by this field on the player: it
    // gets no aura, so there is nothing in the buff bar to cancel and nothing
    // else to notice it by. Remembering which spell called it is what lets
    // casting that spell again put it away rather than summon a second one.
    if (block.guid != owner_.getPlayerGuid()) return;
    const uint16_t critterIdx = fieldIndex(UF::UNIT_FIELD_CRITTER);
    if (critterIdx == 0xFFFF) return;   // pre-WotLK: no such field, no dismiss opcode

    auto loIt = block.fields.find(critterIdx);
    auto hiIt = block.fields.find(static_cast<uint16_t>(critterIdx + 1));
    if (loIt == block.fields.end() && hiIt == block.fields.end()) return;

    const uint32_t lo = (loIt != block.fields.end()) ? loIt->second
                                                     : static_cast<uint32_t>(owner_.getActiveCritterGuid());
    const uint32_t hi = (hiIt != block.fields.end())
                            ? hiIt->second
                            : static_cast<uint32_t>(owner_.getActiveCritterGuid() >> 32);
    const uint64_t critterGuid = (static_cast<uint64_t>(hi) << 32) | lo;
    if (critterGuid == owner_.getActiveCritterGuid()) return;
    const auto entryOf = [](uint64_t guid) { return static_cast<uint32_t>((guid >> 24) & 0xFFFFFFFu); };
    critterChanges_.emplace_back(entryOf(owner_.getActiveCritterGuid()), entryOf(critterGuid));

    if (critterGuid == 0) {
        LOG_INFO("Companion dismissed: was guid=0x", std::hex,
                 owner_.getActiveCritterGuid(), std::dec);
        owner_.setActiveCritter(0, 0);
        return;
    }
    // Attribute it to the spell just cast from the ground, the same way the
    // mount aura is identified - a blind guess at "some spell" would make the
    // toggle fire on the wrong button.
    uint32_t summonedBy = 0;
    if (owner_.getSpellHandler()) summonedBy = owner_.getSpellHandler()->getLastGroundCastSpellId();
    owner_.setActiveCritter(critterGuid, summonedBy);
    LOG_INFO("Companion summoned: guid=0x", std::hex, critterGuid, std::dec,
             " by spell=", summonedBy);
}

void EntityController::announceCritterChange(uint32_t oldEntry, uint32_t newEntry) {
    // 0x006cf6c0, the player's UNIT_FIELD_CRITTER watcher: 0x005aac00 for the
    // entry it had and the one it has, then COMPANION_UPDATE 'CRITTER'
    // (0x0053b440(0)) whatever changed. 0x005aac00 (an entry of 0 says
    // nothing): ACTIONBAR_SLOT_CHANGED for each action slot whose spell
    // (0x005a8c30 - its own, or what its macro shows) summons that creature -
    // an effect SUMMON (28) whose EffectMiscValue is the entry, with a
    // SummonProperties row in the first EffectMiscValueB.
    const auto& bar = owner_.getActionBar();
    std::shared_ptr<pipeline::DBCFile> props;
    if (auto* am = owner_.services().assetManager) props = am->loadDBCOptional("SummonProperties.dbc");
    for (const uint32_t entry : {oldEntry, newEntry}) {
        if (entry == 0) continue;
        for (size_t slot = 0; slot < bar.size() && slot < 0x90; ++slot) {
            const ActionBarSlot& s = bar[slot];
            const uint32_t spell = s.type == ActionBarSlot::SPELL   ? s.id
                                   : s.type == ActionBarSlot::MACRO ? owner_.macroShownSpell(s.id)
                                                                    : 0u;
            if (spell == 0) continue;
            owner_.getSpellName(spell);  // the cache, loaded
            const auto it = owner_.spellNameCacheRef().find(spell);
            if (it == owner_.spellNameCacheRef().end()) continue;
            const auto& e = it->second;
            // Without the table (tests), the cached Slot stands for the row.
            const bool row = props ? props->findRecordById(e.effectMiscValuesB[0]) >= 0 : e.summonSlot0 != 0;
            if (!row) continue;
            for (int k = 0; k < 3; ++k) {
                if (e.effectIds[k] == 28 && e.effectMiscValues[k] == entry) {
                    owner_.fireAddonEvent("ACTIONBAR_SLOT_CHANGED", {std::to_string(slot + 1)});
                    break;
                }
            }
        }
    }
    owner_.fireAddonEvent("COMPANION_UPDATE", {"CRITTER"});
}

int64_t EntityController::currentUpdateSampleSteadyMs() const {
    // One read during a world load is handled half a minute later; taken as
    // it stood, the Thundercaller ran forty seconds behind the server - still
    // at its dock when the server took it away. Ten minutes is past any load.
    const int64_t now = TransportManager::nowSteadyMs();
    if (currentUpdateReceivedMs_ <= 0 || currentUpdateReceivedMs_ > now ||
        now - currentUpdateReceivedMs_ > 600000) {
        return now;
    }
    return currentUpdateReceivedMs_;
}

void EntityController::applyTransportRouteClock(const UpdateBlock& block,
                                                RouteClockSource source) {
    // A moving transport publishes where it is on its route: LEVEL is the route's
    // period in milliseconds, and the high int16 of DYNAMIC is how far through
    // that period it currently is, as a fraction of 65535.
    //
    // Without this the client animated on a clock it invented from distance over
    // speed, which is why a ferry could lap its shore several times while the
    // server's schedule caught up, and why a rider's world position - which the
    // client composes from its own idea of where the hull is - could disagree
    // with the server's.
    //
    // Both fields are WotLK-only. Nothing earlier published a transport's phase,
    // so on those expansions fieldIndex returns 0xFFFF and this does nothing.
    //
    // The create block says it exactly: a moving transport's UPDATEFLAG_TRANSPORT
    // time is its path progress in milliseconds (the server's
    // MotionTransport::GetPathProgress, counted from its start and never
    // wrapped), so the place on the route is that modulo the period. A movement
    // block carries the same time. DYNAMIC's 16-bit fraction is that progress
    // over the period, cast to int16: past half a period after the server
    // started it no longer fits and comes out negative, so on a server that has
    // run a while it never said anything - the Thundercaller ran on a clock of
    // its own, arriving at the end of its map-0 leg twenty seconds before the
    // server moved its passengers to Kalimdor on one trip and still docked when
    // it did on the next.
    //
    // Not only for a registered transport: the create block comes before the
    // model has loaded, and applyServerRouteClock holds it until then.
    auto* tm = owner_.getTransportManager();
    if (!tm || !transportGuids_.count(block.guid)) return;
    auto entity = owner_.getEntityManager().getEntity(block.guid);
    // The block's value of a field, else the one the object already has.
    auto fieldOf = [&](uint16_t index) -> std::optional<uint32_t> {
        if (index == 0xFFFF) return std::nullopt;
        if (auto it = block.fields.find(index); it != block.fields.end()) return it->second;
        if (entity && entity->hasField(index)) return entity->getField(index);
        return std::nullopt;
    };
    // A moving transport only (GAMEOBJECT_TYPE_MO_TRANSPORT, BYTES_1 byte 1):
    // a lift's DYNAMIC is its progress to or from its pause, not a route's.
    constexpr uint32_t kMoTransport = 15;
    const auto bytes1 = fieldOf(fieldIndex(UF::GAMEOBJECT_BYTES_1));
    if (!bytes1 || ((*bytes1 >> 8) & 0xFF) != kMoTransport) return;

    const uint16_t ufLevel = fieldIndex(UF::GAMEOBJECT_LEVEL);
    const uint16_t ufDynamic = fieldIndex(UF::GAMEOBJECT_DYNAMIC);
    const auto period = fieldOf(ufLevel);
    if (!period || *period == 0) return;
    const uint32_t periodMs = *period;
    const int64_t sampleSteadyMs = currentUpdateSampleSteadyMs();

    if (source != RouteClockSource::DynamicField) {
        if (!block.hasTransportTime || block.transportTime == 0) {
            // A create block without the time falls back to DYNAMIC below.
            if (source != RouteClockSource::CreateBlock) return;
        } else {
            // The progress as the server sent it, and the moment it was read:
            // applyServerRouteClock moves it on by however long the packet
            // waited here.
            tm->applyServerRouteClock(block.guid, block.transportTime, periodMs, source, sampleSteadyMs);
            return;
        }
    }

    // Only a DYNAMIC this block carries: one the object merely holds from
    // before says nothing new.
    if (ufDynamic == 0xFFFF) return;
    auto itDynamic = block.fields.find(ufDynamic);
    if (itDynamic == block.fields.end()) return;
    // Signed on the wire: -1 means "this object has no path progress to report",
    // which every non-transport GameObject sends.
    const int16_t rawProgress = static_cast<int16_t>((itDynamic->second >> 16) & 0xFFFF);
    if (rawProgress < 0) return;

    // The share of the period as milliseconds into it, in 64 bits: the
    // product does not fit 32 for a period over a minute.
    const uint32_t progressMs = static_cast<uint32_t>(
        static_cast<uint64_t>(static_cast<uint16_t>(rawProgress)) * periodMs / 65535u);
    tm->applyServerRouteClock(block.guid, progressMs, periodMs,
                              RouteClockSource::DynamicField, sampleSteadyMs);
}

// ============================================================
// Update type handlers
// ============================================================

void EntityController::resyncPlayerIfFarFromServer(const glm::vec3& serverCanonicalPos) {
    // The client owns its own position and the server echoes it back, so these
    // agree to within a step and this does nothing almost always. What it
    // catches is the case where they stop agreeing at all.
    //
    // Only the orientation was ever taken from these blocks. The position went
    // onto the player's entity and never into movementInfo, which is what the
    // client moves by and sends - so once the two diverged there was no way
    // back: the client kept walking from where it thought it was, the server
    // kept answering about where it thought the player was, and a relog put
    // the player wherever the server had them. Creatures arrive around the
    // server's position, which is why none of them are where the player is
    // standing.
    //
    // Far enough that ordinary lag cannot reach it: fifty yards is seven
    // seconds of running. Snapping on a smaller gap would fight the client's
    // own movement and rubber-band.
    constexpr float kResyncDistance = 50.0f;
    if (owner_.isOnTransport() || owner_.hasPendingPlayerTransportWorldTransfer()) return;
    if (auto* movement = owner_.getMovementHandler()) {
        if (movement->isOnTaxiFlight()) return;
    }
    auto& mi = owner_.movementInfoRef();
    const glm::vec3 clientPos(mi.x, mi.y, mi.z);
    const float gap = glm::length(serverCanonicalPos - clientPos);
    if (gap <= kResyncDistance) return;

    LOG_WARNING("Player position desync: the server places the player ", gap,
                " yards away, at canonical ", serverCanonicalPos.x, ", ",
                serverCanonicalPos.y, ", ", serverCanonicalPos.z,
                " rather than ", clientPos.x, ", ", clientPos.y, ", ",
                clientPos.z, " - taking the server's");
    mi.x = serverCanonicalPos.x;
    mi.y = serverCanonicalPos.y;
    mi.z = serverCanonicalPos.z;
    if (owner_.playerPositionCorrectionCallbackRef()) {
        owner_.playerPositionCorrectionCallbackRef()(
            serverCanonicalPos.x, serverCanonicalPos.y, serverCanonicalPos.z);
    }
}

void EntityController::handleCreateObject(const UpdateBlock& block, bool& newItemCreated) {
    trackActiveCritter(block);
    pendingEvents_.clear();

    // The player's object made anew - after a character change or its
    // destruction - starts with no cancelled form pending (0x0073f660).
    if (block.guid == owner_.getPlayerGuid() && !entityManager.hasEntity(block.guid)) {
        owner_.clearShapeshiftFormPending();
        // 0x006e6b40 -> 0x007fe510: the aimed shot's stamp count starts at
        // the guid's low half.
        if (SpellHandler* spells = owner_.getSpellHandler())
            spells->seedTrajectoryStamp(static_cast<uint32_t>(block.guid));
    }

    // A dynamic object the client already has is not made again: its
    // movement block is passed over (0x004d6c00 -> 0x004d3a80) and only its
    // values are taken (0x004d53c0). Nothing moves one once it is made - its
    // place is the create block's (0x004d3890, 0x00705230) and its fields
    // hold none - so its model stays where it is.
    if (block.objectType == ObjectType::DYNAMICOBJECT) {
        if (auto known = entityManager.getEntity(block.guid);
            known && known->getType() == ObjectType::DYNAMICOBJECT) {
            for (const auto& field : block.fields) known->setField(field.first, field.second);
            flushPendingEvents();
            return;
        }
    }

    // 3a: Create entity from block type
    std::shared_ptr<Entity> entity = createEntityFromBlock(block);

    // The player's own, made again while a spline carries it: its movement
    // block is not taken (0x004d63b0 hands 0x0073c260 that it is the player)
    // and it goes on as it was.
    const auto before = block.guid == owner_.getPlayerGuid() ? entityManager.getEntity(block.guid) : nullptr;
    const bool keepsMoving = before && before->isUnit() && owner_.onMoveSpline(block.guid);
    if (keepsMoving) *entity = *before;

    // Set position from movement block (server → canonical)
    if (block.hasMovement && !keepsMoving) {
        glm::vec3 pos = core::coords::serverToCanonical(glm::vec3(block.x, block.y, block.z));
        float oCanonical = blockCanonicalFacing(block);
        entity->setPosition(pos.x, pos.y, pos.z, oCanonical);
        applyBlockRotation(block, *entity);
        LOG_DEBUG("  Position: (", pos.x, ", ", pos.y, ", ", pos.z, ")");
        if (block.guid == owner_.getPlayerGuid() && block.runSpeed > 0.1f && block.runSpeed < 100.0f) {
            if (auto* movement = owner_.getMovementHandler()) {
                movement->applyServerMovementSpeeds(
                    block.walkSpeed, block.runSpeed, block.runBackSpeed,
                    block.swimSpeed, block.swimBackSpeed, block.flightSpeed,
                    block.flightBackSpeed, block.turnRate, block.pitchRate);
            }
        }
        applyBlockSpeedsToEntity(block, *entity);
        // 3b: Track player-on-transport state
        if (block.guid == owner_.getPlayerGuid()) {
            applyPlayerTransportState(block, entity, pos, false);
        }
        // 3i: Track transport-relative children so they follow parent transport motion.
        updateNonPlayerTransportAttachment(block, entity, block.objectType);
    }

    // Set fields
    for (const auto& field : block.fields) {
        entity->setField(field.first, field.second);
    }

    // Add to manager
    entityManager.addEntity(block.guid, entity);

    // Dispatch to type-specific handler
    auto* handler = getTypeHandler(block.objectType);
    if (handler) handler->onCreate(block, entity, newItemCreated);

    if (!keepsMoving) takeBlockSpline(block, entity);

    // A player made or back in sight (0x0073fcc0 / 0x007402b0 -> 0x0074d070
    // -> 0x007498e0) riding no vehicle and no player, whose group record
    // (0x00513c30) still says it rides one (status 0x200): out of it -
    // UNIT_EXITING_VEHICLE to each of its tokens, then UNIT_EXITED_VEHICLE
    // with no sound to each.
    if (block.objectType == ObjectType::PLAYER) {
        const uint64_t t = block.onTransport ? block.transportGuid : 0;
        const uint32_t hi = static_cast<uint32_t>(t >> 32), lo = static_cast<uint32_t>(t);
        const bool rides = (hi & 0xF0F00000u) == 0xF0500000u ||
                           ((hi & 0xF0000000u) == 0 && (lo != 0 || (hi & 0xF07FFFFFu) != 0));
        if (!rides) {
            const auto& members = owner_.getPartyData().members;
            const auto m = std::find_if(members.begin(), members.end(),
                                        [&](const auto& g) { return g.guid == block.guid; });
            if (m != members.end() && (m->onlineStatus & 0x0200u) != 0) {
                const auto units = owner_.unitTokensForGuid(block.guid);
                for (const auto& uid : units) pendingEvents_.emit("UNIT_EXITING_VEHICLE", {uid});
                for (const auto& uid : units) pendingEvents_.emit("UNIT_EXITED_VEHICLE", {uid, ""});
            }
        }
    }

    // UNIT_PET for whoever charmed the unit, and for who summoned it
    // (0x0073fcc0): its owner's fields may have come before it.
    if (block.objectType == ObjectType::UNIT || block.objectType == ObjectType::PLAYER) {
        const uint16_t charmedBy = fieldIndex(UF::UNIT_FIELD_CHARMEDBY);
        const uint64_t owners[2] = {
            charmedBy == 0xFFFF ? 0
                                : entity->getField(charmedBy) |
                                      (static_cast<uint64_t>(entity->getField(static_cast<uint16_t>(charmedBy + 1))) << 32),
            unitSummonedByGuid(*entity)};
        for (const uint64_t who : owners)
            for (const auto& uid : owner_.unitTokensForGuid(who)) pendingEvents_.emit("UNIT_PET", {uid});
        // One of the player's totems made: its slot redrawn (0x0073fcc0 ->
        // 0x005139b0, PLAYER_TOTEM_UPDATE slot + 1).
        for (int slot = 0; slot < GameHandler::NUM_TOTEM_SLOTS; ++slot) {
            if (owner_.getTotemSlot(slot).guid == block.guid)
                pendingEvents_.emit("PLAYER_TOTEM_UPDATE", {std::to_string(slot + 1)});
        }
    }

    // The active player's object made anew - every world load, the far
    // teleport home from a battleground among them (0x006e7f50): the player
    // moves itself again (T409).
    if (block.guid == owner_.getPlayerGuid() && !before && block.objectType == ObjectType::PLAYER) {
        if (auto* movement = owner_.getMovementHandler()) movement->onActivePlayerMade();
    }

    // A control update that waited for the unit (0x007402b0 -> 0x0072cca0).
    if (block.objectType == ObjectType::UNIT || block.objectType == ObjectType::PLAYER) {
        if (auto* movement = owner_.getMovementHandler()) movement->onUnitCreated(block.guid);
    }

    flushPendingEvents();
}

void EntityController::takeBlockSpline(const UpdateBlock& block, const std::shared_ptr<Entity>& entity) {
    auto* movement = owner_.getMovementHandler();
    if (!movement) return;
    const int64_t queued = TransportManager::nowSteadyMs() - currentUpdateSampleSteadyMs();
    movement->takeBlockSpline(block, entity, static_cast<uint32_t>(std::max<int64_t>(queued, 0)));
}

void EntityController::handleValuesUpdate(const UpdateBlock& block) {
    trackActiveCritter(block);
    auto entity = entityManager.getEntity(block.guid);
    if (!entity) {
        // Item/container entities may be absent from entityManager (e.g. server
        // only sent a partial update) but we still track them in onlineItems_.
        // Process field updates so durability/stack changes from repair aren't lost.
        if (owner_.onlineItemsRef().count(block.guid)) {
            pendingEvents_.clear();
            updateItemOnValuesUpdate(block, entity);
            flushPendingEvents();
            LOG_DEBUG("Updated orphan item fields: 0x", std::hex, block.guid, std::dec);
        }
        return;
    }
    pendingEvents_.clear();

    // Position update (common)
    if (block.hasMovement) {
        glm::vec3 pos = core::coords::serverToCanonical(glm::vec3(block.x, block.y, block.z));
        float oCanonical = blockCanonicalFacing(block);
        entity->setPosition(pos.x, pos.y, pos.z, oCanonical);
        applyBlockRotation(block, *entity);
        updateNonPlayerTransportAttachment(block, entity, entity->getType());
    }

    // Who the unit had selected, taken before this block overwrites it. Event id
    // 12 is UNIT_TARGET, and ids up to 141 are field numbers: the client watches
    // the unit field block at offset id*4 (0x00614190) - eight bytes wide for 12,
    // because it is a guid - and answers UNIT_TARGET("token") through the unit
    // token helper (0x0060bf10) whenever it moves. PLAYER_TARGET_CHANGED is only
    // the player's own selection, so a mob turning to face somebody else said
    // nothing at all here: a target-of-target frame, a tank cooldown warning and
    // anything else that reads a unit's target had to wait for the unit frame to
    // be rebuilt for another reason. The entity's own field map is the previous
    // value, so this needs no bookkeeping of its own - but it does have to be read
    // before the merge below. A create block never reaches it, as the client's
    // watchers are installed only once the object is live (0x007158c0).
    const uint16_t targetLo = fieldIndex(UF::UNIT_FIELD_TARGET_LO);
    const uint16_t targetHi = fieldIndex(UF::UNIT_FIELD_TARGET_HI);
    const bool watchesTarget = (entity->getType() == ObjectType::UNIT ||
                                entity->getType() == ObjectType::PLAYER) &&
                               (targetLo != 0xFFFF) &&
                               (block.fields.find(targetLo) != block.fields.end() ||
                                block.fields.find(targetHi) != block.fields.end());
    const uint64_t oldTarget = watchesTarget ? unitTargetGuid(*entity) : 0;
    // UNIT_PET, the same way: events 0 and 2 are UNIT_FIELD_CHARM and
    // UNIT_FIELD_SUMMON, eight bytes each.
    const uint16_t petLo[2] = {fieldIndex(UF::UNIT_FIELD_CHARM), fieldIndex(UF::UNIT_FIELD_SUMMON)};
    const bool isUnit = entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER;
    const auto guidAt = [&entity](uint16_t low) -> uint64_t {
        return entity->getField(low) | (static_cast<uint64_t>(entity->getField(static_cast<uint16_t>(low + 1))) << 32);
    };
    bool watchesPet[2] = {false, false};
    uint64_t oldPet[2] = {0, 0};
    for (int i = 0; i < 2 && isUnit; ++i) {
        watchesPet[i] = petLo[i] != 0xFFFF &&
                        (block.fields.find(petLo[i]) != block.fields.end() ||
                         block.fields.find(static_cast<uint16_t>(petLo[i] + 1)) != block.fields.end());
        if (watchesPet[i]) oldPet[i] = guidAt(petLo[i]);
    }
    // The pet's name timestamp, which moves when it is renamed. The client
    // watches the field (0x00741d00 registers 0x0072cf70 on it) and says so
    // when the unit is the player's - its summoner, or its creator when it has
    // none - as LOCALPLAYER_PET_RENAMED (event 0x13d).
    const uint16_t petNameStamp = fieldIndex(UF::UNIT_FIELD_PET_NAME_TIMESTAMP);
    const bool watchesPetName = entity->getType() == ObjectType::UNIT && petNameStamp != 0xFFFF &&
                                block.fields.find(petNameStamp) != block.fields.end();
    const uint32_t oldPetNameStamp = watchesPetName ? entity->getField(petNameStamp) : 0;
    // The pet number, which decides whose name a creature goes by: the unit
    // name getter (00720000.c ~7791-7812) asks UNIT_FIELD_PETNUMBER at every
    // call - 0 is the creature cache's (localised) name. A charmed demon the
    // realm gave a number is called by the pet name until the charm ends and
    // the realm sets the number back to 0 (T431).
    const uint16_t petNumberAt = fieldIndex(UF::UNIT_FIELD_PETNUMBER);
    const bool watchesPetNumber = entity->getType() == ObjectType::UNIT && petNumberAt != 0xFFFF &&
                                  block.fields.find(petNumberAt) != block.fields.end();
    const uint32_t oldPetNumber = watchesPetNumber ? entity->getField(petNumberAt) : 0;
    // The player's UNIT_FLAG2_COMPREHEND_LANG (0x8) turning over changes the
    // languages they can speak: LANGUAGE_LIST_CHANGED (0x0073c5d0, 0xf0).
    const uint16_t flags2 = fieldIndex(UF::UNIT_FIELD_FLAGS_2);
    const bool watchesLanguages = block.guid == owner_.getPlayerGuid() && flags2 != 0xFFFF &&
                                  block.fields.find(flags2) != block.fields.end();
    const uint32_t oldFlags2 = watchesLanguages ? entity->getField(flags2) : 0;
    // UNIT_FIELD_CHARMEDBY, which the client watches (0x00741e9e registers
    // 0x00728d60 on it) for the client-triggered auras of a unit the player
    // comes to charm, or stops charming.
    const uint16_t charmedByLo = fieldIndex(UF::UNIT_FIELD_CHARMEDBY);
    const bool watchesCharmer = (entity->getType() == ObjectType::UNIT || entity->getType() == ObjectType::PLAYER) &&
                                charmedByLo != 0xFFFF &&
                                (block.fields.find(charmedByLo) != block.fields.end() ||
                                 block.fields.find(static_cast<uint16_t>(charmedByLo + 1)) != block.fields.end());
    const auto charmerOf = [&]() {
        return entity->getField(charmedByLo) |
               (static_cast<uint64_t>(entity->getField(static_cast<uint16_t>(charmedByLo + 1))) << 32);
    };
    const uint64_t oldCharmer = watchesCharmer ? charmerOf() : 0;
    // The unit's scale, which the client watches (0x00741d00 registers
    // 0x0072d070 on OBJECT_FIELD_SCALE_X) and hands, with its old value, to
    // 0x0072a560. Only a player unit can come out of that needing the
    // growth cancelled: any other answers that it fits (0x00725f50).
    const uint16_t scaleIdx = fieldIndex(UF::OBJECT_FIELD_SCALE_X);
    const bool watchesScale = entity->getType() == ObjectType::PLAYER && scaleIdx != 0xFFFF &&
                              block.fields.find(scaleIdx) != block.fields.end();
    const uint32_t oldScaleBits = watchesScale ? entity->getField(scaleIdx) : 0;
    // OBJECT_FIELD_ENTRY of a creature, which the client watches (0x00741d00
    // registers 0x0072ceb0 on field 3): a unit turned into another creature
    // takes that creature's record - its name, rank and a totem's slot.
    const uint16_t entryAt = fieldIndex(UF::OBJECT_FIELD_ENTRY);
    const bool watchesEntry = entity->getType() == ObjectType::UNIT && entryAt != 0xFFFF &&
                              block.fields.find(entryAt) != block.fields.end();
    const uint32_t oldEntry = watchesEntry ? entity->getField(entryAt) : 0;
    // Every player's PLAYER_GUILDID and PLAYER_GUILDRANK (UNIT_END + 3, + 4),
    // which the client watches on every player (0x006e45d0 registers
    // 0x006e1bb0 and 0x006d1ae0 at 0xc / 0x10 of the player block).
    const uint16_t unitEndAt = fieldIndex(UF::UNIT_END);
    const bool watchesGuild = entity->getType() == ObjectType::PLAYER && unitEndAt != 0xFFFF;
    const uint16_t guildIdAt = watchesGuild ? static_cast<uint16_t>(unitEndAt + 3) : 0xFFFF;
    const uint16_t guildRankAt = watchesGuild ? static_cast<uint16_t>(unitEndAt + 4) : 0xFFFF;
    const uint32_t oldGuildId = watchesGuild ? entity->getField(guildIdAt) : 0;
    const uint32_t oldGuildRank = watchesGuild ? entity->getField(guildRankAt) : 0;
    // And PLAYER_FLAGS (0x8 of the player block, 0x006e1c20 -> 0x006e0fd0),
    // whose watcher first says PLAYER_FLAGS_CHANGED to every token of that
    // player (0x0060bf10(guid, 0x18f)) and only then, for the player's own,
    // the ghost, resting and PvP answers (onValuesUpdatePlayer).
    const uint16_t anyPlayerFlagsAt = watchesGuild ? fieldIndex(UF::PLAYER_FLAGS) : 0xFFFF;
    const bool playerFlagsCame =
        anyPlayerFlagsAt != 0xFFFF && block.fields.find(anyPlayerFlagsAt) != block.fields.end();

    // The events of its fields (unit_field_events.hpp), for the tokens it has.
    const auto tokens = isUnit && owner_.addonEventCallbackRef() ? owner_.unitTokensForGuid(block.guid)
                                                                 : std::vector<std::string>{};
    std::vector<const char*> fieldEvents;
    UnitSigns signs;
    const uint16_t bytes2At = fieldIndex(UF::UNIT_FIELD_BYTES_2), dynamicAt = fieldIndex(UF::UNIT_DYNAMIC_FLAGS);
    const uint16_t flagsAt = fieldIndex(UF::UNIT_FIELD_FLAGS), bytes0At = fieldIndex(UF::UNIT_FIELD_BYTES_0);
    const auto signsNow = [&] {
        const auto at = [&](uint16_t index) { return index == 0xFFFF ? 0u : entity->getField(index); };
        return UnitSigns{.flags = at(flagsAt),
                         .dynamic = at(dynamicAt),
                         .pvp = static_cast<uint8_t>(at(bytes2At) >> 8),
                         .powerType = static_cast<uint8_t>(at(bytes0At) >> 24)};
    };
    // The watchers that hand the unit to 0x0071f8f0 (reaction_refresh.hpp),
    // read before the merge: its faction template (0x00723680), its
    // CHARMEDBY and SUMMONEDBY under one watcher (0x00728d60), the flags and
    // PvP byte (unitSignReactionCalls), a player's duel team (0x006d1b20,
    // with the units answering to it) and the player's own CHARMEDBY
    // (0x006d1b60, then PET_BAR_UPDATE).
    const uint16_t factionAt = fieldIndex(UF::UNIT_FIELD_FACTIONTEMPLATE);
    const uint16_t summonedByLo = fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_LO);
    const uint16_t duelTeamAt = entity->getType() == ObjectType::PLAYER ? fieldIndex(UF::PLAYER_DUEL_TEAM) : 0xFFFF;
    const auto fieldOr0 = [&](uint16_t index) { return index == 0xFFFF ? 0u : entity->getField(index); };
    const auto guidOr0 = [&](uint16_t low) -> uint64_t { return low == 0xFFFF ? 0 : guidAt(low); };
    // And the player's ghost flag (0x006e0fd0 -> 0x006df710).
    const uint16_t playerFlagsAt =
        block.guid == owner_.getPlayerGuid() ? fieldIndex(UF::PLAYER_FLAGS) : static_cast<uint16_t>(0xFFFF);
    const uint32_t oldPlayerFlags = fieldOr0(playerFlagsAt);
    const uint32_t oldFaction = fieldOr0(factionAt), oldDuelTeam = fieldOr0(duelTeamAt);
    const uint64_t oldCharmedBy = guidOr0(charmedByLo), oldSummonedBy = guidOr0(summonedByLo);
    const UnitSigns reactionSignsWas = isUnit ? signsNow() : UnitSigns{};
    if (!tokens.empty()) {
        signs = signsNow();
        const UnitEventFields at{.bytes0 = bytes0At,
                                 .health = fieldIndex(UF::UNIT_FIELD_HEALTH),
                                 .power1 = fieldIndex(UF::UNIT_FIELD_POWER1),
                                 .maxHealth = fieldIndex(UF::UNIT_FIELD_MAXHEALTH),
                                 .maxPower1 = fieldIndex(UF::UNIT_FIELD_MAXPOWER1),
                                 .level = fieldIndex(UF::UNIT_FIELD_LEVEL),
                                 .faction = fieldIndex(UF::UNIT_FIELD_FACTIONTEMPLATE),
                                 .flags = flagsAt,
                                 .flags2 = fieldIndex(UF::UNIT_FIELD_FLAGS_2),
                                 .dynamic = dynamicAt,
                                 .runs = unitEventRuns()};
        // One event per moved field (each its own watcher, 0x00614190), a
        // power cost run's once.
        std::vector<uint16_t> wholeRunsSeen;
        for (const auto& [key, value] : block.fields) {
            const char* event = unitFieldEvent(at, key);
            if (!event || entity->getField(key) == value) continue;
            if (const uint16_t watcher = unitFieldWatcher(at, key); watcher != key) {
                if (std::find(wholeRunsSeen.begin(), wholeRunsSeen.end(), watcher) != wholeRunsSeen.end()) continue;
                wholeRunsSeen.push_back(watcher);
            }
            fieldEvents.push_back(event);
        }
        // A player's two whole-run watchers of 0x00614190: its visible items
        // (PLAYER_VISIBLE_ITEM_1_ENTRYID, 0x98 bytes -> 0x0060c260,
        // UNIT_INVENTORY_CHANGED) and its quest log (PLAYER_QUEST_LOG_1_1, 500
        // bytes -> 0x0060c280, UNIT_QUEST_LOG_CHANGED), once a block each. The
        // 3.3.5 layout only: the items follow the 25 five-field quest slots.
        if (entity->getType() == ObjectType::PLAYER && isActiveExpansion("wotlk")) {
            if (const uint16_t questLog = fieldIndex(UF::PLAYER_QUEST_LOG_START); questLog != 0xFFFF) {
                const auto runMoved = [&](uint32_t first, uint32_t count) {
                    for (const auto& [key, value] : block.fields)
                        if (key >= first && key < first + count && entity->getField(key) != value) return true;
                    return false;
                };
                if (runMoved(questLog + 125u, 38u)) fieldEvents.push_back("UNIT_INVENTORY_CHANGED");
                if (runMoved(questLog, 125u)) fieldEvents.push_back("UNIT_QUEST_LOG_CHANGED");
            }
        }
    }

    // The player's watchers that end in the whole cast check 0x0053cf10, on
    // their own bits: UNIT_FIELD_FLAGS 0x1c20000 / 0x80000 (0x0073c330 ->
    // 0x00728f70), UNIT_FIELD_FLAGS_2 0x80 / 0x400 (0x0073c5d0), any health
    // (0x0073f330), PLAYER_FLAGS 0x1800000 (0x006e0fd0). Read against the
    // fields as they were; applyUnitFieldsOnUpdate says it.
    playerCastCheckOwed_ = false;
    if (block.guid == owner_.getPlayerGuid()) {
        const auto moved = [&](uint16_t index, uint32_t bits) {
            if (index == 0xFFFF) return false;
            const auto it = block.fields.find(index);
            return it != block.fields.end() && ((entity->getField(index) ^ it->second) & bits) != 0;
        };
        playerCastCheckOwed_ = moved(fieldIndex(UF::UNIT_FIELD_FLAGS), 0x1c20000u | 0x80000u) ||
                               moved(fieldIndex(UF::UNIT_FIELD_FLAGS_2), 0x80u | 0x400u) ||
                               moved(fieldIndex(UF::UNIT_FIELD_HEALTH), 0xFFFFFFFFu) ||
                               moved(fieldIndex(UF::PLAYER_FLAGS), 0x1800000u);
    }

    // Set fields (common)
    for (const auto& field : block.fields) {
        entity->setField(field.first, field.second);
    }

    if (playerFlagsCame)
        for (const auto& token : owner_.unitTokensForGuid(block.guid))
            pendingEvents_.emit("PLAYER_FLAGS_CHANGED", {token});

    // Dispatch to type-specific handler
    auto* handler = getTypeHandler(entity->getType());
    if (handler) handler->onValuesUpdate(block, entity);
    if (!tokens.empty()) {
        for (const char* event : unitSignEvents(signs, signsNow())) fieldEvents.push_back(event);
        for (const char* event : fieldEvents)
            for (const auto& token : tokens) pendingEvents_.emit(event, {token});
    }
    if (watchesGuild && entity->getField(guildIdAt) != oldGuildId) {
        // 0x006e1bb0 -> 0x006df7a0(1): TABARD_CANSAVE_CHANGED, then
        // PLAYER_GUILD_UPDATE for every token of the player (0x0060bf10); the
        // player's own also MERCHANT_UPDATE while a merchant is open.
        emitPlayerGuildNews(block.guid);
        // The player's own then settles Guild Recruitment (0x00507d30: a
        // guild joined leaves it, a guild left joins it) and says
        // UPDATE_CHAT_WINDOWS when it asked for either.
        if (block.guid == owner_.getPlayerGuid()) {
            auto* chat = owner_.getChatHandler();
            if (chat && chat->settleGuildRecruitment(entity->getField(guildIdAt) != 0))
                pendingEvents_.emit("UPDATE_CHAT_WINDOWS", {});
        }
        if (block.guid == owner_.getPlayerGuid() && owner_.isVendorWindowOpen())
            pendingEvents_.emit("MERCHANT_UPDATE", {});
    }
    // 0x006d1ae0: PLAYER_GUILD_UPDATE with no unit (0x0081b530(0x150, 0)).
    if (watchesGuild && entity->getField(guildRankAt) != oldGuildRank)
        pendingEvents_.emit("PLAYER_GUILD_UPDATE", {});
    if (watchesCharmer && charmerOf() != oldCharmer) {
        // 0x00728d60 also clears +0xa30 0x1000 (named like the player).
        if (owner_.getMovementHandler()) owner_.getMovementHandler()->onCharmedByChanged(block.guid);
        if (owner_.getSpellHandler()) owner_.getSpellHandler()->onUnitCharmedByChanged(block.guid, oldCharmer);
    }

    for (int i = 0; i < 2; ++i) {
        if (!watchesPet[i] || guidAt(petLo[i]) == oldPet[i]) continue;
        for (const auto& uid : owner_.unitTokensForGuid(block.guid)) pendingEvents_.emit("UNIT_PET", {uid});
    }
    if (watchesTarget && unitTargetGuid(*entity) != oldTarget) {
        // 0x00716900: the time it moved, which the pet's ring reads.
        if (auto* unit = dynamic_cast<Unit*>(entity.get())) unit->noteTargetChanged(core::appTimeSeconds());
        // The token is not decoration: the interface ignores a unit event whose
        // argument is not the unit it is showing, so a change said about nobody
        // reaches nothing. Once for every token naming the unit, as 0x0060bf10
        // raises it for each 0x0060bb70 finds - a party member's target frame
        // and a raid frame both hear of it.
        for (const auto& uid : owner_.unitTokensForGuid(block.guid))
            pendingEvents_.emit("UNIT_TARGET", {uid});
    }

    // 0x0072a560: a grown player that no longer fits where it stands asks
    // the server to take the growth away - an empty CMSG_CANCEL_GROWTH_AURA.
    if (watchesScale && entity->getField(scaleIdx) != oldScaleBits && owner_.growthFitCallbackRef() &&
        owner_.growthFitCallbackRef()(block.guid, bitsToFloat(oldScaleBits)) && owner_.getSocket()) {
        const uint16_t wire = wireOpcode(Opcode::CMSG_CANCEL_GROWTH_AURA);
        if (wire != 0xFFFF) {
            network::Packet pkt(wire);
            owner_.getSocket()->send(pkt);
            LOG_INFO("Sent CMSG_CANCEL_GROWTH_AURA: grown past the room at 0x", std::hex, block.guid, std::dec);
        }
    }

    if (watchesLanguages && ((entity->getField(flags2) ^ oldFlags2) & 0x8u) != 0)
        pendingEvents_.emit("LANGUAGE_LIST_CHANGED", {});
    if (watchesEntry && entity->getField(entryAt) != oldEntry && entity->getField(entryAt) != 0) {
        // 0x0072ceb0: the new creature's record from the cache, or asked for
        // with 0x0072cde0 to finish the same way when it comes.
        const uint32_t entry = entity->getField(entryAt);
        auto unit = std::static_pointer_cast<Unit>(entity);
        unit->setEntry(entry);
        if (creatureInfoCache.count(entry)) {
            const std::string* own =
                owner_.getSpellHandler() ? owner_.getSpellHandler()->ownPetName(block.guid) : nullptr;
            unit->setName(own ? *own : getCachedCreatureName(entry));
            announceCreatureRecord(block.guid);
        } else {
            queryCreatureInfo(entry, block.guid);
        }
    }
    if (watchesPetNumber && oldPetNumber != 0 && entity->getField(petNumberAt) == 0) {
        if (auto* spells = owner_.getSpellHandler()) spells->forgetPetName(block.guid);
        if (auto* unit = dynamic_cast<Unit*>(entity.get())) {
            const std::string own = getCachedCreatureName(unit->getEntry());
            if (!own.empty() && unit->getName() != own) {
                unit->setName(own);
                owner_.announceUnitName(block.guid);
            }
        }
    }
    // 0x0072cff0, the pet number moved: UNIT_CLASSIFICATION_CHANGED (0x94)
    // for every token, and PET_UI_UPDATE (0x1a5, its one site) for the
    // player's pet.
    if (watchesPetNumber && entity->getField(petNumberAt) != oldPetNumber) {
        for (const auto& uid : owner_.unitTokensForGuid(block.guid))
            pendingEvents_.emit("UNIT_CLASSIFICATION_CHANGED", {uid});
        if (block.guid != 0 && block.guid == owner_.petGuidRef()) pendingEvents_.emit("PET_UI_UPDATE", {});
    }
    if (watchesPetName && entity->getField(petNameStamp) != oldPetNameStamp) {
        auto guidAt = [&](UF lo) -> uint64_t {
            const uint16_t i = fieldIndex(lo);
            if (i == 0xFFFF) return 0;
            return static_cast<uint64_t>(entity->getField(i)) |
                   (static_cast<uint64_t>(entity->getField(static_cast<uint16_t>(i + 1))) << 32);
        };
        uint64_t owner = guidAt(UF::UNIT_FIELD_SUMMONEDBY_LO);
        if (owner == 0) owner = guidAt(UF::UNIT_FIELD_CREATEDBY);
        if (owner != 0 && owner == owner_.getPlayerGuid())
            pendingEvents_.emit("LOCALPLAYER_PET_RENAMED", {});
    }

    flushPendingEvents();
    if (isUnit) {
        int reactionCalls = unitSignReactionCalls(reactionSignsWas, signsNow());
        if (fieldOr0(factionAt) != oldFaction) ++reactionCalls;
        const bool charmerMoved = guidOr0(charmedByLo) != oldCharmedBy;
        if (charmerMoved || guidOr0(summonedByLo) != oldSummonedBy) ++reactionCalls;
        for (int i = 0; i < reactionCalls; ++i) unitReactionChanged(owner_, block.guid, false);
        if (fieldOr0(duelTeamAt) != oldDuelTeam) unitReactionChanged(owner_, block.guid, true);
        if (charmerMoved && block.guid == owner_.getPlayerGuid()) {
            unitReactionChanged(owner_, block.guid, false);
            owner_.fireAddonEvent("PET_BAR_UPDATE", {});
        }
        // 0x006df710, the ghost flag moved: the quest givers asked again
        // (0x006dc5a0) and then the player judged again (0x0071f8f0(0)).
        if (((fieldOr0(playerFlagsAt) ^ oldPlayerFlags) & 0x10u) != 0) {
            if (auto* quests = owner_.getQuestHandler()) quests->queryAllQuestGiverStatuses();
            unitReactionChanged(owner_, block.guid, false);
        }
    }
    LOG_DEBUG("Updated entity fields: 0x", std::hex, block.guid, std::dec);
}

void EntityController::handleMovementUpdate(const UpdateBlock& block) {
            // Diagnostic: Log if we receive MOVEMENT blocks for transports
            if (transportGuids_.count(block.guid)) {
                LOG_INFO("MOVEMENT update for transport 0x", std::hex, block.guid, std::dec,
                         " pos=(", block.x, ", ", block.y, ", ", block.z, ")");
            }

            // Update entity position (server → canonical)
            auto entity = entityManager.getEntity(block.guid);
            if (entity) {
                glm::vec3 pos = core::coords::serverToCanonical(glm::vec3(block.x, block.y, block.z));
                float oCanonical = blockCanonicalFacing(block);
                entity->setPosition(pos.x, pos.y, pos.z, oCanonical);
                applyBlockRotation(block, *entity);
                LOG_DEBUG("Updated entity position: 0x", std::hex, block.guid, std::dec);
                applyBlockSpeedsToEntity(block, *entity);

                updateNonPlayerTransportAttachment(block, entity, entity->getType());

                // 3b: Track player-on-transport state from MOVEMENT updates
                if (block.guid == owner_.getPlayerGuid()) {
                    owner_.movementInfoRef().orientation = oCanonical;
                    resyncPlayerIfFarFromServer(pos);
                    applyPlayerTransportState(block, entity, pos, true);
                }

                // Fire transport move callback if this is a known transport
                if (transportGuids_.count(block.guid) && owner_.transportMoveCallbackRef()) {
                    serverUpdatedTransportGuids_.insert(block.guid);
                    owner_.transportMoveCallbackRef()(block.guid, pos.x, pos.y, pos.z, oCanonical);
                }
                // A movement block carries the transport's time as its create
                // block did: the server's progress again, a resync.
                if (transportGuids_.count(block.guid) && block.hasTransportTime) {
                    if (auto* tm = owner_.getTransportManager()) {
                        tm->noteServerPathTime(block.guid, block.transportTime,
                                               RouteClockSource::MovementBlock,
                                               currentUpdateSampleSteadyMs());
                    }
                    applyTransportRouteClock(block, RouteClockSource::MovementBlock);
                }
                // Fire move callback for non-transport gameobjects.
                if (entity->getType() == ObjectType::GAMEOBJECT &&
                    transportGuids_.count(block.guid) == 0 &&
                    owner_.gameObjectMoveCallbackRef()) {
                    owner_.gameObjectMoveCallbackRef()(block.guid, entity->getX(), entity->getY(),
                                            entity->getZ(), entity->getOrientation());
                }
                // Fire move callback for non-player units (creatures).
                // SMSG_MONSTER_MOVE handles smooth interpolated movement, but many
                // servers (especially vanilla/Turtle WoW) communicate NPC positions
                // via MOVEMENT blocks instead. Use duration=0 for an instant snap.
                if (block.guid != owner_.getPlayerGuid() &&
                    entity->getType() == ObjectType::UNIT &&
                    transportGuids_.count(block.guid) == 0 &&
                    owner_.creatureMoveCallbackRef()) {
                    owner_.creatureMoveCallbackRef()(block.guid, pos.x, pos.y, pos.z, 0);
                }
                // Not the player's own block (0x004d6da0).
                if (block.guid != owner_.getPlayerGuid()) takeBlockSpline(block, entity);
            } else {
                LOG_WARNING("MOVEMENT update for unknown entity: 0x", std::hex, block.guid, std::dec);
            }
}

void EntityController::finalizeUpdateObjectBatch(bool newItemCreated) {
    owner_.tabCycleStaleRef() = true;
    if (!critterChanges_.empty()) {
        const auto changes = std::move(critterChanges_);
        critterChanges_.clear();
        for (const auto& [oldEntry, newEntry] : changes) announceCritterChange(oldEntry, newEntry);
    }
    // Entity count logging disabled

    // Deferred rebuild: if new item objects were created in this packet, rebuild
    // owner_.inventoryRef() so that slot GUIDs updated earlier in the same packet can resolve.
    if (newItemCreated) {
        owner_.rebuildOnlineInventory();
    }
    // Known items the batch re-sent with their own fields moved (trackItemOnCreate).
    if (!itemsRemadeChanged_.empty()) {
        const auto remade = std::move(itemsRemadeChanged_);
        itemsRemadeChanged_.clear();
        if (auto* inventory = owner_.getInventoryHandler())
            for (const uint64_t guid : remade)
                if (owner_.onlineItemsRef().count(guid)) inventory->announceItemChanged(guid);
    }

    // Late owner_.inventoryRef() base detection once items are known
    if (owner_.getPlayerGuid() != 0 && owner_.invSlotBaseRef() < 0 && !owner_.lastPlayerFieldsRef().empty() && !owner_.onlineItemsRef().empty()) {
        owner_.detectInventorySlotBases(owner_.lastPlayerFieldsRef());
        if (owner_.invSlotBaseRef() >= 0) {
            // A first read of fields already held, not a change: nothing moves.
            if (owner_.applyInventoryFields(owner_.lastPlayerFieldsRef(), true)) {
                owner_.rebuildOnlineInventory();
            }
        }
    }
}

void EntityController::handleCompressedUpdateObject(network::Packet& packet) {
    LOG_DEBUG("Handling SMSG_COMPRESSED_UPDATE_OBJECT, packet size: ", packet.getSize());

    // First 4 bytes = decompressed size
    if (packet.getSize() < 4) {
        LOG_WARNING("SMSG_COMPRESSED_UPDATE_OBJECT too small");
        return;
    }

    uint32_t decompressedSize = packet.readUInt32();
    LOG_DEBUG("  Decompressed size: ", decompressedSize);

    // Capital cities and large raids can produce very large update packets.
    // The real WoW client handles up to ~10MB; 5MB covers all practical cases.
    if (decompressedSize == 0 || decompressedSize > 5 * 1024 * 1024) {
        LOG_WARNING("Invalid decompressed size: ", decompressedSize);
        return;
    }

    // Remaining data is zlib compressed
    const auto compressed = packet.remainingData();

    // Decompress
    std::vector<uint8_t> decompressed(decompressedSize);
    uLongf destLen = decompressedSize;
    int ret = uncompress(decompressed.data(), &destLen, compressed.data(),
                         static_cast<uLong>(compressed.size()));

    if (ret != Z_OK) {
        LOG_WARNING("Failed to decompress UPDATE_OBJECT: zlib error ", ret);
        return;
    }

    // Create packet from decompressed data and parse it
    network::Packet decompressedPacket(wireOpcode(Opcode::SMSG_UPDATE_OBJECT), decompressed);
    decompressedPacket.setReceivedMs(packet.receivedMs());
    handleUpdateObject(decompressedPacket);
}
void EntityController::handleDestroyObject(network::Packet& packet) {
    LOG_DEBUG("Handling SMSG_DESTROY_OBJECT");

    DestroyObjectData data;
    if (!DestroyObjectParser::parse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_DESTROY_OBJECT");
        return;
    }

    // Remove entity
    bool destroyedUnit = false;
    if (entityManager.hasEntity(data.guid)) {
        if (transportGuids_.count(data.guid) > 0) {
            const bool playerAboardNow = (owner_.playerTransportGuidRef() == data.guid);
            const bool stickyAboard = (owner_.playerTransportStickyGuidRef() == data.guid && owner_.playerTransportStickyTimerRef() > 0.0f);
            const bool movementSaysAboard = (owner_.movementInfoRef().transportGuid == data.guid);
            // CMaNGOS judges visibility using the transport's static DB spawn
            // coordinate, which can be far from where a client-animated transport
            // currently is - keep all transports alive unconditionally on pre-WotLK.
            // AzerothCore (WotLK) sends legitimate destroy/recreate cycles, so only
            // preserve if the player is actually aboard.
            if (isPreWotlk() || playerAboardNow || stickyAboard || movementSaysAboard) {
                serverUpdatedTransportGuids_.erase(data.guid);
                LOG_INFO("TRANSPORT KEEP guid=0x", std::hex, data.guid, std::dec,
                         " reason=SMSG_DESTROY_OBJECT ", (isPreWotlk() ? "on a pre-WotLK server" : "while the player is aboard"),
                         " now=", playerAboardNow,
                         " sticky=", stickyAboard,
                         " movement=", movementSaysAboard);
                return;
            }
        }
        // Mirror out-of-range handling: invoke render-layer despawn callbacks before entity removal.
        auto entity = entityManager.getEntity(data.guid);
        if (entity && entity->isUnit() && owner_.getCombatHandler()) {
            destroyedUnit = true;
            owner_.getCombatHandler()->unitLeavesView(data.guid);
        }
        // 0x00734fd0: the cast or channel it showed ends with it.
        if (entity && entity->isUnit() && owner_.getSpellHandler())
            owner_.getSpellHandler()->unitLeftWorld(data.guid);
        if (entity && entity->getType() == ObjectType::PLAYER) owner_.playerLeftSight(data.guid);   // 0x006e6020
        if (entity) forgetUnitState(owner_, *entity, data.guid);
        if (entity) {
            if (entity->getType() == ObjectType::UNIT && owner_.creatureDespawnCallbackRef()) {
                owner_.creatureDespawnCallbackRef()(data.guid);
            } else if (entity->getType() == ObjectType::PLAYER && owner_.playerDespawnCallbackRef()) {
                // Player entities also need renderer cleanup on DESTROY_OBJECT, not just out-of-range.
                owner_.playerDespawnCallbackRef()(data.guid);
                owner_.otherPlayerVisibleItemEntriesRef().erase(data.guid);
                owner_.otherPlayerVisibleItemEnchantsRef().erase(data.guid);
                owner_.otherPlayerVisibleDirtyRef().erase(data.guid);
                owner_.otherPlayerMoveTimeMsRef().erase(data.guid);
                owner_.inspectedPlayerItemEntriesRef().erase(data.guid);
                owner_.inspectedPlayerItemInstancesRef().erase(data.guid);
            } else if (entity->getType() == ObjectType::GAMEOBJECT && owner_.gameObjectDestroyCallbackRef()) {
                owner_.gameObjectDestroyCallbackRef()(data.guid);   // 0x004d7610
            } else if (entity->getType() == ObjectType::DYNAMICOBJECT && owner_.dynamicObjectDespawnCallbackRef()) {
                owner_.dynamicObjectDespawnCallbackRef()(data.guid, true);   // 0x004d7610
            } else if (entity->getType() == ObjectType::CORPSE) {
                corpseGone(data.guid);
            }
            if (entity->getType() == ObjectType::GAMEOBJECT) {
                if (transportGuids_.count(data.guid) > 0) {
                    LOG_INFO("TRANSPORT SERVER REMOVE guid=0x", std::hex, data.guid, std::dec,
                             " via=SMSG_DESTROY_OBJECT");
                }
                // As for one out of range: the server's word takes the
                // transport, model or no model.
                if (auto* tm = owner_.getTransportManager())
                    tm->removeTransport(data.guid, "server SMSG_DESTROY_OBJECT");
            }
        }
        if (transportGuids_.count(data.guid) > 0) {
            transportGuids_.erase(data.guid);
            serverUpdatedTransportGuids_.erase(data.guid);
            if (owner_.playerTransportGuidRef() == data.guid) {
                owner_.clearPlayerTransport();
            }
        }
        owner_.clearTransportAttachment(data.guid);
        // 0x007576e0: its riders let go first.
        owner_.capturePointGone(data.guid);  // 0x0070ca30
        owner_.vehicleGone(data.guid);
        owner_.vehicleRoster().forget(data.guid);
        owner_.castVisuals().forget(data.guid);
        entityManager.removeEntity(data.guid);
        LOG_INFO("Destroyed entity: 0x", std::hex, data.guid, std::dec,
                 " (", (data.isDeath ? "death" : "despawn"), ")");
    } else {
        LOG_DEBUG("Destroy object for unknown entity: 0x", std::hex, data.guid, std::dec);
    }

    // Clean up auto-attack and target if destroyed entity was our target
    if (owner_.getCombatHandler() && data.guid == owner_.getCombatHandler()->getAutoAttackTargetGuid()) {
        owner_.stopAutoAttack();
    }
    // A unit was let go as it left (0x00524350, above).
    if (!destroyedUnit && data.guid == owner_.getTargetGuid()) {
        owner_.setTargetGuidRaw(0);
    }
    if (owner_.getCombatHandler()) owner_.getCombatHandler()->removeHostileAttacker(data.guid);

    // An item's end tells the socketing window (0x005c4f40).
    if (auto* inv = owner_.getInventoryHandler()) inv->socketObjectGone(data.guid);
    // Remove online item/container tracking
    owner_.containerContentsRef().erase(data.guid);
    owner_.forgetItemEnchantExpiry(data.guid);
    if (const auto held = owner_.onlineItemsRef().find(data.guid); held != owner_.onlineItemsRef().end()) {
        const uint32_t entry = held->second.entry;
        // 0x0070afc0 -> 0x005e84c0, where the bags still hold it.
        if (auto* inv = owner_.getInventoryHandler()) inv->announceItemDestroyed(data.guid);
        owner_.onlineItemsRef().erase(held);
        owner_.rebuildOnlineInventory();
        // 0x0070afc0 -> 0x00806390: each cast the item began is put down.
        if (auto* spells = owner_.getSpellHandler()) spells->cancelCastsOfItem(data.guid);
        // 0x0070afc0 -> 0x005e1250: an item a quest of the log wants.
        if (auto* quests = owner_.getQuestHandler()) quests->questItemMoved(entry);
    }

    // Clean up quest giver status
    // QuestHandler's map, which is the one every reader forwards to.
    // GameHandler's same-named member is dead, so erasing there left a
    // despawned quest giver's mark behind on whatever took its place.
    if (auto* qh = owner_.getQuestHandler()) qh->npcQuestStatusRef().erase(data.guid);

    // Remove combat text entries referencing the destroyed entity so floating
    // damage numbers don't linger after the source/target despawns.
    if (owner_.getCombatHandler()) owner_.getCombatHandler()->removeCombatTextForGuid(data.guid);

    // Clean up unit cast owner_.getState() (cast bar) for the destroyed unit
    if (owner_.getSpellHandler()) owner_.getSpellHandler()->removeUnitCastState(data.guid);
    // Clean up cached auras
    if (owner_.getSpellHandler()) owner_.getSpellHandler()->removeUnitAuraCache(data.guid);
    // 0x007357f2: its client-triggered auras' timers (0x0080dfe0).
    if (owner_.getSpellHandler()) owner_.getSpellHandler()->removeClientTriggers(data.guid);

    owner_.tabCycleStaleRef() = true;
}

// Name Queries
// ============================================================

void EntityController::queryPlayerName(uint64_t guid) {
    // If already cached, apply the name to the entity (handles entity recreation after
    // moving out/in range - the entity object is new but the cached name is valid).
    auto cacheIt = playerNameCache.find(guid);
    if (cacheIt != playerNameCache.end()) {
        auto entity = entityManager.getEntity(guid);
        if (entity && entity->getType() == ObjectType::PLAYER) {
            auto player = std::static_pointer_cast<Player>(entity);
            if (player->getName().empty()) {
                player->setName(cacheIt->second);
            }
        }
        return;
    }
    if (pendingNameQueries.count(guid)) return;
    if (!owner_.isInWorld()) {
        LOG_INFO("queryPlayerName: skipped guid=0x", std::hex, guid, std::dec,
                 " owner_.getState()=", worldStateName(owner_.getState()), " owner_.getSocket()=", (owner_.getSocket() ? "yes" : "no"));
        return;
    }

    LOG_INFO("queryPlayerName: sending CMSG_NAME_QUERY for guid=0x", std::hex, guid, std::dec);
    pendingNameQueries.insert(guid);
    auto packet = NameQueryPacket::build(guid);
    owner_.getSocket()->send(packet);
}

// 0x0072cde0 / 0x0072ceb0, a unit's creature record taken: the name first
// (and its tooltip, 0x00512b00), then the classification, each to every token
// the unit has (0x0060bf10); one of the player's totems redraws its slot with
// the name that came (0x005139b0, PLAYER_TOTEM_UPDATE).
void EntityController::announceCreatureRecord(uint64_t guid) {
    owner_.announceUnitName(guid);
    for (const auto& unitId : owner_.unitTokensForGuid(guid)) {
        owner_.fireAddonEvent("UNIT_CLASSIFICATION_CHANGED", {unitId});
    }
    for (int slot = 0; slot < GameHandler::NUM_TOTEM_SLOTS; ++slot) {
        if (owner_.getTotemSlot(slot).guid == guid)
            owner_.fireAddonEvent("PLAYER_TOTEM_UPDATE", {std::to_string(slot + 1)});
    }
}

void EntityController::queryCreatureInfo(uint32_t entry, uint64_t guid) {
    if (creatureInfoCache.count(entry) || pendingCreatureQueries.count(entry)) return;
    if (!owner_.isInWorld()) return;

    pendingCreatureQueries.emplace(entry, guid);
    // creaturecache.wdb: a record kept from an earlier run answers it.
    if (owner_.answerFromWdb(WdbKind::Creature, entry)) return;
    auto packet = CreatureQueryPacket::build(entry, guid);
    owner_.getSocket()->send(packet);
}

void EntityController::queryGameObjectInfo(uint32_t entry, uint64_t guid) {
    if (gameObjectInfoCache_.count(entry) || pendingGameObjectQueries_.count(entry)) return;
    if (!owner_.isInWorld()) return;

    pendingGameObjectQueries_.emplace(entry, guid);
    // gameobjectcache.wdb: a record kept from an earlier run answers it.
    if (owner_.answerFromWdb(WdbKind::GameObject, entry)) return;
    auto packet = GameObjectQueryPacket::build(entry, guid);
    owner_.getSocket()->send(packet);
}

void EntityController::askAgain() {
    if (!owner_.isInWorld()) return;
    auto& socket = *owner_.getSocket();
    for (uint64_t guid : pendingNameQueries) socket.send(NameQueryPacket::build(guid));
    for (const auto& [entry, guid] : pendingCreatureQueries) socket.send(CreatureQueryPacket::build(entry, guid));
    for (const auto& [entry, guid] : pendingGameObjectQueries_)
        socket.send(GameObjectQueryPacket::build(entry, guid));
}

std::string EntityController::getCachedPlayerName(uint64_t guid) const {
    return std::string(lookupName(guid));
}

std::string EntityController::getCachedCreatureName(uint32_t entry) const {
    auto it = creatureInfoCache.find(entry);
    return (it != creatureInfoCache.end()) ? it->second.name : "";
}
void EntityController::handleNameQueryResponse(network::Packet& packet) {
    NameQueryResponseData data;
    if (!owner_.getPacketParsers() || !owner_.getPacketParsers()->parseNameQueryResponse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_NAME_QUERY_RESPONSE (size=", packet.getSize(), ")");
        return;
    }

    pendingNameQueries.erase(data.guid);
    // Combat log entries waiting for it, found or not (0x0074fe90).
    owner_.combatLogFeed().playerNameAnswered(data.guid, data.name, data.realmName, data.isValid());
    LOG_INFO("Name query response: guid=0x", std::hex, data.guid, std::dec,
             " found=", static_cast<int>(data.found), " name='", data.name, "'",
             " race=", static_cast<int>(data.race), " class=", static_cast<int>(data.classId));

    if (data.isValid()) {
        playerNameCache[data.guid] = data.name;
        if (data.realmName.empty()) playerRealmCache_.erase(data.guid);
        else playerRealmCache_[data.guid] = data.realmName;
        // Cache class/race from name query for UnitClass/UnitRace fallback,
        // and the gender an NPC's $g switch chooses by.
        if (data.classId != 0 || data.race != 0) {
            playerClassRaceCache_[data.guid] = {.classId = data.classId, .raceId = data.race,
                                                .gender = data.gender};
        }
        // Chat lines held back for this name can go out now, with it on them.
        // After the cache above, which a held NPC line reads for its $-tokens.
        if (owner_.getChatHandler()) owner_.getChatHandler()->flushChatAwaitingName(data.guid);
        // A trade request's ERR_INITIATE_TRADE_S waiting for it (0x00703c60).
        if (owner_.getInventoryHandler()) owner_.getInventoryHandler()->onPlayerNameKnown(data.guid, data.name);
        // A SummonFriend refusal waiting for it (0x00523210).
        owner_.onReferAFriendNameKnown(data.guid, data.name);
        // An open calendar event holding its invite list back for it (0x005f1b10).
        owner_.onCalendarNameKnown(data.guid);
        // Update entity name
        auto entity = entityManager.getEntity(data.guid);
        if (entity && entity->getType() == ObjectType::PLAYER) {
            auto player = std::static_pointer_cast<Player>(entity);
            player->setName(data.name);
        }

        // Backfill chat history entries that arrived before we knew the name.
        if (owner_.getChatHandler()) {
            for (auto& msg : owner_.getChatHandler()->getChatHistory()) {
                if (msg.senderGuid == data.guid && msg.senderName.empty()) {
                    msg.senderName = data.name;
                }
            }
        }

        // Backfill whisper reply target if the name arrived after the whisper.
        if (owner_.lastWhisperSenderGuidRef() == data.guid && owner_.lastWhisperSenderRef().empty()) {
            owner_.lastWhisperSenderRef() = data.name;
        }

        // Backfill mail inbox sender names
        for (auto& mail : owner_.mailInboxRef()) {
            if (mail.messageType == 0 && mail.senderGuid == data.guid) {
                mail.senderName = data.name;
            }
        }

        // Backfill friend list: if this GUID came from a friend list packet,
        // register the name in owner_.friendsCacheRef() now that we know it.
        if (owner_.friendGuidsRef().count(data.guid)) {
            owner_.friendsCacheRef()[data.name] = data.guid;
        }
        // The contact rows: 12340 keeps guids only and names a row from the
        // name cache whenever it is read (0x006b4620, 0x006b5de0 via
        // 0x0067d770), so a row the list brought before the name is named
        // now (T476).
        for (auto& c : owner_.contactsRef()) {
            if (c.guid != data.guid || !c.name.empty()) continue;
            c.name = data.name;
            if (c.isFriend()) owner_.friendsCacheRef()[data.name] = data.guid;
            if (c.isIgnored()) owner_.ignoreCacheRef()[data.name] = data.guid;
        }

        // Backfill ignore list: SMSG_IGNORE_LIST only contains GUIDs, so
        // ignoreCache (name→guid for UI) is populated here once names resolve.
        if (owner_.ignoreListGuidsRef().count(data.guid)) {
            owner_.ignoreCacheRef()[data.name] = data.guid;
        }

        // The tooltip, and UNIT_NAME_UPDATE once for every token that names
        // the unit (0x00512b00 -> 0x0060bf10): a party or raid member's frame,
        // the pet's, the arena and boss frames as well as target, focus and
        // player.
        owner_.announceUnitName(data.guid);
    }

    // Asked only once the name is cached above: both read it from the cache.
    // A raid browser row that was asked about at the list arriving. The client's
    // callback for those counts answers rather than matching them (0x005528a0), and
    // re-announces the list when the count runs out, so a wait is closed by an answer
    // whether or not it found a name — otherwise a row whose guid names nobody would
    // hold the list un-announced for as long as it is browsed.
    owner_.onLfgNameAnswered(data.guid);
    // GetMasterLootCandidate's and GetBattlefieldPosition's waits
    // (0x00588150 raises only for a found name, 0x005496c0 for any answer).
    owner_.onNameAnsweredForWaits(data.guid, data.isValid());
    // A contact list holding FRIENDLIST_UPDATE / IGNORELIST_UPDATE /
    // MUTELIST_UPDATE for this row: any answer counts it off (0x006b6760 /
    // 0x006b68b0 / 0x006b69d0), after the rows were named above.
    owner_.onContactNameAnswered(data.guid, data.isValid());
    // A channel invite whose inviter is a stranger. 0x0050e120 case 0x18 asks for
    // the name and lets 0x004fb5c0 raise the popup with it. As there, only an
    // answer that found the name ends the wait (0x004fb5c0 clears it on success).
    if (owner_.getChatHandler()) owner_.getChatHandler()->onChannelInviteNameKnown(data.guid);
    // A channel roster held its two events back for this guid. The client's
    // callback for those (0x004ffe30) walks the held roster's rows for the guid and
    // closes one wait per row found - it never checks that an answer named anyone,
    // so a wait closes here whether or not this response found a name, which is
    // what keeps a roster from being held by a guid the realm knows nothing about.
    if (owner_.getChatHandler()) owner_.getChatHandler()->onChannelRosterNameKnown(data.guid);
}

/// Whether a quest in the log is waiting on this name.
///
/// The log and the tracker draw an objective as "<name> slain: 3/8", and the
/// name is whatever the creature or game object query answers. Both are drawn
/// long before the answer arrives, and neither looks again on its own - so an
/// objective built while the query was out kept the bare word "Creature" until
/// something else happened to that quest. This is what tells them to look.
static bool questObjectiveNames(const std::vector<GameHandler::QuestLogEntry>& log,
                                uint32_t entry, bool isGameObject) {
    for (const auto& quest : log) {
        for (const auto& obj : quest.killObjectives) {
            if (obj.npcOrGoId == 0 || obj.required == 0) continue;
            if ((obj.npcOrGoId < 0) != isGameObject) continue;
            if (static_cast<uint32_t>(std::abs(obj.npcOrGoId)) == entry) return true;
        }
    }
    return false;
}

namespace {
/// An answer the server had a record for: its id without the high bit
/// (0x0067b840 / 0x0067bee0 drop the kept record on the high bit only).
bool wdbAnswerFound(const network::Packet& packet, size_t recordStart) {
    const auto& bytes = packet.getData();
    return recordStart + 4 <= bytes.size() && (bytes[recordStart + 3] & 0x80u) == 0;
}
}  // namespace

void EntityController::handleCreatureQueryResponse(network::Packet& packet) {
    const size_t recordStart = packet.getReadPos();
    CreatureQueryResponseData data;
    if (!owner_.getPacketParsers()->parseCreatureQueryResponse(packet, data)) return;

    pendingCreatureQueries.erase(data.entry);
    owner_.keepWdbAnswer(WdbKind::Creature, packet, recordStart, packet.getReadPos(), data.entry,
                         wdbAnswerFound(packet, recordStart));

    if (data.isValid()) {
        creatureInfoCache[data.entry] = data;
        owner_.combatLogFeed().creatureAnswered(data.entry, data.name, true);
        // Update all unit entities with this entry
        for (auto& [guid, entity] : entityManager.getEntities()) {
            if (entity->getType() == ObjectType::UNIT) {
                auto unit = std::static_pointer_cast<Unit>(entity);
                if (unit->getEntry() == data.entry) {
                    const std::string* own =
                        owner_.getSpellHandler() ? owner_.getSpellHandler()->ownPetName(guid) : nullptr;
                    unit->setName(own ? *own : data.name);
                    // The rank came with this response, and UnitClassification
                    // reads it from the cache just filled. A unit targeted
                    // before its query came back answered "normal" until now -
                    // so an elite or a rare drew a plain border and kept it,
                    // because the frame only rechecks when told to.
                    //
                    // Only for a unit the interface has a token for: the frame
                    // compares the argument against its own unit and ignores
                    // anything else, and most of a zone is neither targeted nor
                    // focused.
                    announceCreatureRecord(guid);
                }
            }
        }
        // An objective that had no name for what it is about now has one.
        if (owner_.addonEventCallbackRef() &&
            questObjectiveNames(owner_.getQuestLog(), data.entry, false)) {
            owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        }
    } else {
        // 0x0067b840: the not-found answer (id with the high bit) unlinks and
        // frees the record the cache holds, cached or pending (0x00565030).
        creatureInfoCache.erase(data.entry);
        owner_.combatLogFeed().creatureAnswered(data.entry, data.name, false);
    }
    // The caches' waits, found or not (the mail inbox's sender, 0x0056d460).
    owner_.onEntryAnsweredForWaits(false, data.entry, data.isValid());
}

void EntityController::handleGameObjectQueryResponse(network::Packet& packet) {
    const size_t recordStart = packet.getReadPos();
    GameObjectQueryResponseData data;
    bool ok = owner_.getPacketParsers() ? owner_.getPacketParsers()->parseGameObjectQueryResponse(packet, data)
                             : GameObjectQueryResponseParser::parse(packet, data);
    if (!ok) return;

    pendingGameObjectQueries_.erase(data.entry);
    // Kept unless the server has none (the id's high bit): an object without
    // a name is a record all the same, as 12340's file holds them.
    owner_.keepWdbAnswer(WdbKind::GameObject, packet, recordStart, packet.getReadPos(), data.entry,
                         wdbAnswerFound(packet, recordStart));
    owner_.combatLogFeed().gameObjectAnswered(data.entry, data.name, data.isValid());
    // 0x0067bee0: a not-found answer drops a record already held.
    if (!data.isValid()) gameObjectInfoCache_.erase(data.entry);

    if (data.isValid()) {
        gameObjectInfoCache_[data.entry] = data;
        // Update all gameobject entities with this entry
        for (auto& [guid, entity] : entityManager.getEntities()) {
            if (entity->getType() == ObjectType::GAMEOBJECT) {
                auto go = std::static_pointer_cast<GameObject>(entity);
                if (go->getEntry() == data.entry) {
                    go->setName(data.name);
                }
            }
        }

        // The model was spawned from the display id before this response arrived,
        // so anything keyed off the game object's type has to be revisited now.
        if (owner_.gameObjectInfoCallbackRef()) owner_.gameObjectInfoCallbackRef()(data.entry);

        // ...including a sign somebody clicked while this was in flight. The
        // click was kept rather than dropped, so it is answered now.
        if (!pendingPageTextGuids_.empty()) {
            std::vector<uint64_t> ready;
            for (uint64_t waiting : pendingPageTextGuids_) {
                auto entity = entityManager.getEntity(waiting);
                if (!entity || entity->getType() != ObjectType::GAMEOBJECT) {
                    ready.push_back(waiting);   // gone; drop it
                    continue;
                }
                if (std::static_pointer_cast<GameObject>(entity)->getEntry() == data.entry) {
                    ready.push_back(waiting);
                }
            }
            for (uint64_t guid : ready) {
                pendingPageTextGuids_.erase(guid);
                if (entityManager.getEntity(guid)) showGameObjectPageText(guid);
            }
        }

        // And the same for an objective that names this one - a chest to open
        // rather than a creature to kill.
        if (owner_.addonEventCallbackRef() &&
            questObjectiveNames(owner_.getQuestLog(), data.entry, true)) {
            owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        }

        // MO_TRANSPORT (type 15): assign TaxiPathNode path if available.
        //
        // This is the only route a zeppelin or a continent ship ever gets -
        // none of them has a TransportAnimation.dbc entry - so every way it
        // can fail leaves a transport standing at its dock, and every one of
        // them used to be silent or at debug level. Said once per entry.
        const uint32_t mapId = owner_.getCurrentMapId();
        if (data.type == 15 && owner_.getTransportManager()) {
            static std::set<uint32_t> saidRoute;
            const bool sayThis = saidRoute.insert(data.entry).second;
            const uint32_t taxiPathId = data.hasData ? data.data[0] : 0u;
            // Its sway: the TransportPhysics row of the sixth datum (0x00711b50).
            owner_.getTransportManager()->setTransportPhysicsForEntry(
                data.entry, data.hasData ? data.data[5] : 0u);
            if (taxiPathId == 0) {
                if (sayThis) {
                    LOG_WARNING("MO_TRANSPORT entry=", data.entry,
                                " carries no taxiPathId (hasData=", data.hasData ? 1 : 0,
                                ") - it has no route to fly and will stay docked");
                }
            } else if (!owner_.getTransportManager()->hasTaxiPathForMap(taxiPathId, mapId)) {
                if (sayThis) {
                    LOG_WARNING("MO_TRANSPORT entry=", data.entry, " taxiPathId=", taxiPathId,
                                " has no TaxiPathNode segment on map ", mapId,
                                " (the path exists on some map: ",
                                owner_.getTransportManager()->hasTaxiPath(taxiPathId) ? 1 : 0, ")");
                }
            } else if (owner_.getTransportManager()->assignTaxiPathToTransport(
                           data.entry, taxiPathId, mapId,
                           // moveSpeed and accelRate, data1 and data2 (0x00711b50).
                           static_cast<float>(data.data[1]), static_cast<float>(data.data[2]))) {
                if (sayThis) {
                    LOG_WARNING("MO_TRANSPORT entry=", data.entry, " assigned TaxiPathNode path ",
                                taxiPathId, " on map ", mapId);
                }
            } else if (sayThis) {
                LOG_WARNING("MO_TRANSPORT entry=", data.entry, " has TaxiPathNode path ",
                            taxiPathId, " on map ", mapId,
                            " but no transport registered under that entry took it");
            }
        }
    }
    owner_.onEntryAnsweredForWaits(true, data.entry, data.isValid());
}

void EntityController::handleGameObjectPageText(network::Packet& packet) {
    if (!packet.hasRemaining(8)) return;
    showGameObjectPageText(packet.readUInt64());
}

void EntityController::showGameObjectPageText(uint64_t guid) {
    auto entity = entityManager.getEntity(guid);
    if (!entity || entity->getType() != ObjectType::GAMEOBJECT) return;

    auto go = std::static_pointer_cast<GameObject>(entity);
    uint32_t entry = go->getEntry();
    if (entry == 0) return;

    auto cacheIt = gameObjectInfoCache_.find(entry);
    if (cacheIt == gameObjectInfoCache_.end()) {
        pendingPageTextGuids_.insert(guid);
        queryGameObjectInfo(entry, guid);
        LOG_WARNING("Read object 0x", std::hex, guid, std::dec, " entry=", entry,
                    ": no metadata yet, asked for it and will read when it lands");
        return;
    }

    const GameObjectQueryResponseData& info = cacheIt->second;
    uint32_t pageId = 0;
    // AzerothCore layout:
    // type 9 (TEXT): data[0]=pageID
    // type 10 (GOOBER): data[7]=pageId
    // The backing sits two words behind the page in both layouts, which is the
    // whole of what tells a stone tablet from a parchment letter on screen.
    uint32_t pageMaterial = 0;
    if (info.type == 9)       { pageId = info.data[0]; pageMaterial = info.data[2]; }
    else if (info.type == 10) { pageId = info.data[7]; pageMaterial = info.data[9]; }

    // At warning, because this is the whole of why a sign says nothing: the
    // type decides where the page id is, and an object that is not a 9 or a 10
    // has none to find. The default log carries warnings only, so an INFO line
    // here answers nobody.
    LOG_WARNING("Read object '", info.name, "' entry=", entry, " type=", info.type,
                " pageId=", pageId, " hasData=", info.hasData);

    if (pageId != 0 && owner_.getSocket() && owner_.getState() == WorldState::IN_WORLD) {
        owner_.setBookTitle(info.name);
        owner_.setBookMaterial(pageMaterial);
        // The reading window opens with the object (0x0058a1a0 -> 0x0051fce0).
        owner_.openBook(pageId, guid);
        return;
    }

    // Nothing for an object with no page: 0x0070be30 -> 0x0058a1a0 only
    // raises the item-text events. This printed the object's name in chat.
}

void EntityController::handlePageTextQueryResponse(network::Packet& packet) {
    // 0x006352a0 -> 0x0067e570: an id with the high bit is a page the server
    // has not - no text follows, the cached page of that id is dropped and
    // its waiters told it failed (nothing is drawn).
    if (const size_t start = packet.getReadPos(); packet.hasRemaining(4)) {
        const uint32_t id = packet.readUInt32();
        if ((id & 0x80000000u) != 0) {
            owner_.bookRef().forget(id & 0x7FFFFFFFu);
            owner_.dropWdbRecord(WdbKind::PageText, id & 0x7FFFFFFFu);
            packet.skipAll();
            return;
        }
        packet.setReadPos(start);
    }
    const size_t recordStart = packet.getReadPos();
    PageTextQueryResponseData data;
    if (!PageTextQueryResponseParser::parse(packet, data)) {
        // The other two ways a read ends with an empty page, and the two that
        // nothing else can report: the request went out, the server answered,
        // and the answer was dropped here. Silence at this point is
        // indistinguishable from a server that never replied.
        LOG_WARNING("handlePageTextQueryResponse: could not parse the reply - "
                    "the page it carries is lost and the reader stays empty");
        return;
    }

    if (!data.isValid()) {
        LOG_WARNING("handlePageTextQueryResponse: reply carries page id 0, "
                    "which is the server saying it has no such page");
        return;
    }

    // pagetextcache.wdb: the page as it came (text and the next page's id).
    owner_.keepWdbAnswer(WdbKind::PageText, packet, recordStart, packet.getReadPos(), data.pageId, true);

    data.text = resolveTextTokens(data.text, owner_);

    // The server answers for the pages after it as well: each is kept, and the
    // one shown is drawn - the window opened by the first.
    if (!owner_.bookRef().arrived(data.pageId, data.text, data.nextPageId)) return;
    // The page's arrival callback 0x0058a450 opens the held book again
    // (0x0058a1a0(guid, 1)): ITEM_TEXT_BEGIN, then READY, on whatever page it
    // is. A page kept in the WDB is in 12340's cache already - a turn to it
    // only draws it (READY), the first page's open says BEGIN itself.
    if (!owner_.answeringFromWdb() || owner_.book().page() == 0) owner_.fireAddonEvent("ITEM_TEXT_BEGIN", {});
    owner_.fireAddonEvent("ITEM_TEXT_READY", {});
}

void EntityController::cacheMemory(std::vector<std::pair<std::string, uint64_t>>& out) const {
    namespace me = core::memory_estimate;
    char name[128];
    uint64_t creatures = me::hashHeap(creatureInfoCache);
    for (const auto& [entry, c] : creatureInfoCache) {
        creatures += me::stringHeap(c.name) + me::stringHeap(c.subName) + me::stringHeap(c.iconName);
    }
    std::snprintf(name, sizeof(name), "Game cache: creature answers (%zu)", creatureInfoCache.size());
    out.emplace_back(name, creatures);
    uint64_t objects = me::hashHeap(gameObjectInfoCache_);
    for (const auto& [entry, o] : gameObjectInfoCache_) {
        objects += me::stringHeap(o.name) + me::stringHeap(o.iconName) + me::stringHeap(o.castBarCaption) +
                   me::stringHeap(o.castBarCaption2);
    }
    std::snprintf(name, sizeof(name), "Game cache: game object answers (%zu)", gameObjectInfoCache_.size());
    out.emplace_back(name, objects);
    uint64_t names = me::hashHeap(playerNameCache) + me::hashHeap(playerRealmCache_) +
                     me::hashHeap(playerClassRaceCache_);
    for (const auto& [guid, n] : playerNameCache) names += me::stringHeap(n);
    for (const auto& [guid, r] : playerRealmCache_) names += me::stringHeap(r);
    std::snprintf(name, sizeof(name), "Game cache: player names (%zu)", playerNameCache.size());
    out.emplace_back(name, names);
}

} // namespace game
} // namespace wowee
