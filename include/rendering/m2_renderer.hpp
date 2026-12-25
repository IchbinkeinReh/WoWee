#pragma once

#include "rendering/memory_report.hpp"
#include "rendering/collision_geometry.hpp"
#include "rendering/collision_facets.hpp"
#include "rendering/pointer_pick.hpp"
#include "rendering/client_ribbon.hpp"
#include "rendering/instance_dedup.hpp"
#include "rendering/spatial_grid.hpp"
#include "rendering/shadow_params.hpp"

#include "pipeline/m2_loader.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/grass_clearing.hpp"
#include "pipeline/wmo_doodad_light.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "rendering/m2_track_sampler.hpp"
#include "rendering/m2_particle_motion.hpp"
#include "rendering/m2_event_sounds.hpp"
#include "rendering/rt_glow.hpp"
#include "rendering/rt_glow_pulse.hpp"
#include "rendering/m2_vertex_lights.hpp"
#include "rendering/rt_particle_lights.hpp"
#include "rendering/motion_vectors.hpp"
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <atomic>
#include <memory>
#include <array>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <deque>
#include <string>
#include <functional>
#include <optional>
#include <random>
#include <chrono>
#include <future>
#include <algorithm>

namespace wowee {

namespace pipeline {
    class AssetManager;
}

namespace rendering {

class Camera;
class Frustum;
class VkContext;
class VkTexture;
class RtScene;
namespace rt_lights { struct PointLight; }

// Ceiling on the bone matrices computed and uploaded for one M2 instance.
// WoW models run well past a hundred bones - the largest shipped model has
// 315 - and a vertex weighted to a bone above this ceiling would read outside
// its instance's range in the mega bone buffer, which is what threw stray
// spikes out of water elementals and other high-bone-count creatures.
inline constexpr uint32_t kMaxBonesPerInstance = 512;

/**
 * GPU representation of an M2 model
 */
struct M2ModelGPU {
    struct BatchGPU {
        VkTexture* texture = nullptr;  // from cache, NOT owned
        VkTexture* texture2 = nullptr; // the second stage's, NOT owned; null for one stage
        // How the stages combine and where their coordinates come from, packed
        // for the shaders (m2_texture_combiner.hpp).
        int32_t combinerModes = 1 << 8;
        int32_t coordSources = 0;
        VkDescriptorSet materialSet = VK_NULL_HANDLE;  // set 1
        ::VkBuffer materialUBO = VK_NULL_HANDLE;
        VmaAllocation materialUBOAlloc = VK_NULL_HANDLE;
        void* materialUBOMapped = nullptr;  // cached mapped pointer (avoids per-frame vmaGetAllocationInfo)
        uint32_t indexStart = 0;   // offset in indices (not bytes)
        uint32_t indexCount = 0;
        bool hasAlpha = false;
        /// The alpha is a real silhouette, not an atlas leftover.
        bool alphaIsSilhouette = false;
        glm::vec3 tint{1.0f};  ///< the batch's authored colour
        uint16_t textureAnimIndex = 0xFFFF; // 0xFFFF = no texture animation
        uint16_t blendMode = 0;   // 0=Opaque, 1=AlphaKey, 2=Alpha, 3=Add, etc.
        uint16_t materialFlags = 0; // M2 material flags (0x01=Unlit, 0x04=TwoSided, 0x10=NoDepthWrite)
        uint16_t submeshLevel = 0; // Skin section level: the high half of its starts, not an LOD
        uint8_t texFlags = 0;     // M2Texture.flags (bit0=WrapS, bit1=WrapT)
        bool glowCardLike = false; // Batch looks like a flat emissive card (kept out of the ray traced scene)
        // A sky model's star-point layer. Suppressed when the client draws its
        // own stars instead: the authored layer is a 256x256 compressed texture
        // magnified across the whole dome, which is soft at any resolution and
        // softer at a high one.
        bool starLayer = false;
        float batchOpacity = 1.0f; // Resolved texture weight opacity (0=transparent, skip batch)
        /// The batch's priority plane: a blended batch above 0 is drawn after
        /// the model's particles, the rest before them.
        int8_t priorityPlane = 0;
        // The batch's colour record and transparency track, for evaluating them
        // per frame as the client does; 0xFFFF where it has none.
        uint16_t colorTrackIndex = 0xFFFF;
        uint16_t weightTrackIndex = 0xFFFF;
        bool colorAnimated = false;  // either track has more than one key, or a global clock
        float staticAlpha = 1.0f;    // colour alpha x transparency, for a batch that does not animate
    };

    ::VkBuffer vertexBuffer = VK_NULL_HANDLE;
    VmaAllocation vertexAlloc = VK_NULL_HANDLE;
    ::VkBuffer indexBuffer = VK_NULL_HANDLE;
    VmaAllocation indexAlloc = VK_NULL_HANDLE;
    uint32_t indexCount = 0;
    uint32_t vertexCount = 0;
    std::vector<BatchGPU> batches;

    glm::vec3 boundMin;
    glm::vec3 boundMax;
    float boundRadius = 0.0f;
    // The header's vertex box, which the size class is taken from; the tight
    // box above is the cull sphere's.
    glm::vec3 vertexBoxMin{0.0f};
    glm::vec3 vertexBoxMax{0.0f};
    bool hasVertexBox = false;
    float vertexRadius = 0.0f;  ///< the header's +0xb8
    // The header's +0xbc box, which a transport's passengers are kept in.
    glm::vec3 collisionBoxMin{0.0f};
    glm::vec3 collisionBoxMax{0.0f};
    bool collisionSteppedFountain = false;
    bool collisionSteppedLowPlatform = false;
    bool collisionPlanter = false;
    bool collisionBridge = false;
    bool collisionSmallSolidProp = false;
    bool collisionNarrowVerticalProp = false;
    bool collisionTreeTrunk = false;
    bool collisionNoBlock = false;
    bool collisionStatue = false;
    bool isSmallFoliage = false;    // Small foliage (bushes, grass, plants) - skip during taxi
    bool isInvisibleTrap = false;   // Invisible trap objects (don't render, no collision)
    bool particlesOnly = false;     // A unit's twin (setModelParticlesOnly): no triangles, in no view
    /// A unit's particle twin whose model carries M2 lights of its own: the
    /// unit it follows gives those (CharacterRenderer::collectRtLights), so
    /// its flame's particles give none beside them (prepareM2Particles).
    bool lightsGivenByUnit = false;
    bool isGroundDetail = false;    // Ground clutter/detail doodads (culling distance, density, dedup)
    bool isWaterVegetation = false; // Cattails, reeds, kelp etc. near water (insect spawning)
    bool isFireflyEffect = false;   // Firefly/fireflies M2 (exempt from particle dampeners)
    bool isWaterfall = false;       // Waterfall model
    bool isBrazierOrFire = false;   // Brazier / campfire / bonfire model
    bool isTorch = false;           // Wall-mounted or standing torch
    bool torchLantern = false;      // Named a torch, but a lantern: glass, no flame (torchIsLantern)
    bool lampEnclosed = false;      // A lamp whose light's point its own opaque faces close in (rt_lights::enclosedShare)
    // A lamp or lantern with no light of its own, and where its glass glows in
    // its own space (rt_lights::lampLight). Set when its ray traced mesh is.
    bool isLamp = false;
    glm::vec3 lampLocal{0.0f};
    /// How wide what glows of the lamp is, in its own space (rt_lights::
    /// sizeLampToSource): its glowing batches, or its glowing particles
    /// across where they are emitted; 0 where nothing says.
    float lampSourceSize = 0.0f;
    /// Of a lamp: its glowing batches' colours by their areas, and what
    /// lampLight's colour is times for its glass and flames
    /// (M2Renderer::lampTint, rt_lights::lampColor).
    glm::vec3 lampGlass{0.0f};
    mutable std::optional<glm::vec3> lampTint;
    /// The bone that carries the lamp's glass (rt_lights::dominantBone): a
    /// lantern on its chain swings away from its bind pose, and a light left
    /// there sat beside it, shadowed by the lantern's own frame.
    uint32_t lampBone = ~0u;
    /// Where each particle emitter's particles are on average a second after
    /// it starts, from the emitter (rt_lights::particleCloudOffset): a fire's
    /// or a lamp's light goes there, among its flames, not into its coals.
    std::vector<glm::vec3> flameClouds;
    /// Of a fire without a light of its own: its glowing cards' colours by their areas, and what
    /// fireLight's colour is times for its flames (M2Renderer::fireTint, as first asked for).
    glm::vec3 flameCards{0.0f};
    mutable std::optional<glm::vec3> fireTint;
    /// What of it glows - its unlit and additive batches, its glow cards -
    /// in a few patches of its own space (rt_lights::GlowBuilder), each a
    /// light while an instance is near (rt_lights::glowLight). Gathered at
    /// load (computeGlow); empty for a model that carries a light of its own
    /// or is given one (a fire, a lamp).
    std::vector<rt_lights::GlowPatch> glowPatches;
    /// Per bone, whether its scale or a parent's moves (rt_glow_pulse.hpp):
    /// a glow patch on such a bone lights by the area it is drawn at.
    std::vector<uint8_t> pulsingBones;
    /// The pulsing bone that carries most of the model's glowing batches,
    /// ~0 for none: the light of a model that gives one of its own (an M2
    /// light whose own tracks hold still, a lamp's, a fire's) follows its
    /// card's pulse by it.
    uint32_t glowPulseBone = ~0u;

    // Collision mesh with spatial grid (from M2 bounding geometry)
    struct CollisionMesh {
        std::vector<glm::vec3> vertices;
        std::vector<uint16_t> indices;
        /// The file's plane normal for each triangle (may be empty or short:
        /// the winding stands in for a missing one).
        std::vector<glm::vec3> normals;
        uint32_t triCount = 0;
        /// The vertices' box, in model space. Set by build().
        glm::vec3 boundsMin{0.0f};
        glm::vec3 boundsMax{0.0f};

        struct TriBounds { float minZ, maxZ; };
        std::vector<TriBounds> triBounds;

        static constexpr float CELL_SIZE = 4.0f;
        glm::vec2 gridOrigin{0.0f};
        int gridCellsX = 0, gridCellsY = 0;
        std::vector<std::vector<uint32_t>> cellFloorTris;
        std::vector<std::vector<uint32_t>> cellWallTris;

        void build();
        /// The triangles of one of the two cell arrays that a query box
        /// reaches. The two queries below differ only in which they pass.
        void gatherTrisInRange(const std::vector<std::vector<uint32_t>>& cells,
                               float minX, float minY, float maxX, float maxY,
                               std::vector<uint32_t>& out) const;

        void getFloorTrisInRange(float minX, float minY, float maxX, float maxY,
                                 std::vector<uint32_t>& out) const;
        void getWallTrisInRange(float minX, float minY, float maxX, float maxY,
                                std::vector<uint32_t>& out) const;
        [[nodiscard]] bool valid() const { return triCount > 0; }
    };
    CollisionMesh collision;
    /// What of it hides from the pointer what is behind it (pointer_pick.hpp).
    pointer_pick::DoodadMesh pickMesh;

    std::string name;

    // Skeletal animation data (kept from M2Model for bone computation)
    std::vector<pipeline::M2Bone> bones;
    /// Per bone, the billboard bone that turns it toward the camera, ~0u for
    /// none (rt_lights::billboardOwners); empty where the model has none.
    std::vector<uint32_t> billboardOwner;
    /// The model's attachment points, to hang another model on.
    std::vector<pipeline::M2Attachment> attachments;
    std::vector<uint16_t> attachmentLookup;
    std::vector<pipeline::M2Sequence> sequences;
    std::vector<uint32_t> globalSequenceDurations;  // Loop durations for global sequence tracks
    bool hasAnimation = false;  // True if any bone has keyframes
    /// The header's events (pipeline::M2Model::events), stepped with the
    /// animation of an instance that has an owner (M2Instance::eventOwner).
    std::vector<pipeline::M2Model::M2Event> events;
    uint32_t rtMesh = ~0u;      // RtScene mesh, or ~0u when it does not cast
    bool rtFixture = false;     // gives light from inside itself (RtScene::kMeshFixture)
    /// An animated model's RtScene meshes instead: cut into one piece per
    /// bone (rt_rigid_parts.hpp), each placed by its bone's matrix.
    struct RtPiece {
        uint32_t bone = 0;
        uint32_t mesh = ~0u;
        /// The batches its triangles come from (indices into batches): the
        /// piece is out of the traced scene while all of them are unseen
        /// by their colour alpha (a collapse's falling pieces fading, T672).
        std::vector<uint16_t> batches;
    };
    std::vector<RtPiece> rtPieces;
    /// A skinned model - cloth, a banner, whose vertices hang on more than
    /// one bone - traced as drawn instead: its mesh in the bind pose and
    /// each vertex's bones, skinned afresh every frame it casts
    /// (M2Renderer::syncRtSkinned). Cut into rigid pieces, a banner's pieces
    /// stood out of the cloth as it waved and shadowed it from the lamps.
    struct RtSkin;  // m2_renderer.cpp
    std::shared_ptr<const RtSkin> rtSkin;
    bool isSpellEffect = false;  // True for spell effect models (skip particle dampeners)
    // Made for a spell or object effect (markModelAsSpellEffect), not placed
    // in the world: its emitters keep their rate at any distance.
    bool isSpellKit = false;
    bool disableAnimation = false; // Keep foliage/tree doodads visually stable
    bool shadowWindFoliage = false; // Cast shadows in the alpha-tested foliage pass (leaf cutouts)
    bool isFoliageLike = false;     // Model name matches foliage/tree/bush/grass etc (precomputed)
    bool isLanternLike = false;     // Model name matches lantern/lamp/light (precomputed)
    bool isKoboldFlame = false;     // Model name matches kobold+(candle/torch/mine) (precomputed)
    bool isSkyBird = false;         // Flying bird/bat doodad - hide until animation range
    bool isLightBeam = false;       // Lighthouse/light-ray beam - distant bones must keep updating
    bool isTransportDoodad = false; // Animated ship sail/paddle child
    bool hasTextureAnimation = false; // True if any batch has UV animation
    bool hasTransparentBatches = false; // True if any batch uses alpha-blend or additive (blendMode >= 2)

    // Particle emitter data (kept from M2Model)
    std::vector<pipeline::M2ParticleEmitter> particleEmitters;
    /// A spline emitter's curve, measured once, per emitter (empty for the
    /// other shapes).
    std::vector<m2_particle::BezierSpline> particleSplines;
    std::vector<VkTexture*> particleTextures;    // Resolved Vulkan textures per emitter
    std::vector<VkDescriptorSet> particleTexSets; // Pre-allocated descriptor sets per emitter (stable, avoids per-frame alloc)

