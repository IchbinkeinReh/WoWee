// game_handler_world_state_ui.cpp - The world state frame's lines as the
// client chooses them from WorldStateUI.dbc (WorldStateUI.cpp 0x00548570-
// 0x00548d40), and the phases and server time that bear on them.
#include "core/app_clock.hpp"
#include "game/game_handler.hpp"
#include "network/packet.hpp"
#include "network/world_socket.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"

#include <ctime>
#include <utility>

namespace wowee::game {

void GameHandler::registerWorldStateUiOpcodes() {
    // 0x00526530 case 0x47c: the player's phases (0x00513960), the lines
    // chosen again and UPDATE_WORLD_STATES (event 0x1d0) when they moved -
    // without the map's refresh the world states' own paths have.
    dispatchTable_[Opcode::SMSG_SET_PHASE_SHIFT] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        world_state_ui::Place place = worldStateUiPlace_;
        place.phaseMask = packet.readUInt32();
        if (!setWorldStateUiPlace(place)) return;
        oweToInterface("UPDATE_WORLD_STATES");
        fireAddonEvent("UPDATE_WORLD_STATES", {});
    };
}

void GameHandler::sayWorldStates() {
    // 12340 has FrameXML loaded before the world entry, so the login's
    // SMSG_INIT_WORLD_STATES (0x00526530 case 0x2c2) is heard; here the
    // interface is loaded after it at every login (a relog unloads it), and
    // the event went to no one (V829 (c)). Owed, to be said as often once
    // the interface is there (sayWorldStatesUnheard): 12340 hears one per
    // packet - the login's INIT and each single update after it.
    //
    // Each of these paths (0x00526530 cases 0x2c2 / 0x2c3, the capture
    // point's 0x005285f0) first draws the map's areas again for the view
    // it shows (0x0050f490 -> 0x00546310), which ends in WORLD_MAP_UPDATE
    // (0x163) whatever it found.
    oweToInterface("WORLD_MAP_UPDATE");
    fireAddonEvent("WORLD_MAP_UPDATE", {});
    oweToInterface("UPDATE_WORLD_STATES");
    fireAddonEvent("UPDATE_WORLD_STATES", {});
}

void GameHandler::oweToInterface(const char* event) {
    // Bounded: a client that never loads an interface keeps no endless list.
    constexpr size_t kMostOwed = 1024;
    if (!interfaceLoaded_ && unheardEvents_.size() < kMostOwed) unheardEvents_.emplace_back(event);
}

void GameHandler::sayWorldStatesUnheard() {
    const std::vector<std::string> owed = std::exchange(unheardEvents_, {});
    for (const std::string& event : owed) fireAddonEvent(event, {});
}

void GameHandler::loadWorldStateUi() {
    if (worldStateUiLoaded_) return;
    auto* am = services_.assetManager;
    if (!am || !am->isInitialized()) return;
    worldStateUiLoaded_ = true;
    const auto* layout =
        pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("WorldStateUI") : nullptr;
    auto dbc = layout ? am->loadDBC("WorldStateUI.dbc") : nullptr;
    if (!dbc || !dbc->isLoaded()) return;
    const auto& f = *layout;
    if (dbc->getFieldCount() <= f["ExtendedUIStateVariable"] + 2) return;
    worldStateUiRows_.reserve(dbc->getRecordCount());
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        world_state_ui::Row r;
        r.id = dbc->getUInt32(i, f["ID"]);
        r.mapId = static_cast<int32_t>(dbc->getUInt32(i, f["MapID"]));
        r.areaId = dbc->getUInt32(i, f["AreaID"]);
        r.phaseShift = dbc->getUInt32(i, f["PhaseShift"]);
        r.icon = dbc->getString(i, f["Icon"]);
        r.text = dbc->getString(i, f["String"]);
        r.tooltip = dbc->getString(i, f["Tooltip"]);
        r.stateVariable = dbc->getUInt32(i, f["StateVariable"]);
        r.type = dbc->getUInt32(i, f["Type"]);
        r.dynamicIcon = dbc->getString(i, f["DynamicIcon"]);
        r.dynamicTooltip = dbc->getString(i, f["DynamicTooltip"]);
        r.extendedUI = dbc->getString(i, f["ExtendedUI"]);
        for (uint32_t k = 0; k < 3; ++k) r.extendedUIState[k] = dbc->getUInt32(i, f["ExtendedUIStateVariable"] + k);
        worldStateUiRows_.push_back(std::move(r));
    }
    worldStateUiShown_ = world_state_ui::shownRows(worldStateUiRows_, worldStateUiPlace_);
}

