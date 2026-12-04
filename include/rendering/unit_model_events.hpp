#pragma once

// What a unit's model events play, as the client's unit callback plays them.
//
// A unit's model, and the mount model it rides (0x0073d5d0), call the unit
// back with each event its animation passes (0x00824060 -> 0x00734a40 ->
// 0x00732650). Of what that callback does, the sounds of the unit's
// CreatureSoundData:
//
//   $FD1..$FD5   the row's Fidget sound 1..5, once, two yards over the unit
//                (0x007471a0 -> 0x007462e0);
//   $WNG, $WGG   its WingFlap and WingGlide sound, and $FDX its Stand
//                sound for any unit but the active player - each by the
//                slot's chance (0x00747310, 0x00adb5d8), Stand at most once
//                in ten seconds of all units;
//   $BRT, $SCD,  its Birth, SpellCastDirected, Submerge and Submerged
//   $SMG, $SMD   sound, once, where the event is.
//
// The row is the unit's display's: CreatureDisplayInfo SoundID, else its
// CreatureModelData's (+0x974, set by 0x0072d940). The fidgets and the
// slots read it through 0x0071a3f0, which takes the row's
// CreatureSoundDataIDPet in its place while the unit has a
// UNIT_FIELD_PETNUMBER.
//
// And $FSD, a footfall (0x00747240 -> 0x004cf170): the row's footstep id
// (CreatureSoundData +0x24) and the ground the unit stands on pick a
// FootstepTerrainLookup sound - its splash where the foot is in water - see
// FootstepTerrainSounds.
//
// And $CSD (0x00746d60(data, 1, -1)): the SoundEntries row the event's data
// names, as the unit's own voice line - nothing while
// Sound_EnableEmoteSounds is off, nothing of a pet while
// Sound_EnablePetSounds is. A character model's laugh, roar and cry ride
// its emote animations this way; EmotesTextSound has no rows for them.

#include "audio/play_limit.hpp"
#include "rendering/melee_sound.hpp"

#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wowee::rendering::unit_event {

/// Four characters read as a little-endian word, as the client compares them.
constexpr uint32_t fourCC(const char (&s)[5]) {
    return static_cast<uint32_t>(static_cast<uint8_t>(s[0])) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[3])) << 24);
}

enum class Kind : uint8_t {
    None,
    /// CreatureSoundData Fidget[index], over the unit (0x007462e0).
    Fidget,
    /// A creature sound slot, by its chance (0x00747310).
    Slot,
    /// A CreatureSoundData column of the display's own row, at the event.
    AtEvent,
    /// A footfall, by the ground under the unit (0x00747240).
    Footstep,
    /// $DTH: the body meeting the ground (0x00746610).
    DeathThud,
    /// $BTH: a breath let out (unit_breath.hpp).
    Breath,
    /// $CSD: the SoundEntries row in the event's data, said as the unit's
    /// own voice under the emote gates (0x00746d60 with its emote flag) -
    /// the laugh, roar and cry of a player's emote animation.
    EmoteVoice,
    /// $ESD: the sound of the Emotes row the unit's UNIT_NPC_EMOTESTATE
    /// names, once where the event is (0x00746ad0).
    EmoteStateSound,
    /// $TRD: a player's trade-skill sound - the AnimEventSoundID of the
    /// spell its cast shows, a yard over it (0x00732650 -> 0x00763570, only
    /// for a player object). The anvil and pick of Blacksmithing and Mining.
    CastAnimSound,
};

/// Emotes.dbc (3.3.5a): 4 EmoteSpecProc, 6 EventSoundID (0x00746ad0 reads
/// +0x10 and +0x18).
constexpr uint32_t kEmoteSpecProcColumn = 4;
constexpr uint32_t kEmoteSoundColumn = 6;
/// The sound an emote state's $ESD plays: its row's, only for a row whose
/// EmoteSpecProc is 2 (0x00746ad0); 0 for none.
constexpr uint32_t emoteStateSound(uint32_t specProc, uint32_t soundId) {
    return specProc == 2 ? soundId : 0u;
}

struct Action {
    Kind kind = Kind::None;
    /// Fidget: 0..4. Slot: the slot. AtEvent: the column.
    uint32_t index = 0;
};