    // Ribbon emitter data (kept from M2Model)
    std::vector<pipeline::M2RibbonEmitter> ribbonEmitters;
    // Lights (kept from M2Model), which the ray traced lighting shades with.
    std::vector<pipeline::M2Light> lights;
    /// Every emitter's texture and material pairs one after another, the
    /// textures and their sets alike; emitter i's run from
    /// ribbonMaterialStart[i] to ribbonMaterialStart[i + 1].
    std::vector<VkTexture*> ribbonTextures;
    std::vector<VkDescriptorSet> ribbonTexSets;
    std::vector<client_ribbon::MaterialState> ribbonMaterials;
    std::vector<uint32_t> ribbonMaterialStart;

    // Texture transform data for UV animation
    std::vector<pipeline::M2TextureTransform> textureTransforms;
    std::vector<uint16_t> textureTransformLookup;
    // Colour and transparency tracks, sampled per frame for the batches whose
    // colour animates (Batch::colorAnimated).
    std::vector<pipeline::M2AnimationTrack> colorRGBTracks;
    std::vector<pipeline::M2AnimationTrack> colorAlphaTracks;
    std::vector<pipeline::M2AnimationTrack> textureWeightTracks;

    [[nodiscard]] bool isValid() const { return vertexBuffer != VK_NULL_HANDLE && indexCount > 0; }
};

/**
 * A single M2 particle emitted from a particle emitter
 */
struct M2Particle {
    glm::vec3 position;
    glm::vec3 velocity;
    float life;        // current age in seconds
    float maxLife;     // total lifespan
    int emitterIndex;  // which emitter spawned this
    float tileIndex = 0.0f; // texture atlas tile index
    float sizeVary = 1.0f;  // this particle's roll of the emitter's scale spread
    // Its place in the twinkle's table: rolled at birth, 0..127.
    uint8_t twinkleSeed = 0;
    // The quad's turn: its start angle and its rate, rolled at birth; turned
    // the other way when the emitter's flag 0x200 picks it.
    float spinBase = 0.0f;
    float spinRate = 0.0f;
    bool spinFlip = false;
    /// Emitter flag 0x10 (the client's model-space bit, 0x200): position and
    /// velocity are in the emitter bone's space, carried along as it moves.
    bool modelSpace = false;
};

/// An M2 instance's particle and ribbon state - kept apart from the instance
/// (M2Instance::effects) because most doodads never emit, and every one of
/// them carried it (memory_round2 item 11).
struct M2InstanceEffects {
    /// A display's ParticleColor record: start, mid and end for each of the
    /// three slots an emitter can name (11, 12, 13), in that order. Applied
    /// in place of an emitter's own colours where hasParticleColors is set.
    std::array<glm::vec3, 9> particleColors{};
    bool hasParticleColors = false;

    // Particle emitter state
    std::vector<float> emitterAccumulators;  // fractional particle counter per emitter
    /// A burst emitter's +0x86: it has made its burst since it turned on
    /// (m2_particle::burstStep).
    std::vector<uint8_t> emitterBurstFired;
    /// A spline emitter's end of the curve as last set (+0x23c, 0 at
    /// construction) and whether the next particle is born exactly there
    /// (+0x248): its setter the client pins one whenever the end moves.
    std::vector<float> emitterSplineEnd;
    std::vector<uint8_t> emitterSplinePin;
    std::vector<M2Particle> particles;

    /// The client's ribbon emitters, one per model emitter.
    std::vector<client_ribbon::Emitter> clientRibbons;
};

/// What an instance without effects reads (M2Instance::fxView).
inline const M2InstanceEffects kNoInstanceEffects{};

/// A game object's floor and the light it eases toward it
/// (M2Renderer::refreshGameObjectLights) - kept apart from the instance
/// (M2Instance::objectLight) because only game objects have it
/// (memory_round2 item 11).
struct M2GameObjectLight {
    /// Its floor and where it was asked for, so one that stays put is not
    /// asked again.
    pipeline::wmo_doodad_light::ObjectFloorState floor;
    /// Its light as it eases: its ambient, 0..255, which the client starts at
    /// the zone's, and the scale on its direct light, which it starts at 1
    /// (M2Instance::worldObjectLit once it has them).
    glm::ivec3 easedAmbient{0};
    float directScale = 1.0f;
    bool floorQueried = false;
    glm::vec3 floorQueryPos{0.0f};
    uint64_t floorGeneration = 0;  ///< the buildings' generation it was asked in
    double floorQueryAt = -1.0;    ///< refreshGameObjectLights' clock when it was asked
};

/**
 * Instance of an M2 model in the world
 */
struct M2Instance {
    uint32_t id = 0;     // Unique instance ID
    uint32_t modelId;
    glm::vec3 position;
    glm::vec3 rotation;  // Euler angles in degrees
    float scale;
    glm::mat4 modelMatrix;
    glm::mat4 invModelMatrix;
    // A ship riding the traced water's waves, and what is fixed to it
    // (M2Renderer::setInstanceVisualDelta): drawn, shadowed and traced by
    // visualDelta * modelMatrix. Collision, bounds and every query keep
    // modelMatrix.
    bool hasVisualDelta = false;
    glm::mat4 visualDelta{1.0f};
    [[nodiscard]] glm::mat4 drawMatrix() const { return hasVisualDelta ? visualDelta * modelMatrix : modelMatrix; }
    // Its RtScene instance and the matrix last given to it; see syncRtScene.
    uint32_t rtInstance = ~0u;
    // A fixture seen to move (syncRtScene): carried, and out of the scene.
    glm::vec3 rtSeenAt{0.0f};
    bool rtSeen = false;
    bool rtMoved = false;
    glm::mat4 rtMatrix{0.0f};
    // An animated model's pieces' RtScene instances, while it is near enough
    // to cast (syncRtScene), parallel to M2ModelGPU::rtPieces.
    std::vector<uint32_t> rtPieceInstances;
    // On M2Renderer::rtUnsettledIds_ (syncRtScene looks at it next frame);
    // on rtLitInstances_ (its model carries a light).
    bool rtUnsettled = false;
    bool rtLit = false;
    /// A mark the client hangs over a questgiver (QuestGiverMarkers): bright
    /// and glowing as drawn, but a light of none of its own under the
    /// tracing - no model light, no particle or ribbon glow (user
    /// decision).
    bool givesNoLight = false;
    // Posed from a unit or a worn model (setInstanceExternalPose): its
    // particles step after the units are animated (stepPosedParticles).
    bool externallyPosed = false;
    // Outside the ray traced lighting, the client's point lights this
    // frame (m2_vertex_lights): the frame they were picked for and the set
    // in the vertex light buffer they were written to, 0 for none.
    uint32_t vertexLightFrame = 0;
    uint32_t vertexLightSet = 0;
    glm::vec3 worldBoundsMin;
    glm::vec3 worldBoundsMax;

    // Animation state
    float animTime = 0.0f;       // Current animation time (ms)
    float globalSequenceTime = 0.0f; // Independent clock for global animation tracks
    float animSpeed = 1.0f;      // Animation playback speed
    int currentSequenceIndex = 0;// Index into sequences array
    float animDuration = 0.0f;   // Duration of current animation (ms)
    /// The sequence the bones are blending out of, timed on globalSequenceTime;
    /// see m2_track::SequenceBlend and blendIntoSequence.
    m2_track::SequenceBlend sequenceBlend;
    std::vector<glm::mat4> boneMatrices;

    // Idle variation state
    int idleSequenceIndex = 0;   // Default idle sequence index
    /// It plays what a model plays of itself (m2_sequence::idle), nothing it was asked.
    bool idlesAlone = false;
    bool playingVariation = false;// Currently playing a one-shot variation
    /// The sequence a one-shot hands over to when it ends, looping, in place of
    /// the idle one; -1 for the idle. A transport's model is told this by its
    /// animation-end callback.
    int afterOneShotIndex = -1;

    /// Stop at the end of the sequence and stay there.
    ///
    /// A door is a pose, not a performance: the server says open or closed and
    /// the model holds that. Without this a one-shot ran to its end and went
    /// back to the idle sequence, which for a door is the closed pose - so an
    /// open door swung open and shut itself, over and over.
    bool holdAtEnd = false;

    /// Whose model this is, for its events (m2_event::Owner), and the
    /// owner's argument; see setInstanceEventOwner. None steps none.
    m2_event::Owner eventOwner = m2_event::Owner::None;
    uint32_t eventOwnerArg = 0;
    /// A sequence was just started: the next step looks at its events from
    /// below zero, so those at its first frame fire.
    bool eventsFromStart = false;

    /// The game object highlight, 0 or 1: the light's ambient added to the
    /// model's.
    float highlight = 0.0f;
    /// Lit as a doodad of a WMO interior group (pipeline::wmo_doodad_light): by
    /// its own ambient and one direct light from a fixed direction, with no sun
    /// and no sun shadow. Otherwise the zone's light.
    ///
    /// A game object is a world object, lit like a unit by the floor under it
    /// (refreshGameObjectLights): the floor's colour as both, carried toward
    /// the zone's light on a transition face, with the direct light's
    /// direction turned toward the sun's by interiorTowardSun.
    bool interiorLit = false;
    /// A building's room doodad whose rooms are not seen (setInstanceRoomHidden).
    bool roomHidden = false;
    /// Ground cover placed on a chunk (setInstanceDetailShade).
    bool detailDoodad = false;
    glm::vec4 detailColor{1.0f};
    glm::vec3 detailNormal{0.0f, 0.0f, 1.0f};
    glm::vec3 interiorAmbient{0.0f};
    glm::vec3 interiorDirect{0.0f};
    float interiorTowardSun = 0.0f;
    /// A game object lit by its floor (refreshGameObjectLights) once it has
    /// its eased light (M2GameObjectLight).
    bool worldObjectLit = false;
    /// In a WMO group drawn in the camera's interior pass: the camera's fog
    /// colour, and the pass it was found for.
    bool interiorPass = false;
    uint64_t interiorPassGeneration = 0;
    /// A game object's floor and eased light (M2GameObjectLight), made the
    /// first time refreshGameObjectLights meets it; none for anything else.
    std::unique_ptr<M2GameObjectLight> objectLight;
    /// An alpha its owner sets on the whole model - the sky's crossfade
    /// between zones. Below one the instance is drawn in the blended pass
    /// alone, every layer of it, since an opaque layer cannot fade otherwise.
    float fade = 1.0f;
    /// A sky model's slot (LightingManager::skySlots): the blended pass
    /// draws the sky renderer's models first slot first (m2_blended_order.hpp).
    uint32_t skyOrder = 0;

    /// Its particles, ribbons and ParticleColor (M2InstanceEffects), made the
    /// first time it emits or is given colours; most doodads never are.
    std::unique_ptr<M2InstanceEffects> effects;
    /// Its effects, made now if it has none yet.
    M2InstanceEffects& fx() {
        if (!effects) effects = std::make_unique<M2InstanceEffects>();
        return *effects;
    }
    /// Its effects to read: an empty set when it has none.
    [[nodiscard]] const M2InstanceEffects& fxView() const { return effects ? *effects : kNoInstanceEffects; }

    // Cached model flags (set at creation to avoid per-frame hash lookups)
    bool cachedHasAnimation = false;
    bool cachedDisableAnimation = false;
    bool cachedHasParticleEmitters = false;
    bool cachedIsGroundDetail = false;
    bool cachedIsInvisibleTrap = false;
    bool cachedIsLightBeam = false;
    bool cachedIsTransportDoodad = false;
    bool cachedIsValid = false;
    bool skipCollision = false;    // Fully non-collidable visual/effect instance
    float cachedBoundRadius = 0.0f;
    glm::vec3 cachedCullCenter{0.0f};              // transformed visual-bounds center
    float cachedVisualRadius = 0.0f;               // transformed visual-bounds half diagonal
    glm::vec3 cachedVisualExtent{0.0f};            // transformed visual-bounds sides
    // Pre-computed per-instance cull data (depend only on the model's box and the
    // placement), populated by recomputeCachedCullFactors. The client's doodad
    // size class, by the largest side of the world box: which distance it is
    // drawn to (m2_view_distance.hpp).
    uint8_t cachedSizeClass = 4;
    float cachedPaddedRadius = 0.0f;              // sphere radius used by the cull compute
    const M2ModelGPU* cachedModel = nullptr;  // Avoid per-frame hash lookups

    // Server game object (mailbox, chest, node, door): not a doodad, so not
    // held to a doodad's size-class distance; drawn as far as the world is.
    // Set by the spawner.
    bool isGameObject = false;
    uint8_t gameObjectType = 0xFF;  ///< its GAMEOBJECT_TYPE, where it is one
    // A terrain doodad with MDDF flag 0x1: the client's flag 0x800, which no
    // distance culls or fades; only its chunk's size-class walk bounds it.
    bool noDistanceCull = false;

    void recomputeCachedCullFactors();

    bool bonesDirty[2] = {false, false};  // Per-frame-index: set when bones recomputed, cleared after upload
    /// M2Renderer::boneStepCount_ when update last stepped this instance's
    /// bones. The shadow pass casts an animated instance only in a pose of
    /// this frame: one whose bones were left where an earlier frame put them
    /// casts a shape that is no longer there (T657).
    uint32_t posedStep = 0;
    // Mega-bone slot this instance's bones were last uploaded to, per frame
    // index (0 = never uploaded; valid slots start at 1). Lets prepareRender
    // skip the memcpy when the bones are unchanged and still at the same slot.
    uint32_t megaBoneUploadedSlot[2] = {0, 0};
    /// What the motion pass (m2_renderer_motion.cpp) last drew this instance
    /// with: the frame (0 for never), its transform, and its bones as of the
    /// bone step they were made in. Kept here, not in a map by id, so the
    /// thousands of doodads a frame shows are not looked up twice each.
    struct MotionTrack {
        glm::mat4 model{1.0f};
        uint64_t frame = 0;
        uint32_t bonesStep = 0;
        std::vector<glm::mat4> bones;
    } motion;

    // Mega bone SSBO offset - base bone index for this instance (set per-frame in prepareRender)
    uint32_t megaBoneOffset = 0;

    /// Ground cover drawn from its chunk's static store (registerDetailChunk):
    /// the chunk's handle, 0 while it is drawn one instance at a time, and
    /// the slot of its entry in that store.
    uint32_t clutterChunk = 0;
    uint32_t clutterSlot = 0;

