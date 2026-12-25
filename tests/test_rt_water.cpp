// The ray traced water's optics (rt_water.hpp, water_rt.glsli).
#include <catch_amalgamated.hpp>
#include "rendering/rt_water.hpp"
#include "rendering/rt_room_water.hpp"
#include "test_support.hpp"

#include <cmath>
#include <algorithm>
#include <string>
#include <vector>

using namespace wowee::rendering::rt_water;

TEST_CASE("RT water: Fresnel from 2% straight down to all at grazing", "[rt][water]") {
    CHECK(fresnel(1.0f) == Catch::Approx(kF0));
    CHECK(fresnel(0.0f) == Catch::Approx(1.0f));
    float last = fresnel(1.0f);
    for (float c = 0.95f; c >= 0.0f; c -= 0.05f) {
        const float f = fresnel(c);
        CHECK(f >= last);
        last = f;
    }
}

TEST_CASE("RT water: refraction bends toward the normal going in, and reflects past the critical angle",
          "[rt][water]") {
    const glm::vec3 up(0.0f, 0.0f, 1.0f);
    // Into the water at 45 degrees: Snell, sin 45 / 1.333.
    const glm::vec3 in45 = glm::normalize(glm::vec3(1.0f, 0.0f, -1.0f));
    const glm::vec3 t = refractDir(in45, up, 1.0f / kIor);
    REQUIRE(glm::length(t) == Catch::Approx(1.0f));
    CHECK(t.x == Catch::Approx(std::sin(glm::radians(45.0f)) / kIor));
    CHECK(t.z < 0.0f);
    // Straight down goes straight on.
    const glm::vec3 down = refractDir(glm::vec3(0.0f, 0.0f, -1.0f), up, 1.0f / kIor);
    CHECK(down.z == Catch::Approx(-1.0f));
    // Out of the water: past 48.6 degrees there is no way through.
    const glm::vec3 below(0.0f, 0.0f, -1.0f);  // the normal, facing the swimmer
    const glm::vec3 steep = glm::normalize(glm::vec3(std::sin(glm::radians(40.0f)), 0.0f, std::cos(glm::radians(40.0f))));
    const glm::vec3 grazing = glm::normalize(glm::vec3(std::sin(glm::radians(60.0f)), 0.0f, std::cos(glm::radians(60.0f))));
    CHECK(glm::length(refractDir(steep, below, kIor)) == Catch::Approx(1.0f));
    CHECK(glm::length(refractDir(grazing, below, kIor)) == 0.0f);
}

TEST_CASE("RT water: deeper is darker and more the water's own colour", "[rt][water]") {
    const glm::vec3 bed(0.8f, 0.7f, 0.5f);       // sand
    const glm::vec3 water(0.05f, 0.15f, 0.25f);  // the body colour, lit
    const glm::vec3 sigma(0.46f, 0.09f, 0.06f);  // red goes first
    const glm::vec3 shallow = throughWater(bed, water, sigma, 0.2f);
    const glm::vec3 deep = throughWater(bed, water, sigma, 120.0f);  // blue goes last: e^-7
    CHECK(shallow.r > deep.r);
    CHECK(glm::length(shallow - bed) < 0.1f);
    CHECK(glm::length(deep - water) < 0.02f);
    // Red is lost first: bluer with depth.
    const glm::vec3 mid = throughWater(bed, water, sigma, 4.0f);
    CHECK(mid.b / mid.r > bed.b / bed.r);
    // No path, no change.
    CHECK(glm::length(throughWater(bed, water, sigma, 0.0f) - bed) < 1e-6f);
}

TEST_CASE("RT water: the sky from horizon to zenith", "[rt][water]") {
    const glm::vec3 horizon(0.8f, 0.8f, 0.7f), top(0.2f, 0.4f, 0.9f);
    CHECK(glm::length(sky(glm::vec3(1.0f, 0.0f, 0.0f), horizon, top) - horizon) < 1e-6f);
    CHECK(glm::length(sky(glm::vec3(0.0f, 0.0f, 1.0f), horizon, top) - top) < 1e-6f);
    CHECK(glm::length(sky(glm::vec3(1.0f, 0.0f, -0.5f), horizon, top) - horizon) < 1e-6f);
}

TEST_CASE("RT water: the sun's path to the bed stays short however low it stands", "[rt_water]") {
    // Overhead: straight down.
    CHECK(sunPathInWater(2.0f, glm::vec3(0.0f, 0.0f, 1.0f)) == Catch::Approx(2.0f));
    // On the horizon it still enters at no more than the critical angle,
    // 48.6 degrees from the vertical: 2 / cos(48.6).
    const glm::vec3 low = glm::normalize(glm::vec3(1.0f, 0.0f, 0.01f));
    CHECK(sunPathInWater(2.0f, low) == Catch::Approx(3.02f).margin(0.03f));
}

// Stonebull Lake, the camera 5.5 yards back at 20.76 degrees: the shallows in
// front of the character were drawn as deep water over a bed shown bare, and
// the shore's wet band and fade were squeezed into the waterline, with a dark
// line along it where the refraction started under the bed. The shore's masks
// went by the screen's depth, which is the bed's depth where the view's ray
// meets it.
TEST_CASE("RT water: the screen's depth overstates a beach seen from a low camera", "[rt][water][shore]") {
    // Looking down at about 22 degrees over a beach falling at 0.3.
    const float viewSlope = std::tan(glm::radians(22.0f));
    CHECK(screenShoreDepth(0.1f, viewSlope, 0.3f) > 0.35f);
    // Exact over a flat bed, and close looking almost straight down.
    CHECK(screenShoreDepth(0.3f, viewSlope, 0.0f) == Catch::Approx(0.3f));
    CHECK(screenShoreDepth(0.3f, std::tan(glm::radians(80.0f)), 0.25f) < 0.32f);
}

