// The eye's adaptation under the ray traced lighting (eye_adaptation.hpp).
// Daylight must come out at an exposure of exactly one - the traced world
// in the open is meant to look as it does without it - a room only part of
// the way brighter and never past the limits, and the eye quicker into the
// light than out of it.
#include <catch_amalgamated.hpp>

#include "rendering/depth_convention.hpp"
#include "rendering/eye_adaptation.hpp"
#include "rendering/eye_self_lit.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <vector>

using namespace wowee::rendering::eye_adaptation;

TEST_CASE("the neutral band is left at an exposure of one", "[eye]") {
    const Params p;
    CHECK(exposureFor(p.neutralLow) == 1.0f);
    CHECK(exposureFor(p.neutralHigh) == 1.0f);
    CHECK(exposureFor(0.5f * (p.neutralLow + p.neutralHigh)) == 1.0f);
}

TEST_CASE("darker than the band brightens, brighter darkens, part of the way and within limits",
          "[eye]") {
    const Params p;
    // Half a stop under: a quarter stop up; half over: a quarter down.
    CHECK(exposureFor(p.neutralLow - 0.5f) == Catch::Approx(std::exp2(0.25f)));
    CHECK(exposureFor(p.neutralHigh + 0.5f) == Catch::Approx(std::exp2(-0.25f)));
    // Far out either way: no further than the limits.
    CHECK(exposureFor(p.neutralLow - 20.0f) == Catch::Approx(p.maxExposure));
    CHECK(exposureFor(p.neutralHigh + 20.0f) == Catch::Approx(p.minExposure));
    // Monotonic: a darker scene never gets less exposure.
    float last = exposureFor(p.neutralHigh + 5.0f);
    for (float l = p.neutralHigh + 5.0f; l >= p.neutralLow - 5.0f; l -= 0.25f) {
        const float e = exposureFor(l);
        CHECK(e >= last);
        last = e;
    }
}

TEST_CASE("the eye follows into the light faster than into the dark", "[eye]") {
    const Params p;
    // A second after a two-stop change either way.
    float up = -4.0f, down = -2.0f;
    for (int i = 0; i < 60; ++i) {
        up = adapt(up, -2.0f, 1.0f / 60.0f);
        down = adapt(down, -4.0f, 1.0f / 60.0f);
    }
    const float upShare = (up - -4.0f) / 2.0f;
    const float downShare = (-2.0f - down) / 2.0f;
    CHECK(upShare > downShare);
    // Into the light: most of the way within a second. Into the dark: well
    // under half, but on its way.
    CHECK(upShare > 0.8f);
    CHECK(downShare > 0.2f);
    CHECK(downShare < 0.5f);
    // It never overshoots, however long the step.
    CHECK(adapt(-4.0f, -2.0f, 100.0f) <= -2.0f);
    CHECK(adapt(-4.0f, -2.0f, 100.0f) == Catch::Approx(-2.0f));
    // No time, no change.
    CHECK(adapt(-4.0f, -2.0f, 0.0f) == -4.0f);
    // Frame-rate independent: two half steps are one whole one.
    const float whole = adapt(-4.0f, -2.0f, 0.2f);
    const float halves = adapt(adapt(-4.0f, -2.0f, 0.1f), -2.0f, 0.1f);
    CHECK(halves == Catch::Approx(whole));
}

TEST_CASE("an eye that starts looking starts at an exposure of one", "[eye]") {
    const Params p;
    for (float measured : {-12.0f, -5.0f, -3.0f, -1.0f, 0.0f}) {
        CHECK(exposureFor(initialAdaptation(measured)) == 1.0f);
    }
}

