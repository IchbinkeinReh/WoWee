#pragma once

#include "rendering/rt_normal_blend.hpp"
#include "ui/buff_bar_layout.hpp"
#include "ui/graphics_defaults.hpp"
#include "ui/ui_services.hpp"
#include "ui/upscaler_choice.hpp"
#include <vulkan/vulkan.h>
#include <algorithm>
#include <string>
#include <vector>
#include <functional>
#include <cstdint>

namespace wowee {
namespace rendering { class Renderer; }
namespace audio { class AudioCoordinator; }
namespace ui {

class InventoryScreen;
class ChatPanel;
struct ChatSettings;


/**
 * Settings panel (extracted from GameScreen)
 *
 * Owns all settings UI rendering, settings state variables, and
 * graphics preset logic.  Save/load remains in GameScreen since
 * it serialises cross-cutting state (chat, quest tracker, etc.).
 */
/// The cameramaxdistance row counts yards; the CVar the game's own slider wrote,
/// cameraDistanceMaxFactor, counts multiples of cameraDistanceMax's default 15,
/// which is the scale on that row of kClientCVars.
inline constexpr float cameraDistanceFactor(int yards) { return static_cast<float>(yards) / 15.0f; }

class SettingsPanel {
public:
    /// Push every graphics setting loaded from the config file to the thing
    /// it affects.
    ///
    /// Loading fills the pending fields and nothing more, so without this a
    /// saved view distance or clutter density is only a number the panel
    /// shows. Call it once the renderer is wired.
    void applyLoadedSettings();

    bool showSettingsWindow = false;
    /// Which tab to jump to on the next draw, set by whoever opened the window.
    /// Cleared once honoured, so a later click on a tab is not fought over.
    std::string requestedTab_;
    bool settingsInit = false;

