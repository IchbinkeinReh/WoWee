#include "game/name_rules.hpp"
#include "game/spell_handler.hpp"
#include "game/removed_spell.hpp"
#include "game/combat_handler.hpp"
#include "game/inventory_handler.hpp"
#include "game/combat_text_filter.hpp"
#include "game/spell_book_tabs.hpp"
#include "game/unit_combat.hpp"
#include "game/cast_event_gate.hpp"
#include "game/shapeshift_forms.hpp"
#include "game/spell_rank.hpp"
#include "addons/lua_api_helpers.hpp"
#include "addons/tooltip_setter_rules.hpp"
#include "addons/lua_api_registrations.hpp"
#include "game/cast_failure_error.hpp"
#include "game/packet_wait.hpp"
#include "game/cast_failure_names.hpp"
#include "game/protocol_constants.hpp"
#include "game/spell_classification.hpp"
#include "game/ground_target.hpp"
#include "game/spell_target_kind.hpp"
#include "game/pet_action.hpp"
#include "game/pvp_flags.hpp"
#include "game/spell_unit_target.hpp"
#include "game/world_pick.hpp"
#include "game/vehicle_mover.hpp"
#include "game/game_handler.hpp"
#include "game/game_utils.hpp"
#include "game/packet_parsers.hpp"
#include "game/entity.hpp"
#include "game/go_interaction_anim.hpp"
#include "game/transport_manager.hpp"
#include "game/spell_target_point.hpp"
#include "game/missile_trajectory.hpp"
#include "game/totem_bar.hpp"
#include "game/spell_description_eval.hpp"
#include "game/movement_handler.hpp"
#include "game/vehicle.hpp"
#include "rendering/renderer.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/spell_visual_system.hpp"
#include "rendering/item_missile.hpp"
#include "rendering/spell_missile.hpp"
#include "audio/audio_coordinator.hpp"
#include "core/app_clock.hpp"
#include "core/application.hpp"
#include "addons/addon_manager.hpp"
#include "addons/lua_engine.hpp"
#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "game/interface_text.hpp"
#include "game/unit_name_rules.hpp"
#include "network/world_socket.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "audio/ui_sound_manager.hpp"
#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <random>
#include <sstream>

namespace wowee {
namespace game {

namespace {

/// SKILL_RANK_UP with the skill and its new value put in: "%s"/"%1$s" takes
/// the name and "%d"/"%2$d" the value, as the localized strings write them.
std::string formatSkillRankUp(const std::string& format, const std::string& skill, uint32_t value) {
    std::string out;
    int nextArg = 1;
    for (size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%' || i + 1 >= format.size()) {
            out += format[i];
            continue;
        }
        size_t j = i + 1;
        int arg = 0;
        if (std::isdigit(static_cast<unsigned char>(format[j])) && j + 1 < format.size() && format[j + 1] == '$') {
            arg = format[j] - '0';
            j += 2;
        }
        if (j >= format.size()) { out += format[i]; continue; }
        const char conv = format[j];
        if (conv == 's' || conv == 'd') {
            if (arg == 0) arg = nextArg++;
            out += arg == 1 ? skill : std::to_string(value);
            i = j;
        } else if (conv == '%') {
            out += '%';
            i = j;
        } else {
            out += format[i];
        }
    }
    return out;
}

}  // namespace

namespace {
constexpr uint8_t kSpellFailedNotReady = 67;

/// 0x00700880: the unit a caster's missile collision passes over - for a
/// passenger 0x00748040, the root of its vehicle chain that 0x0074b160
/// hands down to each passenger's +0x58; else the caster. 0x006fcaa0 then
/// passes over that unit and whatever's chain has the same root, the player
/// sitting on a seat accessory too (T678).
uint64_t missileCollisionCaster(GameHandler& owner, uint64_t caster) {
    if (!owner.vehicleRoster().passenger(caster)) return caster;
    const auto& entities = owner.getEntityManager();
    const uint64_t root = owner.vehicleRoster().rootVehicle(
        caster, 0, [&entities](uint64_t g) { return entities.getEntity(g) != nullptr; });
    return root != 0 ? root : caster;
}

/// 0x006db1c0: the talent master a unit in sight (type mask 8), no further
/// from the player than its combat reach (+0xf0) plus 4 yards, in 3D.
bool talentMasterBeside(const EntityManager& em, uint64_t masterGuid, uint64_t playerGuid) {
    const auto master = masterGuid != 0 ? em.getEntity(masterGuid) : nullptr;
    const auto me = em.getEntity(playerGuid);
    if (!master || !master->isUnit() || !me) return false;
    const float reach = static_cast<const Unit&>(*master).getCombatReach() + 4.0f;
    const float dx = master->getX() - me->getX(), dy = master->getY() - me->getY(),
                dz = master->getZ() - me->getZ();
    return dx * dx + dy * dy + dz * dz <= reach * reach;
}

/// A spell's name as the learn and unlearn lines give it: "Name (Rank)", or
/// the name alone where Spell.dbc has no rank (0x00542030, 0x006e71d0).
std::string spellNameWithRank(const GameHandler& owner, uint32_t spellId) {
    const std::string& name = owner.getSpellName(spellId);
    const std::string& rank = owner.getSpellRank(spellId);
    return rank.empty() ? name : name + " (" + rank + ")";
}

/// The chat line a newly learned spell gets, as 0x00542030 picks it: nothing
/// for a spell hidden from the spell book (Attributes 0x80),
/// ERR_LEARN_RECIPE_S for a trade spell (0x20), ERR_LEARN_COMPANION_S with
/// the creature's name for a companion or mount (0x008009b0), and otherwise
/// ERR_LEARN_ABILITY_S (0x10) or ERR_LEARN_SPELL_S. Empty where the spell, or
/// a companion's creature, is not known - the original waits on the creature
/// query for that one and prints when it answers, which handleLearnedSpell
/// does as well.
std::string learnedSpellText(const GameHandler& owner, uint32_t spellId) {
    const auto attrs = owner.getSpellAttributes(spellId);
    const std::string& name = owner.getSpellName(spellId);
    if (!attrs || name.empty() || (*attrs & 0x80u) != 0) return {};
    if ((*attrs & 0x20u) != 0)
        return interfaceFormat("ERR_LEARN_RECIPE_S", "You have learned how to create a new item: %s.", {name});
    for (const bool mounts : {false, true}) {
        for (const Companion& c : owner.getCompanions(mounts)) {
            if (c.spellId != spellId) continue;
            const std::string creature = owner.getCachedCreatureName(c.creatureId);
            if (creature.empty()) return {};
            return interfaceFormat("ERR_LEARN_COMPANION_S", "You have added %s to your collection.", {creature});
        }
    }
    if ((*attrs & 0x10u) != 0)
        return interfaceFormat("ERR_LEARN_ABILITY_S", "You have learned a new ability: %s.",
                               {spellNameWithRank(owner, spellId)});
    return interfaceFormat("ERR_LEARN_SPELL_S", "You have learned a new spell: %s.",
                           {spellNameWithRank(owner, spellId)});
}

/// The SPELL_FAILED_* text for a result, unformatted, or the English this
/// client had where there is no interface. "" for a key 12340's GlobalStrings
/// lack (AUTOTRACK_INTERRUPTED, HUNGER_SATIATED, THIRST_SATIATED): 0x00808200
/// reads 0x007fcca0's key through 0x00819d40 and the line is then empty.
std::string spellFailedText(uint8_t result, int powerType) {
    const std::string key = cast_failure::spellFailedKey(result);
    const char* enUS = getSpellCastResultString(result, powerType);
    return interfaceGetText(key.c_str(), enUS ? enUS : "Unknown reason");
}

/// What 0x00807f10 and 0x00808200 read off the failed spell's row
/// (cast_failure::SpellRow); all zero for a spell this client has no row of.
cast_failure::SpellRow spellRowOf(const GameHandler& owner, uint32_t spellId) {
    cast_failure::SpellRow row;
    owner.loadSpellNameCache();
    const auto it = owner.spellNameCacheRef().find(spellId);
    if (it == owner.spellNameCacheRef().end()) return row;
    const auto& e = it->second;
    row.category = e.category;
    row.attributes = e.attr;
    row.targets = e.targetFlags;
    row.powerType = static_cast<int32_t>(e.powerType);
    // A PowerDisplay row by the id (0x0065c290): none for 0 or -1.
    if (e.powerDisplayId != 0 && e.powerDisplayId != 0xFFFFFFFFu) {
        auto* am = owner.services().assetManager;
        auto dbc = am ? am->loadDBCOptional("PowerDisplay.dbc") : nullptr;
        row.powerDisplay = dbc && dbc->findRecordById(e.powerDisplayId) >= 0;
    }
    return row;
}

/// A game error's words in English, for an interface without them.
const char* castFailureEnUS(std::string_view key) {
    struct Words { std::string_view key; const char* enUS; };
    static constexpr Words kWords[] = {
        {"ERR_SPELL_FAILED_ALREADY_AT_FULL_HEALTH", "You are already at full health."},
        {"ERR_SPELL_FAILED_ALREADY_AT_FULL_MANA", "You are already at full mana."},
        {"ERR_SPELL_FAILED_ALREADY_AT_FULL_POWER_S", "You are already at full %s."},
        {"ERR_GENERIC_NO_TARGET", "You have no target."},
        {"ERR_INVALID_ITEM_TARGET", "That item is not a valid target."},
        {"ERR_SPELL_FAILED_EQUIPPED_ITEM", "Must have the proper item equipped."},
        {"ERR_ITEM_COOLDOWN", "Item is not ready yet."},
        {"ERR_POTION_COOLDOWN", "You cannot drink any more yet."},
        {"ERR_FOOD_COOLDOWN", "You are too full to eat more now."},
        {"ERR_ABILITY_COOLDOWN", "Ability is not ready yet."},
        {"ERR_SPELL_COOLDOWN", "Spell is not ready yet."},
        {"ERR_SPELL_FAILED_NOTUNSHEATHED", "You have to be unsheathed to do that!"},
        {"ERR_SPELL_OUT_OF_RANGE", "Out of range."},
        {"ERR_PLAY_TIME_EXCEEDED", "Max play time exceeded"},
        {"ERR_BAD_ON_USE_ENCHANT", "This item already has an on use effect."},
        {"ERR_TOO_MANY_SOCKETS", "Too many sockets"},
        {"ERR_GENERIC_NO_VALID_TARGETS", "No valid targets."},
        {"ERR_MAX_SOCKETS", "This item already has the maximum number of sockets"},
    };
    for (const Words& w : kWords) {
        if (w.key == key) return w.enUS;
    }
    // ERR_SPELL_FAILED_S and the other "%s" ones; and ERR_INVALID_GLYPH_SLOT,
    // whose words this client does not carry - the SPELL_FAILED_ text stands
    // in for them.
    return "%s";
}

/// The ERR_ line a player's cast failure is shown through, as 0x00807f10
/// picks it (cast_failure::gameError). Most are ERR_SPELL_FAILED_S, which is
/// "%s" and shows the SPELL_FAILED_ text as it is; the others put that text
/// inside their own words or replace it. NO_POWER's is worded by
/// castFailureMessage, by the power.
struct CastFailureLine { const char* key; const char* enUS; };
CastFailureLine castFailureLine(const GameHandler& owner, uint32_t spellId, uint8_t result) {
    if (result == 0x55) return {"ERR_SPELL_FAILED_S", "%s"};
    // A string literal, so its view is terminated.
    const std::string_view key = cast_failure::gameError(result, spellRowOf(owner, spellId));
    return {key.data(), castFailureEnUS(key)};
}

/// The interface's name for a power, as 0x007fe4b0 lists them. Nothing is
/// answered past the seventh, which is the point of this one rather than the
/// empty string the combat log's copy hands back: the caller is naming the
/// power a cast wanted, and an answer here would be a line about MANA for a
/// spell that wanted a bar this client does not have.
const char* powerTokenKey(int powerType) {
    return (powerType >= 0 && powerType < 7) ? addons::kLuaPowerNames[powerType]
                                             : nullptr;
}

/// The line a player's failed cast shows on screen, as 0x00808200 words it:
/// the SPELL_FAILED_ text, with the name it takes put in for the results that
/// name something, inside the ERR_ line 0x00807f10 picks. Empty for a result
/// the original reports nothing for - SPELL_FAILED_DONT_REPORT, or a named
/// thing that is not known.
///
/// This used to be English throughout, and invented lines of its own for
/// fishing, bandages, aura states, crafting stations, tools and gathering;
/// the original shows the same SPELL_FAILED_ text for those as for anything
/// else.
std::string castFailureMessage(const GameHandler& owner, uint32_t spellId,
                               uint8_t result, int powerType, uint32_t miscArg = 0,
                               uint32_t miscArg2 = 0) {
    if (result == 0 || result == 0x1b) return {};  // SUCCESS, DONT_REPORT
    std::string text;
    owner.loadSpellNameCache();
    const auto row = owner.spellNameCacheRef().find(spellId);
    const auto* spell = row != owner.spellNameCacheRef().end() ? &row->second : nullptr;
    if (spell && cast_failure::hasPetText(spell->effectIds[0], spell->implicitTargetsA[0]))
        text = interfaceString((cast_failure::spellFailedKey(result) + "_PET").c_str(), "");
    if (text.empty()) text = spellFailedText(result, powerType);
    const auto table = [&owner](const char* file) -> std::shared_ptr<pipeline::DBCFile> {
        auto* am = owner.services().assetManager;
        return am ? am->loadDBCOptional(file) : nullptr;
    };
    auto fill = [&](const std::vector<std::string>& args) {
        text = chat_channels::luaFormat(text, args);
    };
    auto itemName = [&](uint32_t itemId) -> std::string {
        const auto* info = owner.getItemInfo(itemId);
        return (info && info->valid) ? info->name : std::string();
    };
    switch (result) {
        case 0x04: {  // ALREADY_AT_FULL_POWER: the power's own name
            const char* key = powerTokenKey(powerType);
            if (!key) return {};
            text = interfaceString(key, key);
            break;
        }
        case 0x55: {  // NO_POWER: ERR_OUT_OF_<power> alone (table 0x00a439c8)
            static constexpr const char* kOutOf[][2] = {
                {"ERR_OUT_OF_MANA", "Not enough mana"},   {"ERR_OUT_OF_RAGE", "Not enough rage"},
                {"ERR_OUT_OF_FOCUS", "Not enough focus"}, {"ERR_OUT_OF_ENERGY", "Not enough energy"},
                {"ERR_NOT_HAPPY_ENOUGH", nullptr},  // row 0x180, not in 12340's GlobalStrings: silent
                {"ERR_OUT_OF_RUNES", "Not enough runes"}, {"ERR_OUT_OF_RUNIC_POWER", "Not enough runic power"},
            };
            if (powerType == -2) return interfaceString("ERR_OUT_OF_HEALTH", "Not enough health");
            if (powerType >= 0 && powerType < 7)
                return interfaceString(kOutOf[powerType][0], kOutOf[powerType][1]);
            break;
        }
        case 0x65: {  // REQUIRES_AREA: the area's name, or the text as it is
            const std::string area = miscArg ? owner.getAreaName(miscArg) : std::string();
            if (!area.empty()) fill({area});
            break;
        }
        case kCastResultRequiresSpellFocus: {  // the focus object's name, or the text as it is
            const std::string& focus = owner.getSpellFocusName(miscArg);
            if (!focus.empty()) fill({focus});
            break;
        }
        case kCastResultTotemCategory: {  // the tool's name, or nothing at all
            const std::string& tool = owner.getTotemCategoryName(miscArg);
            if (tool.empty()) return {};
            fill({tool});
            break;
        }
        case kCastResultTotems:
        case 0x64: {  // TOTEMS, REAGENTS: the item's name, or nothing at all
            // REAGENTS with -2 - no free bag slot - is the game error 0 with
            // an empty argument (0x00808200: local_c = 0, then 0x005216f0):
            // ERR_INV_FULL's line. TOTEMS with -2 finds no item: not said.
            if (miscArg == cast_failure::kNoReagentNamed)
                return result == 0x64 ? interfaceString("ERR_INV_FULL", "Inventory is full.") : std::string();
            const std::string name = itemName(miscArg);
            if (name.empty()) return {};
            fill({name});
            break;
        }
        case 0x37: {  // NEED_MORE_ITEMS: how many of which item
            const std::string name = itemName(miscArg);
            if (name.empty()) return {};
            fill({std::to_string(miscArg2), name});
            break;
        }
        case 0x96: {  // MIN_SKILL: the skill line and the rank it wants
            std::string skill = owner.getSkillLineName(miscArg);
            if (skill.empty()) skill = "UNKNOWN";
            fill({skill, std::to_string(miscArg2)});
            break;
        }
        case 0xb5:  // FISHING_TOO_LOW: the rank it wants
            fill({std::to_string(miscArg)});
            break;
        case 0xac: {  // CUSTOM_ERROR: the interface's line for its id (0x007fef10), "" for an id it has none for
            const std::string key = "SPELL_FAILED_CUSTOM_ERROR_" + std::to_string(miscArg);
            text = interfaceGetText(key.c_str(), key.c_str());
            break;
        }
        case 0x1d: case 0x1e: case 0x1f: {  // EQUIPPED_ITEM_CLASS: the realm's, or of our own refusal the spell's
            const bool ours = miscArg == 0 && miscArg2 == 0 && spell && spell->equippedItemClass >= 0;
            const std::string name = cast_failure::itemClassName(
                table("ItemSubClassMask.dbc").get(), table("ItemSubClass.dbc").get(),
                ours ? static_cast<uint32_t>(spell->equippedItemClass) : miscArg,
                ours ? spell->equippedItemSubClassMask : miscArg2);
            if (!name.empty()) fill({name});
            break;
        }
        case 0x36: {  // NEED_EXOTIC_AMMO: a projectile's kind
            const std::string name =
                cast_failure::itemClassName<pipeline::DBCFile>(nullptr, table("ItemSubClass.dbc").get(), 6, 1u << (miscArg & 31u));
            if (!name.empty()) fill({name});
            break;
        }
        case 0x5e: {  // ONLY_SHAPESHIFT: the forms, or nothing at all
            const std::string names =
                spell ? cast_failure::formNames(table("SpellShapeshiftForm.dbc").get(), spell->stances) : std::string();
            if (names.empty()) return {};
            fill({names});
            break;
        }
        case 0x81:  // TOO_MANY_OF_ITEM: how many of which category, in a line of its own
            if (const auto limit = cast_failure::limitCategory(table("ItemLimitCategory.dbc").get(), miscArg))
                return interfaceFormat("ERR_ITEM_MAX_LIMIT_CATEGORY_COUNT_EXCEEDED_IS", "You can only carry %d %s",
                                       {std::to_string(limit->count), limit->name});
            break;
        case 0x93: {  // PREVENTED_BY_MECHANIC
            const std::string name = cast_failure::rowName(table("SpellMechanic.dbc").get(), miscArg);
            if (!name.empty()) fill({name});
            break;
        }
        default:
            break;
    }
    const CastFailureLine line = castFailureLine(owner, spellId, result);
    return chat_channels::luaFormat(interfaceString(line.key, line.enUS), {text});
}

} // namespace

CombatTextEntry::Type combatTextTypeFromSpellMissInfo(uint8_t missInfo) {
    switch (missInfo) {
        case SpellMissInfo::MISS:    return CombatTextEntry::MISS;
        case SpellMissInfo::DODGE:   return CombatTextEntry::DODGE;
        case SpellMissInfo::PARRY:   return CombatTextEntry::PARRY;
        case SpellMissInfo::BLOCK:   return CombatTextEntry::BLOCK;
        case SpellMissInfo::EVADE:   return CombatTextEntry::EVADE;
        case SpellMissInfo::IMMUNE:  return CombatTextEntry::IMMUNE;
        case SpellMissInfo::DEFLECT: return CombatTextEntry::DEFLECT;
        case SpellMissInfo::ABSORB:  return CombatTextEntry::ABSORB;
        case SpellMissInfo::RESIST:  return CombatTextEntry::RESIST;
        case SpellMissInfo::IMMUNE2: return CombatTextEntry::IMMUNE;
        case SpellMissInfo::REFLECT: return CombatTextEntry::REFLECT;
        default: return CombatTextEntry::MISS;
    }
}

// ---- Spell visual effect helpers ----

bool SpellHandler::resolveUnitPosition(uint64_t guid, glm::vec3& outPos) {
    auto* renderer = owner_.services().renderer;
    if (!renderer) return false;
    if (guid == owner_.getPlayerGuid()) {
        outPos = renderer->getCharacterPosition();
        return true;
    }
    auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity) return false;
    glm::vec3 canonical(entity->getX(), entity->getY(), entity->getZ());
    outPos = core::coords::canonicalToRender(canonical);
    // A unit with no model drawn here riding a seat - the Salvaged
    // Demolisher's mechanic seat, an InvisibleStalker - is where 12340 draws
    // its unseen model, on the seat up on the vehicle: its cast kits and its
    // missiles start there, not at the vehicle's foot (T678).
    if (owner_.resolveUnitRenderInstance(guid) == 0)
        if (const auto seated = owner_.resolveModellessSeat(guid)) outPos = *seated;
    return true;
}

std::optional<glm::vec3> SpellHandler::pointInObjectFrame(uint64_t guid, const glm::vec3& wirePoint) {
    // The object's world matrix (0x0074b430 -> vtable +0xc4): a transport the
    // manager runs through its own, any other object - a vehicle - by its
    // place and facing.
    if (TransportManager* transports = owner_.getTransportManager(); transports && transports->getTransport(guid))
        return transports->getPlayerWorldPosition(guid, transports->serverToTransportLocal(guid, wirePoint));
    if (const auto object = owner_.getEntityManager().getEntity(guid)) {
        return spell_target_point::inObjectFrame(glm::vec3(object->getX(), object->getY(), object->getZ()),
                                                 object->getOrientation(), wirePoint);
    }
    return std::nullopt;
}

glm::vec3 SpellHandler::targetPointInWorld(uint64_t frameGuid, float x, float y, float z) {
    return spell_target_point::worldPoint(frameGuid, glm::vec3(x, y, z),
                                          [this](uint64_t guid, const glm::vec3& wire) {
                                              return pointInObjectFrame(guid, wire);
                                          });
}

void SpellHandler::dropHeldMissile(uint64_t casterGuid, uint8_t castCount) {
    // 0x007fecc0 -> 0x0071bff0: a cast's end lets go of the missile model
    // its caster held for it.
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    const uint32_t instance = svs && casterGuid != 0 ? owner_.resolveUnitRenderInstance(casterGuid) : 0u;
    if (instance != 0) svs->dropHeldMissile(instance, castCount);
}

void SpellHandler::triggerCastVisual(uint32_t spellId, uint64_t casterGuid, uint32_t castTimeMs, uint8_t castCount) {
    LOG_INFO("SpellVisual: triggerCastVisual spellId=", spellId, " casterGuid=0x", std::hex, casterGuid, std::dec);
    auto* renderer = owner_.services().renderer;
    if (!renderer) { LOG_WARNING("SpellVisual: triggerCastVisual - no renderer"); return; }
    auto* svs = renderer->getSpellVisualSystem();
    if (!svs) { LOG_WARNING("SpellVisual: triggerCastVisual - no SpellVisualSystem"); return; }
    uint32_t visualId = owner_.getUnitSpellVisualId(casterGuid, spellId);
    if (visualId == 0) { LOG_WARNING("SpellVisual: triggerCastVisual - visualId=0 for spellId=", spellId); return; }
    glm::vec3 casterPos;
    if (!resolveUnitPosition(casterGuid, casterPos)) { LOG_DEBUG("SpellVisual: triggerCastVisual - cannot resolve caster position for guid=0x", std::hex, casterGuid, std::dec); return; }
    LOG_INFO("SpellVisual: triggerCastVisual visualId=", visualId, " pos=(", casterPos.x, ",", casterPos.y, ",", casterPos.z, ") castTimeMs=", castTimeMs);
    svs->playSpellVisualPrecast(visualId, casterPos, castTimeMs,
                                owner_.resolveUnitRenderInstance(casterGuid), spellId);
    // 0x007fa2e0: a visual with Flags 0x20 puts its missile in the caster's
    // hand until it flies (0x00722950).
    svs->holdMissile(visualId, owner_.resolveUnitRenderInstance(casterGuid), castCount);
}

void SpellHandler::triggerImpactVisual(uint32_t spellId, uint64_t targetGuid, uint64_t casterGuid) {
    LOG_INFO("SpellVisual: triggerImpactVisual spellId=", spellId, " targetGuid=0x", std::hex, targetGuid, std::dec);
    auto* renderer = owner_.services().renderer;
    if (!renderer) return;
    auto* svs = renderer->getSpellVisualSystem();
    if (!svs) return;
    uint32_t visualId = owner_.getUnitSpellVisualId(casterGuid, spellId);
    if (visualId == 0) { LOG_WARNING("SpellVisual: triggerImpactVisual - visualId=0 for spellId=", spellId); return; }
    glm::vec3 targetPos;
    if (!resolveUnitPosition(targetGuid, targetPos)) return;
    LOG_INFO("SpellVisual: triggerImpactVisual visualId=", visualId, " pos=(", targetPos.x, ",", targetPos.y, ",", targetPos.z, ")");
    // 0x00801f10: the CasterImpactKit on the caster, else the TargetImpactKit.
    svs->playSpellVisual(visualId, targetPos, /*useImpactKit=*/true,
                         owner_.resolveUnitRenderInstance(targetGuid), targetGuid == casterGuid, spellId);
}

// The visual with the caster's item for its missile, where the visual has no model of
// its own (item_missile.hpp): an arrow, a bullet, the weapon thrown.
uint32_t SpellHandler::withItemMissile(const SpellGoData& data, uint32_t visualId) {
    namespace im = rendering::item_missile;
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    auto* assets = owner_.services().assetManager;
    if (!svs || !assets || svs->findMissileVisual(visualId)) return visualId;
    const auto columns = svs->missileColumns(visualId);
    if (!columns) return visualId;
    const im::Source from = im::source(columns->model, columns->hasMissile, data.ammoDisplayId);
    GameHandler::HeldItemDisplay item{data.ammoDisplayId, data.ammoInventoryType};
    if (from == im::Source::MainHand) item = owner_.heldItemDisplay(data.casterUnit, 0);
    if (from == im::Source::OffHand) item = owner_.heldItemDisplay(data.casterUnit, 1);
    if (from == im::Source::Ranged) item = owner_.heldItemDisplay(data.casterUnit, 2);
    if (from == im::Source::None || item.displayId == 0) return visualId;
    auto displays = assets->loadDBCOptional("ItemDisplayInfo.dbc");
    const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo")
                                                        : nullptr;
    const int32_t row = displays ? displays->findRecordById(item.displayId) : -1;
    if (row < 0) return visualId;
    const auto text = [&](const char* column, uint32_t stock) {
        return displays->getString(static_cast<uint32_t>(row), layout ? (*layout)[column] : stock);
    };
    const im::Display display{text("LeftModel", 1), text("RightModel", 2), text("LeftModelTexture", 3),
                              text("RightModelTexture", 4)};
    return svs->itemMissileVisual(visualId, im::model(from, display, item.inventoryType));
}

// FUN_007fffb0 and FUN_00732ff0: a spell with a speed flies its visual's
// missile from the caster to each target it was cast at - hit or missed - or,
// cast at the ground, one to the point, from the source point when the cast
// names one too. The impact kit waits for the missile: on the target it flew
// to, or for a ground missile on everything it hit (FUN_00700c80 hands the
// hit list to it) and on the point itself (0x00700e20).
std::vector<uint64_t> SpellHandler::launchSpellMissiles(const SpellGoData& data, uint32_t visualId,
                                                       bool* flewToPlace) {
    namespace sm = rendering::spell_missile;
    using MissileEnd = rendering::SpellVisualSystem::MissileEnd;
    std::vector<uint64_t> carried;
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!svs) return carried;
    owner_.loadSpellNameCache();
    auto spellIt = owner_.spellNameCacheRef().find(data.spellId);
    const float speed = spellIt != owner_.spellNameCacheRef().end() ? spellIt->second.missileSpeed : 0.0f;
    if (!(speed > 0.0f)) return carried;
    visualId = withItemMissile(data, visualId);
    const auto* missile = svs->findMissileVisual(visualId);
    if (!missile) return carried;

    // ADJUST_MISSILE (cast flag 0x20000): every missile of the cast flies the
    // arc the packet's elevation and delay give it (0x00732ff0 copies them
    // onto the missile, 0x00700880 plans it).
    rendering::SpellVisualSystem::MissileTrajectory trajectoryData;
    const rendering::SpellVisualSystem::MissileTrajectory* trajectory = nullptr;
    if ((data.castFlags & 0x20000u) && data.hasMissileTrajectory) {
        trajectoryData.elevation = data.missileElevation;
        trajectoryData.flightSeconds = static_cast<float>(data.missileDelayMs) * 0.001f;
        trajectoryData.spellMissileId = spellIt->second.spellMissileId;
        // 0x00732ff0's flag 0x200000: a caster the client controls (+0xa30
        // 0x400), or the active mover on no transport. The unit its
        // collision passes over is the caster or the root of the vehicle
        // chain it sits in (0x00700880).
        const MovementHandler* movement = owner_.getMovementHandler();
        trajectoryData.clientControlled =
            (movement && movement->unitHasClientControl(data.casterUnit)) ||
            (data.casterUnit == owner_.activeMover() && owner_.movementInfoRef().transportGuid == 0);
        trajectoryData.collisionCaster = missileCollisionCaster(owner_, data.casterUnit);
        trajectory = &trajectoryData;
    }

    MissileEnd from;
    if (!resolveUnitPosition(data.casterUnit, from.position)) return carried;
    from.renderInstanceId = owner_.resolveUnitRenderInstance(data.casterUnit);
    auto unitEnd = [&](uint64_t guid, MissileEnd& end) {
        if (guid == 0 || !resolveUnitPosition(guid, end.position)) return false;
        end.renderInstanceId = owner_.resolveUnitRenderInstance(guid);
        return true;
    };

    const bool hasLocation =
        (data.targetFlags & (sm::kTargetFlagSourceLocation | sm::kTargetFlagDestLocation)) != 0;
    using MissedUnit = rendering::SpellVisualSystem::MissedUnit;
    // AttributesEx4 0x40000 (0x0080f4d7 -> 0x00800180): never a missile per
    // target. At a location the one missile flies to the point; otherwise it
    // goes to the first target and, carrying the list (flag 0x200), is
    // relaunched on each arrival to the next (0x00702a60). The list is the
    // hit targets then the missed ones, or the missed first with cast flag
    // 0x400; a missed one is flown to but takes no impact (0x006fefb0).
    // The list is of guids: a target the client cannot place now stays on
    // it and is looked for when the missile turns to it, passed over then
    // if it is still not there (0x007022d0 -> 0x00702a60). Every hit is the
    // missile's to play, landed on or passed over.
    // A missed one's miss reason is raised as UNIT_COMBAT when the missile
    // lands on it (0x00702fc0).
    const bool bouncy = (spellIt->second.attrEx4 & 0x40000u) != 0;
    if (bouncy && !hasLocation) {
        std::vector<rendering::SpellVisualSystem::BounceHop> hops;
        std::vector<uint64_t> hitsFlownTo;
        const auto addHop = [&](uint64_t guid, bool hit, uint32_t missReason) {
            if (guid == 0) return;
            MissileEnd end;
            unitEnd(guid, end);
            hops.push_back({guid, end, hit, missReason});
            if (hit) hitsFlownTo.push_back(guid);
        };
        const auto addHits = [&] {
            for (uint64_t guid : data.hitTargets) addHop(guid, true, 0);
        };
        const auto addMisses = [&] {
            for (const auto& miss : data.missTargets) addHop(miss.targetGuid, false, miss.missType);
        };
        if (data.castFlags & 0x400u) {
            addMisses();
            addHits();
        } else {
            addHits();
            addMisses();
        }
        if (svs->launchBouncingSpellMissile(visualId, speed, from, std::move(hops), trajectory, data.spellId,
                                            data.casterUnit, data.castCount))
            carried = std::move(hitsFlownTo);
        return carried;
    }
    // The wire's points (0x00732ff0): the one it flies to in the frame of
    // its transport guid; with both, the source is where it starts, taken
    // as a place in the world.
    const auto point = [](const glm::vec3& canonical) {
        return MissileEnd{0, core::coords::canonicalToRender(canonical)};
    };
    MissileEnd placeFrom = from;
    MissileEnd place;
    bool havePlace = false;
    if (data.hasDestLocation) {
        place = point(targetPointInWorld(data.destTransportGuid, data.destX, data.destY, data.destZ));
        if (data.hasSourceLocation)
            placeFrom = point(core::coords::serverToCanonical(glm::vec3(data.sourceX, data.sourceY, data.sourceZ)));
        havePlace = true;
    } else if (data.hasSourceLocation) {
        place = point(targetPointInWorld(data.sourceTransportGuid, data.sourceX, data.sourceY, data.sourceZ));
        havePlace = true;
    }
    // A bouncing spell cast at a place (0x00800180): its one missile flies
    // to the point carrying every target, hit ones with no reason and missed
    // ones with theirs. Landing (0x00700e20) with a reason list, it plays no
    // target's impact - only the point's - and raises each miss.
    if (bouncy) {
        if (!havePlace) return carried;
        std::vector<MissedUnit> misses;
        for (const auto& miss : data.missTargets) misses.push_back({miss.targetGuid, miss.missType});
        if (svs->launchSpellMissile(visualId, speed, placeFrom, place, {place}, trajectory, data.spellId,
                                    data.casterUnit, data.castCount, std::move(misses))) {
            carried = data.hitTargets;
            if (flewToPlace) *flewToPlace = true;
        }
        return carried;
    }
    // 0x0080e1b0 runs 0x007fffb0 once for the hit list and, when there are
    // misses, again for the miss list with their reasons; each run chooses
    // its own missiles by its own list's count.
    const auto targetingFor = [&](size_t count) {
        return sm::chooseTargeting(data.targetFlags, count, missile->flags);
    };
    // The hit run.
    switch (targetingFor(data.hitTargets.size())) {
    case sm::Targeting::EachTarget:
        for (uint64_t guid : data.hitTargets) {
            MissileEnd to;
            if (unitEnd(guid, to) && svs->launchSpellMissile(visualId, speed, from, to, {to}, trajectory,
                                                             data.spellId, data.casterUnit, data.castCount))
                carried.push_back(guid);
        }
        break;
    case sm::Targeting::Location: {
        if (!havePlace) break;
        std::vector<MissileEnd> impacts;
        for (uint64_t guid : data.hitTargets) {
            MissileEnd end;
            if (unitEnd(guid, end)) impacts.push_back(end);
        }
        // 0x00700e20: and at the point it flies to, whatever it hit.
        impacts.push_back(place);
        if (svs->launchSpellMissile(visualId, speed, placeFrom, place, std::move(impacts), trajectory, data.spellId,
                                    data.casterUnit, data.castCount)) {
            carried = data.hitTargets;
            if (flewToPlace) *flewToPlace = true;
        }
        break;
    }
    case sm::Targeting::None:
        break;
    }
    // The miss run: no impact on any of them; each missed unit's UNIT_COMBAT
    // when its missile lands on it (0x00702fc0), or, for a missile to the
    // place carrying the list with its reasons, when that one lands
    // (0x00700e20). That one still plays the point's impact where it lands
    // (0x00700e20's loop over the points, which no miss reason skips), so a
    // cast at a place with hits and misses plays it once for each missile.
    if (!data.missTargets.empty()) {
        switch (targetingFor(data.missTargets.size())) {
        case sm::Targeting::EachTarget:
            for (const auto& miss : data.missTargets) {
                MissileEnd to;
                if (unitEnd(miss.targetGuid, to))
                    svs->launchSpellMissile(visualId, speed, from, to, {}, trajectory, data.spellId,
                                            data.casterUnit, data.castCount, {{miss.targetGuid, miss.missType}},
                                            /*missesAtUnit=*/true);
            }
            break;
        case sm::Targeting::Location: {
            if (!havePlace) break;
            std::vector<MissedUnit> misses;
            for (const auto& miss : data.missTargets) misses.push_back({miss.targetGuid, miss.missType});
            svs->launchSpellMissile(visualId, speed, placeFrom, place, {place}, trajectory, data.spellId,
                                    data.casterUnit, data.castCount, std::move(misses));
            break;
        }
        case sm::Targeting::None:
            break;
        }
    }
    return carried;
}

void SpellHandler::rememberDestLocationCount(uint64_t caster, uint8_t counter) {
    const int64_t now = historyNowMs();
    // 0x0080e100 keeps it ten seconds.
    std::erase_if(destLocationCounts_, [now](const auto& e) { return e.second.expiresMs <= now; });
    destLocationCounts_[caster] = {counter, now + 10000};
}

void SpellHandler::handleNotifyDestLocSpellCast(network::Packet& packet) {
    NotifyDestLocSpellCastData d;
    if (!parseNotifyDestLocSpellCast(packet, d)) {
        packet.skipAll();
        return;
    }
    // 0x00810050: a caster's count no newer than the one kept is a cast
    // already played; a newer one is kept. A cast with no caster is played.
    if (d.caster != 0) {
        const auto it = destLocationCounts_.find(d.caster);
        if (it != destLocationCounts_.end() && it->second.expiresMs > historyNowMs() &&
            static_cast<int8_t>(d.counter - it->second.counter) < 1)
            return;
        rememberDestLocationCount(d.caster, d.counter);
    }
    const uint32_t visualId = owner_.getUnitSpellVisualId(d.caster, d.spellId);
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (visualId == 0 || !svs) return;
    const auto place = [](const float* p) {
        return core::coords::canonicalToRender(core::coords::serverToCanonical(glm::vec3(p[0], p[1], p[2])));
    };
    const glm::vec3 to = place(d.dest);
    // 0x008022d0: a visual with a missile and a spell with a speed fly the
    // missile from the source to the place - on an arc where the packet
    // gives a speed of its own, landing its delay from now - and the missile
    // carries the ImpactAreaKit there.
    loadSpellNameCache();
    const auto spellIt = owner_.spellNameCacheRef().find(d.spellId);
    const float speed = spellIt != owner_.spellNameCacheRef().end() ? spellIt->second.missileSpeed : 0.0f;
    bool flew = false;
    if (speed > 0.0f && svs->findMissileVisual(visualId)) {
        using SVS = rendering::SpellVisualSystem;
        SVS::MissileTrajectory trajectory;
        const bool onArc = d.speed > 0.0f;
        if (onArc) {
            trajectory.elevation = d.elevation;
            trajectory.castSpeed = d.speed;
            trajectory.flightSeconds = static_cast<float>(d.delayMs) * 0.001f;
            trajectory.spellMissileId = spellIt->second.spellMissileId;
        }
        // Aimed at the place alone (no target, +8 cleared), so no unit's
        // impact kit waits for it.
        flew = svs->launchSpellMissile(visualId, speed, SVS::MissileEnd{0, place(d.source)}, SVS::MissileEnd{0, to},
                                       {}, onArc ? &trajectory : nullptr, d.spellId, d.caster, d.castCount);
    }
    // The InstantAreaKit now; the ImpactAreaKit the delay from now where no
    // missile carries it.
    svs->playDestinationAreaKits(visualId, to, flew, d.spellId, d.casterObject, d.delayMs);
}

SpellHandler::SpellHandler(GameHandler& owner)
    : owner_(owner) {}

// What 0x0060bf60(token, count, record, event) raises each UNIT_SPELLCAST_*
// event with, "%s%s%s%d": the unit, the spell's name, its rank and the cast's
// count. The cast bar keeps UnitCastingInfo's castID - the same count - from
// START, and takes a STOP, FAILED or INTERRUPTED only with that number
// (castingbarframe.lua:94,123,145). This was the spell's id, so the bar of a
// cast that was interrupted filled up and flashed as if it had gone off.
std::vector<std::string> SpellHandler::spellcastArgs(const std::string& unitId, uint32_t spellId,
                                                     uint8_t castCount) const {
    return {unitId, owner_.getSpellName(spellId), owner_.getSpellRank(spellId), std::to_string(castCount)};
}

// Every packet that ends a cast raises its event through 0x007fecc0, which
// picks it by the reason byte rather than by which packet arrived - see
// cast_failure::castEvent - and follows it with the stop only where the count
// and the spell are the shown cast's own: a press refused SPELL_IN_PROGRESS
// has a count of its own and leaves the bar, a channel ends by its update.
bool SpellHandler::raiseCastEnd(uint64_t caster, uint8_t castCount, uint32_t spellId, uint8_t reason) {
    if (caster == 0) return false;
    loadSpellNameCache();
    if (owner_.spellNameCacheRef().find(spellId) == owner_.spellNameCacheRef().end()) return false;
    // Before WotLK a failure carries no count, and the running spell refused
    // for running is told from it by the reason alone.
    const bool counted = !isPreWotlk();
    const bool shown = (counted || reason != cast_check::kSpellInProgress) &&
                       (counted ? shownCasts_.isShown(caster, castCount, spellId)
                                : shownCasts_.of(caster) && spellId != 0 && shownCasts_.of(caster)->spell == spellId);
    const auto raise = [&](const std::string& event) {
        for (const auto& unitId : owner_.unitTokensForGuid(caster))
            owner_.fireAddonEvent(event, spellcastArgs(unitId, spellId, castCount));
    };
    raise(std::string(cast_failure::castEventName(cast_failure::castEvent(reason))));
    if (!shown) return false;
    // 0x00726200.
    shownCasts_.castEnded(caster);
    if (caster == owner_.getPlayerGuid()) {
        if (!castIsChannel_) {
            casting_ = false;
            currentCastSpellId_ = 0;
            castTimeRemaining_ = 0.0f;
            castTimeTotal_ = 0.0f;
        }
    } else {
        if (const auto it = unitCastStates_.find(caster); it != unitCastStates_.end() && !it->second.isChannel)
            unitCastStates_.erase(it);
        if (cast_failure::castEvent(reason) != cast_failure::CastEvent::Succeeded) noteUnitCastEnd(caster, false);
    }
    raise("UNIT_SPELLCAST_STOP");
    return true;
}

// 0x00734fd0, after the target and focus are let go (0x00524350): the cast
// the unit shows (+0xa60, its count +0xa5c) is cleared and says
// UNIT_SPELLCAST_STOP with that count; a channel in its UNIT_CHANNEL_SPELL
// field says UNIT_SPELLCAST_CHANNEL_STOP with 0. Each only for a spell the
// client knows (0x004cfd20). WoWee dropped the state without a word, or -
// out of range - kept it till its time ran out, so an arena or party frame's
// bar stayed up for a unit no longer there.
void SpellHandler::unitLeftWorld(uint64_t guid) {
    if (guid == 0 || guid == owner_.getPlayerGuid()) return;
    uint8_t castCount = 0;
    uint32_t castSpell = 0;
    if (const auto* cast = shownCasts_.of(guid)) {
        castCount = cast->count;
        castSpell = cast->spell;
    }
    uint32_t channelSpell = 0;
    if (const auto unit = owner_.getEntityManager().getEntity(guid)) {
        if (const uint16_t ch = fieldIndex(UF::UNIT_CHANNEL_SPELL); ch != 0xFFFF) channelSpell = unit->getField(ch);
    }
    removeUnitCastState(guid);
    loadSpellNameCache();
    const auto known = [&](uint32_t spell) {
        return spell != 0 && owner_.spellNameCacheRef().find(spell) != owner_.spellNameCacheRef().end();
    };
    const auto raise = [&](const char* event, uint32_t spell, uint8_t count) {
        for (const auto& unitId : owner_.unitTokensForGuid(guid))
            owner_.fireAddonEvent(event, spellcastArgs(unitId, spell, count));
    };
    if (known(castSpell)) raise("UNIT_SPELLCAST_STOP", castSpell, castCount);
    if (known(channelSpell)) raise("UNIT_SPELLCAST_CHANNEL_STOP", channelSpell, 0);
}

bool SpellHandler::hasOwnCast() const {
    if (casting_ && !castIsChannel_) return true;
    const auto* sent = owner_.castVisuals().state(owner_.getPlayerGuid());
    return sent && sent->spellId != 0;
}

void SpellHandler::endOwnCast(uint8_t castCount, uint32_t spellId, uint8_t reason) {
    // 0x00806200: the server is told of a cast with a cast time or on the
    // next swing (Attributes 0x404); the cast ends (0x007fecc0, 0x008054f0).
    const uint64_t me = owner_.getPlayerGuid();
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const auto player = owner_.getEntityManager().getEntity(me);
    const bool told = (casting_ && !castIsChannel_ && currentCastSpellId_ == spellId) ||
                      (it != owner_.spellNameCacheRef().end() && (it->second.attr & 0x404u) != 0) ||
                      (player && castTimeMs(spellId, *player) > 0);
    if (told && owner_.getState() == WorldState::IN_WORLD && owner_.getSocket())
        owner_.getSocket()->send(CancelCastPacket::build(spellId, castCount, !isPreWotlk()));
    forgetPendingSwing(spellId);
    owner_.castVisualEnded(me, castCount, spellId);
    castEnded(me, castCount, spellId);
    dropHeldMissile(me, castCount);
    raiseCastEnd(me, castCount, spellId, reason);
    pendingCastEnded(castCount);
}

void SpellHandler::cancelCastsOnMove() {
    if (casting_ && castIsChannel_) return;
    loadSpellNameCache();
    const auto breaks = [&](uint32_t spellId) {
        const auto it = owner_.spellNameCacheRef().find(spellId);
        return it != owner_.spellNameCacheRef().end() && (it->second.interruptFlags & 0x1u) != 0;
    };
    if (casting_ ? breaks(currentCastSpellId_) : hasOwnCast() &&
                   breaks(owner_.castVisuals().state(owner_.getPlayerGuid())->spellId))
        cancelCast(kCancelInterrupted);
}

const std::string* SpellHandler::ownPetName(uint64_t guid) const {
    if (const auto it = petNames_.find(guid); it != petNames_.end()) return &it->second;
    // 0x0072a000 (00720000.c:7791-7806): UNIT_FIELD_PETNUMBER set, the name is
    // the pet name cache's by that number (0x0067ea30) while the record's
    // timestamp (+0x58) is the unit's UNIT_FIELD_PET_NAME_TIMESTAMP.
    const auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity) return nullptr;
    const uint16_t numberAt = fieldIndex(UF::UNIT_FIELD_PETNUMBER);
    const uint16_t stampAt = fieldIndex(UF::UNIT_FIELD_PET_NAME_TIMESTAMP);
    if (numberAt == 0xFFFF || stampAt == 0xFFFF) return nullptr;
    const uint32_t number = entity->getField(numberAt);
    if (number == 0) return nullptr;
    const PetNameRecord* rec = petNameByNumber(number);
    return rec && rec->stamp == entity->getField(stampAt) ? &rec->name : nullptr;
}

bool SpellHandler::petNumberName(uint64_t guid, const std::string*& name) {
    name = nullptr;
    const auto entity = owner_.getEntityManager().getEntity(guid);
    // A player (type mask 0x10) is named by the name cache, not here.
    if (!entity || entity->getType() != ObjectType::UNIT) return false;
    const uint16_t numberAt = fieldIndex(UF::UNIT_FIELD_PETNUMBER);
    const uint16_t stampAt = fieldIndex(UF::UNIT_FIELD_PET_NAME_TIMESTAMP);
    if (numberAt == 0xFFFF || stampAt == 0xFFFF) return false;
    const uint32_t number = entity->getField(numberAt);
    if (number == 0) return false;
    const uint32_t stamp = entity->getField(stampAt);
    if (const PetNameRecord* rec = petNameByNumber(number)) {
        if (rec->stamp == stamp) {
            name = &rec->name;
            return true;
        }
        // 0x0074f400 / 0x0067a940: a record of another timestamp is dropped
        // and asked for again.
        dropPetNameByNumber(number);
    }
    // An answer with no name for this timestamp is not asked again at every
    // call of the getter.
    if (const auto it = petNamesUnanswered_.find(number); it != petNamesUnanswered_.end() && it->second == stamp)
        return true;
    requestPetName(guid, number);
    return true;
}

void SpellHandler::requestPetName(uint64_t petGuid, uint32_t petNumber) {
    if (petGuid == 0 || !owner_.getSocket()) return;
    if (owner_.getState() != WorldState::IN_WORLD) return;
    if (petNumber != 0) pendingPetNumbers_[petGuid] = petNumber;
    // One that is out already is waited for with it (0x0067ea30).
    for (const auto& [key, guid] : pendingPetNameQueries_)
        if (guid == petGuid) return;
    const uint32_t key = nextPetNameQueryKey_++;
    pendingPetNameQueries_[key] = petGuid;
    sendPetNameQuery(key, petGuid);
}

void SpellHandler::askPetNamesAgain() {
    if (!owner_.isInWorld()) return;
    for (const auto& [key, guid] : pendingPetNameQueries_) sendPetNameQuery(key, guid);
}

void SpellHandler::sendPetNameQuery(uint32_t key, uint64_t petGuid) {
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_NAME_QUERY));
    pkt.writeUInt32(key);
    pkt.writeUInt64(petGuid);
    owner_.getSocket()->send(pkt);
}

void SpellHandler::registerOpcodes(DispatchTable& table) {
    // The reply, which was read to the end and thrown away - a skip handler
    // for a message nothing had asked for, since nothing sent the request.
    //
    // Shape from AzerothCore's SendPetNameQuery: the key back, the name, and
    // the timestamp the name was set. A pet it could not find answers a zero
    // byte where the name would be, which is the empty string and means "keep
    // what you have" rather than "the pet has no name".
    table[Opcode::SMSG_PET_NAME_QUERY_RESPONSE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
        const uint32_t key = packet.readUInt32();
        const std::string name = packet.readString();
        const uint32_t stamp = packet.hasRemaining(4) ? packet.readUInt32() : 0u;
        packet.skipAll();

        auto it = pendingPetNameQueries_.find(key);
        if (it == pendingPetNameQueries_.end()) return;
        const uint64_t guid = it->second;
        pendingPetNameQueries_.erase(it);
        auto entity = owner_.getEntityManager().getEntity(guid);
        auto unit = std::dynamic_pointer_cast<Unit>(entity);
        // The number the answer is kept under (0x0067ea30's cache): the
        // unit's pet number, else the one it was asked with, else a pet
        // guid's own.
        uint32_t number = 0;
        if (const auto asked = pendingPetNumbers_.find(guid); asked != pendingPetNumbers_.end()) {
            number = asked->second;
            pendingPetNumbers_.erase(asked);
        }
        if (unit) {
            if (const uint16_t at = fieldIndex(UF::UNIT_FIELD_PETNUMBER); at != 0xFFFF && unit->getField(at) != 0)
                number = unit->getField(at);
        }
        if (number == 0 && (static_cast<uint32_t>(guid >> 32) & 0xF0F00000u) == 0xF0400000u)
            number = static_cast<uint32_t>(guid >> 24) & 0xFFFFFFu;
        if (number != 0 && !name.empty()) petNamesByNumber_[number] = PetNameRecord{name, stamp};
        if (number != 0) {
            if (!name.empty()) {
                petNamesUnanswered_.erase(number);
            } else {
                const uint16_t stampAt = fieldIndex(UF::UNIT_FIELD_PET_NAME_TIMESTAMP);
                petNamesUnanswered_[number] = unit && stampAt != 0xFFFF ? unit->getField(stampAt) : stamp;
            }
        }
        if (number != 0) owner_.combatLogFeed().petNameAnswered(number, name, !name.empty());
        if (name.empty()) return;
        // Only a unit with a pet number is called by the pet's name
        // (00720000.c ~7791-7812: UNIT_FIELD_PETNUMBER 0 takes the creature
        // cache's, localised); an enslaved or charmed creature keeps its own,
        // now and when it is seen again - the realm's answer is its
        // template's English name (T345).
        if (unit) {
            if (const uint16_t number = fieldIndex(UF::UNIT_FIELD_PETNUMBER);
                number == 0xFFFF || unit->getField(number) == 0) return;
        }
        petNames_[guid] = name;
        if (!unit) return;
        unit->setName(name);
        LOG_INFO("Pet name: 0x", std::hex, guid, std::dec, " is '", name, "'");
        // Its tooltip filled again and UNIT_NAME_UPDATE for every token the
        // unit has (0x00728ca0 -> 0x00512b00 -> 0x00512ab0, 0x0060bf10),
        // whoever's pet it is: a chair that became the player's kept its old
        // name on the target frame. A totem's slot is redrawn with the name
        // (0x005139b0). No PET_UI_UPDATE: that is the pet number's watcher's
        // alone (0x0072cff0).
        owner_.announceUnitName(guid);
        for (int slot = 0; slot < GameHandler::NUM_TOTEM_SLOTS; ++slot) {
            if (owner_.getTotemSlot(slot).guid == guid)
                owner_.fireAddonEvent("PLAYER_TOTEM_UPDATE", {std::to_string(slot + 1)});
        }
    };

    table[Opcode::SMSG_INITIAL_SPELLS] = [this](network::Packet& packet) { handleInitialSpells(packet); };
    table[Opcode::SMSG_CAST_FAILED] = [this](network::Packet& packet) { handleCastFailed(packet); };
    table[Opcode::SMSG_SPELL_START] = [this](network::Packet& packet) { handleSpellStart(packet); };
    table[Opcode::SMSG_SPELL_GO] = [this](network::Packet& packet) { handleSpellGo(packet); };
    table[Opcode::SMSG_NOTIFY_DEST_LOC_SPELL_CAST] = [this](network::Packet& packet) {
        handleNotifyDestLocSpellCast(packet);
    };
    // 0x008005a0: the missiles of a cast stop at a point.
    table[Opcode::SMSG_SET_PROJECTILE_POSITION] = [this](network::Packet& packet) {
        ProjectilePositionData d;
        if (!parseProjectilePosition(packet, d)) {
            packet.skipAll();
            return;
        }
        auto* renderer = owner_.services().renderer;
        if (auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr)
            svs->setProjectilePosition(d.caster, d.castCount,
                                       core::coords::canonicalToRender(
                                           core::coords::serverToCanonical(glm::vec3(d.x, d.y, d.z))));
    };
    table[Opcode::SMSG_SPELL_UPDATE_CHAIN_TARGETS] = [this](network::Packet& packet) {
        handleSpellUpdateChainTargets(packet);
    };
    table[Opcode::SMSG_SPELL_COOLDOWN] = [this](network::Packet& packet) { handleSpellCooldown(packet); };
    table[Opcode::SMSG_COOLDOWN_EVENT] = [this](network::Packet& packet) { handleCooldownEvent(packet); };
    table[Opcode::SMSG_RESET_RANGED_COMBAT_TIMER] = [this](network::Packet& packet) {
        handleResetRangedCombatTimer(packet);
    };
    table[Opcode::SMSG_AURA_UPDATE] = [this](network::Packet& packet) {
        handleAuraUpdate(packet, false);
    };
    table[Opcode::SMSG_AURA_UPDATE_ALL] = [this](network::Packet& packet) {
        handleAuraUpdate(packet, true);
    };
    table[Opcode::SMSG_LEARNED_SPELL] = [this](network::Packet& packet) { handleLearnedSpell(packet); };
    table[Opcode::SMSG_SUPERCEDED_SPELL] = [this](network::Packet& packet) { handleSupercededSpell(packet); };
    table[Opcode::SMSG_REMOVED_SPELL] = [this](network::Packet& packet) { handleRemovedSpell(packet); };
    table[Opcode::SMSG_SEND_UNLEARN_SPELLS] = [this](network::Packet& packet) { handleUnlearnSpells(packet); };
    table[Opcode::SMSG_TALENTS_INFO] = [this](network::Packet& packet) { handleTalentsInfo(packet); };
    // Server asks the player to confirm a talent reset (guid + gold cost).
    // Must be handled here: this handler owns the pending-wipe state that the
    // confirm dialog reads.
    table[Opcode::MSG_TALENT_WIPE_CONFIRM] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(12)) { packet.skipAll(); return; }
        const uint64_t npcGuid = packet.readUInt64();
        const uint32_t cost    = packet.readUInt32();
        // No trainer is the server's refusal (0x006e2e90, MSG_TALENT_WIPE_CONFIRM):
        // ERR_TALENT_WIPE_ERROR, and no confirmation asked.
        if (npcGuid == 0) {
            owner_.playGameErrorSound("ERR_TALENT_WIPE_ERROR");
            owner_.addUIError(interfaceString("ERR_TALENT_WIPE_ERROR",
                                              "There was an error removing your talents."));
            return;
        }
        // Then nothing at all unless that trainer stands beside the player
        // (0x006db1c0).
        if (!talentMasterBeside(owner_.getEntityManager(), npcGuid, owner_.getPlayerGuid())) {
            LOG_INFO("MSG_TALENT_WIPE_CONFIRM: npc=0x", std::hex, npcGuid, std::dec, " not beside the player");
            return;
        }
        talentWipeNpcGuid_ = npcGuid;
        talentWipeCost_    = cost;
        talentWipePending_ = true;
        LOG_INFO("MSG_TALENT_WIPE_CONFIRM: npc=0x", std::hex, talentWipeNpcGuid_, std::dec,
                 " cost=", talentWipeCost_);
        owner_.fireAddonEvent("CONFIRM_TALENT_WIPE", {std::to_string(talentWipeCost_)});
    };
    // SMSG_PET_UNLEARN_CONFIRM: uint64 petGuid + uint32 cost (copper). Handled
    // here for the same reason - this handler owns the pending-unlearn state.
    // The other pet opcodes have different formats and must NOT set unlearn state.
    table[Opcode::SMSG_PET_UNLEARN_CONFIRM] = [this](network::Packet& packet) {
        // 12340 registers no handler for 0x2f1 (none of 0x006b0b80's opcodes,
        // no switch case): the packet asks nothing there.
        if (isActiveExpansion("wotlk")) {
            packet.skipAll();
            return;
        }
        if (packet.hasRemaining(12)) {
            packet.readUInt64();   // the pet's guid; the cost is what is asked for
            petUnlearnCost_ = packet.readUInt32();
            petUnlearnPending_ = true;
        }
        packet.skipAll();
    };
    table[Opcode::SMSG_ACHIEVEMENT_EARNED] = [this](network::Packet& packet) {
        handleAchievementEarned(packet);
    };
    // SMSG_EQUIPMENT_SET_LIST - owned by InventoryHandler::registerOpcodes

    // ---- Cast result / spell visuals / cooldowns / modifiers ----
    // Not a packet that arrives at all, in any expansion shipped here: no
    // Data/expansions/opcodes.json names SMSG_CAST_RESULT, and the alias
    // (Data/opcodes/aliases.json, baked into opcode_aliases_generated.inc)
    // resolves the *other* way - an expansion json that spelled the packet
    // CAST_RESULT would be read as SMSG_CAST_FAILED and go to
    // handleCastFailed above.  So the logical opcode has no wire value,
    // fromWire never answers it, and handleCastResult below is never called.
    // Its two spellcast events are therefore not the ones the player's failed
    // cast raises; they are left in place until that handler goes.
    table[Opcode::SMSG_CAST_RESULT] = [this](network::Packet& p) { handleCastResult(p); };
    table[Opcode::SMSG_SPELL_FAILED_OTHER] = [this](network::Packet& p) { handleSpellFailedOther(p); };
    table[Opcode::SMSG_CLEAR_COOLDOWN] = [this](network::Packet& p) { handleClearCooldown(p); };
    table[Opcode::SMSG_MODIFY_COOLDOWN] = [this](network::Packet& p) { handleModifyCooldown(p); };
    // 0x00804110: the player's history, or the pet's, emptied (0x00802a50).
    // A guid that is neither is answered without a word: the client returns
    // before 0x0053bac0, so nothing redraws at all.
    table[Opcode::SMSG_COOLDOWN_CHEAT] = [this](network::Packet& p) {
        if (!p.hasRemaining(8)) return;
        const uint64_t guid = p.readUInt64();
        const bool forPlayer = guid == owner_.getPlayerGuid();
        const bool forPet = !forPlayer && guid != 0 && guid == owner_.getPetGuid();
        if (forPlayer) playerHistory_.clear();
        else if (forPet) petHistory_.clear();
        if (forPlayer || forPet) cooldownHistoryChanged(forPet);
    };
    table[Opcode::SMSG_PLAY_SPELL_VISUAL] = [this](network::Packet& p) { handlePlaySpellVisual(p); };
    table[Opcode::SMSG_SET_FLAT_SPELL_MODIFIER] = [this](network::Packet& p) { handleSpellModifier(p, true); };
    table[Opcode::SMSG_SET_PCT_SPELL_MODIFIER]  = [this](network::Packet& p) { handleSpellModifier(p, false); };
    table[Opcode::SMSG_SPELL_DELAYED] = [this](network::Packet& p) { handleSpellDelayed(p); };

    // ---- Spell log / aura / dispel / totem / channel handlers ----
    table[Opcode::SMSG_SPELLLOGMISS] = [this](network::Packet& p) { handleSpellLogMiss(p); };
    table[Opcode::SMSG_SPELL_FAILURE] = [this](network::Packet& p) { handleSpellFailure(p); };
    table[Opcode::SMSG_ITEM_COOLDOWN] = [this](network::Packet& p) { handleItemCooldown(p); };
    table[Opcode::SMSG_DISPEL_FAILED] = [this](network::Packet& p) { handleDispelFailed(p); };
    table[Opcode::SMSG_TOTEM_CREATED] = [this](network::Packet& p) { handleTotemCreated(p); };
    table[Opcode::SMSG_PERIODICAURALOG] = [this](network::Packet& p) { handlePeriodicAuraLog(p); };
    table[Opcode::SMSG_SPELLENERGIZELOG] = [this](network::Packet& p) { handleSpellEnergizeLog(p); };
    table[Opcode::SMSG_INIT_EXTRA_AURA_INFO_OBSOLETE] = [this](network::Packet& p) { handleExtraAuraInfo(p, true); };
    table[Opcode::SMSG_SET_EXTRA_AURA_INFO_OBSOLETE] = [this](network::Packet& p) { handleExtraAuraInfo(p, false); };
    table[Opcode::SMSG_SET_EXTRA_AURA_INFO_NEED_UPDATE] = [this](network::Packet& p) { handleExtraAuraInfo(p, false); };
    table[Opcode::SMSG_SET_EXTRA_AURA_INFO_NEED_UPDATE_OBSOLETE] = [this](network::Packet& p) { handleExtraAuraInfo(p, false); };
    table[Opcode::SMSG_SPELLDISPELLOG] = [this](network::Packet& p) { handleSpellDispelLog(p); };
    table[Opcode::SMSG_SPELLSTEALLOG] = [this](network::Packet& p) { handleSpellStealLog(p); };
    table[Opcode::SMSG_SPELLBREAKLOG] = [this](network::Packet& p) { handleSpellBreakLog(p); };
    table[Opcode::SMSG_SPELL_CHANCE_PROC_LOG] = [this](network::Packet& p) { handleSpellChanceProcLog(p); };
    table[Opcode::SMSG_SPELLINSTAKILLLOG] = [this](network::Packet& p) { handleSpellInstaKillLog(p); };
    table[Opcode::SMSG_SPELLLOGEXECUTE] = [this](network::Packet& p) { handleSpellLogExecute(p); };
    table[Opcode::SMSG_CLEAR_EXTRA_AURA_INFO] = [this](network::Packet& p) { handleClearExtraAuraInfo(p); };
    table[Opcode::SMSG_CLEAR_EXTRA_AURA_INFO_OBSOLETE] = [this](network::Packet& p) { handleClearExtraAuraInfo(p); };
    table[Opcode::SMSG_ITEM_ENCHANT_TIME_UPDATE] = [this](network::Packet& p) { handleItemEnchantTimeUpdate(p); };
    table[Opcode::SMSG_RESUME_CAST_BAR] = [this](network::Packet& p) { handleResumeCastBar(p); };
    table[Opcode::MSG_CHANNEL_START] = [this](network::Packet& p) { handleChannelStart(p); };
    table[Opcode::MSG_CHANNEL_UPDATE] = [this](network::Packet& p) { handleChannelUpdate(p); };
}

// ============================================================
// Public API
// ============================================================

bool SpellHandler::isTargetCasting() const {
    return getUnitCastState(owner_.getTargetGuid()) != nullptr;
}

uint32_t SpellHandler::getTargetCastSpellId() const {
    auto* s = getUnitCastState(owner_.getTargetGuid());
    return s ? s->spellId : 0;
}

float SpellHandler::getTargetCastProgress() const {
    auto* s = getUnitCastState(owner_.getTargetGuid());
    return (s && s->timeTotal > 0.0f)
        ? (s->timeTotal - s->timeRemaining) / s->timeTotal : 0.0f;
}

float SpellHandler::getTargetCastTimeRemaining() const {
    auto* s = getUnitCastState(owner_.getTargetGuid());
    return s ? s->timeRemaining : 0.0f;
}

bool SpellHandler::isTargetCastInterruptible() const {
    return !castNotInterruptible(owner_.getTargetGuid());
}

namespace {
/// 0x0053b480 for a cast the cursor holds or lets go (the player's when no
/// caster is named), with the count the held cast was made with
/// (0x00805010(1) at 0x0080cce0).
void sayHeldCastChanged(SpellHandler& h, uint64_t player, uint64_t caster, uint8_t castCount) {
    h.sayCurrentCastChanged(caster != 0 ? caster : player, castCount);
}
}  // namespace

bool SpellHandler::armGroundTarget(uint32_t spellId, uint64_t caster) {
    // A spell that wants a place on the ground (Spell.dbc Targets 0x20/0x40,
    // 0x0080c790) is not sent: the cursor holds it until the world is
    // clicked (0x0080c340) or it is put down (SpellStopTargeting). A second
    // such spell replaces the first.
    if (spellId == 0) return false;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    const uint32_t required =
        requiredTargetsOf(it->second.targetFlags, it->second.implicitTargetsA[0], it->second.spellMissileId);
    if (!ground_target::wantsLocation(required)) return false;
    if (owner_.isAwaitingItemTarget()) owner_.cancelItemTargeting();
    owner_.cancelGlyphTargeting();
    unitTarget_ = UnitTarget{};
    groundTarget_ = GroundTarget{};
    groundTarget_.spellId = spellId;
    groundTarget_.caster = caster;
    groundTarget_.required = required &
        (ground_target::kTargetFlagSourceLocation | ground_target::kTargetFlagDestLocation);
    // 0x0080cce0 makes the cast with its count (0x00805010(1)) before the
    // cursor takes it.
    groundTarget_.castCount = nextCastCount();
    // The first effect that summons a game object shows its
    // model at the place (0x0080cce0).
    for (int k = 0; k < 3; ++k) {
        if (!ground_target::summonsObject(it->second.effectIds[k])) continue;
        groundTarget_.objectEntry = it->second.effectMiscValues[k];
        groundTarget_.objectFixedFacing = it->second.effectIds[k] == ground_target::kEffectObjectFixedFacing;
        if (groundTarget_.objectEntry != 0) owner_.queryGameObjectInfo(groundTarget_.objectEntry, 0);
        break;
    }
    LOG_INFO("Ground targeting: spell ", spellId, " waits for a place (targets 0x",
             std::hex, it->second.targetFlags, std::dec, ")");
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CURSOR_UPDATE", {});
    // 0x0080cce0 -> 0x0080c6f0: the cursor takes the held cast (0x00616800,
    // CURSOR_UPDATE), then the bars' state is redrawn (0x0053b480).
    sayHeldCastChanged(*this, owner_.getPlayerGuid(), caster, groundTarget_.castCount);
    return true;
}

namespace {

uint64_t entityGuidField(const Entity& e, UF low) {
    const uint16_t idx = fieldIndex(low);
    if (idx == 0xFFFF) return 0;
    return e.getField(idx) | (static_cast<uint64_t>(e.getField(static_cast<uint16_t>(idx + 1))) << 32);
}

/// Spell.dbc as 0x00739650 reads it (cast_check::Spell).
cast_check::Spell checkSpellOf(const GameHandler::SpellNameEntry& e) {
    cast_check::Spell s;
    s.attr = e.attr;
    s.attrEx = e.attrEx;
    s.attrEx2 = e.attrEx2;
    s.attrEx3 = e.attrEx3;
    s.attrEx4 = e.attrEx4;
    s.attrEx5 = e.attrEx5;
    s.attrEx6 = e.attrEx6;
    s.attrEx7 = e.attrEx7;
    s.dispel = e.dispelType;
    s.mechanic = e.mechanic;
    s.schoolMask = e.schoolMask;
    for (int w = 0; w < 2; ++w) {
        s.stances[w] = e.stances[w];
        s.stancesNot[w] = e.stancesNot[w];
    }
    s.targets = e.targetFlags;
    s.casterAuraState = e.casterAuraState;
    s.casterAuraStateNot = e.casterAuraStateNot;
    s.casterAuraSpell = e.casterAuraSpell;
    s.excludeCasterAuraSpell = e.excludeCasterAuraSpell;
    s.recoveryTime = static_cast<int32_t>(e.recoveryMs);
    s.categoryRecoveryTime = static_cast<int32_t>(e.categoryRecoveryMs);
    s.interruptFlags = e.interruptFlags;
    s.auraInterruptFlags = e.auraInterruptFlags;
    s.channelInterruptFlags = e.channelInterruptFlags;
    for (int k = 0; k < 3; ++k) {
        s.effect[k] = e.effectIds[k];
        s.effectMechanic[k] = e.effectMechanic[k];
        s.implicitA[k] = e.implicitTargetsA[k];
        s.implicitB[k] = e.implicitTargetsB[k];
        s.aura[k] = e.effectAuraIds[k];
        s.misc[k] = e.effectMiscValues[k];
        s.trigger[k] = e.effectTriggerSpell[k];
    }
    s.preventionType = e.preventionType;
    s.minFactionId = e.minFactionId;
    s.minReputation = e.minReputation;
    s.areaGroupId = e.areaGroupId;
    return s;
}

uint32_t entityField(const Entity& e, UF f) {
    const uint16_t idx = fieldIndex(f);
    return idx != 0xFFFF ? e.getField(idx) : 0u;
}

/// UNIT_MOD_CAST_SPEED (+0x128) as a factor; 1 where none was sent.
float castSpeedOf(const Entity& e) {
    const uint32_t raw = entityField(e, UF::UNIT_MOD_CAST_SPEED);
    return raw != 0 ? std::bit_cast<float>(raw) : 1.0f;
}

/// 0x00718b70: the player behind a unit - itself, else its charmer (else
/// creator), else that one's.
std::shared_ptr<Entity> controllingPlayer(GameHandler& gh, const std::shared_ptr<Entity>& e) {
    const auto up = [](const Entity& x) {
        const uint64_t c = entityGuidField(x, UF::UNIT_FIELD_CHARMEDBY);
        return c != 0 ? c : entityGuidField(x, UF::UNIT_FIELD_CREATEDBY);
    };
    std::shared_ptr<Entity> u = e;
    if (const uint64_t g = up(*e); g != 0) u = gh.getEntityManager().getEntity(g);
    if (!u) return nullptr;
    if (u->getType() == ObjectType::PLAYER) return u;
    const uint64_t g2 = up(*u);
    auto v = g2 != 0 ? gh.getEntityManager().getEntity(g2) : nullptr;
    return v && v->getType() == ObjectType::PLAYER ? v : nullptr;
}

/// 0x0052c680: the player or one of their party - in a raid, their
/// subgroup; 0x00512a00 adds the raid's members.
bool inPlayersParty(GameHandler& gh, uint64_t guid, bool orRaid) {
    if (guid == 0) return false;
    if (guid == gh.getPlayerGuid()) return true;
    const auto& pd = gh.getPartyData();
    const bool raid = pd.groupType == 1;
    for (const auto& m : pd.members) {
        if (m.guid == guid && (!raid || orRaid || m.subGroup == pd.subGroup)) return true;
    }
    return false;
}

unit_target::Side relationSide(GameHandler& gh, const Entity& e) {
    unit_target::Side s;
    s.isPlayer = e.getType() == ObjectType::PLAYER;
    s.unitFlags = entityField(e, UF::UNIT_FIELD_FLAGS);
    s.unitFlags2 = entityField(e, UF::UNIT_FIELD_FLAGS_2);
    s.pvpFlags = unitPvpFlags(!isPreWotlk() && fieldIndex(UF::UNIT_FIELD_BYTES_2) != 0xFFFF,
                              entityField(e, UF::UNIT_FIELD_BYTES_2), s.unitFlags);
    if (s.isPlayer) {
        s.playerFlags = entityField(e, UF::PLAYER_FLAGS);
    } else if (e.isUnit()) {
        const auto& cache = gh.getCreatureInfoCache();
        if (auto it = cache.find(static_cast<const Unit&>(e).getEntry()); it != cache.end())
            s.creatureTypeFlags = it->second.typeFlags;
    }
    if (const auto* row = gh.vehicleRowOf(e.getGuid()); row && (row->flags & 0x20000000u) != 0) {
        const auto known = [&gh](uint64_t g) { return gh.getEntityManager().getEntity(g) != nullptr; };
        s.vehicleOutOfReach = gh.vehicleRoster().rootVehicle(e.getGuid(), 0, known) == e.getGuid();
    }
    return s;
}

/// The caster's relations to the unit as 0x0080bc80 asks them.
unit_target::Relations relationsOf(GameHandler& gh, const std::shared_ptr<Entity>& caster,
                                   const std::shared_ptr<Entity>& unit, uint32_t attrEx6) {
    unit_target::Relations r;
    if (!unit->isUnit()) return r;
    const auto cs = relationSide(gh, *caster);
    const auto us = relationSide(gh, *unit);
    unit_target::Controllers c;
    const auto c1 = controllingPlayer(gh, caster);
    const auto c2 = controllingPlayer(gh, unit);
    if (c1 && c2) {
        c.found = true;
        c.casterArbiter = entityGuidField(*c1, UF::PLAYER_DUEL_ARBITER);
        c.unitArbiter = entityGuidField(*c2, UF::PLAYER_DUEL_ARBITER);
        c.casterTeam = entityField(*c1, UF::PLAYER_DUEL_TEAM);
        c.unitTeam = entityField(*c2, UF::PLAYER_DUEL_TEAM);
    }
    // 0x007251c0 both ways round.
    const auto [reaction, back] = gh.unitReactionsBothWays(*caster, *unit);
    r.mayAssist = unit_target::mayAssist(cs, us, reaction, false, c);
    r.mayAssistEx6 = unit_target::mayAssist(cs, us, reaction, (attrEx6 & 0x8u) != 0, c);
    r.mayAttack = unit_target::mayAttack(cs, us, reaction, back, c);
    // 0x00718ca0 / 0x00718d70: itself; between two the player controls,
    // their players in the player's party (or raid); for the raid also a
    // creature flagged 0x4000000.
    const bool same = unit->getGuid() == caster->getGuid();
    const bool bothPc = (cs.unitFlags & unit_target::kFlagPlayerControlled) != 0 &&
                        (us.unitFlags & unit_target::kFlagPlayerControlled) != 0;
    const auto grouped = [&](bool orRaid) {
        if (!bothPc || !c1 || !c2) return false;
        const uint64_t me = gh.getPlayerGuid();
        return (c1->getGuid() == me && inPlayersParty(gh, c2->getGuid(), orRaid)) ||
               (c2->getGuid() == me && inPlayersParty(gh, c1->getGuid(), orRaid));
    };
    r.inParty = same || grouped(false);
    r.inRaid = same || (us.creatureTypeFlags & 0x4000000u) != 0 || grouped(true);
    return r;
}

/// 0x007ff480's moving unit: forward, sideways or falling (0x100d) and
/// faster than twice its walk speed (0x00716fa0, 0x00987570). The mover's
/// are the player's own; another's those its last packet or block brought.
bool movingForReach(GameHandler& gh, const Entity& e) {
    if (e.getGuid() == gh.activeMover()) {
        const uint32_t flags = gh.getMovementInfo().flags;
        const MovementSpeeds speeds = gh.moverSpeeds();
        return (flags & 0x100du) != 0 && Entity::speedForFlags(speeds, flags) > 2.0f * speeds.walk;
    }
    return (e.getReportedMoveFlags() & 0x100du) != 0 && e.currentSpeed() > 2.0f * e.getMovementSpeeds().walk;
}

/// 0x0071f300: a unit's creature type - its form's, else its creature's,
/// else its race's (ChrRaces CreatureType, +0x20).
uint32_t creatureTypeOf(GameHandler& gh, const Entity& e) {
    const uint32_t bytes2 = entityField(e, UF::UNIT_FIELD_BYTES_2);
    if (const auto* form = !isPreWotlk() ? gh.shapeshiftFormRow(static_cast<uint8_t>(bytes2 >> 24)) : nullptr;
        form && static_cast<int32_t>(form->creatureType) > 0)
        return form->creatureType;
    if (e.getType() != ObjectType::PLAYER) {
        return e.isUnit() ? gh.getCreatureType(static_cast<const Unit&>(e).getEntry()) : 0u;
    }
    const uint32_t race = entityField(e, UF::UNIT_FIELD_BYTES_0) & 0xFFu;
    auto* am = core::Application::getInstance().getAssetManager();
    auto races = am ? am->loadDBCOptional("ChrRaces.dbc") : nullptr;
    const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("ChrRaces") : nullptr;
    const uint32_t field = layout ? layout->tryField("CreatureType") : 0xFFFFFFFF;
    const int32_t row = races && field < races->getFieldCount() ? races->findRecordById(race) : -1;
    return row >= 0 ? races->getUInt32(static_cast<uint32_t>(row), field) : 0u;
}

}  // namespace

bool SpellHandler::unitMayAttack(uint64_t attacker, uint64_t victim) const {
    auto& em = owner_.getEntityManager();
    const auto a = em.getEntity(attacker);
    const auto b = em.getEntity(victim);
    return a && b && a->isUnit() && b->isUnit() && relationsOf(owner_, a, b, 0).mayAttack;
}

bool SpellHandler::unitMayAssist(uint64_t helper, uint64_t unit) const {
    auto& em = owner_.getEntityManager();
    const auto a = em.getEntity(helper);
    const auto b = em.getEntity(unit);
    return a && b && a->isUnit() && b->isUnit() && relationsOf(owner_, a, b, 0).mayAssist;
}

SpellHandler::UnitTake SpellHandler::takeUnit(uint32_t spellId, uint64_t casterGuid, uint64_t unitGuid,
                                              uint32_t required, bool say) const {
    UnitTake out{false, required, 0, false};
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end() || unitGuid == 0) return out;
    auto& em = owner_.getEntityManager();
    const auto caster = em.getEntity(casterGuid);
    auto unit = em.getEntity(unitGuid);
    if (!caster || !unit) return out;
    const auto& e = it->second;
    if ((e.attrEx5 & 0x800u) != 0 && unit->isUnit()) {
        // 0x007ffc40: the unit, or its own target in its place.
        const uint64_t itsGuid = entityGuidField(*unit, UF::UNIT_FIELD_TARGET_LO);
        auto its = itsGuid != 0 ? em.getEntity(itsGuid) : nullptr;
        if (its && !its->isUnit()) its = nullptr;
        const auto pick = unit_target::retarget(required, relationsOf(owner_, caster, unit, e.attrEx6), its != nullptr,
                                                its ? relationsOf(owner_, caster, its, e.attrEx6)
                                                    : unit_target::Relations{});
        if (pick == unit_target::Retarget::None) return out;
        if (pick == unit_target::Retarget::ItsTarget) {
            unit = its;
            unitGuid = itsGuid;
        }
        required = unit_target::retargetRequired(required);
    }
    const unit_target::Spell s{e.attrEx, e.attrEx2, e.attrEx3, e.attrEx5, e.attrEx6, e.targetCreatureType};
    unit_target::Unit u;
    switch (unit->getType()) {
        case ObjectType::PLAYER: u.type = unit_target::kTypeUnit | unit_target::kTypePlayer; break;
        case ObjectType::UNIT: u.type = unit_target::kTypeUnit; break;
        case ObjectType::GAMEOBJECT: u.type = unit_target::kTypeGameObject; break;
        default: break;
    }
    u.isCaster = unitGuid == casterGuid;
    if (unit->isUnit()) {
        const auto& un = static_cast<const Unit&>(*unit);
        u.health = static_cast<int32_t>(un.getHealth());
        u.unitFlags = entityField(*unit, UF::UNIT_FIELD_FLAGS);
        u.dynamicFlags = un.getDynamicFlags();
        u.petNumber = entityField(*unit, UF::UNIT_FIELD_PETNUMBER);
        u.creatureType = creatureTypeOf(owner_, *unit);
        u.charmed = entityGuidField(*unit, UF::UNIT_FIELD_CHARMEDBY) != 0;
    }
    const auto r = relationsOf(owner_, caster, unit, e.attrEx6);
    const auto t = unit_target::takeUnit(s, u, r, required);
    if (!t.taken) return out;
    if (unit_target::reachChecked(t.mask) && caster->isUnit() && unit->isUnit()) {
        // 0x00801650: the friendly reach for a unit it may help, else the
        // hostile one.
        const int k = r.mayAssist ? 1 : 0;
        unit_target::RangeInput in;
        in.attr = e.attr;
        in.hasRow = e.hasRangeRow;
        in.rowFlags = e.rangeFlags;
        in.rowMin = std::max(0.0f, e.rangeMin[k]);
        in.rowMax = std::max(0.0f, e.rangeMax[k]);
        in.casterReach = static_cast<const Unit&>(*caster).getCombatReach();
        in.hasUnit = true;
        in.unitReach = static_cast<const Unit&>(*unit).getCombatReach();
        in.unitIsPlayer = unit->getType() == ObjectType::PLAYER;
        in.casterMoving = movingForReach(owner_, *caster);
        in.unitMoving = movingForReach(owner_, *unit);
        const auto range = unit_target::unitRange(in, [&](float m) {
            return spell_mods::apply(m, spellModifiers(spellId, spell_mods::kOpRange));
        });
        const glm::vec3 d(unit->getX() - caster->getX(), unit->getY() - caster->getY(), unit->getZ() - caster->getZ());
        if (const uint8_t fail = unit_target::reachFailure(glm::dot(d, d), range)) {
            if (say) {
                // The player's cast reports it as 0x00808200 does; a pet's
                // is only shown.
                const std::string text = castFailureMessage(owner_, spellId, fail, -1, 0, 0);
                if (casterGuid == owner_.getPlayerGuid()) refuseOwnCast(spellId, fail, text);
                else owner_.addUIError(text);
            }
            out.outOfReach = true;
            return out;
        }
    }
    return {true, t.required, unitGuid, false};
}

bool SpellHandler::casterAurasLet(uint32_t spellId, uint64_t casterGuid) const {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const auto caster = casterGuid != 0 ? owner_.getEntityManager().getEntity(casterGuid) : nullptr;
    if (it == owner_.spellNameCacheRef().end() || !caster) return true;
    const auto& e = it->second;
    if (e.casterAuraState == 0 && e.casterAuraStateNot == 0 && e.casterAuraSpell == 0 &&
        e.excludeCasterAuraSpell == 0)
        return true;
    if (auraLetsSpell(casterGuid, spellId)) return true;
    const uint32_t states = entityField(*caster, UF::UNIT_FIELD_AURASTATE);
    const auto hasState = [&](uint32_t st) { return (states & (1u << ((st - 1) & 31))) != 0; };
    const auto* auras = getUnitAuras(casterGuid);
    const auto carries = [&](uint32_t id) {
        if (id == 0 || !auras) return false;
        for (const auto& a : *auras)
            if (a.spellId == id) return true;
        return false;
    };
    if (e.casterAuraState != 0 && !hasState(e.casterAuraState)) return false;
    if (e.casterAuraStateNot != 0 && hasState(e.casterAuraStateNot)) return false;
    if (e.casterAuraSpell != 0 && !carries(difficultySpell(e.casterAuraSpell))) return false;
    if (e.excludeCasterAuraSpell != 0 && carries(difficultySpell(e.excludeCasterAuraSpell))) return false;
    return true;
}

bool SpellHandler::auraLetsSpell(uint64_t unit, uint32_t spellId) const {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    const auto& spell = it->second;
    uint64_t root = unit;
    for (auto e = owner_.getEntityManager().getEntity(unit); e;) {
        const uint64_t up = entityGuidField(*e, UF::UNIT_FIELD_CREATEDBY);
        if (up == 0) break;
        root = up;
        e = owner_.getEntityManager().getEntity(up);
        if (!e) root = 0;
    }
    const auto* auras = root == owner_.getPlayerGuid() ? &playerAuras_ : getUnitAuras(root);
    if (!auras) return false;
    for (const auto& a : *auras) {
        if (a.spellId == 0) continue;
        const auto as = owner_.spellNameCacheRef().find(a.spellId);
        if (as == owner_.spellNameCacheRef().end()) continue;
        if (pet::auraIgnoresAuraState(as->second.spellFamily, as->second.effectAuraIds, as->second.effectClassMask,
                                      a.flags, spell.spellFamily, spell.spellFamilyFlags))
            return true;
    }
    return false;
}

void SpellHandler::reportLocalCastFailure(uint32_t spellId, uint8_t result) {
    refuseOwnCast(spellId, result, castFailureMessage(owner_, spellId, result, -1, 0, 0));
}

void SpellHandler::refuseOwnCast(uint32_t spellId, uint8_t result, const std::string& text, uint32_t miscArg) const {
    showPlayerCastFailure(spellId, result, text, miscArg);
    raiseOwnRefusal(spellId, result);
}

void SpellHandler::raiseOwnRefusal(uint32_t spellId, uint8_t result, const std::function<void()>& letGo) const {
    // 0x00808200 begins with 0x005da020(spell): a trade skill repeat of the
    // refused spell, running or asked for, ends with UPDATE_TRADESKILL_RECAST
    // - so a Create refused for a missing reagent leaves no repeat behind
    // that the next Create would only recount (T546).
    if (spellId != 0 && craftQueueSpellId_ == spellId) {
        craftQueueSpellId_ = 0;
        craftQueueRemaining_ = 0;
        owner_.fireAddonEvent("UPDATE_TRADESKILL_RECAST", {});
    }
    // 0x00808200 ends with 0x007fecc0 for the caster it finds, the player:
    // the event its reason picks, with the refused cast's own count - taken
    // when 0x0080cce0 made the cast (0x00805010(1)), so the next cast's is
    // one on. Its stop (0x00726200) only for the unit's shown count, which
    // a new count never is; a press beside a running cast leaves that bar.
    const uint64_t me = owner_.getPlayerGuid();
    loadSpellNameCache();
    if (me == 0 || owner_.spellNameCacheRef().find(spellId) == owner_.spellNameCacheRef().end()) {
        if (letGo) letGo();
        return;
    }
    const uint8_t castCount = cast_check::nextCastCount(castCount_);
    const std::string event(cast_failure::castEventName(cast_failure::castEvent(result)));
    for (const auto& unitId : owner_.unitTokensForGuid(me))
        owner_.fireAddonEvent(event, spellcastArgs(unitId, spellId, castCount));
    if (letGo) letGo();
    // Then 0x008054f0 frees the refused cast - the player's, with its count
    // - and redraws the bars' state (0x0053b480), as every pending cast's
    // end does: a cast the client turned down ('no target', out of range)
    // says the pair too.
    sayCurrentCastChanged(me, castCount);
}

void SpellHandler::sayCastFailure(uint32_t spellId, uint8_t result, uint32_t miscArg) const {
    // 0x00808200 case 100 with the item -2: the game error is 0 (ERR_INV_FULL),
    // not the one 0x00807f10 gives REAGENTS.
    if (result == 0x64 && miscArg == cast_failure::kNoReagentNamed) {
        owner_.playGameErrorSound("ERR_INV_FULL");
        return;
    }
    owner_.playGameErrorSound(cast_failure::gameError(result, spellRowOf(owner_, spellId)));
}

void SpellHandler::announceAuras(uint64_t guid) const {
    // 0x006143f0: for every token that names the unit.
    for (const auto& token : owner_.unitTokensForGuid(guid)) owner_.fireAddonEvent("UNIT_AURA", {token});
    if (guid != owner_.getPlayerGuid()) return;
    // A 1.12 interface listens for this rather than for UNIT_AURA, and it carries
    // no unit: buffframe.lua re-reads the player's whole list when it arrives.
    // Only there: 12340 never raises event 0x9a (review row 9a).
    if (isPreWotlk()) owner_.fireAddonEvent("PLAYER_AURAS_CHANGED", {});
    // Whether a companion is out is an aura on the player, so the tab's "active"
    // mark moves with one.
    owner_.announceCompanionChange();
}

void SpellHandler::playFizzle(uint32_t spellId, uint64_t unitGuid) const {
    const auto spell = owner_.spellNameCacheRef().find(spellId);
    if (spell == owner_.spellNameCacheRef().end()) return;
    if (!resistanceSounds_) {
        resistanceSounds_.emplace();
        auto* am = owner_.services().assetManager;
        const auto dbc = am ? am->loadDBCOptional("Resistances.dbc") : nullptr;
        for (uint32_t row = 0; dbc && dbc->getFieldCount() > 2 && row < dbc->getRecordCount(); ++row) {
            const uint32_t school = dbc->getUInt32(row, 0);
            if (school < resistanceSounds_->size()) (*resistanceSounds_)[school] = dbc->getUInt32(row, 2);
        }
    }
    if (const uint32_t sound = fizzleSound(spell->second.schoolMask, *resistanceSounds_); sound != 0)
        owner_.playSoundAtUnit(sound, unitGuid);
}

void SpellHandler::sayPetCastFailure(uint32_t spellId, uint8_t result) const {
    owner_.playGameErrorSound(cast_failure::petGameError(result, spellRowOf(owner_, spellId)));
}

void SpellHandler::showPlayerCastFailure(uint32_t spellId, uint8_t result, const std::string& text,
                                         uint32_t miscArg) const {
    // 0x00808200: its fizzle, however often; SPELL_FAILED_NEED_AMMO (0x34)
    // triggers tutorial 0x2c.
    if (castFailureFizzles(result)) playFizzle(spellId, owner_.getPlayerGuid());
    if (result == 0x34) owner_.triggerTutorial(0x2c);
    // OsGetAsyncTimeMs's milliseconds (0x0086ae20); only their differences count.
    const auto nowMs = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                 .count());
    if (!failureHold_.report(spellId, result, nowMs) || text.empty()) return;
    owner_.addUIError(text);
    sayCastFailure(spellId, result, miscArg);
}

void SpellHandler::showNamedCastFailure(uint32_t spellId, uint8_t result, int powerType, uint32_t miscArg) {
    // 0x00808200 case 100/0x83: the item is looked up through the item cache
    // with 0x007fea80 as its callback (0x0067ca30); one not cached yet is
    // asked of the server and the line is raised when it answers - "Missing
    // reagent: <name>" also for a reagent that is not carried at all (V581).
    const bool namesItem = (result == 0x64 || result == kCastResultTotems) && miscArg != 0 &&
                           miscArg != cast_failure::kNoReagentNamed;
    const auto* info = namesItem ? owner_.getItemInfo(miscArg) : nullptr;
    if (!namesItem || (info && info->valid)) {
        refuseOwnCast(spellId, result, castFailureMessage(owner_, spellId, result, powerType, miscArg), miscArg);
        return;
    }
    // The fizzle and the three-second hold now (0x00808200 before its
    // switch); the line itself from the callback, which does not ask the hold.
    // The cast ends DONT_REPORT meanwhile (0x0067ca30 found nothing ->
    // 0x008055c0 -> 0x007fecc0 with 0x1b): UNIT_SPELLCAST_FAILED_QUIET.
    showPlayerCastFailure(spellId, result, std::string());
    raiseOwnRefusal(spellId, cast_check::kDontReport);
    static uint32_t localWaits = 0;
    owner_.askItemThen(miscArg, "local cast failure " + std::to_string(++localWaits),
                       [this, spellId, result, powerType, miscArg](bool found) {
                           if (!found) return;
                           const std::string late = castFailureMessage(owner_, spellId, result, powerType, miscArg);
                           if (late.empty()) return;
                           owner_.addUIError(late);
                           sayCastFailure(spellId, result);
                       });
}

void SpellHandler::armUnitTarget(uint32_t spellId, uint64_t caster, uint32_t required) {
    // 0x0080cce0: the cursor holds it (0x00d3f4e4) until a unit is clicked
    // or it is put down; it takes the place of a spell held for a place.
    if (owner_.isAwaitingItemTarget()) owner_.cancelItemTargeting();
    owner_.cancelGlyphTargeting();
    groundTarget_ = GroundTarget{};
    unitTarget_ = UnitTarget{spellId, caster, required, nextCastCount()};  // 0x00805010(1)
    LOG_INFO("Unit targeting: spell ", spellId, " waits for a unit (wants 0x", std::hex, required, std::dec, ")");
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CURSOR_UPDATE", {});
    // 0x0080c6f0 -> 0x0053b480
    sayHeldCastChanged(*this, owner_.getPlayerGuid(), caster, unitTarget_.castCount);
}

void SpellHandler::reuseHeldCastCount(uint8_t count) {
    if (count != 0 && castCount_ == count) castCount_ = static_cast<uint8_t>(count - 1);
}

void SpellHandler::spellTargetUnit(uint64_t unitGuid) {
    if (unitTarget_.spellId == 0) return;
    if (!owner_.getEntityManager().getEntity(unitGuid)) {
        // 0x0080dc00: no unit there.
        const std::string text =
            castFailureMessage(owner_, unitTarget_.spellId, unit_target::kFailedOutOfRange, -1, 0, 0);
        reuseHeldCastCount(unitTarget_.castCount);
        if (unitTarget_.caster != owner_.getPlayerGuid()) {
            owner_.addUIError(text);
            putDownHeldCast(false);
            return;
        }
        // The failed cast is the one the cursor held (0x00d3f4e4), so
        // 0x00808200's 0x007fecc0 says its FAILED, lets the cursor go with
        // it and 0x008054f0 says the pair - no FAILED_QUIET besides.
        const uint32_t spellId = unitTarget_.spellId;
        unitTarget_ = UnitTarget{};
        LOG_INFO("Targeting: spell ", spellId, " found no unit");
        showPlayerCastFailure(spellId, unit_target::kFailedOutOfRange, text);
        raiseOwnRefusal(spellId, unit_target::kFailedOutOfRange, [this] {
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CURSOR_UPDATE", {});
        });
        return;
    }
    const auto t = takeUnit(unitTarget_.spellId, unitTarget_.caster, unitGuid, unitTarget_.required, true);
    if (!t.taken) return;
    unitTarget_.required = t.required;
    if (t.required != 0) return;
    const UnitTarget held = unitTarget_;
    unitTarget_ = UnitTarget{};
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CURSOR_UPDATE", {});
    reuseHeldCastCount(held.castCount);
    // A held item's use (T625): 0x0080ac90 sends CMSG_USE_ITEM at the unit.
    if (held.itemGuid != 0) {
        if (auto* inventory = owner_.getInventoryHandler())
            inventory->useItemOnClickedUnit(held.itemBag, held.itemSlot, held.itemGuid, held.spellId, held.itemId,
                                            t.unit);
        return;
    }
    sendCastBy(held.spellId, held.caster, t.unit);
}

bool SpellHandler::spellCanTargetUnit(uint64_t unitGuid) const {
    return unitTarget_.spellId != 0 &&
           takeUnit(unitTarget_.spellId, unitTarget_.caster, unitGuid, unitTarget_.required, false).taken;
}

uint32_t SpellHandler::worldPickFlags() const {
    // 0x004f7650. The spell the cursor holds, for a unit or for a place
    // (0x00d3f4e4), and what it still wants (0x00d3f4e0).
    world_pick::FlagsInput in;
    const uint32_t held = unitTarget_.spellId != 0 ? unitTarget_.spellId : groundTarget_.spellId;
    in.spellHeld = held != 0;
    if (in.spellHeld) {
        in.targetMask = unitTarget_.spellId != 0 ? unitTarget_.required : groundTarget_.required;
        if (const auto it = owner_.spellNameCacheRef().find(held); it != owner_.spellNameCacheRef().end()) {
            in.attrEx = it->second.attrEx;
            in.attrEx2 = it->second.attrEx2;
            in.attrEx6 = it->second.attrEx6;
        }
    }
    auto& em = owner_.getEntityManager();
    in.activePlayer = em.getEntity(owner_.getPlayerGuid()) != nullptr;
    // 0x00721f50 (the active mover alive, autoInteract on, no click-to-move
    // under way) adds the ground bits, which only click to move reads; this
    // client has no click to move, so they stay clear and the pick never
    // answers the ground.
    in.moverClickToMove = false;
    in.moverMoveFlags = owner_.getMovementInfo().flags;
    return world_pick::pickFlags(in);
}

bool SpellHandler::worldPickTakes(uint64_t guid, uint32_t flags) const {
    auto& em = owner_.getEntityManager();
    const auto e = em.getEntity(guid);
    if (!e) return false;
    const bool spellHeld = unitTarget_.spellId != 0 || groundTarget_.spellId != 0;
    const uint32_t mask = unitTarget_.spellId != 0 ? unitTarget_.required : groundTarget_.required;
    const uint64_t playerGuid = owner_.getPlayerGuid();
    switch (e->getType()) {
        case ObjectType::UNIT:
        case ObjectType::PLAYER: {
            // 0x004f7530 cases 0x9 and 0x19: the kind wanted, then 0x004f7350.
            if ((flags & (e->getType() == ObjectType::PLAYER ? world_pick::kPlayers : world_pick::kUnits)) == 0)
                return false;
            world_pick::UnitInput u;
            u.isActivePlayer = guid == playerGuid;
            const uint32_t unitFlags = entityField(*e, UF::UNIT_FIELD_FLAGS);
            u.unitFlags = unitFlags;
            const uint64_t charmer = entityGuidField(*e, UF::UNIT_FIELD_CHARMEDBY);
            if ((unitFlags & world_pick::kUnitFlagPossessed) != 0) {
                // 0x004f7250: its charmer, else its creator.
                const uint64_t controller = charmer != 0 ? charmer : entityGuidField(*e, UF::UNIT_FIELD_CREATEDBY);
                u.possessedByActivePlayer = controller != 0 && controller == playerGuid;
            }
            u.charmed = charmer != 0;
            u.health = static_cast<int32_t>(static_cast<const Unit&>(*e).getHealth());
            const auto player = em.getEntity(playerGuid);
            if ((flags & (world_pick::kRelationMask | world_pick::kCompanion)) != 0 && player) {
                const auto r = relationsOf(owner_, player, e, 0);
                u.inParty = r.inParty;
                u.inRaid = r.inRaid;
                u.mayAssist = r.mayAssist;
                u.mayAttack = r.mayAttack;
                u.creatureType = creatureTypeOf(owner_, *e);
            }
            u.spellHeld = spellHeld;
            if (spellHeld) {
                const uint32_t held = unitTarget_.spellId != 0 ? unitTarget_.spellId : groundTarget_.spellId;
                if (const auto it = owner_.spellNameCacheRef().find(held); it != owner_.spellNameCacheRef().end()) {
                    u.attrEx3 = it->second.attrEx3;
                    u.attrEx5 = it->second.attrEx5;
                }
            }
            return world_pick::unitPickable(flags, u);
        }
        case ObjectType::GAMEOBJECT:
            // 0x004f7530 case 0x21; with a spell held, 0x007fff20: one that
            // wants an object (its lock, 0x0070f010, is the server's to judge here).
            return world_pick::gameObjectPickable(flags, spellHeld, (mask & world_pick::kTargetGameObject) != 0);
        case ObjectType::CORPSE: {
            // 0x004f7530 case 0x81 -> 0x004f58e0 -> 0x007ffea0.
            world_pick::CorpseInput c;
            c.spellHeld = spellHeld;
            c.targetMask = mask;
            c.bones = (entityField(*e, UF::CORPSE_FIELD_FLAGS) & 0x1u) != 0;
            // 0x0071f890: the player's reaction to it above neutral - its
            // owner's (CORPSE_FIELD_OWNER, fields 6 and 7) where known.
            const uint64_t ownerGuid = (static_cast<uint64_t>(e->getField(7)) << 32) | e->getField(6);
            const auto player = em.getEntity(playerGuid);
            if (const auto ownerEntity = ownerGuid != 0 ? em.getEntity(ownerGuid) : nullptr; ownerEntity && player)
                c.friendly = owner_.unitReaction(*player, *ownerEntity) > 3;
            return world_pick::corpsePickable(flags, c);
        }
        default:
            return false;
    }
}

namespace {
/// The SpellMissile row of a spell, as 0x006fcd60 reads it, where it has one.
std::optional<missile_trajectory::MissileRow> aimedMissileRow(uint32_t spellMissileId) {
    namespace mt = missile_trajectory;
    if (spellMissileId == 0) return std::nullopt;
    auto* am = core::Application::getInstance().getAssetManager();
    auto missiles = am ? am->loadDBCOptional("SpellMissile.dbc") : nullptr;
    if (!missiles || missiles->getFieldCount() < 14) return std::nullopt;
    const int32_t found = missiles->findRecordById(spellMissileId);
    if (found < 0) return std::nullopt;
    const auto r = static_cast<uint32_t>(found);
    mt::MissileRow row;
    row.flags = missiles->getUInt32(r, 1);
    row.pitchMin = missiles->getFloat(r, 2);
    row.pitchMax = missiles->getFloat(r, 3);
    row.speedMin = missiles->getFloat(r, 4);
    row.speedMax = missiles->getFloat(r, 5);
    row.facingRandMin = missiles->getFloat(r, 6);
    row.facingRandMax = missiles->getFloat(r, 7);
    row.pitchRandMin = missiles->getFloat(r, 8);
    row.pitchRandMax = missiles->getFloat(r, 9);
    row.speedRandMin = missiles->getFloat(r, 10);
    row.speedRandMax = missiles->getFloat(r, 11);
    row.gravity = missiles->getFloat(r, 12);
    row.maxDuration = missiles->getFloat(r, 13);
    if (missiles->getFieldCount() > 14) row.collisionRadius = missiles->getFloat(r, 14);
    return row;
}

/// The client's milliseconds (0x0086ae20, DAT_00cd76ac).
uint32_t clientMs() { return static_cast<uint32_t>(static_cast<int64_t>(core::appTimeSeconds() * 1000.0)); }
}  // namespace

std::optional<missile_trajectory::MissileRow> SpellHandler::missileRow(uint32_t spellMissileId) const {
    return missileRowSource_ ? missileRowSource_(spellMissileId) : aimedMissileRow(spellMissileId);
}

uint32_t SpellHandler::requiredTargetsOf(uint32_t targetFlags, uint32_t implicitTargetA0,
                                         uint32_t spellMissileId) const {
    // TARGET_DEST_TRAJ's exception reads the spell's SpellMissile row, its
    // Flags (+4) bit 1 (0x0080c790 case 0x59).
    constexpr uint32_t kTargetDestTrajectory = 89;
    bool trajectory = false;
    if (implicitTargetA0 == kTargetDestTrajectory) {
        const auto row = missileRow(spellMissileId);
        trajectory = row && (row->flags & missile_trajectory::kFlagAimed) != 0;
    }
    return ground_target::requiredTargets(targetFlags, implicitTargetA0, trajectory);
}

bool SpellHandler::spellIsAimed(uint32_t spellId) {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    const auto row = missileRow(it->second.spellMissileId);
    return row && (row->flags & missile_trajectory::kFlagAimed) != 0;
}

SpellHandler::AimSolve SpellHandler::solveAimedShot(uint32_t spellId, uint64_t caster, AimedShot& out) {
    namespace mt = missile_trajectory;
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return AimSolve::NotAimed;
    const auto row = missileRow(it->second.spellMissileId);
    if (!row || (row->flags & mt::kFlagAimed) == 0) return AimSolve::NotAimed;
    return solveShot(spellId, *row, caster, out, false, nullptr);
}

SpellHandler::AimSolve SpellHandler::solveShot(uint32_t spellId, const missile_trajectory::MissileRow& row,
                                               uint64_t caster, AimedShot& out, bool exact,
                                               std::vector<glm::vec3>* path) {
    namespace mt = missile_trajectory;
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return AimSolve::NotAimed;
    out.row = row;
    out.spellMissileId = it->second.spellMissileId;
    // 0x0080ac90: only the active mover casts one.
    const uint64_t mover = owner_.activeMover();
    MovementHandler* movement = owner_.getMovementHandler();
    if (caster != mover || !movement) return AimSolve::NoMover;
    out.wire = movement->moverWireInfo();
    const MovementInfo& wire = out.wire;
    // 0x006fcd60. The world's frame here is the wire's, as the renderer's is.
    mt::AimInput in;
    if (const vehicle::VehicleRecord* v = owner_.vehicleRowOf(caster)) {
        in.hasVehicleRow = true;
        in.vehicleFlags = v->flags;
        in.vehiclePitchMin = v->pitchMin;
        in.vehiclePitchMax = v->pitchMax;
    }
    in.unitPitch = owner_.unitPitch(caster);
    in.aimPower = owner_.vehicleAimPower();
    in.facing = wire.orientation;
    rendering::SpellVisualSystem::MissileEnd from;
    from.position = glm::vec3(wire.x, wire.y, wire.z);
    from.renderInstanceId = owner_.resolveUnitRenderInstance(caster);
    // A caster with no model drawn here riding a seat - the Salvaged
    // Demolisher's mechanic seat, an InvisibleStalker - is where 12340 draws
    // its unseen model: on the seat's attachment up on the vehicle, not at
    // the vehicle's foot it moves with, whence the shot started inside the
    // hull and the arc's sphere sat in it (T678). Wire and render frames
    // are the same here.
    if (from.renderInstanceId == 0)
        if (const auto seated = owner_.resolveModellessSeat(caster)) from.position = *seated;
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    const auto origin = svs ? svs->trajectoryOrigin(owner_.getSpellVisualId(spellId), from)
                            : rendering::SpellVisualSystem::TrajectoryOrigin{from.position,
                                                                            from.position + glm::vec3(0, 0, 1)};
    in.launch = origin.launch;
    // The client's generator (0x00464580 on 0x00b2fa30): a float in [0, 1).
    static std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    out.aim = mt::chooseAim(out.row, in, [&] { return unit(rng); }, exact);
    out.flight = mt::fly(
        out.row, out.aim, origin.middle,
        [renderer](const glm::vec3& a, const glm::vec3& b) {
            return renderer ? renderer->intersectSegment(a, b) : std::nullopt;
        },
        path);
    return AimSolve::Solved;
}

SpellHandler::TrajectoryCast SpellHandler::buildTrajectoryCast(uint32_t spellId, uint64_t caster, uint64_t target,
                                                               network::Packet& out) {
    namespace mt = missile_trajectory;
    AimedShot shot;
    const AimSolve solved = solveAimedShot(spellId, caster, shot);
    if (solved == AimSolve::NotAimed) return TrajectoryCast::NotAimed;
    if (solved == AimSolve::NoMover) {
        LOG_WARNING("Missile trajectory does not have active mover caster");
        return TrajectoryCast::Refused;
    }
    // 0x00809f80: an aimed cast sent and begun and not yet let go
    // (0x006fbeb0) refuses another, SPELL_FAILED_SPELL_IN_PROGRESS
    // (0x00808200).
    if (aimState_.busy()) {
        reportLocalCastFailure(spellId, 0x69);
        return TrajectoryCast::Refused;
    }
    // A parked cast sent at its release is already marked aimed (+0x139):
    // built with its own count, neither parked again nor launched here.
    const std::optional<uint8_t> releasing = std::exchange(releasingCastCount_, std::nullopt);
    // An instant cast (0x007ff180 under 1 ms) by a unit with no cast going
    // (+0xa60), not yet aimed, whose visual has a missile (+0x1c).
    bool instantMissile = false;
    int32_t kitAnim = -1;
    bool holds = false;
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!releasing) {
        loadSpellNameCache();
        auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        const bool instant = !self || castTimeMs(spellId, *self) < 1;
        const bool casterCasting = caster == owner_.getPlayerGuid() ? casting_ : unitCastStates_.count(caster) != 0;
        const uint32_t visualId = owner_.getUnitSpellVisualId(caster, spellId);
        instantMissile = !casterCasting && instant && svs && visualId != 0 && svs->findMissileVisual(visualId);
        holds = instantMissile && castKitHoldsMissile(spellId, kitAnim);
    }
    if (holds) {
        // Parked: one at a time, and not while the caster already plays the
        // cast kit's animation (+0xfa4); else SPELL_FAILED_SPELL_IN_PROGRESS.
        uint32_t playing = 0;
        float t = 0.0f, d = 0.0f;
        auto* cr = renderer ? renderer->getCharacterRenderer() : nullptr;
        const uint32_t instance = owner_.resolveUnitRenderInstance(caster);
        const bool kitPlaying = cr && instance != 0 && cr->getAnimationState(instance, playing, t, d) &&
                                static_cast<int32_t>(playing) == kitAnim;
        if (aimedRelease_ || kitPlaying) {
            reportLocalCastFailure(spellId, 0x69);
            return TrajectoryCast::Refused;
        }
        // The cast's count is taken now, as its object is made; its missile
        // held (0x00722950, for a visual with Flags 0x20) and its cast kit
        // played (0x00800dd0); the cast waits for the missile (0x00d3f4e8).
        const uint8_t castCount = nextCastCount();
        svs->holdMissile(owner_.getUnitSpellVisualId(caster, spellId), instance, castCount);
        playAimedCastKit(spellId, caster);
        AimedRelease parked;
        parked.caster = caster;
        parked.castCount = castCount;
        parked.spellId = spellId;
        parked.target = target;
        parked.anim = kitAnim;
        parked.queuedMs = clientMs();
        parked.parked = true;
        aimedRelease_ = parked;
        LOG_INFO("Aimed cast ", spellId, " parked until its missile is let go");
        return TrajectoryCast::Parked;
    }
    // 0x0080ac90: the figures stamped (0x007fe520) before they are written.
    const mt::Stamped sent = mt::stamp(trajectoryStampCount_, shot.aim.pitch, shot.aim.speed, shot.aim.launch,
                                       shot.flight.impact);
    const uint8_t castCount = releasing ? *releasing : nextCastCount();
    out = CastSpellPacket::buildTrajectory(spellId, castCount, target, sent.launch, sent.impact, sent.pitch,
                                           sent.speed, caster, shot.wire, movementGoesWith(caster));
    // 0x0080ac90 once it is sent: the mover's aimed cast is this spell, sent
    // now (0x006fbe30).
    aimState_.sent(spellId, clientMs());
    // 0x006fbf90: the aim preview shows this spell's path from now on.
    aimPreviewLast_ = spellId;
    LOG_INFO("Aimed cast ", spellId, ": pitch ", shot.aim.pitch, " speed ", shot.aim.speed, " lands in ",
             shot.flight.seconds, " s");
    if (releasing) {
        // 0x006fc210 on the held missiles: the release launches them on it.
        releasedShot_ = shot;
        releasedStamp_ = sent;
    } else if (instantMissile) {
        // An instant one with no cast kit animation to wait for: its cast kit
        // and its missile now, marked aimed (0x00800dd0, 0x0072e240).
        playAimedCastKit(spellId, caster);
        launchAimedMissile(spellId, caster, castCount, shot, sent);
    }
    return TrajectoryCast::Built;
}

bool SpellHandler::castKitHoldsMissile(uint32_t spellId, int32_t& anim) {
    // 0x006fe7e0 / 0x00809f80: the unit's visual for the spell (vfunc
    // +0xbc) has a missile (+0x1c), its CastKit an AnimID of 1 or more, and
    // its Flags lack 0x4.
    anim = -1;
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    const uint32_t visualId = owner_.getUnitSpellVisualId(owner_.getPlayerGuid(), spellId);
    if (!svs || visualId == 0) return false;
    const auto* missile = svs->findMissileVisual(visualId);
    if (!missile || (missile->flags & 0x4u) != 0) return false;
    anim = svs->castAnimations(spellId).castAnim;
    return anim >= 1;
}

void SpellHandler::playAimedCastKit(uint32_t spellId, uint64_t caster) {
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    const uint32_t visualId = owner_.getUnitSpellVisualId(caster, spellId);
    glm::vec3 at;
    if (!svs || visualId == 0 || !resolveUnitPosition(caster, at)) return;
    svs->playSpellVisual(visualId, at, /*useImpactKit=*/false, owner_.resolveUnitRenderInstance(caster), false,
                         spellId);
}

void SpellHandler::launchAimedMissile(uint32_t spellId, uint64_t mover, uint8_t castCount, const AimedShot& shot,
                                      const missile_trajectory::Stamped& sent) {
    namespace mt = missile_trajectory;
    // Half the latency and a fifth of a second more, at most 1.3 times as
    // long (0x006320d0).
    const float flight = mt::flightWithLatency(shot.flight.seconds, owner_.getLatencyMs());
    // Marked aimed (+0x139): SMSG_SPELL_GO launches none for it.
    aimedCasts_.push_back(MoverCast{mover, castCount, spellId});
    if (aimedCasts_.size() > 8) aimedCasts_.erase(aimedCasts_.begin());
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    const auto spellIt = owner_.spellNameCacheRef().find(spellId);
    const float speed = spellIt != owner_.spellNameCacheRef().end() ? spellIt->second.missileSpeed : 0.0f;
    const uint32_t visualId = owner_.getUnitSpellVisualId(mover, spellId);
    rendering::SpellVisualSystem::MissileEnd from;
    if (!svs || visualId == 0 || !resolveUnitPosition(mover, from.position)) return;
    from.renderInstanceId = owner_.resolveUnitRenderInstance(mover);
    const rendering::SpellVisualSystem::MissileEnd to{0, sent.impact};
    rendering::SpellVisualSystem::MissileTrajectory trajectory;
    trajectory.elevation = sent.pitch;
    trajectory.castSpeed = sent.speed;
    trajectory.flightSeconds = flight;
    trajectory.spellMissileId = shot.spellMissileId;
    // 0x00732ff0's flag 0x200000, as for SMSG_SPELL_GO's missiles.
    const MovementHandler* movement = owner_.getMovementHandler();
    trajectory.clientControlled = (movement && movement->unitHasClientControl(mover)) ||
                                  owner_.movementInfoRef().transportGuid == 0;
    trajectory.collisionCaster = missileCollisionCaster(owner_, mover);
    // The cast's own speed where Spell.dbc gives none: the arc times it.
    svs->launchSpellMissile(visualId, speed > 0.0f ? speed : sent.speed, from, to, {to}, &trajectory, spellId, mover,
                            castCount);
}

void SpellHandler::tickAimedCast() {
    // 0x006fe7e0 (WorldFrame, each frame, for the active mover): sent, begun,
    // no missile held, and the cast time passed since it was sent.
    if (!aimState_.due(clientMs())) return;
    // Where the cast is found and not yet aimed, and its visual has a missile
    // and a cast kit with an animation without visual flag 0x4, the shot
    // waits for that missile to be let go: the cast is marked aimed, its cast
    // kit plays, and the held cast count (+0xf78) stops this asking again
    // (0x00800dd0; 0x0072df00 -> 0x006fd6b0 sends it).
    const uint64_t mover = owner_.activeMover();
    const uint32_t spellId = aimState_.spellId;
    const bool castFound = moverCast_ && moverCast_->caster == mover && moverCast_->spellId == spellId;
    const bool aimed = castFound && std::any_of(aimedCasts_.begin(), aimedCasts_.end(), [&](const MoverCast& c) {
        return c.caster == mover && c.castCount == moverCast_->castCount && c.spellId == spellId;
    });
    int32_t anim = -1;
    if (castFound && !aimed && castKitHoldsMissile(spellId, anim)) {
        const uint8_t castCount = moverCast_->castCount;
        aimedCasts_.push_back(*moverCast_);
        if (aimedCasts_.size() > 8) aimedCasts_.erase(aimedCasts_.begin());
        playAimedCastKit(spellId, mover);
        aimState_.heldCastCount = castCount;
        AimedRelease held;
        held.caster = mover;
        held.castCount = castCount;
        held.spellId = spellId;
        held.anim = anim;
        held.queuedMs = clientMs();
        aimedRelease_ = held;
        return;
    }
    updateMissileTrajectory();
}

void SpellHandler::modelReleaseEvent(uint64_t unit) {
    // 0x00732650: only while the unit has missiles queued (+0x9ec).
    if (aimedRelease_ && aimedRelease_->caster == unit) aimedRelease_->releaseEvent = true;
}

void SpellHandler::tickAimedRelease() {
    // 0x00734390 for the mover's queued missiles: let go once its model has
    // passed a release event (+0xa30 0x80000000), two seconds after they were
    // queued (+0x9e8), or once the unit plays its cast kit's animation no
    // more (+0xfa4 -1).
    if (!aimedRelease_) return;
    AimedRelease& r = *aimedRelease_;
    uint32_t playing = 0;
    float t = 0.0f, d = 0.0f;
    auto* cr = owner_.services().renderer ? owner_.services().renderer->getCharacterRenderer() : nullptr;
    const uint32_t instance = owner_.resolveUnitRenderInstance(r.caster);
    const bool kit = cr && instance != 0 && cr->getAnimationState(instance, playing, t, d) &&
                     static_cast<int32_t>(playing) == r.anim && !(d > 0.0f && t >= d);
    const bool event = std::exchange(r.releaseEvent, false);
    if (missile_trajectory::releaseDue(clientMs(), r.queuedMs, kit, r.animSeen, event)) releaseAimedMissiles();
}

void SpellHandler::tickVehicleMouseAim() {
    auto* renderer = owner_.services().renderer;
    rendering::CameraController* camera = renderer ? renderer->getCameraController() : nullptr;
    if (!camera) return;
    const uint64_t mover = owner_.activeMover();
    const vehicle::VehicleRecord* row = owner_.vehicleRowOf(mover);
    MovementHandler* movement = owner_.getMovementHandler();
    // 0x005fa790: the player's own vehicle, alive, not held by its seat.
    // (Only vehicles here: the player's own pitch keeps its own ways.)
    vehicle::MouseAim how = vehicle::MouseAim::None;
    if (row && movement && mover != owner_.getPlayerGuid() && !owner_.heldBySeat(mover)) {
        const MovementInfo wire = movement->moverWireInfo();
        how = vehicle::mouseAim(row, wire.flags, wire.flags2);
    }
    camera->setMousePitchesVehicle(how == vehicle::MouseAim::Direct);
    const auto look = camera->takeSteerLook();
    if (!look.moved || how == vehicle::MouseAim::None) return;
    const float from = owner_.vehicleAimBasePitch();
    const float aim = how == vehicle::MouseAim::Direct
                          ? vehicle::aimAfterMouseStep(row, from, look.downStep)
                          : vehicle::aimFromCameraPitch(row, camera->clientPitch());
    // The client sends it on every move of the mouse; here once a frame, and
    // not where it stays as it is (a turn of the yaw alone).
    if (std::fabs(aim - from) < 1e-5f) return;
    owner_.requestVehicleAim(mover, aim);
}

void SpellHandler::tickAimPreview() {
    namespace va = vehicle_aim_arc;
    auto* renderer = owner_.services().renderer;
    const bool askedPitch = owner_.takeVehicleAimAsked();
    const auto hide = [&] {
        if (aimPreviewDrawn_ && renderer) renderer->setVehicleAimPreview(std::nullopt);
        aimPreviewDrawn_ = false;
    };
    // 0x00747f40 -> 0x006fe9b0: the active mover's own row, where it has
    // one with any of the preview's flags; a new row starts it afresh.
    const uint64_t mover = owner_.activeMover();
    const vehicle::VehicleRecord* row = owner_.vehicleRowOf(mover);
    if (!row || (row->flags & va::kShowAny) == 0) {
        aimPreviewRow_ = 0;
        aimPreviewMover_ = 0;
        aimPreviewShown_.reset();
        hide();
        return;
    }
    const uint32_t now = clientMs();
    if (row->id != aimPreviewRow_ || mover != aimPreviewMover_) {
        aimPreviewRow_ = row->id;
        aimPreviewMover_ = mover;
        aimPreviewSinceMs_ = now;
        aimPreviewLast_ = 0;
        aimPreviewShown_.reset();
    }
    MovementHandler* movement = owner_.getMovementHandler();
    if (!movement) {
        hide();
        return;
    }
    const MovementInfo wire = movement->moverWireInfo();
    // The spell cast, else the one waiting for a place, where it has a
    // missile (+0xa60, DAT_00d3f4e8 +0x20; 0x0065c290).
    const auto& cache = owner_.spellNameCacheRef();
    const auto missileIdOf = [&](uint32_t spell) -> uint32_t {
        const auto it = cache.find(spell);
        return it != cache.end() ? it->second.spellMissileId : 0;
    };
    const auto hasMissileRow = [&](uint32_t spell) {
        const uint32_t id = missileIdOf(spell);
        return id != 0 && missileRow(id).has_value();
    };
    loadSpellNameCache();
    uint32_t cast = getCurrentCastSpellId();
    if (cast == 0) cast = groundTargetSpellId();
    const uint32_t castWithMissile = cast != 0 && hasMissileRow(cast) ? cast : 0;

    va::Inputs in;
    constexpr uint32_t kTurning =
        static_cast<uint32_t>(MovementFlags::TURN_LEFT) | static_cast<uint32_t>(MovementFlags::TURN_RIGHT);
    constexpr uint32_t kPitching =
        static_cast<uint32_t>(MovementFlags::PITCH_UP) | static_cast<uint32_t>(MovementFlags::PITCH_DOWN);
    const bool mouse = renderer && renderer->cameraMouseSteering();
    in.mouseSteering = mouse;
    in.turning = (wire.flags & kTurning) != 0 && !mouse;
    in.pitchAsked = askedPitch;
    in.pitchKeys = (wire.flags & kPitching) != 0;
    in.spellWithMissile = castWithMissile != 0;
    in.shownBefore = aimPreviewLast_ != 0;
    const va::Lingering linger{row->aimTurnLingering, row->aimPitchLingering, row->aimMouseLingering};
    const float shown = aimPreviewShown_.update(row->flags, linger, in, now);
    if (!(shown > 0.0f)) {
        hide();
        return;
    }
    std::array<uint32_t, 10> bar{};
    for (int i = 0; i < 10; ++i) bar[i] = owner_.getPetActionSlot(i);
    const uint32_t spell = va::pickSpell(
        castWithMissile, aimPreviewLast_, bar, [&](uint32_t id) { return cache.count(id) != 0; }, missileIdOf);
    const auto missile = spell != 0 ? missileRow(missileIdOf(spell)) : std::nullopt;
    AimedShot shot;
    std::vector<glm::vec3> path;
    if (!missile || solveShot(spell, *missile, mover, shot, true, &path) != AimSolve::Solved || path.empty()) {
        hide();
        return;
    }
    aimPreviewLast_ = spell;
    if (!renderer) return;
    va::Preview preview;
    const va::StripStyle style{row->aimEndOpacity, row->aimArcSpeed, row->aimArcRepeat, row->aimArcWidth};
    preview.strip = va::strip(shot.aim.launch, path, wire.orientation, style, shown, now - aimPreviewSinceMs_);
    preview.arcTexture = row->aimArcTexture;
    preview.impactTexture = row->aimImpactTexture;
    preview.impactTexRadius = row->aimImpactTexRadius;
    preview.impactModels = row->aimImpactModel;
    preview.impactRadius = row->aimImpactRadius;
    preview.impact = path.back();
    preview.facing = wire.orientation;
    preview.shown = shown;
    renderer->setVehicleAimPreview(std::move(preview));
    aimPreviewDrawn_ = true;
}

void SpellHandler::releaseAimedMissiles() {
    if (!aimedRelease_) return;
    const AimedRelease r = *aimedRelease_;
    aimedRelease_.reset();
    if (r.parked) {
        // 0x0080de60: the parked cast is sent now, by the mover only; it is
        // let go either way. Sent through the whole cast as the player or
        // the vehicle casts it (0x0080cce0), built with its own count; the
        // missile then leaves on the shot it was sent with (0x006fc210,
        // 0x007022d0).
        if (r.caster != owner_.activeMover()) return;
        releasingCastCount_ = r.castCount;
        releasedShot_.reset();
        if (r.caster == owner_.getPlayerGuid()) sendPlayerCast(r.spellId, r.target);
        else sendPetCast(r.spellId, r.caster, r.target);
        releasingCastCount_.reset();
        if (releasedShot_) launchAimedMissile(r.spellId, r.caster, r.castCount, *releasedShot_, releasedStamp_);
        releasedShot_.reset();
        return;
    }
    // 0x0072df00: the cast the missile was held for is the aimed one still
    // (0x006fbed0, +0xf78): its shot is worked out and sent now, and the
    // missile launched on it (0x006fd6b0 -> 0x006fc210).
    const auto unmark = [&] {
        aimedCasts_.erase(std::remove_if(aimedCasts_.begin(), aimedCasts_.end(),
                                         [&](const MoverCast& c) {
                                             return c.caster == r.caster && c.castCount == r.castCount &&
                                                    c.spellId == r.spellId;
                                         }),
                          aimedCasts_.end());
    };
    if (aimState_.holding() && aimState_.heldCastCount == r.castCount) {
        aimState_.heldCastCount = 0;
        // Marked aimed when it was held; the launch marks it again.
        unmark();
        if (updateMissileTrajectory()) return;
    }
    // The queued missile leaves all the same (0x0072df00 -> 0x007022d0),
    // on the shot it was queued with where nothing set a new one: the cast
    // ended first - SMSG_SPELL_GO came before the release and let the aim go
    // (0x007fecc0 -> 0x006fbe80) - or 0x006fd6b0 found no shot or no cast.
    // 0x006fe7e0 queued it (0x00800dd0) at the cast's point with target flag
    // 0x40, which it had cleared (+0x64..+0x6c zero, no transport), a pitch
    // of 0 and a speed of 1 (+0x124, +0x128), and no flight time of its own.
    unmark();
    AimedShot queued;
    loadSpellNameCache();
    if (const auto it = owner_.spellNameCacheRef().find(r.spellId); it != owner_.spellNameCacheRef().end())
        queued.spellMissileId = it->second.spellMissileId;
    missile_trajectory::Stamped queuedAt;
    queuedAt.pitch = 0.0f;
    queuedAt.speed = 1.0f;
    queuedAt.impact = glm::vec3(0.0f);
    launchAimedMissile(r.spellId, r.caster, r.castCount, queued, queuedAt);
}

bool SpellHandler::movementGoesWith(uint64_t unit) {
    // 0x0071f060 asks 0x0071ef20 whether MSG_MOVE_STOP may go for the unit:
    // only the active mover's, and not while a server spline carries it (a
    // flight among them; 0x009904e0 does not let 0xb7 by).
    if (unit == 0 || unit != owner_.activeMover()) return false;
    auto* movement = owner_.getMovementHandler();
    if (!movement) return true;
    if (unit == owner_.getPlayerGuid() && movement->isOnTaxiFlight()) return false;
    return !movement->onMoveSpline(unit);
}

bool SpellHandler::updateMissileTrajectory() {
    namespace mt = missile_trajectory;
    const uint32_t spellId = aimState_.spellId;
    const uint64_t mover = owner_.activeMover();
    AimedShot shot;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() ||
        solveAimedShot(spellId, mover, shot) != AimSolve::Solved) {
        // 0x006fd6b0 with no spell row or no solution sends nothing. The
        // client keeps the state on the unit that cast, which 0x006fe7e0 no
        // longer asks once another unit is moved; here it is let go.
        aimState_.clear(spellId);
        return false;
    }
    const mt::Stamped sent = mt::stamp(trajectoryStampCount_, shot.aim.pitch, shot.aim.speed, shot.aim.launch,
                                       shot.flight.impact);
    owner_.getSocket()->send(UpdateMissileTrajectoryPacket::build(mover, spellId, sent.pitch, sent.speed,
                                                                  sent.launch, sent.impact, mover, shot.wire,
                                                                  movementGoesWith(mover)));
    LOG_INFO("Aimed cast ", spellId, " updated: pitch ", sent.pitch, " speed ", sent.speed, " lands in ",
             shot.flight.seconds, " s");
    // 0x00805180: the cast object of the mover's current cast. Target flag
    // 0x40 at the impact, marked aimed (+0x139), the pitch and speed on it
    // (+0x124, +0x128), its missile launched now with that flight (0x00800dd0,
    // 0x0072e240).
    bool launched = false;
    if (moverCast_ && moverCast_->caster == mover && moverCast_->spellId == spellId) {
        launchAimedMissile(spellId, mover, moverCast_->castCount, shot, sent);
        launched = true;
    }
    // 0x006fbe80.
    aimState_.clear(spellId);
    return launched;
}

void SpellHandler::castEnded(uint64_t caster, uint8_t castCount, uint32_t spellId) {
    // 0x007fecc0 -> 0x007fec00 where the cast is the unit's current one.
    if (!moverCast_ || moverCast_->caster != caster || moverCast_->castCount != castCount ||
        moverCast_->spellId != spellId)
        return;
    moverCast_.reset();
    if (caster == owner_.activeMover()) aimState_.clear(spellId);
}

void SpellHandler::sendProjectilePosition(uint64_t casterGuid, uint32_t spellId, uint8_t castCount,
                                          const glm::vec3& point) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    owner_.getSocket()->send(UpdateProjectilePositionPacket::build(casterGuid, spellId, castCount, point));
    LOG_DEBUG("CMSG_UPDATE_PROJECTILE_POSITION: caster=0x", std::hex, casterGuid, std::dec, " spell=", spellId,
              " castCount=", static_cast<int>(castCount));
}

void SpellHandler::sendPetCast(uint32_t spellId, uint64_t caster, uint64_t target) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet aimed;
    const TrajectoryCast how = buildTrajectoryCast(spellId, caster, target, aimed);
    // Parked: sent when its held missile is let go (0x0080de60).
    if (how == TrajectoryCast::Refused || how == TrajectoryCast::Parked) return;
    const auto cast = how == TrajectoryCast::Built ? aimed
                      : owner_.getPacketParsers()
                          ? owner_.getPacketParsers()->buildCastSpell(spellId, target, nextCastCount())
                          : CastSpellPacket::build(spellId, target, nextCastCount());
    owner_.getSocket()->send(CastSpellPacket::asPetCast(caster, cast));
    LOG_INFO("Pet 0x", std::hex, caster, " casting spell: ", std::dec, spellId, " on 0x", std::hex, target, std::dec);
    castSent(spellId, caster);
    // 0x00805330's close (0x0053b480): the player's charm or summon (0x007fe8d0).
    sayCurrentCastChanged(caster, castCount_);
}

void SpellHandler::castPetSpell(uint64_t caster, uint32_t spellId, uint64_t targetGuid) {
    // 0x005d4210 -> 0x0080cce0: a pet's spell cast as the player's are, by
    // the pet - the vehicle the player drives among them.
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || caster == 0 || spellId == 0) return;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return;
    const auto& spell = it->second;
    if ((spell.attr & 0x40u) != 0) return;  // a passive is not cast
    // AttributesEx6 0x40000: its charmer casts it, the player as its own
    // casts go (0x0080cce0 on, 0x0080ac90 sending CMSG_CAST_SPELL).
    if ((spell.attrEx6 & 0x40000u) != 0) {
        auto pet = owner_.getEntityManager().getEntity(caster);
        if (!pet) return;
        caster = pet::castingUnit(caster, spell.attrEx6, entityGuidField(*pet, UF::UNIT_FIELD_CHARMEDBY),
                                  entityGuidField(*pet, UF::UNIT_FIELD_CREATEDBY));
        if (caster == 0 || !owner_.getEntityManager().getEntity(caster)) return;
        if (caster == owner_.getPlayerGuid()) {
            castSpell(spellId, targetGuid);
            return;
        }
    }
    if (owner_.heldBySeat(caster)) return;  // 0x0074ba40
    auto casterEntity = owner_.getEntityManager().getEntity(caster);
    // A dead caster (CGUnit_C +0x128, 0x00716490), unless Attributes
    // 0x800000.
    if (casterEntity && casterEntity->isUnit() &&
        pet::casterDeadRefuses(static_cast<const Unit&>(*casterEntity).getHealth(), spell.attr)) {
        constexpr uint8_t kSpellFailedCasterDead = 0x17;
        owner_.addUIError(castFailureMessage(owner_, spellId, kSpellFailedCasterDead, -1, 0, 0));
        return;
    }
    // AttributesEx7 0x8 wants a caster with UNIT_FIELD_FLAGS_2 0x40000.
    if (casterEntity) {
        if (!pet::casterMayCast(spell.attrEx7, entityField(*casterEntity, UF::UNIT_FIELD_FLAGS_2))) {
            constexpr uint8_t kSpellFailedSpellUnavailable = 0x6b;
            owner_.addUIError(castFailureMessage(owner_, spellId, kSpellFailedSpellUnavailable, -1, 0, 0));
            return;
        }
        // Attributes 0x2: a ranged weapon in its third virtual slot, not
        // disarmed of it (CGUnit_C +0x12c -> 0x0071f440).
        const uint16_t slots = fieldIndex(UF::UNIT_VIRTUAL_ITEM_SLOT_ID);
        const uint32_t ranged = slots != 0xFFFF ? casterEntity->getField(static_cast<uint16_t>(slots + 2)) : 0u;
        if (pet::rangedWeaponRefuses(spell.attr, ranged, entityField(*casterEntity, UF::UNIT_FIELD_FLAGS_2))) {
            constexpr uint8_t kSpellFailedEquippedItem = 0x1c;
            owner_.addUIError(castFailureMessage(owner_, spellId, kSpellFailedEquippedItem, -1, 0, 0));
            return;
        }
        // AttributesEx 0x500000 from the pet: its combo points on the unit
        // (0x005d3520), else an aura 262 for the spell on the unit that
        // made it, up its creators (0x0072aaf0 -> 0x007283a0).
        if ((spell.attrEx & 0x500000u) != 0 && caster == owner_.getPetGuid()) {
            const bool auraLetsIt = auraLetsSpell(caster, spellId);
            const uint8_t casterClass =
                static_cast<uint8_t>((entityField(*casterEntity, UF::UNIT_FIELD_BYTES_0) >> 8) & 0xFFu);
            if (const uint8_t fail = pet::comboPointsFailure(spell.attrEx, owner_.petComboPointsOn(targetGuid),
                                                             auraLetsIt, casterClass)) {
                owner_.addUIError(castFailureMessage(owner_, spellId, fail, -1, 0, 0));
                return;
            }
        }
        // 0x0080cce0 asks 0x00739650 of the caster (EDI, the vehicle or
        // pet) before any cast object, held missile or cast kit: first the
        // spell's history (0x00809000) - the pet's, where SMSG_SPELL_COOLDOWN
        // for the vehicle or pet and its global cooldown go - else
        // SPELL_FAILED_NOT_READY and nothing sent or played: a vehicle's
        // ability pressed again and again during its cooldown fires no
        // missile each time (T681).
        if (historyCooldown(spellId, 0, true).running) {
            owner_.addUIError(castFailureMessage(owner_, spellId, kSpellFailedNotReady, -1, 0, 0));
            return;
        }
        // Then the cost
        // against its own power (0x008017e0), else SPELL_FAILED_NO_POWER
        // (0x55) and nothing sent or played (T676).
        if (casterEntity->isUnit() && !enoughPower(spellId, static_cast<const Unit&>(*casterEntity))) {
            constexpr uint8_t kSpellFailedNoPower = 0x55;
            owner_.addUIError(castFailureMessage(owner_, spellId, kSpellFailedNoPower,
                                                 static_cast<int32_t>(spell.powerType), 0, 0));
            return;
        }
    }
    cancelGroundTargeting();  // 0x00809a60
    playCastActivateSound(spellId, 0);
    if (armGroundTarget(spellId, caster)) return;
    castAtUnits(spellId, caster, targetGuid);
}

int64_t SpellHandler::historyNowMs() {
    return static_cast<int64_t>(core::appTimeSeconds() * 1000.0);
}

uint32_t SpellHandler::spellCategoryFlags(uint32_t category) const {
    if (!spellCategoriesLoaded_) {
        spellCategoriesLoaded_ = true;
        auto* am = owner_.services().assetManager;
        // SpellCategory.dbc: the id and Flags.
        if (auto dbc = am && am->isInitialized() ? am->loadDBC("SpellCategory.dbc") : nullptr;
            dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                spellCategoryFlags_[dbc->getUInt32(i, 0)] = dbc->getUInt32(i, 1);
        }
    }
    const auto it = spellCategoryFlags_.find(category);
    return it != spellCategoryFlags_.end() ? it->second : 0u;
}

int32_t SpellHandler::categoryCooldown(uint32_t spellId, bool pet) const {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return 0;
    const auto& e = it->second;
    auto ms = static_cast<int32_t>(e.categoryRecoveryMs);
    if (!pet) {
        // A category flagged 0x1 lasts as long as the main hand's swing
        // makes it, in thousandths (item template +0xf4).
        if ((spellCategoryFlags(e.category) & 0x1u) != 0) {
            const uint64_t guid = owner_.getEquipSlotGuid(static_cast<int>(EquipSlot::MAIN_HAND));
            const auto item = owner_.onlineItemsRef().find(guid);
            if (const auto* info = item != owner_.onlineItemsRef().end() ? owner_.getItemInfo(item->second.entry)
                                                                          : nullptr)
                ms = static_cast<int32_t>(info->delayMs) * ms / 1000;
        }
        if ((e.attr & 0x2u) != 0 && (e.attrEx2 & 0x20000u) == 0) {
            const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
            if (player) ms += static_cast<int32_t>(entityField(*player, UF::UNIT_FIELD_RANGEDATTACKTIME));
        }
    }
    return (e.attrEx6 & 0x80000000u) == 0 ? moddedCooldown(spellId, ms) : ms;
}

void SpellHandler::playerCooldownsChanged() {
    if (!owner_.addonEventCallbackRef()) return;
    owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_COOLDOWN", {});
    // 0x0053bac0's middle step, gated as the client gates it: on its stance-bar
    // count (DAT_00be8e28), the same list GetNumShapeshiftForms and
    // UPDATE_SHAPESHIFT_FORMS are answered from. UPDATE_SHAPESHIFT_COOLDOWN
    // (0x17b) is fired from no other place in the client, and its listener
    // routes it to ShapeshiftBar_UpdateState (bonusactionbarframe.lua:152), the
    // only code that sets the form buttons' timers - through
    // GetShapeshiftFormCooldown, which WoWee already answers from the spell's
    // own cooldown. So a stance or a bonus-bar ability came off its cooldown
    // with the swirl still cut into the button until the bar was next rebuilt.
    if (!owner_.stanceBarSpells().empty())
        owner_.addonEventCallbackRef()("UPDATE_SHAPESHIFT_COOLDOWN", {});
    owner_.addonEventCallbackRef()("SPELL_UPDATE_COOLDOWN", {});
}

// 0x0053bac0 first (the action bar's 0x005a7cc0, then SPELL_UPDATE_COOLDOWN),
// and then one of a pair the cooldown store itself decides: 0x005d6f10 for the
// player's records, 0x005d3090 for the pet's. Both are one-argument calls with
// no event arguments, and the client always `return`s after the one it picked -
// BAG_UPDATE_COOLDOWN is fired from 0x005d6f10 and nowhere else in the whole
// client, so a pet record never redraws the bags and nothing else ever redrew
// the pet bar. Its listener, petactionbarframe.lua:53, answers by calling
// PetActionBar_UpdateCooldowns (172), which asks GetPetActionCooldown for every
// slot - the call WoWee already answers from its pet history, so the numbers
// were there and only the word about them was missing.
void SpellHandler::itemCooldownArrived(uint32_t itemId) {
    const auto cd = itemCooldown(itemId);
    if (cd.running || !cd.enabled) cooldownHistoryChanged(false);
}

void SpellHandler::cooldownHistoryChanged(bool forPet, bool rescan) {
    if (!owner_.addonEventCallbackRef()) return;
    playerCooldownsChanged();
    // 0x00802ba0 / 0x00802bf0: 0x0053bac0, then 0x0053cf10 (the forms'
    // UPDATE_SHAPESHIFT_USABLE where one changed, SPELL_UPDATE_USABLE), then
    // the bar's or the bags' cooldown event.
    if (rescan) owner_.castCheckRescan();
    owner_.addonEventCallbackRef()(forPet ? "PET_BAR_UPDATE_COOLDOWN" : "BAG_UPDATE_COOLDOWN", {});
}

const std::array<uint32_t, 3>* SpellHandler::runeCostRow(uint32_t id) const {
    if (!runeCostRowsLoaded_) {
        runeCostRowsLoaded_ = true;
        auto* am = owner_.services().assetManager;
        // SpellRuneCost.dbc: the id, blood, unholy, frost, runic power.
        if (auto dbc = am && am->isInitialized() ? am->loadDBC("SpellRuneCost.dbc") : nullptr;
            dbc && dbc->isLoaded() && dbc->getFieldCount() >= 4) {
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                runeCostRows_[dbc->getUInt32(i, 0)] = {dbc->getUInt32(i, 1), dbc->getUInt32(i, 2), dbc->getUInt32(i, 3)};
        }
    }
    const auto it = runeCostRows_.find(id);
    return id != 0 && it != runeCostRows_.end() ? &it->second : nullptr;
}

SpellHandler::RuneCost SpellHandler::runeCost(uint32_t spellId) const {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end() || it->second.powerType != 5) return {};
    const auto* row = runeCostRow(it->second.runeCostId);
    const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (!row || !player) return {};
    // The least of the spell's schools' cost modifier and multiplier
    // (0x005ee050, 0x005ee0b0) on 100, through the cost modifiers.
    int32_t mod = 0;
    float mult = 0.0f;
    bool any = false;
    for (uint32_t school = 0; school < 7; ++school) {
        if ((it->second.schoolMask & (1u << school)) == 0) continue;
        const uint16_t mi = fieldIndex(UF::UNIT_FIELD_POWER_COST_MODIFIER);
        const uint16_t xi = fieldIndex(UF::UNIT_FIELD_POWER_COST_MULTIPLIER);
        const auto m = static_cast<int32_t>(mi != 0xFFFF ? player->getField(static_cast<uint16_t>(mi + school)) : 0u);
        const float x = xi != 0xFFFF ? std::bit_cast<float>(player->getField(static_cast<uint16_t>(xi + school))) : 0.0f;
        if (!any || m < mod) mod = m;
        if (!any || x < mult) mult = x;
        any = true;
    }
    auto pct = static_cast<int32_t>(std::nearbyint(static_cast<float>(mod + 100) * (mult + 1.0f)));
    if (const auto mods = spellModifiers(spellId, 14); mods.any) pct = (pct + mods.flat) * mods.pct / 100;
    if (pct == 0) return {};
    const uint32_t cost[3] = {(*row)[0], (*row)[1], (*row)[2]};
    const auto& r = owner_.getPlayerRunes();
    if (runes::costMet(r, cost, pct)) return {};
    return {false, runes::readyFor(r, cost, pct)};
}

spell_history::History::Cooldown SpellHandler::itemCooldown(uint32_t itemId) const {
    const auto* info = owner_.getItemInfo(itemId);
    if (!info || !info->valid) return {};
    for (const auto& sp : info->spells)
        if (sp.spellId != 0 && sp.spellTrigger == 0) return historyCooldown(sp.spellId, itemId, false);
    return {};
}

spell_history::History::Cooldown SpellHandler::historyCooldown(uint32_t spellId, uint32_t itemId, bool pet) const {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return {};
    // 0x00807980: none for a spell whose first effect is 78 or 47
    // (TRADE_SKILL).
    if (it->second.effectIds[0] == 78 || it->second.effectIds[0] == 47) return {};
    // With a rune cost (RuneCostID), the runes it waits on (0x005ee7e0), for
    // an entry of its own or of a spell sharing a rune type with it.
    std::optional<int64_t> runesReady;
    const auto* row = runeCostRow(it->second.runeCostId);
    if (row) {
        if (const auto cost = runeCost(spellId); !cost.paid) runesReady = cost.readyAt;
    }
    const auto sharesRunes = [&](uint32_t other) {
        const auto o = owner_.spellNameCacheRef().find(other);
        const auto* orow = o != owner_.spellNameCacheRef().end() ? runeCostRow(o->second.runeCostId) : nullptr;
        if (!row || !orow) return false;
        for (int t = 0; t < 3; ++t)
            if ((*row)[t] != 0 && (*orow)[t] != 0) return true;
        return false;
    };
    // An item's template gives the spell its category (ItemSpellCategory
    // over 0, the last of its slots naming the spell).
    uint32_t category = it->second.category;
    if (const auto* info = itemId != 0 ? owner_.getItemInfo(itemId) : nullptr; info && info->valid) {
        for (const auto& sp : info->spells)
            if (sp.spellId == spellId && static_cast<int32_t>(sp.category) > 0) category = sp.category;
    }
    return (pet ? petHistory_ : playerHistory_)
        .query(spellId, category, it->second.startRecoveryCategory, historyNowMs(),
               [this](uint32_t c) { return (spellCategoryFlags(c) & 0x2u) != 0; }, runesReady, sharesRunes,
               itemId);
}

int32_t SpellHandler::spellShownCooldownMs(uint32_t spellId) const {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return 0;
    const int32_t own = moddedCooldown(spellId, static_cast<int32_t>(it->second.recoveryMs));
    return std::max(own, categoryCooldown(spellId, false));
}

int32_t SpellHandler::itemUseCooldownMs(uint32_t spellId) const {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return 0;
    const auto& e = it->second;
    const int32_t own = moddedCooldown(spellId, static_cast<int32_t>(e.recoveryMs));
    int32_t cat = static_cast<int32_t>(e.categoryRecoveryMs);
    if ((e.attrEx6 & 0x80000000u) == 0) cat = moddedCooldown(spellId, cat);
    return std::max(own, cat);
}

int32_t SpellHandler::moddedCooldown(uint32_t spellId, int32_t ms) const {
    // 0x007fd970 with op 11, Cooldown.
    return static_cast<int32_t>(spell_mods::apply(static_cast<float>(ms), spellModifiers(spellId, 11)));
}

bool SpellHandler::petToggleHeld(uint32_t spellId) const {
    // 0x00809100: the cvar, then the pet's list (0x00d3f5ac + 24*1). The
    // client registers it on (0x00510000 "1"), so the guard is up until the
    // player turns it off.
    return addons::storedCVarValue("secureAbilityToggle", "1") != "0" &&
           petHistory_.startedRecently(spellId, historyNowMs());
}

bool SpellHandler::toggleHeld(uint32_t spellId) const {
    // 0x0080da80: the cvar, then the player's list.
    return addons::storedCVarValue("secureAbilityToggle", "1") != "0" &&
           playerHistory_.startedRecently(spellId, historyNowMs());
}

void SpellHandler::notePetActionCast(uint32_t spellId, uint64_t pet) {
    noteGlobalCooldown(spellId, pet, petHistory_);
}

void SpellHandler::noteGlobalCooldown(uint32_t spellId, uint64_t caster, spell_history::History& history) {
    // 0x00805d70: StartRecoveryCategory or StartRecoveryTime - the global
    // cooldown through its modifiers (op 21), begun now.
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return;
    const auto& e = it->second;
    if (e.startRecoveryCategory == 0 && e.startRecoveryMs == 0) return;
    auto unit = owner_.getEntityManager().getEntity(caster);
    const float speed = unit ? castSpeedOf(*unit) : 1.0f;
    const auto mods = spellModifiers(spellId, 21);
    const int32_t gcd = spell_history::globalCooldown(
        e.startRecoveryCategory, static_cast<int32_t>(spell_mods::apply(static_cast<float>(e.startRecoveryMs), mods)),
        static_cast<int32_t>(e.startRecoveryMs), e.dmgClass, e.attr, speed);
    if (gcd == 0) return;
    const int64_t now = historyNowMs();
    spell_history::Entry h;
    h.spellId = spellId;
    h.start = now;
    h.categoryStart = now;
    h.onHold = (e.attr & 0x2000000u) != 0;  // 0x00801220
    h.gcdCategory = e.startRecoveryCategory;
    h.gcd = gcd;
    history.add(h);
}

void SpellHandler::notePetCastFailed(uint32_t spellId) {
    // 0x00804720 zeroes the global cooldown of every record for the spell,
    // prunes, and - only for a list it changed - runs 0x0053bac0. Its callers
    // then close with 0x005d3090 whatever matched (0x00804780, and the same leg
    // at the end of 0x00806c30): the pet bar asking the cooldown of every slot.
    // A pet action refused by the realm - no target, an invalid target - left
    // the swipe of its global cooldown cut into the button until the bar was
    // next rebuilt.
    if (petHistory_.dropGlobalCooldown(spellId, historyNowMs())) playerCooldownsChanged();
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("PET_BAR_UPDATE_COOLDOWN", {});
}

void SpellHandler::castSent(uint32_t spellId, uint64_t caster, uint64_t target) {
    // 0x0080cce0 -> 0x00805010: the player's pending cast, its count, spell
    // and target (+0x30), until it goes, fails or is cancelled.
    if (caster == owner_.getPlayerGuid()) sentCasts_[castCount_] = SentCast{spellId, target};
    // 0x0080ac90: AttributesEx7 0x80 from the active mover - the player's
    // seat change is asked (0x00747fa0, the player seated), then the mover
    // stops, its keys as they are (0x0071ae10).
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return;
    if (vehicle::castEndsVehicleControl(it->second.attrEx7, caster, owner_.activeMover())) {
        owner_.askVehicleSeatChange();
        owner_.stopMover();
    }
    // 0x0080ac90 -> 0x00805010: the cast waits in the pending list until it
    // goes off or fails. Kept here for one on the next swing (Attributes
    // 0x404), which waits for the swing (0x00806480, 0x00805f30).
    if (caster == owner_.getPlayerGuid() && (it->second.attr & 0x404u) != 0)
        setPendingSwing(PendingSwing{spellId, castCount_});
    // 0x0080ac90 -> 0x00805330(spell, 0, 1): the cast sent, shown on its
    // caster as one sent here.
    {
        cast_visual::Begin begin;
        begin.castCount = castCount_;
        begin.spellId = spellId;
        begin.casterIsActivePlayer = caster == owner_.getPlayerGuid();
        begin.spell = owner_.castVisualSpell(spellId);
        owner_.castVisuals().sent(caster, begin);
    }
    // Then the global cooldown begins (0x00805d70) in the cast's history -
    // the player's for the player, the pet's for the pet or vehicle that
    // casts it (0x005d3090 redraws the pet bar where the caster is the
    // pet). A pet action sent by CMSG_PET_ACTION notes its own
    // (notePetActionCast).
    if (caster == owner_.getPlayerGuid()) {
        noteGlobalCooldown(spellId, caster, playerHistory_);
        playerCooldownsChanged();
    } else {
        noteGlobalCooldown(spellId, caster, petHistory_);
        playerCooldownsChanged();
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PET_BAR_UPDATE_COOLDOWN", {});
    }
}

void SpellHandler::pendingCastEnded(uint8_t castCount) {
    // 0x008054f0: the player's pending cast of this count has ended. Its
    // spell's modalNextSpell follows: the attack started again where it is
    // the auto-repeat spell already running (Auto Shot after Aimed, Arcane,
    // Steady or Multi-Shot), else that spell cast at the same target.
    const auto sent = sentCasts_.find(castCount);
    if (sent == sentCasts_.end()) return;
    const SentCast cast = sent->second;
    sentCasts_.erase(sent);
    // And it closes (after the next spell below) with 0x0053b480 for the
    // player's cast: ACTIONBAR_UPDATE_STATE, CURRENT_SPELL_CAST_CHANGED.
    struct SayAtEnd {
        SpellHandler& h; uint64_t me; uint8_t count;
        ~SayAtEnd() { h.sayCurrentCastChanged(me, count); }
    } sayAtEnd{*this, owner_.getPlayerGuid(), castCount};
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(cast.spellId);
    if (it == owner_.spellNameCacheRef().end()) return;
    const uint32_t next = it->second.modalNextSpell;
    if (next == 0) return;
    // The player's unit descriptor +0x18: UNIT_FIELD_CHARMEDBY.
    bool charmed = false;
    if (auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid()))
        charmed = entityGuidField(*player, UF::UNIT_FIELD_CHARMEDBY) != 0;
    switch (cast_check::modalNextAction(next, owner_.autoRepeatSpellId(), owner_.isAutoAttacking(), charmed)) {
    case cast_check::ModalNext::RestartAttack:
        owner_.attackTarget();
        break;
    case cast_check::ModalNext::Cast:
        castSpell(next, cast.target);
        break;
    case cast_check::ModalNext::None:
        break;
    }
}

bool SpellHandler::vehicleSeatRefuses(uint32_t spellId) {
    // 0x0074b8b0 (in a vehicle) and 0x005d3340 (the seat's VehicleSeat row).
    const vehicle::SeatRecord* seat = owner_.vehicleRoster().seatOf(owner_.getPlayerGuid());
    if (!seat) return false;
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    const auto& e = it->second;
    constexpr uint32_t kAuraShapeshift = 36, kAuraMounted = 78;
    uint32_t need = 0;
    // 0x00800950: a SHAPESHIFT aura to a form without SpellShapeshiftForm
    // flag 1 (a stance), or to a form with no row.
    for (int k = 0; k < 3; ++k) {
        if (e.effectAuraIds[k] != kAuraShapeshift) continue;
        const auto* form = owner_.shapeshiftFormRow(static_cast<uint8_t>(e.effectMiscValues[k]));
        if (!form || (form->flags & 0x1u) == 0) { need |= 0x2000u; break; }
    }
    // 0x007fde50(spell, 0x4e): a MOUNTED aura among its effects.
    for (int k = 0; k < 3; ++k)
        if (e.effectAuraIds[k] == kAuraMounted) { need |= 0x1000u; break; }
    if (need == 0) need = 0x4000u;
    if ((e.attrEx6 & 0x1000u) == 0 && (e.attr & 0x1000000u) == 0 && (seat->flags & need) != need) return true;
    // Then, for a player's cast on a seat with flag 0x800 or 0x40000000, an
    // effect whose SummonProperties row (EffectMiscValueB, 0x0065c290 over
    // 0x00ad4b50) has a Control (+4): refused too, whatever the attributes.
    // The effect test is the binary's as it stands - at 0x0080cfc2 the
    // effect (+0x11c + 4i) is compared with the inner loop's counter 0..3,
    // so effects 0-3 are the ones asked about.
    if ((seat->flags & 0x40000800u) == 0) return false;
    for (int k = 0; k < 3; ++k) {
        if (e.effectIds[k] < 4 && (e.summonControlledMask & (1u << k)) != 0) return true;
    }
    return false;
}

void SpellHandler::castSpell(uint32_t spellId, uint64_t targetGuid) {
    LOG_DEBUG("castSpell: spellId=", spellId, " target=0x", std::hex, targetGuid, std::dec);
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x0080cce0: nothing is cast by a caster its seat holds (0x0074ba40) -
    // on its way into or out of one, or its move held for the vehicle's
    // animation.
    if (owner_.heldBySeat(owner_.getPlayerGuid())) return;
    // 0x0080da80: casting the spell that is repeating turns it off, the
    // server told (0x00807560(1)), and casts nothing.
    if (owner_.isAutoRepeating() && spellId == owner_.autoRepeatSpellId()) {
        owner_.stopAutoRepeat(true);
        return;
    }
    // 0x0080cce0's first test: a passive spell (Attributes 0x40) is never
    // cast - no packet, no UNIT_SPELLCAST_SENT, no cooldown (T481: clicking
    // 'Kaltwetterflug' in the spell book sent CMSG_CAST_SPELL).
    if (const auto attr = owner_.getSpellAttributes(spellId); attr && (*attr & 0x40u) != 0) return;
    // 0x0080cce0: another spell, not one that repeats (AttributesEx2 0x20),
    // stops a repeat that shoots a wand - EquippedItemClass 2 with subclass
    // bit 19 (0x80000) - the server told (0x00807560(1)).
    if (owner_.isAutoRepeating() && (owner_.getSpellAttributesEx2(spellId) & 0x20u) == 0) {
        const auto rit = owner_.spellNameCacheRef().find(owner_.autoRepeatSpellId());
        if (rit != owner_.spellNameCacheRef().end() && rit->second.equippedItemClass == 2 &&
            (rit->second.equippedItemSubClassMask & 0x80000u) != 0)
            owner_.stopAutoRepeat(true);
    }
    // 0x0080cce0: the attack counter behind tutorial 0x3b.
    if (const auto sit = owner_.spellNameCacheRef().find(spellId); sit != owner_.spellNameCacheRef().end()) {
        const auto& e = sit->second;
        const bool attack = e.effectIds[0] == 78 || (e.attr & 0x2u) != 0 || (e.attrEx2 & 0x20u) != 0;
        if (attackStreak_.note(owner_.tutorials().flagged(5), attack)) owner_.triggerTutorial(0x3b);
    }
    // T486: then, seated in a vehicle, the seat's flags for the spell's kind.
    if (vehicleSeatRefuses(spellId)) {
        constexpr uint8_t kSpellFailedCantDoThatRightNow = 0xad;
        reportLocalCastFailure(spellId, kSpellFailedCantDoThatRightNow);
        return;
    }

    // Attack routes to auto-attack instead of cast
    if (spellId == SPELL_ID_ATTACK) {
        if (unit_target::askedNoUnit(targetGuid)) return;
        uint64_t target = targetGuid != 0 ? targetGuid : owner_.getTargetGuid();
        if (target != 0) {
            if (owner_.isAutoAttacking()) {
                // Ability Toggle, which the panel describes exactly: protection
                // from turning an ability off by hitting its button twice in a
                // short space of time. The client registers it on (0x00510000
                // "1" - "Whether you should be protected against accidentally
                // double-clicking an aura"), so a fresh profile has the guard up
                // and unticks the row to stop the swing on a double tap.
                //
                // The guard is on the second press rather than on the state:
                // stopping deliberately a second later is what the button is
                // for, and only the accident within the window is refused.
                const auto now = std::chrono::steady_clock::now();
                const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - autoAttackToggledAt_).count();
                constexpr long kToggleGuardMs = 500;
                if (autoAttackToggledAt_.time_since_epoch().count() != 0 &&
                    since < kToggleGuardMs &&
                    addons::storedCVarValue("secureAbilityToggle", "1") != "0") {
                    return;
                }
                owner_.stopAutoAttack();
                autoAttackToggledAt_ = now;
            } else {
                owner_.startAutoAttack(target);
                autoAttackToggledAt_ = std::chrono::steady_clock::now();
            }
        }
        return;
    }

    // Action bars restored from the server can still hold a rank that a higher rank
    // has since superseded. The server drops casts of superseded ranks without
    // sending any error, so swap in the highest rank we actually know.
    spellId = resolveHighestKnownRank(spellId);

    // Fishing places a bobber in front of the caster using the facing the server has
    // on record. The client only sends MSG_MOVE_SET_FACING when the aim changes by >3°
    // (throttled to 10 Hz), so a small final aim adjustment before pressing cast may not
    // have reached the server - leaving it with a slightly stale facing that drops the
    // bobber off to the side or on land ("Face open water"). Push the exact current
    // facing right before the cast so the bobber lands where the player is aiming.
    //
    // The character's own facing, as the movement packets carry it (T459). It
    // used to snap the character to the camera's yaw through a mapping that
    // mirrored the angle about 45/225 degrees, so the bobber landed ~90 degrees
    // to the side. 12340 sends no facing of its own for a cast: the realm uses
    // the character's, which is what this re-sends.
    if (spellclass::isFishingCast(spellId) && owner_.getSocket()) {
        owner_.sendMovement(Opcode::MSG_MOVE_SET_FACING);
    }

    // Profession spells (Cooking, First Aid, Alchemy, ...) open the crafting
    // window client-side instead of being sent as casts - matching the real
    // client, where these spells just open the tradeskill UI.
    if (uint32_t craftSkillLine = tradeskillOpenerSkillLine(spellId)) {
        // At warning, with the three refusals above it, so one press says which
        // of the four things happened.
        LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                    ") opens the trade skill window for skill line ", craftSkillLine);
        openCraftingWindow(craftSkillLine, spellId);
        return;
    }

    // A companion out is not sent away here: that is the toggle of a button,
    // a CastSpell* call or a macro (0x0080da80 -> 0x00802f80, useSpell) and of
    // DismissCompanion. A plain cast - CallCompanion, SummonRandomCritter
    // (0x0080da40 -> 0x0080cce0) - casts.

    // A spell cast while mounted: refused as NOT_MOUNTED where the player
    // would not get down (0x00739650, castChecksPass), the mount left as
    // it is sent where it would (0x0080ac90, sendPlayerCast).
    if (owner_.isMounted()) {
        // Pressing the mount you are already riding dismounts you and stops
        // there. Falling through to the cast would put the player straight back
        // on the same mount, so the button appeared to do nothing.
        //
        // Asked of the player's own auras as well as of mountAuraSpellId_. The
        // latter is what the client worked out when the mount appeared, and it
        // is only as good as what it had to go on: with no cast of the player's
        // own to point at - logging in already mounted, or an aura the server
        // applied - the scan behind it keeps whichever indefinite aura it saw
        // last, which is as easily a racial or a tracking buff. The mount you
        // are on is carrying its own aura, and no other mount's, so that is the
        // question with an answer.
        const bool ridingThisMount =
            spellId != 0 && (spellId == owner_.getMountAuraSpellId() ||
                             owner_.playerCarriesAura(spellId));
        if (ridingThisMount) {
            owner_.dismount();
            LOG_INFO("Dismount via mount action: spell=", spellId);
            return;
        }
    }

    // 0x0080cce0 -> 0x00805f60: the same spell already pending, dropped.
    if (casting_ && currentCastSpellId_ == spellId) {
        const auto it = owner_.spellNameCacheRef().find(spellId);
        if (cast_check::dropsPendingPress(true, playerCooldown(spellId).running,
                                          it != owner_.spellNameCacheRef().end() ? it->second.attr : 0u)) {
            // With Character Speech on (DAT_00d397b0 = Sound_EnableErrorSpeech)
            // the drop says igPlayerInviteDecline (0x0080cce0, 00800000.c:10413).
            if (addons::storedCVarValue("Sound_EnableErrorSpeech", "1") != "0")
                if (auto* ac = owner_.services().audioCoordinator)
                    if (auto* sfx = ac->getUiSoundManager()) sfx->playByName("igPlayerInviteDecline");
            return;
        }
    }

    // 0x0080cce0: what the cursor holds is put down (0x00809a60), then the
    // unit asked is held to the reach (0x00809610) and the caster to
    // 0x00739650's rules.
    cancelGroundTargeting();
    // 0x0080cce0: with an override bar's row in force that does not let any
    // spell through (Flags 0x4), a spell not in it fails (0xad) - an attack
    // (Effect 78, Attributes 0x2) or a repeat (AttributesEx2 0x20) aside.
    if (const auto& row = owner_.overrideSpellRow(); row && (row->flags & 0x4u) == 0 && !row->holds(spellId)) {
        const auto it = owner_.spellNameCacheRef().find(spellId);
        const bool exempt = it != owner_.spellNameCacheRef().end() &&
                            (it->second.effectIds[0] == 78 || (it->second.attr & 0x2u) != 0 ||
                             (it->second.attrEx2 & 0x20u) != 0);
        if (!exempt) {
            constexpr uint8_t kSpellFailedOverride = 0xad;
            reportLocalCastFailure(spellId, kSpellFailedOverride);
            return;
        }
    }
    if (!castChecksPass(spellId, targetGuid)) return;
    // The repeat of Auto Shot / Shoot starts only with the cast sent
    // (sendPlayerCast: 0x0080ac90 -> 0x00805330 -> 0x007fa2e0), so a Shoot
    // refused before it - no wand (V581 c), no or a dead unit (T591) -
    // starts none.
    playCastActivateSound(spellId, 0);

    // A spell that wants a place on the ground waits for it (0x0080c790).
    if (armGroundTarget(spellId, 0)) return;

    // Another spell pressed while a cast runs is not held back: neither
    // 0x0080cce0 nor 0x0080ac90 asks after the running cast, so it is sent,
    // and the server answers SPELL_FAILED_SPELL_IN_PROGRESS (or, for one it
    // lets through, interrupts the channel itself). Nothing is kept for when
    // the cast ends: 3.3.5 has no spell queue.

    // Spells cast at an item - Disenchant, Prospecting, Milling, the enchant
    // formulas - carry TARGET_FLAG_ITEM in Spell.dbc's Targets. Sending one with
    // no item in SpellCastTargets is what made the server answer "can't be
    // disenchanted": it evaluated the question against nothing. Arm the same
    // item-picking cursor an enchanting scroll uses and send the cast once the
    // player chooses.
    constexpr uint32_t kSpellTargetFlagItem = 0x10;
    if ((getSpellTargetFlags(spellId) & kSpellTargetFlagItem) != 0) {
        // 0x0080c790: a temporary enchantment of the player's (Attributes
        // 0x200) goes on the weapon in hand without asking; with none in the
        // main hand to fall back on, MAINHAND_EMPTY (0x0080cce0).
        if (const uint64_t weapon = enchantWeapon(spellId); weapon != 0) {
            // A weapon bound but still tradeable (0x00708520 without
            // 0x00708b40) asks first, unless this is the answer: the item and
            // spell kept (0x00513a10, 0x00513a00), the cast dropped (0x00805100)
            // and END_BOUND_TRADEABLE 'spellenchant'.
            const uint32_t flags = owner_.getItemFieldFlags(weapon);
            if (!boundTradeableConfirmed_ && (flags & 0x1u) != 0 && (flags & 0x100u) != 0) {
                boundTradeableSpell_ = spellId;
                if (owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("END_BOUND_TRADEABLE", {"spellenchant"});
                return;
            }
            sendPlayerCast(spellId, 0, weapon);
            return;
        }
        if (const auto it = owner_.spellNameCacheRef().find(spellId);
            it != owner_.spellNameCacheRef().end() &&
            unit_target::noUnitFailure(it->second.attr, it->second.attrEx5, 0, true,
                                       owner_.getEquipSlotGuid(static_cast<int>(EquipSlot::MAIN_HAND)) != 0,
                                       false) == unit_target::kFailedMainhand) {
            refuseOwnCast(spellId, unit_target::kFailedMainhand,
                          castFailureMessage(owner_, spellId, unit_target::kFailedMainhand, -1, 0, 0));
            return;
        }
        if (owner_.isAwaitingItemTarget()) {
            // Not said: the interface has no such line.
            return;
        }
        owner_.beginSpellItemTargeting(spellId, getSpellName(spellId));
        return;
    }

    // 0x0080c790: the unit it goes at - none, the one asked, the player by
    // autoSelfCast - or the cursor holds it for one (0x0080cce0). Without
    // Spell.dbc, at what is selected.
    if (owner_.spellNameCacheRef().count(spellId) == 0) {
        if (unit_target::askedNoUnit(targetGuid)) return;
        sendPlayerCast(spellId, targetGuid != 0 ? targetGuid : owner_.getTargetGuid());
        return;
    }
    castAtUnits(spellId, owner_.getPlayerGuid(), targetGuid);
}

void SpellHandler::playCastActivateSound(uint32_t spellId, uint64_t itemGuid) {
    // 0x0080cce0, once the cast is past its checks: an item's own use sound
    // (its ItemGroupSounds' third, 0x004d0020(2)), else GAMEABILITYACTIVATE
    // for an ability (Attributes 0x10) and GAMESPELLACTIVATE for the rest.
    auto* ac = owner_.services().audioCoordinator;
    auto* sfx = ac ? ac->getUiSoundManager() : nullptr;
    if (!sfx) return;
    if (itemGuid != 0) {
        const uint32_t entry = owner_.getItemEntryByGuid(itemGuid);
        const auto* info = entry != 0 ? owner_.getItemInfo(entry) : nullptr;
        if (info && info->valid) sfx->playItemSound(info->displayInfoId, 2);
        return;
    }
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const uint32_t attr = it != owner_.spellNameCacheRef().end() ? it->second.attr : 0u;
    sfx->playByName((attr & 0x10u) != 0 ? "GAMEABILITYACTIVATE" : "GAMESPELLACTIVATE");
}

bool SpellHandler::castAtGameObject(uint32_t spellId, uint64_t gameObjectGuid, uint64_t itemGuid,
                                    uint8_t bag, uint8_t slot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return false;
    // 0x0080cce0, as castSpell: nothing from a seat that holds the caster;
    // the repeating spell cast again turns the repeat off; another one stops
    // a wand's.
    if (owner_.heldBySeat(owner_.getPlayerGuid())) return false;
    if (owner_.isAutoRepeating() && spellId == owner_.autoRepeatSpellId()) {
        owner_.stopAutoRepeat(true);
        return false;
    }
    if (owner_.isAutoRepeating() && (owner_.getSpellAttributesEx2(spellId) & 0x20u) == 0) {
        const auto rit = owner_.spellNameCacheRef().find(owner_.autoRepeatSpellId());
        if (rit != owner_.spellNameCacheRef().end() && rit->second.equippedItemClass == 2 &&
            (rit->second.equippedItemSubClassMask & 0x80000u) != 0)
            owner_.stopAutoRepeat(true);
    }
    cancelGroundTargeting();
    if (!castChecksPass(spellId, 0, itemGuid)) return false;
    playCastActivateSound(spellId, itemGuid);
    // T550: sent through 0x0080ac90 as any cast, so the player stands, gets
    // down and leaves a form first (a node mined from the mount).
    readyPlayerForCast(spellId);
    // The record's own count (0x00805010 via 0x0080cce0, never 0), written
    // by 0x0080ac90 for the spell's cast as for an item's use (T621: the
    // spell went with 0 and was kept nowhere).
    const uint8_t castCount = nextCastCount();
    if (itemGuid != 0) {
        owner_.getSocket()->send(UseItemPacket::build(bag, slot, itemGuid, spellId, 0, 0, gameObjectGuid, 0, 0,
                                                      castCount));
        itemUseSent(castCount, spellId, 0, itemGuid);  // 0x0080ac90, Spell_C +0x8
    } else {
        owner_.getSocket()->send(owner_.getPacketParsers()
                                     ? owner_.getPacketParsers()->buildCastGameObjectSpell(spellId, gameObjectGuid, castCount)
                                     : CastSpellPacket::buildGameObjectTarget(spellId, gameObjectGuid, castCount));
        castSent(spellId, owner_.getPlayerGuid(), gameObjectGuid);
    }
    // 0x0080ac90's UNIT_SPELLCAST_SENT (0x143): the target object (+0x30) is
    // the game object, named by 0x0074d750 (hi 0xf010: the game object
    // cache's name), UNKNOWNOBJECT when it has none.
    if (spellId != 0 && owner_.addonEventCallbackRef()) {
        std::string targetName;
        if (auto e = owner_.getEntityManager().getEntity(gameObjectGuid);
            e && e->getType() == ObjectType::GAMEOBJECT)
            targetName = static_cast<const GameObject*>(e.get())->getName();
        if (targetName.empty()) targetName = interfaceString("UNKNOWNOBJECT", "Unknown");
        owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SENT",
            {"player", owner_.getSpellName(spellId), owner_.getSpellRank(spellId), targetName});
    }
    sayCurrentCastChanged(owner_.getPlayerGuid(), castCount);  // 0x0053b480
    return true;
}

void SpellHandler::endBoundTradeableSpell() {
    // 0x005233d0 'spellenchant': only with a spell held (0xbd08e0), cast
    // again with the question answered (0x0080da40(spell, 0, item, 1)) and
    // let go.
    const uint32_t spellId = boundTradeableSpell_;
    if (spellId == 0) return;
    boundTradeableSpell_ = 0;
    boundTradeableConfirmed_ = true;
    castSpell(spellId, 0);
    boundTradeableConfirmed_ = false;
}

uint64_t SpellHandler::enchantWeapon(uint32_t spellId) const {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end() || (it->second.attr & 0x200u) == 0) return 0;
    const auto& e = it->second;
    // The equipped weapons (0x00754390 with 15, 16), each with its
    // temporary enchantment and the time it has left.
    const auto weapon = [&](EquipSlot slot, uint64_t& guid) {
        unit_target::HandWeapon w;
        guid = owner_.getEquipSlotGuid(static_cast<int>(slot));
        const auto item = owner_.onlineItemsRef().find(guid);
        if (guid == 0 || item == owner_.onlineItemsRef().end()) return w;
        w.present = true;
        if (const auto* info = owner_.getItemInfo(item->second.entry)) {
            w.itemClass = info->itemClass;
            w.subClass = info->subClass;
        }
        w.tempEnchant = item->second.temporaryEnchantId;
        // The item's own temporary slot's time left (0x00707120 with 1).
        w.remaining = static_cast<int32_t>(owner_.itemEnchantTimeLeft(guid, 1));
        return w;
    };
    uint64_t mainGuid = 0, offGuid = 0;
    const auto main = weapon(EquipSlot::MAIN_HAND, mainGuid);
    const auto off = weapon(EquipSlot::OFF_HAND, offGuid);
    // The first ENCHANT_ITEM_TEMPORARY (54) effect a weapon takes.
    for (int k = 0; k < 3; ++k) {
        if (e.effectIds[k] != 54) continue;
        switch (unit_target::enchantHand(static_cast<uint32_t>(e.equippedItemClass), e.equippedItemSubClassMask,
                                         e.effectMiscValues[k], main, off)) {
            case unit_target::Hand::Main: return mainGuid;
            case unit_target::Hand::Off: return offGuid;
            case unit_target::Hand::None: break;
        }
    }
    return 0;
}

namespace {
/// The fields of an aura's spell row 0x00728500 and 0x0053d680 read.
template <class Cache>
std::optional<dispel_check::AuraSpell> dispelAuraSpell(const Cache& cache, uint32_t id) {
    const auto a = cache.find(id);
    if (id == 0 || a == cache.end()) return std::nullopt;
    dispel_check::AuraSpell s;
    s.attributes = a->second.attr;
    s.attributesEx = a->second.attrEx;
    s.attributesEx4 = a->second.attrEx4;
    s.dispel = a->second.dispelType;
    s.mechanic = a->second.mechanic;
    for (size_t k = 0; k < 3; ++k) {
        s.effect[k] = a->second.effectIds[k];
        s.effectMechanic[k] = a->second.effectMechanic[k];
    }
    return s;
}
}  // namespace

bool SpellHandler::auraIsStealable(uint64_t unit, uint32_t spellId, uint8_t flags) const {
    // 0x0053d680: the book's steal mask first; no spellsteal, nothing asked.
    const uint32_t mask = spellBookRecords().stealMask;
    if (mask == 0 || unit == 0) return false;
    loadSpellNameCache();
    const auto s = dispelAuraSpell(owner_.spellNameCacheRef(), spellId);
    if (!s) return false;
    return dispel_check::auraStealable(mask, unitMayAttack(owner_.getPlayerGuid(), unit), flags, *s);
}

uint8_t SpellHandler::removalRefusal(uint32_t spellId, uint64_t target) const {
    // 0x0080ac90 -> 0x00803500: a dispel, mechanic dispel or spellsteal
    // whose units hold nothing it could take is refused before it is sent.
    const auto& cache = owner_.spellNameCacheRef();
    const auto it = cache.find(spellId);
    if (it == cache.end()) return 0;
    const auto& e = it->second;
    const std::array<uint32_t, 3> effects{e.effectIds[0], e.effectIds[1], e.effectIds[2]};
    // The units: the caster where an effect targets it (TARGET_UNIT_CASTER
    // as A or B), then the unit aimed at.
    std::vector<uint64_t> units;
    for (int i = 0; i < 3; ++i) {
        if (e.implicitTargetsA[i] == 1 || e.implicitTargetsB[i] == 1) {
            units.push_back(owner_.getPlayerGuid());
            break;
        }
    }
    if (target != 0) units.push_back(target);
    auto& em = owner_.getEntityManager();
    const auto auraSpellOf = [&](uint32_t id) { return dispelAuraSpell(cache, id); };
    return dispel_check::refusal(effects, e.attrEx4, units.size(), [&](size_t u, size_t i) -> std::optional<bool> {
        const uint64_t guid = units[u];
        const auto unit = em.getEntity(guid);
        if (!unit || !unit->isUnit()) return std::nullopt;
        dispel_check::Side side = dispel_check::Side::Any;
        if ((e.attrEx & 0x10000u) == 0) {
            if (unitMayAttack(owner_.getPlayerGuid(), guid)) side = dispel_check::Side::Hostile;
            else if (unitMayAssist(owner_.getPlayerGuid(), guid)) side = dispel_check::Side::Friendly;
            else return std::nullopt;
        }
        // A charmed unit (descriptor +0x18, UNIT_FIELD_CHARMEDBY) that is not
        // a vehicle (guid high 0xF150).
        const bool charmed = entityGuidField(*unit, UF::UNIT_FIELD_CHARMEDBY) != 0 &&
                                 ((guid >> 32) & 0xF0F00000u) != 0xF0500000u;
        const std::vector<AuraSlot>* slots = guid == owner_.getPlayerGuid()   ? &playerAuras_
                                             : guid == owner_.getTargetGuid() ? &targetAuras_
                                                                              : getUnitAuras(guid);
        std::vector<dispel_check::Aura> auras;
        if (slots) {
            auras.reserve(slots->size());
            for (const auto& a : *slots) auras.push_back({a.flags, auraSpellOf(a.spellId)});
        }
        const uint32_t misc = e.effectMiscValues[i];
        const uint32_t dbcMask = dispel_check::spellDispelTypeMask(misc);
        return dispel_check::unitHasRemovable(auras, misc, side, effects[i] == dispel_check::kEffectDispelMechanic,
                                              effects[i] == dispel_check::kEffectStealBuff, charmed, dbcMask);
    });
}

void SpellHandler::readyPlayerForCast(uint32_t spellId) {
    // 0x0080ac90 before it sends: the player stands (0x0071a360) unless
    // Attributes 0x8000000, gets down (0x007412e0) unless Attributes
    // 0x1000000, and leaves a form the spell may not be cast in
    // (0x00726ce0) - what 0x00739650 let go on autoStand, autoDismount and
    // autoUnshift.
    if (const auto it = owner_.spellNameCacheRef().find(spellId); it != owner_.spellNameCacheRef().end()) {
        const auto& e = it->second;
        const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        if (player && player->isUnit()) {
            const uint16_t b1 = fieldIndex(UF::UNIT_FIELD_BYTES_1);
            if ((e.attr & 0x8000000u) == 0 && b1 != 0xFFFF && (player->getField(b1) & 0xFFu) != 0)
                owner_.setStandState(0);
            if ((e.attr & 0x1000000u) == 0 && owner_.isMounted()) owner_.dismount();
            const auto c = casterState(spellId, *player);
            if (cast_check::formFailure(checkSpellOf(e), c) == cast_check::kNotShapeshift) {
                // The form's aura: one that is SHAPESHIFT (36) to the form.
                for (const auto& a : playerAuras_) {
                    const auto f = a.spellId != 0 ? owner_.spellNameCacheRef().find(a.spellId)
                                                  : owner_.spellNameCacheRef().end();
                    if (f == owner_.spellNameCacheRef().end()) continue;
                    for (int k = 0; k < 3; ++k) {
                        if (f->second.effectAuraIds[k] == 36 && f->second.effectMiscValues[k] == c.form) {
                            cancelAura(a.spellId);
                            break;
                        }
                    }
                }
            }
            // 0x0080ac90: a spell applying aura 78 (Mounted) where the player
            // may not mount as it is shown (0x00721da0) leaves the form
            // first, where autoUnshift lets it (0x0071b130, 0x00726f30).
            owner_.unshiftForMountSpell(spellId);
        }
    }
}

void SpellHandler::sendPlayerCast(uint32_t spellId, uint64_t target, uint64_t item, bool atTradeSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x0080ac90 -> 0x00803500: nothing to dispel or steal, said through
    // 0x00808200 and not sent.
    if (item == 0) {
        if (const uint8_t refused = removalRefusal(spellId, target); refused != 0) {
            reportLocalCastFailure(spellId, refused);
            return;
        }
    }
    readyPlayerForCast(spellId);
    // Remembered so that, if this cast turns out to be what mounted the player,
    // the mount aura can be identified exactly rather than guessed at.
    if (!owner_.isMounted()) lastGroundCastSpellId_ = spellId;
    const bool fishingCast = spellclass::isFishingCast(spellId);
    // A spell that lands on you never turns you. Facing is worked out from the
    // vector between you and your target, and when the target is you that
    // vector is the gap between the position this client has moved you to and
    // the one the server last confirmed - which, while running, points
    // backwards along your own path.
    //
    // Face the target before casting any targeted spell (server checks facing arc).
    // Only with the Combat page's debug setting on:
    // the original client never turns the player to cast, and a target behind
    // them is refused as not in front.
    if (target != 0 && target != owner_.getPlayerGuid() && owner_.isAutoFaceTarget()) {
        auto entity = owner_.getEntityManager().getEntity(target);
        if (entity) {
            float dx = entity->getX() - owner_.movementInfoRef().x;
            float dy = entity->getY() - owner_.movementInfoRef().y;
            float lenSq = dx * dx + dy * dy;
            if (lenSq > 0.01f) {
                owner_.faceCanonicalYaw(std::atan2(-dy, dx));
            }
        }
    }
    // Heartbeat ensures the server has the updated orientation before the cast packet.
    if (target != 0 || fishingCast) {
        owner_.sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }

    network::Packet aimed;
    const TrajectoryCast how = item == 0 && !atTradeSlot
        ? buildTrajectoryCast(spellId, owner_.getPlayerGuid(), target, aimed) : TrajectoryCast::NotAimed;
    // Parked: sent when its held missile is let go (0x0080de60).
    if (how == TrajectoryCast::Refused || how == TrajectoryCast::Parked) return;
    // Every cast record has its count from the moment it is made (0x00805010
    // through 0x0080cce0), and 0x0080ac90 writes it whatever the targets - an
    // item, or the trade slot (0x1000, slot 6), too.
    auto packet = how == TrajectoryCast::Built ? aimed
        : atTradeSlot ? CastSpellPacket::buildTradeItemTarget(spellId, nextCastCount())
        : item != 0
        ? (owner_.getPacketParsers() ? owner_.getPacketParsers()->buildCastSpellOnItem(spellId, item, nextCastCount())
                                     : CastSpellPacket::buildItemTarget(spellId, item, nextCastCount()))
        : owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildCastSpell(spellId, target, nextCastCount())
        : CastSpellPacket::build(spellId, target, nextCastCount());
    LOG_DEBUG("CMSG_CAST_SPELL: spellId=", spellId, " target=0x", std::hex, target, std::dec,
              " castCount=", static_cast<int>(castCount_), " packetSize=", packet.getSize());
    // 0x0080ac90 -> 0x00805330: with no cast of the player's going (+0xa60)
    // and the cast not aimed (+0x139), 0x007fa2e0 as the cast is made.
    const bool castGoing = casting_;
    owner_.getSocket()->send(packet);
    LOG_INFO("Casting spell: ", spellId, " on 0x", std::hex, item != 0 ? item : target, std::dec);
    castSent(spellId, owner_.getPlayerGuid(), target);
    if (!castGoing && how != TrajectoryCast::Built && item == 0 && target != 0)
        owner_.clickToMoveCastSent(spellId, target);

    // The cast routine (0x0080ac90) ends a cast with UNIT_SPELLCAST_SENT (323),
    // and its shape is four strings: the literal "player", the spell's name, its
    // rank, and the name the cast was aimed at - the empty string when the guid
    // names nothing (0x0074d750 answers the name through the name cache, and
    // DAT_009e14ff is the empty one). No spell id: that is a later expansion's
    // argument. It is fired only when the cast's caster is the local player
    // (0x004cee50 compares the two), so a pet's cast sends none.
    //
    // The one reader of this in the shipped interface is the cast-sequence
    // manager (chatframe.lua:723-748): it takes unit, name, rank and matches the
    // spell name - lower-cased, with "()" and "(rank)" variants - against every
    // sequence's own list. With a target name where the spell name belongs and
    // a number where the rank belongs, nothing ever matched and no sequence
    // could start.
    if (owner_.addonEventCallbackRef()) {
        std::string targetName;
        if (target != 0) targetName = owner_.lookupName(target);
        owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SENT",
            {"player", owner_.getSpellName(spellId), owner_.getSpellRank(spellId), targetName});
    }
    // Then 0x00805330 -> 0x007fa2e0: a spell with AttributesEx2 0x20 repeats
    // (+0xa38 0x200 while it does, which the ranged readies read, 0x00714f90)
    // - only for a cast that went out, so one refused by the client's own
    // checks (no wand, no or a dead unit: T591) starts no repeat. The repeat
    // spell set (0x00800a00) says START_AUTOREPEAT_SPELL when it changes.
    if ((owner_.getSpellAttributesEx2(spellId) & 0x20u) != 0) owner_.startAutoRepeat(spellId);
    // And 0x00805330's close: the bars' state and the current cast (0x0053b480).
    sayCurrentCastChanged(owner_.getPlayerGuid(), castCount_);
}

bool SpellHandler::castChecksPass(uint32_t spellId, uint64_t targetGuid, uint64_t itemGuid) {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return true;
    const auto& e = it->second;
    // 0x0080cce0 -> 0x008091d0(show 1), before the unit is asked and before
    // any cursor: a totem, tool or reagent not carried fails the cast here,
    // said (0x00808200), so nothing is sent and no target is waited for
    // (T438). Not for an item cast whose item carries flag 0x10000000.
    {
        const uint32_t itemEntry = itemGuid != 0 ? owner_.getItemEntryByGuid(itemGuid) : 0u;
        const auto* item = itemEntry != 0 ? owner_.getItemInfo(itemEntry) : nullptr;
        const auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        if (self && !(item && (item->itemFlags & 0x10000000u) != 0)) {
            uint32_t arg = 0;
            if (const uint8_t code = toolsMissing(spellId, *self, arg); code != 0) {
                showNamedCastFailure(spellId, code, static_cast<int32_t>(e.powerType), arg);
                return false;
            }
        }
        // ... then 0x008093d0(ammo 1, show 1): the weapon the spell wants
        // and its ammunition.
        if (self) {
            uint32_t arg = 0, arg2 = 0;
            if (const uint8_t code = weaponMissing(spellId, *self, arg, arg2); code != 0) {
                refuseOwnCast(spellId, code,
                              castFailureMessage(owner_, spellId, code, static_cast<int32_t>(e.powerType), arg, arg2));
                return false;
            }
        }
    }
    // 0x00809610: the unit asked - the cast's, else the target - where the
    // spell may take it (Targets with each effect's ImplicitTargetA, the pet
    // for TARGET_UNIT_PET), held to the spell's reach (0x007ff480,
    // 0x00803850) and refused, said, outside it.
    const uint64_t asked = targetGuid != 0 ? targetGuid : owner_.getTargetGuid();
    const auto kinds = unit_target::reachKinds(e.targetFlags, e.implicitTargetsA);
    const uint64_t unit = kinds.pet ? owner_.getPetGuid() : asked;
    if (kinds.mask != 0 && unit != 0 && !unit_target::askedNoUnit(unit) && takeUnit(spellId, owner_.getPlayerGuid(), unit, kinds.mask, true).outOfReach)
        return false;
    // 0x00739650.
    const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (!player || !player->isUnit()) return true;
    auto caster = casterState(spellId, *player);
    if (itemGuid != 0) {
        // 0x00739650 with an item: no spell history (0x43) and no power
        // (0x55) - the item leg's history (0x008090c0, 0x2d) is the
        // caller's, asked before.
        caster.notReady = false;
        caster.enoughPower = true;
    }
    const auto r = cast_check::check(checkSpellOf(e), caster);
    switch (r.error) {
        case cast_check::GameError::SpellAlreadyKnown:
            // ERR_SPELL_ALREADY_KNOWN_S with the spell's name (0x005216f0 0x36).
            owner_.addUIError(interfaceFormat("ERR_SPELL_ALREADY_KNOWN_S", "You already know %s.",
                                              {getSpellName(r.errorSpell)}));
            owner_.playGameErrorSound("ERR_SPELL_ALREADY_KNOWN_S");
            return false;
        case cast_check::GameError::TameFailedTooMany:
            // 0x00800390(2): ERR_TAME_FAILED with PETTAME_TOOMANY.
            owner_.addUIError(interfaceFormat("ERR_TAME_FAILED", "%s",
                                              {interfaceString("PETTAME_TOOMANY", "You have too many pets.")}));
            return false;
        case cast_check::GameError::None: break;
    }
    if (r.code == 0) return true;
    refuseOwnCast(spellId, r.code,
                  castFailureMessage(owner_, spellId, r.code, static_cast<int32_t>(e.powerType), r.arg));
    return false;
}

uint32_t SpellHandler::classSpellFamily() const {
    // The class's spell family, ChrClasses SpellClassSet (+0x20, WotLK
    // column 56; 22 in TBC's file, 14 in Classic's), set when the player
    // enters the world (0x008007a0, 0x00d397b4).
    const uint8_t classId = owner_.getPlayerClass();
    if (classSpellFamilyFor_ != classId) {
        classSpellFamilyFor_ = classId;
        classSpellFamily_ = 0;
        auto* am = core::Application::getInstance().getAssetManager();
        auto classes = am ? am->loadDBCOptional("ChrClasses.dbc") : nullptr;
        const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("ChrClasses") : nullptr;
        const uint32_t field = layout ? layout->tryField("SpellClassSet") : 0xFFFFFFFF;
        const int32_t row = classes && field < classes->getFieldCount() ? classes->findRecordById(classId) : -1;
        if (row >= 0) classSpellFamily_ = classes->getUInt32(static_cast<uint32_t>(row), field);
    }
    return classSpellFamily_;
}

bool SpellHandler::historyHeld(uint32_t spellId, uint32_t itemId, uint32_t category) const {
    // 0x00807da0: an entry of the spell's from the item (none: 0) with a
    // cooldown, or of the category the spell is in (the item's own where
    // it gives one), its cooldown held until an event.
    for (const auto& e : playerHistory_.entries()) {
        if (!e.onHold) continue;
        if (e.spellId == spellId && e.itemId == itemId) return true;
        if (e.category == category && e.categoryDuration != 0) return true;
    }
    return false;
}

bool SpellHandler::toolsCarried(uint32_t spellId, const Entity& player) const {
    uint32_t arg = 0;
    return toolsMissing(spellId, player, arg) == 0;
}

uint8_t SpellHandler::toolsMissing(uint32_t spellId, const Entity& player, uint32_t& arg) const {
    arg = 0;
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return 0;
    const auto& e = it->second;
    const auto& inv = owner_.getInventory();
    // 0x008091d0: each Totem carried (0x00754a20) ...
    for (const uint32_t totem : e.totems) {
        if (totem != 0 && inv.countCarried(totem) == 0) {
            arg = totem;
            return kCastResultTotems;
        }
    }
    // ... each TotemCategory met by what is carried: items whose own
    // category is of its type, their masks together covering its mask
    // (0x007548f0 -> 0x007541f0; TotemCategory.dbc type 18, mask 19).
    for (const uint32_t cat : e.totemCategories) {
        if (cat != 0 && !carriesTotemCategory(cat)) {
            arg = cat;
            return kCastResultTotemCategory;
        }
    }
    if (reagentsFree(spellId, player)) return 0;
    // Each reagent carried in its count - one more where the reagent is an
    // item whose own spell this is, with charges.
    constexpr uint8_t kSpellFailedReagents = 100;
    for (const auto& r : e.reagents) {
        if (r.itemId == 0) continue;
        uint32_t need = r.count;
        if (const auto* info = owner_.getItemInfo(r.itemId)) {
            for (const auto& sp : info->spells)
                if (sp.spellId == spellId && sp.charges != 0) ++need;
        }
        if (inv.countCarried(r.itemId) < need) {
            arg = r.itemId;
            return kSpellFailedReagents;
        }
    }
    return 0;
}

bool SpellHandler::reagentsFree(uint32_t spellId, const Entity& player) const {
    const auto own = owner_.spellNameCacheRef().find(spellId);
    if (own == owner_.spellNameCacheRef().end()) return false;
    const auto& e = own->second;
    // 0x00800d60: no reagents prepared (UNIT_FLAG 0x20 with AttributesEx5
    // 0x2), or for a spell of the class's family PLAYER_NO_REAGENT_COST
    // names.
    const uint16_t flagsIdx = fieldIndex(UF::UNIT_FIELD_FLAGS);
    const uint32_t unitFlags = flagsIdx != 0xFFFF ? player.getField(flagsIdx) : 0u;
    bool free = (unitFlags & 0x20u) != 0 && (e.attrEx5 & 0x2u) != 0;
    if (!free && e.spellFamily != 0 && e.spellFamily == classSpellFamily()) {
        const uint16_t mask = fieldIndex(UF::PLAYER_NO_REAGENT_COST_1);
        for (uint16_t w = 0; mask != 0xFFFF && w < 3 && !free; ++w)
            free = (player.getField(static_cast<uint16_t>(mask + w)) & e.spellFamilyFlags[w]) != 0;
    }
    return free;
}

const ItemQueryResponseData* SpellHandler::equippedMatch(uint32_t spellId, const Entity& player, uint32_t slots) const {
    const auto own = owner_.spellNameCacheRef().find(spellId);
    if (own == owner_.spellNameCacheRef().end()) return nullptr;
    const auto& e = own->second;
    const auto field = [&](UF f) {
        const uint16_t i = fieldIndex(f);
        return i != 0xFFFF ? player.getField(i) : 0u;
    };
    const uint32_t flags = field(UF::UNIT_FIELD_FLAGS), flags2 = field(UF::UNIT_FIELD_FLAGS_2);
    if ((flags & 0x200000u) != 0) slots &= ~0x8000u;
    if ((flags2 & 0x80u) != 0) slots &= ~0x10000u;
    if ((flags2 & 0x400u) != 0) slots &= ~0x20000u;
    for (int slot = 0; slot < 0x17; ++slot) {
        if ((slots & (1u << slot)) == 0) continue;
        const auto it = owner_.onlineItemsRef().find(owner_.getEquipSlotGuid(slot));
        if (it == owner_.onlineItemsRef().end()) continue;
        if (it->second.maxDurability != 0 && it->second.curDurability == 0) continue;
        const auto* info = owner_.getItemInfo(it->second.entry);
        if (info && static_cast<int32_t>(info->itemClass) == e.equippedItemClass &&
            (e.equippedItemSubClassMask & (1u << (info->subClass & 31))) != 0)
            return info;
    }
    return nullptr;
}

SpellHandler::TooltipEquipped SpellHandler::tooltipEquipped(uint32_t spellId) const {
    TooltipEquipped out;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return out;
    const auto& e = it->second;
    if ((e.targetFlags & 0x10u) != 0 || e.equippedItemClass < 0 || e.equippedItemSubClassMask == 0) return out;
    auto* am = owner_.services().assetManager;
    const auto cls = static_cast<uint32_t>(e.equippedItemClass);
    if (auto m = am ? am->loadDBCOptional("ItemSubClassMask.dbc") : nullptr; m && m->getFieldCount() >= 3) {
        for (uint32_t r = 0; r < m->getRecordCount() && out.names.empty(); ++r) {
            if (m->getUInt32(r, 0) == cls && m->getUInt32(r, 1) == e.equippedItemSubClassMask) out.names = m->getString(r, 2);
        }
    }
    if (out.names.empty()) {
        if (auto sub = am ? am->loadDBCOptional("ItemSubClass.dbc") : nullptr; sub && sub->getFieldCount() > 27) {
            for (uint32_t r = 0; r < sub->getRecordCount(); ++r) {
                if (sub->getUInt32(r, 0) != cls || (e.equippedItemSubClassMask & (1u << (sub->getUInt32(r, 1) & 31))) == 0)
                    continue;
                std::string named = sub->getString(r, 27);  // VerboseName, else DisplayName
                if (named.empty()) named = sub->getString(r, 10);
                if (!out.names.empty()) out.names += ", ";
                out.names += named;
            }
        }
    }
    // The hand AttributesEx3 names, else anywhere; both hands for 0x1000400.
    if (const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        const uint32_t slots = (e.attrEx3 & 0x400u) != 0 ? 0x8000u : (e.attrEx3 & 0x1000000u) != 0 ? 0x10000u : 0xFFFFFFFFu;
        out.equipped = equippedMatch(spellId, *player, slots) != nullptr;
        if ((e.attrEx3 & 0x1000400u) == 0x1000400u && !equippedMatch(spellId, *player, 0x10000u)) out.equipped = false;
    }
    return out;
}

SpellHandler::TooltipForms SpellHandler::tooltipForms(uint32_t spellId, uint64_t caster) const {
    TooltipForms out;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return out;
    const auto& e = it->second;
    if (e.stances[0] == 0 && e.stances[1] == 0) return out;
    const auto bit = [&](int k) { return k >= 0 && k < 64 && (e.stances[k >> 5] & (1u << (k & 31))) != 0; };
    // SpellShapeshiftForm row k is form k + 1, as Stances' bit k is.
    if ((e.attrEx2 & 0x80000u) == 0) {
        auto* am = owner_.services().assetManager;
        out.names = cast_failure::formNames((am ? am->loadDBCOptional("SpellShapeshiftForm.dbc") : nullptr).get(), e.stances);
    }
    const auto player = owner_.getEntityManager().getEntity(caster ? caster : owner_.getPlayerGuid());  // the pet's for a pet action
    if (!player) return out;
    const uint16_t b2 = fieldIndex(UF::UNIT_FIELD_BYTES_2);
    const auto form = static_cast<uint8_t>((b2 != 0xFFFF ? player->getField(b2) : 0u) >> 24);
    out.met = bit(static_cast<int>(form) - 1) ||
              ((e.attrEx2 & 0x80000u) != 0 && !inShapeshiftForm(form, owner_.shapeshiftFormRow(form))) ||
              playerAuraAffects(275, spellId);
    return out;
}

SpellHandler::TooltipReputation SpellHandler::tooltipReputation(uint32_t spellId) const {
    TooltipReputation out;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end() || it->second.minFactionId == 0) return out;
    const auto& e = it->second;
    out.faction = e.minFactionId;
    out.rank = e.minReputation < 8 ? e.minReputation : 7;
    const uint32_t i = owner_.getRepListIdByFactionId(e.minFactionId);
    const auto& all = owner_.getInitialFactions();
    const int32_t standing = i < 0x80 && i < all.size() ? all[i].standing : 0;
    out.met = standing >= cast_check::kRankStart[out.rank];
    return out;
}

bool SpellHandler::tooltipNoReagents(uint32_t spellId) const {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    return it != owner_.spellNameCacheRef().end() && player && reagentsFree(spellId, *player);
}

bool SpellHandler::weaponCarried(uint32_t spellId, const Entity& player) const {
    uint32_t arg = 0, arg2 = 0;
    return weaponMissing(spellId, player, arg, arg2) == 0;
}

uint8_t SpellHandler::weaponMissing(uint32_t spellId, const Entity& player, uint32_t& arg, uint32_t& arg2) const {
    arg = arg2 = 0;
    const auto own = owner_.spellNameCacheRef().find(spellId);
    if (own == owner_.spellNameCacheRef().end()) return 0;
    const auto& e = own->second;
    // 0x008093d0: no item wanted (Targets 0x10, no EquippedItemClass or
    // subclasses) ...
    if ((e.targetFlags & 0x10u) != 0 || e.equippedItemClass < 0 || e.equippedItemSubClassMask == 0) return 0;
    const auto field = [&](UF f) {
        const uint16_t i = fieldIndex(f);
        return i != 0xFFFF ? player.getField(i) : 0u;
    };
    // ... else one in the slots it looks in (0x006de230): the main hand for
    // AttributesEx3 0x400, the off hand for 0x1000000, the ranged slot for
    // a ranged spell (Attributes 0x2), else any - not a hand disarmed, nor a
    // broken item.
    const auto found = [&](uint32_t slots) { return equippedMatch(spellId, player, slots); };
    uint32_t slots = 0xFFFFFFFFu;
    if ((e.attrEx3 & 0x400u) != 0) slots = 0x8000u;
    else if ((e.attrEx3 & 0x1000000u) != 0) slots = 0x10000u;
    else if ((e.attr & 0x2u) != 0) slots = 0x20000u;
    const auto* weapon = found(slots);
    // Refused with the class and mask: _MAINHAND for 0x400, else _OFFHAND
    // for 0x1000000, else EQUIPPED_ITEM_CLASS.
    const auto refuse = [&](uint8_t code) {
        arg = static_cast<uint32_t>(e.equippedItemClass);
        arg2 = e.equippedItemSubClassMask;
        return code;
    };
    if (!weapon) return refuse((e.attrEx3 & 0x400u) != 0 ? 0x1e : (e.attrEx3 & 0x1000000u) != 0 ? 0x1f : 0x1d);
    // Both hands wanted (AttributesEx3 0x1000400): the off hand too.
    if ((e.attrEx3 & 0x1000400u) == 0x1000400u && !found(0x10000u)) return refuse(0x1f);
    // Its ammunition, where its ItemSubClass row (Flags 0x10: thrown) does
    // not do without: PLAYER_AMMO_ID put in, and some carried.
    auto* am = core::Application::getInstance().getAssetManager();
    if (auto sub = am ? am->loadDBCOptional("ItemSubClass.dbc") : nullptr; sub && sub->getFieldCount() > 4) {
        for (uint32_t r = 0; r < sub->getRecordCount(); ++r) {
            if (sub->getUInt32(r, 0) != weapon->itemClass || sub->getUInt32(r, 1) != weapon->subClass) continue;
            if ((sub->getUInt32(r, 4) & 0x10u) != 0) return 0;
            break;
        }
    }
    if (weapon->ammoType == 0) return 0;
    const uint32_t ammo = field(UF::PLAYER_AMMO_ID);
    if (ammo != 0 && owner_.getInventory().countCarried(ammo) != 0) return 0;
    arg = weapon->ammoType;
    constexpr uint8_t kSpellFailedNoAmmo = 0x34;
    return kSpellFailedNoAmmo;
}

bool SpellHandler::spellUsable(uint32_t spellId, const ItemQueryResponseData* item) {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (!player || !player->isUnit()) return false;
    const auto& e = it->second;
    namespace cc = cast_check;
    const cc::Caster c = casterState(spellId, *player);
    cc::Usable u;
    const uint16_t pf = fieldIndex(UF::PLAYER_FLAGS);
    u.playerFlags = pf != 0xFFFF ? player->getField(pf) : 0u;
    // vtable +0x128: dead, or a ghost (PLAYER_FLAGS 0x10).
    u.deadOrGhost = static_cast<const Unit&>(*player).getHealth() == 0 || (u.playerFlags & 0x10u) != 0;
    u.control = owner_.isServerMovementAllowed();
    // An item flagged 0x10000000 is used without the spell's tools.
    u.tools = (item && (item->itemFlags & 0x10000000u) != 0) || toolsCarried(spellId, *player);
    u.equipped = weaponCarried(spellId, *player);
    // 0x00513920: the combo points are on the target.
    u.comboPoints = owner_.getComboPoints() != 0 && owner_.getComboTarget() == owner_.getTargetGuid() &&
                    owner_.getTargetGuid() != 0;
    u.held = historyHeld(spellId, 0, e.category);
    // The target's aura states and spells (TargetAuraState [21], its Not
    // [23], TargetAuraSpell [25], ExcludeTargetAuraSpell [27]) and the side
    // its first effect wants. With autoSelfCast, no target, or a friend
    // wanted and the target no friend, the player stands for it.
    const auto spellKnown = [&](uint32_t id) { return id != 0 && owner_.spellNameCacheRef().count(id) != 0; };
    const uint32_t targetAuraSpell = difficultySpell(e.targetAuraSpell);
    const uint32_t excludeTargetAuraSpell = difficultySpell(e.excludeTargetAuraSpell);
    if (e.targetAuraState != 0 || e.targetAuraStateNot != 0 || spellKnown(targetAuraSpell) ||
        spellKnown(excludeTargetAuraSpell)) {
        auto& em = owner_.getEntityManager();
        auto target = owner_.getTargetGuid() != 0 ? em.getEntity(owner_.getTargetGuid()) : nullptr;
        if (target && !target->isUnit()) target = nullptr;
        const uint32_t a0 = e.implicitTargetsA[0];
        const bool friendWanted = a0 == 21 || a0 == 35 || a0 == 57 || a0 == 61;
        if (owner_.isAutoSelfCast() &&
            (!target || (friendWanted && !relationsOf(owner_, player, target, 0).mayAssist)))
            target = player;
        if (!target) {
            if (e.targetAuraState != 0 || spellKnown(targetAuraSpell)) u.target = false;
        } else {
            const uint16_t st = fieldIndex(UF::UNIT_FIELD_AURASTATE);
            const uint32_t states = st != 0xFFFF ? target->getField(st) : 0u;
            const auto hasState = [&](uint32_t s) { return (states & (1u << ((s - 1) & 31))) != 0; };
            const auto* auras = target->getGuid() == owner_.getPlayerGuid() ? &playerAuras_
                                                                            : getUnitAuras(target->getGuid());
            const auto carries = [&](uint32_t id) {
                if (!auras) return false;
                for (const auto& a : *auras)
                    if (a.spellId == id) return true;
                return false;
            };
            const bool lets = c.ignoresAuraState;
            if (e.targetAuraState != 0 && !hasState(e.targetAuraState) && !lets) u.target = false;
            if (e.targetAuraStateNot != 0 && hasState(e.targetAuraStateNot) && !lets) u.target = false;
            if (spellKnown(targetAuraSpell) && !carries(targetAuraSpell) && !lets) u.target = false;
            if (spellKnown(excludeTargetAuraSpell) && carries(excludeTargetAuraSpell) && !lets) u.target = false;
            const auto r = relationsOf(owner_, player, target, 0);
            if (a0 == 6 && !r.mayAttack) u.target = false;
            if (a0 == 21 && !r.mayAssist) u.target = false;
            if (a0 == 35 && (!r.inParty || !r.mayAssist)) u.target = false;
            if ((a0 == 57 || a0 == 61) && (!r.inRaid || !r.mayAssist)) u.target = false;
        }
    }
    return cc::usable(checkSpellOf(e), c, u);
}

unit_target::Range SpellHandler::spellReach(uint32_t spellId, const Entity& caster, const Entity* unit,
                                            bool friendly) const {
    const auto& e = owner_.spellNameCacheRef().find(spellId)->second;
    const int k = friendly ? 1 : 0;
    unit_target::RangeInput in;
    in.attr = e.attr;
    in.hasRow = e.hasRangeRow;
    in.rowFlags = e.rangeFlags;
    in.rowMin = std::max(0.0f, e.rangeMin[k]);
    in.rowMax = std::max(0.0f, e.rangeMax[k]);
    in.casterReach = caster.isUnit() ? static_cast<const Unit&>(caster).getCombatReach() : 0.0f;
    if ((e.attr & 0x2u) != 0 && caster.getGuid() == owner_.getPlayerGuid()) {
        const uint64_t guid = owner_.getEquipSlotGuid(static_cast<int>(EquipSlot::RANGED));
        const auto item = owner_.onlineItemsRef().find(guid);
        if (const auto* info = item != owner_.onlineItemsRef().end() ? owner_.getItemInfo(item->second.entry)
                                                                      : nullptr;
            info && info->valid)
            in.rangedModRange = info->rangedModRange;
    }
    if (unit && unit->isUnit()) {
        in.hasUnit = true;
        in.unitReach = static_cast<const Unit&>(*unit).getCombatReach();
        in.unitIsPlayer = unit->getType() == ObjectType::PLAYER;
        in.casterMoving = movingForReach(owner_, caster);
        in.unitMoving = movingForReach(owner_, *unit);
    }
    return unit_target::unitRange(in, [&](float m) {
        return spell_mods::apply(m, spellModifiers(spellId, spell_mods::kOpRange));
    });
}

unit_target::Range SpellHandler::spellReachAt(uint32_t spellId, uint64_t casterGuid, uint64_t unitGuid) const {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const auto caster = owner_.getEntityManager().getEntity(casterGuid);
    if (it == owner_.spellNameCacheRef().end() || !caster) return {};
    const auto unit = unitGuid != 0 ? owner_.getEntityManager().getEntity(unitGuid) : nullptr;
    const bool friendly = unit && unit->isUnit() ? owner_.unitMayAssist(casterGuid, unitGuid)
                                                 : owner_.getSpellTargetKind(spellId) == 1;
    return spellReach(spellId, *caster, unit.get(), friendly);
}

std::optional<unit_target::Range> SpellHandler::spellRange(uint32_t spellId, uint64_t casterGuid) const {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const auto caster = owner_.getEntityManager().getEntity(casterGuid);
    if (it == owner_.spellNameCacheRef().end() || !caster) return std::nullopt;
    // 0x00801650 with no unit: the friendly row for a spell aimed at
    // friends (0x007fe1b0 answering 1), else the hostile one.
    return spellReach(spellId, *caster, nullptr, owner_.getSpellTargetKind(spellId) == 1);
}

std::optional<unit_target::Range> SpellHandler::statedRange(uint32_t spellId, uint64_t casterGuid) const {
    auto range = spellRange(spellId, casterGuid);
    if (!range) return range;
    const auto& e = owner_.spellNameCacheRef().at(spellId);
    if (e.hasRangeRow && (e.rangeFlags & 1u) != 0) return unit_target::Range{};
    if (e.hasRangeRow && (e.rangeFlags & 2u) != 0)
        range->min = std::max(0.0f, e.rangeMin[owner_.getSpellTargetKind(spellId) == 1 ? 1 : 0]) + 5.0f;
    return range;
}

SpellHandler::TooltipCost SpellHandler::tooltipCost(uint32_t spellId, uint64_t caster) const {
    TooltipCost out;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const auto player = owner_.getEntityManager().getEntity(caster ? caster : owner_.getPlayerGuid());  // the pet's for a pet action
    if (it == owner_.spellNameCacheRef().end() || !player) return out;
    const auto& e = it->second;
    out.powerType = static_cast<int32_t>(e.powerType);
    out.powerDisplayId = e.powerDisplayId;
    out.cost = powerCost(spellId, *player, 0);
    // 0x007ff100: ManaPerSecond and its growth for each level past
    // BaseLevel, a positive one through the cost modifiers' percent (op 14).
    const uint16_t li = fieldIndex(UF::UNIT_FIELD_LEVEL);
    int32_t level = li != 0xFFFF ? static_cast<int32_t>(player->getField(li)) : 0;
    if (e.maxLevel > 0 && e.maxLevel < level) level = e.maxLevel;
    if (level < 0) level = 0;
    out.perSecond = (level - e.baseLevel) * e.manaPerSecondPerLevel + e.manaPerSecond;
    if (out.perSecond > 0) {
        if (const auto mods = spellModifiers(spellId, 14); mods.any) out.perSecond = mods.pct * out.perSecond / 100;
    }
    if (out.powerType == 5) {
        if (const auto* row = runeCostRow(e.runeCostId)) {
            out.runes = *row;
            out.hasRuneRow = true;
        }
    }
    return out;
}

SpellHandler::TooltipRange SpellHandler::tooltipRange(uint32_t spellId) const {
    TooltipRange out;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (it == owner_.spellNameCacheRef().end() || !player) return out;
    const auto& e = it->second;
    if ((e.attr & 0x404u) != 0 || (e.attrEx3 & 0x40000000u) != 0) return out;
    out.shown = true;
    // 0x007ff380 and 0x00800770(spell, 5): a melee row with no Range
    // modifier on the spell says MELEE_RANGE.
    if (e.hasRangeRow && (e.rangeFlags & 1u) != 0 && !spellModifiers(spellId, spell_mods::kOpRange).any) {
        out.melee = true;
        return out;
    }
    out.hostile = spellReach(spellId, *player, nullptr, false);
    out.friendly = spellReach(spellId, *player, nullptr, true);
    // 0x007ff3c0 / 0x007ff400: a ranged row's minimum, both ends, is the
    // row's own for the side the spell is aimed at (0x007fe1b0) and 5 more.
    if (e.hasRangeRow && (e.rangeFlags & 2u) != 0) {
        const int k = owner_.getSpellTargetKind(spellId) == 1 ? 1 : 0;
        const float m = (e.rangeFlags & 1u) != 0 ? 0.0f
                        : std::max(0.0f, e.rangeMin[k]) + ((e.rangeFlags & 0x7fffffffu) != 0 ? 5.0f : 0.0f);
        out.hostile.min = m;
        out.friendly.min = m;
    }
    return out;
}

std::optional<bool> SpellHandler::reachAnswer(uint32_t spellId, uint64_t casterGuid, uint64_t unitGuid) const {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    auto& em = owner_.getEntityManager();
    const auto caster = em.getEntity(casterGuid);
    // 0x00809610: the unit asked, else the target.
    if (unitGuid == 0) unitGuid = owner_.getTargetGuid();
    auto unit = unitGuid != 0 ? em.getEntity(unitGuid) : nullptr;
    if (it == owner_.spellNameCacheRef().end() || !caster || !unit) return std::nullopt;
    const auto& e = it->second;
    // Targets (low half) and what the effects' ImplicitTargetA add; a pet
    // wanted (5) and no plain unit puts the pet in its place.
    uint32_t m = e.targetFlags & 0xFFFFu;
    bool pet = false;
    for (const uint32_t a : e.implicitTargetsA) {
        switch (a) {
            case 1: m &= ~0x400u; break;
            case 5: pet = true; m &= ~0x8000u; break;
            case 6: case 53: m |= 0x80u; break;
            case 21: case 45: m |= 0x100u; break;
            case 23: m |= 0x800u; break;
            case 25: case 63: case 64: case 65: case 66: case 67: case 68: case 69: case 70: case 71: case 74:
            case 75: m |= 0x2u; break;
            case 26: m |= 0x4000u; break;
            case 35: m |= 0x8u; break;
            case 57: case 61: m |= 0x4u; break;
            default: break;
        }
    }
    if (pet && (m & 0x2u) == 0) {
        unit = owner_.getPetGuid() != 0 ? em.getEntity(owner_.getPetGuid()) : nullptr;
        if (!unit) return std::nullopt;
        m |= 0x2u;
    }
    const auto inReach = [&](const Entity& u, bool friendly) {
        const auto range = spellReach(spellId, *caster, &u, friendly);
        const glm::vec3 d(u.getX() - caster->getX(), u.getY() - caster->getY(), u.getZ() - caster->getZ());
        return unit_target::reachFailure(glm::dot(d, d), range) == 0;  // 0x00803850
    };
    if (unit->getType() == ObjectType::GAMEOBJECT) {
        if ((m & 0x4800u) == 0) return std::nullopt;
        return inReach(*unit, owner_.getSpellTargetKind(spellId) == 1);
    }
    // A corpse is not asked about here.
    if (!unit->isUnit()) return std::nullopt;
    if ((e.attrEx5 & 0x800u) != 0) {
        // 0x007ffc40: the unit, or its own target standing for it.
        const uint64_t itsGuid = entityGuidField(*unit, UF::UNIT_FIELD_TARGET_LO);
        auto its = itsGuid != 0 ? em.getEntity(itsGuid) : nullptr;
        if (its && !its->isUnit()) its = nullptr;
        const auto pick = unit_target::retarget(m, relationsOf(owner_, caster, unit, e.attrEx6), its != nullptr,
                                                its ? relationsOf(owner_, caster, its, e.attrEx6)
                                                    : unit_target::Relations{});
        if (pick == unit_target::Retarget::None) return std::nullopt;
        if (pick == unit_target::Retarget::ItsTarget) unit = its;
    }
    const uint32_t flags = entityField(*unit, UF::UNIT_FIELD_FLAGS);
    if ((flags & 0x10000u) != 0 && (e.attrEx6 & 0x1000000u) == 0) return std::nullopt;
    if (e.targetCreatureType != 0) {
        const uint32_t type = creatureTypeOf(owner_, *unit);
        if (type == 0 || (e.targetCreatureType & (1u << ((type - 1) & 31))) == 0) return std::nullopt;
    }
    const auto& un = static_cast<const Unit&>(*unit);
    const bool dead = un.getHealth() == 0;
    if (dead) {
        if ((un.getDynamicFlags() & 0x20u) == 0 && (m & 0x8600u) == 0 && (e.attrEx2 & 0x1u) == 0) return std::nullopt;
    } else if ((m & 0x400u) != 0) {
        return std::nullopt;
    }
    const auto r = relationsOf(owner_, caster, unit, e.attrEx6);
    const bool taken = ((m & 0x8u) != 0 && r.inParty && r.mayAssist) || ((m & 0x4u) != 0 && r.inRaid && r.mayAssist) ||
                       ((m & 0x100u) != 0 && r.mayAssistEx6) || ((m & 0x80u) != 0 && r.mayAttack) ||
                       ((m & 0x2u) != 0 && (flags & 0x100u) == 0);
    const bool isPlayer = unit->getType() == ObjectType::PLAYER;
    if (!taken) {
        // An ally's corpse (0x8000): a dead player or pet the caster may
        // help; an enemy's (0x200): a dead player it may not.
        if ((m & 0x8000u) != 0 && dead && (isPlayer || entityField(*unit, UF::UNIT_FIELD_PETNUMBER) != 0)) {
            if (!r.mayAssist) return std::nullopt;
        } else if ((m & 0x200u) == 0 || !dead || !isPlayer || r.mayAssist) {
            return std::nullopt;
        }
    }
    // 0x00803850 at the friendly row for a unit the caster may help
    // (0x00801650).
    return inReach(*unit, r.mayAssist);
}

bool SpellHandler::playerAuraAffects(uint32_t auraType, uint32_t spellId) const {
    const auto own = owner_.spellNameCacheRef().find(spellId);
    if (own == owner_.spellNameCacheRef().end()) return false;
    const auto& spell = own->second;
    // 0x007283a0: an aura of the player's of the type, its effect on, whose
    // class mask meets the spell's (0x007fdec0).
    for (const auto& a : playerAuras_) {
        if (a.spellId == 0) continue;
        const auto it = owner_.spellNameCacheRef().find(a.spellId);
        if (it == owner_.spellNameCacheRef().end() || it->second.spellFamily != spell.spellFamily) continue;
        for (int k = 0; k < 3; ++k) {
            if (it->second.effectAuraIds[k] != auraType || (a.flags & (1u << k)) == 0) continue;
            for (int w = 0; w < 3; ++w) {
                if ((it->second.effectClassMask[k][w] & spell.spellFamilyFlags[w]) != 0) return true;
            }
        }
    }
    return false;
}

bool SpellHandler::unitHasAuraType(uint64_t guid, uint32_t auraType) const {
    const auto* auras = guid == owner_.getPlayerGuid() ? &playerAuras_ : getUnitAuras(guid);
    if (!auras) return false;
    for (const auto& a : *auras) {
        if (a.spellId == 0) continue;
        const auto it = owner_.spellNameCacheRef().find(a.spellId);
        if (it == owner_.spellNameCacheRef().end()) continue;
        for (int k = 0; k < 3; ++k)
            if ((a.flags & (1u << k)) != 0 && it->second.effectAuraIds[k] == auraType) return true;
    }
    return false;
}

bool SpellHandler::channelCostsMana(const Unit& unit) const {
    const uint16_t ch = fieldIndex(UF::UNIT_CHANNEL_SPELL);
    const uint32_t spell = ch != 0xFFFF ? unit.getField(ch) : 0u;
    if (spell == 0) return false;
    const auto it = owner_.spellNameCacheRef().find(spell);
    return it != owner_.spellNameCacheRef().end() && (it->second.attrEx2 & 0x2000000u) == 0 &&
           it->second.powerType == 0 && powerCost(spell, unit, 0) > 0;
}

bool SpellHandler::enoughPower(uint32_t spellId, const Unit& unit) const {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return true;
    // 0x008017e0: the cost against the power as it is predicted
    // (0x0071c2e0) - health under it, runes by 0x005ee5b0.
    const int32_t type = static_cast<int32_t>(it->second.powerType);
    const int32_t cost = powerCost(spellId, unit, 0);
    if (type == -2) return cost < static_cast<int32_t>(unit.getHealth());
    if (type == 5) return runeCost(spellId).paid;
    if (type >= 0 && type < 7) return owner_.unitPower(unit, type) >= cost;
    return true;
}

int32_t SpellHandler::powerCost(uint32_t spellId, const Entity& player, int depth) const {
    const auto own = owner_.spellNameCacheRef().find(spellId);
    if (own == owner_.spellNameCacheRef().end()) return 0;
    const auto& e = own->second;
    // 0x008012f0 for the player: ManaCost, plus ManaCostPerLevel for each
    // level past BaseLevel (to MaxLevel), plus ManaCostPercentage of the
    // base power (0x0071b770).
    const auto field = [&](UF f, uint32_t offset = 0) {
        const uint16_t i = fieldIndex(f);
        return i != 0xFFFF ? player.getField(static_cast<uint16_t>(i + offset)) : 0u;
    };
    int32_t level = static_cast<int32_t>(field(UF::UNIT_FIELD_LEVEL));
    if (e.maxLevel > 0 && e.maxLevel < level) level = e.maxLevel;
    if (level < 0) level = 0;
    int32_t cost = (level - e.baseLevel) * e.manaCostPerLevel + e.manaCost;
    if (e.manaCostPct != 0) {
        int32_t base = 0;
        switch (static_cast<int32_t>(e.powerType)) {
            case 0: base = static_cast<int32_t>(field(UF::UNIT_FIELD_BASE_MANA)); break;
            case -2: base = static_cast<int32_t>(field(UF::UNIT_FIELD_BASE_HEALTH)); break;
            case 1: case 6: base = 1000; break;
            case 2: case 3: base = 100; break;
            case 5: base = 1; break;
            default: break;
        }
        cost += base * e.manaCostPct / 100;
    }
    // Attributes 0x400: a hundredth of the form's swing, else the weapon's
    // (the off hand's with AttributesEx3 0x1000000), 2000 where it has none
    // to use.
    if ((e.attr & 0x400u) != 0) {
        uint32_t swing = 0;
        const uint8_t form = static_cast<uint8_t>(field(UF::UNIT_FIELD_BYTES_2) >> 24);
        if (const auto* row = owner_.shapeshiftFormRow(form)) swing = row->combatRoundTime;
        if (swing == 0) {
            const bool offhand = (e.attrEx3 & 0x1000000u) != 0;
            const uint64_t guid = owner_.getEquipSlotGuid(static_cast<int>(offhand ? EquipSlot::OFF_HAND : EquipSlot::MAIN_HAND));
            const auto it = owner_.onlineItemsRef().find(guid);
            const bool disarmed = offhand ? (field(UF::UNIT_FIELD_FLAGS_2) & 0x80u) != 0
                                          : (field(UF::UNIT_FIELD_FLAGS) & 0x200000u) != 0;
            const auto* info = it != owner_.onlineItemsRef().end() ? owner_.getItemInfo(it->second.entry) : nullptr;
            // 0x006d71a0: not broken.
            const bool usable = it != owner_.onlineItemsRef().end() &&
                                (it->second.maxDurability == 0 || it->second.curDurability != 0);
            swing = info && usable && !disarmed ? info->delayMs : 2000u;
        }
        cost += static_cast<int32_t>(swing / 100);
    }
    // The school's cost modifier and multiplier, the least of its schools
    // (0x005ee050, 0x005ee0b0).
    int32_t mod = 0;
    float mult = 0.0f;
    bool any = false;
    for (uint32_t school = 0; school < 7; ++school) {
        if ((e.schoolMask & (1u << school)) == 0) continue;
        const int32_t m = static_cast<int32_t>(field(UF::UNIT_FIELD_POWER_COST_MODIFIER, school));
        float x = 0.0f;
        const uint32_t raw = field(UF::UNIT_FIELD_POWER_COST_MULTIPLIER, school);
        std::memcpy(&x, &raw, sizeof x);
        if (!any || m < mod) mod = m;
        if (!any || x < mult) mult = x;
        any = true;
    }
    cost = static_cast<int32_t>(std::nearbyint(static_cast<float>(mod + cost) * (mult + 1.0f)));
    // Cost modifiers (op 14).
    const auto mods = spellModifiers(spellId, 14);
    if (mods.any) cost = (cost + mods.flat) * mods.pct / 100;
    // SUMMON_ALL_TOTEMS (97): with it the totems on its action buttons
    // (from 132 on, flagged AttributesEx7 0x20).
    if (depth == 0) {
        for (int k = 0; k < 3; ++k) {
            if (e.effectIds[k] != 97) continue;
            const uint32_t first = e.effectMiscValues[k], count = e.effectMiscValuesB[k];
            if (first >= 12 || first + count >= 13) continue;
            for (uint32_t n = 0; n < count; ++n) {
                const auto& slot = owner_.getActionBar()[132 + first + n];
                if (slot.type != ActionBarSlot::SPELL || slot.id == 0) continue;
                const auto t = owner_.spellNameCacheRef().find(slot.id);
                if (t != owner_.spellNameCacheRef().end() && (t->second.attrEx7 & 0x20u) != 0)
                    cost += powerCost(slot.id, player, depth + 1);
            }
        }
    }
    return cost < 1 ? 0 : cost;
}

bool SpellHandler::hasCastTime(uint32_t spellId, const Entity& player) const {
    return castTimeMs(spellId, player) > 0;
}

int32_t SpellHandler::castTimeMs(uint32_t spellId, const Entity& player) const {
    const auto own = owner_.spellNameCacheRef().find(spellId);
    if (own == owner_.spellNameCacheRef().end()) return 0;
    const auto& e = own->second;
    // 0x007ff180: SpellCastTimes' base and per level past BaseLevel, at
    // least its minimum, through the cast time modifiers (op 10), the
    // casting speed unless an ability, a trade spell or AttributesEx3
    // 0x20000000, half a second more for a ranged one.
    if (!castTimesLoaded_) {
        castTimesLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (auto dbc = am && am->isInitialized() ? am->loadDBC("SpellCastTimes.dbc") : nullptr;
            dbc && dbc->isLoaded() && dbc->getFieldCount() >= 4) {
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                castTimes_[dbc->getUInt32(i, 0)] = {static_cast<int32_t>(dbc->getUInt32(i, 1)),
                                                    static_cast<int32_t>(dbc->getUInt32(i, 2)),
                                                    static_cast<int32_t>(dbc->getUInt32(i, 3))};
            }
        }
    }
    const auto row = castTimes_.find(e.castingTimeIndex);
    if (row == castTimes_.end()) return 0;
    const uint16_t levelIdx = fieldIndex(UF::UNIT_FIELD_LEVEL);
    int32_t level = levelIdx != 0xFFFF ? static_cast<int32_t>(player.getField(levelIdx)) : 0;
    if (e.maxLevel > 0 && e.maxLevel < level) level = e.maxLevel;
    int32_t t = (level - e.baseLevel) * row->second[1] + row->second[0];
    if (t < row->second[2]) t = row->second[2];
    const auto mods = spellModifiers(spellId, 10);
    if (mods.any) t = (t + mods.flat) * mods.pct / 100;
    if ((e.attr & 0x30u) == 0 && (e.attrEx3 & 0x20000000u) == 0 && t > 0) {
        const float speed = castSpeedOf(player);
        if (speed != 1.0f) t = static_cast<int32_t>(std::nearbyint(static_cast<float>(t) * speed));
    }
    if ((e.attr & 0x2u) != 0) {
        t += 500;
        // The player's own, with a weapon in the ranged slot: as long as the
        // ranged swing makes it against the weapon's own Delay.
        if (player.getGuid() == owner_.getPlayerGuid()) {
            const uint64_t guid = owner_.getEquipSlotGuid(static_cast<int>(EquipSlot::RANGED));
            const auto item = owner_.onlineItemsRef().find(guid);
            if (const auto* info = item != owner_.onlineItemsRef().end() ? owner_.getItemInfo(item->second.entry)
                                                                          : nullptr;
                info && info->valid) {
                t = addons::tooltip_rules::rangedCastTimeMs(t, entityField(player, UF::UNIT_FIELD_RANGEDATTACKTIME),
                                                            info->delayMs);
            }
        }
    }
    return t;
}

int32_t SpellHandler::playerCastTimeMs(uint32_t spellId, uint64_t caster) const {
    loadSpellNameCache();
    const auto player = owner_.getEntityManager().getEntity(caster ? caster : owner_.getPlayerGuid());  // the pet's for a pet action
    return player ? castTimeMs(spellId, *player) : 0;
}

cast_check::Caster SpellHandler::casterState(uint32_t spellId, const Entity& player) {
    const auto& e = owner_.spellNameCacheRef().find(spellId)->second;
    namespace cc = cast_check;
    const auto field = [&](UF f) {
        const uint16_t i = fieldIndex(f);
        return i != 0xFFFF ? player.getField(i) : 0u;
    };
    const auto& unit = static_cast<const Unit&>(player);
    cc::Caster c;
    c.mapType = owner_.currentMapInstanceType();
    // 0x00809000: the spell's history - its cooldown, its category's, its
    // global cooldown.
    c.notReady = playerCooldown(spellId).running;
    c.enoughPower = enoughPower(spellId, unit);
    // LEARN_SPELL's spell known, or one SkillLineAbility supersedes it with
    // (0x007260e0, 0x00726160).
    for (int k = 0; k < 3; ++k) {
        const uint32_t learn = e.effectTriggerSpell[k];
        if (e.effectIds[k] != 36 || learn == 0) continue;
        c.learnKnown[k] = knowsSpellOrSuccessor(learn);
    }
    c.hasCharm = entityGuidField(player, UF::UNIT_FIELD_CHARM) != 0;
    c.hasSummon = entityGuidField(player, UF::UNIT_FIELD_SUMMON) != 0;
    c.alive = unit.getHealth() > 0;
    c.playerBytes = static_cast<uint8_t>(field(UF::PLAYER_FIELD_BYTES) & 0xFFu);
    c.charmedByOther = entityGuidField(player, UF::UNIT_FIELD_CHARMEDBY) != 0;
    c.unitFlags = field(UF::UNIT_FIELD_FLAGS);
    // The holds' aura walks (0x00804430) over the player's auras.
    const cc::Spell cast = checkSpellOf(e);
    std::vector<cc::Spell> auraSpells;
    for (const auto& a : playerAuras_) {
        if (a.spellId == 0) continue;
        const auto it = owner_.spellNameCacheRef().find(a.spellId);
        if (it != owner_.spellNameCacheRef().end()) auraSpells.push_back(checkSpellOf(it->second));
    }
    const auto auras = [&](auto&& fn) {
        for (const auto& a : auraSpells)
            if (!fn(a)) return;
    };
    c.charm = cc::hold(cast, auras, {6u, 177u, 2u});
    c.stun = cc::hold(cast, auras, {12u});
    c.silence = cc::hold(cast, auras, {27u, 60u});
    c.pacify = cc::hold(cast, auras, {25u, 60u});
    c.fear = cc::hold(cast, auras, {7u});
    c.confuse = cc::hold(cast, auras, {5u});
    const uint32_t bytes2 = field(UF::UNIT_FIELD_BYTES_2);
    c.sheath = static_cast<uint8_t>(bytes2 & 0xFFu);
    c.mounted = owner_.isMounted();
    const bool flying = (owner_.movementInfoRef().flags & 0x2000000u) != 0;
    c.wouldDismount = unit_target::wouldDismount(c.unitFlags, flying,
                                                 addons::storedCVarValue("autoDismount", "1") != "0",
                                                 addons::storedCVarValue("autoDismountFlying", "0") != "0");
    const uint32_t bytes1 = field(UF::UNIT_FIELD_BYTES_1);
    c.standState = static_cast<uint8_t>(bytes1 & 0xFFu);
    c.wouldStand = addons::storedCVarValue("autoStand", "1") != "0";
    // 0x004c9850: 05:30 to 21:00 of the game's clock, in whole minutes.
    if (const float h = owner_.getGameTime(); h >= 0.0f) {
        const int minute = static_cast<int>(h * 60.0f) % (24 * 60);
        c.daytime = minute >= 5 * 60 + 30 && minute < 21 * 60 ? 1 : 0;
    }
    c.moveFlags = owner_.movementInfoRef().flags;
    c.hasCastTime = hasCastTime(spellId, player);
    c.form = static_cast<uint8_t>(bytes2 >> 24);
    if (const auto* row = owner_.shapeshiftFormRow(c.form)) {
        c.formRow = true;
        c.formFlags = row->flags;
    }
    c.ignoresForm = playerAuraAffects(275, spellId);
    // 0x0071b130: autoUnshift, off a taxi, not flying unless
    // autoDismountFlying, from a form not flagged 0x100.
    c.wouldUnshift = (c.unitFlags & 0x100000u) == 0 && addons::storedCVarValue("autoUnshift", "1") != "0" &&
                     (!flying || addons::storedCVarValue("autoDismountFlying", "0") != "0") &&
                     (!c.formRow || (c.formFlags & 0x100u) == 0);
    c.visFlags = static_cast<uint8_t>((bytes1 >> 16) & 0xFFu);
    c.ignoresAuraState = auraLetsSpell(owner_.getPlayerGuid(), spellId);
    c.auraState = field(UF::UNIT_FIELD_AURASTATE);
    const auto carries = [&](uint32_t id) {
        if (id == 0) return false;
        for (const auto& a : playerAuras_)
            if (a.spellId == id) return true;
        return false;
    };
    // The aura spells as this instance's difficulty has them (0x0080b5d0
    // asks 0x00802850 of each).
    c.hasCasterAuraSpell = carries(difficultySpell(e.casterAuraSpell));
    c.hasExcludedAuraSpell = carries(difficultySpell(e.excludeCasterAuraSpell));
    // 0x005d05b0: the standing in MinFactionId, 0 where it has none.
    if (e.minFactionId != 0) {
        const uint32_t i = owner_.getRepListIdByFactionId(e.minFactionId);
        const auto& all = owner_.getInitialFactions();
        c.reputation = i < 0x80 && i < all.size() ? all[i].standing : 0;
    }
    // The area (0x00519ca0: the subzone, else the zone) in AreaGroupId's
    // chain (0x007199e0): its id or its parent's among a group's six.
    const auto* renderer = core::Application::getInstance().getRenderer();
    const auto* texts = renderer ? renderer->getZoneTexts() : nullptr;
    const uint32_t area = texts ? (texts->subzoneId != 0 ? texts->subzoneId : texts->zoneId) : 0;
    const uint32_t parent = texts && texts->subzoneId != 0 ? texts->zoneId : 0;
    if (static_cast<int32_t>(e.areaGroupId) > 0 && texts) {
        if (area == 0) {
            c.area = 1;
        } else {
            loadAreaGroups();
            int listed = 0;
            uint32_t firstArea = 0;
            bool in = false;
            for (uint32_t g = e.areaGroupId, n = 0; g != 0 && !in && n < 64; ++n) {
                const auto it = areaGroups_.find(g);
                if (it == areaGroups_.end()) break;
                if (n == 0) firstArea = it->second[0];
                for (int k = 0; k < 6 && it->second[k] != 0; ++k) {
                    ++listed;
                    if (it->second[k] == area || it->second[k] == parent) in = true;
                }
                g = it->second[6];
            }
            c.area = in ? 0 : (listed == 1 && firstArea != 0 ? 2 : 1);
            c.areaArg = c.area == 2 ? firstArea : 0;
        }
    }
    // 0x0071b7f0: indoors or out where the player stands (0x0077fbf0).
    if (renderer && renderer->getPlayerPlace().known) {
        const auto& place = renderer->getPlayerPlace();
        c.outdoors = outdoors::outdoors(place, owner_.getAreaFlags(place.groundArea)) ? 1 : 0;
    }
    // 0x007261b0: an area flagged for flying (0x400, not 0x20000000); in
    // Northrend (571) also Cold Weather Flying (54197), unless
    // AttributesEx7 0x400000.
    if ((e.attrEx4 & 0x4000000u) != 0 && texts) {
        const uint32_t flags = owner_.getAreaFlags(area);
        bool fly = area != 0 && (flags & 0x400u) != 0 && (flags & 0x20000000u) == 0;
        if (fly && (e.attrEx7 & 0x400000u) == 0 && owner_.getCurrentMapId() == 571 && knownSpells_.count(54197) == 0)
            fly = false;
        c.flyable = fly ? 1 : 0;
    }
    return c;
}

bool SpellHandler::knowsSpellOrSuccessor(uint32_t spellId) const {
    bool known = knownSpells_.count(spellId) != 0;
    for (uint32_t next = supersededBy(spellId), n = 0; !known && next != 0 && n < 32; next = supersededBy(next), ++n)
        known = knownSpells_.count(next) != 0;
    return known;
}

uint32_t SpellHandler::supersededBy(uint32_t spellId) const {
    // 0x00812410: the SkillLineAbility row for the player's race and class,
    // its SupercededBySpell (+0x20).
    if (!supersedeLoaded_) {
        supersedeLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (auto dbc = am && am->isInitialized() ? am->loadDBC("SkillLineAbility.dbc") : nullptr;
            dbc && dbc->isLoaded() && dbc->getFieldCount() > 8) {
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                const uint32_t next = dbc->getUInt32(i, 8);
                if (next != 0)
                    supersedes_.emplace(dbc->getUInt32(i, 2),
                                        std::array<uint32_t, 3>{dbc->getUInt32(i, 3), dbc->getUInt32(i, 4), next});
            }
        }
    }
    const uint32_t bytes0 = [&] {
        const auto p = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        return p ? entityField(*p, UF::UNIT_FIELD_BYTES_0) : 0u;
    }();
    const uint32_t race = bytes0 & 0xFFu, cls = (bytes0 >> 8) & 0xFFu;
    const auto [lo, hi] = supersedes_.equal_range(spellId);
    for (auto it = lo; it != hi; ++it) {
        const auto& [raceMask, classMask, next] = it->second;
        if ((raceMask == 0 || (raceMask & raceClassBit(race)) != 0) &&
            (classMask == 0 || (classMask & raceClassBit(cls)) != 0))
            return next;
    }
    return 0;
}

uint32_t SpellHandler::firstAreaOfGroup(uint32_t group) const {
    loadAreaGroups();
    const auto it = areaGroups_.find(group);
    return it == areaGroups_.end() ? 0u : it->second[0];
}

void SpellHandler::loadAreaGroups() const {
    if (areaGroupsLoaded_) return;
    areaGroupsLoaded_ = true;
    auto* am = owner_.services().assetManager;
    // AreaGroup.dbc: the id, six AreaIDs and NextAreaID.
    if (auto dbc = am && am->isInitialized() ? am->loadDBC("AreaGroup.dbc") : nullptr;
        dbc && dbc->isLoaded() && dbc->getFieldCount() >= 8) {
        for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
            std::array<uint32_t, 7> row{};
            for (uint32_t k = 0; k < 7; ++k) row[k] = dbc->getUInt32(i, k + 1);
            areaGroups_[dbc->getUInt32(i, 0)] = row;
        }
    }
}

void SpellHandler::sendCastBy(uint32_t spellId, uint64_t caster, uint64_t target) {
    if (caster == owner_.getPlayerGuid()) sendPlayerCast(spellId, target);
    else sendPetCast(spellId, caster, target);
}

void SpellHandler::castAtUnits(uint32_t spellId, uint64_t caster, uint64_t targetGuid) {
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return;
    const auto& spell = it->second;
    const uint64_t player = owner_.getPlayerGuid();
    // 0x0080c790: the targets it needs.
    const uint32_t required = requiredTargetsOf(spell.targetFlags, spell.implicitTargetsA[0], spell.spellMissileId);
    // The unit asked: the cast's, else the player's target.
    const uint64_t asked = targetGuid != 0 ? targetGuid : owner_.getTargetGuid();
    auto& em = owner_.getEntityManager();
    const auto unit = asked != 0 ? em.getEntity(asked) : nullptr;
    // One out of view goes as it is, for a spell reaching past 100 yards
    // (0x00802c30 with no unit).
    bool farReach = false;
    if (required != 0 && asked != 0 && !unit && !unit_target::askedNoUnit(asked)) {
        const auto casterEntity = em.getEntity(caster);
        unit_target::RangeInput in;
        in.attr = spell.attr;
        in.hasRow = spell.hasRangeRow;
        in.rowFlags = spell.rangeFlags;
        const int k = spellTargetKind(spell.targetFlags,
                                      {spell.implicitTargetsA[0], spell.implicitTargetsA[1], spell.implicitTargetsA[2]},
                                      {spell.implicitTargetsB[0], spell.implicitTargetsB[1], spell.implicitTargetsB[2]},
                                      {spell.effectAuraIds[0], spell.effectAuraIds[1], spell.effectAuraIds[2]}) == 1
                          ? 1 : 0;
        in.rowMin = std::max(0.0f, spell.rangeMin[k]);
        in.rowMax = std::max(0.0f, spell.rangeMax[k]);
        in.casterReach = casterEntity && casterEntity->isUnit()
                             ? static_cast<const Unit&>(*casterEntity).getCombatReach() : 0.0f;
        const auto range = unit_target::unitRange(in, [&](float m) {
            return spell_mods::apply(m, spellModifiers(spellId, spell_mods::kOpRange));
        });
        farReach = range.max > 100.0f;
    }
    // Auto self-cast with none asked, or a unit the caster may not help.
    bool helpless = asked == 0;
    if (!helpless && unit && unit->isUnit()) {
        const auto c = em.getEntity(caster);
        helpless = !c || !relationsOf(owner_, c, unit, 0).mayAssist;
    }
    const auto chosen = unit_target::chooseUnit(
        required, ground_target::takesNoUnit(spell.implicitTargetsA[0]), asked, farReach, owner_.isAutoSelfCast(),
        helpless, player, caster, [&](uint64_t guid) { return takeUnit(spellId, caster, guid, required, true); });
    switch (chosen.what) {
        case unit_target::Choice::AtNone: sendCastBy(spellId, caster, 0); return;
        case unit_target::Choice::AtUnit: sendCastBy(spellId, caster, chosen.unit); return;
        case unit_target::Choice::Partly: return;
        case unit_target::Choice::NoUnit: break;
    }
    // 0x0080cce0 with no unit: the cursor holds it, or it is refused - a
    // main hand looked for from the player alone.
    const bool byPlayer = caster == player;
    const bool mainhand = byPlayer && owner_.getEquipSlotGuid(static_cast<int>(EquipSlot::MAIN_HAND)) != 0;
    if (const uint8_t fail = unit_target::noUnitFailure(spell.attr, spell.attrEx5, required, byPlayer, mainhand,
                                                        owner_.getTargetGuid() != 0, asked)) {
        const std::string text = castFailureMessage(owner_, spellId, fail, -1, 0, 0);
        if (byPlayer) refuseOwnCast(spellId, fail, text);
        else owner_.addUIError(text);
        return;
    }
    armUnitTarget(spellId, caster, required);
}

bool SpellHandler::cancelGroundTargeting() { return putDownHeldCast(true); }

bool SpellHandler::putDownHeldCast(bool quiet) {
    if (groundTarget_.spellId == 0 && unitTarget_.spellId == 0) return false;
    const uint32_t spellId = groundTarget_.spellId != 0 ? groundTarget_.spellId : unitTarget_.spellId;
    LOG_INFO("Targeting: spell ", spellId, " put down");
    const uint64_t caster = groundTarget_.spellId != 0 ? groundTarget_.caster : unitTarget_.caster;
    const uint8_t castCount = groundTarget_.spellId != 0 ? groundTarget_.castCount : unitTarget_.castCount;
    groundTarget_ = GroundTarget{};
    unitTarget_ = UnitTarget{};
    // 0x00809a60 -> 0x00806200(held, 1, 1, 0x1b): the held cast ends through
    // 0x007fecc0 - UNIT_SPELLCAST_FAILED_QUIET for its caster (0x147), then
    // the cursor let go (0x00616800, CURSOR_UPDATE) - and 0x008054f0's
    // 0x0053b480.
    const uint64_t endedBy = caster != 0 ? caster : owner_.getPlayerGuid();
    if (quiet) raiseCastEnd(endedBy, castCount, spellId, cast_check::kDontReport);
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CURSOR_UPDATE", {});
    sayHeldCastChanged(*this, owner_.getPlayerGuid(), caster, castCount);
    return true;
}

bool SpellHandler::turnOrCancelGroundTargeting() {
    // 0x0051fb00: one held for a unit is put down (0x00809a60).
    if (unitTarget_.spellId != 0) return cancelGroundTargeting();
    if (groundTarget_.spellId == 0) return false;
    if (!groundTarget_.objectFixedFacing) return cancelGroundTargeting();
    groundTarget_.objectFacing = ground_target::quarterTurn(groundTarget_.objectFacing);
    return true;
}

void SpellHandler::placeGroundTarget(const ground_target::Place& place) {
    if (groundTarget_.spellId == 0) return;
    // 0x0080c340: the source location first when both are wanted.
    const uint32_t filled = ground_target::locationFilledByClick(groundTarget_.required);
    if (filled == ground_target::kTargetFlagSourceLocation) groundTarget_.source = place.canonical;
    groundTarget_.required &= ~filled;
    if (groundTarget_.required != 0) return;
    const uint32_t spellId = groundTarget_.spellId;
    const uint64_t caster = groundTarget_.caster;
    const uint8_t castCount = groundTarget_.castCount;
    const uint64_t itemGuid = groundTarget_.itemGuid;
    const uint8_t itemBag = groundTarget_.itemBag;
    const uint8_t itemSlot = groundTarget_.itemSlot;
    groundTarget_ = GroundTarget{};
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CURSOR_UPDATE", {});
    reuseHeldCastCount(castCount);
    if (itemGuid != 0) {
        useItemAtLocation(spellId, place, itemBag, itemSlot, itemGuid);
        return;
    }
    castAtLocation(spellId, place, caster);
}

bool SpellHandler::armGroundTargetForItem(uint32_t spellId, uint8_t bag, uint8_t slot, uint64_t itemGuid) {
    // Before WotLK there is no place to write into the use.
    if (isPreWotlk() || itemGuid == 0) return false;
    if (!armGroundTarget(spellId, 0)) return false;
    groundTarget_.itemGuid = itemGuid;
    groundTarget_.itemBag = bag;
    groundTarget_.itemSlot = slot;
    return true;
}

bool SpellHandler::itemSpellTakesUnit(uint32_t spellId, uint64_t unit) const {
    if (spellId == 0 || unit == 0) return false;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    const uint32_t required =
        requiredTargetsOf(it->second.targetFlags, it->second.implicitTargetsA[0], it->second.spellMissileId);
    if (required == 0) return false;
    return takeUnit(spellId, owner_.getPlayerGuid(), unit, required, false).taken;
}

bool SpellHandler::armUnitTargetForItem(uint32_t spellId, uint8_t bag, uint8_t slot, uint64_t itemGuid,
                                        uint32_t itemId) {
    if (spellId == 0 || itemGuid == 0) return false;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    // 0x0080c790: what the spell wants; a unit among it, no place.
    const uint32_t required =
        requiredTargetsOf(it->second.targetFlags, it->second.implicitTargetsA[0], it->second.spellMissileId);
    if (required == 0 || ground_target::wantsLocation(required)) return false;
    armUnitTarget(spellId, owner_.getPlayerGuid(), required);
    unitTarget_.itemGuid = itemGuid;
    unitTarget_.itemBag = bag;
    unitTarget_.itemSlot = slot;
    unitTarget_.itemId = itemId;
    return true;
}

void SpellHandler::useItemAtLocation(uint32_t spellId, const ground_target::Place& place, uint8_t bag,
                                     uint8_t slot, uint64_t itemGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x0080ac90 for the held cast with its item (+0x8): CMSG_USE_ITEM with
    // the place as its target, on a transport in its frame (0x009ab8b0).
    const bool onTransport = place.transportGuid != 0;
    const glm::vec3 wire = onTransport ? place.transportOffset : core::coords::canonicalToServer(place.canonical);
    const uint8_t count = nextCastCount();
    owner_.getSocket()->send(UseItemPacket::buildDestination(bag, slot, itemGuid, spellId, wire.x, wire.y, wire.z,
                                                             count, onTransport ? place.transportGuid : 0));
    LOG_INFO("Using item 0x", std::hex, itemGuid, std::dec, " (spell ", spellId, ") at (", wire.x, ", ", wire.y,
             ", ", wire.z, ")");
    // As every use: a pending cast with its item, UNIT_SPELLCAST_SENT naming
    // no unit, then 0x00805330's close (0x0053b480).
    itemUseSent(count, spellId, 0, itemGuid);
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SENT",
            {"player", owner_.getSpellName(spellId), owner_.getSpellRank(spellId), std::string()});
    }
    sayCurrentCastChanged(owner_.getPlayerGuid(), count);
}

float SpellHandler::groundTargetSpellArea() const {
    if (groundTarget_.spellId == 0) return 0.0f;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(groundTarget_.spellId);
    if (it == owner_.spellNameCacheRef().end()) return 0.0f;
    // 0x008019c0: the first two effects, grown by the caster's level, then
    // the spell's Radius modifiers.
    const float area = ground_target::spellRadius(it->second.effectRadius, it->second.effectRadiusPerLevel,
                                                  owner_.getPlayerLevel());
    return spell_mods::apply(area, spellModifiers(groundTarget_.spellId, spell_mods::kOpRadius));
}

spell_mods::Sum SpellHandler::spellModifiers(uint32_t spellId, uint8_t op) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return {};
    const uint32_t family = classSpellFamily();
    const auto& flat = owner_.spellFlatModsRef();
    const auto& pct = owner_.spellPctModsRef();
    const auto& e = it->second;
    return spell_mods::modifiers(e.spellFamily, e.spellFamilyFlags, e.attrEx3, family, op,
                                 [&](uint8_t bit, uint8_t o) {
                                     const GameHandler::SpellModKey key{.op = static_cast<GameHandler::SpellModOp>(o),
                                                                        .group = bit};
                                     const auto f = flat.find(key);
                                     const auto p = pct.find(key);
                                     return std::pair<int32_t, int32_t>{f != flat.end() ? f->second : 0,
                                                                        p != pct.end() ? p->second : 0};
                                 });
}

int SpellHandler::groundTargetPlacement(const glm::vec3& canonical) const {
    if (groundTarget_.spellId == 0) return static_cast<int>(ground_target::Placement::Unacceptable);
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(groundTarget_.spellId);
    if (it == owner_.spellNameCacheRef().end() || it->second.rangeMax[0] < 0.0f) {
        return static_cast<int>(ground_target::Placement::Acceptable);
    }
    const auto& e = it->second;
    // 0x00801650: the friendly range for a spell aimed at friends
    // (0x007fe1b0 answering 1), else the hostile one. A place is no unit, so
    // no combat reach is added (0x007ff480).
    const int k = spellTargetKind(e.targetFlags, {e.implicitTargetsA[0], e.implicitTargetsA[1], e.implicitTargetsA[2]},
                                  {e.implicitTargetsB[0], e.implicitTargetsB[1], e.implicitTargetsB[2]},
                                  {e.effectAuraIds[0], e.effectAuraIds[1], e.effectAuraIds[2]}) == 1 ? 1 : 0;
    // 0x007ff480: Attributes 0x404 is 0 to 100; else the table's, the
    // maximum through the spell's Range modifiers.
    float minRange = e.rangeMin[k];
    float maxRange = spell_mods::apply(e.rangeMax[k], spellModifiers(groundTarget_.spellId, spell_mods::kOpRange));
    if ((e.attr & 0x404u) != 0) {
        minRange = 0.0f;
        maxRange = 100.0f;
    }
    const auto& me = owner_.movementInfoRef();
    const glm::vec3 d = canonical - glm::vec3(me.x, me.y, me.z);
    return static_cast<int>(ground_target::placement(glm::dot(d, d), minRange, maxRange));
}

void SpellHandler::castAtLocation(uint32_t spellId, const ground_target::Place& place, uint64_t caster) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Sent where the click landed, whatever the range: the client only paints
    // the circle by it (0x00803ee0), and the server answers out of range. On
    // a transport, its guid and the place in its frame (0x009ab8b0); before
    // WotLK there is no transport to name, and the place is the world's.
    const bool onTransport = place.transportGuid != 0 && !isPreWotlk();
    const glm::vec3 wire = onTransport ? place.transportOffset : core::coords::canonicalToServer(place.canonical);
    const uint64_t transportGuid = onTransport ? place.transportGuid : 0;
    auto packet = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildCastSpellAtLocation(spellId, wire.x, wire.y, wire.z, nextCastCount(),
                                                              transportGuid)
        : CastSpellPacket::buildDestination(spellId, wire.x, wire.y, wire.z, nextCastCount(), transportGuid);
    // A pet's, by the pet (0x0080ac90's 0x1f0).
    owner_.getSocket()->send(caster != 0 ? CastSpellPacket::asPetCast(caster, packet) : packet);
    castSent(spellId, caster != 0 ? caster : owner_.getPlayerGuid());
    LOG_INFO("Casting spell: ", spellId, " at (", wire.x, ", ", wire.y, ", ", wire.z, ") transport 0x", std::hex,
             transportGuid, std::dec);
    // The same UNIT_SPELLCAST_SENT as an aimed cast, from the same routine
    // (0x0080ac90 handles both), and with the same two rules: it is gated on the
    // caster being the local player (0x004cee50), so a pet's cast at a place
    // announces nothing; and the fourth argument is the *name* the cast is aimed
    // at, which a place has none of - the empty string, as DAT_009e14ff is for
    // the client when the guid it is shown names nothing.
    if (caster == 0 && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SENT",
            {"player", owner_.getSpellName(spellId), owner_.getSpellRank(spellId), std::string()});
    }
    // 0x00805330's close (0x0053b480), the pet's cast too (0x007fe8d0).
    sayCurrentCastChanged(caster != 0 ? caster : owner_.getPlayerGuid(), castCount_);
}

void SpellHandler::cancelChannelOnMove() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const auto player = std::dynamic_pointer_cast<Unit>(owner_.getEntityManager().getEntity(owner_.getPlayerGuid()));
    const uint16_t ch = fieldIndex(UF::UNIT_CHANNEL_SPELL);
    const uint32_t spell = player && ch != 0xFFFF ? player->getField(ch) : 0u;
    if (spell == 0) return;
    const auto it = owner_.spellNameCacheRef().find(spell);
    if (it == owner_.spellNameCacheRef().end() || (it->second.channelInterruptFlags & 0x8u) == 0) return;
    if (wireOpcode(Opcode::CMSG_CANCEL_CHANNELLING) == 0xFFFF) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_CANCEL_CHANNELLING));
    packet.writeUInt32(spell);
    owner_.getSocket()->send(packet);
}

void SpellHandler::cancelChannelOnTurn() {
    // 0x005fb0b0: a turn key going down (left or right, not both) starts a
    // turn through 0x0072e7e0, which ends the active player's channel when its
    // spell has ChannelInterruptFlags 0x10 (turning) and AttributesEx 0x4000
    // (Spell.dbc words 33 and 5): CMSG_CANCEL_CHANNELLING (0x008008d0).
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const auto player = std::dynamic_pointer_cast<Unit>(owner_.getEntityManager().getEntity(owner_.getPlayerGuid()));
    const uint16_t ch = fieldIndex(UF::UNIT_CHANNEL_SPELL);
    const uint32_t spell = player && ch != 0xFFFF ? player->getField(ch) : 0u;
    if (spell == 0) return;
    const auto it = owner_.spellNameCacheRef().find(spell);
    if (it == owner_.spellNameCacheRef().end()) return;
    if ((it->second.channelInterruptFlags & 0x10u) == 0 || (it->second.attrEx & 0x4000u) == 0) return;
    if (wireOpcode(Opcode::CMSG_CANCEL_CHANNELLING) == 0xFFFF) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_CANCEL_CHANNELLING));
    packet.writeUInt32(spell);
    owner_.getSocket()->send(packet);
}

void SpellHandler::cancelCast(uint8_t reason) {
    if (!casting_) {
        // Sent and not started yet.
        const auto* sent = owner_.castVisuals().state(owner_.getPlayerGuid());
        if (sent && sent->spellId != 0) {
            const uint8_t count = sent->castCount;
            const uint32_t spellId = sent->spellId;
            endOwnCast(count, spellId, reason);
        }
        return;
    }
    if (castIsChannel_) return;
    const uint8_t count = runningCastCount_;
    const uint32_t spellId = currentCastSpellId_;
    // The trade skill repeat is not this one's to end: 0x00806200 ends it
    // (0x005d9ff0, with UPDATE_TRADESKILL_RECAST) only for the callers that
    // ask (second argument 1: SpellStopCasting, a cast's item gone), and a
    // move's cancel (0x00806620) does not - the realm's refusal does.
    if (spellId != 0) endOwnCast(count, spellId, reason);
    casting_ = false;
    currentCastSpellId_ = 0;
    castTimeRemaining_ = 0.0f;
    // Remove lingering precast visual effects
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem())
            svs->cancelAllPrecastVisuals();
    }
}

void SpellHandler::setPendingSwing(const PendingSwing& swing) {
    // How the button of a spell on the next swing lights and goes out
    // (IsCurrentSpell, 0x00805f30); the events are the send's and the end's
    // (sayCurrentCastChanged), as for every cast.
    pendingSwing_ = swing;
}

void SpellHandler::sayCurrentCastChanged(uint64_t caster, uint8_t castCount) const {
    // 0x0053b480: ACTIONBAR_UPDATE_STATE (0xb1), CURRENT_SPELL_CAST_CHANGED
    // (0xf3) - for the player's cast or its charm's / summon's (0x007fe8d0)
    // with a cast count (+0x24). WoWee said them for a spell on the next
    // swing only, and CURRENT_SPELL_CAST_CHANGED alone at a timed start, so
    // a button's IsCurrentSpell light was not redrawn as a cast was sent.
    if (caster == 0 || castCount == 0 || !owner_.addonEventCallbackRef()) return;
    if (caster != owner_.getPlayerGuid() && caster != owner_.petUnitGuid()) return;
    owner_.addonEventCallbackRef()("ACTIONBAR_UPDATE_STATE", {});
    owner_.addonEventCallbackRef()("CURRENT_SPELL_CAST_CHANGED", {});
}

void SpellHandler::cancelCastsOfItem(uint64_t itemGuid) {
    // 0x00806390: the pending casts whose item (+0x8) is this one go through
    // 0x00806200(cast, 1, 1, 0x1b). A use's item is kept with its count when
    // CMSG_USE_ITEM goes (itemUseSent), so one not started yet goes too; the
    // running cast's item is also SPELL_START's caster guid. A channel is not
    // in the list.
    if (itemGuid == 0) return;
    std::vector<std::pair<uint8_t, uint32_t>> pending;
    for (const auto& [count, cast] : sentCasts_)
        if (cast.item == itemGuid) pending.emplace_back(count, cast.spellId);
    bool ended = false;
    for (const auto& [count, spellId] : pending) {
        if (casting_ && runningCastCount_ == count) continue;  // below
        endOwnCast(count, spellId, kCancelDontReport);
        ended = true;
    }
    if (casting_ && !castIsChannel_) {
        const bool running = castItemGuid_ == itemGuid ||
            std::any_of(pending.begin(), pending.end(),
                        [&](const auto& p) { return p.first == runningCastCount_; });
        if (running) {
            cancelCast(kCancelDontReport);
            ended = true;
        }
    }
    // Each through 0x00806200(cast, 1, ...): the trade skill repeat ends
    // with them (0x005d9ff0, UPDATE_TRADESKILL_RECAST when one was set).
    if (ended) cancelCraftQueue();
}

void SpellHandler::cancelCastsAtTarget(uint64_t target, uint8_t reason) {
    // 0x008063e0: the pending casts whose target (+0x30) is this unit go
    // through 0x00806200(cast, 1, 1, reason) - told to the server where it
    // sends that, FAILED / FAILED_QUIET / INTERRUPTED by the reason and STOP
    // for the shown cast (0x007fecc0), the trade skill repeat with them.
    if (target == 0) return;
    std::vector<std::pair<uint8_t, uint32_t>> pending;
    for (const auto& [count, cast] : sentCasts_)
        if (cast.target == target) pending.emplace_back(count, cast.spellId);
    bool ended = false;
    bool running = false;
    for (const auto& [count, spellId] : pending) {
        if (casting_ && runningCastCount_ == count) { running = true; continue; }  // below
        endOwnCast(count, spellId, reason);
        ended = true;
    }
    if (running && !castIsChannel_) {
        cancelCast(reason);
        ended = true;
    }
    if (ended) cancelCraftQueue();
}

void SpellHandler::cancelCastsOfSpell(uint32_t spellId) {
    // 0x00806440: the pending casts of this spell (+0x20) go through
    // 0x00806200(cast, 1, 1, 0x1b) - from the auto-repeat stop (0x00807560),
    // so a Shoot sent and not yet answered ends with the repeat.
    if (spellId == 0) return;
    std::vector<uint8_t> pending;
    for (const auto& [count, cast] : sentCasts_)
        if (cast.spellId == spellId) pending.push_back(count);
    bool ended = false;
    bool running = false;
    for (const uint8_t count : pending) {
        if (casting_ && runningCastCount_ == count) { running = true; continue; }  // below
        endOwnCast(count, spellId, kCancelDontReport);
        ended = true;
    }
    if (running && !castIsChannel_) {
        cancelCast(kCancelDontReport);
        ended = true;
    }
    if (ended) cancelCraftQueue();
}

void SpellHandler::cancelOwnCasts() {
    // 0x00806390 with the player's guid: a cast without an item keeps its
    // caster at +0x8 (0x0080cce0), so every one of the player's own goes
    // through 0x00806200(cast, 1, 1, 0x1b) - the next-swing spell too, which
    // is in the same list - and with it the trade skill repeat (0x005d9ff0).
    std::vector<std::pair<uint8_t, uint32_t>> pending;
    for (const auto& [count, cast] : sentCasts_)
        if (cast.item == 0) pending.emplace_back(count, cast.spellId);
    if (pendingSwing_.spellId != 0 &&
        std::none_of(pending.begin(), pending.end(),
                     [&](const auto& p) { return p.first == pendingSwing_.castCount; }))
        pending.emplace_back(pendingSwing_.castCount, pendingSwing_.spellId);
    const bool repeating = craftQueueSpellId_ != 0 || craftQueueRemaining_ != 0;
    bool ended = false;
    for (const auto& [count, spellId] : pending) {
        if (casting_ && runningCastCount_ == count) continue;  // below
        endOwnCast(count, spellId, kCancelDontReport);
        ended = true;
    }
    if (casting_ && !castIsChannel_ && castItemGuid_ == 0) {
        cancelCast(kCancelDontReport);
        ended = true;
    }
    if (!ended) return;
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
    if (repeating) owner_.fireAddonEvent("UPDATE_TRADESKILL_RECAST", {});
}

void SpellHandler::cancelPendingCasts(uint32_t attributeMask) {
    // 0x00806480 / 0x00806550: each pending cast whose Spell Attributes meet
    // the mask goes through 0x00806200(cast, 0, 1, 0x1b), which sends
    // CMSG_CANCEL_CAST when the cast has a cast time or is on the next swing
    // (0x404), and ends it.
    const auto& cache = owner_.spellNameCacheRef();
    auto attributesOf = [&](uint32_t spellId) -> uint32_t {
        const auto it = cache.find(spellId);
        return it != cache.end() ? it->second.attr : 0u;
    };
    if (pendingSwing_.spellId != 0 && (attributesOf(pendingSwing_.spellId) & attributeMask) != 0) {
        const PendingSwing swing = pendingSwing_;
        endOwnCast(swing.castCount, swing.spellId, kCancelDontReport);
    }
    // The running cast, which has a cast time; a channel is not in the list.
    if (casting_ && !castIsChannel_ && currentCastSpellId_ != 0 &&
        (attributesOf(currentCastSpellId_) & attributeMask) != 0)
        cancelCast();
}

void SpellHandler::startCraftQueue(uint32_t spellId, int count) {
    // castSpell() dismounts a ground mount and then casts, so crafting while
    // mounted just works. But while airborne on a flying mount it blocks the
    // cast - guard that here too so we don't populate the queue with a cast
    // that will never fire (which would freeze the crafting UI on
    // "Crafting... N remaining").
    //
    // The same setting as the cast itself: with Auto Dismount in Flight on the
    // cast does fire, so refusing to queue it here would leave crafting the one
    // thing still blocked in the air.
    if (owner_.isMounted() && owner_.isPlayerFlying() &&
        addons::storedCVarValue("autoDismountFlying", "0") == "0") {
        // The cast's own refusal, SPELL_FAILED_NOT_MOUNTED (see castSpell).
        owner_.addUIError(castFailureMessage(owner_, spellId, 0x40, -1));
        return;
    }
    craftQueueSpellId_ = spellId;
    craftQueueRemaining_ = count;
    // castSpell has several silent refusals - already casting, a cast-time
    // spell while moving, a mount - and each of them leaves the queue set with
    // nothing sent, which reads as the Create button doing nothing.
    LOG_WARNING("Craft: queued spell ", spellId, " x", count, ", casting now");
    castSpell(spellId, 0);
}

// StopTradeSkillRepeat 0x005da2e0: with a repeat set (0x00c235d4 /
// 0x00c235dc) both cleared and UPDATE_TRADESKILL_RECAST (0x1b7) raised.
void SpellHandler::cancelCraftQueue() {
    const bool had = craftQueueSpellId_ != 0 || craftQueueRemaining_ != 0;
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
    if (had) owner_.fireAddonEvent("UPDATE_TRADESKILL_RECAST", {});
}

void SpellHandler::cancelOpenStableAuras() {
    constexpr uint8_t kAuraFlagPositive = 0x10;
    constexpr uint32_t kAuraOpenStable = 292;
    loadSpellNameCache();
    // A copy: a cancel may reach the aura list before the loop is done.
    const std::vector<AuraSlot> auras = playerAuras_;
    for (const AuraSlot& aura : auras) {
        if (aura.isEmpty() || (aura.flags & kAuraFlagPositive) == 0) continue;
        const auto it = owner_.spellNameCacheRef().find(aura.spellId);
        if (it == owner_.spellNameCacheRef().end()) continue;
        for (const uint32_t auraType : it->second.effectAuraIds)
            if (auraType == kAuraOpenStable) cancelAura(aura.spellId);
    }
}

bool SpellHandler::playerHasActiveAuraType(uint32_t auraType) {
    loadSpellNameCache();
    for (const AuraSlot& aura : playerAuras_) {
        if (aura.isEmpty()) continue;
        const auto it = owner_.spellNameCacheRef().find(aura.spellId);
        if (it == owner_.spellNameCacheRef().end()) continue;
        for (int i = 0; i < 3; ++i)
            if ((aura.flags & (1u << i)) != 0 && it->second.effectAuraIds[i] == auraType) return true;
    }
    return false;
}

std::optional<std::string> SpellHandler::resurrectionRefusal(uint32_t selfResSpellId) {
    constexpr uint32_t kAuraPreventResurrection = 314;            // 0x13a
    constexpr uint32_t kAttrEx7BypassNoResurrectAura = 0x08000000; // the self-res spell's +0x2c
    if (!playerHasActiveAuraType(kAuraPreventResurrection)) return {};
    const auto& cache = owner_.spellNameCacheRef();
    if (selfResSpellId != 0) {
        const auto self = cache.find(selfResSpellId);
        if (self != cache.end() && (self->second.attrEx7 & kAttrEx7BypassNoResurrectAura) != 0) return {};
    }
    // Every slot and all three effects, whatever the slot's effect flags.
    for (const AuraSlot& aura : playerAuras_) {
        if (aura.spellId == 0) continue;
        const auto it = cache.find(aura.spellId);
        if (it == cache.end()) continue;
        for (int i = 0; i < 3; ++i) {
            if (it->second.effectAuraIds[i] != kAuraPreventResurrection) continue;
            // Refused whatever the text; "" for an id deDE has no row for (0x00819d40).
            const std::string key = "SPELL_FAILED_CUSTOM_ERROR_" + std::to_string(it->second.effectMiscValues[i]);
            return chat_channels::luaFormat(interfaceString("ERR_SPELL_FAILED_S", "%s"),
                                            {interfaceGetText(key.c_str(), key.c_str())});
        }
    }
    return {};
}

void SpellHandler::cancelAura(uint32_t spellId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x00802f80: the aura of a form the player is in. The form is left at
    // once (0x00721cf0: +0x9f4 set, UPDATE_SHAPESHIFT_FORM) and stays left
    // until the server changes the form field (0x006da130).
    if (!isPreWotlk()) {
        switch (owner_.formAuraCancelFor(spellId)) {
        case FormAuraCancel::Refused:
            return;
        case FormAuraCancel::SendFormPending:
            owner_.setShapeshiftFormPending();
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("UPDATE_SHAPESHIFT_FORM", {});
            break;
        case FormAuraCancel::Send:
            break;
        }
    }
    // Waiting to Resurrect (2584) given up is leaving the spirit healer's
    // queue, which 0x00802f80 says before the cancel goes out (event 0x1d2):
    // the countdown dialog closes on it.
    constexpr uint32_t kWaitingToResurrect = 0xa18;
    if (spellId == kWaitingToResurrect && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("AREA_SPIRIT_HEALER_OUT_OF_RANGE", {});
    auto packet = CancelAuraPacket::build(spellId);
    owner_.getSocket()->send(packet);
}

void SpellHandler::learnTalent(uint32_t talentId, uint32_t requestedRank) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) {
        LOG_WARNING("learnTalent: Not in world or no socket connection");
        return;
    }

    LOG_INFO("Requesting to learn talent: id=", talentId, " rank=", requestedRank);

    auto packet = LearnTalentPacket::build(talentId, requestedRank);
    owner_.getSocket()->send(packet);
}

void SpellHandler::learnPetTalent(uint32_t talentId, uint32_t requestedRank) {
    const uint64_t pet = owner_.getPetGuid();
    if (pet == 0 || requestedRank == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (wireOpcode(Opcode::CMSG_PET_LEARN_TALENT) == 0xFFFF) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_PET_LEARN_TALENT));
    packet.writeUInt64(pet);
    packet.writeUInt32(talentId);
    packet.writeUInt32(requestedRank - 1);  // from zero, as CMSG_LEARN_TALENT
    owner_.getSocket()->send(packet);
}

void SpellHandler::learnPreviewPetTalents(const std::vector<std::pair<uint32_t, uint32_t>>& talentRanks) {
    const uint64_t pet = owner_.getPetGuid();
    if (pet == 0 || talentRanks.empty() || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (wireOpcode(Opcode::CMSG_LEARN_PREVIEW_TALENTS_PET) == 0xFFFF) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_LEARN_PREVIEW_TALENTS_PET));
    packet.writeUInt64(pet);
    packet.writeUInt32(static_cast<uint32_t>(talentRanks.size()));
    for (const auto& [talentId, rank] : talentRanks) {
        packet.writeUInt32(talentId);
        packet.writeUInt32(rank > 0 ? rank - 1 : 0);
    }
    owner_.getSocket()->send(packet);
}

const TalentTabEntry* SpellHandler::getPetTalentTab() const {
    const uint64_t pet = owner_.getPetGuid();
    if (pet == 0) return nullptr;
    auto entity = owner_.getEntityManager().getEntity(pet);
    auto* unit = dynamic_cast<const Unit*>(entity.get());
    if (!unit) return nullptr;
    const uint32_t family = owner_.getCreatureFamily(unit->getEntry());
    if (family == 0) return nullptr;
    auto it = petTalentTypes_.find(family);
    if (it == petTalentTypes_.end()) {
        int32_t type = -1;
        auto* am = owner_.services().assetManager;
        auto dbc = am ? am->loadDBCOptional("CreatureFamily.dbc") : nullptr;
        if (dbc && dbc->isLoaded()) {
            const auto* cfL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("CreatureFamily") : nullptr;
            const uint32_t typeField = cfL ? cfL->tryField("PetTalentType") : 0xFFFFFFFFu;
            const uint32_t idField = cfL ? cfL->tryField("ID") : 0u;
            if (typeField != 0xFFFFFFFFu) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    if (dbc->getUInt32(i, idField) == family) {
                        type = static_cast<int32_t>(dbc->getUInt32(i, typeField));
                        break;
                    }
                }
            }
        }
        it = petTalentTypes_.emplace(family, type).first;
    }
    if (it->second < 0 || it->second > 31) return nullptr;
    const uint32_t bit = 1u << it->second;
    for (const auto& [tabId, tab] : talentTabCache_) {
        if ((tab.petTalentMask & bit) != 0) return &tab;
    }
    return nullptr;
}

void SpellHandler::learnPreviewTalents(const std::vector<std::pair<uint32_t, uint32_t>>& talentRanks) {
    if (talentRanks.empty() || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    owner_.getSocket()->send(LearnPreviewTalentsPacket::build(talentRanks));
}

void SpellHandler::endCraftRepeat() {
    if (craftQueueRemaining_ <= 0) return;
    cancelCraftQueue();
}

// 0x005de120
void SpellHandler::showCraftingWindow(uint32_t skillLine, uint32_t spellId, std::optional<CraftingLink> link) {
    endCraftRepeat();
    craftingWindowOpen_ = true;
    craftingSkillLine_ = skillLine;
    craftingSpellId_ = spellId;
    craftingLink_ = std::move(link);
    if (!owner_.getCraftingRecipes().empty()) owner_.fireAddonEvent("TRADE_SKILL_SHOW", {});
}

void SpellHandler::openCraftingWindow(uint32_t skillLine, uint32_t spellId) {
    // The spell of the window that is open closes it.
    if (craftingWindowOpen_ && !craftingLink_ && craftingSkillLine_ == skillLine) {
        closeCraftingWindow();
        return;
    }
    showCraftingWindow(skillLine, spellId, std::nullopt);
}

void SpellHandler::openCraftingLink(const std::string& data, bool asked) {
    trade_skill::Link link;
    if (!trade_skill::readLink(data, link)) return;
    // Whose it is must be known: the line is the one of their race and class.
    if (link.guid != owner_.getPlayerGuid() && owner_.lookupPlayerRace(link.guid) == 0) {
        if (asked) return;
        owner_.askNameThen(link.guid, "trade skill link", [this, data](bool found, const std::string&) {
            if (found) openCraftingLink(data, true);
        });
        return;
    }
    owner_.loadSpellNameCache();
    owner_.loadSkillLineDbc();
    owner_.loadSkillLineAbilityDbc();
    const auto it = owner_.spellToSkillLineRef().find(link.spellId);
    if (it == owner_.spellToSkillLineRef().end() || linkableSkillLines_.count(it->second) == 0) return;
    const uint32_t line = it->second;
    auto* am = owner_.services().assetManager;
    const auto abilities = am && am->isInitialized() ? am->loadDBC("SkillLineAbility.dbc") : nullptr;
    const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("SkillLineAbility") : nullptr;
    if (!abilities || !abilities->isLoaded() || !layout) return;
    const uint32_t lineCol = (*layout)["SkillLineID"], spellCol = (*layout)["SpellID"];
    // The line's first run of rows (0x008104a0).
    std::vector<uint32_t> run;
    for (uint32_t i = 0; i < abilities->getRecordCount(); ++i) {
        if (abilities->getUInt32(i, lineCol) == line) run.push_back(abilities->getUInt32(i, spellCol));
        else if (!run.empty()) break;
    }
    if (run.empty() || !trade_skill::linkFits(link.known, run.size())) return;
    CraftingLink shown{link.guid, link.rank, link.maxRank, {}};
    for (size_t i = 0; i < run.size(); ++i)
        if (trade_skill::linkKnows(link.known, i)) shown.spells.push_back(run[i]);
    showCraftingWindow(line, link.spellId, std::move(shown));
}

// 0x005da8b0 (CloseTradeSkill) / 0x005da5a0 (world left): no test of the
// window - TRADE_SKILL_CLOSE goes out each time, open or not (FrameXML's
// OnHide calls CloseTradeSkill after the event has hidden the frame).
void SpellHandler::closeCraftingWindow() {
    endCraftRepeat();
    craftingWindowOpen_ = false;
    craftingSkillLine_ = craftingSpellId_ = 0;
    owner_.fireAddonEvent("TRADE_SKILL_CLOSE", {});
}

void SpellHandler::tradeSkillsChanged() {
    // 0x005dd5a0(0) empties its rows (0x00c235b0) first and builds them only
    // for an open skill line, raising TRADE_SKILL_UPDATE (0x12c) there.
    if (craftingWindowOpen_) {
        owner_.fireAddonEvent("TRADE_SKILL_UPDATE", {});
        return;
    }
    ++closedTradeSkillRebuilds_;
}

void SpellHandler::switchTalentSpec(uint8_t newSpec) {
    if (newSpec > 1) {
        LOG_WARNING("Invalid talent spec: ", (int)newSpec);
        return;
    }
    if (newSpec == activeTalentSpec_) {
        LOG_INFO("Already on spec ", (int)newSpec);
        return;
    }
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    // Switching spec is a spell cast, not a message. AzerothCore lists
    // CMSG_SET_ACTIVE_TALENT_GROUP_OBSOLETE as Handle_NULL - it reads the
    // packet and does nothing - and the effect that actually moves a player
    // between specs is SPELL_EFFECT_TALENT_SPEC_SELECT, cast at themselves.
    //
    // This sent that dead opcode and then set the active spec locally anyway.
    // So the client believed it was on the second spec while the server had
    // never left the first, and everything the talent frame reads came from
    // the second spec's slots - which the server never fills, because it keeps
    // reporting the first. That is both halves of what was seen: a spec that
    // switched itself, and a first spec that never received the points earned
    // by levelling.
    //
    // Named the way Spell.dbc names them, which is the opposite way round from
    // how the ids read: 63645 is the primary and 63644 is the secondary.
    constexpr uint32_t kActivatePrimarySpec = 63645;
    constexpr uint32_t kActivateSecondarySpec = 63644;
    const uint32_t spellId = (newSpec == 0) ? kActivatePrimarySpec
                                            : kActivateSecondarySpec;

    // Both are taught when dual specialisation is bought, so not knowing one
    // means the character has only the single spec.
    if (!knownSpells_.count(spellId)) {
        // Silent, as SetActiveTalentGroup (0x005c5e70) is for a group the
        // character does not have. This said so in English, twice over.
        return;
    }

    castSpell(spellId, owner_.getPlayerGuid());
    LOG_INFO("Activating talent spec ", (int)newSpec, " by casting ", spellId);
    // Deliberately not set here. The server answers a successful switch with
    // SMSG_TALENTS_INFO naming the group it moved to, and that is the only
    // thing that should move this - a local guess is what caused the drift.
}

void SpellHandler::confirmTalentWipe() {
    // ConfirmTalentWipe (0x0051bf50 -> 0x006db1c0 with no guid): the trainer
    // the last MSG_TALENT_WIPE_CONFIRM named (0x00c9eb18, kept), beside the
    // player, else nothing; too little money is ERR_NOT_ENOUGH_MONEY (0x28)
    // and nothing sent; else the confirm alone, no line.
    talentWipePending_ = false;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (!talentMasterBeside(owner_.getEntityManager(), talentWipeNpcGuid_, owner_.getPlayerGuid())) return;
    if (owner_.getMoneyCopper() < talentWipeCost_) {
        owner_.playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        owner_.addUIError(interfaceString("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        return;
    }

    network::Packet pkt(wireOpcode(Opcode::MSG_TALENT_WIPE_CONFIRM));
    pkt.writeUInt64(talentWipeNpcGuid_);
    owner_.getSocket()->send(pkt);

    LOG_INFO("confirmTalentWipe: sent confirm for npc=0x", std::hex, talentWipeNpcGuid_, std::dec);
}

void SpellHandler::confirmPetUnlearn() {
    if (!petUnlearnPending_) return;
    petUnlearnPending_ = false;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    // Sent, and this server throws it away: CMSG_PET_UNLEARN_TALENTS is
    // Handle_NULL in AzerothCore's opcode table, and pet talents are only ever
    // reset there through the AT_LOGIN_RESET_PET_TALENTS flag at the next
    // login. Kept rather than dropped, because the request is correct and a
    // server that implements it would act on it - but the line that followed
    // said "Pet talent reset confirmed", which is a claim about what happened
    // rather than about what was asked, and nothing was going to happen.
    //
    // The talent reset beside this one is the contrast worth keeping: it goes
    // out on MSG_TALENT_WIPE_CONFIRM, which the server does implement, and its
    // line already says the server will update the talents rather than that it
    // has.
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_UNLEARN_TALENTS));
    owner_.getSocket()->send(pkt);
    LOG_INFO("confirmPetUnlearn: sent CMSG_PET_UNLEARN_TALENTS");
    // No line: the 3.3.5 interface has no pet unlearn confirmation at all,
    // let alone words for one.
    petUnlearnCost_ = 0;
}

const std::vector<SpellHandler::SpellBookTab>& SpellHandler::getSpellBookTabs() {
    // Must be an instance member, not static - a static is shared across all
    // SpellHandler instances, so switching characters with the same spell count
    // would skip the rebuild and return the previous character's tabs.
    if (lastSpellCount_ == knownSpells_.size() && !spellBookTabsDirty_)
        return spellBookTabs_;
    lastSpellCount_ = knownSpells_.size();
    spellBookTabsDirty_ = false;
    spellBookTabs_.clear();

    // 0x00542030: each spell under its skill line where the player's
    // SkillRaceClassInfo row for it lacks flag 0x80, else under General
    // (spell_book_tabs.hpp). The tabs in the order a spell first opens one,
    // then sorted (0x0053ba40) - General first, the rest by name.
    std::map<uint32_t, std::vector<uint32_t>> bySkillLine;
    for (uint32_t spellId : knownSpells_) {
        // 0x00542030 files a spell in the book only past its filters: no
        // spell hidden from it (Attributes 0x80 - a talent's teaching spell
        // such as Metamorphosis' 59672 beside the form 47241 it teaches), no
        // recipe (0x20), no companion or mount, no AttributesEx4 0x8000.
        if (!owner_.spellInPlayerBook(spellId)) continue;
        const uint32_t line = owner_.spellSkillLine(spellId);
        std::optional<uint32_t> flags;
        if (line != 0) {
            if (const auto* info = owner_.skillRaceClassInfo(line)) flags = info->flags;
        }
        bySkillLine[spell_book_tabs::tabSkillLine(line, flags)].push_back(spellId);
    }

    // 0x0053c8b0: by name, then by the number in the rank (SpellLevel where
    // it has none), then by the rank's text - so the ranks of one spell
    // stand in order, Rang 1 first, and the book's highest-rank numbering
    // (0x0053ca70) keeps the last of them. By name alone the ranks came in
    // whatever order the known-spell set gave them.
    owner_.loadSpellNameCache();
    const auto levelOf = [this](uint32_t id) -> uint32_t {
        const auto it = owner_.spellNameCacheRef().find(id);
        return it != owner_.spellNameCacheRef().end() ? it->second.spellLevel : 0;
    };
    auto byName = [this, &levelOf](uint32_t a, uint32_t b) {
        const std::string& na = owner_.getSpellName(a);
        const std::string& nb = owner_.getSpellName(b);
        const std::string& ra = owner_.getSpellRank(a);
        const std::string& rb = owner_.getSpellRank(b);
        if (spell_rank::bookBefore(na, ra, levelOf(a), nb, rb, levelOf(b))) return true;
        if (spell_rank::bookBefore(nb, rb, levelOf(b), na, ra, levelOf(a))) return false;
        return a < b;
    };

    // GetSpellTabInfo (0x0053be70): General is GENERAL_SPELLS with
    // Ability_Kick; any other tab its SkillLine name and its SpellIcon.
    auto tabIcon = [this](uint32_t skillLineId) -> std::string {
        auto it = owner_.skillLineIconsRef().find(skillLineId);
        if (it == owner_.skillLineIconsRef().end()) return {};
        return owner_.getIconPath(it->second);
    };
    struct NamedTab {
        uint32_t line;
        std::string name;
        std::vector<uint32_t> spells;
    };
    std::vector<NamedTab> named;
    for (auto& [skillLineId, spells] : bySkillLine) {
        std::string tabName;
        if (skillLineId == 0) {
            tabName = interfaceString("GENERAL_SPELLS", "General");
        } else {
            auto nameIt = owner_.skillLineNamesRef().find(skillLineId);
            tabName = nameIt != owner_.skillLineNamesRef().end() ? nameIt->second : std::string();
        }
        std::sort(spells.begin(), spells.end(), byName);
        named.push_back({.line = skillLineId, .name = std::move(tabName), .spells = std::move(spells)});
    }
    std::stable_sort(named.begin(), named.end(), [](const NamedTab& a, const NamedTab& b) {
        return spell_book_tabs::tabBefore(a.line, a.name, b.line, b.name);
    });
    for (auto& tab : named) {
        std::string icon = tab.line == 0 ? std::string(spell_book_tabs::kGeneralIcon) : tabIcon(tab.line);
        spellBookTabs_.push_back({.name = std::move(tab.name), .texture = std::move(icon),
                                  .spellIds = std::move(tab.spells)});
    }

    return spellBookTabs_;
}

void SpellHandler::loadTalentDbc() {
    if (talentDbcLoaded_) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    talentDbcLoaded_ = true;

    // Load Talent.dbc
    auto talentDbc = am->loadDBC("Talent.dbc");
    if (talentDbc && talentDbc->isLoaded()) {
        const auto* talL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("Talent") : nullptr;
        const uint32_t tID = talL ? (*talL)["ID"] : 0;
        const uint32_t tTabID = talL ? (*talL)["TabID"] : 1;
        const uint32_t tRow = talL ? (*talL)["Row"] : 2;
        const uint32_t tCol = talL ? (*talL)["Column"] : 3;
        const uint32_t tRank0 = talL ? (*talL)["RankSpell0"] : 4;
        const uint32_t tPrereq0 = talL ? (*talL)["PrereqTalent0"] : 9;
        const uint32_t tPrereqR0 = talL ? (*talL)["PrereqRank0"] : 12;
        const uint32_t tFlags = talL ? talL->tryField("Flags") : 0xFFFFFFFFu;
        // RequiredSpellId follows Flags; a data dir copied before it was
        // named still finds it.
        uint32_t tRequired = talL ? talL->tryField("RequiredSpellId") : 0xFFFFFFFFu;
        if (tRequired == 0xFFFFFFFFu && tFlags != 0xFFFFFFFFu) tRequired = tFlags + 1;

        uint32_t count = talentDbc->getRecordCount();
        for (uint32_t i = 0; i < count; ++i) {
            TalentEntry entry;
            entry.talentId = talentDbc->getUInt32(i, tID);
            if (entry.talentId == 0) continue;

            entry.tabId = talentDbc->getUInt32(i, tTabID);
            entry.row = static_cast<uint8_t>(talentDbc->getUInt32(i, tRow));
            entry.column = static_cast<uint8_t>(talentDbc->getUInt32(i, tCol));

            for (int r = 0; r < 5; ++r) {
                entry.rankSpells[r] = talentDbc->getUInt32(i, tRank0 + r);
            }

            for (int p = 0; p < 3; ++p) {
                entry.prereqTalent[p] = talentDbc->getUInt32(i, tPrereq0 + p);
                entry.prereqRank[p] = static_cast<uint8_t>(talentDbc->getUInt32(i, tPrereqR0 + p));
            }

            if (tFlags != 0xFFFFFFFFu) entry.flags = talentDbc->getUInt32(i, tFlags);
            if (tRequired < talentDbc->getFieldCount()) entry.requiredSpell = talentDbc->getUInt32(i, tRequired);

            entry.maxRank = 0;
            for (int r = 0; r < 5; ++r) {
                if (entry.rankSpells[r] != 0) {
                    entry.maxRank = r + 1;
                }
            }

            talentCache_[entry.talentId] = entry;
        }
        LOG_INFO("Loaded ", talentCache_.size(), " talents from Talent.dbc");
    } else {
        LOG_WARNING("Could not load Talent.dbc");
    }

    // Load TalentTab.dbc
    auto tabDbc = am->loadDBC("TalentTab.dbc");
    if (tabDbc && tabDbc->isLoaded()) {
        const auto* ttL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("TalentTab") : nullptr;
        // Cache field indices before the loop
        const uint32_t ttIdField    = ttL ? (*ttL)["ID"]             : 0;
        const uint32_t ttNameField  = ttL ? (*ttL)["Name"]           : 1;
        const uint32_t ttClassField = ttL ? (*ttL)["ClassMask"]      : 20;
        const uint32_t ttOrderField = ttL ? (*ttL)["OrderIndex"]     : 22;
        const uint32_t ttBgField    = ttL ? (*ttL)["BackgroundFile"] : 23;
        // Named only in a layout that has it: before 3.x there are no pet trees.
        const uint32_t ttPetField   = ttL ? ttL->tryField("PetTalentMask") : 0xFFFFFFFFu;
        const uint32_t ttIconField  = ttL ? ttL->tryField("SpellIconID") : 0xFFFFFFFFu;

        uint32_t count = tabDbc->getRecordCount();
        for (uint32_t i = 0; i < count; ++i) {
            TalentTabEntry entry;
            entry.tabId = tabDbc->getUInt32(i, ttIdField);
            if (entry.tabId == 0) continue;

            entry.name = tabDbc->getString(i, ttNameField);
            entry.classMask = tabDbc->getUInt32(i, ttClassField);
            entry.petTalentMask = ttPetField != 0xFFFFFFFFu ? tabDbc->getUInt32(i, ttPetField) : 0;
            entry.orderIndex = static_cast<uint8_t>(tabDbc->getUInt32(i, ttOrderField));
            entry.backgroundFile = tabDbc->getString(i, ttBgField);
            entry.spellIconId = ttIconField != 0xFFFFFFFFu ? tabDbc->getUInt32(i, ttIconField) : 0;

            talentTabCache_[entry.tabId] = entry;

            if (talentTabCache_.size() <= 10) {
                LOG_INFO("  Tab ", entry.tabId, ": ", entry.name, " (classMask=0x", std::hex, entry.classMask, std::dec, ")");
            }
        }
        LOG_INFO("Loaded ", talentTabCache_.size(), " talent tabs from TalentTab.dbc");
    } else {
        LOG_WARNING("Could not load TalentTab.dbc");
    }

    syncPreWotlkTalentsFromKnownSpells();
}

void SpellHandler::syncPreWotlkTalentsFromKnownSpells() {
    if (!isPreWotlk() || talentCache_.empty() || knownSpells_.empty()) return;

    std::unordered_map<uint32_t, uint8_t> derived;
    uint32_t spentPoints = 0;
    for (const auto& [talentId, talent] : talentCache_) {
        uint8_t rankKnown = 0;
        for (int rank = 0; rank < 5; ++rank) {
            uint32_t rankSpell = talent.rankSpells[rank];
            if (rankSpell != 0 && knownSpells_.count(rankSpell) > 0) {
                rankKnown = static_cast<uint8_t>(rank + 1);
            }
        }
        if (rankKnown > 0) {
            derived[talentId] = rankKnown;
            spentPoints += rankKnown;
        }
    }

    const uint32_t playerLevel = owner_.getPlayerLevel();
    const uint32_t earnedPoints = (playerLevel > 9)
        ? std::min<uint32_t>(playerLevel - 9, 61u)
        : 0u;
    const uint8_t unspent = static_cast<uint8_t>(
        earnedPoints > spentPoints ? std::min<uint32_t>(earnedPoints - spentPoints, 255u) : 0u);

    if (learnedTalents_[0] == derived && activeTalentSpec_ == 0 &&
        unspentTalentPoints_[0] == unspent) {
        return;
    }

    activeTalentSpec_ = 0;
    learnedTalents_[0] = std::move(derived);
    learnedTalents_[1].clear();
    learnedGlyphs_[0].fill(0);
    learnedGlyphs_[1].fill(0);
    unspentTalentPoints_[0] = unspent;
    unspentTalentPoints_[1] = 0;

    LOG_INFO("[pre-WotLK] Derived ", learnedTalents_[0].size(),
             " learned talent(s) from known spells; spent=", spentPoints,
             " unspent=", static_cast<int>(unspent));

    if (owner_.addonEventCallbackRef()) {
        // Two arguments, both zero: the interface reads the second as a count
        // of skill points just gained and compares it against zero, which is an
        // error against nothing. These fire on a full refresh rather than an
        // increment, so nothing was gained and nothing is announced.
        owner_.addonEventCallbackRef()("CHARACTER_POINTS_CHANGED", {"0", "0"});
        owner_.addonEventCallbackRef()("PLAYER_TALENT_UPDATE", {});
    }
}

void SpellHandler::updateTimers(float dt) {
    // 0x00804c10: the missiles that have arrived leave the list.
    missilesInFlight_.expire(historyNowMs());
    // 0x00734390 -> 0x0072e270: aura 233's displays on the other humanoids.
    if (owner_.getState() == WorldState::IN_WORLD) updateHumanoidMorphs();
    // 0x0080ddd0: each client-triggered aura's spell, cast by its unit as it
    // comes due - the player's own as the player's casts go, another unit's
    // as a pet's (0x0080cce0) - where the unit is in view.
    if (!clientTriggers_.timers().empty() && owner_.getState() == WorldState::IN_WORLD) {
        clientTriggers_.fire(static_cast<uint32_t>(core::appTimeSeconds() * 1000.0),
                             [this](uint64_t unit, uint32_t spell) {
                                 auto e = owner_.getEntityManager().getEntity(unit);
                                 if (!e || !e->isUnit() || spell == 0) return;
                                 if (unit == owner_.getPlayerGuid()) castSpell(spell, 0);
                                 else castPetSpell(unit, spell, 0);
                             });
    }
    // 0x006fe7e0 from WorldFrame's update; the held missiles let go
    // (0x00734390).
    tickAimedCast();
    tickAimedRelease();
    // 0x006fda20, each frame after the world's update.
    tickVehicleMouseAim();
    tickAimPreview();
    // Tick down cast bar
    if (casting_ && castTimeRemaining_ > 0.0f) {
        castTimeRemaining_ -= dt;
        if (castTimeRemaining_ < 0.0f) castTimeRemaining_ = 0.0f;
    }
    // Tick down unit cast states
    for (auto it = unitCastStates_.begin(); it != unitCastStates_.end(); ) {
        if (it->second.casting && it->second.timeRemaining > 0.0f) {
            it->second.timeRemaining -= dt;
            if (it->second.timeRemaining <= 0.0f) {
                it->second.timeRemaining = 0.0f;
                it->second.casting = false;
                it = unitCastStates_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

// ============================================================
// Packet handlers
// ============================================================

void SpellHandler::handleInitialSpells(network::Packet& packet) {
    InitialSpellsData data;
    if (!owner_.getPacketParsers()->parseInitialSpells(packet, data)) return;

    knownSpells_ = {data.spellIds.begin(), data.spellIds.end()};
    // The list's own order is the order they were learned in.
    learnOrder_.clear();
    nextLearnOrder_ = 0;
    for (const uint32_t id : data.spellIds) noteLearnOrder(id);
    // The book emptied (0x0053ec40) and each spell learned in the list's
    // order (0x00542030).
    clearBookRecords();
    for (const uint32_t id : data.spellIds) noteBookLearned(id);

    LOG_DEBUG("Initial spells include: 527=", knownSpells_.count(527u),
              " 988=", knownSpells_.count(988u), " 1180=", knownSpells_.count(1180u));

    // Ensure Attack and Hearthstone are always present
    knownSpells_.insert(SPELL_ID_ATTACK);
    knownSpells_.insert(SPELL_ID_HEARTHSTONE);
    markInterruptMasksDirty();  // 0x0053ca70 builds the masks afresh
    if (isPreWotlk()) {
        loadTalentDbc();
        syncPreWotlkTalentsFromKnownSpells();
    }

    // SMSG_INITIAL_SPELLS (0x006df050 -> 0x00805b10): each cooldown into the
    // player's history, begun as long ago as the spell's own (through the
    // modifiers) is longer than what is left; the category's top bit holds
    // it until an event.
    playerHistory_.clear();
    {
        loadSpellNameCache();
        const int64_t now = historyNowMs() - packetWaitedMs(packet);
        for (const auto& cd : data.cooldowns) {
            const auto it = owner_.spellNameCacheRef().find(cd.spellId);
            if (it == owner_.spellNameCacheRef().end()) continue;
            auto h = spell_history::fromRemaining(
                cd.spellId, cd.categoryId, static_cast<int32_t>(cd.cooldownMs),
                static_cast<int32_t>(cd.categoryCooldownMs & 0x7FFFFFFFu), (cd.categoryCooldownMs & 0x80000000u) != 0,
                static_cast<int32_t>(it->second.recoveryMs), categoryCooldown(cd.spellId, false), now,
                [&](int32_t ms) { return moddedCooldown(cd.spellId, ms); });
            h.itemId = cd.itemId;
            playerHistory_.add(h);
        }
    }

    // Load saved action bar or use defaults
    owner_.actionBarRef()[0].type = ActionBarSlot::SPELL;
    owner_.actionBarRef()[0].id = SPELL_ID_ATTACK;
    owner_.actionBarRef()[11].type = ActionBarSlot::SPELL;
    owner_.actionBarRef()[11].id = 8690;  // Hearthstone
    owner_.loadCharacterConfig();

    // Pre-load skill line DBCs
    owner_.loadSkillLineDbc();
    owner_.loadSkillLineAbilityDbc();

    LOG_INFO("Learned ", knownSpells_.size(), " spells");

    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
        // The stance bar's list, built from the spellbook (event 0x178).
        if (!owner_.stanceBarSpells().empty()) {
            owner_.addonEventCallbackRef()("UPDATE_SHAPESHIFT_FORMS", {});
        }
        // A crafting window's recipes are the spells that just changed, and
        // it refreshes on its own event rather than on that one.
        tradeSkillsChanged();
    }
}

void SpellHandler::handleCastFailed(network::Packet& packet) {
    CastFailedData data;
    bool ok = owner_.getPacketParsers() ? owner_.getPacketParsers()->parseCastFailed(packet, data)
                                    : CastFailedParser::parse(packet, data);
    if (!ok) return;

    if (spellclass::isFishingCast(data.spellId)) {
        const auto& movement = owner_.movementInfoRef();
        LOG_WARNING("Fishing cast failed: spell=", data.spellId,
                    " result=", static_cast<int>(data.result),
                    " pos=(", movement.x, ",", movement.y, ",", movement.z, ")",
                    " facing=", movement.orientation,
                    " selectedTarget=0x", std::hex, owner_.getTargetGuid(), std::dec);
    }

    // 0x00809af0 -> 0x00808200, which begins with 0x005da020(spell): a trade
    // skill repeat of the refused spell ends with UPDATE_TRADESKILL_RECAST -
    // an interrupt by moving or a refusal of the next craft; another spell's
    // refusal leaves it.
    if (data.spellId != 0 && craftQueueSpellId_ == data.spellId) cancelCraftQueue();

    // 0x00809af0 -> 0x00808200: the player's cast of that count ends
    // (0x007fecc0); auto-repeating, its auto-repeat bit goes for any result
    // but 0x1b (0x00807560, only while 0x00d397d0 - the player's
    // auto-repeat target - is set).
    owner_.castVisualEnded(owner_.getPlayerGuid(), data.castCount, data.spellId);
    forgetPendingSwing(data.spellId);
    castEnded(owner_.getPlayerGuid(), data.castCount, data.spellId);
    dropHeldMissile(owner_.getPlayerGuid(), data.castCount);
    if (owner_.isAutoRepeating() && data.result != 0x1b)
        owner_.castVisuals().autoRepeatStopped(owner_.getPlayerGuid());
    // ...and 0x00808200 -> 0x008054f0 once the failure is shown (below).
    struct EndPending {
        SpellHandler& h; uint8_t count; bool wotlk;
        ~EndPending() { if (wotlk) h.pendingCastEnded(count); }
    } endPending{*this, data.castCount, isActiveExpansion("wotlk")};
    // The repeating spell itself refused: the repeat ends and the server is
    // told (0x00808200 -> 0x00807560(1)).
    if (owner_.isAutoRepeating() && data.result != 0x1b && data.spellId == owner_.autoRepeatSpellId())
        owner_.stopAutoRepeat(true);

    if (castFailureFizzles(data.result)) playFizzle(data.spellId, owner_.getPlayerGuid());  // 0x00808200

    // Show failure reason
    int powerType = -1;
    auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (auto playerUnit = std::dynamic_pointer_cast<Unit>(playerEntity)) {
        powerType = playerUnit->getPowerType();
    }
    // 0x00809af0: the cast's global cooldown is taken off (0x00808200 ->
    // 0x00804720), and a spell held until an event (Attributes 0x2000000)
    // leaves the history, unless refused as NOT_READY (0x00802970).
    {
        const int64_t now = historyNowMs();
        // NOT_READY whose first argument is 0 (the realm's), for a spell the
        // history holds until an event (0x00807da0: its own entry, or its
        // category's), lets that hold go first - 0x00808200 -> 0x00807f10
        // case 0x43: 0x00802970, 0x0053bac0, 0x0053cf10, then 0x005d6f10.
        // WoWee kept the button greyed until the realm's cooldown event.
        if (data.result == kSpellFailedNotReady && data.miscArgSent && data.miscArg == 0) {
            loadSpellNameCache();
            const auto it = owner_.spellNameCacheRef().find(data.spellId);
            if (it != owner_.spellNameCacheRef().end() && historyHeld(data.spellId, 0, it->second.category)) {
                playerHistory_.event(data.spellId, now, true);
                cooldownHistoryChanged(false, true);
            }
        }
        bool heldLetGo = false;
        if (data.result != kSpellFailedNotReady) {
            loadSpellNameCache();
            const auto it = owner_.spellNameCacheRef().find(data.spellId);
            if (it != owner_.spellNameCacheRef().end() && (it->second.attr & 0x2000000u) != 0) {
                playerHistory_.event(data.spellId, now, true);
                heldLetGo = true;
            }
        }
        // The two legs are separate in 0x00809af0: 0x00804720 runs 0x0053bac0
        // only over a list it changed, and the held-spell branch closes with
        // the display leg on its own - 0x0053bac0, 0x0053cf10 for the on-hold
        // sweep, then 0x005d6f10. WoWee fired 0x0053bac0 once for every reason
        // and never had the bags' part at all.
        if (playerHistory_.dropGlobalCooldown(data.spellId, now)) playerCooldownsChanged();
        if (heldLetGo) cooldownHistoryChanged(false, true);
    }
    // A failure that names an item the cache does not have - NEED_MORE_ITEMS,
    // REAGENTS, TOTEMS - waits for it: the client hands the item cache a
    // callback and raises the line from there (0x00808200 -> 0x007feb50,
    // 0x007fea80). Asked of here it came back empty and was never shown.
    if ((data.result == 0x37 || data.result == 0x64 || data.result == kCastResultTotems) &&
        data.miscArg != 0 && data.miscArg != cast_failure::kNoReagentNamed &&
        !(owner_.getItemInfo(data.miscArg) && owner_.getItemInfo(data.miscArg)->valid)) {
        static uint32_t failureWaits = 0;
        owner_.askItemThen(data.miscArg, "cast failure " + std::to_string(++failureWaits),
                           [this, data, powerType](bool found) {
                               if (!found) return;
                               const std::string late = castFailureMessage(owner_, data.spellId, data.result,
                                                                           powerType, data.miscArg, data.miscArg2);
                               if (late.empty()) return;
                               owner_.addUIError(late);
                               sayCastFailure(data.spellId, data.result);
                           });
    }
    std::string errMsg = castFailureMessage(owner_, data.spellId, data.result, powerType,
                                            data.miscArg, data.miscArg2);
    // A gathering cast fails in the same words as any other: the lines this
    // put in their place ("Failed.", "Already in use.", "Requires Mining
    // skill N.") are not the interface's.
    // Not at all while it repeats the last failure within three seconds
    // (cast_failure::RepeatHold): no line, no speech, no log.
    const auto holdNowMs = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                     std::chrono::steady_clock::now().time_since_epoch())
                                                     .count());
    // A custom error is said as it is worded (0x007fef10), each time, and is
    // not in the log.
    const bool custom = data.result == 0xac;
    if (!failureHold_.report(data.spellId, data.result, holdNowMs) && !custom) errMsg.clear();
    if (!errMsg.empty()) owner_.addUIError(errMsg);
    // And the combat log, in the words the screen was given (0x00808200 ->
    // 0x00751ad0).
    if (!errMsg.empty() && !custom && isActiveExpansion("wotlk")) owner_.combatLogFeed().castFailed(data.spellId, errMsg);

    // On screen and nowhere else. A cast failure went to the chat log as well
    // from here and from handleCastResult both, so the fix that took it out of
    // GameHandler::raiseUiError changed nothing that was being reported.

    // And the character's line for the failure's game error ("Not enough
    // mana", "That ability isn't ready yet"), the routine ones included -
    // the client speaks those most of all, one line at a time (0x00808200 ->
    // 0x005216f0 -> 0x00986d00).
    if (!errMsg.empty()) sayCastFailure(data.spellId, data.result, data.miscArg);

    // The event goes for any refusal at all, and which one is the reason's
    // doing (0x007fecc0): CHARMED, DONT_REPORT and SPELL_IN_PROGRESS - the
    // three that leave a cast running - say FAILED_QUIET, which the cast bar
    // does not listen for. 0x00809af0 fails the pending cast the count names
    // (0x008051d0), not whatever is casting: a spell sent during a cast and
    // refused SPELL_IN_PROGRESS leaves the running cast as it was.
    raiseCastEnd(owner_.getPlayerGuid(), data.castCount, data.spellId, data.result);
    if (casting_) return;
    // Remove lingering precast visual effects
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem())
            svs->cancelAllPrecastVisuals();
    }
    if (owner_.spellCastFailedCallbackRef()) owner_.spellCastFailedCallbackRef()(data.spellId);
}

void SpellHandler::castPowerSaid(uint64_t casterUnit, uint32_t spellId, uint32_t power, bool go) {
    // 0x00806700, 0x0080e1b0: cast flag 0x800 says the caster's power of the
    // spell's type, set where UNIT_FIELD_FLAGS_2 0x100 does not hold its
    // stats (health and runes are kept apart); a mana cost gone holds mana
    // regeneration for five seconds (0x0071c390).
    Unit* unit = owner_.getUnitByGuid(casterUnit);
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (!unit || it == owner_.spellNameCacheRef().end()) return;
    const auto type = static_cast<int32_t>(it->second.powerType);
    // Health (-2): the predicted health, through 0x00716050.
    if (type == -2) {
        if ((entityField(*unit, UF::UNIT_FIELD_FLAGS_2) & 0x100u) == 0)
            unit->setPredictedHealth(static_cast<int32_t>(power));
        return;
    }
    if (type == 5) return;
    if ((entityField(*unit, UF::UNIT_FIELD_FLAGS_2) & 0x100u) == 0)
        owner_.setPredictedPower(*unit, type, static_cast<int32_t>(power));
    if (go && type == 0) owner_.startFiveSecondRule(*unit);
}

void SpellHandler::handleSpellStart(network::Packet& packet) {
    SpellStartData data;
    if (!owner_.getPacketParsers()->parseSpellStart(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_SPELL_START, size=", packet.getSize());
        return;
    }
    LOG_DEBUG("SMSG_SPELL_START: caster=0x", std::hex, data.casterUnit, std::dec,
              " spell=", data.spellId, " castTime=", data.castTime,
              " target=0x", std::hex, data.targetGuid, std::dec);
    if (data.hasPower) castPowerSaid(data.casterUnit, data.spellId, data.power, false);
    // 0x00806700: with the power (0x800), a rune spell (PowerType 5) of the
    // player's whose UNIT_FIELD_FLAGS_2 lack 0x100 says its runes as it
    // begins (0x005ee240), as a go does.
    if (data.hasPower && data.hasRuneList && data.casterUnit == owner_.getPlayerGuid()) {
        loadSpellNameCache();
        const Unit* unit = owner_.getUnitByGuid(data.casterUnit);
        const auto it = owner_.spellNameCacheRef().find(data.spellId);
        if (unit && it != owner_.spellNameCacheRef().end() && it->second.powerType == 5 &&
            (entityField(*unit, UF::UNIT_FIELD_FLAGS_2) & 0x100u) == 0)
            owner_.runeListChanged(data.runesBefore, data.runesAfter, data.runeProgress);
    }
    if (isActiveExpansion("wotlk")) owner_.combatLogFeed().castStart(data.casterUnit, data.spellId, data.castFlags);

    // Classify spell targeting for animation selection:
    //   DIRECTED - targets a specific other unit (Frostbolt, Heal)
    //   OMNI     - self-cast or no explicit target (Arcane Explosion, buffs)
    //   AREA     - ground-targeted AoE with no unit target (Blizzard, Rain of Fire)
    auto classifyCast = [](uint64_t targetGuid, uint64_t casterGuid) -> SpellCastType {
        if (targetGuid == 0)            return SpellCastType::AREA;
        if (targetGuid == casterGuid)   return SpellCastType::OMNI;
        return SpellCastType::DIRECTED;
    };
    const SpellCastType castType = classifyCast(data.targetGuid, data.casterUnit);
    const bool rangedWeaponAttack = spellclass::isRangedWeaponAutoAttack(data.spellId);
    // 0x00805330: the cast's beginning on the caster (0x007fa2e0).
    if (owner_.spellCastBeginCallbackRef()) owner_.spellCastBeginCallbackRef()(data.casterUnit, data.spellId);
    // 0x00806700: a ranged spell (Attributes 0x2) shows the ammunition the
    // packet names on its caster (0x007206a0), none where it names none.
    if (owner_.unitAmmoCallbackRef()) {
        if (const auto attr = owner_.getSpellAttributes(data.spellId); attr && (*attr & 0x2u) != 0)
            owner_.unitAmmoCallbackRef()(data.casterUnit, data.ammoDisplayId, 0x1e, false);
    }
    // 0x00806700 -> 0x00805330(spell, cast time, 0) for a start not pending
    // (cast flags 0x1): the cast the caster shows. No cast object here is
    // aimed (+0x139) as it starts: 0x00809f80 marks an instant trajectory
    // cast, which buildTrajectoryCast sends without one, and 0x006fd6b0 one
    // whose cast time has passed (aimedCasts_).
    if ((data.castFlags & 0x1u) == 0) {
        cast_visual::Begin begin;
        begin.castCount = data.castCount;
        begin.spellId = data.spellId;
        begin.castTimeMs = static_cast<int32_t>(data.castTime);
        begin.casterIsActivePlayer = data.casterUnit == owner_.getPlayerGuid();
        begin.spell = owner_.castVisualSpell(data.spellId);
        owner_.castVisuals().started(data.casterUnit, begin);
    }
    // 0x00805330: the active mover's current cast (+0xa5c, +0xa60), which
    // its aimed cast's object is found by (0x00805180).
    const uint64_t mover = owner_.activeMover();
    if ((data.castFlags & 0x1u) == 0 && mover != 0 && data.casterUnit == mover)
        moverCast_ = MoverCast{data.casterUnit, data.castCount, data.spellId};
    // 0x00806700: the mover's aimed spell (SpellMissile Flags 0x1) begun
    // with a cast time - when it began and how long (0x006fbe50).
    if (mover != 0 && data.casterUnit == mover && data.castTime > 0 && spellIsAimed(data.spellId))
        aimState_.started(data.spellId, clientMs(), data.castTime);
    // 0x00806700: cast flag 0x4000000 gives the caster's immunities, which
    // the unit keeps (+0xa64 schools, +0xa68 mechanics, 0x00715aa0/0x00715ab0).
    if (data.hasImmunities && owner_.getEntityManager().getEntity(data.casterUnit)) {
        auto& lock = castLocks_[data.casterUnit];
        lock.schoolImmunity = data.schoolImmunity;
        lock.mechanicImmunity = data.mechanicImmunity;
    }
    // 0x00806700: the active player's cast turns it to its unit (kind 0).
    if (data.casterUnit == owner_.getPlayerGuid())
        owner_.clickToMoveCastStarted(data.spellId, data.targetFlags, data.targetGuid);

    // 0x00805330: a start not pending with a cast time, of a spell the gate
    // shows, is the cast the unit's bar shows (0x0072ab60); an instant's start
    // is none, and raises nothing.
    const bool shown = (data.castFlags & 0x1u) == 0 && data.castTime > 0 && !rangedWeaponAttack &&
                       castEventShownFor(data.spellId, data.casterUnit == owner_.getPlayerGuid(), false);
    if (shown) shownCasts_.castStarted(data.casterUnit, data.castCount, data.spellId);

    // Track cast bar for any non-player caster
    if (data.casterUnit != owner_.getPlayerGuid() && data.castTime > 0 && !rangedWeaponAttack) {
        if (shown) {
            auto& s = unitCastStates_[data.casterUnit];
            s.casting        = true;
            s.isChannel      = false;
            s.spellId        = data.spellId;
            s.timeTotal      = data.castTime / 1000.0f;
            s.timeRemaining  = s.timeTotal;
            s.castType       = castType;
            s.targetGuid     = data.targetGuid;
        }
        if (owner_.spellCastAnimCallbackRef()) {
            owner_.spellCastAnimCallbackRef()(data.casterUnit, true, false, castType);
        }
    }

    // Player's own cast
    if (data.casterUnit == owner_.getPlayerGuid() && shown) {
        runningCastCount_ = data.castCount;
        casting_ = true;
        castIsChannel_ = false;
        currentCastSpellId_ = data.spellId;
        // Cast from an item, the caster SMSG_SPELL_START names is the item.
        castItemGuid_ = data.casterGuid != data.casterUnit ? data.casterGuid : 0;
        castTargetGuid_ = data.targetGuid;
        castTimeTotal_ = data.castTime / 1000.0f;
        castTimeRemaining_ = castTimeTotal_;

        if (owner_.spellCastAnimCallbackRef()) {
            owner_.spellCastAnimCallbackRef()(owner_.getPlayerGuid(), true, false, castType);
        }

        // Hearthstone: pre-load terrain at bind point
        const bool isHearthstone = (data.spellId == ITEM_ID_HEARTHSTONE ||
                                    data.spellId == SPELL_ID_HEARTHSTONE);
        if (isHearthstone && owner_.hasHomeBindRef() && owner_.hearthstonePreloadCallbackRef()) {
            owner_.hearthstonePreloadCallbackRef()(owner_.homeBindMapIdRef(), owner_.homeBindPosRef().x, owner_.homeBindPosRef().y, owner_.homeBindPosRef().z);
        }
    }

    // 0x00805330 -> 0x0072ab60: a timed cast of the target, the focus or an
    // arena opponent is judged (0x007262e0) as it begins, before
    // UNIT_SPELLCAST_START; nothing else is raised for it - the bar reads
    // notInterruptible from UnitCastingInfo.
    if (shown && isActiveExpansion("wotlk") && castLockWatched(data.casterUnit, true))
        (void)evaluateCastLock(data.casterUnit, data.spellId);

    if (shown)
        for (const auto& unitId : owner_.unitTokensForGuid(data.casterUnit))
            owner_.fireAddonEvent("UNIT_SPELLCAST_START", spellcastArgs(unitId, data.spellId, data.castCount));
    // 0x00805330's close for every start not pending, an instant's too:
    // ACTIONBAR_UPDATE_STATE, CURRENT_SPELL_CAST_CHANGED for the player's or
    // its pet's cast (0x0053b480).
    if ((data.castFlags & 0x1u) == 0) sayCurrentCastChanged(data.casterUnit, data.castCount);

    // 0x00806700, for a caster in sight that is not the player and a spell
    // the client has: a cast at a unit (target flag 0x2) that is the player,
    // by one that may not help the player (0x007293d0), takes the caster for
    // the target where there is none (0x00755020).
    {
        const uint64_t player = owner_.getPlayerGuid();
        owner_.loadSpellNameCache();
        if (data.casterUnit != player && data.targetFlags && (*data.targetFlags & 0x2u) != 0 &&
            data.targetGuid == player && owner_.getEntityManager().hasEntity(data.casterUnit) &&
            owner_.spellNameCacheRef().count(data.spellId) != 0 && !owner_.unitMayAssist(data.casterUnit, player)) {
            if (auto* combat = owner_.getCombatHandler()) combat->autoTargetAttacker(data.casterUnit);
        }
    }

    // Trigger cast visual effect (precast/cast kit M2) at the caster's position:
    // every spell's, a profession's too - its kit hangs the tool in the hand
    // (0x0073a6c0). A ranged weapon's shot as well: its kits are the
    // weapon's (0x00720f80).
    triggerCastVisual(data.spellId, data.casterUnit, data.castTime, data.castCount);
}

void SpellHandler::noteMissileInFlight(const SpellGoData& data) {
    owner_.loadSpellNameCache();
    const auto spellIt = owner_.spellNameCacheRef().find(data.spellId);
    if (spellIt == owner_.spellNameCacheRef().end() || spellIt->second.missileSpeed == 0.0f) return;
    const float speed = spellIt->second.missileSpeed;
    auto& entities = owner_.getEntityManager();
    const auto caster = entities.getEntity(data.casterUnit);
    if (!caster) return;
    const glm::vec3 from(caster->getX(), caster->getY(), caster->getZ());
    const auto add = [&](const glm::vec3& to) {
        missilesInFlight_.add({.caster = data.casterUnit, .spellId = data.spellId, .castTime = data.castTime,
                               .arrivesAt = historyNowMs() + spell_missiles::flightMs(glm::length(to - from), speed)});
    };
    // To the destination where the targets have one, else to the first unit
    // hit, if the client knows it; otherwise none for these. The destination
    // is the wire's, in its transport's frame (0x009ab810).
    if ((data.targetFlags & 0x40u) != 0 && data.hasDestLocation) {
        add(targetPointInWorld(data.destTransportGuid, data.destX, data.destY, data.destZ));
    } else if (!data.hitTargets.empty()) {
        if (const auto target = entities.getEntity(data.hitTargets.front()))
            add(glm::vec3(target->getX(), target->getY(), target->getZ()));
    }
    // Target flag 0x80000: one more for each further place - one in a
    // transport's frame put in the world by it, and one whose transport is
    // not known left out (0x0080e1b0 -> 0x0074b4c0, 0x00804b20).
    for (const SpellGoExtraTarget& extra : data.extraTargets) {
        const glm::vec3 place(extra.x, extra.y, extra.z);
        if (extra.transportGuid == 0) {
            add(core::coords::serverToCanonical(place));
        } else if (const auto placed = pointInObjectFrame(extra.transportGuid, place)) {
            add(*placed);
        }
    }
}

void SpellHandler::handleSpellGo(network::Packet& packet) {
    SpellGoData data;
    if (!owner_.getPacketParsers()->parseSpellGo(packet, data)) return;
    noteMissileInFlight(data);
    if (isActiveExpansion("wotlk")) owner_.combatLogFeed().castGo(data);
    if ((data.targetFlags & 0x40u) && data.destLocationCounter != 0)
        rememberDestLocationCount(data.casterUnit, data.destLocationCounter);
    const bool rangedWeaponAttack = spellclass::isRangedWeaponAutoAttack(data.spellId);
    // Any cast going off, bar a pending one, lets the next failure be
    // reported (0x0080e1b0 clears 0x00d397c4).
    if ((data.castFlags & 0x1u) == 0) failureHold_.forget();
    // 0x0080e1b0 -> 0x007fecc0 for a cast not pending: the caster's shown
    // cast ends where it is this one.
    if ((data.castFlags & 0x1u) == 0) owner_.castVisualEnded(data.casterUnit, data.castCount, data.spellId);
    if (data.casterUnit == owner_.getPlayerGuid() && (data.castFlags & 0x1u) == 0) forgetPendingSwing(data.spellId);
    // 0x0080e1b0 -> 0x008054f0 at its close, for the player's pending cast
    // (not a pending go): its modalNextSpell follows.
    struct EndPending {
        SpellHandler& h; uint8_t count; bool ends;
        ~EndPending() { if (ends) h.pendingCastEnded(count); }
    } endPending{*this, data.castCount,
                 (data.castFlags & 0x1u) == 0 && data.casterUnit == owner_.getPlayerGuid() &&
                     isActiveExpansion("wotlk")};
    if ((data.castFlags & 0x1u) == 0) castEnded(data.casterUnit, data.castCount, data.spellId);
    if (data.hasPower) castPowerSaid(data.casterUnit, data.spellId, data.power, true);
    // 0x00805330 for a cast that had no start (instant), as for one that had.
    if (owner_.spellCastBeginCallbackRef()) owner_.spellCastBeginCallbackRef()(data.casterUnit, data.spellId);

    // 0x0080e1b0 (0x0080f5e4-0x0080f6a5): the player's own cast (caster and
    // caster unit the player, cast flags 0x41 clear) with an OPEN_LOCK
    // effect (0x21) on its one hit target, a game object of type 3 (chest):
    // that chest is the asked loot (0x006d6520 sets +0x18e0), so the loot
    // answer the opening brings is taken (0x006d53b0).
    if (data.casterUnit == owner_.getPlayerGuid() && data.casterGuid == data.casterUnit &&
        (data.castFlags & 0x41u) == 0 && data.hitTargets.size() == 1) {
        loadSpellNameCache();
        const auto it = owner_.spellNameCacheRef().find(data.spellId);
        const bool opensLock = it != owner_.spellNameCacheRef().end() &&
                               std::find(std::begin(it->second.effectIds), std::end(it->second.effectIds),
                                         33u) != std::end(it->second.effectIds);
        const auto target = opensLock ? owner_.getEntityManager().getEntity(data.hitTargets.front()) : nullptr;
        const uint16_t bytes1 = fieldIndex(UF::GAMEOBJECT_BYTES_1);
        if (target && target->getType() == ObjectType::GAMEOBJECT && bytes1 != 0xFFFF &&
            ((target->getField(bytes1) >> 8) & 0xFFu) == 3u) {
            if (auto* inv = owner_.getInventoryHandler()) inv->setAskedLoot(data.hitTargets.front());
        }
    }

    // 0x0080e1b0: a unit the player charmed (else summoned) - the pet - puts
    // the cast in the pet's history: its cooldown and category's, through
    // the modifiers, and its global cooldown; every 30 s the history is
    // pruned (0x00d3f608).
    {
        const int64_t now = historyNowMs();
        auto caster = owner_.getEntityManager().getEntity(data.casterUnit);
        if (caster && caster->isUnit() && data.casterUnit != owner_.getPlayerGuid()) {
            uint64_t by = entityGuidField(*caster, UF::UNIT_FIELD_CHARMEDBY);
            if (by == 0) {
                const uint16_t lo = fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_LO);
                const uint16_t hi = fieldIndex(UF::UNIT_FIELD_SUMMONEDBY_HI);
                by = (lo != 0xFFFF ? caster->getField(lo) : 0u) |
                     (static_cast<uint64_t>(hi != 0xFFFF ? caster->getField(hi) : 0u) << 32);
            }
            loadSpellNameCache();
            const auto it = owner_.spellNameCacheRef().find(data.spellId);
            if (by == owner_.getPlayerGuid() && it != owner_.spellNameCacheRef().end()) {
                const auto& e = it->second;
                spell_history::Entry h;
                h.spellId = data.spellId;
                h.start = now;
                h.duration = moddedCooldown(data.spellId, static_cast<int32_t>(e.recoveryMs));
                h.category = e.category;
                h.categoryStart = now;
                h.categoryDuration = (e.attrEx6 & 0x80000000u) == 0
                                         ? moddedCooldown(data.spellId, static_cast<int32_t>(e.categoryRecoveryMs))
                                         : static_cast<int32_t>(e.categoryRecoveryMs);
                h.onHold = (e.attr & 0x2000000u) != 0;  // 0x00801220
                h.gcdCategory = e.startRecoveryCategory;
                const auto gcdMods = spellModifiers(data.spellId, 21);
                h.gcd = spell_history::globalCooldown(
                    e.startRecoveryCategory,
                    static_cast<int32_t>(spell_mods::apply(static_cast<float>(e.startRecoveryMs), gcdMods)),
                    static_cast<int32_t>(e.startRecoveryMs), e.dmgClass, e.attr,
                    castSpeedOf(*caster));
                petHistory_.add(h);
                // 0x00805d70 refreshed the displays the moment it wrote the
                // record: 0x0053bac0 for a caster the character owns, and
                // 0x005d3090 when that caster is the pet - the bags' leg never
                // runs from here. WoWee wrote the number and said nothing, so
                // the pet bar's swirls came only from whatever else happened
                // to redraw them.
                playerCooldownsChanged();
                if (data.casterUnit == owner_.getPetGuid() && owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("PET_BAR_UPDATE_COOLDOWN", {});
            }
        }
        // The player's own cast, not from an item: its cooldown and its
        // category's (0x007fef60), begun now, held for Attributes 0x2000000.
        if (data.casterUnit == owner_.getPlayerGuid() && data.casterGuid == data.casterUnit) {
            loadSpellNameCache();
            if (const auto it = owner_.spellNameCacheRef().find(data.spellId);
                it != owner_.spellNameCacheRef().end()) {
                spell_history::Entry h;
                h.spellId = data.spellId;
                h.start = now;
                h.duration = moddedCooldown(data.spellId, static_cast<int32_t>(it->second.recoveryMs));
                h.category = it->second.category;
                h.categoryStart = now;
                h.categoryDuration = categoryCooldown(data.spellId, false);
                h.onHold = (it->second.attr & 0x2000000u) != 0;  // 0x00801220
                playerHistory_.add(h);
                // 0x0080e1b0's player legs both close with the bags' leg, the
                // same one the pet legs answer with 0x005d3090: a spell the
                // character cast shared its cooldown with the bag slot that
                // runs the same item, and that swirl only moves on this name.
                cooldownHistoryChanged(false);
            }
        }
        // Cast from an item of the player's whose use spell it is: the item
        // template's cooldown, category and category cooldown (0x00707e90 ->
        // 0x00706c50), the spell's own where under zero (the category under
        // one), begun now, as cast from that item.
        if (data.casterUnit == owner_.getPlayerGuid() && data.casterGuid != data.casterUnit) {
            loadSpellNameCache();
            const auto item = owner_.onlineItemsRef().find(data.casterGuid);
            const auto it = owner_.spellNameCacheRef().find(data.spellId);
            const auto* info = item != owner_.onlineItemsRef().end() ? owner_.getItemInfo(item->second.entry) : nullptr;
            const ItemQueryResponseData::ItemSpell* use = nullptr;
            for (size_t k = 0; info && info->valid && k < info->spells.size() && !use; ++k)
                if (info->spells[k].spellId != 0 && info->spells[k].spellTrigger == 0) use = &info->spells[k];
            if (it != owner_.spellNameCacheRef().end() && use && use->spellId == data.spellId) {
                playerHistory_.add(spell_history::itemSpellEntry(
                    data.spellId, item->second.entry, now, (it->second.attr & 0x2000000u) != 0,
                    use->cooldown, static_cast<int32_t>(use->category), use->categoryCooldown,
                    static_cast<int32_t>(it->second.recoveryMs), it->second.category,
                    static_cast<int32_t>(it->second.categoryRecoveryMs)));
                playerCooldownsChanged();
                if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("BAG_UPDATE_COOLDOWN", {});
            } else if (it != owner_.spellNameCacheRef().end() && item != owner_.onlineItemsRef().end() &&
                       !(info && info->valid)) {
                // The template is not cached: the client asks for it with
                // 0x00808de0 as the callback, keeping the cast's spell, its
                // start and its hold by the item (0x006f6020 takes it back).
                lateItemCooldowns_[item->second.entry] =
                    LateItemCooldown{data.spellId, now, (it->second.attr & 0x2000000u) != 0};
                owner_.ensureItemInfo(item->second.entry);
            }
        }
        // A rune spell (PowerType 5) of the player's says which runes it
        // used (0x0080e1b0 -> 0x005ee240), given with its power (0x800).
        if (data.hasPower && data.hasRuneList && data.casterUnit == owner_.getPlayerGuid()) {
            if (const auto it = owner_.spellNameCacheRef().find(data.spellId);
                it != owner_.spellNameCacheRef().end() && it->second.powerType == 5)
                owner_.runeListChanged(data.runesBefore, data.runesAfter, data.runeProgress);
        }
        if (now - historyPruneAt_ >= 0) {
            historyPruneAt_ = now + 30000;
            playerHistory_.prune(now);
            petHistory_.prune(now);
        }
    }

    // What a go says of its caster's casts (0x0080e1b0 -> 0x007fecc0 with
    // 0xbb): a pending one - a proc, a spell another sets off - nothing at
    // all, any other UNIT_SPELLCAST_SUCCEEDED, and UNIT_SPELLCAST_STOP with it
    // only where it is the cast that runs.
    const bool pendingGo = (data.castFlags & 0x1u) != 0;
    const bool endsRunningCast = !pendingGo && casting_ && !castIsChannel_ &&
                                 shownCasts_.isShown(data.casterUnit, data.castCount, data.spellId);
    // Another cast of the player's runs on through it.
    const bool otherCastRuns = data.casterUnit == owner_.getPlayerGuid() && casting_ && !endsRunningCast;

    if (data.casterUnit == owner_.getPlayerGuid()) {
        owner_.loadSpellNameCache();
        // 0x0080e1b0: a spell that ends in loot - pick pocket (71), skinning
        // (95, 116), and disenchanting, prospecting and milling (99, 127,
        // 158) while a click would auto loot (0x00513700) - has its loot
        // taken at once per autoLootDefault, where nothing began it already.
        if (const auto it = owner_.spellNameCacheRef().find(data.spellId);
            it != owner_.spellNameCacheRef().end() && !owner_.isAutoLoot()) {
            for (const uint32_t effect : it->second.effectIds) {
                const bool loots = effect == 71 || effect == 95 || effect == 116;
                const bool breaks = effect == 99 || effect == 127 || effect == 158;
                if (loots || (breaks && owner_.clickAutoLoots())) {
                    owner_.setAutoLoot(addons::storedCVarValue("autoLootDefault", "0") != "0");
                    break;
                }
            }
        }
        if (!otherCastRuns) {
            casting_ = false;
            castIsChannel_ = false;
            currentCastSpellId_ = 0;
            castTimeRemaining_ = 0.0f;
            castTimeTotal_ = 0.0f;

            if (owner_.spellCastAnimCallbackRef() && !rangedWeaponAttack) {
                owner_.spellCastAnimCallbackRef()(owner_.getPlayerGuid(), false, false, SpellCastType::OMNI);
            }
        }
    } else {
        // For non-player casters: if no tracked cast state exists, this was an
        // instant cast - play a brief one-shot spell animation before stopping
        auto castIt = unitCastStates_.find(data.casterUnit);
        bool wasTrackedCast = (castIt != unitCastStates_.end());
        // Classify NPC instant spell from SPELL_GO target info
        SpellCastType npcGoType = SpellCastType::OMNI;
        if (data.targetGuid != 0 && data.targetGuid != data.casterUnit)
            npcGoType = SpellCastType::DIRECTED;
        else if (data.targetGuid == 0 && data.hitCount > 1)
            npcGoType = SpellCastType::AREA;
        if (!wasTrackedCast && !rangedWeaponAttack && owner_.spellCastAnimCallbackRef()) {
            owner_.spellCastAnimCallbackRef()(data.casterUnit, true, false, npcGoType);
        }
        if (!rangedWeaponAttack && owner_.spellCastAnimCallbackRef()) {
            owner_.spellCastAnimCallbackRef()(data.casterUnit, false, false, SpellCastType::OMNI);
        }
    }

    // A spell with no Speed whose AttributesEx2 lacks 0x80 settles its misses
    // here (0x0080e1b0's loop at 0x0080ea84); any other's settle where its
    // missile lands (0x00702fc0, 0x00700e20 - SpellVisualSystem's miss sink,
    // GameHandler::fireSpellMissileMiss) - their combat text, UNIT_COMBAT
    // and log line - and never play the parry and block sounds, which only
    // this loop plays.
    const float missSpeed = [&] {
        owner_.loadSpellNameCache();
        const auto it = owner_.spellNameCacheRef().find(data.spellId);
        return it != owner_.spellNameCacheRef().end() ? it->second.missileSpeed : 0.0f;
    }();
    const bool missesAtCast =
        unit_combat::missesRaisedAtCast(missSpeed, owner_.getSpellAttributesEx2(data.spellId));
    if (missesAtCast && !data.missTargets.empty()) {
        // The misses' caster: the cast's first guid where that is a unit or
        // a game object, else its unit (0x0080e9ba).
        uint64_t missCaster = data.casterUnit;
        if (auto casterEntity = owner_.getEntityManager().getEntity(data.casterGuid);
            casterEntity && (casterEntity->isUnit() || casterEntity->getType() == ObjectType::GAMEOBJECT)) {
            missCaster = data.casterGuid;
        }
        const bool raises = unit_combat::spellRaises(owner_.getSpellAttributes(data.spellId));
        const uint64_t spellCasterGuid = data.casterUnit != 0 ? data.casterUnit : data.casterGuid;
        const bool playerIsCaster = (spellCasterGuid == owner_.getPlayerGuid());
        const auto unitKnown = [&](uint64_t guid) {
            if (guid == owner_.getPlayerGuid() && guid != 0) return true;
            const auto e = owner_.getEntityManager().getEntity(guid);
            return e && e->isUnit();
        };
        for (const auto& m : data.missTargets) {
            // Its combat text (0x0071f990, on a unit the client knows) and
            // UNIT_COMBAT (0x00513410), for a spell its log does not hide.
            if (raises) {
                if (unitKnown(m.targetGuid) && owner_.combatTextOurs(spellCasterGuid, m.targetGuid))
                    owner_.addCombatText(combatTextTypeFromSpellMissInfo(m.missType), 0, data.spellId,
                                         playerIsCaster, 0, spellCasterGuid, m.targetGuid);
                owner_.fireUnitCombat(m.targetGuid, unit_combat::missAction(m.missType), 0,
                                      unit_combat::kPhysicalSchoolMask, 0);
            }
            // A reflected spell that came back with a result of its own: the
            // same for the cast's unit, the packet's second guid (0x0080eb84
            // pushes -0x38(%ebp), loaded from the packet's +0x10 at
            // 0x0080e1d5), whatever it is.
            if (m.missType == 11 && m.reflectResult != 0 && raises) {
                if (unitKnown(data.casterUnit) && owner_.combatTextOurs(spellCasterGuid, data.casterUnit))
                    owner_.addCombatText(combatTextTypeFromSpellMissInfo(m.reflectResult), 0, data.spellId,
                                         playerIsCaster, 0, spellCasterGuid, data.casterUnit);
                owner_.fireUnitCombat(data.casterUnit, unit_combat::missAction(m.reflectResult), 0,
                                      unit_combat::kPhysicalSchoolMask, 0);
            }
            // On a target the client knows, its parry and block sounds
            // (0x00755850; rendering/melee_sound.hpp).
            if (owner_.spellMissCallbackRef() && unitKnown(m.targetGuid))
                owner_.spellMissCallbackRef()(missCaster, m.targetGuid, m.missType, data.spellId);
        }
    }

    // 0x007fecc0 with the sentinel past the failures: UNIT_SPELLCAST_SUCCEEDED,
    // the stop after it for the cast shown.
    if (!pendingGo) raiseCastEnd(data.casterUnit, data.castCount, data.spellId, cast_failure::kWentOff);

    // The trade skill repeat (0x005da070, called from 0x0080e1b0 at
    // 0x0080f61f - after UNIT_SPELLCAST_SUCCEEDED, 0x007fecc0 at 0x0080e763 -
    // for a go whose caster and casting unit are both the player and whose
    // cast flags have neither 0x1 nor 0x40): the repeated spell counts down -
    // cast again with UPDATE_TRADESKILL_RECAST while some are left, the
    // repeat cleared WITHOUT the event at the last one; any other spell's go
    // ends the repeat with the event. A spell cast from a SUCCEEDED handler
    // thus goes out before the next craft.
    const bool repeat = craftQueueSpellId_ != 0 || craftQueueRemaining_ != 0;
    if (repeat && data.casterUnit == owner_.getPlayerGuid() && data.casterGuid == owner_.getPlayerGuid() &&
        (data.castFlags & 0x41u) == 0) {
        if (craftQueueRemaining_ > 0 && craftQueueSpellId_ == data.spellId) {
            --craftQueueRemaining_;
            if (craftQueueRemaining_ > 0) {
                LOG_INFO("Craft queue: re-casting spell=", craftQueueSpellId_,
                         " remaining=", craftQueueRemaining_);
                castSpell(craftQueueSpellId_, 0);
                owner_.fireAddonEvent("UPDATE_TRADESKILL_RECAST", {});
            } else {
                craftQueueSpellId_ = 0;
            }
        } else {
            craftQueueSpellId_ = 0;
            craftQueueRemaining_ = 0;
            owner_.fireAddonEvent("UPDATE_TRADESKILL_RECAST", {});
        }
    }

    // No impact sound of its own here: the impact kit plays its SoundID
    // where and when it plays - on a missile's arrival for one that flies
    // (SpellVisualSystem::playSpellVisual, 0x00745230). A sound by the
    // spell's school was played here at SMSG_SPELL_GO instead.

    // Trigger spell visual effects: cast kit at caster + impact kit at each
    // hit target. A ranged weapon's shot too, which shows its weapon's visual
    // (0x00720f80): a bow's kits, a wand's bolt.
    {
        uint32_t visualId = owner_.getUnitSpellVisualId(data.casterUnit, data.spellId);
        if (visualId != 0) {
            // 0x0080e1b0: a cast marked aimed (+0x139) - the client launched
            // its own (0x006fd6b0) - plays neither its CastKit (0x0080ee72
            // tests +0x139 too) nor missiles here.
            const auto aimed = std::find_if(aimedCasts_.begin(), aimedCasts_.end(), [&](const MoverCast& c) {
                return c.caster == data.casterUnit && c.castCount == data.castCount && c.spellId == data.spellId;
            });
            const bool launchedHere = aimed != aimedCasts_.end();
            if (launchedHere) aimedCasts_.erase(aimed);
            // The CastKit on the caster in sight (0x0080ee72, kit type 0).
            glm::vec3 casterPos;
            const bool haveCasterPos = resolveUnitPosition(data.casterUnit, casterPos);
            if (haveCasterPos) {
                if (auto* renderer = owner_.services().renderer) {
                    if (auto* svs = renderer->getSpellVisualSystem()) {
                        // Where its kits' chains go (0x00724f50, 0x00715400),
                        // aimed or not.
                        std::optional<glm::vec3> destination;
                        if ((data.targetFlags & 0x40u) && data.hasDestLocation)
                            destination = core::coords::canonicalToRender(
                                targetPointInWorld(data.destTransportGuid, data.destX, data.destY, data.destZ));
                        svs->setUnitCastTargets(data.casterUnit, data.spellId, data.hitTargets, destination);
                        if (!launchedHere)
                            svs->playSpellVisual(visualId, casterPos, /*useImpactKit=*/false,
                                                 owner_.resolveUnitRenderInstance(data.casterUnit), false,
                                                 data.spellId);
                    }
                }
            }
            // Impact visual at each hit target - when a missile carries it,
            // on the missile's arrival instead.
            bool flewToPlace = false;
            const std::vector<uint64_t> carried =
                launchedHere ? std::vector<uint64_t>{} : launchSpellMissiles(data, visualId, &flewToPlace);
            // A cast at a place (target flag 0x40) plays its area kits there;
            // the ImpactAreaKit as its missile lands where one flies
            // (0x0080e1b0, 0x00700e20).
            if ((data.targetFlags & 0x40u) && data.hasDestLocation) {
                if (auto* renderer = owner_.services().renderer) {
                    if (auto* svs = renderer->getSpellVisualSystem()) {
                        // The spell's speed times the ImpactAreaKit where no
                        // missile carries it (0x0080e1b0, 0x00728050 mode 1).
                        const auto spellIt = owner_.spellNameCacheRef().find(data.spellId);
                        const float speed =
                            spellIt != owner_.spellNameCacheRef().end() ? spellIt->second.missileSpeed : 0.0f;
                        svs->playSpellAreaKits(
                            visualId,
                            core::coords::canonicalToRender(
                                targetPointInWorld(data.destTransportGuid, data.destX, data.destY, data.destZ)),
                            flewToPlace, data.spellId, data.casterUnit, speed,
                            haveCasterPos ? std::optional<glm::vec3>(casterPos) : std::nullopt);
                    }
                }
            }
            for (const auto& tgt : data.hitTargets) {
                if (tgt != 0 && std::find(carried.begin(), carried.end(), tgt) == carried.end()) {
                    triggerImpactVisual(data.spellId, tgt, data.casterUnit);
                }
            }
            // The cast has gone; a held missile its launch did not take goes
            // with it (0x0080e1b0 -> 0x007fecc0).
            if ((data.castFlags & 0x1u) == 0) dropHeldMissile(data.casterUnit, data.castCount);
        }
    }
}

void SpellHandler::handleSpellCooldown(network::Packet& packet) {
    const bool isClassicFormat = isClassicLikeExpansion();

    if (!packet.hasRemaining(8)) return;
    const uint64_t cooldownGuid = packet.readUInt64();

    uint8_t cooldownFlags = 0;
    if (!isClassicFormat) {
        if (!packet.hasRemaining(1)) return;
        cooldownFlags = packet.readUInt8();
    }
    // 0x00806dd0: the player's or the pet's go into its history - begun
    // now, the time sent or else the spell's own through the modifiers (the
    // category's through 0x007fef60), with the global cooldown for flag 1
    // unless held (0x00801220; flag 2 never holds).
    const bool forPlayer = cooldownGuid == owner_.getPlayerGuid();
    if (cooldownGuid != 0 && (forPlayer || cooldownGuid == owner_.getPetGuid()) && !isClassicFormat) {
        loadSpellNameCache();
        const int64_t now = historyNowMs();
        auto& history = forPlayer ? playerHistory_ : petHistory_;
        while (packet.getRemainingSize() >= 8) {
            const uint32_t spellId = packet.readUInt32();
            const uint32_t cooldownMs = packet.readUInt32();
            const auto it = owner_.spellNameCacheRef().find(spellId);
            if (it == owner_.spellNameCacheRef().end()) continue;
            const auto& e = it->second;
            spell_history::Entry h;
            h.spellId = spellId;
            h.start = now;
            h.duration = cooldownMs != 0 ? static_cast<int32_t>(cooldownMs)
                                         : moddedCooldown(spellId, static_cast<int32_t>(e.recoveryMs));
            h.category = e.category;
            h.categoryStart = now;
            h.categoryDuration = cooldownMs != 0 ? 0 : categoryCooldown(spellId, !forPlayer);
            h.onHold = (cooldownFlags & 0x2) == 0 && (e.attr & 0x2000000u) != 0;
            // StartRecoveryTime through its modifiers (op 21), not hastened.
            if ((cooldownFlags & 0x1) != 0 && !h.onHold) {
                h.gcdCategory = e.startRecoveryCategory;
                h.gcd = static_cast<int32_t>(
                    spell_mods::apply(static_cast<float>(e.startRecoveryMs), spellModifiers(spellId, 21)));
            }
            history.add(h);
        }
    }
    packet.skipAll();

    LOG_DEBUG("handleSpellCooldown: parsed for ",
              isClassicFormat ? "Classic" : "TBC/WotLK", " format");
    // 0x00806dd0 reads the guid before anything else and drops the packet
    // whole when it is neither the player's nor the pet's - no record written
    // and no display told to look again, so a cooldown for anyone else used to
    // set off every cooldown frame the character has.
    if (cooldownGuid != 0 && (forPlayer || cooldownGuid == owner_.getPetGuid()))
        cooldownHistoryChanged(!forPlayer);
}

void SpellHandler::handleResetRangedCombatTimer(network::Packet& packet) {
    // 0x008071c0: a duration in milliseconds, and every known spell that is
    // a ranged attack (Attributes 0x2) - not AttributesEx2 0x20000 nor
    // AttributesEx4 0x10000000 - goes into the player's history as begun now
    // for that long, with no category; then the cooldown displays look again.
    if (!packet.hasRemaining(4)) return;
    const int32_t duration = static_cast<int32_t>(packet.readUInt32());
    packet.skipAll();
    loadSpellNameCache();
    const int64_t now = historyNowMs();
    for (uint32_t spellId : knownSpells_) {
        const auto it = owner_.spellNameCacheRef().find(spellId);
        if (it == owner_.spellNameCacheRef().end()) continue;
        const auto& e = it->second;
        if ((e.attr & 0x2u) == 0 || (e.attrEx2 & 0x20000u) != 0 || (e.attrEx4 & 0x10000000u) != 0) continue;
        if (duration == 0) continue;
        spell_history::Entry h;
        h.spellId = spellId;
        h.start = now;
        h.duration = duration;
        playerHistory_.add(h);
    }
    cooldownHistoryChanged(false);
}

void SpellHandler::handleCooldownEvent(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t spellId = packet.readUInt32();
    uint64_t eventGuid = 0;
    if (packet.hasRemaining(8))
        eventGuid = packet.readUInt64();
    // 0x00804010: the held cooldown begins now (0x00802970) - the pet's,
    // else the player's. The guid the packet names is what decides the store,
    // and with it the display leg that closes 0x00802ba0: a pet cooldown
    // redraws the pet bar, and the bags stay out of it.
    const bool forPet = eventGuid != 0 && eventGuid == owner_.getPetGuid();
    (forPet ? petHistory_ : playerHistory_).event(spellId, historyNowMs(), false);
    cooldownHistoryChanged(forPet, true);
}

/// Keep the by-guid copy of a unit's auras in step with the target view.
///
/// Every unit but the player is kept by guid as well, because that is the only
/// list a party or raid frame can reach: UnitBuff("party1", i) resolves a guid
/// and asks for it. Updates for a unit that happened to be the current target
/// went to the target's own list *instead* of that one, and the target's list
/// is emptied the moment the target changes.
///
/// So a healer watching a party member lost their buffs from the party frame as
/// soon as they clicked on them, and a buff cast on them while they were
/// targeted never appeared there at all - which reads exactly like the buff
/// being cancelled, or never landing.
const std::vector<AuraSlot>& SpellHandler::getTargetAuras() const {
    const uint64_t player = owner_.getPlayerGuid();
    return player != 0 && owner_.getTargetGuid() == player ? playerAuras_ : targetAuras_;
}

const std::vector<AuraSlot>* SpellHandler::getUnitAuras(uint64_t guid) const {
    if (guid != 0 && guid == owner_.getPlayerGuid()) return &playerAuras_;
    auto it = unitAurasCache_.find(guid);
    return (it != unitAurasCache_.end()) ? &it->second : nullptr;
}

void SpellHandler::mirrorAurasByGuid(uint64_t guid, const std::vector<AuraSlot>& auras) {
    if (guid == 0 || guid == owner_.getPlayerGuid()) return;
    auto& cached = unitAurasCache_[guid];
    if (&cached != &auras) cached = auras;
}

void SpellHandler::replayAuraStateKits() {
    // A teleport resets the spell visuals, the aura kits on every unit
    // among them, while the units the server keeps in view keep their
    // auras and are not sent them again; and the auras sent while the world
    // loads come before the visual system can resolve a spell's visual. Either
    // way an imp's Phase Shift lost its fade until the imp cast it again.
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!svs) return;
    const auto replay = [svs](uint64_t guid, const std::vector<AuraSlot>& auras) {
        std::vector<rendering::SpellVisualSystem::AuraSlotSpell> slots;
        for (size_t slot = 0; slot < auras.size(); ++slot) {
            if (auras[slot].spellId == 0) continue;
            slots.push_back({.slot = static_cast<uint32_t>(slot), .spellId = auras[slot].spellId,
                             .casterGuid = auras[slot].casterGuid});
        }
        if (!slots.empty()) svs->replayUnitAuraSlots(guid, slots);
    };
    if (owner_.getPlayerGuid() != 0) replay(owner_.getPlayerGuid(), playerAuras_);
    for (const auto& [guid, auras] : unitAurasCache_) {
        if (owner_.getEntityManager().getEntity(guid)) replay(guid, auras);
    }
}

bool SpellHandler::clientTriggersRunOn(uint64_t unitGuid) const {
    const uint64_t player = owner_.getPlayerGuid();
    if (unitGuid == 0 || player == 0) return false;
    if (unitGuid == player) return true;
    // 0x00718b70: the unit's charmer, else its creator - the unit itself
    // where it has neither - if a player; else that one's charmer or
    // creator, if a player. Each must be in view.
    auto& entities = owner_.getEntityManager();
    const auto master = [](const Entity& e) {
        const uint64_t c = entityGuidField(e, UF::UNIT_FIELD_CHARMEDBY);
        return c != 0 ? c : entityGuidField(e, UF::UNIT_FIELD_CREATEDBY);
    };
    auto first = entities.getEntity(unitGuid);
    if (!first || !first->isUnit()) return false;
    if (const uint64_t m = master(*first); m != 0) first = entities.getEntity(m);
    if (!first || !first->isUnit()) return false;
    if (first->getType() == ObjectType::PLAYER) return first->getGuid() == player;
    const uint64_t m2 = master(*first);
    if (m2 == 0) return false;
    const auto second = entities.getEntity(m2);
    return second && second->getType() == ObjectType::PLAYER && second->getGuid() == player;
}

void SpellHandler::startClientTriggers(uint64_t unitGuid, uint32_t spellId) {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return;
    const auto& e = it->second;
    const uint32_t now = static_cast<uint32_t>(core::appTimeSeconds() * 1000.0);
    for (int k = 0; k < 3; ++k) {
        if (e.effectAuraIds[k] != kAuraPeriodicTriggerFromClient) continue;
        // EffectAmplitude through the player's spell mods, op 0x13
        // (0x007fdb50).
        int period = e.effectAmplitudeMs[k];
        const spell_mods::Sum mods = owner_.getSpellModifiers(spellId, GameHandler::SpellModOp::ActivationTime);
        if (mods.any) period = applySpellModifier(period, mods.flat, mods.pct);
        clientTriggers_.add(unitGuid, spellId, e.effectTriggerSpell[k], static_cast<uint32_t>(period), now);
    }
}

void SpellHandler::updateHumanoidMorphs() {
    if (humanoidMorphEntry_ == 0 && humanoidShown_.empty()) return;
    const uint64_t player = owner_.getPlayerGuid();
    auto& entities = owner_.getEntityManager();
    const auto self = entities.getEntity(player);
    // 0x0072cc30: a humanoid (creature type 7), not the player; with flag 1
    // only a player the player regards as hostile (0x00514080).
    const auto qualifies = [&](const Entity& e) {
        if (!e.isUnit() || e.getGuid() == player) return false;
        if (creatureTypeOf(owner_, e) != 7) return false;
        if ((humanoidMorphFlags_ & 1u) != 0) {
            if (e.getType() != ObjectType::PLAYER) return false;
            if (self && owner_.unitReactionsBothWays(*self, e).first >= 2) return false;
        }
        return true;
    };
    std::vector<uint64_t> rebuild;
    for (const auto& [guid, entity] : entities.getEntities()) {
        if (!entity || !entity->isUnit()) continue;
        HumanoidShown& shown = humanoidShown_[guid];
        if (!qualifies(*entity)) {
            if (shown.display != 0) {
                shown = {};
                rebuild.push_back(guid);
            }
        } else if (humanoidMorphEntry_ == 0 || humanoidMorphEntry_ == shown.entry) {
            if (humanoidMorphEntry_ == 0 && shown.entry != 0) {
                shown = {};
                rebuild.push_back(guid);
            }
        } else {
            // A random one of the entry's displays (the creature query's
            // four, 0x0067b6a0), once its answer is in.
            const auto& cache = owner_.getCreatureInfoCache();
            const auto it = cache.find(humanoidMorphEntry_);
            if (it == cache.end()) {
                owner_.queryCreatureInfo(humanoidMorphEntry_, 0);
                continue;
            }
            uint32_t n = 0;
            for (uint32_t d : it->second.displayId) n += d != 0 ? 1u : 0u;
            if (n == 0) continue;
            shown.entry = humanoidMorphEntry_;
            shown.display = it->second.displayId[static_cast<uint32_t>(std::rand()) % n];
            rebuild.push_back(guid);
        }
    }
    std::erase_if(humanoidShown_, [&](const auto& kv) {
        return kv.second.entry == 0 && kv.second.display == 0;
    });
    // Its model built again with the display (vtable +0x1c).
    for (uint64_t guid : rebuild) owner_.rebuildUnitModel(guid);
}

void SpellHandler::onUnitCharmedByChanged(uint64_t unitGuid, uint64_t oldCharmer) {
    const uint64_t player = owner_.getPlayerGuid();
    if (player == 0) return;
    if (oldCharmer == player) {
        clientTriggers_.remove(unitGuid, 0);
        return;
    }
    auto entity = owner_.getEntityManager().getEntity(unitGuid);
    if (!entity || !entity->isUnit() || entityGuidField(*entity, UF::UNIT_FIELD_CHARMEDBY) != player) return;
    const auto it = unitAurasCache_.find(unitGuid);
    if (it == unitAurasCache_.end()) return;
    for (const AuraSlot& a : it->second) {
        if (a.spellId != 0) startClientTriggers(unitGuid, a.spellId);
    }
}

void SpellHandler::onPlayerAuraVision(uint8_t vision) {
    const std::optional<uint8_t> before = std::exchange(auraVisionSeen_, vision);
    if (!before || *before == vision) return;
    const auto changed = static_cast<uint32_t>(*before ^ vision);
    auto* renderer = owner_.services().renderer;
    auto* svs = renderer ? renderer->getSpellVisualSystem() : nullptr;
    if (!svs) return;
    // 0x00727a70 for each unit: an aura whose vision mask (0x007fe3e0)
    // meets a changed bit is taken off (0x0071e930) where the player now
    // lacks the vision, and put on again (0x00724820) where it has it -
    // setUnitAuraSlot asks the player's vision as it is now.
    const auto again = [&](uint64_t guid, const std::vector<AuraSlot>& auras) {
        for (size_t slot = 0; slot < auras.size(); ++slot) {
            const uint32_t spellId = auras[slot].spellId;
            if (spellId == 0 || (owner_.spellRequiredVision(spellId) & changed) == 0) continue;
            svs->setUnitAuraSlot(guid, static_cast<uint32_t>(slot), spellId, auras[slot].casterGuid);
        }
    };
    if (owner_.getPlayerGuid() != 0) again(owner_.getPlayerGuid(), playerAuras_);
    for (const auto& [guid, auras] : unitAurasCache_) {
        if (owner_.getEntityManager().getEntity(guid)) again(guid, auras);
    }
}

void SpellHandler::logAuraChanges(uint64_t unit, const std::vector<AuraSlot>& before,
                                  const std::vector<std::pair<uint8_t, AuraSlot>>& updates, uint64_t nowMs) {
    auto& feed = owner_.combatLogFeed();
    const auto active = [](const AuraSlot& a) { return a.spellId != 0 && (a.flags & 7u) != 0; };
    const auto debuff = [](const AuraSlot& a) { return (a.flags & 0x80u) != 0; };
    // When a slot's aura runs out: its time as sent, or none.
    const auto expiry = [](const AuraSlot& a, uint64_t sentAt) -> uint64_t {
        return a.durationMs >= 0 ? sentAt + static_cast<uint64_t>(a.durationMs) : 0;
    };
    // What went: an aura that is not there now as it was.
    for (const auto& [slot, now] : updates) {
        if (slot >= before.size()) continue;
        const AuraSlot& was = before[slot];
        const bool kept = was.spellId == now.spellId && (now.flags & 7u) != 0;
        if ((active(was) && !kept) || now.spellId == 0)
            feed.aura(unit, was.casterGuid, was.spellId, debuff(was), false);
    }
    // What came, or changed: a new aura, its stack, or its time.
    for (const auto& [slot, now] : updates) {
        if (!active(now)) continue;
        const bool known = slot < before.size();
        const bool same = known && active(before[slot]) && before[slot].spellId == now.spellId;
        if (!same) {
            feed.aura(unit, now.casterGuid, now.spellId, debuff(now), true);
        } else if (before[slot].charges != now.charges) {
            feed.auraDose(unit, now.casterGuid, now.spellId, before[slot].charges, now.charges, debuff(now));
        } else if (expiry(before[slot], before[slot].receivedAtMs) != expiry(now, nowMs)) {
            feed.auraRefresh(unit, now.casterGuid, now.spellId, debuff(now));
        }
    }
}

void SpellHandler::noteTrackingAuras(const std::vector<uint32_t>& changed, const std::vector<AuraSlot>& auras) {
    // 0x00727760 and 0x00722090 -> 0x0057ea30: one of the player's tracking
    // spells (0x0053bd10) came or went. One that came takes the place of the
    // menu's own entry (0x0057e070), and the minimap hears of either.
    constexpr uint32_t kAuraTrackCreatures = 44, kAuraTrackResources = 45;
    bool any = false, came = false;
    for (const uint32_t spell : changed) {
        if (spell == 0 || !knownSpells_.count(spell) ||
            !(owner_.spellAppliesAura(spell, kAuraTrackCreatures) || owner_.spellAppliesAura(spell, kAuraTrackResources)))
            continue;
        any = true;
        came = came || std::any_of(auras.begin(), auras.end(), [spell](const AuraSlot& a) { return a.spellId == spell; });
    }
    if (came && owner_.minimapOtherTracking() >= 0) {
        owner_.setMinimapOtherTracking(-1);
        addons::setStoredCVar("minimapTrackedInfo", "");
    }
    if (any && owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MINIMAP_UPDATE_TRACKING", {});
}

void SpellHandler::handleAuraUpdate(network::Packet& packet, bool isAll) {
    AuraUpdateData data;
    if (!owner_.getPacketParsers()->parseAuraUpdate(packet, data, isAll)) return;
    // 0x007300a0: only a unit in sight takes it (0x004d4db0 mask 8); for any
    // other the rest of the packet is skipped and nothing is kept.
    if (isActiveExpansion("wotlk") && data.guid != owner_.getPlayerGuid() &&
        !owner_.getEntityManager().hasEntity(data.guid))
        return;

    std::vector<AuraSlot>* auraList = nullptr;
    if (data.guid == owner_.getPlayerGuid()) {
        auraList = &playerAuras_;
    } else if (data.guid == owner_.getTargetGuid()) {
        auraList = &targetAuras_;
    }
    if (data.guid != 0 && data.guid != owner_.getPlayerGuid() && data.guid != owner_.getTargetGuid()) {
        auraList = &unitAurasCache_[data.guid];
    }

    if (auraList) {
        // The slots as they were, for the client-triggered auras that come
        // and go with them (0x00724820, 0x0071e930).
        const std::vector<AuraSlot> slotsBefore = *auraList;
        if (isAll) {
            auraList->clear();
        }
        uint64_t nowMs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        // A time counts from when the packet came, whatever kept it.
        nowMs -= packetWaitedMs(packet);
        // The combat log, from the slots as they were (0x0072f5d0). A whole
        // list logs nothing.
        if (!isAll && isActiveExpansion("wotlk")) logAuraChanges(data.guid, *auraList, data.updates, nowMs);
        const size_t slotCountBefore = auraList->size();
        // Grow once to fit the highest slot, instead of push_back-in-a-loop per update.
        if (!data.updates.empty()) {
            size_t maxSlot = 0;
            for (const auto& [slot, aura] : data.updates) {
                if (slot > maxSlot) maxSlot = slot;
            }
            if (auraList->size() <= maxSlot) {
                auraList->resize(maxSlot + 1);
            }
        }
        // The spells whose aura came or went on the player, for the stance bar,
        // in 0x0072f5d0's order: first every slot's aura that went (slot
        // order, 0x00722090), then every one that came (0x00727760).
        std::vector<uint32_t> playerAuraChanges;
        if (data.guid == owner_.getPlayerGuid()) {
            if (isAll) {
                for (const auto& [slot, aura] : data.updates) playerAuraChanges.push_back(aura.spellId);
            } else {
                std::vector<std::pair<uint8_t, uint32_t>> went, came;
                for (const auto& [slot, aura] : data.updates) {
                    if ((*auraList)[slot].spellId != aura.spellId) {
                        went.emplace_back(slot, (*auraList)[slot].spellId);
                        came.emplace_back(slot, aura.spellId);
                    }
                }
                std::stable_sort(went.begin(), went.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
                std::stable_sort(came.begin(), came.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
                for (const auto& w : went) playerAuraChanges.push_back(w.second);
                for (const auto& c : came) playerAuraChanges.push_back(c.second);
            }
        }
        // 0x0072f5d0: whether an aura came or went - a slot sent empty, an
        // aura in force replaced or put out of force, one put in force that
        // was not. A whole list (SMSG_AURA_UPDATE_ALL) says neither.
        bool aurasCameOrWent = false;
        if (!isAll) {
            const size_t before = slotCountBefore;
            for (const auto& [slot, aura] : data.updates) {
                const AuraSlot old = slot < before ? (*auraList)[slot] : AuraSlot{};
                const bool oldInForce = old.spellId != 0 && (old.flags & 7u) != 0;
                const bool newInForce = aura.spellId != 0 && (aura.flags & 7u) != 0;
                if ((oldInForce && !(newInForce && aura.spellId == old.spellId)) ||
                    (slot < before && aura.spellId == 0) ||
                    (newInForce && !(oldInForce && aura.spellId == old.spellId)))
                    aurasCameOrWent = true;
            }
        }
        for (auto [slot, aura] : data.updates) {
            if (aura.durationMs >= 0) {
                aura.receivedAtMs = nowMs;
            }
            (*auraList)[slot] = aura;
        }
        mirrorAurasByGuid(data.guid, *auraList);
        // 0x0072f5d0, after the slots and before the cast lock: the cast
        // check rescan 0x0053cf10 for the player's auras, its pet's or
        // charm's, its target's or its focus's (an aura state, a form's
        // aura, a target's immunity) - the bars' usability with
        // ACTIONBAR_UPDATE_USABLE where it moved, SPELL_UPDATE_USABLE.
        if (data.guid != 0 && (data.guid == owner_.getPlayerGuid() || data.guid == owner_.getPetGuid() ||
                               data.guid == owner_.getTargetGuid() || data.guid == owner_.getFocusGuid()))
            owner_.castCheckRescan();
        reevaluateCastLockAfterAuras(data.guid, aurasCameOrWent);

        // Aura 48 (PERIODIC_TRIGGER_SPELL_FROM_CLIENT): a spell gone from a
        // slot takes its timers with it (0x0071e930 -> 0x0080dfe0); one come
        // to a unit the player controls starts them (0x00724820 ->
        // 0x0080df10).
        {
            const auto spellAt = [](const std::vector<AuraSlot>& v, size_t s) {
                return s < v.size() ? v[s].spellId : 0u;
            };
            const size_t n = std::max(slotsBefore.size(), auraList->size());
            const bool runs = clientTriggersRunOn(data.guid);
            for (size_t s = 0; s < n; ++s) {
                const uint32_t was = spellAt(slotsBefore, s);
                const uint32_t is = spellAt(*auraList, s);
                if (was == is) continue;
                if (was != 0 && owner_.spellAppliesAura(was, kAuraPeriodicTriggerFromClient))
                    clientTriggers_.remove(data.guid, was);
                if (is != 0 && runs && owner_.spellAppliesAura(is, kAuraPeriodicTriggerFromClient))
                    startClientTriggers(data.guid, is);
                // Aura 279 (a Mirror Image's: the caster's name and look) taken
                // off any unit (0x0071e930), or put on one the player is or
                // controls (0x00724820, 0x00718b70): whose name it shows
                // changes (0x00512b00).
                if ((was != 0 && owner_.spellAppliesAura(was, unit_names::kAuraCloneCaster)) ||
                    (is != 0 && runs && owner_.spellAppliesAura(is, unit_names::kAuraCloneCaster)))
                    owner_.announceUnitName(data.guid);
                // Aura 233 on the player (0x00724820, 0x0071e930 ->
                // 0x006d73b0): the entry and flags it names, none once gone.
                if (data.guid != owner_.getPlayerGuid()) continue;
                // Aura 292 (Open Stable) taken off the player (0x0071e930 case
                // 0x124): the stable closed whether held or not,
                // 0x005a0f10(1) - PET_STABLE_CLOSED.
                if (was != 0 && owner_.spellAppliesAura(was, 292)) owner_.closeStableWindow(true);
                const auto morphOf = [&](uint32_t spell) -> const GameHandler::SpellNameEntry* {
                    if (spell == 0 || !owner_.spellAppliesAura(spell, 233)) return nullptr;
                    const auto f = owner_.spellNameCacheRef().find(spell);
                    return f != owner_.spellNameCacheRef().end() ? &f->second : nullptr;
                };
                if (morphOf(was)) {
                    humanoidMorphEntry_ = 0;
                    humanoidMorphFlags_ = 0;
                }
                if (const auto* e = morphOf(is)) {
                    for (int k = 0; k < 3; ++k) {
                        if (e->effectAuraIds[k] != 233) continue;
                        humanoidMorphEntry_ = static_cast<uint32_t>(e->effectMiscValues[k]);
                        humanoidMorphFlags_ = static_cast<uint32_t>(e->effectMiscValuesB[k]);
                    }
                }
            }
        }

        // 0x00722090 / 0x00727760, once per aura that came or went: every
        // action slot that casts its spell says so (0x005aab10:
        // ACTIONBAR_SLOT_CHANGED with the slot), then, for a stance bar spell
        // that is no shapeshift (aura 36) - a paladin's aura, a presence -
        // UPDATE_SHAPESHIFT_FORM (0x0053bd40, 0x007fde50). A switch of auras
        // says it twice, once for the one gone and once for the new one. A
        // whole list (SMSG_AURA_UPDATE_ALL, 0x0072f5d0 param_3) says only the
        // slots of the auras it holds. A real form says so through its form
        // field instead (0x006da130).
        if (!playerAuraChanges.empty() && owner_.addonEventCallbackRef()) {
            // The slot's spell is 0x005a8c30's: the spell itself, or what a
            // macro shows (0x005a89f0) unless that is an item or a pet's
            // spell; an item slot answers no spell there (0x005a89b0 gives the
            // item, not its spell).
            const auto& bar = owner_.getActionBar();
            const auto slotSpell = [&](const ActionBarSlot& slot) -> uint32_t {
                if (slot.type == ActionBarSlot::SPELL) return slot.id;
                if (slot.type == ActionBarSlot::MACRO) return owner_.macroShownSpell(slot.id);
                return 0;
            };
            const auto forms = owner_.stanceBarSpells();
            for (const uint32_t spell : playerAuraChanges) {
                if (spell == 0) continue;
                for (size_t i = 0; i < bar.size() && i < 0x90; ++i)
                    if (slotSpell(bar[i]) == spell)
                        owner_.addonEventCallbackRef()("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
                if (!isAll && std::find(forms.begin(), forms.end(), spell) != forms.end() &&
                    !owner_.spellAppliesAura(spell, kAuraModShapeshift))
                    owner_.addonEventCallbackRef()("UPDATE_SHAPESHIFT_FORM", {});
            }
        }

        noteTrackingAuras(playerAuraChanges, *auraList);

        // The auras' state kits on the unit, as each slot changes
        // (0x00724820, 0x0071e930).
        if (auto* renderer = owner_.services().renderer) {
            if (auto* svs = renderer->getSpellVisualSystem()) {
                if (isAll) {
                    std::vector<rendering::SpellVisualSystem::AuraSlotSpell> slots;
                    for (const auto& [slot, aura] : data.updates)
                        slots.push_back({.slot = slot, .spellId = aura.spellId, .casterGuid = aura.casterGuid});
                    svs->setUnitAuraSlots(data.guid, slots);
                } else {
                    for (const auto& [slot, aura] : data.updates)
                        svs->setUnitAuraSlot(data.guid, slot, aura.spellId, aura.casterGuid);
                }
            }
        }

        if (owner_.addonEventCallbackRef()) {
            announceAuras(data.guid);
        }

        // Mount aura detection
        if (data.guid == owner_.getPlayerGuid() && owner_.currentMountDisplayIdRef() != 0 && owner_.mountAuraSpellIdRef() == 0) {
            for (const auto& [slot, aura] : data.updates) {
                if (!aura.isEmpty() && aura.maxDurationMs < 0 && aura.casterGuid == owner_.getPlayerGuid()) {
                    owner_.mountAuraSpellIdRef() = aura.spellId;
                    LOG_INFO("Mount aura detected from aura update: spellId=", aura.spellId);
                }
            }
        }
    }
}

namespace {
// Whether a spell is one of the stance bar's before WotLK, as the class has them.
bool isLegacyStanceBarSpell(uint8_t classId, uint32_t spellId) {
    for (const ShapeshiftForm& form : allShapeshiftForms(classId)) {
        if (form.spellId == spellId || form.supersededBy == spellId) return true;
    }
    return false;
}
}  // namespace

void SpellHandler::rankUpActionButtons(uint32_t oldSpell, uint32_t newSpell) {
    const auto& cache = owner_.spellNameCacheRef();
    const auto newIt = cache.find(newSpell);
    // 0x0053b5a0: the rank text's number, else the spell's level.
    const auto rankOf = [](const GameHandler::SpellNameEntry& e) {
        const uint32_t n = spell_rank::rankNumber(e.rank);
        return n != 0 ? n : e.spellLevel;
    };
    const uint32_t newRank = newIt != cache.end() ? rankOf(newIt->second) : 0;
    for (int slot = 0; slot < GameHandler::ACTION_BAR_SLOTS; ++slot) {
        const ActionBarSlot& action = owner_.actionBarRef()[static_cast<size_t>(slot)];
        // Only a spell button takes it (0x005aafd0, action bits 0xf0000000
        // clear); a macro's spell is left to the macro.
        if (action.type != ActionBarSlot::SPELL || action.id == 0) continue;
        bool takes = oldSpell != 0 && action.id == oldSpell;
        if (!takes && newIt != cache.end()) {
            const auto had = cache.find(action.id);
            takes = had != cache.end() && had->second.name == newIt->second.name &&
                    newRank == rankOf(had->second) + 1;
        }
        // 0x005aae80(slot, new, 1, 0): CMSG_SET_ACTION_BUTTON and
        // ACTIONBAR_SLOT_CHANGED for the slot, nothing on a locked bar.
        if (takes) owner_.setActionBarSlot(slot, ActionBarSlot::SPELL, newSpell);
    }
}

void SpellHandler::clearActionButtonsOf(uint32_t spellId) {
    if (spellId == 0) return;
    for (int slot = 0; slot < GameHandler::ACTION_BAR_SLOTS; ++slot) {
        const ActionBarSlot& action = owner_.actionBarRef()[static_cast<size_t>(slot)];
        // 0x005aaa90(slot): emptied, told and sent, nothing on a locked bar.
        if (action.type == ActionBarSlot::SPELL && action.id == spellId)
            owner_.setActionBarSlot(slot, ActionBarSlot::EMPTY, 0);
    }
}

void SpellHandler::handleLearnedSpell(network::Packet& packet) {
    const bool classicSpellId = isClassicLikeExpansion();
    const size_t minSz = classicSpellId ? 2u : 4u;
    if (packet.getRemainingSize() < minSz) return;
    uint32_t spellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();

    // 0x006e7d60 -> 0x006e7b00(spell, _, 1, 1) -> 0x005aafd0(0, spell): the
    // buttons of the rank below move up to it, before the book takes it.
    rankUpActionButtons(0, spellId);

    const bool alreadyKnown = knownSpells_.count(spellId) > 0;
    knownSpells_.insert(spellId);
    markInterruptMasksDirty();
    noteLearnOrder(spellId);
    const bool stanceBarChanged = noteBookLearned(spellId);  // 0x00542030
    LOG_INFO("Learned spell: ", spellId, alreadyKnown ? " (already known)" : "");
    if (isPreWotlk()) {
        loadTalentDbc();
        syncPreWotlkTalentsFromKnownSpells();
    }

    // Check if this spell corresponds to a talent rank
    bool isTalentSpell = false;
    for (const auto& [talentId, talent] : talentCache_) {
        for (int rank = 0; rank < 5; ++rank) {
            if (talent.rankSpells[rank] == spellId) {
                uint8_t newRank = rank + 1;
                learnedTalents_[activeTalentSpec_][talentId] = newRank;
                LOG_INFO("Talent learned: id=", talentId, " rank=", (int)newRank,
                         " (spell ", spellId, ") in spec ", (int)activeTalentSpec_);
                isTalentSpell = true;
                // 12340 raises nothing for the spell: the talent's own
                // SMSG_TALENTS_INFO says PLAYER_TALENT_UPDATE (0x005c9e50) and
                // the points field CHARACTER_POINTS_CHANGED (entity_controller).
                // Only the older clients, which have no talents packet, are
                // told here.
                if (isPreWotlk() && owner_.addonEventCallbackRef()) {
                    owner_.addonEventCallbackRef()("CHARACTER_POINTS_CHANGED", {"0", "0"});
                    owner_.addonEventCallbackRef()("PLAYER_TALENT_UPDATE", {});
                }
                break;
            }
        }
        if (isTalentSpell) break;
    }

    // 0x006e7b00 asks the book nothing before 0x00542030 (no "already
    // known" test anywhere on the way): a spell the realm sends again - the
    // new rank after its SMSG_SUPERCEDED_SPELL - goes through it all again,
    // SPELLS_CHANGED and the tab's flash included. WoWee skipped the lot.
    if (owner_.addonEventCallbackRef()) {
        // 0x00542030: a companion goes to its list - tutorial 0x33 for a
        // critter, 0x34 for a mount, and COMPANION_LEARNED, which the mounts
        // and critters tab redraws on. Any other spell goes to its
        // spellbook tab: LEARNED_SPELL_IN_TAB with the tab's number from 1,
        // which the book flashes, then tutorial 0x27.
        const auto inList = [&](bool mounts) {
            for (const auto& c : owner_.getCompanions(mounts))
                if (c.spellId == spellId) return true;
            return false;
        };
        // 0x00542030's totem branch: a totem spell newly learned, while the
        // player carries a totem of its category, triggers tutorial 0x2e.
        if (const auto tit = owner_.spellNameCacheRef().find(spellId); tit != owner_.spellNameCacheRef().end()) {
            const auto& t = tit->second;
            if ((t.attrEx4 & 0x8000u) == 0 && (t.attrEx7 & 0x20u) != 0) {
                for (uint32_t cat : t.totemCategories) {
                    if (totem_bar::elementMask(cat) != 0 && carriesTotemCategory(cat)) {
                        owner_.triggerTutorial(0x2e);
                        break;
                    }
                }
                // The lists took it: the bar is brought up to date (0x005ab9d0).
                updateMultiCastBar();
            }
            // A language (SPELL_EFFECT_LANGUAGE 39, the switch's 0x27) is
            // kept and announced: LANGUAGE_LIST_CHANGED (0x004fb530, 0xf0).
            for (uint32_t effect : t.effectIds) {
                if (effect == 39) {
                    owner_.addonEventCallbackRef()("LANGUAGE_LIST_CHANGED", {});
                    break;
                }
            }
        }
        const bool critter = inList(false);
        const bool mount = !critter && inList(true);
        if (critter || mount) {
            owner_.triggerTutorial(critter ? 0x33 : 0x34);
            // COMPANION_LEARNED once the creature cache holds the companion's
            // creature: one it does not is asked for, and the answer that
            // found it prints ERR_LEARN_COMPANION_S (learnedSpellText, which
            // had nothing to print until now) and then raises it (0x00542030
            // with 0x0053ebc0).
            uint32_t creature = 0;
            for (const auto& c : owner_.getCompanions(mount))
                if (c.spellId == spellId) creature = c.creatureId;
            if (creature == 0 || owner_.getCreatureInfoCache().count(creature)) {
                for (const std::string& event : learnedCompanionEvents()) owner_.addonEventCallbackRef()(event, {});
            } else {
                GameHandler& gh = owner_;
                owner_.askEntryThen(false, creature, "companion learned " + std::to_string(spellId),
                                    [&gh, spellId](bool found) {
                    if (!found) return;
                    const std::string line = learnedSpellText(gh, spellId);
                    if (!line.empty()) gh.addSystemChatMessage(line);
                    for (const std::string& event : learnedCompanionEvents()) gh.fireAddonEvent(event, {});
                });
            }
        } else {
            const auto& tabs = getSpellBookTabs();
            for (size_t t = 0; t < tabs.size(); ++t) {
                const auto& ids = tabs[t].spellIds;
                if (std::find(ids.begin(), ids.end(), spellId) == ids.end()) continue;
                owner_.addonEventCallbackRef()("LEARNED_SPELL_IN_TAB", {std::to_string(t + 1)});
                owner_.triggerTutorial(0x27);
                break;
            }
        }
        owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
        // The stance bar's list took it (0x00542563 -> event 0x178).
        if (isPreWotlk() ? isLegacyStanceBarSpell(owner_.getPlayerClass(), spellId) : stanceBarChanged) {
            owner_.addonEventCallbackRef()("UPDATE_SHAPESHIFT_FORMS", {});
        }
        // A crafting window's recipes are the spells that just changed, and
        // it refreshes on its own event rather than on that one.
        tradeSkillsChanged();
    }

    // The learn line in chat for every SMSG_LEARNED_SPELL, as 0x006e7d60 ->
    // 0x006e7b00 -> 0x00542030 prints it - a talent's spell and a new rank of
    // a known one included: the server sends SMSG_SUPERCEDED_SPELL first, and
    // that already put the new rank in the book. This was English, and left
    // talents and new ranks out.
    (void)isTalentSpell;
    const std::string learned = learnedSpellText(owner_, spellId);
    if (!learned.empty()) owner_.addSystemChatMessage(learned);
    // 0x006e7b00 with param_4 1 (0x006e7d60 passes it): the trainer's
    // services worked out again (0x00596b00).
    owner_.trainerServicesChanged();
}

void SpellHandler::handleRemovedSpell(network::Packet& packet) {
    const bool classicSpellId = isClassicLikeExpansion();
    const size_t minSz = classicSpellId ? 2u : 4u;
    if (packet.getRemainingSize() < minSz) return;
    uint32_t spellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();
    // Whether it is a companion, while the lists, made from the book, have it.
    const auto inCompanions = [&] {
        for (const bool mounts : {false, true})
            for (const auto& c : owner_.getCompanions(mounts))
                if (c.spellId == spellId) return true;
        return false;
    };
    const bool companion = knownSpells_.count(spellId) != 0 && inCompanions();
    knownSpells_.erase(spellId);
    markInterruptMasksDirty();
    const bool stanceBarChanged = noteBookRemoved(spellId);  // 0x0053fad0
    syncPreWotlkTalentsFromKnownSpells();
    LOG_INFO("Removed spell: ", spellId);
    // Braced. The two lines below were indented as though they sat inside the
    // check above and did not - the first if has no body braces - so the
    // crafting refresh called the callback without testing it, and a null one
    // throws rather than doing nothing.
    if (owner_.addonEventCallbackRef()) {
        const bool left = !owner_.getCompanions(false).empty() || !owner_.getCompanions(true).empty();
        const bool stance = isPreWotlk() ? isLegacyStanceBarSpell(owner_.getPlayerClass(), spellId) : stanceBarChanged;
        for (const std::string& event : removedSpellEvents(stance, companion, left))
            owner_.addonEventCallbackRef()(event, {});
        // A crafting window's recipes are the spells that just changed, and
        // it refreshes on its own event rather than on that one.
        tradeSkillsChanged();
    }

    // Learning a new talent rank legitimately removes/replaces its internal
    // talent spell. That is rank bookkeeping, not the player unlearning the
    // talent, and presenting it as "You have unlearned" is backwards.
    loadTalentDbc();
    bool isTalentRankSpell = false;
    for (const auto& [talentId, talent] : talentCache_) {
        (void)talentId;
        for (uint32_t rankSpell : talent.rankSpells) {
            if (rankSpell == spellId) {
                isTalentRankSpell = true;
                break;
            }
        }
        if (isTalentRankSpell) break;
    }

    // ERR_SPELL_UNLEARNED_S with "Name (Rank)" in chat, as 0x006e7840 ->
    // 0x006e71d0 prints it for any spell that is neither a trade spell
    // (Attributes 0x20) nor hidden (0x80) - a talent's old rank included.
    // This was English, and printed for an unknown spell as well.
    (void)isTalentRankSpell;
    if (const auto attrs = owner_.getSpellAttributes(spellId);
        attrs && (*attrs & 0xA0u) == 0 && !owner_.getSpellName(spellId).empty()) {
        owner_.addSystemChatMessage(interfaceFormat("ERR_SPELL_UNLEARNED_S", "You have unlearned %s.",
                                                    {spellNameWithRank(owner_, spellId)}));
    }

    // 0x006e71d0 -> 0x005aab90: its buttons emptied one by one, each sent
    // (CMSG_SET_ACTION_BUTTON 0) and told (ACTIONBAR_SLOT_CHANGED). They were
    // emptied quietly, so the bar kept drawing the spell and the server kept
    // the button.
    clearActionButtonsOf(spellId);
    // Then, as 0x006e7840 calls it (param_3 0), the trainer's services
    // (0x00596b00).
    owner_.trainerServicesChanged();
}

void SpellHandler::handleSupercededSpell(network::Packet& packet) {
    const bool classicSpellId = isClassicLikeExpansion();
    const size_t minSz = classicSpellId ? 4u : 8u;
    if (packet.getRemainingSize() < minSz) return;
    uint32_t oldSpellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();
    uint32_t newSpellId = classicSpellId ? packet.readUInt16() : packet.readUInt32();

    // 0x006e7e00 -> 0x005aafd0(old, new) first: the old rank's buttons, and
    // those of the rank right below the new one, take the new rank - each
    // sent (CMSG_SET_ACTION_BUTTON) and told (ACTIONBAR_SLOT_CHANGED with its
    // slot). They were changed here without telling the server, so the next
    // login brought the old rank back.
    rankUpActionButtons(oldSpellId, newSpellId);

    knownSpells_.erase(oldSpellId);
    // 0x006e7e00 -> 0x00542eb0: the old rank forgotten (0x0053fad0(old, 1)),
    // the new one learned (0x00542030(new, 1, old)).
    noteBookRemoved(oldSpellId, true);
    // 0x0053fad0 always ends with the book's SPELLS_CHANGED (0x0053ca70).
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
    // The new rank takes the old one's button (0x005424c5 -> event 0x178).
    const bool stanceBarChanged = noteBookLearned(newSpellId, oldSpellId);
    // The new rank takes the old one's place in the list.
    if (const auto old = learnOrder_.find(oldSpellId); old != learnOrder_.end()) {
        learnOrder_[newSpellId] = old->second;
        learnOrder_.erase(old);
    }

    const bool newSpellAlreadyAnnounced = knownSpells_.count(newSpellId) > 0;

    knownSpells_.insert(newSpellId);
    markInterruptMasksDirty();
    syncPreWotlkTalentsFromKnownSpells();

    LOG_INFO("Spell superceded: ", oldSpellId, " -> ", newSpellId);

    // 0x00542030(new, 1, old): its second argument set, the new rank's learn
    // line (ERR_LEARN_SPELL_S / _ABILITY_S with the rank; a trade spell's
    // ERR_LEARN_RECIPE_S, which returns there), then SPELLS_CHANGED - not for
    // a spell hidden from the book (Attributes 0x80) or a trade spell (0x20).
    // An SMSG_LEARNED_SPELL for the same rank, if the realm sends one, says
    // its line again, as 0x006e7d60 -> 0x00542030(new, 1, 0) does (row f2).
    (void)newSpellAlreadyAnnounced;
    if (owner_.addonEventCallbackRef()) {
        const std::string learned = learnedSpellText(owner_, newSpellId);
        if (!learned.empty()) owner_.addSystemChatMessage(learned);
        if (const auto attrs = owner_.getSpellAttributes(newSpellId); attrs && (*attrs & 0xA0u) == 0)
            owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
        // 0x006e71d0(old, 1) -> 0x0053fad0(old, 0): the book's again.
        owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
    }
    if (stanceBarChanged && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("UPDATE_SHAPESHIFT_FORMS", {});
    // Once, at the end (0x006e7e00; its 0x006e71d0(old, 1) and
    // 0x006e7b00(new, 0, 0, 0) raise none).
    owner_.trainerServicesChanged();
}

void SpellHandler::handleUnlearnSpells(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t spellCount = packet.readUInt32();
    // 0x006e2240 only keeps the list (DAT_00be8e94, count DAT_00be8e90),
    // which the trainer window asks of its rows (0x0053be30 from 0x00596b00);
    // nothing leaves the spell book or the action bars. This took every spell
    // named off both.
    unlearnSpells_.clear();
    for (uint32_t i = 0; i < spellCount && packet.getRemainingSize() >= 4; ++i)
        unlearnSpells_.push_back(packet.readUInt32());
    LOG_INFO("SMSG_SEND_UNLEARN_SPELLS: ", unlearnSpells_.size(), " spells");
}

void SpellHandler::handleTalentsInfo(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    uint8_t talentType = packet.readUInt8();
    if (talentType != 0) {
        // The pet's (0x006cd770 -> 0x005c9f10, 0x005c98a0): its unspent
        // points, then a count of talents with each one's id and rank from
        // zero; PET_TALENT_UPDATE (0x273) after.
        if (!packet.hasRemaining(5)) return;
        loadTalentDbc();
        petUnspentTalents_ = packet.readUInt32();
        const uint8_t count = packet.readUInt8();
        petTalents_.clear();
        for (uint8_t i = 0; i < count && packet.hasRemaining(5); ++i) {
            const uint32_t talentId = packet.readUInt32();
            const uint8_t rank = packet.readUInt8();
            petTalents_[talentId] = static_cast<uint8_t>(rank + 1u);
        }
        petTalentsKnown_ = true;
        owner_.fireAddonEvent("PET_TALENT_UPDATE", {});
        return;
    }
    if (!packet.hasRemaining(6)) {
        LOG_WARNING("handleTalentsInfo: packet too short for header");
        return;
    }

    uint32_t unspentTalents    = packet.readUInt32();
    uint8_t  talentGroupCount  = packet.readUInt8();
    uint8_t  activeTalentGroup = packet.readUInt8();
    if (activeTalentGroup > 1) activeTalentGroup = 0;

    loadTalentDbc();

    // What 0x005c9e50 compares the new active group against.
    const uint8_t wasActive = activeTalentSpec_;
    const uint8_t wasCount = talentGroupCount_;
    activeTalentSpec_ = activeTalentGroup;
    // Kept as the packet said it. 0x005c9740 stores this byte into the same
    // block as the active group (DAT_00c20ff8 beside DAT_00c20ff4), and
    // GetNumTalentGroups answers it while SetActiveTalentGroup refuses an index
    // at or past it - the reference asks the realm how many specs there are
    // rather than working it out from the lists.
    talentGroupCount_ = talentGroupCount;

    for (uint8_t g = 0; g < talentGroupCount && g < 2; ++g) {
        if (!packet.hasRemaining(1)) break;
        uint8_t talentCount = packet.readUInt8();
        learnedTalents_[g].clear();
        for (uint8_t t = 0; t < talentCount; ++t) {
            if (!packet.hasRemaining(5)) break;
            uint32_t talentId = packet.readUInt32();
            uint8_t  rank     = packet.readUInt8();
            learnedTalents_[g][talentId] = rank + 1u;
        }
        learnedGlyphs_[g].fill(0);
        if (!packet.hasRemaining(1)) break;
        uint8_t glyphCount = packet.readUInt8();
        for (uint8_t gl = 0; gl < glyphCount; ++gl) {
            if (!packet.hasRemaining(2)) break;
            uint16_t glyphId = packet.readUInt16();
            if (gl < MAX_GLYPH_SLOTS) learnedGlyphs_[g][gl] = glyphId;
        }
    }

    unspentTalentPoints_[activeTalentGroup] =
        static_cast<uint8_t>(unspentTalents > 255 ? 255 : unspentTalents);

    LOG_INFO("handleTalentsInfo: unspent=", unspentTalents,
             " groups=", (int)talentGroupCount, " active=", (int)activeTalentGroup,
             " learned=", learnedTalents_[activeTalentGroup].size());

    if (owner_.addonEventCallbackRef()) {
        // No CHARACTER_POINTS_CHANGED here: its only raise in 12340 is the
        // watcher of the points field (entity_controller.cpp), not the
        // talents packet (0x006cd770 -> 0x005c9e50).
        // 0x005c9e50: PLAYER_TALENT_UPDATE, then - only when the active group
        // moved - ACTIVE_TALENT_GROUP_CHANGED with the new and old groups
        // counted from one (0 where there were none).
        owner_.addonEventCallbackRef()("PLAYER_TALENT_UPDATE", {});
        if (wasActive != activeTalentGroup) {
            const int now = talentGroupCount ? activeTalentGroup + 1 : 0;
            const int was = wasCount ? wasActive + 1 : 0;
            owner_.addonEventCallbackRef()("ACTIVE_TALENT_GROUP_CHANGED",
                                          {std::to_string(now), std::to_string(was)});
        }
    }

    // No line about unspent points: 0x006cd770 -> 0x005c9e50 only updates the
    // talent frame. This printed one in English at login, and the flag that
    // kept it to the first refresh went with it.
}

void SpellHandler::handleAchievementEarned(network::Packet& packet) {
    // WotLK SMSG_ACHIEVEMENT_EARNED: packGUID player + uint32 achievementId + packedTime.
    // The player GUID is a PACKED guid, not a full uint64 - reading it as uint64 swallowed
    // 4 bytes of the achievement id (showing the raw guid + a garbage id), so decode the
    // packed guid and the fixed fields follow at the correct offset.
    if (!packet.hasFullPackedGuid()) return;
    uint64_t guid = packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;  // achievementId(4) + packedTime(4)
    uint32_t achievementId = packet.readUInt32();
    uint32_t earnDate      = packet.readUInt32();
    const bool quiet = packet.hasRemaining(4) && packet.readUInt32() != 0;

    owner_.loadAchievementNameCache();
    auto nameIt = owner_.achievementNameCacheRef().find(achievementId);
    const bool known = nameIt != owner_.achievementNameCacheRef().end();
    const std::string& achName = known ? nameIt->second : std::string();
    // 0x005b3020 goes on only for an achievement Achievement.dbc has and a
    // last word of 0: "HARDCODED Achievement Base" on whoever earned it - its
    // model's one event is the sound (SoundEntries 12891) - unless the
    // achievement's Flags hold 0x4 (no visual).
    constexpr uint32_t kAchievementNoVisual = 0x4;
    const bool told = known && !quiet;
    if (told && (owner_.getAchievementFlags(achievementId) & kAchievementNoVisual) == 0)
        owner_.playUnitEffect(guid, GameHandler::UnitEffect::Achievement);

    bool isSelf = (guid == owner_.getPlayerGuid());
    if (isSelf) {
        // No chat line of its own: 0x005b3020 raises the badge and nothing
        // else, and the player's own CHAT_MSG_ACHIEVEMENT reaches them in the
        // same say-range broadcast as everyone else's. This printed
        // "Achievement earned: X" in English on top.
        owner_.earnedAchievementsRef().insert(achievementId);
        owner_.achievementDatesRef()[achievementId] = earnDate;
        // Inside the branch, not after it. ACHIEVEMENT_EARNED is what raises
        // FrameXML's badge, and it is about the player who is reading it -
        // somebody else's is CHAT_MSG_ACHIEVEMENT, which the server sends
        // separately and this client already handles. Fired for everyone, a
        // stranger turning in a quest nearby put their achievement badge on
        // this player's screen.
        // An earned achievement leaves the tracked list first, said by
        // TRACKED_ACHIEVEMENT_UPDATE where it was on it (0x005b24d0).
        if (told) {
            if (owner_.untrackAchievement(achievementId))
                owner_.fireAddonEvent("TRACKED_ACHIEVEMENT_UPDATE", {std::to_string(achievementId)});
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("ACHIEVEMENT_EARNED",
                                               {std::to_string(achievementId)});
        }
    }
    // No line for somebody else's, because the server has already sent one.
    // AchievementMgr::SendAchievementEarned puts a CHAT_MSG_ACHIEVEMENT through
    // the say range and then sends this packet through the same range, so both
    // arrive together - and this client parses that chat type, substitutes the
    // achievement link into it, gives it a tab and fires CHAT_MSG_ACHIEVEMENT.
    // Writing one here as well was the third copy of the same news.

    LOG_INFO("SMSG_ACHIEVEMENT_EARNED: guid=0x", std::hex, guid, std::dec,
             " achievementId=", achievementId, " self=", isSelf,
             achName.empty() ? "" : " name=", achName);
}

// SMSG_EQUIPMENT_SET_LIST - moved to InventoryHandler

// ============================================================
// Pet spell methods (moved from GameHandler)
// ============================================================

void SpellHandler::handlePetSpells(network::Packet& packet) {
    // 0x005d6900 notes whether the pet changed, for the dead player's check
    // after the bar is rebuilt.
    const uint64_t petBefore = owner_.petGuidRef();
    // Every way out of 0x005d6b90 - no pet, a pet of guid 0, a pet's list -
    // ends in 0x005d6900 (petChangedWhileDead its tail) and then 0x0053ca70,
    // which rebuilds the spell book and always says SPELLS_CHANGED (0xf2),
    // then the trainer's services (0x00596b00).
    const auto finish = [this, petBefore]() {
        petChangedWhileDead(petBefore);
        owner_.fireAddonEvent("SPELLS_CHANGED", {});
        owner_.trainerServicesChanged();
    };
    // 0x005d6b90 begins by emptying the pet's spell history (0x00804420).
    petHistory_.clear();
    const size_t remaining = packet.getRemainingSize();
    // 0x005d6b90 lets go of the attack (0x00c234dc), then holds it again
    // for a pet in combat (0x0071afb0: UNIT_FLAG_PET_IN_COMBAT).
    owner_.setPetAttacking(false);
    if (remaining < 8) {
        owner_.setActivePet(0);
        // No pet: its combo points go (0x005d6900 -> 0x005d34b0).
        owner_.petComboTargetRef() = 0;
        owner_.petComboPointsRef() = 0;
        owner_.petSpellListRef().clear();
        owner_.petAutocastSpellsRef().clear();
        owner_.petAutocastableSpellsRef().clear();
        memset(owner_.petActionSlotsRef(), 0, sizeof(owner_.petActionSlotsRef()));
        LOG_INFO("SMSG_PET_SPELLS: pet cleared");
        // UNIT_PET 'player' only for a pet that changed (0x005d6900's
        // local_8); PET_UI_UPDATE is the pet number's watcher's alone
        // (0x0072cff0). Before it, a pet gone (0x005d6900 -> 0x005d34b0(0,
        // 0, 0)): its combo points' store emptied, the rescan 0x0053cf10,
        // UNIT_COMBO_POINTS to the tokens of no unit (none) and
        // PET_BAR_UPDATE_USABLE (0x15e) - the numbers went unsaid.
        if (petBefore != 0) {
            owner_.castCheckRescan();
            owner_.fireAddonEvent("PET_BAR_UPDATE_USABLE", {});
            owner_.fireAddonEvent("UNIT_PET", {"player"});
        }
        owner_.updatePetActionBar();  // 0x005d4ad0
        finish();
        return;
    }

    owner_.setActivePet(packet.readUInt64());
    // Ask what it is called. Nothing else does, and the name a player gave a
    // pet comes back in answer to this and nothing else.
    if (owner_.petGuidRef() != 0) requestPetName(owner_.petGuidRef());
    if (const auto pet = owner_.getEntityManager().getEntity(owner_.petGuidRef()); pet && pet->isUnit())
        owner_.setPetAttacking((entityField(*pet, UF::UNIT_FIELD_FLAGS) & 0x800u) != 0);
    if (owner_.petGuidRef() == 0) {
        owner_.petComboTargetRef() = 0;
        owner_.petComboPointsRef() = 0;
        owner_.petSpellListRef().clear();
        owner_.petAutocastSpellsRef().clear();
        owner_.petAutocastableSpellsRef().clear();
        memset(owner_.petActionSlotsRef(), 0, sizeof(owner_.petActionSlotsRef()));
        LOG_INFO("SMSG_PET_SPELLS: pet cleared (guid=0)");
        if (petBefore != 0) {
            owner_.castCheckRescan();  // 0x005d34b0(0, 0, 0), as above
            owner_.fireAddonEvent("PET_BAR_UPDATE_USABLE", {});
            owner_.fireAddonEvent("UNIT_PET", {"player"});
        }
        owner_.updatePetActionBar();  // 0x005d4ad0
        finish();
        return;
    }

    // Verified against AzerothCore's Player::PetSpellInitialize, which writes
    //   guid(8) family(2) duration(4) react(1) command(1) flags(2)
    // and then one uint32 per action-bar slot, a uint8 spell count, and one
    // packed uint32 per spell.
    //
    // This read the duration as a uint16 and never read the flags, so the
    // action bar started four bytes early: every slot held the one before it,
    // the first held the react and command bytes, and the last was lost. The
    // react and command themselves came out of the duration's upper half -
    // zero for a permanent pet, which is why they looked plausible.
    //
    // The family field is what a WotLK server sends for pet talents. Before
    // that the packet is the same one without it.
    do {
        if (!isPreWotlk()) {
            if (!packet.hasRemaining(2)) break;
            packet.readUInt16();  // creature family
        }
        if (!packet.hasRemaining(4)) break;
        // Duration in ms, zero for a permanent pet: kept as the time it runs
        // out, which GetPetTimeRemaining counts down to (0x00c234cc).
        {
            const uint32_t ms = packet.readUInt32();
            owner_.setPetExpiry(ms ? std::chrono::steady_clock::now() + std::chrono::milliseconds(ms)
                                   : std::chrono::steady_clock::time_point{});
        }

        if (!packet.hasRemaining(4)) break;
        owner_.petReactRef()   = packet.readUInt8();
        owner_.petCommandRef() = packet.readUInt8();
        packet.readUInt16();      // flags, unused by the server too

        if (!packet.hasRemaining(GameHandler::PET_ACTION_BAR_SLOTS * 4u)) break;
        for (int i = 0; i < GameHandler::PET_ACTION_BAR_SLOTS; ++i) {
            const uint32_t slot = packet.readUInt32();
            owner_.petActionSlotsRef()[i] = slot;
            // 0x005d6b90: a spell button (type 8 to 17) goes into the name
            // list (0x00541df0), which takes its name from the item name
            // table (0x00709e20).
            const uint32_t type = (slot >> 24) & 0x3Fu;
            if (type > 7 && type < 0x12 && (slot & 0xFFFFFFu) != 0)
                owner_.forgetItemName(owner_.getSpellName(slot & 0xFFFFFFu));
        }

        if (!packet.hasRemaining(1)) break;
        uint8_t spellCount = packet.readUInt8();
        owner_.petSpellListRef().clear();
        owner_.petAutocastSpellsRef().clear();
        owner_.petAutocastableSpellsRef().clear();
        for (uint8_t i = 0; i < spellCount; ++i) {
            // One uint32, not six bytes: MAKE_UNIT_ACTION_BUTTON puts the spell
            // in the low twenty-four bits and the state in the top byte, the
            // same packing the action-bar slots above use and that
            // GetPetActionInfo already masks for. Read as four plus two, the
            // spell id carried the state and the autocast flag was two bytes of
            // the next spell - and every spell after the first was misaligned.
            if (!packet.hasRemaining(4)) break;
            const uint32_t packed  = packet.readUInt32();
            const uint32_t spellId = packed & 0x00FFFFFFu;
            const uint8_t  state   = static_cast<uint8_t>(packed >> 24);
            if (spellId == 0) continue;
            owner_.petSpellListRef().push_back(spellId);
            // ACT_ENABLED is 0xC1 and ACT_DISABLED 0x81 - 0x40 is the autocast
            // bit. The old test was & 0x0001, which is ACT_PASSIVE's bit.
            if (state & 0x40) {
                owner_.petAutocastSpellsRef().insert(spellId);
            }
            if (state & 0x80) owner_.petAutocastableSpellsRef().insert(spellId);
        }

        // The cooldowns: spell, category (uint16), the time left of its
        // cooldown and of its category's, the latter's top bit holding it
        // until an event - each into the pet's history (0x00805b10).
        if (!packet.hasRemaining(1)) break;
        const uint8_t cooldownCount = packet.readUInt8();
        loadSpellNameCache();
        const int64_t now = historyNowMs();
        for (uint8_t i = 0; i < cooldownCount && packet.hasRemaining(14); ++i) {
            const uint32_t spellId = packet.readUInt32();
            const uint16_t category = packet.readUInt16();
            const uint32_t cooldown = packet.readUInt32();
            const uint32_t categoryCooldown = packet.readUInt32();
            const auto it = owner_.spellNameCacheRef().find(spellId);
            const int32_t recovery = it != owner_.spellNameCacheRef().end() ? static_cast<int32_t>(it->second.recoveryMs) : 0;
            const int32_t categoryRecovery =
                it != owner_.spellNameCacheRef().end() ? static_cast<int32_t>(it->second.categoryRecoveryMs) : 0;
            petHistory_.add(spell_history::fromRemaining(
                spellId, category, static_cast<int32_t>(cooldown), static_cast<int32_t>(categoryCooldown & 0x7FFFFFFFu),
                (categoryCooldown & 0x80000000u) != 0, recovery,
                categoryRecovery, now, [&](int32_t ms) { return moddedCooldown(spellId, ms); }));
        }
    } while (false);

    LOG_INFO("SMSG_PET_SPELLS: petGuid=0x", std::hex, owner_.petGuidRef(), std::dec,
             " react=", static_cast<int>(owner_.petReactRef()), " command=", static_cast<int>(owner_.petCommandRef()),
             " spells=", owner_.petSpellListRef().size());
    // A hunter's pet (0x0071b630: a pet number, made by a hunter) closes the
    // pet dialogs before UNIT_PET - PET_UI_CLOSE, event 0x1a6 (0x005d6900).
    // Both only for a pet that changed (its local_8): the same pet's spells
    // again say neither.
    const bool petChanged = owner_.petGuidRef() != petBefore;
    if (const auto pet = owner_.getEntityManager().getEntity(owner_.petGuidRef());
        petChanged && pet && pet->isUnit() && entityField(*pet, UF::UNIT_FIELD_PETNUMBER) != 0) {
        const uint16_t createdBy = fieldIndex(UF::UNIT_FIELD_CREATEDBY);
        const uint64_t maker = createdBy == 0xFFFF ? 0
            : (static_cast<uint64_t>(pet->getField(static_cast<uint16_t>(createdBy + 1))) << 32) |
                  pet->getField(createdBy);
        const auto creator = maker ? owner_.getEntityManager().getEntity(maker) : nullptr;
        if (creator && creator->getType() == ObjectType::PLAYER &&
            ((entityField(*creator, UF::UNIT_FIELD_BYTES_0) >> 8) & 0xFFu) == 3u)
            owner_.fireAddonEvent("PET_UI_CLOSE", {});
    }
    if (petChanged) owner_.fireAddonEvent("UNIT_PET", {"player"});
    // The bonus bar takes the pet's actions or gives them back, and
    // PET_BAR_UPDATE (0x005d6xxx -> 0x005d4ad0).
    owner_.updatePetActionBar();
    finish();
}

void SpellHandler::petChangedWhileDead(uint64_t petBefore) {
    // 0x005d6900's tail: a pet that changed while the player has no health is
    // a Death Knight raised as a ghoul - RAISED_AS_GHOUL (event 0x26c) - and
    // losing it puts them back to being dead, PLAYER_DEAD (0x00520f70).
    if (owner_.petGuidRef() == petBefore) return;
    const auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (!self || !self->isUnit()) return;
    const uint16_t health = fieldIndex(UF::UNIT_FIELD_HEALTH);
    if (health == 0xFFFF || static_cast<int32_t>(self->getField(health)) >= 1) return;
    owner_.fireAddonEvent(owner_.petGuidRef() == 0 ? "PLAYER_DEAD" : "RAISED_AS_GHOUL", {});
}

void SpellHandler::sendPetAction(uint32_t action, uint64_t targetGuid) {
    if (!owner_.hasPet() || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x005d4210 settles the pet bar's own state before the action goes:
    // a stance becomes the pet's react (0x005d2ff0), stay or follow its
    // command (0x005d3020), and an attack holds it to be attacking
    // (0x00c234dc) - each with PET_BAR_UPDATE, so the bar checks the button
    // just pressed and unchecks the others. The server sends nothing back
    // for these.
    switch (const auto local = pet::petLocalState(action); local.kind) {
        case pet::PetLocalState::React: owner_.petReactRef() = local.value; break;
        case pet::PetLocalState::Command: owner_.petCommandRef() = local.value; break;
        case pet::PetLocalState::Attack: owner_.setPetAttacking(true); break;
        case pet::PetLocalState::None: break;
    }
    if (pet::petLocalState(action).kind != pet::PetLocalState::None) owner_.fireAddonEvent("PET_BAR_UPDATE", {});
    auto pkt = PetActionPacket::build(owner_.petGuidRef(), action, targetGuid);
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("sendPetAction: petGuid=0x", std::hex, owner_.petGuidRef(),
              " action=0x", action, " target=0x", targetGuid, std::dec);
}

void SpellHandler::togglePetSpellAutocast(uint32_t spellId, int state) {
    if (owner_.petGuidRef() == 0 || spellId == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x005d5e10: only a spell the pet may cast by itself - its entry's top
    // bit in the spell list.
    if (owner_.petAutocastableSpellsRef().count(spellId) == 0) return;
    bool currentlyOn = owner_.petAutocastSpellsRef().count(spellId) != 0;
    // A state below 0 turns the entry's bit over; 1 or 0 sets it, and the
    // packet goes out either way (EnableSpellAutocast of one already on).
    uint8_t newState = state < 0 ? (currentlyOn ? 0 : 1) : (state != 0 ? 1 : 0);
    // Every bar slot holding the spell goes along with it.
    for (int i = 0; i < GameHandler::PET_ACTION_BAR_SLOTS; ++i) {
        uint32_t& slot = owner_.petActionSlotsRef()[i];
        if ((slot & 0x00FFFFFFu) != spellId || (slot & 0x3F000000u) != 0x01000000u) continue;
        slot = newState ? (slot | 0x40000000u) : (slot & ~0x40000000u);
    }
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_SPELL_AUTOCAST));
    pkt.writeUInt64(owner_.petGuidRef());
    pkt.writeUInt32(spellId);
    pkt.writeUInt8(newState);
    owner_.getSocket()->send(pkt);
    if (newState)
        owner_.petAutocastSpellsRef().insert(spellId);
    else
        owner_.petAutocastSpellsRef().erase(spellId);
    owner_.fireAddonEvent("PET_BAR_UPDATE", {});
    LOG_DEBUG("togglePetSpellAutocast: spellId=", spellId, " autocast=", static_cast<int>(newState));
}

void SpellHandler::renamePet(const std::string& newName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // PetRename (0x005d5670) refuses, in order: no pet (ERR_NO_PET), one the
    // player did not create (ERR_NOTYOURPET), and one whose UNIT_FIELD_BYTES_2
    // byte 2 lacks UNIT_CAN_BE_RENAMED (ERR_PET_NOT_RENAMEABLE).
    const auto pet = owner_.petGuidRef() ? owner_.getEntityManager().getEntity(owner_.petGuidRef()) : nullptr;
    if (!pet || !pet->isUnit()) {
        owner_.addUIError(interfaceString("ERR_NO_PET", "You don't have a pet."));
        return;
    }
    const uint16_t createdBy = fieldIndex(UF::UNIT_FIELD_CREATEDBY);
    const uint64_t maker = createdBy == 0xFFFF ? 0
        : (static_cast<uint64_t>(pet->getField(static_cast<uint16_t>(createdBy + 1))) << 32) |
              pet->getField(createdBy);
    if (maker != owner_.getPlayerGuid()) {
        owner_.addUIError(interfaceString("ERR_NOTYOURPET", "That's not your pet."));
        return;
    }
    if (((entityField(*pet, UF::UNIT_FIELD_BYTES_2) >> 16) & 0x1u) == 0) {
        owner_.addUIError(interfaceString("ERR_PET_NOT_RENAMEABLE", "Your pet can't be renamed."));
        return;
    }
    // Then a name (0x005218c0: none is ERR_NAME_NO_NAME) that passes the
    // pet name rules (0x007e1f00), else the rule's ERR_NAME_* line.
    if (newName.empty()) {
        owner_.showNameError(name_rules::kNoName);
        return;
    }
    if (const uint32_t reason = name_rules::checkPetName(newName)) {
        owner_.showNameError(reason);
        return;
    }
    auto packet = PetRenamePacket::build(owner_.petGuidRef(), newName, 0);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent CMSG_PET_RENAME: petGuid=0x", std::hex, owner_.petGuidRef(), std::dec, " name='", newName, "'");
}

void SpellHandler::handleListStabledPets(network::Packet& packet) {
    constexpr size_t kMinHeader = 8 + 1 + 1;
    if (!packet.hasRemaining(kMinHeader)) {
        LOG_WARNING("MSG_LIST_STABLED_PETS: packet too short (", packet.getSize(), ")");
        return;
    }
    const uint64_t stableBefore = owner_.stableWindowOpenRef() ? owner_.stableMasterGuidRef() : 0;
    owner_.stableMasterGuidRef() = packet.readUInt64();
    // 0x005a11a0: a stable master other than the one open sets the
    // interaction object.
    if (go_interaction::windowSetsInteraction(owner_.stableMasterGuidRef(), stableBefore)) {
        owner_.setInteractionObject(owner_.stableMasterGuidRef(), go_interaction::Window::Stable);
    }
    // Every list clears the clicked pet (0x005a11a0: 0x00c0f6d0 = 0), so a
    // stable or unstable leaves nothing selected.
    owner_.stableSelectionRef() = 0;
    uint8_t petCount  = packet.readUInt8();
    owner_.stableNumSlotsRef()   = packet.readUInt8();

    owner_.stabledPetsRef().clear();
    owner_.stabledPetsRef().reserve(petCount);

    for (uint8_t i = 0; i < petCount; ++i) {
        // petNumber(4) + entry(4) + level(4) = 12 bytes before the name string
        if (!packet.hasRemaining(12)) break;
        GameHandler::StabledPet pet;
        pet.petNumber = packet.readUInt32();
        pet.entry     = packet.readUInt32();
        pet.level     = packet.readUInt32();
        pet.name      = packet.readString();
        // One byte after the name, and one only: SendStablePet writes
        // uint32 PetNumber, uint32 CreatureId, uint32 Level, the name, then
        // `uint8(1)` for the pet that is out and `uint8(2)` for one in a stable
        // slot. There is no display id on the wire.
        //
        // This read four bytes for one and then a fifth for the flag, so the
        // display id swallowed the flag plus three bytes of the next pet's
        // number, the flag came from that number's fourth byte, and every pet
        // after the first was read at the wrong offset - with the last dropped
        // for want of five bytes that were never there.
        // 0x005a11a0 takes any flag without 0x2 as the pet that is out.
        if (!packet.hasRemaining(1)) break;
        pet.isActive  = (packet.readUInt8() & 2) == 0;
        owner_.stabledPetsRef().push_back(std::move(pet));
    }

    owner_.stableWindowOpenRef() = true;
    LOG_INFO("MSG_LIST_STABLED_PETS: stableMasterGuid=0x", std::hex, owner_.stableMasterGuidRef(), std::dec,
             " petCount=", static_cast<int>(petCount), " numSlots=", static_cast<int>(owner_.stableNumSlotsRef()));
    for (const auto& p : owner_.stabledPetsRef()) {
        LOG_DEBUG("  Pet: number=", p.petNumber, " entry=", p.entry,
                  " level=", p.level, " name='", p.name, "' active=", p.isActive);
    }
    // This packet opens the stable window and refreshes it: 0x005a11a0 ends
    // with PET_STABLE_SHOW (0x1af) alone, which PetStableFrame answers with
    // its own PetStable_Update - no PET_STABLE_UPDATE beside it.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PET_STABLE_SHOW", {});
}

// ============================================================
// Cast state methods (moved from GameHandler)
// ============================================================

void SpellHandler::stopCasting() {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot stop casting: not in world or not connected");
        return;
    }

    // SpellStopCasting / /stopcasting (0x00809ea0 -> 0x00809a80 ->
    // 0x00806200(cast, 1, 1, 0x1b)): the cast ends, and with its second
    // argument set the trade skill repeat (0x005d9ff0).
    const bool had = hasOwnCast();
    cancelCast();
    if (had) cancelCraftQueue();
}

void SpellHandler::resetCastState() {
    pendingSwing_ = PendingSwing{};
    casting_ = false;
    castIsChannel_ = false;
    currentCastSpellId_ = 0;
    castTimeRemaining_ = 0.0f;
    castTimeTotal_ = 0.0f;  // Must match castTimeRemaining_ to keep getCastProgress() == 0
    craftQueueSpellId_ = 0;
    craftQueueRemaining_ = 0;
}

void SpellHandler::resetAllState() {
    knownSpells_.clear();
    markInterruptMasksDirty();
    learnOrder_.clear();
    nextLearnOrder_ = 0;
    clearBookRecords();
    playerHistory_.clear();  // 0x00802a50
    petHistory_.clear();
    playerAuras_.clear();
    targetAuras_.clear();
    unitAurasCache_.clear();
    unitCastStates_.clear();
    missilesInFlight_.clear();
    // A spell the cursor held for a place or a unit goes with the character
    // (0x00809a60): kept, the next one's first click cast it, by the last
    // character's guid.
    groundTarget_ = GroundTarget{};
    unitTarget_ = UnitTarget{};
    resetCastState();
    resetTalentState();
}

void SpellHandler::newWorld() {
    cancelGroundTargeting();
    playerHistory_.clear();
    petHistory_.clear();
    playerCooldownsChanged();
}

void SpellHandler::resetTalentState() {
    learnedTalents_[0].clear();
    learnedTalents_[1].clear();
    learnedGlyphs_[0].fill(0);
    learnedGlyphs_[1].fill(0);
    unspentTalentPoints_[0] = 0;
    unspentTalentPoints_[1] = 0;
    activeTalentSpec_ = 0;
    // The next character's SMSG_TALENTS_INFO says its own count; until then it
    // has none, as the reference answers before the packet arrives.
    talentGroupCount_ = 0;
}

uint8_t SpellHandler::getTalentGroupCount() const {
    // SMSG_TALENTS_INFO, which carries the count, is a WotLK packet: a Classic
    // or TBC realm never sends one, and there one spec is all there is.
    if (isPreWotlk()) return 1;
    return talentGroupCount_;
}

void SpellHandler::clearUnitCaches() {
    unitCastStates_.clear();
    unitAurasCache_.clear();
}

// ============================================================
// Aura duration update (moved from GameHandler)
// ============================================================

void SpellHandler::handleUpdateAuraDuration(uint8_t slot, uint32_t durationMs) {
    if (slot >= playerAuras_.size()) return;
    if (playerAuras_[slot].isEmpty()) return;
    playerAuras_[slot].durationMs = static_cast<int32_t>(durationMs);
    playerAuras_[slot].receivedAtMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

// ============================================================
// Spell DBC / Cache methods (moved from GameHandler)
// ============================================================

static const std::string SPELL_EMPTY_STRING;

namespace {
// 0x00739650's columns (cast_check::Spell) and the ones 0x0080b5d0 and
// 0x008091d0 read beside them, named by the WotLK layout alone.
struct CastCheckColumns {
    uint32_t mechanic, stances, stancesNot, casterState, casterStateNot, casterAura, excludeAura, interrupt,
        auraInterrupt, channelInterrupt, powerType, manaCost, perLevel, costPct, perSecond, perSecondPerLevel,
        baseLevel, maxLevel,
        castTimeIndex, spellLevel, effectMechanic, trigger, prevention, minFaction, minRep, auraVision, areaGroup, itemClass,
        itemSubClassMask, runeCost, targetStateNot, targetAura, excludeTargetAura, totem, totemCategory, dieSides, pointsPerLevel,
        spellDifficulty, spellFocus;

    template <class Layout>
    explicit CastCheckColumns(const Layout* l) {
        const auto named = [&](const char* name) { return l ? l->tryField(name) : 0xFFFFFFFFu; };
        mechanic = named("Mechanic"), stances = named("Stances"), stancesNot = named("StancesNot");
        casterState = named("CasterAuraState"), casterStateNot = named("CasterAuraStateNot");
        casterAura = named("CasterAuraSpell"), excludeAura = named("ExcludeCasterAuraSpell");
        interrupt = named("InterruptFlags"), auraInterrupt = named("AuraInterruptFlags");
        channelInterrupt = named("ChannelInterruptFlags"), powerType = named("PowerType");
        manaCost = named("ManaCost"), perLevel = named("ManaCostPerLevel"), costPct = named("ManaCostPercentage");
        baseLevel = named("BaseLevel"), maxLevel = named("MaxLevel"), castTimeIndex = named("CastingTimeIndex");
        spellLevel = named("SpellLevel");
        // The per-level column follows ManaPerSecond in every layout; a
        // data dir copied before it was named still finds it.
        perSecond = named("ManaPerSecond"), perSecondPerLevel = named("ManaPerSecondPerLevel");
        if (perSecondPerLevel == 0xFFFFFFFFu && perSecond != 0xFFFFFFFFu) perSecondPerLevel = perSecond + 1;
        effectMechanic = named("EffectMechanic0"), trigger = named("EffectTriggerSpell0");
        prevention = named("PreventionType"), minFaction = named("MinFactionId"), minRep = named("MinReputation");
        auraVision = named("RequiredAuraVision");
        areaGroup = named("AreaGroupId"), itemClass = named("EquippedItemClass");
        itemSubClassMask = named("EquippedItemSubClassMask"), runeCost = named("RuneCostID");
        targetStateNot = named("TargetAuraStateNot"), targetAura = named("TargetAuraSpell");
        spellDifficulty = named("SpellDifficultyId");
        excludeTargetAura = named("ExcludeTargetAuraSpell"), totem = named("Totem");
        totemCategory = named("TotemCategory"), spellFocus = named("RequiresSpellFocus");
        dieSides = named("EffectDieSides0"), pointsPerLevel = named("EffectRealPointsPerLevel0");
    }

    void read(GameHandler::SpellNameEntry& entry, const pipeline::DBCFile& dbc, uint32_t i) const {
        const uint32_t fieldCount = dbc.getFieldCount();
        const auto u = [&](uint32_t f) { return f < fieldCount ? dbc.getUInt32(i, f) : 0u; };
        const auto n = [&](uint32_t f) { return static_cast<int32_t>(u(f)); };
        entry.mechanic = u(mechanic);
        for (uint32_t w = 0; w < 2; ++w) {
            if (stances < fieldCount) entry.stances[w] = u(stances + w);
            if (stancesNot < fieldCount) entry.stancesNot[w] = u(stancesNot + w);
            if (totem < fieldCount) entry.totems[w] = u(totem + w);
            if (totemCategory < fieldCount) entry.totemCategories[w] = u(totemCategory + w);
        }
        entry.casterAuraState = u(casterState);
        entry.casterAuraStateNot = u(casterStateNot);
        entry.casterAuraSpell = u(casterAura);
        entry.excludeCasterAuraSpell = u(excludeAura);
        entry.interruptFlags = u(interrupt);
        entry.auraInterruptFlags = u(auraInterrupt);
        entry.channelInterruptFlags = u(channelInterrupt);
        entry.powerType = u(powerType);
        entry.manaCost = n(manaCost);
        entry.manaCostPerLevel = n(perLevel);
        entry.manaCostPct = n(costPct);
        entry.manaPerSecond = n(perSecond);
        entry.manaPerSecondPerLevel = n(perSecondPerLevel);
        entry.baseLevel = n(baseLevel);
        entry.maxLevel = n(maxLevel);
        entry.spellLevel = u(spellLevel);
        entry.castingTimeIndex = u(castTimeIndex);
        for (uint32_t k = 0; k < 3; ++k) {
            if (dieSides < fieldCount) entry.effectDieSides[k] = n(dieSides + k);
            if (pointsPerLevel < fieldCount) {
                const uint32_t bits = u(pointsPerLevel + k);
                std::memcpy(&entry.effectPointsPerLevel[k], &bits, sizeof(float));
            }
            if (effectMechanic < fieldCount) entry.effectMechanic[k] = u(effectMechanic + k);
            if (trigger < fieldCount) entry.effectTriggerSpell[k] = u(trigger + k);
        }
        entry.preventionType = u(prevention);
        entry.minFactionId = u(minFaction);
        entry.minReputation = u(minRep);
        entry.requiredAuraVision = u(auraVision);
        entry.areaGroupId = u(areaGroup);
        entry.requiresSpellFocus = u(spellFocus);
        if (itemClass < fieldCount) entry.equippedItemClass = n(itemClass);
        entry.equippedItemSubClassMask = u(itemSubClassMask);
        if (itemSubClassMask != 0xFFFFFFFFu) entry.equippedItemInventoryTypes = u(itemSubClassMask + 1);
        entry.runeCostId = u(runeCost);
        entry.targetAuraStateNot = u(targetStateNot);
        entry.targetAuraSpell = u(targetAura);
        entry.excludeTargetAuraSpell = u(excludeTargetAura);
        entry.spellDifficultyId = u(spellDifficulty);
    }
};
}  // namespace

uint32_t SpellHandler::difficultySpell(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    const auto& cache = owner_.spellNameCacheRef();
    auto it = cache.find(spellId);
    if (it == cache.end() || it->second.spellDifficultyId == 0) return spellId;
    if (!spellDifficultyLoaded_) {
        spellDifficultyLoaded_ = true;
        auto* am = owner_.services().assetManager;
        // ID, DifficultySpellID[4].
        if (auto dbc = am && am->isInitialized() ? am->loadDBC("SpellDifficulty.dbc") : nullptr;
            dbc && dbc->isLoaded() && dbc->getFieldCount() >= 5) {
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                spellDifficulties_[dbc->getUInt32(i, 0)] = {dbc->getUInt32(i, 1), dbc->getUInt32(i, 2),
                                                            dbc->getUInt32(i, 3), dbc->getUInt32(i, 4)};
        }
    }
    auto row = spellDifficulties_.find(it->second.spellDifficultyId);
    if (row == spellDifficulties_.end()) return spellId;
    // The map's InstanceType picks the difficulty: a dungeon's in force
    // (0x005138d0), a raid's (0x00519680); anywhere else the spell is itself.
    const auto info = owner_.getInstanceInfo();
    uint32_t difficulty;
    if (info.type == "party") difficulty = owner_.getDungeonDifficulty().first;
    else if (info.type == "raid") difficulty = owner_.raidDifficultyInForce();
    else return spellId;
    const auto& v = row->second;
    uint32_t pick = difficulty < 4 ? v[difficulty] : 0;
    // Heroic 25 falls back to normal 25, then anything to normal.
    if (pick == 0 && difficulty == 3) pick = v[1];
    if (pick == 0) pick = v[0];
    return pick != 0 ? pick : spellId;
}

namespace {
template <class Entry>
spell_book::Row bookRow(const Entry& e) {
    spell_book::Row row;
    row.attrEx4 = e.attrEx4;
    row.effect0 = e.effectIds[0];
    row.misc0 = static_cast<int32_t>(e.effectMiscValues[0]);
    row.targetA0 = e.implicitTargetsA[0];
    row.dispelMask0 = dispel_check::spellDispelTypeMask(static_cast<uint32_t>(e.effectMiscValues[0]));
    return row;
}
template <class Entry>
StanceBarRow stanceBarRow(const Entry& e) {
    StanceBarRow row;
    for (int k = 0; k < 3; ++k) row.effectAuras[k] = e.effectAuraIds[k];
    row.attrEx2 = e.attrEx2;
    row.order = e.stanceBarOrder;
    return row;
}
}  // namespace

bool SpellHandler::noteBookLearned(uint32_t spellId, uint32_t supersedes) {
    // 0x00542030: the spell's row (0x004cfd20); none, nothing noted.
    loadSpellNameCache();
    const auto& cache = owner_.spellNameCacheRef();
    if (cache.empty()) {
        bookRecordsStale_ = true;
        return false;
    }
    const auto it = cache.find(spellId);
    if (it == cache.end()) return false;
    // 0x00542030 -> 0x00541df0: a spell the name list takes (not hidden,
    // Attributes 0x80, not a recipe, 0x20) takes its name from the item
    // name table (0x00709e20), so '/cast <name>' finds the spell (T560).
    if (spell_rank::inNameList(it->second.attr)) owner_.forgetItemName(owner_.getSpellName(spellId));
    bookRecords_.learned(spellId, bookRow(it->second));
    const StanceBarRow row = stanceBarRow(it->second);
    return supersedes != 0 ? stanceBar_.superseded(supersedes, spellId, row) : stanceBar_.learned(spellId, row);
}

bool SpellHandler::noteBookRemoved(uint32_t spellId, bool replaced) {
    // 0x0053fad0; its second argument leaves the stance bar alone.
    bookRecords_.removed(spellId);
    return !replaced && stanceBar_.removed(spellId);
}

void SpellHandler::clearBookRecords() {
    // 0x0053ec40.
    bookRecords_.clear();
    stanceBar_.clear();
    bookRecordsStale_ = false;
}

std::vector<uint32_t> SpellHandler::stanceBarSpells() const {
    (void)spellBookRecords();
    return stanceBar_.spells();
}

const spell_book::Records& SpellHandler::spellBookRecords() const {
    // Spells learned before Spell.dbc could be read: the book again, in the
    // order it was learned, once it can.
    if (bookRecordsStale_) {
        loadSpellNameCache();
        const auto& cache = owner_.spellNameCacheRef();
        if (!cache.empty()) {
            std::vector<uint32_t> book(knownSpells_.begin(), knownSpells_.end());
            std::sort(book.begin(), book.end(),
                      [this](uint32_t a, uint32_t b) { return learnOrder(a) < learnOrder(b); });
            bookRecords_.clear();
            stanceBar_.clear();
            for (const uint32_t id : book) {
                const auto it = cache.find(id);
                if (it == cache.end()) continue;
                bookRecords_.learned(id, bookRow(it->second));
                stanceBar_.learned(id, stanceBarRow(it->second));
            }
            bookRecordsStale_ = false;
        }
    }
    return bookRecords_;
}

void SpellHandler::loadSpellNameCache() const {
    if (owner_.spellNameCacheLoadedRef()) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    owner_.spellNameCacheLoadedRef() = true;

    auto dbc = am->loadDBC("Spell.dbc");
    if (!dbc || !dbc->isLoaded()) {
        LOG_WARNING("Trainer: Could not load Spell.dbc for spell names");
        return;
    }

    if (dbc->getFieldCount() < 148) {
        LOG_WARNING("Trainer: Spell.dbc has too few fields (", dbc->getFieldCount(), ")");
        return;
    }

    const auto* spellL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("Spell") : nullptr;

    uint32_t schoolMaskField = 0, schoolEnumField = 0;
    bool hasSchoolMask = false, hasSchoolEnum = false;
    if (spellL) {
        // One or the other, by expansion: Spell.dbc carries a 0-6 school
        // before 2.x and the SchoolMask bits from then on (225 in 3.3.5a), so
        // each layout declares only its own. Asking for both with field()
        // reported the other one as missing on every login.
        uint32_t f = spellL->tryField("SchoolMask");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { schoolMaskField = f; hasSchoolMask = true; }
        f = spellL->tryField("SchoolEnum");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { schoolEnumField = f; hasSchoolEnum = true; }
        if (!hasSchoolMask && !hasSchoolEnum) pipeline::noteMissingLayoutField("Spell", "SchoolMask or SchoolEnum");
    }

    uint32_t dispelField = 0xFFFFFFFF;
    bool hasDispelField = false;
    if (spellL) {
        uint32_t f = spellL->field("DispelType");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { dispelField = f; hasDispelField = true; }
    }

    uint32_t attrExField = 0xFFFFFFFF;
    bool hasAttrExField = false;
    if (spellL) {
        uint32_t f = spellL->field("AttributesEx");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { attrExField = f; hasAttrExField = true; }
    }

    // AttributesEx3 and the spell family, for the modifiers (0x007fd970).
    const uint32_t attrEx3Field = spellL ? spellL->tryField("AttributesEx3") : 0xFFFFFFFF;
    const uint32_t attrEx2Field = spellL ? spellL->tryField("AttributesEx2") : 0xFFFFFFFF;
    const uint32_t creatureTypeField = spellL ? spellL->tryField("TargetCreatureType") : 0xFFFFFFFF;
    const uint32_t classMaskField = spellL ? spellL->tryField("EffectSpellClassMask") : 0xFFFFFFFF;
    const uint32_t categoryField = spellL ? spellL->tryField("Category") : 0xFFFFFFFF;
    const uint32_t startCategoryField = spellL ? spellL->tryField("StartRecoveryCategory") : 0xFFFFFFFF;
    const uint32_t startTimeField = spellL ? spellL->tryField("StartRecoveryTime") : 0xFFFFFFFF;
    const uint32_t dmgClassField = spellL ? spellL->tryField("DmgClass") : 0xFFFFFFFF;
    const uint32_t attrEx4Field = spellL ? spellL->tryField("AttributesEx4") : 0xFFFFFFFF;
    const uint32_t attrEx7Field = spellL ? spellL->tryField("AttributesEx7") : 0xFFFFFFFF;
    const uint32_t modalNextField = spellL ? spellL->tryField("ModalNextSpell") : 0xFFFFFFFF;
    const uint32_t stackAmountField = spellL ? spellL->tryField("StackAmount") : 0xFFFFFFFF;
    const uint32_t attrEx5Field = spellL ? spellL->tryField("AttributesEx5") : 0xFFFFFFFF;
    const uint32_t attrEx6Field = spellL ? spellL->tryField("AttributesEx6") : 0xFFFFFFFF;
    const uint32_t activeIconField = spellL ? spellL->tryField("ActiveIconID") : 0xFFFFFFFF;
    // Column 215 of 3.3.5a's Spell.dbc, for a layout file older than its name.
    uint32_t stanceOrderField = spellL ? spellL->tryField("StanceBarOrder") : 0xFFFFFFFF;
    if (stanceOrderField == 0xFFFFFFFF && !isPreWotlk() && dbc->getFieldCount() == 234) stanceOrderField = 215;
    const uint32_t familyField = spellL ? spellL->tryField("SpellFamilyName") : 0xFFFFFFFF;
    const uint32_t familyFlagsField = spellL ? spellL->tryField("SpellFamilyFlags") : 0xFFFFFFFF;
    const uint32_t familyFlagWords = isPreWotlk() ? 2u : 3u;

    // The base attribute word, beside the Ex one that was already read. Bit 6
    // marks a passive, which is the only thing asked of it so far.
    uint32_t attrField = 0xFFFFFFFF;
    bool hasAttrField = false;
    if (spellL) {
        uint32_t f = spellL->field("Attributes");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) { attrField = f; hasAttrField = true; }
    }

    uint32_t tooltipField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->field("Tooltip");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) tooltipField = f;
    }
    // The full effect Description (e.g. "Restores X health over Y sec. ...become well
    // fed...") is richer than the short Tooltip; prefer it and fall back to Tooltip.
    uint32_t descriptionField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->field("Description");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) descriptionField = f;
    }

    // Targets: SpellCastTargets mask the spell demands. Item-enhancement spells
    // (sharpening stones, weightstones, weapon oils) set TARGET_FLAG_ITEM here.
    uint32_t targetsField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->field("Targets");
        if (f != 0xFFFFFFFF && f < dbc->getFieldCount()) targetsField = f;
    }

    // Cache field indices before the loop to avoid repeated layout lookups
    const uint32_t idField   = spellL ? (*spellL)["ID"]   : 0;
    const uint32_t nameField = spellL ? (*spellL)["Name"] : 136;
    const uint32_t rankField = spellL ? (*spellL)["Rank"] : 153;
    const uint32_t fieldCount = dbc->getFieldCount();

    // Which row of SpellDescriptionVariables.dbc a spell's $<name> tokens are
    // defined in. Named in the layout where the layout knows it; the WotLK
    // column otherwise, and only for a file that really is WotLK's - an index
    // written out here is right for one file and wrong for every other, which
    // is what the reagent columns above were.
    //
    // Asked rather than read: the column arrived in 3.0 (SpellDescriptionVariableID,
    // 232 of 234 in 3.3.5a), so a Classic or TBC layout without it is not behind.
    uint32_t descVarField = 0xFFFFFFFF;
    if (spellL) {
        uint32_t f = spellL->tryField("DescriptionVariables");
        if (f != 0xFFFFFFFF && f < fieldCount) descVarField = f;
    }
    if (descVarField == 0xFFFFFFFF && fieldCount == 234) descVarField = 232;

    // The declarations themselves, read once. Thirty rows in 3.3.5.
    if (owner_.spellDescriptionVariablesRef().empty()) {
        if (auto varDbc = am->loadDBC("SpellDescriptionVariables.dbc");
            varDbc && varDbc->isLoaded() && varDbc->getFieldCount() >= 2) {
            for (uint32_t i = 0; i < varDbc->getRecordCount(); ++i) {
                const uint32_t vid = varDbc->getUInt32(i, 0);
                std::string text = varDbc->getString(i, 1);
                if (vid != 0 && !text.empty()) {
                    owner_.spellDescriptionVariablesRef()[vid] = std::move(text);
                }
            }
            LOG_INFO("Loaded ", owner_.spellDescriptionVariablesRef().size(),
                     " spell description variable set(s)");
        }
    }
    // What a recipe makes and what it consumes, from the layout rather than
    // from three WotLK column numbers written out here.
    //
    // These were 71, 107, 52 and 60 - correct for the 234-field WotLK file and
    // for nothing else. TBC's effect block starts at 65 and vanilla's at 61,
    // because both carry an EffectBaseDice and an EffectDicePerLevel that
    // WotLK dropped, and the reagents sit six and ten columns earlier again.
    // The only guard was the file having *enough* fields, which every layout
    // passes, so on Classic and TBC the effect read was some neighbouring
    // column and never equalled CREATE_ITEM: no spell had a created item, no
    // spell had reagents, and getCraftingRecipes therefore filtered every
    // recipe out. The trade skill window came up empty - and since
    // tradeskillOpenerSkillLine will not open a window with nothing in it, it
    // did not come up at all. Smelting on Classic was the report; every
    // profession on Classic and TBC was the fault.
    //
    // A wrong column here is exactly the shape that cannot be seen by reading:
    // DBCFile answers zero for a column past the end and a plausible number
    // for one inside it, and both look like data.
    const uint32_t reagentField      = spellL ? spellL->field("Reagent0") : 0xFFFFFFFF;
    const uint32_t reagentCountField = spellL ? spellL->field("ReagentCount0") : 0xFFFFFFFF;
    const uint32_t itemTypeFields[3] = {
        spellL ? spellL->field("EffectItemType0") : 0xFFFFFFFF,
        spellL ? spellL->field("EffectItemType1") : 0xFFFFFFFF,
        spellL ? spellL->field("EffectItemType2") : 0xFFFFFFFF,
    };
    const uint32_t ebp0Field = spellL ? spellL->field("EffectBasePoints0") : 0xFFFFFFFF;
    const uint32_t ebp1Field = spellL ? spellL->field("EffectBasePoints1") : 0xFFFFFFFF;
    const uint32_t ebp2Field = spellL ? spellL->field("EffectBasePoints2") : 0xFFFFFFFF;
    const uint32_t effect0Field = spellL ? spellL->field("Effect0") : 0xFFFFFFFF;
    const uint32_t effect1Field = spellL ? spellL->field("Effect1") : 0xFFFFFFFF;
    const uint32_t effect2Field = spellL ? spellL->field("Effect2") : 0xFFFFFFFF;
    // Every column the recipe read needs, named and in range. Named and in
    // range is the whole question: the old test was that the file had enough
    // fields for the WotLK numbers, which says nothing about whether those are
    // the right columns for this file - and it passed on all three.
    const bool hasReagentFields =
        reagentField != 0xFFFFFFFF && reagentCountField != 0xFFFFFFFF &&
        reagentField + 8 <= fieldCount && reagentCountField + 8 <= fieldCount;
    const bool hasEffectFields =
        effect0Field != 0xFFFFFFFF && effect2Field < fieldCount &&
        itemTypeFields[0] != 0xFFFFFFFF && itemTypeFields[2] < fieldCount;
    // Say so, because the consequence is a feature quietly gone rather than
    // anything that looks like a fault. With either of these false no spell
    // gets a created item or a reagent, getCraftingRecipes filters every recipe
    // out, and tradeskillOpenerSkillLine will not open a window with nothing in
    // it - so no profession opens at all, for any character, with nothing said.
    //
    // Reported as "first aid window not opening". The layout in the installed
    // data directory is a copy taken when the assets were extracted, and it
    // predated the columns this reads: the repository had Reagent0 and
    // EffectItemType0 and the file the client actually loads did not. Names
    // still worked, because their fallback happens to be the right column for
    // WotLK, which is what made the cache look loaded.
    if (!hasReagentFields || !hasEffectFields) {
        LOG_WARNING("Spell.dbc layout is missing the columns recipes are read "
                    "from - Reagent0/ReagentCount0 ",
                    hasReagentFields ? "ok" : "MISSING",
                    ", Effect0-2/EffectItemType0-2 ",
                    hasEffectFields ? "ok" : "MISSING",
                    ". No recipe will be found and no profession window will "
                    "open. The layout is dbc_layouts.json in the data "
                    "directory, which is copied there when assets are "
                    "extracted and does not refresh itself.");
    }
    const uint32_t aura0Field = spellL ? spellL->field("EffectApplyAuraName0") : 0xFFFFFFFF;
    // EffectAmplitude follows EffectApplyAuraName in every layout; a data dir
    // copied before it was named still finds it.
    uint32_t amplitude0Field = spellL ? spellL->tryField("EffectAmplitude0") : 0xFFFFFFFF;
    if (amplitude0Field == 0xFFFFFFFF && aura0Field != 0xFFFFFFFF) amplitude0Field = aura0Field + 3;
    const uint32_t procFlagsField = spellL ? spellL->tryField("ProcFlags") : 0xFFFFFFFF;
    // The columns the description's tokens read (0x00579e50), by name, or
    // where they stand beside a named one in every layout: ProcChance and
    // ProcCharges after ProcFlags, EffectMultipleValue and EffectChainTarget
    // three and six after EffectAmplitude, EffectPointsPerComboPoint after
    // EffectTriggerSpell, MaxTargetLevel after StartRecoveryTime,
    // MaxAffectedTargets after SpellFamilyFlags, the damage multipliers four
    // after it; the bonus multipliers after PowerDisplayId (WotLK only).
    const auto columnOr = [&](const char* name, uint32_t base, uint32_t offset) -> uint32_t {
        const uint32_t f = spellL ? spellL->tryField(name) : 0xFFFFFFFF;
        if (f != 0xFFFFFFFF) return f;
        return base != 0xFFFFFFFF ? base + offset : 0xFFFFFFFF;
    };
    const uint32_t procChanceField = columnOr("ProcChance", procFlagsField, 1);
    const uint32_t procChargesField = columnOr("ProcCharges", procFlagsField, 2);
    const uint32_t misc0Field = spellL ? spellL->tryField("EffectMiscValue0") : 0xFFFFFFFF;
    const uint32_t miscB0Field = spellL ? spellL->tryField("EffectMiscValueB0") : 0xFFFFFFFF;
    const uint32_t aura1Field = spellL ? spellL->field("EffectApplyAuraName1") : 0xFFFFFFFF;
    const uint32_t aura2Field = spellL ? spellL->field("EffectApplyAuraName2") : 0xFFFFFFFF;
    const uint32_t implicitTargetAField =
        spellL ? spellL->field("EffectImplicitTargetA") : 0xFFFFFFFF;
    const uint32_t implicitTargetBField =
        spellL ? spellL->tryField("EffectImplicitTargetB") : 0xFFFFFFFF;
    // The three radius indices follow the three ImplicitTargetB columns in
    // every layout (Spell.dbc 92-94 in WotLK, 88-90 in vanilla).
    uint32_t radiusIndexField = spellL ? spellL->tryField("EffectRadiusIndex") : 0xFFFFFFFF;
    if (radiusIndexField == 0xFFFFFFFF && implicitTargetBField != 0xFFFFFFFF)
        radiusIndexField = implicitTargetBField + 3;
    const uint32_t durIdxField = spellL ? spellL->field("DurationIndex") : 0xFFFFFFFF;
    const uint32_t rangeIdxField = spellL ? spellL->field("RangeIndex") : 0xFFFFFFFF;
    const uint32_t targetAuraStateField = spellL ? spellL->field("TargetAuraState") : 0xFFFFFFFF;
    const uint32_t spellVisualIdField = spellL ? spellL->field("SpellVisualID") : 0xFFFFFFFF;
    // Only the WotLK layout names Speed: it is what gates spell missiles.
    const uint32_t speedField = spellL ? spellL->tryField("Speed") : 0xFFFFFFFF;
    const uint32_t spellMissileField = spellL ? spellL->tryField("SpellMissileID") : 0xFFFFFFFF;
    const uint32_t facingCasterField = spellL ? spellL->tryField("FacingCasterFlags") : 0xFFFFFFFF;
    const uint32_t powerDisplayField = spellL ? spellL->tryField("PowerDisplayId") : 0xFFFFFFFF;
    const uint32_t multipleValueField = columnOr("EffectMultipleValue0", amplitude0Field, 3);
    const uint32_t chainTargetField = columnOr("EffectChainTarget0", amplitude0Field, 6);
    const uint32_t triggerSpell0Field = spellL ? spellL->tryField("EffectTriggerSpell0") : 0xFFFFFFFF;
    const uint32_t comboPointsField = columnOr("EffectPointsPerComboPoint0", triggerSpell0Field, 3);
    const uint32_t maxTargetLevelField = columnOr("MaxTargetLevel", startTimeField, 1);
    const uint32_t maxTargetsField = columnOr("MaxAffectedTargets", familyFlagsField, familyFlagWords);
    const uint32_t dmgMultiplierField = columnOr("EffectDamageMultiplier0", maxTargetsField, 4);
    const uint32_t bonusMultiplierField =
        columnOr("EffectBonusMultiplier0", isPreWotlk() ? 0xFFFFFFFFu : powerDisplayField, 1);
    // Read off the file's own shape. Only TBC's layout named these two, so on
    // WotLK, Classic and Turtle every cooldown this client worked out for itself
    // came back zero - which is most of them, since the server sends a cooldown
    // only when it is correcting one the client should already have.
    // 0x00739650's (cast_check::Spell), named by the WotLK layout alone.
    const CastCheckColumns castColumns(spellL);
    const auto timing = pipeline::detectSpellTimingFields(dbc.get(), spellL);
    const uint32_t recoveryField = timing.recoveryTime;
    const uint32_t categoryRecoveryField = timing.categoryRecoveryTime;

    uint32_t count = dbc->getRecordCount();
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id = dbc->getUInt32(i, idField);
        if (id == 0) continue;
        std::string name = dbc->getString(i, nameField);
        std::string rank = dbc->getString(i, rankField);
        if (!name.empty()) {
            GameHandler::SpellNameEntry entry;
            entry.name = std::move(name);
            entry.rank = std::move(rank);
            if (descriptionField != 0xFFFFFFFF) {
                entry.description = dbc->getString(i, descriptionField);
            }
            if (tooltipField != 0xFFFFFFFF) {
                entry.auraDescription = dbc->getString(i, tooltipField);
            }
            // No stand-in for an empty Description: the spell tooltip
            // (0x006238a0) shows the Description (its record's +0x228) only
            // where it is not empty, and nothing in its place - never the
            // aura's text (T374: 25759-25762, 38511, 61263).
            if (descVarField != 0xFFFFFFFF) {
                entry.descriptionVariableId = dbc->getUInt32(i, descVarField);
            }
            if (hasSchoolMask) {
                entry.schoolMask = dbc->getUInt32(i, schoolMaskField);
            } else if (hasSchoolEnum) {
                static constexpr uint32_t enumToBitmask[] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40};
                uint32_t e = dbc->getUInt32(i, schoolEnumField);
                entry.schoolMask = (e < 7) ? enumToBitmask[e] : 0;
            }
            if (hasDispelField) {
                entry.dispelType = static_cast<uint8_t>(dbc->getUInt32(i, dispelField));
            }
            if (hasAttrExField) {
                entry.attrEx = dbc->getUInt32(i, attrExField);
            }
            if (hasAttrField) {
                entry.attr = dbc->getUInt32(i, attrField);
            }
            if (attrEx3Field < fieldCount) entry.attrEx3 = dbc->getUInt32(i, attrEx3Field);
            if (attrEx2Field < fieldCount) entry.attrEx2 = dbc->getUInt32(i, attrEx2Field);
            if (creatureTypeField < fieldCount) entry.targetCreatureType = dbc->getUInt32(i, creatureTypeField);
            if (categoryField < fieldCount) entry.category = dbc->getUInt32(i, categoryField);
            if (startCategoryField < fieldCount) entry.startRecoveryCategory = dbc->getUInt32(i, startCategoryField);
            if (startTimeField < fieldCount) entry.startRecoveryMs = dbc->getUInt32(i, startTimeField);
            if (dmgClassField < fieldCount) entry.dmgClass = dbc->getUInt32(i, dmgClassField);
            if (classMaskField != 0xFFFFFFFF && classMaskField + 9 <= fieldCount) {
                for (uint32_t k = 0; k < 9; ++k)
                    entry.effectClassMask[k / 3][k % 3] = dbc->getUInt32(i, classMaskField + k);
            }
            if (attrEx4Field < fieldCount) entry.attrEx4 = dbc->getUInt32(i, attrEx4Field);
            if (attrEx7Field < fieldCount) entry.attrEx7 = dbc->getUInt32(i, attrEx7Field);
            if (modalNextField < fieldCount) entry.modalNextSpell = dbc->getUInt32(i, modalNextField);
            if (stackAmountField < fieldCount) entry.stackAmount = dbc->getUInt32(i, stackAmountField);
            if (attrEx5Field < fieldCount) entry.attrEx5 = dbc->getUInt32(i, attrEx5Field);
            if (attrEx6Field < fieldCount) entry.attrEx6 = dbc->getUInt32(i, attrEx6Field);
            if (activeIconField < fieldCount) entry.activeIconId = dbc->getUInt32(i, activeIconField);
            if (stanceOrderField < fieldCount)
                entry.stanceBarOrder = static_cast<int32_t>(dbc->getUInt32(i, stanceOrderField));
            if (familyField < fieldCount) entry.spellFamily = dbc->getUInt32(i, familyField);
            // A uint64 before WotLK, three words since (groups 0-63, 0-95).
            for (uint32_t w = 0; w < familyFlagWords; ++w) {
                if (familyFlagsField != 0xFFFFFFFF && familyFlagsField + w < fieldCount)
                    entry.spellFamilyFlags[w] = dbc->getUInt32(i, familyFlagsField + w);
            }
            if (procFlagsField < fieldCount) entry.procFlags = dbc->getUInt32(i, procFlagsField);
            if (procChanceField < fieldCount) entry.procChance = dbc->getUInt32(i, procChanceField);
            if (procChargesField < fieldCount) entry.procCharges = dbc->getUInt32(i, procChargesField);
            if (maxTargetLevelField < fieldCount) entry.maxTargetLevel = dbc->getUInt32(i, maxTargetLevelField);
            if (maxTargetsField < fieldCount) entry.maxAffectedTargets = dbc->getUInt32(i, maxTargetsField);
            for (uint32_t k = 0; k < 3; ++k) {
                if (multipleValueField + k < fieldCount && multipleValueField != 0xFFFFFFFF)
                    entry.effectMultipleValue[k] = dbc->getFloat(i, multipleValueField + k);
                if (chainTargetField + k < fieldCount && chainTargetField != 0xFFFFFFFF)
                    entry.effectChainTarget[k] = dbc->getUInt32(i, chainTargetField + k);
                if (comboPointsField + k < fieldCount && comboPointsField != 0xFFFFFFFF)
                    entry.effectPointsPerComboPoint[k] = dbc->getFloat(i, comboPointsField + k);
                if (dmgMultiplierField + k < fieldCount && dmgMultiplierField != 0xFFFFFFFF)
                    entry.effectDamageMultiplier[k] = dbc->getFloat(i, dmgMultiplierField + k);
                if (bonusMultiplierField + k < fieldCount && bonusMultiplierField != 0xFFFFFFFF)
                    entry.effectBonusMultiplier[k] = dbc->getFloat(i, bonusMultiplierField + k);
            }
            if (targetsField != 0xFFFFFFFF) {
                entry.targetFlags = dbc->getUInt32(i, targetsField);
            }
            if (targetAuraStateField != 0xFFFFFFFF && targetAuraStateField < fieldCount) {
                entry.targetAuraState = dbc->getUInt32(i, targetAuraStateField);
            }
            castColumns.read(entry, *dbc, i);
            // Load effect base points for $s1/$s2/$s3 tooltip substitution
            if (ebp0Field != 0xFFFFFFFF) entry.effectBasePoints[0] = static_cast<int32_t>(dbc->getUInt32(i, ebp0Field));
            if (ebp1Field != 0xFFFFFFFF) entry.effectBasePoints[1] = static_cast<int32_t>(dbc->getUInt32(i, ebp1Field));
            if (ebp2Field != 0xFFFFFFFF) entry.effectBasePoints[2] = static_cast<int32_t>(dbc->getUInt32(i, ebp2Field));
            if (implicitTargetAField != 0xFFFFFFFF && implicitTargetAField < fieldCount) {
                entry.implicitTargetA = dbc->getUInt32(i, implicitTargetAField);
            }
            // The three effects' columns follow each other.
            for (uint32_t effect = 0; effect < 3; ++effect) {
                if (implicitTargetAField != 0xFFFFFFFF && implicitTargetAField + effect < fieldCount)
                    entry.implicitTargetsA[effect] = dbc->getUInt32(i, implicitTargetAField + effect);
                if (implicitTargetBField != 0xFFFFFFFF && implicitTargetBField + effect < fieldCount)
                    entry.implicitTargetsB[effect] = dbc->getUInt32(i, implicitTargetBField + effect);
            }
            for (uint32_t effect = 0; effect < 3; ++effect) {
                if (radiusIndexField != 0xFFFFFFFF && radiusIndexField + effect < fieldCount)
                    entry.effectRadiusIndex[effect] = dbc->getUInt32(i, radiusIndexField + effect);
            }
            const uint32_t effectFields[3] = {effect0Field, effect1Field, effect2Field};
            const uint32_t auraFields[3]   = {aura0Field, aura1Field, aura2Field};
            for (size_t effect = 0; effect < 3; ++effect) {
                if (effectFields[effect] != 0xFFFFFFFF && effectFields[effect] < fieldCount) {
                    entry.effectIds[effect] = dbc->getUInt32(i, effectFields[effect]);
                }
                if (auraFields[effect] != 0xFFFFFFFF && auraFields[effect] < fieldCount) {
                    entry.effectAuraIds[effect] = dbc->getUInt32(i, auraFields[effect]);
                }
                if (amplitude0Field != 0xFFFFFFFF && amplitude0Field + effect < fieldCount) {
                    entry.effectAmplitudeMs[effect] = static_cast<int32_t>(
                        dbc->getUInt32(i, amplitude0Field + static_cast<uint32_t>(effect)));
                }
                // The three effects' misc values follow each other.
                if (misc0Field != 0xFFFFFFFF && misc0Field + effect < fieldCount)
                    entry.effectMiscValues[effect] = dbc->getUInt32(i, misc0Field + static_cast<uint32_t>(effect));
                if (miscB0Field != 0xFFFFFFFF && miscB0Field + effect < fieldCount)
                    entry.effectMiscValuesB[effect] = dbc->getUInt32(i, miscB0Field + static_cast<uint32_t>(effect));
            }
            // Duration: read DurationIndex and resolve via SpellDuration.dbc later
            if (durIdxField != 0xFFFFFFFF)
                entry.durationSec = static_cast<float>(dbc->getUInt32(i, durIdxField)); // store index temporarily
            // Range: read RangeIndex and resolve via SpellRange.dbc later
            if (rangeIdxField != 0xFFFFFFFF) {
                entry.rangeIndex = dbc->getUInt32(i, rangeIdxField);
                entry.maxRange = static_cast<float>(entry.rangeIndex); // store index temporarily
            }
            // SpellVisualID: references SpellVisual.dbc for cast/impact M2 effects
            // and the second of the two, the next column (+0x210), which
            // 0x007fa290 shows under violenceLevel 2.
            entry.spellVisualId = spellVisualIdField < fieldCount ? dbc->getUInt32(i, spellVisualIdField) : 0;
            entry.spellVisualId2 = spellVisualIdField < fieldCount - 1 ? dbc->getUInt32(i, spellVisualIdField + 1) : 0;
            if (speedField != 0xFFFFFFFF && speedField < fieldCount)
                entry.missileSpeed = dbc->getFloat(i, speedField);
            if (spellMissileField != 0xFFFFFFFF && spellMissileField < fieldCount)
                entry.spellMissileId = dbc->getUInt32(i, spellMissileField);
            if (facingCasterField != 0xFFFFFFFF && facingCasterField < fieldCount)
                entry.facingCasterFlags = dbc->getUInt32(i, facingCasterField);
            if (powerDisplayField != 0xFFFFFFFF && powerDisplayField < fieldCount)
                entry.powerDisplayId = dbc->getUInt32(i, powerDisplayField);
            if (recoveryField != 0xFFFFFFFF && recoveryField < fieldCount)
                entry.recoveryMs = dbc->getUInt32(i, recoveryField);
            if (categoryRecoveryField != 0xFFFFFFFF && categoryRecoveryField < fieldCount)
                entry.categoryRecoveryMs = dbc->getUInt32(i, categoryRecoveryField);
            if (hasEffectFields) {
                entry.effectItemType0 = dbc->getUInt32(i, itemTypeFields[0]);
                entry.createdItemId = pipeline::spellCreatedItem(*dbc, i, effectFields, itemTypeFields);
            }
            if (hasReagentFields) {
                for (int r = 0; r < 8; ++r) {
                    entry.reagents[r].itemId = dbc->getUInt32(i, reagentField + r);
                    entry.reagents[r].count  = dbc->getUInt32(i, reagentCountField + r);
                }
            }
            owner_.spellNameCacheRef()[id] = std::move(entry);
        }
    }
    auto durDbc = am->loadDBC("SpellDuration.dbc");
    if (durDbc && durDbc->isLoaded()) {
        struct DurationRow { int32_t base, perLevel, max; };
        std::unordered_map<uint32_t, DurationRow> durMap;
        const bool hasRowShape = durDbc->getFieldCount() >= 4;
        for (uint32_t di = 0; di < durDbc->getRecordCount(); ++di) {
            uint32_t durId = durDbc->getUInt32(di, 0);
            const int32_t baseMs = static_cast<int32_t>(durDbc->getUInt32(di, 1));
            DurationRow row{baseMs, 0, baseMs};
            if (hasRowShape) {
                row.perLevel = static_cast<int32_t>(durDbc->getUInt32(di, 2));
                row.max = static_cast<int32_t>(durDbc->getUInt32(di, 3));
            }
            durMap[durId] = row;
        }
        for (auto& [sid, entry] : owner_.spellNameCacheRef()) {
            uint32_t durIdx = static_cast<uint32_t>(entry.durationSec);
            if (durIdx > 0) {
                auto it = durMap.find(durIdx);
                const DurationRow* row = (it != durMap.end()) ? &it->second : nullptr;
                entry.durationSec = (row && row->base > 0 && row->base < 100000000)
                    ? row->base / 1000.0f : 0.0f;
                if (row) {
                    entry.durationBaseMs = row->base;
                    entry.durationPerLevelMs = row->perLevel;
                    entry.durationMaxMs = row->max;
                }
            }
        }
    }
    // Resolve the stored RangeIndex into an actual max range. Entries that cannot
    // be resolved fall back to -1 (unknown) so callers keep their old behaviour
    // rather than mistaking a raw index for a distance in yards.
    const auto* rangeL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellRange") : nullptr;
    auto rangeDbc = am->loadDBC("SpellRange.dbc");
    std::unordered_map<uint32_t, float> rangeMap;
    if (rangeDbc && rangeDbc->isLoaded() && rangeL) {
        const uint32_t maxRangeField = rangeL->field("MaxRange");
        if (maxRangeField != 0xFFFFFFFF && maxRangeField < rangeDbc->getFieldCount()) {
            for (uint32_t ri = 0; ri < rangeDbc->getRecordCount(); ++ri) {
                rangeMap[rangeDbc->getUInt32(ri, 0)] = rangeDbc->getFloat(ri, maxRangeField);
            }
        }
    }
    for (auto& [sid, entry] : owner_.spellNameCacheRef()) {
        if (entry.maxRange < 0.0f) continue; // no RangeIndex field in this layout
        auto it = rangeMap.find(static_cast<uint32_t>(entry.maxRange));
        entry.maxRange = (it != rangeMap.end()) ? it->second : -1.0f;
    }
    // Both ends of the range, hostile and friendly. TBC and WotLK keep the
    // two apart (min hostile, min friendly, max hostile, max friendly);
    // vanilla has one of each.
    if (rangeDbc && rangeDbc->isLoaded()) {
        // WotLK's Flags (+0x14) follow: 1 melee, 2 ranged (0x007ff480).
        struct Ends { float min[2]; float max[2]; uint32_t flags; };
        std::unordered_map<uint32_t, Ends> ends;
        const uint32_t n = rangeDbc->getFieldCount();
        for (uint32_t ri = 0; ri < rangeDbc->getRecordCount(); ++ri) {
            Ends e{};
            if (n >= 5) {
                e = {{rangeDbc->getFloat(ri, 1), rangeDbc->getFloat(ri, 2)},
                     {rangeDbc->getFloat(ri, 3), rangeDbc->getFloat(ri, 4)},
                     n >= 6 && !isPreWotlk() ? rangeDbc->getUInt32(ri, 5) : 0u};
            } else if (n >= 3) {
                e = {{rangeDbc->getFloat(ri, 1), rangeDbc->getFloat(ri, 1)},
                     {rangeDbc->getFloat(ri, 2), rangeDbc->getFloat(ri, 2)}, 0u};
            } else {
                continue;
            }
            ends[rangeDbc->getUInt32(ri, 0)] = e;
        }
        for (auto& [sid, entry] : owner_.spellNameCacheRef()) {
            auto it = ends.find(entry.rangeIndex);
            if (it == ends.end()) continue;
            for (int k = 0; k < 2; ++k) {
                entry.rangeMin[k] = it->second.min[k];
                entry.rangeMax[k] = it->second.max[k];
            }
            entry.rangeFlags = it->second.flags;
            entry.hasRangeRow = true;
        }
    }
    // SpellRadius.dbc: ID, Radius, RadiusPerLevel, RadiusMax.
    if (auto radiusDbc = am->loadDBC("SpellRadius.dbc"); radiusDbc && radiusDbc->isLoaded() &&
                                                         radiusDbc->getFieldCount() >= 3) {
        std::unordered_map<uint32_t, std::pair<float, float>> radii;
        for (uint32_t ri = 0; ri < radiusDbc->getRecordCount(); ++ri) {
            radii[radiusDbc->getUInt32(ri, 0)] = {radiusDbc->getFloat(ri, 1), radiusDbc->getFloat(ri, 2)};
        }
        for (auto& [sid, entry] : owner_.spellNameCacheRef()) {
            for (int k = 0; k < 3; ++k) {
                auto it = radii.find(entry.effectRadiusIndex[k]);
                if (it == radii.end()) continue;
                entry.effectRadius[k] = it->second.first;
                entry.effectRadiusPerLevel[k] = it->second.second;
            }
        }
    }
    // SummonProperties.dbc's Slot (+0x10, field 4) of the first
    // EffectMiscValueB's row, which tells a companion from other summons
    // (0x008009b0).
    // Its Control (+4, field 1) for each effect: 0x0080cce0's seat test.
    if (auto props = am->loadDBCOptional("SummonProperties.dbc"); props && props->getFieldCount() > 4) {
        std::unordered_map<uint32_t, uint32_t> slots, controls;
        for (uint32_t r = 0; r < props->getRecordCount(); ++r) {
            slots[props->getUInt32(r, 0)] = props->getUInt32(r, 4);
            controls[props->getUInt32(r, 0)] = props->getUInt32(r, 1);
        }
        for (auto& [sid, entry] : owner_.spellNameCacheRef()) {
            const auto it = slots.find(entry.effectMiscValuesB[0]);
            entry.summonSlot0 = it != slots.end() ? it->second : 0u;
            entry.summonControlledMask = 0;
            for (int k = 0; k < 3; ++k) {
                const auto c = controls.find(entry.effectMiscValuesB[k]);
                if (c != controls.end() && c->second != 0) entry.summonControlledMask |= static_cast<uint8_t>(1u << k);
            }
        }
    }
    LOG_INFO("Trainer: Loaded ", owner_.spellNameCacheRef().size(), " spell names from Spell.dbc");
}

void SpellHandler::loadSkillLineAbilityDbc() {
    if (owner_.skillLineAbilityLoadedRef()) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    owner_.skillLineAbilityLoadedRef() = true;

    auto slaDbc = am->loadDBC("SkillLineAbility.dbc");
    if (slaDbc && slaDbc->isLoaded()) {
        const auto* slaL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("SkillLineAbility") : nullptr;
        const uint32_t slaSkillField = slaL ? (*slaL)["SkillLineID"] : 1;
        const uint32_t slaSpellField = slaL ? (*slaL)["SpellID"]     : 2;
        const uint32_t slaFieldCount = slaDbc->getFieldCount();
        const bool hasDiffFields = (slaFieldCount > 11);
        for (uint32_t i = 0; i < slaDbc->getRecordCount(); i++) {
            uint32_t skillLineId = slaDbc->getUInt32(i, slaSkillField);
            uint32_t spellId = slaDbc->getUInt32(i, slaSpellField);
            if (spellId > 0 && skillLineId > 0) {
                owner_.spellToSkillLineRef()[spellId] = skillLineId;
                if (hasDiffFields) {
                    uint32_t trivHigh = slaDbc->getUInt32(i, 10);
                    uint32_t trivLow  = slaDbc->getUInt32(i, 11);
                    uint32_t minRank  = slaDbc->getUInt32(i, 7);
                    if (trivHigh > 0 || trivLow > 0) {
                        auto cit = owner_.spellNameCacheRef().find(spellId);
                        if (cit != owner_.spellNameCacheRef().end()) {
                            cit->second.trivialSkillHigh = trivHigh;
                            cit->second.trivialSkillLow  = trivLow;
                            cit->second.minSkillRank     = minRank;
                        }
                    }
                }
            }
        }
        LOG_INFO("Trainer: Loaded ", owner_.spellToSkillLineRef().size(), " skill line abilities");
    }
}

const std::string& SpellHandler::getSpellFocusName(uint32_t focusId) {
    static const std::string kEmpty;
    if (!spellFocusDbcLoaded_) {
        spellFocusDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            auto dbc = am->loadDBC("SpellFocusObject.dbc");
            // Layout is stable across expansions: ID(0) + Name locstring
            // whose English text sits at field 1.
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    uint32_t id = dbc->getUInt32(i, 0);
                    std::string name = dbc->getString(i, 1);
                    if (id != 0 && !name.empty())
                        spellFocusNames_[id] = std::move(name);
                }
                LOG_INFO("Loaded ", spellFocusNames_.size(), " spell focus object names");
            }
        }
    }
    auto it = spellFocusNames_.find(focusId);
    return it != spellFocusNames_.end() ? it->second : kEmpty;
}

const std::string* SpellHandler::getSpellMechanicName(uint32_t mechanicId) {
    if (!spellMechanicDbcLoaded_) {
        spellMechanicDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            auto dbc = am->loadDBC("SpellMechanic.dbc");
            // ID(0) + StateName locstring at field 1.
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                    spellMechanicNames_[dbc->getUInt32(i, 0)] = dbc->getString(i, 1);
            }
        }
    }
    const auto it = spellMechanicNames_.find(mechanicId);
    return it != spellMechanicNames_.end() ? &it->second : nullptr;
}

uint32_t SpellHandler::playerAuraMechanic(std::initializer_list<uint32_t> auraTypes) {
    namespace cc = cast_check;
    const auto& cache = owner_.spellNameCacheRef();
    std::vector<cc::Spell> auraSpells;
    for (const auto& a : playerAuras_) {
        if (a.spellId == 0) continue;
        if (const auto it = cache.find(a.spellId); it != cache.end()) auraSpells.push_back(checkSpellOf(it->second));
    }
    const auto auras = [&](auto&& fn) {
        for (const auto& a : auraSpells)
            if (!fn(a)) return;
    };
    // No spell is cast (0x0072bdb0 passes none), so nothing clears a hold.
    const cc::Spell none{};
    uint32_t mechanic = 0;
    for (const uint32_t t : auraTypes)
        if (cc::aurasLet(none, auras, t, mechanic)) break;
    return mechanic;
}

void SpellHandler::updateMultiCastBar() {
    uint32_t bits = 0;
    try {
        bits = static_cast<uint32_t>(std::stoul(addons::storedCVarValue("autoFilledMultiCastSlots", "0")));
    } catch (const std::exception&) {}
    uint32_t now = bits;
    const auto& bar = owner_.getActionBar();
    for (int e = 0; e < totem_bar::kElements; ++e) {
        const uint32_t bit = 1u << e;
        const auto list = multiCastSpells(e);
        if ((bits & bit) == 0) {
            if (list.empty()) continue;
            for (int slot = totem_bar::kFirstSlot + e; slot <= totem_bar::kLastSlot; slot += 4) {
                if (bar[static_cast<size_t>(slot)].type == ActionBarSlot::EMPTY)
                    owner_.setActionBarSlot(slot, ActionBarSlot::SPELL, list.front());
            }
            now |= bit;
        } else if (list.empty()) {
            now &= ~bit;
        }
    }
    if (now != bits) addons::setStoredCVar("autoFilledMultiCastSlots", std::to_string(now));
    owner_.fireAddonEvent("UPDATE_MULTI_CAST_ACTIONBAR", {});
}

bool SpellHandler::carriesTotemCategory(uint32_t cat) const {
    // 0x007548f0 -> 0x007541f0: items carried whose own category is of the
    // category's type, their masks together covering its mask
    // (TotemCategory.dbc type 18, mask 19).
    auto* am = core::Application::getInstance().getAssetManager();
    auto cats = am ? am->loadDBCOptional("TotemCategory.dbc") : nullptr;
    const int32_t row = cats && cats->getFieldCount() > 19 ? cats->findRecordById(cat) : -1;
    if (row < 0) return false;
    const uint32_t type = cats->getUInt32(static_cast<uint32_t>(row), 18);
    uint32_t need = cats->getUInt32(static_cast<uint32_t>(row), 19);
    owner_.getInventory().forEachCarried([&](const ItemDef& d) {
        const auto* info = owner_.getItemInfo(d.itemId);
        if (!info || info->totemCategory == 0 || need == 0) return;
        const int32_t r = cats->findRecordById(info->totemCategory);
        if (r >= 0 && cats->getUInt32(static_cast<uint32_t>(r), 18) == type)
            need &= ~cats->getUInt32(static_cast<uint32_t>(r), 19);
    });
    return need == 0;
}

std::vector<uint32_t> SpellHandler::multiCastSpells(int element) const {
    if (element < 0 || element >= totem_bar::kElements) return {};
    const auto& cache = owner_.spellNameCacheRef();
    // In the order they were learned, as the client's list is walked
    // (0x00542030 appends each).
    std::vector<uint32_t> ids(knownSpells_.begin(), knownSpells_.end());
    std::sort(ids.begin(), ids.end(), [this](uint32_t a, uint32_t b) {
        const uint64_t oa = learnOrder(a), ob = learnOrder(b);
        return oa != ob ? oa < ob : a < b;
    });
    // 0x0053b540: the rank's number.
    const auto rankOf = [&](uint32_t id) -> uint32_t {
        const auto it = cache.find(id);
        if (it == cache.end()) return 0;
        uint32_t n = 0;
        for (char c : it->second.rank) {
            if (c >= '0' && c <= '9') n = n * 10 + static_cast<uint32_t>(c - '0');
        }
        return n;
    };
    const auto nameOf = [&](uint32_t id) -> std::string {
        const auto it = cache.find(id);
        return it != cache.end() ? it->second.name : std::string();
    };
    totem_bar::Lists lists;
    for (uint32_t id : ids) {
        const auto it = cache.find(id);
        if (it == cache.end()) continue;
        const auto& e = it->second;
        // 0x00542030: a spell the book takes (AttributesEx4 0x8000 clear)
        // that summons a totem (AttributesEx7 0x20).
        if ((e.attrEx4 & 0x8000u) != 0 || (e.attrEx7 & 0x20u) == 0) continue;
        totem_bar::Spell sp;
        sp.id = id;
        sp.name = e.name;
        sp.rank = rankOf(id);
        sp.categories[0] = e.totemCategories[0];
        sp.categories[1] = e.totemCategories[1];
        totem_bar::add(lists, sp, nameOf, rankOf);
    }
    return lists[static_cast<size_t>(element)];
}

const std::string& SpellHandler::getTotemCategoryName(uint32_t categoryId) {
    static const std::string kEmpty;
    if (!totemCategoryDbcLoaded_) {
        totemCategoryDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            // TBC/WotLK only - absent in Vanilla, where totem failures carry
            // item ids instead of category ids.
            auto dbc = am->loadDBC("TotemCategory.dbc");
            // ID(0) + Name locstring whose English text sits at field 1.
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    uint32_t id = dbc->getUInt32(i, 0);
                    std::string name = dbc->getString(i, 1);
                    if (id != 0 && !name.empty())
                        totemCategoryNames_[id] = std::move(name);
                }
                LOG_INFO("Loaded ", totemCategoryNames_.size(), " totem category names");
            }
        }
    }
    auto it = totemCategoryNames_.find(categoryId);
    return it != totemCategoryNames_.end() ? it->second : kEmpty;
}

uint32_t SpellHandler::tradeskillOpenerSkillLine(uint32_t spellId) {
    owner_.loadSpellNameCache();
    owner_.loadSkillLineDbc();
    owner_.loadSkillLineAbilityDbc();

    // SkillLine.dbc categories that hold crafting recipes
    static constexpr uint32_t CAT_SECONDARY  = 9;   // Cooking, First Aid, Fishing
    static constexpr uint32_t CAT_PROFESSION = 11;  // Alchemy, Blacksmithing, ...
    // What "this spell opens the trade skill window" is actually written as.
    static constexpr uint32_t SPELL_EFFECT_TRADE_SKILL = 47;

    // Silent until now, and this chain has four ways to answer no that look
    // identical from outside the client: the profession spell is cast, nothing
    // opens, nothing is said. It was reported that way for First Aid. The one
    // line it did have was at info, and the log a bug report arrives with is
    // warnings only - so the report came back with no line about it at all.
    //
    // Only for a spell that reached a profession skill line, which is a
    // handful of casts rather than every one.
    auto slIt = owner_.spellToSkillLineRef().find(spellId);
    if (slIt == owner_.spellToSkillLineRef().end()) return 0;
    const uint32_t skillLine = slIt->second;

    auto catIt = owner_.skillLineCategoriesRef().find(skillLine);
    if (catIt == owner_.skillLineCategoriesRef().end()) {
        LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                    ") is in skill line ", skillLine,
                    ", which SkillLine.dbc has no category for - not opening a window");
        return 0;
    }
    if (catIt->second != CAT_SECONDARY && catIt->second != CAT_PROFESSION) return 0;

    // Spell.dbc says which spells open this window: effect 47, on eighty-one of
    // them, and on nothing else. That is the answer rather than a sign of it.
    //
    // The heuristic below it - the opener is named after its skill line - was
    // what decided this before, and it is right for Cooking and wrong for
    // everything whose window is not named after its skill: Smelting opens
    // Mining, and Weaponsmith, Gnomish Engineer, Shadoweave Tailoring and the
    // rest of the specialisations open their parent's. Smelting was carried by
    // a hardcoded 2656 and the others were simply missing.
    //
    // The name test is kept as the second answer rather than replaced by the
    // first. A private server's Spell.dbc is edited, and a profession whose
    // opener has lost its effect there would otherwise stop opening - where
    // before this change it worked, because its name still matched.
    bool opensWindow = false;
    auto cacheIt = owner_.spellNameCacheRef().find(spellId);
    if (cacheIt != owner_.spellNameCacheRef().end()) {
        for (uint32_t effect : cacheIt->second.effectIds) {
            if (effect == SPELL_EFFECT_TRADE_SKILL) { opensWindow = true; break; }
        }
    }
    if (!opensWindow) {
        const std::string& spellName = owner_.getSpellName(spellId);
        auto nameIt = owner_.skillLineNamesRef().find(skillLine);
        opensWindow = !spellName.empty() &&
                      nameIt != owner_.skillLineNamesRef().end() &&
                      spellName == nameIt->second;
    }
    if (!opensWindow) {
        LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                    ") is in skill line ", skillLine,
                    " but has no trade-skill effect and is not named after the line - "
                    "casting it normally");
        return 0;
    }

    // Only open a window that will actually list something: require at least
    // one known recipe (creates an item or consumes reagents) in this line.
    // This keeps Fishing falling through to a normal bobber cast.
    for (uint32_t known : knownSpells_) {
        if (known == spellId) continue;
        auto kslIt = owner_.spellToSkillLineRef().find(known);
        if (kslIt == owner_.spellToSkillLineRef().end() || kslIt->second != skillLine) continue;
        auto cacheIt = owner_.spellNameCacheRef().find(known);
        if (cacheIt == owner_.spellNameCacheRef().end()) continue;
        const auto& entry = cacheIt->second;
        bool hasReagents = false;
        for (const auto& reagent : entry.reagents) {
            if (reagent.itemId != 0) { hasReagents = true; break; }
        }
        if (entry.createdItemId != 0 || hasReagents) return skillLine;
    }
    // An opener with nothing behind it. Fishing reaches here every cast and is
    // meant to; a profession reaching it means the recipes are missing, which
    // is not the same fault and cannot be told apart from outside.
    LOG_WARNING("Profession: spell ", spellId, " (", owner_.getSpellName(spellId),
                ") opens skill line ", skillLine,
                " but no known spell in that line creates an item or takes "
                "reagents - not opening an empty window");
    return 0;
}

// Trainer spell categorisation lives in InventoryHandler::categorizeTrainerSpells,
// which handleTrainerList calls and which reads InventoryHandler's own populated
// currentTrainerList_. A stale duplicate here read GameHandler's copy of that
// list - a copy nothing ever writes - so it always categorised an empty list;
// it had no caller and its output (GameHandler's trainerTabs_) no reader, the
// UI going through getTrainerTabs, which delegates to InventoryHandler. Removed
// with the dead GameHandler members it was the only user of, so no one later
// wires up the empty-copy version. See [[dead_duplicate_state]].

const int32_t* SpellHandler::getSpellEffectBasePoints(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.effectBasePoints : nullptr;
}

float SpellHandler::getSpellDuration(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.durationSec : 0.0f;
}

const std::string& SpellHandler::getSpellName(uint32_t spellId) const {
    // Lazy-load Spell.dbc so callers don't need to know about initialization order.
    // Every other DBC-backed getter (getSpellDescription, getSpellSchoolMask, etc.)
    // already does this; these two were missed.
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.name : SPELL_EMPTY_STRING;
}

const std::string& SpellHandler::getSpellRank(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.rank : SPELL_EMPTY_STRING;
}

const std::string& SpellHandler::getSpellDescription(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.description : SPELL_EMPTY_STRING;
}

std::string SpellHandler::getEnchantName(uint32_t enchantId) const {
    if (enchantId == 0) return {};
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return {};
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded()) return {};
    const auto* sieL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
    const uint32_t nameField = pipeline::detectEnchantmentNameField(dbc.get(), sieL);
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        if (dbc->getUInt32(i, 0) == enchantId) {
            return dbc->getString(i, nameField);
        }
    }
    return {};
}

bool SpellHandler::enchantSoulbinds(uint32_t enchantId) const {
    if (enchantId == 0) return false;
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return false;
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded()) return false;
    const auto* sieL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
    // Flags straight after ItemVisual (the client's +0x40 after +0x3c).
    const uint32_t visualField = pipeline::detectEnchantmentItemVisualField(dbc.get(), sieL);
    if (visualField == 0 || visualField + 1 >= dbc->getFieldCount()) return false;
    const int32_t row = dbc->findRecordById(enchantId);
    return row >= 0 && (dbc->getUInt32(static_cast<uint32_t>(row), visualField + 1) & 1u) != 0;
}

uint32_t SpellHandler::getEnchantGemItem(uint32_t enchantId) const {
    if (enchantId == 0) return 0;
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return 0;
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded()) return 0;
    const auto* sieL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment") : nullptr;
    const uint32_t gemField = pipeline::detectEnchantmentGemItemField(dbc.get(), sieL);
    if (gemField == 0) return 0;
    const int32_t row = dbc->findRecordById(enchantId);
    if (row < 0) return 0;
    return dbc->getUInt32(static_cast<uint32_t>(row), gemField);
}

uint8_t SpellHandler::getSpellDispelType(uint32_t spellId) const {
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.dispelType : 0;
}

void SpellHandler::handleSpellUpdateChainTargets(network::Packet& packet) {
    SpellUpdateChainTargetsData data;
    if (!SpellUpdateChainTargetsParser::parse(packet, data)) {
        packet.skipAll();
        return;
    }
    const uint64_t casterGuid = data.casterGuid;
    const uint32_t spellId = data.spellId;
    const std::vector<uint64_t>& targets = data.targets;
    auto entity = owner_.getEntityManager().getEntity(casterGuid);
    if (!entity || !entity->isUnit()) return;
    // 0x00741210: a channelled spell's (AttributesEx 0x4) channel object
    // becomes the first target where it is another.
    const uint16_t channelField = fieldIndex(UF::UNIT_FIELD_CHANNEL_OBJECT);
    uint64_t movedChannelObject = 0;
    if (!targets.empty() && targets[0] != 0 && channelField != 0xFFFF) {
        const uint64_t channelObject = static_cast<uint64_t>(entity->getField(channelField)) |
                                       (static_cast<uint64_t>(entity->getField(static_cast<uint16_t>(channelField + 1)))
                                        << 32);
        loadSpellNameCache();
        auto it = owner_.spellNameCacheRef().find(spellId);
        if (channelObject != targets[0] && it != owner_.spellNameCacheRef().end() && (it->second.attrEx & 0x4u)) {
            entity->setField(channelField, static_cast<uint32_t>(targets[0]));
            entity->setField(static_cast<uint16_t>(channelField + 1), static_cast<uint32_t>(targets[0] >> 32));
            movedChannelObject = targets[0];
        }
    }
    // Then the unit's hits (0x00724f50) and the spell's effects on it again
    // (0x0073eb50).
    if (auto* renderer = owner_.services().renderer) {
        if (auto* svs = renderer->getSpellVisualSystem()) svs->updateChainTargets(casterGuid, spellId, targets, movedChannelObject);
    }
}

bool SpellHandler::isSpellInterruptible(uint32_t spellId) const {
    if (spellId == 0) return true;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return true;
    return (it->second.attrEx & 0x00000010u) == 0;
}

namespace {
cast_interrupt::SpellFields castInterruptFields(const GameHandler::SpellNameEntry& e) {
    cast_interrupt::SpellFields f;
    f.attrEx7 = e.attrEx7;
    for (int i = 0; i < 3; ++i) {
        f.effect[i] = e.effectIds[i];
        f.auraName[i] = e.effectAuraIds[i];
        f.miscValue[i] = e.effectMiscValues[i];
    }
    f.preventionType = e.preventionType;
    f.schoolMask = e.schoolMask;
    return f;
}
}  // namespace

const cast_interrupt::Masks& SpellHandler::interruptMasks() const {
    // 0x0053ca70: every spell the player knows, by its effects and
    // AttributesEx7, into the four masks.
    if (interruptMasksDirty_) {
        loadSpellNameCache();
        const auto& cache = owner_.spellNameCacheRef();
        if (!cache.empty()) {
            cast_interrupt::Masks m;
            for (uint32_t id : knownSpells_) {
                const auto it = cache.find(id);
                if (it != cache.end()) cast_interrupt::addKnownSpell(m, castInterruptFields(it->second));
            }
            interruptMasks_ = m;
            interruptMasksDirty_ = false;
        }
    }
    return interruptMasks_;
}

bool SpellHandler::castLockWatched(uint64_t guid, bool arenaToo) const {
    if (guid == 0) return false;
    if (guid == owner_.getTargetGuid() || guid == owner_.getFocusGuid()) return true;
    if (!arenaToo) return false;
    // 0x006cf670: the five arena opponents (0x00be9f48).
    for (size_t i = 0; i < arena::Roster::kSlots; ++i)
        if (owner_.arenaRoster().opponent(i) == guid) return true;
    return false;
}

uint32_t SpellHandler::unitCastOrChannelSpell(uint64_t guid) const {
    if (guid == owner_.getPlayerGuid()) return casting_ ? currentCastSpellId_ : 0;
    const auto* s = getUnitCastState(guid);
    return s ? s->spellId : 0;
}

std::optional<cast_interrupt::Outcome> SpellHandler::evaluateCastLock(uint64_t guid, uint32_t spellId) {
    // 0x007262e0 on the unit; it is called only for a spell Spell.dbc has.
    loadSpellNameCache();
    const auto& cache = owner_.spellNameCacheRef();
    const auto spell = cache.find(spellId);
    if (spellId == 0 || spell == cache.end()) return std::nullopt;
    auto& lock = castLocks_[guid];
    cast_interrupt::Caster caster;
    const auto entity = owner_.getEntityManager().getEntity(guid);
    caster.isPlayer = entity && entity->getType() == ObjectType::PLAYER;
    caster.schoolImmunity = lock.schoolImmunity;
    caster.mechanicImmunity = lock.mechanicImmunity;
    const auto* auras = guid == owner_.getPlayerGuid() ? &playerAuras_ : getUnitAuras(guid);
    if (auras) {
        for (const auto& a : *auras) {
            if (a.spellId == 0) continue;
            const auto as = cache.find(a.spellId);
            if (as == cache.end()) continue;
            caster.auras.push_back({castInterruptFields(as->second), static_cast<uint8_t>(a.flags & 7u)});
        }
    }
    const bool havePlayer = owner_.getEntityManager().getEntity(owner_.getPlayerGuid()) != nullptr;
    const auto outcome =
        cast_interrupt::evaluate(interruptMasks(), havePlayer, castInterruptFields(spell->second), caster);
    lock.lock = outcome.lock;
    return outcome;
}

bool SpellHandler::castNotInterruptible(uint64_t guid) const {
    if (!isActiveExpansion("wotlk")) {
        // Before 3.3.5 this client has only the spell's own word for it.
        const uint32_t spellId = unitCastOrChannelSpell(guid);
        return spellId != 0 && !isSpellInterruptible(spellId);
    }
    // 0x0071ab20: the unit's bit, while the player knows an interrupt.
    const auto it = castLocks_.find(guid);
    if (it == castLocks_.end()) return false;
    const auto entity = owner_.getEntityManager().getEntity(guid);
    const bool casterIsPlayer = entity && entity->getType() == ObjectType::PLAYER;
    return cast_interrupt::notInterruptible(it->second.lock, interruptMasks(), casterIsPlayer);
}

void SpellHandler::reevaluateTargetCastLock(uint64_t guid) {
    // 0x00524bf0: a unit made the target has its cast (+0xa6c), else its
    // channel (+0xa80), judged (0x007262e0); the bar is redrawn from it.
    if (!isActiveExpansion("wotlk") || guid == 0) return;
    if (!std::dynamic_pointer_cast<Unit>(owner_.getEntityManager().getEntity(guid))) return;
    if (const uint32_t spellId = unitCastOrChannelSpell(guid)) (void)evaluateCastLock(guid, spellId);
}

void SpellHandler::reevaluateCastLockAfterAuras(uint64_t guid, bool aurasChanged) {
    // 0x0072f5d0, after the slots: an arena opponent always, the target or
    // focus when an aura came or went. A cast (else a channel) a silence
    // prevents (PreventionType 1) is judged again (0x007262e0); where the
    // answer differs from what the cast reported (0x0071ab20), the bar is
    // redrawn and 0x14e + answer raised through 0x0060bf10 -
    // UNIT_SPELLCAST_INTERRUPTIBLE or _NOT_INTERRUPTIBLE - before UNIT_AURA.
    if (!isActiveExpansion("wotlk") || guid == 0) return;
    bool arena = false;
    for (size_t i = 0; i < arena::Roster::kSlots; ++i)
        if (owner_.arenaRoster().opponent(i) == guid) arena = true;
    if (!arena && !(aurasChanged && castLockWatched(guid, false))) return;
    const uint32_t spellId = unitCastOrChannelSpell(guid);
    if (spellId == 0) return;
    loadSpellNameCache();
    const auto spell = owner_.spellNameCacheRef().find(spellId);
    if (spell == owner_.spellNameCacheRef().end() || spell->second.preventionType != 1) return;
    const bool before = castNotInterruptible(guid);
    const auto outcome = evaluateCastLock(guid, spellId);
    if (!outcome || outcome->result == before) return;
    for (const auto& unitId : owner_.unitTokensForGuid(guid))
        owner_.fireAddonEvent(outcome->result ? "UNIT_SPELLCAST_NOT_INTERRUPTIBLE" : "UNIT_SPELLCAST_INTERRUPTIBLE",
                              {unitId});
}

bool SpellHandler::isSpellPassive(uint32_t spellId) const {
    if (spellId == 0) return false;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    return (it->second.attr & 0x00000040u) != 0;   // SPELL_ATTR0_PASSIVE
}

uint32_t SpellHandler::getSpellSchoolMask(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.schoolMask : 0;
}

uint32_t SpellHandler::getSpellTargetFlags(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.targetFlags : 0;
}

uint32_t SpellHandler::getSpellTargetAuraState(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.targetAuraState : 0;
}

uint32_t SpellHandler::resolveHighestKnownRank(uint32_t spellId) const {
    if (spellId == 0 || knownSpells_.count(spellId) > 0) return spellId;

    loadSpellNameCache();
    const auto& cache = owner_.spellNameCacheRef();

    // Adapt the spell name cache to the pure resolver in spell_classification.hpp.
    thread_local spellclass::SpellRankInfo scratch;
    auto lookup = [&cache](uint32_t id) -> const spellclass::SpellRankInfo* {
        auto it = cache.find(id);
        if (it == cache.end()) return nullptr;
        scratch.name = it->second.name;
        scratch.rank = it->second.rank;
        return &scratch;
    };

    const uint32_t best = spellclass::resolveHighestKnownRank(spellId, knownSpells_, lookup);
    if (best != spellId) {
        LOG_INFO("Superseded rank: casting ", best, " instead of ", spellId);
    }
    return best;
}

float SpellHandler::getSpellMaxRange(uint32_t spellId) const {
    if (spellId == 0) return -1.0f;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.maxRange : -1.0f;
}

bool SpellHandler::isSpellKnownToClient(uint32_t spellId) const {
    if (spellId == 0) return false;
    loadSpellNameCache();
    return owner_.spellNameCacheRef().count(spellId) != 0;
}

uint32_t SpellHandler::getSpellImplicitTargetA(uint32_t spellId) const {
    if (spellId == 0) return 0;
    loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    return (it != owner_.spellNameCacheRef().end()) ? it->second.implicitTargetA : 0;
}

const std::string& SpellHandler::getSkillLineVerb(uint32_t skillLineId) const {
    owner_.loadSkillLineDbc();
    const auto it = skillLineVerbs_.find(skillLineId);
    return it != skillLineVerbs_.end() ? it->second : SPELL_EMPTY_STRING;
}

const std::string& SpellHandler::getSkillLineName(uint32_t skillLineId) const {
    // By skill line id, which is what every caller holds: the trade skill
    // window's own line and a trainer service's required skill. Reading the id
    // as a spell and following SkillLineAbility gave a real name for the wrong
    // skill - Tailoring is line 197, spell 197 is a Two-Handed Axes rank, so
    // the tailoring window was titled "Two-Handed Axes".
    owner_.loadSkillLineDbc();
    auto nameIt = owner_.skillLineNamesRef().find(skillLineId);
    return (nameIt != owner_.skillLineNamesRef().end()) ? nameIt->second : SPELL_EMPTY_STRING;
}

// ============================================================
// Skill DBC methods (moved from GameHandler)
// ============================================================

void SpellHandler::loadSkillLineDbc() {
    if (owner_.skillLineDbcLoadedRef()) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    owner_.skillLineDbcLoadedRef() = true;

    auto dbc = am->loadDBC("SkillLine.dbc");
    if (!dbc || !dbc->isLoaded()) {
        LOG_WARNING("GameHandler: Could not load SkillLine.dbc");
        return;
    }

    const auto* slL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("SkillLine") : nullptr;
    const uint32_t slIdField   = slL ? (*slL)["ID"]       : 0;
    const uint32_t slCatField  = slL ? (*slL)["Category"] : 1;
    const uint32_t slNameField = slL ? (*slL)["Name"]     : 3;
    // The icon column moved between expansions with the locale block in front
    // of it: 37 where there is a description and an alternate verb, 21 in the
    // vanilla-era file that has neither. Both were read off the files rather
    // than assumed, and the default is only reached with no layout at all.
    const uint32_t slIconField = slL ? (*slL)["SpellIcon"] : 37;
    // The description moves with the same locale block: 20 where the file
    // carries seventeen name columns, 12 where it carries nine. Read off the
    // files rather than assumed, like the icon beside it.
    const uint32_t slDescField = slL ? (*slL)["Description"] : 20;
    const uint32_t slLinkField = slL ? slL->tryField("CanLink") : 0xFFFFFFFFu;
    const uint32_t fieldCount  = dbc->getFieldCount();
    for (uint32_t i = 0; i < dbc->getRecordCount(); i++) {
        uint32_t id = dbc->getUInt32(i, slIdField);
        uint32_t category = dbc->getUInt32(i, slCatField);
        std::string name = dbc->getString(i, slNameField);
        if (id > 0 && !name.empty()) {
            owner_.skillLineNamesRef()[id] = name;
            owner_.skillLineCategoriesRef()[id] = category;
            // Guarded on the count, because a layout naming a column this file
            // does not have would otherwise read past the end of the row and
            // give every tab the same nonsense icon rather than none.
            if (slIconField < fieldCount) {
                if (uint32_t icon = dbc->getUInt32(i, slIconField); icon > 0) {
                    owner_.skillLineIconsRef()[id] = icon;
                }
            }
            // Behind the icon, a localised string as the name is, in the files
            // that have one.
            if (slIconField + 17 < fieldCount) {
                std::string verb = dbc->getString(i, slIconField + 1);
                if (!verb.empty()) skillLineVerbs_[id] = std::move(verb);
            }
            if (slLinkField < fieldCount && dbc->getUInt32(i, slLinkField) != 0) linkableSkillLines_.insert(id);
            if (slDescField < fieldCount) {
                std::string desc = dbc->getString(i, slDescField);
                if (!desc.empty()) owner_.skillLineDescriptionsRef()[id] = std::move(desc);
            }
        }
    }
    LOG_INFO("GameHandler: Loaded ", owner_.skillLineNamesRef().size(), " skill line names");

    // The eight headings the skills tab groups under, read from the file that
    // names them rather than written out here - and with the order the file
    // itself gives, which is the order the original tab draws them in:
    // Attributes, Class Skills, Professions, Secondary Skills, Weapon Skills,
    // Armor Proficiencies, Languages, Not Displayed.
    auto catDbc = am->loadDBC("SkillLineCategory.dbc");
    if (!catDbc || !catDbc->isLoaded()) {
        LOG_WARNING("GameHandler: Could not load SkillLineCategory.dbc");
        return;
    }
    // Nineteen fields: the id, seventeen locale columns, and the sort index
    // last. Taken from the end rather than by number so a shorter localised
    // build still finds it.
    const uint32_t catFields = catDbc->getFieldCount();
    for (uint32_t i = 0; i < catDbc->getRecordCount(); i++) {
        const uint32_t id = catDbc->getUInt32(i, 0);
        if (id == 0) continue;
        std::string name = catDbc->getString(i, 1);
        if (!name.empty()) owner_.skillCategoryNamesRef()[id] = std::move(name);
        if (catFields >= 2) {
            owner_.skillCategorySortRef()[id] = catDbc->getUInt32(i, catFields - 1);
        }
    }
    LOG_INFO("GameHandler: Loaded ", owner_.skillCategoryNamesRef().size(),
             " skill categories");
}

void SpellHandler::extractSkillFields(const FlatFieldMap& fields) {
    loadSkillLineDbc();

    const uint16_t PLAYER_SKILL_INFO_START = fieldIndex(UF::PLAYER_SKILL_INFO_START);
    static constexpr int MAX_SKILL_SLOTS = 128;

    std::unordered_map<uint32_t, PlayerSkill> newSkills;
    std::vector<uint32_t> slotOrder;  // the skills as their slots hold them

    for (int slot = 0; slot < MAX_SKILL_SLOTS; slot++) {
        uint16_t baseField = PLAYER_SKILL_INFO_START + slot * 3;

        auto idIt = fields.find(baseField);
        if (idIt == fields.end()) continue;

        uint32_t raw0 = idIt->second;
        uint16_t skillId = raw0 & 0xFFFF;
        if (skillId == 0) continue;

        auto valIt = fields.find(baseField + 1);
        if (valIt == fields.end()) continue;

        uint32_t raw1 = valIt->second;
        uint16_t value = raw1 & 0xFFFF;
        uint16_t maxValue = (raw1 >> 16) & 0xFFFF;

        uint16_t bonusTemp = 0;
        uint16_t bonusPerm = 0;
        auto bonusIt = fields.find(static_cast<uint16_t>(baseField + 2));
        if (bonusIt != fields.end()) {
            bonusTemp = bonusIt->second & 0xFFFF;
            bonusPerm = (bonusIt->second >> 16) & 0xFFFF;
        }

        PlayerSkill skill;
        skill.skillId = skillId;
        skill.value = value;
        skill.maxValue = maxValue;
        skill.bonusTemp = bonusTemp;
        skill.bonusPerm = bonusPerm;
        skill.step = static_cast<uint16_t>(raw0 >> 16);
        if (newSkills.find(skillId) == newSkills.end()) slotOrder.push_back(skillId);
        newSkills[skillId] = skill;
    }

    // Each skill's four halves after its id are watched one by one
    // (0x006e5180, two bytes each from +0x7a4 + 12 * slot), in slot order,
    // each running when its half moved, a skill gained or lost included:
    //  - the value, 0x006da4a0: UNIT_ATTACK, UNIT_DEFENSE and
    //    UNIT_RANGED_ATTACK_POWER for the player (0x006cef40) - a weapon skill
    //    or Defense rising redraws the character sheet's numbers - the skill
    //    list made again (0x005cd9b0: SKILL_LINES_CHANGED), the line in chat,
    //    the trainer's services (0x00596b00), then the trade skill rows (0x005dd5a0(0): TRADE_SKILL_UPDATE with a
    //    crafting window open, T446) and MERCHANT_UPDATE while a merchant is
    //    open (0x005840c0), whose red rows hang on the skills;
    //  - the most and the permanent bonus, 0x006cddb0: the trainer's services
    //    (0x00596b00), the trade skill rows, then the list;
    //  - the temporary bonus (what gear and buffs add to a weapon skill or
    //    Defense), 0x006d1bc0: the same three unit events, then the list.
    // They run once the new values are stored (V876 (b)): GetSkillLineInfo
    // inside SKILL_LINES_CHANGED answers the new rank. The first read is the
    // player arriving, not learning: the list is made once and nothing else.
    const bool firstRead = owner_.playerSkillsRef().empty();
    std::vector<std::function<void()>> watched;
    if (!firstRead) {
        const PlayerSkill none{};
        const auto unitEvents = [this]() {
            owner_.fireAddonEvent("UNIT_ATTACK", {"player"});
            owner_.fireAddonEvent("UNIT_DEFENSE", {"player"});
            owner_.fireAddonEvent("UNIT_RANGED_ATTACK_POWER", {"player"});
        };
        const auto list = [this]() { owner_.fireAddonEvent("SKILL_LINES_CHANGED", {}); };
        // 0x006da4a0's line: a skill newly held (from nothing) is
        // ERR_SKILL_GAINED_S with its name, one raised ERR_SKILL_UP_SI with
        // its name and new value - CHAT_MSG_SKILL lines (chat type 26). Only
        // for a skill the race and class have a SkillRaceClassInfo row for
        // whose flags lack 0x402 (the hidden ones); none for one going down.
        const auto announce = [this](uint32_t skillId, uint32_t was, uint32_t now) {
            if (now == 0 || now == was || !owner_.skillChangeAnnounced(skillId)) return;
            if (was != 0 && now < was) return;
            const std::string& name = owner_.getSkillName(skillId);
            const std::string skillName = name.empty() ? ("Skill #" + std::to_string(skillId)) : name;
            if (was == 0) {
                owner_.addLocalChatLine(ChatType::SKILL,
                    interfaceFormat("ERR_SKILL_GAINED_S", "You have gained the %s skill.", {skillName}));
            } else {
                const std::string format =
                    interfaceString("ERR_SKILL_UP_SI", "Your skill in %s has increased to %d.");
                owner_.addLocalChatLine(ChatType::SKILL, formatSkillRankUp(format, skillName, now));
            }
        };
        const auto watch = [&](uint32_t skillId, const PlayerSkill& was, const PlayerSkill& now) {
            if (now.value != was.value) {
                const uint32_t from = was.value, to = now.value;
                watched.push_back([this, unitEvents, list, announce, skillId, from, to]() {
                    unitEvents();
                    list();
                    announce(skillId, from, to);
                    owner_.trainerServicesChanged();  // 0x00596b00
                    tradeSkillsChanged();
                    if (owner_.isVendorWindowOpen()) owner_.fireAddonEvent("MERCHANT_UPDATE", {});
                });
            }
            // 0x006cddb0: 0x00596b00, 0x005dd5a0(0), 0x005cd9b0.
            const auto most = [this, list]() {
                owner_.trainerServicesChanged();
                tradeSkillsChanged();
                list();
            };
            if (now.maxValue != was.maxValue) watched.push_back(most);
            if (now.bonusTemp != was.bonusTemp) watched.push_back([unitEvents, list]() { unitEvents(); list(); });
            if (now.bonusPerm != was.bonusPerm) watched.push_back(most);
        };
        for (const uint32_t skillId : slotOrder) {
            const auto oldIt = owner_.playerSkillsRef().find(skillId);
            watch(skillId, oldIt != owner_.playerSkillsRef().end() ? oldIt->second : none, newSkills.at(skillId));
        }
        for (const auto& [skillId, skill] : owner_.playerSkillsRef())
            if (newSkills.find(skillId) == newSkills.end()) watch(skillId, skill, none);
    }
    const bool arrived = firstRead && !newSkills.empty();
    owner_.playerSkillsRef() = std::move(newSkills);
    if (arrived) owner_.fireAddonEvent("SKILL_LINES_CHANGED", {});
    for (const auto& run : watched) run();
}

void SpellHandler::extractExploredZoneFields(const FlatFieldMap& fields) {
    const size_t zoneCount = owner_.getPacketParsers()
        ? static_cast<size_t>(owner_.getPacketParsers()->exploredZonesCount())
        : GameHandler::PLAYER_EXPLORED_ZONES_COUNT;

    if (owner_.playerExploredZonesRef().size() != GameHandler::PLAYER_EXPLORED_ZONES_COUNT) {
        owner_.playerExploredZonesRef().assign(GameHandler::PLAYER_EXPLORED_ZONES_COUNT, 0u);
    }

    bool foundAny = false;
    for (size_t i = 0; i < zoneCount; i++) {
        const uint16_t fieldIdx = static_cast<uint16_t>(fieldIndex(UF::PLAYER_EXPLORED_ZONES_START) + i);
        auto it = fields.find(fieldIdx);
        if (it == fields.end()) continue;
        owner_.playerExploredZonesRef()[i] = it->second;
        foundAny = true;
    }
    for (size_t i = zoneCount; i < GameHandler::PLAYER_EXPLORED_ZONES_COUNT; i++) {
        owner_.playerExploredZonesRef()[i] = 0u;
    }

    if (foundAny) {
        owner_.hasPlayerExploredZonesRef() = true;
    }
}

// ============================================================
// Moved opcode handlers (from GameHandler::registerOpcodeHandlers)
// ============================================================

void SpellHandler::handleCastResult(network::Packet& packet) {
    uint32_t castResultSpellId = 0;
    uint8_t  castResult        = 0;
    uint32_t castResultMiscArg = 0;
    uint32_t castResultMiscArg2 = 0;
    if (owner_.getPacketParsers()->parseCastResult(packet, castResultSpellId, castResult,
                                                   castResultMiscArg, castResultMiscArg2)) {
        LOG_DEBUG("SMSG_CAST_RESULT: spellId=", castResultSpellId, " result=", static_cast<int>(castResult));
        if (castResult != 0) {
            if (spellclass::isFishingCast(castResultSpellId)) {
                const auto& movement = owner_.movementInfoRef();
                LOG_WARNING("Fishing cast failed: spell=", castResultSpellId,
                            " result=", static_cast<int>(castResult),
                            " pos=(", movement.x, ",", movement.y, ",", movement.z, ")",
                            " facing=", movement.orientation,
                            " selectedTarget=0x", std::hex, owner_.getTargetGuid(), std::dec);
            }
            int playerPowerType = -1;
            if (auto pe = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
                if (auto pu = std::dynamic_pointer_cast<Unit>(pe))
                    playerPowerType = static_cast<int>(pu->getPowerType());
            }
            // Totem failures name tool item ids; request their info so a retry
            // of the craft can show the tool's name even if it wasn't cached.
            if (castResult == kCastResultTotems) {
                if (castResultMiscArg != 0) owner_.ensureItemInfo(castResultMiscArg);
                if (castResultMiscArg2 != 0) owner_.ensureItemInfo(castResultMiscArg2);
            }
            std::string errMsg = castFailureMessage(owner_, castResultSpellId,
                                                     castResult, playerPowerType,
                                                     castResultMiscArg, castResultMiscArg2);
            showPlayerCastFailure(castResultSpellId, castResult, errMsg);
            raiseCastEnd(owner_.getPlayerGuid(), 0, castResultSpellId, castResult);
            if (casting_) return;
            craftQueueSpellId_ = 0;
            craftQueueRemaining_ = 0;
            if (owner_.spellCastFailedCallbackRef()) owner_.spellCastFailedCallbackRef()(castResultSpellId);
            // The second of the two chat writes. See handleCastFailed.
        }
    }
}

void SpellHandler::handleSpellFailedOther(network::Packet& packet) {
    // A whole guid on classic, packed on TBC and WotLK.
    const bool tbcLike2 = isPreWotlk();
    uint64_t failOtherGuid = isClassicLikeExpansion()
        ? (packet.hasRemaining(8) ? packet.readUInt64() : 0)
        : packet.readPackedGuid();
    // 0x00806ad0: castCount, spellId, result - the caster's cast of that count
    // ends, whoever the caster (0x007fecc0). TBC's has no count and its
    // result may be missing.
    if (failOtherGuid != 0 && packet.hasRemaining(tbcLike2 ? 4 : 5)) {
        const uint8_t castCount = tbcLike2 ? 0 : packet.readUInt8();
        const uint32_t spellId = packet.readUInt32();
        const uint8_t result = packet.hasRemaining(1) ? packet.readUInt8() : 0;
        if (!tbcLike2) {
            owner_.castVisualEnded(failOtherGuid, castCount, spellId);
            castEnded(failOtherGuid, castCount, spellId);
            dropHeldMissile(failOtherGuid, castCount);
        }
        raiseCastEnd(failOtherGuid, castCount, spellId, result);
        if (!tbcLike2 && failOtherGuid == owner_.getPlayerGuid()) pendingCastEnded(castCount);
    }
    packet.skipAll();
}

void SpellHandler::handleClearCooldown(network::Packet& packet) {
    if (packet.hasRemaining(4)) {
        uint32_t spellId = packet.readUInt32();
        // 0x00804010: the entries for it go (0x00802970) - the pet's, else
        // the player's. Clearing one is a change like any other, so the
        // display leg closes it too; stopping at 0x0053bac0 left the swirl of
        // a cooldown the realm cleared drawn until something else refreshed.
        const uint64_t guid = packet.hasRemaining(8) ? packet.readUInt64() : 0;
        const bool forPet = guid != 0 && guid == owner_.getPetGuid();
        (forPet ? petHistory_ : playerHistory_).event(spellId, historyNowMs(), true);
        cooldownHistoryChanged(forPet, true);
    }
}

void SpellHandler::handleModifyCooldown(network::Packet& packet) {
    // uint32 spellId, uint64 playerGuid, int32 cooldownMod - the guid was not
    // read, so the change in milliseconds came from its low half and the
    // cooldown moved by whatever that happened to be.
    if (packet.hasRemaining(16)) {
        uint32_t spellId = packet.readUInt32();
        const uint64_t guid = packet.readUInt64();
        int32_t  diffMs  = static_cast<int32_t>(packet.readUInt32());
        // 0x00804010: the starts move (0x00802a10) - the pet's, else the
        // player's - and 0x00802bf0 closes the same way as every other write,
        // with the pet's bar or the bags'.
        const bool forPet = guid != 0 && guid == owner_.getPetGuid();
        (forPet ? petHistory_ : playerHistory_).modify(spellId, diffMs);
        cooldownHistoryChanged(forPet, true);
    }
}

void SpellHandler::handlePlaySpellVisual(network::Packet& packet) {
    if (!packet.hasRemaining(12)) return;
    uint64_t casterGuid = packet.readUInt64();
    uint32_t kitId      = packet.readUInt32();
    if (kitId == 0) return;
    auto* renderer = owner_.services().renderer;
    if (!renderer) return;
    glm::vec3 spawnPos;
    if (casterGuid == owner_.getPlayerGuid()) {
        spawnPos = renderer->getCharacterPosition();
    } else {
        auto entity = owner_.getEntityManager().getEntity(casterGuid);
        if (!entity) return;
        glm::vec3 canonical(entity->getX(), entity->getY(), entity->getZ());
        spawnPos = core::coords::canonicalToRender(canonical);
    }
    // The packet names a SpellVisualKit, played on the unit as type 0
    // (0x00800610) - the ask that holds the unit's cast loop off while the
    // kit's animation plays, and hangs no weapon effects.
    if (auto* sv = renderer->getSpellVisualSystem())
        sv->playKit(kitId, rendering::spell_kit::KitType::Visual, spawnPos,
                    owner_.resolveUnitRenderInstance(casterGuid));
}

void SpellHandler::handleSpellModifier(network::Packet& packet, bool isFlat) {
    auto& modMap = isFlat ? owner_.spellFlatModsRef() : owner_.spellPctModsRef();
    while (packet.hasRemaining(6)) {
        uint8_t groupIndex = packet.readUInt8();
        uint8_t modOpRaw   = packet.readUInt8();
        int32_t value      = static_cast<int32_t>(packet.readUInt32());
        // The group is a SpellFamilyFlags bit, 0 to 95 (0x007fdc60).
        if (groupIndex >= spell_mods::kFamilyFlagBits || modOpRaw >= GameHandler::SPELL_MOD_OP_COUNT) continue;
        GameHandler::SpellModKey key{ .op = static_cast<GameHandler::SpellModOp>(modOpRaw), .group = groupIndex };
        modMap[key] = value;
    }
    packet.skipAll();
}

void SpellHandler::handleSpellDelayed(network::Packet& packet) {
    // A whole guid on classic, packed on TBC and WotLK.
    const bool spellDelayFullGuid = isClassicLikeExpansion();
    if (!packet.hasRemaining(spellDelayFullGuid ? 8u : 1u) ) return;
    uint64_t caster = spellDelayFullGuid
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(4)) return;
    uint32_t delayMs = packet.readUInt32();
    // 0x00801b80: the delay moves the cast the unit has (+0xa6c) - nothing
    // without one, or for a spell the gate hides - and raises
    // UNIT_SPELLCAST_DELAYED (unit, name, rank, cast count) for each token.
    const bool isPlayer = caster == owner_.getPlayerGuid();
    uint32_t castSpell = 0;
    auto other = unitCastStates_.end();
    if (isPlayer) {
        if (casting_ && !castIsChannel_) castSpell = currentCastSpellId_;
    } else {
        other = unitCastStates_.find(caster);
        if (other != unitCastStates_.end() && other->second.casting && !other->second.isChannel)
            castSpell = other->second.spellId;
    }
    if (castSpell == 0 || !castEventShownFor(castSpell, isPlayer, false)) return;
    const auto* shownCast = shownCasts_.of(caster);
    const uint8_t castCount = shownCast ? shownCast->count : 0;
    const float delaySec = delayMs / 1000.0f;
    if (isPlayer) {
        castTimeRemaining_ += delaySec;
        castTimeTotal_     += delaySec;
    } else {
        other->second.timeRemaining += delaySec;
        other->second.timeTotal     += delaySec;
    }
    // The cast bar redraws itself from this: it is already on screen and its
    // end moved, so without the event it counts down to the wrong moment.
    for (const auto& unitId : owner_.unitTokensForGuid(caster))
        owner_.fireAddonEvent("UNIT_SPELLCAST_DELAYED", spellcastArgs(unitId, castSpell, castCount));
}

bool SpellHandler::castEventShownFor(uint32_t spellId, bool casterIsPlayer, bool channel) {
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return false;
    const auto& e = it->second;
    return castEventShown(e.attr, e.attrEx3, e.attrEx4, casterIsPlayer, channel);
}

/// A channel's events carry the spell's name and rank and a 0 where a cast's
/// carry its count (0x00801c90 and 0x00801db0 pass 0 to 0x0060bf60).
std::vector<std::string> SpellHandler::channelEventArgs(const std::string& unitId,
                                                        uint32_t spellId) const {
    return {unitId, owner_.getSpellName(spellId), owner_.getSpellRank(spellId), "0"};
}

// ============================================================
// Extracted opcode handlers (from registerOpcodeHandlers)
// ============================================================

void SpellHandler::handleSpellLogMiss(network::Packet& packet) {
    // All expansions: uint32 spellId first.
    // WotLK/Classic: spellId(4) + packed_guid caster + uint8 unk + uint32 count
    //                 + count × (packed_guid victim + uint8 missInfo)
    // TBC:            spellId(4) + uint64 caster + uint8 unk + uint32 count
    //                 + count × (uint64 victim + uint8 missInfo)
    // All expansions append uint32 reflectSpellId + uint8 reflectResult when
    // missInfo==REFLECT (11).
    if (isActiveExpansion("wotlk")) {
        // 0x006d3090: full guids and no reflect tail; a miss under the debug
        // byte carries two floats and is not logged.
        SpellLogMissData d;
        if (!SpellLogMissParser::parse(packet, d)) {
            packet.skipAll();
            return;
        }
        if (d.debug) return;
        const bool raisesCombat = unit_combat::spellRaises(owner_.getSpellAttributes(d.spellId));
        for (const auto& miss : d.misses) {
            // UNIT_COMBAT for the victim (0x006d3090 -> 0x00513410): the miss
            // reason's word, no amount, physical school.
            if (raisesCombat)
                owner_.fireUnitCombat(miss.victimGuid, unit_combat::missAction(miss.missInfo), 0,
                                      unit_combat::kPhysicalSchoolMask, 0);
            // A damage shield's miss (0x00751b80 with that flag): this packet
            // is what a shield that failed to strike sends.
            owner_.combatLogFeed().spellMissed(d.casterGuid, miss.victimGuid, d.spellId, miss.missInfo, true, false);
            if (raisesCombat && owner_.combatTextOurs(d.casterGuid, miss.victimGuid))
                owner_.addCombatText(combatTextTypeFromSpellMissInfo(miss.missInfo), 0, d.spellId,
                                     d.casterGuid == owner_.getPlayerGuid(), 0, d.casterGuid, miss.victimGuid);
        }
        return;
    }
    // spellId(4) + uint64 caster + uint8 unk + uint32 count
    //   + count × (uint64 victim + uint8 missInfo), guids whole in every
    // expansion (AzerothCore's WorldObject::SendSpellMiss, cmangos's
    // Unit::SendSpellMiss).
    if (!packet.hasRemaining(12)) { packet.skipAll(); return; }
    uint32_t spellId = packet.readUInt32();
    uint64_t casterGuid = packet.readUInt64();
    if (!packet.hasRemaining(5)) return;
    /*uint8_t unk =*/ packet.readUInt8();
    const uint32_t rawCount = packet.readUInt32();
    if (rawCount > 128) {
        LOG_WARNING("SMSG_SPELLLOGMISS: miss count capped (requested=", rawCount, ")");
    }
    const uint32_t storedLimit = std::min<uint32_t>(rawCount, 128u);

    struct SpellMissLogEntry {
        uint64_t victimGuid = 0;
        uint8_t missInfo = 0;
    };
    std::vector<SpellMissLogEntry> parsedMisses;
    parsedMisses.reserve(storedLimit);

    for (uint32_t i = 0; i < rawCount; ++i) {
        if (!packet.hasRemaining(9)) {
            packet.skipAll();
            return;
        }
        const uint64_t victimGuid = packet.readUInt64();
        const uint8_t missInfo = packet.readUInt8();
        if (i < storedLimit) {
            parsedMisses.push_back({.victimGuid = victimGuid, .missInfo = missInfo});
        }
    }

    for (const auto& miss : parsedMisses) {
        const uint64_t victimGuid = miss.victimGuid;
        const CombatTextEntry::Type ct = combatTextTypeFromSpellMissInfo(miss.missInfo);
        if (casterGuid == owner_.getPlayerGuid()) {
            // We cast a spell and it missed the target
            owner_.addCombatText(ct, 0, spellId, true, 0, casterGuid, victimGuid);
        } else if (victimGuid == owner_.getPlayerGuid()) {
            // Enemy spell missed us (we dodged/parried/blocked/resisted/etc.)
            owner_.addCombatText(ct, 0, spellId, false, 0, casterGuid, victimGuid);
        }
    }
}

void SpellHandler::handleSpellFailure(network::Packet& packet) {
    // WotLK: packed_guid + uint8 castCount + uint32 spellId + uint8 failReason
    // TBC:   packed_guid + uint32 spellId + uint8 failReason  (NO castCount)
    // Classic: full uint64 + uint32 spellId + uint8 failReason  (NO castCount)
    const bool isClassic = isClassicLikeExpansion();
    const bool hasCastCount = !isPreWotlk();
    uint64_t failGuid = isClassic
        ? (packet.hasRemaining(8) ? packet.readUInt64() : 0)
        : packet.readPackedGuid();
    // Classic and TBC omit the castCount byte; WotLK includes it
    const size_t remainingFields = hasCastCount ? 6u : 5u;  // spellId(4)+reason(1) [+castCount(1)]
    if (!packet.hasRemaining(remainingFields)) return;
    const uint8_t failCastCount = hasCastCount ? packet.readUInt8() : 0;
    const uint32_t failSpellId = packet.readUInt32();
    const uint8_t rawFailReason = packet.readUInt8();
    const uint64_t me = owner_.getPlayerGuid();
    const uint64_t caster = failGuid != 0 ? failGuid : me;
    if (owner_.getEntityManager().getEntity(caster)) playFizzle(failSpellId, caster);  // 0x00809c70
    // 0x00809c70: the player's auto-repeat bit goes for results 0x34..0x36
    // (0x00807560).
    if (!isClassic) {
        if (caster == me) forgetPendingSwing(failSpellId);
        if (caster == me && rawFailReason >= 0x34 && rawFailReason <= 0x36) {
            owner_.castVisuals().autoRepeatStopped(caster);
            // Not the visual alone: the repeat ends and the server is
            // told (0x00807560(1)).
            owner_.stopAutoRepeat(true);
        }
        owner_.castVisualEnded(caster, failCastCount, failSpellId);
        castEnded(caster, failCastCount, failSpellId);
        dropHeldMissile(caster, failCastCount);
    }
    // Classic result enum starts at 0=AFFECTING_COMBAT; shift +1 for WotLK table
    const uint8_t failReason = isClassic ? static_cast<uint8_t>(rawFailReason + 1) : rawFailReason;
    // The cast that failed and no other: its event, and its end where it is
    // the one shown (0x007fecc0, after 0x0072ed80). Nothing said on screen,
    // for the player's own failure either: the reason, where there is one,
    // came with SMSG_CAST_FAILED.
    raiseCastEnd(caster, failCastCount, failSpellId, failReason);
    // 0x00809c70 -> 0x008054f0 for the player's pending cast.
    if (caster == me && hasCastCount) pendingCastEnded(failCastCount);
    if (caster == me) {
        if (casting_) return;  // another cast, or a channel, goes on
        craftQueueSpellId_ = 0;
        craftQueueRemaining_ = 0;
        // Remove lingering precast visual effects
        if (auto* renderer = owner_.services().renderer) {
            if (auto* svs = renderer->getSpellVisualSystem())
                svs->cancelAllPrecastVisuals();
        }
    } else if (getUnitCastState(caster)) {
        return;
    }
    if (owner_.spellCastAnimCallbackRef()) {
        owner_.spellCastAnimCallbackRef()(caster, false, false, SpellCastType::OMNI);
    }
}

void SpellHandler::handleItemCooldown(network::Packet& packet) {
    // 0x00807060: the item's guid and a spell - the item, there, and the
    // spell put the spell in the player's history as cast from it, thirty
    // seconds from now.
    if (packet.hasRemaining(12)) {
        const uint64_t itemGuid = packet.readUInt64();
        const uint32_t spellId = packet.readUInt32();
        loadSpellNameCache();
        const auto item = owner_.onlineItemsRef().find(itemGuid);
        if (item != owner_.onlineItemsRef().end() && owner_.spellNameCacheRef().count(spellId) != 0) {
            spell_history::Entry h;
            h.spellId = spellId;
            h.itemId = item->second.entry;
            h.start = historyNowMs();
            h.duration = 30000;
            playerHistory_.add(h);
        }
        playerCooldownsChanged();
    }
    // The bags redraw their cooldown swirls from this and nothing else, so a
    // potion or trinket put on cooldown showed none. This message is the item
    // cooldown, so it is the one place the event certainly belongs.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("BAG_UPDATE_COOLDOWN", {});
    }
}

void SpellHandler::handleDispelFailed(network::Packet& packet) {
    // WotLK:       uint32 dispelSpellId + packed_guid caster + packed_guid victim
    //              [+ count × uint32 failedSpellId]
    // Classic:     uint32 dispelSpellId + packed_guid caster + packed_guid victim
    //              [+ count × uint32 failedSpellId]
    // TBC:         uint64 caster + uint64 victim + uint32 spellId
    //              [+ count × uint32 failedSpellId]
    // WotLK:       as TBC (0x00750ea0).
    if (isActiveExpansion("wotlk")) {
        DispelFailedData d;
        if (DispelFailedParser::parse(packet, d))
            owner_.combatLogFeed().dispelFailed(d.casterGuid, d.victimGuid, d.spellId, d.failedSpells);
        packet.skipAll();
        return;
    }
    const bool dispelUsesFullGuid = isActiveExpansion("tbc");
    uint32_t dispelSpellId = 0;
    uint64_t dispelCasterGuid = 0;
    if (dispelUsesFullGuid) {
        if (!packet.hasRemaining(20)) return;
        dispelCasterGuid = packet.readUInt64();
        /*uint64_t victim =*/ packet.readUInt64();
        dispelSpellId = packet.readUInt32();
    } else {
        if (!packet.hasRemaining(4)) return;
        dispelSpellId = packet.readUInt32();
        if (!packet.hasFullPackedGuid()) {
            packet.skipAll(); return;
        }
        dispelCasterGuid = packet.readPackedGuid();
        if (!packet.hasFullPackedGuid()) {
            packet.skipAll(); return;
        }
        /*uint64_t victim =*/ packet.readPackedGuid();
    }
    // No chat line: 0x00750ea0 writes this to the combat log (event 0x27)
    // and nowhere else. This printed "X failed to dispel." in English.
    (void)dispelSpellId;
    (void)dispelCasterGuid;
}

void SpellHandler::handleTotemCreated(network::Packet& packet) {
    // 0x00526530 (0x413): slot, the totem's guid as a full uint64 on every
    // expansion - TrinityCore and AzerothCore write GetGUID() whole - then
    // duration and spell. Read as a packed guid on 3.3.5, the mask byte and
    // the guid's bytes became the duration and the spell, and the totem bar
    // showed noise. A zero guid changes nothing.
    TotemCreatedData totem;
    if (!TotemCreatedParser::parse(packet, totem)) return;
    if (totem.guid == 0) return;
    const uint8_t slot = totem.slot;
    const uint32_t duration = totem.durationMs;
    const uint32_t spellId = totem.spellId;
    LOG_DEBUG("SMSG_TOTEM_CREATED: slot=", static_cast<int>(slot),
              " spellId=", spellId, " duration=", duration, "ms");
    if (slot < GameHandler::NUM_TOTEM_SLOTS) {
        owner_.activeTotemSlotsRef()[slot].spellId    = spellId;
        owner_.activeTotemSlotsRef()[slot].durationMs = duration;
        owner_.activeTotemSlotsRef()[slot].guid       = totem.guid;
        owner_.activeTotemSlotsRef()[slot].placedAt   = std::chrono::steady_clock::now();
        // Nothing raised here (0x005eeb70 is a bare ret): the bar hears of
        // the slot when the totem's unit is made (0x0073fcc0) or its creature
        // record or name comes (0x0072cde0 / 0x00728ca0).
    }
}

void SpellHandler::handlePeriodicAuraLog(network::Packet& packet) {
    // Classic, TBC, and WotLK all serialize victim and caster as packed GUIDs.
    if (!packet.hasFullPackedGuid()) return;
    uint64_t victimGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) return;
    uint64_t casterGuid = packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;
    uint32_t spellId = packet.readUInt32();
    uint32_t count   = packet.readUInt32();
    bool isPlayerVictim = (victimGuid == owner_.getPlayerGuid());
    bool isPlayerCaster = (casterGuid == owner_.getPlayerGuid());
    // 0x007531f0 logs every tick of a unit it knows; the floating text is
    // only the player's.
    const auto victimEntity = owner_.getEntityManager().getEntity(victimGuid);
    const bool logIt = isActiveExpansion("wotlk") && victimEntity && victimEntity->isUnit();
    auto& feed = owner_.combatLogFeed();
    const bool ours = owner_.combatTextOurs(casterGuid, victimGuid);
    if (!ours && !logIt) {
        packet.skipAll();
        return;
    }
    const bool raisesCombat = unit_combat::spellRaises(owner_.getSpellAttributes(spellId));
    // SpellPeriodicAuraLogInfo serializes AuraType as uint32 on the wire.
    // Reading one byte leaves three zero bytes in front of the amount and
    // turns ordinary poison ticks into corrupt multi-byte damage values.
    if (count > 64) {
        LOG_WARNING("SMSG_PERIODICAURALOG: unreasonable effect count ", count);
        return;
    }
    for (uint32_t i = 0; i < count && packet.hasRemaining(4); ++i) {
        uint32_t auraType = packet.readUInt32();
        if (auraType == 3 || auraType == 89) {
            // Classic/TBC: damage(4)+school(4)+absorbed(4)+resisted(4)  = 16 bytes
            // WotLK 3.3.5a: damage(4)+overkill(4)+school(4)+absorbed(4)+resisted(4)+isCrit(1) = 21 bytes
            const bool periodicWotlk = isActiveExpansion("wotlk");
            const size_t dotSz = periodicWotlk ? 21u : 16u;
            if (!packet.hasRemaining(dotSz)) break;
            uint32_t dmg      = packet.readUInt32();
            uint32_t overkill = periodicWotlk ? packet.readUInt32() : 0;
            uint32_t school   = packet.readUInt32();
            uint32_t abs      = packet.readUInt32();
            uint32_t res      = packet.readUInt32();
            bool dotCrit = false;
            if (periodicWotlk) dotCrit = (packet.readUInt8() != 0);
            if (logIt)
                feed.spellDamage(casterGuid, victimGuid, spellId, static_cast<int32_t>(dmg),
                                 static_cast<int32_t>(overkill), school, static_cast<int32_t>(abs),
                                 static_cast<int32_t>(res), 0, dotCrit ? 2u : 0u, true);
            // UNIT_COMBAT for the victim, every tick (0x007531f0 -> 0x00513380).
            if (raisesCombat)
                owner_.fireUnitCombat(victimGuid, "WOUND", static_cast<int32_t>(dmg), static_cast<int32_t>(school),
                                      unit_combat::hitInfoFromLog(abs, res, 0, dotCrit));
            if (!ours || !raisesCombat) continue;
            if (const auto type = spellDamageText(dmg, abs, 0, res, dotCrit, true))
                owner_.addCombatText(*type, static_cast<int32_t>(dmg), spellId, isPlayerCaster, 0, casterGuid, victimGuid,
                                     /*spellFlag=*/false, /*periodic=*/true);
        } else if (auraType == 8 || auraType == 20) {
            // Classic/TBC: heal(4)
            // WotLK: heal(4)+overheal(4)+absorbed(4)+isCrit(1)
            const bool healWotlk = isActiveExpansion("wotlk");
            const size_t hotSz = healWotlk ? 13u : 4u;
            if (!packet.hasRemaining(hotSz)) break;
            uint32_t heal    = packet.readUInt32();
            uint32_t hotAbs  = 0;
            uint32_t overheal = 0;
            bool hotCrit = false;
            if (healWotlk) {
                overheal = packet.readUInt32();
                hotAbs = packet.readUInt32();
                hotCrit = (packet.readUInt8() != 0);
            }
            if (logIt)
                feed.spellHeal(casterGuid, victimGuid, spellId, static_cast<int32_t>(heal),
                               static_cast<int32_t>(overheal), static_cast<int32_t>(hotAbs), hotCrit, true);
            // UNIT_COMBAT for the victim, a tick that healed (0x007531f0 -> 0x00513480).
            if (raisesCombat && heal != 0)
                owner_.fireUnitCombat(victimGuid, "HEAL", static_cast<int32_t>(heal),
                                      unit_combat::kPhysicalSchoolMask, hotCrit ? 0x200u : 0u);
            if (!ours) continue;
            const auto spell = owner_.spellNameCacheRef().find(spellId);
            const int32_t lasts = spell != owner_.spellNameCacheRef().end()
                                      ? std::min(spell->second.durationMaxMs, spell->second.durationBaseMs +
                                                 spell->second.durationPerLevelMs * static_cast<int32_t>(owner_.getPlayerLevel()))
                                      : 0;
            if (heal > 0) {
                if (healTextShown(owner_.getSpellAttributes(spellId), true, lasts))
                    owner_.addCombatText(hotCrit ? CombatTextEntry::CRIT_HEAL : CombatTextEntry::PERIODIC_HEAL,
                                         static_cast<int32_t>(heal), spellId, isPlayerCaster, 0, casterGuid, victimGuid);
            } else if (hotAbs > 0 && raisesCombat)
                owner_.addCombatText(CombatTextEntry::ABSORB, static_cast<int32_t>(hotAbs), spellId, isPlayerCaster, 0,
                                     casterGuid, victimGuid, /*spellFlag=*/false, /*periodic=*/true);
        } else if (auraType == 21 || auraType == 24) {
            // OBS_MOD_POWER / PERIODIC_ENERGIZE: miscValue(powerType) + amount
            // Common in WotLK: Replenishment, Mana Spring Totem, Divine Plea, etc.
            if (!packet.hasRemaining(8)) break;
            uint8_t periodicPowerType = static_cast<uint8_t>(packet.readUInt32());
            uint32_t amount = packet.readUInt32();
            if (amount != 0) owner_.addPredictedPower(victimGuid, periodicPowerType, static_cast<int32_t>(amount));  // 0x00752040
            if (logIt)
                feed.spellEnergize(casterGuid, victimGuid, spellId, periodicPowerType, static_cast<int32_t>(amount),
                                   true);
            if ((isPlayerVictim || isPlayerCaster) && amount > 0)
                owner_.addCombatText(CombatTextEntry::ENERGIZE, static_cast<int32_t>(amount),
                              spellId, isPlayerCaster, periodicPowerType, casterGuid, victimGuid);
        } else if (auraType == 64) {
            // PERIODIC_MANA_LEECH: miscValue(powerType) + amount + float multiplier
            if (!packet.hasRemaining(12)) break;
            uint8_t powerType = static_cast<uint8_t>(packet.readUInt32());
            uint32_t amount = packet.readUInt32();
            float multiplier = packet.readFloat();
            // 0x00752100: taken from the victim's predicted power, happiness aside.
            if (amount != 0 && powerType != 4) owner_.addPredictedPower(victimGuid, powerType, -static_cast<int32_t>(amount));
            if (logIt) feed.spellDrain(casterGuid, victimGuid, spellId, powerType, amount, multiplier, true);
            if (isPlayerVictim && amount > 0)
                owner_.addCombatText(CombatTextEntry::POWER_DRAIN, static_cast<int32_t>(amount),
                              spellId, false, powerType, casterGuid, victimGuid);
            if (isPlayerCaster && amount > 0 && multiplier > 0.0f && std::isfinite(multiplier)) {
                const uint32_t gainedAmount = static_cast<uint32_t>(
                    std::lround(static_cast<double>(amount) * static_cast<double>(multiplier)));
                if (gainedAmount > 0) {
                    owner_.addCombatText(CombatTextEntry::ENERGIZE, static_cast<int32_t>(gainedAmount),
                                  spellId, true, powerType, casterGuid, casterGuid);
                }
            }
        } else {
            // Unknown/untracked aura type - stop parsing this event safely
            packet.skipAll();
            break;
        }
    }
    packet.skipAll();
}

void SpellHandler::handleSpellEnergizeLog(network::Packet& packet) {
    // packed_guid victim + packed_guid caster + uint32 spellId + uint32 powerType + int32 amount,
    // in every expansion.
    if (!packet.hasFullPackedGuid()) {
        packet.skipAll(); return;
    }
    uint64_t victimGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) {
        packet.skipAll(); return;
    }
    uint64_t casterGuid = packet.readPackedGuid();
    // spellId(4) + powerType(4) + amount(4) = 12. PowerType is a uint32 on the wire in
    // every expansion (Vanilla/TBC/WotLK); reading it as a uint8 left 3 bytes in front of
    // amount, turning a small power gain (e.g. 10 = 0x0000000A after powerType 0x00000001)
    // into 0x0A000000 = 167772160 floating combat text.
    if (!packet.hasRemaining(12)) {
        packet.skipAll(); return;
    }
    uint32_t spellId       = packet.readUInt32();
    uint8_t  energizePowerType = static_cast<uint8_t>(packet.readUInt32());
    int32_t  amount        = static_cast<int32_t>(packet.readUInt32());
    bool isPlayerVictim = (victimGuid == owner_.getPlayerGuid());
    bool isPlayerCaster = (casterGuid == owner_.getPlayerGuid());
    // 0x00752040: the victim's predicted power, by the amount.
    if (amount != 0) owner_.addPredictedPower(victimGuid, energizePowerType, amount);
    if (isActiveExpansion("wotlk"))
        owner_.combatLogFeed().spellEnergize(casterGuid, victimGuid, spellId, energizePowerType, amount,
                                             owner_.combatLogFeed().periodicByAttribute(spellId));
    if ((isPlayerVictim || isPlayerCaster) && amount > 0)
        owner_.addCombatText(CombatTextEntry::ENERGIZE, amount, spellId, isPlayerCaster, energizePowerType, casterGuid, victimGuid);
    packet.skipAll();
}

void SpellHandler::handleExtraAuraInfo(network::Packet& packet, bool isInit) {
    // TBC 2.4.3 aura tracking: replaces SMSG_AURA_UPDATE which doesn't exist in TBC.
    // Format: uint64 targetGuid + uint8 count + N×{uint8 slot, uint32 spellId,
    //         uint8 effectIndex, uint8 flags, uint32 durationMs, uint32 maxDurationMs}
    auto remaining = [&]() { return packet.getRemainingSize(); };
    if (remaining() < 9) { packet.skipAll(); return; }
    uint64_t auraTargetGuid = packet.readUInt64();
    uint8_t count = packet.readUInt8();

    std::vector<AuraSlot>* auraList = nullptr;
    if (auraTargetGuid == owner_.getPlayerGuid())       auraList = &playerAuras_;
    else if (auraTargetGuid == owner_.getTargetGuid())   auraList = &targetAuras_;
    else if (auraTargetGuid != 0)                   auraList = &unitAurasCache_[auraTargetGuid];

    if (auraList && isInit) auraList->clear();

    uint64_t nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());

    for (uint8_t i = 0; i < count && remaining() >= 15; i++) {
        uint8_t  slot        = packet.readUInt8();   // 1 byte
        uint32_t spellId     = packet.readUInt32();  // 4 bytes
        (void)               packet.readUInt8();     // effectIndex: 1 byte (unused for slot display)
        uint8_t  flags       = packet.readUInt8();   // 1 byte
        uint32_t durationMs  = packet.readUInt32();  // 4 bytes
        uint32_t maxDurMs    = packet.readUInt32();  // 4 bytes - total 15 bytes per entry

        if (auraList) {
            while (auraList->size() <= slot) auraList->push_back(AuraSlot{});
            AuraSlot& a = (*auraList)[slot];
            a.spellId      = spellId;
            // TBC uses same flag convention as Classic: 0x02=harmful, 0x04=beneficial.
            // Normalize to WotLK SMSG_AURA_UPDATE convention: 0x80=debuff, 0=buff.
            a.flags        = (flags & 0x02) ? 0x80u : 0u;
            a.durationMs   = (durationMs == 0xFFFFFFFF) ? -1 : static_cast<int32_t>(durationMs);
            a.maxDurationMs= (maxDurMs   == 0xFFFFFFFF) ? -1 : static_cast<int32_t>(maxDurMs);
            a.receivedAtMs = nowMs;
        }
    }
    if (auraList) mirrorAurasByGuid(auraTargetGuid, *auraList);
    if (auraList && owner_.addonEventCallbackRef()) {
        announceAuras(auraTargetGuid);
    }
    packet.skipAll();
}

void SpellHandler::handleSpellDispelLog(network::Packet& packet) {
    // Classic/Turtle: packed casterGuid + packed victimGuid + uint32 dispelSpell + uint8 isStolen
    // TBC:            full uint64 casterGuid + full uint64 victimGuid + ...
    // + uint32 count + count × (uint32 dispelled_spellId + uint32 unk)
    // WotLK (0x006ce2b0): the victim first, and the byte after the spell
    // dropped - a dispel is a dispel, a steal comes as SMSG_SPELLSTEALLOG.
    if (isActiveExpansion("wotlk")) {
        SpellDispelLogData d;
        const bool parsed = SpellDispelLogParser::parse(packet, d);
        if (parsed) {
            for (const auto& aura : d.auras)
                owner_.combatLogFeed().dispel(d.casterGuid, d.victimGuid, d.spellId, aura.spellId, aura.flag != 0,
                                              false);
        }
        if (parsed && (d.victimGuid == owner_.getPlayerGuid() || d.casterGuid == owner_.getPlayerGuid())) {
            const bool isPlayerCaster = d.casterGuid == owner_.getPlayerGuid();
            for (const auto& aura : d.auras)
                if (aura.spellId != 0)
                    owner_.addCombatText(CombatTextEntry::DISPEL, 0, aura.spellId, isPlayerCaster, 0, d.casterGuid,
                                         d.victimGuid);
        }
        packet.skipAll();
        return;
    }
    const bool dispelUsesFullGuid = isActiveExpansion("tbc");
    if (!packet.hasRemaining(dispelUsesFullGuid ? 8u : 1u)
        || (!dispelUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t casterGuid = dispelUsesFullGuid
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(dispelUsesFullGuid ? 8u : 1u)
        || (!dispelUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t victimGuid = dispelUsesFullGuid
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(9)) return;
    /*uint32_t dispelSpell =*/ packet.readUInt32();
    uint8_t isStolen = packet.readUInt8();
    uint32_t count   = packet.readUInt32();
    // Preserve every dispelled aura in the combat log instead of collapsing
    // multi-aura packets down to the first entry only.
    const size_t dispelEntrySize = dispelUsesFullGuid ? 8u : 5u;
    std::vector<uint32_t> dispelledIds;
    dispelledIds.reserve(count);
    for (uint32_t i = 0; i < count && packet.hasRemaining(dispelEntrySize); ++i) {
        uint32_t dispelledId = packet.readUInt32();
        if (dispelUsesFullGuid) {
            /*uint32_t unk =*/ packet.readUInt32();
        } else {
            /*uint8_t isPositive =*/ packet.readUInt8();
        }
        if (dispelledId != 0) {
            dispelledIds.push_back(dispelledId);
        }
    }
    // Show system message if player was victim or caster
    if (victimGuid == owner_.getPlayerGuid() || casterGuid == owner_.getPlayerGuid()) {
        std::vector<uint32_t> loggedIds;
        if (isStolen) {
            loggedIds.reserve(dispelledIds.size());
            for (uint32_t dispelledId : dispelledIds) {
                if (owner_.shouldLogSpellstealAura(casterGuid, victimGuid, dispelledId))
                    loggedIds.push_back(dispelledId);
            }
        } else {
            loggedIds = dispelledIds;
        }

        // No chat line: SMSG_SPELLDISPELLOG goes to the combat log alone
        // (0x006ce3b0 -> 0x006ce2b0). This printed "You dispel X." and the
        // like in English.
        // Preserve stolen auras as spellsteal events so the log wording stays accurate.
        if (!loggedIds.empty()) {
            bool isPlayerCaster = (casterGuid == owner_.getPlayerGuid());
            for (uint32_t dispelledId : loggedIds) {
                owner_.addCombatText(isStolen ? CombatTextEntry::STEAL : CombatTextEntry::DISPEL,
                              0, dispelledId, isPlayerCaster, 0,
                              casterGuid, victimGuid);
            }
        }
    }
    packet.skipAll();
}

void SpellHandler::handleSpellBreakLog(network::Packet& packet) {
    // 0x006ce2b0 with 0x14f: the dispel log's shape, each aura broken - by the
    // header's spell, SPELL_AURA_BROKEN_SPELL, or by damage when it is 0.
    SpellDispelLogData d;
    if (isActiveExpansion("wotlk") && SpellDispelLogParser::parse(packet, d)) {
        for (const auto& aura : d.auras)
            owner_.combatLogFeed().auraBroken(d.casterGuid, d.victimGuid, d.spellId, aura.spellId, aura.flag != 0);
    }
    packet.skipAll();
}

void SpellHandler::handleSpellStealLog(network::Packet& packet) {
    // Sent to the CASTER (Mage) when Spellsteal succeeds.
    if (isActiveExpansion("wotlk")) {
        // 0x006ce2b0 with 0x333: the dispel log's shape, logged as stolen.
        SpellDispelLogData d;
        if (SpellDispelLogParser::parse(packet, d)) {
            for (const auto& aura : d.auras)
                owner_.combatLogFeed().dispel(d.casterGuid, d.victimGuid, d.spellId, aura.spellId, aura.flag != 0,
                                              true);
            if (d.casterGuid == owner_.getPlayerGuid() || d.victimGuid == owner_.getPlayerGuid()) {
                const bool isPlayerCaster = d.casterGuid == owner_.getPlayerGuid();
                for (const auto& aura : d.auras) {
                    if (owner_.shouldLogSpellstealAura(d.casterGuid, d.victimGuid, aura.spellId))
                        owner_.addCombatText(CombatTextEntry::STEAL, 0, aura.spellId, isPlayerCaster, 0,
                                             d.casterGuid, d.victimGuid);
                }
            }
        }
        packet.skipAll();
        return;
    }
    // Wire format mirrors SPELLDISPELLOG:
    // WotLK/Classic/Turtle: packed victim + packed caster + uint32 spellId + uint8 isStolen + uint32 count
    //                        + count × (uint32 stolenSpellId + uint8 isPositive)
    // TBC:                   full uint64 victim + full uint64 caster + same tail
    const bool stealUsesFullGuid = isActiveExpansion("tbc");
    if (!packet.hasRemaining(stealUsesFullGuid ? 8u : 1u)
        || (!stealUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t stealVictim = stealUsesFullGuid
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(stealUsesFullGuid ? 8u : 1u)
        || (!stealUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t stealCaster = stealUsesFullGuid
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(9)) {
        packet.skipAll(); return;
    }
    /*uint32_t stealSpellId =*/ packet.readUInt32();
    /*uint8_t  isStolen    =*/ packet.readUInt8();
    uint32_t stealCount   = packet.readUInt32();
    // Preserve every stolen aura in the combat log instead of only the first.
    const size_t stealEntrySize = stealUsesFullGuid ? 8u : 5u;
    std::vector<uint32_t> stolenIds;
    stolenIds.reserve(stealCount);
    for (uint32_t i = 0; i < stealCount && packet.hasRemaining(stealEntrySize); ++i) {
        uint32_t stolenId = packet.readUInt32();
        if (stealUsesFullGuid) {
            /*uint32_t unk =*/ packet.readUInt32();
        } else {
            /*uint8_t isPos  =*/ packet.readUInt8();
        }
        if (stolenId != 0) {
            stolenIds.push_back(stolenId);
        }
    }
    if (stealCaster == owner_.getPlayerGuid() || stealVictim == owner_.getPlayerGuid()) {
        std::vector<uint32_t> loggedIds;
        loggedIds.reserve(stolenIds.size());
        for (uint32_t stolenId : stolenIds) {
            if (owner_.shouldLogSpellstealAura(stealCaster, stealVictim, stolenId))
                loggedIds.push_back(stolenId);
        }

        // No chat line: SMSG_SPELLSTEALLOG goes to the combat log alone
        // (0x006ce3b0, as the dispel log). This printed "You stole X." in
        // English.
        // Some servers emit both SPELLDISPELLOG(isStolen=1) and SPELLSTEALLOG
        // for the same aura. Keep the first event and suppress the duplicate.
        if (!loggedIds.empty()) {
            bool isPlayerCaster = (stealCaster == owner_.getPlayerGuid());
            for (uint32_t stolenId : loggedIds) {
                owner_.addCombatText(CombatTextEntry::STEAL, 0, stolenId, isPlayerCaster, 0,
                              stealCaster, stealVictim);
            }
        }
    }
    packet.skipAll();
}

void SpellHandler::handleSpellChanceProcLog(network::Packet& packet) {
    // 12340 registers no handler for 0x3aa: no text, no log entry.
    if (isActiveExpansion("wotlk")) {
        packet.skipAll();
        return;
    }
    // WotLK/Classic/Turtle: packed_guid target + packed_guid caster + uint32 spellId + ...
    // TBC:                  uint64 target + uint64 caster + uint32 spellId + ...
    const bool procChanceUsesFullGuid = isActiveExpansion("tbc");
    auto readProcChanceGuid = [&]() -> uint64_t {
        if (procChanceUsesFullGuid)
            return (packet.hasRemaining(8)) ? packet.readUInt64() : 0;
        return packet.readPackedGuid();
    };
    if (!packet.hasRemaining(procChanceUsesFullGuid ? 8u : 1u)
        || (!procChanceUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t procTargetGuid = readProcChanceGuid();
    if (!packet.hasRemaining(procChanceUsesFullGuid ? 8u : 1u)
        || (!procChanceUsesFullGuid && !packet.hasFullPackedGuid())) {
        packet.skipAll(); return;
    }
    uint64_t procCasterGuid = readProcChanceGuid();
    if (!packet.hasRemaining(4)) {
        packet.skipAll(); return;
    }
    uint32_t procSpellId = packet.readUInt32();
    // Show a "PROC!" floating text when the player triggers the proc
    if (procCasterGuid == owner_.getPlayerGuid() && procSpellId > 0)
        owner_.addCombatText(CombatTextEntry::PROC_TRIGGER, 0, procSpellId, true, 0,
                      procCasterGuid, procTargetGuid);
    packet.skipAll();
}

void SpellHandler::handleSpellInstaKillLog(network::Packet& packet) {
    // Sent when a unit is killed by a spell with SPELL_ATTR_EX2_INSTAKILL (e.g. Execute, Obliterate, etc.)
    // Classic/Turtle: packed_guid caster + packed_guid victim + uint32 spellId
    // TBC, WotLK:     full uint64 caster + full uint64 victim + uint32 spellId (0x006ce260)
    SpellLogGuidsData ik;
    if (!isClassicLikeExpansion()) {
        if (!SpellLogGuidsParser::parse(packet, ik, false)) {
            packet.skipAll(); return;
        }
    } else {
        if (!packet.hasFullPackedGuid()) {
            packet.skipAll(); return;
        }
        ik.casterGuid = packet.readPackedGuid();
        if (!packet.hasFullPackedGuid()) {
            packet.skipAll(); return;
        }
        ik.victimGuid = packet.readPackedGuid();
        if (!packet.hasRemaining(4)) {
            packet.skipAll(); return;
        }
        ik.spellId = packet.readUInt32();
    }
    const uint64_t ikCaster = ik.casterGuid;
    const uint64_t ikVictim = ik.victimGuid;
    const uint32_t ikSpell = ik.spellId;
    if (isActiveExpansion("wotlk")) owner_.combatLogFeed().instakill(ikCaster, ikVictim, ikSpell);
    // Show kill/death feedback for the local player
    if (ikCaster == owner_.getPlayerGuid()) {
        owner_.addCombatText(CombatTextEntry::INSTAKILL, 0, ikSpell, true, 0, ikCaster, ikVictim);
    } else if (ikVictim == owner_.getPlayerGuid()) {
        // Into the combat log and no further: 0x006ce260 -> 0x00752210 logs
        // it and says nothing. This printed an English line on screen and
        // in chat.
        owner_.addCombatText(CombatTextEntry::INSTAKILL, 0, ikSpell, false, 0, ikCaster, ikVictim);
    }
    LOG_DEBUG("SMSG_SPELLINSTAKILLLOG: caster=0x", std::hex, ikCaster,
              " victim=0x", ikVictim, std::dec, " spell=", ikSpell);
    packet.skipAll();
}

// ---- handleSpellLogExecute, per effect logged (extracted to reduce nesting) ----

void SpellHandler::logEffectPowerDrain(const SpellLogExecuteEntry& entry, uint64_t caster, uint32_t spellId,
                                       bool isPlayerCaster) {
    // SPELL_EFFECT_POWER_DRAIN / POWER_BURN: target + amount + powerType + multiplier
    const uint64_t playerGuid = owner_.getPlayerGuid();
    const uint64_t drainTarget = entry.targetGuid;
    const uint32_t drainAmount = entry.value1;
    const uint32_t drainPower = entry.value2;  // 0=mana,1=rage,3=energy,6=runic
    const float drainMult = entry.multiplier;
    LOG_DEBUG("SMSG_SPELLLOGEXECUTE POWER_DRAIN: spell=", spellId,
              " power=", drainPower, " amount=", drainAmount,
              " multiplier=", drainMult);
    if (drainAmount == 0) return;
    // 0x00752100: taken from the target's predicted power, happiness aside.
    if (drainPower != 4) owner_.addPredictedPower(drainTarget, static_cast<int>(drainPower), -static_cast<int32_t>(drainAmount));

    const auto powerByte = static_cast<uint8_t>(drainPower);
    if (drainTarget == playerGuid)
        owner_.addCombatText(CombatTextEntry::POWER_DRAIN,
                             static_cast<int32_t>(drainAmount), spellId, false,
                             powerByte, caster, drainTarget);
    if (!isPlayerCaster) return;
    if (drainTarget != playerGuid)
        owner_.addCombatText(CombatTextEntry::POWER_DRAIN,
                             static_cast<int32_t>(drainAmount), spellId, true,
                             powerByte, caster, drainTarget);
    if (drainMult <= 0.0f || !std::isfinite(drainMult)) return;
    const uint32_t gained = static_cast<uint32_t>(
        std::lround(static_cast<double>(drainAmount) * static_cast<double>(drainMult)));
    if (gained > 0)
        owner_.addCombatText(CombatTextEntry::ENERGIZE,
                             static_cast<int32_t>(gained), spellId, true,
                             powerByte, caster, caster);
}

void SpellHandler::logEffectCreateItem(const SpellLogExecuteEntry& entry, uint32_t spellId, uint64_t casterGuid) {
    // SPELL_EFFECT_CREATE_ITEM / CREATE_RANDOM_ITEM / CREATE_ITEM_2: the item.
    // A TRADESKILLS line for whoever cast it (0x006d3220's case -> 0x0050bd90):
    // TRADESKILL_LOG_FIRSTPERSON with the item's name for the player,
    // TRADESKILL_LOG_THIRDPERSON with the caster's (0x0074d750) for anyone
    // else, once the item is known - the cache's callback (0x004fb970) says it
    // when the answer finds it. This was taken out as combat-log-only.
    const uint32_t itemEntry = entry.value1;
    if (itemEntry == 0) return;
    const auto say = [this, itemEntry, casterGuid]() {
        const auto* info = owner_.getItemInfo(itemEntry);
        if (!info || !info->valid) return;
        std::string line;
        if (casterGuid == owner_.getPlayerGuid()) {
            line = interfaceFormat("TRADESKILL_LOG_FIRSTPERSON", "You create %s.", {info->name});
        } else {
            std::string caster = owner_.lookupName(casterGuid);
            if (caster.empty()) caster = interfaceString("UNKNOWN", "Unknown");
            line = interfaceFormat("TRADESKILL_LOG_THIRDPERSON", "%s creates %s.",
                                   {caster, info->name});
        }
        owner_.addLocalChatLine(ChatType::TRADESKILLS, line);
    };
    if (const auto* info = owner_.getItemInfo(itemEntry); info && info->valid) {
        say();
    } else {
        static uint32_t createdWaits = 0;
        owner_.askItemThen(itemEntry, "created " + std::to_string(++createdWaits),
                           [say](bool found) { if (found) say(); });
    }
    LOG_DEBUG("SMSG_SPELLLOGEXECUTE CREATE_ITEM: spell=", spellId, " item=", itemEntry);
}
void SpellHandler::logEffectInterruptCast(const SpellLogExecuteEntry& entry, uint64_t caster, uint32_t spellId,
                                          bool isPlayerCaster) {
    // SPELL_EFFECT_INTERRUPT_CAST: target + interrupted_spell_id
    const uint64_t playerGuid = owner_.getPlayerGuid();
    const uint64_t icTarget = entry.targetGuid;
    const uint32_t icSpellId = entry.value1;
    // The cast itself ends by its SMSG_SPELL_FAILURE.
    // Record interrupt in combat log when player is involved
    if (isPlayerCaster || icTarget == playerGuid)
        owner_.addCombatText(CombatTextEntry::INTERRUPT, 0, icSpellId, isPlayerCaster, 0,
                             caster, icTarget);
    LOG_DEBUG("SMSG_SPELLLOGEXECUTE INTERRUPT_CAST: spell=", spellId,
              " interrupted=", icSpellId, " target=0x", std::hex, icTarget, std::dec);
}
void SpellHandler::logEffectFeedPet(const SpellLogExecuteEntry& entry, uint64_t casterGuid) {
    // SPELL_EFFECT_FEED_PET: the item. A PET_INFO line (0x0050baf0):
    // FEEDPET_LOG_FIRSTPERSON with the food's name for the player, and
    // FEEDPET_LOG_THIRDPERSON with the feeder's name for another player - only
    // when the name cache already has it - once the food is known (callback
    // 0x004fb950). This was taken out as combat-log-only.
    const uint32_t feedItem = entry.value1;
    if (feedItem == 0) return;
    const auto say = [this, feedItem, casterGuid]() {
        const auto* info = owner_.getItemInfo(feedItem);
        if (!info || !info->valid) return;
        std::string line;
        if (casterGuid == owner_.getPlayerGuid()) {
            line = interfaceFormat("FEEDPET_LOG_FIRSTPERSON", "Your pet begins eating the %s.", {info->name});
        } else {
            const std::string& feeder = owner_.lookupName(casterGuid);
            if (feeder.empty()) return;
            line = interfaceFormat("FEEDPET_LOG_THIRDPERSON", "%s's pet begins eating a %s.",
                                   {feeder, info->name});
        }
        owner_.addLocalChatLine(ChatType::PET_INFO, line);
    };
    if (const auto* info = owner_.getItemInfo(feedItem); info && info->valid) {
        say();
    } else {
        static uint32_t feedWaits = 0;
        owner_.askItemThen(feedItem, "fed " + std::to_string(++feedWaits),
                           [say](bool found) { if (found) say(); });
    }
    LOG_DEBUG("SMSG_SPELLLOGEXECUTE FEED_PET: item=", feedItem);
}

/// 0x006d3220's table: the combat log entry each logged effect makes.
void SpellHandler::logExecuteEntry(const SpellLogExecuteEntry& entry, uint64_t caster, uint32_t spellId) {
    auto& feed = owner_.combatLogFeed();
    switch (entry.effect) {
        case SpellEffect::POWER_DRAIN:
        case SpellEffect::POWER_BURN:
            feed.spellDrain(caster, entry.targetGuid, spellId, entry.value2, entry.value1, entry.multiplier,
                            feed.periodicByAttribute(spellId));
            break;
        case 18: case 113:  // RESURRECT, RESURRECT_NEW
            feed.resurrect(caster, entry.targetGuid, spellId);
            break;
        case 19:  // ADD_EXTRA_ATTACKS
            feed.extraAttacks(caster, entry.targetGuid, spellId, static_cast<int32_t>(entry.value1));
            break;
        case SpellEffect::INTERRUPT_CAST:
            feed.interrupt(caster, entry.targetGuid, spellId, entry.value1);
            break;
        case 28: case 50: case 56: case 76: case 81: case 83:  // the summons and the objects made
        case 104: case 105: case 106: case 107:
            feed.summon(caster, entry.targetGuid, spellId);
            break;
        case 111:  // DURABILITY_DAMAGE: every item when both words are -1
            if (entry.value1 == 0xFFFFFFFFu && entry.value2 == 0xFFFFFFFFu)
                feed.durabilityDamageAll(caster, entry.targetGuid, spellId);
            else
                feed.durabilityDamage(caster, entry.targetGuid, spellId, entry.value1);
            break;
        default:
            break;
    }
}

void SpellHandler::handleSpellLogExecute(network::Packet& packet) {
    // WotLK/Classic/Turtle: packed_guid caster + uint32 spellId + uint32 effectCount
    // TBC:                  uint64 caster + uint32 spellId + uint32 effectCount
    // Per effect: uint32 effect + uint32 count + what 0x006d3220 reads for it
    // (SpellLogExecuteParser) - nothing for an effect it does not name.
    SpellLogExecuteData data;
    const bool ok = SpellLogExecuteParser::parse(packet, data, isActiveExpansion("tbc"));
    packet.skipAll();
    if (!ok && data.entries.empty()) return;

    const bool isPlayerCaster = (data.casterGuid == owner_.getPlayerGuid());
    if (isActiveExpansion("wotlk")) {
        for (const auto& entry : data.entries) logExecuteEntry(entry, data.casterGuid, data.spellId);
    }
    for (const auto& entry : data.entries) {
        switch (entry.effect) {
            case SpellEffect::POWER_DRAIN:
            case SpellEffect::POWER_BURN:
                logEffectPowerDrain(entry, data.casterGuid, data.spellId, isPlayerCaster);
                break;
            case SpellEffect::CREATE_ITEM:
            case SpellEffect::CREATE_RANDOM_ITEM:
            case SpellEffect::CREATE_ITEM2:
                logEffectCreateItem(entry, data.spellId, data.casterGuid);
                break;
            case SpellEffect::INTERRUPT_CAST:
                logEffectInterruptCast(entry, data.casterGuid, data.spellId, isPlayerCaster);
                break;
            case SpellEffect::FEED_PET:
                logEffectFeedPet(entry, data.casterGuid);
                break;
            case SpellEffect::OPEN_LOCK:
                logEffectOpenLock(entry, data.casterGuid, data.spellId);
                break;
            case SpellEffect::DISMISS_PET:
                logEffectDismissPet(entry, data.casterGuid);
                break;
            default:
                break;
        }
    }
}

void SpellHandler::logEffectOpenLock(const SpellLogExecuteEntry& entry, uint64_t casterGuid, uint32_t spellId) {
    // SPELL_EFFECT_OPEN_LOCK (0x006d3220's case -> 0x0050ebe0): an OPENING
    // line, OPEN_LOCK_SELF with the spell and the target's name for the
    // player, OPEN_LOCK_OTHER with the caster's name before them for anyone
    // else (0x0050dde0 for an item, 0x0050deb0 for a game object). Only for a
    // spell Spell.dbc has, with a name and without Attributes 0x180, and a
    // target this client has whose name is already cached - the client does
    // not wait for one.
    const auto attrs = owner_.getSpellAttributes(spellId);
    if (!attrs || (*attrs & 0x180u) != 0) return;
    const std::string spellName = owner_.getSpellName(spellId);
    if (spellName.empty()) return;
    const auto target = owner_.getEntityManager().getEntity(entry.targetGuid);
    if (!target) return;
    // Named by its entry (OBJECT_FIELD_ENTRY, field 3) through the item or
    // game object cache.
    std::string targetName;
    const auto type = target->getType();
    if (type == ObjectType::ITEM || type == ObjectType::CONTAINER) {
        const auto* info = owner_.getItemInfo(target->getField(3));
        if (!info || !info->valid) return;
        targetName = info->name;
    } else if (type == ObjectType::GAMEOBJECT) {
        const auto* info = owner_.getCachedGameObjectInfo(target->getField(3));
        if (!info) return;
        targetName = info->name;
    } else {
        return;
    }
    std::string line;
    if (casterGuid == owner_.getPlayerGuid()) {
        line = interfaceFormat("OPEN_LOCK_SELF", "You perform %s on %s.", {spellName, targetName});
    } else {
        std::string caster = owner_.lookupName(casterGuid);
        if (caster.empty()) caster = interfaceString("UNKNOWNOBJECT", "Unknown");
        line = interfaceFormat("OPEN_LOCK_OTHER", "%s performs %s on %s.", {caster, spellName, targetName});
    }
    owner_.addLocalChatLine(ChatType::OPENING, line);
}

void SpellHandler::logEffectDismissPet(const SpellLogExecuteEntry& entry, uint64_t casterGuid) {
    // SPELL_EFFECT_DISMISS_PET (0x006d3220's case -> 0x0050bcc0): a PET_INFO
    // line, SPELLDISMISSPETSELF with the pet's name for the player,
    // SPELLDISMISSPETOTHER with the caster's and the pet's for anyone else;
    // a name not known is UNKNOWNOBJECT (0x0074d750).
    auto nameOf = [this](uint64_t guid) {
        std::string n = guid != 0 ? owner_.lookupName(guid) : std::string();
        if (n.empty()) n = interfaceString("UNKNOWNOBJECT", "Unknown");
        return n;
    };
    const std::string pet = nameOf(entry.targetGuid);
    const std::string line = casterGuid == owner_.getPlayerGuid()
        ? interfaceFormat("SPELLDISMISSPETSELF", "You dismiss %s.", {pet})
        : interfaceFormat("SPELLDISMISSPETOTHER", "%s dismisses %s.", {nameOf(casterGuid), pet});
    owner_.addLocalChatLine(ChatType::PET_INFO, line);
}

void SpellHandler::handleClearExtraAuraInfo(network::Packet& packet) {
    // TBC 2.4.3: clear a single aura slot for a unit
    // Format: uint64 targetGuid + uint8 slot
    if (packet.hasRemaining(9)) {
        uint64_t clearGuid  = packet.readUInt64();
        uint8_t  slot       = packet.readUInt8();
        std::vector<AuraSlot>* auraList = nullptr;
        if (clearGuid == owner_.getPlayerGuid())       auraList = &playerAuras_;
        else if (clearGuid == owner_.getTargetGuid())   auraList = &targetAuras_;
        else if (clearGuid != 0)                         auraList = &unitAurasCache_[clearGuid];
        if (auraList && slot < auraList->size()) {
            (*auraList)[slot] = AuraSlot{};
        }
        if (auraList) mirrorAurasByGuid(clearGuid, *auraList);
        if (auraList && owner_.addonEventCallbackRef()) {
            announceAuras(clearGuid);
        }
    }
    packet.skipAll();
}

void SpellHandler::handleItemEnchantTimeUpdate(network::Packet& packet) {
    // Format: uint64 itemGuid + uint32 enchantmentSlot + uint32 durationSec + uint64 playerGuid
    //
    // The slot here is the item's *enchantment* slot (TEMP_ENCHANTMENT_SLOT = 1),
    // not the equipment slot - reading it as one labels every temporary enchant
    // "Off Hand", even on a two-hander. The item GUID is what says where it sits.
    if (!packet.hasRemaining(24)) {
        packet.skipAll(); return;
    }
    const uint64_t itemGuid = packet.readUInt64();
    const uint32_t enchantmentSlot = packet.readUInt32();
    const int32_t durationSec = static_cast<int32_t>(packet.readUInt32());
    const uint64_t playerGuid = packet.readUInt64();

    // 0x006e6330 case 0x1eb: the time is the item's own, per enchantment slot
    // (0x007070e0: +0x3a4[slot] = now + s*1000, 0 for none) - any item,
    // equipped or not. One not yet known is kept for it (0x006e61b0) where
    // the player is known or the world is up, until it comes (0x006e6250).
    // Nothing is said: the buff frame's enchant buttons and the tooltip read
    // the time (0x00707120).
    if (owner_.onlineItemsRef().count(itemGuid) != 0) {
        owner_.setItemEnchantExpiry(itemGuid, enchantmentSlot, durationSec);
    } else if (owner_.getEntityManager().getEntity(playerGuid) || owner_.getState() == WorldState::IN_WORLD) {
        owner_.holdItemEnchantExpiry(itemGuid, enchantmentSlot, durationSec);
    }
    LOG_DEBUG("SMSG_ITEM_ENCHANT_TIME_UPDATE: slot=", enchantmentSlot, " dur=", durationSec, "s");
}

void SpellHandler::handleResumeCastBar(network::Packet& packet) {
    // WotLK: packed_guid caster + packed_guid target + uint32 spellId + uint32 remainingMs + uint32 totalMs + uint8 schoolMask
    // TBC/Classic: uint64 caster + uint64 target + ...
    const bool rcbTbc = isPreWotlk();
    auto remaining = [&]() { return packet.getRemainingSize(); };
    if (remaining() < (rcbTbc ? 8u : 1u)) return;
    uint64_t caster = rcbTbc
        ? packet.readUInt64() : packet.readPackedGuid();
    if (remaining() < (rcbTbc ? 8u : 1u)) return;
    if (rcbTbc) packet.readUInt64(); // target (discard)
    else (void)packet.readPackedGuid(); // target
    if (remaining() < 12) return;
    uint32_t spellId   = packet.readUInt32();
    uint32_t remainMs  = packet.readUInt32();
    uint32_t totalMs   = packet.readUInt32();
    // 0x008020c0: a spell Spell.dbc does not have is ignored; one with
    // AttributesEx 0x4 resumes as a channel (UNIT_SPELLCAST_CHANNEL_START),
    // anything else as a cast (UNIT_SPELLCAST_START) - and only for a caster
    // the client has in sight as a unit (0x004d4db0 type mask 8).
    loadSpellNameCache();
    const auto entry = owner_.spellNameCacheRef().find(spellId);
    if (entry == owner_.spellNameCacheRef().end()) return;
    if (!owner_.getUnitByGuid(caster)) return;
    const bool channel = (entry->second.attrEx & 0x4u) != 0;
    if (totalMs > 0) {
        // 0x0072ac50 / 0x0072ae00: the count stays what the unit has (+0xa5c).
        const auto* visual = owner_.castVisuals().state(caster);
        if (channel) shownCasts_.channelStarted(caster, spellId);
        else shownCasts_.castStarted(caster, visual ? visual->castCount : uint8_t{0}, spellId);
        if (caster == owner_.getPlayerGuid()) {
            if (!channel) runningCastCount_ = visual ? visual->castCount : uint8_t{0};
            casting_            = true;
            castIsChannel_      = channel;
            currentCastSpellId_ = spellId;
            castTimeTotal_      = totalMs  / 1000.0f;
            castTimeRemaining_  = remainMs / 1000.0f;
        } else {
            auto& s = unitCastStates_[caster];
            s.casting       = true;
            s.isChannel     = channel;
            s.spellId       = spellId;
            s.timeTotal     = totalMs  / 1000.0f;
            s.timeRemaining = remainMs / 1000.0f;
        }
        // 0x0072ac50 / 0x0072ae00: the resumed cast or channel of the target
        // or the focus - no arena opponent here - is judged (0x007262e0).
        if (isActiveExpansion("wotlk") && castLockWatched(caster, false) &&
            owner_.getEntityManager().getEntity(caster))
            (void)evaluateCastLock(caster, spellId);
        LOG_DEBUG("SMSG_RESUME_CAST_BAR: caster=0x", std::hex, caster, std::dec,
                  " spell=", spellId, " remaining=", remainMs, "ms total=", totalMs, "ms",
                  channel ? " (channel)" : "");
        for (const auto& unitId : owner_.unitTokensForGuid(caster))
            owner_.fireAddonEvent(channel ? "UNIT_SPELLCAST_CHANNEL_START" : "UNIT_SPELLCAST_START",
                                  channelEventArgs(unitId, spellId));
    }
}

void SpellHandler::handleChannelStart(network::Packet& packet) {
    // casterGuid + uint32 spellId + uint32 totalDurationMs
    const bool tbcOrClassic = isPreWotlk();
    uint64_t chanCaster = tbcOrClassic
        ? (packet.hasRemaining(8) ? packet.readUInt64() : 0)
        : packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;
    uint32_t chanSpellId = packet.readUInt32();
    uint32_t chanTotalMs = packet.readUInt32();
    // 0x00801c90: a duration, a spell Spell.dbc has, the gate, and the
    // unit in the world; then the channel is set (0x0072ad20) and
    // UNIT_SPELLCAST_CHANNEL_START raised for each token.
    if (chanTotalMs == 0 || chanCaster == 0) return;
    if (!castEventShownFor(chanSpellId, chanCaster == owner_.getPlayerGuid(), true)) return;
    if (!owner_.getEntityManager().getEntity(chanCaster)) return;
    shownCasts_.channelStarted(chanCaster, chanSpellId);
    {
        if (chanCaster == owner_.getPlayerGuid()) {
            casting_            = true;
            castIsChannel_      = true;
            currentCastSpellId_ = chanSpellId;
            castTimeTotal_      = chanTotalMs / 1000.0f;
            castTimeRemaining_  = castTimeTotal_;
        } else {
            auto& s = unitCastStates_[chanCaster];
            s.casting        = true;
            s.isChannel      = true;
            s.spellId        = chanSpellId;
            s.timeTotal      = chanTotalMs / 1000.0f;
            s.timeRemaining  = s.timeTotal;
        }
        // 0x0072ad20: the channel of the target, the focus or an arena
        // opponent is judged (0x007262e0).
        if (isActiveExpansion("wotlk") && castLockWatched(chanCaster, true))
            (void)evaluateCastLock(chanCaster, chanSpellId);
        LOG_DEBUG("MSG_CHANNEL_START: caster=0x", std::hex, chanCaster, std::dec,
                  " spell=", chanSpellId, " total=", chanTotalMs, "ms");

        // Play channeling animation (looping)
        // Channel packets don't carry targetGuid - use player's current target as hint
        SpellCastType chanType = SpellCastType::OMNI;
        if (chanCaster == owner_.getPlayerGuid() && owner_.getTargetGuid() != 0)
            chanType = SpellCastType::DIRECTED;
        if (owner_.spellCastAnimCallbackRef()) {
            owner_.spellCastAnimCallbackRef()(chanCaster, true, true, chanType);
        }

        for (const auto& unitId : owner_.unitTokensForGuid(chanCaster))
            owner_.fireAddonEvent("UNIT_SPELLCAST_CHANNEL_START", channelEventArgs(unitId, chanSpellId));
    }
}

void SpellHandler::handleChannelUpdate(network::Packet& packet) {
    // casterGuid + uint32 remainingMs
    const bool tbcOrClassic2 = isPreWotlk();
    uint64_t chanCaster2 = tbcOrClassic2
        ? (packet.hasRemaining(8) ? packet.readUInt64() : 0)
        : packet.readPackedGuid();
    if (!packet.hasRemaining(4)) return;
    uint32_t chanRemainMs = packet.readUInt32();
    // 0x00801db0: the unit's own channel (+0xa80) - nothing without one, or
    // for a spell the gate hides. Time left moves its end and raises
    // UNIT_SPELLCAST_CHANNEL_UPDATE; none ends it (0x00726220), raises
    // UNIT_SPELLCAST_CHANNEL_STOP instead, and stops its visual.
    if (chanCaster2 == 0) return;
    const bool isPlayer = chanCaster2 == owner_.getPlayerGuid();
    const auto* shownChannel = shownCasts_.of(chanCaster2);
    const uint32_t chanSpell = shownChannel ? shownChannel->channel : 0;
    if (chanSpell == 0 || !castEventShownFor(chanSpell, isPlayer, true)) return;
    if (isPlayer && casting_ && castIsChannel_) {
        castTimeRemaining_ = chanRemainMs / 1000.0f;
        if (chanRemainMs == 0) {
            casting_ = false;
            castIsChannel_ = false;
            currentCastSpellId_ = 0;
        }
    } else if (!isPlayer) {
        const auto other = unitCastStates_.find(chanCaster2);
        if (other != unitCastStates_.end() && other->second.isChannel) {
            other->second.timeRemaining = chanRemainMs / 1000.0f;
            if (chanRemainMs == 0) unitCastStates_.erase(other);
        }
        if (chanRemainMs == 0) noteUnitCastEnd(chanCaster2, true);
    }
    if (chanRemainMs == 0) shownCasts_.channelEnded(chanCaster2);
    LOG_DEBUG("MSG_CHANNEL_UPDATE: caster=0x", std::hex, chanCaster2, std::dec,
              " remaining=", chanRemainMs, "ms");
    const char* event = chanRemainMs != 0 ? "UNIT_SPELLCAST_CHANNEL_UPDATE" : "UNIT_SPELLCAST_CHANNEL_STOP";
    for (const auto& unitId : owner_.unitTokensForGuid(chanCaster2))
        owner_.fireAddonEvent(event, channelEventArgs(unitId, chanSpell));
    if (chanRemainMs == 0 && owner_.spellCastAnimCallbackRef()) {
        // The channel's visual stops (0x00721190): back to idle.
        owner_.spellCastAnimCallbackRef()(chanCaster2, false, true, SpellCastType::OMNI);
    }
}

// ============================================================
// Pet Stable
// ============================================================

void SpellHandler::requestStabledPetList() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || owner_.stableMasterGuidRef() == 0) return;
    auto pkt = ListStabledPetsPacket::build(owner_.stableMasterGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent MSG_LIST_STABLED_PETS to npc=0x", std::hex, owner_.stableMasterGuidRef(), std::dec);
}

void SpellHandler::stablePet() {
    // 0x005a19c0 asks for the stable master alone, not for a pet: without
    // one the request goes out all the same and the realm's answer
    // (SMSG_STABLE_RESULT) is what is said. The master may be missing too
    // when the player has an Open Stable aura (+0xf44 & 0x10, aura 292): the
    // request then names the empty master guid.
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (owner_.stableMasterGuidRef() == 0 && !playerHasOpenStableAura()) return;
    auto pkt = StablePetPacket::build(owner_.stableMasterGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_STABLE_PET");
}

// The stable master sells a fourth, fifth and sixth slot; the panel's buy
// button asks for one at a time and the server bills for whichever is next.
// CMSG_BUY_STABLE_SLOT carries nothing but who is being asked - HandleBuyStableSlot
// reads a guid and checks it is a stable master, and works the price out itself.
void SpellHandler::buyStableSlot() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() ||
        owner_.stableMasterGuidRef() == 0) return;
    // 0x005a1bd0 sends only while fewer than four slots are bought
    // (0x00c0f6cc != 4), the next one has a StableSlotPrices row (id slots +
    // 1) and the player holds its Cost (+4, 0x0051a2b0) - else nothing.
    const uint32_t slots = owner_.getStableSlots();
    if (slots == 4) return;
    const auto price = stableSlotPrice(slots + 1);
    if (!price || owner_.getMoneyCopper() < *price) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_BUY_STABLE_SLOT));
    pkt.writeUInt64(owner_.stableMasterGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_BUY_STABLE_SLOT to npc=0x", std::hex,
             owner_.stableMasterGuidRef(), std::dec);
}

std::optional<uint32_t> SpellHandler::stableSlotPrice(uint32_t slot) const {
    if (!stableSlotPrices_) {
        auto* am = owner_.services().assetManager;
        if (!am || !am->isInitialized()) return std::nullopt;
        stableSlotPrices_.emplace();
        if (const auto dbc = am->loadDBCOptional("StableSlotPrices.dbc"); dbc && dbc->getFieldCount() >= 2)
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                (*stableSlotPrices_)[dbc->getUInt32(i, 0)] = dbc->getUInt32(i, 1);
    }
    if (const auto it = stableSlotPrices_->find(slot); it != stableSlotPrices_->end()) return it->second;
    return std::nullopt;
}

// Abandoning is not dismissing. Dismiss puts a hunter's pet away and it can be
// called back; abandon gives it up for good, which is why the interface asks
// first and why this is its own message rather than another pet action.
// PetAbandon (0x005d4900) sends it whether there is a pet or not: the pet
// bar's guid, or 0 without one (0x00c234fc/0x00c23500).
void SpellHandler::abandonPet() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PET_ABANDON));
    pkt.writeUInt64(owner_.petGuidRef());
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_PET_ABANDON for pet=0x", std::hex, owner_.petGuidRef(), std::dec);
    // At a stable master's, what is kept there asked for again (0x005d4900).
    if (owner_.isStableWindowOpen() && owner_.stableMasterGuidRef() != 0)
        owner_.getSocket()->send(ListStabledPetsPacket::build(owner_.stableMasterGuidRef()));
}

// ClickStablePet (0x005a1ca0) and UnstablePet (0x005a1ac0) send with whatever
// stable master guid is held, none included (the Open Stable aura's case): they
// test the list and the pet, not the master.
void SpellHandler::swapStablePet(uint32_t petNumber) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || petNumber == 0) return;
    owner_.getSocket()->send(StableSwapPetPacket::build(owner_.stableMasterGuidRef(), petNumber));
    LOG_INFO("Sent CMSG_STABLE_SWAP_PET: petNumber=", petNumber);
}

void SpellHandler::unstablePet(uint32_t petNumber) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || petNumber == 0) return;
    auto pkt = UnstablePetPacket::build(owner_.stableMasterGuidRef(), petNumber);
    owner_.getSocket()->send(pkt);
    LOG_INFO("Sent CMSG_UNSTABLE_PET: petNumber=", petNumber);
}

void SpellHandler::itemTemplateArrived(uint32_t itemEntry) {
    // 0x00808de0: the item's template came after the cast it was cast from.
    // The slot whose spell is the cast's, whatever its trigger, gives the
    // entry, begun when the cast went; nothing is written when neither the
    // cooldown nor the category's runs.
    const auto pending = lateItemCooldowns_.find(itemEntry);
    if (pending == lateItemCooldowns_.end()) return;
    const LateItemCooldown late = pending->second;
    lateItemCooldowns_.erase(pending);
    const auto* info = owner_.getItemInfo(itemEntry);
    if (!info || !info->valid) return;
    const int k = spell_history::itemSlotForSpell(info->spells, late.spellId);
    if (k < 0) return;
    loadSpellNameCache();
    const auto it = owner_.spellNameCacheRef().find(late.spellId);
    if (it == owner_.spellNameCacheRef().end()) return;
    const auto& slot = info->spells[static_cast<size_t>(k)];
    const auto h = spell_history::itemSpellEntry(
        late.spellId, itemEntry, late.start, late.onHold, slot.cooldown, static_cast<int32_t>(slot.category),
        slot.categoryCooldown, static_cast<int32_t>(it->second.recoveryMs), it->second.category,
        static_cast<int32_t>(it->second.categoryRecoveryMs));
    if (h.duration == 0 && h.categoryDuration == 0) return;
    playerHistory_.add(h);
    playerCooldownsChanged();
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("BAG_UPDATE_COOLDOWN", {});
}

} // namespace game
} // namespace wowee
