// ============================================================
// SettingsPanel - extracted from GameScreen
// Owns all settings UI rendering, settings state, and
// graphics preset logic.
// ============================================================
#include "rendering/rt_rays.hpp"
#include "rendering/rt_trace_scale.hpp"
#include "rendering/water_tessellation.hpp"
#include "addons/addon_lua_snippets.hpp"
#include "ui/graphics_choices.hpp"
#include "ui/safe_area.hpp"
#include "ui/graphics_presets.hpp"
#include "ui/settings_panel.hpp"
#include "addons/addon_manager.hpp"
#include "addons/client_cvar_registry.hpp"
#include "ui/settings_schema.hpp"
#include "ui/settings_i18n.hpp"
#include <cstring>
#include <utility>
#include "game/expansion_profile.hpp"
#include "addons/lua_api_registrations.hpp"
#include "ui/display_modes.hpp"
#include "ui/inventory_screen.hpp"
#include "ui/chat_panel.hpp"
#include "ui/chat/chat_settings.hpp"
#include "ui/keybinding_manager.hpp"
#include "ui/gamepad_controls.hpp"
#include "core/gamepad.hpp"
#include "core/application.hpp"
#include "core/config_paths.hpp"
#include "core/logger.hpp"
#include "core/android_gpu_driver.hpp"
#include "core/version.hpp"
#include "rendering/renderer.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/xess_runtime.hpp"
#include "rendering/lens_flare.hpp"
#include "rendering/day_night.hpp"
#include "rendering/post_process_pipeline.hpp"
#include "rendering/lighting_manager.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/minimap.hpp"
#include "rendering/terrain_manager.hpp"
// The four the moved graphics settings reach into: doodads and particles,
// the weather, and the sampler the texture filtering level sets.
#include "rendering/m2_renderer.hpp"
#include "rendering/weather.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/character_renderer.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/audio_engine.hpp"
#include "audio/music_manager.hpp"
#include "audio/ambient_sound_manager.hpp"
#include "audio/ui_sound_manager.hpp"
#include "audio/combat_sound_manager.hpp"
#include "rendering/spell_visual_system.hpp"
#include "audio/footstep_manager.hpp"
#include "audio/npc_voice_manager.hpp"
#include "audio/player_voice_manager.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

namespace {

// The window in the client's language (settings_i18n): set once a frame
// where the window is drawn, read by everything it draws.
bool g_settingsGerman = false;

const char* tr(const char* en) { return wowee::ui::settingsWindowText(en); }

/// A tab's label in the client's language, with the English name as its id,
/// so the tab stays the same tab whichever language draws it.
std::string tabLabel(const char* en) {
    return std::string(tr(en)) + "###" + en;
}

}  // namespace


namespace wowee { namespace ui {

// The interface tab: the client's own windows, its bars, and what it draws
// over the world.
//
// Three schema categories drawn in order, and one button. Every control here
// used to be written out - a slider, an apply, a saveCallback and a greyed
// note beside it, sixty lines of them - with the note saying something the
// options panel on the other side of the bridge said differently or not at
// all. Both windows read the same rows now.
void SettingsPanel::renderSettingsInterfaceTab(const std::function<void()>& saveCallback) {
    ImGui::Spacing();
    ImGui::BeginChild("InterfaceSettings", ImVec2(0, -1), true);

    ImGui::SeparatorText(tr("Interface"));
    drawSchemaCategory("Interface", saveCallback);

    ImGui::Spacing();
    ImGui::SeparatorText(tr("Action Bars"));
    drawSchemaCategory("Action Bars", saveCallback);
    // Not a setting: the two offsets are, and this is the way back to where
    // they started without dragging both sliders to zero by eye.
    if (ImGui::Button(tr("Reset Bottom Left Position"))) {
        pendingActionBar2OffsetX = 0.0f;
        pendingActionBar2OffsetY = 0.0f;
        saveCallback();
    }

    ImGui::Spacing();
    ImGui::SeparatorText(tr("HUD"));
    drawSchemaCategory("HUD", saveCallback);

    ImGui::Spacing();
    ImGui::SeparatorText(tr("Names"));
    drawSchemaCategory("Names", saveCallback);

    // Its own category since the nameplates outgrew the Names panel in the
    // game's own options frame; this window scrolls, so here they are just
    // the next heading down.
    ImGui::Spacing();
    ImGui::SeparatorText(tr("Nameplates"));
    drawSchemaCategory("Nameplates", saveCallback);

    ImGui::Spacing();
    ImGui::SeparatorText(tr("Combat"));
    drawSchemaCategory("Combat", saveCallback);

    ImGui::EndChild();
}

// The gameplay tab: the camera, the minimap, and what the client does for you
// at a corpse or a vendor.
//
// The mouse-look speed is drawn from the schema like the rest even though the
// game's own Interface panel drives it too - it is a control this window has
// always had, and both write the same value through the same setter, so they
// cannot disagree.
void SettingsPanel::renderSettingsGameplayTab(const std::function<void()>& saveCallback) {
    auto* renderer = services_.renderer;
    ImGui::Spacing();
    ImGui::BeginChild("GameplaySettings", ImVec2(0, -1), true);

    ImGui::SeparatorText(tr("Camera"));
    drawSchemaCategory("Camera", saveCallback);

    // What the pad does, said where the pad's settings are.
    //
    // Read off the table that actually performs it rather than written out
    // again here, because a second copy of a scheme is wrong the moment
    // either side moves - and a control scheme nobody can see is one nobody
    // will find: nothing on screen would otherwise say that Back gives you a
    // pointer, and there is nowhere else to look.
    ImGui::Spacing();
    ImGui::TextUnformatted(tr(core::gamepad().describe().c_str()));
    if (ImGui::CollapsingHeader(tr("What the controller does"))) {
        ImGui::BulletText("Left stick: walk and strafe");
        ImGui::BulletText("Right stick: look around");
        ImGui::BulletText("Triggers: zoom in and out");
        // Named as the pad in hand names them: the same button is A on an
        // Xbox pad, Cross on a PlayStation one and B on a Switch one, and a
        // list that says A to someone holding a Switch pad is a list that
        // sends them to the wrong button.
        const auto kind = core::gamepad().kind();
        const auto listRow = [kind](const PadBinding& binding) {
            const char* label = padButtonLabel(binding.button, kind);
            if (label[0] == '\0') return;
            ImGui::BulletText("%s: %s", label, binding.what);
        };
        for (const PadBinding& row : padBindings()) listRow(row);
        // And the ones only some pads have, listed only when this pad has
        // them. A row for a paddle on a pad with no paddles is a promise the
        // hardware cannot keep.
        for (const PadBinding& row : padExtraBindings()) {
            if (!core::gamepad().hasButton(row.button)) continue;
            listRow(row);
        }
        ImGui::BulletText("%s or %s: close a window, or the game menu",
                          padButtonLabel(SDL_GAMEPAD_BUTTON_EAST, kind),
                          padButtonLabel(SDL_GAMEPAD_BUTTON_START, kind));
        ImGui::BulletText("%s: the pointer - then %s clicks and %s right-clicks",
                          padButtonLabel(SDL_GAMEPAD_BUTTON_BACK, kind),
                          padButtonLabel(SDL_GAMEPAD_BUTTON_SOUTH, kind),
                          padButtonLabel(SDL_GAMEPAD_BUTTON_WEST, kind));
        if (core::gamepad().hasTouchpad()) {
            ImGui::BulletText("Touchpad: a trackpad - click it, or with two "
                              "fingers to right-click");
        }
    }

    ImGui::Spacing();
    ImGui::SeparatorText(tr("Minimap"));
    drawSchemaCategory("Minimap", saveCallback);
    // Not settings: the zoom is the minimap's own state, stepped rather than
    // chosen, and there is no value to store for it.
    ImGui::Text("%s", tr("Zoom:"));
    ImGui::SameLine();
    if (ImGui::Button("  -  ")) {
        if (renderer) {
            if (auto* minimap = renderer->getMinimap()) { minimap->zoomOut(); saveCallback(); }
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("  +  ")) {
        if (renderer) {
            if (auto* minimap = renderer->getMinimap()) { minimap->zoomIn(); saveCallback(); }
        }
    }

    ImGui::Spacing();
    ImGui::SeparatorText(tr("Gameplay"));
    drawSchemaCategory("Gameplay", saveCallback);

    ImGui::Spacing();
    ImGui::SeparatorText(tr("Chat"));
    drawSchemaCategory("Chat", saveCallback);

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (ImGui::Button(tr("Restore Gameplay Defaults"), ImVec2(-1, 0))) {
        for (const char* category : {"Camera", "Interface", "Minimap",
                                     "Action Bars", "Combat & HUD",
                                     "Gameplay", "Chat"}) {
            restoreSchemaDefaults(category);
        }
        // One the schema cannot hold: the bag scale's default depends on the
        // display it is being shown on - a constant would make the bags small
        // on a large screen, which is what the recommendation exists to avoid.
        pendingBagScale =
            recommendedPixelScale(ImGui::GetIO().DisplaySize.y, 0.75f, 1.5f);
        applySettingSideEffects("bagscale");
        saveCallback();
    }

    ImGui::EndChild();
}

void SettingsPanel::renderSettingsControlsTab(const std::function<void()>& saveCallback) {
ImGui::Spacing();

ImGui::Text("%s", tr("Keybindings"));
ImGui::Separator();

auto& km = ui::KeybindingManager::getInstance();
int numActions = km.getActionCount();

for (int i = 0; i < numActions; ++i) {
    auto action = static_cast<ui::KeybindingManager::Action>(i);
    const char* actionName = km.getActionName(action);
    ImGuiKey currentKey = km.getKeyForAction(action);

    // Display current binding
    ImGui::Text("%s:", tr(actionName));
    ImGui::SameLine(200);

    // The key's name, or that none is bound (T632: an unbound action - the
    // inventory, the minimap - read '[Unknown]'). Every named key by ImGui's
    // own name rather than the few spelled out here before.
    const char* keyName = "Not bound";
    if (currentKey != ImGuiKey_None) {
        const char* named = ImGui::GetKeyName(currentKey);
        keyName = named && named[0] != '\0' ? named : "Unknown";
    }

    ImGui::Text("[%s]", tr(keyName));

    // Rebind button
    ImGui::SameLine(350);
    if (ImGui::Button(awaitingKeyPress_ && pendingRebindAction_ == i ? tr("Waiting...") : tr("Rebind"), ImVec2(100, 0))) {
        pendingRebindAction_ = i;
        awaitingKeyPress_ = true;
    }
}

// Handle key press during rebinding
if (awaitingKeyPress_ && pendingRebindAction_ >= 0) {
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Text("%s", tr("Press any key to bind to this action (Esc to cancel)..."));

    // Check for any key press
    bool foundKey = false;
    ImGuiKey newKey = ImGuiKey_None;
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false)) {
            if (k == ImGuiKey_Escape) {
                // Cancel rebinding
                awaitingKeyPress_ = false;
                pendingRebindAction_ = -1;
                foundKey = true;
                break;
            }
            newKey = static_cast<ImGuiKey>(k);
            foundKey = true;
            break;
        }
    }

    if (foundKey && newKey != ImGuiKey_None) {
        auto action = static_cast<ui::KeybindingManager::Action>(pendingRebindAction_);
        km.setKeyForAction(action, newKey);
        awaitingKeyPress_ = false;
        pendingRebindAction_ = -1;
        saveCallback();
    }
}

ImGui::Spacing();
ImGui::Separator();
ImGui::Spacing();

if (ImGui::Button(tr("Reset to Defaults"), ImVec2(-1, 0))) {
    km.resetToDefaults();
    awaitingKeyPress_ = false;
    pendingRebindAction_ = -1;
    saveCallback();
}

}

void SettingsPanel::renderSettingsAudioTab(std::function<void()> saveCallback) {
ImGui::Spacing();
ImGui::BeginChild("AudioSettings", ImVec2(0, -1), true);

// Mute, master volume and the effects scale were written out here and driven
// by the game's own Sound panel as well - one value with two controls, each
// describing it differently. They are schema rows now, like everything else
// on this tab, so both surfaces read the one description.
drawSchemaCategory("Sound", saveCallback);

ImGui::Spacing();
ImGui::SeparatorText(tr("Sound Effects"));
drawSchemaCategory("Sound Effects", saveCallback);

ImGui::EndChild();

if (ImGui::Button(tr("Restore Audio Defaults"), ImVec2(-1, 0))) {
    restoreSchemaDefaults("Sound");
    restoreSchemaDefaults("Sound Effects");
    applyAudioVolumes(services_.audioCoordinator);
    saveCallback();
}

}

void SettingsPanel::renderSettingsAboutTab() {
ImGui::Spacing();
ImGui::Spacing();

ImGui::TextWrapped("%s", tr("WoWee - World of Warcraft Client Emulator"));
ImGui::Spacing();
ImGui::Separator();
ImGui::Spacing();

ImGui::Text("%s", tr("Developer"));
ImGui::Indent();
ImGui::Text("Kelsi Davis");
ImGui::Unindent();
ImGui::Spacing();

ImGui::Text("GitHub");
ImGui::Indent();
ImGui::TextColored(ImVec4(0.4f, 0.7f, 1.0f, 1.0f), "https://github.com/IchbinkeinReh/WoWee");
if (ImGui::IsItemHovered()) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::SetTooltip("%s", tr("Click to copy"));
}
if (ImGui::IsItemClicked()) {
    ImGui::SetClipboardText("https://github.com/IchbinkeinReh/WoWee");
}
ImGui::Unindent();
ImGui::Spacing();

ImGui::Text("%s", tr("Contact"));
ImGui::Indent();
ImGui::TextColored(ImVec4(0.4f, 0.7f, 1.0f, 1.0f), "github.com/Kelsidavis");
if (ImGui::IsItemHovered()) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::SetTooltip("%s", tr("Click to copy"));
}
if (ImGui::IsItemClicked()) {
    ImGui::SetClipboardText("https://github.com/Kelsidavis");
}
ImGui::Unindent();

ImGui::Spacing();
ImGui::Separator();
ImGui::Spacing();

ImGui::TextWrapped("%s", tr("A multi-expansion WoW client supporting Classic, TBC, and WotLK (3.3.5a)."));
ImGui::Spacing();
ImGui::TextDisabled("%s", tr("Built with Vulkan, SDL2, and ImGui"));

}

