#pragma once

#include "rendering/memory_report.hpp"

#include "audio/zone_ambience.hpp"
#include "rendering/frustum.hpp"
#include "rendering/liquid_place.hpp"
#include "rendering/minimap_indoor.hpp"
#include "rendering/wmo_portal_walk.hpp"
#include "rendering/collision_cell_lists.hpp"
#include "rendering/collision_geometry.hpp"
#include "rendering/collision_facets.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/spatial_grid.hpp"
#include "rendering/shadow_params.hpp"
#include "rendering/motion_vectors.hpp"

#include "pipeline/blp_loader.hpp"
#include "pipeline/grass_clearing.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_doodad_light.hpp"
#include "rendering/rt_glow.hpp"
#include "rendering/rt_light_storey.hpp"
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <glm/ext/vector_uint4_sized.hpp>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <vector>
#include <string>
#include <optional>
#include <limits>
#include <future>
#include <algorithm>

namespace wowee {
namespace pipeline {
    struct WMOModel;
    struct WMOGroup;
    class AssetManager;
}

namespace rendering {

class Camera;
class Frustum;
class M2Renderer;
class RtScene;
namespace rt_lights { struct PointLight; }
class VkContext;
class VkTexture;

/**
 * WMO (World Model Object) Renderer (Vulkan)
 *
 * Renders buildings, dungeons, and large structures from WMO files.
 * Features:
 * - Multi-material rendering
 * - Batched rendering per group
 * - Frustum culling
 * - Portal visibility (future)
 */
class WMORenderer {
public:
    WMORenderer();
    ~WMORenderer();

    /**
     * Initialize renderer (Vulkan)
     * @param ctx Vulkan context
     * @param perFrameLayout Descriptor set layout for set 0 (per-frame UBO)
     * @param assetManager Asset manager for loading textures (optional)
     */
    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                    pipeline::AssetManager* assetManager = nullptr);

    /**
     * Cleanup GPU resources
     */
    void shutdown();

    /**
     * Set M2 renderer for hierarchical transform updates (doodads follow parent WMO)
     */
    void setM2Renderer(M2Renderer* renderer) { m2Renderer_ = renderer; }

    /// Where loaded models register their geometry for the ray traced lighting.
    void setRtScene(RtScene* scene) { rtScene_ = scene; }
    /// Bring the scene's instances in line with this renderer's: added,
    /// moved, hidden and removed. Once a frame, and only while the lighting
    /// is on; one pass over the instances is cheaper than hooking every one
    /// of the half-dozen ways they change. A transport, and anything else
    /// seen to move, is one of the scene's dynamic instances.
    void syncRtScene();
    /// The ray tracing switched on: every loaded model registered again,
    /// from its own data; off: every one let go of (RtScene keeps none).
    void onRtActive(bool on);
    /// The omni lights (MOLT) of the instances near `eye`, placed in the
    /// world: lamps, braziers; and what of them glows (ModelData::glows):
    /// glow cards and lava outside. None of it depends on the hour.
    void collectRtLights(const glm::vec3& eye, float range, std::vector<rt_lights::PointLight>& out) const;
    /// The light's window level this frame (0..1, wmo_sidn.hpp), which the
    /// windows' glow lights by.
    void setRtWindowLevel(float level) { rtWindowLevel_ = level; }
    /// The storey of a building's light at `world` (rt_light_storey.hpp):
    /// from the floor straight below it to the face straight above it, in
    /// world z, in the buildings whose boxes hold it - the highest floor and
    /// the lowest ceiling where they nest. None outside every building, or
    /// with no floor below.
    std::optional<rt_light_storey::Storey> lightStorey(const glm::vec3& world) const;

    /**
     * Load WMO model and create GPU resources
     * @param model WMO model with geometry data
     * @param id Unique identifier for this WMO instance
     * @return True if successful
     */
    bool loadModel(const pipeline::WMOModel& model, uint32_t id);

    enum class ModelLoadResult { Complete, InProgress, Failed };

    /// Upload a model a few groups at a time. InProgress means call again with
    /// the same arguments; a single large model can otherwise take over a
    /// hundred milliseconds, which lands as a visible hitch when terrain
    /// streaming finalises a tile.
    ModelLoadResult loadModelIncremental(const pipeline::WMOModel& model, uint32_t id, float budgetMs);

    /**
     * Check if a WMO model is currently resident in the renderer
     * @param id WMO model identifier
     */
    bool isModelLoaded(uint32_t id) const;
    /// Whether this instance's model has finished uploading its groups, and so
    /// whether a failed floor query means "nothing under you" rather than "not
    /// loaded yet". The two need telling apart: a rider held in place waiting
    /// for collision that is already there waits forever.
    bool instanceHasCollisionGeometry(uint32_t instanceId) const;

    /**
     * Check if a WMO instance is still live in the renderer. Owners that cache
     * instance IDs use this to detect an instance dropped underneath them
     * (e.g. by a renderer-wide clear) instead of addressing a dead handle.
     * @param instanceId Instance identifier returned by createInstance
     */
    bool hasInstance(uint32_t instanceId) const;

    /**
     * Unload WMO model and free GPU resources
     * @param id WMO model identifier
     */
    void unloadModel(uint32_t id);

    /**
     * Create a WMO instance in the world
     * @param modelId WMO model to instantiate
     * @param position World position
     * @param rotation Rotation (euler angles in radians)
     * @param scale Uniform scale
     * @return Instance ID
     */
    uint32_t createInstance(uint32_t modelId, const glm::vec3& position,
                           const glm::vec3& rotation = glm::vec3(0.0f),
                           float scale = 1.0f);

    /**
     * Update the world position of an existing instance (e.g., for transports)
     * @param instanceId Instance to update
     * @param position New world position
     */
    void setInstancePosition(uint32_t instanceId, const glm::vec3& position);

    /**
     * Update the full transform of an existing instance (for moving transports)
     * @param instanceId Instance to update
     * @param transform World transform matrix
     */
    void setInstanceTransform(uint32_t instanceId, const glm::mat4& transform);
    /// Drawn moved by `delta` (world space) on top of its transform, its
    /// doodads too - a ship's ride on the waves (Renderer::updateWaveRide) -
    /// and nothing else: its collision, the floor it gives and every query
    /// stay where the transform puts it. Identity for none.
    void setInstanceVisualDelta(uint32_t instanceId, const glm::mat4& delta);

    /// Mark an instance as a moving transport. Its collision still answers the
    /// static-world floor query (you walk onto a hull, you stand on a lift), but
    /// only when the deck is genuinely underfoot - see getFloorHeight. Idempotent;
    /// safe on every register.
    void setInstanceIsTransport(uint32_t instanceId, bool isTransport);

    /// Take an instance out of the world without unloading it.
    ///
    /// A cross-continent transport is one object on a route that spans two
    /// maps: for half its cycle the Undercity zeppelin is over Howling Fjord
    /// and is not here at all. Its hull holds still on this map's slice while
    /// it is away, so without this it would sit invisible-but-solid over the
    /// tower, and a player could stand on a zeppelin that is on another
    /// continent. Hidden instances are skipped by drawing and by every spatial
    /// query, which is where collision comes from.
    void setInstanceHidden(uint32_t instanceId, bool hidden);
    /// An instance's world box as it stands (its look's groups, its
    /// placement); false for none.
    bool getInstanceWorldBounds(uint32_t instanceId, glm::vec3& outMin, glm::vec3& outMax) const;
    /// The instance's placement, null where there is no such instance.
    [[nodiscard]] std::optional<glm::mat4> getInstanceModelMatrix(uint32_t instanceId) const;
    /// Whether a face of this owner (gatherCollisionFacets) at this place
    /// may be the instance's: of its file, and within its bounds.
    [[nodiscard]] bool instanceHasFace(uint32_t instanceId, uint32_t owner, const glm::vec3& at) const;
    /// The game object highlight. One at a time: clear, then set.
    void setInstanceHighlight(uint32_t instanceId, bool on);
    void clearInstanceHighlights();

    /**
     * Add doodad (child M2) to WMO instance
     * @param instanceId WMO instance to add doodad to
     * @param m2InstanceId M2 instance ID of the doodad
     * @param localTransform Local transform relative to WMO origin
     */
    void addDoodadToInstance(uint32_t instanceId, uint32_t m2InstanceId, const glm::mat4& localTransform);
    /// A doodad (MODD index `doodadIndex`) the building placed as its own M2
    /// instance: one of its rooms alone (MODR) is drawn only where such a
    /// room is seen (updateRoomDoodads). Others are left as they are.
    void addRoomDoodad(uint32_t instanceId, uint32_t m2InstanceId, uint32_t doodadIndex);
    /// Once a frame, before the M2s are drawn: shows or hides each room's
    /// doodad by whether its room is seen from the camera (U14,
    /// wmo_portal_walk::groupsSeen / doodadSeen).
    void updateRoomDoodads(const Camera& camera);