    // ---- Pending video / graphics settings ----
    bool pendingFullscreen = false;
    bool pendingVsync = true;
    int pendingResIndex = 0;
    int pendingResolutionWidth = 1920;
    int pendingResolutionHeight = 1080;
    bool displaySettingsLoaded_ = false;
    /// Off by default, as the client's extShadowQuality 0.
    bool pendingShadows = false;
    float pendingShadowDistance = 300.0f;
    /// The shadow map's size as a step above the quality level's: 0 as it
    /// has always been, 1 twice the side, 2 four times. See
    /// Renderer::setShadowResolutionScale.
    int pendingShadowResolution = 0;
    /// The shadow cascades setting's index, the count less one: 1 is the
    /// default two. See Renderer::setShadowCascadeCount.
    int pendingShadowCascades = 1;
    float pendingViewDistance = kDefaultViewDistance;
    /// How far the distance fog takes the sky's colour. See
    /// LightingManager::setFogSkyBlend.
    float pendingFogSkyBlend = 0.0f;
    /// How much distance fog. See LightingManager::setFogStrength.
    float pendingFogStrength = 1.0f;
    /// Volumetric fog: 0 off, 1-3 the volume's size. See VolumetricFog.
    int pendingVolumetricFog = 0;
    /// Volumetric light: 0 off, 1 low, 2 high. See VolumetricLight.
    int pendingVolumetricLight = 0;
    /// Its rays per lamp, 1-5 (Detail, "VL lamp rays"; default 1).
    int pendingVlLampRays = 1;
    /// Ray traced lighting: 0 off, 1 sun, 2 + occlusion, 3 + bounce. See RtLighting.
    int pendingRtLighting = 0;
    int pendingRtTraceScale = 50;  ///< trace resolution, percent per axis (Ray Tracing, 10-100)
    bool pendingRtSoftLamps = false;  ///< the lamps' wider wrap (Ray Tracing)
    bool pendingInteractiveWater = true;  ///< bow waves and wakes on the traced water
    bool pendingRtRealisticFalloff = false;  ///< inverse-square point lights (Ray Tracing)
    bool pendingRtUnitSelfShadow = false;   ///< a unit's own body shadows itself (Ray Tracing)
    bool pendingRtPointSelfShadow = false;  ///< point lights shadowed by their own model (Ray Tracing)
    /// The resolution back to the first-run size (Window::getFirstRunWidth),
    /// applied; part of Restore Video Defaults.
    void restoreDefaultResolution();
    int pendingRtMinBrightness = 0;   ///< the traced darkening's floor, % (rt_min_brightness.hpp)
    int pendingRtLightReach = 100;    ///< how far the traced lights are shown, % of the view (rt_light_reach.hpp)
    bool pendingRtSwimWaves = true;   ///< the swimmer's waves (swim_wave.hpp)
    bool pendingRtRoomSun = true;     ///< the sun through a door (rt_apply.glsli)
    bool pendingRtWater = true;       ///< "Ray traced water" (water_rt.glsli)
    int pendingRtWaveAmp = 100;       ///< its waves' height, % of the default
    int pendingRtWaveFreq = 100;      ///< and their frequency, %
    bool pendingPhysWaves = false;    ///< physics-based waves (wave_spectrum.hpp)
    int pendingPhysWind = 7;          ///< their wind, m/s
    bool pendingWaterTess = true;     ///< tessellated water (water_tessellation.hpp)
    int pendingWaterTessDensity = 100; ///< how finely, % (water_tess::densityFromPercent)
    bool pendingShoreWaves = true;    ///< shore surf and whitewater (shallow_water.hpp)
    bool pendingRideWaves = true;     ///< swimmers, boats and the camera ride the waves (wave_surface.hpp)
    int pendingWeatherWaves = 100;    ///< how much rain and storms roughen it, %
    int pendingRtNormalKeep = rendering::kNormalBlendKeepDefault;     ///< the normal blend's angles, degrees (rt_normal_blend.hpp)
    int pendingRtNormalFace = rendering::kNormalBlendFaceDefault;
    /// The eye adaptation (Ray Tracing; eye_adaptation::paramsFor).
    int pendingRtEyeBrighten = 30;
    float pendingRtEyeSeconds = 2.5f;
    int pendingRtEyeSensitivity = 0;
    /// Rays a pixel of each kind (Ray Tracing; rendering::RtRaysPerPixel).
    int pendingRtSunRays = 1;
    int pendingRtAoRays = 1;
    int pendingRtPointRays = 1;
    int pendingRtBounceRays = 1;
    /// Settings > Debug Graphics: the view the surfaces show instead
    /// (0-18, Renderer::setRtDebugView; 18 the volumetric light alone) and
    /// the lighting's strengths in percent (Renderer::LightingTune). The view
    /// is for the session only - never saved.
    int pendingDbgView = 0;
    int pendingDbgAmbient = 100;
    int pendingDbgSun = 100;
    int pendingDbgBakedLight = 100;
    int pendingDbgPointLights = 100;
    int pendingDbgBounce = 50;
    /// A time of day to light the world at instead of the server's, in
    /// hours, used while the switch is on (Renderer::setGameTimeOverride).
    bool pendingDbgTimeOverride = false;
    bool pendingDbgSplitRt = false;  ///< Debug Graphics: left half traced, right not
    float pendingDbgTime = 19.25f;
    /// Per kind of point light (rt_lights::Source), in percent of its own.
    float pendingDbgModelLightIntensity = 100.0f;
    int pendingDbgModelLightReach = 150;
    float pendingDbgFireLightIntensity = 100.0f;
    int pendingDbgFireLightReach = 150;
    float pendingDbgLampLightIntensity = 100.0f;
    int pendingDbgLampLightReach = 150;
    float pendingDbgBuildingLightIntensity = 30.0f;
    int pendingDbgBuildingLightReach = 100;
    float pendingDbgUnitLightIntensity = 100.0f;
    int pendingDbgUnitLightReach = 100;
    float pendingDbgEmissiveLightIntensity = 30.0f;
    int pendingDbgEmissiveLightReach = 100;
    float pendingDbgParticleLightIntensity = 110.0f;
    int pendingDbgParticleLightReach = 150;
    /// Inside, a baked colour where no lamp shines and the lamps' light at
    /// which it is whole (Renderer::LightingTune::interiorBase, interiorFullAt).
    int pendingDbgInteriorBase = 20;
    int pendingDbgInteriorFullAt = 100;
    /// The most light the traced lights add to a place, % of a full white
    /// light; 1000 no limit (Renderer::LightingTune::maxLight).
    int pendingDbgMaxLight = 100;
    /// How many point lights the trace keeps at most, 8-512
    /// (Renderer::LightingTune::lightCountLimit).
    int pendingDbgGlowPulse = 100;    ///< Debug Glow: glow pulse strength, percent
    int pendingDbgFireFlicker = 100;  ///< Debug Glow: fire flicker strength, percent
    int pendingDbgModelFlicker = 100;  ///< Debug Glow: model light flicker strength, percent
    /// Debug Glow: the volumetric light's sun, moon and lamp terms, percent
    /// (Renderer::LightingTune::volumetricSun/Moon/Lights).
    /// 200 by default (user 2026-11-27), the lamps 500 (user
    /// 2026-12-29): a file that has none opens there.
    int pendingDbgVlSun = 200;
    int pendingDbgVlMoon = 200;
    int pendingDbgVlLights = 500;
    /// Debug Glow: how many frames the volumetric light's history averages
    /// over, 1-60 (Renderer::LightingTune::volumetricHistoryFrames).
    int pendingDbgVlHistory = 20;
    int pendingDbgGlowAnim = 100;      ///< Debug Glow: glow colour animation strength, percent
    int pendingDbgLightCountLimit = 512;
    int pendingRtParticleLights = 1;  ///< lights per particle emitter (rt_particle_lights.hpp)
    int pendingDbgShadowDarkness = 70;
    int pendingDbgTracedSunShadow = 100;
    int pendingDbgMapSunShadow = 100;
    int pendingDbgPointShadow = 70;
    int pendingDbgBakedLampShadow = 100;
    int pendingDbgOcclusion = 100;
    int pendingDbgTerrainShadow = 100;
    int pendingDbgBlobShadow = 100;
    /// A multiplier on how thick that mist is. See Renderer::setVolumetricFogDensity.
    float pendingVolumetricDensity = 1.0f;
    /// The client's 'specular' option, off by default as its cvar is. Takes effect at
    /// the next start. See Renderer::setClientSpecular.
    bool pendingSpecular = false;
    bool pendingTextureCompression = false;
    int pendingBrightness = 50; // 0-100, maps to 0.0-2.0 (50 = 1.0 default)