void SettingsPanel::renderSettingsWindow(ChatPanel& chatPanel,
                                             const std::function<void()>& saveCallback) {
    if (!showSettingsWindow) return;

    auto* window = services_.window;
    auto* renderer = services_.renderer;
    if (!window) return;

    // Shared with the interface's own video panel, whose dropdown carries a
    // position in this list rather than a size - see ui/display_modes.hpp.
    const auto& kResolutions = kDisplayResolutions;
    constexpr int kResCount = kNumDisplayResolutions;
    // Fullscreen, vsync, shadows and ground clutter had constants here too.
    // All of them are schema rows now, so the schema carries their defaults
    // and the restore button reads them from there. The resolution's default
    // is the window's first-run size (restoreDefaultResolution).

    if (!settingsInit) {
        pendingFullscreen = window->isFullscreen();
        pendingVsync = window->isVsyncEnabled();
        if (renderer) {
            renderer->setShadowsEnabled(pendingShadows);
            renderer->setShadowDistance(pendingShadowDistance);
            // Read non-volume settings from actual state (volumes come from saved settings)
            if (auto* cameraController = renderer->getCameraController()) {
                cameraController->setMouseLook(pendingMouseSensitivity);
                cameraController->setInvertMouse(pendingInvertMouse);
                cameraController->setInvertYaw(pendingInvertYaw);
                cameraController->setPivotHeight(pendingPivotHeight);
                cameraController->setIdleOrbitEnabled(pendingIdleCameraOrbit);
                cameraController->setMaxDistanceFactor(cameraDistanceFactor(pendingCameraMaxDistance));
            }
        }
        pendingResIndex = 0;
        int curW = window->getWidth();
        int curH = window->getHeight();
        if (!displaySettingsLoaded_) {
            pendingResolutionWidth = curW;
            pendingResolutionHeight = curH;
        }
        long long bestDistance = std::numeric_limits<long long>::max();
        for (int i = 0; i < kResCount; i++) {
            const long long dx = static_cast<long long>(kResolutions[i][0]) - pendingResolutionWidth;
            const long long dy = static_cast<long long>(kResolutions[i][1]) - pendingResolutionHeight;
            const long long distance = dx * dx + dy * dy;
            if (distance < bestDistance) {
                bestDistance = distance;
                pendingResIndex = i;
            }
        }
        pendingUiOpacity = static_cast<int>(std::lround(uiOpacity_ * 100.0f));
        pendingMinimapRotate = minimapRotate_;
        pendingMinimapSquare = minimapSquare_;
        pendingMinimapNpcDots = minimapNpcDots_;
        pendingShowMinimapClock = showMinimapClock_;
        pendingShowMinimapCoordinates = showMinimapCoordinates_;
        pendingShowLatencyMeter = showLatencyMeter_;
        pendingShowFps = showFps_;
        pendingAnimatedPortraits = animatedPortraits_;
        if (renderer) {
            if (auto* minimap = renderer->getMinimap()) {
                minimap->setRotateWithCamera(minimapRotate_);
                minimap->setSquareShape(minimapSquare_);
            }
            // Deliberately NOT read back from the zone manager here. This
            // block runs when the panel first opens, which can be before the
            // saved settings have been applied to the runtime - reading the
            // runtime's default into pending overwrote the player's saved
            // choice, and the next save wrote the default back to disk. The
            // file is authoritative; the runtime catches up, not the reverse.
        }
        settingsInit = true;
    }

    // Within the display's safe area, clear of a phone's notch.
    const safe_area::Rect safe = safe_area::rect();
    float screenW = safe.size.x;
    float screenH = safe.size.y;
    // Give the settings surface enough room on high-resolution displays while
    // retaining a sensible minimum for 1080p and laptop screens.
    ImVec2 size(std::clamp(650.0f * appliedWindowUiScale_, 520.0f, screenW * 0.90f),
                std::clamp(std::min(screenH * 0.90f, 900.0f * appliedWindowUiScale_), 560.0f, screenH * 0.90f));
    ImVec2 pos = safe.centered(size.x, size.y);

    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar;

    {
        const auto* registry = services_.expansionRegistry;
        g_settingsGerman = registry && registry->getActive() && settingsLocaleGerman(registry->getActive()->locale);
        setSettingsWindowGerman(g_settingsGerman);
    }
    if (ImGui::Begin("##SettingsWindow", nullptr, flags)) {
        ImGui::Text("%s", tr("Settings"));
        ImGui::SameLine();
        {
            // Right-align the build version against the window's content edge.
            const char* version = core::kVersionString;
            float versionWidth = ImGui::CalcTextSize(version).x;
            ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - versionWidth);
            ImGui::TextDisabled("%s", version);
        }
        ImGui::Separator();

        // Keep the action row outside the scrolling tab region so it remains
        // visible regardless of which tab or section is active.
        const float footerHeight = ImGui::GetFrameHeightWithSpacing() + 18.0f;
        ImGui::BeginChild("SettingsTabRegion", ImVec2(0, -footerHeight), false);
        // A tab named by whoever opened the window wins for exactly one frame.
        // FrameXML's game menu asks for Video, Audio or Interface depending on
        // which of its three buttons was pressed.
        auto tabFlagFor = [this](const char* name) -> ImGuiTabItemFlags {
            if (requestedTab_.empty() || requestedTab_ != name) return ImGuiTabItemFlags_None;
            requestedTab_.clear();
            return ImGuiTabItemFlags_SetSelected;
        };
        if (ImGui::BeginTabBar("SettingsTabs", ImGuiTabBarFlags_None)) {
            // ============================================================
            // VIDEO TAB
            // ============================================================
            if (ImGui::BeginTabItem(tabLabel("Video").c_str(), nullptr, tabFlagFor("Video"))) {
                ImGui::Spacing();

                // What follows is three schema categories and the four controls
                // that are not settings of ours: the resolution and the two the
                // game's own Video panel drives, and the button that puts them
                // all back.
                //
                // It was written out control by control before - a hundred and
                // sixty lines of combo, apply, preset-check, saveCallback -
                // with each dependent control wrapped in an `if` that the
                // options panels on the other side of the bridge had no way to
                // know about. Those dependencies are in the schema now, so both
                // windows grey out the same things at the same times.

                ImGui::SeparatorText(tr("Display"));
                drawSchemaCategory("Display", saveCallback);
                {
                    const char* resItems[kResCount];
                    char resBuf[kResCount][16];
                    for (int i = 0; i < kResCount; i++) {
                        snprintf(resBuf[i], sizeof(resBuf[i]), "%dx%d",
                                 kResolutions[i][0], kResolutions[i][1]);
                        resItems[i] = resBuf[i];
                    }
                    if (ImGui::Combo(tr("Resolution"), &pendingResIndex, resItems, kResCount)) {
                        window->applyResolution(kResolutions[pendingResIndex][0],
                                                kResolutions[pendingResIndex][1]);
                        // Read back rather than assumed. A window cannot be
                        // larger than the space the desktop has for it, so a
                        // choice above that is granted smaller - and storing
                        // the choice instead left the dropdown naming a size
                        // the window never had, with every larger entry
                        // looking like it did nothing.
                        pendingResolutionWidth = window->getWidth();
                        pendingResolutionHeight = window->getHeight();
                        pendingResIndex = ui::displayResolutionIndexFor(
                            pendingResolutionWidth, pendingResolutionHeight);
                        saveCallback();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("The size of the window, or of the picture in fullscreen.\n"
                                          "Applies at once, and settles on the largest size the display\n"
                                          "has room for. To draw the world smaller than the window\n"
                                          "and scale it up, use Upscaling below instead.");
                    }
                }

                ImGui::Spacing();
                ImGui::SeparatorText(tr("Graphics"));
                drawSchemaCategory("Graphics", saveCallback);
                // View distance moved into the schema, so it is drawn by
                // drawSchemaCategory above rather than here - the options
                // panels the FrameXML interface builds are generated from the
                // schema and nothing else, and that is the screen it was
                // missing from. Ground clutter followed it there.
                ImGui::Spacing();
                ImGui::SeparatorText(tr("Shadows"));
                drawSchemaCategory("Shadows", saveCallback);
                ImGui::Spacing();
                ImGui::SeparatorText(tr("Detail"));
                drawSchemaCategory("Detail", saveCallback);

                // From the schema, like everything else on this tab: the four
                // grass controls were drawn by hand here with labels and a lone
                // tooltip of their own, so the interface's options page and this
                // window explained the same sliders differently, and three of
                // them not at all. The schema's own heading follows.
                ImGui::Spacing();
                ImGui::SeparatorText(tr("Grass"));
                drawSchemaCategory("Grass", saveCallback);

                ImGui::Spacing();
                ImGui::SeparatorText(tr("Water"));
                drawSchemaCategory("Water", saveCallback);

                ImGui::Spacing();
                ImGui::SeparatorText(tr("Ray Tracing"));
                drawSchemaCategory("Ray Tracing", saveCallback);

                ImGui::Spacing();
                ImGui::SeparatorText(tr("Upscaling"));
                drawSchemaCategory("Upscaling", saveCallback);
                // Not settings: what the machine can actually do, which is the
                // half of frame generation no preference can decide.
                // The pipeline may not be built yet on the screens before
                // the world, where this window is drawn too.
                auto* post = renderer ? renderer->getPostProcessPipeline() : nullptr;
                if (pendingUpscaler == kUpscalerFsr && post) {
                    if (post->isFsr3Active()) {
                        ImGui::TextDisabled("FSR 3.1.6 (AMD FidelityFX SDK 2.4.0)");
                    } else if (post->isTemporalUpscalingEnabled() && !post->fsr3Error().empty()) {
                        ImGui::TextDisabled("FSR 3.1 could not start (%s): the picture is scaled plainly",
                                            post->fsr3Error().c_str());
                    }
                }
                // Frame generation running: what it shows besides the frames drawn.
                if (pendingAMDFramegen && renderer && renderer->getVkContext() &&
                    renderer->getVkContext()->frameGenerationLive()) {
                    ImGui::TextDisabled("FSR 3 frame generation (AMD FidelityFX SDK 2.4.0): %llu frames generated",
                                        static_cast<unsigned long long>(
                                            renderer->getVkContext()->frameGeneration().generatedFrames()));
                }

#if defined(__ANDROID__)
                // A custom Vulkan driver (user 2026-12-05), Android only: a
                // driver package the player picks, used from the next start.
                {
                    ImGui::Spacing();
                    ImGui::SeparatorText(tr("GPU driver"));
                    const core::AndroidGpuDriverStatus gpu = core::androidGpuDriverStatus();
                    if (gpu.active) {
                        ImGui::TextWrapped("In use: %s", gpu.name.c_str());
                    } else {
                        ImGui::TextWrapped("In use: the system driver");
                    }
                    if (!gpu.failed.empty()) {
                        ImGui::TextWrapped("%s did not reach its first frame at the last start, so the "
                                           "system driver is used again.", gpu.failed.c_str());
                    }
                    if (!gpu.loadError.empty()) {
                        ImGui::TextWrapped("The chosen driver could not be loaded: %s", gpu.loadError.c_str());
                    }
                    const std::string next = gpu.chosen.empty() ? std::string("the system driver") : gpu.chosen;
                    ImGui::TextDisabled("Next start: %s", next.c_str());
                    if (ImGui::Button(tr("Choose GPU driver (.zip)..."))) core::androidPickGpuDriver();
                    ImGui::SameLine();
                    if (ImGui::Button(tr("Use system driver"))) core::androidUseSystemGpuDriver();
                    ImGui::TextDisabled("A driver package such as Mesa Turnip: a .zip with meta.json and the "
                                        "driver library. Takes effect when the app is started again.");
                }
#endif

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                if (ImGui::Button(tr("Restore Video Defaults"), ImVec2(-1, 0))) {
                    // Every graphics page this tab draws but the Debug ones, read
                    // off the schema: the list was written out here, and Grass -
                    // its switch, density, height and distance - was left off it
                    // when that page was added, so the button put everything
                    // back but the grass.
                    for (const std::string& category : videoDefaultCategories()) {
                        restoreSchemaDefaults(category.c_str());
                    }
                    // Only the resolution is outside the schema now: it is the
                    // window's size rather than a quality setting, and applying
                    // it goes through the window rather than the renderer.
                    restoreDefaultResolution();
                    updateGraphicsPresetFromCurrentSettings();
                    saveCallback();
                }

                // The lighting's parts, one at a time and by hand: what the
                // surfaces show instead (the WOWEE_GI_DEBUG views) and each
                // light's and shadow's strength (Renderer::LightingTune). Last
                // on the tab, as the options panels put them after Display.
                ImGui::Spacing();
                ImGui::SeparatorText(tr("Debug Graphics"));
                ImGui::TextWrapped("%s", tr("For looking at the lighting's parts. Every default is the "
                                            "picture as it is; the ray traced ones change nothing with "
                                            "ray tracing off."));
                ImGui::Spacing();
                drawSchemaCategory("Debug Graphics", saveCallback);
                ImGui::Spacing();
                ImGui::SeparatorText(tr("Debug: Time of day"));
                drawSchemaCategory("Debug Time", saveCallback);
                ImGui::Spacing();
                ImGui::SeparatorText(tr("Debug: Light sources"));
                drawSchemaCategory("Debug Lights", saveCallback);
                drawSchemaCategory("Debug Glow", saveCallback);
                ImGui::Spacing();
                ImGui::SeparatorText(tr("Debug: Shadows"));
                drawSchemaCategory("Debug Shadows", saveCallback);
                ImGui::Spacing();
                if (ImGui::Button(tr("Restore Debug Graphics Defaults"), ImVec2(-1, 0))) {
                    restoreSchemaDefaults("Debug Graphics");
                    restoreSchemaDefaults("Debug Lights");
                    restoreSchemaDefaults("Debug Glow");
                    restoreSchemaDefaults("Debug Time");
                    restoreSchemaDefaults("Debug Shadows");
                    saveCallback();
                }

                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem(tabLabel("Interface").c_str(), nullptr, tabFlagFor("Interface"))) {
                renderSettingsInterfaceTab(saveCallback);
                ImGui::EndTabItem();
            }

            // ============================================================
            // AUDIO TAB
            // ============================================================
            if (ImGui::BeginTabItem(tabLabel("Audio").c_str(), nullptr, tabFlagFor("Audio"))) {
                renderSettingsAudioTab(saveCallback);
                ImGui::EndTabItem();
            }

            // ============================================================
            // GAMEPLAY TAB
            // ============================================================
            if (ImGui::BeginTabItem(tabLabel("Gameplay").c_str(), nullptr, tabFlagFor("Gameplay"))) {
                renderSettingsGameplayTab(saveCallback);
                ImGui::EndTabItem();
            }

            // ============================================================
            // CONTROLS TAB
            // ============================================================
            if (ImGui::BeginTabItem(tabLabel("Controls").c_str(), nullptr, tabFlagFor("Controls"))) {
                renderSettingsControlsTab(saveCallback);
                ImGui::EndTabItem();
            }

            // ============================================================
            // CHAT TAB
            // ============================================================
            if (ImGui::BeginTabItem(tabLabel("Chat").c_str(), nullptr, tabFlagFor("Chat"))) {
                chatPanel.renderSettingsTab(saveCallback);
                ImGui::EndTabItem();
            }

            // ============================================================
            // ABOUT TAB
            // ============================================================
            if (ImGui::BeginTabItem(tabLabel("About").c_str(), nullptr, tabFlagFor("About"))) {
                renderSettingsAboutTab();
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }
        ImGui::EndChild();

        ImGui::Spacing();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 10.0f));
        float saveBtnW = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        if (ImGui::Button(tr("Save Settings"), ImVec2(saveBtnW, 0))) {
            saveCallback();
        }
        ImGui::SameLine();
        // The same window over the login card and the character list
        // (GameScreen::renderPreWorldSettings), where there is no game yet.
        const bool inWorld =
            services_.gameHandler && services_.gameHandler->getState() == game::WorldState::IN_WORLD;
        if (ImGui::Button(tr(inWorld ? "Back to Game" : "Close"), ImVec2(-1, 0))) {
            showSettingsWindow = false;
        }
        ImGui::PopStyleVar();
    }
    ImGui::End();
}