TEST_CASE("RT water: the shore's masks go by the bed straight down", "[rt][water][shore]") {
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    REQUIRE(frag.size() > 1000);
    REQUIRE(rt.size() > 1000);
    // One ray down, the ground and buildings only.
    CHECK(rt.find("float rtwDepthBelow(vec3 p, float reach, inout uint rng)") != std::string::npos);
    CHECK(rt.find("vec3(0.0, 0.0, -1.0)") != std::string::npos);
    // Asked before the refraction starts half of it under the surface, and
    // not overruled by the refracted hit's depth, which is deeper on a beach.
    const size_t asked = frag.find("float under = rtwDepthBelow(FragPos, RTW_SHORE_DEPTH_REACH, rng);");
    const size_t refraction = frag.find("rtwRefraction(FragPos - n * min(0.05, 0.5 * shoreDepth)");
    REQUIRE(asked != std::string::npos);
    REQUIRE(refraction != std::string::npos);
    CHECK(asked < refraction);
    CHECK(frag.find("if (!depthBelowKnown) shoreDepth = max(shoreDepth, rtwBedDepth);") != std::string::npos);
}

TEST_CASE("RT water: the shaded normal faces up, whatever the detail's share", "[rt][water][glint]") {
    // Still water: the waves' tangent and binormal along X and Y.
    const glm::vec3 tangent(1.0f, 0.0f, 0.0f);
    const glm::vec3 binormal(0.0f, 1.0f, 0.0f);
    const glm::vec3 up = waveNormalUp(tangent, binormal);
    CHECK(up.z == Catch::Approx(1.0f));
    // A wave sloping up along +X: its normal leans back toward -X.
    const glm::vec3 slope = waveNormalUp(glm::vec3(1.0f, 0.0f, 0.2f), binormal);
    CHECK(slope.x < -0.1f);
    CHECK(slope.z > 0.9f);
    // The detail normal at the physics waves' calm share (0.55 x 0.25) and at
    // none (past its fade): the normal still faces up. Left facing down, the
    // cross product mixed with an upward detail at less than half its say
    // came out facing down (z < 0), and NdotL killed the glint.
    const glm::vec3 detail = glm::normalize(glm::vec3(0.05f, -0.03f, 1.0f));
    for (float share : {0.0f, 0.55f * 0.25f, 0.55f}) {
        CHECK(shadedNormal(up, detail, share).z > 0.99f);
    }
    const glm::vec3 down = glm::normalize(glm::cross(binormal, tangent));
    CHECK(glm::normalize(glm::mix(down, detail, 0.55f * 0.25f)).z < 0.0f);
}

TEST_CASE("RT water: the sun's glint on calm physics waves, at the mirror angle", "[rt][water][glint]") {
    // The sun 40 degrees up; the view from the mirror direction.
    const glm::vec3 toSun = glm::normalize(glm::vec3(std::cos(glm::radians(40.0f)), 0.0f, std::sin(glm::radians(40.0f))));
    const glm::vec3 toEye(-toSun.x, -toSun.y, toSun.z);
    const glm::vec3 n = shadedNormal(waveNormalUp(glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f)),
                                     glm::vec3(0.0f, 0.0f, 1.0f), 0.55f * 0.25f);
    const glm::vec3 h = glm::normalize(toSun + toEye);
    CHECK(glm::dot(n, toSun) > 0.6f);
    CHECK(ggx(n, h, 0.18f) > 100.0f);
}

TEST_CASE("RT water: the glint is the sun's by day and the moon's by night", "[rt][water][glint]") {
    const glm::vec3 sunHigh = glm::normalize(glm::vec3(0.3f, 0.2f, 0.9f));
    const glm::vec3 sunDown = glm::normalize(glm::vec3(0.3f, 0.2f, -0.6f));
    const glm::vec3 moonUp = glm::normalize(glm::vec3(-0.5f, 0.4f, 0.5f));
    const glm::vec3 moonDown = glm::normalize(glm::vec3(-0.5f, 0.4f, -0.5f));
    const GlintBody day = glintBody(sunHigh, moonDown);
    CHECK(day.strength == Catch::Approx(1.0f));
    CHECK(glm::dot(day.dir, sunHigh) == Catch::Approx(1.0f));
    const GlintBody night = glintBody(sunDown, moonUp);
    CHECK(night.strength == Catch::Approx(1.0f));
    CHECK(glm::dot(night.dir, moonUp) == Catch::Approx(1.0f));
    CHECK(glintBody(sunDown, moonDown).strength == 0.0f);
    // Rising: in by degrees, not switched on.
    const float rising = glintBody(glm::normalize(glm::vec3(1.0f, 0.0f, 0.015f)), moonDown).strength;
    CHECK(rising > 0.0f);
    CHECK(rising < 1.0f);
}

TEST_CASE("RT water: the shader turns the waves' normal up and mirrors the glint's body", "[rt][water][glint]") {
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const std::string frame = wowee::test::slurp("assets/shaders/water_frame.glsli");
    REQUIRE(frag.size() > 1000);
    const size_t turned = frag.find("if (meshNorm.z < 0.0) meshNorm = -meshNorm;");
    const size_t mixed = frag.find("vec3 norm = normalize(mix(meshNorm, detailNorm");
    REQUIRE(turned != std::string::npos);
    REQUIRE(mixed != std::string::npos);
    CHECK(turned < mixed);
    CHECK(frag.find("vec3 glintDir = normalize(rtGlint.xyz);") != std::string::npos);
    CHECK(frag.find("specular = min(specular, vec3(2.0)) * rtGlint.w;") != std::string::npos);
    CHECK(frame.find("vec4 rtGlint;") != std::string::npos);
}