    // ---- Pending audio settings ----
    int pendingMasterVolume = 100;
    /// The six switches the game's own Sound panel used to own. The audio
    /// code applies them from the cvar store, so each is bound to its cvar
    /// in kClientCVars and the panel asks for a re-apply after writing one.
    bool pendingSoundInBackground = false;
    bool pendingEnableMusic = true;
    bool pendingLoopMusic = false;
    bool pendingEnableAmbience = true;
    bool pendingErrorSpeech = true;
    bool pendingEnableSoundEffects = true;
    int pendingMusicVolume = 30;
    int pendingAmbientVolume = 100;
    /// One scale over every sound that is not music or ambience.
    ///
    /// WoW has a single Sound Effects slider and this client has seven - ui,
    /// combat, spell, movement, footsteps, activity, mount - plus the two voice
    /// managers. This multiplies them all, so Blizzard's slider has something to
    /// be, and the individual ones stay as the balance between them.
    int pendingEffectsVolume = 100;
    int pendingUiVolume = 100;
    int pendingCombatVolume = 100;
    int pendingSpellVolume = 100;
    int pendingFootstepVolume = 100;
    int pendingNpcVoiceVolume = 100;
    bool pendingCharacterSpeech = true;

    // ---- Pending camera / controls ----
    // Degrees of view per movement of the mouse; 0.225 is the game's own Mouse
    // Look Speed start of 180 of its degrees times its 0.00125 per unit.
    float pendingMouseSensitivity = 0.225f;
    bool pendingInvertMouse = false;
    bool pendingInvertYaw = false;
    bool pendingGamepadEnabled = true;
    float pendingGamepadLookSpeed = 180.0f;   // degrees a second at full stick
    bool pendingGamepadInvertLook = false;
    float pendingGamepadDeadzone = 0.18f;
    int pendingCameraMaxDistance = 15;     // Yards; the CVar counts multiples of this default
    float pendingPivotHeight = 1.6f;       // Camera pivot height above feet (lower = less detached feel)
    float pendingFov = 54.0f;
    float pendingCameraShake = 1.0f;  // 0 = off, 1 = the full amount  // degrees, default matches WoW's ~70° horizontal FOV

