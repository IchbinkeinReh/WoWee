#pragma once

#include <limits>

#include "rendering/model_sphere.hpp"
#include "rendering/memory_report.hpp"

#include "rendering/vk_shader.hpp"
#include "rendering/shadow_params.hpp"
#include "rendering/blob_shadow.hpp"

#include "pipeline/m2_loader.hpp"
#include "rendering/m2_track_sampler.hpp"
#include "rendering/m2_vertex_lights.hpp"
#include "rendering/rt_see_through.hpp"
#include "rendering/motion_vectors.hpp"
#include "rendering/vehicle_seat.hpp"
#include "rendering/animation/animation_data.hpp"
#include "rendering/animation/upper_body.hpp"
#include "rendering/animation/base_animation.hpp"
#include "rendering/animation/kit_animation.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/wmo_doodad_light.hpp"
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <memory>
#include <vector>
#include <optional>
#include <functional>
#include <array>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <utility>
#include <future>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <atomic>
#include <chrono>

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering {

// Forward declarations
class Camera;
class Frustum;
class VkContext;
class VkTexture;
class RtScene;
namespace rt_lights { struct PointLight; }

// Enchant visual (glint, glow) attached to a weapon at one of the weapon model's
// own item-visual attachment points.
struct WeaponEffectAttachment {
    uint32_t effectModelId;
    uint32_t effectInstanceId;
    glm::vec3 offset;          // attachment position on the weapon model
};

// Weapon attached to a character instance at a bone attachment point
struct WeaponAttachment {
    uint32_t weaponModelId;
    uint32_t weaponInstanceId;
    uint32_t attachmentId;     // 1=RightHand, 2=LeftHand
    uint16_t boneIndex;
    glm::vec3 offset;
    glm::mat4 localTransform{1.0f}; // sheath/hand orientation after attachment point
    float sheathPush = 0.0f;   // smoothed outward push when the arm swings into the blade
    std::vector<WeaponEffectAttachment> effects;
};

/**
 * Character renderer for M2 models with skeletal animation
 *
 * Features:
 * - Skeletal animation with bone transformations
 * - Keyframe interpolation (linear position/scale, slerp rotation)
 * - Vertex skinning (GPU-accelerated via bone SSBO)
 * - Texture loading from BLP via AssetManager
 */
class CharacterRenderer {
public:
    CharacterRenderer();
    ~CharacterRenderer();

    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout, pipeline::AssetManager* am,
                    VkRenderPass renderPassOverride = VK_NULL_HANDLE,
                    VkSampleCountFlagBits msaaSamples = VK_SAMPLE_COUNT_1_BIT);
    void shutdown();
    /// How far units are drawn and posed: the world's far clip (T673 - a
    /// unit whose name shows and that can be targeted is drawn; it was cut
    /// at 130 yards, its name standing on the floor past that).
    /// WOWEE_CHAR_RENDER_RADIUS still overrides it.
    void setViewDistance(float yards) {
        if (yards > 0.0f) viewDistance_ = yards;
    }
    void clear();  // Remove all models/instances/textures but keep pipelines/pools

    void setAssetManager(pipeline::AssetManager* am) { assetManager = am; }

    /// Takes the model as it is; shared with no other id (a copy is made).
    bool loadModel(const pipeline::M2Model& model, uint32_t id);
    /// Keeps the model by reference: ids loaded from the same file hold one
    /// copy (see shareModel). The model is never written after this.
    bool loadModel(std::shared_ptr<const pipeline::M2Model> model, uint32_t id);

    /// One parsed model per file for the whole process: the M2 read with its
    /// .skin and every external .anim (pipeline::loadM2WithAllAnimations or
    /// the same steps), keyed by its path (case and slashes do not matter).
    /// Answers the one already kept for the path while anything still holds
    /// it - `parsed` is then dropped - and keeps `parsed` otherwise. Only
    /// complete, unaltered parses may go in: every holder sees the same one.
    [[nodiscard]] static std::shared_ptr<const pipeline::M2Model> shareModel(
        const std::string& m2Path, std::shared_ptr<const pipeline::M2Model> parsed);
    /// The one kept for the path, if anything still holds it.
    [[nodiscard]] static std::shared_ptr<const pipeline::M2Model> sharedModel(const std::string& m2Path);
    /// Distinct models in that registry still alive.
    [[nodiscard]] static size_t sharedModelCount();

    uint32_t createInstance(uint32_t modelId, const glm::vec3& position,
                           const glm::vec3& rotation = glm::vec3(0.0f),
                           float scale = 1.0f);

    // oneShotReturnAnim: animation to resume (looping) when a non-looping
    // animation finishes; 0 = Stand. Lets NPC one-shot emotes return to their
    // persistent work/state loop instead of idling.
    //
    // What a unit is asked is first made the animation of its tier the model
    // has (see setAnimationTier); whatever plays, the model plays it from its
    // own sequence or the one along AnimationData's Fallbacks that stands in
    // for it.
    void playAnimation(uint32_t instanceId, uint32_t animationId, bool loop = true,
                       uint32_t oneShotReturnAnim = 0);
    /// The unit's animation tier (UNIT_FIELD_BYTES_1 byte 3, +0xb80: 0 the
    /// ground, 3 flying...), which the client picks the animations it is asked
    /// for by.
    void setAnimationTier(uint32_t instanceId, uint8_t tier);
    /// The unit an instance draws, as the client reads it: how it moves, sits,
    /// casts, swings and rides. Given it, what the instance is asked is shared
    /// between its body and its upper body - the key bone the client picks,
    /// SpineLow else the head - as the client shares it (upper_body::decide);
    /// without it the body takes everything.
    void setUnitAnimationState(uint32_t instanceId, const upper_body::Unit& unit);
    /// The mount drawn under a unit, 0 for none. While the unit rides, its
    /// mount's model is the one it shows: what it is asked - its base
    /// animation, a jump, a landing - plays on that where it is one of a
    /// mount's, what follows a one-shot there is the unit's, and its own body
    /// holds the rider's pose. A mount new under it is given the unit's base
    /// animation as the unit's state comes.
    void setRiderMount(uint32_t riderInstanceId, uint32_t mountInstanceId);
    /// The unit last given to the instance (setUnitAnimationState), none
    /// before it was given one.
    [[nodiscard]] const upper_body::Unit* unitAnimationState(uint32_t instanceId) const;
    /// +0x9f8: the stand state its animation was last given for.
    [[nodiscard]] std::optional<uint8_t> unitStandStateSeen(uint32_t instanceId) const;
    /// What the unit plays - its upper body's own animation, else its body's;
    /// -1 for nothing.
    [[nodiscard]] int32_t unitPlaying(uint32_t instanceId) const;
    /// How far into what unitPlaying() names it is, in milliseconds; -1 for
    /// nothing (for the MCP state: whether an animation is moving or held).
    [[nodiscard]] float unitPlayingTime(uint32_t instanceId) const;
    /// A spell visual kit played on the unit: its animation, as the client
    /// plays it (kit_animation::onKitPlayed).
    void playKitAnimation(uint32_t instanceId, const kit_animation::KitPlay& kit);
    /// Plays what a unit is in when nothing else is asked of it, as the client
    /// asks it on a change of how it moves (base_animation::pick); nothing
    /// where that leaves what plays. For an instance given its unit
    /// (setUnitAnimationState).
    void playBaseAnimation(uint32_t instanceId);
    /// A cast's or a channel's end: the unit is out of it first, and the base
    /// animation asked after, so that a cast loop started as a loop is let go
    /// of. Asked with the state of the frame before, the cast still on, it was
    /// kept: a finished craft went on with its loop for good.
    void castEnded(uint32_t instanceId, bool channel);
    /// The unit's stand state changed: from under, Birth or Emerge; going
    /// under, Submerge; else the base animation, which sits it down, lies it
    /// down or gets it up from the state it was in.
    void standStateChanged(uint32_t instanceId, uint8_t standState);
    /// The wound a unit shows for a blow it takes (upper_body::wound), as the
    /// unit is put in it - nothing where it shows none or the model has no
    /// sequence of it.
    [[nodiscard]] std::optional<upper_body::Wound> woundFor(uint32_t instanceId, bool critical);
    /// Plays it, once, unblended, on the upper body's key bone or the whole
    /// body, past what the client decides.
    void playWound(uint32_t instanceId, const upper_body::Wound& wound);
    /// The loop a unit rests in - its stand state's (sitting, sleeping,
    /// kneeling...) or 0 for Stand. A one-shot played with no return anim
    /// goes back to it, so a seated unit that is hit stays seated.
    void setRestAnimation(uint32_t instanceId, uint32_t restAnim);
    /// An arm on an animation of its own, as the client plays one on a key bone
    /// and the bones below it: 0 the left, from ShoulderL (key bone 2), 1 the
    /// right, from ShoulderR (3). It plays once at its own rate from its own
    /// start, whatever the body does, and the arm follows the body again when
    /// it ends. `eventId` names the M2 event ("$SHL", "$SHR") reported when the
    /// arm's animation reaches it. False when the model has no such animation
    /// or no such shoulder.
    bool playArmAnimation(uint32_t instanceId, int arm, uint32_t animationId, uint32_t eventId);
    /// Both arms back to the body's animation.
    void stopArmAnimations(uint32_t instanceId);
    /// The animation an arm plays on its own; nothing when it follows the
    /// body.
    [[nodiscard]] std::optional<uint32_t> armAnimation(uint32_t instanceId, int arm) const;
    /// A key bone and everything below it on an animation of its own, looped.
    /// False where the model lacks the bone or the animation. `once` plays it
    /// through a single time and gives the bone back to the body at its end.
    /// `then`, with `once`, loops that animation on the bone at the end in
    /// place of giving it back.
    bool playKeyBoneAnimation(uint32_t instanceId, int32_t keyBoneId, uint32_t animationId, bool once = false,
                              std::optional<uint32_t> then = std::nullopt);
    /// How far into its own animation a key bone is, in ms; nothing where it
    /// plays none, or another.
    [[nodiscard]] std::optional<float> keyBoneAnimationTime(uint32_t instanceId, int32_t keyBoneId,
                                                            uint32_t animationId) const;
    /// The key bone back to the body. False where it had none.
    bool stopKeyBoneAnimation(uint32_t instanceId, int32_t keyBoneId);
    /// playKeyBoneAnimation for a vehicle's seat: while it plays, nothing the
    /// vehicle is asked takes the bone, and a one-shot's end gives it back to
    /// the body.
    bool playVehicleKeyBoneAnimation(uint32_t instanceId, int32_t keyBoneId, uint32_t animationId, bool once = false);
    /// Whether the model has the key bone.
    [[nodiscard]] bool hasKeyBone(uint32_t instanceId, int32_t keyBoneId) const;
    /// Whether the instance is hung on a seat (setInstanceSeat).
    [[nodiscard]] bool isInstanceSeated(uint32_t instanceId) const {
        auto it = instances.find(instanceId);
        return it != instances.end() && it->second.seatParent != 0 && !it->second.seatIsMount;
    }
    /// What the arms' animations reached since the last call: bit 0 the
    /// left arm's event, 1 the right's; bit 2 the left's end, 3 the right's.
    uint8_t takeArmAnimationEvents(uint32_t instanceId);
    /// The model held at an attachment of the instance - a weapon - with
    /// one of its events: where the event is in the world, and the ambient
    /// light the held model is drawn in. Nothing when nothing is held there
    /// or its model has no such event.
    struct HeldModelEvent {
        glm::vec3 position{0.0f};
        glm::vec3 ambient{0.0f};
    };
    [[nodiscard]] std::optional<HeldModelEvent> heldModelEvent(uint32_t instanceId, uint32_t attachmentId,
                                                               uint32_t eventId) const;
    static constexpr uint8_t kArmEventLeft = 1, kArmEventRight = 2, kArmEndLeft = 4, kArmEndRight = 8;

    /// Advances every instance's animation; poses the bones only of those in
    /// (or near) the view `viewProjection` describes, when one is given.
    void update(float deltaTime, const glm::vec3& cameraPos = glm::vec3(0.0f),
                const glm::mat4* viewProjection = nullptr);

    /** Pre-allocate GPU resources (bone SSBOs, descriptors) on main thread before parallel render. */
    void prepareRender(uint32_t frameIndex);
    /// Which batches a render() call draws. Blended batches leave no depth
    /// behind, so whatever is drawn after them paints over them where it is
    /// further away. The client sorts every model of the scene - doodads and
    /// units alike - by its distance and draws the blended ones far to near,
    /// so the world draws Opaque here, and a unit's Blended batches in turn
    /// among the doodads' (see planBlended and M2Renderer::BlendedInterleave).
    enum class Phase { All, Opaque, Blended };
    /// onlyInstance: draw that instance alone (0 = all of them).
    /// gbuffer: the opaque phase into the ray traced lighting's G-buffer
    /// pass, with the pipelines built for it.
    /// part / parts: of all the instances drawn (onlyInstance 0), the part'th
    /// of that many runs, in the order one call would draw them - so the
    /// parts, recorded on as many threads and executed in turn, draw what one
    /// call draws, in the same order.
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                Phase phase = Phase::All, uint32_t onlyInstance = 0, bool gbuffer = false,
                uint32_t part = 0, uint32_t parts = 1);

    /// The units' part of the motion pass (MotionVectorPass), only while a
    /// temporal upscaler is on: every unit drawn opaque this frame whose
    /// transform or pose changed since the previous frame, again with both.
    /// Main thread, after the scene is recorded.
    void recordMotion(const MotionDrawContext& ctx);
    /// What recordMotion keeps, dropped at shutdown.
    void releaseMotion();
    /// What it remembers of the frames, dropped while no upscaler wants it.
    void forgetMotion();

    /// An instance with blended batches, and its squared distance from the camera.
    struct BlendedDraw {
        float distSq;
        uint32_t instanceId;
    };
    /// The instances render(Phase::Blended) would draw, furthest first.
    std::vector<BlendedDraw> planBlended(const Camera& camera) const;
    /// The blended batches of one instance.
    /// A faded one over its z-fill, laid down with the other faded ones'
    /// before the first of them (zfillPipeline_).
    void renderBlendedInstance(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                               const Camera& camera, uint32_t instanceId);
    void recreatePipelines();
    /// The five main-pass pipelines, which initialize() and
    /// recreatePipelines() both need and each used to describe.
    void buildMainPassPipelines(VkDevice device, VkRenderPass mainPass,
                                VkSampleCountFlagBits samples,
                                wowee::rendering::VkShaderModule& charVert,
                                wowee::rendering::VkShaderModule& charFrag);
    [[nodiscard]] bool initializeShadow(VkRenderPass shadowRenderPass);
    /// Once a frame, before the first renderShadow: hands back this frame
    /// slot's texture sets and marks a new frame for the bone copies.
    /// renderShadow is then called once per shadow cascade.
    void beginShadowFrame(uint32_t frameIndex);
    /// The units' own tile of the atlas (shadow_unit_tile.hpp), as one pass
    /// of renderShadow sorts the units by it: the tile's own pass draws only
    /// those that reach into it (`intoTile`), a cascade's only those it does
    /// not hold whole.
    struct ShadowTileFilter {
        glm::mat4 lightSpace{0.0f};
        float halfExtent = 0.0f;
        bool intoTile = false;
    };
    void renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                      const glm::vec3& shadowCenter = glm::vec3(0), float shadowRadius = 1e9f,
                      const ShadowTileFilter* tileFilter = nullptr);

    void setInstancePosition(uint32_t instanceId, const glm::vec3& position);
    void setInstanceRotation(uint32_t instanceId, const glm::vec3& rotation);
    [[nodiscard]] std::optional<glm::vec3> getInstanceRotation(uint32_t instanceId) const;
    /// A one-shot that ends holds its last frame instead of going back to the
    /// rest loop - a rider whose mount transition has arrived.
    void setInstanceHoldsLastFrame(uint32_t instanceId, bool holds);
    /// The end: the matrix's turn blended by `weight` toward `fullRotation`
    /// (Euler angles as setInstanceRotation takes them), each element of the
    /// two linearly; 0 turns it off.
    void setInstanceTiltBlend(uint32_t instanceId, const glm::vec3& fullRotation, float weight);
    /// The rate the body's sequence last advanced at.
    [[nodiscard]] float getInstancePlaybackRate(uint32_t instanceId) const;
    /// The lag between the facing and the drawn body, shown on the SpineLow and
    /// Head key bones (4 and 6) as turns about their Z; body_yaw::update splits
    /// it between them.
    void setInstanceTorsoYaw(uint32_t instanceId, float spineYawRad, float headYawRad = 0.0f);
    void moveInstanceTo(uint32_t instanceId, const glm::vec3& destination, float durationSeconds);
    /// How fast the unit drawn by this instance is moving, in yards a second
    /// (zero standing). Its movement animation plays at this over the
    /// sequence's movingSpeed, as the client's does; see
    /// m2_track::locomotionPlaybackRate. Set it before playAnimation, which
    /// also reads it to carry the stride over from one movement sequence to
    /// the next.
    void setLocomotionSpeed(uint32_t instanceId, float yardsPerSecond);
    void startFadeIn(uint32_t instanceId, float durationSeconds);
    void setInstanceOpacity(uint32_t instanceId, float opacity);
    /// The unit's display's share of its model (unit_alpha::ofDisplay), under
    /// any spell kit's; its weapons take it too.
    void setInstanceDisplayAlpha(uint32_t instanceId, float alpha);
    /// The mouseover highlight on one instance, off on every other.
    void setHighlightedInstance(uint32_t instanceId);
    /// How much of the model the camera's closeness leaves, on top of its own
    /// opacity; its weapons go with it.
    void setInstanceCameraAlpha(uint32_t instanceId, float alpha);
    /// A spell kit's alpha on the unit, on top of its own: faded to over
    /// `seconds`, or set at once where that is 0 or it is already there. Its
    /// weapons take it too.
    void setInstanceKitAlpha(uint32_t instanceId, float alpha, float seconds);
    /// Stop the instance's animation where it is, or `atMs` into its sequence
    /// (no further than its length), or let it run again. Answers whether it
    /// was stopped already.
    bool setInstanceAnimationFrozen(uint32_t instanceId, bool frozen, std::optional<float> atMs = std::nullopt);
    /// The unit's colour, which its direct light is multiplied by: a spell
    /// kit's; white for none.
    void setInstanceDiffuseColour(uint32_t instanceId, const glm::vec3& colour);
    void setInstanceScale(uint32_t instanceId, float scale);
    [[nodiscard]] const pipeline::M2Model* getModelData(uint32_t modelId) const;
    /// An item model (a helm, a shoulder) already loaded for someone, by what
    /// it was loaded from; 0 when there is none or it has since been unloaded.
    /// The next wearer shares it: loading one per wearer read, parsed and
    /// uploaded the same mesh again for every NPC in a city, 20 to 115 ms each.
    [[nodiscard]] uint32_t sharedItemModelId(const std::string& key) const;
    /// Whether loadTexture would answer this path from its cache.
    [[nodiscard]] bool hasTexture(const std::string& path) const;
    void rememberSharedItemModel(const std::string& key, uint32_t modelId);
    [[nodiscard]] const pipeline::M2Model* getInstanceModelData(uint32_t instanceId) const;
    /// The geosets an instance draws (setActiveGeosets), sorted; empty for
    /// none known or one that draws all (MCP player_look).
    [[nodiscard]] std::vector<uint16_t> instanceActiveGeosets(uint32_t instanceId) const;
    void setActiveGeosets(uint32_t instanceId, const std::unordered_set<uint16_t>& geosets);
    /// Opt an instance into the Skin Extra head-detail batch. Only a character
    /// whose type 8 slot has been filled from CharSections should ask for it.
    void setDrawSkinExtra(uint32_t instanceId, bool enabled);

    /// Counts the head-batch diagnostic lines so it stops after a few.
    std::atomic<int> headBatchCanaryCount_{0};
    void setGroupTextureOverride(uint32_t instanceId, uint16_t geosetGroup, VkTexture* texture);
    void setTextureSlotOverride(uint32_t instanceId, uint16_t textureSlot, VkTexture* texture);
    void clearTextureSlotOverride(uint32_t instanceId, uint16_t textureSlot);
    void setInstanceVisible(uint32_t instanceId, bool visible);
    /// A rider waiting for its mount (rider_mount_wait): not drawn, nor its
    /// shadows, ray-traced pieces or what it holds, while it still animates.
    /// Apart from setInstanceVisible, which the camera and vehicles own.
    void setInstanceHeldBack(uint32_t instanceId, bool heldBack);
    /// Whether its bones have been computed at least once (posedOnce).
    bool isInstancePosed(uint32_t instanceId) const;
    /// A passenger hung on its vehicle's model: drawn each frame by
    /// vehicle_seat::passengerWorld on the parent's attachment, or on the
    /// parent's own matrix where it lacks it, still animating as itself.
    /// `attachmentId` -1 asks for no attachment.
    void setInstanceSeat(uint32_t instanceId, uint32_t parentInstanceId, int32_t attachmentId,
                         const vehicle_seat::PassengerPose& pose);
    void clearInstanceSeat(uint32_t instanceId);
    /// Another unit on its mount: hung on the mount's seat attachment, at its
    /// own size, so it goes with the seat as the mount moves it. 0 takes it
    /// off.
    void setRiderSeat(uint32_t riderInstanceId, uint32_t mountInstanceId);
    /// The passenger flies into or out of its seat instead of sitting in it; a
    /// flight with no end flies to the seat setInstanceSeat gave it. Nothing
    /// ends it.
    void setInstanceSeatFlight(uint32_t instanceId, const std::optional<vehicle_seat::Flight>& flight);
    /// The matrix its seat puts the passenger at this frame; nothing without a
    /// seat or its vehicle.
    [[nodiscard]] std::optional<glm::mat4> seatTargetMatrix(uint32_t instanceId) const;
    /// The seat's ride animation holds the passenger's body: its start once,
    /// then its loop. In its seat, what it is asked is shared as any unit's is,
    /// the seat holding the body (upper_body::decide with Unit::seatedRide):
    /// its upper body - from SpineLow, else the head - takes what is no stand,
    /// and a stand gives it back to what the seat's upper ride animation has it
    /// stand as, or to the body without one. Seated with no ride animation but
    /// an upper one, that is what the whole unit stands as, and nothing is
    /// held. Nothing releases it.
    void setSeatAnimation(uint32_t instanceId, const std::optional<vehicle_seat::RideAnimation>& ride);
    /// The passenger plays what its seat's parent plays and nothing of its own.
    void setMirrorsSeatParent(uint32_t instanceId, bool mirrors);
    /// Where an attachment of the instance's model is in the model, unposed.
    /// Nothing where the model lacks it.
    [[nodiscard]] std::optional<glm::vec3> modelAttachmentPosition(uint32_t instanceId, uint32_t attachmentId) const;

    /// What a unit's floor search finds under its feet.
    using FloorQuery = std::function<pipeline::wmo_doodad_light::ObjectFloorState(const glm::vec3&)>;
    /// Whether a point is in a WMO group drawn in the camera's interior pass.
    using InteriorPassQuery = std::function<bool(const glm::vec3&)>;
    /// Asks `floorAt` for every instance that has moved since it was last
    /// asked, and works out what each is drawn with this frame. The client
    /// keeps a unit's floor light as it walks; in an interior a unit is lit by
    /// the floor's vertex colour from a fixed direction and not by the sun, on
    /// a transition face partly by the zone's light, and its ambient eases
    /// toward whichever it stands in. Its direct light is halved, easing, while
    /// its feet are in the terrain's baked shadow. In a group of the camera's
    /// interior pass it takes the camera's fog colour (`inInteriorPass`).
    /// `zoneAmbient` and `zoneDirect` are the zone's light now, `seconds` the
    /// frame's time. `floorGeneration` changes whenever the buildings the
    /// floors are found in do (WMORenderer::instanceGeneration): every instance
    /// is then asked again, moving or not, in its turn.
    void refreshInteriorLights(const FloorQuery& floorAt, const InteriorPassQuery& inInteriorPass,
                               const glm::vec3& zoneAmbient, const glm::vec3& zoneDirect, float seconds,
                               uint64_t floorGeneration = 0, float frameAmbientScale = 1.0f,
                               float frameDirectScale = 1.0f);
    void removeInstance(uint32_t instanceId);
    bool getAnimationState(uint32_t instanceId, uint32_t& animationId, float& animationTimeMs, float& animationDurationMs) const;
    /// The bounding-sphere radius of the sequence the instance is playing, none
    /// without one.
    [[nodiscard]] std::optional<float> currentSequenceBoundRadius(uint32_t instanceId) const;
    /// What a model plays on a slot, as the client reads it: the shown
    /// sequence's AnimationData id and variation index. `arm` -1 is the body, 0
    /// / 1 an arm on its own sequence. None for an arm following the body, and
    /// for a one-shot that has run out.
    struct AnimationSlot {
        uint32_t animationId = 0;
        uint32_t variation = 0;
    };
    [[nodiscard]] std::optional<AnimationSlot> animationSlot(uint32_t instanceId, int arm = -1) const;
    /// Everything an M2 instance needs to pose its particles as this one is
    /// posed: world matrix, bones, and the sequence and times tracks sample at.
    bool getInstancePose(uint32_t instanceId, glm::mat4& model,
                         const std::vector<glm::mat4>*& bones, int& sequenceIndex,
                         float& animationTimeMs, float& globalTimeMs) const;
    /// Footfall ($FSD) event times in ms for the sequence the instance is
    /// currently playing; nullptr if the model has none for that sequence.
    [[nodiscard]] const std::vector<uint32_t>* getFootstepEventTimes(uint32_t instanceId) const;
    /// A model event a unit's callback plays (unit_event::classify), as the
    /// animation passed it: its id, its data and where it is in the world.
    struct FiredEvent {
        uint32_t instanceId = 0;
        uint32_t id = 0;
        uint32_t data = 0;
        glm::vec3 position{0.0f};
    };
    /// The events update() found since the last call, handed over once.
    [[nodiscard]] std::vector<FiredEvent> takeFiredEvents();
    [[nodiscard]] bool hasAnimation(uint32_t instanceId, uint32_t animationId) const;
    /// Whether the instance's model plays the animation from a sequence of
    /// its own: the id's, or one its AnimationData Fallbacks reach.
    [[nodiscard]] bool playsAnimation(uint32_t instanceId, uint32_t animationId) const;
    bool getAnimationSequences(uint32_t instanceId, std::vector<pipeline::M2Sequence>& out) const;
    bool getInstanceModelName(uint32_t instanceId, std::string& modelName) const;
    bool getInstanceBounds(uint32_t instanceId, glm::vec3& outCenter, float& outRadius) const;
    /// getInstanceBounds for the pointer's pick, every frame for every unit:
    /// the same sphere, its turned centre kept with the turn and the box it
    /// was worked out from rather than turned again.
    bool getInstancePickBounds(uint32_t instanceId, glm::vec3& outCenter, float& outRadius) const;
    /// Where a world ray (`direction` unit length) first meets the triangles
    /// the instance draws - its active geosets, in the pose it was last drawn
    /// in - no farther than `maxDistance`; none if it misses them
    /// (rendering::ray_mesh, as the client's first pick pass).
    [[nodiscard]] std::optional<float> rayHitInstance(uint32_t instanceId, const glm::vec3& origin,
                                                      const glm::vec3& direction, float maxDistance) const;

    /// How tall this character stands, from its feet to the top of its head,
    /// with its scale applied. The model origin is at the feet.
    bool getInstanceHeight(uint32_t instanceId, float& outHeight) const;

    /// Where one of the skeleton's named bones sits, in model Z with the
    /// instance's scale applied. The key bone ids are WoW's own: 4 is the
    /// lower spine, 6 the head, 7 the jaw.
    ///
    /// A bone is where a thing actually is. A fraction of the bounding box is
    /// where it usually is, which is not the same for a race whose hair is
    /// half the distance from its chin to the top of the box.
    bool getInstanceKeyBonePivotZ(uint32_t instanceId, int32_t keyBoneId, float& outZ) const;
    /// Where the camera pivots on this model, above its feet, as the client
    /// works it out for the unit it follows (standing): the Breath attachment's
    /// (17) bind height plus 3.5/36, or nine tenths of the collision box where
    /// the model has none - at the instance's scale.
    bool getInstanceCameraPivotZ(uint32_t instanceId, float& outZ) const;
    /// The top of an animation's bounds at the instance's scale; false where
    /// the model has no such sequence.
    bool getInstanceSequenceTopZ(uint32_t instanceId, uint32_t animId, float& outZ) const;
    bool getInstancePosition(uint32_t instanceId, glm::vec3& outPos) const;
    /// The instance's world matrix - position, facing and scale - which an
    /// effect parented to the unit rides on.
    bool getInstanceFrame(uint32_t instanceId, glm::mat4& outFrame) const;
    /// Where one of the instance's own model's events is this frame: its
    /// position through its bone, then the model's placement. False when the
    /// model has no such event.
    bool getEventPosition(uint32_t instanceId, uint32_t eventId, glm::vec3& out) const;
    /// An event's first time in the sequence an animation plays on the
    /// instance's model (the primary one, as playAnimation picks it), in ms
    /// from its start; 0 where the model has no such sequence or the event no
    /// time in it. Null for no instance.
    [[nodiscard]] std::optional<uint32_t> getAnimationEventTime(uint32_t instanceId, uint32_t animationId,
                                                                uint32_t eventId) const;
    /// Where the instance is drawn is moved by this, on top of its position (a
    /// mount transition carrying its rider); zero for none.
    void setInstanceRenderOffset(uint32_t instanceId, const glm::vec3& offset);
    /// Riding the traced water's waves ("Ride the waves", Renderer::
    /// updateWaveRide): the instance is drawn raised by `heave` and leant by
    /// `tilt` about where it stands, and then moved by `world` (a ship's own
    /// ride, carrying what stands on its deck). Drawn only: its position,
    /// and every query of it, stay where the game puts it.
    void setInstanceWaveRide(uint32_t instanceId, float heave, const glm::quat& tilt, const glm::mat4& world);
    void clearInstanceWaveRide(uint32_t instanceId);

    /** Debug: Log all available animations for an instance */
    void dumpAnimations(uint32_t instanceId) const;

    /** Attach a weapon model to a character instance at the given attachment point. */
    bool attachWeapon(uint32_t charInstanceId, uint32_t attachmentId,
                      const pipeline::M2Model& weaponModel, uint32_t weaponModelId,
                      const std::string& texturePath,
                      const glm::mat4& localTransform = glm::mat4(1.0f));

    /** Detach a weapon from the given attachment point (drops its enchant effects too). */
    void detachWeapon(uint32_t charInstanceId, uint32_t attachmentId);

    // Free a model's GPU buffers and map entry once no instance references it.
    // For per-instance model ids (weapons/effects/player composites, which get
    // a fresh id per attach or spawn) - without this every reload or despawn
    // leaked the model. Do NOT call for displayId-keyed NPC models; those are
    // cached across despawn/respawn on purpose. Buffers are destroyed via the
    // frame-fence deferral path; shared textures stay in the cache.
    void unloadModelIfUnused(uint32_t modelId);

    /// A model cleanupUnusedModels may unload once no instance has drawn it
    /// for its grace period: a creature display's, which the spawner loads
    /// again - off the main thread - when the display is next seen. Not a
    /// mount's (loaded on the main thread) nor anything per instance.
    /// The Texture compression setting: character textures loaded from here
    /// on go to the GPU in block formats - a file's own DXT blocks as they
    /// are, a composited skin encoded to BC1/BC3 (pipeline/bc_encode.hpp).
    /// Off where the device samples no BC formats.
    void setTextureCompression(bool on) { textureCompression_ = on; }
    [[nodiscard]] bool textureCompressionActive() const;
    /// Whether a texture at this key (lower case, back slashes) takes the
    /// magenta colour key, which edits its pixels - so it is never uploaded
    /// in its file's own blocks. Any thread.
    [[nodiscard]] static bool takesMagentaKey(const std::string& normalizedKey);

    void setModelEvictable(uint32_t modelId, bool evictable) {
        if (evictable) {
            evictableModelIds_.insert(modelId);
        } else {
            evictableModelIds_.erase(modelId);
            modelUnusedSince_.erase(modelId);
        }
    }
    /// Unloads the evictable models no instance has used for `grace`. Their
    /// ids go to drainReapedModelIds(), for the owners that cache them.
    void cleanupUnusedModels(std::chrono::seconds grace);
    [[nodiscard]] std::vector<uint32_t> drainReapedModelIds() {
        std::vector<uint32_t> out;
        out.swap(reapedModelIds_);
        return out;
    }

    /// An instance riding another one's attachment point - a helm, a
    /// shoulder, a weapon or a weapon's enchant visual - with the alpha its
    /// wearer is drawn at (0 while either is hidden).
    struct AttachedInstance {
        uint32_t instanceId = 0;
        uint32_t modelId = 0;
        float alpha = 1.0f;
    };
    /// Every attached instance, for what this renderer does not draw of them
    /// (their particles and ribbons).
    void collectAttachedInstances(std::vector<AttachedInstance>& out) const;

    // Model id an instance renders with (0 if the instance doesn't exist).
    [[nodiscard]] uint32_t getInstanceModelId(uint32_t instanceId) const {
        auto it = instances.find(instanceId);
        return it != instances.end() ? it->second.modelId : 0;
    }

    /**
     * Attach an enchant visual to the weapon at the given attachment point.
     * visualSlot is the ItemVisuals.dbc slot (0-4), which selects the attachment
     * point on the weapon model the effect hangs from.
     */
    bool attachWeaponEffect(uint32_t charInstanceId, uint32_t attachmentId, uint32_t visualSlot,
                            const pipeline::M2Model& effectModel, uint32_t effectModelId);

    /** Remove all enchant visuals from the weapon at the given attachment point. */
    void detachWeaponEffects(uint32_t charInstanceId, uint32_t attachmentId);

    /// A unit's blob shadow: the CreatureModelData box it is sized by, on the
    /// instance it is drawn with, or none.
    void setInstanceBlobShadow(uint32_t instanceId, const std::optional<blob_shadow::Box>& box);
    /// The bounds of the sequence an instance is playing (M2Sequence +0x20),
    /// which the client gives the model's bounds for an entity that is not a
    /// unit.
    [[nodiscard]] std::optional<blob_shadow::Box> instanceSequenceBounds(uint32_t instanceId) const;
    /// Every visible instance with a blob shadow, as this frame draws it.
    void collectBlobShadows(std::vector<blob_shadow::Caster>& out) const;

    /** Mark an instance as a scene backdrop: no culling, no character material heuristics. */
    void setInstanceSceneModel(uint32_t instanceId, bool isScene);


    /** Get the world-space transform of an attachment point on an instance. */
    bool getAttachmentTransform(uint32_t instanceId, uint32_t attachmentId, glm::mat4& outTransform) const;

    [[nodiscard]] size_t getInstanceCount() const { return instances.size(); }
    /// The memory it holds, by owner, for /mem.
    void memoryReport(std::vector<MemoryEntry>& out) const;

    // Fog/lighting/shadow are now in per-frame UBO - keep stubs for callers that haven't been updated
    void setFog(const glm::vec3&, float, float) {}
    void setLighting(const float[3], const float[3], const float[3]) {}
    void setShadowMap(VkTexture*, const glm::mat4&) {}
    void clearShadowMap() {}

    // Pre-decoded BLP cache: set before calling loadModel() to skip main-thread BLP decode
    void setPredecodedBLPCache(std::unordered_map<std::string, pipeline::BLPImage>* cache) { predecodedBLPCache_ = cache; }

    /// Where the characters cast for the ray traced lighting (RtScene). Set
    /// on the world's renderer, not a preview's.
    void setRtScene(RtScene* scene) { rtScene_ = scene; }
    /// What the next syncRtScene ranks the units it poses by: the camera's
    /// view and projection, and whether a unit with its feet at a point is in
    /// a liquid or just over one. Those in view and at a liquid are posed
    /// first, the rest nearest first (rt_unit_cast::posedFirst).
    void setRtPoseView(const glm::mat4& viewProj, std::function<bool(const glm::vec3&)> atLiquid) {
        rtPoseViewProj_ = viewProj;
        rtPoseAtLiquid_ = std::move(atLiquid);
        rtPoseViewSet_ = true;
    }
    /// Once a frame while the lighting is on: bring the scene's characters in
    /// line with this renderer's, posed as they are drawn this frame
    /// (character_renderer_rt.cpp).
    /// `mapCastsUnposed`: this frame's sun shadow map draws the units the
    /// trace has only in their Stand pose or not at all (T655); their groups
    /// are marked so the traced sun passes them by, and the posed ones are
    /// left out of the map (rtSunTraced). Once a frame: a second call in the
    /// same frame (rtSyncedFrame) does nothing.
    void syncRtScene(const glm::vec3& cameraPos, bool mapCastsUnposed = false, uint64_t frame = 0);
    /// The shadow map draws only the units the trace does not shadow (T655).
    void setShadowUntracedOnly(bool on) { shadowUntracedOnly_ = on; }
    /// The ray tracing switched off: every character's shape and instances
    /// let go of (RtScene keeps none); the sync registers them again once it
    /// is back on.
    void onRtActive(bool on);
    /// The point lights the characters' models carry - a fire elemental's
    /// glow, a held torch - placed for this frame, within `range` of `eye`.
    void collectRtLights(const glm::vec3& eye, float range, std::vector<rt_lights::PointLight>& out) const;
    /// Whether setRtSeeThroughLights comes this frame, asked before anything
    /// records: the instances drawn see-through get no lights till then.
    void expectRtSeeThroughLights(bool on) { rtSeeThroughLights_ = on; }
    /// This frame's traced lights at the instances drawn see-through, which
    /// the trace finds nothing of (rt_see_through.hpp). `clear(from, to)`:
    /// nothing of a building between two places.
    void setRtSeeThroughLights(const std::vector<rt_lights::PointLight>& lights, const glm::vec3& eye,
                               float wrap, bool realistic,
                               const std::function<bool(const glm::vec3&, const glm::vec3&)>& clear);
    /// Debug Glow, "Glow pulse strength": how much of a held light's card
    /// pulse the traced light keeps (rt_glow_pulse.hpp), 1 as it is.
    void setRtGlowPulseStrength(float s) { rtGlowPulseStrength_ = s; }
    /// Debug Glow, "Model light flicker strength" (rt_lights::evaluateM2Light).
    void setRtModelFlickerStrength(float s) { rtModelFlickerStrength_ = s; }
    /// The client's M2 point lights outside the ray traced lighting
    /// (m2_vertex_lights.hpp): the units' own (a held torch's, a lantern's)
    /// into this frame's grid, and the grid the units are lit from - by
    /// vertex, lights 1-3 of the four nearest each, in the bone buffer past
    /// its MAX_BONES matrices.
    void addVertexLights(m2_vertex_lights::Grid& grid) const;
    void setVertexLightGrid(const m2_vertex_lights::Grid* grid) { vertexLightGrid_ = grid; }
    struct RtStats {
        uint32_t characters = 0;  // casting
        uint32_t posed = 0;       // of those, cut into bone pieces
        uint32_t instances = 0;   // RtScene instances placed
        uint32_t shapes = 0;      // appearances registered
    };
    [[nodiscard]] RtStats rtStats() const { return rtStats_; }