    // Forward declare DoodadTemplate for public API
    struct DoodadTemplate {
        std::string m2Path;
        glm::mat4 localTransform;
        // A doodad of an interior group, lit by its MODD colour
        // (pipeline::wmo_doodad_light).
        bool interiorLit = false;
        glm::vec3 interiorAmbient{0.0f};
        glm::vec3 interiorDirect{0.0f};
    };

    /**
     * Get doodad templates for a WMO model
     * @param modelId WMO model ID
     * @return Vector of doodad templates (empty if no doodads or model not found)
     */
    /// How many doodads an instance has.
    [[nodiscard]] size_t instanceDoodadCount(uint32_t instanceId) const;
    /// A transport's doodads: only those with `onlyWith` among their own
    /// sequences (the hull's machinery, not its benches and lamps) play
    /// `animationId` - once and then `thenAnimationId` looping when one is
    /// given (>= 0), else looping, from the one at `from` on. Returns how many
    /// doodads the instance has.
    size_t setInstanceShipDoodadAnimation(uint32_t instanceId, uint32_t onlyWith, uint32_t animationId,
                                          int thenAnimationId, size_t from = 0);
    /// The first such doodad's M2 instance, for a trace of what it plays; 0 if none.
    [[nodiscard]] uint32_t firstDoodadWithAnimation(uint32_t instanceId, uint32_t animationId) const;
    const std::vector<DoodadTemplate>* getDoodadTemplates(uint32_t modelId) const;

    /**
     * Remove WMO instance
     * @param instanceId Instance to remove
     */
    void removeInstance(uint32_t instanceId);
    /**
     * Remove multiple WMO instances with a single spatial-index rebuild.
     */
    void removeInstances(const std::vector<uint32_t>& instanceIds);

    /**
     * Remove all instances
     */
    void clearInstances();

    /**
     * Clear all instances, loaded models, and texture cache (for map transitions)
     */
    void clearAll();

    /**
     * Render all WMO instances (Vulkan)
     * @param cmd Command buffer to record into
     * @param perFrameSet Per-frame descriptor set (set 0)
     * @param camera Camera for frustum culling
     */
    /** Pre-update mutable state (frame ID, material UBOs) on main thread before parallel render. */
    void prepareRender();
    /// viewerPos is the character; portal culling seeds from it as well as from
    /// the camera, because at a doorway the two stand in different groups and
    /// neither alone is reliably the right place to start.
    ///
    /// The blended batches are drawn among the opaque ones, group by group, as
    /// the client draws them - unless gbuffer, when the opaque ones are drawn
    /// into the ray traced lighting's G-buffer pass and the blended are kept
    /// for renderBlended, which draws them after its trace.
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                const glm::vec3* viewerPos = nullptr, bool gbuffer = false);
    /// The buildings' part of the motion pass (MotionVectorPass), only while
    /// a temporal upscaler is on: a building drawn this frame that moved
    /// since the previous frame - a ship, a zeppelin, a lift - again with both
    /// frames' transform. Main thread, after the scene is recorded.
    void recordMotion(const MotionDrawContext& ctx);
    /// What recordMotion keeps, dropped at shutdown.
    void releaseMotion();
    /// What it remembers of the frames, dropped while no upscaler wants it.
    void forgetMotion();
    /// The ground under the camera, where there is some (no hole), for
    /// whether the camera is in a room or on the ground over one.
    void setCameraGround(std::optional<float> z) { cameraGround_ = z; }
    [[nodiscard]] const std::optional<float>& cameraGround() const { return cameraGround_; }
    /// For scripted runs (__WoweeTestWmoExterior): whether a camera in a room
    /// hides the outside at all, and what that came to in the last frame, one
    /// entry per building it was in a room of.
    static inline bool testExteriorRule = true;
    static inline bool testExteriorTrace = false;
    [[nodiscard]] const std::string& lastExteriorCull() const { return lastExteriorCull_; }

    /// The blended batches the last render(gbuffer) kept, in its order.
    void renderBlended(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);

    /**
     * Initialize shadow pipeline (Phase 7)
     */
    [[nodiscard]] bool initializeShadow(VkRenderPass shadowRenderPass);

