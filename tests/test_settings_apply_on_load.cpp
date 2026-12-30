// A graphics setting read from the config file has to reach something.
//
// Loading parses each key into a pending field and stops there. Those fields
// are what the panel displays; the renderer learns a value only when
// applySettingSideEffects is called for it, which happened when a slider moved
// and when a preset was chosen, and never when settings were loaded.
//
// So a view distance chosen on the login screen was written to disk, read back
// into the panel at startup, shown correctly on the slider, and never applied.
// The panel looked like it did nothing.
//
// The oracle is the source: every graphics key applySettingSideEffects knows
// how to apply has to be in the list the loader walks, or it is a setting that
// only takes effect after being touched by hand.
#include <catch_amalgamated.hpp>

#include "test_support.hpp"

#include <fstream>
#include <regex>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <cctype>
#include <utility>
#include <vector>

#include "addons/graphics_cvars.hpp"
#include "ui/graphics_defaults.hpp"
#include "ui/graphics_presets.hpp"
#include "ui/settings_schema.hpp"
#include "rendering/volumetric_light_math.hpp"

namespace {



// The names between a `constexpr const char* <list>[] = { ... };`
std::set<std::string> namesIn(const std::string& source, const std::string& list) {
    const size_t start = source.find("kGraphics" + list);
    if (start == std::string::npos) return {};
    const size_t end = source.find("};", start);
    const std::string body = source.substr(start, end - start);
    std::set<std::string> out;
    const std::regex name(R"RX("([a-z]+)")RX");
    for (std::sregex_iterator it(body.begin(), body.end(), name), last;
         it != last; ++it) {
        out.insert((*it)[1].str());
    }
    return out;
}


// Whether a field is handed to something rather than merely mentioned.
//
// The field name appearing anywhere in the file is not enough: a comment, a
// (void) cast or a line that writes it back to the config all contain it, and
// a setting can be loaded, named and never applied. An occurrence counts when
// the previous non-space character is '(' or ',' - it is an argument - or '='
// with the field on the right, which assigns it into something live.
bool handedToSomething(const std::string& source, const std::string& field) {
    for (size_t at = source.find(field); at != std::string::npos;
         at = source.find(field, at + 1)) {
        const size_t lineStart = source.rfind('\n', at) + 1;
        const std::string before = source.substr(lineStart, at - lineStart);
        if (before.find("//") != std::string::npos) continue;  // in a comment

        size_t back = at;
        while (back > 0 && std::isspace(static_cast<unsigned char>(source[back - 1]))) --back;
        // The qualifier in front of the member is part of the expression, not
        // the thing that receives it.
        static const std::string kQualifier = "settingsPanel_.";
        if (back >= kQualifier.size() &&
            source.compare(back - kQualifier.size(), kQualifier.size(), kQualifier) == 0) {
            back -= kQualifier.size();
            while (back > 0 && std::isspace(static_cast<unsigned char>(source[back - 1]))) --back;
        }
        if (back == 0) continue;
        const char prev = source[back - 1];
        if (prev == '(' || prev == ',' || prev == '=') return true;
    }
    return false;
}

}  // namespace

TEST_CASE("the test can read the source it checks", "[settings]") {
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    REQUIRE(panel.size() > 1000);
    REQUIRE(panel.find("kGraphicsApplyKeys") != std::string::npos);
}

TEST_CASE("every setting a preset sets is also applied on load", "[settings]") {
    // A preset walks its own key list to push values out. Loading has to push
    // at least the same set, or choosing a preset and restarting gives two
    // different pictures.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const auto presetKeys = namesIn(wowee::test::slurp("include/ui/graphics_presets.hpp"), "PresetKeys");
    const auto applyKeys = namesIn(panel, "ApplyKeys");
    REQUIRE(presetKeys.size() >= 10);
    REQUIRE(applyKeys.size() >= presetKeys.size());

    for (const std::string& key : presetKeys) {
        INFO("preset key not applied on load: " << key);
        CHECK(applyKeys.count(key) == 1);
    }
}

TEST_CASE("the settings the user reported are on the applied list",
          "[settings]") {
    const auto applyKeys =
        namesIn(wowee::test::slurp("src/ui/settings_panel.cpp"), "ApplyKeys");
    for (const char* key : {"viewdistance", "groundclutter", "shadows",
                            "shadowdistance", "rtwater", "rtwaveamp", "rtwavefreq", "brightness"}) {
        INFO(key);
        CHECK(applyKeys.count(key) == 1);
    }
}

TEST_CASE("a unit always shadows itself, with no option for it", "[settings][rt]") {
    // User decision 2026-12-30: the row is gone and its effect always on.
    // An older file's line is read and ignored, never saved again.
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) CHECK(std::string(schema[i].key) != "rtunitselfshadow");
    for (const auto& e : wowee::ui::kUltraDebugValues) CHECK(std::string(e.key) != "rtunitselfshadow");
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    CHECK(panel.find("rtunitselfshadow") == std::string::npos);
    const std::string cfg = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(cfg.find("\"rt_unit_self_shadow=\"") == std::string::npos);
    CHECK(cfg.find("key == \"rt_unit_self_shadow\") {") != std::string::npos);
    CHECK(wowee::test::slurp("src/ui/settings_i18n.cpp").find("Figuren-Eigenschatten") == std::string::npos);
    // rtSelfVis asks no switch.
    const std::string trace = wowee::test::slurp("assets/shaders/rt_trace.comp.glsl");
    REQUIRE_FALSE(trace.empty());
    CHECK(trace.find("pass.tune5.y") == std::string::npos);
    const size_t fn = trace.find("float rtSelfVis(");
    REQUIRE(fn != std::string::npos);
    CHECK(trace.find("float facing = dot(shadingN, dir);", fn) - fn < 120);
}

TEST_CASE("the graphics defaults have one home", "[settings]") {
    // The same two numbers were written in the settings panel, in the login
    // screen's copy of the same struct, and in the reset button's constant.
    CHECK(wowee::ui::kDefaultViewDistance == 1277.0f);
    CHECK(wowee::ui::kDefaultGroundClutter == 70);

    // And they have to be reachable on the sliders that show them, or the
    // panel opens on a value it cannot represent.
    CHECK(wowee::ui::kDefaultViewDistance >= 177.0f);
    CHECK(wowee::ui::kDefaultViewDistance <= 1277.0f);
    CHECK(wowee::ui::kDefaultGroundClutter >= 0);
    CHECK(wowee::ui::kDefaultGroundClutter <= 150);
}

TEST_CASE("no default is spelled out a second time", "[settings]") {
    // The literals themselves, so a new copy has to be a deliberate act.
    const std::string panelHeader = wowee::test::slurp("include/ui/settings_panel.hpp");
    const std::string authHeader = wowee::test::slurp("include/ui/auth_screen.hpp");
    REQUIRE(panelHeader.size() > 500);
    REQUIRE(authHeader.size() > 500);

    CHECK(panelHeader.find("kDefaultViewDistance") != std::string::npos);
    CHECK(panelHeader.find("kDefaultGroundClutter") != std::string::npos);
    // The old value, in either header, would mean a fourth copy came back.
    CHECK(panelHeader.find("1200.0f") == std::string::npos);
    CHECK(authHeader.find("1200.0f") == std::string::npos);
}

// ---------------------------------------------------------------------------
// The same question, asked of every setting rather than only the graphics ones.
//
// The list above covers what a preset sets, which is graphics. The rest of the
// settings are applied at startup too, but by hand, from five separate places -
// applyCameraControlSettings, a vsync check in setServices, a frame cap latch, a
// lens flare block, and the bag lines in loadSettings. Nothing checked that a
// setting had one of those, so field of view had none: loadSettings applied it
// behind `if (auto* renderer = services_.renderer)`, and loadSettings runs from
// the constructor, where services have not been injected yet. The camera is
// built asking for 60. The slider read the saved value, the world never did.

namespace {

/// key -> the pending field it reads, from the binding table that already
/// exists to map one to the other.
std::map<std::string, std::string> fieldBindings(const std::string& panel) {
    std::map<std::string, std::string> out;
    const std::regex bind(R"RX(\{\.key = "([a-z0-9_]+)",\s*\.as\w+\s*=\s*&SettingsPanel::(\w+))RX");
    for (std::sregex_iterator it(panel.begin(), panel.end(), bind), last;
         it != last; ++it) {
        out[(*it)[1].str()] = (*it)[2].str();
    }
    return out;
}

/// The keys applySettingSideEffects knows how to push somewhere.
std::set<std::string> sideEffectKeys(const std::string& panel) {
    const size_t start = panel.find("void SettingsPanel::applySettingSideEffects");
    REQUIRE(start != std::string::npos);
    const size_t end = panel.find("\n}\n", start);
    const std::string body = panel.substr(start, end - start);

    std::set<std::string> out;
    const std::regex key(R"RX(key == "([a-z0-9_]+)")RX");
    for (std::sregex_iterator it(body.begin(), body.end(), key), last;
         it != last; ++it) {
        out.insert((*it)[1].str());
    }
    return out;
}

}  // namespace