namespace {

/// A graphics row kept on the game's CVar store (SettingDesc::store
/// "cvar:NAME"): the client's Effects page options that have no
/// field of this client's (user, 2026-12-03: that page is not offered). This
/// window shows them beside the rest of their page, reading and writing the
/// store - where the renderer reads extShadowQuality and ffxDeath, and where
/// the interface's own GetCVar finds them. Every other store row stays the
/// interface's alone.
const SettingDesc* graphicsCVarRow(const std::string& key) {
    std::size_t count = 0;
    const SettingDesc* schema = clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (key != schema[i].key) continue;
        if (!isGraphicsCategory(schema[i].category)) return nullptr;
        return std::string(schema[i].store).rfind("cvar:", 0) == 0 ? &schema[i] : nullptr;
    }
    return nullptr;
}

/// An Enum store row's choices as the store keeps them ('|'-separated
/// `values`); empty for a row kept as its index.
std::vector<std::string> storeValues(const SettingDesc& d) {
    std::vector<std::string> out;
    const std::string all = d.values;
    if (all.empty()) return out;
    std::size_t from = 0;
    while (true) {
        const std::size_t bar = all.find('|', from);
        out.push_back(all.substr(from, bar == std::string::npos ? bar : bar - from));
        if (bar == std::string::npos) return out;
        from = bar + 1;
    }
}

/// The row's value as the settings read it: the index for an Enum, the
/// number itself for a Float.
std::string graphicsCVarValue(const SettingDesc& d) {
    const std::string cvar = std::string(d.store).substr(5);
    if (d.kind == SettingKind::Float)
        return addons::storedCVarValue(cvar, settingNumberText(d.defaultValue));
    const auto values = storeValues(d);
    const int byDefault = static_cast<int>(std::lround(d.defaultValue));
    const std::string fallback = values.empty() || byDefault < 0 || byDefault >= static_cast<int>(values.size())
                                     ? std::to_string(byDefault)
                                     : values[static_cast<std::size_t>(byDefault)];
    const std::string raw = addons::storedCVarValue(cvar, fallback);
    for (std::size_t i = 0; i < values.size(); ++i)
        if (values[i] == raw) return std::to_string(i);
    return std::to_string(std::atoi(raw.c_str()));
}

/// Written as the interface's control wrote it: through the interface's own
/// SetCVar while it is up, so what that CVar does on a write happens here too
/// (the interface scale applies at once), and to the store either way.
void setGraphicsCVarValue(const SettingDesc& d, double v, addons::AddonManager* interface) {
    std::string out;
    if (d.kind == SettingKind::Float) {
        out = settingNumberText(v);
    } else {
        const int index = static_cast<int>(std::lround(v));
        const auto values = storeValues(d);
        out = index >= 0 && index < static_cast<int>(values.size())
                  ? values[static_cast<std::size_t>(index)]
                  : std::to_string(index);
    }
    const std::string cvar = std::string(d.store).substr(5);
    if (interface && interface->isInitialized())
        interface->runInterfaceCommand("SetCVar(\"" + cvar + "\", \"" + out + "\")");
    addons::setStoredCVar(cvar, out);
}

}  // namespace

void SettingsPanel::drawSchemaCategory(const char* category,
                                       const std::function<void()>& saveCallback) {
    std::size_t count = 0;
    const auto* schema = clientSettingsSchema(count);
    std::string heading;
    // Why the ray tracing rows are greyed, where the device cannot run it
    // (rendering/rt_capability.hpp); empty where it can.
    const std::string rtReason = services_.renderer ? services_.renderer->rtUnavailableReason(g_settingsGerman) : std::string();
    // The traced lighting as it runs: asked for, and the device runs it.
    const bool rtOn = rtReason.empty() && settingIsOn(settingValue("raytracedlighting"));
    // Before a character is in the world (over the login card and the
    // character list) the rows kept per character are greyed with a note:
    // there is no character's value to show or change.
    const bool inWorld = services_.gameHandler && services_.gameHandler->getState() == game::WorldState::IN_WORLD;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& d = schema[i];
        if (std::string(d.category) != category) continue;
        // A row on the game's own store is the interface's to show; this
        // window has no CVar to read and is not on screen while it is -
        // except the graphics rows kept on their CVars (graphicsCVarRow).
        if (d.store[0] != '\0' && graphicsCVarRow(d.key) != &d) continue;
        // The row's words in the client's language (settings_i18n), the key
        // as the control's id so a translation cannot collide or move it.
        const SettingText text = settingText(d, g_settingsGerman);
        std::string label = text.label + "##" + d.key;
        if (d.section[0] != '\0' && d.section != heading) {
            heading = d.section;
            ImGui::SeparatorText(text.section.c_str());
        }

        // Read, draw, and write back only if it moved. The value lives in a
        // field somewhere, but which field is the binding table's business -
        // this side only ever sees the key.
        const std::string current = settingValue(d.key);
        bool changed = false;
        // Greyed rather than hidden, so the panel keeps its shape and a player
        // can see both that the setting exists and what it waits on.
        // And greyed where this device cannot run what it acts on, with the
        // reason in its tooltip.
        // The texture compression row likewise, on a device with no BC formats.
        std::string unavailableReason = settingNeedsRayTracing(d.key) ? rtReason : std::string();
        const bool perCharacterHere =
            !inWorld && settingStoredPerCharacter(d, [](const std::string& name) {
                return addons::clientCVarFlags(name);
            });
        if (perCharacterHere) {
            const std::string note = perCharacterNote(g_settingsGerman);
            unavailableReason = g_settingsGerman ? "Gilt pro Charakter: im Spiel mit dem Charakter einstellbar."
                                                 : "Applies per character: set it in the world, with the character.";
            label = text.label + " (" + note + ")##" + d.key;
        }
        if (unavailableReason.empty() && std::string(d.key) == "texturecompression" && services_.renderer) {
            unavailableReason = services_.renderer->textureCompressionUnavailableReason();
        }
        // Frame generation, where AMD's swap chain cannot run (FrameGeneration).
        if (unavailableReason.empty() && std::string(d.key) == "framegen") {
            unavailableReason = services_.renderer
                                    ? services_.renderer->frameGenerationUnavailableReason(g_settingsGerman)
                                    : rendering::FrameGeneration::buildReason(g_settingsGerman);
        }
        const bool unavailable = !unavailableReason.empty();
        // And greyed while the ray traced lighting is on, for what it makes
        // moot (rayTracingIgnoredReason) - back as soon as it is off.
        const char* rtIgnored = rtOn ? rayTracingIgnoredText(d.key, g_settingsGerman) : nullptr;
        const bool enabled = !unavailable && !rtIgnored &&
            settingEnabled(d, [this](const std::string& key) { return settingValue(key); });
        if (!enabled) ImGui::BeginDisabled();
        switch (d.kind) {
            case SettingKind::Bool: {
                bool v = settingIsOn(current);
                if (ImGui::Checkbox(label.c_str(), &v)) {
                    changed = setSettingValue(d.key, v ? "1" : "0");
                }
                break;
            }
            case SettingKind::Int: {
                int v = std::atoi(current.c_str());
                if (ImGui::SliderInt(label.c_str(), &v, static_cast<int>(d.minValue),
                                     static_cast<int>(d.maxValue))) {
                    changed = setSettingValue(d.key, std::to_string(v));
                }
                break;
            }
            case SettingKind::Float: {
                float v = static_cast<float>(std::atof(current.c_str()));
                // Whole-number steps read as whole numbers: a shadow distance of
                // "300.00" yards or a field of view of "70.00" degrees is noise.
                const char* format = d.step >= 1.0f ? "%.0f" : "%.2f";
                // A range over three orders of magnitude or more (the light
                // intensities, 0.001% to 1000%) slides logarithmically, or its
                // small values could not be reached.
                const bool logScale = d.minValue > 0.0f && d.maxValue >= 1000.0f * d.minValue;
                if (logScale) format = "%.3g";
                if (ImGui::SliderFloat(label.c_str(), &v, d.minValue, d.maxValue, format,
                                       logScale ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None)) {
                    changed = setSettingValue(d.key, settingNumberText(v));
                }
                break;
            }
            case SettingKind::Enum: {
                // The choices are one string separated by bars, because that is
                // what crosses to Lua; ImGui wants them as an array.
                std::vector<std::string> labels;
                std::string choices = text.choices.empty() ? std::string(d.choices) : text.choices;
                for (std::size_t at = 0; at != std::string::npos;) {
                    const std::size_t bar = choices.find('|', at);
                    labels.push_back(choices.substr(
                        at, bar == std::string::npos ? bar : bar - at));
                    at = (bar == std::string::npos) ? bar : bar + 1;
                }
                // Shown in the row's display order, where it has one (the
                // quality preset: settingChoiceOrder), and stored by index.
                const std::vector<int> order = settingChoiceOrder(d.key, labels.size());
                std::vector<const char*> items;
                items.reserve(order.size());
                for (const int stored : order) items.push_back(labels[static_cast<std::size_t>(stored)].c_str());
                const int stored = std::atoi(current.c_str());
                int shown = 0;
                for (std::size_t i = 0; i < order.size(); ++i) {
                    if (order[i] == stored) shown = static_cast<int>(i);
                }
                // A choice this device cannot run is listed greyed, with why
                // (choiceUnavailableReason), rather than left out: the list
                // says what there is.
                if (ImGui::BeginCombo(label.c_str(), items.empty() ? "" : items[static_cast<std::size_t>(shown)])) {
                    for (std::size_t i = 0; i < items.size(); ++i) {
                        const std::string why = choiceUnavailableReason(d.key, order[i]);
                        const ImGuiSelectableFlags flags =
                            why.empty() ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_Disabled;
                        if (ImGui::Selectable(items[i], static_cast<int>(i) == shown, flags)) {
                            changed = setSettingValue(d.key, std::to_string(order[i]));
                        }
                        if (!why.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                            ImGui::SetTooltip("%s", why.c_str());
                        }
                    }
                    ImGui::EndCombo();
                }
                break;
            }
        }
        // The one setting whose control cannot simply apply as it moves: the
        // window scale resizes the window the slider is in, so applying it
        // per frame walks the slider out from under the pointer. The flag is
        // what applyWindowUiScale waits on, and it is read every frame from
        // GameScreen rather than called from here.
        if (std::string(d.key) == "windowuiscale") {
            if (ImGui::IsItemActive()) windowUiScaleEditing_ = true;
            if (ImGui::IsItemDeactivatedAfterEdit()) windowUiScaleEditing_ = false;
        }
        // Wrapped at about forty characters' width (T629: a long tooltip was
        // one line wider than the screen, cut off at both edges).
        const auto wrappedTooltip = [](const std::string& body) {
            if (!ImGui::BeginTooltip()) return;
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40.0f);
            ImGui::TextUnformatted(body.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        };
        if (unavailable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            // The reason first: it is why the control will not move.
            wrappedTooltip(text.tooltip.empty() ? unavailableReason
                                                : unavailableReason + "\n\n" + text.tooltip);
        } else if (rtIgnored && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            wrappedTooltip(text.tooltip.empty() ? std::string(rtIgnored)
                                                : std::string(rtIgnored) + "\n\n" + text.tooltip);
        } else if (!text.tooltip.empty() && ImGui::IsItemHovered()) {
            wrappedTooltip(text.tooltip);
        }
        if (!enabled) ImGui::EndDisabled();
        if (changed && saveCallback) saveCallback();
    }
}

void SettingsPanel::restoreDefaultResolution() {
    // What a first run plays at: the size the window is made at, with no
    // resolution saved. This was 1920x1080 here while a first run opened at
    // 1280x720, so "defaults" was a size no fresh install ever had.
    auto* window = services_.window;
    if (!window) return;
    const int w = window->getFirstRunWidth();
    const int h = window->getFirstRunHeight();
    if (w <= 0 || h <= 0) return;
    window->applyResolution(w, h);
    // What the window became: a window is clamped to the display's usable
    // area, and the setting should name the size there is.
    pendingResolutionWidth = window->isFullscreen() ? w : window->getWidth();
    pendingResolutionHeight = window->isFullscreen() ? h : window->getHeight();
    pendingResIndex = ui::displayResolutionIndexFor(pendingResolutionWidth, pendingResolutionHeight);
    // Saved from now on, so the next start opens at it rather than at
    // whatever the file last said.
    displaySettingsLoaded_ = true;
}

