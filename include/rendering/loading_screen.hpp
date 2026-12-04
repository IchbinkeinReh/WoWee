#pragma once

#include <vulkan/vulkan.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include "rendering/loading_screen_route.hpp"

struct SDL_Window;
struct ImDrawList;

namespace wowee::pipeline { class AssetManager; }

namespace wowee {
namespace rendering {

class VkContext;

class LoadingScreen {
public:
    LoadingScreen();
    ~LoadingScreen();

    /// The map's picture (0x00409ed0) and the bar's textures (0x0040a990).
    /// From here until shutdown() the world's sound is held, as behind the
    /// client's loading screen nothing of the world plays (0x0040a920,
    /// audio/world_sound_hold.hpp).
    bool initialize(pipeline::AssetManager* assets, uint32_t mapId);
    void shutdown();

    // Render the loading screen: the picture and the bar (0x0040a270)
    void render();
    /// Whether a frame may rebuild the swapchain. Not while a renderer makes its pipelines:
    /// the pass it makes them for would go with it.
    void setMayRebuild(bool may) { mayRebuild_ = may; }
    /// The same picture and bar over whatever this frame's interface draws
    /// (ImGui's foreground list), for the world's first frames: they run
    /// behind it, as everything before them did (Application::worldSettle).
    void drawOverlay();

    /// The player crosses to another continent on a ship or zeppelin
    /// (SMSG_TRANSFER_PENDING's transport, 0x0040ad50): the transport's taxi
    /// path and the map it leaves. Before initialize(); where the crossing
    /// can be drawn the screen is the Azeroth map with it, else the map's own.
    /// `leftFrom` (wire X and Y), for a route that stays on one map: where
    /// the passenger left from (loading_screen_route::build).
    void setTransportCrossing(uint32_t taxiPathId, uint32_t fromMapId,
                              std::optional<loading_screen_route::Point> leftFrom = std::nullopt) {
        crossingPath_ = taxiPathId;
        crossingFromMap_ = fromMapId;
        crossingLeftFrom_ = leftFrom;
    }

    /// The tip it shows (0x00407e30), as 0x0040ab70 draws it.
    void setTip(const std::string& tip);

    /// The bar only fills: a value under what it shows is ignored, and it is
    /// held to 0 - 1 (0x0040af40, 0x004079d0). A new screen starts empty
    /// (initialize, as 0x0040ab70 does).
    void setProgress(float progress) {
        if (!(progress >= loadProgress)) return;
        loadProgress = progress > 1.0f ? 1.0f : progress;
    }
    /// What is being loaded, for the log: the client's screen says nothing.
    void setStatus(const std::string& status);

    // Must be set before initialize() for Vulkan texture upload
    void setVkContext(VkContext* ctx) { vkCtx = ctx; }
    void setSDLWindow(SDL_Window* win) { sdlWindow = win; }

private:
    bool mayRebuild_ = true;

    // T458's probe: the frames this screen drew and its longest wait between
    // two of them, to the log when it goes (MCP's frame counter counts only
    // the main loop's frames, not these).
    std::chrono::steady_clock::time_point lastDrawn_{};
    uint32_t framesDrawn_ = 0;
    float longestGapMs_ = 0.0f;
    /// The last status set (setStatus), named with a long gap.
    std::string status_;
    void noteDrawn();

    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet descriptor = VK_NULL_HANDLE; // ImGui texture handle
    };
    bool loadTexture(pipeline::AssetManager* assets, const std::string& path, Texture& out);
    bool upload(const uint8_t* rgba, int width, int height, Texture& out);
    void drawPicture(ImDrawList* drawList, float screenW, float screenH) const;
    void drawTip(ImDrawList* drawList, float screenW, float screenH) const;
    void release(Texture& tex);
    /// 0x00409880 and 0x0040a160: the crossing and its textures, or nothing.
    bool loadCrossing(pipeline::AssetManager* assets);
    void drawCrossing(ImDrawList* drawList, float screenW, float screenH) const;

    VkContext* vkCtx = nullptr;
    SDL_Window* sdlWindow = nullptr;

    Texture picture_;
    /// The picture is the 16:10 "Wide" one (0x00b2fed8).
    bool widePicture_ = false;
    std::array<Texture, 2> bar_;  ///< loading_screen::kBar's pieces

    uint32_t crossingPath_ = 0;
    uint32_t crossingFromMap_ = 0;
    std::optional<loading_screen_route::Point> crossingLeftFrom_;
    std::optional<loading_screen_route::Route> crossing_;
    Texture dynamicElements_;
    std::array<Texture, 12> worldTiles_;

    std::string tip_;
    float loadProgress = 0.0f;
    /// This screen holds the world's sound (AudioEngine::beginWorldSoundHold).
    bool holdsWorldSound_ = false;
};

} // namespace rendering
} // namespace wowee
