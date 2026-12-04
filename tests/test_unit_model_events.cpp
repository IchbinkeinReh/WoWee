// What a unit's model events play (0x00732650, 0x007471a0, 0x00747310,
// 0x007461e0, 0x00adb5d8).
#include <catch_amalgamated.hpp>

#include "rendering/unit_model_events.hpp"
#include "rendering/unit_breath.hpp"
#include "rendering/unit_splash.hpp"

namespace ue = wowee::rendering::unit_event;

TEST_CASE("unit events by their ids", "[unit_model_events]") {
    // The words the client compares: "$FD1" is 0x31444624.
    CHECK(ue::fourCC("$FD1") == 0x31444624u);
    CHECK(ue::fourCC("$WNG") == 0x474e5724u);
    CHECK(ue::fourCC("$FDX") == 0x58444624u);

    for (uint32_t i = 0; i < 5; ++i) {
        const char name[5] = {'$', 'F', 'D', static_cast<char>('1' + i), 0};
        const auto a = ue::classify(ue::fourCC(name));
        CHECK(a.kind == ue::Kind::Fidget);
        CHECK(a.index == i);
    }
    // $FD6..$FD9 only ask for the sound data and play nothing.
    CHECK(ue::classify(ue::fourCC("$FD6")).kind == ue::Kind::None);
    CHECK(ue::classify(ue::fourCC("$FD9")).kind == ue::Kind::None);

    CHECK(ue::classify(0x474e5724u).kind == ue::Kind::Slot);
    CHECK(ue::classify(0x474e5724u).index == ue::kSlotWingFlap);
    CHECK(ue::classify(0x47475724u).index == ue::kSlotWingGlide);
    CHECK(ue::classify(0x58444624u).index == ue::kSlotStand);

    CHECK(ue::classify(0x54524224u).kind == ue::Kind::AtEvent);  // $BRT
    CHECK(ue::classify(0x54524224u).index == ue::kColumnBirth);
    CHECK(ue::classify(0x44435324u).index == ue::kColumnSpellCastDirected);  // $SCD
    CHECK(ue::classify(0x474d5324u).index == ue::kColumnSubmerge);  // $SMG
    CHECK(ue::classify(0x444d5324u).index == ue::kColumnSubmerged);  // $SMD

    // A player's trade-skill sound (0x00732650: 0x44525424 -> 0x00763570).
    CHECK(ue::classify(0x44525424u).kind == ue::Kind::CastAnimSound);
    CHECK(ue::fourCC("$TRD") == 0x44525424u);
    CHECK(ue::handedOn(0x44525424u));

    // A footfall (0x00732650: 0x44534624 -> 0x00747240); the sheath events
    // go elsewhere.
    CHECK(ue::classify(0x44534624u).kind == ue::Kind::Footstep);
    CHECK(ue::classify(ue::fourCC("$FSD")).index == ue::kColumnFootstep);
    CHECK(ue::classify(ue::fourCC("$SHL")).kind == ue::Kind::None);

    // T616: a character's emote voice (0x00732650: 0x44534324 -> 0x00746d60),
    // handed on for the spawner to say.
    CHECK(ue::fourCC("$CSD") == 0x44534324u);
    CHECK(ue::classify(0x44534324u).kind == ue::Kind::EmoteVoice);
    CHECK(ue::handedOn(0x44534324u));

    // An emote state's sound (0x00732650: 0x44534524 -> 0x00746ad0): the
    // Emotes row's EventSoundID, only for EmoteSpecProc 2.
    CHECK(ue::fourCC("$ESD") == 0x44534524u);
    CHECK(ue::classify(0x44534524u).kind == ue::Kind::EmoteStateSound);
    CHECK(ue::handedOn(0x44534524u));
    CHECK(ue::emoteStateSound(2, 1234) == 1234u);
    CHECK(ue::emoteStateSound(0, 1234) == 0u);
    CHECK(ue::emoteStateSound(1, 1234) == 0u);
}

TEST_CASE("a slot's CreatureSoundData column", "[unit_model_events]") {
    // 0x007461e0's offsets over four.
    CHECK(ue::slotColumn(ue::kSlotStand) == 8);
    CHECK(ue::slotColumn(ue::kSlotWingFlap) == 11);
    CHECK(ue::slotColumn(ue::kSlotWingGlide) == 12);
    CHECK(ue::slotColumn(2) == 3);
    CHECK(ue::slotColumn(13) == 3);
    CHECK(ue::slotColumn(6) == 0);
    // A jump's slots, at the row's +0x68 and +0x6c: what the unit plays as
    // it leaves the ground, and as it comes down again.
    CHECK(ue::slotColumn(ue::kSlotJumpStart) == 26);
    CHECK(ue::slotColumn(ue::kSlotJumpEnd) == 27);
}