std::vector<std::string> SettingsPanel::videoDefaultCategories() {
    std::vector<std::string> out;
    std::size_t count = 0;
    const auto* schema = clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::string category = schema[i].category;
        if (!isGraphicsCategory(category) || category.rfind("Debug", 0) == 0) continue;
        if (std::find(out.begin(), out.end(), category) == out.end()) out.push_back(category);
    }
    return out;
}

void SettingsPanel::restoreSchemaDefaults(const char* category) {
    std::size_t count = 0;
    const auto* schema = clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& d = schema[i];
        if (category && std::string(d.category) != category) continue;
        if (d.store[0] != '\0') continue;
        setSettingValue(d.key, settingNumberText(d.defaultValue));
    }
}

void SettingsPanel::applyPendingRtTraceScale() {
    if (!rtTraceScaleDue_ || !services_.renderer) return;
    // A slider still held - ImGui's own or the interface options' (FrameXML
    // is fed the same mouse) - keeps it waiting.
    if (ImGui::GetCurrentContext() && (ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsAnyItemActive())) return;
    rtTraceScaleDue_ = false;
    services_.renderer->setRtTraceScale(wowee::rendering::rt_trace::scaleOf(pendingRtTraceScale));
}

void SettingsPanel::applyWindowUiScale() {
    if (!ImGui::GetCurrentContext()) return;

    // From the row, not from a copy of its numbers: the two drifted once
    // already and the setting snapped back on the next start.
    float lo = 0.75f, hi = 3.0f;
    settingRange("windowuiscale", lo, hi);
    pendingWindowUiScale = std::clamp(pendingWindowUiScale, lo, hi);
    if (windowUiScaleEditing_) return;
    if (std::abs(appliedWindowUiScale_ - pendingWindowUiScale) < 0.0001f) {
        ImGui::GetIO().FontGlobalScale = pendingWindowUiScale;
        return;
    }

    // Scale from the currently applied value, not from the already-scaled
    // style, so dragging the slider back and forth never compounds rounding.
    const float ratio = pendingWindowUiScale / appliedWindowUiScale_;
    ImGui::GetStyle().ScaleAllSizes(ratio);
    ImGui::GetIO().FontGlobalScale = pendingWindowUiScale;
    appliedWindowUiScale_ = pendingWindowUiScale;
}

namespace {


/// Every graphics setting that has to reach something when it is loaded.
///
/// A value read from the config file only lands in a pending field. Until one
/// of these is applied it is a number the panel displays and nothing else,
/// which is why the graphics settings saved from the login screen did nothing
/// until a slider was touched.
// The cameramaxdistance row stops at 50 yards, which has to be where the
// camera itself stops; see cameraDistanceFactor in the header.
static_assert(cameraDistanceFactor(50) - rendering::CameraController::kMaxDistanceFactorLimit < 0.001f &&
              rendering::CameraController::kMaxDistanceFactorLimit - cameraDistanceFactor(50) < 0.001f,
              "the cameramaxdistance row's 50 yards is not the camera's own limit");

constexpr const char* kGraphicsApplyKeys[] = {
    "viewdistance", "shadows", "shadowdistance", "shadowresolution", "shadowcascades",
    "antialiasing", "fxaa",
    "normalmapping", "normalmapstrength",
    "groundclutter", "grassenabled", "grassdensity", "grassheight",
    "grassdistance", "specular", "upscaler", "fsrquality",
    "fsrsharpness", "framegen", "brightness", "uiopacity", "minimapsquare",
    "minimapnpcdots", "minimapclock", "minimapcoords", "minimaprotate", "latencymeter", "showfps",
    "animatedportraits",
    "fogskyblend", "fogstrength", "sharpstars", "lightshafts", "mistdensity", "sunshafts", "volumetriclight",
    "vllamprays", "lensflare",
    "screenglow", "raytracedlighting", "rttracescale", "rtsoftlamps", "rtrealisticfalloff", "rtpointselfshadow", "rtunitselfshadow", "rtroomsun", "rtminbrightness", "rtlightreach", "rtwater", "rtswimwaves", "interactivewater", "rtwaveamp", "rtwavefreq", "physwaves", "physwind", "weatherwaves", "watertess", "watertessdensity", "shorewaves", "ridewaves", "rtnormalkeep", "rtnormalface", "rteyebrighten", "rteyeseconds",
    "rteyesensitivity",
    "rtsunrays", "rtaorays", "rtpointrays", "rtbouncerays",
    // The Debug Graphics settings: each applies all of them.
    "dbgview", "dbgsplitrt", "dbgtimeoverride", "dbgtime", "dbgambient", "dbgsun", "dbgbakedlight", "dbgpointlights", "dbgbounce", "dbgshadowdarkness",
    "dbgmodellightintensity", "dbgmodellightreach", "dbgfirelightintensity", "dbgfirelightreach", "dbglamplightintensity", "dbglamplightreach", "dbgbuildinglightintensity", "dbgbuildinglightreach", "dbgunitlightintensity", "dbgunitlightreach",
    "dbgemissivelightintensity", "dbgemissivelightreach", "dbgparticlelightintensity", "dbgparticlelightreach",
    "dbgglowpulse", "dbgfireflicker", "dbgmodelflicker", "dbgglowanim",
    "dbginteriorbase", "dbginteriorfullat", "dbgmaxlight", "dbglightcountlimit", "rtparticlelights",
    "dbgvlsun", "dbgvlmoon", "dbgvllights", "dbgvlhistory",
    "dbgtracedsunshadow", "dbgmapsunshadow", "dbgpointshadow", "dbgbakedlampshadow", "dbgocclusion", "dbgterrainshadow", "dbgblobshadow",
    // Moved off the game's own Effects panel, so this list is now what
    // applies them at startup; the cvar store used to do it.
    "groundclutterdistance", "particledensity", "weatherdetail",
    "environmentdetail", "texturefiltering", "texturemagnification", "texturecompression",
    // The sound switches off the game's own panel. The stored cvars are
    // replayed at startup and reach them that way too, but a setting whose
    // only route in is the cvar behind it is one rename away from silence.
    "soundinbackground", "enablemusic", "loopmusic", "enableambience",
    "errorspeech", "enablesoundeffects",
};

/// Whether a quality preset has an opinion about this setting.
///
/// Changing one of these by hand means the settings are no longer that preset,
/// and the dropdown has to say Custom. Each of the video tab's controls used to
/// call for that itself, which is why the ones that were never given the call -
/// and every control on the interface's own options panel - could turn shadows
/// off under a preset that says they are on.
bool isGraphicsPresetKey(const std::string& key) {
    for (const char* k : kGraphicsPresetKeys) {
        if (key == k) return true;
    }
    // And every other row on the preset pages, which a preset puts back to
    // its default (presetRowValues).
    for (const auto& r : presetRowValues(0)) {
        if (key == r.row->key) return true;
    }
    return false;
}

}  // namespace

void SettingsPanel::applyLoadedSettings() {
    // Everything the config file just filled in, handed to the thing it
    // affects. Same route the sliders and the presets take.
    for (const char* key : kGraphicsApplyKeys) applySettingSideEffects(key);
    // The stored trace resolution at once: no slider is held while a file
    // loads, and waiting for GameScreen::render traced the login and the
    // loading screen at the default until world entry (r8, V879).
    if (services_.renderer && rtTraceScaleDue_) {
        rtTraceScaleDue_ = false;
        services_.renderer->setRtTraceScale(wowee::rendering::rt_trace::scaleOf(pendingRtTraceScale));
    }
    if (services_.renderer) services_.renderer->setLowCostShading(currentGraphicsPreset == GraphicsPreset::LOW);
    publishGraphicsPresetLabel();
}

void SettingsPanel::applyGraphicsPreset(GraphicsPreset preset) {
    // Custom is not a set of values - it is the name for "these are whatever
    // you made them", so it changes nothing but the marker.
    const int index = static_cast<int>(preset) - 1;
    if (index >= 0 && index < static_cast<int>(std::size(kGraphicsPresets))) {
        const auto& p = kGraphicsPresets[index];
        pendingViewDistance      = p.viewDistance;
        pendingShadows           = p.shadows;
        pendingShadowDistance    = p.shadowDistance;
        pendingAntiAliasing      = p.antiAliasing;
        pendingFXAA              = p.fxaa;
        pendingNormalMapping     = p.normalMapping;
        pendingNormalMapStrength = p.normalMapStrength;
        pendingGroundClutterDensity = p.groundClutter;
        pendingGrassEnabled      = p.grass;
        pendingGrassDensity      = p.grassDensity;
        pendingGrassHeight       = p.grassHeight;
        pendingGrassDistance     = p.grassDistance;
        pendingLensFlare         = p.lensFlare;
        pendingSharpStars        = p.sharpStars;
        pendingSunShafts         = p.sunShafts;
        pendingVolumetricFog     = p.lightShafts;
        pendingFogSkyBlend       = p.fogSkyBlend;
        pendingSpecular          = p.specular;
        pendingEnvironmentDetail     = p.environmentDetail;
        pendingGroundClutterDistance = p.groundClutterDistance;
        pendingParticleDensity       = p.particleDensity;
        pendingWeatherDetail         = p.weatherDetail;
        pendingTextureCompression    = p.textureCompression;
        pendingInteractiveWater      = p.interactiveWater;
        // Each one goes to the thing it affects through the one function that
        // knows where that is, rather than through a second copy of the same
        // renderer calls written out here.
        //
        // And to the CVar store, as setSettingValue does: view distance and
        // ground clutter are bound to CVars, the store is applied over the
        // settings file at start-up, and a preset that left it alone was
        // undone at the next start.
        for (const char* key : kGraphicsPresetKeys) {
            applySettingSideEffects(key);
            addons::noteClientSettingChanged(key, settingValue(key));
        }
        // Every other row on the preset pages: its default, or the value of
        // one of the three above Ultra (presetExtraValue), through the one
        // setter every control uses. A preset that left them alone kept Ultra
        // Super's ray tracing on under Ultra (user decision 2026-11-13:
        // defaults unless the preset says otherwise).
        for (const auto& r : presetRowValues(static_cast<int>(preset))) {
            setSettingValue(r.row->key, settingNumberText(r.value));
        }
        // And the Debug pages of the three above Ultra, the user's tuned
        // lighting (user decision 2026-12-16). The other presets leave those
        // pages alone.
        if (isUltraUserPreset(static_cast<int>(preset))) {
            for (const auto& e : kUltraDebugValues) setSettingValue(e.key, settingNumberText(e.value));
            for (const auto& e : kUltraCameraValues) setSettingValue(e.key, settingNumberText(e.value));
        }
        // And what every preset sets, the Debug rows among it.
        for (const auto& e : kAllPresetValues) setSettingValue(e.key, settingNumberText(e.value));
    }

    currentGraphicsPreset = preset;
    pendingGraphicsPreset = preset;
    // Low also takes the cheaper shading paths (bilinear close-ups, a
    // four-tap shadow filter); every other preset, Custom included, leaves
    // the picture as the settings above draw it.
    if (services_.renderer) services_.renderer->setLowCostShading(preset == GraphicsPreset::LOW);
    publishGraphicsPresetLabel();
}

void SettingsPanel::startAtDefaultGraphics() {
    applyGraphicsPreset(static_cast<GraphicsPreset>(kDefaultGraphicsPreset));
}

void SettingsPanel::updateGraphicsPresetFromCurrentSettings() {
    pendingGraphicsPreset = matchingGraphicsPreset();
    publishGraphicsPresetLabel();
}

SettingsPanel::GraphicsPreset SettingsPanel::matchingGraphicsPreset() const {
    // A preset is the current one when the settings are what it sets. The
    // floats are compared with a little room because they arrive off sliders.
    //
    // This was a second copy of the table above, written as a range per field
    // per preset - the same numbers again, plus or minus twenty. A preset whose
    // values were changed in one place and not the other would have stopped
    // recognising itself and read as Custom for good.
    for (int i = 0; i < static_cast<int>(std::size(kGraphicsPresets)); ++i) {
        const auto& p = kGraphicsPresets[i];
        const bool matches =
            std::abs(pendingViewDistance - p.viewDistance) <= 20.0f &&
            pendingShadows == p.shadows &&
            // A preset with shadows off says nothing about how far they reach.
            (!p.shadows || std::abs(pendingShadowDistance - p.shadowDistance) <= 20.0f) &&
            pendingAntiAliasing == p.antiAliasing &&
            pendingFXAA == p.fxaa &&
            pendingNormalMapping == p.normalMapping &&
            std::abs(pendingGroundClutterDensity - p.groundClutter) <= 10 &&
            pendingGrassEnabled == p.grass &&
            std::abs(pendingLensFlare - p.lensFlare) <= 0.05f &&
            pendingSharpStars == p.sharpStars &&
            pendingSunShafts == p.sunShafts &&
            pendingVolumetricFog == p.lightShafts &&
            std::abs(pendingFogSkyBlend - p.fogSkyBlend) <= 0.025f &&
            pendingSpecular == p.specular &&
            std::abs(pendingEnvironmentDetail - p.environmentDetail) <= 5 &&
            std::abs(pendingGroundClutterDistance - p.groundClutterDistance) <= 10 &&
            std::abs(pendingParticleDensity - p.particleDensity) <= 5 &&
            pendingWeatherDetail == p.weatherDetail &&
            pendingTextureCompression == p.textureCompression &&
            pendingInteractiveWater == p.interactiveWater &&
            // As with shadows: a preset that grows no grass says nothing about
            // how dense, how tall or how far it would have been.
            (!p.grass || (std::abs(pendingGrassDensity - p.grassDensity) <= 5 &&
                          std::abs(pendingGrassHeight - p.grassHeight) <= 5 &&
                          std::abs(pendingGrassDistance - p.grassDistance) <= 10));
        // And the rest of the preset pages: each preset puts them back to
        // their defaults, the three above Ultra to their own values
        // (presetRowValues). Those three share their columns and differ here
        // alone - Ultra Plus in the volumetric light, Ultra Mega in the trace
        // resolution - so this is what tells them apart, each exactly.
        bool extrasMatch = true;
        if (matches) {
            for (const auto& r : presetRowValues(i + 1)) {
                const std::string text = settingValue(r.row->key);
                if (text.empty()) continue;  // a row this build does not keep
                const double v = std::atof(text.c_str());
                if (std::abs(v - r.value) > 0.01 + 0.005 * std::abs(r.value)) {
                    extrasMatch = false;
                    break;
                }
            }
        }
        if (matches && extrasMatch) return static_cast<GraphicsPreset>(i + 1);
    }
    return GraphicsPreset::CUSTOM;
}