TEST_CASE("the picture's luminance is the mean of its logs, in either byte order", "[eye]") {
    // Uniform mid grey: one value whatever the order.
    std::vector<uint8_t> grey(16 * 8 * 4, 128);
    const float g = measureLog2(grey.data(), 16, 8, false);
    CHECK(g == Catch::Approx(std::log2(std::pow(128.0f / 255.0f, 2.2f))).margin(1e-4));
    CHECK(measureLog2(grey.data(), 16, 8, true) == Catch::Approx(g));

    // Pure red read as RGBA, and the same bytes read as BGRA are pure blue:
    // red weighs three times what blue does.
    std::vector<uint8_t> red(4 * 4, 0);
    for (size_t i = 0; i < red.size(); i += 4) red[i] = 255;
    CHECK(measureLog2(red.data(), 2, 2, false) == Catch::Approx(std::log2(0.2126f)));
    CHECK(measureLog2(red.data(), 2, 2, true) == Catch::Approx(std::log2(0.0722f)));

    // Half white, half black: the geometric mean, which a single bright
    // patch cannot drag up the way an arithmetic one would.
    std::vector<uint8_t> half(4 * 4, 0);
    for (size_t i = 0; i < 8; ++i) half[i] = 255;
    const float h = measureLog2(half.data(), 2, 2, false);
    CHECK(h == Catch::Approx(0.5f * (0.0f + std::log2(1.0f / 1024.0f))).margin(1e-3));

    CHECK(measureLog2(nullptr, 2, 2, false) == 0.0f);
}

TEST_CASE("the settings' defaults are the eye as it has always been", "[eye]") {
    const Params p = paramsFor(kDefaultBrighteningPercent, kDefaultSeconds);
    const Params d;
    CHECK(p.maxExposure == d.maxExposure);
    CHECK(p.minExposure == d.minExposure);
    CHECK(p.toBrighterSeconds == d.toBrighterSeconds);
    CHECK(p.toDarkerSeconds == d.toDarkerSeconds);
    CHECK(d.maxExposure == Catch::Approx(1.3f));
    CHECK(d.toDarkerSeconds == Catch::Approx(2.5f));
}

TEST_CASE("brightening 0 leaves every view at an exposure of one", "[eye]") {
    const Params p = paramsFor(0, kDefaultSeconds);
    CHECK(p.maxExposure == 1.0f);
    CHECK(p.minExposure == 1.0f);
    for (float adapted : {-14.0f, -8.0f, -5.0f, -2.0f, 0.0f}) {
        CHECK(exposureFor(adapted, p) == 1.0f);
    }
}

TEST_CASE("brightening is the most a dark view is lifted, darkening going with it", "[eye]") {
    CHECK(paramsFor(50, kDefaultSeconds).maxExposure == Catch::Approx(1.5f));
    const Params most = paramsFor(100, kDefaultSeconds);
    CHECK(most.maxExposure == Catch::Approx(2.0f));
    CHECK(most.minExposure == 0.5f);  // held at half
    CHECK(exposureFor(-20.0f, most) == Catch::Approx(2.0f));
    // Out of range is held to it.
    CHECK(paramsFor(250, kDefaultSeconds).maxExposure == Catch::Approx(2.0f));
    CHECK(paramsFor(-5, kDefaultSeconds).maxExposure == 1.0f);
    // More brightening never darkens less.
    float lastMin = 1.0f;
    for (int percent = 0; percent <= 100; percent += 5) {
        const Params p = paramsFor(percent, kDefaultSeconds);
        CHECK(p.maxExposure >= 1.0f);
        CHECK(p.minExposure <= lastMin);
        lastMin = p.minExposure;
    }
}

TEST_CASE("the time scales both ways, the light five times quicker", "[eye]") {
    const Params slow = paramsFor(kDefaultBrighteningPercent, 10.0f);
    CHECK(slow.toDarkerSeconds == Catch::Approx(10.0f));
    CHECK(slow.toBrighterSeconds == Catch::Approx(2.0f));
    CHECK(paramsFor(30, 100.0f).toDarkerSeconds == Catch::Approx(kMaxSeconds));
    CHECK(paramsFor(30, 0.0f).toDarkerSeconds == Catch::Approx(kMinSeconds));
    CHECK(paramsFor(30, std::nanf("")).toDarkerSeconds == Catch::Approx(kDefaultSeconds));
    // A long time is a slow fade: a second into a dark room the eye has
    // come a quarter as far as it does at the default.
    const float fast = adapt(-4.0f, -9.0f, 1.0f, paramsFor(30, kDefaultSeconds));
    const float fade = adapt(-4.0f, -9.0f, 1.0f, slow);
    CHECK(-4.0f - fade < 0.3f * (-4.0f - fast));
}