TEST_CASE("a slot's chance out of 101 draws", "[unit_model_events]") {
    // The draw times 101, its high word: 0..100, played up to the chance.
    CHECK(ue::slotPlays(ue::slotChance(ue::kSlotWingFlap), 0xFFFFFFFFu));
    CHECK(ue::slotPlays(ue::slotChance(ue::kSlotStand), 0));
    // 40: a roll of 40 plays, 41 does not.
    const auto drawFor = [](uint32_t roll) {
        return static_cast<uint32_t>(((static_cast<uint64_t>(roll) << 32) + 100) / 101);
    };
    CHECK(ue::slotPlays(ue::slotChance(ue::kSlotStand), drawFor(40)));
    CHECK_FALSE(ue::slotPlays(ue::slotChance(ue::kSlotStand), drawFor(41)));
    CHECK(ue::slotChance(ue::kSlotStand) == 40);
    CHECK(ue::slotChance(0) == 70);
    CHECK(ue::slotChance(2) == 60);
}

TEST_CASE("a player's slots are its model's, at its own chances", "[unit_model_events]") {
    // 0x007631a0 and 0x00adba74. A player's cries were files of guessed names,
    // and the blood elves' and draenei's have others.
    CHECK(ue::playerSlotChance(ue::kSlotExertion) == 35);
    CHECK(ue::playerSlotChance(ue::kSlotExertionCritical) == 100);
    CHECK(ue::playerSlotChance(ue::kSlotInjury) == 30);
    CHECK(ue::playerSlotChance(ue::kSlotInjuryCritical) == 100);
    CHECK(ue::playerSlotChance(ue::kSlotStand) == 40);
    CHECK(ue::playerSlotChance(13) == 0);
    // The player's own injuries, one at a time.
    using wowee::audio::PlayLimit;
    CHECK(ue::playerSlotPlayType(ue::kSlotInjury, true) == PlayLimit::OwnInjury);
    CHECK(ue::playerSlotPlayType(ue::kSlotInjuryCrushingBlow, true) == PlayLimit::OwnInjury);
    CHECK(ue::playerSlotPlayType(ue::kSlotInjury, false) == PlayLimit::Injury);
    CHECK(ue::playerSlotPlayType(ue::kSlotExertion, true) == PlayLimit::Exertion);
    CHECK(wowee::audio::play_limit::maxPlaying(PlayLimit::OwnInjury) == 1);
}

TEST_CASE("a slot's play type", "[unit_model_events]") {
    using wowee::audio::PlayLimit;
    CHECK(ue::slotPlayType(ue::kSlotExertion, false) == PlayLimit::Exertion);
    CHECK(ue::slotPlayType(ue::kSlotExertionCritical, true) == PlayLimit::ExertionAudible);
    CHECK(ue::slotPlayType(ue::kSlotInjuryCrushingBlow, false) == PlayLimit::Injury);
    CHECK(ue::slotPlayType(ue::kSlotInjuryCritical, true) == PlayLimit::InjuryAudible);
    CHECK(ue::slotPlayType(ue::kSlotStand, false) == PlayLimit::None);
}

TEST_CASE("the Stand sound at most every ten seconds", "[unit_model_events]") {
    CHECK(ue::standSoundDue(10000, 0));
    CHECK_FALSE(ue::standSoundDue(19999, 10000));
    CHECK(ue::standSoundDue(20000, 10000));
    // Across the clock's wrap.
    CHECK_FALSE(ue::standSoundDue(5000, 0xFFFFF000u));
    CHECK(ue::standSoundDue(6000, 0xFFFFF000u));
}

TEST_CASE("footfall sounds by footstep id and terrain type", "[unit_model_events]") {
    // TerrainType rows as the 3.3.5a table has them: Dirt 0 -> 1,
    // Metallic 1 -> 2, Stone 2 -> 3, None 10 -> 0.
    ue::FootstepTerrainSounds t;
    CHECK(t.empty());
    t.addTerrainType(0, 1);
    t.addTerrainType(1, 2);
    t.addTerrainType(2, 3);
    t.addTerrainType(10, 0);
    // FootstepTerrainLookup: footstep 8 on sound 1 (dirt) and 3 (stone).
    t.addLookup(8, 1, 650, 1055);
    t.addLookup(8, 3, 653, 1057);
    t.addLookup(8, -1, 999, 999);  // left out (0x004cf990)
    CHECK_FALSE(t.empty());

    CHECK(t.find(8, 2, false) == 653);
    CHECK(t.find(8, 2, true) == 1057);  // the splash in water
    CHECK(t.find(8, 0, false) == 650);
    CHECK(t.find(8, 1, false) == 0);    // no row for metallic
    CHECK(t.find(8, 42, false) == 0);   // no such terrain type
    CHECK(t.find(9, 2, false) == 0);    // no such footstep id

    // 0x004cf170: none for the ground, then terrain type 0's.
    CHECK(t.sound(8, 2, false) == 653);
    CHECK(t.sound(8, 1, false) == 650);
    CHECK(t.sound(8, -1, false) == 650);
    CHECK(t.sound(8, -1, true) == 1055);
    CHECK(t.sound(9, 2, false) == 0);
}

