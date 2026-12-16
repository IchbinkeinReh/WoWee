// game_handler_tabard.cpp - The tabard vendor and the guild emblem it saves.
#include "game/game_handler.hpp"
#include "game/interface_text.hpp"
#include "game/social_handler.hpp"
#include "game/tabard_design.hpp"
#include "game/update_field_table.hpp"
#include "pipeline/asset_manager.hpp"
#include "network/packet.hpp"
#include "network/world_socket.hpp"

namespace wowee::game {

void GameHandler::registerTabardOpcodes() {
    // The vendor's full guid.
    dispatchTable_[Opcode::MSG_TABARDVENDOR_ACTIVATE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8)) return;
        openTabardVendor(packet.readUInt64());
    };
    // The answer to a save, a u32.
    dispatchTable_[Opcode::MSG_SAVE_GUILD_EMBLEM] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        guildEmblemSaved(packet.readUInt32());
    };
}

void GameHandler::openTabardVendor(uint64_t vendor) {
    // The vendor kept, the interaction object it, and OPEN_TABARD_FRAME (event
    // 0x16c).
    tabardVendorGuid_ = vendor;
    setInteractionObject(vendor, go_interaction::Window::Tabard);
    fireAddonEvent("OPEN_TABARD_FRAME", {});
}

void GameHandler::closeTabardVendor() {
    // The player's own tabard painted again, the vendor let go,
    // CLOSE_TABARD_FRAME (event 0x16d).
    if (tabardVendorGuid_ == 0) return;
    tabardPreview_.reset();
    tabardVendorGuid_ = 0;
    fireAddonEvent("CLOSE_TABARD_FRAME", {});
}

void GameHandler::tabardFromGuildRegistrar() {
    // The registrar kept here is the guild one only; the arena
    // registrar keeps its own.
    if (!socialHandler_ || !socialHandler_->hasPetitionShowlist() ||
        !socialHandler_->isGuildRegistrar())
        return;
    activateTabardVendor(socialHandler_->getPetitionNpcGuid());
    // CloseGuildRegistrar: the npc let go, GUILD_REGISTRAR_CLOSED.
    closePetitionVendor();
}

bool GameHandler::canShowTabard() const {
    // A form on its way counts as able; so does a display it wears its own
    // things in; else only the player's own model - the display its native one.
    if (shapeshiftFormPending_) return true;
    const auto me = getEntityManager().getEntity(playerGuid);
    if (!me) return false;
    const auto field = [&](UF f) {
        const uint16_t i = fieldIndex(f);
        return i != 0xFFFF ? me->getField(i) : 0u;
    };
    const uint32_t display = field(UF::UNIT_FIELD_DISPLAYID);
    return display == field(UF::UNIT_FIELD_NATIVEDISPLAYID) || ownEquipmentDisplay(display).has_value();
}

void GameHandler::activateTabardVendor(uint64_t npc) {
    // Asked only when the designer is not already open with this npc, and
    // refused where the player's model cannot show a tabard.
    if (npc == 0 || npc == tabardVendorGuid_ || !socket) return;
    if (!canShowTabard()) {
        playGameErrorSound("ERR_EMBLEMERROR_NOTABARDGEOSET");
        raiseUiError(interfaceString("ERR_EMBLEMERROR_NOTABARDGEOSET",
                                     "Your current form can't wear a tabard."));
        return;
    }
    network::Packet packet(wireOpcode(Opcode::MSG_TABARDVENDOR_ACTIVATE));
    packet.writeUInt64(npc);
    socket->send(packet);
}

void GameHandler::previewTabard(const GuildEmblem& emblem) { tabardPreview_ = emblem; }

uint32_t GameHandler::getPlayerGuildId() const {
    const uint32_t guildId = getEntityGuildId(playerGuid);
    if (guildId != 0) return guildId;
    const Character* self = getActiveCharacter();
    return self ? self->guildId : 0;
}

std::optional<GuildEmblem> GameHandler::getPlayerGuildEmblem() { return lookupGuildEmblem(getPlayerGuildId()); }

std::optional<GuildEmblem> GameHandler::getPlayerTabardEmblem() {
    if (tabardPreview_) return tabardPreview_;
    return getPlayerGuildEmblem();
}

bool GameHandler::canSaveTabardNow() {
    // The player's guild in the cache, and no save waiting.
    return getPlayerGuildEmblem().has_value() && !tabardSavePending_;
}

void GameHandler::saveGuildEmblem(const tabard::Design& design) {
    const tabard::SaveCheck check{.guild = getPlayerGuildEmblem(),
                                  .guildMaster = getPlayerGuildRankField() == 0,
                                  .money = getMoneyCopper()};
    if (const auto refused = tabard::saveRefusal(design, check)) {
        addUIError(interfaceString(refused->key, refused->enUS));
        return;
    }
    if (!socket) return;
    // To the interaction object, the five as u32.
    network::Packet packet(wireOpcode(Opcode::MSG_SAVE_GUILD_EMBLEM));
    packet.writeUInt64(interactionObject_);
    for (int32_t v : design.values) packet.writeUInt32(static_cast<uint32_t>(v));
    socket->send(packet);
    tabardSavePending_ = true;
    fireAddonEvent("TABARD_SAVE_PENDING", {});
}

void GameHandler::guildEmblemSaved(uint32_t result) {
    if (!tabard::knownSaveResult(result)) return;
    if (const auto said = tabard::saveResultError(result)) addUIError(interfaceString(said->key, said->enUS));
    tabardSavePending_ = false;
    if (result == 0) {
        // The guild asked for again, and GUILDTABARD_UPDATE (event 0x232).
        if (const uint32_t guildId = getPlayerGuildId()) queryGuildInfo(guildId);
        fireAddonEvent("GUILDTABARD_UPDATE", {});
        return;
    }
    fireAddonEvent("TABARD_SAVE_PENDING", {});
}

}  // namespace wowee::game