bool GameHandler::setWorldStateUiPlace(const world_state_ui::Place& place) {
    if (place == worldStateUiPlace_) return false;
    worldStateUiPlace_ = place;
    loadWorldStateUi();
    worldStateUiShown_ = world_state_ui::shownRows(worldStateUiRows_, worldStateUiPlace_);
    return true;
}

std::optional<std::vector<const world_state_ui::Row*>> GameHandler::worldStateUiLines() {
    loadWorldStateUi();
    if (worldStateUiRows_.empty()) return std::nullopt;
    std::vector<const world_state_ui::Row*> lines;
    lines.reserve(worldStateUiShown_.size());
    for (size_t i : worldStateUiShown_) lines.push_back(&worldStateUiRows_[i]);
    return lines;
}

std::vector<const world_state_ui::Row*> GameHandler::battlefieldStatColumns() {
    std::vector<const world_state_ui::Row*> columns;
    // 0x00bea564, the running battle's map; nothing until a battle runs and
    // again nothing once its slot's record is empty (0x00bea5ac zeroed).
    const uint32_t map = battlefieldMapId();
    if (map == 0) return columns;
    loadWorldStateUi();
    for (const auto& r : worldStateUiRows_) {
        if ((r.mapId == static_cast<int32_t>(map) || r.mapId == -1) && r.type == 2) columns.push_back(&r);
        else if (!columns.empty()) break;
    }
    return columns;
}

void GameHandler::setWorldStateUiRows(std::vector<world_state_ui::Row> rows) {
    worldStateUiLoaded_ = true;
    worldStateUiRows_ = std::move(rows);
    worldStateUiShown_ = world_state_ui::shownRows(worldStateUiRows_, worldStateUiPlace_);
}

void GameHandler::tickWorldStateUi() {
    // The world frame's (0x004fa5f0), so not behind a loading screen.
    if (state != WorldState::IN_WORLD || (worldLoadingProbe_ && worldLoadingProbe_())) return;
    const auto now = core::steadyNow();
    // CMSG_WORLD_STATE_UI_TIMER_UPDATE (0x00548760), answered with the
    // server's time, which the countdowns run by; the answer raises nothing
    // (0x00526530 case 0x4f7).
    if (wireOpcode(Opcode::CMSG_WORLD_STATE_UI_TIMER_UPDATE) != 0xFFFF && now >= nextWorldStateTimerQuery_) {
        nextWorldStateTimerQuery_ = now + std::chrono::seconds(20);
        network::Packet query(wireOpcode(Opcode::CMSG_WORLD_STATE_UI_TIMER_UPDATE));
        if (socket) socket->send(query);
    }
    if (now < nextWorldStateTimerEvent_) return;
    nextWorldStateTimerEvent_ = now + std::chrono::seconds(1);
    loadWorldStateUi();
    if (world_state_ui::anyTimed(worldStateUiRows_, worldStateUiShown_)) fireAddonEvent("WORLD_STATE_UI_TIMER_UPDATE", {});
}

int64_t GameHandler::worldStateNow() const {
    return static_cast<int64_t>(std::time(nullptr)) + worldStateTimeOffset_;
}

}  // namespace wowee::game