    /**
     * Render depth-only for shadow casting
     */
    void renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                      const glm::vec3& shadowCenter = glm::vec3(0), float shadowRadius = 1e9f);
    /// Once a frame before the cascades: the alpha-keyed batches' texture
    /// sets of this frame in flight start over (their pool is reset).
    void beginShadowFrame(uint32_t frameIndex);

    /**
     * Get number of loaded models
     */
    void recreatePipelines();
    /// The four main-pass pipelines, which initialize() and
    /// recreatePipelines() both need and each used to describe.
    bool buildMainPassPipelines(VkDevice device,
                                wowee::rendering::VkShaderModule& vertShader,
                                wowee::rendering::VkShaderModule& fragShader);
    bool isInitialized() const { return initialized_; }
    uint32_t getModelCount() const { return loadedModels.size(); }

    /**
     * Get number of active instances
     */
    uint32_t getInstanceCount() const { return instances.size(); }
    size_t getLoadedModelCount() const { return loadedModels.size(); }
    /// The memory it holds, by owner, for /mem.
    void memoryReport(std::vector<MemoryEntry>& out) const;

    /**
     * Remove models that have no instances referencing them
     * Call periodically to free GPU memory
     */
    void cleanupUnusedModels();

    /**
     * Get total triangle count (all instances)
     */
    uint32_t getTotalTriangleCount() const;

    /**
     * Get total draw call count (last frame)
     */
    uint32_t getDrawCallCount() const { return lastDrawCalls; }

    /**
     * Normal mapping settings
     */
    // Turning it on also fills in the textures cached while it was off
    // (processNormalMapBackfill).
    void setNormalMappingEnabled(bool enabled) { normalMappingEnabled_ = enabled; materialSettingsDirty_ = true; normalMapBackfillScan_ = true; }
    void setNormalMapStrength(float s) { normalMapStrength_ = s; materialSettingsDirty_ = true; }
    bool isNormalMappingEnabled() const { return normalMappingEnabled_; }
    float getNormalMapStrength() const { return normalMapStrength_; }

    /**
     * Enable/disable wireframe rendering
     */
    void setWireframeMode(bool enabled) { wireframeMode = enabled; }

    /**
     * Enable/disable frustum culling
     */
    void setFrustumCulling(bool enabled) { frustumCulling = enabled; }

    /**
     * Enable/disable portal-based visibility culling
     */
    void setPortalCulling(bool enabled) { portalCulling = enabled; }
    bool isPortalCullingEnabled() const { return portalCulling; }

    /**
     * Enable/disable distance-based group culling
     */
    void setDistanceCulling(bool enabled, float maxDistance = 500.0f) {
        distanceCulling = enabled;
        maxGroupDistance = maxDistance;
        maxGroupDistanceSq = maxDistance * maxDistance;
    }
    bool isDistanceCullingEnabled() const { return distanceCulling; }
    float getMaxGroupDistance() const { return maxGroupDistance; }
    void setViewDistance(float distance) { viewDistance_ = std::clamp(distance, 183.33333f, 1583.3334f); }

    /**
     * Get number of groups culled by portals last frame
     */
    uint32_t getPortalCulledGroups() const { return lastPortalCulledGroups; }

    /**
     * Get number of groups culled by distance last frame
     */
    uint32_t getDistanceCulledGroups() const { return lastDistanceCulledGroups; }
    /// Groups the last render() left out as wholly outside its frustum.
    uint32_t getFrustumCulledGroups() const { return lastFrustumCulledGroups; }

    /**
     * Enable/disable GPU occlusion query culling (stubbed in Vulkan)
     */
    void setOcclusionCulling(bool /*enabled*/) { /* stubbed */ }
    bool isOcclusionCullingEnabled() const { return false; }

    /**
     * Get number of groups culled by occlusion queries last frame
     */
    uint32_t getOcclusionCulledGroups() const { return 0; }

    // Lighting/fog/shadow are now in the per-frame UBO; these are no-ops for API compat
    void setFog(const glm::vec3& /*color*/, float /*start*/, float /*end*/) {}
    void setLighting(const float /*lightDir*/[3], const float /*lightColor*/[3],
                     const float /*ambientColor*/[3]) {}
    void setShadowMap(uint32_t /*depthTex*/, const glm::mat4& /*lightSpace*/) {}
    void clearShadowMap() {}

    /**
     * Get floor height at a GL position via ray-triangle intersection.
     * @param outNormalZ If not null, receives the Z component of the floor surface normal
     *                   (1.0 = flat, 0.0 = vertical). Useful for slope walkability checks.
     */
    /// The floor under (glX, glY), searching at or below glZ. By default it
    /// returns the highest such floor, which is the step-up behaviour. Pass
    /// `referenceZ` (the querier's actual feet height) to instead get the floor
    /// closest to the feet - which is what keeps a player standing on the lower
    /// of two stacked floors under an overhang, rather than being snapped up to
    /// the level above them. The triangles a blob shadow is laid on from the
    /// buildings in a world box: each group's collision triangles that reach it
    /// and face up, less those flagged 0x08. World-space corners, three to a
    /// triangle.
    void gatherBlobShadowGround(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                std::vector<glm::vec3>& out) const;
    /// The buildings' faces for the movement sweep: every face of a shown
    /// instance's groups the box reaches, whichever way it faces, but a group
    /// flagged 0x80 and a detail face (collision_facets.hpp). At most 0x2000 a
    /// query, as the client keeps.
    void gatherCollisionFacets(const glm::vec3& boxMin, const glm::vec3& boxMax,
                               std::vector<collision::Facet>& out) const;
    /// With `outGroundType`, the TerrainType id of the floor found (its
    /// triangle's MOMT ground type), or -1. `reportMiss` false: no "No WMO
    /// floor" report when a building covers the spot and nothing is found - for
    /// a probe where finding nothing is an ordinary answer rather than
    /// something to fall through.
    std::optional<float> getFloorHeight(float glX, float glY, float glZ,
                                        float* outNormalZ = nullptr,
                                        float referenceZ =
                                            std::numeric_limits<float>::quiet_NaN(),
                                        int32_t* outGroundType = nullptr,
                                        bool reportMiss = true) const;

    /** Query floor collision from one moving WMO instance. */
    /// The planes of an instance's model's convex volume (MCVP), in the model's
    /// own space - a transport's hold on its passengers. False for an instance
    /// or model not loaded; true with no planes for a model that has none.
    bool getInstanceConvexVolume(uint32_t instanceId, std::vector<glm::vec4>& outPlanes) const;

    std::optional<float> getInstanceFloorHeight(uint32_t instanceId,
                                                float glX, float glY, float glZ,
                                                float* outNormalZ = nullptr) const;

    /**
     * Append the 2D footprints of instances touching the given window, for
     * the grass generator's clearings - grass grows short and sparse beside
     * a building the way it does beside a road. Per-group boxes rather than
     * the instance's outer bounds: a keep's outer box swallows its own
     * courtyards, and a courtyard is exactly where grass belongs.
     */
    void collectGrassClearings(float minX, float minY, float maxX, float maxY,
                               std::vector<pipeline::GrassClearingSource>& out) const;

    /**
     * Check wall collision and adjust position
     * @param from Starting position
     * @param to Desired position
     * @param adjustedPos Output adjusted position (pushed away from walls)
     * @param insideWMO If true, use tighter collision for indoor precision
     * @return true if collision occurred
     */
    bool checkWallCollision(const glm::vec3& from, const glm::vec3& to, glm::vec3& adjustedPos, bool insideWMO = false) const;

    /// Whether solid WMO geometry stands between two points - a sight line
    /// rather than a step, so no player radius and no step height. See the
    /// definition for why checkWallCollision cannot answer this.
    bool segmentBlocked(const glm::vec3& from, const glm::vec3& to) const;
    /// How far from `from` to `to` (0..1) the first WMO collision face is,
    /// either side, as the world's intersect asks with 0x120111: every group,
    /// no detail face. `skipFaces` is the mask the client makes of the trace's
    /// flags (pointer_pick::buildingFaceMask): 0x04 for 0x120111, 0x08 for the
    /// weather's 0x220122, 0x108 for the pointer's 0x1000124 (0x100: no face
    /// whose material blends). `hitInstanceId`: the building met, left alone
    /// where none is.
    [[nodiscard]] std::optional<float> segmentHit(const glm::vec3& from, const glm::vec3& to,
                                                  uint32_t skipFaces = 0x04,
                                                  uint32_t* hitInstanceId = nullptr) const;

    /**
     * Check if a position is inside any WMO
     * @param outModelId If not null, receives the model ID of the WMO
     * @return true if inside a WMO
     */
    bool isInsideWMO(float glX, float glY, float glZ, uint32_t* outModelId = nullptr) const;

    /**
     * Check if a position is inside an interior WMO group (flag 0x2000).
     * Used to dim M2 lighting for doodads placed indoors.
     */
    bool isInsideInteriorWMO(float glX, float glY, float glZ) const;

    /// The fog of the WMO interior the camera is in, as the client finds it:
    /// the first group around `pos` that is neither exterior nor exterior-lit
    /// (flags 0x48), the model's fog 0 lerped toward each of that group's fog
    /// spheres the camera is within, farthest first, and how far the camera is
    /// from the way out - the client walks portals to an exterior group; this
    /// is the straight distance to the nearest portal of the group that opens
    /// onto one.
    struct InteriorFog {
        float end = 0.0f;           ///< yards
        float startScalar = 0.0f;   ///< start as a fraction of end
        glm::vec3 color{0.0f};
        float liquidEnd = 0.0f;     ///< the second fog, for the camera in liquid
        float liquidStartScalar = 0.0f;
        glm::vec3 liquidColor{0.0f};
        uint32_t flags = 0;         ///< MFOG flags
        float distanceInside = 0.0f;
    };
    [[nodiscard]] std::optional<InteriorFog> interiorFogAt(const glm::vec3& pos) const;

    /// The WMO floor a world object's floor search meets: the first triangle
    /// straight from `start` to `endZ`, across every WMO there, passing over
    /// groups with 0x80, 0x10000 or 0x400000. `light` is what the object is lit
    /// by when that is an interior group's floor with vertex colours
    /// (pipeline::wmo_doodad_light::unitLight of the colour there), none on an
    /// exterior or exterior-lit group's floor - the zone's light then. On a
    /// transition face the floor's alpha says how far toward the outside's
    /// light it is (FloorLight::towardOutside).
    struct ObjectFloor {
        float z = 0.0f;
        std::optional<pipeline::wmo_doodad_light::FloorLight> light;
    };
    [[nodiscard]] std::optional<ObjectFloor> floorAlong(const glm::vec3& start, float endZ) const;

    /// Works out which groups are drawn in the camera's interior pass
    /// (pipeline::wmo_doodad_light::interiorPassGroups): a walk through the
    /// portals from the groups the camera is in, through those it can see
    /// (`frustum`, or every portal when null). Once a frame, before the lights
    /// and the draw.
    void updateInteriorPass(const glm::vec3& cameraPos, const Frustum* frustum);
    /// Whether a point is in a group drawn in that pass: what sets an object's
    /// 0x8000, and the camera's fog colour with it.
    [[nodiscard]] bool inInteriorPass(const glm::vec3& pos) const;
    /// Whether a building's group is drawn in that pass: the group's own 0x8000
    /// clear, which also gives its liquid the camera's fog.
    [[nodiscard]] bool groupInInteriorPass(uint32_t instanceId, uint32_t group) const;

    using GroupRef = minimap_indoor::GroupRef;
    struct GroupAlong {
        GroupRef ref;
        /// How far along the line it was met, in yards.
        float dist = 0.0f;
    };
    /// The groups an object is linked to: the group of the first face going
    /// straight from `start` to `endZ` that collides, and of the first that is
    /// drawn - floorAlong's faces and groups. Of buildings in the world only.
    /// Whether the ground is nearer is the caller's to say.
    struct Links {
        std::optional<GroupAlong> collides;
        std::optional<GroupAlong> drawn;
    };
    [[nodiscard]] Links linksAlong(const glm::vec3& start, float endZ) const;
    /// The groups the client asks for liquid when a unit is in none: of each
    /// shown building whose box holds the point, the groups not flagged 0x2000
    /// whose own box holds it, in the building's order.
    void exteriorGroupsHolding(const glm::vec3& world, std::vector<GroupRef>& out) const;
    /// The group the camera is in: the building's, else the transport's; none
    /// outside and none in an exterior group. `ground`: the terrain's height
    /// there.
    [[nodiscard]] std::optional<GroupRef> cameraGroupAt(const glm::vec3& cameraPos,
                                                        const std::optional<float>& ground) const;
    /// The LiquidType of a group that is liquid throughout
    /// (liquid_place::groupFilled), 0 of any other.
    [[nodiscard]] uint32_t filledLiquidType(const GroupRef& ref) const;
    /// Whether any model loaded so far has such a group.
    [[nodiscard]] bool filledGroupsLoaded() const { return filledGroupsLoaded_; }
    /// For the collision port's floor debug line: every building face
    /// straight from `start` down to `endZ`, nearest first, as
    /// "wmoId/group/MOGPflags/MOPY@z" (no face filter, no group skipped).
    [[nodiscard]] std::string describeFacesAlong(const glm::vec3& start, float endZ) const;
    /// The group the area of a place is read from: the first face from `start`
    /// to `endZ` that is not detail, of any group, of buildings in the world
    /// that are not moved about.
    [[nodiscard]] std::optional<GroupAlong> areaGroupAlong(const glm::vec3& start, float endZ) const;
    /// What WMOAreaTable is asked about a group with: the building's WMOID,
    /// the placement's name set and MOGP's group id; and MOGI's flags, and
    /// whether its building is a moving one (a transport, the client's 0x400).
    struct GroupArea {
        uint32_t wmoId = 0;
        uint32_t nameSet = 0;
        int32_t areaGroupId = 0;
        uint32_t flags = 0;
        bool dynamic = false;
    };
    [[nodiscard]] std::optional<GroupArea> groupArea(const GroupRef& ref) const;

    /// The building the indoor minimap is drawn from, from the groups the
    /// player is linked to (`links`, in order) and the area of `radius` about
    /// `pos`: the groups through the portals that reach it
    /// (minimap_indoor::connectedGroups), or the building's own pictures
    /// (minimap_indoor::buildingPictures). None outdoors, and none for a
    /// building whose name is not known.
    [[nodiscard]] std::optional<minimap_indoor::Scene>
    indoorMinimapAt(const glm::vec3& pos, float radius, const std::vector<GroupRef>& links) const;
    /// What the liquid's sound asks for with the player at `pos` linked to
    /// `links`: the buildings' groups the portal walk from each link meets, in
    /// order and as often as it meets them, and whether the ground's liquid is
    /// asked for too.
    struct LiquidSources {
        bool ground = true;
        std::vector<GroupRef> groups;
    };
    [[nodiscard]] LiquidSources liquidSourcesAt(const glm::vec3& pos, const std::vector<GroupRef>& links) const;
    /// WMOAreaTable's rows, which decide what is indoors. Not owned; null for
    /// none.
    void setAreaRows(const minimap_indoor::AreaRows* table) { areaRows_ = table; }
    /// The ADT placement's name set (MODF), for WMOAreaTable.
    void setInstanceNameSet(uint32_t instanceId, uint32_t nameSet);
    /// The building and interior group `pos` stands in, as the minimap tells
    /// one indoor area from another: none outside or in a group open to the
    /// sky.
    struct IndoorArea {
        uint32_t instanceId = 0;
        uint32_t group = 0;
    };
    [[nodiscard]] std::optional<IndoorArea> indoorAreaAt(const glm::vec3& pos) const;
    /// Changes whenever the set of those groups does.
    [[nodiscard]] uint64_t interiorPassGeneration() const { return interiorPassGeneration_; }
    /// Changes whenever a WMO instance is added or removed: what was found
    /// (or not) on the floors below the world's objects may have changed with
    /// it (CharacterRenderer::refreshInteriorLights,
    /// M2Renderer::refreshGameObjectLights).
    [[nodiscard]] uint64_t instanceGeneration() const { return instanceGeneration_; }
    /// The world bounds of each instance added or removed since the last
    /// call, moved into `out` (cleared first): what caches the ground under
    /// the buildings (the weather's heights) asks those places again.
    void takeChangedBounds(std::vector<std::pair<glm::vec3, glm::vec3>>& out) {
        out.clear();
        out.swap(changedBounds_);
    }
    /// The same boxes, kept apart for the ray traced lights' storey cache
    /// (Renderer::recordRtLighting): it forgets only the lights inside them
    /// rather than every light at each instance added or removed anywhere.
    void takeStoreyChangedBounds(std::vector<std::pair<glm::vec3, glm::vec3>>& out) {
        out.clear();
        out.swap(storeyChangedBounds_);
    }

    /**
     * Raycast against WMO bounding boxes for camera collision
     * @param origin Ray origin (e.g., character head position)
     * @param direction Ray direction (normalized)
     * @param maxDistance Maximum ray distance to check
     * @return Distance to first intersection, or maxDistance if no hit
     */
    float raycastBoundingBoxes(const glm::vec3& origin, const glm::vec3& direction, float maxDistance) const;
    /// The building faces the camera collides with (the same as
    /// raycastBoundingBoxes takes: not hidden, in the collision focus, MOPY
    /// 0x02 clear, not degenerate) whose bounds touch the box, appended as
    /// world-space triangles (three points each) - for the camera's box sweep.
    void gatherCameraTriangles(const glm::vec3& boxMin, const glm::vec3& boxMax,
                               std::vector<glm::vec3>& out) const;
    /// WOWEE_CAMCOL_DIAG: every building face the segment crosses, nearest
    /// first, unfiltered, as "dist:wmoId/group/MOPY/mat/texture".
    [[nodiscard]] std::string describeRay(const glm::vec3& origin, const glm::vec3& direction, float maxDistance) const;
    /// WOWEE_CAMCOL_DIAG: every building face, unfiltered, that crosses the
    /// quad a, b, c, d (the near plane's rectangle), as
    /// "wmoId/group/MOPY/texture/camera-gathered".
    [[nodiscard]] std::string describeQuad(const glm::vec3& a, const glm::vec3& b, const glm::vec3& c,
                                           const glm::vec3& d) const;

    /**
     * Limit expensive collision/raycast queries to objects near a focus point.
     */
    void setCollisionFocus(const glm::vec3& worldPos, float radius);

    void resetQueryStats();
    double getQueryTimeMs() const { return queryTimeMs; }
    uint32_t getQueryCallCount() const { return queryCallCount; }

    /**
     * Update the tracked active WMO group based on player position.
     * Called at low frequency (every ~10 frames or on significant movement).
     */
    void updateActiveGroup(float glX, float glY, float glZ);

    // The map loaded now.
    void setMapName(const std::string& name) { mapName_ = name; }
    const std::string& getMapName() const { return mapName_; }

    // Pre-decoded BLP cache: set before calling loadModel() to skip main-thread BLP decode
    void setPredecodedBLPCache(std::unordered_map<std::string, pipeline::BLPImage>* cache) { predecodedBLPCache_ = cache; }

    // Normal map pixels may be generated by terrain workers alongside the
    // decoded diffuse textures. loadTexture() then only performs the bounded GPU
    // upload while building the WMO model on the main thread.
    void setPredecodedNormalMapCache(std::unordered_map<std::string, pipeline::BLPImage>* cache) {
        predecodedNormalMapCache_ = cache;
    }
    static pipeline::BLPImage generateNormalMapPixels(
        const uint8_t* pixels, uint32_t width, uint32_t height);

    /**
     * Normal maps for cached textures that went without one, made off the
     * render thread and bound into the batches already built over them.
     *
     * A texture is cached once for the session. One cached while normal
     * mapping was off - every building of the first world
     * load, which happened before the saved setting was applied - or one
     * loaded during streaming that the terrain worker had not prepared, kept
     * the flat map for good, and the batches built over it bound that.
     *
     * Called from the frame's update, outside command recording: it uploads.
     */
    void processNormalMapBackfill();

    // Defer normal map generation during streaming to avoid CPU stalls
    void setDeferNormalMaps(bool defer) { deferNormalMaps_ = defer; }

