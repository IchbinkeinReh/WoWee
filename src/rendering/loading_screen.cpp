#include "rendering/loading_screen.hpp"
#include "rendering/loading_screen_layout.hpp"
#include "audio/audio_engine.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/dbc_loader.hpp"

#include <SDL3/SDL_vulkan.h>
#include "rendering/vk_context.hpp"
#include "core/load_stage.hpp"
#include "core/logger.hpp"
#include "pipeline/data_stream.hpp"
#include "rendering/loading_tip.hpp"
#include "ui/interface_fonts.hpp"
#include "ui/text_markup.hpp"
#include "ui/text_wrap.hpp"
#include "ui/stream_progress.hpp"
#include "pipeline/stream_wait.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_vulkan.h>
#include <imgui_impl_sdl3.h>
#include <SDL3/SDL.h>
#ifdef WOWEE_VR
#include "vr/vr_runtime.hpp"
#endif
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// The one definition of stb_image the other image readers link against.
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

namespace wowee {
namespace rendering {

#ifdef __ANDROID__
namespace {
// The kB value of the line starting with `key` in a /proc file, -1 if none.
long procKb(const char* path, const char* key) {
    std::FILE* f = std::fopen(path, "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    const size_t keyLen = std::strlen(key);
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, key, keyLen) == 0) {
            kb = std::strtol(line + keyLen, nullptr, 10);
            break;
        }
    }
    std::fclose(f);
    return kb;
}

// The process's resident memory and what the system has left, for a log
// that ends with no crash report (the low-memory killer sends no signal).
void logLoadingMemory(const char* when, float longestGapMs) {
    const long rss = procKb("/proc/self/status", "VmRSS:");
    // What the resident set is made of: the heap and the like (anonymous),
    // mapped files (the system may drop and read those again), shared memory.
    const long anon = procKb("/proc/self/status", "RssAnon:");
    const long file = procKb("/proc/self/status", "RssFile:");
    const long shmem = procKb("/proc/self/status", "RssShmem:");
    const long swap = procKb("/proc/self/status", "VmSwap:");
    const long avail = procKb("/proc/meminfo", "MemAvailable:");
    const char* stage = core::loadStage();
    LOG_WARNING("Loading memory (", when, "): RSS ", rss / 1024, " MB (anon ", anon / 1024, ", file ", file / 1024,
                ", shmem ", shmem / 1024, ", swapped ", swap / 1024, "), available ", avail / 1024,
                " MB, longest main-thread stall so far ", static_cast<int>(longestGapMs), " ms, stage '",
                stage ? stage : "", "'");
}
}  // namespace
#endif

LoadingScreen::LoadingScreen() = default;

LoadingScreen::~LoadingScreen() {
    shutdown();
}

