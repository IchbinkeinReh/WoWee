#include "ui/ui_manager.hpp"
#include "ui/stream_progress.hpp"
#include "core/platform.hpp"
#include "ui/safe_area.hpp"
#include <cstdio>
#include <cstdlib>
#include <new>
#include <cstdlib>
#include <cstring>
#include <optional>
#include "pipeline/asset_manager.hpp"
#include "ui/imgui_theme.hpp"
#include "ui/interface_fonts.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <chrono>
#include "core/window.hpp"
#include "core/application.hpp"
#include "core/input.hpp"
#include "core/logger.hpp"
#include "auth/auth_handler.hpp"
#include "game/game_handler.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/imgui_blend.hpp"
#include "ui/ui_texture_load.hpp"
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

namespace wowee {
namespace ui {

UIManager::UIManager() {
    // Create screen instances
#ifdef WOWEE_HAVE_ASSET_PANEL
    // Before any asset system exists, which is the state it is there for.
    firstRunScreen = std::make_unique<FirstRunScreen>();
#endif
    dataFolderScreen = std::make_unique<DataFolderScreen>();
    authScreen = std::make_unique<AuthScreen>();
    realmScreen = std::make_unique<RealmScreen>();
    characterCreateScreen = std::make_unique<CharacterCreateScreen>();
    characterScreen = std::make_unique<CharacterScreen>();
    gameScreen = std::make_unique<GameScreen>();
    // The login card's gear and the character list's Settings button open
    // the game's own settings window - every tab and row the world has, one
    // implementation (user 2026-12-05) - drawn over them by render() through
    // GameScreen::renderPreWorldSettings. The values are the in-game pages',
    // with their ranges and side effects, saved to the one file; what needs
    // the world takes effect when it is entered (GameScreen re-reads the file
    // and applies it then).
    const auto openSettings = [gs = gameScreen.get()] { gs->openSettings(); };
    const auto settingsShown = [gs = gameScreen.get()] { return gs->settingsWindowShown(); };
    characterScreen->setSettingsWindow(openSettings, settingsShown);
    AuthScreen::SettingsAccess access;
    access.open = openSettings;
    access.shown = settingsShown;
    access.set = [gs = gameScreen.get()](const std::string& key, const std::string& value) {
        return gs->getSettingsPanel().setSettingValue(key, value);
    };
    access.save = [gs = gameScreen.get()] { gs->saveSettings(); };
    authScreen->setSettingsAccess(std::move(access));
}

UIManager::~UIManager() = default;

namespace {

/// How much bigger the interface has to be drawn than on a desktop monitor.
///
/// Android reports its own density as dots per inch over a 160 baseline, which
/// is the same factor the platform scales its own interface by, so a phone
/// reporting 420 dpi wants 2.625. The client's panels were laid out in pixels
/// against a desktop monitor, and at 1:1 on a 420 dpi phone the login dialog is
/// too small to read and far too small to hit.
///
/// 1.0 everywhere else, where the layouts are already the right size.
#ifdef WOWEE_MOBILE
/// The shortest the interface can be, in the units its layouts are written in.
///
/// The client's dialogs are sized in pixels against a desktop monitor, and the
/// tallest of them - character selection, with its list and its row of buttons
/// underneath - needs about this much. Scaling past the point where the screen
/// holds that many units pushes the bottom row off the display, where it cannot
/// be pressed at all.
constexpr float kMinLogicalHeight = 620.0f;
#endif

/// What the display covers at each edge - a notch, rounded corners, the home
/// indicator or gesture bar - in window units. Zero everywhere on a desktop.
safe_area::Insets measureSafeArea(SDL_Window* window) {
    safe_area::Insets insets;
    if (window) {
        SDL_Rect safe{};
        int winW = 0, winH = 0;
        if (SDL_GetWindowSafeArea(window, &safe) && SDL_GetWindowSize(window, &winW, &winH) &&
            safe.w > 0 && safe.h > 0) {
            insets.left = static_cast<float>(safe.x);
            insets.top = static_cast<float>(safe.y);
            insets.right = static_cast<float>(winW - safe.x - safe.w);
            insets.bottom = static_cast<float>(winH - safe.y - safe.h);
        }
    }
    // A test hook (with WOWEE_AUTO_LUA only): WOWEE_TEST_SAFE_AREA="l,r,t,b"
    // stands in for a notch on a desktop, so a scripted run can see what
    // keeps clear of one.
    static const std::optional<safe_area::Insets> fake = []() -> std::optional<safe_area::Insets> {
        const char* lua = std::getenv("WOWEE_AUTO_LUA");
        const char* v = std::getenv("WOWEE_TEST_SAFE_AREA");
        if (!lua || !*lua || !v || !*v) return std::nullopt;
        safe_area::Insets in;
        if (std::sscanf(v, "%f,%f,%f,%f", &in.left, &in.right, &in.top, &in.bottom) != 4) return std::nullopt;
        return in;
    }();
    if (fake) insets = *fake;
    return insets;
}

/// The panels are laid out in the safe area, so the height they have is the
/// window's less what the display covers at the top and the bottom.
float interfaceScale([[maybe_unused]] SDL_Window* window,
                     [[maybe_unused]] const safe_area::Insets& insets) {
#ifdef WOWEE_MOBILE
    // SDL3 dropped SDL_GetDisplayDPI and answers with a content scale
    // instead, which is the same number this was deriving: dpi over
    // Android's 160 baseline is what the platform already calls 1x.
    float density = 2.0f;  // No answer from SDL; a phone is still not a monitor.
    if (const float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
        scale > 0.0f) {
        density = scale;
    }

    // Density is what makes the text legible and the controls big enough to
    // hit. It is not free: every unit of it takes a unit of layout room away,
    // and a phone in landscape has very little height to give.
    int height = 0;
    if (window) {
        SDL_GetWindowSize(window, nullptr, &height);
    }
    height -= static_cast<int>(insets.top + insets.bottom);
    if (height > 0) {
        density = std::min(density, static_cast<float>(height) / kMinLogicalHeight);
    }
    return std::max(1.0f, density);
#else
    return 1.0f;
#endif
}

}  // namespace

bool UIManager::initialize(core::Window* win) {
    window = win;
    LOG_INFO("Initializing UI manager");

    auto* vkCtx = window->getVkContext();
    if (!vkCtx) {
        LOG_ERROR("No Vulkan context available for ImGui initialization");
        return false;
    }

    // Initialize ImGui. Its allocations throw std::bad_alloc when there is no
    // memory, as the rest of the client's do, rather than hand back null: the
    // font atlas copied its glyphs into the null a full job limit gave it and
    // the client was gone, where an exception goes back to the login screen.
    IMGUI_CHECKVERSION();
    ImGui::SetAllocatorFunctions(
        [](size_t size, void*) -> void* {
            void* p = std::malloc(size);
            if (!p && size != 0) throw std::bad_alloc();
            return p;
        },
        [](void* p, void*) { std::free(p); });
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;

    // The look, shared with the asset manager so the two agree.
    ImGuiStyle& style = ImGui::GetStyle();
    ui::applyWoweeStyle(style);
    // Kept unscaled, so a later rescale scales from it once rather than
    // compounding: ScaleAllSizes truncates every size, and scaling the scaled
    // style by a ratio lost a pixel each time the display changed and back.
    baseStyle_ = style;

    // Padding, rounding, scrollbars and the rest, before the backend starts.
    // Fonts are scaled where the atlas is built, so they stay crisp rather than
    // being magnified from a desktop-sized atlas.
    lastInsets_ = measureSafeArea(window->getSDLWindow());
    interfaceScale_ = interfaceScale(window->getSDLWindow(), lastInsets_);
    appliedScale_ = interfaceScale_;
    if (const float scale = interfaceScale_; scale > 1.0f) {
        style.ScaleAllSizes(scale);
        LOG_INFO("Interface scaled by ", scale, " for this display");
    }

    // Initialize ImGui for SDL2 + Vulkan
    ImGui_ImplSDL3_InitForVulkan(window->getSDLWindow());
    initVulkanBackend(vkCtx);

    imguiInitialized = true;

    LOG_INFO("UI manager initialized successfully (Vulkan)");
    return true;
}

void UIManager::initVulkanBackend(rendering::VkContext* vkCtx) {
    ImGui_ImplVulkan_InitInfo initInfo{};
    initInfo.ApiVersion = VK_API_VERSION_1_1;
    initInfo.Instance = vkCtx->getInstance();
    initInfo.PhysicalDevice = vkCtx->getPhysicalDevice();
    initInfo.Device = vkCtx->getDevice();
    initInfo.QueueFamily = vkCtx->getGraphicsQueueFamily();
    initInfo.Queue = vkCtx->getGraphicsQueue();
    initInfo.DescriptorPool = vkCtx->getImGuiDescriptorPool();
    initInfo.MinImageCount = 2;
    initInfo.ImageCount = vkCtx->getSwapchainImageCount();
    // The UI renders in the overlay pass, which is single-sampled on purpose:
    // ImGui draws axis-aligned rects and pre-antialiased glyphs, so MSAA buys
    // almost nothing there and costs fill rate at the sample count the scene uses.
    initInfo.PipelineInfoMain.RenderPass = vkCtx->getOverlayRenderPass();
    initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    // Out of memory the backend carried on into a buffer it could not make
    // and copied the frame's vertices into a null mapping - the client gone
    // at endFrame. It stops there instead, as an allocation that fails does
    // (Application::leaveWorldOutOfMemory).
    initInfo.CheckVkResultFn = [](VkResult err) {
        if (err == VK_SUCCESS) return;
        LOG_ERROR("ImGui Vulkan error: ", static_cast<int>(err));
        if (err == VK_ERROR_OUT_OF_HOST_MEMORY || err == VK_ERROR_OUT_OF_DEVICE_MEMORY) throw std::bad_alloc();
    };

    ImGui_ImplVulkan_Init(&initInfo);
    rendering::initImGuiBlend(vkCtx);
}

void UIManager::releaseGpu() {
    if (!imguiInitialized || gpuReleased_) return;
    // The screens' own pictures first, while the backend some of them were
    // registered with is still there to take them back.
    if (authScreen) authScreen->releaseGpu();
    if (characterScreen) characterScreen->releasePreview();
    if (characterCreateScreen) characterCreateScreen->releasePreview();
    // The context's, freed with its UI textures; uploaded again when next drawn.
    gloveCursor_ = VK_NULL_HANDLE;
    gloveCursorFailed_ = false;

    // The backend only. The ImGui context, its windows and the font atlas's
    // pixels stay: the atlas texture is the backend's, and ImGui asks the
    // next backend to make it again.
    rendering::shutdownImGuiBlend();
    ImGui_ImplVulkan_Shutdown();
    gpuReleased_ = true;
    LOG_WARNING("UI released its Vulkan resources");
}

void UIManager::restoreGpu() {
    if (!imguiInitialized || !gpuReleased_) return;
    auto* vkCtx = window ? window->getVkContext() : nullptr;
    if (!vkCtx) return;
    initVulkanBackend(vkCtx);
    gpuReleased_ = false;
    if (characterCreateScreen) characterCreateScreen->restorePreview();
    LOG_WARNING("UI rebuilt its Vulkan resources");
}

void UIManager::loadInterfaceFont(const std::string& dataRoot,
                                  pipeline::AssetManager* assets) {
    if (!imguiInitialized) return;
    // Called more than once on purpose: with the archives open and again after
    // in case they never opened, and against more than one root because the
    // fonts do not sit in the same place in every install. Whichever gets
    // there first takes the face, and the atlas can only be added to before
    // the first frame anyway.
    //
    // The flag latches on success only. It used to be set on the way in, so a
    // root with no fonts under it stopped every later attempt: pointing this
    // at the expansion overlay left an install that keeps its fonts in the
    // base Data on the built-in face, and the second call could not save it.
    if (interfaceFontsLoaded_) return;
    if (dataRoot.empty()) {
        // Nothing to search is not the same as searching and finding nothing,
        // and both end up in the built-in face.
        LOG_WARNING("No data directory to load interface fonts from - keeping "
                    "the built-in face");
        return;
    }

    namespace fs = std::filesystem;
    std::error_code ec;

    // Extracted data does not agree with itself about case, and this path is
    // reached directly rather than through the asset manager's manifest.
    //
    // Matched a component at a time rather than against a list of spellings.
    // The list only held four, so an install writing Misc/fonts or MISC/FONTS
    // matched none of them, the built-in face was kept, and the only trace was
    // an info line the log does not carry.
    auto childIgnoringCase = [&](const fs::path& base, const std::string& name) {
        fs::path exact = base / name;
        if (fs::exists(exact, ec)) return exact;
        auto lower = [](std::string v) {
            for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return v;
        };
        const std::string wanted = lower(name);
        for (const auto& entry : fs::directory_iterator(base, ec)) {
            if (lower(entry.path().filename().string()) == wanted) return entry.path();
        }
        return fs::path();
    };

    fs::path fontDir;
    for (const char* rel : { "misc/fonts", "fonts" }) {
        fs::path at(dataRoot);
        for (const auto& part : fs::path(rel)) {
            at = childIgnoringCase(at, part.string());
            if (at.empty()) break;
        }
        if (!at.empty() && fs::is_directory(at, ec)) { fontDir = at; break; }
    }
    // The client's archives hold the fonts where no folder does: the faces
    // are read from them (addFromArchive below).
    const bool fromArchives = fontDir.empty() && assets && assets->isMpqMode();
    if (fontDir.empty() && !fromArchives) {
        // Said out loud: the client still runs, in a face that is not the
        // game's, and nothing else reports why.
        LOG_WARNING("No interface fonts under ", dataRoot,
                    " - keeping the built-in face, so text will not look right");
        return;
    }

    // Built at a size above what the interface mostly asks for. A font string
    // carries its own height and is drawn scaled from its face, and scaling
    // down from a larger atlas reads better than up from a smaller.
    // The same figure the style was scaled by. Building the atlas at a
    // different one puts text of one size into controls sized for another.
    const float atlasScale = interfaceScale_;
    const float kAtlasSize = 18.0f * atlasScale;

    // What the client's own panels are drawn at. They were laid out against
    // ImGui's built-in face, which is 13 pixels tall, and FRIZQT at the atlas
    // size above would push text out of buttons sized for it. Close enough to
    // the old metrics to keep those layouts intact, in the game's typeface,
    // which is the point.
    const float kClientSize = 15.0f * atlasScale;

    ImGuiIO& io = ImGui::GetIO();
    const int firstNewFont = io.Fonts->Fonts.Size;

    // Case is not agreed on here either, so look for the file rather than
    // assuming the spelling the manifest happens to use.
    auto resolve = [&](const char* name) {
        if (fontDir.empty()) return fs::path();
        fs::path file = fontDir / name;
        if (fs::exists(file, ec)) return file;
        for (const auto& entry : fs::directory_iterator(fontDir, ec)) {
            std::string have = entry.path().filename().string();
            std::transform(have.begin(), have.end(), have.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (have == name) return entry.path();
        }
        return fs::path();
    };

    // FRIZQT at the client's size, first, because ImGui draws with whichever
    // face was added first and that is what everything without an opinion gets
    // - this client's own windows included. The same face is added again below
    // at the atlas size for the interface, which asks for it by name.
    // A font the archives hold, handed to ImGui as bytes. An install that never
    // extracted its data keeps every font inside the MPQs, where the directory
    // walk above sees nothing at all - which is why the same build found them
    // on one machine and not another. The bytes are copied because ImGui takes
    // ownership of the buffer it is given and frees it with its own allocator.
    // Weight, not size. A font string carries its own height and most of
    // FrameXML asks for ten to fourteen, so nearly every label is drawn scaled
    // down from the atlas above - and downscaling an antialiased glyph spreads
    // each stroke over fewer pixels, which reads as faint rather than small.
    // Brightening the rasterized coverage puts the weight back; it is what
    // ImGui offers for exactly this and costs nothing at draw time.
    // ExtraSizeScale is what makes a height mean the same thing here as it does
    // in FrameXML: an em, not the ascender-to-descender span ImGui would fit
    // into it. See fontEmSizeScale - without it every label in the interface is
    // drawn at 82% of its size and everything anchored to a caption's right
    // edge lands short.
    auto interfaceFontConfig = [](float emScale) {
        ImFontConfig cfg;
        cfg.RasterizerMultiply = 1.35f;
        cfg.ExtraSizeScale = emScale;
        return cfg;
    };

    auto addFromArchive = [&](const char* name, float size) -> ImFont* {
        if (!assets) return nullptr;
        auto data = assets->readFileOptional(std::string("Fonts\\") + name);
        if (data.empty()) return nullptr;
        void* owned = IM_ALLOC(data.size());
        std::memcpy(owned, data.data(), data.size());
        ImFontConfig cfg = interfaceFontConfig(
            fontEmSizeScale(data.data(), data.size()));
        cfg.FontDataOwnedByAtlas = true;
        return io.Fonts->AddFontFromMemoryTTF(owned, static_cast<int>(data.size()),
                                              size, &cfg);
    };

    const fs::path frizqt = resolve("frizqt__.ttf");
    // Kept for any other ImGui context that wants the same face - a second
    // window has an atlas of its own and would otherwise search for it again.
    clientFontSize_ = kClientSize / (atlasScale > 0.0f ? atlasScale : 1.0f);
    if (!frizqt.empty()) {
        std::ifstream in(frizqt, std::ios::binary);
        clientFontData_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    } else if (assets) {
        clientFontData_ = assets->readFileOptional("Fonts\\FRIZQT__.TTF");
    }
    if (frizqt.empty() && addFromArchive("FRIZQT__.TTF", kClientSize)) {
        LOG_INFO("Interface font read from the archives rather than from disk");
    } else if (!frizqt.empty()) {
        ImFontConfig clientCfg =
            interfaceFontConfig(fontEmSizeScaleOfFile(frizqt.string()));
        if (!io.Fonts->AddFontFromFileTTF(frizqt.string().c_str(), kClientSize,
                                          &clientCfg)) {
            // Found and refused is a different problem from not found, and
            // reads identically on screen.
            LOG_WARNING("Could not read the interface font at ", frizqt.string(),
                        " - keeping the built-in face");
            io.Fonts->AddFontDefault();
        }
    } else {
        LOG_WARNING("No frizqt__.ttf in ", fontDir.string(),
                    " - keeping the built-in face");
        io.Fonts->AddFontDefault();
    }

    // The faces FrameXML's font objects name: body text in FRIZQT, headings in
    // MORPHEUS, damage in SKURRI, condensed numbers in ARIALN.
    const char* faces[] = {
        "frizqt__.ttf", "morpheus.ttf", "skurri.ttf", "arialn.ttf", "friends.ttf"
    };
    int loaded = 0;
    for (const char* name : faces) {
        const fs::path file = resolve(name);
        ImFontConfig faceCfg =
            interfaceFontConfig(file.empty()
                                    ? 1.0f
                                    : fontEmSizeScaleOfFile(file.string()));
        ImFont* f = file.empty()
            ? nullptr
            : io.Fonts->AddFontFromFileTTF(file.string().c_str(), kAtlasSize,
                                           &faceCfg);
        if (!f) {
            // The archives spell them in upper case, which matters on a
            // filesystem that cares and costs nothing on one that does not.
            std::string upper(name);
            for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            f = addFromArchive(upper.c_str(), kAtlasSize);
        }
        if (f) {
            registerInterfaceFace(name, f);
            ++loaded;
        }
    }
    LOG_WARNING("Interface fonts loaded: ", loaded, " of 5 from ", fontDir.string());

    // The interface faces are Latin only, so a character named in Chinese came
    // out as "???". A face that has those glyphs is merged under each one:
    // the localized client's own if this install is one, otherwise the
    // system's. Glyphs are rasterized as they are drawn, so the size of the
    // face costs memory once and atlas space only for what is shown.
    if (cjkFontData_.empty()) {
        std::string from;
        for (const char* name : { "arkai_t.ttf", "bhei00m.ttf", "2002.ttf" }) {
            const fs::path file = resolve(name);
            if (!file.empty()) {
                std::ifstream in(file, std::ios::binary);
                cjkFontData_.assign(std::istreambuf_iterator<char>(in),
                                    std::istreambuf_iterator<char>());
            } else if (assets) {
                std::string upper(name);
                for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                cjkFontData_ = assets->readFileOptional(std::string("Fonts\\") + upper);
            }
            if (!cjkFontData_.empty()) { from = name; break; }
        }
        for (const char* path : {
                 "/System/Library/Fonts/Hiragino Sans GB.ttc",
                 "/System/Library/Fonts/STHeiti Medium.ttc",
                 "C:\\Windows\\Fonts\\msyh.ttc",
                 "C:\\Windows\\Fonts\\simsun.ttc",
                 "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                 "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
                 "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
                 "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
                 "/system/fonts/NotoSansCJK-Regular.ttc" }) {
            if (!cjkFontData_.empty()) break;
            if (!fs::exists(path, ec)) continue;
            std::ifstream in(path, std::ios::binary);
            cjkFontData_.assign(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
            if (!cjkFontData_.empty()) from = path;
        }
        if (cjkFontData_.empty()) {
            LOG_WARNING("No CJK font found - Chinese, Japanese and Korean text "
                        "will draw as '?'");
        } else {
            LOG_INFO("CJK fallback font: ", from);
        }

        // The Chinese faces the Mac and Windows have carry no Hangul, and nor
        // do the Chinese clients' own. Korean gets a face of its own, merged
        // after, so it only answers for what the first could not. The Linux
        // faces above and the Korean client's cover Hangul already.
        if (from != "2002.ttf") {
            for (const char* path : {
                     "/System/Library/Fonts/AppleSDGothicNeo.ttc",
                     "C:\\Windows\\Fonts\\malgun.ttf" }) {
                if (!fs::exists(path, ec)) continue;
                std::ifstream in(path, std::ios::binary);
                hangulFontData_.assign(std::istreambuf_iterator<char>(in),
                                       std::istreambuf_iterator<char>());
                if (!hangulFontData_.empty()) {
                    LOG_INFO("Korean fallback font: ", path);
                    break;
                }
            }
        }
    }
    for (std::vector<uint8_t>* face : { &cjkFontData_, &hangulFontData_ }) {
        if (face->empty()) continue;
        const float emScale = fontEmSizeScale(face->data(), face->size());
        for (int i = firstNewFont; i < io.Fonts->Fonts.Size; ++i) {
            ImFont* dst = io.Fonts->Fonts[i];
            ImFontConfig cfg = interfaceFontConfig(emScale);
            cfg.MergeMode = true;
            cfg.DstFont = dst;
            cfg.FontDataOwnedByAtlas = false;
            io.Fonts->AddFontFromMemoryTTF(face->data(),
                                           static_cast<int>(face->size()),
                                           dst->LegacySize, &cfg);
        }
    }
    // Loaded after frames were drawn - the game data came from a streaming
    // server started on the data screen rather than at startup - ImGui had
    // put its built-in face in first by then, and the first face is the one
    // everything without an opinion is drawn in. The client's face is made
    // the default instead, as being first makes it at startup.
    if (loaded > 0 && firstNewFont > 0 && firstNewFont < io.Fonts->Fonts.Size &&
        io.FontDefault == nullptr && ImGui::GetFrameCount() > 0) {
        io.FontDefault = io.Fonts->Fonts[firstNewFont];
    }
    if (loaded > 0) interfaceFontsLoaded_ = true;

    // An addon's own face, as it is asked for, with the same others under it.
    setInterfaceFaceLoader([this, interfaceFontConfig, kAtlasSize](const std::vector<uint8_t>& file) -> ImFont* {
        ImFontAtlas* atlas = ImGui::GetCurrentContext() ? ImGui::GetIO().Fonts : nullptr;
        if (!atlas) return nullptr;
        void* owned = IM_ALLOC(file.size());
        std::memcpy(owned, file.data(), file.size());
        ImFontConfig cfg = interfaceFontConfig(fontEmSizeScale(file.data(), file.size()));
        cfg.FontDataOwnedByAtlas = true;
        ImFont* font = atlas->AddFontFromMemoryTTF(owned, static_cast<int>(file.size()), kAtlasSize, &cfg);
        for (std::vector<uint8_t>* under : {&cjkFontData_, &hangulFontData_}) {
            if (!font || under->empty()) continue;
            ImFontConfig merged = interfaceFontConfig(fontEmSizeScale(under->data(), under->size()));
            merged.MergeMode = true;
            merged.DstFont = font;
            merged.FontDataOwnedByAtlas = false;
            atlas->AddFontFromMemoryTTF(under->data(), static_cast<int>(under->size()), font->LegacySize, &merged);
        }
        return font;
    });
}

void UIManager::shutdown() {
    if (imguiInitialized) {
        auto* vkCtx = window ? window->getVkContext() : nullptr;
        if (vkCtx && vkCtx->getDevice() != VK_NULL_HANDLE) {
            ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
        }

        // Already gone when a rebuild after a lost device did not come back.
        if (!gpuReleased_) {
            rendering::shutdownImGuiBlend();
            ImGui_ImplVulkan_Shutdown();
        }
        gpuReleased_ = false;
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        imguiInitialized = false;
    }
    LOG_INFO("UI manager shutdown");
}

void UIManager::update([[maybe_unused]] float deltaTime) {
    if (!imguiInitialized) return;

    // The display's safe area for the panels and for UIParent: the whole
    // window everywhere but a phone with a notch or a cutout. Measured before
    // the frame opens, so a change rescales the style before anything is
    // drawn with it.
    const safe_area::Insets insets = measureSafeArea(window ? window->getSDLWindow() : nullptr);
    if (insets.left != lastInsets_.left || insets.right != lastInsets_.right ||
        insets.top != lastInsets_.top || insets.bottom != lastInsets_.bottom) {
        refreshInterfaceScale();
    }

    // Start ImGui frame
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    // With the window focused the backend puts the device's pointer over what
    // the events said; one held from elsewhere stays where it was put.
    if (const auto held = core::Input::getInstance().virtualMousePosition()) {
        ImGui::GetIO().AddMousePosEvent(held->x, held->y);
    }
    ImGui::NewFrame();

    safe_area::set(insets);
}

void UIManager::refreshInterfaceScale() {
    if (!window || !ImGui::GetCurrentContext()) return;
    lastInsets_ = measureSafeArea(window->getSDLWindow());
    const float scale = interfaceScale(window->getSDLWindow(), lastInsets_);
    if (std::abs(scale - appliedScale_) < 0.01f) return;
    ImGuiStyle& style = ImGui::GetStyle();
    // The sizes from the unscaled style, once, at this scale times the Window
    // scale setting the settings panel has applied over it (it keeps that in
    // FontGlobalScale). Colours, the opacity and the font sizes stay as they
    // are; only the sizes ScaleAllSizes touches come from the copy.
    ImGuiStyle scaled = baseStyle_;
    const float windowScale = ImGui::GetIO().FontGlobalScale > 0.0f ? ImGui::GetIO().FontGlobalScale : 1.0f;
    scaled.ScaleAllSizes(scale * windowScale);
    std::copy(std::begin(style.Colors), std::end(style.Colors), std::begin(scaled.Colors));
    scaled.Alpha = style.Alpha;
    scaled.DisabledAlpha = style.DisabledAlpha;
    scaled.FontSizeBase = style.FontSizeBase;
    scaled.FontScaleMain = style.FontScaleMain;
    // The text from the scale the font atlas was built at: the atlas stays,
    // and is drawn at the new size.
    scaled.FontScaleDpi = scale / interfaceScale_;
    style = scaled;
    LOG_WARNING("Interface rescaled from ", appliedScale_, " to ", scale,
                " for the display (", window->getWidth(), "x", window->getHeight(),
                ", safe area insets ", lastInsets_.left, ",", lastInsets_.right, ",",
                lastInsets_.top, ",", lastInsets_.bottom, ")");
    appliedScale_ = scale;
}

void UIManager::render(core::AppState appState, auth::AuthHandler* authHandler, game::GameHandler* gameHandler) {
    if (gameScreen) gameScreen->saveSettingsDue();
    if (!imguiInitialized) return;

    // Two ~150-200ms spikes land here every launch, before login. Decoding the
    // auth background off the main thread did not move them, so report which
    // application state was being drawn when one happens - that narrows it to a
    // screen before anyone goes looking inside one.
    const auto uiRenderStart = std::chrono::steady_clock::now();
    struct StateReport {
        std::chrono::steady_clock::time_point start;
        core::AppState state;
        ~StateReport() {
            const float ms = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            if (ms > 50.0f) {
                LOG_WARNING("SLOW UI screen render: ", ms, "ms in appState=",
                            static_cast<int>(state));
            }
        }
    } stateReport{.start = uiRenderStart, .state = appState};

    // Render appropriate screen based on application state
    switch (appState) {
        case core::AppState::FIRST_RUN:
#ifdef WOWEE_HAVE_ASSET_PANEL
            // The same backdrop the other pre-game screens draw, so this does
            // not look like a different program.
            if (authScreen) authScreen->drawBackdrop();
            if (firstRunScreen) firstRunScreen->render();
#endif
            break;
        case core::AppState::DATA_FOLDER:
            if (authScreen) authScreen->drawBackdrop();
            if (dataFolderScreen) dataFolderScreen->render();
            break;
        case core::AppState::AUTHENTICATION:
            if (authHandler) {
                authScreen->render(*authHandler);
            }
            break;

        case core::AppState::REALM_SELECTION:
            authScreen->stopLoginMusic();
            // The realm and character screens are drawn on the same paper the
            // login screen is, so they keep its backdrop rather than dropping
            // to a black window between one and the next.
            authScreen->drawBackdrop();
            if (authHandler) {
                realmScreen->render(*authHandler);
            }
            break;

        case core::AppState::CHARACTER_CREATION:
            authScreen->stopLoginMusic();
            authScreen->drawBackdrop();
            if (gameHandler) {
                characterCreateScreen->render(*gameHandler);
            }
            break;

        case core::AppState::CHARACTER_SELECTION:
            authScreen->stopLoginMusic();
            authScreen->drawBackdrop();
            if (gameHandler) {
                characterScreen->render(*gameHandler);
            }
            break;

        case core::AppState::IN_GAME:
            authScreen->stopLoginMusic();
            if (gameHandler) {
                gameScreen->render(*gameHandler);
            }
            break;

        case core::AppState::DISCONNECTED:
            // Nothing draws here, and nothing reaches here: no code sets this
            // state. A dropped world connection goes through
            // Application::handleWorldDisconnect, which tears the world down
            // the way a logout does and puts the reason on the login screen -
            // which is where WoW puts it, and where AuthScreen now draws it
            // across the top of the page.
            //
            // What stood here was an ImGui window announcing the disconnect,
            // with a Return to Login button whose body was the comment "will
            // be handled by application". Nothing handled it.
            authScreen->stopLoginMusic();
            break;
    }

    // The game's settings window over the two screens that open it (the login
    // card's gear, the character list's Settings button): the world's own
    // window, every tab and row. After the screen, so it is drawn over it.
    if (appState == core::AppState::AUTHENTICATION || appState == core::AppState::CHARACTER_SELECTION) {
        if (gameScreen) gameScreen->renderPreWorldSettings();
    }

    // The streaming data mode's fetch on the screens before the world: the
    // character screen's models come from the server too.
    if (appState != core::AppState::IN_GAME) {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        drawStreamProgress(ImGui::GetForegroundDrawList(), display.x, display.y);
    } else {
        // In the world only when the server fails: the holes it leaves
        // (no ground, no models) need a reason on screen.
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        drawStreamFailure(ImGui::GetForegroundDrawList(), display.x, display.y, /*top=*/true);
    }
}

void UIManager::drawGloveCursor() {
    if (!cursorAssets_ || !window || gloveCursorFailed_) return;
    // Anything that asked for another pointer - a text caret, a link's hand, a
    // cursor drawn from the world - keeps it.
    if (ImGui::GetMouseCursor() != ImGuiMouseCursor_Arrow) return;
    // Not while the mouse turns the camera: the pointer is hidden then.
    SDL_Window* sdlWindow = window->getSDLWindow();
    if (sdlWindow && SDL_GetWindowRelativeMouseMode(sdlWindow)) return;
    const ImVec2 at = ImGui::GetIO().MousePos;
    if (at.x < -1000.0f || at.y < -1000.0f) return;  // outside the window

    if (!gloveCursor_) {
        ui::UiTextureLoad why = ui::UiTextureLoad::Ok;
        gloveCursor_ = ui::uploadUiTextureFromBlp(
            cursorAssets_, "Interface\\Cursor\\Point.blp", window, &why);
        if (!gloveCursor_) {
            // Said once, and the system arrow stays.
            gloveCursorFailed_ = true;
            LOG_WARNING("Pointer art Interface\\Cursor\\Point.blp did not load (",
                        static_cast<int>(why), ") - the system pointer stays");
            return;
        }
    }
    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    constexpr float kSize = 32.0f;
    ImGui::GetForegroundDrawList()->AddImage(
        (ImTextureID)(uintptr_t)gloveCursor_, at, ImVec2(at.x + kSize, at.y + kSize));
}

void UIManager::finishImGuiFrame() {
    // Finalize ImGui draw data (actual rendering happens in the command buffer).
    //
    // Split out of render() so the application can put something between the
    // two. FrameXML's panels draw into the same background list the nameplates
    // and minimap blips use, and the last thing added to that list is on top,
    // so the panels have to go in after this stage has drawn the world's
    // overlays - and before the draw data is closed, which is here.
    if (!imguiInitialized) return;
    // Text input for the pre-game screens' own fields.
    //
    // Those are PaperUI controls, not ImGui text boxes. They read characters
    // from ImGui's queue and say they want them by setting WantTextInput, and
    // the SDL backend never sees that: it starts text input only for an ImGui
    // box of its own. SDL2 left text input on for the whole session, so it
    // did not matter until SDL3, which leaves it off until asked - and then
    // the login screen's fields took focus, showed a caret, and received
    // nothing. On Android the same call is what raises the on-screen keyboard.
    //
    // Read after the frame is built, so it reflects the box the player just
    // touched rather than the one they touched last frame. An interface edit
    // box asks for itself in the main loop; see Application::run.
    if (const bool wantsText = ImGui::GetIO().WantTextInput; wantsText != textInputUp_) {
        // Both take the window in SDL3, text input being per-window there
        // rather than global.
        SDL_Window* sdlWindow = window ? window->getSDLWindow() : nullptr;
        // Not restarted when an ImGui box already started it: a second start
        // resets an IME composition in progress on some platforms.
        if (wantsText) {
            if (!SDL_TextInputActive(sdlWindow)) SDL_StartTextInput(sdlWindow);
        } else {
            SDL_StopTextInput(sdlWindow);
        }
        textInputUp_ = wantsText;
    }

    if (screenFade_ > 0.0f) {
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        const auto a = static_cast<int>(std::clamp(screenFade_, 0.0f, 1.0f) * 255.0f + 0.5f);
        ImGui::GetForegroundDrawList()->AddRectFilled(ImVec2(0.0f, 0.0f), size, IM_COL32(0, 0, 0, a));
    }
    drawGloveCursor();
    if (foregroundOverlay_) foregroundOverlay_();
    ImGui::Render();
}

void UIManager::processEvent(const SDL_Event& event) {
    if (imguiInitialized) {
        ImGui_ImplSDL3_ProcessEvent(&event);
    }
}

} // namespace ui
} // namespace wowee