TEST_CASE("the ground a unit stands on", "[unit_model_events]") {
    // A building's floor over the terrain: the floor's material's type.
    CHECK(ue::groundTerrainType(5.0f, 4, 2.0f, 0) == 4);
    CHECK(ue::groundTerrainType(5.0f, -1, std::nullopt, std::nullopt) == -1);
    // The terrain above a floor (a cellar below ground) - the terrain was
    // not met first only if it is above the probe, which the caller drops.
    CHECK(ue::groundTerrainType(1.0f, 4, 2.0f, 7) == 7);
    CHECK(ue::groundTerrainType(std::nullopt, -1, 2.0f, 7) == 7);
    // Under the terrain's surface with no building's floor beneath - on a
    // doodad in a cave mouth, say: the quad's type all the same, read by x
    // and y (0x007a0530).
    CHECK(ue::groundTerrainType(std::nullopt, -1, std::nullopt, 7) == 7);
    // A hole, or a layer with no effect row: none.
    CHECK(ue::groundTerrainType(std::nullopt, -1, 2.0f, std::nullopt) == -1);
}

TEST_CASE("a footfall in water, and a hovering unit", "[unit_model_events]") {
    CHECK(ue::footInWater(10.0f, 9.5f, 0));
    CHECK(ue::footInWater(10.0f, 10.005f, 0));    // within 0.01 over it
    CHECK_FALSE(ue::footInWater(10.0f, 10.02f, 0));
    CHECK_FALSE(ue::footInWater(std::nullopt, 9.5f, 0));
    CHECK_FALSE(ue::footInWater(10.0f, 9.5f, ue::kMoveFlagSwimming));

    // UNIT_FIELD_BYTES_1's third byte, flag 0x2 (0x00747240 reads +0x112).
    CHECK(ue::hovers(0x00020000u));
    CHECK_FALSE(ue::hovers(0x00010000u));
    CHECK_FALSE(ue::hovers(0x00000002u));
}

TEST_CASE("the footfalls 0x00747240 silences before looking for a sound", "[unit_model_events]") {
    // A unit walking on the ground: heard.
    CHECK_FALSE(ue::footfallSilent(0, 0x1, 0, true, 0));
    // Hovering, by its bytes or by its movement.
    CHECK(ue::footfallSilent(0x00020000u, 0x1, 0, false, 0));
    CHECK(ue::footfallSilent(0, ue::kMoveFlagHover | 0x1, 0, false, 0));
    // Using a vehicle: in its seat (3), or on the way in or out of it.
    CHECK(ue::footfallSilent(0, 0x1, 3, true, 0));
    CHECK(ue::footfallSilent(0, 0x1, 1, false, 0));
    // A player's ghost - and the same flag on a creature means nothing.
    CHECK(ue::footfallSilent(0, 0x1, 0, true, ue::kPlayerFlagGhost));
    CHECK_FALSE(ue::footfallSilent(0, 0x1, 0, false, ue::kPlayerFlagGhost));
    // Other player flags do not.
    CHECK_FALSE(ue::footfallSilent(0, 0x1, 0, true, 0x8u));
}