/// The creature sound slots 0x00747310 is asked to play by an event.
constexpr uint32_t kSlotStand = 5;      ///< $FDX
constexpr uint32_t kSlotWingFlap = 7;   ///< $WNG
constexpr uint32_t kSlotWingGlide = 10; ///< $WGG

/// Which CreatureSoundData row a unit's slots, fidgets, footfalls and loop are
/// read from (0x0071a3f0): its mount's (+0x978, the mount display's by
/// 0x007195d0) while it rides one that has a row; else its own display's
/// (+0x974), or the pet row that one names while the unit has a pet number.
enum class SoundRow { Mount, Own, Pet };
constexpr SoundRow soundRowOf(bool mountHasRow, uint32_t petNumber, int32_t petRow) {
    if (mountHasRow) return SoundRow::Mount;
    return petNumber != 0 && petRow > 0 ? SoundRow::Pet : SoundRow::Own;
}

/// The slots a jump's own sound is, asked outright (0x0073ed10, 0x0073d2b0):
/// as the unit leaves the ground, and as it comes down again - a jump, a
/// take-off into flight and a landing out of it. Only 30 of the 1306
/// CreatureSoundData rows name either: 25 of those the universal flying
/// mount's (SoundEntries 10905 take-off, 10904 landing), and no player's -
/// a character on foot and on a flying mount alike is silent here.
constexpr uint32_t kSlotJumpStart = 11;
constexpr uint32_t kSlotJumpEnd = 12;

/// The slot a unit's reaction asks of it, rather than one of its model's
/// events: SMSG_AI_REACTION with a reaction of HATE (0) asks slot 8, and the
/// table names the column it reads PreAggro (`GhostWolfPreAggro1', the same
/// line an aggro would answer with). Only the ask is this slot's own - the
/// UNFRIENDLY reaction (2) is a voice line, not a sound slot, and 0x00716b10
/// takes it to `voiceColumn(kVoiceKindAggro)` instead.
constexpr uint32_t kSlotAlert = 8;

/// CreatureSoundData columns (3.3.5a, 38 of them).
/// The voice lines a unit says, by the kind they are asked as (0x007474b0),
/// and the column of the unit's own CreatureSoundData row each reads. None of
/// them is a sound slot: no chance is rolled, and the pet row that stands in
/// for the slots (0x0071a3f0) does not stand in here. Kind 3 is asked by
/// nothing and says nothing, and kind 4 is the only kind asked of a pet while
/// Sound_EnablePetSounds is off.
constexpr uint32_t kVoiceKindAggro = 0, kVoiceKindOrder = 1, kVoiceKindKill = 2, kVoiceKindDeath = 4;
constexpr uint32_t kVoiceColumnNone = 0xFFFFFFFF;
constexpr uint32_t voiceColumn(uint32_t kind) {
    switch (kind) {
    case kVoiceKindAggro: return 10;  ///< +0x28, as it takes a dislike
    case kVoiceKindOrder: return 29;  ///< +0x74, as a pet awaits its order
    case kVoiceKindKill:  return 28;  ///< +0x70, as a pet is set on its target
    case kVoiceKindDeath: return 6;   ///< +0x18, as it dies
    default: return kVoiceColumnNone;
    }
}
constexpr uint32_t kColumnFootstep = 9;  ///< +0x24, FootstepTerrainLookup's CreatureFootstepID
constexpr uint32_t kColumnFidget0 = 14;
/// The line a pet says as it is sent off, which SMSG_PET_DISMISS_SOUND asks for
/// outright (0x00716c00): of 1306 rows 6 name one, all a warlock's voidpets
/// (`A_Imp_Dismiss', `A_SUCCUBUS_DISMISS', `A_DOOMGUARD_DISMISS01',
/// `A_VOIDWALKER_DISMISS'), and the 7th - row 2257 - names a test clip.
constexpr uint32_t kColumnPetDismiss = 30;
constexpr uint32_t kColumnBirth = 33;
constexpr uint32_t kColumnSpellCastDirected = 34;
constexpr uint32_t kColumnSubmerge = 35;
constexpr uint32_t kColumnSubmerged = 36;
constexpr uint32_t kColumnPetRow = 37;  ///< CreatureSoundDataIDPet
constexpr uint32_t kColumnCount = 38;

