#include "game/combat_log_feed.hpp"
#include "game/unit_combat.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>

#include "addons/lua_api_helpers.hpp"
#include "addons/lua_api_registrations.hpp"
#include "core/app_clock.hpp"
#include "core/config_paths.hpp"
#include "core/local_time.hpp"
#include "core/logger.hpp"
#include "game/combat_handler.hpp"
#include "game/game_handler.hpp"
#include "game/interface_text.hpp"
#include "game/spell_handler.hpp"
#include "game/world_packets.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"

namespace wowee::game {

namespace cl = combat_log;

namespace {

int64_t clientNowMs() { return static_cast<int64_t>(core::appTimeSeconds() * 1000.0); }

/// 0x00adb820: COMBAT_TEXT_UPDATE's type names, at the index the client's six
/// raisers hand them - `(&PTR_s_INTERRUPT_00adb820)[i]` is how the decompile
/// spells it, and the index is what a record handler decides on. Kept whole,
/// because which rows exist and which are never used is part of the
/// measurement: nothing in the log builders raises the ENCHANTMENT pair,
/// ENERGIZE's family comes from 0x00750a90 and 0x00750b60, SPELL_ACTIVE from
/// the power bars, and FACTION, HONOR_GAINED and ARENA_POINTS_GAINED from the
/// reputation and honour paths, none of which fill a combat log entry.
constexpr std::array<const char*, 48> kCombatTextTypes = {{
    "INTERRUPT", "DAMAGE_CRIT", "DAMAGE", "MISS", "DODGE", "PARRY", "EVADE", "IMMUNE",
    "DEFLECT", "REFLECT", "RESIST", "BLOCK", "ABSORB", "SPELL_DAMAGE_CRIT", "SPELL_DAMAGE",
    "SPELL_MISS", "SPELL_DODGE", "SPELL_PARRY", "SPELL_EVADE", "SPELL_IMMUNE", "SPELL_DEFLECT",
    "SPELL_REFLECT", "SPELL_RESIST", "SPELL_BLOCK", "SPELL_ABSORB", "ENCHANTMENT_REMOVED",
    "ENCHANTMENT_ADDED", "PERIODIC_HEAL", "ENERGIZE", "PERIODIC_ENERGIZE", "SPELL_CAST",
    "SPELL_AURA_END", "SPELL_AURA_END_HARMFUL", "SPELL_AURA_START", "SPELL_AURA_START_HARMFUL",
    "SPELL_ACTIVE", "FACTION", "HEAL_CRIT", "HEAL", "DAMAGE_SHIELD", "SPELL_DISPELLED",
    "EXTRA_ATTACKS", "SPLIT_DAMAGE", "HONOR_GAINED", "PERIODIC_HEAL_ABSORB", "HEAL_CRIT_ABSORB",
    "HEAL_ABSORB", "ARENA_POINTS_GAINED",
}};

/// 0x00750550's jump table: the miss reason to the type it raises. No SPELL_
/// row is chosen here - the second block of the name table is the first shifted
/// by twelve, so a spell miss is this index plus 0x0c and nothing else decides.
/// Reason 8 is the client's own duplicate of 7 (its switch folds both to
/// IMMUNE); 0 raises nothing.
constexpr std::array<uint8_t, 12> kMissCombatTypes = {
    0, 3, 0x0a, 4, 5, 0x0b, 6, 7, 7, 8, 0x0c, 9,
};

uint64_t guidField(const Entity& e, UF low) {
    const uint16_t idx = fieldIndex(low);
    if (idx == 0xFFFF) return 0;
    return e.getField(idx) | (static_cast<uint64_t>(e.getField(static_cast<uint16_t>(idx + 1))) << 32);
}
uint32_t plainField(const Entity& e, UF f) {
    const uint16_t idx = fieldIndex(f);
    return idx != 0xFFFF ? e.getField(idx) : 0u;
}

/// 0x00af5220: what a power's amounts are shown divided by.
int32_t powerDivisor(uint32_t powerType) {
    return powerType < 7 ? static_cast<int32_t>(addons::kPowerDivisors[powerType]) : 1;
}

/// 0x007fe4b0: the token an ENERGIZE amount travels with. Not display words -
/// the client hands these upper-case names to the interface and lets it pick
/// the text, and past the seventh power it hands an empty string.
const char* powerToken(uint32_t powerType) {
    return powerType < 7 ? addons::kLuaPowerNames[powerType] : "";
}

uint32_t environmentalSchool(uint32_t type) { return unit_combat::environmentSchoolMask(type); }

/// 0x00577370: to the nearest, halves away from zero.
int32_t roundHalfAway(float v) { return static_cast<int32_t>(std::lround(v)); }

}  // namespace

/// What the builders read of a Spell.dbc row.
struct CombatLogFeed::SpellRow {
    uint32_t id = 0;
    std::string name;
    uint32_t attr = 0, attrEx2 = 0, attrEx3 = 0, attrEx4 = 0, attrEx6 = 0, attrEx7 = 0;
    uint32_t effects[3] = {0, 0, 0};
    uint32_t stackAmount = 0;
    float speed = 0.0f;