TEST_CASE("every setting reaches its target at startup", "[settings]") {
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const std::string screen = wowee::test::slurp("src/ui/game_screen.cpp");
    REQUIRE(panel.size() > 1000);
    REQUIRE(screen.size() > 1000);

    const auto bindings = fieldBindings(panel);
    const auto sideEffects = sideEffectKeys(panel);
    const auto applyKeys = namesIn(panel, "ApplyKeys");
    REQUIRE(bindings.size() >= 40);
    REQUIRE(sideEffects.size() >= 40);

    // The ones that reach their target another way. Each is here because it
    // does, not because it is allowed not to.
    const std::map<std::string, const char*> otherwise = {
        // The inventory screen is a member of GameScreen rather than a service
        // pointer, so it already exists while the constructor reads the file
        // and loadSettings can hand these straight to it.
        {"bagscale", "applied to the inventoryScreen member in loadSettings"},
        {"separatebags", "applied to the inventoryScreen member in loadSettings"},
        {"showkeyring", "applied to the inventoryScreen member in loadSettings"},
        // Applying a preset on load would push its values over the individual
        // settings that were just read.
        {"graphicspreset", "would overwrite the settings loaded beside it"},
        // Reached by a call rather than by reading the field.
        {"windowuiscale", "applyWindowUiScale() is called from GameScreen"},
        // Pulled rather than pushed: GetCVar("chatStyle") answers from this
        // setting, and the interface reads that every time it activates or
        // deactivates a chat box - including on its own way up, which is what
        // decides whether the box is on screen at login. The side effect is
        // for the tick mid-session, when nothing is about to ask.
        {"chatboxvisible", "the interface reads it through GetCVar(\"chatStyle\")"},
    };

    for (const std::string& key : sideEffects) {
        if (applyKeys.count(key)) continue;  // on the graphics load list

        auto explained = otherwise.find(key);
        if (explained != otherwise.end()) {
            INFO(key << " is excused because: " << explained->second);
            CHECK(true);
            continue;
        }

        auto bound = bindings.find(key);
        INFO(key << " has a side effect, is not applied on load, and has no"
                    " field binding to find it by");
        REQUIRE(bound != bindings.end());

        INFO(key << " is loaded into " << bound->second
                 << ", which nothing in game_screen.cpp hands to anything -"
                    " so the value is shown on the control and never applied");
        CHECK(handedToSomething(screen, bound->second));
    }
}

TEST_CASE("field of view is applied where the camera exists", "[settings]") {
    // The specific one this found. It is applied from applyCameraControlSettings
    // because that runs once the renderer has been injected; applying it while
    // the config is being read cannot work, and looked like it did.
    const std::string screen = wowee::test::slurp("src/ui/game_screen.cpp");
    const std::string loader = wowee::test::slurp("src/ui/game_screen_minimap.cpp");

    const size_t at = screen.find("void GameScreen::applyCameraControlSettings");
    REQUIRE(at != std::string::npos);
    const std::string body = screen.substr(at, screen.find("\n}\n", at) - at);
    INFO("applyCameraControlSettings no longer applies the saved fov");
    CHECK(body.find("setFov") != std::string::npos);
    CHECK(body.find("pendingFov") != std::string::npos);

    // And it is not applied again from the loader, where it cannot work.
    const size_t load = loader.find("void GameScreen::loadSettings");
    REQUIRE(load != std::string::npos);
    INFO("the loader applies fov again, from where there is no renderer");
    CHECK(loader.find("camera->setFov", load) == std::string::npos);
}

// ---------------------------------------------------------------------------
// A preset named High has to mean one thing.
//
// The settings window and the login screen each had their own copy of the
// preset values, and they had drifted in four of ten columns: High was 350
// yards of shadow with 4x MSAA and no FXAA in game, and 250 yards with 2x and
// FXAA on at the login screen. Medium disagreed about clutter and
// multisampling, and Low still turned shadows off there while the client
// drew the shadow pass whatever the setting said.

TEST_CASE("the presets are written once", "[settings]") {
    // The login screen had a copy of the preset table's application, and of
    // the settings it applied them to. It shows the game's own settings now,
    // so it has no preset of its own to get wrong.
    const std::string login = wowee::test::slurp("src/ui/auth_screen.cpp");
    REQUIRE(login.size() > 1000);
    CHECK(login.find("kGraphicsPresets") == std::string::npos);
    CHECK(login.find("applyPresetToState") == std::string::npos);
}

TEST_CASE("Low turns dynamic shadows off and the client's other levels leave them on", "[settings]") {
    // The client's own Low quality level has ShadowQuality 0 and every level
    // from Good up has dynamic shadows. Off skips the shadow pass now, so the
    // column means what it says. The three above Ultra are the user's picture
    // (2026-12-16): the traced sun and moon shadows alone, the shadow map off
    // as their settings file has it.
    REQUIRE(wowee::ui::kGraphicsPresetCount == 7);
    CHECK_FALSE(wowee::ui::kGraphicsPresets[0].shadows);
    for (int i = 1; i < 4; ++i) {
        INFO("preset index " << i << " turns shadows off");
        CHECK(wowee::ui::kGraphicsPresets[i].shadows);
    }
    for (int stored : {5, 6, 7}) {
        INFO("stored preset " << stored);
        CHECK_FALSE(wowee::ui::kGraphicsPresets[stored - 1].shadows);
        CHECK(wowee::ui::presetExtraValue(stored, "raytracedlighting", 0.0f) >= 1.0f);
    }
}

TEST_CASE("the presets carry the client's own detail levels", "[settings]") {
    // GraphicsQualityLevels.lua levels 1, 3, 4 and 5 - the rows the view
    // distances already come from: EnvironmentDetail, ClutterRadius,
    // ParticleDensity and WeatherIntensity, in this client's units.
    struct Row { int environment, clutterRadius, particles, weather; };
    // The three above Ultra are the user's own (their own case below).
    constexpr Row kClient[] = {{50, 70, 10, 0}, {100, 120, 60, 2}, {125, 130, 80, 3}, {150, 140, 100, 3}};
    REQUIRE(wowee::ui::kGraphicsPresetCount == 7);
    for (int i = 0; i < 4; ++i) {
        const auto& p = wowee::ui::kGraphicsPresets[i];
        INFO("preset index " << i);
        CHECK(p.environmentDetail == kClient[i].environment);
        CHECK(p.groundClutterDistance == kClient[i].clutterRadius);
        CHECK(p.particleDensity == kClient[i].particles);
        CHECK(p.weatherDetail == kClient[i].weather);
    }
}

TEST_CASE("a preset applies the detail levels it carries", "[settings]") {
    // A column in the table that the panel does not assign is how Low came to
    // leave the doodad distance at 100%.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const size_t at = panel.find("void SettingsPanel::applyGraphicsPreset");
    REQUIRE(at != std::string::npos);
    const std::string body = panel.substr(at, panel.find("\n}\n", at) - at);
    for (const char* column : {"p.environmentDetail", "p.groundClutterDistance",
                               "p.particleDensity", "p.weatherDetail", "p.shadows"}) {
        INFO(column << " is not applied by applyGraphicsPreset");
        CHECK(body.find(column) != std::string::npos);
    }
    const auto presetKeys = namesIn(wowee::test::slurp("include/ui/graphics_presets.hpp"), "PresetKeys");
    for (const char* key : {"environmentdetail", "groundclutterdistance", "particledensity",
                            "weatherdetail"}) {
        INFO(key << " is not pushed out by a preset");
        CHECK(presetKeys.count(key) == 1);
    }
}

TEST_CASE("the client's own levels leave its missing extras off", "[settings]") {
    // Lens flare, sharp stars, sun shafts, light shafts and sky-tinted fog are
    // not in the client. They stay as opt-in extras; picking Low,
    // Medium, High or Ultra turns each off. The three above Ultra are the
    // user's own picture, which has them (see the next case).
    for (int i = 0; i < 4; ++i) {
        const auto& p = wowee::ui::kGraphicsPresets[i];
        INFO("preset index " << i);
        CHECK(p.lensFlare == 0.0f);
        CHECK_FALSE(p.sharpStars);
        CHECK_FALSE(p.sunShafts);
        CHECK(p.lightShafts == 0);
        CHECK(p.fogSkyBlend == 0.0f);
    }
}

TEST_CASE("Ultra is the client's own top level, as before", "[settings]") {
    // The client has Ultra (GlobalStrings VIDEO_QUALITY_LABEL5, and
    // GraphicsQualityLevels.lua [5] "ULTRA mode"): it stays as it was.
    const auto& u = wowee::ui::kGraphicsPresets[3];
    CHECK(u.viewDistance == 1277.0f);
    CHECK(u.shadows);
    CHECK(u.shadowDistance == 500.0f);
    CHECK(u.antiAliasing == 3);
    CHECK_FALSE(u.fxaa);
    CHECK(u.normalMapStrength == 0.3f);
    CHECK(u.groundClutter == 150);
    CHECK(u.lensFlare == 0.0f);
    CHECK_FALSE(u.sharpStars);
    CHECK_FALSE(u.sunShafts);
    CHECK(u.lightShafts == 0);
    CHECK(u.interactiveWater);
}

