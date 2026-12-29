#pragma once

#include <vector>
#include "rendering/motion_vectors.hpp"
#include "rendering/collision_facets.hpp"
#include "rendering/wave_spectrum.hpp"
#include "rendering/wave_surface.hpp"
#include <memory>
#include <optional>
#include <cstdint>
#include <functional>
#include <future>
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <array>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "rendering/rt_point_lights.hpp"
#include "rendering/rt_room_water.hpp"
#include "rendering/swim_wave.hpp"
#include "rendering/water_unit_share.hpp"
#include "audio/zone_ambience.hpp"
#include "rendering/client_liquid.hpp"
#include "rendering/client_proc_water.hpp"
#include "rendering/liquid_place.hpp"
#include "rendering/minimap_indoor.hpp"
#include "rendering/cube_texture.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/rt_glow.hpp"
#include "rendering/eye_self_lit.hpp"

namespace wowee {
namespace pipeline {
    struct ADTTerrain;
    struct LiquidData;
    struct WMOLiquid;
    class AssetManager;
}

namespace rendering {

class Camera;
class VkContext;
class VkTexture;

/**
 * Water surface for a single map chunk
 */
struct WaterSurface {
    glm::vec3 position;
    glm::vec3 origin;
    glm::vec3 stepX;
    glm::vec3 stepY;
    float minHeight;
    float maxHeight;
    uint16_t liquidType;
    /// What it is drawn as (client_liquid::lookOfRow), whatever its row.
    uint16_t look = 1;

    int tileX = -1, tileY = -1;
    uint32_t wmoId = 0;
    /// The building's group the liquid is in (MOGI's index).
    uint32_t wmoGroup = 0;
    /// A building's liquid in the building's space, as its search reads it: the
    /// world to the building, the corner, each vertex's height and each tile's
    /// flags.
    glm::mat4 wmoWorldToLocal{1.0f};
    glm::vec2 wmoLocalCorner{0.0f};
    std::vector<float> wmoLocalHeights;
    std::vector<uint8_t> wmoTileFlags;

    uint8_t xOffset = 0;
    uint8_t yOffset = 0;
    uint8_t width = 8;
    uint8_t height = 8;

    std::vector<float> heights;
    std::vector<uint8_t> mask;

    // Vulkan render data
    ::VkBuffer vertexBuffer = VK_NULL_HANDLE;
    VmaAllocation vertexAlloc = VK_NULL_HANDLE;
    ::VkBuffer indexBuffer = VK_NULL_HANDLE;
    VmaAllocation indexAlloc = VK_NULL_HANDLE;
    int indexCount = 0;

    // Per-surface material UBO
    ::VkBuffer materialUBO = VK_NULL_HANDLE;
    VmaAllocation materialAlloc = VK_NULL_HANDLE;

    // Material descriptor set (set 1)
    VkDescriptorSet materialSet = VK_NULL_HANDLE;

    // --- The client's own liquid (client_liquid.hpp) ---
    /// The LiquidType.dbc row this is drawn with. MH2O names it outright; MCLQ
    /// and the merged tiles carry the basic type, turned into its row (1-4).
    uint32_t clientLiquidType = 0;
    /// A magma surface's glow, as lights for the ray traced lighting
    /// (rt_lights::liquidGlowPatches), in the world; empty for any other liquid.
    std::vector<rt_lights::GlowPatch> lavaPatches;
    /// Per vertex, laid out as `heights`: the depth byte, and the stored
    /// texture coordinate a vertex-format-1 liquid carries. Empty when absent.
    std::vector<uint8_t> depths;
    std::vector<glm::vec2> storedUVs;
    /// Per vertex, laid out as `heights`: the bed under it, as the traced
    /// water's shore waves take it (water_waves.glsli): x the depth from the
    /// water down to the ground, yards (negative over dry land), yz the way
    /// to the shallows (a unit vector where the bed slopes, less where it is
    /// flat), w the bed's slope. Terrain water only (loadFromTerrain); empty,
    /// the water is taken as deep (shallow_water::kNoBedDepth).
    std::vector<glm::vec4> bed;
    /// A WMO liquid's vertices where the file has them, each with its own
    /// height; this client draws its own surface flat.
    std::vector<glm::vec3> clientPositions;
    /// A WMO liquid drawn the interior way, and the MOMT colour its vertices
    /// take then.
    bool wmoInterior = false;
    uint32_t wmoColorBGRA = 0xffffffffu;
    /// Its group is painted with its light (MOGP 0x4, vertex colours).
    bool wmoPainted = false;
    /// The client's vertices (position, surface coordinate, depth coordinate,
    /// colour), drawn with the index buffer above.
    ::VkBuffer clientVertexBuffer = VK_NULL_HANDLE;
    VmaAllocation clientVertexAlloc = VK_NULL_HANDLE;

