#include "ui/settings_schema.hpp"

#include "rendering/rt_normal_blend.hpp"
#include "ui/graphics_defaults.hpp"
#include "ui/graphics_presets.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace wowee {
namespace ui {

namespace {

// Every setting this client has.
//
// Including the ones FrameXML's own Video, Sound and Interface panels used to
// drive through kClientCVars alone - mouse speed, the minimap clock, friendly
// nameplates, ground clutter, the sound effects volume, and the rows of the
// game's Effects page. Until 2026-09-05 those were left out of here on the
// grounds that a Blizzard control had them, which drew the client's pages and
// the game's own side by side in one window, in different words and different
// units. Each is a row now. Its CVar stays bound, so an addon or a macro
// writing the CVar reaches the same value the row shows, and the Blizzard
// control for it is in kRemoved: two controls for one value is one too many.
//
// The order is the order they are read in: a category is a panel, a section is
// a heading on it, and a setting whose section is "" continues the one above.
// Ranges match the settings window's own sliders, because they are the ranges
// the client clamps to; a control that offers more than the client accepts is a
// control that appears to do nothing at the ends.
constexpr SettingDesc kSchema[] = {
    // ---------------------------------------------------------------- Graphics
    //
    // Tooltips are written for a player, not a renderer: the first line says
    // what changes on screen, the second what it costs or when to want it. A
    // term of art goes in brackets after the plain words, never instead of
    // them. Both panels show the label as the title and these lines under it,
    // and the interface's panel adds the reason when a control is greyed, so
    // no line here needs to say what it depends on.
    {"graphicspreset", "Quality preset", SettingKind::Enum, 0, 7, 1, "Graphics", "Quality",
     "Sets every graphics option at once: view distance, shadows,\n"
     "anti-aliasing, surface detail, ground clutter and grass.\n"
     "Change any one of them afterwards and this reads Custom.",
     // In the stored order; the dropdown shows them in
     // kGraphicsPresetDisplayOrder's.
     "Custom|Low|Medium|High|Ultra|Ultra Super|Ultra Plus|Ultra Mega", 0},
    // The shadow rows are on a Shadows page of their own, after this one. The
    // client's farclip: its slider's range and step, 177 to 1277 in tenths
    // (FrameXML VideoOptionsPanels.lua), and its Ultra level's value. What is
    // drawn is that held to 183 yards and the map's limit, 791 before Outland
    // and 1583 from it.
    {"viewdistance", "View distance", SettingKind::Float, 177, 1277, 110, "Graphics", "View",
     "How far into the distance the world is drawn, in yards. The single\n"
     "largest cost in the picture: terrain, buildings and creatures are all\n"
     "drawn to this range.", "", 1277},
    // How far the traced point lights are shown (rt_light_reach.hpp, U18):
    // a share of the view distance, at most the 120 yards they always had.
    // Under the view distance it is a share of: the Ray Tracing page and
    // its Debug Lights page have no room left.
    {"rtlightreach", "RT light distance (%)", SettingKind::Int, 1, 100, 1,
     "Graphics", "View",
     "How far away lamps, fires, torches and glows still light the\n"
     "scene, as a share of the view distance: 100 is the whole view\n"
     "distance. Lights farther off fade out over the last 15 % and\n"
     "are dropped. Less costs less tracing time.\n"
     "Not in the 3.3.5a client.", "", 100, "raytracedlighting"},
    // It used to be left out, deferred to the Effects panel of the game's own
    // Video options - as were ground clutter, its radius, brightness,
    // particle and weather detail, environment detail and texture filtering.
    // That panel is retired now and every one of them is a row here. There is
    // one client, and it was drawing two sets of graphics controls into one
    // window: this schema's pages are hosted inside VideoOptionsFrame, so the
    // list a player saw ran Resolution, Effects, Graphics, Grass, Upscaling,
    // Display - the first two Blizzard's and the rest ours, covering much of
    // the same ground in different words and different units.
    //
    // Each of the moved settings is bound to the cvar its old control wrote, in
    // kClientCVars, so an addon or a macro that writes the cvar still reaches
    // the same value this panel shows. There is no water refraction row:
    // refraction is part of the enhanced water below - its shoreline masks and
    // meniscus are written against water that refracts - and on exactly when
    // that is. 1 and 0 by default: the 3.3.5a client's
    // fog, which ends at the zone's own distance in the zone's own fog colour.
    // They were 0.4 and 0.7, which put the fog two and a half times farther out
    // and most of the way to the sky's middle band.
    {"fogstrength", "Fog thickness", SettingKind::Float, 0, 2, 0.05f, "Graphics", "Atmosphere",
     "How heavy the distance fog is, against the zone's own design.\n"
     "1 is as designed. Below 1 thins it and 0 removes it; above 1\n"
     "brings it closer.", "", 1.0f},
    {"fogskyblend", "Fog takes the sky's colour", SettingKind::Float, 0, 1, 0.05f, "Graphics", "",
     "How much distant fog is tinted toward the sky behind it. 0, the\n"
     "original look, uses the zone's fog colour alone; 1 matches the\n"
     "sky's middle band.", "", 0.0f},
    // The light shafts' own thickness. Their switch and its quality are on
    // the Detail page; see there.
    {"mistdensity", "Mist density", SettingKind::Float, 0, 3, 0.1f, "Graphics", "",
     "How thick the lit mist is, when light shafts are on (Detail).\n"
     "1 is a light haze; above it the air closes in. Rain, snow, dawn\n"
     "and foggy zones thicken it further.",
     "", 1.0f, "lightshafts!=0"},

    // Labelled for what it does, with the term of art in brackets: nobody
    // looks for "multisampling" when their edges are jagged.
    {"antialiasing", "Anti-aliasing (MSAA)", SettingKind::Enum, 0, 3, 1, "Graphics", "Anti-aliasing",
     "Smooths jagged edges by sampling each pixel several times.\n"
     "2x is cheap; 8x costs memory and fill rate at high resolutions.\n"
     "Works alongside FXAA and FSR upscaling.",
     "Off|2x|4x|8x", 1},
    // Two, not off, and not four.
    //
    // Off was the right default for the hardware this game shipped on, and it
    // left a fresh install with no anti-aliasing of any kind - no
    // multisampling, FXAA off, upscaling off. Nothing that can run this
    // renderer at all is troubled by 2x over geometry this light. Not 4x or 8x
    // because the memory is the part that still costs, and an integrated GPU
    // driving a high resolution display is a real case; the panel offers both
    // to anyone who wants them.
    {"fxaa", "Edge smoothing (FXAA)", SettingKind::Bool, 0, 0, 0, "Graphics", "",
     "A cheap smoothing pass over the finished picture. Catches edges\n"
     "MSAA misses, such as leaves and grass, and softens fine texture\n"
     "a little. Most useful with MSAA off or on weaker hardware.", "", 0},

    {"lensflare", "Lens flare", SettingKind::Float, 0, 2, 0.1f, "Graphics", "Sky",
     "How strong the sun's flare is when it is in view. It warms to\n"
     "amber near the horizon for the dawn and dusk look. 0 removes it.\n"
     "Not in the 3.3.5a client, which has a glare of its own.",
     "", 0.0f},
    // Off by default: the 3.3.5a client's stars are a model of their own
    // (Environments\Stars\stars.mdl), which is what is drawn when this is off.
    {"sharpstars", "Sharp stars", SettingKind::Bool, 0, 0, 0, "Graphics", "",
     "Draw the night sky's stars as crisp points. Off, they are the\n"
     "original client's star model, which goes soft at high\n"
     "resolutions.", "", 0},
    // A check box and not a strength slider: the page has room for the one
    // and not the other. Off by default: the 3.3.5a client has no sun
    // shafts, so they are an opt-in addition.
    {"sunshafts", "Sun shafts", SettingKind::Bool, 0, 0, 0, "Graphics", "",
     "Rays of light streaming from the sun through gaps in trees and\n"
     "between buildings when you look toward it. Cheap; drawn over\n"
     "the finished picture. Not in the 3.3.5a client.", "", 0},

    // ----------------------------------------------------------------- Shadows
    //
    // Its own page for the reason Grass, Water and Ray Tracing have theirs:
    // a shadow resolution row on Graphics put the Sky rows past the bottom of
    // its second column, which test_settings_panel_layout catches. The two
    // rows that were under Graphics' Shadows heading came with it, so the
    // three are read together.
    //
    // Off by default: the client's extShadowQuality defaults to 0, "baked
    // terrain shadows and no dynamic ones". Off skips the shadow pass whole;
    // the map is only cleared once so it stays in the layout its readers are
    // bound to (Renderer::planShadowPass).
    {"shadows", "Dynamic shadows", SettingKind::Bool, 0, 0, 0, "Shadows", "Shadows",
     "Shadows cast by the sun from everything in the world, from a\n"
     "shadow map. Off is the 3.3.5a client's default look: the\n"
     "terrain's own baked shadows.", "", 0},
    {"shadowdistance", "Shadow distance", SettingKind::Float, 40, 500, 10, "Shadows", "",
     "How far away things still cast shadows, in yards. The shadow map\n"
     "covers this whole range, so a shorter distance also gives sharper\n"
     "shadows close to you.", "", 300, "shadows"},
    // Steps above the size the map has always been built at, which stays the
    // smallest and the default: 2048 a side on a desktop. Each step doubles
    // the side of every cascade's tile, held to 16384 for one cascade, 8192
    // for more, and to what the device can make
    // (Renderer::setShadowResolutionScale). Not in any preset: the top steps
    // are one to two gigabytes of video memory, and nobody should be handed
    // that by choosing Ultra. The memory in the tooltip counts both frames in
    // flight, as the renderer builds the atlas once for each.
    {"shadowresolution", "Shadow resolution", SettingKind::Enum, 0, 3, 1, "Shadows", "",
     "How finely each shadow cascade is drawn. Higher gives crisper\n"
     "shadow edges with fewer jagged steps. Each step doubles the side\n"
     "of every cascade's map and takes four times the video memory.\n"
     "With one cascade 4x is 8192 by 8192 on most machines, 512 MB,\n"
     "and 8x 16384 by 16384, 2 GB. Two cascades take twice that and\n"
     "three four times, and with more than one 8x is the same as 4x.",
     "Standard|2x|4x|8x", 0, "shadows"},
    // How many cascades the shadow distance is split into, each a map of its
    // own around the player (Renderer::setShadowCascadeCount). The index is
    // the count less one. Two by default: the ground the camera is near
    // gets a fine map of its own for twice the memory of one.
    {"shadowcascades", "Shadow cascades", SettingKind::Enum, 0, 2, 1, "Shadows", "",
     "How many maps the shadows are split into. The nearest covers the\n"
     "ground around you with fine detail and the farther ones the rest,\n"
     "so nearby shadows are much sharper. 1 is a single map over the whole\n"
     "shadow distance. More cascades take more video memory (see Shadow\n"
     "resolution), and every cascade draws the shadow casters again.",
     "1|2|3", 1, "shadows"},
    // The 3.3.5a client's own Shadow Quality (extShadowQuality), which its
    // Effects page carried; that page is not offered any more (user,
    // 2026-12-03), so the CVar is a row here. The renderer reads it once, as
    // it builds the shadow map (Renderer::initialize): the map's side, and
    // below 2 the painted terrain shadows and the round unit shadows.
    {"shadowquality", "Shadow quality", SettingKind::Enum, 0, 4, 1, "Shadows", "",
     "The 3.3.5a client's shadow quality: the shadow map's size,\n"
     "512 to 4096, and on the two lowest levels the round shadows under\n"
     "units. Takes effect the next time the game starts.",
     "Low|Fair|Good|High|Ultra", 2, "", "cvar:extShadowQuality"},

    // ------------------------------------------------------------------ Detail
    //
    // Its own page because the Graphics page is full: two columns of 384
    // pixels, which test_settings_panel_layout measures, and Graphics uses
    // most of them. These are the settings that describe how much of the
    // world is drawn rather than how it is lit.
    {"groundclutter", "Ground clutter", SettingKind::Int, 0, 150, 5, "Detail", "Ground cover",
     "How many small plants, tufts and stones are scattered over the\n"
     "ground, as a percentage of what the zone asks for. 100 is as\n"
     "designed; above it is denser than the 3.3.5a client drew.", "", 70},
    {"groundclutterdistance", "Ground clutter distance", SettingKind::Int, 70, 300, 10,
     "Detail", "",
     "How far out that clutter is drawn, in yards. Past this it simply\n"
     "is not there, so a short distance is a visible edge on open ground.", "", 70},

    {"normalmapping", "Surface bumps (normal mapping)", SettingKind::Bool, 0, 0, 0, "Detail", "Surfaces",
     "Light the stone, brick and wood of buildings by their surface\n"
     "texture, so they catch the light like the real material rather\n"
     "than flat paint. Not in the 3.3.5a client.", "", 0},
    {"normalmapstrength", "Bump strength", SettingKind::Float, 0, 2, 0.1f, "Detail", "",
     "How pronounced those surface bumps look. 1 is as the textures\n"
     "were made; higher exaggerates them.", "", 0.3f, "normalmapping"},
    // The textures under Surfaces rather than a heading of their own: with
    // "VL lamp rays" the Atmosphere rows ran 25 pixels past the foot
    // of this page's second column in the interface options, and one
    // heading fewer is what they need.
    {"texturefiltering", "Texture filtering", SettingKind::Enum, 0, 4, 1, "Detail", "",
     "How sharp textures stay when seen at a shallow angle - a road\n"
     "ahead, a floor underfoot. Costs little on any modern card, and\n"
     "applies to textures loaded from here on.",
     "Off|2x|4x|8x|16x", 4},
    // Off by default: a composited skin goes through an encoder and comes
    // back with BC1/BC3's loss - close, not the same. The DXT files that
    // stay in their own blocks are exact.
    {"texturecompression", "Texture compression", SettingKind::Bool, 0, 0, 0, "Detail", "",
     "Keep character textures compressed on the graphics card: the\n"
     "game's own DXT files as they are, and the skins the client\n"
     "paints together encoded the same way - a quarter to an eighth\n"
     "of the memory. Those skins lose a little detail. Applies to\n"
     "textures loaded from here on: everything after the next\n"
     "loading screen.", "", 0},

    {"particledensity", "Particle density", SettingKind::Int, 10, 100, 5, "Detail", "Effects",
     "How many particles a spell, fire or waterfall throws, as a\n"
     "percentage of what it asks for. Lower thins every effect at once.", "", 100},
    {"weatherdetail", "Weather", SettingKind::Enum, 0, 3, 1, "Detail", "",
     "How much of the rain, snow and sand is drawn: a tenth, a third,\n"
     "two thirds or all of it. The 3.3.5a client's weatherDensity,\n"
     "which starts at two thirds.",
     "Low|Fair|Good|High", 2},
    {"environmentdetail", "Object detail", SettingKind::Int, 50, 150, 5, "Detail", "",
     "How far out doodads - crates, bushes, lamps, fences - keep being\n"
     "drawn, as a percentage. Lower empties the middle distance first.", "", 100},

    // Its own switch rather than riding on fog thickness: the distance fog
    // is the zone's haze and costs nothing, this is a compute pass every
    // frame, and a player may want either without the other. Here, with the
    // other settings that trade frames for detail, while how thick the mist
    // is sits on the Graphics page beside the fog: both rows there put sharp
    // stars past the bottom of its second column, and both here put the
    // density slider thirty pixels past the bottom of this page's.
    // Named for what it looks like, key included: "volumetric" in either put
    // it first in a search for "volume", ahead of the master volume.
    {"lightshafts", "Light shafts and mist", SettingKind::Enum, 0, 3, 1,
     "Detail", "Atmosphere",
     "Mist that light moves through: the sun casts shafts past trees\n"
     "and buildings, and torches and lava glow in it. Higher settings\n"
     "are sharper and cost more; Low suits weaker hardware. Not in\n"
     "the 3.3.5a client, so off unless chosen.",
     "Off|Low|Medium|High", 0},
    // The light in the air itself (VolumetricLight): the sun's and the moon's
    // shafts through openings and the glow round lamps, in clear air and
    // from this frame alone - beside the mist above, which is a medium over
    // the whole view. Off by default: the 3.3.5a client has none, and off
    // records nothing. Three qualities, the march's size and its sample counts
    // (volumetric_light::budgetFor); Medium is High with at most 256 lamps.
    // Under the mist's row, the room left at the foot of this page's second
    // column.
    {"volumetriclight", "Volumetric light", SettingKind::Enum, 0, 3, 1,
     "Detail", "",
     "Light seen in the air: the sun's and the moon's shafts through\n"
     "gaps in trees, doors and windows, and the glow round torches,\n"
     "fires, lamps and lava. With ray tracing on, traced against the\n"
     "world. Low takes up to 128 lamps, Medium 256, High 512; Medium\n"
     "and High are sharper and cost more. Not in the 3.3.5a client.",
     "Off|Low|Medium|High", 0},
    // How many of a lamp's samples along a view ray ask whether the lamp is
    // in sight (volumetric_light::withLampRays): the rays toward the lamps
    // are nearly all of the volumetric light's cost (T699: 17 of 19 ms in
    // Dalaran at 4). 1 by default (user decision 2026-12-17); 4 is the
    // picture High drew before this row.
    {"vllamprays", "VL lamp rays", SettingKind::Int, 1, 5, 1,
     "Detail", "",
     "How many rays the volumetric light sends toward each lamp along\n"
     "a line of sight, to see whether the lamp is hidden. More shows\n"
     "shadows in a lamp's glow sooner and calmer; each costs about as\n"
     "much as the first. Default 1.",
     "", 1, "volumetriclight"},
    // The ray traced water (water_rt.glsli): with the ray traced lighting
    // on, water and ocean are this client's own - waves, the world in the
    // mirror and the bed through it, traced. Otherwise every liquid is the
    // original client's, its animated textures and the light's depth colours
    // (WaterRenderer's client path). A page of its own: Detail is full to the
    // bottom of both columns.
    {"rtwater", "Ray traced water", SettingKind::Bool, 0, 0, 0,
     "Water", "Water",
     "With ray tracing on: waves, the water's reflection and what lies\n"
     "under it traced through the world - the bed bent by the waves,\n"
     "darker and bluer with depth, the sky and the shore in the mirror.\n"
     "Off, or without ray tracing, the 3.3.5a client's water.", "", 1, "raytracedlighting"},
    // Bow waves and wakes behind what moves through the traced water
    // (water.frag's kelvinWake), from each unit's trail points.
    {"interactivewater", "Interactive water", SettingKind::Bool, 0, 0, 0,
     "Water", "Water",
     "On the ray traced water: a bow wave before every swimmer, wader and\n"
     "boat and a V of waves spreading behind it, the rings of many crossing\n"
     "one another. Costs a little more where crowds are in the water. Not\n"
     "in the 3.3.5a client.", "", 1, "rtwater"},
    {"rtswimwaves", "Swimming waves", SettingKind::Bool, 0, 0, 0,
     "Water", "",
     "On the ray traced water: small waves from a swimmer's arms and body\n"
     "where they move at the surface, and rings where rain falls on it\n"
     "(not under a roof).", "", 1, "rtwater"},
    // The waves' height and their closeness, of the traced water's own
    // (water.vert's Gerstner waves, water.frag's detail ripples). 100% is
    // half the height they were first made with, which the mirror showed
    // as a choppy sea on a still pond.
    {"rtwaveamp", "Wave amplitude (%)", SettingKind::Int, 0, 200, 5,
     "Water", "",
     "How high the ray traced water's waves stand: 0 is a still mirror,\n"
     "200 twice the default.", "", 100, "raytracedlighting&rtwater"},
    {"rtwavefreq", "Wave frequency (%)", SettingKind::Int, 25, 300, 5,
     "Water", "",
     "How close together the ray traced water's waves run: lower is\n"
     "long swells, higher short chop.", "", 100, "raytracedlighting&rtwater"},
    // Physics waves (wave_spectrum.hpp, water_waves.glsli): the waves of a
    // wind-sea spectrum (JONSWAP), each running at the speed deep water gives
    // its length, the open sea's fetch for an ocean and a lake's for the rest.
    // The amplitude slider scales them; the frequency slider does not apply,
    // the spectrum sets their lengths. Not in the 3.3.5a client.
    {"physwaves", "Physics-based waves", SettingKind::Bool, 0, 0, 0,
     "Water", "",
     "On the ray traced water: waves from a wind blowing over it, as a real\n"
     "sea's spectrum has them - long swells outrunning short chop, the open\n"
     "sea higher than a lake. The amplitude slider scales them; the wind\n"
     "speed below sets their size. Not in the 3.3.5a client.", "", 0, "raytracedlighting&rtwater"},
    {"physwind", "Wind speed (m/s)", SettingKind::Int, 1, 20, 1,
     "Water", "",
     "The wind the physics-based waves are raised by: a breeze of 3 leaves\n"
     "ripples, 7 a moderate sea, 15 and more a rough one.", "", 7,
     "raytracedlighting&rtwater&physwaves"},
    // Rain and storms roughen the water (wave_spectrum::weatherWaves): the
    // physics waves' wind up, the hand-made waves higher and quicker, a
    // thunderstorm far more than rain, eased in over some seconds. Not in
    // the 3.3.5a client.
    {"weatherwaves", "Weather wave strength (%)", SettingKind::Int, 0, 200, 5,
     "Water", "",
     "How much rough weather stirs the ray traced water up: rain a little,\n"
     "a storm a lot. 0 leaves the waves as they are, 200 twice the default.\n"
     "Not in the 3.3.5a client.", "", 100, "raytracedlighting&rtwater"},
    // Tessellated water (water.tesc, water.tese; water_tessellation.hpp): the
    // traced water's liquid grid, a vertex every 4 yards, cut by the GPU into
    // pieces of 0.3 yards within 20 yards of the camera, easing back to the
    // grid by 90. The short waves and the swimmers' rings and units' wakes
    // then move the surface there, not only its shading. No effect on a
    // device without tessellation shaders. Not in the 3.3.5a client.
    {"watertess", "Tessellated water", SettingKind::Bool, 0, 0, 0,
     "Water", "",
     "On the ray traced water: the surface near the camera cut finer by\n"
     "the GPU, so short waves, swimmers' rings and the wakes of units\n"
     "raise and lower it, not only its shading. Not on every GPU.\n"
     "Not in the 3.3.5a client.", "", 1, "raytracedlighting&rtwater"},
    // How finely (water_tessellation.hpp's densityFromPercent): 100 the cut
    // above, lower pieces proportionally longer, higher shorter.
    {"watertessdensity", "Water tessellation (%)", SettingKind::Int, 25, 200, 5,
     "Water", "",
     "How finely the tessellated water is cut: 100 is the default, 50\n"
     "pieces twice as long (cheaper, the short waves flatter), 200 half\n"
     "as long (dearer). Not in the 3.3.5a client.", "", 100,
     "raytracedlighting&rtwater&watertess"},
    // Shore waves (shallow_water.hpp, water_waves.glsli): the ground's water
    // knows the depth to the bed under it, and the waves feel it - slower and
    // shorter as it shallows, higher (shoaling), turned to come in square to
    // the beach (refraction), breaking at 0.78 of the depth (McCowan), dying
    // away at the waterline - with white surf where they break, the foam they
    // leave, and a rim where the run-up turns; and the swash, the level at the
    // shore rising and falling with the wave groups, so the waterline creeps
    // up the beach and back (shallow_water.hpp's SwashSum). Not in the
    // original client.
    {"shorewaves", "Shore surf & whitewater", SettingKind::Bool, 0, 0, 0,
     "Water", "",
     "On the ray traced water: waves slow, steepen and turn to the beach\n"
     "as the water shallows, and break in white surf where it is too\n"
     "shallow to hold them, more of it in a storm. The waterline creeps\n"
     "up the beach and back as the waves come in.\n"
     "Not in the 3.3.5a client.", "", 1, "raytracedlighting&rtwater"},
    // Riding the waves (wave_surface.hpp, Renderer::updateWaveRide): the
    // traced water's waves are the GPU's alone, so what swims or floats on
    // it stayed at the map's flat level while they rose and fell round it.
    // Swimmers near the surface (the character and other units out to 150
    // yards) and ships floating at the water's level are drawn on the waves,
    // eased and leant a little with them, and the camera rides with the
    // character. Drawn only: the movement, the swim state, the collision and
    // the position sent to the server keep the flat level. Not in the
    // original client.
    {"ridewaves", "Ride the waves", SettingKind::Bool, 0, 0, 0,
     "Water", "",
     "On the ray traced water: swimmers, floating ships and the camera\n"
     "rise and fall with the waves instead of staying at the flat water\n"
     "level. Only how they are drawn: where the game and the server have\n"
     "them is unchanged. Not in the 3.3.5a client.", "", 1, "raytracedlighting&rtwater"},
    // The client's own 'specular' option, not an extra: its cvar registered,
    // default "0", whose the client sets world flag 0x8000000 "on restart". Off
    // in every preset: the exe has none, only the hardware rows of
    // VideoHardware.dbc. Here beside the water because the water is most of
    // what it changes.
    {"specular", "Specular highlights", SettingKind::Bool, 0, 0, 0,
     "Water", "Lighting",
     "The 3.3.5a client's Specular option: the sun glints off water\n"
     "and off the ground textures made to shine. Takes effect the next\n"
     "time the game starts, as in the 3.3.5a client.", "", 0},

    // Off by default: the compute tracer is what most machines get, and it
    // costs real frames. One row rather than three switches, because each
    // term builds on the previous one's rays. A page of its own because
    // Graphics and Detail are both full to the bottom of their columns.
    {"raytracedlighting", "Ray traced lighting", SettingKind::Enum, 0, 3, 1,
     "Ray Tracing", "Lighting",
     "Traces rays against the world for the shadows of the sun and\n"
     "the moon, the darkening in corners and crevices, and light\n"
     "bounced off the ground and walls. Uses the graphics card's ray\n"
     "tracing where it has it and a compute path where it does not;\n"
     "each step costs frame rate, the compute path more.\n"
     "Characters still cast shadows from the shadow map.",
     "Off|Sun shadows|Shadows and occlusion|Shadows, occlusion and bounce light", 0},
    // The trace's size per axis in percent of the render size (user,
    // 2026-12-03; it replaced the full-resolution switch). 50 is the half
    // resolution the trace has always run at by default, 100 every pixel.
    {"rttracescale", "Trace resolution (%)", SettingKind::Int, 10, 100, 1,
     "Ray Tracing", "",
     "How finely the lighting is traced, in percent of the picture's\n"
     "size on each axis. 50 traces one point in four (the default),\n"
     "100 every pixel at about four times the cost; lower values cost\n"
     "less and blur the traced light and shadow. Thin leaves, grass,\n"
     "poles and edges get their own traced light the higher it is.", "", 50},
    // Off is the wrap the lamps have anyway (rt_lamp_wrap.hpp); on wraps them
    // twice as far, for a flatter, softer lamp light.
    {"rtroomsun", "Sun into rooms", SettingKind::Bool, 0, 0, 0,
     "Ray Tracing", "",
     "Where the sun really reaches through a door or a gap, a sunlit\n"
     "patch on what is inside, with its shadows. Rooms with no line to\n"
     "the sun stay as painted. Not in the 3.3.5a client.", "", 1, "raytracedlighting"},
    {"rtsoftlamps", "Softer lamp light", SettingKind::Bool, 0, 0, 0,
     "Ray Tracing", "",
     "Torches, candles and lamps light a little further round what\n"
     "they shine on: softer, flatter lamp light, and the faces just\n"
     "turned away from a low candle - the bevel of a step, a curb -\n"
     "lit a little instead of dark.", "", 0, "raytracedlighting"},
    // Every traced point light by the inverse square of its distance, from a
    // core the size of its full-strength window, to nothing at its reach
    // (rtLightFalloff in rt_trace.comp, rt_lights::realisticAttenuation).
    {"rtrealisticfalloff", "Realistic light falloff", SettingKind::Bool, 0, 0, 0,
     "Ray Tracing", "",
     "Every light - lamps, fires, torches, building lights, glows and\n"
     "sparks - fades with the square of the distance, as real light\n"
     "does: bright close to it, a long soft tail, no edge where its\n"
     "reach ends. Off: full strength out to a set radius, then a short\n"
     "fade to its reach. Not in the 3.3.5a client.", "", 0, "raytracedlighting"},
    // A floor on what the tracing darkens a surface to (rt_min_brightness.hpp):
    // 0 the tracing as it always was.
    {"rtminbrightness", "Minimum brightness (%)", SettingKind::Int, 0, 50, 1,
     "Ray Tracing", "",
     "The least of its brightness without ray tracing a surface keeps\n"
     "where the traced shadows, occlusion and a room's shade together\n"
     "would take it to black. Lit places are unchanged; only the\n"
     "near-black corners are lifted. 0 lets them go fully dark.", "", 0, "raytracedlighting"},
    // The eye adaptation under the traced lighting (eye_adaptation.hpp):
    // how far it may lift a dark view, and how slowly it follows. The
    // defaults are how it has always been; 0 is the original's picture.
    {"rteyebrighten", "Eye adaptation: brightening (%)", SettingKind::Int, 0, 100, 5,
     "Ray Tracing", "Eye adaptation",
     "How much brighter the picture may get when the view is dark,\n"
     "as the eye adjusts: 30 is up to 1.3 times as bright, 100 twice.\n"
     "A glaring view is taken down a little with it. 0 turns the\n"
     "adjustment off: the picture as the 3.3.5a client has it.", "", 30, "raytracedlighting"},
    {"rteyeseconds", "Eye adaptation: time (seconds)", SettingKind::Float, 0.5f, 20, 0.5f,
     "Ray Tracing", "",
     "How long the eye takes to adjust to a darker view. To a\n"
     "brighter one it is five times quicker (2.5 s here is 0.5 s\n"
     "there). Longer turns the change into a slow fade.", "", 2.5f, "raytracedlighting"},
    {"rteyesensitivity", "Eye adaptation: sensitivity (%)", SettingKind::Int, 0, 100, 5,
     "Ray Tracing", "",
     "How soon the picture is brightened or darkened: how far a view\n"
     "may be from daylight before the eye adjusts. 0 leaves a wide\n"
     "range alone, as it has always been; higher adjusts smaller\n"
     "differences; 100 adjusts every view toward the middle.", "", 0, "raytracedlighting"},
    // Rays a pixel, one setting a kind (rt_rays.hpp): 1 is the trace as it
    // always ran; each more is another ray of that kind a pixel, averaged.
    {"rtsunrays", "Rays a pixel: sun shadows", SettingKind::Int, 1, 5, 1,
     "Ray Tracing", "Rays a pixel",
     "More rays toward the sun for each pixel: smoother sun shadows\n"
     "and edges, less shimmer while moving. Each ray adds the cost\n"
     "of the sun's shadows again.", "", 1, "raytracedlighting"},
    {"rtaorays", "Rays a pixel: occlusion", SettingKind::Int, 1, 5, 1,
     "Ray Tracing", "",
     "More rays for the darkening in corners and crevices (ambient\n"
     "occlusion): less grain in it. Each ray adds its cost again.", "", 1, "raytracedlighting"},
    {"rtpointrays", "Rays a pixel: torch and lamp shadows", SettingKind::Int, 1, 5, 1,
     "Ray Tracing", "",
     "More rays toward the torches, lamps and glowing things near\n"
     "each pixel: steadier shadows where several lights overlap.\n"
     "Each ray adds the cost of those shadows again.", "", 1, "raytracedlighting"},
    {"rtbouncerays", "Rays a direction: bounced light", SettingKind::Int, 1, 5, 1,
     "Ray Tracing", "",
     "More rays for each direction of the light probes that carry\n"
     "the bounced light: less flicker in it as the view moves. Each\n"
     "ray adds the cost of the probes' tracing again.", "", 1, "raytracedlighting"},

    // ------------------------------------------------------- Debug Graphics
    // The lighting's parts, to look at one at a time and to set by hand
    // (Renderer::LightingTune). 100 is each part as it comes; the defaults
    // are the user's tuned look (some lamps and fires stronger and farther
    // reaching, building lights and glow weaker, darker interiors and
    // shadows). Two pages, as one does not fit in two columns.
    {"dbgview", "Show instead of the picture", SettingKind::Enum, 0, 19, 1, "Debug Graphics", "View",
     "Replace the picture with one part of the ray traced lighting.\n"
     "The traced views work in every ray tracing mode; the probe views\n"
     "need Shadows, occlusion and bounce light; what a building's baked\n"
     "light colours - its rooms, their furniture, who stands on their\n"
     "floors - takes no probe light and shows as it is. Nothing with ray\n"
     "tracing off. The history length is green where a surface has been traced\n"
     "over many frames and red where it starts afresh; the next view is\n"
     "green where a pixel found its own surface in the\n"
     "trace and red where it is lit as without the tracing. The baked\n"
     "shade is white where a building's painted colour shows as painted,\n"
     "cyan where its lamps' shadows darken it, red where its room's light\n"
     "does, and dark blue where nothing is painted. The point light\n"
     "added is what the lamps add on top of each surface; the baked colour\n"
     "factor what its painted light is scaled by (grey; white as painted,\n"
     "red where nothing is painted). The kind of each light draws every\n"
     "lamp's light in the colour of what gave it - fire, lamp, glow,\n"
     "building, unit, model, particles - with a dot at each light and a\n"
     "legend naming the colours. The ray traced water's views show its\n"
     "reflection alone, what comes through it alone, and each of the two\n"
     "as traced - not the picture's own colour where it is on screen.\n"
     "Volumetric light only shows the light the volumetric light adds,\n"
     "over black and ten times as bright so its faint light shows (1%\n"
     "of white shows as 10%), bright light brought softly under white;\n"
     "the interface and the minimap stay; nothing with the volumetric\n"
     "light off (Details). WOWEE_GI_DEBUG, when set, wins.",
     "Off|Probe light ratio (grey = open field)|Probe irradiance|Ambient with the probes|"
     "Probe cascades|Traced sun visibility|Point lights' light|Traced occlusion|"
     "Traced history length|How each pixel found its traced surface|Baked shade|Depth edges|"
     "Point light added|Baked colour factor|Kind of each light|"
     "Ray traced water: reflection|Ray traced water: what comes through|"
     "Ray traced water: reflection, traced only|Volumetric light only (x10)|"
     "Ray traced water: what comes through, traced only", 0},
    {"dbgsplitrt", "Split: left half ray traced", SettingKind::Bool, 0, 0, 0, "Debug Graphics", "",
     "Draw the left half of the picture with the ray traced lighting\n"
     "and the right half as without it, to compare the two side by\n"
     "side. Not in the 3.3.5a client.", "", 0},
    {"dbgambient", "Ambient light (%)", SettingKind::Int, 0, 300, 5, "Debug Graphics", "Light",
     "The zone's ambient light, the base every surface starts from\n"
     "before the sun and the lamps. 100 is the zone's own.", "", 100},
    {"dbgsun", "Sun light (%)", SettingKind::Int, 0, 300, 5, "Debug Graphics", "",
     "The sun's or the moon's direct light. 100 is the zone's own.", "", 100},
    {"dbgbakedlight", "Baked light (%)", SettingKind::Int, 0, 300, 5, "Debug Graphics", "",
     "The light painted into the world: a building interior's vertex\n"
     "colours, its doodads' colours and the floor colour units inside\n"
     "take. 100 is as painted.", "", 100},
    {"dbgpointlights", "Torches and lamps, ray traced (%)", SettingKind::Int, 0, 300, 5, "Debug Graphics", "",
     "The light the torches, fires, lamps and lanterns add under the\n"
     "ray traced lighting. 100 is their own.", "", 100},
    {"dbgbounce", "Bounced light, ray traced (%)", SettingKind::Int, 0, 200, 5, "Debug Graphics", "",
     "How far the probes' bounced light darkens shaded places and\n"
     "lifts lit ones (Shadows, occlusion and bounce light). 0 leaves\n"
     "the flat ambient.", "", 50},
    {"dbginteriorbase", "Inside, unlit by lamps (%)", SettingKind::Int, 0, 100, 5, "Debug Graphics", "Interiors, ray traced",
     "How much of a room's painted light shows where no lamp's light\n"
     "reaches: walls, floors, the things and people in it. Where the\n"
     "lamps shine fully all of it shows. 100 is as painted.", "", 20},
    {"dbginteriorfullat", "Inside, lamp light for full colour (%)", SettingKind::Int, 5, 300, 5, "Debug Graphics", "",
     "How bright the lamps' traced light must be for a room's painted\n"
     "light to show in full. Lower lights more of the room.", "", 100},
    // Where the lamps light a surface by its face rather than its own
    // normal (rt_normal_blend.hpp).
    {"rtnormalkeep", "Normal blend: keep own normal up to (degrees)", SettingKind::Int, 0, 90, 1,
     "Debug Graphics", "",
     "Lamps light a surface by its own (smoothed, bumped) normal while it\n"
     "leans at most this far from the surface's real face: round pillars,\n"
     "arches and characters stay smooth. Past it the face takes over.", "", rendering::kNormalBlendKeepDefault,
     "raytracedlighting"},
    {"rtnormalface", "Normal blend: face normal from (degrees)", SettingKind::Int, 0, 90, 1,
     "Debug Graphics", "",
     "Past this angle from its face a surface is lit by the face alone, so a\n"
     "floor whose normals were smoothed with the walls does not go dark in\n"
     "patches. Between the two a smooth blend; never less than the first.", "", rendering::kNormalBlendFaceDefault,
     "raytracedlighting"},
    {"dbgtimeoverride", "Use this time of day", SettingKind::Bool, 0, 0, 0, "Debug Time", "Time of day",
     "Light the world at the time below instead of the server's.\n"
     "Only what is drawn; the server's clock is left alone.", "", 0},
    {"dbgtime", "Time of day (hours)", SettingKind::Float, 0, 24, 0.25f, "Debug Time", "",
     "The time of day the world is lit at while the switch above\n"
     "is on: 0 and 24 are midnight, 12 is noon.", "", 19.25f},
    {"dbgmodellightintensity", "Model lights: intensity (%)", SettingKind::Float, 0.001f, 1000, 0.001f, "Debug Lights", "Intensity and reach",
     "The lights model files carry: braziers, crystals, spell\n"
     "effects on objects.\n"
     "Ray traced. 100 is its own.", "", 100},
    {"dbgmodellightreach", "Model lights: reach (%)", SettingKind::Int, 100, 1000, 10, "Debug Lights", "",
     "How far its light reaches: where the falloff starts and ends.\n"
     "Ray traced. 100 is its own.", "", 150},
    {"dbgfirelightintensity", "Fires: intensity (%)", SettingKind::Float, 0.001f, 1000, 0.001f, "Debug Lights", "",
     "Fires, braziers and torches whose files carry no light: a\n"
     "warm flickering light added at their flame.\n"
     "Ray traced. 100 is its own.", "", 100},
    {"dbgfirelightreach", "Fires: reach (%)", SettingKind::Int, 100, 1000, 10, "Debug Lights", "",
     "How far its light reaches: where the falloff starts and ends.\n"
     "Ray traced. 100 is its own.", "", 150},
    {"dbglamplightintensity", "Lamps and lanterns: intensity (%)", SettingKind::Float, 0.001f, 1000, 0.001f, "Debug Lights", "",
     "Street lamps, lanterns and sconces whose files carry no\n"
     "light, lit at every hour.\n"
     "Ray traced. 100 is its own.", "", 100},
    {"dbglamplightreach", "Lamps and lanterns: reach (%)", SettingKind::Int, 100, 1000, 10, "Debug Lights", "",
     "How far its light reaches: where the falloff starts and ends.\n"
     "Ray traced. 100 is its own.", "", 150},
    {"dbgbuildinglightintensity", "Building lights: intensity (%)", SettingKind::Float, 0.001f, 1000, 0.001f, "Debug Lights", "",
     "A building's own lamps (WMO lights). Its walls and floors\n"
     "hold their light already; the rest takes it from the tracing.\n"
     "Ray traced. 100 is its own.", "", 30},
    {"dbgbuildinglightreach", "Building lights: reach (%)", SettingKind::Int, 100, 1000, 10, "Debug Lights", "",
     "How far its light reaches: where the falloff starts and ends.\n"
     "Ray traced. 100 is its own.", "", 100},
    {"dbgunitlightintensity", "Unit lights: intensity (%)", SettingKind::Float, 0.001f, 1000, 0.001f, "Debug Lights", "",
     "The lights of spell effects and models on characters and\n"
     "creatures.\n"
     "Ray traced. 100 is its own.", "", 100},
    {"dbgunitlightreach", "Unit lights: reach (%)", SettingKind::Int, 100, 1000, 10, "Debug Lights", "",
     "How far its light reaches: where the falloff starts and ends.\n"
     "Ray traced. 100 is its own.", "", 100},
    {"dbgmaxlight", "Maximum light (%)", SettingKind::Int, 10, 1000, 10, "Debug Lights", "Limit",
     "The most light the traced lights together may add to any one\n"
     "place: every lamp, fire, glow and lava reaching it, summed and\n"
     "held to this, its colour kept. 100 is a full white light's\n"
     "worth over what is painted there, the default. 1000 is no\n"
     "limit.", "", 100},
    {"dbglightcountlimit", "Light count limit", SettingKind::Int, 8, 2048, 8, "Debug Lights", "",
     "How many point lights the trace keeps at most each frame. Past\n"
     "it a crowded view keeps the most important near the camera, and a\n"
     "light can drop out as the camera moves. More costs trace time.\n"
     "512 is the default.", "", 512},
    {"rtpointselfshadow", "Point light self-shadowing", SettingKind::Bool, 0, 0, 0,
     "Debug Lights", "",
     "A lamp, torch or brazier is shadowed by its own model too: its\n"
     "bowl, its frame and its bars cast shadows of its light. Only its\n"
     "faces turned toward the light do, so a light inside a lantern\n"
     "still shines out through the lantern's glass. Not in the\n"
     "original client.", "", 0, "raytracedlighting"},
    // The volumetric light's three terms (Details, "Volumetric light"), each
    // a percent of its scatter as volumetric_light::scatterFor has it
    // (volumetric_light::tunedScatter): 100 is the base. 200 by default
    // (user 2026-11-27), up to 1000 (user 2026-12-09; 400 before).
    {"dbgvlsun", "Volumetric light: sun (%)", SettingKind::Int, 0, 1000, 5, "Debug Glow", "Volumetric light",
     "How much light the sun gives the air with the volumetric light\n"
     "on (Details). 100 the base, 0 none, 1000 ten times. Default 200.", "", 200, "volumetriclight"},
    {"dbgvlmoon", "Volumetric light: moon (%)", SettingKind::Int, 0, 1000, 5, "Debug Glow", "",
     "How much light the moon gives the air with the volumetric light\n"
     "on (Details). 100 the base, 0 none, 1000 ten times. Default 200.", "", 200, "volumetriclight"},
    {"dbgvllights", "Volumetric light: lights (%)", SettingKind::Int, 0, 1000, 5, "Debug Glow", "",
     "How much light lamps, fires and lava give the air around them\n"
     "with the volumetric light on (Details). 100 the base, 0 none,\n"
     "1000 ten times. Default 500.", "", 500, "volumetriclight"},
    // How many frames the volumetric light's history averages over
    // (volumetric_light::historyWeight; user 2026-11-27: five were too few).
    {"dbgvlhistory", "Volumetric light: smoothing (frames)", SettingKind::Int, 1, 60, 1, "Debug Glow", "",
     "Over how many frames the volumetric light is averaged: more is\n"
     "calmer and less grainy, but a lamp that moves or flickers takes\n"
     "longer to show it. 1 is no smoothing. Starts afresh after a\n"
     "teleport, a cut or a loading screen. Default 20.", "", 20, "volumetriclight"},
    {"dbgemissivelightintensity", "Glowing surfaces: intensity (%)", SettingKind::Float, 0.001f, 1000, 0.001f, "Debug Glow", "What glows",
     "What glows of models and buildings: lamp glass, glow cards,\n"
     "lava, crystals, glowing batches.\n"
     "Ray traced. 100 is its own.", "", 30},
    {"dbgemissivelightreach", "Glowing surfaces: reach (%)", SettingKind::Int, 100, 1000, 10, "Debug Glow", "",
     "How far its light reaches: where the falloff starts and ends.\n"
     "Ray traced. 100 is its own.", "", 100},
    {"dbgparticlelightintensity", "Particles: intensity (%)", SettingKind::Float, 0.001f, 1000, 0.001f, "Debug Glow", "",
     "Particle effects that glow - spells, flames, candles - one\n"
     "light per emitter at the middle of its particles.\n"
     "Ray traced. 100 is its own.", "", 110},
    // How much of a glow card's bone pulse and of a fire's flicker the traced
    // light keeps (rt_glow_pulse.hpp scaledPulse, rt_lights::fireLight).
    {"dbgglowpulse", "Glow pulse strength (%)", SettingKind::Int, 0, 300, 10, "Debug Glow", "",
     "How strongly a pulsing glow's light swells and fades with it - a\n"
     "street lamp's halo, a torch's glow. 100 as the model pulses, 0 a\n"
     "steady light, 300 three times the swing. Ray traced.", "", 100, "raytracedlighting"},
    {"dbgfireflicker", "Fire flicker strength (%)", SettingKind::Int, 0, 300, 10, "Debug Glow", "",
     "How strongly a fire's light flickers - a brazier's, a bonfire's,\n"
     "a torch's with no light of its own. 100 as it is, 0 a steady\n"
     "light, 300 three times the swing. Ray traced.", "", 100, "raytracedlighting"},
    {"dbgmodelflicker", "Model light flicker strength (%)", SettingKind::Int, 0, 300, 10, "Debug Glow", "",
     "How strongly a model's own light flickers as its file animates it -\n"
     "a brazier's, a fire pit's, a guard tower's. 100 as the model has\n"
     "it, 0 its average, 300 three times the swing. Ray traced.", "", 100, "raytracedlighting"},
    {"dbgglowanim", "Glow colour animation strength (%)", SettingKind::Int, 0, 300, 10, "Debug Glow", "",
     "How strongly the light of a glow whose colour or transparency the\n"
     "model animates follows it. 100 as the model has it, 0 its average,\n"
     "300 three times the swing. Ray traced.", "", 100, "raytracedlighting"},
    {"dbgparticlelightreach", "Particles: reach (%)", SettingKind::Int, 100, 1000, 10, "Debug Glow", "",
     "How far its light reaches: where the falloff starts and ends.\n"
     "Ray traced. 100 is its own.", "", 150},
    // One emitter's glow as several lights along its particles' mean path
    // (rt_particle_lights.hpp), together as bright as the one.
    {"rtparticlelights", "Point lights per particle light", SettingKind::Int, 1, 10, 1, "Debug Glow", "",
     "How many lights one emitter's sparks or flames give: 1 is one\n"
     "light where its particles are on average halfway through their\n"
     "life; more spread along their way from the emitter to where they\n"
     "fade, the first the strongest, all together as bright as one.\n"
     "A model's own light that burns with its particles - a brazier's,\n"
     "a lamp's flame - is placed the same way along its flames.\n"
     "More costs trace time. Not in the 3.3.5a client.", "", 1,
     "raytracedlighting"},

    {"dbgshadowdarkness", "Shadow darkness, ray traced (%)", SettingKind::Int, 0, 100, 5, "Debug Shadows", "Ray traced",
     "How much of the light a shadow takes where the ray tracing has a\n"
     "result. Without it the client's own 30% applies.", "", 70},
    {"rtunitselfshadow", "Unit self-shadowing", SettingKind::Bool, 0, 0, 0,
     "Debug Shadows", "",
     "A character's or creature's own body shadows itself: an arm\n"
     "over its chest, its head over its shoulders, for the sun and\n"
     "for torches and lamps alike. Off, a body never shadows itself,\n"
     "as in the 3.3.5a client.", "", 0, "raytracedlighting"},
    {"dbgtracedsunshadow", "Sun shadows, traced (%)", SettingKind::Int, 0, 100, 5, "Debug Shadows", "",
     "How much of the traced sun shadows shows. Units near you cast\n"
     "theirs through the shadow map instead.", "", 100},
    {"dbgpointshadow", "Torch and lamp shadows (%)", SettingKind::Int, 0, 100, 5, "Debug Shadows", "",
     "How much of the shadows the torches and lamps cast shows.", "", 70},
    {"dbgbakedlampshadow", "Lamp shadows on painted light (%)", SettingKind::Int, 0, 100, 5, "Debug Shadows", "",
     "How much of an interior's painted light a lamp's shadow takes\n"
     "where that lamp alone lights it.", "", 100},
    {"dbgocclusion", "Ambient occlusion (%)", SettingKind::Int, 0, 100, 5, "Debug Shadows", "",
     "How much of the traced darkening in corners and crevices shows.", "", 100},
    {"dbgmapsunshadow", "Sun shadows, shadow map (%)", SettingKind::Int, 0, 100, 5, "Debug Shadows", "Always",
     "How much of the shadow map's sun shadows shows, with the ray\n"
     "tracing on or off. They hold the units' shadows and their own.", "", 100},
    {"dbgterrainshadow", "Terrain painted shadows (%)", SettingKind::Int, 0, 200, 5, "Debug Shadows", "",
     "The shadows painted into the ground under trees and buildings\n"
     "(and the grass on it). 100 is how the client draws them; they show\n"
     "only with dynamic shadows off, the shadow map taking their place.", "", 100, "shadows=0"},
    {"dbgblobshadow", "Round unit shadows (%)", SettingKind::Int, 0, 100, 5, "Debug Shadows", "",
     "The round shadows under units with shadows and ray tracing off.", "", 100},

    // --------------------------------------------------------------- Upscaling
    // "upscaler", not the "upscaling" it replaced: a saved upscaling_mode=2
    // was FSR 2.2, and the same 2 here is XeSS (SettingsPanel::upscalerFromSaved).
    // A saved 3, the retired FSR 1, is read as FSR 3.1 (upscalerFromSaved).
    {"upscaler", "Upscaling", SettingKind::Enum, 0, 2, 1, "Upscaling", "Mode",
     "Draw the world smaller, then scale it up to fill your screen,\n"
     "for more frames a second. FSR 3.1 (AMD's) and XeSS (Intel's)\n"
     "rebuild detail from earlier frames: sharper and steadier, and at\n"
     "native resolution they only smooth edges. All work with MSAA and\n"
     "FXAA.",
     "Off|FSR 3.1|XeSS", 0},
    {"fsrquality", "Render resolution", SettingKind::Enum, 0, 3, 1, "Upscaling", "",
     "How large the world is drawn before upscaling, as a share of your\n"
     "screen. Smaller is faster and softer. Native keeps full size and\n"
     "uses the upscaler for its edge smoothing alone.",
     "Ultra Quality (77%)|Quality (67%)|Balanced (59%)|Native (100%)", 3, "upscaler!=0"},
    // XeSS has no sharpening of its own.
    {"fsrsharpness", "Sharpening", SettingKind::Float, 0, 2, 0.1f, "Upscaling", "",
     "Sharpening applied after the upscale. Raise it if the picture\n"
     "reads soft; too far and edges grow bright halos.", "", 1.6f, "upscaler!=0&upscaler!=2"},
    // Greyed with the reason where AMD's swap chain cannot run
    // (Renderer::frameGenerationUnavailableReason): not on Windows, too few
    // graphics queues, or it failed to start.
    {"framegen", "Frame generation", SettingKind::Bool, 0, 0, 0, "Upscaling", "",
     "AMD FSR 3: a frame generated between each two drawn ones, for a\n"
     "smoother picture at the same cost. The interface is laid over every\n"
     "frame as drawn, so it stays sharp. With or without an upscaler.\n"
     "Adds about a frame of latency; best from 60 frames a second up.",
     "", 0},
    // Their own category, which the interface's options panel turns into its
    // own page. They belong beside ground clutter under Graphics, but that
    // page is full - two rows pushed lens flare and sharp stars off the bottom
    // of its second column, which test_settings_panel_layout catches - and a
    // setting a player cannot find is not a setting.
    {"grassenabled", "Grass (experimental)", SettingKind::Bool, 0, 0, 0,
     "Grass", "Ground cover (experimental)",
     "Grow grass from the terrain's own ground-effect data, bending in\n"
     "the wind and parting as you walk through it. Experimental: it\n"
     "costs time on the main thread as you move and has known faults.", "", 0},
    {"grassdensity", "Grass density", SettingKind::Float, 0, 300, 5, "Grass", "",
     "How much grass grows, as a percentage of what the terrain asks\n"
     "for. 100 is as designed.", "", 100, "grassenabled"},
    {"grassheight", "Grass height", SettingKind::Float, 50, 300, 5, "Grass", "",
     "How tall the blades grow, as a percentage. Taller grass shows\n"
     "the wind crossing it more.", "", 100, "grassenabled"},
    {"grassdistance", "Grass distance", SettingKind::Float, 30, 2000, 5, "Grass", "",
     "How far out grass is drawn, in yards. Beyond 45 the field thins\n"
     "with distance and each blade fades in as you ride toward it.\n"
     "Farther costs more each time you move.", "", 150, "grassenabled"},

    // ----------------------------------------------------------------- Display
    {"fullscreen", "Fullscreen", SettingKind::Bool, 0, 0, 0, "Display", "Screen",
     "Fill the screen instead of running in a window. Applies the next\n"
     "time the window is rebuilt, or at the next start.", "", 0},
    {"vsync", "Vertical sync", SettingKind::Bool, 0, 0, 0, "Display", "",
     "Show each frame in step with the display. Removes tearing and\n"
     "caps the frame rate at the display's refresh rate.", "", 1},
    {"framecap", "Frame rate limit", SettingKind::Enum, 0, 6, 1, "Display", "",
     "The most frames drawn each second - the fps cap. Unlimited runs\n"
     "the hardware flat out, which on a laptop means heat and fan noise\n"
     "for frames nobody sees. Vertical sync already caps at the display's\n"
     "rate; use this to cap below it.",
     "Unlimited|30|60|90|120|144|240", 0},
    {"mapwindow", "Map in its own window", SettingKind::Bool, 0, 0, 0, "Display", "",
     "The world map in a window of its own, to put on a second monitor.\n"
     "It follows your zone and can be browsed; left alone, it comes back\n"
     "to where you are. Drag it where you want it - it opens there again.",
     "", 0},
    {"brightness", "Brightness", SettingKind::Int, 0, 100, 5, "Display", "",
     "How bright the picture is. 50 leaves it as the zone was lit; below\n"
     "darkens and above lifts the shadows. The game's own panel called\n"
     "this gamma and reached the same value.", "", 50},
    // Gamma, on the game's own panel, is this same value on another scale -
    // GetGamma answers it divided by 50 - and both end in SetGamma, so the
    // two cannot disagree whichever a player reaches for.
    {"screenglow", "Full-screen glow", SettingKind::Bool, 0, 0, 0, "Display", "",
     "A soft bloom over the bright parts of the picture, as strong as\n"
     "the zone's light asks for. The 3.3.5a client's ffxGlow, on by\n"
     "default.", "", 1},
    // The 3.3.5a client's ffxDeath, off its Effects page (user,
    // 2026-12-03): the renderer reads the CVar as a ghost's world is drawn.
    {"deatheffect", "Death effect", SettingKind::Bool, 0, 0, 0, "Display", "",
     "While you are a ghost the world is drawn grey, as the original\n"
     "client's death effect (ffxDeath). Off, a ghost sees it in colour.",
     "", 1, "", "cvar:ffxDeath"},
    // The rest of the 3.3.5a client's Effects page - terrain detail
    // (TerrainMip / shadowLevel), texture resolution (BaseMip), player
    // texture detail (componentTextureLevel) and projected textures - has no
    // row: this renderer reads none of them, and an option that does nothing
    // is not offered (user, 2026-12-03). The CVars stay registered for the
    // interface and addons that read them.
    // Not the client's, which filters every magnified texture bilinearly -
    // the first choice. Smooth, the default, only changes a texture seen up
    // close, where one texel covers several pixels.
    {"texturemagnification", "Close-up filtering", SettingKind::Enum, 0, 1, 1, "Display", "",
     "How a texture looks when you are close enough that its pixels\n"
     "show. Bilinear is the original game's; Smooth rounds the blocky\n"
     "steps away. Costs a little on close-up surfaces. The Low preset\n"
     "and phones always draw Bilinear.",
     "Bilinear|Smooth", 1},
    // The interface scale off the 3.3.5a client's Resolution page, now
    // that the page is not offered (user, 2026-12-03). Kept as its CVars:
    // SetCVar applies them to the interface (useUiScale off is the client's
    // own scale for the screen). The page's range was 0.64 to 1; the
    // ceiling is 2.0 by the user's decision (2026-12-03,
    // WidgetTree::kMaxUserScale).
    {"useuiscale", "Use interface scale", SettingKind::Bool, 0, 0, 0, "Display", "Interface scale",
     "Scale the game's interface by the value below. Off, it takes\n"
     "the size the game picks for the screen.", "", 0, "", "cvar:useUiScale"},
    {"uiscale", "Interface scale", SettingKind::Float, 0.64f, 2.0f, 0.01f, "Display", "",
     "How large the game's interface is drawn, as the original\n"
     "client's interface scale (uiscale).", "", 1, "useuiscale", "cvar:uiscale"},

    // ------------------------------------------------------------------ Camera
    // Vertical, as the projection takes it. The client's is fixed: its camera
    // holds pi/2 and the world projection takes 0.6 of that, 54 degrees, at
    // every window shape - a wider window sees more to the sides, not less
    // above and below.
    {"fov", "Field of view", SettingKind::Float, 45, 110, 1, "Camera", "View",
     "How tall a view the camera takes, in degrees. 54 is what the\n"
     "original client shows; wider fits more in and stretches the edges.", "", 54},
    // The client shakes the camera for spell effects and for thunderstorms, and
    // there was no control over it. There would not have been in 2004 - the
    // idea that this is something to offer is newer than the game - and it is
    // standard now, because for some people it is the difference between
    // playing and feeling ill. Defaults to the full amount, so nobody's picture
    // changes until they ask.
    {"camerashake", "Camera shake", SettingKind::Float, 0, 1, 0.05f, "Camera", "",
     "How much the view moves on its own: spell effects, thunder, and\n"
     "the sway while drunk. 0 stops it. Walking crooked while drunk is\n"
     "not affected - that happens to your character, not the picture.", "", 1.0f},
    // Max Camera Distance was the game's own Camera page's until 2026-09-06,
    // when it was the one control on that page not already a row here - the
    // other two, follow speed and camera style, wrote camerastiffness and
    // smoothfollow (both since removed with the camera's position smoothing,
    // which the client does not have). In yards rather than the multiple of
    // 15 the game's slider counted in; kClientCVars scales cameraDistanceMaxFactor by 15 for an
    // addon or a macro that still writes it. Before either there was an
    // extended-zoom checkbox of this client's own, a choice between two
    // positions where this is every distance between them.
    {"cameramaxdistance", "Max camera distance", SettingKind::Int, 15, 50, 1, "Camera", "",
     "How far back the camera can be pulled, in yards. 15 is what the\n"
     "original client gives; further out shows more of a fight and less\n"
     "of your character.", "", 15},
    {"pivotheight", "Camera pivot height", SettingKind::Float, 0, 3, 0.1f, "Camera", "",
     "The point the camera turns around, as a height above your feet in\n"
     "yards. Lower feels closer to the character; higher looks over it.", "", 1.6f},
    {"idleorbit", "Idle orbit", SettingKind::Bool, 0, 0, 0, "Camera", "",
     "Slowly circle the camera around you while you stand still.", "", 1},
    // 0.225 is what the game's Mouse Look Speed slider starts at - 180 of its
    // degrees, times the 0.00125 the client turns the view by for each of them,
    // and the step is a quarter of a tenth so that number is one of the
    // positions the slider can hold. The span is wider than either of the
    // game's two sliders reach, its own included: the look slider tops out at
    // 0.3375 of this. That is deliberate, as with the Max camera distance row
    // above it - a config that already sits outside the game's reach stays on
    // show here rather than snapping to an end.
    {"mousespeed", "Mouse sensitivity", SettingKind::Float, 0.05f, 1.0f, 0.025f, "Camera", "Mouse",
     "How far the view turns for a given movement of the mouse: the game's\n"
     "Mouse Look Speed (cameraYawMoveSpeed). The pointer's own speed is the\n"
     "game's Mouse Sensitivity (mouseSpeed), which sets the system pointer\n"
     "speed while the game has the focus, on Windows.", "", 0.225f},
    {"invertmouse", "Invert mouse look", SettingKind::Bool, 0, 0, 0, "Camera", "",
     "Push the mouse forward to look up, as in a flight sim.", "", 0},
    // The yaw half of that pair. The game's own panel never had a row for it -
    // mouseInvertYaw is a CVar its console answers to and nothing else - so
    // this row has no Blizzard label of its own to borrow, and the row is what
    // makes the CVar something a player can find rather than a name to type.
    {"invertyaw", "Invert yaw mouse look", SettingKind::Bool, 0, 0, 0, "Camera", "",
     "Move the mouse right to turn left. Only the mouse: a controller, a\n"
     "touch screen and a headset each turn the view their own way.", "", 0},
    {"gamepad", "Use a controller", SettingKind::Bool, 0, 0, 0, "Camera", "Controller",
     "Let a connected controller move, look, target and cast. The left stick\n"
     "walks, the right stick looks, the triggers zoom, and the face buttons\n"
     "and D-pad are the first six action slots - hold the left bumper for the\n"
     "other six.", "", 1},
    {"gamepadlookspeed", "Controller look speed", SettingKind::Float, 60, 540, 10, "Camera", "",
     "How fast the right stick turns the view, in degrees a second at full\n"
     "deflection. Separate from the mouse: the two are different instruments\n"
     "and slowing one says nothing about the other.", "", 180, "gamepad"},
    {"gamepadinvertlook", "Invert controller look", SettingKind::Bool, 0, 0, 0, "Camera", "",
     "Push the right stick forward to look down.", "", 0, "gamepad"},
    {"gamepaddeadzone", "Controller deadzone", SettingKind::Float, 0, 0.5f, 0.01f, "Camera", "",
     "How much of each stick counts as resting. Raise it for a worn stick\n"
     "that drifts when nobody is touching it; lower it for finer control.", "", 0.18f, "gamepad"},

    // --------------------------------------------------------------- Interface
    //
    // From here to Gameplay, the rows on a store - see SettingDesc::store -
    // came off the game's own Interface pages on 2026-09-06: Controls,
    // Combat, Display, Objectives, Social, Names, Combat Text, Status Text,
    // Unit Frames, Buffs, Features and Help. Those pages are retired, and
    // every control on them that this client or its FrameXML reads is a row
    // here, written exactly as the control wrote it: the same CVar, the
    // global the interface reads in `after`, and the refresh that made it
    // show. The rows without a store are this client's own and were here
    // before. Not carried over: the movable world map, which this client's
    // own map does not read, and the locale list, which has one entry.
    {"uiopacity", "Window opacity", SettingKind::Int, 20, 100, 5, "Interface", "Windows",
     "How solid this client's own windows are: settings, meters and\n"
     "the like. 100 is opaque.", "", 65},
    // Up to 3x because a phone needs it: the same 1080 lines that are an
    // ordinary monitor are a 420 dpi panel held at arm's length, and 1.5 does
    // not reach. Harmless on a desktop, where nobody drags it that far.
    {"windowuiscale", "Window scale", SettingKind::Float, 0.75f, 3.0f, 0.05f, "Interface", "",
     "Size of the text and controls in this client's own windows. The\n"
     "game interface's own scale is in the game's Video panel.", "", 1},
    {"scrollspeed", "Scroll speed", SettingKind::Float, 0.25f, 4.0f, 0.25f, "Interface", "",
     "How far the mouse wheel or a trackpad scrolls text in chat, the\n"
     "quest log and other windows. 1 is a line per click of a wheel.", "", 1.0f},
    {"latencymeter", "Latency meter", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Show your ping - the round trip to the server - at the top of the screen.", "", 1},
    {"showfps", "Show frame rate", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Show how many frames a second the game is drawing, at the top of\n"
     "the screen.", "", 1},
    {"micromenu", "Micro menu buttons", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "The row of shortcut buttons to the character sheet, spellbook,\n"
     "talents and the rest.", "", 0},

    {"bagscale", "Bag scale", SettingKind::Float, 0.75f, 1.5f, 0.05f, "Interface", "Bags",
     "Size of the bag windows.", "", 1},
    {"separatebags", "Separate bag windows", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Open each bag in its own window, rather than all in one.", "", 1},
    // Off, as the client registers showKeyring ("0"): the original leaves the
    // keyring button hidden until the player asks for it.
    {"showkeyring", "Show keyring", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Show the key ring button beside the bags.", "", 0},
    {"freebagslots", "Free space on the backpack", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Count the empty slots across all your bags on the backpack button.",
     "", 0, "", "cvar:displayFreeBagSlots"},

    {"enhancedtooltips", "Enhanced tooltips", SettingKind::Bool, 0, 0, 0, "Interface", "Tooltips",
     "Fuller tooltips on abilities: what one does in words, not only\n"
     "its numbers.", "", 1, "", "cvar:UberTooltips"},
    {"beginnertips", "Beginner tips", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Explain the basics in tooltips - what each part of the interface\n"
     "is for. Worth turning off once you know.", "", 1, "", "cvar:showNewbieTips",
     "", "SHOW_NEWBIE_TIPS = v"},
    {"colorblindmode", "Colourblind mode", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Say a unit's reaction and an item's quality in words in tooltips,\n"
     "rather than by colour alone, and add cues elsewhere.", "", 0,
     "", "cvar:colorblindMode", "",
     "ENABLE_COLORBLIND_MODE = v "
     "if WatchFrame_Update then WatchFrame_Update() end "
     "if IsAddOnLoaded and IsAddOnLoaded('Blizzard_AchievementUI') "
     "and AchievementFrame_ForceUpdate then AchievementFrame_ForceUpdate() end"},
    {"showitemlevel", "Item level in tooltips", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Show an item's level in its tooltip.", "", 0, "", "cvar:showItemLevel"},

    {"equipmentmanager", "Equipment manager", SettingKind::Bool, 0, 0, 0, "Interface", "Character sheet",
     "Save sets of gear on the character sheet and swap between them\n"
     "in one click.", "", 0, "", "cvar:equipmentManager"},
    {"previewtalents", "Preview talent changes", SettingKind::Bool, 0, 0, 0, "Interface", "",
     "Lay talent points out on the talent sheet before spending them,\n"
     "and confirm them all at once.", "", 0, "", "cvar:previewTalents"},

    // ----------------------------------------------------------------- Minimap
    // Rotate-with-camera was deliberately absent until 2026-09-06: the loader
    // dropped the saved value and every run started north-up, pending a look at
    // the rotated map on screen. It is a row now, saved like the rest - the
    // game's Display page that offered it is retired, and the minimap's own
    // menu had been turning it within a session all along. On: the client
    // registers showClock "1".
    {"minimapclock", "Clock", SettingKind::Bool, 0, 0, 0, "Minimap", "Appearance",
     "Show the time of day under the minimap.", "", 1},
    {"minimapsquare", "Square minimap", SettingKind::Bool, 0, 0, 0, "Minimap", "",
     "Draw the minimap as a square rather than a circle.", "", 0},
    {"minimapnpcdots", "Nearby creature dots", SettingKind::Bool, 0, 0, 0, "Minimap", "",
     "Mark creatures near you as dots on the minimap.", "", 0},
    {"minimapcoords", "Coordinates", SettingKind::Bool, 0, 0, 0, "Minimap", "",
     "Show your map coordinates under the minimap.", "", 0},
    {"minimaprotate", "Rotate with the camera", SettingKind::Bool, 0, 0, 0, "Minimap", "",
     "Turn the minimap so the way you are facing is up, rather than\n"
     "north. The minimap's own menu has this too.", "", 0},

    // ------------------------------------------------------------- Action Bars
    // Up to 2, not 1.5: a slot is 48 pixels times this, and the scale a
    // 2160-line screen wants is 2. Stopping at 1.5 meant the control could not
    // ask for what the display needed, and the bars sat smaller than the buff
    // bar beside them however far it was dragged.
    {"actionbarscale", "Action bar scale", SettingKind::Float, 0.5f, 2.0f, 0.05f,
     "Action Bars", "Scale", "Size of every action bar button.", "", 1},
    {"buffbarscale", "Buff bar scale", SettingKind::Float, 0.75f, 1.5f, 0.05f,
     "Action Bars", "", "Size of the buff and debuff icons, on top of the automatic\n"
     "scaling for your display.", "", 1},
    {"showbar2", "Bottom left bar", SettingKind::Bool, 0, 0, 0, "Action Bars", "Extra bars",
     "A second bar above the main one. Holds the game's action page 6,\n"
     "where the 3.3.5a client keeps this bar.", "", 0},
    {"bar2offsetx", "Bottom left bar: move across", SettingKind::Float, -600, 600, 10,
     "Action Bars", "", "Shift that bar left or right of its usual place, in pixels.", "", 0, "showbar2"},
    {"bar2offsety", "Bottom left bar: move up", SettingKind::Float, -400, 400, 10,
     "Action Bars", "", "Shift that bar up or down from its usual place, in pixels.", "", 0, "showbar2"},
    {"showrightbar", "Right side bar", SettingKind::Bool, 0, 0, 0, "Action Bars", "",
     "An upright bar at the right edge of the screen. Holds action\n"
     "page 3.", "", 0},
    {"rightbaroffsety", "Right side bar: move up", SettingKind::Float, -400, 400, 10,
     "Action Bars", "", "Shift it up or down from the middle of the screen, in pixels.", "", 0, "showrightbar"},
    {"showleftbar", "Left side bar", SettingKind::Bool, 0, 0, 0, "Action Bars", "",
     "An upright bar at the left edge of the screen. Holds action\n"
     "page 4.", "", 0},
    {"leftbaroffsety", "Left side bar: move up", SettingKind::Float, -400, 400, 10,
     "Action Bars", "", "Shift it up or down from the middle of the screen, in pixels.", "", 0, "showleftbar"},

    // --------------------------------------------------------------------- HUD
    // Combat & HUD until 2026-09-06, when the fighting rows went to a Combat
    // page of their own and the nameplate rows to Names, and the game's own
    // Buffs page came here.
    {"damageflash", "Damage flash", SettingKind::Bool, 0, 0, 0, "HUD", "Screen effects",
     "Flash a red edge around the screen when you take a hit.", "", 0},
    {"lowhealthvignette", "Low health warning", SettingKind::Bool, 0, 0, 0,
     "HUD", "", "Pulse a red edge around the screen while your health is\n"
     "below a fifth.", "", 0},
    {"screenedgeflash", "Low health edge flash", SettingKind::Bool, 0, 0, 0, "HUD", "",
     "The game's own red flash at the screen's edge while your health\n"
     "is low - beside the warning above, which is this client's.", "", 1,
     "", "cvar:screenEdgeFlash"},

    {"buffdurations", "Time left under buffs", SettingKind::Bool, 0, 0, 0, "HUD", "Buffs",
     "Count down the time left under each buff icon.", "", 1,
     "", "cvar:buffDurations", "",
     "SHOW_BUFF_DURATIONS = v if BuffFrame_UpdatePositions then BuffFrame_UpdatePositions() end"},
    {"dispellabledebuffs", "Highlight debuffs you can remove", SettingKind::Bool, 0, 0, 0, "HUD", "",
     "Frame the debuffs on your target that one of your spells can\n"
     "dispel.", "", 0, "", "cvar:showDispelDebuffs", "", "SHOW_DISPELLABLE_DEBUFFS = v"},
    {"castablebuffs", "Only buffs you can cast", SettingKind::Bool, 0, 0, 0, "HUD", "",
     "On the target frame, show only the buffs you could cast yourself.",
     "", 0, "", "cvar:showCastableBuffs", "", "SHOW_CASTABLE_BUFFS = v"},
    {"castabledebuffs", "Only debuffs you cast", SettingKind::Bool, 0, 0, 0, "HUD", "",
     "On the target frame, show only the debuffs that are yours.", "", 0,
     "", "cvar:showCastableDebuffs", "", "SHOW_CASTABLE_DEBUFFS = v"},

    // ------------------------------------------------------------------ Combat
    // The game's Combat page, less the nameplate rows, which are on Names with
    // the rest of the nameplates. The double-tap guard was on its ActionBars
    // page and is read by this client's own attack handling.
    {"assistattack", "Attack on assist", SettingKind::Bool, 0, 0, 0, "Combat", "Attacking",
     "Start attacking when /assist hands you a hostile target.", "", 0,
     "", "cvar:assistAttack"},
    {"stopautoattack", "Stop attacking when the target changes", SettingKind::Bool, 0, 0, 0,
     "Combat", "",
     "Picking a new target ends your auto-attack rather than carrying it\n"
     "over.", "", 0, "", "cvar:stopAutoAttackOnTargetChange"},
    {"secureabilitytoggle", "Ignore a double tap on Attack", SettingKind::Bool, 0, 0, 0,
     "Combat", "",
     "A second press of Attack within half a second is ignored, so a\n"
     "double tap cannot switch auto-attack straight back off.", "", 1},
    {"autofacetarget", "Turn to face the target (debug)", SettingKind::Bool, 0, 0, 0,
     "Combat", "",
     "Turn your character toward the target when you start attacking it\n"
     "or cast at it. Off, as in the 3.3.5a client, a target behind you\n"
     "has to be faced first. A debugging aid.", "", 0},

    {"autoselfcast", "Cast helpful spells on yourself", SettingKind::Bool, 0, 0, 0, "Combat", "Casting",
     "A helpful spell cast with no friendly target goes on you, rather\n"
     "than waiting for one.", "", 1, "", "cvar:autoSelfCast"},
    {"selfcastkey", "Self cast key", SettingKind::Enum, 0, 3, 1, "Combat", "",
     "Hold this while casting to put the spell on yourself, whatever is\n"
     "targeted.", "None|Alt|Ctrl|Shift", 1, "", "click:SELFCAST", "NONE|ALT|CTRL|SHIFT"},
    {"focuscastkey", "Focus cast key", SettingKind::Enum, 0, 3, 1, "Combat", "",
     "Hold this while casting to put the spell on your focus target\n"
     "instead.", "None|Alt|Ctrl|Shift", 0, "", "click:FOCUSCAST", "NONE|ALT|CTRL|SHIFT"},

    {"targetoftarget", "Target of target", SettingKind::Bool, 0, 0, 0, "Combat", "Target",
     "A small frame beside the target's, showing what it is targeting.",
     "", 0, "", "cvar:showTargetOfTarget", "", "SHOW_TARGET_OF_TARGET = v"},
    {"targetoftargetwhen", "Show it", SettingKind::Enum, 0, 4, 1, "Combat", "",
     "When that frame is worth the room.",
     "Always|In a raid|In a party|Solo|In a raid or party", 0, "targetoftarget",
     "cvar:targetOfTargetMode", "5|1|2|3|4", "SHOW_TARGET_OF_TARGET_STATE = v"},
    {"targetcastbar", "Cast bar on the target frame", SettingKind::Bool, 0, 0, 0, "Combat", "",
     "Show what your target is casting under its frame.", "", 1,
     "", "cvar:showTargetCastbar"},

    // ------------------------------------------------------------------- Names
    // The game's Names page, whole. Each row is one bit of the mask the client
    // asks a unit's name question with, defaulting as it registers them; which
    // bit a unit answers to is the client's choice.
    {"myname", "My name", SettingKind::Bool, 0, 0, 0, "Names", "Names over heads",
     "Your own name over your head.", "", 0, "", "cvar:UnitNameOwn"},
    {"npcnames", "NPC names", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over creatures you can talk to, and over hostile ones.", "", 0,
     "", "cvar:UnitNameNPC"},
    {"critternames", "Critters and vanity pets", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over rabbits, squirrels and the pets that only follow you.",
     "", 0, "", "cvar:UnitNameNonCombatCreatureName"},
    {"guildnames", "Guild names", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Players' guilds under their names.", "", 1, "", "cvar:UnitNamePlayerGuild"},
    {"playertitles", "Titles", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Players' titles with their names.", "", 1, "", "cvar:UnitNamePlayerPVPTitle"},
    {"friendlynames", "Friendly players", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over players on your side.", "", 1, "", "cvar:UnitNameFriendlyPlayerName"},
    {"friendlypetnames", "Friendly pets", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over their pets.", "", 1, "", "cvar:UnitNameFriendlyPetName"},
    {"friendlyguardiannames", "Friendly guardians", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over their guardians - summoned helpers that fight.", "", 0,
     "", "cvar:UnitNameFriendlyGuardianName"},
    {"friendlytotemnames", "Friendly totems", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over their totems.", "", 0, "", "cvar:UnitNameFriendlyTotemName"},
    {"enemynames", "Enemy players", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over players of the other faction.", "", 1, "", "cvar:UnitNameEnemyPlayerName"},
    {"enemypetnames", "Enemy pets", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over their pets.", "", 1, "", "cvar:UnitNameEnemyPetName"},
    {"enemyguardiannames", "Enemy guardians", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over their guardians.", "", 0, "", "cvar:UnitNameEnemyGuardianName"},
    {"enemytotemnames", "Enemy totems", SettingKind::Bool, 0, 0, 0, "Names", "",
     "Names over their totems.", "", 0, "", "cvar:UnitNameEnemyTotemName"},

    // Nameplates are a panel of their own, not a section of Names.
    //
    // Twenty-five controls do not fit on one options panel. The container the
    // game puts them in is 413 by 428, which is two columns of about 180 and
    // a little over 360 of height each, and the last four of these were laid
    // out past the bottom of the second one - registered, refreshed,
    // answering correctly, and not on screen. The two halves are already
    // separate ideas: names drawn over heads, and the plates with the health
    // bars on them.
    {"friendlyplates", "Friendly nameplates", SettingKind::Bool, 0, 0, 0, "Nameplates", "Nameplates",
     "Name and health bars over friendly players and creatures.\n"
     "Shift+V toggles this, Ctrl+V both kinds together.", "", 0},
    {"friendlypetplates", "Friendly pets", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Plates over friendly pets.", "", 1, "friendlyplates", "cvar:nameplateShowFriendlyPets"},
    {"friendlyguardianplates", "Friendly guardians", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Plates over friendly guardians.", "", 1, "friendlyplates",
     "cvar:nameplateShowFriendlyGuardians"},
    {"friendlytotemplates", "Friendly totems", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Plates over friendly totems.", "", 1, "friendlyplates", "cvar:nameplateShowFriendlyTotems"},
    {"enemyplates", "Enemy nameplates", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Name and health bars over hostile players and creatures. V\n"
     "toggles this, Ctrl+V both kinds together.", "", 0},
    {"enemypetplates", "Enemy pets", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Plates over enemy pets.", "", 1, "enemyplates", "cvar:nameplateShowEnemyPets"},
    {"enemyguardianplates", "Enemy guardians", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Plates over enemy guardians.", "", 1, "enemyplates", "cvar:nameplateShowEnemyGuardians"},
    {"enemytotemplates", "Enemy totems", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Plates over enemy totems.", "", 1, "enemyplates", "cvar:nameplateShowEnemyTotems"},
    {"nameplateoverlap", "Let nameplates overlap", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Plates over units standing in a line may cover each other. Off,\n"
     "each is pushed clear of the others.", "", 1, "", "cvar:nameplateAllowOverlap"},
    {"nameplateclasscolours", "Class colours for enemy players", SettingKind::Bool, 0, 0, 0,
     "Nameplates", "", "Colour an enemy player's health bar by their class.", "", 0,
     "", "cvar:ShowClassColorInNameplate"},
    {"nameplatecastbar", "Cast bar on the target's plate", SettingKind::Bool, 0, 0, 0, "Nameplates", "",
     "Show what your target is casting under its nameplate.", "", 1,
     "", "cvar:showVKeyCastbar"},

    // ------------------------------------------------------------- Combat Text
    // Blizzard_CombatText's own switches, which the game's page held. The six
    // engine-side rows that page also had are not here: they govern the
    // numbers over the units the player hits, which the combat handler
    // filters by those cvars as each line arrives (combat_text_filter.hpp).
    {"combattext", "Floating combat text", SettingKind::Bool, 0, 0, 0, "Combat Text", "Over your character",
     "Float the notices below over your character as they happen.", "", 1,
     "", "cvar:enableCombatText", "", "SHOW_COMBAT_TEXT = v"},
    {"combattextmode", "Direction", SettingKind::Enum, 0, 2, 1, "Combat Text", "",
     "Which way the text moves.", "Scroll up|Scroll down|Arc", 0, "combattext",
     "cvar:combatTextFloatMode", "1|2|3",
     "COMBAT_TEXT_FLOAT_MODE = v "
     "if CombatText_UpdateDisplayedMessages then CombatText_UpdateDisplayedMessages() end"},
    {"fctdodgeparrymiss", "Dodges, parries and misses", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "Say when a swing at you missed, and why.", "", 0, "combattext",
     "cvar:fctDodgeParryMiss", "", "COMBAT_TEXT_SHOW_DODGE_PARRY_MISS = v"},
    {"fctdamagereduction", "Damage reduction", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "How much of a hit your armour, resistances and absorbs took off.",
     "", 0, "combattext", "cvar:fctDamageReduction", "", "COMBAT_TEXT_SHOW_RESISTANCES = v"},
    {"fctrepchanges", "Reputation changes", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "Reputation gained and lost.", "", 0, "combattext",
     "cvar:fctRepChanges", "", "COMBAT_TEXT_SHOW_REPUTATION = v"},
    {"fctreactives", "Reactive abilities", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "When an ability that needs a trigger - a dodge, a critical - comes\n"
     "up.", "", 0, "combattext", "cvar:fctReactives", "", "COMBAT_TEXT_SHOW_REACTIVES = v"},
    {"fctfriendlyhealers", "Friendly healer names", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "Who healed you, with the amount.", "", 0, "combattext",
     "cvar:fctFriendlyHealers", "", "COMBAT_TEXT_SHOW_FRIENDLY_NAMES = v"},
    {"fctcombatstate", "Entering and leaving combat", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "A notice as a fight starts and as it ends.", "", 0, "combattext",
     "cvar:fctCombatState", "", "COMBAT_TEXT_SHOW_COMBAT_STATE = v"},
    {"fctcombopoints", "Combo points", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "Each combo point as it is earned.", "", 0, "combattext",
     "cvar:fctComboPoints", "", "COMBAT_TEXT_SHOW_COMBO_POINTS = v"},
    {"fctlowmanahealth", "Low health and mana", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "A warning as either runs low.", "", 1, "combattext",
     "cvar:fctLowManaHealth", "", "COMBAT_TEXT_SHOW_LOW_HEALTH_MANA = v"},
    {"fctenergygains", "Energy gains", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "Mana, rage, energy and runic power as it comes in.", "", 0, "combattext",
     "cvar:fctEnergyGains", "", "COMBAT_TEXT_SHOW_ENERGIZE = v"},
    {"fctperiodicenergygains", "Periodic energy gains", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "The same for the trickle from regeneration and effects over time.",
     "", 0, "combattext", "cvar:fctPeriodicEnergyGains", "", "COMBAT_TEXT_SHOW_PERIODIC_ENERGIZE = v"},
    {"fcthonorgains", "Honor gained", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "Honor as it is earned.", "", 0, "combattext",
     "cvar:fctHonorGains", "", "COMBAT_TEXT_SHOW_HONOR_GAINED = v"},
    {"fctauras", "Auras gained and lost", SettingKind::Bool, 0, 0, 0, "Combat Text", "",
     "Each buff and debuff as it lands on you and as it fades.", "", 0, "combattext",
     "cvar:fctAuras", "", "COMBAT_TEXT_SHOW_AURAS = v COMBAT_TEXT_SHOW_AURA_FADE = v"},

    // ------------------------------------------------------------- Unit Frames
    // The game's Unit Frames and Status Text pages, and the threat rows from
    // its Display page - all of it about the frames FrameXML draws.
    {"partybackground", "Background behind the party", SettingKind::Bool, 0, 0, 0,
     "Unit Frames", "Party", "A dark panel behind the party frames.", "", 0,
     "", "cvar:showPartyBackground", "", "SHOW_PARTY_BACKGROUND = v"},
    {"hidepartyinraid", "Hide the party in a raid", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "Show only the raid frames while you are in one.", "", 0,
     "", "cvar:hidePartyInRaid", "", "HIDE_PARTY_INTERFACE = v"},
    {"partypets", "Party members' pets", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "A small frame under each party member for their pet.", "", 1,
     "", "cvar:showPartyPets", "", "SHOW_PARTY_PETS = v"},

    {"arenaframes", "Arena enemy frames", SettingKind::Bool, 0, 0, 0, "Unit Frames", "Arena",
     "Frames for the other team in an arena match.", "", 1,
     "", "cvar:showArenaEnemyFrames", "", "SHOW_ARENA_ENEMY_FRAMES = v"},
    {"arenapets", "Their pets", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "Frames for the other team's pets as well.", "", 1, "arenaframes",
     "cvar:showArenaEnemyPets", "", "SHOW_ARENA_ENEMY_PETS = v"},

    {"fullsizefocus", "Full-size focus frame", SettingKind::Bool, 0, 0, 0, "Unit Frames", "Focus",
     "Draw the focus frame at the target frame's size rather than\n"
     "smaller.", "", 0, "", "cvar:fullSizeFocusFrame"},

    {"playerstatustext", "On your frame", SettingKind::Bool, 0, 0, 0, "Unit Frames",
     "Health and power numbers", "Write the numbers on your own health and power bars.", "", 0,
     "", "cvar:playerStatusText"},
    {"petstatustext", "On your pet's frame", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "The same on your pet's bars.", "", 0, "", "cvar:petStatusText"},
    {"partystatustext", "On party frames", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "The same on each party member's bars.", "", 0, "", "cvar:partyStatusText"},
    {"targetstatustext", "On the target frame", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "The same on your target's bars.", "", 0, "", "cvar:targetStatusText"},
    {"statustextpercent", "As percentages", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "Percentages rather than the amounts.", "", 0, "", "cvar:statusTextPercentage"},
    {"xpbartext", "On the experience bar", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "Write your experience on the bar, not only when the mouse is\n"
     "over it.", "", 0, "", "cvar:xpBarText"},

    {"threatwarning", "Threat warning", SettingKind::Enum, 0, 3, 1, "Unit Frames", "Threat",
     "When to flash the target frame as a creature turns on you.",
     "Never|In dungeons and raids|In a party|Always", 3, "", "cvar:threatWarning", "0|1|2|3"},
    {"threatpercent", "Threat as a percentage", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "Show how close you are to pulling your target off whoever has it.",
     "", 0, "", "cvar:threatShowNumeric", "",
     "if InterfaceOptionsDisplayPanelShowAggroPercentage_SetFunc then "
     "InterfaceOptionsDisplayPanelShowAggroPercentage_SetFunc() end"},
    {"threatsounds", "Threat sounds", SettingKind::Bool, 0, 0, 0, "Unit Frames", "",
     "Play a sound as your threat rises to the next level.", "", 1,
     "", "cvar:threatPlaySounds"},

    // The game draws a portrait once, a still picture of the head
    // (SetPortraitTexture); this keeps them moving instead.
    {"animatedportraits", "Animated portraits", SettingKind::Bool, 0, 0, 0, "Unit Frames", "Portraits",
     "Show the faces on your frame, your target's, your party's and the\n"
     "rest as live, moving models rather than still pictures.", "", 0},

    // ------------------------------------------------------------------- Sound
    //
    // The game's own Sound panel is retired, so its switches are rows here.
    // Master volume, the mute and the sound-effects scale used to be written
    // out by hand in this client's window and driven by that panel as well -
    // one value with two controls, described differently by each.
    //
    // The six switches are bound to their cvars in kClientCVars, because the
    // audio code applies them from the cvar store; writing the setting writes
    // the store, and the panel asks for them to be re-applied.
    {"mutesound", "Mute all sound", SettingKind::Bool, 0, 0, 0, "Sound", "Output",
     "Silence everything at once. The speaker button beside the minimap is\n"
     "the same switch.", "", 0},
    {"mastervolume", "Master volume", SettingKind::Int, 0, 100, 10, "Sound", "",
     "One scale over everything below.", "", 100},
    {"soundinbackground", "Play while in the background", SettingKind::Bool, 0, 0, 0,
     "Sound", "",
     "Keep playing when another window has the focus.", "", 0},

    {"enablemusic", "Enable music", SettingKind::Bool, 0, 0, 0, "Sound", "Music",
     "Off silences the score without disturbing the volume below.", "", 1},
    // At the level the client registers its music CVar at, and ambience below
    // at "0.6" - master and the effects scale stay at full, as they do there.
    {"musicvolume", "Music volume", SettingKind::Int, 0, 100, 10, "Sound", "",
     "The zone's music.", "", 40},
    {"loopmusic", "Play without gaps", SettingKind::Bool, 0, 0, 0, "Sound", "",
     "Start the zone's next track straight away rather than leaving the\n"
     "silence its music sets between them (Sound_ZoneMusicNoDelay).", "", 0},

    {"enableambience", "Enable ambience", SettingKind::Bool, 0, 0, 0, "Sound", "Ambience",
     "Off silences the world's own noise without disturbing the volumes below.", "", 1},
    {"ambientvolume", "Ambience volume", SettingKind::Int, 0, 100, 10, "Sound", "",
     "Wind, water, birds and the rest of the world's own noise.", "", 60},

    {"npcvoicevolume", "NPC voices", SettingKind::Int, 0, 100, 5, "Sound", "Voices",
     "Greetings, farewells and quest speech from the people you talk to.", "", 100},
    {"characterspeech", "Character speech", SettingKind::Bool, 0, 0, 0, "Sound", "",
     "Your own character's grunts, greetings and emotes.", "", 1},
    {"errorspeech", "Spoken refusals", SettingKind::Bool, 0, 0, 0, "Sound", "",
     "Your character saying why an action was refused - \"I can't do that\n"
     "yet\", \"Not enough rage\".", "", 1},

    // ----------------------------------------------------------- Sound Effects
    //
    // Their own page for the reason Detail has one: nine sliders and a switch
    // do not fit beside the rest of Sound in two columns.
    {"enablesoundeffects", "Enable sound effects", SettingKind::Bool, 0, 0, 0,
     "Sound Effects", "Effects",
     "Off silences every effect below at once.", "", 1},
    {"effectsvolume", "All effects", SettingKind::Int, 0, 100, 10, "Sound Effects", "",
     "One scale over the four below. This is the slider the game's own\n"
     "Sound panel called Sound Effects.", "", 100},
    {"uivolume", "Interface", SettingKind::Int, 0, 100, 5, "Sound Effects", "",
     "Clicks, bag sounds and window noises.", "", 100},
    {"combatvolume", "Combat", SettingKind::Int, 0, 100, 5, "Sound Effects", "",
     "Weapon swings, hits, blocks and parries.", "", 100},
    {"spellvolume", "Spells", SettingKind::Int, 0, 100, 5, "Sound Effects", "",
     "Casting, spell impacts and buffs landing.", "", 100},
    {"footstepvolume", "Footsteps", SettingKind::Int, 0, 100, 5, "Sound Effects", "",
     "Your own and others' footsteps, by the ground underfoot.", "", 100},

    // -------------------------------------------------------------------- Chat
    //
    // Which channels to join on entering the world. These are the client's own
    // doing rather than the interface's - it sends the join for each one - so
    // they belong here whichever chat window is on screen.
    //
    // Chat's appearance is deliberately not here. Timestamps, the font size,
    // the background and the fade belong to the chat frame the interface draws,
    // and it has its own controls for them; the copies in this client's own
    // settings window drive a chat panel that is not shown at all while
    // FrameXML owns chat, which is every run by default.
    // The one piece of chat's appearance that is here, because it is not
    // appearance: with the box hidden there is nothing to click, and the only
    // way in is a key. WoW calls the two "classic" and "im" and this is that
    // switch, phrased as what it does rather than as what Blizzard named it.
    {"chatboxvisible", "Chat box always visible", SettingKind::Bool, 0, 0, 0,
     "Chat", "Input",
     "Keep the chat input box on screen so it can be clicked into.\n"
     "Off, it appears when you press Enter and hides when you send.",
     "", 1},
    {"clicktofocus", "Click anywhere to type", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "A click anywhere in the chat window puts the cursor in the input\n"
     "box, not only a click on the box.", "", 1, "", "cvar:wholeChatWindowClickable"},
    {"chatmousescroll", "Scroll with the mouse wheel", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "The wheel scrolls the chat window while the mouse is over it.", "", 1,
     "", "cvar:chatMouseScroll", "",
     "if InterfaceOptionsSocialPanelChatMouseScroll_SetScrolling then "
     "InterfaceOptionsSocialPanelChatMouseScroll_SetScrolling(v) end"},
    {"removechatdelay", "No delay before links light up", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "Item and player links answer the moment the mouse is over them,\n"
     "rather than after a pause.", "", 0, "", "cvar:removeChatDelay", "",
     "REMOVE_CHAT_DELAY = v"},

    {"chattimestamps", "Timestamps", SettingKind::Enum, 0, 4, 1, "Chat", "Messages",
     "Put the time in front of each line.",
     "None|3:45|3:45:12|3:45 pm|3:45:12 pm", 0, "", "cvar:showTimestamps",
     "none|%I:%M |%I:%M:%S |%I:%M %p |%I:%M:%S %p ",
     "if v == 'none' then CHAT_TIMESTAMP_FORMAT = nil else CHAT_TIMESTAMP_FORMAT = v end"},
    {"spamfilter", "Drop repeated lines", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "A line pasted again a moment later by the same player is not\n"
     "shown.", "", 1, "", "cvar:spamFilter"},
    {"lootrollmessages", "Every loot roll", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "Say each player's roll on an item, not only who won it.", "", 1,
     "", "cvar:showLootSpam"},
    {"guildmemberalerts", "Guild members coming and going", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "A line when a guild member logs in or out.", "", 0, "", "cvar:guildMemberNotify"},

    {"joingeneral", "General", SettingKind::Bool, 0, 0, 0, "Chat", "Channels to join",
     "Everyone in your current zone.", "", 1},
    {"jointrade", "Trade", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "Buying and selling. Shared between the capital cities, and only\n"
     "heard while you are in one.", "", 1},
    {"joinlocaldefense", "LocalDefense", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "Alerts when towns in your zone come under attack.", "", 1},
    {"joinlfg", "LookingForGroup", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "Finding people for dungeons, quests and raids.", "", 1},
    {"joinlocal", "Local", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "The realm's Local channel, on realms that provide one.", "", 1},
    {"joinguildrecruitment", "GuildRecruitment", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "Guilds looking for members, and players looking for a guild.", "", 1,
     "", "cvar:guildRecruitmentChannel"},
    // Speech bubbles were the game's own Social page's, two boxes among chat
    // options FrameXML reads for itself. These two the client reads - the
    // bubbles are drawn here - so they are rows. Party bubbles want both.
    {"chatbubbles", "Speech bubbles", SettingKind::Bool, 0, 0, 0, "Chat", "Bubbles",
     "Float what is said and yelled nearby over the speaker's head.", "", 1},
    {"chatbubblesparty", "Party chat in bubbles", SettingKind::Bool, 0, 0, 0, "Chat", "",
     "Float party and raid chat over the speaker's head as well.",
     "", 1, "chatbubbles"},

    // ---------------------------------------------------------------- Gameplay
    {"autoloot", "Auto loot", SettingKind::Bool, 0, 0, 0, "Gameplay", "Looting",
     "Take everything from a corpse or chest without opening the loot\n"
     "window.", "", 0},
    {"autolootkey", "Auto loot key", SettingKind::Enum, 0, 3, 1, "Gameplay", "",
     "Hold this while opening a corpse to do the opposite of the setting\n"
     "above, for that one corpse.", "None|Alt|Ctrl|Shift", 3, "",
     "click:AUTOLOOTTOGGLE", "NONE|ALT|CTRL|SHIFT"},
    {"lootatmouse", "Loot window at the mouse", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Open the loot window where the mouse is, rather than in its usual\n"
     "place.", "", 1, "", "cvar:lootUnderMouse", "", "LOOT_UNDER_MOUSE = v"},
    {"autosellgrey", "Sell junk automatically", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Opening any merchant sells every Poor quality item - the grey ones -\n"
     "from your backpack and bags, and adds the coin. Nothing of another\n"
     "colour is touched. There is no prompt and no undo, so a grey you\n"
     "were keeping on purpose goes with the rest.", "", 0},
    {"autorepair", "Repair automatically", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Opening a merchant who repairs mends everything damaged you are\n"
     "wearing, paid from your own coin - never the guild bank. If you\n"
     "cannot afford the whole bill nothing is repaired and it says so.", "", 0},
    // Secure Ability Toggle was on the game's own ActionBars page, the one
    // control there this client reads: the guard is in the client's own
    // attack handling, and FrameXML's action buttons are not the ones drawn.

    {"groundclearstarget", "Clicking the ground clears the target", SettingKind::Bool, 0, 0, 0,
     "Gameplay", "Controls",
     "A click on nothing drops your target. Off, the target stays until\n"
     "you pick another - what the game calls sticky targeting.", "", 1,
     "", "cvar:deselectOnClick"},
    {"autodismount", "Dismount to cast in flight", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Casting on a flying mount dismounts you first, rather than\n"
     "refusing the cast.", "", 0, "", "cvar:autoDismountFlying"},
    {"autoclearafk", "Leave Away on moving", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Moving or talking takes you out of Away.", "", 1, "", "cvar:autoClearAFK"},
    {"blocktrades", "Refuse trade requests", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Trade requests are refused before their window opens, and chat\n"
     "says so.", "", 0, "", "cvar:blockTrades"},

    {"instantquesttext", "Show quest text at once", SettingKind::Bool, 0, 0, 0, "Gameplay", "Quests",
     "Quest text appears whole, rather than being revealed line by\n"
     "line.", "", 1, "", "cvar:questFadingDisable", "", "QUEST_FADING_DISABLE = v"},
    {"autotrackquests", "Track a quest when you accept it", SettingKind::Bool, 0, 0, 0,
     "Gameplay", "", "A new quest goes straight onto the objectives tracker.", "", 1,
     "", "cvar:autoQuestWatch", "", "AUTO_QUEST_WATCH = v"},
    {"widerquesttracker", "Wider objectives tracker", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Give the tracker more room across, so long objectives fit on one\n"
     "line.", "", 0, "", "cvar:watchFrameWidth", "",
     "WATCH_FRAME_WIDTH = v if WatchFrame_SetWidth then WatchFrame_SetWidth(v) end"},

    {"showcloak", "Show your cloak", SettingKind::Bool, 0, 0, 0, "Gameplay", "Character",
     "Wear your cloak where others can see it. The server keeps this,\n"
     "so it follows the character rather than the client.", "", 1,
     "", "lua:ShowingCloak|ShowCloak"},
    {"showhelm", "Show your helm", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "The same for the helm.", "", 1, "", "lua:ShowingHelm|ShowHelm"},
    // On the Gameplay page: the Interface page's two columns are full. One
    // heading over this and the stream cache's two rows: a heading of their
    // own put the last row a pixel past the foot of the second column
    // (test_settings_panel_layout), and the first column has room for one
    // checkbox only.
    {"checkforupdates", "Check for new versions", SettingKind::Bool, 0, 0, 0, "Gameplay", "Updates and data",
     "Ask GitHub once at startup whether a newer WoWee has been\n"
     "released, and say so on the login screen. Nothing is downloaded\n"
     "or installed, and nothing about you is sent.", "", 1},
    // The streaming data mode's local copy (pipeline/data_stream). Read at
    // start, before the archives open: a chunk cannot be taken from under a
    // mapped archive, so both act at the next start.
    {"streamcachelimit", "Stream cache limit", SettingKind::Enum, 0, 4, 1, "Gameplay", "",
     "When the game data is streamed from a server: the most the local\n"
     "copy may hold. Checked at each start: what was read longest ago\n"
     "goes first, and is fetched again when it is needed.",
     "None|1 GB|2 GB|5 GB|10 GB", 0},
    {"streamcacheclear", "Clear stream cache", SettingKind::Bool, 0, 0, 0, "Gameplay", "",
     "Empty the streamed game data's local copy at the next start.\n"
     "Everything is fetched from the server again as it is needed.\n"
     "Turns itself off once done.", "", 0},
};

}  // namespace

const SettingDesc* clientSettingsSchema(std::size_t& count) {
    count = sizeof(kSchema) / sizeof(kSchema[0]);
    return kSchema;
}

const char* perCharacterNote(bool german) { return german ? "gilt pro Charakter" : "applies per character"; }

bool settingHeldToStep(const std::string& key) {
    // The four the game's own Sound panel has sliders for, in its steps of
    // 0.1 (SOUND_MASTERVOLUME_STEP and the rest): a volume between two
    // steps came back rounded from that panel at the next /reload, which
    // puts what it is given on its step (user decision).
    return key == "mastervolume" || key == "effectsvolume" || key == "musicvolume" || key == "ambientvolume";
}

double settingOnStep(const SettingDesc& row, double value) {
    if (row.step <= 0.0f) return value;
    const double lo = row.minValue;
    const double step = row.step;
    // Rounded half away from zero, as the game's slider does.
    const double n = std::round((value - lo) / step);
    return std::clamp(lo + n * step, lo, static_cast<double>(row.maxValue));
}

bool settingRange(const std::string& key, float& lo, float& hi) {
    for (const auto& row : kSchema) {
        if (key == row.key) {
            lo = row.minValue;
            hi = row.maxValue;
            return true;
        }
    }
    return false;
}

bool isGraphicsCategory(const std::string& category) {
    static constexpr const char* kGraphics[] = {
        "Display", "Graphics", "Shadows", "Detail", "Grass", "Water", "Ray Tracing", "Upscaling",
        "Debug Graphics", "Debug Time", "Debug Lights", "Debug Glow", "Debug Shadows",
    };
    for (const char* c : kGraphics) {
        if (category == c) return true;
    }
    return false;
}

std::vector<const SettingDesc*> graphicsDefaultRows() {
    std::vector<const SettingDesc*> rows;
    for (const auto& row : kSchema) {
        if (!isGraphicsCategory(row.category) || row.store[0] != '\0') continue;
        if (std::string(row.key) == "graphicspreset") {
            rows.insert(rows.begin(), &row);
        } else {
            rows.push_back(&row);
        }
    }
    return rows;
}

namespace {

struct RtIgnored {
    const char* key;
    const char* reason;
};

// The graphics settings the ray traced lighting makes moot, each checked in
// the code rather than guessed.
//
// Kept, because the traced path still reads them:
// - Dynamic Shadows and its distance, resolution and cascades: the shadow
//   map is still drawn, and the trace takes the lesser of its shadow and the
//   traced one (rtShadow, and rt_apply.glsli's min(g.map, ...)) - a unit in
//   its standing pose casts its true pose there.
// - The map's sun shadow strength (dbgmapsunshadow): shadowParams.y, which
//   the same min reads.
// - Ambient, sun, baked light (dbgambient, dbgsun, dbgbakedlight): the
//   per-frame colours and lightTune.x, which the G-buffer's colour is built
//   from before the trace scales it.
// - Specular, normal mapping, fog, sun shafts, light shafts, lens flare,
//   anti-aliasing, upscaling, view distance, the detail and grass rows: drawn
//   into the same picture the trace scales, or before or after it.
//
// Moot:
constexpr RtIgnored kRtIgnored[] = {
    // The terrain's painted shadow (MCSH, blend.a) shows only where neither
    // the shadow map nor a traced result is: with the map, terrain.frag and
    // m2.frag's ground cover take the map alone; without it,
    // mix(baked, traced sun, weight) - and the G-buffer pass draws with a
    // weight of 1 (rtNeutral), the apply pass laying the traced sun on it.
    {"dbgterrainshadow",
     "With ray tracing on, the traced sun shadow (or the shadow map) replaces "
     "the terrain's painted shadows."},
    // The round shadows under units are not gathered under the traced
    // lighting (Renderer, tracedShadows): every unit casts its traced shadow
    // there, and a blob would be a second one.
    {"dbgblobshadow",
     "With ray tracing on, units cast traced shadows and the round shadows "
     "under them are not drawn."},
};

}  // namespace

const char* rayTracingIgnoredReason(const std::string& key) {
    for (const auto& row : kRtIgnored) {
        if (key == row.key) return row.reason;
    }
    return nullptr;
}

std::vector<std::string> rayTracingIgnoredKeys() {
    std::vector<std::string> keys;
    for (const auto& row : kRtIgnored) keys.emplace_back(row.key);
    return keys;
}

bool settingNeedsRayTracing(const std::string& key) {
    // Every row on these two pages acts on the traced lights alone.
    for (const auto& row : kSchema) {
        if (key != row.key) continue;
        const std::string category = row.category;
        if (category == "Ray Tracing" || category == "Debug Lights" || category == "Debug Glow") return true;
        break;
    }
    // The rest of the Debug pages also tune the light without it; these are
    // the rows whose labels or tooltips say ray traced.
    static constexpr const char* kTraced[] = {
        "dbgview",          "dbgsplitrt",         "dbgpointlights",     "dbgbounce",       "dbginteriorbase",
        "dbginteriorfullat", "dbgshadowdarkness", "rtnormalkeep", "rtnormalface", "rtwater", "rtwaveamp", "rtwavefreq", "physwaves", "physwind", "weatherwaves", "watertess", "watertessdensity", "shorewaves", "ridewaves", "dbgtracedsunshadow", "dbgpointshadow",
        "dbgbakedlampshadow", "dbgocclusion",
    };
    for (const char* k : kTraced) {
        if (key == k) return true;
    }
    return false;
}

std::vector<int> settingChoiceOrder(const std::string& key, std::size_t count) {
    std::vector<int> order;
    if (key == "graphicspreset" && count == std::size(kGraphicsPresetDisplayOrder)) {
        order.assign(std::begin(kGraphicsPresetDisplayOrder), std::end(kGraphicsPresetDisplayOrder));
        return order;
    }
    for (std::size_t i = 0; i < count; ++i) order.push_back(static_cast<int>(i));
    return order;
}

std::vector<PresetRowValue> presetRowValues(int storedPreset) {
    std::vector<PresetRowValue> out;
    std::size_t count = 0;
    const SettingDesc* schema = clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        const SettingDesc& row = schema[i];
        const std::string key = row.key;
        bool onPage = false;
        for (const char* page : kGraphicsPresetPages) onPage = onPage || std::string(row.category) == page;
        // A row on the game's CVar store is the 3.3.5a client's own option,
        // which this client's presets do not set.
        if (!onPage || key == "graphicspreset" || row.store[0] != '\0') continue;
        bool column = false;
        for (const char* k : kGraphicsPresetKeys) column = column || key == k;
        if (column) continue;
        out.push_back({&row, presetExtraValue(storedPreset, row.key, row.defaultValue)});
    }
    return out;
}

}  // namespace ui
}  // namespace wowee