void SettingsPanel::publishGraphicsPresetLabel() {
    // For /perf: the preset last chosen, and whether the settings are still
    // it. "Custom (from Low)" is Low with something changed since - the shape
    // a saved file or a hand-set switch leaves behind.
    if (!services_.renderer) return;
    static constexpr const char* kNames[] = {"Custom", "Low", "Medium", "High", "Ultra",
                                             "Ultra Super", "Ultra Plus", "Ultra Mega"};
    const auto name = [](GraphicsPreset p) {
        const int i = static_cast<int>(p);
        return (i >= 0 && i < static_cast<int>(std::size(kNames))) ? kNames[i] : "?";
    };
    const GraphicsPreset now = matchingGraphicsPreset();
    std::string label = name(now);
    if (now != currentGraphicsPreset && currentGraphicsPreset != GraphicsPreset::CUSTOM) {
        label += std::string(" (from ") + name(currentGraphicsPreset) + ")";
    }
    services_.renderer->setGraphicsPresetLabel(std::move(label));
}

std::string SettingsPanel::getSettingsPath() {
    return core::getConfigRoot() + "/settings.cfg";
}


namespace {

/// Which field a setting key names.
///
/// settingValue and setSettingValue used to spell this out separately - one
/// chain of branches reading the fields, another writing them, and nothing at
/// all to say when the two stopped agreeing about which key meant which field.
/// Adding a setting meant remembering both. This is the fact once; both
/// directions read it.
///
/// Exactly one of the three pointers is set.
///
/// There was a `fraction` flag here for the two settings that crossed the
/// bridge as 0-1 while their field held 0-100. Both are schema rows now and
/// travel in the units their slider declares; the cvar keeps its own through
/// the scale in kClientCVars, which is the one place that conversion lives.
struct FieldBinding {
    const char* key;
    bool  SettingsPanel::* asBool  = nullptr;
    int   SettingsPanel::* asInt   = nullptr;
    float SettingsPanel::* asFloat = nullptr;
};

constexpr FieldBinding kFieldBindings[] = {
    // Bound to a Blizzard control as well, through kClientCVars. These are the
    // six the game's own Video, Sound and Interface panels drive, so they are
    // not in the schema - but they still have to be readable and writable,
    // because that is how those panels reach them.
    {.key = "viewdistance",   .asFloat = &SettingsPanel::pendingViewDistance},
    {.key = "fogskyblend",    .asFloat = &SettingsPanel::pendingFogSkyBlend},
    {.key = "fogstrength",    .asFloat = &SettingsPanel::pendingFogStrength},
    {.key = "lightshafts",    .asInt   = &SettingsPanel::pendingVolumetricFog},
    {.key = "volumetriclight", .asInt  = &SettingsPanel::pendingVolumetricLight},
    {.key = "vllamprays",     .asInt   = &SettingsPanel::pendingVlLampRays},
    {.key = "raytracedlighting", .asInt = &SettingsPanel::pendingRtLighting},
    {.key = "rttracescale", .asInt = &SettingsPanel::pendingRtTraceScale},
    {.key = "rtsoftlamps", .asBool = &SettingsPanel::pendingRtSoftLamps},
    {.key = "rtrealisticfalloff", .asBool = &SettingsPanel::pendingRtRealisticFalloff},
    {.key = "rtpointselfshadow", .asBool = &SettingsPanel::pendingRtPointSelfShadow},
    {.key = "rtunitselfshadow", .asBool = &SettingsPanel::pendingRtUnitSelfShadow},
    {.key = "rtminbrightness", .asInt = &SettingsPanel::pendingRtMinBrightness},
    {.key = "rtlightreach", .asInt = &SettingsPanel::pendingRtLightReach},
    {.key = "rtwater", .asBool = &SettingsPanel::pendingRtWater},
    {.key = "rtswimwaves", .asBool = &SettingsPanel::pendingRtSwimWaves},
    {.key = "interactivewater", .asBool = &SettingsPanel::pendingInteractiveWater},
    {.key = "rtroomsun", .asBool = &SettingsPanel::pendingRtRoomSun},
    {.key = "rtwaveamp", .asInt = &SettingsPanel::pendingRtWaveAmp},
    {.key = "rtwavefreq", .asInt = &SettingsPanel::pendingRtWaveFreq},
    {.key = "physwaves", .asBool = &SettingsPanel::pendingPhysWaves},
    {.key = "physwind", .asInt = &SettingsPanel::pendingPhysWind},
    {.key = "watertess", .asBool = &SettingsPanel::pendingWaterTess},
    {.key = "watertessdensity", .asInt = &SettingsPanel::pendingWaterTessDensity},
    {.key = "shorewaves", .asBool = &SettingsPanel::pendingShoreWaves},
    {.key = "ridewaves", .asBool = &SettingsPanel::pendingRideWaves},
    {.key = "weatherwaves", .asInt = &SettingsPanel::pendingWeatherWaves},
    {.key = "rtnormalkeep", .asInt = &SettingsPanel::pendingRtNormalKeep},
    {.key = "rtnormalface", .asInt = &SettingsPanel::pendingRtNormalFace},
    {.key = "rteyebrighten", .asInt = &SettingsPanel::pendingRtEyeBrighten},
    {.key = "rteyeseconds", .asFloat = &SettingsPanel::pendingRtEyeSeconds},
    {.key = "rteyesensitivity", .asInt = &SettingsPanel::pendingRtEyeSensitivity},
    {.key = "rtsunrays", .asInt = &SettingsPanel::pendingRtSunRays},
    {.key = "rtaorays", .asInt = &SettingsPanel::pendingRtAoRays},
    {.key = "rtpointrays", .asInt = &SettingsPanel::pendingRtPointRays},
    {.key = "rtbouncerays", .asInt = &SettingsPanel::pendingRtBounceRays},
    {.key = "dbgview", .asInt = &SettingsPanel::pendingDbgView},
    {.key = "dbgsplitrt", .asBool = &SettingsPanel::pendingDbgSplitRt},
    {.key = "dbgtimeoverride", .asBool = &SettingsPanel::pendingDbgTimeOverride},
    {.key = "dbgtime", .asFloat = &SettingsPanel::pendingDbgTime},
    {.key = "dbgambient", .asInt = &SettingsPanel::pendingDbgAmbient},
    {.key = "dbgsun", .asInt = &SettingsPanel::pendingDbgSun},
    {.key = "dbgbakedlight", .asInt = &SettingsPanel::pendingDbgBakedLight},
    {.key = "dbgpointlights", .asInt = &SettingsPanel::pendingDbgPointLights},
    {.key = "dbgbounce", .asInt = &SettingsPanel::pendingDbgBounce},
    {.key = "dbgmodellightintensity", .asFloat = &SettingsPanel::pendingDbgModelLightIntensity},
    {.key = "dbgmodellightreach", .asInt = &SettingsPanel::pendingDbgModelLightReach},
    {.key = "dbgfirelightintensity", .asFloat = &SettingsPanel::pendingDbgFireLightIntensity},
    {.key = "dbgfirelightreach", .asInt = &SettingsPanel::pendingDbgFireLightReach},
    {.key = "dbglamplightintensity", .asFloat = &SettingsPanel::pendingDbgLampLightIntensity},
    {.key = "dbglamplightreach", .asInt = &SettingsPanel::pendingDbgLampLightReach},
    {.key = "dbgbuildinglightintensity", .asFloat = &SettingsPanel::pendingDbgBuildingLightIntensity},
    {.key = "dbgbuildinglightreach", .asInt = &SettingsPanel::pendingDbgBuildingLightReach},
    {.key = "dbgunitlightintensity", .asFloat = &SettingsPanel::pendingDbgUnitLightIntensity},
    {.key = "dbgunitlightreach", .asInt = &SettingsPanel::pendingDbgUnitLightReach},
    {.key = "dbgemissivelightintensity", .asFloat = &SettingsPanel::pendingDbgEmissiveLightIntensity},
    {.key = "dbgemissivelightreach", .asInt = &SettingsPanel::pendingDbgEmissiveLightReach},
    {.key = "dbgparticlelightintensity", .asFloat = &SettingsPanel::pendingDbgParticleLightIntensity},
    {.key = "dbgglowpulse", .asInt = &SettingsPanel::pendingDbgGlowPulse},
    {.key = "dbgfireflicker", .asInt = &SettingsPanel::pendingDbgFireFlicker},
    {.key = "dbgmodelflicker", .asInt = &SettingsPanel::pendingDbgModelFlicker},
    {.key = "dbgglowanim", .asInt = &SettingsPanel::pendingDbgGlowAnim},
    {.key = "dbgparticlelightreach", .asInt = &SettingsPanel::pendingDbgParticleLightReach},
    {.key = "dbginteriorbase", .asInt = &SettingsPanel::pendingDbgInteriorBase},
    {.key = "dbginteriorfullat", .asInt = &SettingsPanel::pendingDbgInteriorFullAt},
    {.key = "dbgmaxlight", .asInt = &SettingsPanel::pendingDbgMaxLight},
    {.key = "dbglightcountlimit", .asInt = &SettingsPanel::pendingDbgLightCountLimit},
    {.key = "rtparticlelights", .asInt = &SettingsPanel::pendingRtParticleLights},
    {.key = "dbgvlsun", .asInt = &SettingsPanel::pendingDbgVlSun},
    {.key = "dbgvlmoon", .asInt = &SettingsPanel::pendingDbgVlMoon},
    {.key = "dbgvllights", .asInt = &SettingsPanel::pendingDbgVlLights},
    {.key = "dbgvlhistory", .asInt = &SettingsPanel::pendingDbgVlHistory},
    {.key = "dbgshadowdarkness", .asInt = &SettingsPanel::pendingDbgShadowDarkness},
    {.key = "dbgtracedsunshadow", .asInt = &SettingsPanel::pendingDbgTracedSunShadow},
    {.key = "dbgmapsunshadow", .asInt = &SettingsPanel::pendingDbgMapSunShadow},
    {.key = "dbgpointshadow", .asInt = &SettingsPanel::pendingDbgPointShadow},
    {.key = "dbgbakedlampshadow", .asInt = &SettingsPanel::pendingDbgBakedLampShadow},
    {.key = "dbgocclusion", .asInt = &SettingsPanel::pendingDbgOcclusion},
    {.key = "dbgterrainshadow", .asInt = &SettingsPanel::pendingDbgTerrainShadow},
    {.key = "dbgblobshadow", .asInt = &SettingsPanel::pendingDbgBlobShadow},
    {.key = "mistdensity",    .asFloat = &SettingsPanel::pendingVolumetricDensity},
    {.key = "mousespeed",     .asFloat = &SettingsPanel::pendingMouseSensitivity},
    {.key = "minimapclock",   .asBool  = &SettingsPanel::pendingShowMinimapClock},
    {.key = "friendlyplates", .asBool  = &SettingsPanel::showFriendlyNameplates_},
    {.key = "enemyplates",    .asBool  = &SettingsPanel::showEnemyNameplates_},
    {.key = "grassenabled",   .asBool  = &SettingsPanel::pendingGrassEnabled},
    {.key = "grassdensity",   .asInt   = &SettingsPanel::pendingGrassDensity},
    {.key = "grassheight",    .asInt   = &SettingsPanel::pendingGrassHeight},
    {.key = "grassdistance",  .asInt   = &SettingsPanel::pendingGrassDistance},
    // Not a fraction any more. These two crossed the bridge as 0-1.5 and 0-1
    // while their fields held 0-150 and 0-100, which was invisible while the
    // only control for them was drawn here from the field. They are schema
    // rows now, and a schema row is read and written through the bridge - so
    // a slider declared 0-150 was showing 0.7 and writing a value the field
    // then multiplied by a hundred and clamped. The cvar keeps its own units
    // through the scale in kClientCVars, which is where that conversion
    // belongs: one place, named, rather than two that have to agree.
    {.key = "groundclutter",  .asInt   = &SettingsPanel::pendingGroundClutterDensity},
    {.key = "groundclutterdistance", .asInt = &SettingsPanel::pendingGroundClutterDistance},
    {.key = "particledensity",   .asInt = &SettingsPanel::pendingParticleDensity},
    {.key = "weatherdetail",     .asInt = &SettingsPanel::pendingWeatherDetail},
    {.key = "environmentdetail", .asInt = &SettingsPanel::pendingEnvironmentDetail},
    {.key = "texturefiltering",  .asInt = &SettingsPanel::pendingTextureFiltering},
    {.key = "texturemagnification", .asInt = &SettingsPanel::pendingTextureMagnification},
    {.key = "effectsvolume",  .asInt   = &SettingsPanel::pendingEffectsVolume},
    {.key = "mastervolume",  .asInt  = &SettingsPanel::pendingMasterVolume},
    {.key = "mutesound",     .asBool = &SettingsPanel::soundMuted_},
    {.key = "soundinbackground",  .asBool = &SettingsPanel::pendingSoundInBackground},
    {.key = "enablemusic",        .asBool = &SettingsPanel::pendingEnableMusic},
    {.key = "loopmusic",          .asBool = &SettingsPanel::pendingLoopMusic},
    {.key = "enableambience",     .asBool = &SettingsPanel::pendingEnableAmbience},
    {.key = "errorspeech",        .asBool = &SettingsPanel::pendingErrorSpeech},
    {.key = "enablesoundeffects", .asBool = &SettingsPanel::pendingEnableSoundEffects},

    // --- Graphics ---
    {.key = "shadows",           .asBool  = &SettingsPanel::pendingShadows},
    {.key = "shadowdistance",    .asFloat = &SettingsPanel::pendingShadowDistance},
    {.key = "shadowresolution",  .asInt   = &SettingsPanel::pendingShadowResolution},
    {.key = "shadowcascades",    .asInt   = &SettingsPanel::pendingShadowCascades},
    {.key = "specular",          .asBool  = &SettingsPanel::pendingSpecular},
    {.key = "texturecompression", .asBool = &SettingsPanel::pendingTextureCompression},
    {.key = "antialiasing",      .asInt   = &SettingsPanel::pendingAntiAliasing},
    {.key = "fxaa",              .asBool  = &SettingsPanel::pendingFXAA},
    {.key = "normalmapping",     .asBool  = &SettingsPanel::pendingNormalMapping},
    {.key = "normalmapstrength", .asFloat = &SettingsPanel::pendingNormalMapStrength},
    {.key = "lensflare",         .asFloat = &SettingsPanel::pendingLensFlare},
    {.key = "framecap",          .asInt   = &SettingsPanel::pendingFrameCap},
    {.key = "sharpstars",        .asBool  = &SettingsPanel::pendingSharpStars},
    {.key = "sunshafts",         .asBool  = &SettingsPanel::pendingSunShafts},
    {.key = "screenglow",        .asBool  = &SettingsPanel::pendingScreenGlow},

    // --- Upscaling ---
    {.key = "upscaler",      .asInt   = &SettingsPanel::pendingUpscaler},
    {.key = "fsrquality",    .asInt   = &SettingsPanel::pendingFSRQuality},
    {.key = "fsrsharpness",  .asFloat = &SettingsPanel::pendingFSRSharpness},
    {.key = "framegen",      .asBool  = &SettingsPanel::pendingAMDFramegen},

    // --- Display ---
    {.key = "fullscreen", .asBool = &SettingsPanel::pendingFullscreen},
    {.key = "vsync",      .asBool = &SettingsPanel::pendingVsync},
    {.key = "mapwindow",  .asBool = &SettingsPanel::showMapWindow_},
    {.key = "brightness", .asInt  = &SettingsPanel::pendingBrightness},

    // --- Camera ---
    {.key = "fov",             .asFloat = &SettingsPanel::pendingFov},
    {.key = "camerashake",     .asFloat = &SettingsPanel::pendingCameraShake},
    {.key = "cameramaxdistance", .asInt = &SettingsPanel::pendingCameraMaxDistance},
    {.key = "pivotheight",     .asFloat = &SettingsPanel::pendingPivotHeight},
    {.key = "idleorbit",       .asBool  = &SettingsPanel::pendingIdleCameraOrbit},
    {.key = "invertmouse",     .asBool  = &SettingsPanel::pendingInvertMouse},
    {.key = "invertyaw",       .asBool  = &SettingsPanel::pendingInvertYaw},
    {.key = "gamepad",          .asBool  = &SettingsPanel::pendingGamepadEnabled},
    {.key = "gamepadlookspeed", .asFloat = &SettingsPanel::pendingGamepadLookSpeed},
    {.key = "gamepadinvertlook", .asBool = &SettingsPanel::pendingGamepadInvertLook},
    {.key = "gamepaddeadzone",  .asFloat = &SettingsPanel::pendingGamepadDeadzone},

    // --- Interface ---
    {.key = "uiopacity",     .asInt   = &SettingsPanel::pendingUiOpacity},
    {.key = "windowuiscale", .asFloat = &SettingsPanel::pendingWindowUiScale},
    {.key = "scrollspeed",   .asFloat = &SettingsPanel::pendingScrollSpeed},
    {.key = "latencymeter",  .asBool  = &SettingsPanel::pendingShowLatencyMeter},
    {.key = "showfps",       .asBool  = &SettingsPanel::pendingShowFps},
    {.key = "animatedportraits", .asBool = &SettingsPanel::pendingAnimatedPortraits},
    {.key = "checkforupdates",   .asBool  = &SettingsPanel::pendingCheckForUpdates},
    {.key = "streamcachelimit",  .asInt   = &SettingsPanel::pendingStreamCacheLimit},
    {.key = "streamcacheclear",  .asBool  = &SettingsPanel::pendingStreamCacheClear},
    {.key = "micromenu",     .asBool  = &SettingsPanel::pendingShowMicroMenu},
    {.key = "chatboxvisible", .asBool = &SettingsPanel::pendingChatBoxVisible},
    {.key = "bagscale",      .asFloat = &SettingsPanel::pendingBagScale},
    {.key = "separatebags",  .asBool  = &SettingsPanel::pendingSeparateBags},
    {.key = "showkeyring",   .asBool  = &SettingsPanel::pendingShowKeyring},

    // --- Minimap ---
    {.key = "minimapsquare",  .asBool = &SettingsPanel::pendingMinimapSquare},
    {.key = "minimapnpcdots", .asBool = &SettingsPanel::pendingMinimapNpcDots},
    {.key = "minimapcoords",  .asBool = &SettingsPanel::pendingShowMinimapCoordinates},
    {.key = "minimaprotate",  .asBool  = &SettingsPanel::pendingMinimapRotate},

    // --- Action bars ---
    {.key = "actionbarscale",  .asFloat = &SettingsPanel::pendingActionBarScale},
    {.key = "buffbarscale",    .asFloat = &SettingsPanel::pendingBuffBarScale},
    {.key = "showbar2",        .asBool  = &SettingsPanel::pendingShowActionBar2},
    {.key = "bar2offsetx",     .asFloat = &SettingsPanel::pendingActionBar2OffsetX},
    {.key = "bar2offsety",     .asFloat = &SettingsPanel::pendingActionBar2OffsetY},
    {.key = "showrightbar",    .asBool  = &SettingsPanel::pendingShowRightBar},
    {.key = "rightbaroffsety", .asFloat = &SettingsPanel::pendingRightBarOffsetY},
    {.key = "showleftbar",     .asBool  = &SettingsPanel::pendingShowLeftBar},
    {.key = "leftbaroffsety",  .asFloat = &SettingsPanel::pendingLeftBarOffsetY},

    // --- Combat and HUD ---
    {.key = "damageflash",        .asBool  = &SettingsPanel::damageFlashEnabled_},
    {.key = "lowhealthvignette",  .asBool  = &SettingsPanel::lowHealthVignetteEnabled_},

    // --- Sound ---
    {.key = "musicvolume",     .asInt  = &SettingsPanel::pendingMusicVolume},
    {.key = "ambientvolume",   .asInt  = &SettingsPanel::pendingAmbientVolume},
    {.key = "uivolume",        .asInt  = &SettingsPanel::pendingUiVolume},
    {.key = "combatvolume",    .asInt  = &SettingsPanel::pendingCombatVolume},
    {.key = "spellvolume",     .asInt  = &SettingsPanel::pendingSpellVolume},
    {.key = "footstepvolume",  .asInt  = &SettingsPanel::pendingFootstepVolume},
    {.key = "npcvoicevolume",  .asInt  = &SettingsPanel::pendingNpcVoiceVolume},
    {.key = "characterspeech", .asBool = &SettingsPanel::pendingCharacterSpeech},

    // --- Gameplay ---
    {.key = "autoloot",     .asBool = &SettingsPanel::pendingAutoLoot},
    {.key = "autofacetarget", .asBool = &SettingsPanel::pendingAutoFaceTarget},
    {.key = "autosellgrey", .asBool = &SettingsPanel::pendingAutoSellGrey},
    {.key = "autorepair",   .asBool = &SettingsPanel::pendingAutoRepair},
    {.key = "secureabilitytoggle", .asBool = &SettingsPanel::pendingSecureAbilityToggle},
};

/// The same, for the settings that belong to the chat panel rather than to
/// this one.
///
/// A separate table because they are fields of a different struct, not because
/// they are a different kind of setting: one lookup tries both, and a caller
/// asking for a setting by name never learns which side answered.
struct ChatFieldBinding {
    const char* key;
    bool ChatSettings::* asBool;
};

constexpr ChatFieldBinding kChatFieldBindings[] = {
    {"joingeneral",      &ChatSettings::autoJoinGeneral},
    {"jointrade",        &ChatSettings::autoJoinTrade},
    {"joinlocaldefense", &ChatSettings::autoJoinLocalDefense},
    {"joinlfg",          &ChatSettings::autoJoinLFG},
    {"joinlocal",        &ChatSettings::autoJoinLocal},
    {"chatbubbles",      &ChatSettings::showBubbles},
    {"chatbubblesparty", &ChatSettings::partyBubbles},
    // Chat's appearance is deliberately absent. Timestamps, the font size, the
    // background and the fade are all fields of this struct too, and all four
    // drive the chat panel this client draws - which is not drawn at all while
    // FrameXML owns chat. The interface has its own controls for each of them,
    // and the timestamp one already reaches the value the chat frame reads.
};

const ChatFieldBinding* findChatFieldBinding(const std::string& key) {
    for (const auto& b : kChatFieldBindings) {
        if (key == b.key) return &b;
    }
    return nullptr;
}

const FieldBinding* findFieldBinding(const std::string& key) {
    for (const auto& b : kFieldBindings) {
        if (key == b.key) return &b;
    }
    return nullptr;
}

/// Whether changing this setting means the audio coordinator has to work the
/// volumes out again.
///
/// Every one of them does, including the two that are not volumes: character
/// speech switches the player voice manager on and off inside the same call,
/// and the effects slider scales five of the others.
bool isVolumeKey(const std::string& key) {
    return key == "mastervolume" || key == "mutesound" ||
           key == "effectsvolume" || key == "musicvolume" || key == "ambientvolume" ||
           key == "uivolume" || key == "combatvolume" ||
           key == "spellvolume" || key == "footstepvolume" ||
           key == "npcvoicevolume" ||
           key == "characterspeech";
}

}  // namespace