/// LoopSoundID (+0x60): a positional loop on the unit while it lives
/// (0x007467f0). 141 rows name one.
constexpr uint32_t kColumnLoop = 24;
/// How long the loop takes to fade once the unit dies or feigns death
/// (0x007467f0 -> 0x004c6390 with 0.5).
constexpr float kLoopFadeOutSeconds = 0.5f;
/// 0x007467f0's test: alive, not feigning death (UNIT_FIELD_FLAGS_2 0x1),
/// and a loop in its sound row.
constexpr bool loopSoundWanted(uint32_t health, uint32_t flags2, uint32_t loopSound) {
    return health > 0 && (flags2 & 0x1u) == 0 && loopSound != 0;
}
/// 0x004cfe00: a sound is not started where the same SoundEntries row
/// already plays within this many square yards of it.
constexpr float kSameSoundNearSq = 6.0f;
/// The model events that let a unit's queued missiles go (0x00732650 ->
/// 0x00715a50): a spell cast's hand or target point ($CSL, $CSR, $CST) and a
/// bow's release ($BWR).
constexpr uint32_t kEventCastLeft = 0x4C534324u;   ///< $CSL
constexpr uint32_t kEventCastRight = 0x52534324u;  ///< $CSR
constexpr uint32_t kEventCastTarget = 0x54534324u; ///< $CST
constexpr uint32_t kEventBowRelease = 0x52574224u; ///< $BWR
[[nodiscard]] constexpr bool releasesQueuedMissiles(uint32_t eventId) {
    return eventId == kEventCastLeft || eventId == kEventCastRight || eventId == kEventCastTarget ||
           eventId == kEventBowRelease;
}

/// What an event of a unit's model does with its sounds.
constexpr Action classify(uint32_t eventId) {
    for (uint32_t i = 0; i < 5; ++i) {
        const char name[5] = {'$', 'F', 'D', static_cast<char>('1' + i), 0};
        if (eventId == fourCC(name)) return {Kind::Fidget, i};
    }
    if (eventId == fourCC("$WNG")) return {Kind::Slot, kSlotWingFlap};
    if (eventId == fourCC("$WGG")) return {Kind::Slot, kSlotWingGlide};
    if (eventId == fourCC("$FDX")) return {Kind::Slot, kSlotStand};
    if (eventId == fourCC("$BRT")) return {Kind::AtEvent, kColumnBirth};
    if (eventId == fourCC("$SCD")) return {Kind::AtEvent, kColumnSpellCastDirected};
    if (eventId == fourCC("$SMG")) return {Kind::AtEvent, kColumnSubmerge};
    if (eventId == fourCC("$SMD")) return {Kind::AtEvent, kColumnSubmerged};
    if (eventId == fourCC("$FSD")) return {Kind::Footstep, kColumnFootstep};
    if (eventId == fourCC("$DTH")) return {Kind::DeathThud, 0};
    if (eventId == fourCC("$BTH")) return {Kind::Breath, 0};
    if (eventId == fourCC("$CSD")) return {Kind::EmoteVoice, 0};
    if (eventId == fourCC("$ESD")) return {Kind::EmoteStateSound, 0};
    if (eventId == fourCC("$TRD")) return {Kind::CastAnimSound, 0};
    return {};
}

/// The events a unit's model hands on: those with sounds of their own, those
/// that let its missiles go, and a melee swing's (0x00756240).
constexpr bool handedOn(uint32_t eventId) {
    return classify(eventId).kind != Kind::None || releasesQueuedMissiles(eventId) ||
           melee_sound::isMeleeEvent(eventId);
}

/// Whether a sequence passes an event (0x00830fb0). The body's passes every one;
/// one on a bone of its own - a unit's upper body - those on the bones under it,
/// not on the bone itself, and those on a bone that hangs on nothing.
template <typename ParentOf>
[[nodiscard]] constexpr bool passesOnBone(int sequenceBone, int eventBone, ParentOf&& parentOf) {
    if (sequenceBone <= 0) return true;
    int bone = parentOf(eventBone);
    if (bone < 0) return true;
    while (bone >= 0 && bone != sequenceBone) bone = parentOf(bone);
    return bone >= 0;
}