    /// The test nearly every builder makes: not hidden from the client or
    /// from its combat log (Attributes 0x80 | 0x100), and named.
    [[nodiscard]] bool shown() const { return (attr & 0x180u) == 0 && !name.empty(); }
    /// 0x0074d3f0: a cast the log leaves out of SPELL_CAST_START/_SUCCESS.
    [[nodiscard]] bool castHidden() const {
        if (!shown()) return true;
        for (uint32_t e : effects)
            if (e == 36) return true;  // SPELL_EFFECT_LEARN_SPELL
        return (attrEx4 & 1u) != 0;
    }
    /// 0x0074d3d0: SPELL_EFFECT_OPEN_LOCK.
    [[nodiscard]] bool opensLock() const {
        for (uint32_t e : effects)
            if (e == 33) return true;
        return false;
    }
};

CombatLogFeed::CombatLogFeed(GameHandler& owner) : owner_(owner) {
    cl::Log::Hooks hooks;
    hooks.nowMs = clientNowMs;
    hooks.retentionSeconds = [] {
        return std::atoi(addons::storedCVarValue("combatLogRetentionTime", "300").c_str());
    };
    hooks.hidesGuid = [this](uint64_t guid) {
        // 0x0074d210: the creature's template, only if it is already known.
        const auto& cache = owner_.getCreatureInfoCache();
        auto it = cache.find(cl::guidEntry(guid));
        return it != cache.end() && (it->second.typeFlags & 0x4000u) != 0;
    };
    hooks.announce = [this](const cl::Entry& entry, bool filtered) {
        if (owner_.combatLogEventCallbackRef()) owner_.combatLogEventCallbackRef()(argsOf(entry), filtered);
        if (loggingCombat_) writeLogLine(entry);
        noteCombatText(entry);
    };
    log_.setHooks(std::move(hooks));
    log_.reset(clientNowMs(), static_cast<int64_t>(std::time(nullptr)));
}

void CombatLogFeed::enterWorld() {
    log_.reset(clientNowMs(), static_cast<int64_t>(std::time(nullptr)));
    replayDelay_ = 0;
}

bool CombatLogFeed::loggingCombat(std::optional<bool> enable) {
    if (enable) {
        loggingCombat_ = *enable;
        if (loggingCombat_ && !logFile_.is_open()) {
            // The Logs folder made, the file opened to add to (0x00461d10,
            // 0x007757e0 flag 4: OPEN_ALWAYS, then to its end).
            std::error_code ec;
            const std::filesystem::path dir = std::filesystem::path(core::getConfigRoot()) / "Logs";
            std::filesystem::create_directories(dir, ec);
            logFile_.open(dir / "WoWCombatLog.txt", std::ios::binary | std::ios::app);
            if (!logFile_.is_open()) loggingCombat_ = false;
        }
    }
    return loggingCombat_;
}

void CombatLogFeed::closeLogFile() {
    if (logFile_.is_open()) logFile_.close();
    loggingCombat_ = false;
}

void CombatLogFeed::writeLogLine(const cl::Entry& entry) {
    if (!logFile_.is_open()) return;
    const auto now = std::chrono::system_clock::now();
    const std::tm tm = core::localTime(std::chrono::system_clock::to_time_t(now));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    logFile_ << cl::fileTimePrefix(static_cast<unsigned>(tm.tm_mon + 1), static_cast<unsigned>(tm.tm_mday),
                                   static_cast<unsigned>(tm.tm_hour), static_cast<unsigned>(tm.tm_min),
                                   static_cast<unsigned>(tm.tm_sec), static_cast<unsigned>(ms))
             << cl::fileLine(entry, spellLookup()) << "\r\n";
}

cl::SpellLookup CombatLogFeed::spellLookup() const {
    return [this](uint32_t id) -> std::optional<cl::SpellInfo> {
        owner_.loadSpellNameCache();
        auto it = owner_.spellNameCacheRef().find(id);
        if (it == owner_.spellNameCacheRef().end()) return std::nullopt;
        return cl::SpellInfo{.name = it->second.name, .school = it->second.schoolMask};
    };
}

std::vector<cl::Arg> CombatLogFeed::argsOf(const cl::Entry& entry) const {
    return cl::entryArgs(entry, log_.timestampOf(entry), spellLookup());
}

std::optional<CombatLogFeed::SpellRow> CombatLogFeed::spell(uint32_t spellId) const {
    if (spellId == 0) return std::nullopt;
    owner_.loadSpellNameCache();
    auto it = owner_.spellNameCacheRef().find(spellId);
    if (it == owner_.spellNameCacheRef().end()) return std::nullopt;
    const auto& s = it->second;
    SpellRow r;
    r.id = spellId;
    r.name = s.name;
    r.attr = s.attr;
    r.attrEx2 = s.attrEx2;
    r.attrEx3 = s.attrEx3;
    r.attrEx4 = s.attrEx4;
    r.attrEx6 = s.attrEx6;
    r.attrEx7 = s.attrEx7;
    for (int i = 0; i < 3; ++i) r.effects[i] = s.effectIds[i];
    r.stackAmount = s.stackAmount;
    r.speed = s.missileSpeed;
    return r;
}

bool CombatLogFeed::periodicByAttribute(uint32_t spellId) const {
    const auto rec = spell(spellId);
    return rec && (rec->attrEx3 & 0x02000000u) != 0;
}

std::string CombatLogFeed::unknownName() const { return interfaceString("UNKNOWNOBJECT", "Unknown"); }

// ---- UnitWorld ----

uint64_t CombatLogFeed::activePlayer() const { return owner_.getPlayerGuid(); }
uint64_t CombatLogFeed::target() const { return owner_.getTargetGuid(); }
uint64_t CombatLogFeed::focus() const { return owner_.getFocusGuid(); }

bool CombatLogFeed::inRaid() const {
    return owner_.isInGroup() && groupIsRaid(owner_.getPartyData().groupType);
}

bool CombatLogFeed::hasPartyMembers() const {
    if (!owner_.isInGroup()) return false;
    const auto& pd = owner_.getPartyData();
    for (const auto& m : pd.members) {
        if (!groupIsRaid(pd.groupType) || m.subGroup == pd.subGroup) return true;
    }
    return false;
}

bool CombatLogFeed::partyMember(uint64_t guid) const {
    if (guid == 0) return false;
    if (guid == owner_.getPlayerGuid()) return true;
    if (!owner_.isInGroup()) return false;
    const auto& pd = owner_.getPartyData();
    for (const auto& m : pd.members) {
        if (m.guid == guid && (!groupIsRaid(pd.groupType) || m.subGroup == pd.subGroup)) return true;
    }
    return false;
}

bool CombatLogFeed::raidMember(uint64_t guid) const {
    if (guid == 0 || !inRaid()) return false;
    if (guid == owner_.getPlayerGuid()) return true;
    for (const auto& m : owner_.getPartyData().members)
        if (m.guid == guid) return true;
    return false;
}

uint32_t CombatLogFeed::memberFlags(uint64_t guid, bool /*raid*/) const {
    if (!owner_.isInGroup()) return 0;
    const auto& pd = owner_.getPartyData();
    if (guid == owner_.getPlayerGuid()) return pd.flags;
    for (const auto& m : pd.members)
        if (m.guid == guid) return m.flags;
    return 0;
}

uint32_t CombatLogFeed::raidTarget(uint64_t guid) const {
    const uint8_t icon = owner_.getEntityRaidMark(guid);
    return icon < 8 ? icon : 8u;
}

cl::UnitWorld::Object CombatLogFeed::object(uint64_t guid) const {
    Object o;
    const auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity) return o;
    if (entity->isUnit()) {
        o.kind = Object::Kind::Unit;
        o.charmedBy = guidField(*entity, UF::UNIT_FIELD_CHARMEDBY);
        o.summonedBy = guidField(*entity, UF::UNIT_FIELD_SUMMONEDBY_LO);
        o.createdBy = guidField(*entity, UF::UNIT_FIELD_CREATEDBY);
    } else if (entity->getType() == ObjectType::GAMEOBJECT) {
        o.kind = Object::Kind::GameObject;
        o.createdBy = guidField(*entity, UF::GAMEOBJECT_FIELD_CREATED_BY);
    } else {
        o.kind = Object::Kind::Other;
    }
    return o;
}

std::optional<int> CombatLogFeed::reactionToPlayer(uint64_t unit) const {
    auto& em = owner_.getEntityManager();
    const auto entity = em.getEntity(unit);
    if (!entity || !entity->isUnit() || !em.getEntity(owner_.getPlayerGuid())) return std::nullopt;
    return owner_.unitReactionToPlayer(static_cast<const Unit&>(*entity)) - 1;
}

// ---- Names ----