bool LoadingScreen::initialize(pipeline::AssetManager* assets, uint32_t mapId) {
    LOG_INFO("Initializing loading screen (Vulkan/ImGui)");
    loadProgress = 0.0f;
    // The streaming cache's limit, held during play: at each loading screen,
    // before the new place is read (pipeline/data_stream).
    pipeline::DataStream::instance().enforceCacheLimit("loading screen");
    if (!holdsWorldSound_) {
        audio::AudioEngine::instance().beginWorldSoundHold();
        holdsWorldSound_ = true;
        // Behind it the main thread may wait for streamed data.
        pipeline::stream_wait::loadingScreenShown(true);
#ifdef __ANDROID__
        logLoadingMemory("start", 0.0f);
#endif
    }
    namespace ls = loading_screen;
    // 0x0040ad50: a crossing that can be drawn is the whole screen - the
    // map's picture is not loaded (0x00ab63bc goes to -1) and no bar is drawn.
    crossing_.reset();
    if (crossingPath_ != 0 && loadCrossing(assets)) {
        LOG_INFO("Loading screen initialized: map ", mapId, " - the crossing of taxi path ",
                 crossingPath_, " from map ", crossingFromMap_);
        return true;
    }
    // 0x00409ed0: the map's LoadingScreens row (Map +0x24), its "Wide"
    // version on a screen wider than 4:3 where it has one, else the row's
    // picture, else the default.
    std::string fileName;
    bool hasWide = false;
    if (assets && assets->isInitialized()) {
        const auto* layouts = pipeline::getActiveDBCLayout();
        const auto* mapLayout = layouts ? layouts->getLayout("Map") : nullptr;
        const auto* screenLayout = layouts ? layouts->getLayout("LoadingScreens") : nullptr;
        const uint32_t screenField = mapLayout ? mapLayout->tryField("LoadingScreenID") : 0xFFFFFFFFu;
        auto mapDbc = screenField != 0xFFFFFFFFu ? assets->loadDBC("Map.dbc") : nullptr;
        auto screenDbc = screenLayout ? assets->loadDBC("LoadingScreens.dbc") : nullptr;
        if (mapDbc && mapDbc->isLoaded() && screenDbc && screenDbc->isLoaded() &&
            screenField < mapDbc->getFieldCount()) {
            const int32_t mapRow = mapDbc->findRecordById(mapId);
            const uint32_t screenId = mapRow >= 0 ? mapDbc->getUInt32(static_cast<uint32_t>(mapRow), screenField) : 0;
            const int32_t screenRow = screenId ? screenDbc->findRecordById(screenId) : -1;
            const uint32_t fileField = screenLayout->tryField("FileName");
            const uint32_t wideField = screenLayout->tryField("HasWideScreen");
            if (screenRow >= 0 && fileField < screenDbc->getFieldCount()) {
                fileName = screenDbc->getString(static_cast<uint32_t>(screenRow), fileField);
                hasWide = wideField < screenDbc->getFieldCount() &&
                          screenDbc->getUInt32(static_cast<uint32_t>(screenRow), wideField) != 0;
            }
        }
    }
    float screenAspect = 0.0f;
    if (vkCtx) {
        const VkExtent2D extent = vkCtx->getSwapchainExtent();
        if (extent.height > 0) screenAspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
    }
    widePicture_ = false;
    if (!fileName.empty() && ls::wantsWidePicture(screenAspect, hasWide))
        widePicture_ = loadTexture(assets, ls::widePicturePath(fileName), picture_);
    if (!widePicture_ && !fileName.empty()) loadTexture(assets, fileName, picture_);
    if (!picture_.descriptor) loadTexture(assets, ls::kDefaultPicture, picture_);
    for (size_t i = 0; i < ls::kBar.size(); ++i) loadTexture(assets, ls::kBar[i].texture, bar_[i]);
    LOG_INFO("Loading screen initialized: map ", mapId, " picture '", fileName, "'", widePicture_ ? " (wide)" : "");
    return true;
}

void LoadingScreen::setStatus(const std::string& status) {
    LOG_DEBUG("Loading: ", status);
    status_ = status;
}

void LoadingScreen::setTip(const std::string& tip) { tip_ = loading_tip::trimmed(tip); }

void LoadingScreen::release(Texture& tex) {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    // ImGui manages the descriptor set's lifetime.
    tex.descriptor = VK_NULL_HANDLE;
    if (tex.view) { vkDestroyImageView(device, tex.view, nullptr); tex.view = VK_NULL_HANDLE; }
    if (tex.image) { vkDestroyImage(device, tex.image, nullptr); tex.image = VK_NULL_HANDLE; }
    if (tex.memory) { vkFreeMemory(device, tex.memory, nullptr); tex.memory = VK_NULL_HANDLE; }
}