TEST_CASE("sensitivity 0 is the band as it has always been", "[eye]") {
    const Params d;
    const Params p = paramsFor(kDefaultBrighteningPercent, kDefaultSeconds, 0);
    CHECK(p.neutralLow == d.neutralLow);
    CHECK(p.neutralHigh == d.neutralHigh);
    CHECK(d.neutralLow == Catch::Approx(-6.3f));
    CHECK(d.neutralHigh == Catch::Approx(-3.6f));
    // The two-argument form is the same.
    CHECK(paramsFor(kDefaultBrighteningPercent, kDefaultSeconds).neutralLow == d.neutralLow);
}

TEST_CASE("sensitivity narrows the band about its middle", "[eye]") {
    const Params d;
    const float middle = 0.5f * (d.neutralLow + d.neutralHigh);
    const Params half = paramsFor(kDefaultBrighteningPercent, kDefaultSeconds, 50);
    CHECK(half.neutralHigh - half.neutralLow == Catch::Approx(0.5f * (d.neutralHigh - d.neutralLow)));
    CHECK(0.5f * (half.neutralLow + half.neutralHigh) == Catch::Approx(middle));
    const Params none = paramsFor(kDefaultBrighteningPercent, kDefaultSeconds, 100);
    CHECK(none.neutralLow == Catch::Approx(middle));
    CHECK(none.neutralHigh == Catch::Approx(middle));
    // Out of range is held to it.
    CHECK(paramsFor(30, 2.5f, 250).neutralLow == Catch::Approx(middle));
    CHECK(paramsFor(30, 2.5f, -10).neutralLow == d.neutralLow);
    // It touches nothing else.
    CHECK(half.maxExposure == d.maxExposure);
    CHECK(half.toDarkerSeconds == d.toDarkerSeconds);
}

TEST_CASE("a higher sensitivity adjusts a view the default leaves alone", "[eye]") {
    // A shaded street, -5.9: inside the default band, outside a narrowed one.
    const float street = -5.9f;
    CHECK(exposureFor(street, paramsFor(30, 2.5f, 0)) == 1.0f);
    CHECK(exposureFor(street, paramsFor(30, 2.5f, 60)) > 1.0f);
    // A bright plain, -4.0, the other way.
    CHECK(exposureFor(-4.0f, paramsFor(30, 2.5f, 0)) == 1.0f);
    CHECK(exposureFor(-4.0f, paramsFor(30, 2.5f, 60)) < 1.0f);
    // At the middle nothing moves, however sensitive.
    const Params d;
    CHECK(exposureFor(0.5f * (d.neutralLow + d.neutralHigh), paramsFor(30, 2.5f, 100)) == 1.0f);
}

namespace {
// A sunset-like test frame, 320 x 180: a sky gradient, a burnt-out white disc
// (the clipped glare round the sun) centred at (160, 60), radius 25, a pale
// yellow cloud at (60, 50), a sunlit yellow field below y 120.
struct Frame {
    static constexpr uint32_t W = 320, H = 180;
    std::vector<float> px = std::vector<float>(size_t(W) * H * 3);
    float* at(uint32_t x, uint32_t y) { return px.data() + (size_t(y) * W + x) * 3; }
    const float* at(uint32_t x, uint32_t y) const { return px.data() + (size_t(y) * W + x) * 3; }
};

Frame sunset(bool withSun) {
    Frame f;
    for (uint32_t y = 0; y < Frame::H; ++y) {
        for (uint32_t x = 0; x < Frame::W; ++x) {
            float* p = f.at(x, y);
            if (y >= 120) { p[0] = 1.0f; p[1] = 0.9f; p[2] = 0.25f; continue; }   // field
            const float t = float(y) / 120.0f;
            p[0] = 0.45f + 0.4f * t; p[1] = 0.6f + 0.25f * t; p[2] = 0.85f;        // sky
            const float dc = std::hypot(float(x) - 60.0f, float(y) - 50.0f);
            if (dc < 15.0f) { p[0] = 1.0f; p[1] = 0.88f; p[2] = 0.72f; }           // pale cloud
            if (withSun) {
                const float d = std::hypot(float(x) - 160.0f, float(y) - 60.0f);
                if (d < 25.0f) { p[0] = p[1] = p[2] = 1.0f; }                     // clipped
                else if (d < 60.0f) {                                              // glow, not white
                    const float g = 0.995f * (1.0f - (d - 25.0f) / 35.0f);
                    for (int c = 0; c < 3; ++c) p[c] = std::max(p[c], g);
                }
            }
        }
    }
    return f;
}
}  // namespace