void CombatLogFeed::nameOf(cl::Party& side) {
    const uint64_t guid = side.guid;
    std::optional<cl::NameKey> key;
    const uint32_t kind = cl::guidKind(guid);
    if (cl::isPlayerGuid(guid)) {
        key = cl::NameKey{.kind = cl::NameKey::Kind::Player, .id = guid};
    } else if (kind == cl::kGuidCreature || kind == cl::kGuidVehicle) {
        // A pet the unit says it is, by its pet number (0x0074fd40: the
        // unit's +0x114); otherwise its template's. A pet guid carries its
        // number (bits 24..43).
        const auto entity = owner_.getEntityManager().getEntity(guid);
        if (entity && entity->isUnit() && plainField(*entity, UF::UNIT_FIELD_PETNUMBER) != 0)
            key = cl::NameKey{.kind = cl::NameKey::Kind::Pet, .id = plainField(*entity, UF::UNIT_FIELD_PETNUMBER)};
        else if (const uint32_t entry = entity ? plainField(*entity, UF::OBJECT_FIELD_ENTRY) : 0; entry != 0)
            key = cl::NameKey{.kind = cl::NameKey::Kind::Creature, .id = entry};
        else
            key = cl::NameKey{.kind = cl::NameKey::Kind::Creature, .id = cl::guidEntry(guid)};
    } else if (kind == cl::kGuidPet) {
        key = cl::NameKey{.kind = cl::NameKey::Kind::Pet, .id = cl::guidEntry(guid)};
    } else if (kind == cl::kGuidGameObject) {
        key = cl::NameKey{.kind = cl::NameKey::Kind::GameObject, .id = cl::guidEntry(guid)};
    }
    if (!key) {
        side.name = unknownName();
        return;
    }

    // Asked for only in the world; out of it there is nobody to answer.
    const bool canAsk = owner_.isInWorld();
    switch (key->kind) {
        case cl::NameKey::Kind::Player: {
            const auto& cache = owner_.getPlayerNameCache();
            if (auto it = cache.find(guid); it != cache.end()) {
                side.name = it->second;
                side.realm = owner_.getCachedPlayerRealm(guid);
                return;
            }
            if (canAsk) owner_.queryPlayerName(guid);
            break;
        }
        case cl::NameKey::Kind::Pet: {
            // 0x0074f720 case 2: the pet name cache by number (0x0067ea30),
            // never the unit's creature name. A record holds for a unit in
            // sight whose name timestamp (+0x118) is the record's (+0x58);
            // a different one, or no unit while the entry may wait, drops it
            // (0x0067a940) and asks again. A pet re-created with a new guid
            // (each teleport) keeps its number and is named at once (T601).
            const auto number = static_cast<uint32_t>(key->id);
            auto* spells = owner_.getSpellHandler();
            if (!spells) break;
            const auto entity = owner_.getEntityManager().getEntity(guid);
            const bool inSight = entity && entity->isUnit();
            if (const auto* rec = spells->petNameByNumber(number)) {
                if (inSight ? plainField(*entity, UF::UNIT_FIELD_PET_NAME_TIMESTAMP) == rec->stamp : !canAsk) {
                    side.name = rec->name;
                    return;
                }
                spells->dropPetNameByNumber(number);
            }
            if (canAsk) spells->requestPetName(guid, number);
            break;
        }
        case cl::NameKey::Kind::Creature: {
            const auto entry = static_cast<uint32_t>(key->id);
            const auto& cache = owner_.getCreatureInfoCache();
            if (auto it = cache.find(entry); it != cache.end()) {
                side.name = it->second.name;
                return;
            }
            if (canAsk) owner_.queryCreatureInfo(entry, guid);
            break;
        }
        case cl::NameKey::Kind::GameObject: {
            const auto entry = static_cast<uint32_t>(key->id);
            if (const auto* info = owner_.getCachedGameObjectInfo(entry)) {
                side.name = info->name;
                return;
            }
            if (canAsk) owner_.queryGameObjectInfo(entry, guid);
            break;
        }
        case cl::NameKey::Kind::Item:
            break;
    }
    if (!canAsk) {
        side.name = unknownName();
        return;
    }
    side.waiting = key;
}

void CombatLogFeed::itemNameOf(cl::Entry& entry, uint32_t itemId) {
    // 0x00750210: the item's name, asked for when it is not known.
    entry.suffix |= cl::suffix::kItem;
    entry.itemId = itemId;
    if (const auto* info = owner_.getItemInfo(itemId)) {
        entry.itemName = info->name;
        return;
    }
    if (!owner_.isInWorld()) {
        entry.itemName = unknownName();
        return;
    }
    owner_.ensureItemInfo(itemId);
    entry.itemWaiting = cl::NameKey{.kind = cl::NameKey::Kind::Item, .id = itemId};
}

void CombatLogFeed::setSide(cl::Party& side, uint64_t guid) {
    side.guid = guid;
    nameOf(side);
    side.flags = cl::unitFlags(*this, guid);
}

cl::Entry& CombatLogFeed::create(cl::Event event, uint64_t src, uint64_t dst, const SpellRow* rec) {
    cl::Entry& e = log_.create(event);
    // AttributesEx4 0x2000: a spell the log names no caster for.
    if (src != 0 && (rec == nullptr || (rec->attrEx4 & 0x2000u) == 0)) setSide(e.src, src);
    if (dst != 0) setSide(e.dst, dst);
    if (rec) {
        e.spellId = rec->id;
        e.filterSpellName = rec->name;
    }
    return e;
}

void CombatLogFeed::commit(uint32_t delayMs) {
    log_.commit(delayMs);
    const cl::Entry* held = log_.heldBy();
    if (!held) {
        heldSince_ = -1;
        return;
    }
    if (held->timeMs == heldSince_ || clientNowMs() - held->timeMs < 30000) return;
    heldSince_ = held->timeMs;
    for (const auto* key : {&held->src.waiting, &held->dst.waiting, &held->itemWaiting}) {
        if (*key) LOG_WARNING("Combat log: held for 30 s by a name of kind ", static_cast<int>((*key)->kind), ", id 0x",
                              std::hex, (*key)->id, std::dec);
    }
}