private:
    float rtWindowLevel_ = 0.0f;  ///< setRtWindowLevel
    // WMO material UBO - matches WMOMaterial in wmo.frag.glsl
    struct WMOMaterialUBO {
        int32_t hasTexture;        // 0
        int32_t alphaTest;         // 4
        int32_t outsideLight;      // 8: a transition batch's first pass, the client's mode (BatchLight)
        int32_t insideLight;       // 12: its second pass, or the only one
        float specularIntensity;   // 16
        int32_t transition;        // 20: a transition batch, its two passes blended by the output alpha
        int32_t enableNormalMap;   // 24
        float normalMapStrength;   // 28 (0=flat, 1=full, 2=exaggerated)
        int32_t fogs;              // 32: per pass, bits 0-1 the first and 2-3 the second: 0 none, 1 the zone's, 2 the group's inside fog
        float wmoAmbientR;         // 36 (interior ambient color R)
        float wmoAmbientG;         // 40 (interior ambient color G)
        float wmoAmbientB;         // 44 (interior ambient color B)
        int32_t unifiedPath;        // 48: MOHD flag 0x2, the MapObjU* programs
        int32_t hasVertexColors;    // 52: 0 no MOCV, 1 as the MOCV has them (MOHD 0x8), 2 as the client left them
        int32_t shadowed;           // 56: bit 0 the first pass samples the sun's shadow map, bit 1 the second
        int32_t program;            // 60: the pixel program (wmo_doodad_light::SurfaceProgram)
        float alphaRef;             // 64: the alpha test's reference, 0 for none
        float sidnR;                // 68: MOMT sidnColor where flag 0x10, else 0 (wmo_sidn.hpp)
        float sidnG;                // 72
        float sidnB;                // 76
    };  // 80 bytes total

    /// What a group's draw pushes to wmo.frag after the model matrix:
    /// interiorPass 1 when the group is drawn in the camera's interior pass
    /// (wmo_doodad_light::interiorPassGroups), whose interior batches the
    /// client fogs in the camera's colour. The vertex stage's push: the model
    /// matrix.
    struct WMOInstancePush {
        glm::mat4 model{1.0f};
    };
    struct WMOGroupPush {
        int32_t interiorPass = 0;
        int32_t highlight = 0;  ///< the light's ambient added into c29
        /// 1 for a group of a building's inside (wmo_doodad_light::
        /// isInteriorGroup), wherever the camera is: what the traced interior
        /// shade goes by (rtInteriorShade), so a room looks the same seen
        /// through its door as from within.
        int32_t interiorGroup = 0;
        int32_t pad = 0;
    };

    /**
     * WMO group GPU resources
     */
    struct GroupResources {
        ::VkBuffer vertexBuffer = VK_NULL_HANDLE;
        VmaAllocation vertexAlloc = VK_NULL_HANDLE;
        ::VkBuffer indexBuffer = VK_NULL_HANDLE;
        VmaAllocation indexAlloc = VK_NULL_HANDLE;
        uint32_t indexCount = 0;
        uint32_t vertexCount = 0;
        glm::vec3 boundingBoxMin;
        glm::vec3 boundingBoxMax;

        uint32_t groupFlags = 0;
        /// The group's own number (MOGI's index), which WMOAreaTable's rows,
        /// the minimap's pictures and the portals go by. Not this one's place
        /// in ModelData::groups: an empty group is not kept there.
        uint32_t groupIndex = 0;
        bool neverReached = false;   // pipeline::wmoGroupNeverReached
        bool farShell = false;       // pipeline::wmoGroupFarShell
        bool allUntextured = false;  // True if ALL batches use fallback white texture (collision/placeholder group)

        // Material batches (start index, count, material ID)
        struct Batch {
            uint32_t startIndex;   // First index in EBO
            uint32_t indexCount;   // Number of indices to draw
            uint8_t materialId;    // Material/texture reference
            /// One of MOGP's first transBatchCount batches, drawn as a blend of
            /// the outside and inside light.
            bool transition = false;
            /// One of the intBatchCount that follow them.
            bool interior = false;
        };
        std::vector<Batch> batches;

        // Pre-merged batches for efficient rendering (computed at load time)
        struct MergedBatch {
            VkTexture* texture = nullptr;   // from cache, NOT owned
            VkTexture* normalHeightMap = nullptr;  // generated from diffuse, NOT owned
            VkDescriptorSet materialSet = VK_NULL_HANDLE;  // set 1
            ::VkBuffer materialUBO = VK_NULL_HANDLE;
            VmaAllocation materialUBOAlloc = VK_NULL_HANDLE;
            bool hasTexture = false;
            bool alphaTest = false;
            bool unlit = false;
            bool isTransparent = false;     // blendMode >= 2
            bool transition = false;        // Batch::transition
            bool unfogged = false;          // F_UNFOGGED (0x2), read only on a transition batch
            bool averaged = false;          // material flag 0x20 where the client reads it: light mode 2
            bool culled = true;             // back faces culled: MOMT flag 0x4 clear
            VkTexture* envTexture = nullptr;  // MOMT texture_2 for MapObjEnv/EnvMetal, NOT owned
            uint32_t surfaceKey = 0;        // the lights, fogs, shadows and program packed (WMOMaterialUBO)
            uint32_t sidn = 0;              // MOMT sidnColor where flag 0x10 (WMOMaterialUBO)
            // For multi-draw: store index ranges
            struct DrawRange { uint32_t firstIndex; uint32_t indexCount; };
            std::vector<DrawRange> draws;
        };
        std::vector<MergedBatch> mergedBatches;

        // Collision geometry (positions only, for floor raycasting)
        std::vector<glm::vec3> collisionVertices;
        /// The vertices' normals, for RtScene to tell a triangle's front.
        std::vector<glm::vec3> collisionNormals;
        /// And their first UVs, for its alpha-keyed batches' cutouts.
        std::vector<glm::vec2> collisionUVs;
        std::vector<uint16_t> collisionIndices;

        // 2D spatial grid for fast triangle lookup (built at load time).
        // Bins triangles by their XY bounding box into grid cells.
        static constexpr float COLLISION_CELL_SIZE = 4.0f;
        int gridCellsX = 0;
        int gridCellsY = 0;
        glm::vec2 gridOrigin;  // XY of bounding box min
        // Pre-classified triangle lists per cell (built at load time), cell
        // cellY * gridCellsX + cellX, each a list of triangle start indices in
        // triangle order. A cell's whole list is the two merged
        // (forEachMerged), so it is not kept a third time.
        CollisionCellLists cellFloorTriangles;  // abs(normal.z) >= 0.35
        CollisionCellLists cellWallTriangles;   // abs(normal.z) < 0.35

        // Pre-computed per-triangle Z bounds for fast vertical reject
        struct TriBounds { float minZ; float maxZ; };
        std::vector<TriBounds> triBounds;  // indexed by triStart/3

        // Pre-computed per-triangle normals (unit length, indexed by triStart/3)
        std::vector<glm::vec3> triNormals;

        // Per-collision-triangle MOPY flags (indexed by collision tri index, i.e. triStart/3)
        std::vector<uint8_t> triMopyFlags;
        /// And their MOPY material ids, for the ground a unit stands on
        /// (ModelData::materialGroundTypes).
        std::vector<uint8_t> triMaterials;
        /// An interior group's vertex colours (MOCV, rgba 0..255) as the
        /// client keeps them once loaded (wmo_doodad_light::loadedVertexColor),
        /// one per collision vertex, for the light a unit standing on it
        /// takes (floorAlong). Empty for the other groups.
        std::vector<glm::u8vec4> collisionColors;
        /// True when no triangle in this group blocks: no collision hull, and
        /// nothing rendered that is not detail. Detail never blocks, so such a
        /// group is walk-through in its entirety - which is a thing to be
        /// walked through only if it was meant to be, and Darkshore's bridges
        /// are 428 triangles of it.
        bool noBlockingTriangles = false;

        // Sized to numTriangles: the size of the bitset a query deduplicates
        // its triangles with, which is the querying thread's own
        // (gatherCellTriangles).
        mutable std::vector<uint8_t> triVisited;

        // Build the spatial grid from collision geometry
        void buildCollisionGrid();


        // Get triangle indices for a local-space XY range (for wall collision)
        /// The triangles of the cell lists that a query box reaches,
        /// deduplicated: floors, walls, or both (merged per cell into
        /// triangle order). The three queries below differ only in which.
        enum class CellKind : uint8_t { All, Floor, Wall };
        void gatherCellTriangles(CellKind kind,
                                 float minX, float minY, float maxX, float maxY,
                                 std::vector<uint32_t>& out) const;

        void getTrianglesInRange(float minX, float minY, float maxX, float maxY,
                                 std::vector<uint32_t>& out) const;

        // Get pre-classified floor/wall triangles in range
        void getFloorTrianglesInRange(float minX, float minY, float maxX, float maxY,
                                      std::vector<uint32_t>& out) const;
        void getWallTrianglesInRange(float minX, float minY, float maxX, float maxY,
                                     std::vector<uint32_t>& out) const;
    };

    /**
     * Portal data for visibility culling
     */
    using PortalData = wmo_portal_walk::Portal;
    using PortalRef = wmo_portal_walk::Ref;

    /**
     * Loaded WMO model data
     */
    struct ModelData {
        uint32_t id;
        std::vector<GroupResources> groups;
        glm::vec3 boundingBoxMin;
        glm::vec3 boundingBoxMax;
        glm::vec3 wmoAmbientColor{0.5f, 0.5f, 0.5f};  // From MOHD, used for interior lighting
        std::vector<pipeline::WMOLight> lights;        // MOLT, for the ray traced lighting
        /// What glows of it, for the ray traced lighting (rt_lights::glowLight):
        /// per exterior group, its additive batches where no MOLT light sits
        /// already (no windows, no unlit opaque ones). Gathered as its groups
        /// load.
        std::vector<rt_lights::GlowPatch> glows;
        /// An interior group's glow: in its baked colours, shadows only.
        std::vector<rt_lights::GlowPatch> bakedGlows;
        /// The windows (MOMT 0x10): sidnColor x texture, by the window level
        /// at draw time; animatedBatch 1 for an interior group's.
        std::vector<rt_lights::GlowPatch> windowGlows;
        uint32_t mohdFlags = 0;                        // MOHD flags (0x2: see floorAlong)
        bool isLowPlatform = false;

        // Doodad templates (M2 models placed in WMO, stored for instancing)
        // Uses the public DoodadTemplate struct defined above
        std::vector<DoodadTemplate> doodadTemplates;

        // Texture handles for this model (indexed by texture path order)
        std::vector<VkTexture*> textures;  // non-owning, from cache
        std::vector<std::string> textureNames;  // lowercase texture paths (parallel to textures)

        // Material texture indices (materialId -> texture index)
        std::vector<uint32_t> materialTextureIndices;

        // Material blend modes (materialId -> blendMode; 1 = alpha-test cutout)
        std::vector<uint32_t> materialBlendModes;

        // Material flags (materialId -> flags; 0x01 = unlit)
        std::vector<uint32_t> materialFlags;
        /// MOMT's ground type (materialId -> TerrainType id, +0x20).
        std::vector<uint32_t> materialGroundTypes;

        // MOMT's shader (materialId, the effect table's index)
        std::vector<uint32_t> materialShaders;
        /// MOMT sidnColor (+0x10) where the material has flag 0x10, else 0:
        /// what its windows are lit by at night (wmo_sidn.hpp).
        std::vector<uint32_t> materialSidn;

        // MOMT's texture_2 (materialId -> texture index, ~0u for none): the
        // map MapObjEnv and MapObjEnvMetal reflect.
        std::vector<uint32_t> materialEnvTextureIndices;

        // Portal visibility data
        std::vector<PortalData> portals;
        std::vector<glm::vec3> portalVertices;
        std::vector<PortalRef> portalRefs;
        // For each group: which portal refs belong to it (start index, count)
        std::vector<std::pair<uint16_t, uint16_t>> groupPortalRefs;
        /// Every group's flags as the portal walk reads them, by the group's
        /// own number: MOGI's, and 0x10000 from the group itself.
        std::vector<uint32_t> portalWalkFlags;
        /// By MODD index: the groups whose MODR lists the doodad.
        std::vector<std::vector<uint32_t>> doodadGroups;
        [[nodiscard]] wmo_portal_walk::Building portalWalk() const {
            return {portalVertices, portals, portalRefs, groupPortalRefs, portalWalkFlags};
        }
        /// For the indoor minimap: the name its pictures are filed under,
        /// every group as MOGI has it (by the group's own number, which the
        /// pictures and the portals use) and the groups past each one's
        /// portals.
        std::string minimapBase;
        std::vector<minimap_indoor::GroupInfo> minimapGroups;
        std::vector<std::vector<minimap_indoor::PortalLink>> minimapLinks;
        std::vector<std::vector<glm::vec3>> minimapPortals;
        /// Every group as the liquid's portal walk reads it.
        std::vector<audio::zone_ambience::WalkGroup> liquidWalk;
        /// Per group (its own number): the LiquidType of one that is liquid
        /// throughout, else 0.
        std::vector<uint32_t> filledLiquid;
        /// MOHD's WMOAreaTable WMOID.
        uint32_t wmoId = 0;
        // MFOG, and each group's four indices into it (0 = none)
        std::vector<pipeline::WMOFog> fogs;
        /// MCVP: the convex volume a transport holds its passengers in.
        std::vector<glm::vec4> convexVolumePlanes;
        std::vector<std::array<uint8_t, 4>> groupFogIndices;

        // Set once the textures and materials below have been populated, so a
        // resumed load skips straight to the groups it has left.
        bool setupDone = false;
        // Next group to upload. A large model's groups are spread across several
        // calls under a time budget rather than uploaded in one stall.
        // Next texture to upload. Uploading them all at once cost 40ms on a
        // transport - the images are large, and the expense is the GPU upload
        // rather than the decode, which the worker already did.
        size_t nextTextureIndex = 0;
        size_t nextGroupIndex = 0;
        uint32_t loadedGroups = 0;

        [[nodiscard]] uint32_t getTotalTriangles() const {
            uint32_t total = 0;
            for (const auto& group : groups) {
                total += group.indexCount / 3;
            }
            return total;
        }
    };

    /**
     * WMO instance in the world
     */
    struct WMOInstance {
        uint32_t id;
        uint32_t modelId;
        glm::vec3 position;
        glm::vec3 rotation;  // Euler angles (radians)
        float scale;
        glm::mat4 modelMatrix;
        glm::mat4 invModelMatrix;  // Cached inverse for collision
        /// A ship riding the traced water's waves (setInstanceVisualDelta):
        /// drawn, shadowed and traced by visualDelta * modelMatrix, its
        /// doodads with it. Collision, bounds and every query keep
        /// modelMatrix.
        bool hasVisualDelta = false;
        glm::mat4 visualDelta{1.0f};
        [[nodiscard]] glm::mat4 drawMatrix() const { return hasVisualDelta ? visualDelta * modelMatrix : modelMatrix; }
        glm::vec3 worldBoundsMin;
        glm::vec3 worldBoundsMax;
        std::vector<std::pair<glm::vec3, glm::vec3>> worldGroupBounds;

        // Doodad tracking: M2 instances that are children of this WMO
        struct DoodadInfo {
            uint32_t m2InstanceId;       // ID of the M2 instance
            glm::mat4 localTransform;    // Local transform relative to WMO origin
        };
        std::vector<DoodadInfo> doodads;
        /// Its rooms' doodads (addRoomDoodad): the M2 instance and its MODD
        /// index, and whether it was last hidden.
        struct RoomDoodad {
            uint32_t m2InstanceId = 0;
            uint32_t doodadIndex = 0;
            bool hidden = false;
        };
        std::vector<RoomDoodad> roomDoodads;

        // A moving transport (ship hull, elevator). It keeps ordinary collision -
        // a rider gets exact deck height from getInstanceFloorHeight, but everyone
        // else needs the hull solid to walk aboard in the first place. The flag
        // only restricts how far from the feet the static floor query will accept
        // this deck, so a lift cycling past a bystander cannot become their ground
        // (the Undercity elevator yo-yo).
        bool isTransport = false;
        /// MODF's name set: WMOAreaTable's NameSetID (setInstanceNameSet).
        uint32_t nameSet = 0;

        /// Loaded, positioned, and not in the world right now. See
        /// setInstanceHidden.
        bool hidden = false;
        /// The game object highlight (setInstanceHighlight).
        bool highlighted = false;

        void updateModelMatrix();
    };

    /// Recomputes one instance's world and per-group bounds after its
    /// model matrix has changed.
    void refreshInstanceBounds(WMOInstance& inst);

    /// Whether a collision focus is set and this instance is outside it.
    bool outsideCollisionFocus(const WMOInstance& instance) const;

    /// Whether a point is inside any of a WMO's groups, or only its
    /// interior ones. The two public queries above differ by that flag.
    bool isInsideWMOGroups(float glX, float glY, float glZ,
                           bool interiorOnly, uint32_t* outModelId) const;

    /// Whether a point is inside an instance's world bounds, with the Z
    /// window widened by the caller's margins.
    bool withinWorldBounds(const WMOInstance& instance,
                           float glX, float glY, float glZ,
                           float zMarginDown = 0.0f, float zMarginUp = 0.0f) const;

    /**
     * Create GPU resources for a WMO group
     */
    bool createGroupResources(const pipeline::WMOGroup& group, GroupResources& resources, uint32_t groupFlags = 0,
                              uint32_t mohdFlags = 0);

    /**
     * Check if group is visible in frustum
     */
    bool isGroupVisible(const GroupResources& group, const glm::mat4& modelMatrix,
                       const Camera& camera) const;

    /**
     * Find which group index contains a position (model space)
     * @return Group index or -1 if outside all groups
     */
    int findContainingGroup(const ModelData& model, const glm::vec3& localPos) const;

    /**
     * Get visible groups via portal traversal
     */
    /// Seeds from both the camera's group and the character's: at a doorway the
    /// two are in different rooms, and walking from only one while judging every
    /// door against the camera's frustum empties the interior.
    void getVisibleGroupsViaPortals(const ModelData& model,
                                     const glm::vec3& cameraLocalPos,
                                     const glm::vec3& viewerLocalPos,
                                     const Frustum& frustum,
                                     const glm::mat4& modelMatrix,
                                     std::unordered_set<uint32_t>& outVisibleGroups) const;

    /// The building the camera is in a room of, and what of the outside it
    /// sees from there: the rooms (wmo_portal_walk::cameraGroups) and the
    /// frustum through the exits in sight, none where none is.
    struct CameraRoom {
        size_t instance = 0;
        std::vector<uint32_t> groups;
        std::optional<wmo_portal_walk::Rect> outside;
        Frustum outsideFrustum;
    };
    /// The client's two, the building and the transport: of each kind the one
    /// the first face below the camera is of, where that face comes before the
    /// ground and is a room's.
    std::vector<CameraRoom> cameraRooms(const glm::vec3& cameraPos, const glm::mat4& viewProj) const;
    /// The first face a mile below the camera, or to the ground if that comes
    /// first, of a building and of a transport.
    struct FaceBelow {
        const WMOInstance* instance = nullptr;
        const ModelData* model = nullptr;
        uint32_t group = 0;
        float distance = 0.0f;
    };
    std::array<FaceBelow, 2> facesBelowCamera(const glm::vec3& cameraPos, const std::optional<float>& ground) const;
    /// The groups the camera is in (the client's list), per building: the
    /// building's, then the transport's (wmo_portal_walk::cameraGroups of
    /// facesBelowCamera). None for one the camera is outside of.
    struct CameraBuilding {
        const WMOInstance* instance = nullptr;
        const ModelData* model = nullptr;
        std::vector<uint32_t> groups;
    };
    [[nodiscard]] std::vector<CameraBuilding> cameraBuildings(const glm::vec3& cameraPos) const;

    /**
     * Test if a portal polygon is visible from a position through a frustum
     */
    bool isPortalVisible(const ModelData& model, uint16_t portalIndex,
                         const glm::vec3& cameraLocalPos,
                         const Frustum& frustum,
                         const glm::mat4& modelMatrix) const;

    /**
     * Load a texture from path
     */
    VkTexture* loadTexture(const std::string& path);
    std::unordered_map<std::string, pipeline::BLPImage>* predecodedBLPCache_ = nullptr;
    std::unordered_map<std::string, pipeline::BLPImage>* predecodedNormalMapCache_ = nullptr;

    /**
     * Generate a normal map from diffuse RGBA8 pixels
     * @param pixels RGBA8 pixel data
     * @param width Texture width
     * @param height Texture height
     * @return Generated VkTexture (RGBA8: RGB=normal)
     */
    std::unique_ptr<VkTexture> generateNormalMap(const uint8_t* pixels, uint32_t width, uint32_t height);

    /// Writes a batch's four material bindings into `set`; false when one of
    /// its textures is not sampleable (the set is then left unwritten).
    bool writeMaterialSet(VkDescriptorSet set, const GroupResources::MergedBatch& mb);

    /**
     * Allocate a material descriptor set from the pool
     */
    VkDescriptorSet allocateMaterialSet();

    /**
     * Destroy GPU resources for a single group.
     * When defer=true, destruction is scheduled via deferAfterFrameFence
     * so in-flight command buffers are not invalidated.
     */
    void destroyGroupGPU(GroupResources& group, bool defer = false);


    void rebuildSpatialIndex();
    void gatherCandidates(const glm::vec3& queryMin, const glm::vec3& queryMax, std::vector<size_t>& outIndices) const;
    /// Every triangle going straight from `start` to `endZ` (floorAlong and the
    /// area queries): `onHit(instance, model, group, triStart, mopy, dist,
    /// hitLocal)` for each face `takesFace(mopy)` lets through, of groups with
    /// none of `groupSkip` - and with `startInBox`, only those the client asks
    /// (game::outdoors::groupAskedAlong).
    template <typename FaceFilter, typename OnHit>
    void walkTrianglesAlong(const glm::vec3& start, float endZ, uint32_t groupSkip,
                            FaceFilter&& takesFace, OnHit&& onHit, bool startInBox = false) const;

    // Vulkan context
    VkContext* vkCtx_ = nullptr;

    // Asset manager for loading textures
    pipeline::AssetManager* assetManager = nullptr;

    // M2 renderer for hierarchical transforms (doodads following WMO parent)
    M2Renderer* m2Renderer_ = nullptr;

    RtScene* rtScene_ = nullptr;
    std::unordered_map<uint32_t, uint32_t> rtModelMeshes_;  // modelId -> RtScene mesh
    struct RtInstanceRecord {
        uint32_t rtId;
        uint32_t modelId;
        glm::mat4 matrix;
        uint64_t seen;
    };
    std::unordered_map<uint32_t, RtInstanceRecord> rtInstances_;  // WMO instance id ->
    uint64_t rtSyncGeneration_ = 0;
    void registerRtModel(uint32_t modelId, const ModelData& model);
    /// ModelData::glows, from its groups' batches once they are loaded.
    static void gatherGlows(ModelData& modelData);
    void releaseRtModel(uint32_t modelId);

    // Current map name
    std::string mapName_;

    // Vulkan pipelines
    VkPipeline opaquePipeline_ = VK_NULL_HANDLE;
    VkPipeline transparentPipeline_ = VK_NULL_HANDLE;
    VkPipeline wireframePipeline_ = VK_NULL_HANDLE;
    // The opaque and wireframe pipelines for the G-buffer pass.
    VkPipeline gbufferOpaquePipeline_ = VK_NULL_HANDLE;
    VkPipeline gbufferWireframePipeline_ = VK_NULL_HANDLE;
    // The same with back faces culled, for every material without MOMT's
    // two-sided flag 0x4: the client sets its cull state from it for each
    // batch.
    VkPipeline opaqueCulledPipeline_ = VK_NULL_HANDLE;
    VkPipeline transparentCulledPipeline_ = VK_NULL_HANDLE;
    VkPipeline gbufferOpaqueCulledPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;

    // Shadow rendering (Phase 7)
    VkPipeline shadowPipeline_ = VK_NULL_HANDLE;
    /// The alpha-keyed batches' (MOMT blend 1): shadow.frag cuts them out of
    /// their texture as the M2 foliage pass does, where the depth-only one
    /// cast their whole quad - a grille, a fence, a vine card.
    VkPipeline shadowAlphaPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowPipelineLayout_ = VK_NULL_HANDLE;
    static constexpr uint32_t kShadowTexPoolFrames = 2;
    VkDescriptorPool shadowTexPool_[kShadowTexPoolFrames] = {};
    uint32_t shadowFrame_ = 0;
    std::unordered_map<VkImageView, VkDescriptorSet> shadowTexSetCache_;
    /// The shadow set (set 0) with `tex` sampled; VK_NULL_HANDLE while its
    /// image is not there yet or the frame's sets ran out.
    VkDescriptorSet shadowTexSet(VkTexture* tex);
    /// The set the shadow pass binds. Five separate members before,
    /// built and torn down here and in three other renderers.
    ShadowParamsSet shadowParams_;

    // Descriptor set layouts
    VkDescriptorSetLayout materialSetLayout_ = VK_NULL_HANDLE;

    // Descriptor pool for material sets
    VkDescriptorPool materialDescPool_ = VK_NULL_HANDLE;
    static constexpr uint32_t MAX_MATERIAL_SETS = 32768;

    // Texture cache (path -> VkTexture)
    struct TextureCacheEntry {
        std::unique_ptr<VkTexture> texture;
        std::unique_ptr<VkTexture> normalHeightMap;  // generated normal map from diffuse
        bool alphaChannel = false;       // the BLP has alpha bits
        size_t approxBytes = 0;
        uint64_t lastUse = 0;
        /// A normal map was made for it, or asked for (processNormalMapBackfill).
        bool normalMapTried = false;
    };
    std::unordered_map<std::string, TextureCacheEntry> textureCache;
    struct NormalMapJobResult {
        pipeline::BLPImage pixels;
    };
    struct NormalMapJob {
        std::string key;
        uint64_t epoch = 0;
        std::future<NormalMapJobResult> result;
    };
    std::vector<NormalMapJob> normalMapJobs_;
    uint64_t textureCacheEpoch_ = 0;     // bumped whenever textureCache is emptied
    bool normalMapBackfillScan_ = true;  // a cached texture may lack its normal map
    uint32_t normalMapBackfilled_ = 0;   // made since the last time all were done (logged)
    size_t textureCacheBytes_ = 0;
    uint64_t textureCacheCounter_ = 0;
    size_t textureCacheBudgetBytes_ = 8192ull * 1024 * 1024;  // 8 GB default, overridden at init
    std::unordered_set<std::string> failedTextureCache_;
    std::unordered_map<std::string, uint64_t> failedTextureRetryAt_;
    std::unordered_set<std::string> loggedTextureLoadFails_;
    uint64_t textureLookupSerial_ = 0;
    uint32_t textureBudgetRejectWarnings_ = 0;

    // Default white texture
    std::unique_ptr<VkTexture> whiteTexture_;

    // Flat normal placeholder (128,128,255,128) = up-pointing normal, mid-height
    std::unique_ptr<VkTexture> flatNormalTexture_;

    // Loaded models (modelId -> ModelData)
    std::unordered_map<uint32_t, ModelData> loadedModels;
    // Models part-way through an incremental load; moved into loadedModels once
    // every group is uploaded, so a half-built model is never rendered.
    std::unordered_map<uint32_t, ModelData> loadingModels_;
    size_t modelCacheLimit_ = 4000;
    uint32_t modelLimitRejectWarnings_ = 0;

    // Active instances
    std::vector<WMOInstance> instances;
    uint32_t nextInstanceId = 1;

    bool initialized_ = false;

    // Normal mapping settings
    // off by default: the client has none. Atomic: the terrain workers read
    // it to skip preparing maps nothing would use (TerrainManager).
    std::atomic<bool> normalMappingEnabled_{false};
    bool deferNormalMaps_ = false;       // skip normal map gen during streaming
    float normalMapStrength_ = 0.3f;     // 0.0 = flat, 1.0 = full, 2.0 = exaggerated
    bool materialSettingsDirty_ = false; // rebuild UBOs when settings change

    // Rendering state
    bool wireframeMode = false;
    bool frustumCulling = true;  // dead: every instance is included, the group cull does the work
    bool portalCulling = true;   // AABB transform bug fixed; conservative frustum test (no plane-side check) is visually safe
    bool distanceCulling = false;  // Disabled - causes ground to disappear

    /// Master switch, and it is off: no WMO group is dropped for any reason.
    ///
    /// Buildings kept disappearing from angles that had no business hiding
    /// them. Distance culling was turned off years ago for the same complaint
    /// ("causes ground to disappear") and it did not settle the matter, because
    /// the distance test below runs whether that flag is set or not - the flag
    /// only chooses which of two distances to use, so everything past
    /// viewDistance_ vanished regardless.
    ///
    /// The set of instances is already bounded by which tiles are loaded, so
    /// what this costs is the groups of loaded buildings that are behind the
    /// camera or too far to matter, not an unbounded scene.
    ///
    /// WOWEE_WMO_CULL=1 puts portal and distance culling back, for measuring
    /// what it costs or for chasing this again.
    bool cullingEnabled_ = false;
    /// The per-group view-frustum test, independent of the switch above and
    /// on by default (see render()). WOWEE_WMO_FRUSTUM_CULL=0 turns it off.
    bool frustumCullGroups_ = true;
    std::optional<float> cameraGround_;
    std::string lastExteriorCull_;
    float maxGroupDistance = 500.0f;
    float maxGroupDistanceSq = 250000.0f;  // maxGroupDistance^2
    float viewDistance_ = 1200.0f;
    uint32_t lastDrawCalls = 0;
    mutable uint32_t lastPortalCulledGroups = 0;
    mutable uint32_t lastDistanceCulledGroups = 0;
    mutable uint32_t lastFrustumCulledGroups = 0;

    // Optional query-space culling for collision/raycast hot paths.
    CollisionFocus collisionFocus;

    // Uniform grid for fast local collision queries.
    SpatialGrid spatialGrid;
    std::unordered_map<uint32_t, size_t> instanceIndexById;
    // Collision scratch buffers are thread_local (see wmo_renderer.cpp) for thread-safety.

    // Parallel visibility culling
    uint32_t numCullThreads_ = 1;

    struct InstanceDrawList {
        size_t instanceIndex;
        const ModelData* model = nullptr;     // cached pointer; saves a hashmap find per instance per frame
        std::vector<uint32_t> visibleGroups;  // group indices that passed culling
        uint32_t portalCulled = 0;
        uint32_t distanceCulled = 0;
        uint32_t frustumCulled = 0;
    };
    std::vector<size_t> visibleInstances_;      // reused per frame
    std::vector<InstanceDrawList> drawLists_;    // reused per frame
    /// A blended batch render(gbuffer) kept for renderBlended.
    struct DeferredBlend {
        const GroupResources* group = nullptr;
        const GroupResources::MergedBatch* batch = nullptr;
        size_t instanceIndex = 0;
        WMOGroupPush push{};
    };
    std::vector<DeferredBlend> deferredBlends_;  // reused per frame
    std::unordered_set<uint32_t> portalVisibleGroupSet_; // reused per frame (portal culling scratch)
    /// The camera's interior pass (updateInteriorPass): per instance id, a
    /// flag per group, and the world bounds of the groups flagged.
    /// filledGroupsLoaded().
    bool filledGroupsLoaded_ = false;
    std::unordered_map<uint32_t, std::vector<uint8_t>> interiorPass_;
    std::vector<std::pair<glm::vec3, glm::vec3>> interiorPassBounds_;
    /// The box around all of them: most of what is asked - every doodad in a
    /// city, each time the pass changes - is outside it.
    glm::vec3 interiorPassUnionMin_{0.0f}, interiorPassUnionMax_{-1.0f};
    const minimap_indoor::AreaRows* areaRows_ = nullptr;
    uint64_t interiorPassGeneration_ = 0;
    uint64_t instanceGeneration_ = 0;
    /// See takeChangedBounds; held to a bound when nobody takes them.
    std::vector<std::pair<glm::vec3, glm::vec3>> changedBounds_;
    /// The same boxes for takeStoreyChangedBounds (its own taker).
    std::vector<std::pair<glm::vec3, glm::vec3>> storeyChangedBounds_;
    static void appendChangedBounds(std::vector<std::pair<glm::vec3, glm::vec3>>& list,
                                    const glm::vec3& lo, const glm::vec3& hi) {
        if (list.size() >= 1024) {
            list.assign(1, {glm::vec3(-1e9f), glm::vec3(1e9f)});
            return;
        }
        list.emplace_back(lo, hi);
    }
    void noteChangedBounds(const glm::vec3& lo, const glm::vec3& hi) {
        appendChangedBounds(changedBounds_, lo, hi);
        appendChangedBounds(storeyChangedBounds_, lo, hi);
    }

    // Collision query profiling - atomic because getFloorHeight is dispatched
    // on async threads from camera_controller while the main thread reads these.
    mutable std::atomic<double> queryTimeMs{0.0};
    mutable std::atomic<uint32_t> queryCallCount{0};

    mutable uint32_t currentFrameId = 0;

    // Active WMO group tracking - reduces per-query group iteration
    struct ActiveGroupInfo {
        uint32_t instanceIdx = UINT32_MAX;
        uint32_t modelId = 0;
        int32_t groupIdx = -1;
        std::vector<uint32_t> neighborGroups;  // portal-connected groups
        [[nodiscard]] bool isValid() const { return instanceIdx != UINT32_MAX && groupIdx >= 0; }
        void invalidate() { instanceIdx = UINT32_MAX; groupIdx = -1; neighborGroups.clear(); }
    };
    mutable ActiveGroupInfo activeGroup_;

    // Per-frame floor height dedup cache (same XY queried 3-5x per frame)
    struct FrameFloorCache {
        static constexpr size_t CAPACITY = 16;
        struct Entry { uint64_t key; float resultZ; float normalZ; uint32_t frameId; };
        Entry entries[CAPACITY] = {};

        [[nodiscard]] uint64_t makeKey(float x, float y) const {
            // 0.5-unit quantized grid
            int32_t ix = static_cast<int32_t>(std::floor(x * 2.0f));
            int32_t iy = static_cast<int32_t>(std::floor(y * 2.0f));
            return (static_cast<uint64_t>(static_cast<uint32_t>(ix)) << 32) |
                   static_cast<uint64_t>(static_cast<uint32_t>(iy));
        }

        std::optional<float> get(float x, float y, uint32_t frame, float* outNormalZ = nullptr) const {
            uint64_t k = makeKey(x, y);
            size_t slot = k % CAPACITY;
            const auto& e = entries[slot];
            if (e.frameId == frame && e.key == k) {
                if (outNormalZ) *outNormalZ = e.normalZ;
                return e.resultZ;
            }
            return std::nullopt;
        }

        void put(float x, float y, float result, float normalZ, uint32_t frame) {
            uint64_t k = makeKey(x, y);
            size_t slot = k % CAPACITY;
            entries[slot] = { .key = k, .resultZ = result, .normalZ = normalZ, .frameId = frame };
        }
    };

    // The motion pass (wmo_renderer_motion.cpp): each instance's transform as
    // the previous frame drew it, by instance id.
    struct MotionTrack {
        glm::mat4 model{1.0f};
        uint64_t frame = 0;
    };
    std::unordered_map<uint32_t, MotionTrack> motionTracks_;
    MotionObjectPipeline motionObject_;
    /// Counts render()'s calls; the draw lists are this frame's only when it
    /// moved since the last motion pass.
    uint64_t renderSerial_ = 0;
    uint64_t motionSeenSerial_ = 0;
};

} // namespace rendering
} // namespace wowee