/// The Debug Graphics settings to the renderer, all together: they are one
/// struct there (Renderer::LightingTune), and percent here.
void SettingsPanel::applyLightingTune() {
    auto* renderer = services_.renderer;
    if (!renderer) return;
    auto pct = [](float v) { return v / 100.0f; };
    rendering::Renderer::LightingTune t;
    t.ambient = pct(pendingDbgAmbient);
    t.sun = pct(pendingDbgSun);
    t.bakedLight = pct(pendingDbgBakedLight);
    t.pointLights = pct(pendingDbgPointLights);
    t.bounce = pct(pendingDbgBounce);
    t.sourceIntensity[0] = pct(pendingDbgModelLightIntensity);
    t.sourceReach[0] = pct(pendingDbgModelLightReach);
    t.sourceIntensity[1] = pct(pendingDbgFireLightIntensity);
    t.sourceReach[1] = pct(pendingDbgFireLightReach);
    t.sourceIntensity[2] = pct(pendingDbgLampLightIntensity);
    t.sourceReach[2] = pct(pendingDbgLampLightReach);
    t.sourceIntensity[3] = pct(pendingDbgBuildingLightIntensity);
    t.sourceReach[3] = pct(pendingDbgBuildingLightReach);
    t.sourceIntensity[4] = pct(pendingDbgUnitLightIntensity);
    t.sourceReach[4] = pct(pendingDbgUnitLightReach);
    t.sourceIntensity[5] = pct(pendingDbgEmissiveLightIntensity);
    t.sourceReach[5] = pct(pendingDbgEmissiveLightReach);
    t.sourceIntensity[6] = pct(pendingDbgParticleLightIntensity);
    t.sourceReach[6] = pct(pendingDbgParticleLightReach);
    t.interiorBase = pct(pendingDbgInteriorBase);
    t.interiorFullAt = pct(pendingDbgInteriorFullAt);
    // The slider's top is no limit (0).
    t.maxLight = pendingDbgMaxLight >= 1000 ? 0.0f : pct(static_cast<float>(pendingDbgMaxLight));
    t.lightCountLimit = pendingDbgLightCountLimit;
    t.shadowStrength = pct(pendingDbgShadowDarkness);
    t.tracedSunShadow = pct(pendingDbgTracedSunShadow);
    t.mapSunShadow = pct(pendingDbgMapSunShadow);
    t.pointShadow = pct(pendingDbgPointShadow);
    t.bakedLampShadow = pct(pendingDbgBakedLampShadow);
    t.occlusion = pct(pendingDbgOcclusion);
    t.bakedTerrainShadow = pct(pendingDbgTerrainShadow);
    t.blobShadow = pct(pendingDbgBlobShadow);
    t.volumetricSun = pct(static_cast<float>(pendingDbgVlSun));
    t.volumetricMoon = pct(static_cast<float>(pendingDbgVlMoon));
    t.volumetricLights = pct(static_cast<float>(pendingDbgVlLights));
    t.volumetricHistoryFrames = pendingDbgVlHistory;
    renderer->setLightingTune(t);
    renderer->setRtDebugView(pendingDbgView);
    renderer->setGameTimeOverride(pendingDbgTimeOverride ? pendingDbgTime : -1.0f);
}