void CombatLogFeed::noteCombatText(const cl::Entry& e) {
    // 0x0074d430: every raise below sits behind one test - the record's other
    // side is this character. Each of these builders takes that guid second:
    // 0x00751c40's and 0x00752de0's second argument is the pair 0x00750660 and
    // 0x00752de0 compare, 0x00751b80's is the pair handed to 0x00750500 as its
    // `this` (0x00751c0c), and 0x00750860 compares its third argument, the
    // healed unit, while printing its second - so the column the interface
    // draws is what happens to the player, not what the player does to a mob.
    // The numbers over the world are the other feature, and they show both.
    //
    // The client raises these when it makes the record, before the entry's
    // names have necessarily arrived; they are raised here once the entry is
    // announced, which is the same place the log event goes out. An entry whose
    // name never arrives is dropped without one, and an entry held back for a
    // replay says its piece late - what the client's replay does not, since it
    // runs the same builders over records it is only remembering.
    //
    // Two builders compare the caster instead, and both of those raises are
    // about the caster itself: 0x007519e0 is the cast's own finish (called at
    // 0x0080ec6c out of 0x0080e1b0, and handed the guid read out of the cast
    // record at +0x14), and 0x00750b60's second raise is gated in the source
    // on the pair its caller hands it first - the caster's, read at 0x006d3383
    // - because that one is the power the caster pulled out of the other unit.
    const auto raise = [this](size_t type, std::vector<cl::Arg> payload) {
        std::vector<cl::Arg> args;
        args.reserve(payload.size() + 1);
        args.push_back(cl::Arg::str(kCombatTextTypes[type]));
        for (auto& arg : payload) args.push_back(std::move(arg));
        // 0x0081b530(0x1e4, ...): the type name first, then the payload, one
        // Lua value per conversion in the raiser's format string - which is
        // why the amounts go out as numbers. The interface compares them.
        owner_.fireAddonEventValues("COMBAT_TEXT_UPDATE", args);
    };

    // The unit the floating combat text follows (0x00ca1380, set by
    // CombatTextSetActiveUnit - the vehicle while the player drives one).
    // None until the interface names one, and then nothing is raised.
    const uint64_t follows = owner_.combatTextUnit();
    if (e.src.guid != 0 && e.src.guid == follows) {
        switch (e.event) {
            case cl::Event::SpellCastSuccess:
                // AttributesEx6 0x40 (the record's +0x28, the same word 0x00752710
                // reads at entry): the raise wants it set, and the buff of a spell
                // that has it set does not raise SPELL_AURA_START below.
                if (const auto rec = spell(e.spellId); rec && (rec->attrEx6 & 0x40u) != 0)
                    raise(0x1e, {cl::Arg::str(rec->name)});
                break;
            case cl::Event::SpellDrain:
            case cl::Event::SpellLeech:
            case cl::Event::SpellPeriodicDrain:
            case cl::Event::SpellPeriodicLeech:
                // 0x00750b60's second raise: what the caster kept, spelled as a
                // gain, and only a leech's is spelled as a periodic one.
                if (e.power.extraAmount != 0)
                    raise(e.event == cl::Event::SpellPeriodicLeech ? 0x1d : 0x1c,
                          {cl::Arg::num(e.power.extraAmount),
                           cl::Arg::str(powerToken(e.power.powerType))});
                break;
            default:
                break;
        }
    }

    if (e.dst.guid == 0 || e.dst.guid != follows) return;

    switch (e.event) {
        case cl::Event::SwingDamage:
        case cl::Event::RangeDamage:
        case cl::Event::SpellDamage:
        case cl::Event::SpellPeriodicDamage:
        case cl::Event::DamageShield:
        case cl::Event::DamageSplit: {
            // 0x00750660, and the same chain in the swing builder (a blocked
            // swing at 0x00751485, an absorbed one at 0x0075149f, a critical
            // hit at 0x007514b7, the plain hit at 0x007514c8): what took the
            // number off decides, and only one name goes out.
            // 0x00750557: the SPELL_ names come from the subevent, not from the
            // spell. Only a record the log filed as SpellDamage (9) gets them,
            // so a periodic hit - which the client files as 34 and this one
            // matches - reads as a plain one here too.
            const bool spell = e.event == cl::Event::SpellDamage;
            if (e.damage.resisted > 0)
                raise(spell ? 0x16 : 0x0a,
                      {cl::Arg::num(e.damage.amount), cl::Arg::num(e.damage.resisted)});
            else if (e.damage.blocked > 0)
                raise(spell ? 0x17 : 0x0b,
                      {cl::Arg::num(e.damage.amount), cl::Arg::num(e.damage.blocked)});
            else if (e.damage.absorbed > 0)
                raise(spell ? 0x18 : 0x0c,
                      {cl::Arg::num(e.damage.amount), cl::Arg::num(e.damage.absorbed)});
            else if (e.damage.critical)
                raise(spell ? 0x0d : 0x01, {cl::Arg::num(e.damage.amount)});
            else if (e.event == cl::Event::DamageShield)
                raise(0x27, {cl::Arg::num(e.damage.amount)});  // 0x00750660 tests 40, its own row
            else
                raise(spell ? 0x0e : 0x02, {cl::Arg::num(e.damage.amount)});
            if (e.event == cl::Event::DamageSplit)
                // 0x00752de0 raises its own name over the damage one, after
                // handing the record to 0x00750660: a split shows the piece and
                // the whole.
                raise(0x2a, {cl::Arg::num(e.damage.amount)});
            break;
        }
        case cl::Event::EnvironmentalDamage:
            // 0x00751150: RESIST with the amount and what was resisted, else
            // ABSORB with what was absorbed, else DAMAGE with the amount.
            if (e.damage.resisted != 0)
                raise(0x0a, {cl::Arg::num(e.damage.amount), cl::Arg::num(e.damage.resisted)});
            else if (e.damage.absorbed != 0)
                raise(0x0c, {cl::Arg::num(e.damage.amount), cl::Arg::num(e.damage.absorbed)});
            else
                raise(0x02, {cl::Arg::num(e.damage.amount)});
            break;
        case cl::Event::SwingMissed:
        case cl::Event::RangeMissed:
        case cl::Event::SpellMissed:
        case cl::Event::SpellPeriodicMissed:
        case cl::Event::DamageShieldMissed: {
            if (e.missType >= kMissCombatTypes.size() || kMissCombatTypes[e.missType] == 0) return;
            // The word alone, never the amount: 0x00751e1f and its two siblings
            // are the same decision made inside the spell damage builder for the
            // hit that got nothing through - it files the miss with the reason
            // the value says (resisted, then blocked, then absorbed), raises
            // SPELL_RESIST / SPELL_BLOCK / SPELL_ABSORB for a record logged as
            // SpellMissed and the plain word for any other, and raises nothing
            // when none of the three is set. 0x00750550's switch is that rule
            // with the reasons a dodge or a dodge-like one brings.
            raise(kMissCombatTypes[e.missType] +
                      (e.event == cl::Event::SpellMissed ? 0x0c : 0),
                  {});
            break;
        }
        case cl::Event::SpellHeal:
        case cl::Event::SpellPeriodicHeal: {
            // 0x00750860: the healer's name, the amount, and what was soaked
            // up when there was any. Periodic first, and a periodic heal is
            // never asked whether it was critical.
            const bool periodic = e.event == cl::Event::SpellPeriodicHeal;
            if (e.heal.absorbed != 0)
                raise(periodic ? 0x2c : (e.heal.critical ? 0x2d : 0x2e),
                      {cl::Arg::str(e.src.name.value_or(unknownName())),
                       cl::Arg::num(e.heal.amount), cl::Arg::num(e.heal.absorbed)});
            else
                raise(periodic ? 0x1b : (e.heal.critical ? 0x25 : 0x26),
                      {cl::Arg::str(e.src.name.value_or(unknownName())),
                       cl::Arg::num(e.heal.amount)});
            // Unported: 0x00750860 also stays quiet for a periodic heal whose
            // spell row says the next tick is more than thirty seconds off. The
            // row it reads is addressed from 0x00ad4830 and has not been named,
            // so a slow tick announces itself here where the client does not.
            break;
        }
        case cl::Event::SpellInterrupt: {
            // 0x007523d0, called at 0x006d3430: the guid pair compared is the one
            // read for the log entry itself (the effect's target), and what is
            // printed is the spell that was lost rather than the one that
            // stopped it - this record's extra spell, the second of the two the
            // builder was handed.
            const auto stopped = spell(e.extraSpellId);
            if (stopped && !stopped->name.empty())
                raise(0x00, {cl::Arg::str(stopped->name)});  // INTERRUPT
            break;
        }
        case cl::Event::SpellAuraApplied:
        case cl::Event::SpellAuraRemoved: {
            // 0x00752710: the aura's own unit is whose record this is (its guid
            // pair comes out of the object at +8), and the payload is the spell's
            // name alone. A dose is not told at all - 0x00752860, which makes the
            // applied/removed dose pair, raises nothing.
            const auto rec = spell(e.spellId);
            if (!rec || rec->name.empty()) break;
            const auto name = cl::Arg::str(rec->name);
            if (e.event == cl::Event::SpellAuraRemoved)
                raise(e.auraDebuff ? 0x20 : 0x1f, {name});
            else if (e.auraDebuff)
                raise(0x22, {name});
            else if ((rec->attrEx6 & 0x40u) == 0)
                raise(0x21, {name});
            break;
        }
        case cl::Event::SpellDispel:
        case cl::Event::SpellStolen: {
            // 0x00752930, called from 0x006ce2b0: the pair compared is the guid
            // read first out of the packet - the victim, which is the order this
            // client parses the packet in too - and the name is the aura that came
            // off, again the record's extra spell.
            const auto removed = spell(e.extraSpellId);
            if (removed && !removed->name.empty())
                raise(0x28, {cl::Arg::str(removed->name)});  // SPELL_DISPELLED
            break;
        }
        case cl::Event::SpellAuraBroken:
        case cl::Event::SpellAuraBrokenSpell: {
            // 0x00752a40, the same packet handler under the other opcode: a
            // control the damage ended carries the same name, and here the aura
            // spell is the record's own, the breaking spell its extra.
            const auto rec = spell(e.spellId);
            if (rec && !rec->name.empty())
                raise(0x28, {cl::Arg::str(rec->name)});  // SPELL_DISPELLED
            break;
        }
        case cl::Event::SpellExtraAttacks: {
            // 0x00752520, called at 0x006d33dd with the same pair read for the
            // entry: the spell's name and how many swings were added, which the
            // log carries as the record's amount.
            const auto rec = spell(e.spellId);
            if (rec && !rec->name.empty())
                raise(0x29, {cl::Arg::str(rec->name), cl::Arg::num(e.amount)});  // EXTRA_ATTACKS
            break;
        }
        case cl::Event::SpellEnergize:
        case cl::Event::SpellPeriodicEnergize:
            // 0x00750a90: the amount already divided by the power's divisor, and
            // the power's token after it.
            raise(e.event == cl::Event::SpellPeriodicEnergize ? 0x1d : 0x1c,
                  {cl::Arg::num(e.power.amount), cl::Arg::str(powerToken(e.power.powerType))});
            break;
        case cl::Event::SpellDrain:
        case cl::Event::SpellLeech:
        case cl::Event::SpellPeriodicDrain:
        case cl::Event::SpellPeriodicLeech:
            // 0x00750b60's first raise, for the unit the power came out of: the
            // same ENERGIZE name with the amount negated, and - as the code
            // stands - never the periodic spelling, whatever the subevent.
            if (e.power.amount != 0)
                raise(0x1c, {cl::Arg::num(-e.power.amount),
                             cl::Arg::str(powerToken(e.power.powerType))});
            break;
        default:
            // What is left is what the client raises somewhere this hook never
            // sees: FACTION, HONOR_GAINED and ARENA_POINTS_GAINED come out of the
            // reputation and honour paths (0x0050b6d0, 0x0050b8c0, 0x006d0e10)
            // and fill no combat log entry, the ENCHANTMENT pair has no raiser at
            // all, and SPELL_ACTIVE comes from the power bars (0x00530000), which
            // is the one raise this client already had.
            break;
    }
}