    // ---- Pending UI / interface ----
    int pendingUiOpacity = 65;
    float pendingWindowUiScale = 1.0f;
    /// Lines per unit of wheel travel in scrolling windows. See
    /// LuaEngine::setWheelSensitivity.
    float pendingScrollSpeed = 1.0f;

    /// What something drawn in pixels should be scaled to on a screen of a
    /// given height, before the player says otherwise.
    ///
    /// The interface's own frames are laid out in a fixed canvas and scaled to
    /// fit, so they follow a tall screen by themselves. What this client draws
    /// itself is in pixels and does not: on a 2160-line screen it comes up at
    /// the size it would have on a 768-line one.
    ///
    /// The buff bar's rule, which is the one that keeps the HUD's proportions:
    /// the height over the reference height, held between the same bounds. The
    /// bags used steps of their own - 1.1 above 1300 lines, 1.2 above 2000 -
    /// and the two disagreed by more the further from 1080 the screen was. On a
    /// 2160-line screen the buff bar came up at 2.0 and everything beside it at
    /// 1.2, which is two neighbouring parts of one HUD at different sizes.
    ///
    /// The constants come from BuffBarMetrics rather than being written again,
    /// so there is one rule here and not a third curve.
    static float recommendedPixelScale(float displayHeight) {
        return std::clamp(displayHeight / BuffBarMetrics::kReferenceHeight,
                          BuffBarMetrics::kMinAutoScale,
                          BuffBarMetrics::kMaxAutoScale);
    }

    /// The same, held to what one setting's own row will accept.
    ///
    /// A default is assigned straight to the field rather than going through
    /// setSettingValue, so nothing clamps it on the way: the window scale came
    /// out at 2 on a tall screen where its row stops at 1.5, and sat outside
    /// its own control until something else happened to clamp it.
    static float recommendedPixelScale(float displayHeight, float lo, float hi) {
        return std::clamp(recommendedPixelScale(displayHeight), lo, hi);
    }

    /// The render resolution a phone starts at: the "Render resolution"
    /// choice (fsrquality: 0 77%, 1 67%, 2 59%) that draws the world at no
    /// more than kMobileRenderPixels, or -1 for a screen small enough to draw
    /// at its own size. A phone's panel has two to five million pixels and a
    /// GPU that fills about a desktop 1080p's worth of them; the terrain's
    /// fragment shader is what runs out first. Only the default - a saved
    /// choice wins.
    static constexpr float kMobileRenderPixels = 1.6e6f;
    static int recommendedMobileRenderScale(float pixelWidth, float pixelHeight) {
        const float pixels = pixelWidth * pixelHeight;
        if (pixels <= kMobileRenderPixels) return -1;
        constexpr float kScales[] = {0.77f, 0.67f, 0.59f};
        for (int i = 0; i < 3; ++i) {
            if (pixels * kScales[i] * kScales[i] <= kMobileRenderPixels) return i;
        }
        return 2;
    }

    /// The "upscaler" row's stored values (ui/upscaler_choice.hpp).
    static constexpr int kUpscalerOff = ui::kUpscalerOff;
    static constexpr int kUpscalerFsr = ui::kUpscalerFsr;
    static constexpr int kUpscalerXess = ui::kUpscalerXess;

    /// Why this device cannot use one of an enum setting's choices, or ""
    /// where it can: drawn greyed with the reason, and refused when set.
    [[nodiscard]] std::string choiceUnavailableReason(const std::string& key, int choice) const;
    /// The upscaler row and frame generation together, which share the
    /// temporal path: FSR 3.1 or XeSS on it, or - frame generation alone -
    /// the path at the display's size for its depth and motion vectors
    /// (PostProcessPipeline::TemporalUpscaler::None). Off where neither is.
    /// A choice this device cannot run is taken as Off (and kept in the file).
    /// temporalNow false holds the path off for now, swap chain included
    /// (the screens before the world): what the startup apply defers.
    void applyUpscalerAndFrameGeneration(rendering::Renderer* renderer, bool temporalNow = true);

    bool pendingMinimapRotate = false;
    bool pendingMinimapSquare = false;
    bool pendingMinimapNpcDots = false;
    bool pendingShowMinimapClock = false;
    bool pendingShowMinimapCoordinates = false;
    bool pendingShowLatencyMeter = true;
    bool pendingShowFps = true;
    bool pendingAnimatedPortraits = false;
    bool pendingSeparateBags = true;
    bool pendingShowKeyring = true;
    float pendingBagScale = 1.0f;
    bool pendingShowMicroMenu = false;
    bool pendingChatBoxVisible = true;