    void updateModelMatrix();
};

// M2 material UBO - matches M2Material in m2.frag.glsl (set 1, binding 2)
struct M2MaterialUBO {
    int32_t hasTexture;
    int32_t alphaTest;
    // unused1 was the black colour key's threshold. The client draws a batch
    // by its blend mode and never keys by colour; the slot stays so the
    // layout matches m2.frag.glsl.
    int32_t combiners;   // stage modes and count (m2PackCombinerModes)
    float unused1;
    int32_t unlit;
    int32_t blendMode;
    float fadeAlpha;
    // Was interiorDarken, a darkening of every M2 while the camera was in a
    // WMO, always 0: the client has none. Interior doodads are lit by their
    // own colour instead (M2Instance::interiorLit).
    float unused4;
    float specularIntensity;
    float emissiveBoost;
    // The batch's authored colour, from the M2's colour track, with any
    // flicker already folded in. Three scalars rather than a vec3 so the
    // std140 rules stay trivial.
    float tintR;
    float tintG;
    float tintB;
    int32_t unused3;   // was a WoWee-only light-beam softening; kept for the layout
    /// A flame card. Fades out over the top of its own model, so the card's
    /// upper edge is not where the fire stops.
    int32_t unused2;   // was a WoWee-only fire-card fade; kept for the layout
    /// Material flag 0x2: the client draws the batch without fog.
    int32_t unfogged;
};

// M2 params UBO - matches M2Params in m2.vert.glsl (set 1, binding 1)
struct M2ParamsUBO {
    float uvOffsetX;
    float uvOffsetY;
    int32_t texCoordSet;
    int32_t useBones;
};

/**
 * M2 Model Renderer (Vulkan)
 *
 * Handles rendering of M2 models (doodads like trees, rocks, bushes)
 */
class M2Renderer {
public:
    M2Renderer();
    ~M2Renderer();

    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                    pipeline::AssetManager* assets);
    /// Build the pipelines for an off-screen pass instead of the scene's,
    /// before initialize(): a UI model frame's own view, with room for what one shows (the
    /// world's is some hundred megabytes).
    void setRenderPassOverride(VkRenderPass pass, VkSampleCountFlagBits samples) {
        renderPassOverride_ = pass;
        samplesOverride_ = samples;
        boneCapacity_ = 4096;
        instanceCapacity_ = 4096;
        particleCapacity_ = 16384;
    }
    /// Drawn into a picture with nothing behind it (PipelineBuilder::overNothing); before
    /// initialize().
    void setOverNothing(bool on) { overNothing_ = on; }
    /** Configure this renderer for camera-centered sky M2s before initialize(). */
    void setSkyMode(bool enabled) { skyMode_ = enabled; }
    void shutdown();

    [[nodiscard]] bool hasModel(uint32_t modelId) const;
    /// One texture file swapped for another wherever a model loads it: its
    /// name, case aside, replaced and its folder kept. Empty names undo it.
    /// violenceLevel sets it for the blood spurt.
    static void setTextureSubstitution(std::string fileName, std::string replacement);
    /// A loaded model's vertex radius (the M2 header's +0xb8), 0 without one.
    [[nodiscard]] float getModelVertexRadius(uint32_t modelId) const;
    bool loadModel(const pipeline::M2Model& model, uint32_t modelId);
    /// The same, taking the parse over: its animation, emitter, track and
    /// collision data are moved into the loaded model instead of copied, and
    /// what is left of it (vertices, indices, texture names) is freed on
    /// return, whether the load succeeded or not.
    bool loadModel(pipeline::M2Model&& model, uint32_t modelId);
    /** Force-remove a model and all its GPU resources. Caller must ensure no instances reference it. */
    void unloadModel(uint32_t modelId);
    /** Mark a loaded model as a spell effect (full-brightness particles, no collision). */
    void markModelAsSpellEffect(uint32_t modelId);

    /// Instances of the same model at the same spot are treated as one placement,
    /// which is right for the static world and wrong for anything whose position
    /// arrives later from a parent. Pass allowPositionDedup=false for a child
    /// instance created at a placeholder position - see the note in
    /// setInstanceTransform on why the placeholder key outlives the placement.
    uint32_t createInstance(uint32_t modelId, const glm::vec3& position,
                            const glm::vec3& rotation = glm::vec3(0.0f),
                            float scale = 1.0f,
                            bool allowPositionDedup = true);
    uint32_t createInstanceWithMatrix(uint32_t modelId, const glm::mat4& modelMatrix,
                                       const glm::vec3& position);

    void update(float deltaTime, const glm::vec3& cameraPos, const glm::mat4& viewProjection);

    /**
     * Render all visible instances (Vulkan)
     */
    /** Pre-allocate GPU resources (bone SSBOs, descriptors) on main thread before parallel render. */
    void prepareRender(uint32_t frameIndex);
    /// Lets another renderer draw its own blended models among this one's.
    /// The client sorts every model of the scene by its distance and draws the
    /// blended ones far to near, units and doodads together; here the units
    /// are another renderer's, so its next one is offered before each doodad
    /// it stands behind. peek gives the squared distance of the next one, or
    /// false when none is left; draw draws it.
    struct BlendedInterleave {
        std::function<bool(float&)> peek;
        std::function<void()> draw;
    };
    /// Both halves on one buffer, one after the other.
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                const BlendedInterleave* interleave = nullptr);
    /// The opaque half: culls and sorts what is visible, and draws what is
    /// drawn with depth written - into the ray traced lighting's G-buffer
    /// pass when gbuffer, with the pipelines built for it.
    void renderOpaque(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                      bool gbuffer = false);
    /// The blended half, far to near, of what renderOpaque found: right after
    /// it on the same buffer, or later on another (the ray traced lighting
    /// draws it after the trace). Binds all it needs.
    void renderBlended(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                       const BlendedInterleave* interleave = nullptr);
    /// A GPU timestamp index (VkContext::gpuReserveMarks) the next
    /// renderOpaque() writes at its end, so the frame profiler can tell the
    /// two halves apart. Used once and forgotten; set before the recording
    /// thread starts.
    void setGpuOpaqueMark(uint32_t index) { gpuOpaqueMark_ = index; }


    /// Where loaded models register their geometry for the ray traced
    /// lighting. Static doodads only - animated models would cast their
    /// bind pose. Not given to the sky's renderer.
    /// Debug Glow: how much of a glow card's pulse (rt_glow_pulse.hpp) and of
    /// a fire's flicker (rt_lights::fireLight) the traced light keeps, 1 as
    /// it is.
    void setRtPulseStrengths(float glowPulse, float fireFlicker, float modelFlicker, float glowAnimation) {
        rtGlowPulseStrength_ = glowPulse;
        rtFireFlickerStrength_ = fireFlicker;
        rtModelFlickerStrength_ = modelFlicker;
        rtGlowAnimationStrength_ = glowAnimation;
    }
    void setRtScene(RtScene* scene) { rtScene_ = scene; }
    /// This frame's client M2 point lights (m2_vertex_lights.hpp), outside
    /// the ray traced lighting (`on`); under it the trace lights the models
    /// and none are gathered. Every model just stepped, and what `others`
    /// adds (the units'). Called once the frame's poses are done, before
    /// anything is drawn.
    void gatherVertexLights(bool on, const std::function<void(m2_vertex_lights::Grid&)>& others);
    [[nodiscard]] const m2_vertex_lights::Grid& vertexLightGrid() const { return vertexLightGrid_; }
    /// Bring the scene's instances in line with this renderer's, once a frame
    /// while the lighting is on. An instance that moves - a transport, a
    /// doodad on one - goes over to the scene's dynamic instances.
    void syncRtScene();
    /// The ray tracing switched on: every loaded model registered again, its
    /// vertices read back from its GPU buffers (the model's own are not
    /// kept); off: every one let go of (RtScene keeps none).
    void onRtActive(bool on);
    /// The point lights the instances' models carry (torches, braziers,
    /// lamps, spell effects), placed for this frame, within `range` of `eye`.
    /// Walks the instances syncRtScene found to carry lights, so it follows
    /// that call.
    /// The particle emitters' lights are those the last prepareM2Particles
    /// gathered. None of it depends on the hour.
    void collectRtLights(const glm::vec3& eye, float range, std::vector<rt_lights::PointLight>& out) const;
    /// What a doodad's lights came to in the last collectRtLights made with
    /// notes on (the MCP server's rt_lights `sources`): why it gives fewer.
    struct RtSourceNote {
        glm::vec3 position{0.0f};
        uint16_t modelLights = 0;  ///< the M2 lights its model carries
        uint16_t lightsOff = 0;    ///< of those, off by their own tracks now
        uint16_t flamePaths = 0;   ///< emitter paths its light was split along
        uint16_t partsSummed = 0;  ///< parts added to one in the same place
        bool notShown = false;     ///< no flames or glow shown: no light (emission)
        bool noEmitterOn = false;  ///< emitters, none on: the light where the model gives it
        int32_t animId = -1;       ///< the sequence it plays (its animation id), as collected
        float animMs = 0.0f;       ///< and how far into it
    };
    /// On: the next collectRtLights keeps a note per source (cleared first).
    void setRtSourceNotes(bool on) const {
        rtNotesOn_ = on;
        if (on) {
            rtNoteList_.clear();
            rtNotesListed_ = false;
        }
    }
    /// By source group; made from the collection's list when first asked.
    [[nodiscard]] const std::unordered_map<uint32_t, RtSourceNote>& rtSourceNotes() const {
        if (!rtNotesListed_) {
            rtNotes_.clear();
            for (const auto& [group, note] : rtNoteList_) rtNotes_[group] = note;
            rtNotesListed_ = true;
        }
        return rtNotes_;
    }
    /// WOWEE_RT_LIGHT_DIAG: the doodads within `radius` of `eye` and what
    /// each gives of light - its M2 lights, a fire's or a lamp's, its glow
    /// patches, its emitters - logged.
    void logRtLightDiag(const glm::vec3& eye, float radius) const;
    /// How many pieces of animated models the last sync placed.
    [[nodiscard]] uint32_t rtAnimatedPieces() const { return rtAnimatedPieces_; }
    void setForceNoCull(bool v) { forceNoCull_ = v; }

    /**
     * Initialize shadow pipeline (Phase 7)
     */
    [[nodiscard]] bool initializeShadow(VkRenderPass shadowRenderPass);
    [[nodiscard]] bool hasShadowPipeline() const { return shadowPipeline_ != VK_NULL_HANDLE; }

    /**
     * Once a frame, before the first renderShadow: hands back this frame
     * slot's foliage texture sets and starts its instance buffer from the
     * top. renderShadow is called once per shadow cascade after it, and each
     * call appends - its draws are read when the GPU runs them, after every
     * cascade has been recorded.
     */
    void beginShadowFrame(uint32_t frameIndex);