void CombatLogFeed::playerNameAnswered(uint64_t guid, const std::string& name, const std::string& realm,
                                       bool found) {
    log_.answer({.kind = cl::NameKey::Kind::Player, .id = guid}, found ? name : unknownName(),
                found ? realm : std::string{});
}
void CombatLogFeed::creatureAnswered(uint32_t entry, const std::string& name, bool found) {
    log_.answer({.kind = cl::NameKey::Kind::Creature, .id = entry}, found ? name : unknownName(), {});
}
void CombatLogFeed::gameObjectAnswered(uint32_t entry, const std::string& name, bool found) {
    log_.answer({.kind = cl::NameKey::Kind::GameObject, .id = entry}, found ? name : unknownName(), {});
}
void CombatLogFeed::petNameAnswered(uint32_t petNumber, const std::string& name, bool found) {
    log_.answer({.kind = cl::NameKey::Kind::Pet, .id = petNumber}, found ? name : unknownName(), {});
}
void CombatLogFeed::itemAnswered(uint32_t entry, const std::string& name, bool found) {
    log_.answer({.kind = cl::NameKey::Kind::Item, .id = entry}, found ? name : unknownName(), {});
}

// ---- The builders ----

void CombatLogFeed::swing(const AttackerStateUpdateData& d) {
    // 0x00754fd0: a swing that is a spell's is logged only when it hit.
    if (d.meleeSpellId != 0 && d.victimState != 1) return;
    // The first two sub-damages with a school, summed.
    int32_t absorbed = 0, resisted = 0;
    for (size_t i = 0; i < d.subDamages.size() && i < 2; ++i) {
        if (d.subDamages[i].schoolMask == 0) break;
        absorbed += static_cast<int32_t>(d.subDamages[i].absorbed);
        resisted += static_cast<int32_t>(d.subDamages[i].resisted);
    }
    if ((d.victimState == 1 || d.victimState == 5) && d.totalDamage != 0) {
        cl::Entry& e = create(cl::Event::SwingDamage, d.attackerGuid, d.targetGuid, nullptr);
        e.suffix |= cl::suffix::kDamage;
        e.damage.amount = d.totalDamage;
        e.damage.overkill = d.overkill;
        e.damage.school = d.subDamages.empty() ? 0u : d.subDamages.front().schoolMask;
        e.damage.resisted = resisted;
        e.damage.blocked = static_cast<int32_t>(d.blocked);
        e.damage.absorbed = absorbed;
        e.damage.critical = (d.hitInfo & 0x200u) != 0;
        e.damage.glancing = (d.hitInfo & 0x10000u) != 0;
        e.damage.crushing = (d.hitInfo & 0x20000u) != 0;
        commit();
        return;
    }
    uint32_t missType;
    if ((d.hitInfo & 0x10u) != 0) missType = cl::miss::kMiss;
    else if ((d.hitInfo & 0x20u) != 0) missType = cl::miss::kAbsorb;
    else if ((d.hitInfo & 0x80u) != 0) missType = cl::miss::kResist;
    else if (d.victimState == 2) missType = cl::miss::kDodge;
    else if (d.victimState == 3) missType = cl::miss::kParry;
    else if (d.victimState == 5) missType = cl::miss::kBlock;
    else if (d.victimState == 6) missType = cl::miss::kEvade;
    else if (d.victimState == 7) missType = cl::miss::kImmune;
    else if (d.victimState == 8) missType = cl::miss::kDeflect;
    else return;
    cl::Entry& e = create(cl::Event::SwingMissed, d.attackerGuid, d.targetGuid, nullptr);
    e.suffix |= cl::suffix::kMissType;
    e.missType = missType;
    if (missType == cl::miss::kAbsorb) {
        e.suffix |= cl::suffix::kMissAbsorbed;
        e.missAbsorbed = absorbed;
    } else if (missType == cl::miss::kResist) {
        e.suffix |= cl::suffix::kMissResisted;
        e.missResisted = resisted;
    } else if (missType == cl::miss::kBlock) {
        e.suffix |= cl::suffix::kMissBlocked;
        e.missBlocked = static_cast<int32_t>(d.blocked);
    }
    commit();
}