    // ---- Pending gameplay ----
    bool pendingAutoLoot = false;
    bool pendingAutoSellGrey = false;
    bool pendingAutoRepair = false;
    bool pendingSecureAbilityToggle = false;
    /// Debug: turn to face the target on attack. See GameHandler::setAutoFaceTarget.
    bool pendingAutoFaceTarget = false;
    bool pendingIdleCameraOrbit = true;

    // ---- Pending buff bar layout ----
    // Multiplier for the buff/debuff bar icons, on top of the automatic
    // resolution scaling (0.75–1.5).
    float pendingBuffBarScale = 1.0f;

    // ---- Pending action bar layout ----
    bool pendingShowActionBar2 = false;  // Show bottom-left extra action bar above main bar
    float pendingActionBarScale = 1.0f;  // Multiplier for action bar slot size (0.5–1.5)
    float pendingActionBar2OffsetX = 0.0f;  // Horizontal offset from default center position
    float pendingActionBar2OffsetY = 0.0f;  // Vertical offset from default (above bar 1)
    bool pendingShowRightBar = false;   // Right-edge vertical action bar (FrameXML page 3)
    bool pendingShowLeftBar  = false;   // Left-edge vertical action bar (FrameXML page 4)
    float pendingRightBarOffsetY = 0.0f;  // Vertical offset from screen center
    float pendingLeftBarOffsetY  = 0.0f;  // Vertical offset from screen center

    // ---- Pending graphics quality ----
    int pendingGroundClutterDensity = kDefaultGroundClutter;
    /// The five that used to live only on the game's own Effects panel,
    /// reachable through its cvars and nowhere else. Each is bound to that
    /// cvar in kClientCVars, so the two are one value rather than two that
    /// can disagree - which is why they are settings here rather than
    /// another store beside the one the panel wrote.
    int pendingGroundClutterDistance = 70;    ///< yards; groundEffectDist's 70
    int pendingParticleDensity = 100;         ///< percent of what an effect asks for
    int pendingWeatherDetail = 2;             ///< weatherDensity 0-3, "2" as the client
    int pendingEnvironmentDetail = 100;       ///< percent
    int pendingTextureFiltering = 4;          ///< 0 off, then 2x 4x 8x 16x
    int pendingTextureMagnification = 1;      ///< 0 bilinear, 1 cubic B-spline
    // Grass, as percentages of the generator's own defaults. Separate from
    // ground clutter: clutter is M2 doodads with per-instance cost, grass is
    // one indirect draw, and a player who turns one down does not necessarily
    // mean the other.
    /// Off unless asked for: it is new, it costs generation time on the main
    /// thread, and a player who has not gone looking for it should not pay.
    bool pendingGrassEnabled = false;
    int pendingGrassDensity = 100;   // 0-300
    int pendingGrassHeight = 100;    // 50-300
    int pendingGrassDistance = 150;  // 30-2000 yards; density thins past 45
    int pendingAntiAliasing = 1;  // 0=Off, 1=2x, 2=4x, 3=8x
    bool pendingFXAA = false;     // FXAA post-process (combinable with MSAA)
    /// Ask GitHub at startup whether there is a newer release. On by
    /// default: a bug reported against a version fixed weeks ago costs both
    /// sides the whole exchange to find that out.
    bool pendingCheckForUpdates = true;
    // The streaming data mode's cache (read by pipeline/data_stream at start).
    int pendingStreamCacheLimit = 0;   // index: none, 1, 2, 5, 10 GB
    bool pendingStreamCacheClear = false;
    bool pendingNormalMapping = false;  // off by default: not in the client
    float pendingNormalMapStrength = 0.3f;  // 0.0-2.0
    float pendingLensFlare = 0.0f;          // 0.0-2.0; off: the client has its glare instead
    int pendingFrameCap = 0;                // index into the frame-limit choices
    bool pendingSharpStars = false;
    bool pendingSunShafts = false;      // screen-space rays from the sun (opt-in)
    bool pendingScreenGlow = true;      // the client's ffxGlow, on by default
    int pendingUpscaler = kUpscalerOff;  // the "upscaler" row: kUpscalerOff and on
    int pendingFSRQuality = 3;          // 0=UltraQuality, 1=Quality, 2=Balanced, 3=Native(100%)
    /// The player set the upscaler or render resolution themselves
    /// (setSettingValue). Until then a phone takes the reduced resolution
    /// GameScreen::loadSettings picks for its screen, whatever an earlier
    /// save wrote into the upscaler.
    bool upscalingChosen_ = false;
    float pendingFSRSharpness = 1.6f;
    bool pendingAMDFramegen = false;