// A swimmer's submerged body drawn a second time, unbent, under the bent one
// (Stonebull Lake at 19:30 in the rain): the bed's hits reused the frame
// where it showed the robe hanging within the depth's tolerance of the bed,
// and the hidden bed took the frame straight under the pixel - the body.
// Every reuse of the frame for the bed asks that what it shows is the bed
// (not in front of the hit's face, as deep as the bed straight under); the
// water's colour and the shore's masks go by depths no unit is in.
TEST_CASE("RT water: the frame is reused for the bed only where it shows the bed, not a swimmer",
          "[rt][water][swimmer]") {
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    REQUIRE(rt.size() > 1000);
    auto has = [](const std::string& text, const char* what) { return text.find(what) != std::string::npos; };
    CHECK(has(rt, "if (dot(shown - hit, hitNormal) > max(RTW_FRAME_IN_FRONT, 0.01 * clip.w)) return 0.0;"));
    CHECK(has(rt, "if (p.z - rtwFramePoint(p, clip.w, uv).z < RTW_BEHIND_BED_SHARE * bedDepth) return false;"));
    CHECK(has(rt, "rtwBehindSurface(origin, depth, under)"));
    CHECK_FALSE(has(rt, "rtwBehindSurface(origin, under)"));
    // The bed's depth for the colours: any hit but a unit's (120dd2e5e) -
    // the bent ray passes every unit by looking down, but for the
    // mirror seen from below, which is the traced scene's.
    // Looking down the units are asked first, only for the walk's fallback;
    // the bed past them.
    CHECK(has(rt, "bool looksDown = dir.z < 0.0 && !rtwFromBelow;"));
    CHECK(has(rt, "    if (unitMet) {\n        rtSkipUnits = true;\n        met = rtClosest(origin, dir, reach, rng, t, hn, hs);\n        rtSkipUnits = false;\n    }"));
    CHECK(has(rt, "if (!unitFill) rtwBedDepth = depth;"));
    CHECK(has(rt, "rtwBedDepth = depth;"));
    // T653 + T665: a unit under the surface is the frame's, refracted on the
    // screen - the bent ray walked over the frame's depth - never its traced
    // stand-in (a pale and a dark copy) nor the straight view's (unbent, full
    // length at a grazing angle).
    const size_t refr = rt.find("vec4 rtwRefraction(");
    REQUIRE(refr != std::string::npos);
    const size_t bent = rt.find("bool met = rtClosest(origin, dir, reach", refr);
    const size_t screen = rt.find("rtwScreenRefraction(origin, dir, met ? t : reach, drawn, rng)", refr);
    REQUIRE(bent != std::string::npos);
    REQUIRE(screen != std::string::npos);
    CHECK(bent < screen);
    CHECK_FALSE(has(rt, "rtwFrameUnderSurface"));
    const size_t walk = rt.find("float rtwScreenRefraction(");
    REQUIRE(walk != std::string::npos);
    // Looking down only; short of the traced bed; under the surface only;
    // and never what the traced scene holds itself.
    CHECK(rt.find("dir.z >= 0.0) return -1.0;", walk) < rt.find("for (int i = 1; i <= RTW_SCREEN_STEPS; ++i)", walk));
    CHECK(rt.find("float reach = min(traced - 0.25, RTW_SCREEN_REACH);", walk) != std::string::npos);
    CHECK(rt.find("if (gap > 0.0 && gap < thick && under) {", walk) != std::string::npos);
    CHECK(rt.find("if (structure) return -1.0;", walk) != std::string::npos);
    // The bed hidden behind the drawn body: the frame's bed about the hit
    // before the frame straight under the pixel (the pale ragged copy).
    const size_t around = rt.find("rtwBedAround(hit, hn, around)", refr);
    const size_t straightDown = rt.find("rtwBehindSurface(origin, depth, under)", refr);
    REQUIRE(around != std::string::npos);
    REQUIRE(straightDown != std::string::npos);
    CHECK(around < straightDown);
    // Filled in from the outline, read texel by texel: the bed round a
    // body showed a faint second silhouette (T653, camera 2.55 / 34.65 / 43.83).
    CHECK(has(rt, "float w = 1.0 / (r * r + 1e-6);"));
    CHECK(has(rt, "vec3 color = texelFetch(SceneColor, px, 0).rgb;"));
    CHECK(has(rt, "sum += rtwFrameColorAt(tap) * w;"));
    CHECK_FALSE(has(rt, "sum += texture(SceneColor, tap)"));
    // The shore's depth straight down: the ground and the buildings only.
    const size_t below = rt.find("float rtwDepthBelow(");
    REQUIRE(below != std::string::npos);
    CHECK(rt.find("rtStructureOnly = true;", below) < rt.find("}", rt.find("rtClosestEx", below)));
    // The swash keys on the bed under the vertex, never a screen depth.
    CHECK(has(frag, "float uprush = 0.5 + 0.5 * SwashInfo.y / (abs(SwashInfo.y) + 0.03);"));
    const std::string waves = wowee::test::slurp("assets/shaders/water_waves.glsli");
    CHECK(has(waves, "return swSwashEnd(sum, seaHeight, bed.x);"));
    CHECK_FALSE(has(waves, "SceneDepth"));
}

// U12: without ray queries (MoltenVK, iOS, macOS) the water is traced by the
// compute tracer's walk of its BVH (rt_trace_sw.glsli in water.frag); it
// reaches as far as the ray queries do, so it looks the same.
TEST_CASE("the traced water reaches as far without ray queries", "[rt_water]") {
    using wowee::rendering::rt_water::reach;
    CHECK(reach(false).reflect == reach(true).reflect);
    CHECK(reach(false).refract == reach(true).refract);
    CHECK(reach(true).reflect == 400.0f);
    CHECK(reach(true).refract == 80.0f);
}