namespace {

/// What a preset above Ultra sets, by schema key: the table's columns, the
/// rest of the preset pages (presetRowValues) and the Debug pages those three
/// alone set - in the order applyGraphicsPreset assigns them, so a later one
/// wins.
std::map<std::string, float> ultraUserSettings(int stored) {
    const auto& u = wowee::ui::kGraphicsPresets[stored - 1];
    std::map<std::string, float> out = {
        {"viewdistance", u.viewDistance},
        {"shadows", u.shadows ? 1.0f : 0.0f},
        {"shadowdistance", u.shadowDistance},
        {"antialiasing", static_cast<float>(u.antiAliasing)},
        {"fxaa", u.fxaa ? 1.0f : 0.0f},
        {"normalmapping", u.normalMapping ? 1.0f : 0.0f},
        {"normalmapstrength", u.normalMapStrength},
        {"groundclutter", static_cast<float>(u.groundClutter)},
        {"lensflare", u.lensFlare},
        {"sharpstars", u.sharpStars ? 1.0f : 0.0f},
        {"sunshafts", u.sunShafts ? 1.0f : 0.0f},
        {"lightshafts", static_cast<float>(u.lightShafts)},
        {"fogskyblend", u.fogSkyBlend},
        {"specular", u.specular ? 1.0f : 0.0f},
        {"environmentdetail", static_cast<float>(u.environmentDetail)},
        {"groundclutterdistance", static_cast<float>(u.groundClutterDistance)},
        {"particledensity", static_cast<float>(u.particleDensity)},
        {"weatherdetail", static_cast<float>(u.weatherDetail)},
        {"texturecompression", u.textureCompression ? 1.0f : 0.0f},
        {"interactivewater", u.interactiveWater ? 1.0f : 0.0f},
    };
    for (const auto& r : wowee::ui::presetRowValues(stored)) out[r.row->key] = r.value;
    for (const auto& e : wowee::ui::kUltraDebugValues) out[e.key] = e.value;
    for (const auto& e : wowee::ui::kUltraCameraValues) out[e.key] = e.value;
    return out;
}

/// The settings file's key for a schema key: the same without underscores,
/// but for these, which the file spells its own way (game_screen_minimap.cpp).
std::string schemaKeyOfFileKey(const std::string& fileKey) {
    static const std::map<std::string, std::string> kRenamed = {
        {"ground_clutter_density", "groundclutter"},
        {"dbg_interior_unlit", "dbginteriorbase"},
        // The older key, whose 1 (FSR 1) the upscaler reads as its own 1.
        {"upscaling_mode", "upscaler"},
        {"graphics_preset", "graphicspreset"},
    };
    if (auto it = kRenamed.find(fileKey); it != kRenamed.end()) return it->second;
    std::string key;
    for (char c : fileKey) {
        if (c != '_') key += c;
    }
    return key;
}

}  // namespace

TEST_CASE("Ultra Super is the user's own settings of 2026-12-12", "[settings]") {
    // User decision 2026-12-16: every graphics setting of theirs, the Debug
    // pages' too. tests/data/ultra_super_user_settings.cfg is the rows of
    // their settings file a preset should set, copied as the file spells
    // them; Ultra Super has to give each exactly, and set nothing the file
    // does not have - but for the three the user named: the trace resolution at
    // 50 where the file has 100, the Debug Time page not set at all (a
    // user decision 2026-12-23: no preset touches it), and the volumetric
    // light's rays per lamp, a row the file predates, at 1.
    const std::string file = wowee::test::slurp("tests/data/ultra_super_user_settings.cfg");
    REQUIRE(file.size() > 500);
    std::map<std::string, float> user;
    std::istringstream lines(file);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const auto eq = line.find('=');
        REQUIRE(eq != std::string::npos);
        user[schemaKeyOfFileKey(line.substr(0, eq))] = std::stof(line.substr(eq + 1));
    }
    // It is stored as 5, so a saved 0-4 means what it did.
    REQUIRE(user.count("graphicspreset") == 1);
    CHECK(user["graphicspreset"] == 5.0f);
    user.erase("graphicspreset");
    REQUIRE(user.count("rttracescale") == 1);
    user["rttracescale"] = 50.0f;
    REQUIRE(user.count("dbgtimeoverride") == 1);
    user.erase("dbgtimeoverride");
    user.erase("dbgtime");
    // A row newer than the file: the volumetric light's rays per lamp, 1 in
    // every preset (user decision 2026-12-17). The file's High drew 4.
    REQUIRE(user.count("vllamprays") == 0);
    user["vllamprays"] = 1.0f;
    // Three every preset sets (user decision 2026-12-22): the model
    // lights' flicker at 10 %, the volumetric light over 5 frames, no
    // upscaling - where the file has 50, 60 and FSR 1.
    REQUIRE(user.count("dbgmodelflicker") == 1);
    user["dbgmodelflicker"] = 10.0f;
    REQUIRE(user.count("dbgvlhistory") == 1);
    user["dbgvlhistory"] = 5.0f;
    REQUIRE(user.count("upscaler") == 1);
    user["upscaler"] = 0.0f;
    // The file keeps the volumetric light under its older key, 2 for High,
    // which the loader reads as the menu's High, 3 since Medium.
    REQUIRE(user.count("volumetriclight") == 1);
    CHECK(user["volumetriclight"] == 2.0f);
    user["volumetriclight"] = static_cast<float>(
        wowee::rendering::volumetric_light::qualityIndexFromLegacy(static_cast<int>(user["volumetriclight"])));
    // The volumetric light's lamps at 500 % (user decision
    // 2026-12-29), where the file has 1000.
    REQUIRE(user.count("dbgvllights") == 1);
    user["dbgvllights"] = 500.0f;
    // Rows the client no longer has (user decision 2026-12-30): the point
    // lights' and the units' self-shadowing, always on now...
    for (const char* gone : {"rtpointselfshadow", "rtunitselfshadow"}) {
        INFO(gone);
        REQUIRE(user.count(gone) == 1);
        CHECK(user[gone] == 1.0f);
        user.erase(gone);
    }
    // ...and the experimental grass, always off.
    REQUIRE(user.count("grassenabled") == 1);
    CHECK(user["grassenabled"] == 0.0f);
    for (const char* gone : {"grassenabled", "grassdensity", "grassheight", "grassdistance"}) {
        INFO(gone);
        REQUIRE(user.count(gone) == 1);
        user.erase(gone);
    }

    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    const auto row = [&](const std::string& key) -> const wowee::ui::SettingDesc* {
        for (std::size_t i = 0; i < count; ++i) {
            if (key == schema[i].key) return &schema[i];
        }
        return nullptr;
    };

    const auto produced = ultraUserSettings(wowee::ui::kPresetUltraSuper);
    CHECK(produced.count("dbgtime") == 0);
    CHECK(produced.count("dbgtimeoverride") == 0);
    for (const auto& [key, value] : user) {
        INFO(key << ": the user has " << value);
        REQUIRE(row(key) != nullptr);
        const auto it = produced.find(key);
        REQUIRE(it != produced.end());
        CHECK(it->second == Catch::Approx(value).margin(1e-4));
    }
    for (const auto& [key, value] : produced) {
        INFO(key << " is set by Ultra Super to " << value);
        // Off in every preset, at its default - the user's file has it so
        // (framegen 0) but not under the schema's name.
        if (key == "framegen") {
            CHECK(value == row(key)->defaultValue);
            continue;
        }
        CHECK(user.count(key) == 1);
        // And inside the row's own range, which the loader clamps to.
        const auto* r = row(key);
        REQUIRE(r != nullptr);
        if (r->kind != wowee::ui::SettingKind::Bool) {
            CHECK(value >= r->minValue);
            CHECK(value <= r->maxValue);
        }
    }
}

TEST_CASE("the point lights always shadow themselves, with no option for it", "[settings][rt]") {
    // User decision 2026-12-30: the row is gone and its effect always
    // on. An older file's line is read and ignored, never saved again.
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) CHECK(std::string(schema[i].key) != "rtpointselfshadow");
    for (const auto& e : wowee::ui::kUltraDebugValues) CHECK(std::string(e.key) != "rtpointselfshadow");
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    CHECK(namesIn(panel, "ApplyKeys").count("rtpointselfshadow") == 0);
    CHECK(panel.find("rtpointselfshadow") == std::string::npos);
    const std::string cfg = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(cfg.find("\"rt_point_self_shadow=\"") == std::string::npos);
    CHECK(cfg.find("key == \"rt_point_self_shadow\"") != std::string::npos);
    CHECK(wowee::test::slurp("src/ui/settings_i18n.cpp").find("Punktlicht-Eigenschatten") == std::string::npos);
    // The trace takes the self-shadowing path for every fixed light, never
    // asking a switch.
    const std::string trace = wowee::test::slurp("assets/shaders/rt_trace.comp.glsl");
    REQUIRE_FALSE(trace.empty());
    CHECK(trace.find("pass.tune5.x") == std::string::npos);
    CHECK(trace.find("RT_LIGHT_STANDOFF") == std::string::npos);
    CHECK(trace.find("float reach = d - min(RT_LIGHT_SOURCE_GAP + radius, 0.5 * d);") != std::string::npos);
    const size_t fixed = trace.find("if (fixedLight) {");
    REQUIRE(fixed != std::string::npos);
    CHECK(trace.find("radius = min(radius, RT_SELF_SHADOW_SOURCE_RADIUS);", fixed) - fixed < 80);
}

TEST_CASE("only the three above Ultra set the Debug pages, never the debug view or the time", "[settings]") {
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    std::set<std::string> keys;
    for (const auto& e : wowee::ui::kUltraDebugValues) {
        INFO(e.key);
        CHECK(keys.insert(e.key).second);
        const wowee::ui::SettingDesc* r = nullptr;
        for (std::size_t i = 0; i < count; ++i) {
            if (std::string(e.key) == schema[i].key) r = &schema[i];
        }
        REQUIRE(r != nullptr);
        CHECK(std::string(r->category).rfind("Debug", 0) == 0);
        // A diagnostic picture would make the game look broken.
        CHECK(std::string(e.key) != "dbgview");
    }
    // Every Debug-page row the settings file keeps but the view and the Debug
    // Time page, which no preset touches (user decision 2026-12-23).
    CHECK(keys.count("dbgtimeoverride") == 0);
    CHECK(keys.count("dbgtime") == 0);
    for (std::size_t i = 0; i < count; ++i) {
        if (std::string(schema[i].category).rfind("Debug", 0) != 0) continue;
        const std::string key = schema[i].key;
        INFO(key);
        if (std::string(schema[i].category) == "Debug Time") {
            CHECK(keys.count(key) == 0);
            continue;
        }
        CHECK((key == "dbgview" || keys.count(key) == 1));
    }
    // The panel applies them under the three above Ultra only.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const size_t at = panel.find("void SettingsPanel::applyGraphicsPreset");
    REQUIRE(at != std::string::npos);
    const std::string body = panel.substr(at, panel.find("\n}\n", at) - at);
    const size_t gate = body.find("if (isUltraUserPreset(static_cast<int>(preset)))");
    REQUIRE(gate != std::string::npos);
    CHECK(body.find("kUltraDebugValues", gate) != std::string::npos);
    CHECK(body.find("kUltraDebugValues") > gate);
    for (int stored = 0; stored <= wowee::ui::kGraphicsPresetCount; ++stored) {
        CHECK(wowee::ui::isUltraUserPreset(stored) == (stored >= 5 && stored <= 7));
    }
}

