// The volumetric light: its arithmetic (volumetric_light_math.hpp, which the
// march shader mirrors) and the option's plumbing - the schema row, its
// German text, the settings file's key, the presets.
//
// The option is the user's request of 2026-11-27 and off by default: the
// original client has nothing like it, so a player who never chooses it must
// get today's picture, and no preset of the client's own levels may choose
// it for them.
#include <catch_amalgamated.hpp>
#include <limits>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "rendering/rt_point_lights.hpp"
#include "rendering/volumetric_light_math.hpp"
#include "rendering/world_text_place.hpp"
#include "test_support.hpp"
#include "ui/graphics_presets.hpp"
#include "ui/settings_i18n.hpp"
#include "ui/settings_schema.hpp"

namespace vl = wowee::rendering::volumetric_light;

namespace {

const wowee::ui::SettingDesc* row(const std::string& key) {
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (key == schema[i].key) return &schema[i];
    }
    return nullptr;
}

std::size_t characters(const char* utf8) {
    std::size_t n = 0;
    for (const char* p = utf8; *p; ++p) {
        if ((static_cast<unsigned char>(*p) & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

struct Lamp {
    glm::vec3 position{0.0f};
    float attenuationEnd = 0.0f;
};

}  // namespace

TEST_CASE("volumetric light: the option is a row of its own, off by default", "[volumetric_light][settings]") {
    const auto* r = row("volumetriclight");
    REQUIRE(r != nullptr);
    CHECK(r->kind == wowee::ui::SettingKind::Enum);
    // Medium between Low and High (user decision 2026-12-29).
    CHECK(std::string(r->choices) == "Off|Low|Medium|High");
    CHECK(r->defaultValue == 0.0f);
    CHECK(r->minValue == 0.0f);
    CHECK(r->maxValue == 3.0f);
    CHECK(r->maxValue == static_cast<float>(vl::kQualityIndexMax));
    // A graphics page, so the presets and "Reset to default" cover it.
    CHECK(std::string(r->category) == "Detail");
    // Its index is the quality the renderer takes.
    CHECK(vl::qualityFromIndex(0) == vl::Quality::Off);
    CHECK(vl::qualityFromIndex(1) == vl::Quality::Low);
    CHECK(vl::qualityFromIndex(2) == vl::Quality::Medium);
    CHECK(vl::qualityFromIndex(3) == vl::Quality::High);
    CHECK(vl::qualityFromIndex(7) == vl::Quality::High);
    CHECK(vl::qualityFromIndex(-1) == vl::Quality::Off);
}

TEST_CASE("volumetric light: German label, tooltip and choices", "[volumetric_light][settings][i18n]") {
    const auto* de = wowee::ui::germanSettingText("volumetriclight");
    REQUIRE(de != nullptr);
    REQUIRE(de->label != nullptr);
    CHECK(std::string(de->label) == "Volumetrisches Licht");
    CHECK(characters(de->label) <= 24);
    REQUIRE(de->tooltip != nullptr);
    CHECK(std::string(de->tooltip).size() > 40);
    REQUIRE(de->choices != nullptr);
    CHECK(std::string(de->choices) == "Aus|Niedrig|Mittel|Hoch");
    // Each step's lamps named.
    for (const char* n : {"128", "256", "512"}) CHECK(std::string(de->tooltip).find(n) != std::string::npos);
}

TEST_CASE("volumetric light: the settings file saves and loads it", "[volumetric_light][settings]") {
    // GameScreen::saveSettings writes it, loadSettings reads it back clamped
    // to the row's range, and the panel applies it at start-up and on change.
    const std::string io = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    REQUIRE(io.size() > 1000);
    // The menu's index under volumetric_light_level; the older key in its
    // own numbering (0 off, 1 low, 2 high) beside it, read only when the
    // file has no volumetric_light_level.
    CHECK(io.find("legacyFromQualityIndex(settingsPanel_.pendingVolumetricLight)") != std::string::npos);
    CHECK(io.find("out << \"volumetric_light_level=\" << settingsPanel_.pendingVolumetricLight") != std::string::npos);
    CHECK(io.find("if (!volumetricLevelLoaded)") != std::string::npos);
    CHECK(io.find("rendering::volumetric_light::qualityIndexFromLegacy(std::stoi(val))") != std::string::npos);
    CHECK(io.find("std::clamp(std::stoi(val), 0, rendering::volumetric_light::kQualityIndexMax);") != std::string::npos);
    CHECK(io.find("volumetricLevelLoaded = true;") != std::string::npos);
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    CHECK(panel.find("{.key = \"volumetriclight\", .asInt  = &SettingsPanel::pendingVolumetricLight}") != std::string::npos);
    CHECK(panel.find("renderer->setVolumetricLightQuality(pendingVolumetricLight)") != std::string::npos);
    CHECK(panel.find("\"sunshafts\", \"volumetriclight\",") != std::string::npos);
}

TEST_CASE("volumetric light: Ultra Super and Ultra Mega turn it on, the rest off", "[volumetric_light][settings]") {
    // Not a preset column: every preset puts the row back to its default,
    // off - but Ultra Super and Ultra Mega, the user's own settings file of
    // 2026-12-12, which has it on High (tests/data/ultra_super_user_settings.cfg),
    // and Ultra Plus, which is Ultra Super with it off (user decision
    // 2026-12-16).
    for (const char* key : wowee::ui::kGraphicsPresetKeys) CHECK(std::string(key) != "volumetriclight");
    for (int stored = 0; stored <= wowee::ui::kGraphicsPresetCount; ++stored) {
        INFO("stored preset " << stored);
        const bool on = stored == wowee::ui::kPresetUltraSuper || stored == wowee::ui::kPresetUltraMega;
        bool seen = false;
        for (const auto& r : wowee::ui::presetRowValues(stored)) {
            if (std::string(r.row->key) != "volumetriclight") continue;
            seen = true;
            CHECK(r.value == (on ? 3.0f : 0.0f));  // High
            CHECK(vl::qualityFromIndex(static_cast<int>(r.value)) == (on ? vl::Quality::High : vl::Quality::Off));
        }
        CHECK(seen);
    }
}

TEST_CASE("volumetric light: each quality has a bounded cost", "[volumetric_light]") {
    const vl::Budget off = vl::budgetFor(vl::Quality::Off);
    CHECK(off.divisor == 0);
    const vl::Budget low = vl::budgetFor(vl::Quality::Low);
    const vl::Budget high = vl::budgetFor(vl::Quality::High);
    // Never the full screen, never more lamps than the shader's array holds.
    CHECK(low.divisor >= 2);
    CHECK(high.divisor >= 2);
    CHECK(low.maxLights <= vl::kMaxLights);
    CHECK(high.maxLights <= vl::kMaxLights);
    // The user's decision (2026-12-23): Low 128 lamps, High 512 - every
    // lamp the trace hands over, which the array holds.
    CHECK(low.maxLights == 128u);
    CHECK(high.maxLights == 512u);
    CHECK(vl::kMaxLights == 512u);
    CHECK(vl::kMaxLights >= static_cast<unsigned>(wowee::rendering::rt_lights::kDefaultLightLimit));
    CHECK(high.maxLights == vl::kMaxLights);
    // Medium (user decision 2026-12-29): High in every way but 256
    // lamps at most.
    const vl::Budget medium = vl::budgetFor(vl::Quality::Medium);
    CHECK(medium.divisor == high.divisor);
    CHECK(medium.sunSteps == high.sunSteps);
    CHECK(medium.lightSteps == high.lightSteps);
    CHECK(medium.lampRays == high.lampRays);
    CHECK(medium.maxLights == 256u);
    CHECK(vl::scatterFor(vl::Quality::Medium).body == vl::scatterFor(vl::Quality::High).body);
    CHECK(vl::scatterFor(vl::Quality::Medium).lamp == vl::scatterFor(vl::Quality::High).lamp);
    // Low is cheaper in every part.
    CHECK(low.divisor > high.divisor);
    CHECK(low.sunSteps < high.sunSteps);
    CHECK(low.lightSteps < high.lightSteps);
    CHECK(low.maxLights < high.maxLights);
    CHECK(low.sunSteps >= 8);
    CHECK(high.sunSteps <= 32);
    CHECK(high.lightSteps <= 8);
    CHECK(high.lightSteps <= vl::kMaxLampSteps);
    // VL5: only some of a lamp's samples ask for its sight - half on High,
    // one on Low.
    CHECK(high.lampRays == 4);
    CHECK(low.lampRays == 1);
    CHECK(low.lampRays < high.lampRays);
    CHECK(high.lampRays < high.lightSteps);
    CHECK(vl::lampRaysFor(high.lightSteps, high) == 4);
    CHECK(vl::lampRaysFor(low.lightSteps, low) == 1);
    // The compute tracer's fewer samples keep High's share.
    CHECK(vl::lampRaysFor(4, high) == 2);
    CHECK(vl::lampRaysFor(1, high) == 1);
    CHECK(vl::lampRaysFor(0, high) == 0);
    CHECK(vl::lampRayStride(8, 4) == 2);
    CHECK(vl::lampRayStride(4, 1) == 4);
    CHECK(vl::lampRayStride(4, 4) == 1);
    CHECK(vl::lampRayStride(4, 3) == 1);  // not a divisor: every sample asks
}

TEST_CASE("volumetric light: a lamp's sight from some samples stands for all", "[volumetric_light]") {
    // In sight from every sample asked: the whole glow, as when all asked.
    CHECK(vl::lampGlowSeen(3.0f, 1.2f, 1.2f) == Catch::Approx(3.0f));
    // Hidden from all: none.
    CHECK(vl::lampGlowSeen(3.0f, 1.2f, 0.0f) == 0.0f);
    // Half of the asked glow in sight: half of the whole.
    CHECK(vl::lampGlowSeen(3.0f, 1.0f, 0.5f) == Catch::Approx(1.5f));
    // Nothing asked or no glow: nothing (never lit unasked).
    CHECK(vl::lampGlowSeen(3.0f, 0.0f, 0.0f) == 0.0f);
    CHECK(vl::lampGlowSeen(0.0f, 1.0f, 1.0f) == 0.0f);
    // Over the frames, as the asked samples move (every stride-th from a
    // pick that changes), the mean is the glow of the samples in sight - the
    // answer all samples asking would give.
    const float f[8] = {0.5f, 1.0f, 2.0f, 3.0f, 3.0f, 2.0f, 1.0f, 0.5f};
    const bool seen[8] = {true, true, true, true, false, false, true, true};  // a post shades the middle
    float total = 0.0f, exact = 0.0f;
    for (int k = 0; k < 8; ++k) {
        total += f[k];
        if (seen[k]) exact += f[k];
    }
    const unsigned stride = vl::lampRayStride(8, 4);
    float mean = 0.0f;
    for (unsigned pick = 0; pick < stride; ++pick) {
        float asked = 0.0f, inSight = 0.0f;
        for (unsigned k = pick; k < 8; k += stride) {
            asked += f[k];
            if (seen[k]) inSight += f[k];
        }
        mean += vl::lampGlowSeen(total, asked, inSight) / static_cast<float>(stride);
    }
    CHECK(mean == Catch::Approx(exact).epsilon(0.15));
    // All the lamps a march takes skipped as negligible together stay under
    // one 8-bit step, brightened four times by the eye - at High's 512 too.
    CHECK(vl::kLampNegligibleTotal * 4.0f < 1.0f / 255.0f);
    for (unsigned lamps : {1u, 32u, 128u, 512u}) {
        CHECK(vl::lampNegligible(lamps) * static_cast<float>(lamps) * 4.0f < 1.0f / 255.0f);
    }
    // At 32 lamps the threshold it had before.
    CHECK(vl::lampNegligible(32) == Catch::Approx(3e-5f));
    CHECK(vl::lampNegligible(0) == vl::kLampNegligibleTotal);
}

TEST_CASE("volumetric light: a lamp's glow fades from its core to nothing at its reach", "[volumetric_light]") {
    const float end = 8.0f;
    const float core = 1.0f;  // an eighth of the reach
    CHECK(vl::glowCore(end) == Catch::Approx(core));
    CHECK(vl::glowFalloff(core, end) == Catch::Approx(2.0f * std::pow(1.0f - std::pow(core / end, 4.0f), 2.0f) / 2.0f));
    CHECK(vl::glowFalloff(0.0f, end) == Catch::Approx(2.0f));
    CHECK(vl::glowFalloff(end, end) == 0.0f);
    CHECK(vl::glowFalloff(end + 1.0f, end) == 0.0f);
    CHECK(vl::glowFalloff(1.0f, 0.0f) == 0.0f);
    float previous = vl::glowFalloff(0.0f, end);
    for (float d = 0.25f; d < end; d += 0.25f) {
        const float f = vl::glowFalloff(d, end);
        INFO("at " << d << " yards");
        CHECK(f <= previous);
        CHECK(f >= 0.0f);
        previous = f;
    }
    // The core is held between half a yard and a yard and a half: the
    // flame and the air right round it, not a ball the size of a room (T436).
    CHECK(vl::glowCore(1.0f) == Catch::Approx(0.5f));
    CHECK(vl::glowCore(40.0f) == Catch::Approx(1.5f));
    CHECK(vl::glowFalloff(0.5f, 1.0f) == Catch::Approx(2.0f * std::pow(1.0f - std::pow(0.5f, 4.0f), 2.0f) / 2.0f));
    CHECK(vl::glowFalloff(1.5f, 40.0f) == Catch::Approx(2.0f * std::pow(1.0f - std::pow(1.5f / 40.0f, 4.0f), 2.0f) / 2.0f));
    // Soft to its end: no step anywhere, and its slope nothing at the reach,
    // so the glow has no rim.
    for (float e : {3.0f, 8.0f, 12.0f}) {
        float last = vl::glowFalloff(0.0f, e);
        for (float d = 0.01f; d <= e + 0.5f; d += 0.01f) {
            const float f = vl::glowFalloff(d, e);
            INFO("end " << e << " at " << d);
            CHECK(std::abs(f - last) < 0.03f);
            last = f;
        }
        CHECK(vl::glowFalloff(e * 0.99f, e) < 1e-3f);
    }
}

TEST_CASE("volumetric light: a lamp's samples follow its glow, smooth with any count", "[volumetric_light]") {
    // The unwindowed glow 2 / (1 + (d / core)^2) along a ray passing `across`
    // from the lamp: each sample stands for exactly the whole, whatever its
    // place - no grain for any number of samples.
    const float core = 1.0f;
    for (float across : {0.0f, 0.3f, 1.0f, 4.0f}) {
        const float t0 = 2.0f, t1 = 18.0f, along = 10.0f;
        const float h = std::sqrt(across * across + core * core);
        const float exact = 2.0f * core * core / h *
                            (std::atan((t1 - along) / h) - std::atan((t0 - along) / h));
        for (float u : {0.05f, 0.3f, 0.5f, 0.77f, 0.99f}) {
            const vl::GlowSample s = vl::glowSample(along, across, t0, t1, core, u);
            const float x = s.t - along;
            const float d2 = across * across + x * x;
            const float f = 2.0f / (1.0f + d2 / (core * core));
            INFO("across " << across << " u " << u);
            CHECK(s.t >= t0 - 1e-4f);
            CHECK(s.t <= t1 + 1e-4f);
            CHECK(f * s.weight == Catch::Approx(exact).epsilon(1e-3));
        }
    }
    // With the window, four samples (Low) come within a few percent of the
    // glow along the ray, summed finely.
    const float end = 8.0f;
    const float c = vl::glowCore(end);
    for (float across : {0.0f, 0.5f, 2.0f, 5.0f}) {
        const float along = 20.0f;
        const float half = std::sqrt(end * end - across * across);
        const float t0 = along - half, t1 = along + half;
        double fine = 0.0;
        const int n = 20000;
        for (int i = 0; i < n; ++i) {
            const float t = t0 + (t1 - t0) * (static_cast<float>(i) + 0.5f) / n;
            const float x = t - along;
            fine += vl::glowFalloff(std::sqrt(across * across + x * x), end) * (t1 - t0) / n;
        }
        double four = 0.0;
        for (int k = 0; k < 4; ++k) {
            const vl::GlowSample s = vl::glowSample(along, across, t0, t1, c, (static_cast<float>(k) + 0.5f) / 4.0f);
            const float x = s.t - along;
            four += vl::glowFalloff(std::sqrt(across * across + x * x), end) * s.weight / 4.0;
        }
        INFO("across " << across);
        CHECK(four == Catch::Approx(fine).epsilon(0.08));
    }
}

TEST_CASE("volumetric light: faint by default, Low fainter than High", "[volumetric_light]") {
    const vl::Scatter off = vl::scatterFor(vl::Quality::Off);
    const vl::Scatter low = vl::scatterFor(vl::Quality::Low);
    const vl::Scatter high = vl::scatterFor(vl::Quality::High);
    CHECK(off.body == 0.0f);
    CHECK(off.lamp == 0.0f);
    // Low visibly fainter, not the same at a lower size (T434).
    CHECK(low.body > 0.0f);
    CHECK(low.lamp > 0.0f);
    CHECK(low.body <= 0.7f * high.body);
    CHECK(low.lamp <= 0.7f * high.lamp);
    CHECK(low.body >= 0.4f * high.body);
    // The lamps a fifth of V572's at most.
    CHECK(high.lamp <= 0.03f / 5.0f);
    // The sky body's light counts only lit air with shade beside it
    // (shaftStep): open air lit end to end adds nothing, whichever way one
    // looks (T434).
    CHECK(vl::shaftStep(1.0f, true, 0.0f) == 0.0f);
    // The worst a ray seen from the side can take - every yard of it lit
    // beside shade, the thickest air, a white sun - a faint haze, no wall;
    // with the back to the sun a few steps of 255.
    const float side = high.body * vl::kMaxAirFactor * vl::kSunReach * vl::bodyPhase(0.0f);
    CHECK(side < 0.1f);
    const float back = high.body * vl::kMaxAirFactor * vl::kSunReach * vl::bodyPhase(-1.0f);
    CHECK(back < 0.04f);
    // In clear air, a forest's sideways haze with half of it beside shade:
    // a few steps of 255.
    CHECK(high.body * vl::kSunReach * 0.5f * vl::bodyPhase(0.0f) < 6.0f / 255.0f);
    // U23: toward the sun through a crown, ten yards of lit air beside the
    // shade, clear air: plainly seen (VL2 gave about 1/100 even at 400 %),
    // not a white wall.
    const float shaft = high.body * 10.0f * vl::bodyPhase(1.0f);
    CHECK(shaft > 0.1f);
    CHECK(shaft < 0.4f);
    // VL2's figure for the same, to keep the reason on record: its scatter,
    // its lobe of 0.4 behind leaves and its per-ray weight at half shade.
    const float vl2 = 2.0e-4f * 10.0f * (8.0f * 12.9f / (8.0f + 12.9f)) * 0.4f;
    CHECK(vl2 < 0.01f);
    CHECK(shaft > 15.0f * vl2);
    // The moon's share: her light colour is the night's, already dim.
    CHECK(vl::kMoonScatterShare <= 1.0f);
    CHECK(vl::kMoonScatterShare > 0.0f);
    // A lamp's glow through its middle at night, High, clear air: a soft
    // glow of a fraction of its colour.
    const float end = 9.0f;
    double through = 0.0;
    for (int i = 0; i < 2000; ++i) {
        const float x = -end + 2.0f * end * (static_cast<float>(i) + 0.5f) / 2000.0f;
        through += vl::glowFalloff(std::abs(x), end) * (2.0f * end / 2000.0f);
    }
    CHECK(through * high.lamp < 0.12);
    CHECK(through * high.lamp > 0.02);
}

TEST_CASE("volumetric light: the sky body's light only beside shade", "[volumetric_light]") {
    // U23: a lit step counts as much as the point beside it is shaded, and
    // only when that point is air the eye sees.
    CHECK(vl::shaftStep(1.0f, true, 1.0f) == 1.0f);
    CHECK(vl::shaftStep(1.0f, true, 0.0f) == 0.0f);
    CHECK(vl::shaftStep(0.0f, true, 1.0f) == 0.0f);   // in shade itself
    CHECK(vl::shaftStep(1.0f, false, 1.0f) == 0.0f);  // beside it: ground, wall, off screen
    CHECK(vl::shaftStep(0.5f, true, 1.0f) == Catch::Approx(0.5f));  // the map's fading edge
    CHECK(vl::shaftStep(1.0f, true, 3.0f) == 1.0f);
    // The point beside: air in front of what the screen shows, or sky.
    CHECK(vl::besideInAir(true, false, 10.0f, 20.0f));
    CHECK_FALSE(vl::besideInAir(true, false, 20.0f, 10.0f));  // inside the ground or a wall
    CHECK_FALSE(vl::besideInAir(true, false, 10.0f, 10.05f));  // on its face
    CHECK(vl::besideInAir(true, true, 500.0f, 0.0f));
    CHECK_FALSE(vl::besideInAir(false, true, 10.0f, 0.0f));  // off the screen
    CHECK_FALSE(vl::besideInAir(true, true, -1.0f, 0.0f));   // behind the eye
    // The span across the light: a tenth of the way, two to eight yards.
    CHECK(vl::shaftRadius(0.0f) == Catch::Approx(2.0f));
    CHECK(vl::shaftRadius(50.0f) == Catch::Approx(5.0f));
    CHECK(vl::shaftRadius(500.0f) == Catch::Approx(8.0f));
    float last = 0.0f;
    for (float t = 0.0f; t <= vl::kSunReach; t += 0.5f) {
        const float r = vl::shaftRadius(t);
        CHECK(r >= last);
        last = r;
    }
}

TEST_CASE("volumetric light: the history averages the slider's frames and starts afresh on a cut",
          "[volumetric_light]") {
    // U23 (user 2026-11-27): the light may be smoothed over the last frames;
    // how many is a Debug Glow slider, 1-60, 20 by default.
    CHECK(vl::kHistoryFramesMin == 1);
    CHECK(vl::kHistoryFramesMax == 60);
    CHECK(vl::kHistoryFramesDefault == 20);
    CHECK(vl::clampHistoryFrames(0) == 1);
    CHECK(vl::clampHistoryFrames(-5) == 1);
    CHECK(vl::clampHistoryFrames(1) == 1);
    CHECK(vl::clampHistoryFrames(37) == 37);
    CHECK(vl::clampHistoryFrames(60) == 60);
    CHECK(vl::clampHistoryFrames(61) == 60);
    CHECK(vl::clampHistoryFrames(1000) == 60);
    // The weight: the plain mean while the history fills, then 1/N; 1 (no
    // history) when it holds nothing or the count is 1; the count clamped.
    CHECK(vl::historyWeight(20, 0) == 1.0f);
    CHECK(vl::historyWeight(20, 1) == Catch::Approx(0.5f));
    CHECK(vl::historyWeight(20, 3) == Catch::Approx(0.25f));
    CHECK(vl::historyWeight(20, 19) == Catch::Approx(0.05f));
    CHECK(vl::historyWeight(20, 500) == Catch::Approx(0.05f));
    CHECK(vl::historyWeight(5, 500) == Catch::Approx(0.2f));
    CHECK(vl::historyWeight(60, 500) == Catch::Approx(1.0f / 60.0f));
    CHECK(vl::historyWeight(1, 500) == 1.0f);
    CHECK(vl::historyWeight(0, 500) == 1.0f);
    CHECK(vl::historyWeight(200, 500) == Catch::Approx(1.0f / 60.0f));
    // While it fills the history is the true mean of the frames so far.
    {
        const float frames[] = {4.0f, 0.0f, 2.0f, 6.0f};
        glm::vec3 h(0.0f);
        float sum = 0.0f;
        for (uint32_t i = 0; i < 4; ++i) {
            h = vl::historyBlend(h, glm::vec3(frames[i]), vl::historyWeight(20, i));
            sum += frames[i];
            CHECK(h.r == Catch::Approx(sum / static_cast<float>(i + 1)));
        }
    }
    // A light that has stood still is the light.
    const glm::vec3 still(0.3f, 0.2f, 0.1f);
    glm::vec3 h = vl::historyBlend(still, still, vl::historyWeight(20, 100));
    CHECK(h.r == Catch::Approx(still.r));
    // Noise of a frame's grain (alternating 0 and 2 round 1): the settled
    // swing is 2w/(2-w) of it, so more frames, a calmer light - five frames
    // leave about a ninth, twenty about a fortieth, sixty a hundred-twentieth.
    const auto swing = [](int frames) {
        glm::vec3 x(1.0f);
        float lo = 10.0f, hi = -10.0f;
        for (int i = 0; i < 400; ++i) {
            x = vl::historyBlend(x, glm::vec3(i % 2 == 0 ? 0.0f : 2.0f), vl::historyWeight(frames, 1000));
            if (i >= 300) {
                lo = std::min(lo, x.r);
                hi = std::max(hi, x.r);
            }
        }
        return hi - lo;
    };
    CHECK(swing(5) < 2.0f * 0.25f);
    CHECK(swing(20) < 2.0f * 0.06f);
    CHECK(swing(60) < 2.0f * 0.02f);
    CHECK(swing(20) < swing(5));
    CHECK(swing(60) < swing(20));
    // 1 frame: no history, the frame's own light.
    CHECK(swing(1) == Catch::Approx(2.0f));
    // A step from dark to lit with 20 frames: after 20 frames about two
    // thirds, after 60 nearly all.
    h = glm::vec3(0.0f);
    const glm::vec3 lit(1.0f);
    for (int i = 0; i < 20; ++i) h = vl::historyBlend(h, lit, vl::historyWeight(20, 1000));
    CHECK(h.r > 0.6f);
    CHECK(h.r < 0.7f);
    for (int i = 20; i < 60; ++i) h = vl::historyBlend(h, lit, vl::historyWeight(20, 1000));
    CHECK(h.r > 0.95f);
    // Without a usable history the frame's own light, at once.
    h = vl::historyBlend(glm::vec3(5.0f), lit, 1.0f);
    CHECK(h.r == 1.0f);
    // When the history is usable: the last frame drew into the same targets
    // and the camera did not jump.
    CHECK(vl::historyUsable(true, true, 0.0f));
    CHECK(vl::historyUsable(true, true, 3.0f));             // flying fast
    CHECK(vl::historyUsable(true, true, vl::kHistoryCutDistance));
    CHECK_FALSE(vl::historyUsable(true, true, 40.0f));      // a teleport
    CHECK_FALSE(vl::historyUsable(false, true, 0.0f));      // the light was off, a loading screen
    CHECK_FALSE(vl::historyUsable(true, false, 0.0f));      // new size or quality
    // The kept distance: the same surface agrees, a unit walked in front
    // does not, the sky agrees only with the sky.
    CHECK(vl::historyDepthAgrees(20.0f, 20.0f));
    CHECK(vl::historyDepthAgrees(20.0f, 20.8f));
    CHECK_FALSE(vl::historyDepthAgrees(20.0f, 15.0f));
    CHECK(vl::historyDepthAgrees(0.5f, 0.58f));
    CHECK(vl::historyDepthAgrees(vl::kHistorySkyDistance, vl::kHistorySkyDistance));
    CHECK_FALSE(vl::historyDepthAgrees(vl::kHistorySkyDistance, 3000.0f));
    CHECK_FALSE(vl::historyDepthAgrees(20.0f, 0.0f));  // nothing kept
    // A half float holds the sky's distance.
    CHECK(vl::kHistorySkyDistance < 65504.0f);
}

TEST_CASE("volumetric light: the debug view shows faint light ten times as bright", "[volumetric_light]") {
    CHECK(vl::kDebugViewGain == Catch::Approx(10.0f));
    // Nothing is black.
    CHECK(vl::debugViewColor(glm::vec3(0.0f)) == glm::vec3(0.0f));
    // A hundredth of white shows as a tenth.
    CHECK(vl::debugViewColor(glm::vec3(0.01f)).r == Catch::Approx(0.1f));
    // Bright light comes under white without a flat top, its hue kept.
    const glm::vec3 warm(0.2f, 0.1f, 0.05f);
    const glm::vec3 shown = vl::debugViewColor(warm);
    CHECK(shown.r < 1.0f);
    CHECK(shown.r > 0.4f);
    CHECK(shown.g / shown.r == Catch::Approx(0.5f));
    float last = 0.0f;
    for (float x = 0.0f; x <= 1.0f; x += 0.002f) {
        const float y = vl::debugViewColor(glm::vec3(x)).r;
        CHECK(y >= last);
        CHECK(y < 1.0f);
        last = y;
    }
    // The composite's shoulder leaves light under its knee as it is.
    CHECK(vl::compositeShoulder(glm::vec3(0.3f)).r == Catch::Approx(0.3f));
}

TEST_CASE("volumetric light: the shaders say what the arithmetic says", "[volumetric_light]") {
    // Canaries: the GLSL mirrors of volumetric_light_math.hpp.
    const std::string march = wowee::test::slurp("assets/shaders/volumetric_light.comp.glsl");
    CHECK(march.find("const float cap = 16.0;") != std::string::npos);
    CHECK(march.find("float p = phaseHG(cosTheta, 0.8);") != std::string::npos);
    CHECK(march.find("return clamp(0.1 * t, 2.0, 8.0);") != std::string::npos);
    CHECK(march.find("return pointDepth < sceneDepth - 0.1;") != std::string::npos);
    CHECK(march.find("shown += first * second;") != std::string::npos);
    // The march's pattern moves from frame to frame, so the history gathers.
    CHECK(march.find("0.61803399 * float(frameNo)") != std::string::npos);
    // VL2's per-ray weight is gone.
    CHECK(march.find("(share - 0.5) / 0.5") == std::string::npos);
    // VL5: the lamps' rays from some samples, a faint glow asks none, the
    // sky body's two rays after the screen's word on the point beside.
    CHECK(march.find("const int kMaxLampSteps = 16;") != std::string::npos);
    CHECK(vl::kMaxLampSteps == 16);
    CHECK(march.find("const float kLampNegligibleTotal = 9.6e-4;") != std::string::npos);
    CHECK(vl::kLampNegligibleTotal == 9.6e-4f);
    CHECK(march.find("float lampNegligible = kLampNegligibleTotal / float(max(lamps, 1));") != std::string::npos);
    CHECK(march.find("< lampNegligible) continue;") != std::string::npos);
    CHECK(march.find("int lampRays = clamp(int(vl.camForward.w + 0.5), 1, lampSteps);") != std::string::npos);
    CHECK(march.find("int stride = max(lampSteps / lampRays, 1);") != std::string::npos);
    CHECK(march.find("lampLight += unshadowed * (inSight / asked);") != std::string::npos);
    const size_t beside = march.find("if (!besideInAir(q)) continue;");
    const size_t litRay = march.find("float first = vlBodyAsk(litFirst ? p : q, toBody, litFirst, rng);");
    REQUIRE(beside != std::string::npos);
    REQUIRE(litRay != std::string::npos);
    CHECK(beside < litRay);
    const float r = vl::shaftRadius(50.0f);
    CHECK(r == Catch::Approx(vl::kShaftRadiusShare * 50.0f));
    CHECK(vl::kShaftRadiusMin == 2.0f);
    CHECK(vl::kShaftRadiusMax == 8.0f);
    CHECK(vl::kBodyLobeG == 0.8f);
    CHECK(vl::kBodyLobeCap == 16.0f);
    CHECK(vl::kInAirMargin == 0.1f);

    const std::string temporal = wowee::test::slurp("assets/shaders/volumetric_light_temporal.comp.glsl");
    // The weight comes from the CPU (historyWeight), not a constant.
    CHECK(temporal.find("kHistoryWeight") == std::string::npos);
    CHECK(temporal.find("result = history + (current - history) * vl.prevCamPos.w;") != std::string::npos);
    CHECK(temporal.find("const float kSkyDistance = 60000.0;") != std::string::npos);
    CHECK(temporal.find("return abs(expected - kept) <= 0.05 * max(expected, kept) + 0.1;") != std::string::npos);
    CHECK(temporal.find("history = clamp(history, lo, hi);") != std::string::npos);
    // T666: held to the raw march's mean and deviation in the 5x5, not to the
    // blurred light's own 3x3 (whose range was one frame's noise: no history).
    CHECK(vl::kHistoryRangeSigmas == 2.0f);
    CHECK(temporal.find("const float RANGE = 2.0;") != std::string::npos);
    CHECK(temporal.find("layout(set = 1, binding = 4, rgba16f) uniform readonly image2D uMarch;") != std::string::npos);
    CHECK(temporal.find("vec3 lo = min(current, m1 - RANGE * sigma);") != std::string::npos);
    CHECK(temporal.find("vec3 hi = max(current, m1 + RANGE * sigma);") != std::string::npos);
    CHECK(temporal.find("c = imageLoad(uBlurred, q).rgb;") == std::string::npos);
    CHECK(vl::kHistorySkyDistance == 60000.0f);

    const std::string composite = wowee::test::slurp("assets/shaders/volumetric_light_composite.frag.glsl");
    CHECK(composite.find("const float knee = 0.4;") != std::string::npos);
    CHECK(composite.find("light *= push.mode.y;") != std::string::npos);
    const std::string cpp = wowee::test::slurp("src/rendering/volumetric_light.cpp");
    CHECK(cpp.find("volumetric_light::kDebugViewGain") != std::string::npos);
    CHECK(cpp.find("volumetric_light::historyWeight(in.historyFrames, historyHeld_)") != std::string::npos);
    CHECK(cpp.find("params.prevCamPos = glm::vec4(prevCamPos_, historyBlendWeight);") != std::string::npos);
    CHECK(cpp.find("volumetric_light::historyUsable(") != std::string::npos);
    CHECK(cpp.find("volumetric_light_temporal.comp.spv") != std::string::npos);
}

TEST_CASE("volumetric light: the debug view is the last entry of the Debug Graphics view",
          "[volumetric_light][settings]") {
    // User 2026-11-27: not a check box of its own but one of the views
    // "Show instead of the picture" offers, for the session like the others.
    const auto split = [](const std::string& s) {
        std::vector<std::string> out(1);
        for (char c : s) {
            if (c == '|') out.emplace_back();
            else out.back() += c;
        }
        return out;
    };
    const auto* r = row("dbgview");
    REQUIRE(r != nullptr);
    CHECK(r->kind == wowee::ui::SettingKind::Enum);
    CHECK(r->maxValue == 19.0f);
    const auto en = split(r->choices);
    REQUIRE(en.size() == 20);
    CHECK(en[18] == "Volumetric light only (x10)");
    CHECK(en[19] == "Ray traced water: what comes through, traced only");
    CHECK(std::string(r->tooltip).find("ten times") != std::string::npos);
    const auto* de = wowee::ui::germanSettingText("dbgview");
    REQUIRE(de != nullptr);
    REQUIRE(de->choices != nullptr);
    const auto deChoices = split(de->choices);
    REQUIRE(deChoices.size() == 20);
    CHECK(deChoices[18] == "Nur volumetrisches Licht (x10)");
    REQUIRE(de->tooltip != nullptr);
    CHECK(std::string(de->tooltip).find("zehnfach") != std::string::npos);
    // The old check box is gone: no row, no German text, no binding, no
    // field, not in the list applied at startup.
    CHECK(row("dbgvlonly") == nullptr);
    CHECK(wowee::ui::germanSettingText("dbgvlonly") == nullptr);
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const std::string panelHeader = wowee::test::slurp("include/ui/settings_panel.hpp");
    CHECK(panel.find("dbgvlonly") == std::string::npos);
    CHECK(panel.find("pendingDbgVlOnly") == std::string::npos);
    CHECK(panelHeader.find("pendingDbgVlOnly") == std::string::npos);
    const std::string io = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(io.find("dbgvlonly") == std::string::npos);
    // The view number reaches the renderer as the others do; the renderer
    // turns this one into the volumetric light's view and traces no view.
    CHECK(panel.find("renderer->setRtDebugView(pendingDbgView);") != std::string::npos);
    const std::string rendererHeader = wowee::test::slurp("include/rendering/renderer.hpp");
    CHECK(rendererHeader.find("static constexpr int kVolumetricLightOnlyView = 18;") != std::string::npos);
    CHECK(rendererHeader.find("volumetricLightDebugView_ = view == kVolumetricLightOnlyView;") != std::string::npos);
    CHECK(rendererHeader.find("rtDebugView_ = volumetricLightDebugView_ ? 0 : view;") != std::string::npos);
    CHECK(rendererHeader.find("setVolumetricLightDebugView") == std::string::npos);
    // Its gain is the one it had.
    const std::string cppVl = wowee::test::slurp("src/rendering/volumetric_light.cpp");
    CHECK(cppVl.find("volumetric_light::kDebugViewGain") != std::string::npos);
    // Drawn after the eye's exposure, under the interface.
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    const size_t exposure = renderer.find("eyeAdaptation_->composite(currentCmd");
    const size_t debug = renderer.find("volumetricLight_ && volumetricLight_->debugViewDrawn(vkCtx->getCurrentFrame())) {");
    const size_t ui = renderer.find("ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), currentCmd);");
    REQUIRE(exposure != std::string::npos);
    REQUIRE(debug != std::string::npos);
    REQUIRE(ui != std::string::npos);
    CHECK(exposure < debug);
    CHECK(debug < ui);
    // The names over heads are world text with depth: under the debug view
    // they ended the light's rays and stood black in it (V594 note), so both
    // places that draw them leave them out while it is shown: each draws
    // only where the frame's place (worldTextPlace) says, which is none then.
    size_t names = 0, placed = 0;
    for (size_t at = renderer.find("worldText_->render("); at != std::string::npos;
         at = renderer.find("worldText_->render(", at + 1)) {
        ++names;
        const size_t line = renderer.rfind("if (worldTextPlace", at);
        if (line != std::string::npos && at - line < 120) ++placed;
    }
    CHECK(names == 6);  // the scene's two and the water's pass, each before and after the liquid
    CHECK(placed == names);
    wowee::rendering::WorldTextFrame f;
    f.camera = true;
    f.volumetricLightDebugView = true;
    CHECK(wowee::rendering::worldTextPlace(f) == wowee::rendering::WorldTextPlace::None);
    CHECK(wowee::rendering::worldTextPlaceBeforeLiquid(f) == wowee::rendering::WorldTextPlace::None);
    // And the third, over a temporal upscaler's output or before FXAA on
    // its plain path: drawn only under namesHere, which is that place.
    const size_t here = renderer.find("const bool namesHere = ");
    REQUIRE(here != std::string::npos);
    const size_t hereEnd = renderer.find(';', here);
    CHECK(renderer.substr(here, hereEnd - here).find("worldTextPlace_ == WorldTextPlace::AfterUpscale") != std::string::npos);
    CHECK(renderer.find("if (namesHere) {", hereEnd) != std::string::npos);
    CHECK(renderer.find("} else if (namesHere) {", hereEnd) != std::string::npos);
}

TEST_CASE("volumetric light: a lamp's glow fainter by day", "[volumetric_light]") {
    CHECK(vl::lampDaylight(0.0f) == Catch::Approx(1.0f));
    CHECK(vl::lampDaylight(1.0f) == Catch::Approx(vl::kLampDaylightShare));
    CHECK(vl::lampDaylight(2.0f) == Catch::Approx(vl::kLampDaylightShare));
    CHECK(vl::lampDaylight(0.5f) < 1.0f);
    CHECK(vl::lampDaylight(0.5f) > vl::kLampDaylightShare);
    CHECK(vl::kLampDaylightShare > 0.0f);
}

TEST_CASE("volumetric light: a building's own light does not glow in the air", "[volumetric_light]") {
    enum class Src { Model, Fire, Lamp, Building, Unit, Emissive, Particle };
    CHECK_FALSE(vl::glowsInAir(Src::Building, Src::Building));
    for (Src s : {Src::Model, Src::Fire, Src::Lamp, Src::Unit, Src::Emissive, Src::Particle}) {
        CHECK(vl::glowsInAir(s, Src::Building));
    }
}

TEST_CASE("volumetric light: the shadow map's light fades out at its edge", "[volumetric_light]") {
    CHECK(vl::coverageFade(0.0f) == Catch::Approx(1.0f));
    CHECK(vl::coverageFade(0.8f) == Catch::Approx(1.0f));
    CHECK(vl::coverageFade(1.0f) == Catch::Approx(0.0f).margin(1e-6));
    CHECK(vl::coverageFade(1.5f) == Catch::Approx(0.0f).margin(1e-6));
    // Exactly nothing at the edge, on every compiler (macOS CI at 726e08daf).
    CHECK(vl::coverageFade(1.0f) == 0.0f);
    float last = 1.0f;
    for (float e = 0.0f; e <= 1.2f; e += 0.005f) {
        const float f = vl::coverageFade(e);
        INFO("at " << e);
        CHECK(f <= last + 1e-6f);
        CHECK(last - f < 0.04f);  // no step: no hard-edged cone (T434)
        last = f;
    }
}

TEST_CASE("volumetric light: the sky body's lobe has no flat top or rim", "[volumetric_light]") {
    // Rising all the way to the body, held under the cap, never a plateau:
    // the hard cap drew a ring round the moon (T434).
    float last = vl::bodyPhase(-1.0f);
    for (float c = -0.995f; c <= 1.0f; c += 0.005f) {
        const float p = vl::bodyPhase(c);
        INFO("cos " << c);
        CHECK(p > last);
        CHECK(p < vl::kBodyLobeCap);
        last = p;
    }
    // Sideways and behind small beside the forward lobe.
    CHECK(vl::bodyPhase(0.0f) < 0.3f);
    CHECK(vl::bodyPhase(1.0f) > 20.0f * vl::bodyPhase(0.0f));
}

TEST_CASE("volumetric light: the stretch of a ray inside a lamp's reach", "[volumetric_light]") {
    const glm::vec3 eye(0.0f);
    const glm::vec3 forward(1.0f, 0.0f, 0.0f);
    // Straight through: from 5 to 15 yards.
    auto s = vl::segmentThroughSphere(eye, forward, 100.0f, glm::vec3(10.0f, 0.0f, 0.0f), 5.0f);
    REQUIRE(s.has_value());
    CHECK(s->first == Catch::Approx(5.0f));
    CHECK(s->second == Catch::Approx(15.0f));
    // A wall at 8 yards ends it there.
    s = vl::segmentThroughSphere(eye, forward, 8.0f, glm::vec3(10.0f, 0.0f, 0.0f), 5.0f);
    REQUIRE(s.has_value());
    CHECK(s->second == Catch::Approx(8.0f));
    // A wall before the lamp's reach: nothing.
    CHECK_FALSE(vl::segmentThroughSphere(eye, forward, 4.0f, glm::vec3(10.0f, 0.0f, 0.0f), 5.0f).has_value());
    // Standing inside it: from the eye.
    s = vl::segmentThroughSphere(eye, forward, 100.0f, glm::vec3(1.0f, 0.0f, 0.0f), 5.0f);
    REQUIRE(s.has_value());
    CHECK(s->first == Catch::Approx(0.0f).margin(1e-6));
    CHECK(s->second == Catch::Approx(6.0f));
    // Behind the eye, or beside the ray: nothing.
    CHECK_FALSE(vl::segmentThroughSphere(eye, forward, 100.0f, glm::vec3(-10.0f, 0.0f, 0.0f), 5.0f).has_value());
    CHECK_FALSE(vl::segmentThroughSphere(eye, forward, 100.0f, glm::vec3(10.0f, 6.0f, 0.0f), 5.0f).has_value());
}

TEST_CASE("volumetric light: no sun or moon in the air where the sky draws none", "[volumetric_light]") {
    // Under a sky model that hides the client's own sky (Ulduar's
    // StormPeaks_SkyC_Ulduar, the Oculus' ColdarraSky: LightSkybox flags 0x1),
    // noon or night alike (T670).
    vl::BodyShares s = vl::bodyShares(0.8f, 0.5f, false);
    CHECK(s.sun == 0.0f);
    CHECK(s.moon == 0.0f);
    s = vl::bodyShares(-0.3f, 0.4f, false);
    CHECK(s.sun == 0.0f);
    CHECK(s.moon == 0.0f);
    // Where it draws them, as before.
    s = vl::bodyShares(0.8f, 0.5f, true);
    CHECK(s.sun == Catch::Approx(1.0f));
}

TEST_CASE("volumetric light: the sky body's light only from a body that is up", "[volumetric_light]") {
    // Noon: the sun's, no moon.
    vl::BodyShares s = vl::bodyShares(0.8f, 0.5f);
    CHECK(s.sun == Catch::Approx(1.0f));
    CHECK(s.moon == Catch::Approx(0.0f).margin(1e-6));
    // Night with the moon up: hers alone.
    s = vl::bodyShares(-0.3f, 0.4f);
    CHECK(s.sun == 0.0f);
    CHECK(s.moon == Catch::Approx(1.0f));
    // Night with the moon down too: none.
    s = vl::bodyShares(-0.3f, -0.1f);
    CHECK(s.sun == 0.0f);
    CHECK(s.moon == 0.0f);
    // At the horizon the two hand over and never add past one.
    for (float h = -0.1f; h <= 0.12f; h += 0.01f) {
        s = vl::bodyShares(h, 0.5f);
        INFO("sun at " << h);
        CHECK(s.sun + s.moon <= 1.0f + 1e-5f);
        CHECK(s.sun >= 0.0f);
        CHECK(s.moon >= 0.0f);
    }
    // The forward lobe whole whether the disc is seen or not (U23): behind
    // leaves is where the shafts are.
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(renderer.find("lobeShare(") == std::string::npos);
}

TEST_CASE("volumetric light: the phase function is the mist's", "[volumetric_light]") {
    // Even scattering is 1; forward many times that, sideways less.
    CHECK(vl::phaseHG(0.3f, 0.0f) == Catch::Approx(1.0f));
    CHECK(vl::phaseHG(1.0f, 0.7f) > 10.0f);
    CHECK(vl::phaseHG(0.0f, 0.7f) < 0.5f);
    CHECK(vl::phaseHG(-1.0f, 0.7f) < vl::phaseHG(0.0f, 0.7f));
}

TEST_CASE("volumetric light: thicker air in foggy zones, at dawn and in rain", "[volumetric_light]") {
    // A clear plain at noon.
    CHECK(vl::airFactor(900.0f, 12.0f, 0.0f, 0.0f) == Catch::Approx(1.0f));
    // Duskwood's fog, nearer.
    CHECK(vl::airFactor(525.0f, 12.0f, 0.0f, 0.0f) > 1.5f);
    // Held to a range either way.
    CHECK(vl::airFactor(10.0f, 12.0f, 0.0f, 0.0f) == Catch::Approx(2.0f));
    CHECK(vl::airFactor(99999.0f, 12.0f, 0.0f, 0.0f) == Catch::Approx(0.6f));
    // No fog known: as clear.
    CHECK(vl::airFactor(0.0f, 12.0f, 0.0f, 0.0f) == Catch::Approx(1.0f));
    // Half past six in the morning, and gone by nine.
    CHECK(vl::airFactor(900.0f, 6.5f, 0.0f, 0.0f) == Catch::Approx(1.8f));
    CHECK(vl::airFactor(900.0f, 9.0f, 0.0f, 0.0f) == Catch::Approx(1.0f));
    // Rain and snow.
    CHECK(vl::airFactor(900.0f, 12.0f, 1.0f, 0.0f) == Catch::Approx(2.2f));
    CHECK(vl::airFactor(900.0f, 12.0f, 0.0f, 1.0f) == Catch::Approx(1.8f));
    // All of them at once: held under a milky wall.
    CHECK(vl::airFactor(300.0f, 6.5f, 1.0f, 1.0f) == Catch::Approx(vl::kMaxAirFactor));
}

TEST_CASE("volumetric light: the most important lamps that reach the view", "[volumetric_light]") {
    std::vector<Lamp> lamps(5);
    lamps[0] = {{10.0f, 0.0f, 0.0f}, 5.0f};
    lamps[1] = {{200.0f, 0.0f, 0.0f}, 5.0f};  // too far
    lamps[2] = {{20.0f, 0.0f, 0.0f}, 0.0f};   // no reach
    lamps[3] = {{30.0f, 0.0f, 0.0f}, 8.0f};
    lamps[4] = {{40.0f, 0.0f, 0.0f}, 8.0f};
    const auto all = vl::pickLights(lamps, glm::vec3(0.0f), 80.0f, 32);
    CHECK(all == std::vector<size_t>{0, 3, 4});
    // Cut to the count, keeping the order.
    const auto two = vl::pickLights(lamps, glm::vec3(0.0f), 80.0f, 2);
    CHECK(two == std::vector<size_t>{0, 3});
    // A lamp just past the range whose reach comes inside it is kept.
    std::vector<Lamp> edge(1);
    edge[0] = {{85.0f, 0.0f, 0.0f}, 8.0f};
    CHECK(vl::pickLights(edge, glm::vec3(0.0f), 80.0f, 32).size() == 1);
}

TEST_CASE("volumetric light: the march ranks the lamps by how their glow shows", "[volumetric_light]") {
    // A list ranked for the trace put wide room glows far off first,
    // and a lit lamp post ten yards away fell past the march's count.
    struct Lit {
        glm::vec3 position;
        float attenuationEnd;
        float strength;
    };
    std::vector<Lit> lamps = {
        {{60.0f, 0.0f, 0.0f}, 48.0f, 1.17f},  // a room's wide glow, far off
        {{70.0f, 0.0f, 0.0f}, 48.0f, 1.17f},
        {{10.0f, 0.0f, 0.0f}, 20.0f, 0.48f},  // the lamp post near the eye
        {{200.0f, 0.0f, 0.0f}, 5.0f, 9.0f},   // out of range
        {{12.0f, 0.0f, 0.0f}, 0.0f, 1.0f},    // no reach
    };
    const auto strengthOf = [](const Lit& l) { return l.strength; };
    const auto two = vl::pickLights(lamps, glm::vec3(0.0f), 80.0f, 2, strengthOf);
    CHECK(two == std::vector<size_t>{2, 0});
    const auto all = vl::pickLights(lamps, glm::vec3(0.0f), 80.0f, 32, strengthOf);
    CHECK(all == std::vector<size_t>{2, 0, 1});
    // Nearer is more; a stronger lamp more at the same distance; inside the
    // core no more than at it.
    CHECK(vl::glowInView(1.0f, 10.0f, 9.0f) > vl::glowInView(1.0f, 20.0f, 9.0f));
    CHECK(vl::glowInView(1.0f, 10.0f, 9.0f) > vl::glowInView(0.5f, 10.0f, 9.0f));
    CHECK(vl::glowInView(1.0f, 0.0f, 9.0f) == vl::glowInView(1.0f, vl::glowCore(9.0f), 9.0f));
    CHECK(vl::glowInView(0.0f, 10.0f, 9.0f) == 0.0f);
    // The renderer ranks so.
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(r.find("pickLights(glowing, in.cameraPos, kLampRange, budget.maxLights, strengthOf)") != std::string::npos);
}

TEST_CASE("volumetric light: the lamps' summed glow is held softly under a ceiling", "[volumetric_light]") {
    const float scatter = 0.0423f;  // Ultra Super, 1000 %, Dalaran at night
    // One lamp seen through its middle: glowFalloff across its reach.
    float one = 0.0f;
    const float end = 27.0f;
    const int n = 20000;
    for (int i = 0; i < n; ++i) {
        const float x = -end + (2.0f * end) * (static_cast<float>(i) + 0.5f) / static_cast<float>(n);
        one += vl::glowFalloff(std::abs(x), end) * (2.0f * end / static_cast<float>(n));
    }
    CHECK(one == Catch::Approx(8.9f).margin(0.1f));
    const glm::vec3 single = glm::vec3(1.0f, 0.78f, 0.48f) * (one * scatter);
    // One lamp barely, three lined up somewhat, a pile of twenty to a third.
    CHECK(vl::lampCapped(single, scatter).r / single.r > 0.9f);
    CHECK(vl::lampCapped(3.0f * single, scatter).r / (3.0f * single.r) > 0.75f);
    CHECK(vl::lampCapped(20.0f * single, scatter).r / (20.0f * single.r) < 0.4f);
    // The hue kept; never more than the ceiling; nothing stays nothing.
    const glm::vec3 c = vl::lampCapped(20.0f * single, scatter);
    CHECK(c.g / c.r == Catch::Approx(0.78f));
    CHECK(vl::lampCapped(glm::vec3(1e6f), scatter).r <= vl::kLampInScatterCap * scatter);
    CHECK(vl::lampCapped(glm::vec3(0.0f), scatter) == glm::vec3(0.0f));
    // The march applies the same ceiling to the lamps' sum only.
    const std::string g = wowee::test::slurp("assets/shaders/volumetric_light.comp.glsl");
    CHECK(g.find("const float kLampInScatterCap = 100.0;") != std::string::npos);
    CHECK(g.find("lampLight += unshadowed * (inSight / asked);") != std::string::npos);
    CHECK(g.find("light += vlLampCapped(lampLight, vl.air.y);") != std::string::npos);
    CHECK(vl::kLampInScatterCap == 100.0f);
}

TEST_CASE("volumetric light: three Debug Glow sliders, 200 % by default", "[volumetric_light][settings]") {
    // User request 2026-11-27 (VL3): the sun's, the moon's and the lamps'
    // part each as a percent of today's, live. 200 by default (user
    // 2026-11-27), also for a settings file that has none of them.
    struct Slider {
        const char* key;
        const char* fileKey;
        const char* field;
        const char* german;
        int byDefault;
        float inPresets;
    };
    // The lamps at 500 by default and above Ultra (user decision
    // 2026-12-29; 1000 in the presets before).
    const Slider sliders[] = {
        {"dbgvlsun", "dbg_vl_sun", "pendingDbgVlSun", "VL Sonne %", 200, 1000.0f},
        {"dbgvlmoon", "dbg_vl_moon", "pendingDbgVlMoon", "VL Mond %", 200, 1000.0f},
        {"dbgvllights", "dbg_vl_lights", "pendingDbgVlLights", "VL Lichter %", 500, 500.0f},
    };
    const std::string io = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    const std::string header = wowee::test::slurp("include/ui/settings_panel.hpp");
    for (const Slider& s : sliders) {
        INFO(s.key);
        const auto* r = row(s.key);
        REQUIRE(r != nullptr);
        CHECK(r->kind == wowee::ui::SettingKind::Int);
        CHECK(r->minValue == 0.0f);
        CHECK(r->maxValue == 1000.0f);  // user 2026-12-09 (400 before)
        CHECK(r->step == 5.0f);
        CHECK(r->defaultValue == static_cast<float>(s.byDefault));
        CHECK(std::string(r->category) == "Debug Glow");
        CHECK(std::string(r->enabledWhen) == "volumetriclight");
        // The panel opens there when the file has no value; the presets
        // above Ultra set the user's own, ten times the base (2026-12-12).
        CHECK(header.find(std::string("int ") + s.field + " = " + std::to_string(s.byDefault) + ";") !=
              std::string::npos);
        bool inPreset = false;
        for (const auto& e : wowee::ui::kUltraDebugValues) {
            if (std::string(e.key) == s.key) {
                inPreset = true;
                CHECK(e.value == s.inPresets);
            }
        }
        CHECK(inPreset);
        const auto* de = wowee::ui::germanSettingText(s.key);
        REQUIRE(de != nullptr);
        REQUIRE(de->label != nullptr);
        CHECK(std::string(de->label) == s.german);
        CHECK(characters(de->label) <= 24);
        REQUIRE(de->tooltip != nullptr);
        CHECK(std::string(de->tooltip).size() > 40);
        CHECK(std::string(de->tooltip).find("Standard " + std::to_string(s.byDefault)) != std::string::npos);
        CHECK(std::string(r->tooltip).find("Default " + std::to_string(s.byDefault) + ".") != std::string::npos);
        // Saved, loaded clamped to the row's range, bound, applied live.
        CHECK(io.find(std::string("out << \"") + s.fileKey + "=\" << settingsPanel_." + s.field) != std::string::npos);
        CHECK(io.find(std::string("key == \"") + s.fileKey + "\") settingsPanel_." + s.field +
                      " = std::clamp(std::stoi(val), 0, 1000)") != std::string::npos);
        CHECK(panel.find(std::string("{.key = \"") + s.key + "\", .asInt = &SettingsPanel::" + s.field + "}") !=
              std::string::npos);
        CHECK(panel.find(std::string("key == \"") + s.key + "\"") != std::string::npos);
    }
    CHECK(panel.find("t.volumetricSun = pct(static_cast<float>(pendingDbgVlSun));") != std::string::npos);
    CHECK(panel.find("t.volumetricMoon = pct(static_cast<float>(pendingDbgVlMoon));") != std::string::npos);
    CHECK(panel.find("t.volumetricLights = pct(static_cast<float>(pendingDbgVlLights));") != std::string::npos);
}

TEST_CASE("volumetric light: the smoothing slider, 1-60 frames, 20 by default", "[volumetric_light][settings]") {
    // User request 2026-11-27 (VL5): five frames were too few for the grain.
    const auto* r = row("dbgvlhistory");
    REQUIRE(r != nullptr);
    CHECK(r->kind == wowee::ui::SettingKind::Int);
    CHECK(r->minValue == static_cast<float>(vl::kHistoryFramesMin));
    CHECK(r->maxValue == static_cast<float>(vl::kHistoryFramesMax));
    CHECK(r->step == 1.0f);
    CHECK(r->defaultValue == static_cast<float>(vl::kHistoryFramesDefault));
    // Beside the three VL sliders on Debug Glow.
    CHECK(std::string(r->category) == "Debug Glow");
    CHECK(std::string(r->enabledWhen) == "volumetriclight");
    std::size_t count = 0;
    const auto* schema = wowee::ui::clientSettingsSchema(count);
    std::size_t lights = count, history = count;
    for (std::size_t i = 0; i < count; ++i) {
        if (std::string(schema[i].key) == "dbgvllights") lights = i;
        if (std::string(schema[i].key) == "dbgvlhistory") history = i;
    }
    CHECK(history == lights + 1);
    const auto* de = wowee::ui::germanSettingText("dbgvlhistory");
    REQUIRE(de != nullptr);
    REQUIRE(de->label != nullptr);
    CHECK(std::string(de->label) == "VL Glättung (Bilder)");
    CHECK(characters(de->label) <= 24);
    REQUIRE(de->tooltip != nullptr);
    CHECK(std::string(de->tooltip).find("Standard 20") != std::string::npos);
    // The panel's field opens at the default when the file has none; saved,
    // loaded clamped to 1-60, bound, applied live; the presets above Ultra
    // set the user's 60.
    const std::string header = wowee::test::slurp("include/ui/settings_panel.hpp");
    CHECK(header.find("int pendingDbgVlHistory = 20;") != std::string::npos);
    const std::string io = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(io.find("out << \"dbg_vl_history=\" << settingsPanel_.pendingDbgVlHistory") != std::string::npos);
    CHECK(io.find("key == \"dbg_vl_history\") settingsPanel_.pendingDbgVlHistory = std::clamp(std::stoi(val), 1, 60)") !=
          std::string::npos);
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    CHECK(panel.find("{.key = \"dbgvlhistory\", .asInt = &SettingsPanel::pendingDbgVlHistory}") != std::string::npos);
    CHECK(panel.find("key == \"dbgvlhistory\"") != std::string::npos);
    CHECK(panel.find("t.volumetricHistoryFrames = pendingDbgVlHistory;") != std::string::npos);
    bool inPreset = false;
    for (const auto& e : wowee::ui::kUltraDebugValues) {
        if (std::string(e.key) == "dbgvlhistory") {
            inPreset = true;
            CHECK(e.value == 5.0f);
        }
    }
    CHECK(inPreset);
    // The renderer clamps what it hands on, and its own default agrees.
    const std::string rendererHeader = wowee::test::slurp("include/rendering/renderer.hpp");
    CHECK(rendererHeader.find("int volumetricHistoryFrames = 20;") != std::string::npos);
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(renderer.find("in.historyFrames = volumetric_light::clampHistoryFrames(lightingTune_.volumetricHistoryFrames);") !=
          std::string::npos);
}

TEST_CASE("volumetric light: a saved High stays High with Medium in the menu", "[volumetric_light][settings]") {
    // A file from before Medium has volumetric_light=0/1/2: off, low, high.
    CHECK(vl::qualityFromIndex(vl::qualityIndexFromLegacy(0)) == vl::Quality::Off);
    CHECK(vl::qualityFromIndex(vl::qualityIndexFromLegacy(1)) == vl::Quality::Low);
    CHECK(vl::qualityFromIndex(vl::qualityIndexFromLegacy(2)) == vl::Quality::High);
    // Each of the four, written as both keys and read back the way
    // loadSettings does (the new key wins, in either order in the file).
    for (int index = 0; index <= vl::kQualityIndexMax; ++index) {
        INFO(index);
        const int legacy = vl::legacyFromQualityIndex(index);
        CHECK(legacy >= 0);
        CHECK(legacy <= 2);
        for (const bool newKeyFirst : {false, true}) {
            int loaded = -1;
            bool levelLoaded = false;
            const auto readLegacy = [&] {
                if (!levelLoaded) loaded = vl::qualityIndexFromLegacy(legacy);
            };
            const auto readLevel = [&] {
                loaded = std::clamp(index, 0, vl::kQualityIndexMax);
                levelLoaded = true;
            };
            if (newKeyFirst) {
                readLevel();
                readLegacy();
            } else {
                readLegacy();
                readLevel();
            }
            CHECK(loaded == index);
        }
        // A build without Medium reads the older key: Medium and High as High.
        CHECK(vl::qualityIndexFromLegacy(legacy) == (index >= 2 ? vl::kQualityIndexMax : index));
    }
    // The user's own file of 2026-12-12 has the older key's 2: High.
    const std::string file = wowee::test::slurp("tests/data/ultra_super_user_settings.cfg");
    CHECK(file.find("volumetric_light=2") != std::string::npos);
    CHECK(file.find("volumetric_light_level=") == std::string::npos);
    // And a first start, Ultra Super, is High.
    CHECK(vl::qualityFromIndex(static_cast<int>(wowee::ui::presetExtraValue(
              wowee::ui::kDefaultGraphicsPreset, "volumetriclight", -1.0f))) == vl::Quality::High);
}

TEST_CASE("volumetric light: 100 % leaves each term as it is, others scale it", "[volumetric_light]") {
    // The slider's percent over 100, as applyLightingTune makes it.
    const float hundred = 100.0f / 100.0f;
    for (const vl::Quality q : {vl::Quality::Low, vl::Quality::High}) {
        const vl::Scatter s = vl::scatterFor(q);
        CHECK(vl::tunedScatter(s.body, hundred) == s.body);
        CHECK(vl::tunedScatter(s.body * vl::kMoonScatterShare, hundred) == s.body * vl::kMoonScatterShare);
        CHECK(vl::tunedScatter(s.lamp, hundred) == s.lamp);
        CHECK(vl::tunedScatter(s.lamp, 0.0f) == 0.0f);
        CHECK(vl::tunedScatter(s.lamp, 4.0f) == Catch::Approx(4.0f * s.lamp));
        CHECK(vl::tunedScatter(s.body, 0.5f) == Catch::Approx(0.5f * s.body));
        CHECK(vl::tunedScatter(s.body, -1.0f) == 0.0f);
        // Up to 1000 % (user 2026-12-09), no further, and never NaN.
        CHECK(vl::tunedScatter(s.lamp, 10.0f) == Catch::Approx(10.0f * s.lamp));
        CHECK(vl::tunedScatter(s.lamp, 50.0f) == Catch::Approx(vl::kTunedShareMax * s.lamp));
        CHECK(vl::tunedScatter(s.body, std::numeric_limits<float>::quiet_NaN()) == 0.0f);
        CHECK(std::isfinite(vl::tunedScatter(s.body, std::numeric_limits<float>::infinity())));
    }
    CHECK(vl::kTunedShareMax == 10.0f);
    // The schema's maximum is the same 1000 %.
    for (const char* key : {"dbgvlsun", "dbgvlmoon", "dbgvllights"}) {
        const auto* r = row(key);
        REQUIRE(r != nullptr);
        CHECK(r->maxValue == vl::kTunedShareMax * 100.0f);
    }
    // The march and its history keep the image finite at any slider.
    for (const char* path : {"assets/shaders/volumetric_light.comp.glsl",
                             "assets/shaders/volumetric_light_temporal.comp.glsl"}) {
        const std::string src = wowee::test::slurp(path);
        CHECK(src.find("if (any(isnan(c)) || any(isinf(c))) return vec3(0.0);") != std::string::npos);
        CHECK(src.find("vec4(vlFinite(") != std::string::npos);
    }
    // The renderer scales each term by its own slider only.
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(r.find("tunedScatter(bodyScatter, lightingTune_.volumetricSun)") != std::string::npos);
    CHECK(r.find("in.debugView = volumetricLightDebugView_;") != std::string::npos);
    CHECK(r.find("tunedScatter(bodyScatter, lightingTune_.volumetricMoon)") != std::string::npos);
    CHECK(r.find("tunedScatter(scatter.lamp, lightingTune_.volumetricLights)") != std::string::npos);
}

// "VL lamp rays" (user decision 2026-12-17): the rays per lamp as a
// row of its own, 1 by default and in every preset, 4 the picture High drew
// before it.
TEST_CASE("volumetric light: the lamp rays row", "[volumetric_light][settings]") {
    const auto* r = row("vllamprays");
    REQUIRE(r != nullptr);
    CHECK(r->kind == wowee::ui::SettingKind::Int);
    CHECK(r->minValue == 1.0f);
    CHECK(r->maxValue == 5.0f);
    CHECK(r->step == 1.0f);
    CHECK(r->defaultValue == 1.0f);
    CHECK(static_cast<int>(r->defaultValue) == vl::kDefaultLampRays);
    CHECK(static_cast<int>(r->maxValue) == vl::kMaxLampRays);
    // On the volumetric light's page, greyed while it is off.
    CHECK(std::string(r->category) == "Detail");
    CHECK(std::string(r->enabledWhen) == "volumetriclight");

    const auto* de = wowee::ui::germanSettingText("vllamprays");
    REQUIRE(de != nullptr);
    REQUIRE(de->label != nullptr);
    CHECK(std::string(de->label) == "VL-Lampenstrahlen");
    CHECK(characters(de->label) <= 24);
    REQUIRE(de->tooltip != nullptr);
    CHECK(std::string(de->tooltip).size() > 40);

    // Saved and loaded; a file without the key keeps the default, 1.
    const std::string io = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    CHECK(io.find("out << \"vl_lamp_rays=\" << settingsPanel_.pendingVlLampRays") != std::string::npos);
    CHECK(io.find("key == \"vl_lamp_rays\") settingsPanel_.pendingVlLampRays = std::clamp(std::stoi(val), 1, 5)") !=
          std::string::npos);
    const std::string header = wowee::test::slurp("include/ui/settings_panel.hpp");
    CHECK(header.find("int pendingVlLampRays = 1;") != std::string::npos);
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    CHECK(panel.find("{.key = \"vllamprays\",     .asInt   = &SettingsPanel::pendingVlLampRays}") != std::string::npos);
    CHECK(panel.find("renderer->setVolumetricLightLampRays(pendingVlLampRays)") != std::string::npos);
    CHECK(panel.find("\"vllamprays\", \"lensflare\",") != std::string::npos);

    // Every preset sets it to 1: Ultra Super, Plus and Mega by their list,
    // the others to the row's default.
    for (int stored = 0; stored <= wowee::ui::kGraphicsPresetCount; ++stored) {
        INFO("stored preset " << stored);
        bool seen = false;
        for (const auto& v : wowee::ui::presetRowValues(stored)) {
            if (std::string(v.row->key) != "vllamprays") continue;
            seen = true;
            CHECK(v.value == 1.0f);
        }
        CHECK(seen);
    }
    CHECK(wowee::ui::presetExtraValue(wowee::ui::kPresetUltraSuper, "vllamprays", -1.0f) == 1.0f);
    CHECK(wowee::ui::presetExtraValue(wowee::ui::kPresetUltraMega, "vllamprays", -1.0f) == 1.0f);
    CHECK(wowee::ui::presetExtraValue(wowee::ui::kPresetUltraPlus, "vllamprays", -1.0f) == 1.0f);
}

TEST_CASE("volumetric light: the row's rays per lamp in the budget", "[volumetric_light]") {
    const vl::Budget high = vl::budgetFor(vl::Quality::High);
    const vl::Budget low = vl::budgetFor(vl::Quality::Low);
    // 4 on High is High as it was; the rest only the rays change.
    const vl::Budget four = vl::withLampRays(high, 4);
    CHECK(four.lampRays == high.lampRays);
    CHECK(four.divisor == high.divisor);
    CHECK(four.sunSteps == high.sunSteps);
    CHECK(four.lightSteps == high.lightSteps);
    CHECK(four.maxLights == high.maxLights);
    for (int rays = 1; rays <= vl::kMaxLampRays; ++rays) {
        CHECK(vl::lampRaysFor(high.lightSteps, vl::withLampRays(high, rays)) == static_cast<unsigned>(rays));
    }
    // Clamped to the row's range; Low at the default as it was; Off stays off.
    CHECK(vl::withLampRays(high, 0).lampRays == 1);
    CHECK(vl::withLampRays(high, 9).lampRays == 5);
    CHECK(vl::withLampRays(low, vl::kDefaultLampRays).lampRays == low.lampRays);
    CHECK(vl::withLampRays(vl::budgetFor(vl::Quality::Off), 4).lampRays == 0);
    // More rays than samples: every sample asks.
    CHECK(vl::lampRaysFor(low.lightSteps, vl::withLampRays(low, 5)) == low.lightSteps);
}

TEST_CASE("volumetric light: which samples ask, for every ray count", "[volumetric_light]") {
    // A count that divides the samples asks every stride-th from the pick,
    // as the march always did; any other that many, each once.
    for (unsigned steps : {4u, 8u}) {
        for (unsigned rays = 1; rays <= steps; ++rays) {
            for (float turn : {0.0f, 0.13f, 0.5f, 0.77f, 0.999f}) {
                INFO("steps " << steps << " rays " << rays << " turn " << turn);
                std::vector<bool> asked(steps, false);
                for (unsigned j = 0; j < rays; ++j) {
                    const unsigned k = vl::lampRaySample(steps, rays, j, turn);
                    REQUIRE(k < steps);
                    CHECK(!asked[k]);
                    asked[k] = true;
                }
                if (steps % rays == 0) {
                    const unsigned stride = vl::lampRayStride(steps, rays);
                    const unsigned pick = static_cast<unsigned>(turn * static_cast<float>(stride)) % stride;
                    for (unsigned j = 0; j < rays; ++j) CHECK(vl::lampRaySample(steps, rays, j, turn) == pick + j * stride);
                }
            }
        }
    }
    // The march mirrors it.
    const std::string shader = wowee::test::slurp("assets/shaders/volumetric_light.comp.glsl");
    CHECK(shader.find("bool evenStride = lampSteps % lampRays == 0;") != std::string::npos);
    CHECK(shader.find("for (int j = 0; j < lampRays; ++j) {") != std::string::npos);
}

TEST_CASE("volumetric light: the lamp parameters are a storage buffer of 512", "[volumetric_light]") {
    // Past the 16 KiB a uniform buffer is sure of: a storage buffer, in both
    // shaders that read it, the same array size as kMaxLights.
    for (const char* path : {"assets/shaders/volumetric_light.comp.glsl",
                             "assets/shaders/volumetric_light_temporal.comp.glsl"}) {
        const std::string src = wowee::test::slurp(path);
        CHECK(src.find("layout(std430, set = 1, binding = 0) readonly buffer VLParams {") != std::string::npos);
        CHECK(src.find("uniform VLParams") == std::string::npos);
        CHECK(src.find("VLLight lights[512];  // volumetric_light::kMaxLights") != std::string::npos);
    }
    const std::string march = wowee::test::slurp("assets/shaders/volumetric_light.comp.glsl");
    CHECK(march.find("int lamps = min(vl.modes.x, 512);") != std::string::npos);
    const std::string cpp = wowee::test::slurp("src/rendering/volumetric_light.cpp");
    CHECK(cpp.find("VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER") == std::string::npos);
    CHECK(cpp.find("bufCI.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;") != std::string::npos);
    // The traced march adds the parameters' buffer to the scene's, against
    // the device's per-stage limit.
    CHECK(cpp.find("sceneStorageBuffers + kParamsStorageBuffers > maxStageStorageBuffers_") != std::string::npos);
    CHECK(cpp.find("static_assert(volumetric_light::kMaxLights >= static_cast<unsigned>(rt_lights::kDefaultLightLimit)") !=
          std::string::npos);
}

TEST_CASE("volumetric light: a unit's box is no exemption for the air in it", "[volumetric_light][rt]") {
    // The march's rays start in the air: taken for the unit, the air in a
    // unit's box saw past its body to the lamps the air beside it did not,
    // and the box stood in the light with straight, upright sides.
    const std::string vl = wowee::test::slurp("assets/shaders/volumetric_light.comp.glsl");
    const size_t main = vl.find("void main()");
    REQUIRE(main != std::string::npos);
    const size_t self = vl.find("rtBoxIsSelf = false;", main);
    REQUIRE(self != std::string::npos);
    CHECK(self < vl.find("vlBodyAsk(", main));
    CHECK(self < vl.find("hidden = rtOccluded(", main));
}
