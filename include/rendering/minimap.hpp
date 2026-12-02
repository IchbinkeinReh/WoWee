#pragma once

#include "rendering/minimap_indoor.hpp"
#include "rendering/minimap_zoom.hpp"
#include "rendering/picture_cache.hpp"
#include "rendering/vk_texture.hpp"

#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <deque>
#include <algorithm>

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering {

class Camera;
class VkContext;
class VkTexture;
class VkRenderTarget;

class Minimap {
public:
    Minimap();
    ~Minimap();

    bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout, int size = 200);
    void shutdown();
    void recreatePipelines();
    /// The display pipeline, which initialize() and recreatePipelines()
    /// both build.
    void buildDisplayPipeline(VkDevice device,
                              const VkPipelineShaderStageCreateInfo& vertStage,
                              const VkPipelineShaderStageCreateInfo& fragStage);

    /// Select the render pass the display quad is recorded into.
    ///
    /// The minimap draws over the finished scene, and water is the one thing
    /// that draws after it: where water leaves the scene pass for a
    /// continuation of its own, the minimap has to follow or the water sheet is
    /// painted straight over it. Same reason SwimEffects has this.
    ///
    /// A null pass means the scene pass, which is where it goes when water has
    /// not moved. Call before initialize() or recreatePipelines().
    void setTargetPass(VkRenderPass pass, VkSampleCountFlagBits samples) {
        targetPass_ = pass;
        targetSamples_ = samples;
    }

    void setAssetManager(pipeline::AssetManager* am) { assetManager = am; }
    void setMapName(const std::string& name);

    /// Off-screen composite pass - call BEFORE the main render pass begins.
    void compositePass(VkCommandBuffer cmd, const glm::vec3& centerWorldPos);

    /// Display quad - call INSIDE the main render pass.
    void render(VkCommandBuffer cmd, const Camera& playerCamera,
                const glm::vec3& centerWorldPos, int screenWidth, int screenHeight);

    void setEnabled(bool enabled) { this->enabled = enabled; }
    [[nodiscard]] bool isEnabled() const { return enabled; }
    void toggle() { enabled = !enabled; }

    void setRotateWithCamera(bool rotate) { rotateWithCamera = rotate; }
    [[nodiscard]] bool isRotateWithCamera() const { return rotateWithCamera; }

    void setSquareShape(bool square) { squareShape = square; }
    [[nodiscard]] bool isSquareShape() const { return squareShape; }
    /// How far the map reaches from the player, in yards, at the zoom it is
    /// at (0x007f3b90: the indoor table inside).
    [[nodiscard]] float getViewRadius() const {
        return minimap_zoom::radius(getZoomLevel(), isIndoors());
    }

    /// One of the client's six levels (minimap_zoom), 0 furthest out. The
    /// client keeps one for outside and one for inside (minimapZoom and
    /// minimapInsideZoom) and these set and read the one in use, as
    /// Minimap:SetZoom and GetZoom do (0x007f3ae0, 0x007f3b40).
    void setZoomLevel(int level) {
        (isIndoors() ? insideZoomLevel_ : zoomLevel_) = minimap_zoom::clampLevel(level);
    }
    [[nodiscard]] int getZoomLevel() const {
        return isIndoors() ? insideZoomLevel_ : zoomLevel_;
    }
    /// Both levels at once, as each world entry takes them from the CVars
    /// (0x007f6730: 0x00af4e4c = minimapZoom, 0x00af4e50 = minimapInsideZoom).
    void setLevels(int outside, int inside) {
        zoomLevel_ = minimap_zoom::clampLevel(outside);
        insideZoomLevel_ = minimap_zoom::clampLevel(inside);
    }

    /// The building the player is inside, which makes this the indoor map -
    /// drawn from the WMO groups' own pictures, at the inside zoom - or none
    /// outdoors (minimap_indoor.hpp). Set every frame, before compositePass.
    void setIndoorScene(std::optional<minimap_indoor::Scene> scene);
    /// Indoors or out, as the zoom levels and MINIMAP_UPDATE_ZOOM go by: the
    /// scene's answer, or the one held over a world entry (holdIndoors).
    [[nodiscard]] bool isIndoors() const { return indoorsHeld_ ? *indoorsHeld_ : indoorScene_.has_value(); }
    /// A world entry keeps the indoor state last judged (`judged`, the frame
    /// loop's - 12340's DAT_00d39434, kept across entries and relogs) until
    /// the world around the player is in (V812 (a)): 12340 judges it
    /// (0x007f5ba0) only with that world loaded behind its loading screen,
    /// while here the player's buildings come in after the entry and the
    /// scene answers 'outside' for the frames before them - a flip out and
    /// back in, with an event each. Not the scene's own answer at the entry:
    /// after a relog that is already 'outside'.
    void holdIndoors(bool judged) { indoorsHeld_ = judged; }
    void releaseIndoors() { indoorsHeld_.reset(); }
    [[nodiscard]] bool indoorsHeld() const { return indoorsHeld_.has_value(); }
    /// The reach the indoor map would have, for finding the groups that make
    /// it up before it is known to be indoors.
    [[nodiscard]] float insideViewRadius() const {
        return minimap_zoom::radius(insideZoomLevel_, true);
    }
    void zoomIn() { if (getZoomLevel() < minimap_zoom::kLevels - 1) setZoomLevel(getZoomLevel() + 1); }
    void zoomOut() { if (getZoomLevel() > 0) setZoomLevel(getZoomLevel() - 1); }

    void setOpacity(float opacity) { opacity_ = opacity; }

    /// Where the map is drawn, in pixels from the top-left of the window.
    ///
    /// Unset, it goes in the top-right corner at its own size, which is where
    /// this client's own interface puts it. FrameXML puts it inside a frame it
    /// owns, so when the original interface is drawing the minimap the rect of
    /// that frame is handed here instead - this is a Vulkan pass of its own
    /// rather than an image the widget renderer could draw, so the map moves to
    /// the frame rather than the frame receiving the map.
    void setScreenRect(float x, float y, float w, float h) {
        rectX_ = x; rectY_ = y; rectW_ = w; rectH_ = h; haveRect_ = true;
    }
    void clearScreenRect() { haveRect_ = false; }
    /// The interface that owns the map has its frame hidden - the whole
    /// interface toggled off (UIParent:Hide()), or the Minimap frame itself.
    /// Nothing is drawn then: without a rect the map would otherwise fall
    /// back to the corner this client's own interface puts it in, a bare
    /// disc over the world.
    void setFrameHidden(bool hidden) { frameHidden_ = hidden; }
    /// How opaque that frame is: the map is as it is.
    void setFrameAlpha(float alpha) { frameAlpha_ = alpha; }
    [[nodiscard]] float frameAlpha() const { return frameAlpha_; }
    [[nodiscard]] bool isShown() const { return enabled && !frameHidden_; }
    /// Where the map is actually being drawn, when something placed it.
    ///
    /// The marker pass needs this: it used to assume the corner this client
    /// puts its own minimap in, and when FrameXML draws the ring the map moves
    /// to whatever rect the Minimap widget occupies. Blips computed against
    /// the old corner land beside the map rather than on it.
    [[nodiscard]] bool hasScreenRect() const { return haveRect_; }
    /// Where render() puts the map, as a fraction of the window (x, y, w, h).
    [[nodiscard]] glm::vec4 screenUvRect(int screenWidth, int screenHeight) const;
    [[nodiscard]] float screenRectX() const { return rectX_; }
    [[nodiscard]] float screenRectY() const { return rectY_; }
    [[nodiscard]] float screenRectW() const { return rectW_; }
    [[nodiscard]] float screenRectH() const { return rectH_; }

    // Public accessors for WorldMap
    VkTexture* getOrLoadTileTexture(int tileX, int tileY);
    void ensureTRSParsed() { if (!trsParsed) parseTRS(); }
    [[nodiscard]] const std::string& getMapName() const { return mapName; }

private:
    void parseTRS();
    /// A minimap texture by its md5translate name ("Azeroth\\map32_49",
    /// without .blp), or null when the table or the archive has none.
    VkTexture* loadTrsTexture(const std::string& key);
    void updateTileDescriptors(uint32_t frameIdx, int centerTileX, int centerTileY);

    VkContext* vkCtx = nullptr;
    /// Null until something says otherwise - see setTargetPass.
    VkRenderPass targetPass_ = VK_NULL_HANDLE;
    VkSampleCountFlagBits targetSamples_ = VK_SAMPLE_COUNT_1_BIT;
    pipeline::AssetManager* assetManager = nullptr;
    std::string mapName = "Azeroth";

    // TRS lookup: "Azeroth\map32_49" → "e7f0dea73ee6baca78231aaf4b7e772a"
    std::unordered_map<std::string, std::string> trsLookup;
    bool trsParsed = false;

    // Tile texture cache, by the hash in the file's name. What is drawn of it is held by
    // pointer until the composite has been recorded, so a round of it is a composite's.
    static constexpr size_t MAX_TILE_CACHE = 128;
    PictureCache<VkTexture> tileTextures_{MAX_TILE_CACHE};
    void endTileRound();
    std::unique_ptr<VkTexture> noDataTexture;

    // Composite render target (GRID x GRID tiles)
    std::unique_ptr<VkRenderTarget> compositeTarget;
    static constexpr int TILE_PX = 256;
    // The composite is a square of GRID x GRID tiles around the player's own.
    // The furthest zoom reaches 233 yards each way (minimap_zoom) and the
    // player can stand anywhere in the middle tile, so one tile (533 yards)
    // past it on every side is enough.
    static constexpr int GRID = 3;
    static constexpr int COMPOSITE_PX = TILE_PX * GRID;

    // Shared quad vertex buffer (6 verts, pos2 + uv2 = 16 bytes/vert)
    ::VkBuffer quadVB = VK_NULL_HANDLE;
    VmaAllocation quadVBAlloc = VK_NULL_HANDLE;

    // Descriptor resources (shared layout: 1 combined image sampler at binding 0)
    VkDescriptorSetLayout samplerSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    static constexpr uint32_t MAX_DESC_SETS = 2 * GRID * GRID + 2;

    // Tile composite pipeline (renders into VkRenderTarget)
    VkPipeline tilePipeline = VK_NULL_HANDLE;
    VkPipelineLayout tilePipelineLayout = VK_NULL_HANDLE;
    VkDescriptorSet tileDescSets[2][GRID * GRID] = {};  // [frameInFlight][tileSlot]

    // Display pipeline (renders into main render pass)
    VkPipeline displayPipeline = VK_NULL_HANDLE;
    VkPipelineLayout displayPipelineLayout = VK_NULL_HANDLE;
    VkDescriptorSet displayDescSet = VK_NULL_HANDLE;
    /// Textures\MinimapMask, the round cut the map is drawn through
    /// (0x00581740's second stage), read on the first composite.
    std::unique_ptr<VkTexture> maskTexture_;
    VkDescriptorSet maskDescSet = VK_NULL_HANDLE;
    bool maskTried_ = false;
    bool maskLoaded_ = false;
    std::string maskPath_;
    uint32_t maskGeneration_ = 0;
    void loadMask();

    int mapSize = 200;
    int zoomLevel_ = minimap_zoom::kDefaultLevel;
    int insideZoomLevel_ = minimap_zoom::kDefaultLevel;

    // Indoors (setIndoorScene). The composite is then the area about the
    // player rather than the terrain tiles, and compositeCenter_ and
    // compositeSpan_ say where it is, in render axes.
    std::optional<minimap_indoor::Scene> indoorScene_;
    std::optional<bool> indoorsHeld_;   ///< holdIndoors
    bool indoorDirty_ = false;
    // A picture asked for was still coming from the streaming server.
    bool picturesPending_ = false;
    bool compositeIndoors_ = false;
    glm::vec2 compositeCenter_{0.0f};
    float compositeSpan_ = 1.0f;
    /// The client draws at most 256 pictures (0x007f5ba0's 0x100).
    static constexpr uint32_t MAX_INDOOR_TILES = 256;
    VkPipeline indoorPipeline = VK_NULL_HANDLE;
    VkPipelineLayout indoorPipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool indoorDescPool = VK_NULL_HANDLE;
    VkDescriptorSet indoorDescSets[2][MAX_INDOOR_TILES] = {};
    void compositeIndoor(VkCommandBuffer cmd);
    bool enabled = true;
    bool rotateWithCamera = false;
    bool squareShape = false;
    float opacity_ = 1.0f;
    bool  haveRect_ = false;
    bool  frameHidden_ = false;
    float frameAlpha_ = 1.0f;
    float rectX_ = 0.0f, rectY_ = 0.0f, rectW_ = 0.0f, rectH_ = 0.0f;

    // Throttling
    float updateIntervalSec = 0.25f;
    float updateDistance = 6.0f;
    std::chrono::steady_clock::time_point lastUpdateTime{};
    glm::vec3 lastUpdatePos{0.0f};
    bool hasCachedFrame = false;

    // Tile tracking
    int lastCenterTileX = -1;
    int lastCenterTileY = -1;

    // No arrow here: the player's arrow is the interface's MinimapArrow,
    // drawn with the blips (GameScreen::renderMinimapPlayerArrow).
};

} // namespace rendering
} // namespace wowee