namespace {
// The SPIR-V capabilities a module declares (OpCapability, opcode 17).
std::vector<uint32_t> spirvCapabilities(const std::vector<uint8_t>& bytes) {
    std::vector<uint32_t> caps;
    if (bytes.size() < 20) return caps;
    const auto word = [&](size_t i) { return wowee::test::readU32(bytes, i * 4); };
    const size_t words = bytes.size() / 4;
    for (size_t i = 5; i < words;) {
        const uint32_t w = word(i);
        const uint32_t count = w >> 16, op = w & 0xFFFFu;
        if (count == 0) break;
        if (op == 17 && i + 1 < words) caps.push_back(word(i + 1));
        i += count;
    }
    return caps;
}
}  // namespace

// U12: the water a device without ray queries draws is the module without
// them - MoltenVK refuses one that asks for RayQueryKHR (4472) - and the one
// with them is the other.
TEST_CASE("the traced water without ray queries asks for none", "[rt_water]") {
    const auto sw = wowee::test::readFile("assets/shaders/water.frag.spv");
    const auto hw = wowee::test::readFile("assets/shaders/water_rt_hw.frag.spv");
    REQUIRE_FALSE(sw.empty());
    REQUIRE_FALSE(hw.empty());
    const auto swCaps = spirvCapabilities(sw);
    const auto hwCaps = spirvCapabilities(hw);
    REQUIRE_FALSE(swCaps.empty());
    constexpr uint32_t kRayQuery = 4472;
    CHECK(std::find(swCaps.begin(), swCaps.end(), kRayQuery) == swCaps.end());
    CHECK(std::find(hwCaps.begin(), hwCaps.end(), kRayQuery) != hwCaps.end());
    // And it walks the scene's buffers: the compute tracer's BVH.
    const std::string source = wowee::test::slurp("assets/shaders/water.frag.glsl");
    CHECK(source.find("#include \"rt_trace_sw.glsli\"") != std::string::npos);
}

TEST_CASE("RT water: the screen walk takes a body only where it met the body's face", "[rt][water][swimmer]") {
    // The halving between the walk's last two steps ends on the frame's
    // face when the ray went into a body, and on the body's outline still
    // half a yard or more behind it when the ray passed behind a thin one (a
    // fish): measured at Flussnabel, rows 197-203 of a column all ended on the
    // outline's row 252, 0.4-0.9 yd behind it, and were given its colour.
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    const size_t walk = rt.find("float rtwScreenRefraction(");
    REQUIRE(walk != std::string::npos);
    const std::string body = rt.substr(walk, rt.find("\n}", walk) - walk);
    const size_t face = body.find("if (clip.w - rtwScreenDepthAt(uv) > RTW_SCREEN_FACE + 0.005 * clip.w) {");
    const size_t structure = body.find("rtClosest(shown + back * 0.3");
    const size_t colour = body.find("color = rtwFrameColorAt(uv);");
    REQUIRE(face != std::string::npos);
    REQUIRE(structure != std::string::npos);
    REQUIRE(colour != std::string::npos);
    CHECK(face < structure);
    CHECK(face < colour);
    CHECK(rt.find("const float RTW_SCREEN_FACE = 0.15;") != std::string::npos);
}

TEST_CASE("RT water: the names over heads are not in the copy of the scene the water reads", "[rt][water]") {
    // Drawn in the scene's pass, they were in the copy taken when it ends,
    // and the traced water seen from below mirrored them, upside down.
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    const size_t capture = r.find("        captureSceneForWater();");
    REQUIRE(capture != std::string::npos);
    const size_t names = r.find("if (worldTextPlaceBeforeLiquid_ == WorldTextPlace::WaterPass)", capture);
    const size_t water = r.find("waterRenderer->render(currentCmd", capture);
    REQUIRE(names != std::string::npos);
    REQUIRE(water != std::string::npos);
    CHECK(names < water);
    // Left out of the scene's pass while they go there.
    size_t sceneSites = 0;
    for (size_t at = r.find("if (worldTextPlace_ == WorldTextPlace::Scene)"); at != std::string::npos;
         at = r.find("if (worldTextPlace_ == WorldTextPlace::Scene)", at + 1)) {
        ++sceneSites;
    }
    CHECK(sceneSites == 2);
    // And the half after the liquid after the water, in the same pass.
    CHECK(r.find("if (worldTextPlace_ == WorldTextPlace::WaterPass)", water) != std::string::npos);
    // The pipeline follows the water into its pass, single-sampled with MSAA.
    CHECK(r.find("worldText_->setTargetPass(swimEffectsDrawWithWater_ ? pass : VK_NULL_HANDLE, samples)") !=
          std::string::npos);
    CHECK(r.find("if (namesMoved) worldText_->recreatePipelines();") != std::string::npos);
}

TEST_CASE("RT water: the mirror seen from below is the traced scene's, not the screen walk's", "[rt][water][swimmer]") {
    // Walked along the mirrored ray from below, the screen walk took the
    // bodies the eye sees straight on for the mirror's and gave them back
    // torn and stretched.
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    const size_t fn = rt.find("vec4 rtwRefraction(");
    REQUIRE(fn != std::string::npos);
    CHECK(rt.find("bool looksDown = dir.z < 0.0 && !rtwFromBelow;", fn) != std::string::npos);
    const size_t guard = rt.find("if (!rtwFromBelow) {", fn);
    const size_t walk = rt.find("rtwScreenRefraction(origin, dir", fn);
    REQUIRE(guard != std::string::npos);
    REQUIRE(walk != std::string::npos);
    CHECK(guard < walk);
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const size_t on = frag.find("rtwFromBelow = true;");
    REQUIRE(on != std::string::npos);
    const size_t call = frag.find("rtReflect = rtwRefraction(FragPos + n * 0.05, r,", on);
    const size_t off = frag.find("rtwFromBelow = false;", on);
    REQUIRE(call != std::string::npos);
    REQUIRE(off != std::string::npos);
    CHECK(call < off);
}