void LoadingScreen::noteDrawn() {
    const auto now = std::chrono::steady_clock::now();
    // The longest load step since the frame before (core/load_stage.hpp);
    // taken every frame so each gap counts only its own steps.
    int64_t longestStepMs = 0;
    const char* longestStep = core::takeLongestStep(longestStepMs);
    if (framesDrawn_ > 0) {
        const float gapMs = std::chrono::duration<float, std::milli>(now - lastDrawn_).count();
        if (gapMs > longestGapMs_) longestGapMs_ = gapMs;
#ifdef __ANDROID__
        // A phone answers no input meanwhile: from half a second.
        constexpr float kReportGapMs = 500.0f;
#else
        constexpr float kReportGapMs = 1000.0f;
#endif
        if (gapMs >= kReportGapMs) {
            // The step the gap was in when it ended (core/load_stage.hpp),
            // and the status the screen showed through it.
            const char* stage = core::loadStage();
            LOG_WARNING("Loading screen: no frame for ", static_cast<int>(gapMs), " ms (status '", status_,
                        "', stage '", stage ? stage : "", "', longest step '", longestStep, "' ",
                        longestStepMs, " ms)");
        }
    }
#ifdef __ANDROID__
    // Every ~2 s of the load (frame times; one loading screen at a time), at
    // most three minutes' worth per screen; the "end" line follows anyway.
    static std::chrono::steady_clock::time_point lastMemoryLog{};
    static int memoryLinesRemaining = 0;
    if (framesDrawn_ == 0) {
        memoryLinesRemaining = 90;
        lastMemoryLog = now;
    } else if (memoryLinesRemaining > 0 && now - lastMemoryLog >= std::chrono::seconds(2)) {
        --memoryLinesRemaining;
        logLoadingMemory("during", longestGapMs_);
        lastMemoryLog = now;
    }
#endif
    lastDrawn_ = now;
    ++framesDrawn_;
}

void LoadingScreen::shutdown() {
    if (framesDrawn_ > 0) {
        LOG_INFO("Loading screen: ", framesDrawn_, " frames drawn, longest wait between two ",
                 static_cast<int>(longestGapMs_), " ms");
#ifdef __ANDROID__
        logLoadingMemory("end", longestGapMs_);
#endif
        framesDrawn_ = 0;
        longestGapMs_ = 0.0f;
    }
    // The world is shown: what it asked for while the screen was up starts.
    if (holdsWorldSound_) {
        holdsWorldSound_ = false;
        audio::AudioEngine::instance().endWorldSoundHold();
        pipeline::stream_wait::loadingScreenShown(false);
    }
    if (!vkCtx) return;
    bool any = picture_.image || bar_[0].image || bar_[1].image || dynamicElements_.image;
    for (const Texture& tex : worldTiles_) any = any || tex.image;
    if (!any) return;
    ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
    release(picture_);
    for (Texture& tex : bar_) release(tex);
    release(dynamicElements_);
    for (Texture& tex : worldTiles_) release(tex);
    crossing_.reset();
}

bool LoadingScreen::loadCrossing(pipeline::AssetManager* assets) {
    namespace lr = loading_screen_route;
    if (!assets || !assets->isInitialized()) return false;
    auto nodeDbc = assets->loadDBC("TaxiPathNode.dbc");
    auto splineDbc = assets->loadDBC("LoadingScreenTaxiSplines.dbc");
    auto continentDbc = assets->loadDBC("WorldMapContinent.dbc");
    if (!nodeDbc || !nodeDbc->isLoaded() || nodeDbc->getFieldCount() < 8 || !splineDbc ||
        !splineDbc->isLoaded() || splineDbc->getFieldCount() < 19 || !continentDbc ||
        !continentDbc->isLoaded() || continentDbc->getFieldCount() < 9) {
        return false;
    }
    std::vector<lr::PathNode> nodes;
    nodes.reserve(nodeDbc->getRecordCount());
    for (uint32_t i = 0; i < nodeDbc->getRecordCount(); ++i) {
        lr::PathNode n;
        n.id = nodeDbc->getUInt32(i, 0);
        n.pathId = nodeDbc->getUInt32(i, 1);
        n.mapId = nodeDbc->getUInt32(i, 3);
        n.x = nodeDbc->getFloat(i, 4);
        n.y = nodeDbc->getFloat(i, 5);
        n.flags = nodeDbc->getUInt32(i, 7);
        nodes.push_back(n);
    }
    std::vector<lr::SplineRow> rows;
    for (uint32_t i = 0; i < splineDbc->getRecordCount(); ++i) {
        if (splineDbc->getUInt32(i, 1) != crossingPath_) continue;
        lr::SplineRow r;
        r.pathId = crossingPath_;
        for (uint32_t k = 0; k < 8; ++k) {
            r.x[k] = splineDbc->getFloat(i, 2 + k);
            r.y[k] = splineDbc->getFloat(i, 10 + k);
        }
        r.legIndex = splineDbc->getUInt32(i, 18);
        rows.push_back(r);
    }
    // 0x00544090: the last WorldMapContinent row for the map.
    auto continentOf = [&](uint32_t map) -> std::optional<lr::Continent> {
        for (uint32_t i = continentDbc->getRecordCount(); i-- > 0;) {
            if (continentDbc->getUInt32(i, 1) != map) continue;
            return lr::Continent{continentDbc->getFloat(i, 6), continentDbc->getFloat(i, 7),
                                 continentDbc->getFloat(i, 8)};
        }
        return std::nullopt;
    };
    auto route = lr::build(nodes, rows, crossingPath_, crossingFromMap_, continentOf, crossingLeftFrom_);
    if (!route) return false;
    // 0x0040a160: the trail's sprites and the twelve tiles, all or none.
    bool ok = loadTexture(assets, lr::kDynamicElements, dynamicElements_);
    for (size_t i = 0; ok && i < worldTiles_.size(); ++i) {
        ok = loadTexture(assets, "Interface\\WorldMap\\World\\World" + std::to_string(i + 1),
                         worldTiles_[i]);
    }
    if (!ok) {
        if (vkCtx) ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
        release(dynamicElements_);
        for (Texture& tex : worldTiles_) release(tex);
        return false;
    }
    crossing_ = std::move(route);
    return true;
}