void CombatLogFeed::environmental(uint64_t victim, uint32_t type, int32_t damage, int32_t absorbed,
                                  int32_t resisted) {
    // 0x00751150 -> 0x0071c260.
    owner_.addPredictedHealth(victim, -damage);
    cl::Entry& e = create(cl::Event::EnvironmentalDamage, 0, victim, nullptr);
    e.suffix |= cl::suffix::kEnvironmental | cl::suffix::kDamage;
    e.environmentalType = type;
    e.damage.amount = damage;
    e.damage.school = environmentalSchool(type);
    e.damage.resisted = resisted;
    e.damage.absorbed = absorbed;
    commit();
}

void CombatLogFeed::spellMissed(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t missInfo,
                                bool damageShield, bool periodic) {
    if (missInfo == 0) return;
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Event event;
    if (periodic) event = cl::Event::SpellPeriodicMissed;
    else if (damageShield) event = cl::Event::DamageShieldMissed;
    else event = (rec->attrEx3 & 0x8000u) != 0 ? cl::Event::RangeMissed : cl::Event::SpellMissed;
    cl::Entry& e = create(event, src, dst, &*rec);
    // 0x0074d980, with no amount.
    e.suffix |= cl::suffix::kMissType;
    e.missType = missInfo;
    if (missInfo == cl::miss::kResist) e.suffix |= cl::suffix::kMissResisted;
    else if (missInfo == cl::miss::kBlock) e.suffix |= cl::suffix::kMissBlocked;
    else if (missInfo == cl::miss::kAbsorb) e.suffix |= cl::suffix::kMissAbsorbed;
    commit(replayDelay_);
}

void CombatLogFeed::spellDamage(uint64_t src, uint64_t dst, uint32_t spellId, int32_t damage, int32_t overkill,
                                uint32_t school, int32_t absorbed, int32_t resisted, int32_t blocked,
                                uint32_t hitFlags, bool periodic) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    const bool ranged = (rec->attrEx3 & 0x8000u) != 0;
    if (damage != 0) {
        // 0x00751c40 -> 0x00750660 -> 0x0071c260 on the unit hit.
        owner_.addPredictedHealth(dst, -damage);
        const cl::Event event = periodic ? cl::Event::SpellPeriodicDamage
                                         : (ranged ? cl::Event::RangeDamage : cl::Event::SpellDamage);
        cl::Entry& e = create(event, src, dst, &*rec);
        e.suffix |= cl::suffix::kDamage;
        e.damage.amount = damage;
        e.damage.overkill = overkill;
        e.damage.school = school;
        e.damage.resisted = resisted;
        e.damage.blocked = blocked;
        e.damage.absorbed = absorbed;
        e.damage.critical = (hitFlags & 2u) != 0;
        commit(replayDelay_);
        return;
    }
    // Nothing got through: what stopped it, timed now.
    const cl::Event event = periodic ? cl::Event::SpellPeriodicMissed
                                     : (ranged ? cl::Event::RangeMissed : cl::Event::SpellMissed);
    uint32_t missType;
    if (absorbed != 0) missType = cl::miss::kAbsorb;
    else if (blocked != 0) missType = cl::miss::kBlock;
    else if (resisted != 0) missType = cl::miss::kResist;
    else return;
    cl::Entry& e = create(event, src, dst, &*rec);
    e.suffix |= cl::suffix::kMissType;
    e.missType = missType;
    if (missType == cl::miss::kAbsorb) {
        e.suffix |= cl::suffix::kMissAbsorbed;
        e.missAbsorbed = absorbed;
    } else if (missType == cl::miss::kBlock) {
        e.suffix |= cl::suffix::kMissBlocked;
        e.missBlocked = blocked;
    } else {
        e.suffix |= cl::suffix::kMissResisted;
        e.missResisted = resisted;
    }
    commit();
}

void CombatLogFeed::damageSplit(uint64_t src, uint64_t dst, uint32_t spellId, int32_t damage, int32_t overkill,
                                uint32_t school, int32_t absorbed, int32_t resisted, int32_t blocked,
                                uint32_t hitFlags) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    // 0x00752de0 -> 0x00750660 -> 0x0071c260.
    owner_.addPredictedHealth(dst, -damage);
    cl::Entry& e = create(cl::Event::DamageSplit, src, dst, &*rec);
    e.suffix |= cl::suffix::kDamage;
    e.damage.amount = damage;
    e.damage.overkill = overkill;
    e.damage.school = school;
    e.damage.resisted = resisted;
    e.damage.blocked = blocked;
    e.damage.absorbed = absorbed;
    e.damage.critical = (hitFlags & 2u) != 0;
    commit(replayDelay_);
}

void CombatLogFeed::spellHeal(uint64_t src, uint64_t dst, uint32_t spellId, int32_t heal, int32_t overheal,
                              int32_t absorbed, bool critical, bool periodic) {
    if (heal == 0 && overheal == 0 && absorbed == 0) return;
    // 0x00751f70: the healed unit's predicted health, before the spell is
    // looked at.
    owner_.addPredictedHealth(dst, heal);
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Entry& e = create(periodic ? cl::Event::SpellPeriodicHeal : cl::Event::SpellHeal, src, dst, &*rec);
    e.suffix |= cl::suffix::kHeal;
    e.heal.amount = heal;
    e.heal.overhealing = overheal;
    e.heal.absorbed = absorbed;
    e.heal.critical = critical;
    commit(replayDelay_);
}

void CombatLogFeed::spellEnergize(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t powerType,
                                  int32_t amount, bool periodic) {
    if (amount == 0) return;
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Entry& e =
        create(periodic ? cl::Event::SpellPeriodicEnergize : cl::Event::SpellEnergize, src, dst, &*rec);
    e.suffix |= cl::suffix::kEnergize;
    e.power.amount = amount / powerDivisor(powerType);
    e.power.powerType = powerType;
    commit(replayDelay_);
}

void CombatLogFeed::spellDrain(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t powerType,
                               uint32_t amount, float multiplier, bool periodic) {
    // Happiness is the pet's, told in chat (0x0050bbf0), not logged.
    if (amount == 0 || powerType == 4) return;
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    const int32_t extra = roundHalfAway(static_cast<float>(static_cast<int32_t>(amount)) * multiplier);
    cl::Event event;
    if (extra != 0) event = periodic ? cl::Event::SpellPeriodicLeech : cl::Event::SpellLeech;
    else event = periodic ? cl::Event::SpellPeriodicDrain : cl::Event::SpellDrain;
    cl::Entry& e = create(event, src, dst, &*rec);
    const int32_t div = powerDivisor(powerType);
    e.suffix |= cl::suffix::kDrain;
    e.power.amount = static_cast<int32_t>(amount) / div;
    e.power.powerType = powerType;
    e.power.extraAmount = extra / div;
    commit(replayDelay_);
}