TEST_CASE("RT water: a bed hit off the frame takes the traced colour, not the frame's", "[rt][water]") {
    // Below the line where the bent rays leave the frame's bottom edge, the
    // frame straight under the pixel held a pier's post unbent: a second copy.
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    const size_t share = rt.find("float rtwFrameShare(vec3 hit)");
    const size_t refr = rt.find("vec4 rtwRefraction(");
    REQUIRE(share != std::string::npos);
    REQUIRE(refr != std::string::npos);
    CHECK(share < refr);
    // 0 off the frame or behind the eye, rising over a band in from the edge.
    CHECK(rt.find("if (clip.w < 0.1) return 0.0;", share) < rt.find("return smoothstep(0.0, RTW_FRAME_EDGE_BAND,", share));
    CHECK(rt.find("const float RTW_FRAME_EDGE_BAND = 0.08;") != std::string::npos);
    // The traced colour by default; the frame's (about the hit, or under the
    // pixel) only where the hit projects into the frame, blended toward the
    // traced over the band rather than switched at the edge.
    const size_t pick = rt.find("vec3 hidden = traced;", refr);
    REQUIRE(pick != std::string::npos);
    const size_t gate = rt.find("if (frameShare > 0.0) {", pick);
    const size_t around = rt.find("rtwBedAround(hit, hn, around)", pick);
    const size_t blend = rt.find("hidden = mix(traced, fromFrame, frameShare);", pick);
    REQUIRE(gate != std::string::npos);
    REQUIRE(around != std::string::npos);
    REQUIRE(blend != std::string::npos);
    CHECK(gate < around);
    CHECK(around < blend);
    CHECK(rt.find("rtwOffFrame") == std::string::npos);
}

TEST_CASE("RT water: the walk first, the traced unit only where it found no face", "[rt][water][swimmer]") {
    // Ratchet: the legs behind the robe's hem, a body behind a fish
    // in front: what the frame's one layer of depth does not hold was the
    // bed. The walk keeps every face it finds; only where it finds none does
    // the traced unit the bent ray met fill in - in the frame's colour where
    // the frame has that body at the hit, traced where the frame has
    // something nearer or nothing (off it) - and never where the frame shows
    // the bed beyond the hit (the stand-in's ring round the body).
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    const size_t fn = rt.find("vec4 rtwRefraction(");
    REQUIRE(fn != std::string::npos);
    const std::string body = rt.substr(fn, rt.find("\n}", fn) - fn);
    const size_t own = body.find("rtMeetsOwnGroup = looksDown;");
    const size_t walk = body.find("rtwScreenRefraction(origin, dir, met ? t : reach, drawn, rng)");
    const size_t walkKept = body.find("return vec4(drawn * through", walk);
    const size_t fill = body.find("if (unitMet) {", walkKept);
    REQUIRE(own != std::string::npos);
    REQUIRE(walk != std::string::npos);
    REQUIRE(walkKept != std::string::npos);
    REQUIRE(fill != std::string::npos);
    CHECK(own < walk);
    CHECK(body.find("if (onFrame && abs(side) <= slack) {", fill) != std::string::npos);
    CHECK(body.find("if (side < 0.0) {", fill) != std::string::npos);
    CHECK(body.find("float onScreen = unitFill ? 0.0 : rtwOnScreen(hit, hn, shown);") != std::string::npos);
    CHECK(body.find("float frameShare = unitFill ? 0.0 : rtwFrameShare(hit);") != std::string::npos);
    // From below the traced scene as before.
    CHECK(body.find("if (!rtwFromBelow) {") < walk);
    // The comb: on an outline the face must be met closer.
    const size_t sw = rt.find("float rtwScreenRefraction(");
    const std::string walkBody = rt.substr(sw, rt.find("\n}", sw) - sw);
    const size_t face = walkBody.find("RTW_SCREEN_FACE + 0.005 * clip.w");
    const size_t edge = walkBody.find("rtwScreenDepthJump(uv, here) > RTW_EDGE_JUMP + 0.02 * here");
    REQUIRE(face != std::string::npos);
    REQUIRE(edge != std::string::npos);
    CHECK(face < edge);
    CHECK(edge < walkBody.find("color = rtwFrameColorAt(uv);"));
}