private:
    float viewDistance_ = 1200.0f;
    [[nodiscard]] float drawRadiusSq() const;
    std::unordered_map<std::string, pipeline::BLPImage>* predecodedBLPCache_ = nullptr;
    /// What a model id with no model reads (models[] made one up).
    static const pipeline::M2Model& emptyM2Model();
    // GPU representation of M2 model
    struct M2ModelGPU {
        VkBuffer vertexBuffer = VK_NULL_HANDLE;
        VmaAllocation vertexAlloc = VK_NULL_HANDLE;
        VkBuffer indexBuffer = VK_NULL_HANDLE;
        VmaAllocation indexAlloc = VK_NULL_HANDLE;
        uint32_t indexCount = 0;
        uint32_t vertexCount = 0;

        /// The parsed model, never written after load and shared by every
        /// model id (and renderer) loaded from the same file (shareModel).
        std::shared_ptr<const pipeline::M2Model> dataPtr;
        const pipeline::M2Model& data() const { return dataPtr ? *dataPtr : emptyM2Model(); }
        /// A model with a light of its own and a pulsing glow card (a held
        /// torch, a lantern): the card's bone, whose pulse the light follows
        /// while its own tracks hold still (rt_glow_pulse.hpp); ~0 for none.
        uint32_t glowPulseBone = ~0u;
        std::vector<glm::mat4> bindPose;  // Inverse bind pose matrices

        // Tight bind-pose bounds from rendered vertices. M2 header
        // boundingBox/boundingRadius describe collision geometry on many
        // creatures and can cover little more than their feet.
        glm::vec3 visualBoundMin{0.0f};
        glm::vec3 visualBoundMax{0.0f};
        float visualBoundRadius = 0.0f;
        /// What it is culled by (model_sphere.hpp).
        ModelSphere sphere;

        // Textures loaded from BLP (indexed by texture array position)
        std::vector<VkTexture*> textureIds;

        // Cached batch render order sorted by (priorityPlane, materialLayer).
        // Built once at load time - the sort only depends on the model's static
        // batch metadata, so doing it per-instance per-frame in render() was
        // pure overhead.
        std::vector<size_t> sortedBatchIndices;

        // Pre-classified at load time to avoid per-batch string ops in render loop
        bool isKoboldFlame = false;
        bool hasBillboardBones = false;
        /// The events a unit's model hands on (unit_event::handedOn), by
        /// their index in its events, in order: what stepInstanceEvents
        /// looks at each frame rather than asking every event again.
        std::vector<uint32_t> handedOnEvents;
        bool isSkyBird = false;
        /// Has a body-skin slot: dressed by the character component, so an
        /// unfiltered draw leaves out its cloak and eye glow
        /// (m2_section_visibility.hpp). Any other model draws every section.
        bool dressedByCharacterComponent = false;

        /// The pose the ray tracer's whole-model proxy stands in: Stand at
        /// its start, skinned once (character_renderer_rt.cpp).
        std::vector<glm::mat4> rtStandPose;
        bool rtStandPoseDone = false;
    };

    // Character instance
    /// What a draw pushes: character.vert reads the matrix, character.frag the
    /// instance's light. interiorAmbient: the ambient, w = 0 for the zone's
    /// light as the frame has it, 1 for this ambient with the zone's direct
    /// light, 2 for an interior floor's light. interiorDirect: that floor's
    /// direct colour, w = how far its direction has turned toward the sun's.
    /// lightFlags: x 1 in a group of the camera's interior pass (its fog
    /// colour), y the scale on the direct light, z the depth in yards within
    /// which the model does not receive the sun's shadow (its own extent: no
    /// self-shadow). diffuseColour: the unit's colour, which its direct light
    /// is multiplied by.
    struct CharPushConstants {
        glm::mat4 model{1.0f};
        glm::vec4 interiorAmbient{0.0f};
        glm::vec4 interiorDirect{0.0f};
        glm::vec4 lightFlags{0.0f, 1.0f, 0.0f, 0.0f};
        glm::vec4 diffuseColour{1.0f};
    };
    static_assert(sizeof(CharPushConstants) == 128, "CharPushConstants must match the shaders");

    struct CharacterInstance {
        uint32_t id;
        uint32_t modelId;

        glm::vec3 position;
        glm::vec3 renderOffset{0.0f};  ///< setInstanceRenderOffset
        /// setInstanceWaveRide; none while waveRide is false.
        bool waveRide = false;
        float waveHeave = 0.0f;
        glm::quat waveTilt{1.0f, 0.0f, 0.0f, 0.0f};
        glm::mat4 waveWorld{1.0f};
        glm::vec3 rotation;
        float scale;
        /// getInstancePickBounds: the model's centre, turned and scaled, and
        /// the rotation and scaled centre it was worked out from.
        mutable glm::vec3 pickTurnRotation{std::numeric_limits<float>::quiet_NaN()};
        mutable glm::vec3 pickTurnLocal{std::numeric_limits<float>::quiet_NaN()};
        mutable glm::vec3 pickTurned{0.0f};
        bool visible = true;  // For first-person camera hiding
        /// Whether its bones have been computed from its animation at least
        /// once. Until then it is not drawn: a model drawn before that stands
        /// in its bind pose, dressed and stock-still, which is how a crowd
        /// still loading looked.
        bool posedOnce = false;
        /// This frame's traced scene has its sun shadow, posed piece by piece
        /// (or carried by a body that is): the shadow map leaves it out
        /// under the ray traced lighting (T655).
        bool rtSunTraced = false;
        /// setInstanceHeldBack.
        bool heldBack = false;
        float torsoYawOverrideRad = 0.0f;  ///< SpineLow; setInstanceTorsoYaw
        float headYawOverrideRad = 0.0f;   ///< Head

        // Animation state
        uint32_t currentAnimationId = 0;
        int currentSequenceIndex = -1;  // Index into M2Model::sequences
        int primarySequenceIndex = -1;  // variationIndex 0 of currentAnimationId; head of the variation chain
        int armSequenceIndex[2] = {-1, -1};  // Left, right arm on their own sequences; -1 follows the body
        uint32_t armAnimationId[2] = {0, 0};  // the animation each arm plays, while it has a sequence
        float armTime[2] = {0.0f, 0.0f};      // ms into each arm's sequence
        float armEventTime[2] = {-1.0f, -1.0f};  // when each arm's event comes, -1 for none
        /// How each arm's sequence plays: it may stand in, reversed or held,
        /// for an animation the model lacks.
        anim::PlayMode armMode[2] = {anim::PlayMode::Forward, anim::PlayMode::Forward};
        uint8_t armEvents = 0;                 // kArmEvent*/kArmEnd* bits not yet taken
        std::vector<int8_t> boneArm;  // Per bone: 0 left arm, 1 right arm, -1 neither; built by playArmAnimation
        /// playKeyBoneAnimation: key bones on looped sequences of their own,
        /// and per bone which of them it follows (-1 the body).
        struct KeyBoneAnimation {
            int32_t keyBoneId = -1;
            uint32_t animationId = 0;
            int sequence = -1;
            float time = 0.0f;
            bool once = false;
            /// Looped on the bone once a `once` ends (-1: the bone goes back).
            int thenSequence = -1;
            uint32_t thenAnimationId = 0;
            /// How the sequence plays: backwards or held where it stands in for
            /// an animation the model lacks.
            anim::PlayMode mode = anim::PlayMode::Forward;
            anim::PlayMode thenMode = anim::PlayMode::Forward;
            /// The pose it blends in from; `returning`, the pose the bone set
            /// blends from back to the body's over 150 ms before it is gone.
            m2_track::SequenceBlend blend;
            bool returning = false;
            /// The speed it runs at: 2 for a swing a swing was asked over.
            float rate = 1.0f;
            /// Played by the vehicle for a seat (its bit at +0x58): the bone is
            /// the vehicle's until it is let go.
            bool vehicle = false;
            /// How far its events have been passed.
            float eventsFrom = -1.0f;
        };
        std::vector<KeyBoneAnimation> keyBoneAnimations;
        std::vector<int16_t> boneKeyBoneAnimation;
        float animationTime = 0.0f;
        /// How the body's sequence plays: forward, or - for an animation the
        /// model lacks, played as one along its Fallbacks - backwards, or held
        /// on its first or last frame.
        anim::PlayMode playMode = anim::PlayMode::Forward;
        /// UNIT_FIELD_BYTES_1 byte 3 (+0xb80); see setAnimationTier.
        uint8_t animationTier = 0;
        /// setUnitAnimationState: the unit it draws, and its upper body's
        /// key bone (+0xb84; -2 until looked up).
        bool unitAnimation = false;
        upper_body::Unit unit;
        /// setRiderMount: the mount under it, and whether that has yet to be
        /// given its base animation; on the mount, its rider.
        uint32_t mountInstance = 0;
        bool mountBaseDue = false;
        uint32_t mountRider = 0;
        int32_t upperBodyBone = -2;
        /// +0xa38 0x10000: the PrecastKit's StartAnimID asked, the cast's loop
        /// until it ends; -1 for none.
        int32_t precastStart = -1;
        /// +0xfa4: a visual kit's animation (type 0), which holds the cast loop
        /// off until it ends; -1 for none.
        int32_t kitAnimationHeld = -1;
        /// +0x9f8: the stand state its animation was last given for; -1
        /// until it has its unit.
        int16_t standStateSeen = -1;
        /// +0xb88: a swing asked while one played, waiting for it to end; -1
        /// for none.
        int32_t queuedAttack = -1;
        /// The speed the client set the body's sequence to - 2 for a swing a
        /// swing was asked over - over the locomotion rate; 0 for none.
        float bodyRateSet = 0.0f;
        /// With eventsRestart, where the next update looks for events
        /// from, once: below zero for a sequence just started, so its first
        /// frame's fire, or where it started in it. Else from where the
        /// last update left off.
        bool eventsRestart = true;
        float eventsFrom = -1.0f;
        bool animationFrozen = false;  ///< setInstanceAnimationFrozen: the sequence held
        float locomotionSpeed = 0.0f;  // yards a second the unit moves at; see setLocomotionSpeed
        float playbackRate = 1.0f;     // the rate animationTime last advanced at
        float globalSequenceTime = 0.0f; // Separate timer for global sequences (accumulates without wrapping at sequence duration)
        bool animationLoop = true;
        /// The sequence the body is blending out of; see m2_track::SequenceBlend.
        /// Timed on globalSequenceTime, which runs whatever the sequence does.
        m2_track::SequenceBlend sequenceBlend;
        uint32_t oneShotReturnAnim = 0; // Anim to resume when a one-shot ends (0 = restAnimation)
        uint32_t restAnimation = 0;     // The stand state's loop, or 0 for Stand
        bool isDead = false;  // Prevents movement while in death state
        bool holdsLastFrame = false;  ///< setInstanceHoldsLastFrame
        glm::vec3 tiltBlendRotation{0.0f};  ///< setInstanceTiltBlend
        float tiltBlendWeight = 0.0f;
        std::vector<glm::mat4> boneMatrices;  // Current bone transforms

        // Geoset visibility - which submesh IDs to render
        // Empty = render all (for non-character models)
        std::unordered_set<uint16_t> activeGeosets;
        /// Bumped whenever what the instance looks like changes - its
        /// geosets, its textures - so the ray tracer's proxy is chosen again.
        uint32_t rtAppearanceSerial = 0;
        /// Draw the Skin Extra (texture type 8) head-detail batch. True only
        /// where the instance has been set up to composite it - the player.
        bool drawSkinExtra = false;

        // Per-geoset-group texture overrides (group → VkTexture*)
        std::unordered_map<uint16_t, VkTexture*> groupTextureOverrides;

        // Per-texture-slot overrides (slot → VkTexture*)
        std::unordered_map<uint16_t, VkTexture*> textureSlotOverrides;

        // Weapon attachments (weapons parented to this instance's bones)
        std::vector<WeaponAttachment> weaponAttachments;

        // The unit's colour (setInstanceDiffuseColour).
        glm::vec3 diffuseColour{1.0f};

        // Opacity (for fade-in)
        float opacity = 1.0f;
        /// Its display's alpha and a spell kit's (unit_alpha.hpp), multiplying opacity.
        float kitAlpha = 1.0f;
        float displayAlpha = 1.0f;  ///< the display's alone (setInstanceDisplayAlpha)
        float cameraAlpha = 1.0f;  ///< the camera's closeness
        float kitAlphaFrom = 1.0f;
        float kitAlphaTo = 1.0f;
        float kitAlphaElapsed = 0.0f;
        float kitAlphaSeconds = 0.0f;
        float fadeInTime = 0.0f;     // elapsed fade time (seconds)
        float fadeInDuration = 0.0f; // total fade duration (0 = no fade)

        // Movement interpolation
        bool isMoving = false;
        glm::vec3 moveStart{0.0f};
        glm::vec3 moveEnd{0.0f};
        float moveDuration = 0.0f;   // seconds
        float moveElapsed = 0.0f;

        // Override model matrix (used for weapon instances positioned by parent bone)
        bool hasOverrideModelMatrix = false;
        glm::mat4 overrideModelMatrix{1.0f};

        // Standing on a WMO interior floor: lit by the floor's colour rather
        // than the zone's light (refreshInteriorLights).
        pipeline::wmo_doodad_light::ObjectFloorState floor;
        // Where that was last asked, so a unit standing still is not asked again.
        bool interiorQueried = false;
        glm::vec3 interiorQueryPos{0.0f};
        // The buildings' generation it was asked in (refreshInteriorLights).
        uint64_t floorGeneration = 0;
        // The ambient as it eases between floors, 0..255, and what the instance
        // is drawn with this frame (CharPushConstants).
        bool lightKnown = false;
        glm::ivec3 easedAmbient{0};
        glm::vec4 drawAmbient{0.0f};
        glm::vec4 drawDirect{0.0f};
        // The direct light's scale as it eases, and lightFlags as drawn.
        float directScale = 1.0f;
        glm::vec4 drawFlags{0.0f, 1.0f, 0.0f, 0.0f};
        /// The mouseover highlight, drawn as lightFlags.w.
        bool highlighted = false;

        // Enchant visual attached to a weapon. It needs its animation advanced
        // even though its transform comes from the parent; it is drawn by its
        // own materials, as any M2.
        bool isEffectModel = false;
        // An item worn or held whose model has emitters (Perdition's Blade's
        // embers, a shoulder's mist): its animation runs as an effect's does,
        // so the emitters' tracks are read in its first sequence and its
        // global sequences move. The rest stay still, as they always have.
        bool animatesAttached = false;

        // A scene rather than a character: the glue-screen backdrops. Two things
        // follow. Their origin can sit hundreds of units from their geometry, so
        // culling on it would drop them. And the material heuristics below exist to
        // rescue character textures - applied to a scene they erase it, because
        // Stormwind's walls are DXT5 with an unused alpha channel that the opaque
        // batches must ignore, exactly as the blend mode says.
        bool isSceneModel = false;

        /// setInstanceSeat: the instance it is hung on, 0 for none, at which
        /// of its attachments (-1 its own matrix) and how.
        uint32_t seatParent = 0;
        bool seatIsMount = false;  ///< setRiderSeat
        int32_t seatAttachment = -1;
        vehicle_seat::PassengerPose seatPose;
        /// setInstanceSeatFlight.
        std::optional<vehicle_seat::Flight> seatFlight;
        /// setSeatAnimation: the body is the seat's - in the seat itself
        /// (state 3), or on the way in or out.
        bool seatAnimationHeld = false;
        bool seatRideSeated = false;
        /// setSeatAnimation: the key bone the upper body plays from (+0xb84, -1
        /// none), what the seat has it stand as there (Flags 0x4), and whether
        /// a one-shot of its own has ended there yet, after which it stands as
        /// the loop.
        int32_t seatUpperBone = -1;
        std::optional<uint32_t> seatUpperStart;
        std::optional<uint32_t> seatUpperLoop;
        bool seatUpperStartPlayed = false;
        /// Seated with no ride animation, the seat's upper one is what the
        /// whole unit stands as.
        bool seatStandsWhole = false;
        /// setMirrorsSeatParent.
        bool mirrorsSeatParent = false;

        /// The unit's box its blob shadow is sized by, in this model's space,
        /// when it has one (setInstanceBlobShadow).
        std::optional<blob_shadow::Box> blobShadow;

        const M2ModelGPU* cachedModel = nullptr;  // Avoid per-frame hash lookups

        // Per-instance bone SSBOs, one for each frame in flight, taken in
        // turn by boneFrame_: this frame's pose, while the frame before still
        // draws with the other. Set k binds buffer k.
        static constexpr int kBoneRing = 2;
        VkBuffer boneBuffer[kBoneRing] = {};
        VmaAllocation boneAlloc[kBoneRing] = {};
        void* boneMapped[kBoneRing] = {};
        VkDescriptorSet boneSet[kBoneRing] = {};
        /// The boneFrame_ that last wrote each, 0 for none.
        uint64_t boneWritten[kBoneRing] = {};
        /// The shadow frame (shadowFrameSerial_) that last copied the bones,
        /// so the second and third cascades do not copy them again.
        uint64_t shadowBonesFrame = 0;
    };

    /// playAnimation without the seat's say, and handed on to the
    /// passengers that mirror the instance.
    void playAnimationNow(uint32_t instanceId, uint32_t animationId, bool loop, uint32_t oneShotReturnAnim,
                          bool blend = true);
    /// What a unit is asked, shared between its body and its upper body; `pass`
    /// BodyEnded when its body's one-shot has ended.
    void playUnitAnimation(uint32_t instanceId, uint32_t animationId, bool loop, uint32_t oneShotReturnAnim,
                           upper_body::Pass pass);
    /// An animation asked of a unit with the client's flags: with 0x2 or 0x4
    /// not put in it by its tier.
    void playAskedAnimation(uint32_t instanceId, uint32_t animationId, bool loop, uint32_t askFlags);
    /// An animation on a key bone from `startMs`, blended in from what the bone
    /// set showed or straight in.
    bool startKeyBoneAnimation(CharacterInstance& instance, int32_t keyBoneId, uint32_t animationId, bool once,
                               std::optional<uint32_t> then, float startMs, bool blend);
    /// A key bone's own animation back to the body's, blended over 150 ms.
    void returnKeyBone(CharacterInstance& instance, int32_t keyBoneId);
    /// The upper body's key bone.
    int32_t upperBodyBone(CharacterInstance& instance);
    /// For an instance's unit, from what it plays.
    base_animation::Pick pickBaseAnimation(CharacterInstance& instance, const base_animation::Ask& ask);
    /// The mount a unit rides (setRiderMount with the unit riding), null for
    /// one that does not.
    CharacterInstance* ridden(const CharacterInstance& instance);
    /// The client's mount: `animationId` on the mount under `rider`, where it
    /// is one of a mount's - a state kit's that animates the unit in its place
    /// - and not what already plays.
    void playOnMount(const CharacterInstance& rider, uint32_t animationId, bool loop);
    /// A mount's one-shot over, what follows it is its rider's. False for an
    /// instance that is no rider's mount.
    bool endMountOneShot(CharacterInstance& mount);
    /// The upper body's one-shot is over - it takes up the base animation where
    /// that may go there, else follows the body again.
    void endUpperBodyOneShot(CharacterInstance& instance);
    /// A seated passenger's upper body (setSeatAnimation): back to what the
    /// seat has it stand as, or to the body; and an animation of its own.
    void standSeatedUpperBody(uint32_t instanceId);
    void standSeatedWhole(uint32_t instanceId);
    /// Its upper body given back to the body, the seat's hold on it gone.
    void releaseSeatedUpperBody(uint32_t instanceId);
    void startAnimation(CharacterInstance& instance, uint32_t animationId, bool loop, uint32_t oneShotReturnAnim,
                        bool blend = true);
    bool playArmAnimationNow(uint32_t instanceId, int arm, uint32_t animationId, uint32_t eventId);
    /// The passengers that mirror an instance.
    std::vector<uint32_t> mirroringPassengers(uint32_t instanceId) const;
    /// Hangs every seated instance on its parent (after the bones).
    void placeSeatedInstances();
    /// The seat's world matrix for a seated instance.
    [[nodiscard]] std::optional<glm::mat4> seatWorld(const CharacterInstance& inst) const;
    /// The model's vertex and index buffers: the shared pair of its parsed
    /// model if another id built it, else built and shared (sharedGeometry_).
    void setupModelBuffers(M2ModelGPU& gpuModel);
    void calculateBindPose(M2ModelGPU& gpuModel);
    void calculateBoneMatrices(CharacterInstance& instance);
    glm::vec3 boneCameraPos_{0.0f};  // this frame's camera, for billboard bones
    glm::mat4 getBoneTransform(const pipeline::M2Bone& bone, float animTime, float globalSeqTime,
                               int sequenceIndex, const std::vector<uint32_t>& globalSeqDurations,
                               const m2_track::BlendSample& blend);
    [[nodiscard]] glm::mat4 getModelMatrix(const CharacterInstance& instance) const;
    void destroyModelGPU(M2ModelGPU& gpuModel, bool defer = false);
    void destroyInstanceBones(CharacterInstance& inst, bool defer = false);

    // Attachment point lookup helper - shared by attachWeapon() and getAttachmentTransform()
    bool findAttachmentBone(uint32_t modelId, uint32_t attachmentId,
                           uint16_t& outBoneIndex, glm::vec3& outOffset) const;