void CombatLogFeed::instakill(uint64_t src, uint64_t dst, uint32_t spellId) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    create(cl::Event::SpellInstakill, src, dst, &*rec);
    commit();
}

void CombatLogFeed::summon(uint64_t src, uint64_t dst, uint32_t spellId) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    create(cl::guidKind(dst) == cl::kGuidGameObject ? cl::Event::SpellCreate : cl::Event::SpellSummon, src, dst,
           &*rec);
    commit();
}

void CombatLogFeed::resurrect(uint64_t src, uint64_t dst, uint32_t spellId) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    create(cl::Event::SpellResurrect, src, dst, &*rec);
    commit();
}

void CombatLogFeed::interrupt(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t interrupted) {
    const auto rec = spell(spellId);
    const auto stopped = spell(interrupted);
    if (!rec || !rec->shown() || !stopped || !stopped->shown()) return;
    cl::Entry& e = create(cl::Event::SpellInterrupt, src, dst, &*rec);
    e.suffix |= cl::suffix::kExtraSpell;
    e.extraSpellId = interrupted;
    commit();
    // 0x007523d0: SpellMechanic 26's floater over the one interrupted.
    if (auto* combat = owner_.getCombatHandler()) combat->addInterruptFloater(dst, src, spellId);
}

void CombatLogFeed::extraAttacks(uint64_t src, uint64_t dst, uint32_t spellId, int32_t count) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown() || count == 0) return;
    cl::Entry& e = create(cl::Event::SpellExtraAttacks, src, dst, &*rec);
    e.suffix |= cl::suffix::kAmount;
    e.amount = count;
    commit(replayDelay_);
}

void CombatLogFeed::durabilityDamage(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t itemId) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Entry& e = create(cl::Event::SpellDurabilityDamage, src, dst, &*rec);
    itemNameOf(e, itemId);
    commit();
}

void CombatLogFeed::durabilityDamageAll(uint64_t src, uint64_t dst, uint32_t spellId) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    create(cl::Event::SpellDurabilityDamageAll, src, dst, &*rec);
    commit();
}

void CombatLogFeed::aura(uint64_t unit, uint64_t caster, uint32_t spellId, bool debuff, bool applied) {
    // Not on the dead, unless it is put on them; not a passive one, and not
    // one AttributesEx6 0x400 keeps out.
    if (!applied) {
        const auto entity = owner_.getEntityManager().getEntity(unit);
        if (!entity || plainField(*entity, UF::UNIT_FIELD_HEALTH) == 0) return;
    }
    const auto rec = spell(spellId);
    if (!rec || !rec->shown() || (rec->attr & 0x40u) != 0 || (rec->attrEx6 & 0x400u) != 0) return;
    cl::Entry& e = create(applied ? cl::Event::SpellAuraApplied : cl::Event::SpellAuraRemoved, caster, unit, &*rec);
    e.suffix |= cl::suffix::kAuraType;
    e.auraDebuff = debuff;
    commit();
    // 0x00752710 -> 0x0074db80 as it lands: the spell's mechanic floaters.
    if (applied)
        if (auto* combat = owner_.getCombatHandler()) combat->addMechanicFloaters(unit, caster, spellId);
}

void CombatLogFeed::auraDose(uint64_t unit, uint64_t caster, uint32_t spellId, uint32_t before, uint32_t after,
                             bool debuff) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown() || rec->stackAmount <= 1) return;
    cl::Entry& e = create(after <= before ? cl::Event::SpellAuraRemovedDose : cl::Event::SpellAuraAppliedDose,
                          caster, unit, &*rec);
    e.suffix |= cl::suffix::kAuraType | cl::suffix::kAuraAmount;
    e.auraDebuff = debuff;
    e.auraAmount = static_cast<int32_t>(after);
    commit();
}

void CombatLogFeed::auraRefresh(uint64_t unit, uint64_t caster, uint32_t spellId, bool debuff) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown() || (rec->attr & 0x40u) != 0 || (rec->attrEx6 & 0x400u) != 0) return;
    cl::Entry& e = create(cl::Event::SpellAuraRefresh, caster, unit, &*rec);
    e.suffix |= cl::suffix::kAuraType;
    e.auraDebuff = debuff;
    commit();
    // 0x00752ba0 -> 0x0074db80.
    if (auto* combat = owner_.getCombatHandler()) combat->addMechanicFloaters(unit, caster, spellId);
}

void CombatLogFeed::dispel(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t auraSpell, bool debuff,
                           bool stolen) {
    const auto rec = spell(spellId);
    const auto removed = spell(auraSpell);
    if (!rec || !rec->shown() || !removed || !removed->shown()) return;
    cl::Entry& e = create(stolen ? cl::Event::SpellStolen : cl::Event::SpellDispel, src, dst, &*rec);
    e.suffix |= cl::suffix::kExtraSpell | cl::suffix::kAuraType;
    e.extraSpellId = auraSpell;
    e.auraDebuff = debuff;
    commit(replayDelay_);
}

void CombatLogFeed::auraBroken(uint64_t src, uint64_t dst, uint32_t breakerSpell, uint32_t auraSpell,
                               bool debuff) {
    std::optional<SpellRow> breaker;
    if (breakerSpell != 0) {
        breaker = spell(breakerSpell);
        if (!breaker || !breaker->shown()) return;
    }
    const auto rec = spell(auraSpell);
    if (!rec || !rec->shown()) return;
    // The breaking spell can keep its caster out of the log too.
    const uint64_t from = (breaker && (breaker->attrEx4 & 0x2000u) != 0) ? 0 : src;
    cl::Entry& e =
        create(breakerSpell != 0 ? cl::Event::SpellAuraBrokenSpell : cl::Event::SpellAuraBroken, from, dst, &*rec);
    if (breakerSpell != 0) {
        e.suffix |= cl::suffix::kExtraSpell;
        e.extraSpellId = breakerSpell;
    }
    e.suffix |= cl::suffix::kAuraType;
    e.auraDebuff = debuff;
    commit();
}

void CombatLogFeed::damageShield(uint64_t src, uint64_t dst, uint32_t spellId, int32_t damage, int32_t overkill,
                                 uint32_t school) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    // 0x00752c90 -> 0x0071c260 on the one the shield struck.
    owner_.addPredictedHealth(dst, -damage);
    cl::Entry& e = create(cl::Event::DamageShield, src, dst, &*rec);
    e.suffix |= cl::suffix::kDamage;
    e.damage.amount = damage;
    e.damage.overkill = overkill;
    e.damage.school = school;
    commit();
}