    [[nodiscard]] bool hasHeightData() const { return !heights.empty(); }
};

/**
 * Water renderer (Vulkan): the client's own liquids, and with ray tracing
 * on the traced water with Gerstner waves,
 * GGX specular, shoreline foam, and subsurface scattering.
 */
// Matches set 2 binding 3 in water_frame.glsli. Keep kMaxWakePoints,
// kOwnWakePoints' place and kMaxWaterGroups in step with MAX_WAKE_POINTS and
// MAX_WATER_GROUPS there. The character keeps kOwnWakePoints of the trail's
// points; the other units share the rest (water_unit_share.hpp), enough for a
// crowd out to 150 yards.
constexpr int kMaxWakePoints = 512;
constexpr int kOwnWakePoints = 64;
/// The groups of one owner's points (water_share::Group) the shader looks
/// through, for the trail and for the rings each.
constexpr int kMaxWaterGroups = 64;

// kRtWaveAmpScale, the traced waves' height at their default, is in
// wave_surface.hpp with the rest of what the waves are drawn with.

inline constexpr size_t kMaxWaterLamps = 8;

// What the water shader's uniform block holds: under the 16 KB that every
// device gives a uniform block (maxUniformBufferRange's least is 16384).
struct WaterFrameUBOData {
    glm::vec4 wakeBounds{0.0f};              // x = trail groups, y = ring groups, z = interactive water on, w = trail points
    glm::vec4 wakePoints[kMaxWakePoints]{};  // xy = pos, z = age in seconds, w = strength
    // The ray traced water (water_rt.glsli): x on, y the view (1 the
    // reflection alone, 2 what comes through alone), z how far a reflected
    // ray goes, w 1 while the traced scene holds anything.
    glm::vec4 rtWater{0.0f};
    glm::vec4 rtWater2{0.0f};      // x how far a refracted ray goes, y the rain, z/w the waves' height and frequency
    glm::vec4 rtSkyTop{0.0f};      // the sky a reflection leaving the scene meets, overhead
    glm::vec4 rtSkyHorizon{0.0f};  // and at the horizon
    glm::vec4 rtSunRay{0.0f, 0.0f, 1.0f, 0.0f};  // xyz toward the sun the traced shadows follow, w the traced darkening's floor
    glm::vec4 swimWaveInfo{0.0f};                       // x = how many
    glm::vec4 swimWaves[swim_wave::kMaxWaves]{};        // xy = where, z = age, w = strength
    glm::vec4 waterLampAt[kMaxWaterLamps]{};            // xyz = where, w = reach
    glm::vec4 waterLampColour[kMaxWaterLamps]{};        // rgb, a = where it starts to fall off
    glm::vec4 wakeGroups[kMaxWaterGroups]{};            // xy = centre, z = reach, w = first point
    glm::vec4 swimWaveGroups[kMaxWaterGroups]{};        // xy = centre, z = reach, w = first ring
    // The glint's body (rt_water::glintBody): xyz toward it, w how much is up.
    glm::vec4 rtGlint{0.0f, 0.0f, 1.0f, 0.0f};
    // The physics waves' spectrum for the lakes' fetch and the sea's
    // (water_frame.glsli's pwSpecKey, pwSpecWaves; fillWaveSpectra).
    glm::vec4 pwSpecKey[4]{};
    // Each slot's waves, its two rungs' and the calm band's side waves
    // (wave_surface::variety::splitCalmBand), kSpecStride apart.
    static constexpr std::size_t kSpecStride = 2 * wave_spectrum::kWaveCount + wave_spectrum::kSideWaves;
    glm::vec4 pwSpecWaves[2 * kSpecStride]{};  // k, omega, amplitude, shortness (+ 2 x a side wave's code)
    // Each wave's (k a)^2 / 2, four to a vec4 (water_frame.glsli's pwSpecVariance).
    glm::vec4 pwSpecVariance[(2 * kSpecStride + 3) / 4]{};
    // The lamps a painted room's water takes its shade from
    // (rt_room_water::choose; water.frag's rtwRoomShade): x how many, y the
    // lamps' wrap, z 1 for the realistic falloff; each lamp where it shines
    // from with its end, and its colour (faded at the edge of the choice)
    // with its start.
    glm::vec4 roomLampInfo{0.0f};
    glm::vec4 roomLampAt[rt_room_water::kLamps]{};
    glm::vec4 roomLampColour[rt_room_water::kLamps]{};
};
static_assert(sizeof(WaterFrameUBOData) <= 16384, "the water's uniform block must fit 16 KB");

/// What the ray traced water needs from the frame (Renderer, each frame).
struct RtWaterFrame {
    bool on = false;
    VkDescriptorSet sceneSet = VK_NULL_HANDLE;  ///< RtScene's, this frame
    bool sceneHasContent = false;
    int view = 0;               ///< 1 the reflection alone, 2 what comes through
    float waveAmp = 1.0f;       ///< the waves' height, 1 the default
    float waveFreq = 1.0f;      ///< and their frequency
    /// Physics waves (wave_spectrum.hpp): the waves of a wind-sea spectrum,
    /// each at the speed of its length, instead of the hand-made set.
    bool physicsWaves = false;
    float windSpeed = 7.0f;     ///< m/s, the physics waves' wind
    /// Rain's and storms' roughening (wave_spectrum::weatherWaves), already
    /// eased in and out: the physics waves' wind, and the hand-made waves'
    /// height and pace, times these.
    wave_spectrum::WeatherWaves weather{};
    /// Tessellated water (water.tesc, water.tese): the grid cut finer near
    /// the camera; used where the device has tessellation shaders.
    bool tessellation = true;
    /// How finely it is cut, 1 the default ("Water tessellation" slider;
    /// water_tessellation.hpp's densityFromPercent).
    float tessDensity = 1.0f;
    /// The shore waves (shallow_water.hpp): the waves slowed, raised, turned
    /// and broken as the ground's water shallows, and their surf.
    bool shoreWaves = true;
    float reflectReach = 400.0f;
    float refractReach = 80.0f;
    glm::vec3 skyTop{0.5f, 0.7f, 1.0f};
    glm::vec3 skyHorizon{0.7f, 0.75f, 0.8f};
    glm::vec3 sunDir{0.0f, 0.0f, 1.0f};  ///< toward the sun the traced lighting's shadows follow
    /// The traced darkening's floor, Minimum brightness (rt_min_brightness.hpp).
    float minBrightness = 0.0f;
    /// The body the waves mirror as their glint (rt_water::glintBody).
    glm::vec3 glintDir{0.0f, 0.0f, 1.0f};
    float glintStrength = 0.0f;
    float rain = 0.0f;          ///< how hard it rains on the water, 0 none (rain_ripple.hpp)
};

class WaterRenderer {
public:
    WaterRenderer();
    ~WaterRenderer();

    bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout);
    void shutdown();

    void loadFromTerrain(const pipeline::ADTTerrain& terrain, bool append = false,
                         int tileX = -1, int tileY = -1);

    /// `momtDiffuseBGRA`: the diffuse colour of the MOMT entry the liquid
    /// names, which an interior liquid's vertices take.
    void loadFromWMO(const pipeline::WMOLiquid& liquid, const glm::mat4& modelMatrix, uint32_t wmoId,
                     uint32_t momtDiffuseBGRA = 0xffffffffu, uint32_t wmoGroup = 0);
    void removeWMOs(const std::vector<uint32_t>& wmoIds);
    void removeTile(int tileX, int tileY);
    void clear();

    /// The lights the lava near `eye` gives the ray traced lighting: each
    /// magma surface's glowing patches (rt_lights::liquidGlowPatches) whose
    /// light reaches within `range`, nearest first, at most kMaxLavaLights.
    void collectRtLights(const glm::vec3& eye, float range, std::vector<rt_lights::PointLight>& out) const;
    /// What a LiquidType row's liquid is made of (client_liquid::
    /// liquidKindOfRow): lava and slime are Magma, and take no water's swim
    /// effects. None for row 0.
    [[nodiscard]] client_liquid::MaterialKind liquidKindOf(uint32_t row) const;
    static constexpr size_t kMaxLavaLights = 32;
    /// The loaded surfaces of lava and slime - the ones drawn as magma with
    /// tiles drawn - that come within `range` of `eye`, for the eye's
    /// adaptation (eye_self_lit.hpp). Empty where there are none.
    void collectSelfLitPatches(const glm::vec3& eye, float range, std::vector<eye_self_lit::Patch>& out) const;

    void recreatePipelines();

    // Separate 1x pass for MSAA mode - water rendered after MSAA resolve
    bool createWater1xPass(VkFormat colorFormat, VkFormat depthFormat);
    void createWater1xFramebuffers(const std::vector<VkImageView>& swapViews,
                                    VkImageView depthView, VkExtent2D extent);
    void destroyWater1xResources();
    bool hasWater1xPass() const { return water1xRenderPass != VK_NULL_HANDLE; }
    VkRenderPass getWater1xRenderPass() const { return water1xRenderPass; }
    VkFramebuffer getWater1xFramebuffer(uint32_t index) const {
        return index < water1xFramebuffers.size() ? water1xFramebuffers[index] : VK_NULL_HANDLE;
    }

    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera, float time, bool use1x = false, uint32_t frameIndex = 0);
    /// The liquids' share of the reactive mask in the motion pass
    /// (MotionVectorPass), only while a temporal upscaler is on.
    void recordReactive(const MotionDrawContext& ctx);
    void releaseReactive();
    void captureSceneHistory(VkCommandBuffer cmd,
                             VkImage srcColorImage,
                             VkImage srcDepthImage,
                             VkExtent2D srcExtent,
                             bool srcDepthIsMsaa,
                             uint32_t frameIndex = 0,
                             VkExtent2D srcDepthExtent = {});  ///< zero: srcExtent