public:
    /**
     * Build a composited character skin texture by alpha-blending overlay
     * layers onto a base skin BLP. Returns the resulting VkTexture*.
     */
    VkTexture* compositeTextures(const std::vector<std::string>& layerPaths);
    /// Which of the head's two regions a layer goes on, for art whose name does
    /// not say - a scalp or facial hair.
    void setFaceRegionLayer(const std::string& path, bool lower);

    /**
     * Build a composited character skin with explicit region-based equipment overlays.
     */
    VkTexture* compositeWithRegions(const std::string& basePath,
                                const std::vector<std::string>& baseLayers,
                                const std::vector<std::pair<int, std::string>>& regionLayers);

    /** Clear the composite texture cache (forces re-compositing on next call). */
    void clearCompositeCache();
    std::unordered_map<std::string, bool> faceRegionLayers_;  // lowercased path → on FaceLower

    /** Load a BLP texture from MPQ and return VkTexture* (cached). */
    /// texFlags: the M2 texture's wrap flags (bit 0 repeat U, bit 1 repeat V;
    /// clamp otherwise), as the client samples it. Repeat both by default.
    VkTexture* loadTexture(const std::string& path, uint32_t texFlags = 0x3);
    [[nodiscard]] VkTexture* getTransparentTexture() const { return transparentTexture_.get(); }

    /// The frame's fog is the scene model's, not who stands in it (glue_scene::fog).
    void setFogScenesOnly(bool only) { fogScenesOnly_ = only; }

    /** Replace a loaded model's texture at the given slot. */
    void setModelTexture(uint32_t modelId, uint32_t textureSlot, VkTexture* texture);