void LoadingScreen::drawCrossing(ImDrawList* drawList, float screenW, float screenH) const {
    // 0x00409010: the tiles, then 0x00408e10: the dots the progress has
    // reached and the two markers over them, in the 4:3 viewport.
    namespace lr = loading_screen_route;
    const float aspect = screenH > 0.0f ? screenW / screenH : 0.0f;
    const loading_screen::Rect view = loading_screen::pictureViewport(aspect, false);
    const float vx = view.x0 * screenW, vw = (view.x1 - view.x0) * screenW;
    const float vy = view.y0 * screenH, vh = (view.y1 - view.y0) * screenH;
    auto at = [&](float x, float y) { return ImVec2(vx + x * vw, screenH - (vy + y * vh)); };
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            const Texture& tex = worldTiles_[static_cast<size_t>(row * 4 + col)];
            if (!tex.descriptor) continue;
            const lr::Tile t = lr::tile(col, row);
            drawList->AddImage(reinterpret_cast<ImTextureID>(tex.descriptor), at(t.x0, t.yTop),
                               at(t.x1, t.yBottom), ImVec2(0.0f, 0.0f), ImVec2(t.uMax, t.vMax));
        }
    }
    if (!dynamicElements_.descriptor || !crossing_) return;
    const auto id = reinterpret_cast<ImTextureID>(dynamicElements_.descriptor);
    auto sprite = [&](const lr::Sprite& s, const lr::Point& p) {
        drawList->AddImage(id, at(p.x - s.halfW, p.y + s.halfH), at(p.x + s.halfW, p.y - s.halfH),
                           ImVec2(s.u0, s.v0), ImVec2(s.u1, s.v1));
    };
    const size_t shown = crossing_->shownDots(loadProgress);
    for (size_t k = 0; k < shown; ++k) sprite(lr::kDot, crossing_->dots[k]);
    sprite(lr::kStart, crossing_->start);
    sprite(lr::kEnd, crossing_->end);
}