TEST_CASE("away from clipped white the exposure is exactly the multiply", "[eye]") {
    // A frame with nothing clipped white: a noon field, a blue sky, a pale
    // cloud - every pixel times the exposure, as it always was.
    Frame f = sunset(false);
    const Frame orig = f;
    exposeFrame(f.px.data(), Frame::W, Frame::H, 0.6f);
    for (size_t i = 0; i < f.px.size(); ++i) CHECK(f.px[i] == Catch::Approx(orig.px[i] * 0.6f).margin(1e-6));
    // At an exposure of one, or above it, nothing but the multiply anywhere.
    Frame g = sunset(true);
    const Frame gOrig = g;
    exposeFrame(g.px.data(), Frame::W, Frame::H, 1.0f);
    for (size_t i = 0; i < g.px.size(); ++i) CHECK(g.px[i] == Catch::Approx(gOrig.px[i]).margin(1e-6));
    Frame h = sunset(true);
    exposeFrame(h.px.data(), Frame::W, Frame::H, 1.5f);
    CHECK(h.at(10, 10)[0] == Catch::Approx(std::min(1.0f, gOrig.px[(10 * Frame::W + 10) * 3] * 1.5f)));
    CHECK(h.at(160, 60)[0] == 1.0f);
}

TEST_CASE("clipped white stays white and the glare round it falls off smoothly", "[eye]") {
    const float e = 0.6f;
    Frame f = sunset(true);
    const Frame orig = f;
    exposeFrame(f.px.data(), Frame::W, Frame::H, e);
    // The burnt-out core: white, not 0.6 grey.
    CHECK(f.at(160, 60)[0] > 0.97f);
    CHECK(f.at(160, 60)[2] > 0.97f);
    // Along a row out from the sun: never brighter further out (the image
    // only gets darker there), and no step between neighbours bigger than a
    // gentle ramp's - no edge.
    float last = f.at(160, 60)[1];
    for (uint32_t x = 160; x < 300; ++x) {
        const float v = f.at(x, 60)[1];
        CHECK(v <= last + 1e-4f);
        CHECK(last - v < 0.06f);
        last = std::min(last, v);
    }
    // Far from it the multiply again.
    CHECK(f.at(310, 10)[1] == Catch::Approx(orig.at(310, 10)[1] * e).margin(0.01));
    // The field below keeps the multiply - bright in two channels, not white.
    CHECK(f.at(20, 170)[0] == Catch::Approx(e).margin(0.01));
}

TEST_CASE("a pale coloured cloud keeps its hue", "[eye]") {
    const float e = 0.6f;
    Frame f = sunset(true);
    const Frame orig = f;
    exposeFrame(f.px.data(), Frame::W, Frame::H, e);
    // Its own pixel ratios are kept: only ever scaled.
    const float* c = f.at(60, 50);
    const float* o = orig.at(60, 50);
    CHECK(c[1] / c[0] == Catch::Approx(o[1] / o[0]).epsilon(1e-4));
    CHECK(c[2] / c[0] == Catch::Approx(o[2] / o[0]).epsilon(1e-4));
    // And far from the sun it is not lifted at all.
    CHECK(c[0] == Catch::Approx(o[0] * e).margin(0.01));
    // Only white in all three channels counts as clipped.
    CHECK(clipShare(1.0f, 1.0f, 1.0f) == 1.0f);
    CHECK(clipShare(1.0f, 0.88f, 0.72f) == 0.0f);
    CHECK(clipShare(1.0f, 1.0f, 0.25f) == 0.0f);
    CHECK(glareScale(e, 0.0f) == e);
    CHECK(glareScale(e, 1.0f) == 1.0f);
    CHECK(glareScale(1.4f, 1.0f) == 1.4f);
}