TEST_CASE("an emote's voice line by emote text, race and sex", "[unit_model_events]") {
    // 3.3.5a's own rows. /bye is EmotesText 19 and names a clip for every
    // playable race and both sexes; /sigh is 85, whose rows are sparser.
    const std::vector<ue::EmoteSoundRow> rows = {
        {19, 1, 0, 6163}, {19, 1, 1, 6135}, {19, 2, 0, 6361}, {19, 2, 1, 6352},
        {85, 1, 1, 7894}, {85, 1, 0, 7914},
    };
    CHECK(ue::emoteSoundId(rows, 19, 1, 0) == 6163);
    CHECK(ue::emoteSoundId(rows, 19, 1, 1) == 6135);
    CHECK(ue::emoteSoundId(rows, 19, 2, 0) == 6361);
    CHECK(ue::emoteSoundId(rows, 85, 1, 1) == 7894);
    CHECK(ue::emoteSoundId(rows, 85, 1, 0) == 7914);
    // A race or a sex no row names asks for nothing - which is how a speaker
    // whose race and sex are not answered yet (0, 0xFF) stays quiet, and a
    // creature with it: every row names a playable race and one of two sexes.
    CHECK(ue::emoteSoundId(rows, 19, 9, 0) == 0);
    CHECK(ue::emoteSoundId(rows, 19, 1, 2) == 0);
    CHECK(ue::emoteSoundId(rows, 19, 0, 0) == 0);
    CHECK(ue::emoteSoundId(rows, 19, 1, 0xFF) == 0);
    // An emote the table says nothing about, and a table not read at all.
    CHECK(ue::emoteSoundId(rows, 7, 1, 0) == 0);
    CHECK(ue::emoteSoundId({}, 19, 1, 0) == 0);
    // 0x00746d60's first test: a dead player says no emote line; a creature
    // at 0 health is not asked.
    CHECK(ue::emoteLineSilent(true, 0));
    CHECK_FALSE(ue::emoteLineSilent(true, 1));
    CHECK_FALSE(ue::emoteLineSilent(false, 0));
    // The columns are the five the client insists the table has.
    static_assert(ue::kEmoteSoundColumnEmotesText == 1 && ue::kEmoteSoundColumnSound == 4);
    static_assert(ue::kEmoteSoundColumnCount == 5);
}

TEST_CASE("a unit splashes crossing four tenths of its height in water", "[unit_splash]") {
    namespace us = wowee::rendering::unit_splash;
    // A human: HumanMale's 2.031 at scale 1 - the mark at 0.81 deep.
    const float h = us::collisionHeight(2.031f, 1.0f, 1.0f, 1.0f);
    CHECK(h == Catch::Approx(2.031f));
    CHECK(us::crossed(h, 0.9f, 0.7f));     // wading in
    CHECK(us::crossed(h, 0.7f, 0.9f));     // and out
    CHECK_FALSE(us::crossed(h, 0.5f, 0.2f));
    CHECK_FALSE(us::crossed(h, 1.4f, 0.9f));
    // A scale below 1 counts as 1; a display scale of nothing as 1.
    CHECK(us::collisionHeight(2.0f, 0.5f, 0.0f, 1.0f) == Catch::Approx(2.0f));
    CHECK(us::collisionHeight(1.653f, 1.0f, 1.35f, 1.0f) == Catch::Approx(1.653f * 1.35f));
    // A creature not sized by its model is 73/36 tall.
    CHECK(us::kDefaultCollisionHeight == Catch::Approx(2.0277778f));
}

TEST_CASE("$DTH: the death thud by size and ground, water and the default", "[unit_events]") {
    using namespace wowee::rendering::unit_event;
    CHECK(classify(fourCC("$DTH")).kind == Kind::DeathThud);
    DeathThudSounds t;
    t.setTerrainSoundCount(7);
    t.add(0, 1, 907, 1266);   // DeathThudLookups row 1
    t.add(1, 2, 920, 0);      // row 51: no water sound
    CHECK(t.sound(0, 1, false) == 907);
    CHECK(t.sound(0, 1, true) == 1266);
    // A row with no sound for the case takes the size's default.
    CHECK(t.sound(1, 2, true) == 912);
    // A pair the file leaves out: the default; past the table: silent.
    CHECK(t.sound(3, 4, false) == 922);
    CHECK(t.sound(1, 7, false) == 0);
    CHECK(t.sound(-1, 1, false) == 0);
}

TEST_CASE("a unit's loop sound plays while it lives and does not feign death (0x007467f0)", "[unit_events][loop]") {
    CHECK(ue::kColumnLoop == 24);
    CHECK(ue::loopSoundWanted(100, 0, 6131));
    CHECK_FALSE(ue::loopSoundWanted(0, 0, 6131));      // dead
    CHECK_FALSE(ue::loopSoundWanted(100, 0x1, 6131));  // feigning death
    CHECK(ue::loopSoundWanted(100, 0x2, 6131));        // another flag
    CHECK_FALSE(ue::loopSoundWanted(100, 0, 0));       // no loop in its row
    CHECK(ue::kLoopFadeOutSeconds == 0.5f);
}