    /**
     * Render depth-only pass for shadow casting: one cascade, culled to its
     * footprint (shadowRadius is its half-extent with a margin).
     */
    void renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                      const glm::vec3& shadowCenter = glm::vec3(0), float shadowRadius = 1e9f);

    /**
     * Render M2 particle emitters (point sprites)
     */
    void renderM2Particles(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);
    /// Fills this frame's particle buffer and runs, far instance to near.
    /// render() calls it ahead of its blended pass, which draws each
    /// doodad's particles before the doodad's blended batches.
    void prepareM2Particles();
    /// Draws the prepared runs from the cursor on that are farther than
    /// behindDistSq or belong to instance ownerIndex; false if none were.
    bool drawM2ParticleRuns(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                            float behindDistSq, uint32_t ownerIndex);

    /// The client's ribbons, each emitter's strip oldest edge first.
    void renderClientRibbons(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);
    /// The doodads' part of the motion pass (MotionVectorPass), only while a
    /// temporal upscaler is on: every opaque instance drawn this frame that
    /// moved or was posed anew since the previous frame, again with both
    /// frames' transform and bones; then the particles' share of the
    /// reactive mask. Main thread, after the scene is recorded.
    void recordMotion(const MotionDrawContext& ctx);
    /// What recordMotion keeps, dropped at shutdown.
    void releaseMotion();
    /// What it remembers of the frames, dropped while no upscaler wants it.
    void forgetMotion();

    /// A strip built outside the M2s and drawn with the ribbons' state: a
    /// spell's chain effects and weapon swing trails.
    struct ClientStrip {
        std::vector<client_ribbon::Vertex> vertices;  ///< a triangle strip
        std::string texturePath;                       ///< empty: untextured
        client_ribbon::MaterialState material;
    };
    /// This frame's strips, drawn after the ribbons in the order given.
    void setClientStrips(std::vector<ClientStrip> strips);

    void setInstancePosition(uint32_t instanceId, const glm::vec3& position);
    /// WOWEE_M2_CENSUS: what a model is actually drawn at, said once each.
    void censusInstance(const M2Instance& instance);

    void setInstanceTransform(uint32_t instanceId, const glm::mat4& transform);
    /// Drawn moved by `delta` (world space) on top of its transform - a ship's
    /// ride on the waves (Renderer::updateWaveRide) - and nothing else: its
    /// collision and queries stay where the transform puts it. Identity, or
    /// clearInstanceVisualDelta, for none.
    void setInstanceVisualDelta(uint32_t instanceId, const glm::mat4& delta);
    void clearInstanceVisualDelta(uint32_t instanceId);
    [[nodiscard]] std::optional<glm::mat4> getInstanceModelMatrix(uint32_t instanceId) const;
    void setInstanceAnimationFrozen(uint32_t instanceId, bool frozen);
    /// Hold the current sequence at `fraction` (0..1) of its length instead of
    /// running it on: a LightSkybox model with flag 0x1, whose animation is the
    /// time of day.
    void setInstanceAnimationFraction(uint32_t instanceId, float fraction);
    /// Play from the first frame, with bones to match.
    ///
    /// New instances start at a random point so placed doodads don't animate
    /// in lockstep, and take their first bones from a sibling that is already
    /// mid-animation. A spell cast has to start at its beginning instead.
    void restartInstanceAnimation(uint32_t instanceId);
    /// Play an animation once and stay on its last frame.
    ///
    /// skipToEnd puts the model there immediately, which is what a door that
    /// was already open when it came into view wants - the swing belongs to
    /// the moment it opens, not to the moment it is first seen.
    void setInstanceAnimationHeld(uint32_t instanceId, uint32_t animationId,
                                  bool skipToEnd);

    /// The game object highlight (M2Instance::highlight). 0 clears it.
    void setInstanceHighlight(uint32_t instanceId, float amount);
    /// See M2Instance::fade.
    void setInstanceFade(uint32_t instanceId, float alpha);
    /// See M2Instance::skyOrder.
    void setInstanceSkyOrder(uint32_t instanceId, uint32_t order);
    /// Light an instance as a WMO interior doodad; see M2Instance::interiorLit.
    /// Ground cover's colour (rgb, a = 0 in the baked shadow) and the terrain's
    /// normal under it, as the client places it.
    void setInstanceDetailShade(uint32_t instanceId, const glm::vec4& color, const glm::vec3& normal);
    void setInstanceInteriorLight(uint32_t instanceId, const glm::vec3& ambient,
                                  const glm::vec3& direct);
    /// Take the light off whatever has it, whichever instance that was.
    void clearInstanceHighlights();
    /// Set the animation sequence by animation ID (e.g. anim::OPEN, anim::CLOSE).
    /// Finds the first sequence with matching ID. Unfreezes the instance and resets time.
    void setInstanceAnimation(uint32_t instanceId, uint32_t animationId, bool loop = true);
    /// Play an animation once and then loop `thenAnimationId` (by id, as the
    /// model shows it) rather than going back to the idle sequence.
    void setInstanceAnimationThen(uint32_t instanceId, uint32_t animationId, uint32_t thenAnimationId);
    /// Check if a model instance has a specific animation ID in its sequence table.
    [[nodiscard]] bool hasAnimation(uint32_t instanceId, uint32_t animationId) const;
    /// The AnimationData id of the sequence the instance plays now.
    [[nodiscard]] std::optional<uint32_t> currentAnimationId(uint32_t instanceId) const;
    /// Whether the animation's sequence has flag 0x1, which the client plays
    /// once and holds at its end rather than round again.
    [[nodiscard]] bool sequencePlaysOnce(uint32_t instanceId, uint32_t animationId) const;
    /// The animation the model plays for one it is told to:
    /// its own, else the one along AnimationData's Fallbacks that stands in
    /// - which setInstanceAnimation then plays forward, backwards or held.
    /// The id as asked where the model has none of them.
    [[nodiscard]] uint32_t shownAnimationId(uint32_t instanceId, uint32_t animationId) const;
    [[nodiscard]] float getInstanceAnimDuration(uint32_t instanceId) const;
    /// Where an instance's current sequence has got to: its time and length
    /// (ms) and its speed, what the client reads of one.
    struct AnimPlayback { float timeMs = 0.0f; float durationMs = 0.0f; float speed = 0.0f; uint32_t sequenceId = 0; };
    [[nodiscard]] std::optional<AnimPlayback> getInstanceAnimPlayback(uint32_t instanceId) const;
    /// Moves the current sequence to timeMs, within its length: one started
    /// part-way.
    void setInstanceAnimTime(uint32_t instanceId, float timeMs);
    /// World-space visual bounding sphere of an instance (center + radius),
    /// used for cursor picking and selection circles. Returns false for an
    /// unknown instance or a degenerate (zero-radius) model.
    bool getInstanceBounds(uint32_t instanceId, glm::vec3& outCenter, float& outRadius) const;
    /// Whether an instance's model draws no triangles at all - the invisible
    /// trap, or a model reduced to its particles. Nothing of it can be under
    /// the pointer. False for an unknown instance.
    [[nodiscard]] bool instanceDrawsNothing(uint32_t instanceId) const;
    /// The pointer's pick of a game object's model in one look-up: Nothing
    /// where instanceDrawsNothing, else Found with getInstanceBounds' sphere
    /// where that has one, else None.
    [[nodiscard]] pointer_pick::PickBounds instancePickBounds(uint32_t instanceId, glm::vec3& outCenter, float& outRadius) const;
    /// An instance's position and scale, and its model's height - the header's
    /// vertex box, as a game object keeps it.
    bool getInstanceHeight(uint32_t instanceId, glm::vec3& outPosition, float& outScale,
                           float& outModelHeight) const;

    /// The floor one named instance offers under a point, ignoring every other.
    ///
    /// Asked of a lift car, this is "is its deck under your feet" - which a box
    /// around the car cannot answer, because an axis-aligned box covers the
    /// doorway and the ground just outside it.
    std::optional<float> getInstanceFloorHeight(uint32_t instanceId,
                                                float glX, float glY, float glZ) const;
    /// An instance's model's header box (+0xbc), in the model's own frame.
    bool getInstanceCollisionBox(uint32_t instanceId, glm::vec3& outMin, glm::vec3& outMax) const;

    /// The id of an instance's only animation, where it has exactly one.
    ///
    /// A door with no OPEN or CLOSE sequence of its own carries one animation
    /// and that animation is the opening. Undercity's lift doors are the case:
    /// one bone, one sequence, id 0, 3333ms.
    [[nodiscard]] std::optional<uint32_t> soleSequenceId(uint32_t instanceId) const;
    /// An instance's box in its model's own frame: the model's bounds (the M2
    /// header's), or the bounds of the sequence it is playing.
    [[nodiscard]] std::optional<std::pair<glm::vec3, glm::vec3>> localBounds(uint32_t instanceId,
                                                                           bool playingSequence) const;
    /// The world frame of an instance's attachment point: its bone as posed
    /// now, offset to the point. False where the model has none.
    bool getAttachmentTransform(uint32_t instanceId, uint32_t attachmentId, glm::mat4& out) const;
    /// True while the instance is still live in the renderer. Owners that cache
    /// instance IDs (game objects, transports) use this to notice an instance
    /// that was dropped underneath them - e.g. by a renderer-wide clear - and
    /// respawn it instead of silently addressing a dead handle forever.
    [[nodiscard]] bool hasInstance(uint32_t instanceId) const {
        return instanceIndexById.find(instanceId) != instanceIndexById.end();
    }
    void removeInstance(uint32_t instanceId);
    /// The model name of the doodad a traced light's group names
    /// (rt_lights::m2SourceGroup), empty for none.
    [[nodiscard]] std::string rtSourceModelName(uint32_t group) const;

    /// Give an instance's model events an owner, whose callback they go to:
    /// a game object's, with its display id, a spell
    /// effect's, with 1 when it is on the active player, or a map doodad's,
    /// with 0.
    void setInstanceEventOwner(uint32_t instanceId, m2_event::Owner owner, uint32_t ownerArg);
    /// A building's room doodad whose rooms are not seen (WMORenderer::
    /// updateRoomDoodads): not drawn in the view. Shadows and the traced
    /// scene keep it, as every opaque thing casts its shadow.
    void setInstanceRoomHidden(uint32_t instanceId, bool hidden);
    /// The instance's cull sphere; false for an unknown one.
    bool instanceCullSphere(uint32_t instanceId, glm::vec3& center, float& radius) const;
    /// An event an owned instance's animation passed, where it is in the world:
    /// its position on its bone.
    struct FiredEvent {
        uint32_t instanceId = 0;
        m2_event::Owner owner = m2_event::Owner::None;
        uint32_t ownerArg = 0;
        uint32_t id = 0;
        uint32_t data = 0;
        glm::vec3 position{0.0f};
    };
    /// The events update() fired since this was last asked, in order.
    std::vector<FiredEvent> takeFiredEvents();
    /// Where an instance is in the world, if it is still there.
    std::optional<glm::vec3> getInstancePosition(uint32_t instanceId) const;

    /// A model drawn for its particles alone: no geometry, no shadow, no
    /// collision, and no animation of its own. A creature's particle effects
    /// are drawn through one, posed from the creature each frame.
    void setModelParticlesOnly(uint32_t modelId);
    /// Pose an instance of a particles-only model from outside: its world
    /// matrix, its bones, and the sequence and times its tracks sample at.
    /// The particles of the instances posed from units (particle twins),
    /// stepped once their poses are this frame's: Renderer::update calls it
    /// after the units are animated and the twins posed, so an emitter on a
    /// running unit's hand emits from the hand as it is drawn this frame.
    void stepPosedParticles(float deltaTime);
    void setInstanceExternalPose(uint32_t instanceId, const glm::mat4& model,
                                 const std::vector<glm::mat4>& bones, int sequenceIndex,
                                 float animTimeMs, float globalTimeMs);
    /// A display's ParticleColor record for this instance; see
    /// M2Instance::particleColors.
    void setInstanceParticleColors(uint32_t instanceId, const std::array<glm::vec3, 9>& colors);
    void removeInstances(const std::vector<uint32_t>& instanceIds);
    /// One terrain chunk's ground cover, just placed: its instances' static
    /// data (model matrix, colour, normal, flags) goes once into a persistent
    /// buffer, and each frame the chunk is tested as a whole and drawn from
    /// there. Whatever animates its texture or colour, or has blended
    /// layers, stays drawn an instance at a time. Removing any of its
    /// instances takes the chunk back to that.
    void registerDetailChunk(const std::vector<uint32_t>& instanceIds);
    /// Mark an instance as a server game object, which the doodad size-class
    /// distances do not hold.
    void setInstanceIsGameObject(uint32_t instanceId, bool isGameObject, uint8_t type = 0xFF);
    /// The instance gives no light of its own to the traced lighting
    /// (M2Instance::givesNoLight).
    void setInstanceGivesNoLight(uint32_t instanceId);
    /// Mark a terrain doodad placed with MDDF flag 0x1, which the client does
    /// not cull or fade by its distance.
    void setInstanceNoDistanceCull(uint32_t instanceId, bool noDistanceCull);
    /// What a game object's floor search finds: from `feet`, starting at
    /// `startZ`.
    using FloorQuery =
        std::function<pipeline::wmo_doodad_light::ObjectFloorState(const glm::vec3& feet, float startZ)>;
    /// Whether a point is in a WMO group drawn in the camera's interior pass.
    using InteriorPassQuery = std::function<bool(const glm::vec3&)>;
    /// Lights every game object as the client lights a world object: on an
    /// interior floor by that floor's light, toward the zone's on a transition
    /// face, and by the zone's light elsewhere, its ambient easing from the
    /// zone's into the floor's and its direct light halved in the terrain's
    /// baked shadow. Marks every instance in a group of the camera's interior
    /// pass (`inInteriorPass`, which changes with `passGeneration`) for the
    /// camera's fog colour. `zoneAmbient`, `zoneDirect`: the zone's light now;
    /// `seconds` the frame's time. `floorGeneration` changes whenever the
    /// buildings do (WMORenderer::instanceGeneration); every object is then
    /// asked for its floor again, a few a frame.
    void refreshGameObjectLights(const FloorQuery& floorAt, const InteriorPassQuery& inInteriorPass,
                                 uint64_t passGeneration, const glm::vec3& zoneAmbient,
                                 const glm::vec3& zoneDirect, float seconds, uint64_t floorGeneration = 0,
                                 float frameAmbientScale = 1.0f, float frameDirectScale = 1.0f);
    void setSkipCollision(uint32_t instanceId, bool skip);
    void clear();
    /** Drop all instances but keep models in GPU memory. Cheap path for the
     *  editor's rebuild loop where the same model is re-instanced repeatedly. */
    void clearInstances();
    /// The lists this frame's draw made (visible instances, particle runs),
    /// dropped when what they point at goes before the frame's end.
    void forgetFrameDraws();
    void cleanupUnusedModels();
    /// The idle texture trim (user 2026-12-05): drops at most a few cached
    /// textures that nothing points at, that were last asked for five or more
    /// minutes ago and that every load so far got from a worker - so a model
    /// that comes back reads them on a worker again, never on the main thread.
    /// The caller decides when it may run (not in combat, not while loading,
    /// not right after a map change). Destroyed after the frame fences.
    void trimIdleTextures();
    /// Keep a model resident even while it has no instances. Game object models
    /// are a small, bounded set (one per display ID actually encountered) that
    /// goes instance-free every time the player leaves an area and comes back -
    /// exactly the reap/reload churn seen in the field. Pinning them keeps that
    /// cycle out of the picture entirely; ambient doodads still get reaped.
    void setModelPinned(uint32_t modelId, bool pinned);
    /** Return and clear the model IDs evicted by cleanupUnusedModels() since the
     *  last call. Lets callers that track uploaded models drop stale entries. */
    std::vector<uint32_t> drainReapedModelIds();
    /// Asked of a model that nothing has drawn for a while: whether it may be thrown out
    /// (model_claims.hpp). From the thread cleanupUnusedModels runs on.
    void setModelLetGo(std::function<bool(uint32_t)> letGo) { modelLetGo_ = std::move(letGo); }

    bool checkCollision(const glm::vec3& from, const glm::vec3& to,
                        glm::vec3& adjustedPos, float playerRadius = 0.5f) const;
    std::optional<float> getFloorHeight(float glX, float glY, float glZ, float* outNormalZ = nullptr) const;
    /// getFloorHeight for many points in one area, the weather's ground
    /// cells: the ids of the instances whose collision could hold a floor
    /// anywhere in the box, gathered once, then each point asked of those
    /// alone (getFloorHeightAmong). The same answer as getFloorHeight, which
    /// gathers a 64-yard grid cell's doodads - a thousand or more in a town -
    /// for every point, as long as nothing has since moved into the box: an
    /// id removed meanwhile is passed over, one added is not seen.
    void gatherFloorCandidates(const glm::vec3& boxMin, const glm::vec3& boxMax,
                               std::vector<uint32_t>& outIds) const;
    std::optional<float> getFloorHeightAmong(const std::vector<uint32_t>& ids, float glX, float glY,
                                             float glZ) const;
    /// The triangles a blob shadow is laid on from the doodads in a world box:
    /// their collision meshes' triangles that reach it and face up, appended as
    /// world-space corners, three to a triangle.
    void gatherBlobShadowGround(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                std::vector<glm::vec3>& out) const;
    /// The same doodads' collision triangles that reach the box, whichever way
    /// they face unless `facingUpOnly`; with `includeGameObjects` the game
    /// objects' models with collision too.
    void gatherCollisionTriangles(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                  std::vector<glm::vec3>& out, bool facingUpOnly = false,
                                  bool includeGameObjects = false) const;
    /// How far along the ray the first opaque triangle a doodad draws is, no
    /// farther than `maxDistance`: what hides an object from the pointer (trace
    /// flag 0x4 with 0x1000000). The map's doodads the frame draws at that
    /// distance from the eye, which is where the ray starts; no game object's
    /// model, no ground cover.
    [[nodiscard]] std::optional<float> rayHitDrawnDoodad(const glm::vec3& origin, const glm::vec3& direction,
                                                         float maxDistance) const;
    /// The same of one instance, by a mesh of its model as it is posed and placed; shown or not
    /// is for the caller to know.
    [[nodiscard]] std::optional<float> rayHitInstance(uint32_t instanceId, const pointer_pick::DoodadMesh& mesh,
                                                      const glm::vec3& origin, const glm::vec3& direction,
                                                      float maxDistance) const;
    /// WOWEE_CAMCOL_DIAG: every doodad whose box the segment crosses, as
    /// "tEnter:name/collision/gameObject/skip".
    [[nodiscard]] std::string describeRay(const glm::vec3& origin, const glm::vec3& direction, float maxDistance) const;
    /// The doodads' and game objects' faces for the movement sweep: each
    /// bounding triangle of an instance whose box meets the query's, with the
    /// file's normal for it (collision_facets.hpp). `ghost`: asked by a
    /// player's ghost.
    void gatherCollisionFacets(const glm::vec3& boxMin, const glm::vec3& boxMax,
                               std::vector<collision::Facet>& out, bool ghost) const;

    /// An instance's model name, for the collision port's debug line.
    [[nodiscard]] std::string debugInstanceName(uint32_t instanceId) const;
    [[nodiscard]] float raycastBoundingBoxes(const glm::vec3& origin, const glm::vec3& direction, float maxDistance) const;
    void setCollisionFocus(const glm::vec3& worldPos, float radius);

    void resetQueryStats();
    [[nodiscard]] double getQueryTimeMs() const { return queryTimeMs; }
    [[nodiscard]] uint32_t getQueryCallCount() const { return queryCallCount; }

    void recreatePipelines();

    /// Build the nine main-pass pipelines. Called by initialize() and again by
    /// recreatePipelines() after a device loss, which is the reason it exists:
    /// the two used to be separate copies of the same 190 lines.
    bool buildMainPassPipelines(VkDescriptorSetLayout perFrameLayout);

    // Stats
    [[nodiscard]] bool isInitialized() const { return initialized_; }
    [[nodiscard]] uint32_t getModelCount() const { return static_cast<uint32_t>(models.size()); }
    /// What the doodads hold, for /mem: the models' geometry on the GPU and
    /// their animation, particle and collision data kept on the CPU, the
    /// instances, and the texture cache.
    void memoryReport(std::vector<MemoryEntry>& out) const;
    [[nodiscard]] uint32_t getInstanceCount() const { return static_cast<uint32_t>(instances.size()); }
    [[nodiscard]] uint32_t getTotalTriangleCount() const;
    [[nodiscard]] uint32_t getDrawCallCount() const { return lastDrawCallCount; }

    /**
     * Append the 2D footprints of placed props touching the given window,
     * for the grass generator's clearings. Ground detail is skipped - it is
     * the clutter itself - and the footprint radius is capped so a tree
     * clears the ground at its trunk, not under its whole crown.
     */
    void collectGrassClearings(float minX, float minY, float maxX, float maxY,
                               std::vector<pipeline::GrassClearingSource>& out) const;

    // Lighting/fog/shadow are now in per-frame UBO; these are no-ops for API compat
    void setFog(const glm::vec3& /*color*/, float /*start*/, float /*end*/) {}
    void setLighting(const float /*lightDirIn*/[3], const float /*lightColorIn*/[3],
                     const float /*ambientColorIn*/[3]) {}
    void setShadowMap(uint32_t /*depthTex*/, const glm::mat4& /*lightSpace*/) {}
    void clearShadowMap() {}

    /// How far the furthest doodad drawn this frame was. See
    /// Renderer::logViewDistanceDiag.
    [[nodiscard]] float getFurthestDrawnDistance() const { return std::sqrt(furthestDrawnSq_); }
    /// How many particles to emit, as a fraction of what a model asks for -
    /// the game's Particle Density.
    ///
    /// Applied to the authored rate before the floor that holds flames
    /// together, so turning it down thins smoke, dust and spell effects while
    /// a candle keeps enough particles alive to still read as a flame. See the
    /// note in m2_renderer_particles.cpp: below that floor a fire does not get
    /// smaller, it disappears.
    void setParticleDensity(float density) {
        particleDensity_ = std::clamp(density, 0.05f, 1.0f);
    }
    [[nodiscard]] float particleDensity() const { return particleDensity_; }
    /// Ray Tracing, "Point lights per particle light" (1..10): how many lights
    /// one emitter's glow is split into along its particles' mean path
    /// (rt_particle_lights.hpp).
    void setParticleLightsPerEmitter(int n) {
        particleLightsPerEmitter_ = std::clamp(n, rt_lights::kMinParticleLights, rt_lights::kMaxParticleLights);
    }

    void setSuppressBakedStars(bool suppress) { suppressBakedStars_ = suppress; }

    /// Drop the ground clutter from this pass, for the ablation's clutter
    /// phase. Clutter is drawn by the thousand and shares this renderer with
    /// the world's doodads, so switching the whole pass off says what the two
    /// cost together and nothing about which of them it was.
    void setSkipGroundDetail(bool skip) { skipGroundDetail_ = skip; }

    /// Hold the doodads to this many yards, on top of whatever the density
    /// rule and the instance's own size allow. Zero lifts it.
    ///
    /// The ablation's far-doodad phase: these models have no LOD skins, so a
    /// tree a thousand yards off is drawn with every triangle it has to cover
    /// a few pixels. Whether that is where the time goes is a question about
    /// distance alone, and switching the whole pass off cannot answer it.
    void setDoodadDistanceCap(float yards) { doodadDistanceCapYards_ = yards; }

    /// The doodad view distance with that cap applied.
    float cappedViewDistance() const {
        return doodadDistanceCapYards_ > 0.0f
                   ? std::min(viewDistanceAbsolute_, doodadDistanceCapYards_)
                   : viewDistanceAbsolute_;
    }
    /// How far one instance is drawn, squared: a doodad by its size class, the
    /// ground cover by its own radius, a game object to the view distance; none
    /// past it.
    float instanceMaxDistSq(const M2Instance& inst) const;
    /// The instance's distance fade at that distance squared: a doodad's class
    /// band, the ground cover's last 15%, none for a game object.
    float instanceDistanceFade(const M2Instance& inst, float distSq) const;
    /// Whether the instance is drawn blended this frame, all of it, in the
    /// transparent pass: fading in or out (M2Instance::fade), or inside its
    /// distance fade band, as the client sends a model whose alpha is under
    /// 1 to its transparent list and blends its opaque and alpha
    /// key batches. Ground
    /// cover keeps the dither: its band holds hundreds of tufts at once.
    [[nodiscard]] bool drawnFaded(const M2Instance& inst, float distSq) const;
    /// The view distance, a ceiling on every instance: the terrain and the
    /// WMOs stop there, so a doodad past it would stand on nothing.
    void setViewDistance(float distance) {
        viewDistanceAbsolute_ = std::clamp(distance, 183.33333f, 1583.3334f);
    }

    /// How far the ground cover is drawn - the game's Ground Clutter Radius.
    ///
    /// Its own distance rather than a share of the doodad one: grass stops
    /// between 70 and 140 yards in the client while doodads run to
    /// the horizon, and the setting names those yards outright.
    void setGroundDetailDistance(float yards) {
        groundDetailMaxDistance_ = std::clamp(yards, 0.0f, 500.0f);
    }
    [[nodiscard]] float groundDetailDistance() const { return groundDetailMaxDistance_; }

    /// The game's Environment Detail: it scales the distances of the middle
    /// three doodad size classes.
    void setEnvironmentDetail(float detail) {
        // The client's own range.
        environmentDetail_ = std::clamp(detail, 0.5f, 1.5f);
    }
    [[nodiscard]] float environmentDetail() const { return environmentDetail_; }

    [[nodiscard]] std::vector<glm::vec3> getWaterVegetationPositions(const glm::vec3& camPos, float maxDist) const;

    // Pre-decoded BLP cache: set by terrain manager before calling loadModel()
    // so loadTexture() can skip the expensive assetManager->loadTexture() call.
    void setPredecodedBLPCache(std::unordered_map<std::string, pipeline::BLPImage>* cache) { predecodedBLPCache_ = cache; }