void SettingsPanel::applySettingSideEffects(const std::string& key) {
    // The settings window applies each value where its slider is, so a change
    // made through FrameXML or the Wowee options panel used to update the number
    // and save it and nothing else - the option looked dead until the client was
    // restarted or the same slider was touched in the other window.
    //
    // These are the same calls the sliders make, and nothing more: a setting
    // whose only effect is to be read later, like auto-repair, has no line here
    // and needs none.
    auto* renderer = services_.renderer;
    // This runs from the interface, while the world's doodads may still be
    // recording on a worker, and most of what follows changes something that
    // worker reads - the camera, the draw distance, the model renderers. The
    // getters below would wait for it anyway; this says so rather than leave
    // it to whichever of them happens to come first.
    if (renderer) renderer->syncWorldRecording();
    auto* camera = renderer ? renderer->getCamera() : nullptr;
    auto* cameraController = renderer ? renderer->getCameraController() : nullptr;
    auto* post = renderer ? renderer->getPostProcessPipeline() : nullptr;

    // The switches the game's own Sound panel used to own. Writing the setting
    // has already written the cvar behind it - see noteClientSettingChanged -
    // and this is what re-reads them. applySoundCVars is where the knowledge
    // of what each one silences lives, so it stays the only copy.
    if (key == "soundinbackground" || key == "enablemusic" || key == "loopmusic" ||
        key == "enableambience" || key == "errorspeech" || key == "enablesoundeffects") {
        if (services_.addonManager) {
            if (auto* engine = services_.addonManager->getLuaEngine()) {
                if (auto* L = engine->getState()) addons::applySoundCVarSideEffects(L);
            }
        }
        return;
    }
    if (key == "viewdistance") {
        if (renderer) {
            const float before = renderer->getFarClip();
            renderer->setViewDistance(pendingViewDistance);
            // In the world, a far clip raised past 10 yards unloads its sound.
            auto* gh = services_.gameHandler;
            if (gh && gh->getState() == game::WorldState::IN_WORLD && services_.audioCoordinator &&
                rendering::daynight::farClipRaiseShowsLoadingScreen(before, renderer->getFarClip())) {
                services_.audioCoordinator->leaveWorld();
            }
        }
    } else if (key == "shadows") {
        if (renderer) renderer->setShadowsEnabled(pendingShadows);
    } else if (key == "shadowdistance") {
        if (renderer) renderer->setShadowDistance(pendingShadowDistance);
    } else if (key == "texturemagnification") {
        if (renderer) renderer->setTextureMagnification(pendingTextureMagnification);
    } else if (key == "shadowresolution") {
        // Asked for here and built at the start of the next frame, where the
        // renderer can wait for the device before letting the old maps go.
        if (renderer) renderer->setShadowResolutionScale(pendingShadowResolution);
    } else if (key == "shadowcascades") {
        // The same way: the atlas is rebuilt for the new count next frame.
        if (renderer) renderer->setShadowCascadeCount(pendingShadowCascades + 1);
    } else if (key == "specular") {
        if (renderer) renderer->setClientSpecular(pendingSpecular);
    } else if (key == "groundclutter") {
        if (renderer) renderer->setGroundClutterDensity(static_cast<float>(pendingGroundClutterDensity) / 100.0f);
    } else if (key == "groundclutterdistance") {
        // The five below reach the same code the game's own Effects panel
        // reached through LuaServices. They are settings rather than cvars
        // now; kClientCVars keeps the cvar pointing at the same value.
        if (renderer) renderer->setGroundClutterDistance(static_cast<float>(pendingGroundClutterDistance));
    } else if (key == "particledensity") {
        if (renderer) {
            if (auto* m2 = renderer->getM2Renderer())
                m2->setParticleDensity(static_cast<float>(pendingParticleDensity) / 100.0f);
        }
    } else if (key == "weatherdetail") {
        // The client's weatherDensity, 0-3: a tenth, a third, two thirds or all
        // of the weather.
        if (renderer) {
            if (auto* w = renderer->getWeather()) w->setDensityLevel(pendingWeatherDetail);
        }
    } else if (key == "environmentdetail") {
        if (renderer) {
            if (auto* m2 = renderer->getM2Renderer())
                m2->setEnvironmentDetail(static_cast<float>(pendingEnvironmentDetail) / 100.0f);
        }
    } else if (key == "texturecompression") {
        if (renderer) renderer->setTextureCompression(pendingTextureCompression);
    } else if (key == "texturefiltering") {
        // Levels rather than a sample count, each step doubling: 0 is off
        // and 4 is the 16x every desktop card stops at.
        if (services_.window) {
            if (auto* ctx = services_.window->getVkContext()) {
                const int level = std::clamp(pendingTextureFiltering, 0, 4);
                ctx->setAnisotropyLimit(static_cast<float>(std::min(1 << level, 16)));
            }
        }
    } else if (key == "framecap") {
        if (services_.window) {
            const int fps = frameCapFpsForChoice(pendingFrameCap);
            services_.window->setFrameCap(fps);
            // Under the client's name too: its options write this limit into
            // the maxFPS cvar next to a background one, and the frame's wait is
            // worked out from both.
            addons::setStoredCVar("maxFPS", std::to_string(fps));
        }
    } else if (key == "lensflare") {
        if (renderer) {
            if (auto* lf = renderer->getLensFlare()) lf->setIntensity(pendingLensFlare);
        }
    } else if (key == "fov") {
        if (camera) camera->setFov(pendingFov);
    } else if (key == "camerashake") {
        if (cameraController) cameraController->setShakeScale(pendingCameraShake);
    } else if (key == "mousespeed") {
        if (cameraController) cameraController->setMouseLook(pendingMouseSensitivity);
    } else if (key == "cameramaxdistance") {
        if (cameraController) {
            cameraController->setMaxDistanceFactor(cameraDistanceFactor(pendingCameraMaxDistance));
        }
    } else if (key == "pivotheight") {
        if (cameraController) cameraController->setPivotHeight(pendingPivotHeight);
    } else if (key == "idleorbit") {
        if (cameraController) cameraController->setIdleOrbitEnabled(pendingIdleCameraOrbit);
    } else if (key == "uiopacity") {
        uiOpacity_ = static_cast<float>(pendingUiOpacity) / 100.0f;
    } else if (key == "minimaprotate") {
        minimapRotate_ = pendingMinimapRotate;
        if (renderer) {
            if (auto* mm = renderer->getMinimap()) mm->setRotateWithCamera(pendingMinimapRotate);
        }
    } else if (key == "minimapsquare") {
        minimapSquare_ = pendingMinimapSquare;
        if (renderer) {
            if (auto* mm = renderer->getMinimap()) mm->setSquareShape(pendingMinimapSquare);
        }
    } else if (key == "invertmouse") {
        if (cameraController) cameraController->setInvertMouse(pendingInvertMouse);
    } else if (key == "invertyaw") {
        if (cameraController) cameraController->setInvertYaw(pendingInvertYaw);
    } else if (key == "gamepad") {
        ui::gamepadControls().setEnabled(pendingGamepadEnabled);
    } else if (key == "gamepadlookspeed") {
        ui::gamepadControls().setLookDegreesPerSecond(pendingGamepadLookSpeed);
    } else if (key == "gamepadinvertlook") {
        ui::gamepadControls().setInvertLook(pendingGamepadInvertLook);
    } else if (key == "gamepaddeadzone") {
        core::gamepad().setStickDeadzone(pendingGamepadDeadzone);
    } else if (key == "graphicspreset") {
        applyGraphicsPreset(pendingGraphicsPreset);
    } else if (key == "antialiasing") {
        if (renderer) {
            // Clamped here as well as inside the renderer, so the control ends
            // up showing what is actually in force.
            //
            // Apple silicon stops at 4x. Choosing 8x was clamped silently and,
            // when 4x was already running, changed nothing at all - so the
            // dropdown sat on a mode the client was not using and reads as a
            // setting that does nothing. The same is true of any device whose
            // ceiling is below the four this offers.
            const VkSampleCountFlagBits want = msaaSamplesForChoice(pendingAntiAliasing);
            VkSampleCountFlagBits allowed = want;
            if (auto* ctx = renderer->getVkContext()) {
                allowed = std::min(want, ctx->getMaxUsableSampleCount());
            }
            if (allowed != want) {
                const int granted = msaaChoiceForSamples(allowed);
                LOG_WARNING("Anti-aliasing ", static_cast<int>(want),
                            "x is more than this GPU offers; using ",
                            static_cast<int>(allowed), "x");
                pendingAntiAliasing = granted;
            }
            renderer->setMsaaSamples(allowed);
        }
    } else if (key == "fxaa") {
        if (post) post->setFXAAEnabled(pendingFXAA);
    } else if (key == "normalmapping" || key == "normalmapstrength") {
        // Buildings only (see GameScreen's first application of these), and
        // through the renderer, which hands them to a WMO renderer made later.
        if (renderer)
            renderer->setWmoSurfaceDetail(pendingNormalMapping, pendingNormalMapStrength);
    } else if (key == "sharpstars") {
        if (renderer) renderer->setSharpStars(pendingSharpStars);
    } else if (key == "sunshafts") {
        if (renderer) renderer->setSunShaftsEnabled(pendingSunShafts);
    } else if (key == "screenglow") {
        if (renderer) renderer->setScreenGlowEnabled(pendingScreenGlow);
    } else if (key == "upscaler") {
        if (renderer) {
            applyUpscalerAndFrameGeneration(renderer);
            // Multisampling is the player's own setting and survives the
            // upscaler either way: re-asserted here so a device that had to
            // give it up while upscaling gets it back the moment upscaling is
            // off, rather than at the next touch of that control. A no-op
            // where nothing changed.
            renderer->setMsaaSamples(msaaSamplesForChoice(pendingAntiAliasing));
        }
    } else if (key == "fsrquality") {
        // How far below the display resolution the world is drawn, in the same
        // order the schema lists the choices.
        if (post) post->setFSRQuality(fsrScaleForChoice(pendingFSRQuality));
    } else if (key == "fsrsharpness") {
        if (post) post->setFSRSharpness(pendingFSRSharpness);
    } else if (key == "fogstrength") {
        if (renderer) {
            if (auto* lighting = renderer->getLightingManager()) {
                lighting->setFogStrength(pendingFogStrength);
            }
        }
    } else if (key == "lightshafts") {
        if (renderer) renderer->setVolumetricFogQuality(pendingVolumetricFog);
    } else if (key == "volumetriclight") {
        if (renderer) renderer->setVolumetricLightQuality(pendingVolumetricLight);
    } else if (key == "vllamprays") {
        if (renderer) renderer->setVolumetricLightLampRays(pendingVlLampRays);
    } else if (key == "raytracedlighting") {
        if (renderer) renderer->setRtLightingMode(pendingRtLighting);
    } else if (key == "rttracescale") {
        // Only the value moves here; the trace follows once no mouse button
        // holds a slider (applyPendingRtTraceScale), so a drag on either
        // settings page makes its images once.
        pendingRtTraceScale = wowee::rendering::rt_trace::clampPercent(pendingRtTraceScale);
        rtTraceScaleDue_ = true;
    } else if (key == "rtsoftlamps") {
        if (renderer) renderer->setRtSoftLamps(pendingRtSoftLamps);
    } else if (key == "rtrealisticfalloff") {
        if (renderer) renderer->setRtRealisticFalloff(pendingRtRealisticFalloff);
    } else if (key == "dbgsplitrt") {
        if (renderer) renderer->setRtSplitView(pendingDbgSplitRt);
    } else if (key == "rtpointselfshadow") {
        if (renderer) renderer->setRtPointSelfShadow(pendingRtPointSelfShadow);
    } else if (key == "rtunitselfshadow") {
        if (renderer) renderer->setRtUnitSelfShadow(pendingRtUnitSelfShadow);
    } else if (key == "dbgglowpulse" || key == "dbgfireflicker" || key == "dbgmodelflicker" || key == "dbgglowanim") {
        if (renderer) {
            renderer->setRtPulseStrengths(pendingDbgGlowPulse, pendingDbgFireFlicker, pendingDbgModelFlicker,
                                          pendingDbgGlowAnim);
        }
    } else if (key == "rtparticlelights") {
        if (renderer) renderer->setRtParticleLights(pendingRtParticleLights);
    } else if (key == "rtminbrightness") {
        if (renderer) renderer->setRtMinBrightness(pendingRtMinBrightness);
    } else if (key == "rtlightreach") {
        if (renderer) renderer->setRtLightReach(pendingRtLightReach);
    } else if (key == "rtwater") {
        if (renderer) renderer->setRtWater(pendingRtWater);
    } else if (key == "interactivewater") {
        if (renderer) renderer->setInteractiveWater(pendingInteractiveWater);
    } else if (key == "rtswimwaves") {
        if (renderer) renderer->setRtSwimWaves(pendingRtSwimWaves);
    } else if (key == "rtroomsun") {
        if (renderer) renderer->setRtRoomSun(pendingRtRoomSun);
    } else if (key == "rtwaveamp" || key == "rtwavefreq") {
        if (renderer) renderer->setRtWaterWaves(pendingRtWaveAmp / 100.0f, pendingRtWaveFreq / 100.0f);
    } else if (key == "physwaves" || key == "physwind") {
        if (renderer) renderer->setPhysicsWaves(pendingPhysWaves, static_cast<float>(pendingPhysWind));
    } else if (key == "weatherwaves") {
        if (renderer) renderer->setWeatherWaveStrength(pendingWeatherWaves / 100.0f);
    } else if (key == "watertess") {
        if (renderer) renderer->setWaterTessellation(pendingWaterTess);
    } else if (key == "watertessdensity") {
        if (renderer) renderer->setWaterTessDensity(rendering::water_tess::densityFromPercent(pendingWaterTessDensity));
    } else if (key == "shorewaves") {
        if (renderer) renderer->setShoreWaves(pendingShoreWaves);
    } else if (key == "ridewaves") {
        if (renderer) renderer->setRideWaves(pendingRideWaves);
    } else if (key == "rtnormalkeep" || key == "rtnormalface") {
        // Held apart at use (normalBlendCosines): a face angle under the
        // keep angle is taken as the keep angle.
        if (renderer) renderer->setRtNormalBlend(pendingRtNormalKeep, pendingRtNormalFace);
    } else if (key == "rteyebrighten" || key == "rteyeseconds" || key == "rteyesensitivity") {
        if (renderer) renderer->setEyeAdaptation(pendingRtEyeBrighten, pendingRtEyeSeconds, pendingRtEyeSensitivity);
    } else if (key == "rtsunrays" || key == "rtaorays" || key == "rtpointrays" || key == "rtbouncerays") {
        if (renderer) {
            rendering::RtRaysPerPixel rays;
            rays.sun = pendingRtSunRays;
            rays.occlusion = pendingRtAoRays;
            rays.pointLights = pendingRtPointRays;
            rays.bounce = pendingRtBounceRays;
            renderer->setRtRaysPerPixel(rays);
        }
    } else if (key == "dbgview" ||
               key == "dbgtimeoverride" ||
               key == "dbgtime" ||
               key == "dbgambient" ||
               key == "dbgsun" ||
               key == "dbgbakedlight" ||
               key == "dbgpointlights" ||
               key == "dbgbounce" ||
               key == "dbgmodellightintensity" ||
               key == "dbgmodellightreach" ||
               key == "dbgfirelightintensity" ||
               key == "dbgfirelightreach" ||
               key == "dbglamplightintensity" ||
               key == "dbglamplightreach" ||
               key == "dbgbuildinglightintensity" ||
               key == "dbgbuildinglightreach" ||
               key == "dbgunitlightintensity" ||
               key == "dbgunitlightreach" ||
               key == "dbgemissivelightintensity" ||
               key == "dbgemissivelightreach" ||
               key == "dbgparticlelightintensity" ||
               key == "dbgparticlelightreach" ||
               key == "dbginteriorbase" ||
               key == "dbginteriorfullat" ||
               key == "dbgmaxlight" ||
               key == "dbglightcountlimit" ||
               key == "dbgshadowdarkness" ||
               key == "dbgtracedsunshadow" ||
               key == "dbgmapsunshadow" ||
               key == "dbgpointshadow" ||
               key == "dbgbakedlampshadow" ||
               key == "dbgocclusion" ||
               key == "dbgterrainshadow" ||
               key == "dbgblobshadow" ||
               key == "dbgvlsun" ||
               key == "dbgvlmoon" ||
               key == "dbgvllights" ||
               key == "dbgvlhistory") {
        applyLightingTune();
    } else if (key == "mistdensity") {
        if (renderer) renderer->setVolumetricFogDensity(pendingVolumetricDensity);
    } else if (key == "fogskyblend") {
        if (renderer) {
            if (auto* lighting = renderer->getLightingManager()) {
                lighting->setFogSkyBlend(pendingFogSkyBlend);
            }
        }
    } else if (key == "framegen") {
        if (renderer) applyUpscalerAndFrameGeneration(renderer);
    } else if (key == "brightness") {
        // 50 is neutral, so the field is twice the multiplier the pipeline wants.
        if (post) post->setBrightness(static_cast<float>(pendingBrightness) / 50.0f);
    } else if (key == "fullscreen") {
        if (services_.window) {
            services_.window->setFullscreen(pendingFullscreen);
            if (pendingFullscreen) {
                services_.window->applyResolution(pendingResolutionWidth,
                                                  pendingResolutionHeight);
            }
        }
    } else if (key == "vsync") {
        if (services_.window) services_.window->setVsync(pendingVsync);
    } else if (key == "windowuiscale") {
        applyWindowUiScale();
    } else if (key == "minimapnpcdots") {
        minimapNpcDots_ = pendingMinimapNpcDots;
    } else if (key == "minimapclock") {
        showMinimapClock_ = pendingShowMinimapClock;
    } else if (key == "minimapcoords") {
        showMinimapCoordinates_ = pendingShowMinimapCoordinates;
    } else if (key == "latencymeter") {
        showLatencyMeter_ = pendingShowLatencyMeter;
    } else if (key == "showfps") {
        showFps_ = pendingShowFps;
    } else if (key == "animatedportraits") {
        // Read by the portraits every frame (Application, "addonWidgets/portrait").
        animatedPortraits_ = pendingAnimatedPortraits;
    } else if (key == "grassenabled" || key == "grassdensity" || key == "grassheight" ||
               key == "grassdistance") {
        // Grass belonged in its own branch all along. These calls were sitting
        // inside the soundtrack's, so changing the soundtrack applied the grass
        // settings and changing a grass setting did nothing at all - the key
        // matched no branch and fell out of the bottom.
        if (renderer) {
            renderer->setGrassEnabled(pendingGrassEnabled);
            renderer->setGrassScales(static_cast<float>(pendingGrassDensity) / 100.0f,
                                     static_cast<float>(pendingGrassHeight) / 100.0f);
            renderer->setGrassDistance(static_cast<float>(pendingGrassDistance));
        }
    } else if (key == "chatboxvisible") {
        // Applied by deactivating every box that is not being typed in - see
        // kChatBoxVisibilityLua, which is where the script lives so that
        // something parses it before a player does.
        // In the world only: before it (the settings window over the
        // character list) there are no chat boxes, and the interface's
        // own start reads the setting.
        if (services_.gameHandler && services_.gameHandler->getState() == game::WorldState::IN_WORLD) {
            services_.gameHandler->runInterfaceCommand(
                wowee::addons::kChatBoxVisibilityLua);
        }
    } else if (isVolumeKey(key)) {
        // Every volume goes through one call, because each of them is a balance
        // against the others and the coordinator works them all out together.
        applyAudioVolumes(services_.audioCoordinator);
    }

    // And say so, for the settings whose effect is not this client's to apply.
    //
    // Interface > Bags is three of them: the bag window they describe is drawn
    // by the bundled all-bags addon now, which reads them through
    // WoweeGetSetting. Reading is not enough on its own - a checkbox has to
    // work when it is clicked, not at the next reload - and an addon has no way
    // to notice a value it is not told about. So every applied setting names
    // itself here, and anything that cares registers for it.
    if (services_.addonManager) {
        services_.addonManager->fireEvent("WOWEE_SETTING_CHANGED", {key});
    }
}