static uint32_t findMemoryType(VkPhysicalDevice physDevice, uint32_t typeFilter, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties memProperties;
    vkGetPhysicalDeviceMemoryProperties(physDevice, &memProperties);
    for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++) {
        if ((typeFilter & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    LOG_ERROR("LoadingScreen: no suitable memory type found");
    return UINT32_MAX;
}

bool LoadingScreen::loadTexture(pipeline::AssetManager* assets, const std::string& path, Texture& out) {
    if (!assets || !assets->isInitialized()) return false;
    std::string blp = path;
    if (blp.size() < 4 || (blp.compare(blp.size() - 4, 4, ".blp") != 0 && blp.compare(blp.size() - 4, 4, ".BLP") != 0))
        blp += ".blp";
    pipeline::BLPImage image = assets->loadTexture(blp);
    if (!image.isValid() || image.data.empty()) {
        LOG_WARNING("Loading screen: no texture at ", blp);
        return false;
    }
    if (out.image) {
        ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
        release(out);
    }
    return upload(image.data.data(), image.width, image.height, out);
}

bool LoadingScreen::upload(const uint8_t* rgba, int imageWidth, int imageHeight, Texture& out) {
    if (!vkCtx) {
        LOG_WARNING("No VkContext for loading screen image");
        return false;
    }
    VkDevice device = vkCtx->getDevice();
    VkPhysicalDevice physDevice = vkCtx->getPhysicalDevice();
    VkDeviceSize imageSize = static_cast<VkDeviceSize>(imageWidth) * imageHeight * 4;

    // Create staging buffer
    VkBuffer stagingBuffer;
    VkDeviceMemory stagingMemory;
    {
        VkBufferCreateInfo bufInfo{};
        bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufInfo.size = imageSize;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        vkCreateBuffer(device, &bufInfo, nullptr, &stagingBuffer);

        VkMemoryRequirements memReqs;
        vkGetBufferMemoryRequirements(device, stagingBuffer, &memReqs);

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = memReqs.size;
        allocInfo.memoryTypeIndex = findMemoryType(physDevice, memReqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vkAllocateMemory(device, &allocInfo, nullptr, &stagingMemory);
        vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0);

        void* mapped;
        vkMapMemory(device, stagingMemory, 0, imageSize, 0, &mapped);
        std::memcpy(mapped, rgba, imageSize);
        vkUnmapMemory(device, stagingMemory);
    }

    // Create image
    {
        VkImageCreateInfo imgInfo{};
        imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgInfo.imageType = VK_IMAGE_TYPE_2D;
        imgInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imgInfo.extent = {.width = static_cast<uint32_t>(imageWidth), .height = static_cast<uint32_t>(imageHeight), .depth = 1};
        imgInfo.mipLevels = 1;
        imgInfo.arrayLayers = 1;
        imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vkCreateImage(device, &imgInfo, nullptr, &out.image);

        VkMemoryRequirements memReqs;
        vkGetImageMemoryRequirements(device, out.image, &memReqs);

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = memReqs.size;
        allocInfo.memoryTypeIndex = findMemoryType(physDevice, memReqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        vkAllocateMemory(device, &allocInfo, nullptr, &out.memory);
        vkBindImageMemory(device, out.image, out.memory, 0);
    }

    // Transfer: transition, copy, transition
    vkCtx->immediateSubmit([&](VkCommandBuffer cmd) {
        // Transition to transfer dst
        VkImageMemoryBarrier2 barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = out.image;
        barrier.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        VkDependencyInfo barrierDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        barrierDep.dependencyFlags = 0;
        barrierDep.imageMemoryBarrierCount = 1;
        barrierDep.pImageMemoryBarriers = &barrier;
        cmdPipelineBarrier2(cmd, barrierDep);

        // Copy buffer to image
        VkBufferImageCopy region{};
        region.imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
        region.imageExtent = {.width = static_cast<uint32_t>(imageWidth), .height = static_cast<uint32_t>(imageHeight), .depth = 1};
        vkCmdCopyBufferToImage(cmd, stagingBuffer, out.image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        // Transition to shader read
        barrier.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkDependencyInfo toReadDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        toReadDep.imageMemoryBarrierCount = 1;
        toReadDep.pImageMemoryBarriers = &barrier;
        cmdPipelineBarrier2(cmd, toReadDep);
    });

    // Cleanup staging. Inside an upload batch immediateSubmit only recorded
    // the copy, so the batch frees the staging once the copy has run;
    // otherwise the submit has already waited and it goes now.
    if (vkCtx->isInUploadBatch()) {
        vkCtx->deferRawStagingCleanup(stagingBuffer, stagingMemory);
    } else {
        vkDestroyBuffer(device, stagingBuffer, nullptr);
        vkFreeMemory(device, stagingMemory, nullptr);
    }

    // Create image view
    {
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = out.image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        viewInfo.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
        vkCreateImageView(device, &viewInfo, nullptr, &out.view);
    }

    // Create sampler
    VkSampler sampler = VK_NULL_HANDLE;
    {
        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.magFilter = VK_FILTER_LINEAR;
        samplerInfo.minFilter = VK_FILTER_LINEAR;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampler = vkCtx->getOrCreateSampler(samplerInfo);  // owned by VkContext's cache
    }

    // Register with ImGui as a texture
    out.descriptor = ImGui_ImplVulkan_AddTexture(sampler, out.view,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    return true;
}

void LoadingScreen::drawPicture(ImDrawList* drawList, float screenW, float screenH) const {
    // 0x0040a270: the screen black, the picture in a viewport of its own
    // shape, and on it the bar - its fill, then its border (0x004090c0).
    if (crossing_) {
        drawCrossing(drawList, screenW, screenH);
        return;
    }
    namespace ls = loading_screen;
    const float aspect = screenH > 0.0f ? screenW / screenH : 0.0f;
    const ls::Rect view = ls::pictureViewport(aspect, widePicture_);
    // A rectangle of the viewport's 0..1, y up, in ImGui's pixels, y down.
    auto toScreen = [&](const ls::Rect& r, ImVec2& p0, ImVec2& p1) {
        const float vx = view.x0 * screenW, vw = (view.x1 - view.x0) * screenW;
        const float vy = view.y0 * screenH, vh = (view.y1 - view.y0) * screenH;
        p0 = ImVec2(vx + r.x0 * vw, screenH - (vy + r.y1 * vh));
        p1 = ImVec2(vx + r.x1 * vw, screenH - (vy + r.y0 * vh));
    };
    if (picture_.descriptor) {
        ImVec2 p0, p1;
        toScreen(ls::Rect{}, p0, p1);
        drawList->AddImage(reinterpret_cast<ImTextureID>(picture_.descriptor), p0, p1);
    }
    for (size_t i = 0; i < ls::kBar.size(); ++i) {
        if (!bar_[i].descriptor) continue;
        ImVec2 p0, p1;
        toScreen(ls::barPieceRect(ls::kBar[i], loadProgress), p0, p1);
        if (p1.x <= p0.x) continue;
        drawList->AddImage(reinterpret_cast<ImTextureID>(bar_[i].descriptor), p0, p1);
    }

}

void LoadingScreen::drawTip(ImDrawList* drawList, float screenW, float screenH) const {
    ImFont* font = tip_.empty() ? nullptr : ui::interfaceFaceOrDefault("Fonts\\FRIZQT__.TTF");
    if (!font) return;
    namespace lt = loading_tip;
    const lt::Place at = lt::place(screenW, screenH);
    const auto widthOf = [&](const std::string& piece) {
        return font->CalcTextSizeA(at.size, FLT_MAX, 0.0f, piece.c_str()).x;
    };
    const auto lines = ui::wrapText(ui::parseMarkup(tip_), at.width, false, widthOf);
    float y = at.foot - ui::textHeight(lines.size(), at.size, at.spacing);
    for (const auto& line : lines) {
        float x = at.left;
        for (const ui::WrapRun& run : line) {
            const ImU32 colour =
                run.hasColor ? IM_COL32(static_cast<int>(run.rgba[0] * 255.0f), static_cast<int>(run.rgba[1] * 255.0f),
                                        static_cast<int>(run.rgba[2] * 255.0f), lt::kAlpha)
                             : IM_COL32(lt::kGrey, lt::kGrey, lt::kGrey, lt::kAlpha);
            drawList->AddText(font, at.size, ImVec2(x + at.shadowX, y + at.shadowY), IM_COL32(0, 0, 0, lt::kAlpha),
                              run.text.c_str());
            drawList->AddText(font, at.size, ImVec2(x, y), colour, run.text.c_str());
            x += widthOf(run.text);
        }
        y += at.size + at.spacing;
    }
}

void LoadingScreen::drawOverlay() {
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    ImDrawList* drawList = ImGui::GetForegroundDrawList();
    // Black first, as the screen is black around a picture of another shape.
    drawList->AddRectFilled(ImVec2(0.0f, 0.0f), size, IM_COL32(0, 0, 0, 255));
    drawPicture(drawList, size.x, size.y);
    drawTip(drawList, size.x, size.y);
    ui::drawStreamProgress(drawList, size.x, size.y);
}

void LoadingScreen::render() {
    noteDrawn();
    // If a frame is already in progress (e.g. called from a UI callback),
    // end it before starting our own
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (ctx && ctx->FrameCount >= 0 && ctx->WithinFrameScope) {
        ImGui::EndFrame();
    }

    ImGuiIO& io = ImGui::GetIO();
    float screenW = io.DisplaySize.x;
    float screenH = io.DisplaySize.y;

    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    // A fullscreen window to draw in. NoInputs keeps it from swallowing
    // clicks, NoBringToFrontOnFocus from climbing over other windows.
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(screenW, screenH));
    ImGui::Begin("##LoadingScreen", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoBringToFrontOnFocus);

    drawPicture(ImGui::GetWindowDrawList(), screenW, screenH);
    drawTip(ImGui::GetWindowDrawList(), screenW, screenH);
    // The streaming data mode's fetch, while it goes on (not the original's).
    ui::drawStreamProgress(ImGui::GetWindowDrawList(), screenW, screenH);

    ImGui::End();
    ImGui::Render();

    // Submit the frame to Vulkan (loading screen runs outside the main render loop)
    // Not in the background, and not without a surface: the load goes on
    // behind the home screen and this frame is simply not drawn. syncSurface is
    // also what rebuilds the surface when the app comes back mid-load.
#ifdef __ANDROID__
    const bool drawn = mayRebuild_;
#else
    const bool drawn = mayRebuild_ || (vkCtx && !vkCtx->isSwapchainDirty());
#endif
    if (vkCtx && drawn && vkCtx->syncSurface()) {
        // Handle window resize: recreate swapchain before acquiring an image
        if (vkCtx->isSwapchainDirty() && sdlWindow) {
            // The surface, in pixels. SDL_GetWindowSize answers points, and
            // on a high density display rebuilding at those halves the
            // swapchain under a loading screen that is drawn full width.
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(sdlWindow, &w, &h);
            if (w > 0 && h > 0) {
                (void)vkCtx->recreateSwapchain(w, h);
            }
        }

#ifdef WOWEE_VR
        vr::Runtime::get().beginLoadingFrame(sdlWindow);
#endif
        uint32_t imageIndex = 0;
        VkCommandBuffer cmd = vkCtx->beginFrame(imageIndex);
        if (cmd != VK_NULL_HANDLE) {
            // Begin render pass
            // The UI draws in the overlay pass, which is what ImGui's pipelines
            // are built for: single-sampled and colour only. Drawing it in the
            // scene pass instead put a 1x pipeline inside an 8x pass, which the
            // validation layers reject and the driver renders as it pleases.
            // This variant clears, since there is no scene underneath here.
            VkRenderPassBeginInfo rpInfo{};
            rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpInfo.renderPass = vkCtx->getOverlayClearRenderPass();
            rpInfo.framebuffer = vkCtx->getOverlayFramebuffers()[imageIndex];
            rpInfo.renderArea.offset = {.x = 0, .y = 0};
            rpInfo.renderArea.extent = vkCtx->getSwapchainExtent();

            VkClearValue clearValues[1]{};
            clearValues[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
            rpInfo.clearValueCount = 1;
            rpInfo.pClearValues = clearValues;

            const bool overlayReady =
                rpInfo.renderPass != VK_NULL_HANDLE &&
                imageIndex < vkCtx->getOverlayFramebuffers().size();
            if (overlayReady) {
                updateImGuiTextures(ImGui::GetDrawData());
                vkCmdBeginRenderPass(cmd, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);
                ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);
                vkCmdEndRenderPass(cmd);
            }

#ifdef WOWEE_VR
            if (overlayReady) vr::Runtime::get().recordAfterFrame(cmd, vkCtx->getSwapchainImages()[imageIndex]);
#endif
            vkCtx->endFrame(cmd, imageIndex);
        }
#ifdef WOWEE_VR
        vr::Runtime::get().endFrame();
#endif
    }
}

} // namespace rendering
} // namespace wowee