private:
    // Create 1×1 fallback textures used when real textures are missing or still loading.
    // Called during both init and clear to ensure valid descriptor bindings at all times.
    void createFallbackTextures(VkDevice device);

    VkContext* vkCtx_ = nullptr;
    VkRenderPass renderPassOverride_ = VK_NULL_HANDLE;
    bool fogScenesOnly_ = false;
    VkSampleCountFlagBits msaaSamplesOverride_ = VK_SAMPLE_COUNT_1_BIT;
    pipeline::AssetManager* assetManager = nullptr;

    // Vulkan pipelines (one per blend mode)
    VkPipeline opaquePipeline_ = VK_NULL_HANDLE;
    VkPipeline alphaTestPipeline_ = VK_NULL_HANDLE;
    VkPipeline alphaPipeline_ = VK_NULL_HANDLE;
    VkPipeline additivePipeline_ = VK_NULL_HANDLE;
    // The rest of the client's M2 blend states: M2 blend 3 is NoAlphaAdd (ONE,
    // ONE), 5 Mod (DST_COLOR, ZERO), 6 Mod2x (DST_COLOR, SRC_COLOR).
    // additivePipeline_ is Add (SRC_ALPHA, ONE), blend 4.
    VkPipeline noAlphaAddPipeline_ = VK_NULL_HANDLE;
    VkPipeline modPipeline_ = VK_NULL_HANDLE;
    VkPipeline mod2xPipeline_ = VK_NULL_HANDLE;
    // Variants of each blend pipeline for an M2 material's flags; index is
    // cull (none, back, front) + 3 * no-depth-test + 6 * no-depth-write.
    static constexpr uint32_t kPipelineVariantCount = 12u;
    std::unordered_map<VkPipeline, std::array<VkPipeline, kPipelineVariantCount>> pipelineVariants_;
    /// The client's per-material state on top of a blend pipeline: culled
    /// unless two-sided (0x4), depth test off for 0x8, depth write off for 0x10.
    VkPipeline pipelineVariant(VkPipeline base, uint16_t materialFlags, bool mirrored) const;
    /// The opaque phase's bases with their variants, for the G-buffer pass;
    /// null for any other base.
    std::unordered_map<VkPipeline, std::array<VkPipeline, kPipelineVariantCount>> gbufferVariants_;
    VkPipeline gbufferVariant(VkPipeline base, uint16_t materialFlags, bool mirrored) const;
    void destroyPipelineVariants();
    // Whole-instance fades (ghost form, spawn fade-in): alpha blend with depth
    // write kept on, so the faded model still self-occludes instead of showing
    // backfaces and under-armor skin through the body.
    VkPipeline translucentPipeline_ = VK_NULL_HANDLE;
    /// A faded model as the client draws it: first its depth alone - a draw
    /// entry with the colour write off - then its colour blended over it, so
    /// only its nearest surface shows, nothing of its far side through it.
    /// zfillPipeline_ writes depth only; fadedOverZfillPipeline_ blends where
    /// the depth is the model's own (nearer or equal), writing none.
    VkPipeline zfillPipeline_ = VK_NULL_HANDLE;
    VkPipeline fadedOverZfillPipeline_ = VK_NULL_HANDLE;
    /// The faded instances of this frame's blended plan, whose depth goes
    /// down together before the first of them draws its colour (a weapon is
    /// its own instance, and the client's z-fill hides what of it is behind
    /// the body); set by planBlended, cleared as they are filled.
    mutable std::vector<uint32_t> fadedToZfill_;
    std::vector<uint32_t> zfilledFaded_;
    /// What a blended pass draws: the colour, the faded ones' z-fill, or a
    /// faded colour over its z-fill. An argument and not a member: the
    /// opaque pass records on another thread meanwhile.
    enum class BlendedDepth { None, Zfill, OverZfill };
    void renderPass(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                    Phase phase, uint32_t onlyInstance, bool gbuffer, BlendedDepth blendedDepth,
                    uint32_t part = 0, uint32_t parts = 1);
    void zfillFadedInstances(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera);
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;

    // Descriptor set layouts
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;  // set 0 (owned by Renderer)
    VkDescriptorSetLayout materialSetLayout_ = VK_NULL_HANDLE;  // set 1
    VkDescriptorSetLayout boneSetLayout_ = VK_NULL_HANDLE;  // set 2

    // Descriptor pool
    VkDescriptorPool materialDescPools_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    struct MaterialDescriptorKey {
        VkImageView diffuse = VK_NULL_HANDLE;
        VkImageView normal = VK_NULL_HANDLE;
        VkSampler diffuseSampler = VK_NULL_HANDLE;
        VkSampler normalSampler = VK_NULL_HANDLE;
        VkImageView second = VK_NULL_HANDLE;
        VkSampler secondSampler = VK_NULL_HANDLE;
        bool operator==(const MaterialDescriptorKey&) const = default;
    };
    struct MaterialDescriptorKeyHash {
        size_t operator()(const MaterialDescriptorKey& key) const {
            const size_t a = std::hash<VkImageView>{}(key.diffuse);
            const size_t b = std::hash<VkImageView>{}(key.normal);
            const size_t c = std::hash<VkSampler>{}(key.diffuseSampler);
            const size_t d = std::hash<VkSampler>{}(key.normalSampler);
            const size_t e = std::hash<VkImageView>{}(key.second);
            const size_t f = std::hash<VkSampler>{}(key.secondSampler);
            return a ^ (b << 1) ^ (c << 2) ^ (d << 3) ^ (e << 4) ^ (f << 5);
        }
    };
    std::unordered_map<MaterialDescriptorKey, VkDescriptorSet, MaterialDescriptorKeyHash>
        materialDescriptorCache_[2];
    VkDescriptorPool boneDescPool_ = VK_NULL_HANDLE;
    std::shared_ptr<std::atomic<uint64_t>> boneDescPoolGeneration_ =
        std::make_shared<std::atomic<uint64_t>>(0);
    uint32_t lastMaterialPoolResetFrame_ = 0xFFFFFFFFu;
    /// Per frame slot: the sets allocated from its pool since it was last
    /// reset, and VkTexture::destroyedSerial() at that reset.
    uint32_t materialSetsAllocated_[2] = {0, 0};
    /// The material sets one recording thread has looked up (renderPass), in
    /// front of the shared cache, so a pass takes materialMutex_ only for a
    /// set it has not used since the slot's sets were last handed back. Tied
    /// to the renderer by a serial, which no later renderer shares as it
    /// could an address.
    struct ThreadMaterialSets;
    static inline std::atomic<uint64_t> rendererSerials_{0};
    const uint64_t rendererSerial_ = ++rendererSerials_;
    uint64_t materialSetsSerial_[2] = {0, 0};

    // Material UBO ring buffer - pre-allocated per frame slot, sub-allocated each draw
    VkBuffer materialRingBuffer_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VmaAllocation materialRingAlloc_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    void* materialRingMapped_[2] = {nullptr, nullptr};
    /// Taken by fetch_add: the recording passes share the ring.
    std::atomic<uint32_t> materialRingOffset_[2] = {0, 0};
    /// Moves each time a slot's descriptor sets are handed back, so the
    /// passes' own per-thread copies of the cache know to forget theirs.
    uint64_t materialCacheEpoch_[2] = {0, 0};
    uint32_t materialUboAlignment_ = 256;  // minUniformBufferOffsetAlignment
    static constexpr uint32_t MATERIAL_RING_CAPACITY = 4096;

    // Texture cache
    struct TextureCacheEntry {
        std::unique_ptr<VkTexture> texture;
        std::unique_ptr<VkTexture> normalHeightMap;
        size_t approxBytes = 0;
        uint64_t lastUse = 0;
        bool hasAlpha = false;
        bool normalMapPending = false;  // deferred normal map generation
        uint8_t wrapFlags = 0x3;  // M2Texture wrap flags the sampler was made with
    };
    std::unordered_map<std::string, TextureCacheEntry> textureCache;
    struct NormalMapInfo {
        VkTexture* normalMap = nullptr;
    };
    std::unordered_map<VkTexture*, NormalMapInfo> normalMapByTexPtr_;
    struct TextureProperties {
        bool hasAlpha = false;
    };
    std::unordered_map<VkTexture*, TextureProperties> texturePropsByPtr_;
    std::unordered_map<std::string, VkTexture*> compositeCache_;  // key → texture for reuse
    std::unordered_set<std::string> failedTextureCache_;  // negative cache for budget exhaustion
    std::unordered_map<std::string, uint64_t> failedTextureRetryAt_;
    std::unordered_set<std::string> loggedTextureLoadFails_;  // dedup warning logs
    uint64_t textureLookupSerial_ = 0;
    size_t textureCacheBytes_ = 0;
    uint64_t textureCacheCounter_ = 0;
    size_t textureCacheBudgetBytes_ = 1024ull * 1024 * 1024;
    uint32_t textureBudgetRejectWarnings_ = 0;
    std::unique_ptr<VkTexture> whiteTexture_;
    std::unique_ptr<VkTexture> transparentTexture_;
    std::unique_ptr<VkTexture> flatNormalTexture_;

    std::unordered_map<uint32_t, M2ModelGPU> models;
    /// The vertex and index buffers of one parsed model, shared by every
    /// model id that holds it (shareModel): each display of a body kept a
    /// buffer pair of its own, built from the same vertices. Made by the
    /// first setupModelBuffers, destroyed by the destroyModelGPU of the last
    /// id. `model` guards the key: a pointer whose model is gone is never
    /// matched to a new one at the same address.
    struct SharedGeometry {
        std::weak_ptr<const pipeline::M2Model> model;
        VkBuffer vertexBuffer = VK_NULL_HANDLE;
        VmaAllocation vertexAlloc = VK_NULL_HANDLE;
        VkBuffer indexBuffer = VK_NULL_HANDLE;
        VmaAllocation indexAlloc = VK_NULL_HANDLE;
        uint32_t holders = 0;
    };
    std::unordered_map<const pipeline::M2Model*, SharedGeometry> sharedGeometry_;
    std::unordered_map<std::string, uint32_t> sharedItemModels_;
    std::unordered_set<uint32_t> sharedItemModelIds_;
    // cleanupUnusedModels: the models it may unload, since when each has had
    // no instance, and what it unloaded since the owners last asked.
    std::unordered_set<uint32_t> evictableModelIds_;
    bool textureCompression_ = false;
    /// A texture as RGBA8 pixels - a composite, or a file that is not DXT
    /// (palette, ARGB) or was decoded for its colour key - uploaded with its
    /// mip chain: encoded to BC1/BC3 with texture compression on, else as
    /// RGBA8. Returns the bytes it took, 0 if the upload failed.
    size_t uploadPixels(VkTexture& tex, const std::vector<uint8_t>& rgba, int width, int height,
                           bool hasAlpha);
    std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> modelUnusedSince_;
    std::vector<uint32_t> reapedModelIds_;
    std::unordered_set<uint32_t> attachedScratch_;  // refreshInteriorLights' per-frame scratch
    uint32_t lightRefreshFrame_ = 0;  ///< refreshInteriorLights' turn counter
    std::unordered_map<uint32_t, CharacterInstance> instances;
    /// render() is called from several recording threads at once - the two
    /// halves of the characters' opaque pass and the one that draws the
    /// doodads and takes the blended characters among them. This guards the
    /// descriptor pool and the shared cache of material sets, and the ring's
    /// and pool's reset once a frame; taken only for a set the thread's own
    /// copy of the cache does not have yet (ThreadMaterialSets).
    std::mutex materialMutex_;
    /// Whether an instance is drawn this frame: visible, in range and view, and
    /// with geometry.
    bool isDrawCandidate(const CharacterInstance& instance, const glm::vec3& camPos,
                         const Frustum& frustum, float renderRadiusSq) const;

    uint32_t nextInstanceId = 1;

    // Normal map generation (same algorithm as WMO renderer)
    std::unique_ptr<VkTexture> generateNormalMap(
        const uint8_t* pixels, uint32_t width, uint32_t height);

    // Background normal map generation - CPU work on thread pool, GPU upload on main thread
    struct NormalMapResult {
        std::string cacheKey;
        std::vector<uint8_t> pixels;  // RGBA normal map output
        uint32_t width, height;
    };
    // Completed results ready for GPU upload (populated by background threads)
    std::mutex normalMapResultsMutex_;
    std::condition_variable normalMapDoneCV_;  // signaled when pendingNormalMapCount_ reaches 0
    std::deque<NormalMapResult> completedNormalMaps_;
    std::atomic<int> pendingNormalMapCount_{0};  // in-flight background tasks

    // Pure CPU normal map generation (thread-safe, no GPU access)

    static NormalMapResult generateNormalMapCPU(
        std::string cacheKey, std::vector<uint8_t> pixels, uint32_t width, uint32_t height);