TEST_CASE("RT water: the frame it reads has the air in front taken off, as its own surface fogs once", "[rt][water][swimmer]") {
    // Ratchet: the water fogs what comes through it at its surface
    // (applyFog), and the frame it reads was fogged already, each surface
    // from the camera to it. The drawn body had the air twice beside the
    // traced fill's once.
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    const size_t fn = rt.find("vec3 rtwFrameColorAt(vec2 uv) {");
    REQUIRE(fn != std::string::npos);
    const std::string body = rt.substr(fn, rt.find("\n}", fn) - fn);
    CHECK(body.find("rtwFrameUnfogged(") != std::string::npos);
    const size_t un = rt.find("vec3 rtwFrameUnfogged(");
    REQUIRE(un != std::string::npos);
    REQUIRE(un < fn);
    const std::string unBody = rt.substr(un, rt.find("\n}", un) - un);
    // The distance fog and the volume's air, both, as applyFog puts them on.
    CHECK(unBody.find("fogParams.y - depth") != std::string::npos);
    CHECK(unBody.find("uFogVolume") != std::string::npos);
    CHECK(unBody.find("over = over * air.a + air.rgb;") != std::string::npos);
    CHECK(unBody.find("/ max(share, RTW_FRAME_FOG_FLOOR)") != std::string::npos);
    // Every read of the frame under the water goes through it.
    size_t at = 0;
    int raw = 0;
    while ((at = rt.find("texelFetch(SceneColor", at)) != std::string::npos) { ++raw; ++at; }
    CHECK(raw == 1);
    // Only for the refraction seen from above: the mirror and the view from
    // under the water read the frame as it is.
    CHECK(body.find("return rtwUnfogFrame ? rtwFrameUnfogged(") != std::string::npos);
    const std::string fragAll = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const size_t on = fragAll.find("rtwUnfogFrame = true;");
    const size_t refr = fragAll.find("vec4 traced = rtwRefraction(", on);
    const size_t off = fragAll.find("rtwUnfogFrame = false;", refr);
    REQUIRE(on != std::string::npos);
    REQUIRE(refr != std::string::npos);
    REQUIRE(off != std::string::npos);
    CHECK(fragAll.find("rtwReflection(", on) > off);
    // The water's own fog stays at its surface, once.
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    CHECK(frag.find("color = applyFog(color, FragPos, dist, waterFogColour());") != std::string::npos);
}

TEST_CASE("RT water: a bent ray that meets nothing is water as deep as its reach", "[rt][water]") {
    // Winterfin Retreat: the deep water's own colour went on only
    // where a bed was met (rtwBedDepth), so a gorge open below the reach
    // came up pale, its edges hard against the dark water over the walls.
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    const size_t fn = rt.find("vec4 rtwRefraction(");
    REQUIRE(fn != std::string::npos);
    const std::string body = rt.substr(fn, rt.find("\n}", fn) - fn);
    const size_t none = body.find("rtwBedDepth = max(-dir.z, 0.0) * reach;");
    REQUIRE(none != std::string::npos);
    CHECK(body.rfind("} else {", none) != std::string::npos);
    CHECK(body.find("vec3 transmit = exp(-sigma * d);") > none);
}

TEST_CASE("RT water: lit by the ambient the ground beside it takes, the probes' under a roof", "[rt][water]") {
    // Blackfathom's lake stood three times as bright as the rock on its
    // shore: the traced water's hits took the zone's open-field ambient, and
    // a building's interior water was the client's colour, unlit.
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const std::string rt = wowee::test::slurp("assets/shaders/water_rt.glsli");
    // The probes' ratio, read in the vertex stages at the liquid grid's
    // corners and interpolated: a lookup is up to 48 texture reads, and per
    // pixel it cost Ratchet's open water 1.3 ms. The grid's corners lie about
    // four yards apart (water_renderer's tiles), the near probes three.
    const std::string gi = wowee::test::slurp("assets/shaders/water_gi_ratio.glsli");
    CHECK(gi.find("layout(set = 0, binding = 4) uniform sampler2D uRtGiProbes;") != std::string::npos);
    CHECK(gi.find("#include \"rt_gi.glsli\"") != std::string::npos);
    const size_t ratio = gi.find("vec3 rtwGiRatio(vec3 p, vec3 n) {");
    REQUIRE(ratio != std::string::npos);
    // The flat ambient with the probes off; giAmbientRatio blends to it
    // toward the volume's edge.
    CHECK(gi.find("if (giParams.x < 0.5) return vec3(1.0);", ratio) == gi.find("if (giParams.x", ratio));
    CHECK(gi.find("giAmbientRatio(e, giSky.rgb", ratio) != std::string::npos);
    CHECK(gi.find("vec3 rtwSurfaceRatio(vec3 p) { return rtwGiRatio(p, vec3(0.0, 0.0, 1.0)); }") != std::string::npos);
    const std::string vert = wowee::test::slurp("assets/shaders/water.vert.glsl");
    const std::string tessVert = wowee::test::slurp("assets/shaders/water_tess.vert.glsl");
    const std::string tesc = wowee::test::slurp("assets/shaders/water.tesc.glsl");
    const std::string tese = wowee::test::slurp("assets/shaders/water.tese.glsl");
    CHECK(vert.find("AmbientRatio = rtwSurfaceRatio(aPos);") != std::string::npos);
    CHECK(tessVert.find("vAmbientRatio = rtwSurfaceRatio(aPos);") != std::string::npos);
    CHECK(tesc.find("tcAmbientRatio[gl_InvocationID] = vAmbientRatio[gl_InvocationID];") != std::string::npos);
    CHECK(tese.find("AmbientRatio = gl_TessCoord.x * tcAmbientRatio[0] + gl_TessCoord.y * tcAmbientRatio[1] +") !=
          std::string::npos);
    CHECK(vert.find("layout(location = 8) out vec3 AmbientRatio;") != std::string::npos);
    CHECK(tese.find("layout(location = 8) out vec3 AmbientRatio;") != std::string::npos);
    CHECK(frag.find("layout(location = 8) in vec3 AmbientRatio;") != std::string::npos);
    // Visible to the vertex stage on every path: the one per-frame layout.
    const std::string rr = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(rr.find("bindings[4].stageFlags |= VK_SHADER_STAGE_VERTEX_BIT;") != std::string::npos);
    // No lookup left in the fragment stage, nor in the traced hits.
    CHECK(frag.find("uRtGiProbes") == std::string::npos);
    CHECK(frag.find("rtwGiRatio") == std::string::npos);
    CHECK(rt.find("rtwGiRatio") == std::string::npos);
    CHECK(rt.find("ambientColor") == std::string::npos);
    // The body takes it; the hits take the body's.
    CHECK(frag.find("vec3 bodyAmbient = ambientColor.rgb * AmbientRatio;") != std::string::npos);
    CHECK(frag.find("(bodyAmbient * 0.7 + NdotL * lightColor.rgb * 0.5 * sunOnWater)") != std::string::npos);
    CHECK(frag.find("rtwHitAmbient = bodyAmbient;") != std::string::npos);
    // By their facing: up the surface's ratio, upright and down the mean of
    // the four level directions, also read at the grid's corners - a post
    // under Ratchet's pier lost a quarter of its green with the up ratio.
    CHECK(gi.find("vec3 rtwSideRatio(vec3 p) {") != std::string::npos);
    CHECK(gi.find("0.25 * (rtwGiRatio(p, vec3(1.0, 0.0, 0.0)) + rtwGiRatio(p, vec3(-1.0, 0.0, 0.0)) +") !=
          std::string::npos);
    CHECK(vert.find("SideRatio = rtwSideRatio(aPos);") != std::string::npos);
    CHECK(tessVert.find("vSideRatio = rtwSideRatio(aPos);") != std::string::npos);
    CHECK(tesc.find("tcSideRatio[gl_InvocationID] = vSideRatio[gl_InvocationID];") != std::string::npos);
    CHECK(tese.find("SideRatio = gl_TessCoord.x * tcSideRatio[0] + gl_TessCoord.y * tcSideRatio[1] +") !=
          std::string::npos);
    CHECK(vert.find("layout(location = 9) out vec3 SideRatio;") != std::string::npos);
    CHECK(tese.find("layout(location = 9) out vec3 SideRatio;") != std::string::npos);
    CHECK(frag.find("layout(location = 9) in vec3 SideRatio;") != std::string::npos);
    CHECK(frag.find("rtwHitSideAmbient = ambientColor.rgb * SideRatio;") != std::string::npos);
    CHECK(rt.find("vec3 ambient = mix(rtwHitSideAmbient, rtwHitAmbient, clamp(n.z, 0.0, 1.0));") != std::string::npos);
    CHECK(rt.find("vec3 light = ambient + lightColor.rgb * max(dot(n, toSun), 0.0) * sunVis;") != std::string::npos);
    CHECK(frag.find("bool rtInteriorBranch = rtWater.x > 0.5 && basicType < 1.5 && push.interiorFog > 0.5 &&") !=
          std::string::npos);
    // Nothing traced through the traced interior water, whose branch does
    // not use it - but for the debug view that shows it.
    CHECK(frag.find("bool rtThroughUnused = rtInteriorBranch && !rtThroughView;") != std::string::npos);
    CHECK(frag.find("if (!tir && !rtThroughUnused) {") != std::string::npos);
}