TEST_CASE("a rider's slots are its mount's (0x0071a3f0)", "[unit_model_events]") {
    using namespace wowee::rendering::unit_event;
    CHECK(soundRowOf(true, 0, 0) == SoundRow::Mount);
    CHECK(soundRowOf(true, 5, 12) == SoundRow::Mount);
    CHECK(soundRowOf(false, 0, 12) == SoundRow::Own);
    CHECK(soundRowOf(false, 5, 12) == SoundRow::Pet);
    CHECK(soundRowOf(false, 5, 0) == SoundRow::Own);
}

TEST_CASE("a model's cast and bow release events let queued missiles go", "[unit_model_events]") {
    using namespace wowee::rendering::unit_event;
    CHECK(releasesQueuedMissiles(fourCC("$CSL")));
    CHECK(releasesQueuedMissiles(fourCC("$CSR")));
    CHECK(releasesQueuedMissiles(fourCC("$CST")));
    CHECK(releasesQueuedMissiles(fourCC("$BWR")));
    CHECK_FALSE(releasesQueuedMissiles(fourCC("$FSD")));
    CHECK(classify(fourCC("$CSL")).kind == Kind::None);  // no sound of its own
}

// Nobody was heard wounded: a swing's events were not handed on, and a blow was
// settled a swing late, without its target's part.
TEST_CASE("a unit's model hands on its swing's events", "[unit_model_events]") {
    using ue::fourCC;
    using ue::handedOn;
    for (const char (*name)[5] : {&"$CSS", &"$CAH", &"$AH0", &"$AH1", &"$AH2", &"$AH3"}) CHECK(handedOn(fourCC(*name)));
    CHECK(handedOn(fourCC("$FSD")));
    CHECK(handedOn(fourCC("$FD1")));
    CHECK(handedOn(fourCC("$CSL")));
    CHECK(handedOn(fourCC("$BWR")));
    CHECK_FALSE(handedOn(fourCC("$HIT")));
    CHECK_FALSE(handedOn(fourCC("$CHD")));
}

// A swing's events on the upper body of a unit that runs were passed by nothing.
TEST_CASE("a sequence on a bone of its own passes the events under it") {
    using namespace wowee::rendering::unit_event;
    // HumanMale: 0 the root, 1 under it, 2 the upper body, 4 the chest, 86 ($CPP) and
    // 108 ($CAH) under those, 60 a leg's, 68 ($FSD) on nothing.
    const auto parentOf = [](int bone) {
        switch (bone) {
            case 1: return 0;
            case 2: return 1;
            case 4: return 2;
            case 86: return 2;
            case 108: return 4;
            case 60: return 1;
            default: return -1;
        }
    };
    CHECK(passesOnBone(2, 86, parentOf));
    CHECK(passesOnBone(2, 108, parentOf));
    CHECK_FALSE(passesOnBone(2, 60, parentOf));
    CHECK_FALSE(passesOnBone(2, 2, parentOf));
    CHECK(passesOnBone(2, 68, parentOf));
    // The body's passes all.
    CHECK(passesOnBone(0, 60, parentOf));
    CHECK(passesOnBone(0, 86, parentOf));
}

TEST_CASE("a breath: bubbles, the cold, the drunk", "[unit_events]") {
    namespace ub = wowee::rendering::unit_breath;
    using ub::Breath;
    CHECK(ue::classify(ue::fourCC("$BTH")).kind == ue::Kind::Breath);
    CHECK(ue::handedOn(ue::fourCC("$BTH")));
    CHECK(ub::breathOf({}) == Breath::None);
    CHECK(ub::breathOf({.cold = true}) == Breath::Cold);
    CHECK(ub::breathOf({.underwater = true, .cold = true}) == Breath::Underwater);
    CHECK(ub::breathOf({.player = true, .drunk = 0.5f, .underwater = true}) == Breath::Drunk);
    CHECK(ub::breathOf({.player = true, .drunk = 0.49f, .underwater = true}) == Breath::Underwater);
    CHECK(ub::breathOf({.drunk = 1.0f}) == Breath::None);
    CHECK(ub::breathOf({.modelFlags = 0x2, .player = true, .drunk = 1.0f, .cold = true}) == Breath::None);
    CHECK(ub::underwater(10.0f, 2.9f, 2.0f));
    CHECK_FALSE(ub::underwater(10.0f, 3.0f, 2.0f));
    CHECK_FALSE(ub::underwater(std::nullopt, 0.0f, 2.0f));
    CHECK(ub::coldAir(0x1, std::nullopt));
    CHECK_FALSE(ub::coldAir(0x1, 0x0));
    CHECK(ub::coldAir(0x0, 0x1));
    CHECK(ub::coldAir(0x3, 0x0));
    CHECK_FALSE(ub::coldAir(0x2, 0x1));
}