/// The CreatureSoundData column a slot plays (0x007461e0), 0 for none.
constexpr uint32_t slotColumn(uint32_t slot) {
    switch (slot) {
    case 0: return 1;    // Exertion
    case 1: return 2;    // ExertionCritical
    case 2:
    case 13: return 3;   // Injury
    case 3: return 4;    // InjuryCritical
    case 4: return 7;    // Stun
    case 5: return 8;    // Stand
    case 7: return 11;   // WingFlap
    case 8: return 13;   // Alert
    case 9: return 5;    // InjuryCrushingBlow
    case 10: return 12;  // WingGlide
    case kSlotJumpStart: return 26;  // JumpStart
    case kSlotJumpEnd: return 27;    // JumpEnd
    default: return 0;
    }
}

/// The slots' chances, out of 100 (0x00adb5d8).
constexpr uint32_t slotChance(uint32_t slot) {
    constexpr uint32_t kChance[13] = {70, 100, 60, 100, 100, 40, 100, 100, 100, 100, 100, 100, 100};
    return slot < 13 ? kChance[slot] : 0;
}

/// A player's (0x007631a0): the exertions and the injuries half as often
/// (0x00adba74).
constexpr uint32_t playerSlotChance(uint32_t slot) {
    return slot == 0 ? 35 : slot == 2 ? 30 : slotChance(slot);
}

/// Whether a slot plays for a 32-bit random draw: the draw times 101, its
/// high word, no more than the chance (0x00747310) - so 40 plays 41 times in
/// 101, and 100 always.
constexpr bool slotPlays(uint32_t chance, uint32_t random32) {
    const auto roll = static_cast<uint32_t>((static_cast<uint64_t>(random32) * 101u) >> 32);
    return roll <= chance;
}

/// The slots a melee hit asks for: the attacker's exertion as the hit
/// arrives (0x00755130), the target's injury as it lands (0x00755e40).
constexpr uint32_t kSlotExertion = 0, kSlotExertionCritical = 1, kSlotInjury = 2, kSlotInjuryCritical = 3,
                   kSlotInjuryCrushingBlow = 9;

/// The play type a slot's sound is counted as (0x00746b30): the exertions
/// 9, the injuries 11 - 15 and 16 for a creature whose cache's type flags
/// have 0x20, which is heard over more of them; the rest uncounted.
constexpr uint32_t kCreatureTypeFlagMoreAudible = 0x20;
constexpr audio::PlayLimit slotPlayType(uint32_t slot, bool moreAudible) {
    switch (slot) {
    case kSlotExertion:
    case kSlotExertionCritical:
        return moreAudible ? audio::PlayLimit::ExertionAudible : audio::PlayLimit::Exertion;
    case kSlotInjury:
    case kSlotInjuryCritical:
    case kSlotInjuryCrushingBlow:
        return moreAudible ? audio::PlayLimit::InjuryAudible : audio::PlayLimit::Injury;
    default:
        return audio::PlayLimit::None;
    }
}

/// A player's: the active player's own injuries are counted apart (0x007631a0).
constexpr audio::PlayLimit playerSlotPlayType(uint32_t slot, bool self) {
    const audio::PlayLimit type = slotPlayType(slot, false);
    return self && type == audio::PlayLimit::Injury ? audio::PlayLimit::OwnInjury : type;
}
/// Where it is heard from: this far over the player's feet (0x007631a0).
constexpr float kPlayerSlotHeight = 2.0f;

/// $FDX's Stand sound: at most once in this long, of every unit (0x00ca12d4).
constexpr uint32_t kStandSoundIntervalMs = 10000;
constexpr bool standSoundDue(uint32_t nowMs, uint32_t lastMs) {
    return static_cast<int32_t>(nowMs - lastMs - kStandSoundIntervalMs) >= 0;
}

/// A slot's sound for the active player, with the listener at the
/// character (Sound_ListenerAtCharacter, default 1): where the listener is,
/// at this much of its volume (0x00747310).
constexpr float kListenerAtCharacterVolume = 0.65f;

/// The fidgets: two yards over the unit (0x007462e0).
constexpr float kFidgetHeight = 2.0f;

/// The footfall sounds by creature footstep id and ground (0x004cf990
/// builds them from FootstepTerrainLookup, 0x004cf100 reads them).
class FootstepTerrainSounds {
public:
    /// A TerrainType row: its id and its SoundID (TerrainTypeSounds), +0x10.
    void addTerrainType(int32_t terrainType, uint32_t soundIndex) { terrainSounds_[terrainType] = soundIndex; }
    /// A FootstepTerrainLookup row: CreatureFootstepID, TerrainSoundID,
    /// SoundID, SoundIDSplash. One whose TerrainSoundID is below zero is
    /// left out (0x004cf990).
    void addLookup(uint32_t creatureFootstepId, int32_t terrainSoundIndex, uint32_t sound, uint32_t splash) {
        if (terrainSoundIndex < 0) return;
        bySound_[key(creatureFootstepId, static_cast<uint32_t>(terrainSoundIndex))] = {sound, splash};
    }
    [[nodiscard]] bool empty() const { return bySound_.empty(); }