TEST_CASE("a small clipped disc on its own is brought up with a soft halo", "[eye]") {
    // The sun's disc low over a ridge: a few pixels clipped white in a
    // plain sky, too small for the wide glare.
    const float e = 0.65f;
    Frame f;
    for (uint32_t y = 0; y < Frame::H; ++y) {
        for (uint32_t x = 0; x < Frame::W; ++x) {
            float* p = f.at(x, y);
            p[0] = 0.8f; p[1] = 0.65f; p[2] = 0.5f;
            if (std::hypot(float(x) - 150.0f, float(y) - 90.0f) < 2.5f) p[0] = p[1] = p[2] = 1.0f;
        }
    }
    const Frame orig = f;
    exposeFrame(f.px.data(), Frame::W, Frame::H, e);
    CHECK(f.at(150, 90)[1] > e + 0.15f);
    // Far away, the multiply; in between, never a step.
    CHECK(f.at(20, 20)[1] == Catch::Approx(orig.at(20, 20)[1] * e).margin(1e-4));
    for (uint32_t x = 154; x < 300; ++x) CHECK(f.at(x - 1, 90)[1] - f.at(x, 90)[1] < 0.05f);
}

TEST_CASE("the glare round a burnt-out sun has no lattice of the mask's cells", "[eye]") {
    // The exposure let go round clipped white is read from a mask one texel a
    // cell of pixels. Read bilinearly its slope broke at every texel's centre
    // and the glare showed the cells as a grid of light and dark lines (the
    // sun glare, 30 px apart at 1001 high). Across the glare the scale must
    // bend as smoothly at the texels' centres as between them.
    const float e = 0.6f;
    Frame f;
    for (uint32_t y = 0; y < Frame::H; ++y) {
        for (uint32_t x = 0; x < Frame::W; ++x) {
            float* p = f.at(x, y);
            p[0] = 0.7f; p[1] = 0.75f; p[2] = 0.8f;
            if (std::hypot(float(x) - 110.0f, float(y) - 90.0f) < 30.0f) p[0] = p[1] = p[2] = 1.0f;
        }
    }
    const Frame orig = f;
    exposeFrame(f.px.data(), Frame::W, Frame::H, e);
    const uint32_t cell = glareCell(Frame::H);
    REQUIRE(cell >= 4);
    for (uint32_t row : {70u, 90u, 103u}) {
        std::vector<double> s(Frame::W);
        for (uint32_t x = 0; x < Frame::W; ++x) s[x] = double(f.at(x, row)[1]) / double(orig.at(x, row)[1]);
        double atCentre = 0.0, between = 0.0;
        int nC = 0, nB = 0;
        // Out from the disc's edge through the glare's fall-off.
        for (uint32_t x = 145; x < 200; ++x) {
            const double d2 = std::abs(s[x - 1] - 2.0 * s[x] + s[x + 1]);
            // Pixel x's centre is the texel centre when x + 0.5 = (k + 0.5) cell.
            if ((x % cell) == cell / 2) { atCentre += d2; ++nC; }
            else { between += d2; ++nB; }
        }
        REQUIRE(nC > 0);
        REQUIRE(nB > 0);
        atCentre /= nC;
        between /= nB;
        INFO("row " << row << " |d2| at texel centres " << atCentre << ", between " << between);
        CHECK(atCentre < 2.0 * between + 1e-6);
    }
}

TEST_CASE("a surface burnt white is exposed as the rest; only the sky's white is let go", "[eye]") {
    // Undercity's bank with the traced fire light and the screen glow over
    // it (V430): a dim room, a floor patch clipped white with a glow round it
    // - drawn geometry, not sky. The eye takes the glaring view down; before,
    // the patch and a wide field round it were let go to one, a white blob
    // over a third of the screen while the rest was at 0.57.
    const float e = 0.57f;
    Frame f;
    for (uint32_t y = 0; y < Frame::H; ++y) {
        for (uint32_t x = 0; x < Frame::W; ++x) {
            float* p = f.at(x, y);
            p[0] = 0.35f; p[1] = 0.4f; p[2] = 0.3f;
            const float d = std::hypot(float(x) - 200.0f, float(y) - 110.0f);
            if (d < 30.0f) { p[0] = p[1] = p[2] = 1.0f; }
            else if (d < 70.0f) {
                const float g = 0.99f * (1.0f - (d - 30.0f) / 40.0f);
                for (int c = 0; c < 3; ++c) p[c] = std::max(p[c], g);
            }
        }
    }
    const Frame orig = f;
    const std::vector<float> ground(size_t(Frame::W) * Frame::H, 0.0f);
    exposeFrame(f.px.data(), Frame::W, Frame::H, e, ground.data());
    // Every pixel, the burnt-out patch and its glow too, times the exposure.
    for (size_t i = 0; i < f.px.size(); ++i) CHECK(f.px[i] == Catch::Approx(orig.px[i] * e).margin(1e-5));

    // The same white where the depth holds the sky: let go, as the sun's.
    Frame s = orig;
    const std::vector<float> sky(size_t(Frame::W) * Frame::H, 1.0f);
    exposeFrame(s.px.data(), Frame::W, Frame::H, e, sky.data());
    CHECK(s.at(200, 110)[1] > 0.97f);
    // Without a depth to read every pixel counts, as it did.
    Frame n = orig;
    exposeFrame(n.px.data(), Frame::W, Frame::H, e);
    CHECK(n.at(200, 110)[1] > 0.97f);
}