TEST_CASE("ray tracing is no longer called an experiment", "[settings]") {
    // User decision 2026-11-13: tested enough. Neither the row, its heading,
    // the settings window's heading nor the German says otherwise.
    const std::string schema = wowee::test::slurp("src/ui/settings_schema.cpp");
    const std::string i18n = wowee::test::slurp("src/ui/settings_i18n.cpp");
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    for (const char* word : {"highly experimental", "Highly experimental", "HIGHLY EXPERIMENTAL"}) {
        INFO(word);
        CHECK(schema.find(word) == std::string::npos);
        CHECK(panel.find(word) == std::string::npos);
    }
    for (const char* word : {"SEHR EXPERIMENTELL", "Sehr experimentell", "Raytracing (Experiment)"}) {
        INFO(word);
        CHECK(i18n.find(word) == std::string::npos);
    }
}

TEST_CASE("the preset row offers Ultra Plus, Ultra Super and Ultra Mega after Ultra", "[settings]") {
    // User decision 2026-12-16. Stored in the order they were added - Ultra
    // Super (once Super-Ultra) 5, Ultra Plus 6, Ultra Mega 7 - and shown
    // Plus, Super, Mega.
    const std::string schema = wowee::test::slurp("src/ui/settings_schema.cpp");
    CHECK(schema.find("\"Custom|Low|Medium|High|Ultra|Ultra Super|Ultra Plus|Ultra Mega\"") != std::string::npos);
    const std::string i18n = wowee::test::slurp("src/ui/settings_i18n.cpp");
    CHECK(i18n.find("\"Benutzerdefiniert|Niedrig|Mittel|Hoch|Ultra|Ultra Super|Ultra Plus|Ultra Mega\"") !=
          std::string::npos);
    const std::string load = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(load.find("std::clamp(std::stoi(val), 0, kGraphicsPresetCount)") != std::string::npos);
    REQUIRE(wowee::ui::kGraphicsPresetCount == 7);

    // The order shown, by stored index, in both languages' labels.
    const std::vector<int> order = wowee::ui::settingChoiceOrder("graphicspreset", 8);
    CHECK(order == std::vector<int>{0, 1, 2, 3, 4, 6, 5, 7});
    const std::vector<std::string> english = {"Custom", "Low", "Medium", "High", "Ultra",
                                              "Ultra Super", "Ultra Plus", "Ultra Mega"};
    std::vector<std::string> shown;
    for (int stored : order) shown.push_back(english[static_cast<std::size_t>(stored)]);
    CHECK(shown == std::vector<std::string>{"Custom", "Low", "Medium", "High", "Ultra",
                                            "Ultra Plus", "Ultra Super", "Ultra Mega"});
    std::size_t count = 0;
    const auto* rows = wowee::ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (std::string(rows[i].key) != "graphicspreset") continue;
        CHECK(rows[i].maxValue == 7.0f);
        std::size_t bars = 0;
        for (const char* c = rows[i].choices; *c; ++c) bars += *c == '|' ? 1 : 0;
        CHECK(bars + 1 == order.size());
    }
    // Any other row's order is its stored order.
    CHECK(wowee::ui::settingChoiceOrder("upscaler", 4) == std::vector<int>{0, 1, 2, 3});
    // Every dropdown of the row goes through it: the settings window's and
    // the interface options panel's.
    CHECK(wowee::test::slurp("src/ui/settings_panel.cpp").find("settingChoiceOrder(d.key") != std::string::npos);
    CHECK(wowee::test::slurp("src/addons/lua_system_api.cpp").find("settingChoiceOrder(d.key") != std::string::npos);
    CHECK(wowee::test::slurp("include/addons/addon_lua_snippets.hpp").find("setting.order") != std::string::npos);
}

TEST_CASE("Ultra Plus and Ultra Mega are Ultra Super with one row each changed", "[settings]") {
    // User decision 2026-12-16: Ultra Super with the trace resolution at 50;
    // Ultra Mega at 100; Ultra Plus with the volumetric light off.
    using namespace wowee::ui;
    CHECK(presetExtraValue(kPresetUltraSuper, "rttracescale", -1.0f) == 50.0f);
    CHECK(presetExtraValue(kPresetUltraMega, "rttracescale", -1.0f) == 100.0f);
    CHECK(presetExtraValue(kPresetUltraPlus, "rttracescale", -1.0f) == 50.0f);
    // High, 3 since Medium came before it.
    CHECK(presetExtraValue(kPresetUltraSuper, "volumetriclight", -1.0f) == 3.0f);
    CHECK(presetExtraValue(kPresetUltraMega, "volumetriclight", -1.0f) == 3.0f);
    CHECK(presetExtraValue(kPresetUltraPlus, "volumetriclight", -1.0f) == 0.0f);
    // Below Ultra Super: the fallback, the row's default.
    for (int stored = 0; stored < kPresetUltraSuper; ++stored) {
        CHECK(presetExtraValue(stored, "rttracescale", -1.0f) == -1.0f);
    }
    // Everything else the same, and the columns shared.
    const auto super = ultraUserSettings(kPresetUltraSuper);
    for (const int stored : {kPresetUltraPlus, kPresetUltraMega}) {
        const auto other = ultraUserSettings(stored);
        REQUIRE(other.size() == super.size());
        std::set<std::string> differ;
        for (const auto& [key, value] : super) {
            REQUIRE(other.count(key) == 1);
            if (other.at(key) != value) differ.insert(key);
        }
        INFO("stored preset " << stored);
        CHECK(differ == std::set<std::string>{stored == kPresetUltraPlus ? "volumetriclight" : "rttracescale"});
    }
    // Each is told apart from the others on the preset pages alone, the rows
    // matchingGraphicsPreset reads: no two of the three give the same values.
    const auto pageValues = [](int stored) {
        std::map<std::string, float> out;
        for (const auto& r : presetRowValues(stored)) out[r.row->key] = r.value;
        return out;
    };
    CHECK(pageValues(kPresetUltraSuper) != pageValues(kPresetUltraPlus));
    CHECK(pageValues(kPresetUltraSuper) != pageValues(kPresetUltraMega));
    CHECK(pageValues(kPresetUltraPlus) != pageValues(kPresetUltraMega));
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    CHECK(panel.find("for (const auto& r : presetRowValues(i + 1))") != std::string::npos);
}

TEST_CASE("/showdetaildoodads switches the ground clutter for the session", "[settings]") {
    // As the client's showDetailDoodads: the world flag 0x100000, on from
    // the start, never saved, read where the clutter is drawn.
    const std::string cmd = wowee::test::slurp("src/ui/chat/commands/system_commands.cpp");
    const size_t cls = cmd.find("class ShowDetailDoodadsCommand");
    REQUIRE(cls != std::string::npos);
    const std::string body = cmd.substr(cls, 900);
    CHECK(body.find("const bool on = !renderer->showDetailDoodads();") != std::string::npos);
    CHECK(body.find("renderer->setShowDetailDoodads(on);") != std::string::npos);
    CHECK(body.find("\"Detail doodads enabled.\" : \"Detail doodads disabled.\"") != std::string::npos);
    CHECK(body.find("static bool") == std::string::npos);
    const std::string hpp = wowee::test::slurp("include/rendering/renderer.hpp");
    CHECK(hpp.find("bool showDetailDoodads_ = true;") != std::string::npos);
    CHECK(wowee::test::slurp("src/rendering/renderer.cpp")
              .find("setSkipGroundDetail(ablated(AblationPass::Clutter) || !showDetailDoodads_)") != std::string::npos);
    CHECK(wowee::test::slurp("src/ui/game_screen_minimap.cpp").find("etail_doodads") == std::string::npos);
    // Nor its shadow.
    CHECK(wowee::test::slurp("src/rendering/m2_renderer_render.cpp")
              .find("if (skipGroundDetail_ && e.groundCover) return false;") != std::string::npos);
}

TEST_CASE("a new ground clutter density applies to the loaded ground at once", "[settings]") {
    // As the client's groundEffectDensity: a change frees every chunk's
    // clutter, built again at the new density. It used to reach only ground
    // loaded after it.
    const std::string tm = wowee::test::slurp("src/rendering/terrain_manager.cpp");
    const size_t set = tm.find("void TerrainManager::setGroundClutterDensityScale(float scale) {");
    REQUIRE(set != std::string::npos);
    const std::string setBody = tm.substr(set, 300);
    CHECK(setBody.find("if (scale == groundClutterDensityScale_.load()) return;") != std::string::npos);
    CHECK(setBody.find("clutterReplace_ = true;") != std::string::npos);
    const size_t replace = tm.find("if (clutterReplace_) replaceGroundClutter();");
    REQUIRE(replace != std::string::npos);
    CHECK(tm.find("updateDetailDoodads(focus);", replace) - replace < 80);
    const size_t rep = tm.find("void TerrainManager::replaceGroundClutter() {");
    REQUIRE(rep != std::string::npos);
    const std::string repBody = tm.substr(rep, 2600);
    CHECK(repBody.find("tile->clutterScale == scale) continue;") != std::string::npos);
    CHECK(repBody.find("releasedIds.insert(releasedIds.end(), dc.instanceIds.begin(), dc.instanceIds.end());") !=
          std::string::npos);
    CHECK(repBody.find("generateGroundClutterPlacements(placed, preparedModelIds, &tile->terrain);") !=
          std::string::npos);
    CHECK(repBody.find("tile->detailChunks = std::move(placed->detailChunks);") != std::string::npos);
    CHECK(repBody.find("m2Renderer->removeInstances(releasedIds);") != std::string::npos);
    // A tile a worker placed at the old density is placed again too.
    CHECK(tm.find("if (tile->clutterScale != groundClutterDensityScale_.load()) clutterReplace_ = true;") !=
          std::string::npos);
    CHECK(wowee::test::slurp("include/rendering/terrain_manager.hpp")
              .find("void setGroundClutterDensityScale(float scale) {") == std::string::npos);
}