TEST_CASE("RT water: a painted room's water takes the room's traced shade, nothing else", "[rt][water]") {
    // The client draws a building's interior water unlit; the tracing
    // darkens the painted floor beside it (rt_apply.glsli's baked shade) and
    // left the water: Blackfathom's lake three times as bright as its shore.
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const size_t interior = frag.find("if (rtOn && push.interiorFog > 0.5) {");
    REQUIRE(interior != std::string::npos);
    const size_t end = frag.find("return;", interior);
    const size_t shade = frag.find("float roomShade = push.interiorFog > 1.5 ? rtwRoomShade(FragPos) : 1.0;", interior);
    const size_t body = frag.find("vec3 body = push.closeColor.rgb * roomShade *", interior);
    CHECK(shade < end);
    CHECK(body < end);
    // Not the zone's ambient or the probes there: those are the open world's.
    const std::string branch = frag.substr(interior, end - interior);
    CHECK(branch.find("bodyAmbient") == std::string::npos);
    CHECK(branch.find("rtwGiRatio") == std::string::npos);
    // The factor as the apply pass has it for a baked colour - the baked
    // light's strength and the room's own light, held to the floor - at the
    // surface itself, from the lamps that reach the room's water, each as
    // the trace lights a floor facing up with it. Not the bed's behind it.
    const size_t fn = frag.find("float rtwRoomShade(vec3 p) {");
    REQUIRE(fn != std::string::npos);
    const size_t fnEnd = frag.find("\n}\n", fn);
    const std::string room = frag.substr(fn, fnEnd - fn);
    CHECK(room.find("int count = clamp(int(roomLampInfo.x + 0.5), 0, MAX_ROOM_LAMPS);") != std::string::npos);
    CHECK(room.find("float faceFade = d > 1e-4 ? smoothstep(-0.02, 0.10, rise) : 1.0;") != std::string::npos);
    CHECK(room.find("float ndl = d > 1e-4 ? (rise + wrap) / (1.0 + wrap) : 1.0;") != std::string::npos);
    CHECK(room.find("realistic ? rtLightFalloffRealistic(d, start, end) : rtLightFalloff(d, start, end)") !=
          std::string::npos);
    CHECK(room.find("rtInteriorShade(point, 1.0, mix(1.0, rtTune2.y, tuned), mix(1.0, rtTune2.z, tuned))") !=
          std::string::npos);
    CHECK(room.find("return mix(1.0, lightTune.x, tuned) * max(room, rtSunRay.w);") != std::string::npos);
    CHECK(room.find("texelFetch") == std::string::npos);
    CHECK(frag.find("uRtLight") == std::string::npos);
    // The trace's own constants for a floor and its lamps' wrap and falloff.
    const std::string trace = wowee::test::slurp("assets/shaders/rt_trace.comp.glsl");
    CHECK(trace.find("const float RT_FLOOR_FACE_FADE_LOW = -0.02;") != std::string::npos);
    CHECK(trace.find("const float RT_FLOOR_FACE_FADE_HIGH = 0.10;") != std::string::npos);
    CHECK(trace.find("float ndl = d > 1e-4 ? (dot(nl, toLight / d) + pass.tune3.w) / (1.0 + pass.tune3.w) : 1.0;") !=
          std::string::npos);
    CHECK(trace.find("float falloff = pass.tune5.z > 0.5 ? rtLightFalloffRealistic(d, light.colorStart.w, end)") !=
          std::string::npos);
    const std::string rr = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(rr.find("waterRenderer->setRoomLamps(lightScratch, in.cameraPos, in.lampWrap, in.realisticFalloff);") !=
          std::string::npos);
    // The apply pass's own terms, which the water's must follow.
    const std::string apply = wowee::test::slurp("assets/shaders/rt_apply.glsli");
    CHECK(apply.find("min(r.bakedShade, r.interiorShade)") != std::string::npos);
    CHECK(apply.find("outMul.rgb = max(outMul.rgb, vec3(pass.misc.z));") != std::string::npos);
    // Painted: the group's vertex colours; the floor from Minimum brightness.
    const std::string cpp = wowee::test::slurp("src/rendering/water_renderer.cpp");
    CHECK(cpp.find("surface.wmoPainted = (liquid.groupFlags & 0x4u) != 0;") != std::string::npos);
    CHECK(cpp.find("(surface.wmoPainted ? 2.0f : 1.0f)") != std::string::npos);
    CHECK(cpp.find("glm::vec4(rtFrame_.sunDir, rtFrame_.minBrightness)") != std::string::npos);
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(r.find("wf.minBrightness = rtMinBrightnessFactor(rtMinBrightnessPercent_);") != std::string::npos);
}