    /// Feed the surface disturbance left by something moving through the water.
    /// `intensity` is 0 when nothing is disturbing the surface. `wading` picks
    /// churned-up froth underfoot; swimming instead lays a V wake off the
    /// shoulders. Call once per frame.
    void updateWake(float deltaTime, const glm::vec2& pos, const glm::vec2& travelDir,
                    float intensity, bool wading);
    /// Another unit in the water this frame, for the traced water: it leaves
    /// a trail as the character does (updateWake), taken by the next
    /// updateWake. The character's own trail keeps its points; a unit's are
    /// laid while there is room.
    struct WakeSource {
        uint64_t key = 0;
        glm::vec2 pos{0.0f};
        glm::vec2 travelDir{0.0f};
        float intensity = 0.0f;
        bool wading = false;
        size_t share = 0;  ///< the most points it may have (water_unit_share.hpp)
    };
    void unitWake(const WakeSource& source) { pendingUnitWakes_.push_back(source); }
    /// The trail's points now: the character's and the other units'.
    [[nodiscard]] std::pair<size_t, size_t> wakePointCounts() const {
        size_t units = 0;
        for (const auto& p : wakePoints_) units += p.key != 0 ? 1u : 0u;
        return {wakePoints_.size() - units, units};
    }
    /// One unit's trail points now.
    [[nodiscard]] size_t wakePointsOf(uint64_t key) const {
        size_t n = 0;
        for (const auto& p : wakePoints_) n += p.key == key ? 1u : 0u;
        return n;
    }
    /// The units' trail points not laid since the last asked: for want of
    /// room in the units' part (dropped), and a unit's own oldest given way
    /// to its newest at its share (shortened).
    struct WakeLosses {
        size_t dropped = 0;
        size_t shortened = 0;
    };
    [[nodiscard]] WakeLosses takeWakeLosses() { return std::exchange(wakeLosses_, {}); }

    bool hasSurfaces() const { return !surfaces.empty(); }

    void setEnabled(bool enabled) { renderingEnabled = enabled; }
    bool isEnabled() const { return renderingEnabled; }

    /// The ray traced water's scene set layout (RtScene) and which tracer it
    /// was made for; once, after both exist. Its pipelines are built when
    /// first drawn with.
    void setRtWaterScene(VkDescriptorSetLayout sceneLayout, bool hardware);
    /// This frame's ray traced water, before render().
    /// The traced water's pipelines are compiled beside the frames, the first
    /// time it is asked for; the liquids are the client's until then.
    void setRtWaterFrame(const RtWaterFrame& frame);
    /// Asked for and still compiling.
    [[nodiscard]] bool rtWaterPending() const { return !rtBuilds_.empty(); }
    /// The lamps the traced water takes this frame, nearest first.
    void setWaterLamps(const std::vector<rt_lights::PointLight>& lights, const glm::vec3& from);
    /// The lamps that reach a painted room's water near `eye` this frame,
    /// with the trace's wrap and falloff (rt_room_water::choose).
    void setRoomLamps(const std::vector<rt_lights::PointLight>& lights, const glm::vec3& eye, float wrap,
                      bool realistic);
    /// The swimmer's rings this frame (swim_wave.hpp).
    /// Grouped by owner for the shader (water_share::groupByOwner).
    void setSwimWaves(const std::vector<swim_wave::Wave>& waves);
    /// Bow waves and wakes behind what moves through the traced water, from
    /// the trails' points (water.frag's kelvinWake, wakeBounds.z).
    void setInteractiveWater(bool on) { interactiveWater_ = on; }
    /// Whether this frame's water and ocean are the traced ones: on, with
    /// what they need. Otherwise every liquid is the client's own (its
    /// LiquidType textures, depth ramps and blending, client_liquid.hpp), as
    /// magma and slime always are.
    [[nodiscard]] bool rtWaterDrawn() const {
        return rtFrame_.on && rtDrawn_ != VK_NULL_HANDLE;
    }

    /// How much of a point under the water the untraced sheet over it would
    /// cover, seen from `eye` (water_sheet::alpha), where the traced water is
    /// what is drawn there instead - water or ocean outside a building's
    /// interior, which writes its colour whole rather than blending it over
    /// what is under it. Nothing where the point is under no such water, or
    /// the sheet there is the untraced one.
    [[nodiscard]] std::optional<float> tracedSheetCover(const glm::vec3& point, const glm::vec3& eye) const;
    /// Where a name standing at `point` goes for the traced water: under
    /// such water, seen from above, over the picture its refraction shows
    /// (name_through_water::seenAnchor); `point` itself anywhere else.
    [[nodiscard]] glm::vec3 tracedSeenAnchor(const glm::vec3& point, const glm::vec3& eye) const;

    /// LiquidType.dbc and LiquidMaterial.dbc, for the client's liquid. Textures
    /// are loaded on a type's first draw.
    void loadClientLiquids(pipeline::AssetManager* assetManager);