std::string SettingsPanel::settingValue(const std::string& key) const {
    // The graphics preset is an enum class rather than one of the three field
    // types, and it is the only setting whose value is derived: touching any of
    // the settings it covers moves it to Custom, so what it reads is whatever
    // the others currently amount to.
    if (key == "graphicspreset") {
        return settingNumberText(static_cast<int>(pendingGraphicsPreset));
    }
    if (const SettingDesc* d = graphicsCVarRow(key)) return graphicsCVarValue(*d);
    if (const ChatFieldBinding* c = findChatFieldBinding(key)) {
        if (!chatSettings_) return {};
        return chatSettings_->*(c->asBool) ? "1" : "0";
    }
    const FieldBinding* b = findFieldBinding(key);
    if (!b) return {};
    if (b->asBool)  return this->*(b->asBool) ? "1" : "0";
    if (b->asInt) {
        const int v = this->*(b->asInt);
        return settingNumberText(static_cast<double>(v));
    }
    const float v = this->*(b->asFloat);
    return settingNumberText(v);
}

namespace {

/// A value held to the range its schema row declares.
///
/// The sliders are built from that range and the config loader clamps to it, so
/// the one way past it was the one nothing bounded: setSettingValue, which is
/// what FrameXML's panels and any addon calling WoweeSetSetting go through. It
/// took whatever it was handed - a field of view of 500, a nameplate scale of
/// -40, an interface opacity of 1000 - stored it, showed it on the control and
/// wrote it to the config, where the loader clamped it on the way back in next
/// time. The consumers that clamp for themselves, like the multisampling table,
/// were what kept it from being worse than wrong.
///
/// Keys with no schema row are returned untouched.
const SettingDesc* schemaRowFor(const std::string& key) {
    std::size_t count = 0;
    const SettingDesc* schema = clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (key == schema[i].key) return &schema[i];
    }
    return nullptr;
}

double clampedToSchema(const std::string& key, double value) {
    const SettingDesc* row = schemaRowFor(key);
    if (!row || row->kind == SettingKind::Bool) return value;
    if (settingHeldToStep(key)) return settingOnStep(*row, value);
    return std::clamp(value, static_cast<double>(row->minValue), static_cast<double>(row->maxValue));
}

}  // namespace

std::string SettingsPanel::choiceUnavailableReason(const std::string& key, int choice) const {
    if (key != "upscaler") return {};
    if (choice == kUpscalerXess) {
        // Ready only where the device was created with everything it asked
        // for and nothing has ruled it out since (XessRuntime).
        const rendering::VkContext* ctx = rendering::VkContext::globalInstance();
        const std::string& ruledOut = rendering::XessRuntime::get().unavailableReason();
        if (ctx && ctx->isXessDeviceReady() && ruledOut.empty()) return {};
        const std::string why = !ruledOut.empty() ? ruledOut
                              : ctx ? std::string("the GPU did not take it")
                                    : std::string("no Vulkan device yet");
        return (g_settingsGerman ? "XeSS nicht verfügbar: " : "XeSS unavailable: ") + why;
    }
    return {};
}

void SettingsPanel::applyUpscalerAndFrameGeneration(rendering::Renderer* renderer, bool temporalNow) {
    auto* post = renderer ? renderer->getPostProcessPipeline() : nullptr;
    if (!post) return;
    using Upscaler = rendering::PostProcessPipeline::TemporalUpscaler;
    const bool runnable = choiceUnavailableReason("upscaler", pendingUpscaler).empty();
    const bool fsr = runnable && pendingUpscaler == kUpscalerFsr;
    const bool xess = runnable && pendingUpscaler == kUpscalerXess;
    const bool frameGeneration = pendingAMDFramegen && renderer->frameGenerationUnavailableReason().empty();
    // FSR 3.1 or XeSS run on the same temporal path's targets, so the
    // upscaler is picked first and that path turned on for either - or for
    // frame generation alone, without one.
    post->setTemporalUpscaler(xess ? Upscaler::Xess : fsr ? Upscaler::Fsr3 : frameGeneration ? Upscaler::None
                                                                                             : Upscaler::Fsr3);
    renderer->setTemporalUpscalingEnabled(temporalNow && (fsr || xess || frameGeneration));
    renderer->setFrameGenerationEnabled(temporalNow && frameGeneration);
}

bool SettingsPanel::setSettingValue(const std::string& key, const std::string& value) {
    const double v = std::atof(value.c_str());
    const bool on = settingIsOn(value);

    if (key == "graphicspreset") {
        const int idx = std::clamp(static_cast<int>(v + 0.5), 0, kGraphicsPresetCount);
        pendingGraphicsPreset = static_cast<GraphicsPreset>(idx);
        applySettingSideEffects(key);
        return true;
    }
    if (const SettingDesc* d = graphicsCVarRow(key)) {
        setGraphicsCVarValue(*d, clampedToSchema(key, v), services_.addonManager);
        return true;
    }
    if (const ChatFieldBinding* c = findChatFieldBinding(key)) {
        if (!chatSettings_) return false;
        chatSettings_->*(c->asBool) = on;
        // The store too, as below: the speech-bubble rows are bound to the
        // CVars the Social page's boxes wrote, and returned early past the
        // write-back until the control check said a change here was undone
        // at the next start.
        addons::noteClientSettingChanged(key, settingValue(key));
        return true;
    }
    const FieldBinding* b = findFieldBinding(key);
    if (!b) return false;
    // Every control that sets these comes through here; loading the file does
    // not. Neither has a CVar, so the start-up replay does not either.
    // A choice this device cannot run is refused, as its greyed entry is.
    if (const SettingDesc* row = schemaRowFor(key); row && row->kind == SettingKind::Enum) {
        const std::string why = choiceUnavailableReason(key, static_cast<int>(v + 0.5));
        if (!why.empty()) {
            LOG_WARNING("Setting '", key, "' = ", value, " refused: ", why);
            return false;
        }
    }
    if (key == "upscaler" || key == "fsrquality") upscalingChosen_ = true;
    if (b->asBool) {
        this->*(b->asBool) = on;
    } else if (b->asInt) {
        this->*(b->asInt) = static_cast<int>(clampedToSchema(key, v) + 0.5);
    } else {
        this->*(b->asFloat) = static_cast<float>(clampedToSchema(key, v));
    }
    applySettingSideEffects(key);
    // And the CVar store, for the settings a Blizzard control also drives. It
    // is applied over the settings file at start-up, so without this a change
    // made here was undone at the next start by a CVar nobody had touched.
    addons::noteClientSettingChanged(key, settingValue(key));
    // Anything a preset covers, changed by hand, means these settings are no
    // longer that preset. applyGraphicsPreset does not come through here - it
    // assigns the fields itself - so there is nothing for this to fight with.
    if (isGraphicsPresetKey(key)) updateGraphicsPresetFromCurrentSettings();
    return true;
}

void SettingsPanel::applyAudioVolumes(audio::AudioCoordinator* ac) {
    if (!ac) return;
    // Every effect volume is its own balance; this is the one slider over them,
    // which is what Blizzard's Sound Effects control drives. With its switch
    // off a channel is silent whatever its slider says: the client refuses an
    // SFX, ambience or music play outright then. Applied here, where every
    // volume is set - at start-up as much as on a change - and not only when a
    // switch moves: this ran once as the world loaded and put every channel
    // back at its slider, so a client saved with sound effects, ambience and
    // music off played all three after a restart.
    const float fx = pendingEnableSoundEffects ? static_cast<float>(pendingEffectsVolume) / 100.0f : 0.0f;
    float masterScale = soundMuted_ ? 0.0f : static_cast<float>(pendingMasterVolume) / 100.0f;
    audio::AudioEngine::instance().setMasterVolume(masterScale);
    // And the sounds whose callers keep no volume of their own - a model's
    // events, a spell kit's, the server's - on the engine's Effects channel.
    audio::AudioEngine::instance().setEffectsVolume(fx);
    if (auto* music = ac->getMusicManager())
        music->setVolume(pendingEnableMusic ? pendingMusicVolume : 0);
    // Music off also empties the slots and stops what plays.
    ac->setMusicEnabled(pendingEnableMusic);
    if (auto* ambient = ac->getAmbientSoundManager())
        ambient->setVolumeScale(pendingEnableAmbience ? pendingAmbientVolume / 100.0f : 0.0f);
    if (auto* ui = ac->getUiSoundManager())
        ui->setVolumeScale(fx * pendingUiVolume / 100.0f);
    if (auto* combat = ac->getCombatSoundManager())
        combat->setVolumeScale(fx * pendingCombatVolume / 100.0f);
    // The spells' own balance is over what the kits already bring - a kit's
    // sound comes in with its SoundEntries volume. Not times the effects
    // volume: a kit plays on the engine's Effects channel, whose group
    // setEffectsVolume above already sets to it, and taking it twice played
    // spell sounds at its square (a quarter at half).
    if (auto* svs = services_.renderer ? services_.renderer->getSpellVisualSystem() : nullptr)
        svs->setKitSoundVolumeScale(static_cast<float>(pendingSpellVolume) / 100.0f);
    if (auto* footstep = ac->getFootstepManager())
        footstep->setVolumeScale(fx * pendingFootstepVolume / 100.0f);
    if (auto* npcVoice = ac->getNpcVoiceManager())
        npcVoice->setVolumeScale(fx * pendingNpcVoiceVolume / 100.0f);
    if (auto* playerVoice = ac->getPlayerVoiceManager()) {
        playerVoice->setEnabled(pendingCharacterSpeech);
        // And its volume, which has no slider of its own but is an effect
        // channel like the eight above. The interface's Sound Effects switch
        // zeroes this scale along with theirs; restoring only `enabled` left
        // the character silent for good once that switch had been off.
        playerVoice->setVolumeScale(fx);
    }
}


} // namespace ui
} // namespace wowee