TEST_CASE("hidden ground clutter leaves the ray traced scene", "[settings]") {
    // With the tracing on, the clutter stood in the traced scene after
    // /showdetaildoodads hid it, and its shadows stayed on the ground.
    const std::string m2 = wowee::test::slurp("src/rendering/m2_renderer.cpp");
    const size_t set = m2.find("void M2Renderer::setSkipGroundDetail(bool skip) {");
    REQUIRE(set != std::string::npos);
    const std::string setBody = m2.substr(set, 600);
    CHECK(setBody.find("if (skip == skipGroundDetail_) return;") != std::string::npos);
    CHECK(setBody.find("if (inst.cachedIsGroundDetail) markRtUnsettled(inst);") != std::string::npos);
    CHECK(m2.find("return skipGroundDetail_ && model.isGroundDetail;") != std::string::npos);
    const size_t sync = m2.find("void M2Renderer::syncRtScene() {");
    REQUIRE(sync != std::string::npos);
    const std::string syncBody = m2.substr(sync, 16000);
    // The still mesh and both places the animated pieces are placed from.
    size_t hits = 0;
    for (size_t at = syncBody.find("rtClutterHidden(*model)"); at != std::string::npos;
         at = syncBody.find("rtClutterHidden(*model)", at + 1)) {
        ++hits;
    }
    CHECK(hits == 3);
    CHECK(wowee::test::slurp("include/rendering/m2_renderer.hpp")
              .find("void setSkipGroundDetail(bool skip) {") == std::string::npos);
}

TEST_CASE("the experimental grass is gone, its settings with it", "[settings]") {
    // User decision 2026-12-30: no Grass page, no row, no preset column; an
    // older file's grass_ lines are read and ignored, never saved again.
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        INFO(schema[i].key);
        CHECK(std::string(schema[i].key).rfind("grass", 0) != 0);
        CHECK(std::string(schema[i].category) != "Grass");
    }
    CHECK_FALSE(wowee::ui::isGraphicsCategory("Grass"));
    for (const char* k : wowee::ui::kGraphicsPresetKeys) CHECK(std::string(k).rfind("grass", 0) != 0);
    for (const char* page : wowee::ui::kGraphicsPresetPages) CHECK(std::string(page) != "Grass");
    const std::string cfg = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(cfg.find("\"grass_enabled=\"") == std::string::npos);
    CHECK(cfg.find("key == \"grass_enabled\"") != std::string::npos);
    CHECK(cfg.find("key == \"grass_distance\"") != std::string::npos);
    CHECK(wowee::test::slurp("src/ui/settings_panel.cpp").find("Grass") == std::string::npos);
    // And nothing draws it.
    for (const char* file : {"src/rendering/renderer.cpp", "include/rendering/renderer.hpp", "CMakeLists.txt"}) {
        const std::string text = wowee::test::slurp(file);
        INFO(file);
        REQUIRE_FALSE(text.empty());
        CHECK(text.find("GrassRenderer") == std::string::npos);
        CHECK(text.find("grass_renderer") == std::string::npos);
        CHECK(text.find("setGrassEnabled") == std::string::npos);
    }
    CHECK(wowee::test::slurp("assets/shaders/grass.vert.glsl").empty());
}

TEST_CASE("the presets climb", "[settings]") {
    // Each step up is meant to ask for more than the one below it. A column
    // that goes backwards is a preset that improves something by turning it
    // down, which is how the two copies were spotted disagreeing. The
    // client's own levels, Low to Ultra: the three above them are the user's
    // picture, traced rather than multisampled and shadow-mapped.
    for (int i = 1; i < 4; ++i) {
        const auto& lo = wowee::ui::kGraphicsPresets[i - 1];
        const auto& hi = wowee::ui::kGraphicsPresets[i];
        INFO("preset " << i << " asks for less than " << (i - 1));
        CHECK(hi.viewDistance >= lo.viewDistance);
        CHECK(hi.shadowDistance >= lo.shadowDistance);
        CHECK(hi.antiAliasing >= lo.antiAliasing);
        CHECK(hi.groundClutter >= lo.groundClutter);
    }
}

// ---------------------------------------------------------------------------
// The login screen once kept its own copy of eighteen graphics settings, with
// its own loader, ranges, defaults and preset table. Each of those disagreed
// with the game's at some point - a dropdown with two entries of a three-entry
// scale, four keys with no clamp, a floor of 50 where the schema said 40, a
// preset table four columns stale. Then a sheet of the schema's graphics pages
// alone. User 2026-12-05: the settings before the world offer ALL the world's
// options - one implementation, no reduced copy. The login gear and the
// character list's Settings button open the world's own window.

TEST_CASE("the screens before the world open the world's own settings window", "[settings]") {
    const std::string login = wowee::test::slurp("src/ui/auth_screen.cpp");
    const std::string header = wowee::test::slurp("include/ui/auth_screen.hpp");
    const std::string chars = wowee::test::slurp("src/ui/character_screen.cpp");
    const std::string manager = wowee::test::slurp("src/ui/ui_manager.cpp");
    const std::string game = wowee::test::slurp("src/ui/game_screen.cpp");
    REQUIRE(login.size() > 1000);
    REQUIRE(header.size() > 500);
    REQUIRE(chars.size() > 1000);
    REQUIRE(manager.size() > 1000);
    REQUIRE(game.size() > 1000);

    CHECK(header.find("LoginGraphicsState") == std::string::npos);
    CHECK(login.find("loginGfx_") == std::string::npos);
    CHECK(login.find("saveLoginGraphicsState") == std::string::npos);
    // No sheet of its own any more: no schema rows drawn on the login card.
    CHECK(login.find("renderLoginSettingsSheet") == std::string::npos);
    CHECK(login.find("clientSettingsSchema") == std::string::npos);
    CHECK(login.find("isGraphicsCategory") == std::string::npos);
    // The gear and the character list's button open the window...
    CHECK(login.find("settingsAccess_.open()") != std::string::npos);
    CHECK(chars.find("openSettings_()") != std::string::npos);
    CHECK(manager.find("gs->openSettings()") != std::string::npos);
    CHECK(manager.find("characterScreen->setSettingsWindow(") != std::string::npos);
    // ...which UIManager draws on both screens...
    const size_t draw = manager.find("gameScreen->renderPreWorldSettings()");
    REQUIRE(draw != std::string::npos);
    const std::string before = manager.substr(manager.rfind("if (appState", draw), draw - manager.rfind("if (appState", draw));
    CHECK(before.find("AppState::AUTHENTICATION") != std::string::npos);
    CHECK(before.find("AppState::CHARACTER_SELECTION") != std::string::npos);
    // ...and that is the world's window, the same call render() makes, with
    // every tab and row (the Android GPU driver rows among them).
    const size_t at = game.find("void GameScreen::renderPreWorldSettings");
    REQUIRE(at != std::string::npos);
    const std::string body = game.substr(at, game.find("\n}\n", at) - at);
    CHECK(body.find("settingsPanel_.renderSettingsWindow(chatPanel_") != std::string::npos);
    // The paper underneath hears nothing while it is up.
    CHECK(chars.find("|| settingsUp") != std::string::npos);
    CHECK(login.find("const bool sheetWasOpen = settingsShown();") != std::string::npos);
}

TEST_CASE("the settings window holds up before the world", "[settings]") {
    // Drawn over the login card and the character list too, where the world's
    // parts are not built yet: what it reads of the renderer is null-checked,
    // and the chat boxes' script runs only in the world.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    REQUIRE(panel.size() > 1000);
    CHECK(panel.find("auto* post = renderer ? renderer->getPostProcessPipeline() : nullptr;") != std::string::npos);
    CHECK(panel.find("pendingUpscaler == kUpscalerFsr && post)") != std::string::npos);
    const size_t chat = panel.find("key == \"chatboxvisible\"");
    REQUIRE(chat != std::string::npos);
    const std::string branch = panel.substr(chat, panel.find("runInterfaceCommand", chat) - chat);
    CHECK(branch.find("WorldState::IN_WORLD") != std::string::npos);
    // The GPU driver rows stay Android's, inside the one window.
    const size_t gpu = panel.find("Choose GPU driver (.zip)...");
    REQUIRE(gpu != std::string::npos);
    const size_t guard = panel.rfind("#if defined(__ANDROID__)", gpu);
    REQUIRE(guard != std::string::npos);
    CHECK(panel.find("#endif", guard) > gpu);
    CHECK(guard > panel.find("void SettingsPanel::renderSettingsWindow"));
}

// ---------------------------------------------------------------------------
// A setting that never reaches the file resets every run.
//
// From the player's seat that is the same complaint as the latch bug - "it does
// not remember what I set" - but the cause is at the other end: the value is
// applied, it works for the session, and nothing writes it down. Nothing
// checked that a setting the panel binds is written at all, so a new row could
// be added to the schema, bound, applied, and still be gone at the next login.

