#pragma once

/// What the quality presets mean, for both places that offer them.
///
/// The settings window and the login screen each had their own copy of these
/// numbers, and they had drifted: the same preset named the same thing meant a
/// different picture depending on which one you chose it from. High was 350
/// yards of shadow with 4x MSAA and no FXAA in game, and 250 yards with 2x and
/// FXAA on at the login screen; Medium differed in clutter and multisampling;
/// Low still turned shadows off there after the client stopped honouring that.
///
/// It carries no includes, so the login screen, the settings panel and a test
/// can all read the same rows.

#include "ui/graphics_defaults.hpp"

namespace wowee {
namespace ui {

/// What each quality preset means, in the order the config file holds them:
/// Low, Medium, High, Ultra, Ultra Super, Ultra Plus, Ultra Mega. Each was
/// added at the end, so a stored index keeps its meaning - Ultra Super (once
/// called Super-Ultra) is 5, and Ultra Plus and Ultra Mega (user decision
/// 2026-12-16) came after it as 6 and 7.
///
/// graphics_preset is written as an index - 0 for Custom, then one per row
/// here - so a preset added at the front or in the middle changes what every
/// saved file means, and a player who chose Ultra comes back on High. Add at
/// the end, or migrate the stored value. Where a preset belongs somewhere else
/// in the dropdown, kGraphicsPresetDisplayOrder puts it there: the order shown
/// and the order stored are two lists.
///
/// The same is true of the antiAliasing column below: it is an index into a
/// dropdown whose order is also persisted, so a row here can be wrong in two
/// directions at once if either list is reordered. See the note on
/// SettingDesc::choices.
///
/// One row per preset, where there used to be a block per preset - the same
/// ten settings assigned and then pushed at the renderer four times over. The
/// blocks had drifted apart, as four copies of one fact do:
///
///   * Low set a shadow distance of 100 and never told the renderer, so the
///     field said 100 and the shadows stayed at whatever the last preset left.
///   * Only Ultra had an opinion about FXAA. Going from Ultra to Low turned
///     everything else down and left FXAA running.
///   * Low left the normal map strength at whatever it was, which does not
///     matter while normal mapping is off and does the moment it is switched
///     back on by hand.
///
/// Reading them as a table is also what lets a preset be recognised again
/// afterwards without writing the numbers out a second time.
struct GraphicsPresetValues {
    float viewDistance;
    bool  shadows;
    float shadowDistance;
    int   antiAliasing;      ///< index into the four the panel offers
    bool  fxaa;
    bool  normalMapping;
    float normalMapStrength;
    int   groundClutter;     ///< percent
    /// Ground cover from the terrain's own ground-effect data. Stated on every
    /// row rather than only the one that wants it: a preset that leaves a field
    /// alone is what left FXAA running after a drop from Ultra to Low.
    bool  grass;
    int   grassDensity;      ///< percent of what the terrain asks for
    int   grassHeight;       ///< percent
    int   grassDistance;     ///< yards
    /// The extras the client does not have: the lens flare, the
    /// sharp-point starfield, sun shafts, light shafts and mist, fog tinted
    /// by the sky, and the enhanced water. Off on the client's own levels, Low
    /// to Ultra, so those give the client's own picture; the three above Ultra
    /// are the user's picture and take them as their settings file has them.
    /// Each stays in the panel to be set by hand.
    float lensFlare;
    bool  sharpStars;
    bool  sunShafts;
    int   lightShafts;       ///< index into Off|Low|Medium|High
    float fogSkyBlend;
    /// The client's 'specular' cvar. The exe holds no quality presets: its only
    /// other source is the hardware row of VideoHardware.dbc, so none of the
    /// client's own levels, Low to Ultra, turns it on. The three above Ultra,
    /// the user's picture, do (2026-11-14).
    bool  specular;
    /// The rest of the client's own quality levels (FrameXML
    /// GraphicsQualityLevels.lua, the Effects panel's rows), in this
    /// client's units: the doodad distance (EnvironmentDetail 0.5-1.5, as a
    /// percentage), the clutter radius in yards (ClutterRadius), the particle
    /// density (0.1-1.0, as a percentage) and the weather level
    /// (WeatherIntensity 0-3). Low left all four where they were, so the
    /// doodads it is meant to cut kept their full distance.
    int   environmentDetail;     ///< percent
    int   groundClutterDistance; ///< yards
    int   particleDensity;       ///< percent
    int   weatherDetail;         ///< 0..3
    /// Character textures kept in block formats (the Texture compression
    /// setting). On for Low, which is for the cards with the least memory;
    /// off elsewhere, the composited skins being a little lossy.
    bool  textureCompression;
    /// Interactive water (WoWee only, user decision 2026-11-11): the traced
    /// water's bow waves and wakes behind what moves through it. Off on Low
    /// and Medium, on from High up.
    bool  interactiveWater;
};

// Note the shadows column: Low turns them off, as the client's own Low does
// (its ShadowQuality 0: baked terrain shadows only), and the rest leave them
// on.
//
// Every row once left them on, because shadows off still drew the whole
// shadow pass and only stopped the shaders reading it - a preset asking for
// off saved nothing. Off now skips the pass (Renderer::planShadowPass), which
// on a phone is several milliseconds a frame.
// The last four columns are the client's levels 1, 3, 4 and 5 (Low, Good,
// High, Ultra), the same rows the view distances below come from.
// And the FXAA column: off on every row. Ultra used to turn it on over 8x
// MSAA, where there is nothing left for it to find and its sub-pixel filter
// only softened the resolve. It stays in the panel for anyone who wants it,
// which mostly means anyone running without MSAA.
// The three above Ultra (user decision 2026-12-16) come after the client's
// own Ultra (FrameXML GlobalStrings VIDEO_QUALITY_LABEL5 "Ultra",
// GraphicsQualityLevels [5] "ULTRA mode") and are the user's own picture.
// Ultra Super is every graphics row of their settings file of 2026-12-12
// (tests/data/ultra_super_user_settings.cfg) but the trace resolution, 50%
// where the file has 100: ray traced lighting with shadows, occlusion and
// bounce, the shadow map and MSAA off, FXAA on (FSR 1 too, then; no upscaling
// since 2026-12-23), volumetric light on
// High, the extras (lens flare, sharp stars, sun shafts) on, the client's
// specular on, normal maps at full strength and clutter out to 300 yards.
// Ultra Plus is Ultra Super without the volumetric light, Ultra Mega is it
// at the full trace resolution. All three share the row below; what tells
// them apart is kUltraSuperExtras with the two overrides. The rows they set
// beyond these columns are kUltraSuperExtras and kUltraDebugValues below.
// Grass is off on every row (user decision 2026-11-13): it costs main-thread
// time and has known faults.
// The view distances are the client's own quality levels' farclip
// (FrameXML GraphicsQualityLevels.lua): Low 177, Good 727, High 1057 and Ultra
// 1277 - its Fair, 507, has no row here.
/// The columns of the three above Ultra, which they share.
inline constexpr GraphicsPresetValues kUltraUserRow = {.viewDistance = 1277.0f, .shadows = false, .shadowDistance = 500.0f, .antiAliasing = 0, .fxaa = true,  .normalMapping = true,  .normalMapStrength = 1.0f, .groundClutter = 150, .grass = false, .grassDensity = 70, .grassHeight = 50, .grassDistance = 215, .lensFlare = 1.0f, .sharpStars = true,  .sunShafts = true,  .lightShafts = 0, .fogSkyBlend = 0.0f, .specular = true,  .environmentDetail = 150, .groundClutterDistance = 300, .particleDensity = 100, .weatherDetail = 3, .textureCompression = false, .interactiveWater = true};
constexpr GraphicsPresetValues kGraphicsPresets[] = {
    /* Low    */ { .viewDistance = 177.0f, .shadows = false, .shadowDistance = 100.0f, .antiAliasing = 0, .fxaa = false, .normalMapping = false, .normalMapStrength = 0.3f, .groundClutter = 25,  .grass = false, .grassDensity = 70, .grassHeight = 50, .grassDistance = 215, .lensFlare = 0.0f, .sharpStars = false, .sunShafts = false, .lightShafts = 0, .fogSkyBlend = 0.0f, .specular = false, .environmentDetail = 50,  .groundClutterDistance = 70,  .particleDensity = 10,  .weatherDetail = 0, .textureCompression = true, .interactiveWater = false},
    /* Medium */ { .viewDistance = 727.0f, .shadows = true,  .shadowDistance = 200.0f, .antiAliasing = 1, .fxaa = false, .normalMapping = true,  .normalMapStrength = 0.3f, .groundClutter = 60,  .grass = false, .grassDensity = 70, .grassHeight = 50, .grassDistance = 215, .lensFlare = 0.0f, .sharpStars = false, .sunShafts = false, .lightShafts = 0, .fogSkyBlend = 0.0f, .specular = false, .environmentDetail = 100, .groundClutterDistance = 120, .particleDensity = 60,  .weatherDetail = 2, .textureCompression = false, .interactiveWater = false},
    /* High   */ {.viewDistance = 1057.0f, .shadows = true,  .shadowDistance = 350.0f, .antiAliasing = 2, .fxaa = false, .normalMapping = true,  .normalMapStrength = 0.3f, .groundClutter = 100, .grass = false, .grassDensity = 70, .grassHeight = 50, .grassDistance = 215, .lensFlare = 0.0f, .sharpStars = false, .sunShafts = false, .lightShafts = 0, .fogSkyBlend = 0.0f, .specular = false, .environmentDetail = 125, .groundClutterDistance = 130, .particleDensity = 80,  .weatherDetail = 3, .textureCompression = false, .interactiveWater = true},
    /* Ultra  */ {.viewDistance = 1277.0f, .shadows = true,  .shadowDistance = 500.0f, .antiAliasing = 3, .fxaa = false, .normalMapping = true,  .normalMapStrength = 0.3f, .groundClutter = 150, .grass = false, .grassDensity = 70, .grassHeight = 50, .grassDistance = 215, .lensFlare = 0.0f, .sharpStars = false, .sunShafts = false, .lightShafts = 0, .fogSkyBlend = 0.0f, .specular = false, .environmentDetail = 150, .groundClutterDistance = 140, .particleDensity = 100, .weatherDetail = 3, .textureCompression = false, .interactiveWater = true},
    /* Ultra Super */ kUltraUserRow,   // stored 5
    /* Ultra Plus  */ kUltraUserRow,   // stored 6
    /* Ultra Mega  */ kUltraUserRow,   // stored 7
};

/// The settings Ultra Super sets beyond the columns above: every other row
/// of the graphics pages (Graphics, Shadows, Detail, Water, Ray Tracing with
/// its eye adaptation, Upscaling), as the user's settings file has it, each
/// stated even where it is the default. Low to Ultra put these back to their
/// defaults (presetRowValues). (Frame generation, off in their file, is a row
/// only in builds with FSR 3 frame generation, so it is not one of these: its
/// default, off, is what every preset sets.)
///
/// The one row not as the file has it: the trace resolution, 50% where the
/// file has 100 (user decision 2026-12-16) - Ultra Mega is the one at 100.
struct GraphicsPresetExtra {
    const char* key;   ///< the schema key
    float value;
};
inline constexpr GraphicsPresetExtra kUltraSuperExtras[] = {
    {"rtlightreach", 100.0f},
    {"fogstrength", 1.0f},       {"mistdensity", 1.0f},
    {"shadowresolution", 1.0f},  {"shadowcascades", 2.0f},
    {"texturefiltering", 4.0f},
    {"volumetriclight", 3.0f},  {"vllamprays", 1.0f},  // High (3 since Medium)
    {"rtwater", 1.0f},           {"rtswimwaves", 1.0f},
    {"rtwaveamp", 50.0f},        {"rtwavefreq", 50.0f},
    {"physwaves", 1.0f},         {"physwind", 3.0f},
    {"weatherwaves", 100.0f},
    {"watertess", 1.0f},         {"watertessdensity", 100.0f},
    {"shorewaves", 1.0f},        {"ridewaves", 1.0f},
    {"raytracedlighting", 3.0f}, {"rttracescale", 50.0f},
    {"rtroomsun", 1.0f},         {"rtsoftlamps", 0.0f},
    {"rtrealisticfalloff", 1.0f}, {"rtminbrightness", 20.0f},
    {"rteyebrighten", 100.0f},   {"rteyeseconds", 2.5f},
    {"rteyesensitivity", 0.0f},
    {"rtsunrays", 1.0f},         {"rtaorays", 1.0f},
    {"rtpointrays", 1.0f},       {"rtbouncerays", 1.0f},
    {"upscaler", 0.0f},          {"fsrquality", 2.0f},
    {"fsrsharpness", 1.5f},
};

/// Ultra Plus: Ultra Super with the volumetric light off.
inline constexpr GraphicsPresetExtra kUltraPlusOverrides[] = {
    {"volumetriclight", 0.0f},
};
/// Ultra Mega: Ultra Super at the full trace resolution.
inline constexpr GraphicsPresetExtra kUltraMegaOverrides[] = {
    {"rttracescale", 100.0f},
};

/// The stored indices of the three above Ultra (graphics_preset; 0 is Custom).
inline constexpr int kPresetUltraSuper = 5;
inline constexpr int kPresetUltraPlus = 6;
inline constexpr int kPresetUltraMega = 7;

/// The preset a first start is at (T696, user decision 2026-12-17): with no
/// settings file, every row Ultra Super sets - its columns, the rest of the
/// preset pages, the Debug pages and the field of view - starts at its value,
/// and the dropdown reads Ultra Super. A file that lacks a row keeps the row's
/// own default (settings_schema), as it always has: no saved settings change.
inline constexpr int kDefaultGraphicsPreset = kPresetUltraSuper;

/// Whether a stored preset index is one of the three above Ultra - the user's
/// picture, which sets kUltraSuperExtras, the camera and the Debug pages.
constexpr bool isUltraUserPreset(int stored) {
    return stored >= kPresetUltraSuper && stored <= kPresetUltraMega;
}

/// What every preset sets, Low to Ultra Mega - and so the first start, at
/// Ultra Super (user decision 2026-12-22): the model lights' flicker at
/// a tenth, the volumetric light smoothed over five frames, no upscaling,
/// and no frame generation (off by default and in every preset).
/// The upscaler row is on a preset page (presetExtraValue); the other two
/// are Debug rows, which Low to Ultra otherwise leave alone - these two they
/// set as well (SettingsPanel::applyGraphicsPreset). The three above Ultra
/// carry the same values in their own tables.
inline constexpr GraphicsPresetExtra kAllPresetValues[] = {
    {"dbgmodelflicker", 10.0f},
    {"dbgvlhistory", 5.0f},
    {"upscaler", 0.0f},
    {"framegen", 0.0f},
};

namespace detail {
constexpr bool sameKey(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
}  // namespace detail

/// What a preset (by stored index) sets this row of the preset pages to
/// beyond its columns: the three above Ultra their own value where they have
/// one - an override first, then kUltraSuperExtras - and otherwise `fallback`,
/// the row's default. What every preset sets (kAllPresetValues) comes first.
constexpr float presetExtraValue(int stored, const char* key, float fallback) {
    if (stored >= 1 && stored <= kPresetUltraMega) {
        for (const auto& e : kAllPresetValues) if (detail::sameKey(e.key, key)) return e.value;
    }
    if (!isUltraUserPreset(stored)) return fallback;
    if (stored == kPresetUltraPlus) {
        for (const auto& e : kUltraPlusOverrides) if (detail::sameKey(e.key, key)) return e.value;
    }
    if (stored == kPresetUltraMega) {
        for (const auto& e : kUltraMegaOverrides) if (detail::sameKey(e.key, key)) return e.value;
    }
    for (const auto& e : kUltraSuperExtras) if (detail::sameKey(e.key, key)) return e.value;
    return fallback;
}

/// The camera rows of the three above Ultra, the user's own (user decision
/// 2026-11-14: the field of view goes into the preset too). The other presets
/// leave the camera alone.
inline constexpr GraphicsPresetExtra kUltraCameraValues[] = {
    {"fov", 54.0f},
};

/// The Debug pages as the user's settings file of 2026-12-12 has them (user
/// decision 2026-12-16: all three above Ultra take every Debug-page row),
/// which only those three set. Every row the settings file keeps on those
/// pages, each stated even where it is the default, so they give the same
/// lighting whatever was tuned before. Low to Ultra leave the Debug pages
/// alone, as they always have, and a preset is recognised by its own pages
/// alone (matchingGraphicsPreset): a lamp's reach tuned by hand does not make
/// the dropdown read Custom.
///
/// Not here: the debug view (dbgview), which the file does not keep - it is
/// for the session it is picked in - and the Debug Time page (dbgtimeoverride,
/// dbgtime): no preset touches it (user decision 2026-12-23). The
/// server's time is only what a first start begins with (the row's default,
/// off), and a time set there stays set whatever preset is picked.
inline constexpr GraphicsPresetExtra kUltraDebugValues[] = {
    // Debug Graphics
    {"dbgsplitrt", 0.0f},
    {"dbgambient", 100.0f},          {"dbgsun", 100.0f},
    {"dbgbakedlight", 100.0f},       {"dbgpointlights", 100.0f},
    {"dbgbounce", 50.0f},
    {"dbginteriorbase", 0.0f},       {"dbginteriorfullat", 100.0f},
    {"rtnormalkeep", 30.0f},         {"rtnormalface", 50.0f},
    // Debug Lights
    {"dbgmodellightintensity", 100.0f},      {"dbgmodellightreach", 300.0f},
    {"dbgfirelightintensity", 100.0f},       {"dbgfirelightreach", 300.0f},
    {"dbglamplightintensity", 100.0f},       {"dbglamplightreach", 300.0f},
    {"dbgbuildinglightintensity", 94.515f},  {"dbgbuildinglightreach", 300.0f},
    {"dbgunitlightintensity", 100.0f},       {"dbgunitlightreach", 300.0f},
    {"dbgmaxlight", 100.0f},                 {"dbglightcountlimit", 2048.0f},
    {"rtpointselfshadow", 1.0f},
    // Debug Glow, the volumetric light's rows with it
    // The lamps' share at 500 % (user decision 2026-12-29: 1000 made
    // Dalaran's candles too bright), the row's default too.
    {"dbgvlsun", 1000.0f},      {"dbgvlmoon", 1000.0f},
    {"dbgvllights", 500.0f},    {"dbgvlhistory", 5.0f},
    {"dbgemissivelightintensity", 97.892f},  {"dbgemissivelightreach", 300.0f},
    {"dbgparticlelightintensity", 99.58f},   {"dbgparticlelightreach", 300.0f},
    {"dbgglowpulse", 50.0f},                 {"dbgfireflicker", 50.0f},
    {"dbgmodelflicker", 10.0f},              {"dbgglowanim", 50.0f},
    {"rtparticlelights", 3.0f},
    // Debug Shadows
    {"dbgshadowdarkness", 70.0f},    {"rtunitselfshadow", 1.0f},
    {"dbgtracedsunshadow", 100.0f},  {"dbgpointshadow", 100.0f},
    {"dbgbakedlampshadow", 100.0f},
    {"dbgocclusion", 100.0f},        {"dbgmapsunshadow", 100.0f},
    {"dbgterrainshadow", 100.0f},    {"dbgblobshadow", 100.0f},
};

/// The settings the columns above set, by schema key, in the order a preset
/// sets them.
inline constexpr const char* kGraphicsPresetKeys[] = {
    "viewdistance", "shadows", "shadowdistance", "antialiasing", "fxaa",
    "normalmapping", "normalmapstrength",
    "groundclutter",
    "grassenabled", "grassdensity", "grassheight", "grassdistance",
    "lensflare", "sharpstars", "sunshafts", "lightshafts", "fogskyblend",
    "specular",
    "environmentdetail", "groundclutterdistance", "particledensity", "weatherdetail",
    "texturecompression", "interactivewater",
};

/// The pages a preset is the whole of (user decision 2026-11-13): every row
/// on them that a preset has no column for is put back to its default -
/// or, for the three above Ultra, to their own value (presetExtraValue) - so
/// that Ultra after Ultra Super is Ultra, not Ultra with ray tracing left on.
/// Not Display (window, resolution, frame cap, brightness: the screen's, not
/// the picture's quality) and not the Debug pages, which only the three
/// above Ultra set (kUltraDebugValues).
inline constexpr const char* kGraphicsPresetPages[] = {
    "Graphics", "Shadows", "Detail", "Grass", "Water", "Ray Tracing", "Upscaling",
};

/// The number of presets, not counting Custom - which is not a set of values
/// but the name for "these are whatever you made them".
inline constexpr int kGraphicsPresetCount =
    static_cast<int>(sizeof(kGraphicsPresets) / sizeof(kGraphicsPresets[0]));

/// The preset dropdown's entries in the order it shows them, by stored index
/// (0 Custom): Custom, Low, Medium, High, Ultra, Ultra Plus, Ultra Super,
/// Ultra Mega. Not the stored order - Ultra Plus came after Ultra Super - so
/// every dropdown of the row (the settings window, before the world and in
/// it, and the interface's options panel) goes through this.
inline constexpr int kGraphicsPresetDisplayOrder[] = {
    0, 1, 2, 3, 4, kPresetUltraPlus, kPresetUltraSuper, kPresetUltraMega,
};
static_assert(sizeof(kGraphicsPresetDisplayOrder) / sizeof(kGraphicsPresetDisplayOrder[0]) ==
                  static_cast<unsigned>(kGraphicsPresetCount) + 1,
              "every preset, and Custom, has a place in the dropdown");

}  // namespace ui
}  // namespace wowee