TEST_CASE("RT water: a painted room's water takes the lamps that reach it, faded at the edge of the choice",
          "[rt][water]") {
    namespace rw = wowee::rendering::rt_room_water;
    namespace rl = wowee::rendering::rt_lights;
    const std::vector<rw::Box> water{{glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(20.0f, 20.0f, 0.5f)}};
    const auto lamp = [](glm::vec3 at, float strength) {
        rl::PointLight l;
        l.position = at;
        l.color = glm::vec3(strength);
        l.attenuationStart = 2.0f;
        l.attenuationEnd = 12.0f;
        return l;
    };
    // One far off reaches nothing; one over the far shore is chosen
    // however far the camera is from it.
    std::vector<rl::PointLight> lights{lamp({60.0f, 60.0f, 3.0f}, 1.0f), lamp({19.0f, 19.0f, 3.0f}, 1.0f)};
    rw::Chosen c = rw::choose(lights, water, false);
    REQUIRE(c.count == 1);
    CHECK(c.lamps[0].position == glm::vec3(19.0f, 19.0f, 3.0f));
    CHECK(c.lamps[0].color == glm::vec3(1.0f));
    // A glow shines from a yard over its centre, as the trace aims it.
    rl::PointLight glow = lamp({5.0f, 5.0f, 1.0f}, 1.0f);
    glow.source = rl::Source::Emissive;
    c = rw::choose({glow}, water, false);
    REQUIRE(c.count == 1);
    CHECK(c.lamps[0].position.z == Catch::Approx(2.0f));
    // More than fit: the strongest, and the weakest of them fading to
    // nothing as it comes down to the first left out - no step.
    std::vector<rl::PointLight> many;
    for (int i = 0; i < rw::kLamps + 1; ++i) many.push_back(lamp({10.0f, 10.0f, 3.0f}, 1.0f + 0.1f * i));
    c = rw::choose(many, water, false);
    REQUIRE(c.count == rw::kLamps);
    CHECK(c.lamps[0].color.r == Catch::Approx(1.0f + 0.1f * rw::kLamps));
    // The weakest chosen, 1.1 where the one left out gives 1.0: a tenth of it.
    CHECK(c.lamps[rw::kLamps - 1].color.r == Catch::Approx(1.1f * 0.1f).margin(1e-4));
    CHECK(rw::fadeAtEdge(1.0f, 1.0f) == 0.0f);
    CHECK(rw::fadeAtEdge(2.0f, 1.0f) == 1.0f);
    CHECK(rw::fadeAtEdge(1.5f, 1.0f) == Catch::Approx(0.5f));
    CHECK(rw::fadeAtEdge(0.3f, 0.0f) == 1.0f);
}

// What comes through the water as traced alone (debug view 19, the water's
// view 4): beside view 16, it shows where the frame's colour stands for the
// traced one - the frame's reuse off, what comes through on screen.
TEST_CASE("RT water: the view of what comes through, traced only", "[rt][water]") {
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    const std::string rend = wowee::test::slurp("src/rendering/renderer.cpp");
    const std::string hdr = wowee::test::slurp("include/rendering/renderer.hpp");
    CHECK(hdr.find("static constexpr int kRtWaterRefractionTracedOnlyView = 19;") != std::string::npos);
    CHECK(rend.find(": rtDebugView_ == kRtWaterRefractionTracedOnlyView ? 4") != std::string::npos);
    CHECK(frag.find("bool rtThroughView = (rtWater.y > 1.5 && rtWater.y < 2.5) || rtWater.y > 3.5;") !=
          std::string::npos);
    CHECK(frag.find("outColor = vec4(rtThroughView ? refractedColor : rtReflect, 1.0);") != std::string::npos);
    // View 3 and 4 read no frame: the reuse is on below 2.5 only.
    CHECK(frag.find("rtwScreenReuse = rtWater.y < 2.5 && push.interiorFog < 0.5;") != std::string::npos);
}