namespace {

/// Every identifier that appears on the right of a `out << "key=" << ... <<
/// "\n"` line, whatever shape the expression takes. A bool is written as
/// `(settingsPanel_.pendingX ? 1 : 0)` and a number as `settingsPanel_.pendingX`,
/// and a pattern that only knows the second reports the thirty-five bools as
/// unsaved.
std::set<std::string> identifiersWritten(const std::string& saver) {
    std::set<std::string> out;
    const std::regex line(R"RX(out << "[a-z0-9_]+=" << ([^\n]+?) << "\\n")RX");
    const std::regex word(R"RX(\b(\w+)\b)RX");
    for (std::sregex_iterator it(saver.begin(), saver.end(), line), last; it != last; ++it) {
        const std::string expr = (*it)[1].str();
        for (std::sregex_iterator w(expr.begin(), expr.end(), word), wlast; w != wlast; ++w) {
            out.insert((*w)[1].str());
        }
    }
    return out;
}

}  // namespace

TEST_CASE("every setting the panel binds is written down and read back", "[settings]") {
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const std::string saver = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    REQUIRE(panel.size() > 1000);
    REQUIRE(saver.size() > 1000);

    const auto bindings = fieldBindings(panel);
    const auto written = identifiersWritten(saver);
    REQUIRE(bindings.size() >= 70);

    // Without this the sweep can report nothing wrong by matching nothing at
    // all, which is how the thirty-five bools came to look unsaved.
    INFO("the save lines stopped matching, so nothing below was checked");
    REQUIRE(written.size() >= 60);

    std::set<std::string> read;
    const std::regex assign(R"RX(settingsPanel_\.(\w+)\s*=)RX");
    for (std::sregex_iterator it(saver.begin(), saver.end(), assign), last; it != last; ++it) {
        read.insert((*it)[1].str());
    }
    REQUIRE(read.size() >= 60);

    // Kept for the session on purpose: a debug view saved came back at the
    // next start and was taken for a lighting bug (the "Probe light ratio"
    // view drawing a night outdoors flat grey).
    // The volumetric light's debug view (U23) is one of its entries.
    const std::set<std::string> sessionOnly = {"dbgview"};
    for (const auto& [key, field] : bindings) {
        if (sessionOnly.count(key)) {
            INFO(key << " is meant to last only for the session, but is saved");
            CHECK(written.count(field) == 0);
            continue;
        }
        INFO(key << " is bound to " << field
                 << ", which nothing writes to the config - it will work for the"
                    " session and be gone at the next login");
        CHECK(written.count(field) == 1);

        INFO(key << " is bound to " << field
                 << ", which the loader never assigns - the file may hold it and"
                    " the panel will still open on its default");
        CHECK(read.count(field) == 1);
    }
}

// ---------------------------------------------------------------------------
// Two things about the schema that the checks above cannot see.
//
// The persistence check walks the bindings that point at SettingsPanel fields.
// Five settings do not: the chat channels bind to ChatSettings members, which
// ChatPanel exposes again as references under different names, and it is those
// names the saver writes. That chain is what makes them persist and nothing
// tested any link in it.
//
// And a schema row with no binding at all is a control the options panels and
// the addon API can offer, describe, and fail to set - setSettingValue answers
// false and the caller has nowhere to put the value.

TEST_CASE("every setting in the schema can be set", "[settings]") {
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    REQUIRE(panel.size() > 1000);

    const auto bindings = fieldBindings(panel);
    std::set<std::string> reachable;
    for (const auto& [key, field] : bindings) reachable.insert(key);

    const std::regex chat(R"RX(\{"([a-z0-9_]+)",\s*&ChatSettings::(\w+)\})RX");
    for (std::sregex_iterator it(panel.begin(), panel.end(), chat), last; it != last; ++it) {
        reachable.insert((*it)[1].str());
    }
    // Handled by a branch of its own, because choosing a preset sets the other
    // settings rather than a field.
    reachable.insert("graphicspreset");
    REQUIRE(reachable.size() >= 70);

    std::size_t count = 0;
    const wowee::ui::SettingDesc* rows = wowee::ui::clientSettingsSchema(count);
    REQUIRE(count > 0);
    for (std::size_t i = 0; i < count; ++i) {
        // A row on the game's own store is set through that store, not
        // through setSettingValue; see SettingDesc::store.
        if (rows[i].store[0] != '\0') continue;
        INFO(rows[i].key << " is offered by the schema and setSettingValue has"
                            " nowhere to put it - the control answers false");
        CHECK(reachable.count(rows[i].key) == 1);
    }
}

TEST_CASE("the chat channel settings reach the file", "[settings]") {
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const std::string chatPanel = wowee::test::slurp("include/ui/chat_panel.hpp");
    const std::string saver = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    REQUIRE(chatPanel.size() > 500);

    const std::regex chat(R"RX(\{"([a-z0-9_]+)",\s*&ChatSettings::(\w+)\})RX");
    int checked = 0;
    for (std::sregex_iterator it(panel.begin(), panel.end(), chat), last; it != last; ++it) {
        const std::string key = (*it)[1].str();
        const std::string member = (*it)[2].str();

        // ChatPanel names the same bool again as a reference. That alias is
        // what the saver and loader use, so a binding whose member lost its
        // alias is a setting that stops being written without anything moving.
        const std::regex alias(R"RX(bool&\s+(\w+)\s*=\s*settings\.)RX" + member + R"RX(\s*;)RX");
        std::smatch m;
        INFO(key << " binds to ChatSettings::" << member
                 << ", which ChatPanel does not alias - so the saver, which"
                    " writes the aliases, cannot be writing this one");
        REQUIRE(std::regex_search(chatPanel, m, alias));

        const std::string aliasName = m[1].str();
        INFO(key << " is stored in " << aliasName << ", which nothing writes to the config");
        CHECK(saver.find("<< (chatPanel_." + aliasName) != std::string::npos);
        INFO(key << " is stored in " << aliasName << ", which the loader never assigns");
        CHECK(saver.find("chatPanel_." + aliasName + " =") != std::string::npos);
        ++checked;
    }
    INFO("no ChatSettings binding was found, so this checked nothing");
    CHECK(checked >= 5);
}

// ---------------------------------------------------------------------------
// A live value and the setting it comes from move together, or neither means
// anything.
//
// Five settings are kept twice: a pending field, which is what the file is
// written from and what the panel shows, and a live member, which is what the
// client reads while it runs. applySettingSideEffects copies one to the other,
// so anything that writes just one of them is a value that works now and is
// wrong later - and every item in the minimap's context menu had a version of
// it. Two told the minimap and not the setting at all; the third wrote the live
// member, so the toggle held for the session, saved as whatever it had been,
// and was put back by the next apply.

namespace {

/// live member -> the pending field it belongs to, paired by the name they
/// already share: pendingMinimapSquare and minimapSquare_.
///
/// Derived from the header rather than from the copies applySettingSideEffects
/// makes, which was the first version of this and covered five of the seven.
/// It missed minimapRotate_, because rotation has no schema row and so no copy
/// there - and rotation is where this whole fault was first found. It missed
/// uiOpacity_ as well, whose two halves are not even the same type.
std::map<std::string, std::string> livePendingPairs(const std::string& header) {
    std::set<std::string> members;
    const std::regex member(R"RX(\b(\w+_)\s*(?:=|;))RX");
    for (std::sregex_iterator it(header.begin(), header.end(), member), last; it != last; ++it) {
        members.insert((*it)[1].str());
    }

    std::map<std::string, std::string> out;
    const std::regex pending(R"RX(\b(pending[A-Z]\w*)\s*(?:=|;))RX");
    for (std::sregex_iterator it(header.begin(), header.end(), pending), last; it != last; ++it) {
        const std::string name = (*it)[1].str();
        std::string live = name.substr(std::string("pending").size());
        live[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(live[0])));
        live += "_";
        if (members.count(live)) out[live] = name;
    }
    return out;
}

}  // namespace

TEST_CASE("nothing writes a live setting without the field it is saved from", "[settings]") {
    const auto pairs = livePendingPairs(wowee::test::slurp("include/ui/settings_panel.hpp"));
    INFO("no live/pending pairs were found, so this checked nothing");
    REQUIRE(pairs.size() >= 7);

    // Where the toggles are. The settings panel is excluded because it owns
    // both sides; the loader sets both together and is inside this file.
    for (const char* file : {"src/ui/game_screen_minimap.cpp", "src/ui/game_screen.cpp",
                             "src/ui/game_screen_hud.cpp"}) {
        const std::string src = wowee::test::slurp(file);
        REQUIRE(src.size() > 500);

        std::vector<std::string> lines;
        for (size_t pos = 0; pos <= src.size();) {
            const size_t eol = src.find('\n', pos);
            lines.push_back(src.substr(pos, (eol == std::string::npos ? src.size() : eol) - pos));
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }

        for (size_t i = 0; i < lines.size(); ++i) {
            for (const auto& [live, pending] : pairs) {
                const std::regex write(R"RX(\b)RX" + live + R"RX(\s*=[^=])RX");
                if (!std::regex_search(lines[i], write)) continue;

                // Its twin has to be set with it. Six lines either way covers
                // the loader's two-line form and a menu item's body.
                std::string window;
                for (size_t j = (i > 6 ? i - 6 : 0); j < lines.size() && j <= i + 6; ++j) {
                    window += lines[j];
                    window += "\n";
                }
                INFO(file << ":" << (i + 1) << " sets " << live << " and not "
                          << pending << ", which is the one the file is written"
                             " from - so this holds for the session and is put"
                             " back by the next apply");
                CHECK(window.find(pending) != std::string::npos);
            }
        }
    }
}