public:
    void processPendingNormalMaps(int budget = 4);
private:

    // Normal mapping settings
    bool normalMappingEnabled_ = false;  // the client has no normal maps
    float normalMapStrength_ = 0.3f;

    // Maximum bones supported
    float rtGlowPulseStrength_ = 1.0f;
    float rtModelFlickerStrength_ = 1.0f;
    /// Past the bones in each bone buffer: the client's point lights (per
    /// light a position, w 1 when set, and a diffuse), or the traced lights
    /// of an instance drawn see-through (rt_see_through::pack).
    static constexpr int kVertexLightMatrices = rt_see_through::kMatrices;
    bool rtSeeThroughLights_ = false;
    const m2_vertex_lights::Grid* vertexLightGrid_ = nullptr;
    static constexpr int MAX_BONES = 240;
    uint32_t numAnimThreads_ = 1;
    std::vector<std::future<void>> animFutures_;
    std::vector<std::reference_wrapper<CharacterInstance>> toUpdate_;  // reused across frames
    /// This update's events, by instance and the event's index in its model,
    /// placed once the bones are posed into firedEvents_.
    struct SteppedEvent {
        uint32_t instanceId = 0;
        uint32_t eventIndex = 0;
    };
    std::vector<SteppedEvent> steppedEvents_;
    std::vector<FiredEvent> firedEvents_;
    /// The unit events of `sequence` the instance passed from `from` to `to`.
    void stepInstanceEvents(uint32_t instanceId, const CharacterInstance& inst, int sequence, float from, float to,
                            anim::PlayMode mode, int32_t keyBoneId = -1);

    // Shadow pipeline resources
    VkPipeline shadowPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowPipelineLayout_ = VK_NULL_HANDLE;
    /// The set the shadow pass binds. Five separate members before,
    /// built and torn down here and in three other renderers.
    ShadowParamsSet shadowParams_;

    /// Which texture a batch draws with. Shared by the main pass and the shadow
    /// pass, which needs it to cut a silhouette rather than a rectangle.
    [[nodiscard]] VkTexture* resolveBatchTexture(const CharacterInstance& inst,
                                   const M2ModelGPU& gm,
                                   const pipeline::M2Batch& b) const;
    /// A stage's texture: the batch's lookup entry `stage` on, with the
    /// instance's slot overrides.
    VkTexture* resolveStageTexture(const CharacterInstance& inst, const M2ModelGPU& gm,
                                   const pipeline::M2Batch& b, uint32_t stage) const;

    /// Per-batch texture sets for alpha-keyed shadow casters, one pool per
    /// frame in flight and reset at the top of each frame's shadow pass. Same
    /// arrangement M2Renderer uses for its foliage shadows.
    static constexpr uint32_t kShadowTexPoolFrames = 2;
    /// Counts beginShadowFrame calls; see CharacterInstance::shadowBonesFrame.
    uint64_t shadowFrameSerial_ = 0;
    VkDescriptorPool shadowTexPool_[kShadowTexPoolFrames] = {};
    std::unordered_map<VkImageView, VkDescriptorSet> shadowTexSetCache_;
    VkDescriptorSet shadowTexDescSet(VkTexture* tex, uint32_t frameIndex);

    // The ray traced lighting's view of the characters (character_renderer_rt.cpp).
    //
    // A shape is one appearance of one model - the batches it draws and the
    // cutouts they have - registered as a whole mesh in its Stand pose, and,
    // once a character of it is near enough to be posed, as one mesh per
    // bone piece (rt_rigid_parts.hpp).
    struct RtShape {
        uint32_t refs = 0;
        uint32_t modelId = 0;
        uint32_t wholeMesh = ~0u;
        glm::vec3 wholeMin{0.0f}, wholeMax{0.0f};
        bool partsTried = false;
        struct Piece {
            uint32_t bone = 0;
            uint32_t mesh = ~0u;
            glm::vec3 bmin{0.0f}, bmax{0.0f};
        };
        std::vector<Piece> pieces;
        /// What the pieces are cut from, kept until they are.
        std::vector<uint32_t> triangles;     // vertex indices, three a triangle
        std::vector<float> surfaces;         // one a triangle
        std::vector<uint32_t> masks;         // one a triangle
        std::vector<uint8_t> uvSet;          // one a triangle: 0 UV0, 1 UV1
        std::vector<uint32_t> details;       // one a triangle: RtScene::addDetail, kInvalid none
    };
    struct RtCharacter {
        uint64_t seen = 0;
        uint64_t shapeKey = 0;
        bool hasShape = false;
        uint32_t appearanceSerial = ~0u;
        bool posed = false;
        uint32_t whole = ~0u;                  // RtScene instance
        std::vector<uint32_t> pieces;          // RtScene instances, parallel to RtShape::pieces
        uint32_t group = 0;                    // RtScene group, bodies only
    };
    RtScene* rtScene_ = nullptr;
    std::unordered_map<uint64_t, RtShape> rtShapes_;
    std::unordered_map<uint32_t, RtCharacter> rtCharacters_;
    uint64_t rtSyncGeneration_ = 0;
    uint64_t rtSyncedFrame_ = 0;
    glm::mat4 rtPoseViewProj_{1.0f};
    std::function<bool(const glm::vec3&)> rtPoseAtLiquid_;
    bool rtPoseViewSet_ = false;
    bool shadowUntracedOnly_ = false;
    RtStats rtStats_;
    /// Counted once a frame by prepareRender: which of an instance's bone
    /// buffers is this frame's (boneFrame_ % kBoneRing).
    uint64_t boneFrame_ = 0;
    /// This frame's pose into the instance's bone buffer of this frame, once.
    void writeFrameBones(CharacterInstance& inst);
    uint64_t rtShapeKey(const CharacterInstance& inst, const M2ModelGPU& gm,
                        std::vector<std::pair<uint32_t, uint32_t>>& batches);
    void rtAcquireShape(uint64_t key, const CharacterInstance& inst, const M2ModelGPU& gm,
                        const std::vector<std::pair<uint32_t, uint32_t>>& batches);
    void rtReleaseShape(uint64_t key);
    void rtBuildPieces(RtShape& shape, const M2ModelGPU& gm);
    void rtDropInstances(RtCharacter& rc);
    void rtForget(RtCharacter& rc);
    const std::vector<glm::mat4>& rtStandPose(M2ModelGPU& gm);

    // The motion pass (character_renderer_motion.cpp).
    struct MotionTrack {
        glm::mat4 model{1.0f};
        uint64_t frame = 0;
        std::vector<glm::mat4> bones;
    };
    std::unordered_map<uint32_t, MotionTrack> motionTracks_;
    MotionUploadRing motionRing_;
    MotionObjectPipeline motionObject_;
};

} // namespace rendering
} // namespace wowee