    /// 0x004cf100: the terrain type's TerrainType row, its sound index, and
    /// the footstep id's sound for it - the splash where `inWater`. 0 for
    /// none.
    [[nodiscard]] uint32_t find(uint32_t creatureFootstepId, int32_t terrainType, bool inWater) const {
        const auto t = terrainSounds_.find(terrainType);
        if (t == terrainSounds_.end()) return 0;
        const auto it = bySound_.find(key(creatureFootstepId, t->second));
        if (it == bySound_.end()) return 0;
        return inWater ? it->second.splash : it->second.sound;
    }
    /// 0x004cf170: the ground's, else - for none, or no terrain type at all
    /// (-1) - terrain type 0's (Dirt).
    [[nodiscard]] uint32_t sound(uint32_t creatureFootstepId, int32_t terrainType, bool inWater) const {
        const uint32_t s = find(creatureFootstepId, terrainType, inWater);
        return s != 0 ? s : find(creatureFootstepId, 0, inWater);
    }

private:
    struct Sounds {
        uint32_t sound = 0;
        uint32_t splash = 0;
    };
    static uint64_t key(uint32_t creature, uint32_t terrainSound) {
        return (static_cast<uint64_t>(creature) << 32) | terrainSound;
    }
    std::unordered_map<int32_t, uint32_t> terrainSounds_;
    std::unordered_map<uint64_t, Sounds> bySound_;
};

/// The terrain type a unit stands on, as its collision has it (0x007c2a70):
/// a building's floor's material's ground type where the probe down from
/// the unit meets the building first (0x007b39b0), else the terrain's
/// (0x007a0530: GroundEffectTexture TerrainType of the quad's layer, by x
/// and y alone - `terrainFloor` is only the terrain met on the way down, if
/// any), else none (-1). A doodad's model is no floor to it: the probe meets
/// buildings and the terrain only (0x007c28f0).
inline int32_t groundTerrainType(std::optional<float> buildingFloor, int32_t buildingGroundType,
                                 std::optional<float> terrainFloor, std::optional<int32_t> terrainGroundType) {
    if (buildingFloor && (!terrainFloor || *buildingFloor >= *terrainFloor)) return buildingGroundType;
    if (terrainGroundType) return *terrainGroundType;
    return -1;
}

/// Whether a footfall splashes (0x0071a030): liquid where the unit is, the
/// foot below its surface (by less than 0.01 above it, too), and the unit
/// not swimming (MOVEMENTFLAG_SWIMMING, 0x00200000).
constexpr uint32_t kMoveFlagSwimming = 0x00200000u;
inline bool footInWater(std::optional<float> liquidLevel, float footZ, uint32_t moveFlags) {
    return liquidLevel && footZ < *liquidLevel + 0.01f && (moveFlags & kMoveFlagSwimming) == 0;
}

/// UNIT_FIELD_BYTES_1's third byte's hover flag: a hovering unit's
/// footfalls are silent (0x00747240).
constexpr uint32_t kBytes1HoverFlag = 0x02u;
constexpr bool hovers(uint32_t bytes1) { return ((bytes1 >> 16) & kBytes1HoverFlag) != 0; }

/// MOVEMENTFLAG_HOVER, and PLAYER_FLAGS_GHOST.
constexpr uint32_t kMoveFlagHover = 0x40000000u;
constexpr uint32_t kPlayerFlagGhost = 0x10u;

/// Whether a unit's footfall is silent before its sounds are looked at
/// (0x00747240's four tests): hovering by UNIT_FIELD_BYTES_1 (its fields'
/// +0x112 & 2) or by its movement (+0x7cc & MOVEMENTFLAG_HOVER); using a
/// vehicle - seated, or on its way into or out of a seat (its passenger
/// component's state, +0xf60 +0x14, UnitUsingVehicle's test); or a player's
/// ghost (PLAYER_FLAGS & 0x10 through +0x1008, UnitIsGhost's test).
constexpr bool footfallSilent(uint32_t bytes1, uint32_t moveFlags, uint8_t seatState, bool isPlayer,
                              uint32_t playerFlags) {
    return hovers(bytes1) || (moveFlags & kMoveFlagHover) != 0 || seatState != 0 ||
           (isPlayer && (playerFlags & kPlayerFlagGhost) != 0);
}