// In the Undercity's slime the picture was exactly half as bright with
// the traced lighting - the slime's own light measured as glare, and the
// Ultra presets' brightening 100 % letting the eye close down to x0.5.
TEST_CASE("inside lava or slime the eye is not closed down by the liquid's own light", "[eye]") {
    const Params p = paramsFor(100, kDefaultSeconds);
    CHECK(p.minExposure == Catch::Approx(0.5f));
    // As it was: measured, the slime takes the eye to its floor.
    const float slime = p.neutralHigh + 6.0f;
    float measuring = p.neutralHigh - 1.0f;
    for (int i = 0; i < 600; ++i) measuring = adapt(measuring, slime, 1.0f / 60.0f, p);
    CHECK(exposureFor(measuring, p) == Catch::Approx(0.5f));

    // Not measured: an eye at one stays at one, frame after frame.
    float held = p.neutralHigh - 1.0f;
    for (int i = 0; i < 600; ++i) held = adapt(held, selfLitTarget(held, p), 1.0f / 60.0f, p);
    CHECK(held == Catch::Approx(p.neutralHigh - 1.0f));
    CHECK(exposureFor(held, p) == 1.0f);
    // A dark-adapted eye is held as it is (over one).
    float dark = p.neutralLow - 2.0f;
    for (int i = 0; i < 600; ++i) dark = adapt(dark, selfLitTarget(dark, p), 1.0f / 60.0f, p);
    CHECK(exposureFor(dark, p) == Catch::Approx(exposureFor(p.neutralLow - 2.0f, p)));
    CHECK(exposureFor(dark, p) > 1.0f);
    // An eye closed down by glare before the dive opens to one at its own
    // pace, never by a jump: every frame's step is small.
    float glare = p.neutralHigh + 3.0f;
    float lastExposure = exposureFor(glare, p);
    CHECK(lastExposure < 1.0f);
    for (int i = 0; i < 600; ++i) {
        glare = adapt(glare, selfLitTarget(glare, p), 1.0f / 60.0f, p);
        const float e = exposureFor(glare, p);
        CHECK(e >= lastExposure);
        CHECK(e - lastExposure < 0.02f);
        lastExposure = e;
    }
    CHECK(exposureFor(glare, p) == 1.0f);
    // An eye that had not started looking starts at one.
    CHECK(exposureFor(initialAdaptation(selfLitStart(p), p), p) == 1.0f);
}