    // ---- Graphics quality presets ----
    enum class GraphicsPreset : int {
        CUSTOM = 0,
        LOW = 1,
        MEDIUM = 2,
        HIGH = 3,
        ULTRA = 4,
        // Each added at the end, so a saved index keeps its meaning; the
        // dropdown shows them as Ultra Plus, Ultra Super, Ultra Mega
        // (kGraphicsPresetDisplayOrder).
        ULTRA_SUPER = 5,  // once Super-Ultra
        ULTRA_PLUS = 6,
        ULTRA_MEGA = 7
    };
    GraphicsPreset currentGraphicsPreset = GraphicsPreset::CUSTOM;
    GraphicsPreset pendingGraphicsPreset = GraphicsPreset::CUSTOM;
    /// The dropdown's preset from the values now set: the matching one, else Custom.
    void updateGraphicsPresetFromCurrentSettings();

    // ---- Applied-once flags (used by GameScreen::render() one-time-apply blocks) ----
    bool fsrSettingsApplied_ = false;
    float uiOpacity_ = 0.65f;  // UI element transparency (0.0 = fully transparent, 1.0 = fully opaque)
    bool minimapRotate_ = false;
    bool minimapSquare_ = false;
    bool minimapNpcDots_ = false;
    bool showMinimapClock_ = false;
    bool showMinimapCoordinates_ = false;
    bool showLatencyMeter_ = true;           // Show server latency indicator
    bool showFps_ = true;                    // Show the frame rate at the top of the screen
    bool animatedPortraits_ = false;         // Live unit portraits rather than still pictures
    bool minimapSettingsApplied_ = false;
    // Separate from the apply latches. The file is re-read once, when the
    // renderer first exists; the subsystems it feeds are built at different
    // moments and each latches when it has been given its own settings.
    // Sharing one latch meant either re-reading the file every frame until the
    // slowest subsystem arrived - clobbering anything the player changed in
    // that window - or latching on the first and never feeding the rest.
    bool settingsRereadFromDisk_ = false;
    bool terrainSettingsApplied_ = false;
    bool volumeSettingsApplied_ = false;  // True once saved volume settings applied to audio managers
    bool msaaSettingsApplied_ = false;   // True once saved MSAA setting applied to renderer
    bool fxaaSettingsApplied_ = false;   // True once saved FXAA setting applied to renderer
    bool lightingSettingsApplied_ = false; // True once saved shadows/brightness are applied
    bool lensFlareApplied_ = false;        // True once the saved flare strength reached the sky
    bool frameCapApplied_ = false;         // True once the saved frame limit reached the window
    bool normalMapSettingsApplied_ = false;  // True once saved normal map settings applied

    // ---- Mute state: mute bypasses master volume without touching slider values ----
    bool soundMuted_ = false;
    float preMuteVolume_ = 1.0f;  // AudioEngine master volume before muting

    // ---- Config toggles (read by GameScreen rendering, edited by Interface tab) ----
    // nameplateShowFriends and nameplateShowEnemies, both off as the client
    // registers them: Shift-V and V turn them on, Ctrl-V both.
    bool showFriendlyNameplates_ = false;
    bool showEnemyNameplates_ = false;
    bool showMapWindow_ = false;    // The world map on a window of its own (Application::updateMapWindow)
    // Off unless chosen (user decision 2026-12-30): neither is the client's.
    bool damageFlashEnabled_ = false;
    bool lowHealthVignetteEnabled_ = false; // Persistent pulsing red vignette below 20% HP

    // ---- Public methods ----

    /// A first start - no settings file yet: the graphics at the default
    /// preset (kDefaultGraphicsPreset, Ultra Super), every row it sets.
    void startAtDefaultGraphics();