void CombatLogFeed::unitDied(uint64_t unit) {
    const auto entity = owner_.getEntityManager().getEntity(unit);
    if (!entity) return;
    const auto& cache = owner_.getCreatureInfoCache();
    const auto info = cache.find(plainField(*entity, UF::OBJECT_FIELD_ENTRY));
    // 0x00718a90: a player always; a creature only once its template is
    // known, and not one whose template says so (type flag 0x400).
    if (entity->getType() != ObjectType::PLAYER &&
        (info == cache.end() || (info->second.typeFlags & 0x400u) != 0))
        return;
    // 0x00752ed0: a gas cloud dissipates. UNIT_DESTROYED is chosen only for a
    // summoning spell its lookup failed to find, which never comes to pass.
    const bool gasCloud = info != cache.end() && info->second.creatureType == 13;
    create(gasCloud ? cl::Event::UnitDissipates : cl::Event::UnitDied, 0, unit, nullptr);
    commit();
}

void CombatLogFeed::buildingDamage(uint64_t src, uint64_t building, uint32_t spellId, int32_t amount) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Entry& e = create(cl::Event::SpellBuildingDamage, src, building, &*rec);
    e.suffix |= cl::suffix::kDamage;
    e.damage.amount = amount;
    // The spell's own SchoolMask (+0x284 of the record the builder reads).
    owner_.loadSpellNameCache();
    if (auto it = owner_.spellNameCacheRef().find(spellId); it != owner_.spellNameCacheRef().end())
        e.damage.school = it->second.schoolMask;
    commit();
}

void CombatLogFeed::buildingHeal(uint64_t src, uint64_t building, uint32_t spellId, int32_t amount) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Entry& e = create(cl::Event::SpellBuildingHeal, src, building, &*rec);
    e.suffix |= cl::suffix::kHeal;
    e.heal.amount = amount;
    commit();
}

void CombatLogFeed::castStart(uint64_t caster, uint32_t spellId, uint32_t castFlags) {
    if ((castFlags & 1u) != 0) return;  // 0x00806700: not a pending cast's own start
    const auto entity = owner_.getEntityManager().getEntity(caster);
    const auto rec = spell(spellId);
    if (!entity || !entity->isUnit() || !rec || rec->castHidden()) return;
    // Only a cast that takes time starts (the unit's cast time, 0x007ff180).
    if (!owner_.getSpellHandler() || !owner_.getSpellHandler()->hasCastTime(spellId, *entity)) return;
    create(cl::Event::SpellCastStart, caster, 0, &*rec);
    commit();
}

void CombatLogFeed::castGo(const SpellGoData& go) {
    const auto rec = spell(go.spellId);
    auto& em = owner_.getEntityManager();
    // 0x007519e0: a cast with no cast time succeeds; one with a cast time has
    // already started.
    if ((go.castFlags & 1u) == 0 || (rec && (rec->attrEx7 & 0x80000000u) != 0)) {
        const auto entity = em.getEntity(go.casterUnit);
        if (entity && entity->isUnit() && rec && !rec->castHidden() && !rec->opensLock() &&
            owner_.getSpellHandler() && !owner_.getSpellHandler()->hasCastTime(go.spellId, *entity)) {
            create(cl::Event::SpellCastSuccess, go.casterUnit, go.targetGuid, &*rec);
            commit();
        }
    } else if (rec && (rec->attrEx6 & 0x40u) != 0 && go.casterGuid != 0 &&
               go.casterGuid == owner_.combatTextUnit()) {
        // 0x0074d700 (0x0080ea26): a cast that took time, of the unit the
        // combat text follows (the packet's first guid), says itself in it
        // when AttributesEx6 0x40 is set - COMBAT_TEXT_UPDATE("SPELL_CAST",
        // name) under "%s%s", with no log entry.
        owner_.fireAddonEventValues("COMBAT_TEXT_UPDATE", {cl::Arg::str("SPELL_CAST"), cl::Arg::str(rec->name)});
    }
    if (go.missTargets.empty()) return;
    // The misses' source: the first guid where it is a unit or a game object,
    // else the caster.
    uint64_t src = go.casterUnit;
    if (const auto first = em.getEntity(go.casterGuid);
        first && (first->isUnit() || first->getType() == ObjectType::GAMEOBJECT))
        src = go.casterGuid;
    // At once only for a spell with no Speed whose AttributesEx2 lacks 0x80
    // (0x0080e1b0 -> 0x00751b80); any other's are written as its missile
    // lands, for the unit it lands on (0x00702fc0, 0x00700e20 -> 0x00751b80,
    // GameHandler::fireSpellMissileMiss), with no reflected result - and
    // never where no missile flies.
    if (!rec || rec->speed != 0.0f || (rec->attrEx2 & 0x80u) != 0) return;
    for (const SpellGoMissEntry& m : go.missTargets) {
        spellMissed(src, m.targetGuid, go.spellId, m.missType, false, false);
        // A reflected spell that missed its caster on the way back: to the
        // cast's unit (0x0080eb2a).
        if (m.missType == cl::miss::kReflect && m.reflectResult != 0)
            spellMissed(src, go.casterUnit, go.spellId, m.reflectResult, false, false);
    }
}

void CombatLogFeed::castFailed(uint32_t spellId, const std::string& text) {
    if (text.empty()) return;
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Entry& e = create(cl::Event::SpellCastFailed, owner_.getPlayerGuid(), 0, &*rec);
    e.suffix |= cl::suffix::kFailedType;
    e.failedType = text;
    commit();
}

void CombatLogFeed::partyKill(uint64_t killer, uint64_t victim) {
    create(cl::Event::PartyKill, killer, victim, nullptr);
    commit();
}

void CombatLogFeed::procResist(uint64_t src, uint64_t dst, uint32_t spellId) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    cl::Entry& e = create(cl::Event::SpellMissed, src, dst, &*rec);
    e.suffix |= cl::suffix::kMissType | cl::suffix::kMissResisted;
    e.missType = cl::miss::kResist;
    commit();
}

void CombatLogFeed::dispelFailed(uint64_t src, uint64_t dst, uint32_t spellId, const std::vector<uint32_t>& failed) {
    const auto rec = spell(spellId);
    if (!rec || !rec->shown()) return;
    for (uint32_t held : failed) {
        const auto aura = spell(held);
        if (!aura || !aura->shown()) continue;
        cl::Entry& e = create(cl::Event::SpellDispelFailed, src, dst, &*rec);
        e.suffix |= cl::suffix::kExtraSpell;
        e.extraSpellId = held;
        commit();
    }
}

void CombatLogFeed::enchantment(uint64_t target, uint64_t caster, uint32_t itemId, uint32_t enchantId) {
    // The SpellItemEnchantment row, unless its flag 2 keeps it out.
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return;
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded()) return;
    const int32_t row = dbc->findRecordById(enchantId);
    if (row < 0) return;
    const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("SpellItemEnchantment")
                                                        : nullptr;
    const uint32_t flagsField = layout ? layout->tryField("Flags") : 0xFFFFFFFFu;
    if (flagsField < dbc->getFieldCount() && (dbc->getUInt32(static_cast<uint32_t>(row), flagsField) & 2u) != 0)
        return;
    cl::Entry& e = create(caster == 0 ? cl::Event::EnchantRemoved : cl::Event::EnchantApplied, caster, target, nullptr);
    e.suffix |= cl::suffix::kEnchantName;
    e.enchantName = owner_.getEnchantName(enchantId);
    itemNameOf(e, itemId);
    commit();
}

}  // namespace wowee::game