TEST_CASE("none of the client's own levels turns its specular option on", "[settings]") {
    // The client's cvar defaults to "0" and the exe holds no quality presets
    // that would set it; only VideoHardware.dbc rows do. The three above
    // Ultra, the user's picture, have it on (2026-11-14).
    for (int i = 0; i < 4; ++i) {
        INFO("preset index " << i);
        CHECK_FALSE(wowee::ui::kGraphicsPresets[i].specular);
    }
    const auto applyKeys =
        namesIn(wowee::test::slurp("src/ui/settings_panel.cpp"), "ApplyKeys");
    CHECK(applyKeys.count("specular") == 1);
}

TEST_CASE("the enhanced water is gone, and a file that names it still loads", "[settings]") {
    // No row, no field, no switch on the login sheet: its water is the ray
    // traced water's now, and without ray tracing the client's own.
    const std::string schema = wowee::test::slurp("src/ui/settings_schema.cpp");
    CHECK(schema.find("\"enhancedwater\"") == std::string::npos);
    CHECK(wowee::test::slurp("include/ui/settings_panel.hpp").find("pendingEnhancedWater") == std::string::npos);
    CHECK(wowee::test::slurp("include/ui/graphics_presets.hpp").find("enhancedWater") == std::string::npos);
    // The game's loader reads past the old key and its saver no longer
    // writes it. The login sheet saves through that saver, which writes the
    // whole file, so the key goes from there too.
    const std::string files = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(files.find("else if (key == \"enhanced_water\") {}") != std::string::npos);
    CHECK(files.find("out << \"enhanced_water=") == std::string::npos);
    CHECK(files.find("out << \"rt_wave_amp=") != std::string::npos);
    CHECK(files.find("out << \"rt_wave_freq=") != std::string::npos);
    CHECK(wowee::test::slurp("src/ui/auth_screen.cpp").find("enhanced_water") == std::string::npos);
}

TEST_CASE("resetting the graphics resets the resolution to the first-run size", "[settings]") {
    // The settings window's Restore Video Defaults puts the resolution back
    // (the login screen's own Reset went with its sheet: the gear opens this
    // window now), and to the size a first run opens at - the window's own -
    // not to a number written beside it.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    REQUIRE(panel.size() > 1000);
    const size_t at = panel.find("\"Restore Video Defaults\"");
    REQUIRE(at != std::string::npos);
    const std::string body = panel.substr(at, panel.find("saveCallback();", at) - at);
    CHECK(body.find("restoreDefaultResolution()") != std::string::npos);

    const size_t res = panel.find("void SettingsPanel::restoreDefaultResolution");
    REQUIRE(res != std::string::npos);
    const std::string resBody = panel.substr(res, panel.find("\n}\n", res) - res);
    CHECK(resBody.find("getFirstRunWidth") != std::string::npos);
    CHECK(resBody.find("applyResolution") != std::string::npos);
    CHECK(panel.find("kDefaultResW") == std::string::npos);
}

TEST_CASE("Restore Video Defaults puts back every graphics page but the Debug ones", "[settings]") {
    // Its list of pages was written out by hand and left a page off it. It
    // is read off the schema now, so a page added there is restored here too.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    REQUIRE(panel.size() > 1000);
    const size_t button = panel.find("\"Restore Video Defaults\"");
    REQUIRE(button != std::string::npos);
    const std::string body = panel.substr(button, 1200);
    CHECK(body.find("videoDefaultCategories()") != std::string::npos);
    CHECK(body.find("\"Shadows\"") == std::string::npos);

    const size_t fn = panel.find("SettingsPanel::videoDefaultCategories()");
    REQUIRE(fn != std::string::npos);
    const std::string fnBody = panel.substr(fn, panel.find("\n}\n", fn) - fn);
    CHECK(fnBody.find("isGraphicsCategory") != std::string::npos);
    CHECK(fnBody.find("\"Debug\"") != std::string::npos);
}

TEST_CASE("a preset puts every other row on its pages back to its default", "[settings]") {
    // User decision 2026-11-13: Ultra after Super-Ultra kept ray tracing on,
    // the client's own levels never having touched the rows it adds. Every
    // row on the preset pages a preset has no column for now gets its default
    // - and under Ultra Super its own value where it has one.
    std::map<std::string, float> extras;
    for (const auto& e : wowee::ui::kUltraSuperExtras) extras[e.key] = e.value;

    const auto plain = wowee::ui::presetRowValues(4);
    const auto superUltra = wowee::ui::presetRowValues(wowee::ui::kPresetUltraSuper);
    REQUIRE(plain.size() == superUltra.size());
    std::set<std::string> keys;
    for (std::size_t i = 0; i < plain.size(); ++i) {
        const std::string key = plain[i].row->key;
        INFO(key);
        keys.insert(key);
        CHECK(plain[i].value == plain[i].row->defaultValue);
        CHECK(superUltra[i].row == plain[i].row);
        const auto it = extras.find(key);
        CHECK(superUltra[i].value == (it != extras.end() ? it->second : plain[i].row->defaultValue));
        CHECK(key != "graphicspreset");
        for (const char* column : wowee::ui::kGraphicsPresetKeys) CHECK(key != column);
    }
    // Every Ultra Super extra is one of those rows, so Ultra resets each.
    for (const auto& [key, value] : extras) {
        INFO(key << " is set by Ultra Super but not put back by the other presets");
        CHECK(keys.count(key) == 1);
    }
    // Ray tracing in particular: off under Low to Ultra.
    CHECK(keys.count("raytracedlighting") == 1);
    for (const auto& r : plain) {
        if (std::string(r.row->key) == "raytracedlighting") CHECK(r.value == 0.0f);
    }

    // Every row on a preset page is either a column or one of these.
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        bool onPage = false;
        for (const char* page : wowee::ui::kGraphicsPresetPages) onPage = onPage || std::string(schema[i].category) == page;
        if (!onPage) continue;
        const std::string key = schema[i].key;
        bool column = key == "graphicspreset";
        for (const char* k : wowee::ui::kGraphicsPresetKeys) column = column || key == k;
        INFO(key);
        // A row on the game's CVar store - the client's own Shadow
        // Quality and the like (user, 2026-12-03) - is no preset's.
        if (schema[i].store[0] != '\0') {
            CHECK(keys.count(key) == 0);
            continue;
        }
        CHECK((column || keys.count(key) == 1));
    }

    // And the panel applies them for every preset, not only the ones above Ultra.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const size_t at = panel.find("void SettingsPanel::applyGraphicsPreset");
    REQUIRE(at != std::string::npos);
    const std::string body = panel.substr(at, panel.find("\n}\n", at) - at);
    CHECK(body.find("presetRowValues(static_cast<int>(preset))") != std::string::npos);
}

TEST_CASE("the volumetric light's lamps at 500 % above Ultra, by default and at a first start", "[settings]") {
    // User decision 2026-12-29: 1000 made Dalaran's candles too bright.
    for (const int stored : {wowee::ui::kPresetUltraPlus, wowee::ui::kPresetUltraSuper, wowee::ui::kPresetUltraMega,
                             wowee::ui::kDefaultGraphicsPreset}) {
        INFO(stored);
        const auto produced = ultraUserSettings(stored);
        REQUIRE(produced.count("dbgvllights") == 1);
        CHECK(produced.at("dbgvllights") == 500.0f);
    }
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    bool found = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (std::string(schema[i].key) != "dbgvllights") continue;
        found = true;
        CHECK(schema[i].defaultValue == 500.0f);
    }
    CHECK(found);
    CHECK(wowee::test::slurp("include/ui/settings_panel.hpp").find("int pendingDbgVlLights = 500;") !=
          std::string::npos);
    // A value the user saved is read back as saved, not reset.
    const std::string loader = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(loader.find("else if (key == \"dbg_vl_lights\") settingsPanel_.pendingDbgVlLights = "
                      "std::clamp(std::stoi(val), 0, 1000);") != std::string::npos);
}

TEST_CASE("a first start, with no settings file, is Ultra Super in every row it sets", "[settings]") {
    // T696 (user decision 2026-12-17): the default preset is Ultra Super.
    REQUIRE(wowee::ui::kDefaultGraphicsPreset == wowee::ui::kPresetUltraSuper);
    // What a fresh panel holds for the rows a preset sets is what applying
    // the default preset puts there: the user's Ultra Super, row for row.
    const auto fresh = ultraUserSettings(wowee::ui::kDefaultGraphicsPreset);
    const auto ultraSuper = ultraUserSettings(wowee::ui::kPresetUltraSuper);
    CHECK(fresh == ultraSuper);
    CHECK(fresh.count("fov") == 1);
    // The Debug Time page is no preset's: a first start has the server's
    // time because that is the row's own default.
    CHECK(fresh.count("dbgtimeoverride") == 0);
    CHECK(fresh.count("raytracedlighting") == 1);

    // The loader applies it when there is no file, before anything else
    // returns, and nowhere else: a file that lacks a row keeps the row's own
    // default, so no saved settings change meaning.
    const std::string loader = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    const size_t at = loader.find("void GameScreen::loadSettings");
    REQUIRE(at != std::string::npos);
    const size_t noFile = loader.find("if (!in.is_open()) {", at);
    REQUIRE(noFile != std::string::npos);
    const size_t back = loader.find("return;", noFile);
    const size_t start = loader.find("settingsPanel_.startAtDefaultGraphics();", noFile);
    REQUIRE(start != std::string::npos);
    CHECK(start < back);
    CHECK(loader.find("startAtDefaultGraphics", back) == std::string::npos);

    // And it is the dropdown's own preset application, which sets the
    // dropdown to the preset too (graphics_preset 5).
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const size_t fn = panel.find("void SettingsPanel::startAtDefaultGraphics()");
    REQUIRE(fn != std::string::npos);
    const std::string body = panel.substr(fn, panel.find('}', fn) - fn);
    CHECK(body.find("applyGraphicsPreset(static_cast<GraphicsPreset>(kDefaultGraphicsPreset))") != std::string::npos);
    const size_t apply = panel.find("void SettingsPanel::applyGraphicsPreset");
    REQUIRE(apply != std::string::npos);
    const std::string applyBody = panel.substr(apply, panel.find("void SettingsPanel::", apply + 10) - apply);
    CHECK(applyBody.find("pendingGraphicsPreset = preset;") != std::string::npos);
}