    void setRefractionEnabled(bool enabled);
    bool isRefractionEnabled() const { return refractionEnabled; }
    // Display brightness (1.0 = neutral). The scene-history capture used for
    // refraction bakes this in, so the shader divides it back out.
    // Size of the target the water is drawn into. Screen-space lookups derive
    // their UVs from this rather than from the refraction texture's own size,
    // which is deliberately smaller than the frame.
    void setRenderExtent(VkExtent2D e) { renderExtent_ = e; }

    /// Where a point sits on a surface, if that surface has water there:
    /// the projection and the render mask, which every query asks first.
    std::optional<glm::vec2> wateredGridPosition(const WaterSurface& surface,
                                                 float glX, float glY) const;

    std::optional<float> getWaterHeightAt(float glX, float glY) const;
    /// How far along a ray the first liquid surface it crosses is, from either
    /// side, no farther than `maxT`.
    std::optional<float> raySurfaceHit(const glm::vec3& origin, const glm::vec3& dir, float maxT) const;
    /// The surface the traced water draws over a point, for what rides its
    /// waves (Renderer::updateWaveRide): the flat level getWaterHeightAt
    /// answers, and the waves' height over it and normal there at the
    /// shader's `time` (wave_surface::sample, the twin of water.vert). No
    /// waves - a height of 0 - where the traced water has none: while it is
    /// not drawn, on magma, slime and a building's water, and with `rideOn`
    /// false. Nothing where there is no water. Visual only: the movement,
    /// collision and the server keep the flat level.
    struct WaveSurfaceSample {
        float flatLevel = 0.0f;
        wave_surface::SurfaceSample surface;
    };
    std::optional<WaveSurfaceSample> waveSurfaceAt(float glX, float glY, float time, bool rideOn) const;
    /// For scripted runs (__WoweeTestWaterProbe): the waterline along the
    /// line from `from` toward `dir` (yards out to the first dry point, still
    /// and with the swash at the shader's `time`), the swash's level and
    /// rate there; and this frame's trail points and swimmers' rings near
    /// `centre` (x, y, age, strength each), as the shader is handed them.
    [[nodiscard]] std::string testWaterProbe(glm::vec2 from, glm::vec2 dir, float time, glm::vec2 centre,
                                             float radius) const;
    /// The waves' settings this frame, as the traced water draws them.
    [[nodiscard]] wave_surface::WaveSettings waveSettings() const;
    /// The physics waves' spectrum for this frame into frameUBO_ (pwSpecKey,
    /// pwSpecWaves): sampled here once for a lake and for the sea with the
    /// very push constants the surfaces are drawn with, rather than at every
    /// pixel and tessellated vertex.
    void fillWaveSpectra();
    /// Like getWaterHeightAt but only returns water surfaces whose height is
    /// close to the query Z (within maxAbove units above): what falls from
    /// above lands on. Not what the point is in, which the place decides
    /// (liquid_query).
    std::optional<float> getNearestWaterHeightAt(float glX, float glY, float queryZ, float maxAbove = 15.0f) const;
    /// The highest liquid surface over a point whose level is within [zLo,
    /// zHi]: what the spell target circle's liquid pass lays itself on.
    std::optional<float> levelWithin(float glX, float glY, float zLo, float zHi) const;
    std::optional<uint16_t> getWaterTypeAt(float glX, float glY) const;
    /// Every liquid cell whose middle - its centre, half way up between the
    /// liquid's lowest and highest - is within `radius` of `at`, with its
    /// LiquidType row: the ground's liquid where `ground`. Ahead of it the
    /// buildings' groups in `groups` - the ones the portal walk from the
    /// player's met, in its order - give their nearest tile of each LiquidType,
    /// at any distance.
    std::vector<audio::zone_ambience::LiquidCell>
    liquidCellsNear(const glm::vec3& at, float radius, bool ground,
                    const std::vector<minimap_indoor::GroupRef>& groups) const;
    /// The lookups of the liquid a point is in (collision_liquid.hpp; which of
    /// them counts is liquid_query's to say). A building group's over a point
    /// under its surface.
    [[nodiscard]] std::optional<liquid_place::Liquid> buildingLiquidAt(uint32_t instanceId, uint32_t group,
                                                                       const glm::vec3& world) const;
    /// The ground's: the first chunk liquid with a tile at the point that the
    /// point is under, and the ground under the point.
    [[nodiscard]] std::optional<liquid_place::Liquid> groundLiquidAt(const glm::vec3& world,
                                                                     const std::optional<float>& groundZ) const;
    /// The liquid surfaces in a box as facets facing up, two a tile with
    /// liquid: the ground's and the buildings' alike. The swim step turns them
    /// over (collision_swim.hpp).
    void gatherLiquidFacets(const glm::vec3& boxMin, const glm::vec3& boxMax,
                            std::vector<collision::Facet>& out) const;

    int getSurfaceCount() const { return static_cast<int>(surfaces.size()); }