namespace {

namespace self_lit = wowee::rendering::eye_self_lit;

/// A camera as the scene draws with it: Vulkan's y down, reversed depth.
struct View {
    glm::mat4 viewProjection;
    glm::vec3 eye;
};

View lookingAt(const glm::vec3& eye, const glm::vec3& at) {
    glm::mat4 forward = glm::perspective(glm::radians(54.0f), 16.0f / 9.0f, 0.2f, 30000.0f);
    forward[1][1] *= -1.0f;
    const glm::mat4 projection = wowee::rendering::depth::reversed(forward);
    return {projection * glm::lookAt(eye, at, glm::vec3(0.0f, 0.0f, 1.0f)), eye};
}

/// The scene's depth at the measured grid: the ground z = 0 and, where
/// given, a wall x = wallX (from z 0 to 50) in front of it.
std::vector<float> depthOf(const View& v, const self_lit::Region& r, uint32_t w, uint32_t h, float wallX = 1e9f) {
    const glm::mat4 inverse = glm::inverse(v.viewProjection);
    std::vector<float> depth(size_t(w) * h, 0.0f);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float u = r.left + (r.right - r.left) * ((float(x) + 0.5f) / float(w));
            const float vv = r.top + (r.bottom - r.top) * ((float(y) + 0.5f) / float(h));
            const glm::vec4 deep = inverse * glm::vec4(2.0f * u - 1.0f, 2.0f * vv - 1.0f, 1e-6f, 1.0f);
            const glm::vec3 dir = glm::normalize(glm::vec3(deep) / deep.w - v.eye);
            float t = 1e30f;
            if (dir.z < 0.0f) t = -v.eye.z / dir.z;
            if (dir.x != 0.0f) {
                const float tw = (wallX - v.eye.x) / dir.x;
                const glm::vec3 hit = v.eye + dir * tw;
                if (tw > 0.0f && tw < t && hit.z >= 0.0f && hit.z <= 50.0f) t = tw;
            }
            if (t >= 1e29f) continue;
            const glm::vec4 clip = v.viewProjection * glm::vec4(v.eye + dir * t, 1.0f);
            depth[size_t(y) * w + x] = clip.z / clip.w;
        }
    }
    return depth;
}

/// A lava lake on the ground: x 10..60, y -50..450.
self_lit::Patch lake() {
    self_lit::Patch p;
    p.origin = {10.0f, -50.0f};
    p.stepX = {6.25f, 0.0f};
    p.stepY = {0.0f, 62.5f};
    p.cellsX = 8.0f;
    p.cellsY = 8.0f;
    p.zLow = -0.1f;
    p.zHigh = 0.1f;
    return p;
}

constexpr uint32_t kGridW = 64, kGridH = 32;
const self_lit::Region kRegion{0.2f, 0.1f, 0.8f, 0.75f};

}  // namespace

// Lava and slime seen from outside are left out of what the eye
// measures, and hold the exposure up toward one by the share they fill.
TEST_CASE("with no lava or slime loaded nothing is asked and nothing changes", "[eye]") {
    const View v = lookingAt({0.0f, 0.0f, 20.0f}, {35.0f, 0.0f, 0.0f});
    const auto depth = depthOf(v, kRegion, kGridW, kGridH);
    std::vector<uint8_t> seen;
    CHECK(self_lit::classify(std::vector<self_lit::Patch>{}, depth.data(), kGridW, kGridH, kRegion, glm::inverse(v.viewProjection), seen) ==
          0.0f);
    for (uint8_t s : seen) CHECK(s == 0);
    for (float e : {0.5f, 0.8f, 1.0f, 1.3f}) CHECK(self_lit::withFloor(e, 0.0f) == e);
}

TEST_CASE("lava hidden behind a wall changes nothing", "[eye]") {
    // Looking at the lake, but a wall at x = 5 stands between: the depth is
    // the wall's everywhere the lake would be.
    const View v = lookingAt({0.0f, 0.0f, 20.0f}, {35.0f, 0.0f, 0.0f});
    const auto open = depthOf(v, kRegion, kGridW, kGridH);
    const auto walled = depthOf(v, kRegion, kGridW, kGridH, 5.0f);
    std::vector<uint8_t> seen;
    const glm::mat4 inverse = glm::inverse(v.viewProjection);
    CHECK(self_lit::classify({lake()}, open.data(), kGridW, kGridH, kRegion, inverse, seen) > 0.2f);
    CHECK(self_lit::classify({lake()}, walled.data(), kGridW, kGridH, kRegion, inverse, seen) == 0.0f);
    // So the measurement is the whole picture's, as without the lake.
    std::vector<uint8_t> picture(size_t(kGridW) * kGridH * 4, 90);
    bool any = false;
    const float with = measureLog2(picture.data(), kGridW, kGridH, false, seen.data(), &any);
    CHECK(any);
    CHECK(with == Catch::Approx(measureLog2(picture.data(), kGridW, kGridH, false)));
    // Lava under the floor, on another storey, the same: the ground at z 0
    // seen from above a floor at z 0 with the lake a storey down (z -6).
    self_lit::Patch below = lake();
    below.zLow = -6.1f;
    below.zHigh = -5.9f;
    CHECK(self_lit::classify({below}, open.data(), kGridW, kGridH, kRegion, inverse, seen) == 0.0f);
    // A building's liquid grid spans its whole room and is drawn on some
    // tiles only: the floor beside them, at the liquid's height, is floor.
    self_lit::Patch room = lake();
    room.cellZ.assign(64, glm::vec2(1.0f, -1.0f));
    CHECK(self_lit::classify({room}, open.data(), kGridW, kGridH, kRegion, inverse, seen) == 0.0f);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 4; ++x) room.cellZ[size_t(y) * 8 + x] = glm::vec2(-0.05f, 0.05f);
    const float half = self_lit::classify({room}, open.data(), kGridW, kGridH, kRegion, inverse, seen);
    const float whole = self_lit::classify({lake()}, open.data(), kGridW, kGridH, kRegion, inverse, seen);
    CHECK(half > 0.0f);
    CHECK(half < whole);
}