private:
    bool initialized_ = false;
    pipeline::AssetManager* assetManager = nullptr;

    // Vulkan context
    VkContext* vkCtx_ = nullptr;
    uint32_t gpuOpaqueMark_ = UINT32_MAX;

    // Vulkan pipelines (one per blend mode)
    VkPipeline opaquePipeline_ = VK_NULL_HANDLE;       // blend mode 0
    /// Cutout: leaves, ground clutter, anything the fragment shader alpha-tests.
    /// Blend disabled with alpha-to-coverage on, which is what turns the
    /// shader's sharpened alpha into per-sample coverage.
    VkPipeline cutoutPipeline_ = VK_NULL_HANDLE;
    /// The ablation's clutter phase; see setSkipGroundDetail.
    bool skipGroundDetail_ = false;
    /// The ablation's far-doodad phase; see setDoodadDistanceCap.
    float doodadDistanceCapYards_ = 0.0f;
    /// Said once: a foliage batch reached the shadow pass with no texture.
    bool warnedShadowNoTexture_ = false;
    /// Foliage casters drawn into the shadow map last frame, for spotting a
    /// caster count that swings while nothing is moving.
    uint32_t lastFoliageCasters_ = 0;
    /// This frame's casters so far, solid and foliage, across its cascades;
    /// beginShadowFrame compares them with the frame before.
    uint32_t shadowCastersThisFrame_[2] = {0, 0};
    VkPipeline alphaTestPipeline_ = VK_NULL_HANDLE;     // blend mode 1
    VkPipeline alphaPipeline_ = VK_NULL_HANDLE;         // blend mode 2
    /// An opaque or alpha key layer of an instance drawn faded (drawnFaded):
    /// the opaque pass's alpha-to-coverage, blended by the fade as a blend
    /// constant (m2_fade_blend.hpp).
    VkPipeline fadedKeyPipeline_ = VK_NULL_HANDLE;
    VkPipeline additivePipeline_ = VK_NULL_HANDLE;      // blend mode 4 (Add)
    // The rest of the 3.3.5a client's M2 blends: 3 NoAlphaAdd, 5 Mod, 6 Mod2x.
    // 7 is drawn as plain alpha.
    VkPipeline noAlphaAddPipeline_ = VK_NULL_HANDLE;    // blend mode 3
    VkPipeline modPipeline_ = VK_NULL_HANDLE;           // blend mode 5
    VkPipeline mod2xPipeline_ = VK_NULL_HANDLE;         // blend mode 6
    // Variants of each blend pipeline for an M2 material's flags; see
    // buildMainPassPipelines. Index bits: cull back faces, no depth test, no
    // depth write.
    static constexpr uint32_t kVariantCull = 1u;
    static constexpr uint32_t kVariantNoDepthTest = 2u;
    static constexpr uint32_t kVariantNoDepthWrite = 4u;
    static constexpr uint32_t kPipelineVariantCount = 8u;
    std::unordered_map<VkPipeline, std::array<VkPipeline, kPipelineVariantCount>> pipelineVariants_;
    /// The client's per-material state on top of a blend pipeline: culled
    /// unless two-sided (0x4), depth test off for 0x8, depth write off for
    /// 0x10 or when the caller needs it off.
    VkPipeline pipelineVariant(VkPipeline base, uint16_t materialFlags,
                               bool forceNoDepthWrite = false) const {
        auto it = pipelineVariants_.find(base);
        if (it == pipelineVariants_.end()) return base;
        uint32_t v = 0;
        if ((materialFlags & 0x04) == 0) v |= kVariantCull;
        if ((materialFlags & 0x08) != 0) v |= kVariantNoDepthTest;
        if ((materialFlags & 0x10) != 0 || forceNoDepthWrite) v |= kVariantNoDepthWrite;
        return it->second[v];
    }
    /// The same variants of the opaque half's bases (opaque, cutout, the
    /// clutter's alpha test), built for the ray traced lighting's G-buffer pass.
    std::unordered_map<VkPipeline, std::array<VkPipeline, kPipelineVariantCount>> gbufferVariants_;
    /// pipelineVariant's pick among those.
    VkPipeline gbufferVariant(VkPipeline base, uint16_t materialFlags) const {
        auto it = gbufferVariants_.find(base);
        if (it == gbufferVariants_.end()) return VK_NULL_HANDLE;
        uint32_t v = 0;
        if ((materialFlags & 0x04) == 0) v |= kVariantCull;
        if ((materialFlags & 0x08) != 0) v |= kVariantNoDepthTest;
        if ((materialFlags & 0x10) != 0) v |= kVariantNoDepthWrite;
        return it->second[v];
    }
    void destroyPipelineVariants();

    /// The pipeline an M2 blend mode draws with, as the client maps it.
    VkPipeline blendPipelineFor(uint8_t blendMode) const {
        switch (blendMode) {
            case 0: return opaquePipeline_;
            case 1: return alphaTestPipeline_;
            case 2: case 7: return alphaPipeline_;
            case 3: return noAlphaAddPipeline_;
            case 5: return modPipeline_;
            case 6: return mod2xPipeline_;
            default: return additivePipeline_;
        }
    }
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;

    // Shadow rendering (Phase 7)
    VkPipeline shadowPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowPipelineLayout_ = VK_NULL_HANDLE;
    /// The set the shadow pass binds. Five separate members before,
    /// built and torn down here and in three other renderers.
    ShadowParamsSet shadowParams_;
    // Per-frame pools for foliage shadow texture descriptor sets (one per frame-in-flight)
    static constexpr uint32_t kShadowTexPoolFrames = 2;
    VkDescriptorPool shadowTexPool_[kShadowTexPoolFrames] = {};

    // The instanced shadow path (m2_shadow.vert): each caster's model matrix,
    // one buffer per frame in flight, read by the shader by instance. Set 1 of
    // its layout is instanceSetLayout_; set 0 and the push range are the plain
    // shadow pipeline's, so the two can share what is bound there. A null
    // pipeline means it could not be built, and renderShadow then draws every
    // caster one instance at a time.
    VkPipeline shadowInstancedPipeline_ = VK_NULL_HANDLE;
    /// The instanced pipeline without a fragment stage, for the solid
    /// casters: shadow.frag's discard, though never taken for them, kept the
    /// GPU testing depth after the shader for every one of their fragments.
    VkPipeline shadowInstancedDepthOnlyPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowInstancedLayout_ = VK_NULL_HANDLE;
    /// The animated casters (m2_shadow_skinned.vert): skinned by this frame's
    /// bones, set 1 of the layout being the main pass's bone buffer
    /// (boneSetLayout_, megaBoneSet_). Without it an animated model cast its
    /// bind pose where it stands, which for a flying bird is a still bird on
    /// the ground under its doodad's origin (T657).
    VkPipeline shadowSkinnedPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowSkinnedLayout_ = VK_NULL_HANDLE;
    /// How many times update has stepped the bones; M2Instance::posedStep.
    uint32_t boneStepCount_ = 0;
    /// One caster group's instances, skinned and in the bind pose (renderShadow).
    std::vector<uint32_t> shadowSkinned_;
    std::vector<uint32_t> shadowPlain_;
    /// Yards from the camera within which an animated instance out of view
    /// still has its bones stepped, so it casts in its pose of this frame.
    static constexpr float kShadowPoseRadius = 100.0f;
    // Shared by every cascade of a frame, which can draw the same tree into
    // two or three of them.
    static constexpr uint32_t kMaxShadowInstances = 65536;  // 4 MB a frame
    /// How much of this frame's instance buffer the cascades drawn so far
    /// have used; beginShadowFrame starts it at 0.
    uint32_t shadowInstancesUsed_ = 0;
    VkDescriptorPool shadowInstanceDescPool_ = VK_NULL_HANDLE;
    ::VkBuffer shadowInstanceBuffer_[2] = {};
    VmaAllocation shadowInstanceAlloc_[2] = {};
    void* shadowInstanceMapped_[2] = {};
    VkDescriptorSet shadowInstanceSet_[2] = {};
    /// Builds the above. False leaves the plain path to draw everything.
    bool initializeInstancedShadow(VkRenderPass shadowRenderPass,
                                   const VkPipelineShaderStageCreateInfo& fragStage,
                                   const VkVertexInputBindingDescription& vertBind,
                                   const std::vector<VkVertexInputAttributeDescription>& vertAttrs);

    // Particle pipelines
    VkPipeline particlePipeline_ = VK_NULL_HANDLE;       // M2 emitter particles
    VkPipeline particleAdditivePipeline_ = VK_NULL_HANDLE; // Additive particle blend (source alpha, one)
    // The client's other particle blends, by M2 blend type: 3 adds with no
    // alpha (one, one), 5 and 6 modulate against the frame.
    VkPipeline particleNoAlphaAddPipeline_ = VK_NULL_HANDLE;
    VkPipeline particleModPipeline_ = VK_NULL_HANDLE;
    VkPipeline particleMod2xPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout particlePipelineLayout_ = VK_NULL_HANDLE;

    /// The ribbon pipelines: one per M2 blend (0-6) and per combination of the
    /// material's cull, depth-test and depth-write bits.
    static constexpr uint32_t kRibbonBlends = 7;
    std::array<VkPipeline, kRibbonBlends * kPipelineVariantCount> ribbonPipelines_{};
    [[nodiscard]] VkPipeline ribbonPipelineFor(const client_ribbon::MaterialState& m) const {
        uint32_t v = 0;
        if (m.cull) v |= kVariantCull;
        if (!m.depthTest) v |= kVariantNoDepthTest;
        if (!m.depthWrite) v |= kVariantNoDepthWrite;
        return ribbonPipelines_[std::min<uint32_t>(m.blend, kRibbonBlends - 1) * kPipelineVariantCount + v];
    }
    void destroyRibbonPipelines();
    VkPipelineLayout ribbonPipelineLayout_ = VK_NULL_HANDLE;
    /// The per-frame set layout initialize() was given. recreatePipelines()
    /// runs long after that call and needs the same one.
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;

    // Descriptor set layouts
    VkDescriptorSetLayout materialSetLayout_ = VK_NULL_HANDLE;  // set 1
    VkDescriptorSetLayout boneSetLayout_ = VK_NULL_HANDLE;      // set 2
    VkDescriptorSetLayout particleTexLayout_ = VK_NULL_HANDLE;  // particle set 1 (texture only)

    // Descriptor pools
    VkDescriptorPool materialDescPool_ = VK_NULL_HANDLE;
    VkDescriptorPool boneDescPool_ = VK_NULL_HANDLE;
    std::shared_ptr<std::atomic<uint64_t>> boneDescPoolGeneration_ =
        std::make_shared<std::atomic<uint64_t>>(0);
    static constexpr uint32_t MAX_MATERIAL_SETS = 16384;
    static constexpr uint32_t MAX_BONE_SETS = 16384;

    // Dummy identity bone buffer + descriptor set for non-animated models.
    // The pipeline layout declares set 2 (bones) and some drivers (Intel ANV)
    // require all declared sets to be bound even when the shader doesn't access them.
    ::VkBuffer dummyBoneBuffer_ = VK_NULL_HANDLE;
    VmaAllocation dummyBoneAlloc_ = VK_NULL_HANDLE;
    VkDescriptorSet dummyBoneSet_ = VK_NULL_HANDLE;

    // Mega bone SSBO - consolidates all per-instance bone matrices into a single buffer per frame.
    // Replaces per-instance bone SSBOs for fewer descriptor binds and enables GPU instancing.
    static constexpr uint32_t MEGA_BONE_MAX_INSTANCES = 4096;
    // Per-instance bone ranges are packed at their model's true bone count
    // rather than at a fixed stride, so the buffer is sized in matrices. The
    // budget matches the old 4096 x 128 slots; models under the old stride
    // now leave room for the ones above it.
    static constexpr uint32_t MEGA_BONE_MATRIX_CAPACITY = MEGA_BONE_MAX_INSTANCES * 128;
    uint32_t boneCapacity_ = MEGA_BONE_MATRIX_CAPACITY;   ///< the most a slot's buffer grows to
    /// Sized on demand (user memory item (5)): each slot's buffer starts
    /// small and grows by half again, or to what a frame asked for with a
    /// quarter to spare, never past boneCapacity_. Grown in prepareRender,
    /// where the slot's last frame is fenced and the frame's whole need is
    /// known before a matrix is written, so a frame never runs short.
    static constexpr uint32_t kBoneStartCapacity = 32u * 1024u;   // 2 MB a slot
    uint32_t boneSlotCapacity_[2] = {};
    uint32_t boneRoom_ = 0;   ///< this frame's slot's, for the writers
    ::VkBuffer megaBoneBuffer_[2] = {};
    VmaAllocation megaBoneAlloc_[2] = {};
    void* megaBoneMapped_[2] = {};
    VkDescriptorSet megaBoneSet_[2] = {};

    // GPU instance data SSBO - per-instance transforms, fade, bones for instanced draws.
    // Shader reads instanceData[push.instanceDataOffset + gl_InstanceIndex].
    struct M2InstanceGPU {
        glm::mat4 model;           // 64 bytes @ offset 0
        glm::vec2 uvOffset;        //  8 bytes @ offset 64
        float fadeAlpha;           //  4 bytes @ offset 72
        int32_t useBones;          //  4 bytes @ offset 76
        int32_t boneBase;          //  4 bytes @ offset 80
        int32_t boneCount;         //  4 bytes @ offset 84 - clamps skinning reads
        float highlight = 0.0f;    //  4 bytes @ offset 88 - game object highlight
        int32_t flags = {};        //  4 bytes @ offset 92 - kInstanceInteriorLit
        // The texture matrix's linear part, rows (m00, m01) and (m10, m11);
        // uvOffset is its translation. Identity is (1, 0, 0, 1).
        glm::vec4 uvLinear;        // 16 bytes @ offset 96
        // A batch's animated colour and alpha for this instance; alpha below
        // zero means the batch's static material values apply.
        glm::vec4 colorMul;        // 16 bytes @ offset 112
        // An interior doodad's own light (flags & kInstanceInteriorLit).
        glm::vec4 interiorAmbient; // 16 bytes @ offset 128
        glm::vec4 interiorDirect;  // 16 bytes @ offset 144
        // The second texture stage's matrix, as uvLinear and uvOffset are the
        // first's (each texture has its own transform).
        glm::vec4 uvLinear2{1.0f, 0.0f, 0.0f, 1.0f};  // 16 bytes @ offset 160
        glm::vec4 uvOffset2{0.0f};                    // 16 bytes @ offset 176
    };
    static constexpr int32_t kInstanceInteriorLit = 1;
    /// In a WMO group of the camera's interior pass: the camera's fog colour.
    static constexpr int32_t kInstanceInteriorPass = 2;
    /// A game object lit as a world object outside: interiorAmbient is its
    /// eased ambient, interiorDirect its direct light, scale applied.
    static constexpr int32_t kInstanceWorldObject = 4;
    /// Ground cover, drawn as DetailDoodad.bls: interiorAmbient the terrain's
    /// colour under it (a its MCSH shadow), interiorDirect.xyz the terrain's
    /// face normal and w the distance it is gone by (groundEffectDist).
    static constexpr int32_t kInstanceDetailDoodad = 8;
    /// A game object on an interior floor (with kInstanceInteriorLit): lit
    /// by the floor's colour as a unit on it is, not by a MODD colour
    /// (model_light.glsli modelBakedLight's byFloor).
    static constexpr int32_t kInstanceFloorLit = 16;
    void writeInstanceLight(M2InstanceGPU& e, const M2Instance& inst) const;
    // How many instances one frame may hand the GPU, not how many exist. Ground
    // clutter is what fills it: it is drawn by the thousand and every tuft
    // takes a slot of its own, so at 16384 a dwarf standing in Dun Morogh
    // grass was already losing whole models for a frame at a time - which reads
    // as clutter blinking rather than as anything being over budget. Two
    // buffers of 192 bytes a slot, so this costs 24 MB.
    //
    // The client has no counterpart to size it by: it draws each M2 on its own,
    // and its ground cover not as models at all but from a vertex pool of
    // groundEffectDensity x 64 doodads, at most 4096, filled a batch at a
    // time. Here every visible M2 of the frame shares this one
    // buffer. Played it holds a few thousand; what ran it out was the first
    // frames in the world, while instances were drawn untested, which they no
    // longer are - and then a dense Elwynn verge looked down a road, which
    // reached 65536 with clutter alone; so twice that, and the clutter is what
    // gives way should even that fill.
    static constexpr uint32_t MAX_INSTANCE_DATA = 131072;
    uint32_t instanceCapacity_ = MAX_INSTANCE_DATA;   ///< the most a slot's buffer grows to
    /// Sized on demand as the bones are (user memory item (5)). How many a
    /// frame writes is known only while it draws, so a slot grows in
    /// prepareRender to the most any recorded frame asked for
    /// (instanceDemandPeak_: what it wrote plus what found no room).
    static constexpr uint32_t kInstanceStartCapacity = 8192;   // 1.5 MB a slot
    uint32_t instanceSlotCapacity_[2] = {};
    uint32_t instanceRoom_ = 0;        ///< this frame's slot's, for the writers
    uint32_t instanceShort_ = 0;       ///< entries this frame found no room for
    uint32_t instanceDemandPeak_ = 0;
    /// Grows slot `slot`'s bone and instance buffers to hold boneNeed matrices
    /// and instanceNeed entries (prepareRender, the slot fenced).
    void growSlotBuffers(uint32_t slot, uint32_t boneNeed, uint32_t instanceNeed);

    // Ground cover by chunk (registerDetailChunk).
    //
    // Per frame it was a few tens of thousands of tufts each classified,
    // sorted and written out at 192 bytes - most of the doodad worker's time
    // in a forest at 300 yards. What a tuft draws with never changes once it
    // is placed, so it is written once into clutterStatic, and a frame
    // writes only which entries it draws and their bones' base (8 bytes) into
    // its clutterList. The vertex shader drops an entry past the view
    // distance, as the cull did one instance at a time.
    struct ClutterGroup {
        const M2ModelGPU* model = nullptr;
        uint32_t modelId = 0;
        uint32_t first = 0;   // slot of its first entry in clutterStatic
        uint32_t count = 0;
        bool animated = false;
        std::vector<uint32_t> ids;  // the instances, by slot (animated only)
    };
    struct ClutterChunk {
        glm::vec3 boxMin{0.0f}, boxMax{0.0f};
        uint32_t first = 0, count = 0;  // its range in clutterStatic
        std::vector<ClutterGroup> groups;
        std::vector<uint32_t> ids;  // every instance it holds
    };
    std::unordered_map<uint32_t, ClutterChunk> clutterChunks_;
    uint32_t nextClutterChunk_ = 1;
    uint32_t clutterLive_ = 0;  // entries held by live chunks
    std::vector<M2InstanceGPU> clutterStaticCpu_;  // what the buffer holds, for growing it
    ::VkBuffer clutterStaticBuffer_ = VK_NULL_HANDLE;
    VmaAllocation clutterStaticAlloc_ = VK_NULL_HANDLE;
    void* clutterStaticMapped_ = nullptr;
    uint32_t clutterStaticCapacity_ = 0;
    uint32_t clutterStaticEnd_ = 0;  // past the last slot ever handed out
    uint32_t clutterStaticGen_ = 0;  // bumped when the buffer is replaced
    std::map<uint32_t, uint32_t> clutterFree_;  // free ranges, first -> count
    struct ClutterPendingFree { uint64_t frame; uint32_t first, count; };
    std::vector<ClutterPendingFree> clutterPendingFree_;
    uint64_t clutterFrame_ = 0;
    ::VkBuffer clutterListBuffer_[2] = {};
    VmaAllocation clutterListAlloc_[2] = {};
    void* clutterListMapped_[2] = {};
    uint32_t clutterListCapacity_[2] = {};
    uint32_t clutterListGen_[2] = {};
    uint32_t instanceSetStaticGen_[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t instanceSetListGen_[2] = {UINT32_MAX, UINT32_MAX};
    float clutterWrittenDistance_ = -1.0f;
    struct ClutterDraw { uint32_t modelId; const ClutterGroup* group; };
    std::vector<ClutterDraw> clutterDraws_;
    uint32_t clutterVisible_ = 0;  // entries drawn last frame, for the diag
    bool initClutterBuffers();
    /// Why a ground cover model cannot be drawn from the chunk store, or null.
    const char* clutterUnchunkable(const M2ModelGPU& model) const;
    void destroyClutterBuffers();
    bool growClutterStatic(uint32_t needed);
    bool ensureClutterList(uint32_t frameIndex, uint32_t needed);
    void bindClutterBuffers(uint32_t frameIndex);
    uint32_t allocClutterRange(uint32_t count);
    void freeClutterRange(uint32_t first, uint32_t count);
    void reclaimClutterRanges();
    void writeClutterEntry(const M2Instance& inst);
    void releaseDetailChunk(uint32_t handle);
    void resetClutterChunks();
    /// Draws the chunked ground cover into the opaque pass; returns the
    /// entries drawn.
    uint32_t renderClutterChunks(VkCommandBuffer cmd, const Frustum& frustum,
                                 const glm::vec3& camPos, bool gbuffer, VkPipeline& currentPipeline,
                                 VkDescriptorSet& currentMaterialSet, uint32_t frameIndex);
    VkDescriptorSetLayout instanceSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool instanceDescPool_ = VK_NULL_HANDLE;
    ::VkBuffer instanceBuffer_[2] = {};
    VmaAllocation instanceAlloc_[2] = {};
    void* instanceMapped_[2] = {};
    VkDescriptorSet instanceSet_[2] = {};
    uint32_t instanceDataCount_ = 0; // reset each frame in render()

    // The client's M2 point lights outside the ray traced lighting
    // (m2_vertex_lights.hpp): set 3 binding 3, per frame slot, the set each
    // instance entry draws with (MAX_INSTANCE_DATA ints), then the sets,
    // kVertexLightSetVec4s vec4s each (per light: position, w 1 when set;
    // diffuse). Set 0 is none.
    static constexpr uint32_t kMaxVertexLightSets = 8192;
    static constexpr uint32_t kVertexLightSetVec4s = 6;
    ::VkBuffer vertexLightBuffer_[2] = {};
    VmaAllocation vertexLightAlloc_[2] = {};
    void* vertexLightMapped_[2] = {};
    m2_vertex_lights::Grid vertexLightGrid_;
    bool vertexLightsWanted_ = false;
    uint32_t vertexLightFrame_ = 0;
    std::atomic<uint32_t> vertexLightSetCount_{1};
    bool vertexLightSetsFull_ = false;
    void writeInstanceVertexLights(uint32_t frameIndex, uint32_t slot, M2Instance& inst);


    RtScene* rtScene_ = nullptr;
    // RtScene instances this renderer owns, and per RtScene instance id the
    // sync generation that last saw it and the mesh it places: one set for
    // the static instances, one for the dynamic (indexed without the
    // scene's kDynamicBit).
    struct RtTracking {
        std::vector<uint32_t> owned;
        std::vector<uint64_t> seen;
        std::vector<uint32_t> meshOf;
        std::vector<uint32_t> ownerOf;  ///< the M2Instance::id the slot was placed for
        std::vector<uint32_t> ownedPos; ///< where a slot stands in `owned`
    };
    RtTracking rtStatic_, rtDynamic_;
    RtTracking& rtTrackingOf(uint32_t rtId);
    // The event-driven sync (syncRtScene): the instances to look at, by id;
    // the models whose traced mesh came after instances of them were made.
    std::vector<uint32_t> rtUnsettledIds_;
    std::unordered_set<uint32_t> rtModelsToResettle_;
    void markRtUnsettled(M2Instance& inst);
    void releaseRtOf(M2Instance& inst);
    void dropRtSlot(uint32_t rtId);
    void trackRtSlot(uint32_t rtId, uint32_t mesh, uint32_t owner);
    [[nodiscard]] bool ownsRtSlot(uint32_t rtId, uint32_t mesh, uint32_t owner) const;
    [[nodiscard]] uint32_t rtTrackedMeshOf(uint32_t rtId) const;
    // rtLitInstances_ kept on creation and removal.
    static bool rtModelLit(const M2ModelGPU& model);
    void noteRtLit(M2Instance& inst, const M2ModelGPU& model);
    void forgetRtLit(M2Instance& inst);
    // The instances whose models carry lights, by M2Instance::id.
    std::vector<uint32_t> rtLitInstances_;
    // setRtSourceNotes: whether collectRtLights keeps notes, the notes as
    // it kept them (every frame), and by source group (rtSourceNotes, only
    // when asked: a map of a city's few thousand sources made every frame
    // was a third of a millisecond, T697).
    mutable bool rtNotesOn_ = false;
    mutable std::vector<std::pair<uint32_t, RtSourceNote>> rtNoteList_;
    mutable std::unordered_map<uint32_t, RtSourceNote> rtNotes_;
    mutable bool rtNotesListed_ = false;
    /// One light per particle emitter near the camera whose model gives no
    /// other (rt_lights::ParticleGlow), gathered by prepareM2Particles as it
    /// writes the particles out; read by collectRtLights after the worker
    /// that wrote them has been joined.
    std::vector<rt_lights::PointLight> rtParticleLights_;
    std::vector<rt_lights::ParticleGlow> rtEmitterGlowScratch_;
    // The strip a ribbon's light is measured on (prepareM2Particles); kept
    // for its capacity.
    std::vector<client_ribbon::Vertex> rtRibbonStripScratch_;
    // Each model's glowing ribbons as a light into rtParticleLights_ (T684).
    void gatherRibbonLights();
    /// The glowing patches of a model just loaded (M2ModelGPU::glowPatches);
    /// `standIn` is the white texture a slot nothing filled draws.
    static void computeGlow(M2ModelGPU& gpuModel, const pipeline::M2Model& model, const VkTexture* standIn);
    /// A lamp with no light of its own and where its glass glows
    /// (M2ModelGPU::isLamp, lampLocal, lampBone).
    static void detectLamp(M2ModelGPU& gpuModel, const pipeline::M2Model& model);
    /// M2ModelGPU::flameClouds, from the emitters' tracks at the start.
    glm::vec3 fireTint(const M2ModelGPU& model) const;
    glm::vec3 lampTint(const M2ModelGPU& model) const;
    void computeFlameClouds(M2ModelGPU& gpuModel);
    // The instances placed in the dynamic level - moving ones - are brought
    // up to date every frame from rtDynamicOwnerIds_ (M2Instance ids).
    std::vector<uint32_t> rtDynamicOwnerIds_;
    // Pieces of animated models placed by the last sync.
    uint32_t rtAnimatedPieces_ = 0;
    /// The skinned models' meshes and instances this frame, by M2 instance id
    /// (syncRtSkinned): made for this frame's pose, the last frame's let go.
    struct RtSkinned {
        uint32_t mesh = ~0u;
        uint32_t instance = ~0u;
        uint64_t frame = 0;
    };
    std::unordered_map<uint32_t, RtSkinned> rtSkinned_;
    uint64_t rtSkinFrame_ = 0;
    void syncRtSkinned();
    void releaseRtSkinned();
    void registerRtModel(M2ModelGPU& gpuModel, const pipeline::M2Model& model);
    void releaseRtModel(M2ModelGPU& gpuModel);
    /// Both loadModel overloads: `own`, when set, is `model` itself and its
    /// parts are moved out of it rather than copied.
    bool loadModelFrom(const pipeline::M2Model& model, pipeline::M2Model* own, uint32_t modelId);

    // Dynamic ribbon vertex buffer (CPU-written triangle strip)
    static constexpr size_t MAX_RIBBON_VERTS = 8192;  // 9 floats each
    // One of each per frame in flight: the CPU writes the next frame's
    // vertices while the GPU may still be drawing the last one's.
    static constexpr uint32_t kDynamicVBSlots = 2;  // MAX_FRAMES_IN_FLIGHT
    ::VkBuffer ribbonVB_[kDynamicVBSlots] = {};
    VmaAllocation ribbonVBAlloc_[kDynamicVBSlots] = {};
    void* ribbonVBMapped_[kDynamicVBSlots] = {};

    // Dynamic particle buffers
    ::VkBuffer m2ParticleVB_[kDynamicVBSlots] = {};
    VmaAllocation m2ParticleVBAlloc_[kDynamicVBSlots] = {};
    void* m2ParticleVBMapped_[kDynamicVBSlots] = {};

    std::unordered_map<uint32_t, M2ModelGPU> models;
    // Grace period for model cleanup: track when a model first became instanceless.
    // Models are only evicted after 60 seconds with no instances.
    std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> modelUnusedSince_;
    std::unordered_set<uint32_t> pinnedModelIds_;
    // Model IDs evicted by cleanupUnusedModels() since the last drain. Owners that
    // cache "already uploaded" model IDs (e.g. TerrainManager) reconcile against
    // this so a reaped model is re-loaded instead of skipped as a stale hit.
    std::vector<uint32_t> reapedModelIds_;
    std::function<bool(uint32_t)> modelLetGo_;
    std::vector<M2Instance> instances;

    // Which instance of a model stands at a place.
    InstanceDedup instanceDedup_;

    uint32_t nextInstanceId = 1;
    /// The instances that are game objects, by id, for refreshGameObjectLights:
    /// three hundred of a hundred thousand in Dalaran, and walking all of
    /// them each frame to find those was most of its cost. An id whose
    /// instance is gone or no longer a game object is dropped as it is met.
    std::vector<uint32_t> gameObjectInstanceIds_;
    uint64_t lightsPassGeneration_ = ~0ull;  ///< the pass the doodads were last asked against
    size_t lightsCursor_ = 0;                ///< how far the walk of them against it has got
    double lightsClock_ = 0.0;               ///< seconds, summed from refreshGameObjectLights' steps
    /// The frame's scale on the zone's light (wmo_doodad_light::drawnObjectLight).
    float frameAmbientScale_ = 1.0f;
    float frameDirectScale_ = 1.0f;
    uint32_t lastDrawCallCount = 0;
    uint32_t fadedWholeCount_ = 0;  ///< instances the transparent pass drew whole (drawnFaded)
    size_t modelCacheLimit_ = 6000;
    uint32_t modelLimitRejectWarnings_ = 0;

    VkTexture* loadTexture(const std::string& path, uint32_t texFlags = 0);
    std::unordered_map<std::string, pipeline::BLPImage>* predecodedBLPCache_ = nullptr;

    struct TextureCacheEntry {
        std::unique_ptr<VkTexture> texture;
        size_t approxBytes = 0;
        uint64_t lastUse = 0;
        /// When it was last asked for (every hit and the insert). Every new
        /// reference to it goes through loadTexture, so this is also the last
        /// time anything started to point at it.
        std::chrono::steady_clock::time_point lastUsedAt{};
        /// Every request so far found a worker-decoded copy waiting. One that
        /// did not came from a load that reads on the main thread, and such a
        /// texture is never trimmed: its next load would read there again.
        bool workerFed = true;
    };
    std::unordered_map<std::string, TextureCacheEntry> textureCache;
    // The idle trim (trimIdleTextures): keys found unreferenced at the last
    // in-use walk, the time of that walk, and what it has let go of.
    std::vector<std::string> idleTrimCandidates_;
    std::chrono::steady_clock::time_point idleTrimWalkAt_{};
    uint64_t idleTrimEvicted_ = 0;
    uint64_t idleTrimEvictedBytes_ = 0;
    /// Keys the trim let go of, and how often one of them was then read
    /// again without a worker-decoded copy (the hitch the trim must not
    /// cause; expected 0).
    std::unordered_set<std::string> idleTrimmedKeys_;
    uint64_t idleTrimMainThreadRereads_ = 0;
    struct TextureProperties {
        bool hasAlpha = false;
        bool alphaIsSilhouette = false;
    };
    std::unordered_map<VkTexture*, TextureProperties> texturePropsByPtr_;
    size_t textureCacheBytes_ = 0;
    uint64_t textureCacheCounter_ = 0;
    size_t textureCacheBudgetBytes_ = 2048ull * 1024 * 1024;
    /// Make room for `bytesNeeded` by dropping textures nothing is looking at,
    /// oldest first. Returns what it actually freed.
    ///
    /// The cache hands out raw VkTexture* and a model's batches, particle
    /// emitters and ribbons all keep one, so age alone cannot decide: a
    /// referenced texture would leave those pointers dangling whatever
    /// lastUse says about it. What model unloading leaves behind is exactly
    /// what this collects.
    size_t evictUnreferencedTextures(size_t bytesNeeded);

    std::unordered_set<std::string> failedTextureCache_;
    /// Keys refused for want of budget rather than because the file is bad.
    /// Cleared when eviction frees something, so they are retried at once
    /// instead of waiting out a timer set when the cache was full.
    std::unordered_set<std::string> budgetRejected_;
    std::unordered_map<std::string, uint64_t> failedTextureRetryAt_;
    std::unordered_set<std::string> loggedTextureLoadFails_;
    uint64_t textureLookupSerial_ = 0;
    uint32_t textureBudgetRejectWarnings_ = 0;
    std::unique_ptr<VkTexture> whiteTexture_;

    // Optional query-space culling for collision/raycast hot paths.
    CollisionFocus collisionFocus;

    void rebuildSpatialIndex();
    void gatherCandidates(const glm::vec3& queryMin, const glm::vec3& queryMax, std::vector<size_t>& outIndices) const;
    std::optional<float> floorAmong(const std::vector<size_t>& candidates, float glX, float glY, float glZ,
                                    float* outNormalZ) const;

    SpatialGrid spatialGrid;
    std::unordered_map<uint32_t, size_t> instanceIndexById;
    // Instance to copy bone matrices from when spawning another of the same
    // model. Finding one by scanning every instance is O(n) per spawn, which
    // became 18ms for a single createInstance once a zone held tens of
    // thousands of them.
    std::unordered_map<uint32_t, uint32_t> boneSeedInstanceByModel_;
    // Collision scratch buffers are thread_local (see m2_renderer.cpp) for thread-safety.

    // Collision query profiling - atomic because getFloorHeight is dispatched
    // on async threads from camera_controller while the main thread reads these.
    mutable std::atomic<double> queryTimeMs{0.0};
    mutable std::atomic<uint32_t> queryCallCount{0};

    // Persistent render buffers (avoid per-frame allocation/deallocation)
    struct VisibleEntry {
        uint32_t index;
        uint32_t modelId;
        float distSq;
        float effectiveMaxDistSq;
    };
    std::vector<VisibleEntry> sortedVisible_;  // Reused each frame
    std::vector<VisibleEntry> transparentVisible_; // Only models needing pass 2
    std::vector<VisibleEntry> motionVisible_;  // recordMotion's: the opaque ones and the faded

    // Shadow-pass texture descriptor cache (reused each frame, cleared via pool reset)
    std::unordered_map<VkImageView, VkDescriptorSet> shadowTexSetCache_;
    /// The casters this frame, grouped by model: [0] solid, [1] foliage.
    ///
    /// The shadow pass used to walk every instance in the world twice - once
    /// per pass - and draw them in whatever order they happened to sit in,
    /// rebinding the vertex and index buffers whenever consecutive instances
    /// came from different models, and rebinding a batch's texture once per
    /// instance rather than once per batch. Culling once into these and
    /// sorting them by model turns both into once per model.
    ///
    /// Kept as members so a frame's worth of casters costs no allocation.
    std::vector<std::pair<uint32_t, uint32_t>> shadowCasters_[2];
    /// The first cascade's casters this frame, sorted: the cascades are
    /// drawn largest first and every one lies inside the one before it (same
    /// centre, light and depth range, a smaller square), so the later ones
    /// only filter this list instead of walking every instance again.
    std::vector<std::pair<uint32_t, uint32_t>> shadowCandidates_[2];
    bool shadowCandidatesValid_ = false;
    /// What the shadow cull reads of each instance, packed, one entry per
    /// instance at its index: the cull reads these instead of touching each
    /// M2Instance - with tens of thousands resident, those cache misses were
    /// most of the shadow pass. Rebuilt whole only when instances come, go or
    /// change model (shadowCullDirty_); a move updates its own entry.
    struct ShadowCullEntry {
        glm::vec3 position;
        float radius;       ///< boundRadius x scale
        uint32_t modelId;
        uint32_t index;     ///< into instances, checked against modelId on use
        uint32_t foliage;   ///< the model casts in the foliage pass
        uint32_t groundCover; ///< ground clutter: casts in the near cascade only
        uint32_t casts;       ///< valid, visible and has a model
    };
    std::vector<ShadowCullEntry> shadowCull_;
    /// The shadow cull copy after a swap-remove of `idx` (`last` moved into
    /// it), or marked for a rebuild when it was not in step.
    void followShadowCullSwap(size_t idx, size_t last);
    /// Ground clutter inside the first cascade, kept apart: tens of thousands
    /// of grass tufts, whose shadows nobody sees past a few dozen yards.
    std::vector<std::pair<uint32_t, uint32_t>> shadowGroundCandidates_[2];
    /// The largest cascade half-extent that still takes ground clutter.
    static constexpr float kGroundCoverShadowRadius = 60.0f;
    bool shadowCullDirty_ = true;
    void rebuildShadowCull();
    void refreshShadowCullEntry(size_t index);

    // Ribbon draw-call list (reused each frame)
    struct RibbonDrawCall {
        VkDescriptorSet texSet;
        VkPipeline      pipeline;
        uint32_t        firstVertex;
        uint32_t        vertexCount;
        float           alphaRef = 0.0f;
        int32_t         lit = 0;
        int32_t         fogged = 0;
    };
    std::vector<RibbonDrawCall> ribbonDraws_;
    /// The client strips of this frame, each with its texture's set.
    std::vector<ClientStrip> clientStrips_;
    std::vector<VkDescriptorSet> clientStripSets_;
    /// A strip texture's set, kept by path; its texture is held from
    /// eviction while it is here.
    struct StripTexture {
        VkTexture* texture = nullptr;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    std::unordered_map<std::string, StripTexture> stripTextures_;
    VkDescriptorSet stripTextureSet(const std::string& path);

    // Particle group structures (reused each frame)
    struct ParticleGroupKey {
        VkTexture* texture;
        uint8_t blendType;
        uint16_t tilesX;
        uint16_t tilesY;
        /// Lit by the scene (no M2 flag 0x1, blends 0-4) and how it is fogged;
        /// see ParticleGroup.
        uint8_t lit;
        uint8_t fogMode;
        bool operator==(const ParticleGroupKey& other) const {
            return texture == other.texture &&
                   blendType == other.blendType &&
                   tilesX == other.tilesX &&
                   tilesY == other.tilesY &&
                   lit == other.lit &&
                   fogMode == other.fogMode;
        }
    };
    struct ParticleGroupKeyHash {
        size_t operator()(const ParticleGroupKey& key) const {
            size_t h1 = std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(key.texture));
            size_t h2 = std::hash<uint32_t>{}((static_cast<uint32_t>(key.tilesX) << 16) | key.tilesY);
            size_t h3 = std::hash<uint32_t>{}(key.blendType | (key.lit << 8) | (key.fogMode << 16));
            return h1 ^ (h2 * 0x9e3779b9u) ^ (h3 * 0x85ebca6bu);
        }
    };
    struct ParticleGroup {
        VkTexture* texture;
        uint8_t blendType;
        uint16_t tilesX;
        uint16_t tilesY;
        /// The client lights an emitter without M2 flag 0x1 when its blend is
        /// one of 0-4.
        uint8_t lit = 0;
        /// 0: fogged to black by alpha (the adds), 1: toward the fog colour
        /// (opaque, key, alpha), 2: none (M2 flag 0x8). Table.
        uint8_t fogMode = 0;
        VkDescriptorSet preAllocSet = VK_NULL_HANDLE;
    };
    std::unordered_map<ParticleGroupKey, ParticleGroup, ParticleGroupKeyHash> particleGroups_;

    /// One run of particles written to the vertex buffer that share a group.
    ///
    /// The vertices used to be accumulated into a std::vector<float> per
    /// group - nine push_backs a particle - and then memcpy'd into the mapped
    /// buffer. They are written straight into it now, in the order they are
    /// walked, and a run is closed whenever the group changes. Particles from
    /// one emitter cluster together, so a run is roughly an emitter.
    ///
    /// That also fixes the upload: every group used to memcpy to offset zero
    /// and draw from vertex zero, so with more than one group on screen they
    /// all drew whichever group was copied last.
    struct ParticleRun {
        ParticleGroup* group = nullptr;
        uint32_t first = 0;
        uint32_t count = 0;
        /// Which instance of particleDrawOrder_ it belongs to: the runs are
        /// drawn far instance to near, each instance's in its emitters' order.
        uint32_t instanceOrder = 0;
        /// The instance it is of, and that instance's squared distance.
        uint32_t instanceIndex = 0;
        float distSq = 0.0f;
    };
    bool particlesPrepared_ = false;
    /// The view the particles are drawn in, from this frame's renderOpaque,
    /// for prepareM2Particles to leave out what it cannot show; false until
    /// set and once taken, so a renderer that was not culled culls nothing.
    bool particleViewValid_ = false;
    glm::mat4 particleViewProj_{1.0f};
    glm::vec3 particleViewPos_{0.0f};
    size_t particleRunCursor_ = 0;
    std::vector<ParticleRun> particleRuns_;
    /// One instance's particles in drawing order, reused frame to frame.
    std::vector<std::pair<float, uint32_t>> particleSortScratch_;
    /// One instance's emitters' world matrices, made on first use (prepareM2Particles).
    std::vector<glm::mat4> particleEmitterWorld_;
    std::vector<uint8_t> particleEmitterWorldMade_;
    /// Vertices the particle buffer holds. Not MAX_M2_PARTICLES, which is the
    /// cap on one instance's particles: this has to hold a whole frame's.
    static constexpr size_t MAX_M2_PARTICLE_VERTS = 131072;
    size_t particleCapacity_ = MAX_M2_PARTICLE_VERTS;   ///< what there is room for
    // A particle's record: position 3, colour 4, size, cell, the turn's sine
    // and cosine, and the plane of a flat (XYQuad) particle - its X and Y
    // axes in the world, zero for one facing the camera - then its streak's
    // reach in the world and 1 for the streak's record, 0 for the quad's.
    static constexpr size_t kParticleVertexFloats = 21;
    /// The instances with live particles this frame, nearest first, so that when
    /// the buffer is full it is the far ones that go without and not whichever
    /// was made last - a campfire a player lights is made after every doodad of
    /// the zone and was the one left out.
    std::vector<std::pair<float, size_t>> particleDrawOrder_;

    // Animation update buffers (avoid per-frame allocation)
    std::vector<size_t> boneWorkIndices_;        // Reused each frame
    /// This step's events: the instance's index and the event's (in its
    /// model's events), placed once the bones are posed.
    struct SteppedEvent {
        size_t instanceIndex = 0;
        uint32_t eventIndex = 0;
    };
    std::vector<SteppedEvent> steppedEvents_;
    std::vector<FiredEvent> firedEvents_;
    std::vector<std::future<void>> animFutures_; // Reused each frame
    bool spatialIndexDirty_ = false;

    // Fast-path instance index lists (rebuilt in rebuildSpatialIndex / on create)
    std::vector<size_t> animatedInstanceIndices_;   // hasAnimation && !disableAnimation
    std::vector<size_t> particleOnlyInstanceIndices_; // !hasAnimation && hasParticleEmitters
    std::vector<size_t> particleInstanceIndices_;    // ALL instances with particle emitters
    std::vector<size_t> ribbonInstanceIndices_;      // ALL instances whose model has ribbon emitters (any order)
    std::vector<size_t> ribbonDrawOrder_;            // renderClientRibbons: those, in instance order

    // M2 particle emitter system. The client emits only from a model's own
    // particle and ribbon emitters; nothing is added by model name.
    static constexpr size_t MAX_M2_PARTICLES = 4000;
    std::mt19937 particleRng_{123};
    bool skyMode_ = false;
    // What the sky-model clock diagnostic last reported, so it prints on a
    // restart or once a second rather than every frame. See M2Renderer::update.
    uint32_t skyDiagInstanceId_ = 0;
    float skyDiagAnimTime_ = 0.0f;
    /// Whether the sky model was drawn last frame, so the cull
    /// diagnostic prints on a change rather than every frame.
    bool skyDiagWasDrawn_ = false;
    /// Sky batches that reached a draw call this frame, and the last counts
    /// reported, so the line prints on a change rather than every frame.
    uint32_t skyDiagDrawsOpaque_ = 0;
    uint32_t skyDiagDrawsTransparent_ = 0;
    uint32_t skyDiagLastOpaque_ = 0xFFFFFFFFu;
    uint32_t skyDiagLastTransparent_ = 0xFFFFFFFFu;

    // Cached camera state from update() for frustum-culling bones
    glm::vec3 cachedCamPos_ = glm::vec3(0.0f);
    // The view direction the last cull or render pass looked along, for a
    // chunk's depth.
    glm::vec3 cullViewPos_ = glm::vec3(0.0f);
    glm::vec3 cullViewDir_ = glm::vec3(1.0f, 0.0f, 0.0f);
    float environmentDetail_ = 1.0f;
    float groundDetailMaxDistance_ = 0.0f;   // 0 = no cap of its own
    float viewDistanceAbsolute_ = 1200.0f;
    /// Drop the sky model's baked star layer, because something else is
    /// drawing stars. See BatchGPU::starLayer.
    bool suppressBakedStars_ = false;
    float rtGlowPulseStrength_ = 1.0f;
    float rtFireFlickerStrength_ = 1.0f;
    float rtModelFlickerStrength_ = 1.0f;
    float rtGlowAnimationStrength_ = 1.0f;
    float particleDensity_ = 1.0f;
    int particleLightsPerEmitter_ = 1;
    /// What a particle's size is multiplied by to give the point size the vertex
    /// shader draws: the shader divides by distance after a fixed 500, while a
    /// particle is a quad twice its size across, so the number of pixels it
    /// spans is size x screen height x the projection's vertical scale. Set
    /// each frame in update().
    float furthestDrawnSq_ = 0.0f;
    bool forceNoCull_ = false;
    bool overNothing_ = false;
    VkRenderPass renderPassOverride_ = VK_NULL_HANDLE;
    VkSampleCountFlagBits samplesOverride_ = VK_SAMPLE_COUNT_1_BIT;

    // Thread count for parallel bone animation
    uint32_t numAnimThreads_ = 1;

    float interpFloat(const pipeline::M2AnimationTrack& track, float animTime,
                      float globalTime, int seqIdx,
                      const std::vector<uint32_t>& globalSeqDurations) const;
    static float interpFBlockFloat(const pipeline::M2FBlock& fb, float lifeRatio);
    static glm::vec3 interpFBlockVec3(const pipeline::M2FBlock& fb, float lifeRatio);
    void emitParticles(M2Instance& inst, const M2ModelGPU& gpu, float dt);
    void updateParticles(M2Instance& inst, float dt);
    /// An emitter's particles' mean path this frame (rt_particle_lights.hpp),
    /// in the world; none for an emitter with no lifespan.
    struct ParticleMeanPath {
        glm::mat4 toWorld{1.0f};
        bool modelSpace = false;
        glm::vec3 start{0.0f};     // world, or the bone's space when modelSpace
        glm::vec3 velocity{0.0f};  // in the same space
        float gravity = 0.0f;
        float drag = 0.0f;
        float life = 0.0f;
        [[nodiscard]] glm::vec3 at(float t) const {
            const glm::vec3 p = start + rt_lights::meanDisplacement(velocity, gravity, drag, t);
            return modelSpace ? glm::vec3(toWorld * glm::vec4(p, 1.0f)) : p;
        }
    };
    std::optional<ParticleMeanPath> particleMeanPath(const M2Instance& inst, const M2ModelGPU& gpu,
                                                     size_t emitterIndex) const;
    /// An emitter's glow in its steady state (rt_lights::steadyParticleGlow,
    /// U28): its rate as emitParticles takes it this frame without the roll,
    /// its tracks over a particle's life, `modelAlpha` on the alpha as the
    /// particles are drawn. `shown` is left 0.
    rt_lights::ParticleGlow steadyEmitterGlow(const M2Instance& inst, const M2ModelGPU& gpu, size_t emitterIndex,
                                              float modelAlpha) const;
    /// A model's own light into `out`, split along its emitters' particle
    /// paths with "Point lights per particle light" above one.
    void pushAlongParticles(const rt_lights::PointLight& light, const M2ModelGPU& model, const M2Instance& inst,
                            std::vector<rt_lights::PointLight>& out) const;
    /// One instance's lights for collectRtLights into `out`, as one source.
    /// Reads the instance and its model only (their tints already worked
    /// out), so instances may be gathered at once on several threads.
    void collectRtLightsOf(const M2Instance& inst, const M2ModelGPU& model,
                           std::vector<rt_lights::PointLight>& out) const;
    /// The client's ribbons on an instance, as the client drives them each
    /// frame: the tracks, the bone's matrix, the update.
    void updateClientRibbons(M2Instance& inst, const M2ModelGPU& gpu, float dt);

    // Helper to allocate descriptor sets
    VkDescriptorSet allocateMaterialSet();
    VkDescriptorSet allocateBoneSet();

    // Helper to destroy model GPU resources
    void destroyModelGPU(M2ModelGPU& model);
    /// Starts a new instance's animation and seeds its bones from a
    /// sibling of the same model, so it draws on the frame it spawns.
    /// Both spawn paths need it and each used to have its own copy.
    void seedInstanceAnimation(const M2ModelGPU& model, uint32_t modelId,
                               M2Instance& instance);
    void seedUnanimatedSequence(const M2ModelGPU& model, M2Instance& instance);
    /// The sequence a model plays of itself put on an instance, at a place of its own in it.
    void seedIdleSequence(const M2ModelGPU& model, M2Instance& instance);

    // The motion pass (m2_renderer_motion.cpp); each instance's track is its
    // own (M2Instance::motion).
    struct MotionDraw {
        uint32_t index = 0;
        glm::mat4 prevModel{1.0f};
        bool prevBonesTracked = false;
    };
    std::vector<MotionDraw> motionDraws_;
    std::vector<int32_t> motionEntries_;
    /// The instances whose tracks take this frame's bones once the entries
    /// have read the previous ones.
    std::vector<uint32_t> motionBonesDue_;
    MotionUploadRing motionRing_;
    MotionObjectPipeline motionObject_;
    VkPipeline particleReactivePipeline_ = VK_NULL_HANDLE;
    /// boneStepCount_ when prepareM2Particles last filled the runs.
    uint32_t particleRunsStep_ = UINT32_MAX;
    bool buildMotionPipelines(const MotionDrawContext& ctx);
    /// A particle's record (kParticleVertexFloats floats, read per instance)
    /// as m2_particle.vert takes it.
    static std::vector<VkVertexInputAttributeDescription> particleVertexAttributes();
};

} // namespace rendering
} // namespace wowee