    /// The light's water colours and alphas this frame: an ocean runs from ch14
    /// at alpha OceanShallowAlpha in the shallows to ch15 at OceanDeepAlpha in
    /// the deep, rivers and lakes from ch16 / WaterShallowAlpha to ch17 /
    /// WaterDeepAlpha. Magma and slime keep their own.
    struct LightWaterColors {
        glm::vec4 oceanClose{0.0f};   // rgb, a = alpha
        glm::vec4 oceanFar{0.0f};
        glm::vec4 riverClose{0.0f};
        glm::vec4 riverFar{0.0f};
        /// ch9, which the world light carries as its specular colour and
        /// psLiquidWater's highlight is tinted by.
        glm::vec3 sunColor{1.0f};
    };
    /// The client's 'specular' option (off by default).
    void setClientSpecular(bool on) { clientSpecular_ = on; }
    void setLightWaterColors(const LightWaterColors& colors) {
        lightWaterColors_ = colors;
        hasLightWaterColors_ = true;
    }
    /// Which building groups are in the camera's interior pass this frame
    /// (WMORenderer::groupInInteriorPass): their liquids take the camera's
    /// fog (client_liquid::liquidTakesCameraFog). Without it, the zone's.
    void setInteriorPassQuery(std::function<bool(uint32_t instanceId, uint32_t group)> query) {
        interiorPassQuery_ = std::move(query);
    }

private:
    /// The traced water's surface over `point` seen from `eye` above it, and
    /// its `level` there; null where the traced water is not what is drawn
    /// over it (tracedSheetCover).
    const WaterSurface* tracedSurfaceOver(const glm::vec3& point, const glm::vec3& eye, float& level) const;
    std::function<bool(uint32_t, uint32_t)> interiorPassQuery_;
    LightWaterColors lightWaterColors_;
    bool hasLightWaterColors_ = false;
    /// The client's 'specular' option, off by default. The client hands it,
    /// with the pixel shader flag 0x10000000, to the water material, and picks
    /// the specular water material over the plain one by it.
    bool clientSpecular_ = false;
    double clientTimeSeconds_ = 0.0;

    // --- The client's own liquid ---
    struct ClientTexSlot {
        bool loaded = false;
        client_liquid::ProceduralTex procedural = client_liquid::ProceduralTex::None;
        std::vector<std::unique_ptr<VkTexture>> frames;
        std::vector<VkDescriptorSet> sets;  // one per frame, set 1 or 2 layout
        /// Procedural water's cube units (0 and 1): one cube a frame.
        std::vector<CubeTexture> cubes;
    };
    struct ClientLiquid {
        client_liquid::LiquidTypeRecord record;
        int32_t lvf = 0;
        client_liquid::MaterialKind kind = client_liquid::MaterialKind::Water;
        std::array<ClientTexSlot, 6> slots;
    };
    std::unordered_map<uint32_t, client_liquid::LiquidTypeRecord> clientTypeRecords_;
    std::unordered_map<uint32_t, client_liquid::LiquidMaterialRecord> clientMaterials_;
    std::unordered_map<uint32_t, ClientLiquid> clientLiquids_;
    pipeline::AssetManager* assetManager_ = nullptr;