    /// Render the settings window (call from GameScreen::render)
    void renderSettingsWindow(ChatPanel& chatPanel, const std::function<void()>& saveCallback);

    /// Apply audio volume levels to all audio coordinator sound managers
    void applyAudioVolumes(audio::AudioCoordinator* ac);

    /// Read or write a setting by the key the schema names it with.
    ///
    /// Here rather than in the Lua bridge because this is where the fields are.
    /// The bridge was growing a second copy of the mapping - a branch per
    /// setting in a lambda in Application - which is the shape that ends with
    /// two lists of settings that disagree about which ones exist.
    ///
    /// Values are strings, because a CVar is a string. Unknown keys answer
    /// empty and change nothing.
    [[nodiscard]] std::string settingValue(const std::string& key) const;
    bool setSettingValue(const std::string& key, const std::string& value);

    /// Push a setting that has just changed at the thing it affects.
    ///
    /// The settings window does this at each slider. A change arriving from
    /// FrameXML's options or the Wowee panel comes through setSettingValue
    /// instead, and without this it would update the number, save it, and
    /// change nothing on screen.
    void applySettingSideEffects(const std::string& key);
    /// The Debug Graphics settings, all of them, to the renderer.
    void applyLightingTune();

    /// Draw every setting the schema files under `category`, as ImGui
    /// controls, with a heading wherever the section changes.
    ///
    /// The label, the range, the choices and the hover text all come from the
    /// schema - the same rows the interface's options panels are built from -
    /// so the two windows cannot end up describing one setting differently, and
    /// a setting added to the schema appears in both.
    void drawSchemaCategory(const char* category, const std::function<void()>& saveCallback);

    /// Put every setting in `category` back to what the schema says it is when
    /// nobody has chosen. A null category restores all of them.
    ///
    /// One list rather than one per restore button - there were three, and each
    /// of them was free to disagree with the value the client actually starts
    /// with, which is the same list a fourth time.
    void restoreSchemaDefaults(const char* category);
    /// What Restore Video Defaults puts back: every graphics category of the
    /// schema but the Debug pages, in schema order.
    [[nodiscard]] static std::vector<std::string> videoDefaultCategories();

    /// Apply the persisted global ImGui window scale without compounding ratios.
    void applyWindowUiScale();
    /// Once a frame: a trace resolution set since, given to the renderer
    /// when no mouse button holds a slider any more.
    void applyPendingRtTraceScale();

    /// Return the platform-specific settings file path
    static std::string getSettingsPath();

    /// Set services (dependency injection)
    void setServices(const UIServices& services) { services_ = services; }

    /// The chat panel's settings, so that the chat keys can be answered here
    /// alongside every other setting rather than through a second bridge.
    void setChatSettings(ChatSettings* settings) { chatSettings_ = settings; }

private:
    UIServices services_;  // Injected service references
    ChatSettings* chatSettings_ = nullptr;      // Owned by ChatPanel, not by this
    float appliedWindowUiScale_ = 1.0f;
    bool windowUiScaleEditing_ = false;
    /// A trace resolution set and not yet given to the renderer: it goes
    /// once the mouse button is up (applyPendingRtTraceScale), so a slider
    /// drag - in this window or on the interface options' WoWee page - makes
    /// the trace images again once, at the release, not at every step.
    bool rtTraceScaleDue_ = false;

    // Keybinding customization (private - only used in Controls tab)
    int pendingRebindAction_ = -1;  // -1 = not rebinding, otherwise action index
    bool awaitingKeyPress_ = false;

    // Settings tab rendering
    void renderSettingsInterfaceTab(const std::function<void()>& saveCallback);
    void renderSettingsGameplayTab(const std::function<void()>& saveCallback);
    void renderSettingsControlsTab(const std::function<void()>& saveCallback);
    void renderSettingsAudioTab(std::function<void()> saveCallback);
    void renderSettingsAboutTab();
    void applyGraphicsPreset(GraphicsPreset preset);
    /// The preset whose values the settings are now, or Custom.
    [[nodiscard]] GraphicsPreset matchingGraphicsPreset() const;
    /// Hands the renderer the preset's name for /perf (qualitySummary).
    void publishGraphicsPresetLabel();
};

} // namespace ui
} // namespace wowee
