#pragma once

#include "rendering/effect_wait.hpp"
#include "rendering/spell_visual_merge.hpp"
#include <map>

#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <optional>
#include <random>
#include <memory>
#include <glm/glm.hpp>

#include "audio/voice_priority.hpp"
#include "rendering/missile_collision.hpp"
#include "rendering/missile_motion.hpp"
#include "rendering/spell_missile.hpp"
#include "rendering/spell_kit.hpp"
#include "rendering/spell_chain.hpp"
#include "rendering/swing_trail.hpp"
#include "rendering/camera_shake.hpp"
#include "rendering/mount_transition.hpp"
#include "pipeline/no_wait_reads.hpp"

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering {

class M2Renderer;
class Renderer;
class CharacterRenderer;

/// What else a kit's play names (0x00745230's struct): the unit it plays
/// for where it has no instance (a place kit's caster), its chain counter
/// (+0x24, -1 for none) and whether it is a waiting kit played at last
/// (+0x20).
struct SpellKitPlayExtra {
    uint64_t unitGuid = 0;
    int32_t counter = -1;
    bool replay = false;
};

class SpellVisualSystem {
public:
    /// The model at `modelPath` as an effect model's id, loading it on a
    /// worker the first time (0 until it is there, or where it cannot be).
    /// A vehicle's aim preview stands its impact models with it.
    uint32_t effectModelId(const std::string& modelPath) { return acquireEffectModel(modelPath); }
    SpellVisualSystem() = default;
    ~SpellVisualSystem() = default;

    // Initialize with references to the M2 renderer and parent renderer
    void initialize(M2Renderer* m2Renderer, Renderer* renderer);
    void shutdown();

    /// A visual's cast kit on its caster (0x0080e1b0), or its impact kit on
    /// a unit it hit (0x00801f10): CasterImpactKit where that unit is the
    /// caster, TargetImpactKit on any other, else the ImpactKit. Played as
    /// 0x00745230 plays a kit: each model at its attachment on the unit drawn
    /// by attachInstanceId, the WorldEffect where it stands. With no instance
    /// the kit's models go to worldPosition.
    void playSpellVisual(uint32_t visualId, const glm::vec3& worldPosition,
                         bool useImpactKit = false, uint32_t attachInstanceId = 0, bool onCaster = false,
                         uint32_t spellId = 0);

    /// The visual's PrecastKit on its caster while the cast runs
    /// (0x007fa2e0): its models repeat until castTimeMs has passed or the
    /// cast is cancelled.
    void playSpellVisualPrecast(uint32_t visualId, const glm::vec3& worldPosition,
                                uint32_t castTimeMs = 0, uint32_t attachInstanceId = 0, uint32_t spellId = 0);

    /// A SpellVisualKit by its id, as SMSG_PLAY_SPELL_VISUAL (0x1F3, kit
    /// type 0 through 0x00800610) and SMSG_PLAY_SPELL_IMPACT (0x1F7, type 1
    /// through 0x008006c0) play one on a unit.
    /// A SoundEntries row's sound once at a place, as a kit's without a unit.
    void playSoundEntry(uint32_t soundId, const glm::vec3& worldPosition);
    /// /mem: the SoundEntries rows whose file a spell's sound has read and
    /// keeps (never let go), and the bytes of those files.
    [[nodiscard]] size_t keptSoundCount() const;
    [[nodiscard]] uint64_t keptSoundBytes() const;
    void playKit(uint32_t kitId, spell_kit::KitType type, const glm::vec3& worldPosition, uint32_t renderInstanceId);
    /// One SpellVisualEffectName model on a unit's attachment, played once as
    /// a kit's impact model is (0x006f94c0 with 0x00744870) - a blood spurt.
    /// Nothing, and false, where the unit's model has no such attachment. One whose
    /// model is still loading starts as it is there.
    bool playEffectModelOnUnit(uint32_t effectNameId, uint32_t renderInstanceId, int32_t attachment);
    /// The SpellVisualEffectName row of this name on a unit, as 0x006f9260 puts one of
    /// the client's own on it: at the attachment where its model has it, else its base (19).
    void playNamedEffectOnUnit(const std::string& name, uint32_t renderInstanceId, int32_t attachment = 19);

    /// A ground-aimed cast's area kits at its destination (0x0080e1b0): the
    /// InstantAreaKit (+0x5c), and the ImpactAreaKit (+0x60) unless a
    /// missile carries it there (0x00700e20 plays it as that lands). A spell
    /// with a speed and no missile to carry it queues the ImpactAreaKit on
    /// its caster for as long as the distance takes at that speed
    /// (0x00728050 mode 1), and 0x00728140 plays it then.
    void playSpellAreaKits(uint32_t visualId, const glm::vec3& place, bool missileCarriesImpact,
                           uint32_t spellId = 0, uint64_t casterGuid = 0, float speed = 0.0f,
                           const std::optional<glm::vec3>& casterPosition = std::nullopt);
    /// The same two kits for a cast another client saw and this one only
    /// hears of (SMSG_NOTIFY_DEST_LOC_SPELL_CAST, 0x008022d0): the
    /// ImpactAreaKit, unless a missile carries it, `impactDelayMs` after now
    /// as the packet times it.
    void playDestinationAreaKits(uint32_t visualId, const glm::vec3& place, bool missileCarriesImpact,
                                 uint32_t spellId, uint64_t casterGuid, uint32_t impactDelayMs);

    /// The missile half of a SpellVisual.dbc row - see spell_missile.hpp for
    /// how the client flies it.
    struct MissileVisual {
        std::string modelPath;               ///< SpellVisualEffectName[MissileModel]
        float scale = 1.0f;                  ///< SpellVisualEffectName Scale
        uint32_t flags = 0;                  ///< SpellVisual Flags
        int32_t sourceAttachment = -1;       ///< M2 attachment id; -1 = the default
        int32_t destinationAttachment = -1;  ///< M2 attachment id; -1 = the fallbacks
        glm::vec3 castOffset{0.0f};          ///< in the source attachment's frame
        glm::vec3 impactOffset{0.0f};        ///< in the destination attachment's frame
        uint32_t soundId = 0;                ///< SpellVisual MissileSound (SoundEntries), 0 = none
        uint32_t motionId = 0;               ///< SpellVisual MissileMotion (+0x54), 0 = none
    };

    /// The visual's missile, or null when it flies none (no MissileModel, or
    /// one naming a weapon or ammunition, which the client takes from the
    /// caster's items rather than from the visual).
    const MissileVisual* findMissileVisual(uint32_t visualId);
    /// A visual's HasMissile and MissileModel (item_missile::source); none for one
    /// the table has not.
    struct MissileColumns {
        bool hasMissile = false;
        int32_t model = 0;
    };
    [[nodiscard]] std::optional<MissileColumns> missileColumns(uint32_t visualId);
    /// The visual with an item's model for its missile (item_missile::model), an id
    /// of its own made once for each.
    uint32_t itemMissileVisual(uint32_t visualId, const std::string& model);

    /// 0x007fa2e0 -> 0x00722950: for a visual with Flags 0x20 the caster
    /// holds its missile model at the visual's MissileAttachment from the
    /// cast's start; the missile of that cast then flies from it (0x0072df00).
    void holdMissile(uint32_t visualId, uint32_t casterInstanceId, uint8_t castCount);
    /// 0x0071bff0, from a cast's end (0x007fecc0): the held missile goes, for
    /// that cast's count or for any (0).
    void dropHeldMissile(uint32_t casterInstanceId, uint8_t castCount);
    /// 0x00720f80: the visual a ranged spell (Attributes 0x2) shows when its
    /// caster carries a ranged weapon whose ItemDisplayInfo names
    /// `weaponVisual` - the spell's own `spellVisual` with every cast kit,
    /// missile column and sound it leaves empty taken from the weapon's. An
    /// id of its own, made once per pair; `spellVisual` itself when the
    /// weapon has no visual.
    uint32_t mergedVisual(uint32_t spellVisual, uint32_t weaponVisual);

    /// One end of a missile's flight. A unit end names its CharacterRenderer
    /// instance so the missile can leave from and home on its attachments;
    /// `position` is where it stands, used when it has no instance and for a
    /// point on the ground (renderInstanceId 0).
    struct MissileEnd {
        uint32_t renderInstanceId = 0;
        glm::vec3 position{0.0f};
    };

    /// Where an aimed trajectory cast's shot leaves from, and the caster's
    /// middle its launch point is looked at from (0x006fcd60): the model's
    /// $AIM event, else where the visual's missile would leave (0x0071a720,
    /// 0x00720bf0); the middle is the unit's position raised by its model's
    /// box centre (+0xbc), or by a yard without a model.
    struct TrajectoryOrigin {
        glm::vec3 launch{0.0f};
        glm::vec3 middle{0.0f};
    };
    TrajectoryOrigin trajectoryOrigin(uint32_t visualId, const MissileEnd& caster);

    /// What an ADJUST_MISSILE cast (flag 0x20000) hands its missile: the
    /// elevation and flight time from SMSG_SPELL_GO and the spell's
    /// SpellMissile row, which put it on an arc (0x00700880). `castSpeed` is
    /// the speed the arc is timed by first (+0x11c): none for SMSG_SPELL_GO's
    /// casts of others, SMSG_NOTIFY_DEST_LOC_SPELL_CAST's own (0x008022d0).
    struct MissileTrajectory {
        float elevation = 0.0f;
        float flightSeconds = 0.0f;
        uint32_t spellMissileId = 0;
        float castSpeed = 0.0f;
        /// Missile flag 0x200000 (0x00732ff0): the caster is one the client
        /// controls (+0xa30 0x400), or the active mover on no transport.
        /// With the row's Flags 0x3c it meets units on its way (0x00700880).
        bool clientControlled = false;
        /// The unit no unit it meets may be or ride (0x00700880 -> 0x006fcaa0):
        /// the caster, or the vehicle it sits in.
        uint64_t collisionCaster = 0;
    };

    /// Launch the visual's missile from `from` to `to` at `speed` yards per
    /// second. On arrival the missile is removed and the visual's impact kit
    /// plays on each of `impacts` - the client plays them then, not at
    /// SMSG_SPELL_GO (FUN_00700e20). False when nothing was launched (no
    /// missile, no speed, no model), so the caller plays the impacts itself.
    /// `casterGuid` and `castCount` name the missile as the client keeps it
    /// (+0, +0x20) for SMSG_SET_PROJECTILE_POSITION.
    /// `sinceCastSeconds`: how long ago the cast made the missile, which its
    /// first launch makes up for (0x007022d0); missiles here are launched as
    /// the cast makes them.
    ///
    /// `misses` are the units the cast missed that this missile answers for:
    /// on arrival each is handed to the miss sink (UNIT_COMBAT at impact,
    /// 0x00700e20 / 0x00702fc0). A missile flown at one missed unit
    /// (`missesAtUnit`) answers only when it lands on it, not once it has
    /// been stopped short and let it go; a missile to a place answers for its
    /// whole list wherever it lands.
    struct MissedUnit {
        uint64_t guid = 0;
        uint32_t reason = 0;  // SpellMissInfo, nonzero
    };
    bool launchSpellMissile(uint32_t visualId, float speed, const MissileEnd& from,
                            const MissileEnd& to, std::vector<MissileEnd> impacts,
                            const MissileTrajectory* trajectory = nullptr, uint32_t spellId = 0,
                            uint64_t casterGuid = 0, uint8_t castCount = 0,
                            std::vector<MissedUnit> misses = {}, bool missesAtUnit = false,
                            float sinceCastSeconds = 0.0f);

    /// One target of a bouncing missile: its unit, where it was last known
    /// to be and whether the cast hit it there (its miss reason 0,
    /// 0x006fefb0), else why not. The list holds guids (+0xa8); where each
    /// unit is, and whether it is there at all, is looked up as the missile
    /// turns to it (0x007022d0).
    struct BounceHop {
        uint64_t guid = 0;
        MissileEnd end;
        bool hit = false;
        uint32_t missReason = 0;
    };

    /// A missile has landed for a unit its cast missed (0x00702fc0 for the
    /// unit it reached, 0x00700e20 for each on a place missile's list, the
    /// first of its copies only): the game shows its combat text
    /// (0x0071f990), raises UNIT_COMBAT (0x00513410) and writes its combat
    /// log line (0x00751b80, from the missile's caster) then, not at
    /// SMSG_SPELL_GO.
    using MissileMissSink =
        std::function<void(uint32_t spellId, uint64_t casterGuid, uint64_t unitGuid, uint32_t missReason)>;
    void setMissileMissSink(MissileMissSink sink) { missileMissSink_ = std::move(sink); }
    /// A spell with AttributesEx4 0x40000 (missile flag 0x200, 0x00732ff0):
    /// one missile to the first of `hops`, relaunched on each arrival from
    /// where it is to the next in turn (0x00702a60), each hit's impact played
    /// as it lands there. False when nothing was launched.
    bool launchBouncingSpellMissile(uint32_t visualId, float speed, const MissileEnd& from,
                                    std::vector<BounceHop> hops, const MissileTrajectory* trajectory = nullptr,
                                    uint32_t spellId = 0, uint64_t casterGuid = 0, uint8_t castCount = 0,
                                    float sinceCastSeconds = 0.0f);

    /// SMSG_SET_PROJECTILE_POSITION (0x008005a0): the missiles of this
    /// caster's cast stop at `point` - each lands where it is once a step
    /// would take it further from there than it is (0x006ff2c0, 0x006fc290,
    /// flag 0x400000 in 0x007015d0).
    void setProjectilePosition(uint64_t casterGuid, uint8_t castCount, const glm::vec3& point);

    /// A unit as a missile's collision looks at it (0x006fcaa0, 0x006fc4a0,
    /// 0x006fbff0): its shape, what kind it is, the most of its run, swim
    /// and flight speeds (CMovement +0x94, +0x9c, +0xa4), and the vehicle
    /// it rides or is (0x0074c650 / 0x00748040), 0 for none.
    struct CollisionUnit {
        uint64_t guid = 0;
        missile_collision::UnitShape shape;
        missile_collision::UnitKind kind;
        float maxSpeed = 0.0f;
        uint64_t vehicle = 0;
    };
    /// Every unit in the world, or just those `only` names.
    using CollisionUnitsQuery = std::function<std::vector<CollisionUnit>(const std::vector<uint64_t>* only)>;
    void setCollisionUnitsQuery(CollisionUnitsQuery query) { collisionUnitsQuery_ = std::move(query); }
    /// Where CMSG_UPDATE_PROJECTILE_POSITION goes (0x00703640): the
    /// missile's caster, spell, cast count and where it met a unit.
    using ProjectilePositionSink =
        std::function<void(uint64_t casterGuid, uint32_t spellId, uint8_t castCount, const glm::vec3& point)>;
    void setProjectilePositionSink(ProjectilePositionSink sink) { projectilePositionSink_ = std::move(sink); }

    /// Let go of every missile flying at this render instance, with no
    /// impact (0x00703a80, as SMSG_PRE_RESURRECT does).
    void dropMissilesAt(uint32_t targetInstanceId);

    /// Whether the unit drawn by a CharacterRenderer instance holds a kit's
    /// weapon effects - its CreatureModelData +4 lacks 0x10 (0x0073a6c0,
    /// 0x006f8c50) - and then its AttachedEffectScale (+0x60); nothing when
    /// it does not.
    using WeaponEffectHolder = std::function<std::optional<float>(uint32_t renderInstanceId)>;
    void setWeaponEffectHolder(WeaponEffectHolder holder) { weaponEffectHolder_ = std::move(holder); }

    /// An aura's state kit (0x00724820): when a slot of the unit's auras
    /// takes a spell it did not have, the StateKit (SpellVisual +0x10) of
    /// the spell's visual goes on the unit, its models at their attachments,
    /// looping until the aura goes. Held back while a missile carrying the
    /// visual flies at the unit; it plays as the missile lands (0x00700e20).
    /// `casterGuid` is the aura's caster (0 for the unit itself), from which
    /// the kit's chains reach the unit (kit flag 0x1000, 0x007265c0).
    void applyAuraStateKit(uint64_t unitGuid, uint32_t spellId, uint32_t visualId, uint64_t casterGuid = 0);
    /// The aura gone from its slot (0x0071e930): every state kit of the spell
    /// leaves the unit (0x00743b40) and the visual's StateDoneKit (+0x14)
    /// plays once.
    void removeAuraStateKit(uint64_t unitGuid, uint32_t spellId, uint32_t visualId);
    /// SMSG_AURA_UPDATE's slots as the client takes each: one taking a spell
    /// it did not hold plays the spell's state kit (0x00724820), one losing
    /// its spell removes it (0x0071e930). The slots are kept here, so a
    /// refresh of the same spell plays nothing.
    void setUnitAuraSlot(uint64_t unitGuid, uint32_t slot, uint32_t spellId, uint64_t casterGuid = 0);
    /// SMSG_AURA_UPDATE_ALL: the slots it names, and every other one empty.
    struct AuraSlotSpell {
        uint32_t slot = 0;
        uint32_t spellId = 0;
        uint64_t casterGuid = 0;
    };
    void setUnitAuraSlots(uint64_t unitGuid, const std::vector<AuraSlotSpell>& slotSpells);
    /// The unit's slots shown afresh: what it shows dropped without its
    /// StateDoneKits, and the slots given played as if new - for auras taken
    /// while this could not resolve their visuals, or after reset().
    void replayUnitAuraSlots(uint64_t unitGuid, const std::vector<AuraSlotSpell>& slotSpells);
    /// The pose the unit's rider holds on its mount (+0xb7c): Mount, or the
    /// AnimID of a mount aura's state kit (0x00724820, 0x0071e930).
    uint32_t riderPose(uint64_t unitGuid) const;
    /// The AnimID (+8) of the newest state kit on a unit that animates it
    /// (0x0071e400): an aura's StateKit or a channel's ChannelKit (type 2,
    /// played with 0x1000 by 0x00745230) whose AnimID is above 0, unless the
    /// spell mounts (aura 78 sets 0x800000) - and whether the unit is put in
    /// it by its tier (not with kit Flags 0xc, 0x1000000).
    struct KitAnimation {
        uint32_t anim = 0;
        bool tiered = true;
    };
    [[nodiscard]] std::optional<KitAnimation> unitKitAnimation(uint64_t unitGuid) const;
    /// 0x00724060's walk of the unit's kits (+0xa8): the newest whose AnimID
    /// is a death (0x0071dde0) - a unit with one is dead to the client and
    /// plays it - and its Flags.
    struct DeathKit {
        uint32_t anim = 0;
        uint32_t kitFlags = 0;
    };
    [[nodiscard]] std::optional<DeathKit> unitDeathKit(uint64_t unitGuid) const;
    /// 0x007224d0: the loop a cast holds a unit in - the cast spell's
    /// PrecastKit's AnimID, else the channel's ChannelKit's - with the kit's
    /// Flags (+0x94).
    struct CastLoop {
        uint32_t anim = 0;
        uint32_t kitFlags = 0;
    };
    [[nodiscard]] std::optional<CastLoop> castLoop(uint32_t castSpellId, uint32_t channelSpellId);
    /// The animations a spell's kits give its caster: its PrecastKit's
    /// StartAnimID and AnimID, its CastKit's AnimID (-1 for none) - and
    /// whether the cast animates it at all (0x007fa2e0 sets +0xa38 0x400 for
    /// a PrecastKit with a StartAnimID or AnimID above 0).
    struct CastAnimations {
        int32_t precastStart = -1;
        int32_t precastAnim = -1;
        uint32_t precastFlags = 0;
        int32_t castAnim = -1;
        [[nodiscard]] bool animates() const { return precastStart > 0 || precastAnim > 0; }
    };
    [[nodiscard]] CastAnimations castAnimations(uint32_t spellId);
    /// A kit played on a unit's model, for the unit's own part of 0x0073b140
    /// (kit_animation::onKitPlayed): the instance, the kit's type, its
    /// StartAnimID, AnimID and Flags, whether its spell has a cast time and
    /// its visual's CastKit's AnimID. Not for a state kit, whose animation
    /// is unitKitAnimation's.
    struct KitAnimationPlay {
        uint32_t renderInstanceId = 0;
        uint32_t type = 0;
        int32_t startAnim = -1;
        int32_t anim = -1;
        uint32_t kitFlags = 0;
        bool castTime = false;
        int32_t castKitAnim = -1;
    };
    using KitAnimationSink = std::function<void(const KitAnimationPlay&)>;
    void setKitAnimationSink(KitAnimationSink sink) { kitAnimationSink_ = std::move(sink); }
    /// The active player, whose mount aura going puts its pose back
    /// (0x0071e930).
    using ActivePlayerResolver = std::function<uint64_t()>;
    void setActivePlayerResolver(ActivePlayerResolver resolver) { activePlayerResolver_ = std::move(resolver); }
    /// The active player's rider pose.
    uint32_t activePlayerRiderPose() const { return riderPose(activePlayerResolver_ ? activePlayerResolver_() : 0); }
    /// Whether a cinematic runs (0x005124d0, DAT_00bd07fc): a kit's effect
    /// plays no sound then (0x006f9840).
    using CinematicQuery = std::function<bool()>;
    void setCinematicQuery(CinematicQuery query) { cinematicQuery_ = std::move(query); }
    /// SMSG_SPELL_GO for a unit (0x0080e1b0): where its kits' chains go -
    /// the hit list less the unit itself (0x00724f50), and the place it was
    /// cast at (target flag 0x40), unless the visual has Flags 0x1 and there
    /// are hits (0x00715400).
    void setUnitCastTargets(uint64_t unitGuid, uint32_t spellId, const std::vector<uint64_t>& hits,
                            const std::optional<glm::vec3>& destination);
    /// A unit's channel, UNIT_CHANNEL_SPELL and UNIT_FIELD_CHANNEL_OBJECT
    /// (0x0073eb50): as the spell changes, the old one's effects leave the
    /// unit (0x00743b40) and the new one's ChannelKit (SpellVisual +0x18)
    /// goes on it, held like a state kit (0x0072bc70).
    void setUnitChannel(uint64_t unitGuid, uint32_t spellId, uint64_t channelObject);
    /// SMSG_SPELL_UPDATE_CHAIN_TARGETS for a unit (0x00741210): its hits
    /// are the new targets (0x00724f50), its channel object the first where
    /// the handler moved it (0 for unchanged), and the spell's effects go
    /// and its channel's kit comes again (0x0073eb50).
    void updateChainTargets(uint64_t unitGuid, uint32_t spellId, const std::vector<uint64_t>& targets,
                            uint64_t channelObject = 0);
    /// Every unit's channel this frame; a unit not named has none.
    struct ChannelState {
        uint64_t unitGuid = 0;
        uint32_t spellId = 0;
        uint64_t channelObject = 0;
    };
    void setUnitChannels(const std::vector<ChannelState>& channels);
    /// The unit a CharacterRenderer instance draws, 0 for none.
    using InstanceUnitResolver = std::function<uint64_t(uint32_t renderInstanceId)>;
    void setInstanceUnitResolver(InstanceUnitResolver resolver) { instanceUnitResolver_ = std::move(resolver); }
    /// A unit's CreatureModelData GeoBox height (+0x58 less +0x4c), which
    /// with its scale sets where a chain meets it (0x00717ad0).
    void setUnitHeight(std::function<float(uint32_t renderInstanceId)> height) { unitHeight_ = std::move(height); }
    /// Whether a unit has its melee weapons in its hands (+0xb5c 1), which a
    /// kit's swing trails need (0x00715ba0).
    using MeleeDrawnQuery = std::function<bool(uint64_t unitGuid)>;
    void setMeleeDrawnQuery(MeleeDrawnQuery query) { meleeDrawnQuery_ = std::move(query); }
    /// Where a kit's worn item goes (CharProc 17): the unit, the equipment
    /// slot, the item's display and inventory type; display 0 gives the
    /// unit its own back (0x006f82d0, 0x00723730).
    using WornItemSink = std::function<void(uint64_t unitGuid, int equipSlot, uint32_t displayId,
                                            uint8_t inventoryType)>;
    void setWornItemSink(WornItemSink sink) { wornItemSink_ = std::move(sink); }
    /// Where an object that is not a unit stands and faces (a game object a
    /// channel is aimed at), for a chain's end (0x007fae90).
    using ObjectFrameResolver = std::function<bool(uint64_t guid, glm::mat4& frame)>;
    void setObjectFrameResolver(ObjectFrameResolver resolver) { objectFrameResolver_ = std::move(resolver); }
    /// Spell.dbc SpellVisual of a spell, 0 for none.
    using SpellVisualResolver = std::function<uint32_t(uint32_t spellId)>;
    void setSpellVisualResolver(SpellVisualResolver resolver) { spellVisualResolver_ = std::move(resolver); }
    /// Whether a missile of a cast still flies (0x00804cc0): a dynamic
    /// object of that cast keeps its model hidden until then.
    using MissileInFlightQuery = std::function<bool(uint64_t caster, uint32_t spellId, uint32_t castTime)>;
    void setMissileInFlightQuery(MissileInFlightQuery query) { missileInFlightQuery_ = std::move(query); }
    /// The active mover (DAT_00ca1238) and the object the listener is
    /// (0x007450b0: the mover, else the player, else what the player looks
    /// through with far sight on): whose spell sounds keep their voice over
    /// a crowd's (audio/voice_priority.hpp).
    struct ActiveUnits {
        uint64_t mover = 0;
        uint64_t listener = 0;
    };
    using ActiveUnitsQuery = std::function<ActiveUnits()>;
    void setActiveUnitsQuery(ActiveUnitsQuery query) { activeUnitsQuery_ = std::move(query); }
    /// A transport's matrix, renderer coordinates (GameObject_C's +0x1a8,
    /// which 0x007132e0 hands its passengers each frame); none where it is
    /// not known.
    using TransportFrameQuery = std::function<std::optional<glm::mat4>(uint64_t transportGuid)>;
    void setTransportFrameQuery(TransportFrameQuery query) { transportFrameQuery_ = std::move(query); }
    /// The CharacterRenderer instance drawing a unit, 0 while it has none.
    using UnitInstanceResolver = std::function<uint32_t(uint64_t unitGuid)>;
    void setUnitInstanceResolver(UnitInstanceResolver resolver) { unitInstanceResolver_ = std::move(resolver); }
    /// The CharacterRenderer instance drawing a unit's mount (+0x98c), 0
    /// while it rides none.
    void setUnitMountInstanceResolver(UnitInstanceResolver resolver) {
        unitMountInstanceResolver_ = std::move(resolver);
    }
    /// A mount spell's mount (CharProc 16, 0x006f9670): the display of the
    /// creature its first aura-78 effect names - 0 while the creature is
    /// asked for (0x0067b6a0, 0x006f9610) - or nothing where it has none.
    using MountDisplayResolver = std::function<std::optional<uint32_t>(uint32_t spellId)>;
    void setMountDisplayResolver(MountDisplayResolver resolver) { mountDisplayResolver_ = std::move(resolver); }
    /// A display's model loaded for the character renderer, 0 where it
    /// cannot be (0x006f83d0).
    using MountModelLoader = std::function<uint32_t(uint32_t displayId)>;
    void setMountModelLoader(MountModelLoader loader) { mountModelLoader_ = std::move(loader); }
    /// The size a unit's model is drawn at (0x0071c0e0; the unit rides
    /// nothing while its mount transition runs, so no mount display's).
    using UnitScaleResolver = std::function<float(uint64_t unitGuid)>;
    void setUnitScaleResolver(UnitScaleResolver resolver) { unitScaleResolver_ = std::move(resolver); }
    /// Whether a unit rides (0x0051a230: its mount display, not leaving it).
    using UnitMountedQuery = std::function<bool(uint64_t unitGuid)>;
    void setUnitMountedQuery(UnitMountedQuery query) { unitMountedQuery_ = std::move(query); }
    /// The unit's mount display as the server has it (UNIT_FIELD_MOUNTDISPLAYID).
    using UnitMountFieldQuery = std::function<uint32_t(uint64_t unitGuid)>;
    void setUnitMountFieldQuery(UnitMountFieldQuery query) { unitMountFieldQuery_ = std::move(query); }
    /// Where a mount transition hands its unit over (0x007412b0, 0x00740450):
    /// the unit mounted on the display now, or 0 to put it down again.
    using MountSink = std::function<void(uint64_t unitGuid, uint32_t displayId)>;
    void setMountSink(MountSink sink) { mountSink_ = std::move(sink); }
    /// A unit was given its mount (0x0073d5d0): its transition ends there,
    /// its mount drawn from then on by the unit's own.
    void onUnitMounted(uint64_t unitGuid);
    /// Ground for a transition's mount: the highest floor in a column.
    using GroundQuery = std::function<std::optional<mount_transition::GroundHit>(const glm::vec3& top,
                                                                                 const glm::vec3& bottom)>;
    void setGroundQuery(GroundQuery query) { groundQuery_ = std::move(query); }
    /// The world's intersect (0x007a3b70, flags 0x120111): how far from
    /// `from` to `to` (0..1) the first surface is, either side.
    using SegmentQuery = std::function<std::optional<float>(const glm::vec3& from, const glm::vec3& to)>;
    void setSegmentQuery(SegmentQuery query) { segmentQuery_ = std::move(query); }
    /// Whether a unit shows its SpellVisual Flags 8 state kits (0x00720400):
    /// +0xa30 0x10000, its weapons away and no cast.
    using UnarmedKitsQuery = std::function<bool(uint64_t unitGuid)>;
    void setUnarmedKitsQuery(UnarmedKitsQuery query) { unarmedKitsQuery_ = std::move(query); }
    /// Whether a unit's health is below 1 (UNIT_FIELD_HEALTH, +0x48 of its
    /// descriptors): a missile reaching it plays no wound (0x00702db0).
    using UnitDeadQuery = std::function<bool(uint64_t unitGuid)>;
    void setUnitDeadQuery(UnitDeadQuery query) { unitDeadQuery_ = std::move(query); }
    /// A unit the client knows (0x004d4db0, type mask 8): where it stands
    /// and the instance drawing it. False when it is not there, which a
    /// bouncing missile turning to it passes over (0x007022d0).
    using UnitEndResolver = std::function<bool(uint64_t unitGuid, MissileEnd& end)>;
    void setUnitEndResolver(UnitEndResolver resolver) { unitEndResolver_ = std::move(resolver); }
    /// A unit's CreatureModelData AttachedEffectScale (+0x60), which sizes
    /// every kit model on it (0x006f8c50).
    using AttachedEffectScale = std::function<float(uint32_t renderInstanceId)>;
    void setAttachedEffectScale(AttachedEffectScale scale) { attachedEffectScale_ = std::move(scale); }
    /// A unit's CreatureModelData WorldEffectScale (+0x5c) (0x006f7950).
    void setWorldEffectScale(AttachedEffectScale scale) { worldEffectScale_ = std::move(scale); }
    /// What a kit's CharProc procedures read of its spell: its cast time
    /// (0x007ff180) and what it is aimed at (0x007fe1b0).
    struct KitSpellInfo {
        uint32_t castTimeMs = 0;
        uint32_t targetKind = 0;  ///< 2 enemies, 1 friends, 0 neither
        bool mounts = false;      ///< an effect applies aura 78, Mounted (0x00724820)
        /// The aura vision the player needs to see it on a unit
        /// (game::aura_vision::requiredVision); 0 for none.
        uint32_t requiredVision = 0;
    };
    using KitSpellResolver = std::function<KitSpellInfo(uint32_t spellId)>;
    void setKitSpellResolver(KitSpellResolver resolver) { kitSpellResolver_ = std::move(resolver); }
    /// The player's aura vision, PLAYER_FIELD_BYTES2's high byte: which of
    /// the auras asking for one (KitSpellInfo::requiredVision) it is shown.
    using PlayerVisionResolver = std::function<uint32_t()>;
    void setPlayerVisionResolver(PlayerVisionResolver resolver) { playerVisionResolver_ = std::move(resolver); }
    /// The creature cache's type flags (+0x964 +0xc) of the unit an instance
    /// draws; 0 for a player or a unit with no row.
    using UnitTypeFlags = std::function<uint32_t(uint32_t renderInstanceId)>;
    void setUnitTypeFlags(UnitTypeFlags flags) { unitTypeFlags_ = std::move(flags); }
    /// Where the light tint goes (CharProc 6): its colour and how far toward
    /// it, 0..255 (0x007ee300's 0xd38b51 and 0xd38b50).
    using LightTintSink = std::function<void(const glm::vec3& colour, uint32_t amount)>;
    void setLightTintSink(LightTintSink sink) { lightTintSink_ = std::move(sink); }

    /// Where a camera shake goes: the camera's list (0x00606330).
    using CameraShakeSink = std::function<void(const camera_shake::Shake&, const glm::vec3& origin)>;
    void setCameraShakeSink(CameraShakeSink sink) { cameraShakeSink_ = std::move(sink); }
    /// A SpellEffectCameraShakes row's shakes at `origin` (0x007fa620): a
    /// kit's ShakeID, or SMSG_CAMERA_SHAKE's.
    void playCameraShakes(uint32_t spellEffectCameraShakesId, const glm::vec3& origin);
    /// A SoundEntries sound at a place, once, at a voice priority.
    void playSoundAt(uint32_t soundId, const glm::vec3& position,
                     int priority = audio::voice_priority::kDefault);
    /// A sound on the player that the client plays as the active player's
    /// (0x006da130): at the listener, at 0.65 of its volume, with the
    /// listener at the character; else where it is - kept over a crowd's
    /// either way.
    void playOwnSoundAt(uint32_t soundId, const glm::vec3& position);
    /// The settings' "Spells" balance, over what each kit's own SoundEntries
    /// volume brings - the client scales these with the Effects channel alone.
    void setKitSoundVolumeScale(float scale) { kitSoundVolumeScale_ = scale; }

    /// The cast a dynamic object carries: DYNAMICOBJECT_CASTER, SPELLID and
    /// CASTTIME (0x00804cc0).
    struct DynamicObjectCast {
        uint64_t caster = 0;
        uint32_t spellId = 0;
        uint32_t castTime = 0;
    };
    /// A dynamic object come into view (DynamicObject_C, see
    /// dynamic_object_visual.hpp): its spell's visual's PersistentAreaKit
    /// model at `position` turned to `yaw` (radians about Z), sized by its
    /// DYNAMICOBJECT_RADIUS, type (BYTES' low byte) and own scale, made once
    /// the model has loaded; and the kit's sound looping there. While a
    /// missile of its cast flies, none of it shows. On a transport
    /// (`transportGuid`, its frame known), its model and its CharProc 9
    /// drops go with the transport from where they are now (0x00704910).
    void addDynamicObject(uint64_t guid, uint32_t visualId, const DynamicObjectCast& cast, uint8_t type,
                          float radius, float objectScale, const glm::vec3& position, float yaw,
                          uint64_t transportGuid = 0);
    /// The dynamic object gone: `destroyed` (SMSG_DESTROY_OBJECT) lets its
    /// model play its Decay first; out of range it goes at once.
    void removeDynamicObject(uint64_t guid, bool destroyed);

    // Advance lifetime timers and remove expired instances.
    void update(float deltaTime);

    // Remove all active precast visual instances (cast canceled/interrupted).
    void cancelAllPrecastVisuals();

    // Remove all active spell visual instances and reset caches.
    // Called on map change / combat reset.
    void reset();

private:
    // A kit model that plays once (or for the cast, a precast kit's).
    struct SpellVisualInstance {
        uint32_t instanceId;
        float elapsed;
        float duration;  // its lifetime in seconds
        bool isPrecast;  // true for precast effects (removed on cancel/interrupt)
        uint32_t attachmentId;  // the attachment it rides, where `attached`
        uint32_t attachInstanceId;  // CharacterRenderer instance the attachment belongs to
        bool attached = false;  // false: it stays where it was put in the world
        float scale = 1.0f;  // a kit weapon effect's, in its attachment's frame
        glm::mat4 local{1.0f};  // a SpellVisualKitModelAttach offset, in the attachment's frame
        /// 0x00744870: when its Stand has run once (seconds), its Decay,
        /// where `decays`, else its end; below 0 none.
        float switchAt = -1.0f;
        bool decays = false;
    };

    /// A model a kit hangs on a unit: a model column at its attachment
    /// (0x00744790), or a SpellVisualKitModelAttach row with its offset and
    /// turn (0x006f84f0). Attachment -1 is placed in the world at the unit
    /// (the kit's WorldEffect, +0x38, or a row without an attachment).
    struct KitModel {
        std::string path;
        int32_t attachment = -1;
        spell_kit::KitModelKind kind = spell_kit::KitModelKind::Column;
        glm::mat4 local{1.0f};
        float scale = 1.0f;
        float minScale = 0.0f;
        float maxScale = 1e30f;
    };
    /// A kit's LeftWeaponEffect or RightWeaponEffect: its
    /// SpellVisualEffectName model, Scale and allowed scales.
    struct KitWeaponEffect {
        std::string modelPath;
        bool left = false;
        float scale = 1.0f;
        float minScale = 0.0f;
        float maxScale = 1e30f;
    };
    struct KitRecord {
        uint32_t id = 0;
        std::vector<KitModel> models;
        std::vector<KitWeaponEffect> weaponEffects;  ///< +0x24, +0x28 (0x0073a6c0)
        uint32_t soundId = 0;  ///< SoundID (+0x3c), SoundEntries
        uint32_t flags = 0;  ///< SpellVisualKit Flags (+0x94)
        int32_t animId = -1;  ///< AnimID (+8)
        int32_t startAnimId = -1;  ///< StartAnimID (+4)
        uint32_t shakeId = 0;  ///< ShakeID (+0x40), SpellEffectCameraShakes
        /// CharProc (+0x44) and its CharParamZero..Three (+0x54..+0x84).
        std::array<uint32_t, 4> charProc{};
        std::array<std::array<float, 4>, 4> charParam{};  // [proc][param]
    };
    std::unordered_map<uint32_t, KitRecord> kits_;  // SpellVisualKit id → its models
    struct VisualAuraKits {
        uint32_t stateKit = 0;      ///< SpellVisual +0x10
        uint32_t stateDoneKit = 0;  ///< SpellVisual +0x14
        uint32_t channelKit = 0;    ///< SpellVisual +0x18
        uint32_t flags = 0;         ///< SpellVisual Flags (+0x34)
    };
    std::unordered_map<uint32_t, VisualAuraKits> visualAuraKits_;  // visualId → its aura kits
    /// visualId → its StateKit's AnimID (SpellVisualKit +8), where that is
    /// not negative (0x00724820).
    std::unordered_map<uint32_t, int32_t> visualStateKitAnim_;
    /// unitGuid → its rider pose (+0xb7c) where not Mount.
    std::unordered_map<uint64_t, uint32_t> riderPoses_;
    ActivePlayerResolver activePlayerResolver_;
    CinematicQuery cinematicQuery_;
    /// 0x00724820 and 0x0071e930: a mount aura on or off the unit sets its
    /// rider pose.
    void stepRiderPose(uint64_t unitGuid, uint32_t spellId, bool on);

    /// A kit model shown on a unit.
    struct KitModelInstance {
        uint32_t instanceId = 0;
        int32_t attachment = -1;  ///< -1: in the world, where it was put
        glm::mat4 local{1.0f};
        float scale = 1.0f;
        /// 0x007449c0: when its Stand has run once (seconds since it was put
        /// on), it holds its Hold; below 0 when it plays on as it is.
        float holdAt = -1.0f;
        float elapsed = 0.0f;
    };
    /// A state kit or a channel kit on a unit, held as long as the aura is.
    struct AuraKit {
        uint32_t spellId = 0;
        uint32_t visualId = 0;
        uint32_t kitId = 0;
        bool unarmedOnly = false;      ///< its visual has Flags 8
        bool playing = true;           ///< its kit is on the unit (not removed by 0x00720400)
        bool awaitingMissile = false;  ///< a missile carrying it is still flying at the unit
        /// Held for its chain's pulse (0x0072af60, kit Flags 0x1) until
        /// chainDeadlineMs, and never played if that passes (0x00728140).
        bool awaitingChain = false;
        uint32_t chainDeadlineMs = 0;
        uint64_t casterGuid = 0;       ///< the aura's caster, its chains' other end
        uint32_t boundInstance = 0;    ///< the instance its models hang on
        /// Its kit's SoundID, asked once as the kit goes onto the unit: a
        /// looping entry is held by the handle, tied to the unit and following
        /// it (0x004c5c80 -> 0x00879aa0), until the kit leaves; a one-shot has
        /// nothing left to hold.
        uint32_t soundHandle = 0;
        bool soundAsked = false;
        std::vector<KitModelInstance> models;
        /// Its kit's models (by their place in it) that are still loading.
        std::vector<size_t> loading;
    };
    struct UnitAuraKits {
        std::unordered_map<uint32_t, uint32_t> slots;  // aura slot → its spell
        std::vector<AuraKit> auras;
        spell_kit::UnarmedKitBits unarmedBits;
    };
    std::unordered_map<uint64_t, UnitAuraKits> unitAuraKits_;
    UnitInstanceResolver unitInstanceResolver_;
    UnitInstanceResolver unitMountInstanceResolver_;
    CameraShakeSink cameraShakeSink_;
    /// A SpellVisual's kits for a cast: PrecastKit (+4), CastKit (+8),
    /// ImpactKit (+0xc), CasterImpactKit (+0x38), TargetImpactKit (+0x3c),
    /// InstantAreaKit (+0x5c) and ImpactAreaKit (+0x60).
    struct VisualKits {
        uint32_t precast = 0;
        uint32_t cast = 0;
        uint32_t impact = 0;
        uint32_t casterImpact = 0;
        uint32_t targetImpact = 0;
        uint32_t instantArea = 0;
        uint32_t impactArea = 0;
    };
    std::unordered_map<uint32_t, VisualKits> visualKits_;
    /// A visual's PersistentAreaKit (+0x64) as a dynamic object shows it
    /// (0x00704b30, 0x00704f60): the effect's file, AreaEffectSize and Scale,
    /// and the kit's SoundID.
    struct PersistentArea {
        std::string modelPath;  ///< empty for no model
        float areaEffectSize = 0.0f;
        float effectScale = 0.0f;
        uint32_t soundId = 0;
        /// The kit's CharProc 9 (blizzard_object.hpp): the model that falls,
        /// empty for none, and how many a second (CharParamOne).
        std::string fallingModel;
        float fallingPerSecond = 0.0f;
    };
    std::unordered_map<uint32_t, PersistentArea> persistentAreas_;
    struct DynamicObjectVisual {
        uint64_t guid = 0;
        PersistentArea area;
        uint8_t type = 0;
        float radius = 0.0f;
        float objectScale = 1.0f;
        glm::vec3 position{0.0f};
        float yaw = 0.0f;
        uint32_t instanceId = 0;   ///< 0 until the model has loaded
        uint32_t soundHandle = 0;
        bool hasHold = false;
        float sequenceEndsIn = -1.0f;  ///< seconds to the sequence's end, < 0 none
        bool decaying = false;
        DynamicObjectCast cast;
        /// +0x150 & 2: held hidden while a missile of its cast flies.
        bool held = false;
        /// On a transport: the transport, its matrix where the object was
        /// made, inverted, and how far it has moved it since (0x00704910):
        /// `position` is then where it was made.
        uint64_t transportGuid = 0;
        glm::mat4 fromMadeFrame{1.0f};
        std::optional<glm::mat4> moved;
        glm::mat4 madeModel{1.0f};  ///< the model's matrix as made
    };
    std::vector<DynamicObjectVisual> dynamicObjects_;
    /// A CharProc 9's falling models (0x007fbd70, blizzard_object.hpp),
    /// which outlast their object until the last has played.
    struct FallingModels {
        uint64_t ownerGuid = 0;  ///< the dynamic object, 0 once it has gone
        std::string modelPath;
        glm::vec3 centre{0.0f};
        float radius = 0.0f;
        float perSecond = 0.0f;
        float carried = 0.0f;
        /// +0x144 while +0x184 is set: the frame `centre` and the falls'
        /// places are in, the object's; it stays once the object has gone.
        std::optional<glm::mat4> frame;
        struct Fall {
            glm::vec3 position{0.0f};
            float startsIn = 0.0f;  ///< seconds until it plays
            uint32_t instanceId = 0;
            float endsIn = -1.0f;  ///< seconds to its Stand's end, once playing
        };
        std::vector<Fall> falls;
    };
    std::vector<FallingModels> fallingModels_;
    std::mt19937 fallingRng_{0x7fc220u};
    void updateFallingModels(float deltaTime);
    void stopFallingModels(uint64_t ownerGuid);
    void updateDynamicObjects(float deltaTime);
    void releaseDynamicObject(DynamicObjectVisual& object);
    /// 0x00704f60: what the object shows besides its model, unless held.
    void startDynamicObjectKit(DynamicObjectVisual& object);
    bool missileInFlight(const DynamicObjectCast& cast) const;
    /// 0x00745230 on a unit (renderInstanceId, 0 for none) or at a place:
    /// the kit's sound, its models, its weapon effects (precast and cast
    /// kits), its camera shake and its colour. Returns a state kit's models.
    using KitPlayExtra = SpellKitPlayExtra;
    std::vector<KitModelInstance> playKitOnUnit(uint32_t kitId, spell_kit::KitType type,
                                               uint32_t renderInstanceId, const glm::vec3& position,
                                               const glm::vec3* place, uint32_t castTimeMs = 0,
                                               uint32_t spellId = 0, const KitPlayExtra& extra = {});
    /// The kit's SoundID (+0x3c) as 0x00745230 plays it with the kit, through
    /// the kit's effect or the unit (spell_kit::kitSoundOwnVoice).
    ///
    /// A looping entry of a kit that is held on - a state or channel kit, a
    /// precast kit, an area kit at a place (spell_kit::kitSoundLoops) - runs as
    /// long as the kit does and goes with it (0x004c5c80), so it is only
    /// started where `holds` says the caller keeps the kit's end to stop it
    /// with; its handle comes back for that. Anywhere else the entry is unheard
    /// rather than left running, and a one-shot plays out on its own: both give
    /// back 0.
    ///
    /// `visualId` is the spell visual the kit belongs to (0: none known); its
    /// Flags 0x10 keeps the listener branch of spell_kit::kitSoundAtListener off.
    uint32_t playKitSound(const KitRecord& kit, spell_kit::KitType type, uint32_t renderInstanceId,
                          const glm::vec3& position, bool holds = false, uint32_t visualId = 0);
    /// SpellVisual Flags (castColumns_.flags) of a visual, 0 where unknown.
    uint32_t visualFlags(uint32_t visualId);
    float kitSoundVolumeScale_ = 1.0f;  ///< The settings' "Spells" balance
    /// A kit's looping sound the caller holds only for a while: a precast
    /// kit's, for its cast's time. 3.3.5a's visuals give 1775 of them.
    struct HeldKitSound {
        uint32_t handle = 0;
        uint32_t endsMs = 0;  ///< colourClockMs_ when the kit it came with goes
        /// The unit's model the sound is tied to (0x004c5c80 -> 0x00879aa0
        /// writes the unit's guid into the sound): it follows it. 0 for none.
        uint32_t renderInstanceId = 0;
    };
    std::vector<HeldKitSound> heldKitSounds_;
    /// Their casts are over: the sounds go with them.
    void expireHeldKitSounds();
    /// The unit's virtual 0x104 (0x0072af60): a kit with Flags 0x1 of a
    /// spell whose visual has a chain kit (0x00800bf0) waits on its unit
    /// (0x00728050) for a chain's pulse to reach it, ten seconds at most.
    struct WaitingKit {
        uint64_t unitGuid = 0;
        uint32_t spellId = 0;
        uint32_t kitId = 0;
        spell_kit::KitType type = spell_kit::KitType::Cast;
        bool hasPlace = false;
        glm::vec3 place{0.0f};
        uint32_t castTimeMs = 0;
        int32_t counter = -1;
        uint32_t deadlineMs = 0;
        /// 0x00728050's mode (+0x28): 0 waits for a chain's pulse and is
        /// dropped at its deadline; 1 is timed and plays at it (0x00728140).
        uint32_t mode = 0;
    };
    std::vector<WaitingKit> waitingKits_;
    /// 0x00800bf0: whether any of the visual's cast, impact, state, channel,
    /// caster and target impact kits runs a chain (0x007fe470).
    bool visualHasChainKit(uint32_t visualId) const;
    /// The unit's virtual 0xc0 (0x00722760): its kits waiting on the spell
    /// with this counter play.
    void releaseWaitingKits(uint64_t unitGuid, uint32_t spellId, int32_t counter);
    /// 0x00728140: at its time, a timed kit plays and a chain's wait runs
    /// out unplayed.
    void expireWaitingKits();
    /// Each unit's chain counter (+0xf58), two on for each chain kit.
    std::unordered_map<uint64_t, int32_t> unitChainCounters_;
    /// A kit's camera shake where it plays (0x0073b140, 0x006f9840).
    void playKitShake(uint32_t kitId, const glm::vec3& origin);
    /// playSpellAreaKits and playDestinationAreaKits: the ImpactAreaKit
    /// timed `impactDelayMs` from now where there is a delay, at once where
    /// there is none.
    void playAreaKits(uint32_t visualId, const glm::vec3& place, bool missileCarriesImpact, uint32_t spellId,
                      uint64_t casterGuid, std::optional<uint32_t> impactDelayMs);
    /// A kit's colour fade (CharProc 13) on the unit drawn by an instance,
    /// and its light tint (CharProc 6), for its spell.
    void playKitColourFade(uint32_t kitId, uint32_t renderInstanceId, uint32_t spellId);
    /// Whether a kit's CharProc 1 and 13 colour this unit for this spell.
    bool kitColoursUnit(uint32_t renderInstanceId, uint32_t spellId) const;
    /// Each unit's alpha from its auras' kits (CharProc 14), the latest's.
    void updateUnitAlphas();
    std::unordered_map<uint32_t, float> unitKitAlphas_;  // render instance → the alpha it was given
    /// CharProc 15's fades (0x0071a940), by render instance, until they go back.
    std::unordered_map<uint32_t, spell_kit::TimedAlpha> timedAlphas_;
    /// CharProc 11's holds (0x006f80b0): the unit's animation held until its
    /// effects of the spell go, and whether it was held already.
    struct AnimationHold {
        uint64_t unitGuid = 0;
        uint32_t spellId = 0;
        uint32_t renderInstanceId = 0;
        bool wasHeld = false;
        bool mountWasHeld = false;  ///< its mount's, or none had to be held
    };
    std::vector<AnimationHold> animationHolds_;
    /// CharProc 17's worn items, until the unit's effects of the spell go.
    struct WornItem {
        uint64_t unitGuid = 0;
        uint32_t spellId = 0;
        int equipSlot = -1;
    };
    std::vector<WornItem> wornItems_;
    WornItemSink wornItemSink_;
    /// CharProc 16's transitions (0x006f9670), one a unit: the effect (its
    /// unit, spell and kit) owning the mount's model (+0x98's, effect +0)
    /// and the AUMountTransitionObject (+0x90).
    struct MountTransition {
        uint64_t unitGuid = 0;
        uint32_t spellId = 0;
        bool precast = false;      ///< a precast kit's: it goes as the cast does
        uint32_t castEndMs = 0;
        uint32_t displayId = 0;    ///< 0 while its creature is asked for
        uint32_t modelInstance = 0;
        uint32_t riderInstance = 0;
        bool birthSeen = false;
        mount_transition::State state;
        /// The rider's ground normal (+0x9d8), eased (0x007193f0).
        glm::vec3 riderNormal{0.0f, 0.0f, 1.0f};
        uint32_t riderNormalMs = 0;
        /// The rider was drawn tilted or held, to be put back.
        bool riderTilted = false;
    };
    /// The rider back to its plain matrix and its animation free.
    void releaseMountRider(const MountTransition& t);
    std::vector<MountTransition> mountTransitions_;
    MountDisplayResolver mountDisplayResolver_;
    MountModelLoader mountModelLoader_;
    UnitScaleResolver unitScaleResolver_;
    UnitMountedQuery unitMountedQuery_;
    UnitMountFieldQuery unitMountFieldQuery_;
    MountSink mountSink_;
    GroundQuery groundQuery_;
    SegmentQuery segmentQuery_;
    CollisionUnitsQuery collisionUnitsQuery_;
    ProjectilePositionSink projectilePositionSink_;
    /// 0x007265c0 case 16 for a kit on a unit.
    void startMountTransition(uint32_t renderInstanceId, uint32_t spellId, spell_kit::KitType type,
                              uint32_t castTimeMs);
    /// 0x007fca30's walk: each transition stepped (0x007fb7f0), its mount
    /// placed (0x0071fbf0) and its rider carried (0x007193f0).
    void updateMountTransitions();
    /// 0x006f87c0's part: the transition goes - the unit mounted where it
    /// arrived (0x007412b0), `resync` then setting it to the server's
    /// (0x007fec00) - and its mount's model with it.
    void endMountTransition(size_t index, bool resync);
    /// The light tint playing (CharProc 6), and handed to the sink.
    std::optional<spell_kit::LightTint> lightTint_;
    bool lightTinted_ = false;
    void updateLightTint();

    /// The SpellChainEffects rows, loaded on first use.
    std::unordered_map<uint32_t, spell_chain::ChainEffect> chainEffects_;
    bool chainEffectsLoaded_ = false;
    const spell_chain::ChainEffect* chainEffect(uint32_t id);
    /// What a chain reads of a SpellVisual: MissileAttachment (+0x40) with
    /// MissileCastOffset, MissileDestinationAttachment (+0x28) with
    /// MissileImpactOffset (y negated), Flags 0x200 (0x007fc5f0, 0x007fabf0).
    struct VisualEnds {
        int32_t sourceAttachment = -1;
        int32_t destinationAttachment = -1;
        glm::vec3 castOffset{0.0f};
        glm::vec3 impactOffset{0.0f};
        uint32_t flags = 0;  ///< SpellVisual Flags (+0x34)
    };
    std::unordered_map<uint32_t, VisualEnds> visualEnds_;
    const VisualEnds* visualEndsForSpell(uint32_t spellId) const;
    /// A LightningObject (0x007fc5f0): node 0 the unit, the rest its targets
    /// (0 for the place), a bolt from node to node, each drawn by a
    /// CLightning while it shows.
    struct ChainObject {
        const spell_chain::ChainEffect* effect = nullptr;
        uint32_t spellId = 0;
        std::vector<uint64_t> nodes;
        std::optional<glm::vec3> place;  ///< flag 2: the place, with the impact offset
        int32_t sourceAttachment = -1;
        glm::vec3 castOffset{0.0f};
        glm::vec3 impactOffset{0.0f};  ///< where it meets an object that is not a unit
        std::vector<spell_chain::Bolt> bolts;
        std::vector<std::optional<spell_chain::Lightning>> lightning;  ///< one a bolt
        uint32_t endMs = 0;
        /// Flag 1 (the kit's ParamTwo): held by the effect that made it until
        /// that goes (0x007fc990), the unit and spell it belongs to.
        bool held = false;
        uint64_t ownerUnit = 0;
        uint32_t ownerSpell = 0;
    };
    std::vector<ChainObject> chains_;
    spell_chain::Rng chainRng_;
    /// SMSG_SPELL_GO's targets of each unit's last cast.
    struct CastTargets {
        std::vector<uint64_t> hits;
        std::optional<glm::vec3> place;
    };
    std::unordered_map<uint64_t, CastTargets> castTargets_;
    struct UnitChannel {
        uint32_t spellId = 0;
        uint64_t object = 0;
    };
    std::unordered_map<uint64_t, UnitChannel> unitChannels_;
    InstanceUnitResolver instanceUnitResolver_;
    std::function<float(uint32_t)> unitHeight_;
    ObjectFrameResolver objectFrameResolver_;
    /// 0x007265c0 cases 0 and 12 for a kit on `unitGuid` for `spellId`;
    /// `otherSource` names the unit kit flag 0x1000 draws from.
    void startKitChains(const KitRecord& kit, uint64_t unitGuid, uint32_t spellId, uint64_t otherSource);
    /// A state or channel kit as it plays (0x0073b140 for type 2): its sound
    /// and its shake and colour on the unit, then its CharProcs (0x007265c0) -
    /// its chains, and 16's mount transition.
    void startStateKitOnUnit(uint64_t unitGuid, AuraKit& aura, uint64_t otherSource);
    /// The state or channel kit's SoundID as it goes onto the unit, once for
    /// the model it hangs on: a looping entry held in the aura until the kit
    /// leaves it, a one-shot just played.
    void askAuraKitSound(AuraKit& aura, const KitRecord& kit, uint32_t instance, const glm::vec3& unitPos);
    /// 0x0072af60 for a state or channel kit (counter -1): held when its kit
    /// has Flags 0x1 and the visual runs a chain.
    void holdStateKitForChain(AuraKit& aura);
    /// Their waits run out: the kits go unplayed (0x00728140).
    void expireStateKitWaits();
    /// 0x00743b40's part for chains: those the unit's effects of the spell
    /// held let go (0x007fc990).
    void releaseChains(uint64_t unitGuid, uint32_t spellId);
    /// 0x0072bc70: the channel spell's ChannelKit on the unit.
    void applyChannelKit(uint64_t unitGuid, uint32_t spellId);
    /// 0x00743b40: every effect of the spell leaves the unit.
    void removeUnitSpellEffects(uint64_t unitGuid, uint32_t spellId);
    /// 0x007fca30 with 0x007fae90 and 0x009ab730: each bolt's ends, its
    /// lightning made, moved and dropped, and the strips handed on.
    void updateChains(float deltaTime);
    /// CharProc 8's swing trails (0x007e4ff0): one a weapon in the unit's
    /// hands, at its hand attachment.
    struct WeaponSwing {
        uint32_t renderInstanceId = 0;
        uint32_t attachment = 0;
        swing_trail::Trail trail;
    };
    std::vector<WeaponSwing> swings_;
    MeleeDrawnQuery meleeDrawnQuery_;
    /// 0x00715ba0: a trail on each weapon in the unit's hands.
    void startSwingTrails(uint32_t renderInstanceId, const swing_trail::Start& start);
    /// The strips of this frame - the swing trails, then the chains by their render layer
    /// (0x009ab070) - handed to the M2 renderer.
    void publishClientStrips();
    bool publishedStrips_ = false;
    /// 0x007faa40: where a chain leaves its unit.
    bool chainSourcePoint(uint32_t renderInstanceId, const ChainObject& chain, glm::vec3& out) const;
    /// 0x007fabf0: where a chain meets a unit for its spell.
    bool chainUnitPoint(uint32_t renderInstanceId, uint32_t spellId, glm::vec3& out) const;
    /// The unit's feet raised three quarters of its height, and its frame.
    bool unitMiddle(uint32_t renderInstanceId, glm::vec3& middle, glm::mat4& frame) const;
    KitSpellResolver kitSpellResolver_;
    PlayerVisionResolver playerVisionResolver_;
    UnitTypeFlags unitTypeFlags_;
    KitAnimationSink kitAnimationSink_;
    LightTintSink lightTintSink_;
    /// The unit's colour from its auras' kits (CharProc 1) - the latest's -
    /// or its fade, set on each unit's model; white once neither is left.
    void updateUnitColours();
    std::unordered_map<uint32_t, spell_kit::ColourFade> colourFades_;  // render instance → its fade
    std::unordered_set<uint32_t> colouredInstances_;  // instances last given a colour
    uint32_t colourClockMs_ = 0;
    /// SpellEffectCameraShakes id → its CameraShakes rows, loaded on first use.
    std::unordered_map<uint32_t, std::vector<camera_shake::Shake>> spellEffectShakes_;
    bool cameraShakesLoaded_ = false;
    void loadCameraShakes();
    SpellVisualResolver spellVisualResolver_;
    MissileInFlightQuery missileInFlightQuery_;
    ActiveUnitsQuery activeUnitsQuery_;
    /// Whether a render instance draws the active mover / the listener.
    [[nodiscard]] bool instanceIsMover(uint32_t renderInstanceId) const;
    [[nodiscard]] bool instanceIsListener(uint32_t renderInstanceId) const;
    TransportFrameQuery transportFrameQuery_;
    UnarmedKitsQuery unarmedKitsQuery_;
    UnitDeadQuery unitDeadQuery_;
    UnitEndResolver unitEndResolver_;
    /// Bring a bouncing missile's target up to where its unit is now: false
    /// when the unit has gone (0x007022d0 finding none).
    bool resolveBounceHop(BounceHop& hop);
    MissileMissSink missileMissSink_;
    AttachedEffectScale attachedEffectScale_;
    /// 0x00720400 for a unit: hide or show its Flags 8 kits as asked.
    void stepUnarmedKits(uint64_t unitGuid, UnitAuraKits& unit, bool force);
    /// Its models off the unit's model, its held sound kept (a model change).
    void hideAuraKitModels(AuraKit& aura);
    /// The kit leaves the unit: its models go, and the looping sound it held
    /// with them.
    void hideAuraKit(AuraKit& aura);
    /// Each frame: the unit's kits follow it, onto a new model when it has
    /// one, and its Flags 8 kits show as 0x00720400 has them.
    void updateAuraKits(float deltaTime);
    /// A kit model's place this frame on the unit drawn by renderInstanceId;
    /// false when it has no such attachment (0x006f8c50 removes the effect).
    bool kitModelTransform(uint32_t renderInstanceId, int32_t attachment, const glm::mat4& local,
                           float effectScale, float minScale, float maxScale, glm::mat4& out, float& scale);
    /// Where a world-placed kit model goes (0x006f8ae0): where the unit
    /// stands, turned as it faces and sized by it, or at `place`.
    glm::mat4 worldKitModelTransform(const KitModel& model, uint32_t renderInstanceId, const glm::vec3& position,
                                     const glm::vec3* place);
    /// Play a kit's models (0x00745230) of the given type on a unit or at a
    /// place: a state kit's returned, held until removed; the others into
    /// activeSpellVisuals_, once or (precast) for the cast.
    /// One whose model is still loading goes on as it is there: a state kit's
    /// are named in `loading` for the holder to ask for, the others wait here.
    std::vector<KitModelInstance> playKitModels(const KitRecord& kit, spell_kit::KitType type,
                                                uint32_t renderInstanceId, const glm::vec3& position,
                                                const glm::vec3* place, uint32_t castTimeMs = 0,
                                                std::vector<size_t>* loading = nullptr);
    /// One of them: what it came to, and for a state kit the instance held.
    EffectModelState playKitModel(const KitModel& model, uint32_t kitFlags, spell_kit::KitType type,
                                  uint32_t renderInstanceId, const glm::vec3& position, const glm::vec3* place,
                                  uint32_t castTimeMs, std::vector<KitModelInstance>& held);

    /// A one-shot or precast kit model just put on: its animation and
    /// lifetime as its kit's callback has them (0x00744870, 0x007435a0).
    void addKitModel(uint32_t instanceId, spell_kit::KitModelLife life, bool isPrecast, uint32_t castTimeMs,
                     bool attached, uint32_t attachment, uint32_t attachInstanceId, float scale,
                     const glm::mat4& local);
    /// 0x0073a6c0: hang a kit's weapon effects in the caster's hands.
    void playKitWeaponEffects(const std::vector<KitWeaponEffect>& effects, uint32_t attachInstanceId,
                              bool isPrecast, uint32_t castTimeMs);
    WeaponEffectHolder weaponEffectHolder_;
    /// SpellVisualEffectName's models by id, kept for playEffectModelOnUnit.
    std::unordered_map<std::string, uint32_t> effectIdsByName_;
    std::unordered_map<uint32_t, std::string> effectNamePaths_;
    std::unordered_map<uint32_t, float> effectNameScales_;  ///< SpellVisualEffectName Scale
    /// SpellVisual.dbc's rows, whole, for 0x00720f80's merges.
    std::unordered_map<uint32_t, spell_visual_merge::Row> visualRows_;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> mergedVisualIds_;
    uint32_t nextMergedVisualId_ = 0x40000000u;  ///< above every SpellVisual id
    std::map<std::pair<uint32_t, std::string>, uint32_t> itemMissileVisualIds_;
    /// A visual's aura and area kits for one made out of it.
    void copyOwnKits(uint32_t from, uint32_t to);
    /// The SpellVisual columns a cast reads (0xFFFFFFFF where the layout has none).
    struct CastColumns {
        uint32_t hasMissile = 0xFFFFFFFFu;
        uint32_t missileModel = 0xFFFFFFFFu;
        uint32_t flags = 0xFFFFFFFFu;
        uint32_t missileAttachment = 0xFFFFFFFFu;
        uint32_t missileDestination = 0xFFFFFFFFu;
        uint32_t missileSound = 0xFFFFFFFFu;
        uint32_t missileMotion = 0xFFFFFFFFu;
        uint32_t castOffset[3] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        uint32_t impactOffset[3] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        uint32_t kits[7] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                            0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    };
    CastColumns castColumns_;
    /// A visual's missile, cast kits and ends from its row.
    void buildCastEntries(uint32_t vid, const spell_visual_merge::Row& row);
    /// A unit's CreatureModelData WorldEffectScale (+0x5c), which sizes
    /// the kit models it places in the world (0x006f7950).
    AttachedEffectScale worldEffectScale_;

    // A missile in flight (CMissile).
    struct ActiveMissile {
        uint32_t instanceId = 0;        // 0 while its model is loaded
        std::string waitingModel;       // that model
        uint32_t visualId = 0;
        glm::vec3 position{0.0f};
        float speed = 0.0f;
        float scale = 1.0f;
        // The target: its instance while it exists (0 once it has gone, or
        // for a point), the attachment the missile aims at on it (-1 = its
        // origin), and where the aim point was last seen - which is where the
        // missile lands if the target despawns, as FUN_006ff320 keeps it.
        uint32_t targetInstanceId = 0;
        uint32_t casterInstanceId = 0;  // whose impact kit is its CasterImpactKit (0x00700e20)
        uint32_t spellId = 0;
        int32_t targetAttachment = -1;
        glm::vec3 impactOffset{0.0f};
        glm::vec3 lastTarget{0.0f};
        std::vector<MissileEnd> impacts;  // where the impact kit plays on arrival
        // The missed units it answers for on arrival (+0xa8 with the miss
        // reasons +0xc8, or its own target with +0x94), and whether only on
        // landing on that unit.
        std::vector<MissedUnit> misses;
        bool missesAtUnit = false;
        float elapsed = 0.0f;
        float maxLifetime = 0.0f;
        uint32_t soundHandle = 0;  // its MissileSound, looping where it flies
        // Whose cast it is (+0, +0x20), and where SMSG_SET_PROJECTILE_POSITION
        // stops it (+0x14c, flag 0x400000).
        uint64_t casterGuid = 0;
        uint8_t castCount = 0;
        bool hasStop = false;
        glm::vec3 stopPoint{0.0f};
        // An ADJUST_MISSILE cast's flight, planned at launch from `arcStart`.
        bool adjusted = false;
        spell_missile::MissileArc arc;
        glm::vec3 arcStart{0.0f};
        // Its SpellMissileMotion script (+0x17c; 0 for none, or once it has
        // raised), which copy of how many it is (+0x110, +0x114), where it
        // was let go (+0x38), how far that was from the target (+0x184), its
        // three randoms (+0x188), how far along it is (+0xf8, flag 0x1000)
        // and its speed before the script (+0x28).
        uint32_t motionId = 0;
        bool hasMotion = false;
        int32_t missileIndex = 0;
        int32_t missileCount = 1;
        glm::vec3 firePos{0.0f};
        float startDistance = 0.0f;
        std::array<float, 3> rands{};
        float progress = 0.0f;
        float baseSpeed = 0.0f;
        // Flag 0x800, a motion's or an ADJUST_MISSILE's: it faces the way it
        // is drawn moving, from where it was last drawn (+0x5c).
        bool facesDrawnMotion = false;
        glm::vec3 lastDrawn{0.0f};
        // The last way it faced that way (+0x194), once it has (flag
        // 0x100000): a move under 0.01 is blended with it.
        bool hasDrawnDelta = false;
        glm::vec3 drawnDelta{0.0f};
        // A bouncing missile's targets with whether each was hit (flag 0x200;
        // +0xa4/+0xa8 and the miss reasons +0xc4/+0xc8) and which it flies to
        // (+0xf0). Its speed at launch, and the ADJUST_MISSILE flight (flag
        // 0x10000, dropped once a plan finds no arc) with the time flown
        // before this hop - the hit time (+0x134) runs from the cast.
        std::vector<BounceHop> hops;
        size_t hopIndex = 0;
        float launchSpeed = 0.0f;
        bool hasTrajectory = false;
        MissileTrajectory trajectory;
        // Its collision object (+0x148, 0x00700880): its path from above
        // and the units it may meet, in the order they are traced.
        bool hasCollision = false;
        missile_collision::Path collisionPath;
        std::vector<uint64_t> collisionUnits;
        float flownBeforeHop = 0.0f;
        // How long before its launch the cast made it (+0xe4 to +0x180),
        // which its first launch makes up for (0x007022d0).
        float sinceCast = 0.0f;
        // Where its model was last placed: the world matrix a landing
        // missile is kept at (0x00700700).
        glm::mat4 lastTransform{1.0f};
        bool placed = false;
    };
    // A missile that has landed and plays IMPACT (0x00700700): its model,
    // carried on the target's attachment where it reached one, until the
    // animation ends.
    struct LandedMissile {
        uint32_t instanceId = 0;
        uint32_t targetInstanceId = 0;
        int32_t attachment = -1;
        glm::mat4 local{1.0f};
        float remaining = 0.0f;
    };
    std::vector<LandedMissile> landedMissiles_;
    /// 0x00700700 for a missile model that is placed (flag 0x8000): IMPACT
    /// played on it where it landed, false when it has no such sequence and
    /// is to go at once.
    bool keepLandedMissile(const ActiveMissile& missile);
    void updateLandedMissiles(float deltaTime);
    /// Point a missile at `to` from where it is and plan its flight, as
    /// 0x007022d0 does at a launch and at each relaunch (`relaunch`), which
    /// keeps the speed it flies at.
    void aimMissile(ActiveMissile& missile, const MissileVisual& visual, const MissileEnd& to,
                    bool relaunch = false);
    /// 0x00700880's end: a client-controlled missile on an arc whose row has
    /// Flags 0x3c gets its collision object and the units it may meet.
    void planMissileCollision(ActiveMissile& missile, const glm::vec3& target);
    /// 0x006fc9b0 for a step from `from` to `to`: the share of it at which it
    /// meets one of its units, -1 for none.
    float traceMissileStep(const ActiveMissile& missile, const glm::vec3& from, const glm::vec3& to) const;
    /// Launch the visual's missile (launchSpellMissile's body) with `hops`
    /// for it to bounce along after `to`, which is hop `firstHop`.
    bool launchMissile(uint32_t visualId, float speed, const MissileEnd& from, const MissileEnd& to,
                       std::vector<MissileEnd> impacts, const MissileTrajectory* trajectory, uint32_t spellId,
                       uint64_t casterGuid, uint8_t castCount, std::vector<BounceHop> hops,
                       size_t firstHop = 0, std::vector<MissedUnit> misses = {}, bool missesAtUnit = false,
                       float sinceCastSeconds = 0.0f);
    /// One frame of a missile's motion script (0x00700350, 0x00700550,
    /// 0x006feb20): where it is drawn and how its model is turned, its speed
    /// changed; the drawn place is its own where it has no script.
    glm::vec3 runMissileMotion(ActiveMissile& missile, const glm::vec3& target, glm::mat4& turn);

    void loadSpellVisualDbc();
    /// The M2Renderer model id for an effect model; 0 when it is not ready.
    ///
    /// A model not yet loaded is read, parsed and its textures decoded on a
    /// worker, and only uploaded here once that is done - each of those was
    /// 3 to 175 ms on the main thread, a hitch at every new spell a crowd
    /// cast. Until then the effect is left out, as the client leaves out a
    /// model still loading. With syncEffectLoads_ set (the player's own
    /// casts and the spells on them) it is loaded there and then, as before.
    /// A model that cannot be loaded is remembered and never read again.
    uint32_t acquireEffectModel(const std::string& modelPath);
    /// Upload the effect models whose worker has finished, a few a frame.
    void finishEffectModelLoads();
    /// The effects whose model is still loading, each played as it is there.
    struct EffectWaiting {
        std::string modelPath;
        std::function<void()> play;
    };
    EffectWait<EffectWaiting> effectsWaiting_;
    [[nodiscard]] EffectModelState effectModelState(const std::string& modelPath);
    /// A missile under way without its model, as that is there.
    void showWaitingMissile(ActiveMissile& missile, const glm::vec3& target);
    /// Upload a prepared model (a PreparedEffectModel, private to the .cpp);
    /// false, and the model remembered as failed, when it cannot be.
    bool uploadEffectModel(uint32_t modelId, const std::string& modelPath, void* preparedModel);
    struct PendingEffectLoad;
    std::unordered_map<uint32_t, std::shared_ptr<PendingEffectLoad>> pendingEffectLoads_;
    bool syncEffectLoads_ = false;
    /// Whether the player's character is one of these render instances.
    [[nodiscard]] bool involvesPlayer(uint32_t instanceA, uint32_t instanceB = 0) const;
    /// Hand a kit model's events to the effect it is (setInstanceEventOwner).
    void setEffectEventOwner(uint32_t instanceId, uint32_t unitInstanceId);
    glm::vec3 missileSource(const MissileVisual& visual, const MissileEnd& from) const;
    /// Where the missile aims this frame; forgets a target that has gone.
    glm::vec3 missileTargetPoint(ActiveMissile& missile) const;
    void updateMissiles(float deltaTime);
    /// Start the missile's looping sound where it is; 0 when it has none or
    /// it cannot be played.
    uint32_t startMissileSound(uint32_t soundId, const glm::vec3& position, int priority);
    struct LoadedSound;
    const LoadedSound* soundEntry(uint32_t soundId);
    /// A SpellMissile.dbc row, null when there is none (or no file).
    const spell_missile::SpellMissileRow* spellMissileRow(uint32_t id);
    std::unordered_map<uint32_t, spell_missile::SpellMissileRow> spellMissileRows_;
    bool spellMissileDbcLoaded_ = false;
    /// SpellMissileMotion.dbc: a row's script and how many missiles fly.
    struct MissileMotionRow {
        std::string script;
        int32_t missileCount = 0;
    };
    const MissileMotionRow* missileMotionRow(uint32_t id);
    std::unordered_map<uint32_t, MissileMotionRow> missileMotionRows_;
    bool missileMotionDbcLoaded_ = false;
    /// The scripts compiled so far, and those that would not compile.
    std::unique_ptr<missile_motion::Scripts> missileScripts_;
    std::unordered_set<uint32_t> failedMotionScripts_;
    /// The randoms a missile is launched with (0x007022d0, 0x00464580).
    std::mt19937 missileRng_{std::random_device{}()};

    M2Renderer* m2Renderer_ = nullptr;
    Renderer* renderer_ = nullptr;
    pipeline::AssetManager* cachedAssetManager_ = nullptr;

    std::vector<SpellVisualInstance> activeSpellVisuals_;
    std::vector<ActiveMissile> activeMissiles_;
    std::unordered_map<uint32_t, MissileVisual> missileVisuals_;      // visualId → missile
    /// A missile model held on its caster until it flies (Unit_C +0xfa8,
    /// +0xfac the cast count).
    struct HeldMissile {
        uint32_t instanceId = 0;
        uint32_t casterInstanceId = 0;
        uint32_t attachment = 0;
        float scale = 1.0f;
        uint8_t castCount = 0;
    };
    std::unordered_map<uint32_t, HeldMissile> heldMissiles_;  // caster render instance → held
    bool heldMissileTransform(const HeldMissile& held, glm::mat4& out) const;
    bool heldMissilePosition(const HeldMissile& held, glm::vec3& out) const;
    void updateHeldMissiles();
    struct LoadedSound {
        std::vector<uint8_t> data;
        float volume = 1.0f;
        float minDistance = 0.0f;  ///< MinDistance (26)
        float cutoff = 0.0f;       ///< DistanceCutoff (27)
        /// Flags (25) whole: 0x200 loops, and 0x400/0x800 ask the play for a
        /// pitch or a volume swing (audio/sound_entry.hpp).
        uint32_t flags = 0;
        bool loops = false;        ///< Flags (25) 0x200
    };
    std::unordered_map<uint32_t, LoadedSound> soundEntries_;           // SoundEntries id → its file, empty if none
    pipeline::NoWaitReads soundReads_;                                    // their files still coming from the streaming server
    std::unordered_map<std::string, uint32_t> spellVisualModelIds_;   // M2 path → M2Renderer modelId
    std::unordered_set<uint32_t> spellVisualFailedModels_;           // modelIds that failed to load (negative cache)
    uint32_t nextSpellVisualModelId_ = 999000; // Reserved range 999000-999799
    bool spellVisualDbcLoaded_ = false;
    /// A one-shot model whose sequence has no length: what it is given.
    static constexpr float SPELL_VISUAL_DEFAULT_DURATION = 2.0f;
};

} // namespace rendering
} // namespace wowee