// An emote's voice line, which is not in the unit's CreatureSoundData row at
// all: EmotesTextSound says which race's and which sex's clip answers an
// EmotesText id. The client reads the table as five columns and a twenty-byte
// row (0x0063e4f0 insists on both) and asks for the line through the same play
// a unit's slots go through - 0x00746d60, whose emote-flagged branch holds both
// emote CVars.
constexpr uint32_t kEmoteSoundColumnEmotesText = 1;
constexpr uint32_t kEmoteSoundColumnRace = 2;
constexpr uint32_t kEmoteSoundColumnSex = 3;
constexpr uint32_t kEmoteSoundColumnSound = 4;
constexpr uint32_t kEmoteSoundColumnCount = 5;

/// One of its rows, held once the table has been read.
struct EmoteSoundRow {
    uint32_t emotesTextId = 0;
    uint32_t race = 0;
    uint32_t sex = 0;
    uint32_t soundId = 0;
};

/// Which clip an emote asks for: the row naming the emote text, the speaker's
/// race and its sex - 3.3.5a's table has one row per those three, two to
/// twenty rows per emote. Nothing asks where no row answers, which is how a
/// speaker whose race and sex are not known yet stays quiet, and a creature
/// with it: every row names a playable race and one of the two sexes.
inline uint32_t emoteSoundId(const std::vector<EmoteSoundRow>& rows, uint32_t emotesTextId,
                             uint32_t race, uint32_t sex) {
    for (const auto& row : rows)
        if (row.emotesTextId == emotesTextId && row.race == race && row.sex == sex) return row.soundId;
    return 0;
}

/// 0x00746d60's first test, before either emote gate: a player whose
/// UNIT_FIELD_HEALTH (unit fields +0x48) is below 1 says no emote line - a
/// text emote's clip or its model's $CSD alike. A creature is not asked.
constexpr bool emoteLineSilent(bool isPlayer, uint32_t health) {
    return isPlayer && static_cast<int32_t>(health) < 1;
}

/// $DTH, a dying unit's body meeting the ground (0x00756240 -> 0x00746610):
/// DeathThudLookups by the unit's size class (CreatureDisplayInfo SizeClass,
/// else its model's) and the TerrainType sound of the ground under it - the
/// row's water sound when the unit is in liquid, nothing when the liquid is
/// more than two yards over it. A row whose sound is 0 takes the size's
/// default, 907 + 5 * size (and the client says so in its log).
constexpr uint32_t kDisplaySizeClassColumn = 10;
constexpr uint32_t kModelSizeClassColumn = 3;
constexpr uint32_t kTerrainTypeSoundColumn = 4;
constexpr float kDeathThudMaxDepth = 2.0f;
struct DeathThudSounds {
    /// [size class][TerrainType sound] -> {ground, water}.
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> bySize =
        std::vector<std::vector<std::pair<uint32_t, uint32_t>>>(5);
    /// Every size's table spans the TerrainTypeSounds ids, 0..maxId
    /// (0x00747760 sizes all five to it), so a pair the file leaves out is
    /// the default rather than silence.
    void setTerrainSoundCount(uint32_t count) {
        for (auto& row : bySize) row.resize(count);
    }
    void add(uint32_t size, uint32_t terrainSound, uint32_t ground, uint32_t water) {
        if (size >= bySize.size() || terrainSound >= bySize[size].size()) return;
        bySize[size][terrainSound] = {ground, water};
    }
    /// 0 for no sound at all.
    uint32_t sound(int32_t size, uint32_t terrainSound, bool inWater) const {
        if (size < 0 || size >= 5) return 0;
        const auto& row = bySize[static_cast<size_t>(size)];
        if (terrainSound >= row.size()) return 0;
        const uint32_t s = inWater ? row[terrainSound].second : row[terrainSound].first;
        return s != 0 ? s : 907u + 5u * static_cast<uint32_t>(size);
    }
};

}  // namespace wowee::rendering::unit_event