TEST_CASE("half a view of lava is left out of the measurement and lifts the floor", "[eye]") {
    // Standing at the lake's west shore, looking along it, the shore line
    // down the middle of the view: the lake (x > 10) in the right half.
    const View v = lookingAt({10.0f, -45.0f, 15.0f}, {10.0f, -20.0f, 0.0f});
    const auto depth = depthOf(v, kRegion, kGridW, kGridH);
    std::vector<uint8_t> seen;
    const float share =
        self_lit::classify({lake()}, depth.data(), kGridW, kGridH, kRegion, glm::inverse(v.viewProjection), seen);
    CHECK(share == Catch::Approx(0.5f).margin(0.08f));
    // The lava bright, the shore dark: measured, the lava is left out.
    std::vector<uint8_t> picture(size_t(kGridW) * kGridH * 4, 40);
    for (size_t i = 0; i < seen.size(); ++i) {
        if (seen[i]) for (int c = 0; c < 3; ++c) picture[i * 4 + c] = 250;
    }
    std::vector<uint8_t> shore(size_t(kGridW) * kGridH * 4, 40);
    bool any = false;
    CHECK(measureLog2(picture.data(), kGridW, kGridH, false, seen.data(), &any) ==
          Catch::Approx(measureLog2(shore.data(), kGridW, kGridH, false)));
    CHECK(any);
    // And the floor whole at that share: an exposure under one held at one.
    CHECK(self_lit::withFloor(0.6f, share) == Catch::Approx(1.0f));
    // A dark view's exposure over one is left as it is.
    CHECK(self_lit::withFloor(1.3f, share) == 1.3f);
    // All of the view lava: nothing left to measure.
    std::vector<uint8_t> all(seen.size(), 1);
    CHECK(measureLog2(picture.data(), kGridW, kGridH, false, all.data(), &any) == 0.0f);
    CHECK_FALSE(any);
}

TEST_CASE("the floor grows smoothly with the share, with no threshold", "[eye]") {
    float last = self_lit::withFloor(0.5f, 0.0f);
    for (int i = 1; i <= 400; ++i) {
        const float e = self_lit::withFloor(0.5f, float(i) / 1000.0f);
        CHECK(e >= last);
        CHECK(e - last < 0.01f);
        last = e;
    }
    CHECK(last == Catch::Approx(1.0f));
}

TEST_CASE("turning toward lava and away again never steps", "[eye]") {
    const Params p = paramsFor(100, kDefaultSeconds);
    // The share as the camera turns: none, a quick turn to half a view of
    // lava, held, then a quick turn away; the eye itself at 0.6.
    float eased = 0.0f;
    float last = self_lit::withFloor(0.6f, eased);
    CHECK(last == 0.6f);
    for (int f = 0; f < 900; ++f) {
        float share = 0.0f;
        if (f >= 60 && f < 75) share = 0.5f * float(f - 60) / 15.0f;
        else if (f >= 75 && f < 500) share = 0.5f;
        else if (f >= 500 && f < 515) share = 0.5f * float(515 - f) / 15.0f;
        eased = self_lit::easeShare(eased, share, 1.0f / 60.0f, p);
        const float e = self_lit::withFloor(0.6f, eased);
        CHECK(std::abs(e - last) < 0.02f);
        last = e;
    }
    // Back where it began once the lava has long been out of view.
    CHECK(last == Catch::Approx(0.6f).margin(1e-3f));
}