    VkDescriptorSetLayout clientTexSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout clientRampSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool clientTexPool_ = VK_NULL_HANDLE;
    VkDescriptorPool clientRampPool_ = VK_NULL_HANDLE;
    VkPipelineLayout clientPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline clientWaterPipeline_ = VK_NULL_HANDLE;
    VkPipeline clientMagmaPipeline_ = VK_NULL_HANDLE;
    VkPipeline clientWater1xPipeline_ = VK_NULL_HANDLE;
    VkPipeline clientMagma1xPipeline_ = VK_NULL_HANDLE;
    std::unique_ptr<VkTexture> clientWhiteTex_;
    VkDescriptorSet clientWhiteSet_ = VK_NULL_HANDLE;
    static constexpr VkDeviceSize kRampUBOSize = 192 * sizeof(glm::vec4);
    ::VkBuffer clientRampUBO_ = VK_NULL_HANDLE;
    VmaAllocation clientRampAlloc_ = VK_NULL_HANDLE;
    void* clientRampMapped_ = nullptr;
    VkDescriptorSet clientRampSets_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};

    // Procedural water: six units and its constants in one
    // set, drawn sets allocated afresh each frame.
    VkDescriptorSetLayout procSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout procPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline clientProcPipeline_ = VK_NULL_HANDLE;
    VkPipeline clientProc1xPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool procPools_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    static constexpr uint32_t kProcSetsPerFrame = 32;
    static constexpr VkDeviceSize kProcUBOStride = 512;
    ::VkBuffer procUBO_ = VK_NULL_HANDLE;
    VmaAllocation procAlloc_ = VK_NULL_HANDLE;
    void* procMapped_ = nullptr;
    VkSampler procCubeSampler_ = VK_NULL_HANDLE;
    std::unique_ptr<VkTexture> procGreenTex_;
    ClientTexSlot procGreenCube_;
    client_proc_water::WaveManager waves_;
    client_proc_water::CrtRand waveRand_;

    bool initProcWater(VkDescriptorSetLayout perFrameLayout);
    void destroyProcWater();
    void loadProcCubeSlot(ClientTexSlot& slot, const std::string& name);

    bool initClientLiquid(VkDescriptorSetLayout perFrameLayout);
    void destroyClientLiquid();
    /// Both client pipelines against one pass; shared by initialize,
    /// recreatePipelines and the 1x pass, so the three cannot disagree.
    void buildClientPipelines(VkRenderPass pass, VkSampleCountFlagBits samples,
                              VkPipeline& water, VkPipeline& magma, VkPipeline& proc);
    ClientLiquid* clientLiquidFor(uint32_t liquidType);
    /// What a liquid's animated texture adds on average, over its frames: once
    /// per type, for the one colour of a building's traced interior water.
    glm::vec3 interiorLiquidAverage(uint32_t liquidType);
    std::unordered_map<uint32_t, glm::vec3> interiorLiquidAverages_;
    std::unordered_set<uint32_t> interiorColorsLogged_;
    void loadClientSlot(ClientTexSlot& slot, const std::string& name);
    /// One decoded frame into a slot: texture, sampler and its set. False
    /// when no set is left (the slot stops there).
    bool uploadClientFrame(ClientTexSlot& slot, const pipeline::BLPImage& blp);
    /// T648: the client creates a liquid kind's textures at the liquid's set-up, not
    /// at its first draw. Here the frames of the slots a surface will draw are
    /// read and decoded on a worker as the surface is set up; renderClient
    /// uploads the finished ones a few at a time, and a first draw before that
    /// finishes the slot in loadClientSlot.
    struct SlotDecode {
        std::future<std::vector<pipeline::BLPImage>> images;
        std::vector<pipeline::BLPImage> ready;
        bool taken = false;
        size_t next = 0;  // frames of `ready` uploaded so far
    };
    /// Keyed by the slot, which lives in a clientLiquids_ node (stable).
    std::unordered_map<ClientTexSlot*, SlotDecode> slotDecodes_;
    /// render() has run once, so rtWaterDrawn() tells which slots are drawn.
    bool clientFrameSeen_ = false;
    void prefetchClientLiquid(const WaterSurface& surface);
    void prefetchClientSlot(ClientTexSlot& slot, const std::string& name);
    void pumpClientDecodes();
    void createClientMesh(WaterSurface& surface);
    void writeClientRamps(uint32_t frameSlot);
    /// `tracedWater`: the traced water draws the water and the ocean, so
    /// only the magma and the slime are left here.
    void renderClient(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                      bool use1x, uint32_t frameIndex, bool tracedWater);

    void createWaterMesh(WaterSurface& surface);
    void destroyWaterMesh(WaterSurface& surface);

    [[nodiscard]] uint16_t lookOfRow(uint32_t row) const;
    glm::vec4 getLiquidColor(uint16_t liquidType) const;
    float getLiquidAlpha(uint16_t liquidType) const;

    /// The material block's values for a surface (updateMaterialUBO).
    struct MaterialValues {
        glm::vec4 color{0.0f};
        float alpha = 0.0f;
        float shimmerStrength = 0.0f;
        float alphaScale = 1.0f;
        float bodyFloor = 0.0f;
    };
    [[nodiscard]] MaterialValues materialValuesOf(const WaterSurface& surface) const;
    void updateMaterialUBO(WaterSurface& surface);
    VkDescriptorSet allocateMaterialSet();
    VkExtent2D refractionCaptureExtent() const;
    void createSceneHistoryResources(VkExtent2D extent, VkFormat colorFormat, VkFormat depthFormat);
    void destroySceneHistoryResources();

    // The per-frame block (WaterFrameUBOData), a slot a frame in flight.
    void createFrameUBO();
    void destroyFrameUBO();

    VkContext* vkCtx = nullptr;

    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    // The ray traced water's: the scene's set as set 3, and its pipelines
    // (water.frag, or water_rt_hw.frag for ray queries) against the scene
    // pass and the 1x pass.
    bool rtHardware_ = false;
    VkPipelineLayout rtPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline rtPipeline_ = VK_NULL_HANDLE;
    VkPipeline rt1xPipeline_ = VK_NULL_HANDLE;
    // The same, tessellated near the camera (water_tess.vert, water.tesc,
    // water.tese), on a device with tessellation shaders and with the
    // setting on (RtWaterFrame::tessellation).
    VkPipeline rtTessPipeline_ = VK_NULL_HANDLE;
    VkPipeline rt1xTessPipeline_ = VK_NULL_HANDLE;
    /// A pipeline being compiled on a thread of its own (with ray queries it
    /// takes the driver seconds), and where it goes.
    struct RtBuild {
        std::future<VkPipeline> pipeline;
        VkPipeline* into = nullptr;
    };
    std::vector<RtBuild> rtBuilds_;
    /// This frame's, none while the traced water is not drawn.
    VkPipeline rtDrawn_ = VK_NULL_HANDLE;
    VkPipeline readyRtPipeline(bool onePass);
    bool rtDrawnOnePass_ = false;  ///< rtDrawn_ is for the single-sampled water pass
    /// The compiles under way, finished: before what they are made against goes.
    void finishRtBuilds();
    /// Set once the device is found without tessellation shaders, or their
    /// pipeline failed to build: the grid is drawn as it is from then on.
    bool tessellationOff_ = false;
    /// What the passes were like that the traced water's pipelines are for.
    struct RtPassKind {
        VkFormat colour = VK_FORMAT_UNDEFINED;
        VkFormat depth = VK_FORMAT_UNDEFINED;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        bool operator==(const RtPassKind&) const = default;
    };
    RtPassKind rtPassKind_;
    bool rtPipelineFailed_ = false;  ///< said once, the client's liquid from then on
    // The stages the water's push constants reach: the tessellation stages
    // as well where the device has them.
    VkShaderStageFlags pushStages_ = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    RtWaterFrame rtFrame_;
    VkPipeline buildWaterPipeline(VkRenderPass pass, VkSampleCountFlagBits samples, const char* fragPath,
                                  VkPipelineLayout layout, bool tessellated);
    void destroyRtPipelines();
    VkDescriptorSetLayout materialSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;  ///< the renderer's set 0, kept for the traced water's layout
    VkDescriptorPool materialDescPool = VK_NULL_HANDLE;
    VkDescriptorSetLayout sceneSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool sceneDescPool = VK_NULL_HANDLE;
    static constexpr uint32_t MAX_WATER_SETS = 16384;

    VkSampler sceneColorSampler = VK_NULL_HANDLE;
    VkSampler sceneDepthSampler = VK_NULL_HANDLE;
    // Per-frame scene history to avoid race between frames in flight
    static constexpr uint32_t SCENE_HISTORY_FRAMES = 2;
    // One frame UBO slot per frame in flight, at an offset every
    // device accepts for a uniform buffer (Vulkan caps the alignment at 256).
    static constexpr VkDeviceSize kFrameUBOStride =
        (sizeof(WaterFrameUBOData) + 255) / 256 * 256;
    struct PerFrameSceneHistory {
        VkImage colorImage = VK_NULL_HANDLE;
        VmaAllocation colorAlloc = VK_NULL_HANDLE;
        VkImageView colorView = VK_NULL_HANDLE;
        VkImage depthImage = VK_NULL_HANDLE;
        VmaAllocation depthAlloc = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        VkDescriptorSet sceneSet = VK_NULL_HANDLE;
    };
    PerFrameSceneHistory sceneHistory[SCENE_HISTORY_FRAMES];
    VkExtent2D sceneHistoryExtent = {.width = 0, .height = 0};
    bool sceneHistoryReady = false;
    mutable uint32_t renderDiagCounter_ = 0;

    // Surface disturbance trail. Points age out, spreading as they go; the
    // per-point drift is what turns a swimmer's pair of emissions into a V.
    struct WakePoint {
        glm::vec2 pos{0.0f};
        glm::vec2 drift{0.0f};
        float age = 0.0f;        // seconds
        float life = 1.0f;       // seconds
        float strength = 0.0f;
        uint64_t key = 0;        // the unit that laid it, 0 the character
    };
    std::vector<WakePoint> wakePoints_;
    bool interactiveWater_ = true;
    WaterFrameUBOData frameUBO_{};
    /// Where a trail last laid its points: the character's, and each other
    /// unit's by its guid (forgotten five seconds after it was last fed).
    struct WakeEmitter {
        glm::vec2 last{0.0f};
        bool has = false;
        float seen = 0.0f;
    };
    WakeEmitter ownWake_;
    std::unordered_map<uint64_t, WakeEmitter> unitWakes_;
    std::vector<WakeSource> pendingUnitWakes_;
    float wakeClock_ = 0.0f;
    void emitWake(WakeEmitter& emitter, const glm::vec2& pos, const glm::vec2& travelDir, float intensity,
                  bool wading, uint64_t key, size_t share);
    WakeLosses wakeLosses_;

    void uploadFrameUBO();

    ::VkBuffer frameUBOBuffer_ = VK_NULL_HANDLE;
    VmaAllocation frameUBOAlloc_ = VK_NULL_HANDLE;
    void* frameUBOMapped_ = nullptr;

    // Separate 1x water pass (used when MSAA is active)
    VkRenderPass water1xRenderPass = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> water1xFramebuffers;

    std::vector<WaterSurface> surfaces;
    bool renderingEnabled = true;
    bool refractionEnabled = false;
    VkExtent2D renderExtent_{.width = 0, .height = 0};

    // The reactive mask (water_renderer_motion.cpp): one pipeline for the
    // client's liquid mesh, one for the traced water's.
    VkRenderPass reactivePass_ = VK_NULL_HANDLE;
    VkPipeline reactiveClientPipeline_ = VK_NULL_HANDLE;
    VkPipeline reactiveTracedPipeline_ = VK_NULL_HANDLE;
};

} // namespace rendering
} // namespace wowee