TEST_CASE("the video options in Config.wtf are not taken over", "[settings]") {
    // T696: Config.wtf's CVars fill the store GetCVar reads, and the store
    // was replayed into WoWee's settings at start - the original's farclip,
    // vsync, texture filtering and detail sliders set WoWee's picture.
    using wowee::addons::cvarDrivesGraphicsSetting;
    for (const char* name : {"gxresolution", "gxwindow", "gxvsync", "gxmultisample", "gxmaximize", "farclip",
                             "groundeffectdensity", "groundeffectdist", "particledensity", "weatherdensity",
                             "environmentdetail", "texturefilteringmode", "specular", "ffxglow",
                             "extshadowquality", "ffxdeath"}) {
        INFO(name);
        CHECK(cvarDrivesGraphicsSetting(name));
    }
    for (const char* name : {"sound_mastervolume", "uiscale", "useuiscale", "autolootdefault", "camerayawmovespeed",
                             "violencelevel", "locale", "realmlist", "accountname", "chatstyle"}) {
        INFO(name);
        CHECK_FALSE(cvarDrivesGraphicsSetting(name));
    }
    // Every CVar bound to a row on a graphics page or the Display page is one
    // of them (kClientCVars in lua_system_api.cpp, {"cvar", "setting"}).
    const std::string api = wowee::test::slurp("src/addons/lua_system_api.cpp");
    const size_t table = api.find("constexpr ClientCVarBinding kClientCVars[] = {");
    REQUIRE(table != std::string::npos);
    const std::string body = api.substr(table, api.find("};", table) - table);
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    const std::regex binding(R"RX(\{"([a-z_]+)",\s*"([a-z]+)")RX");
    std::size_t graphicsBound = 0;
    for (std::sregex_iterator it(body.begin(), body.end(), binding), last; it != last; ++it) {
        const std::string cvar = (*it)[1].str();
        const std::string setting = (*it)[2].str();
        for (std::size_t i = 0; i < count; ++i) {
            if (setting != schema[i].key) continue;
            const std::string category = schema[i].category;
            if (!wowee::ui::isGraphicsCategory(category)) break;
            INFO(cvar << " -> " << setting << " (" << category << ")");
            CHECK(cvarDrivesGraphicsSetting(cvar));
            ++graphicsBound;
        }
    }
    CHECK(graphicsBound >= 5);
    // Neither read from the original's WTF files nor replayed over settings.cfg.
    const size_t read = api.find("static size_t readClientConsoleFile");
    REQUIRE(read != std::string::npos);
    CHECK(api.find("if (addons::cvarDrivesGraphicsSetting(name)) continue;", read) <
          api.find("cvarStore()[name] = value;", read));
    const size_t replay = api.find("void applyStoredCVarSideEffects");
    REQUIRE(replay != std::string::npos);
    CHECK(api.find("if (cvarDrivesGraphicsSetting(key)) continue;", replay) <
          api.find("applyCVarSideEffects(L, key, value);", replay));
}

TEST_CASE("the stored sound volumes are not replayed over the settings", "[settings]") {
    // A master volume set in the settings window went back, at the next
    // /reload or relog, to the Sound_MasterVolume the interface had last
    // written into the CVar store. The settings own the four sound CVars; the
    // replay leaves them alone, a SetCVar while playing still sets them.
    const std::string api = wowee::test::slurp("src/addons/lua_system_api.cpp");
    const size_t sound = api.find("if (key == \"sound_mastervolume\" || key == \"sound_musicvolume\" ||");
    REQUIRE(sound != std::string::npos);
    const size_t skip = api.find("if (g_replayingStoredCVars) return;", sound);
    const size_t write = api.find("svc->setAudioSetting(which,", sound);
    REQUIRE(skip != std::string::npos);
    REQUIRE(write != std::string::npos);
    CHECK(skip < write);
}

TEST_CASE("every preset sets the model light flicker, the VL smoothing and upscaling off", "[settings]") {
    // User decision 2026-12-22: Low to Ultra Mega, and so the first
    // start at Ultra Super.
    using namespace wowee::ui;
    for (int stored = 1; stored <= kPresetUltraMega; ++stored) {
        INFO("stored preset " << stored);
        CHECK(presetExtraValue(stored, "dbgmodelflicker", -1.0f) == 10.0f);
        CHECK(presetExtraValue(stored, "dbgvlhistory", -1.0f) == 5.0f);
        CHECK(presetExtraValue(stored, "upscaler", -1.0f) == 0.0f);
        bool upscalingRow = false;
        for (const auto& r : presetRowValues(stored)) {
            if (std::string(r.row->key) == "upscaler") {
                upscalingRow = true;
                CHECK(r.value == 0.0f);
            }
        }
        CHECK(upscalingRow);
    }
    // Custom sets nothing.
    CHECK(presetExtraValue(0, "dbgvlhistory", -1.0f) == -1.0f);
    // The three above Ultra's own tables agree.
    for (const auto& e : kUltraDebugValues) {
        if (std::string(e.key) == "dbgmodelflicker") CHECK(e.value == 10.0f);
        if (std::string(e.key) == "dbgvlhistory") CHECK(e.value == 5.0f);
    }
    for (const auto& e : kUltraSuperExtras) {
        if (std::string(e.key) == "upscaler") CHECK(e.value == 0.0f);
    }
    // And the Debug rows among them are set by every preset, not only the
    // three above Ultra.
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    CHECK(panel.find("for (const auto& e : kAllPresetValues) setSettingValue(e.key, settingNumberText(e.value));") !=
          std::string::npos);
}

TEST_CASE("no preset touches the Debug Time page, nor reads it to name itself", "[settings]") {
    // User decision 2026-12-23: the server's time is what a first
    // start begins with, the row's default; a preset neither sets the page
    // nor tells itself from Custom by it.
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (std::string(schema[i].key) == "dbgtimeoverride") CHECK(schema[i].defaultValue == 0.0f);
    }
    const auto isTimeRow = [](const char* key) {
        return std::string(key) == "dbgtimeoverride" || std::string(key) == "dbgtime";
    };
    for (int stored = 0; stored <= wowee::ui::kGraphicsPresetCount; ++stored) {
        INFO("stored preset " << stored);
        for (const auto& r : wowee::ui::presetRowValues(stored)) CHECK_FALSE(isTimeRow(r.row->key));
        CHECK(wowee::ui::presetExtraValue(stored, "dbgtimeoverride", -1.0f) == -1.0f);
        CHECK(wowee::ui::presetExtraValue(stored, "dbgtime", -1.0f) == -1.0f);
    }
    for (const auto& e : wowee::ui::kUltraDebugValues) CHECK_FALSE(isTimeRow(e.key));
    for (const auto& e : wowee::ui::kUltraSuperExtras) CHECK_FALSE(isTimeRow(e.key));
    for (const auto& e : wowee::ui::kUltraCameraValues) CHECK_FALSE(isTimeRow(e.key));
}

TEST_CASE("the loaded settings show the preset they match, not the stored name", "[settings]") {
    // A file saved as Ultra with a row changed by hand read Ultra in the
    // dropdown until something was touched. The loader asks the values.
    const std::string load = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    const size_t applied = load.find("settingsPanel_.applyLoadedSettings();");
    REQUIRE(applied != std::string::npos);
    const size_t asked = load.find("settingsPanel_.updateGraphicsPresetFromCurrentSettings();", applied);
    const size_t logged = load.find("LOG_INFO(\"Settings loaded from \"", applied);
    REQUIRE(asked != std::string::npos);
    CHECK(asked < logged);
}

// The damage flash and the low health warning are this client's, not the
// game's: off until the player turns them on (user decision 2026-12-30). A
// page's Standard puts back the schema's default, so off; no preset names
// them; and a file that says 1 keeps them on, as it says.
TEST_CASE("the damage flash and the low health warning are off unless chosen", "[settings]") {
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    for (const std::string key : {"damageflash", "lowhealthvignette"}) {
        INFO(key);
        bool found = false;
        for (std::size_t i = 0; i < count; ++i) {
            if (key != schema[i].key) continue;
            found = true;
            CHECK(schema[i].defaultValue == 0.0f);
        }
        CHECK(found);
        const auto named = [&key](const auto& table) {
            for (const auto& e : table) if (key == e.key) return true;
            return false;
        };
        CHECK_FALSE(named(wowee::ui::kUltraSuperExtras));
        CHECK_FALSE(named(wowee::ui::kUltraPlusOverrides));
        CHECK_FALSE(named(wowee::ui::kUltraMegaOverrides));
        CHECK_FALSE(named(wowee::ui::kAllPresetValues));
        CHECK_FALSE(named(wowee::ui::kUltraCameraValues));
        CHECK_FALSE(named(wowee::ui::kUltraDebugValues));
    }
    const std::string panel = wowee::test::slurp("include/ui/settings_panel.hpp");
    CHECK(panel.find("bool damageFlashEnabled_ = false;") != std::string::npos);
    CHECK(panel.find("bool lowHealthVignetteEnabled_ = false;") != std::string::npos);
    const std::string load = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(load.find("settingsPanel_.damageFlashEnabled_ = (std::stoi(val) != 0);") != std::string::npos);
    CHECK(load.find("settingsPanel_.lowHealthVignetteEnabled_ = (std::stoi(val) != 0);") != std::string::npos);
}
