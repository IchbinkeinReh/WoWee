// The point lights the ray traced lighting shades with (rt_point_lights.hpp):
// an M2's lights as the file has them (parseM2Lights) and as a frame places
// them, a building's, the falloff the shader shares, and which of a crowded
// view's lights are kept. None of it fails loudly - a light read a few bytes
// off, a falloff that disagrees with the shader's, a ranking that shuffles -
// it only lights the wrong place, or flickers.
#include <catch_amalgamated.hpp>

#include "pipeline/m2_loader.hpp"
#include "rendering/rt_fire_color.hpp"
#include "rendering/rt_particle_lights.hpp"
#include "rendering/rt_point_lights.hpp"
#include "test_support.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace wowee;
using namespace wowee::rendering::rt_lights;

namespace {

/// A file in the making: values put at offsets, and room taken at the end
/// for the tracks' arrays.
struct Blob {
    std::vector<uint8_t> bytes;
    explicit Blob(size_t size) : bytes(size, 0) {}

    template <class T>
    void put(size_t at, const T& v) {
        REQUIRE(at + sizeof(T) <= bytes.size());
        std::memcpy(bytes.data() + at, &v, sizeof(T));
    }
    size_t take(size_t n) {
        const size_t at = bytes.size();
        bytes.resize(at + ((n + 3) & ~size_t(3)), 0);
        return at;
    }

    /// One timeline of keys for the 20-byte track header at `header`.
    template <class Key>
    void track(size_t header, const std::vector<uint32_t>& times, const std::vector<Key>& keys,
               int16_t globalSequence = -1) {
        const size_t tsArray = take(8);
        const size_t keyArray = take(8);
        const size_t tsData = take(times.size() * 4);
        const size_t keyData = take(keys.size() * sizeof(Key));
        put<uint16_t>(header, 1);  // linear
        put<int16_t>(header + 2, globalSequence);
        put<uint32_t>(header + 4, 1);
        put<uint32_t>(header + 8, static_cast<uint32_t>(tsArray));
        put<uint32_t>(header + 12, 1);
        put<uint32_t>(header + 16, static_cast<uint32_t>(keyArray));
        put<uint32_t>(tsArray, static_cast<uint32_t>(times.size()));
        put<uint32_t>(tsArray + 4, static_cast<uint32_t>(tsData));
        put<uint32_t>(keyArray, static_cast<uint32_t>(keys.size()));
        put<uint32_t>(keyArray + 4, static_cast<uint32_t>(keyData));
        for (size_t i = 0; i < times.size(); ++i) put<uint32_t>(tsData + i * 4, times[i]);
        for (size_t i = 0; i < keys.size(); ++i) put<Key>(keyData + i * sizeof(Key), keys[i]);
    }
};

struct Vec3 {
    float x, y, z;
};

// Offsets inside a light record.
constexpr size_t kRecord = 0x9c;
constexpr size_t kAmbientColor = 0x10, kDiffuseColor = 0x38, kDiffuseIntensity = 0x4c;
constexpr size_t kAttStart = 0x60, kAttEnd = 0x74, kVisibility = 0x88;

/// Two light records at 0x40: a point light on bone 2 whose colour fades
/// from orange to red over a second, and a directional one with nothing.
Blob twoLights() {
    Blob b(0x40 + 2 * kRecord);
    const size_t first = 0x40;
    b.put<uint16_t>(first, 1);
    b.put<int16_t>(first + 2, 2);
    b.put<Vec3>(first + 4, {0.5f, -1.0f, 2.25f});
    b.track<Vec3>(first + kAmbientColor, {0}, {{0.1f, 0.1f, 0.1f}});
    b.track<Vec3>(first + kDiffuseColor, {0, 1000}, {{1.0f, 0.5f, 0.0f}, {1.0f, 0.0f, 0.0f}});
    b.track<float>(first + kDiffuseIntensity, {0}, {2.0f});
    b.track<float>(first + kAttStart, {0}, {1.5f});
    b.track<float>(first + kAttEnd, {0}, {6.0f});
    b.track<uint8_t>(first + kVisibility, {0, 500}, {uint8_t(1), uint8_t(0)});
    const size_t second = first + kRecord;
    b.put<uint16_t>(second, 0);
    b.put<int16_t>(second + 2, -1);
    return b;
}

}  // namespace

TEST_CASE("an M2's lights are read from where the client fixes them up", "[rt][lights]") {
    const Blob b = twoLights();
    const auto lights = pipeline::parseM2Lights(b.bytes, 2, 0x40, {0x20});
    REQUIRE(lights.size() == 2);

    const auto& l = lights[0];
    CHECK(l.type == 1);
    CHECK(l.bone == 2);
    CHECK(l.position == glm::vec3(0.5f, -1.0f, 2.25f));
    REQUIRE(l.diffuseColor.sequences.size() == 1);
    CHECK(l.diffuseColor.sequences[0].timestamps == std::vector<uint32_t>{0, 1000});
    REQUIRE(l.diffuseColor.sequences[0].vec3Values.size() == 2);
    CHECK(l.diffuseColor.sequences[0].vec3Values[1] == glm::vec3(1.0f, 0.0f, 0.0f));
    CHECK(l.diffuseIntensity.sequences[0].floatValues == std::vector<float>{2.0f});
    CHECK(l.attenuationStart.sequences[0].floatValues == std::vector<float>{1.5f});
    CHECK(l.attenuationEnd.sequences[0].floatValues == std::vector<float>{6.0f});
    // A byte a key, 1 read as one - not as a denormal float.
    CHECK(l.visibility.sequences[0].floatValues == std::vector<float>{1.0f, 0.0f});

    CHECK(lights[1].type == 0);
    CHECK(lights[1].bone == -1);
    CHECK_FALSE(lights[1].diffuseColor.hasData());
}

TEST_CASE("a light record that runs past the file is dropped", "[rt][lights]") {
    Blob b = twoLights();
    // As many claimed as could never fit: only whole records are read.
    const size_t whole = (b.bytes.size() - 0x40) / kRecord;
    CHECK(pipeline::parseM2Lights(b.bytes, 100000, 0x40, {0x20}).size() == std::min<size_t>(whole, 256));
    CHECK(pipeline::parseM2Lights(b.bytes, 1, static_cast<uint32_t>(b.bytes.size() - 8), {0x20}).empty());
    CHECK(pipeline::parseM2Lights(b.bytes, 0, 0x40, {0x20}).empty());
}

TEST_CASE("a sequence whose keys live in an .anim file is left empty", "[rt][lights]") {
    const Blob b = twoLights();
    const auto lights = pipeline::parseM2Lights(b.bytes, 1, 0x40, {0x00});
    REQUIRE(lights.size() == 1);
    REQUIRE(lights[0].diffuseColor.sequences.size() == 1);
    CHECK(lights[0].diffuseColor.sequences[0].vec3Values.empty());
}

TEST_CASE("an M2 light is placed by its bone and lit by its tracks", "[rt][lights]") {
    const Blob b = twoLights();
    const auto lights = pipeline::parseM2Lights(b.bytes, 2, 0x40, {0x20});
    REQUIRE(lights.size() == 2);
    const glm::mat4 model = glm::scale(glm::translate(glm::mat4(1.0f), glm::vec3(100.0f, 200.0f, 30.0f)),
                                       glm::vec3(2.0f));
    std::vector<glm::mat4> bones(3, glm::mat4(1.0f));
    bones[2] = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 1.0f));
    const std::vector<uint32_t> noGlobals;

    const auto at = evaluateM2Light(lights[0], 0, 250.0f, 0.0f, noGlobals, model, bones);
    REQUIRE(at.has_value());
    // (0.5, -1, 2.25) up the bone's yard, doubled, moved.
    CHECK(at->position.x == Catch::Approx(101.0f));
    CHECK(at->position.y == Catch::Approx(198.0f));
    CHECK(at->position.z == Catch::Approx(36.5f));
    // A quarter of the way from orange to red, times two.
    CHECK(at->color.r == Catch::Approx(2.0f));
    CHECK(at->color.g == Catch::Approx(0.75f));
    CHECK(at->color.b == Catch::Approx(0.0f));
    // The window grows with the model, and reaches farther in the world.
    CHECK(at->attenuationStart == Catch::Approx(3.0f * kWorldReachScale));
    CHECK(at->attenuationEnd == Catch::Approx(12.0f * kWorldReachScale));

    // Past half a second its visibility track has it off.
    CHECK_FALSE(evaluateM2Light(lights[0], 0, 750.0f, 0.0f, noGlobals, model, bones).has_value());
    // A directional light is the model's own business.
    CHECK_FALSE(evaluateM2Light(lights[1], 0, 0.0f, 0.0f, noGlobals, model, bones).has_value());
    // No bones posed: the model's own space.
    const auto unposed = evaluateM2Light(lights[0], 0, 0.0f, 0.0f, noGlobals, model, {});
    REQUIRE(unposed.has_value());
    CHECK(unposed->position.z == Catch::Approx(34.5f));
}

TEST_CASE("a building's omni lights are placed and the rest left to its baking", "[rt][lights]") {
    const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 0.0f, 0.0f));
    const auto omni = placeWmoLight(glm::vec3(1.0f, 2.0f, 3.0f), glm::vec3(1.0f, 0.8f, 0.5f), 1.5f, 2.0f,
                                    8.0f, 0, model);
    REQUIRE(omni.has_value());
    CHECK(omni->position == glm::vec3(11.0f, 2.0f, 3.0f));
    CHECK(omni->color.g == Catch::Approx(1.2f));
    CHECK(omni->attenuationEnd == Catch::Approx(8.0f * kWorldReachScale));
    // Its interior is lit by it already, in its vertex colours.
    CHECK(omni->baked);
    CHECK_FALSE(placeWmoLight(glm::vec3(0.0f), glm::vec3(1.0f), 1.0f, 1.0f, 8.0f, 1, model).has_value());
    CHECK_FALSE(placeWmoLight(glm::vec3(0.0f), glm::vec3(1.0f), 1.0f, 1.0f, 0.0f, 0, model).has_value());
    CHECK_FALSE(placeWmoLight(glm::vec3(0.0f), glm::vec3(1.0f), 0.0f, 1.0f, 8.0f, 0, model).has_value());
}

TEST_CASE("the falloff is whole inside the start, gone at the end and smooth between", "[rt][lights]") {
    CHECK(attenuation(0.0f, 2.0f, 6.0f) == 1.0f);
    CHECK(attenuation(2.0f, 2.0f, 6.0f) == 1.0f);
    CHECK(attenuation(4.0f, 2.0f, 6.0f) == Catch::Approx(0.5f));
    CHECK(attenuation(6.0f, 2.0f, 6.0f) == 0.0f);
    CHECK(attenuation(9.0f, 2.0f, 6.0f) == 0.0f);
    float last = 1.0f;
    for (float d = 2.0f; d <= 6.0f; d += 0.25f) {
        const float a = attenuation(d, 2.0f, 6.0f);
        CHECK(a <= last);
        last = a;
    }
    // A start past the end is the end; no end is no light.
    CHECK(attenuation(5.0f, 9.0f, 6.0f) == 1.0f);
    CHECK(attenuation(0.0f, 0.0f, 0.0f) == 0.0f);
}

TEST_CASE("the realistic falloff is an inverse square from the start, gone at the end", "[rt][lights]") {
    // Twice the window's strength at the light, the window's own at r0 (the
    // start here), a falling tail, nothing at the end.
    CHECK(realisticAttenuation(0.0f, 2.0f, 6.0f) == Catch::Approx(2.0f));
    const float w = 1.0f - std::pow(2.0f / 6.0f, 4.0f);
    CHECK(realisticAttenuation(2.0f, 2.0f, 6.0f) == Catch::Approx(w * w));
    CHECK(realisticAttenuation(6.0f, 2.0f, 6.0f) == 0.0f);
    CHECK(realisticAttenuation(9.0f, 2.0f, 6.0f) == 0.0f);
    float last = 3.0f;
    for (float d = 0.0f; d <= 6.0f; d += 0.25f) {
        const float a = realisticAttenuation(d, 2.0f, 6.0f);
        CHECK(a < last);
        last = a;
    }
    // No start: the core is the source's size, never a point.
    CHECK(realisticAttenuation(0.15f, 0.0f, 3.0f) == Catch::Approx(1.0f).margin(0.01f));
    CHECK(realisticAttenuation(0.0f, 0.0f, 0.0f) == 0.0f);
}

TEST_CASE("the lights kept are those that reach the view, the strongest first", "[rt][lights]") {
    const glm::vec3 eye(0.0f);
    auto light = [](glm::vec3 p, float strength, float end) {
        PointLight l;
        l.position = p;
        l.color = glm::vec3(strength);
        l.attenuationEnd = end;
        return l;
    };
    std::vector<PointLight> lights = {
        light({5, 0, 0}, 1.0f, 4.0f),     // 0: close by
        light({500, 0, 0}, 5.0f, 10.0f),  // 1: out of range
        light({30, 0, 0}, 1.0f, 4.0f),    // 2: farther, same strength
        light({8, 0, 0}, 0.001f, 4.0f),   // 3: too faint to show
        light({-20, 0, 0}, 3.0f, 6.0f),   // 4: behind the view
        light({12, 0, 0}, 2.0f, 0.1f),    // 5: reaches nothing
        light({15, 0, 0}, 4.0f, 6.0f),    // 6: strong
    };
    const auto inView = [](const glm::vec3& p, float r) { return p.x + r > 0.0f; };
    std::vector<PointLight> kept = lights;
    REQUIRE(selectLights(kept, eye, 100.0f, 8, inView) == 3);
    CHECK(kept[0].position.x == 15.0f);
    CHECK(kept[1].position.x == 5.0f);
    CHECK(kept[2].position.x == 30.0f);

    // Cut to two: the third goes.
    kept = lights;
    REQUIRE(selectLights(kept, eye, 100.0f, 2, inView) == 2);
    CHECK(kept[0].position.x == 15.0f);
    CHECK(kept[1].position.x == 5.0f);

    // Equal lights keep the order they came in, so the frame after keeps
    // them in the same slots.
    std::vector<PointLight> twins = {light({3, 0, 0}, 1.0f, 4.0f), light({3, 0, 0}, 1.0f, 4.0f)};
    twins[1].attenuationStart = 1.0f;
    REQUIRE(selectLights(twins, eye, 100.0f, 2, inView) == 2);
    CHECK(twins[0].attenuationStart == 0.0f);
    CHECK(twins[1].attenuationStart == 1.0f);

    // Why each of the others went (the MCP server's rt_lights says it).
    using wowee::rendering::rt_lights::LightDrop;
    using wowee::rendering::rt_lights::lightDropBeforeBudget;
    CHECK(lightDropBeforeBudget(lights[0], eye, 100.0f, inView) == LightDrop::None);
    CHECK(lightDropBeforeBudget(lights[1], eye, 100.0f, inView) == LightDrop::Far);
    CHECK(lightDropBeforeBudget(lights[3], eye, 100.0f, inView) == LightDrop::Faint);
    CHECK(lightDropBeforeBudget(lights[4], eye, 100.0f, inView) == LightDrop::OutOfView);
    CHECK(lightDropBeforeBudget(lights[5], eye, 100.0f, inView) == LightDrop::ShortReach);
}

TEST_CASE("the light count limit is held to what the buffer takes", "[rt][lights]") {
    CHECK(lightLimit(kDefaultLightLimit) == 512u);
    CHECK(lightLimit(0) == static_cast<size_t>(kMinLightLimit));
    CHECK(lightLimit(-5) == static_cast<size_t>(kMinLightLimit));
    CHECK(lightLimit(8) == 8u);
    CHECK(lightLimit(300) == 300u);
    CHECK(lightLimit(512) == 512u);
    CHECK(lightLimit(2048) == 2048u);
    CHECK(lightLimit(100000) == static_cast<size_t>(kMaxLightLimit));
    STATIC_CHECK(kMinLightLimit <= kDefaultLightLimit);
    STATIC_CHECK(kDefaultLightLimit <= kMaxLightLimit);

    // A city's worth and more: 2100 lights in a row along the view, the
    // nearer the stronger. A limit keeps that many, the most important - the
    // nearest - first; the same lights whatever limit, as far as the lower
    // one goes.
    std::vector<PointLight> city;
    for (int i = 0; i < 2100; ++i) {
        PointLight l;
        l.position = {2.0f + 0.05f * float(i), 0.0f, 0.0f};
        l.color = glm::vec3(1.0f);
        l.attenuationEnd = 4.0f;
        city.push_back(l);
    }
    const glm::vec3 eye(0.0f);
    const auto all = [](const glm::vec3&, float) { return true; };
    for (int asked : {0, 8, 64, 128, 300, 512, 2000, 5000}) {
        std::vector<PointLight> kept = city;
        const size_t limit = lightLimit(asked);
        REQUIRE(selectLights(kept, eye, 200.0f, limit, all) == limit);
        for (size_t i = 0; i < kept.size(); ++i) CHECK(kept[i].position.x == Catch::Approx(2.0f + 0.05f * float(i)));
    }
}

TEST_CASE("the GPU record carries the window beside position and colour", "[rt][lights]") {
    PointLight l;
    l.position = {1, 2, 3};
    l.color = {0.5f, 0.25f, 0.125f};
    l.attenuationStart = 1.0f;
    l.attenuationEnd = 7.0f;
    const PointLightGPU g = toGpu(l);
    CHECK(g.positionEnd == glm::vec4(1, 2, 3, 7));
    CHECK(g.colorStart == glm::vec4(0.5f, 0.25f, 0.125f, 1.0f));
    // A building's light says so by the sign of its end, which the shader
    // takes the magnitude of.
    l.baked = true;
    CHECK(toGpu(l).positionEnd == glm::vec4(1, 2, 3, -7));
}

TEST_CASE("a candle's sub-yard window still reaches the ground around it", "[rt][lights]") {
    pipeline::M2Light candle;
    candle.type = 1;
    auto key = [](float v) {
        pipeline::M2AnimationTrack t;
        t.sequences.resize(1);
        t.sequences[0].timestamps = {0};
        t.sequences[0].floatValues = {v};
        return t;
    };
    candle.diffuseIntensity = key(1.0f);
    candle.diffuseColor.sequences.resize(1);
    candle.diffuseColor.sequences[0].timestamps = {0};
    candle.diffuseColor.sequences[0].vec3Values = {glm::vec3(1.0f, 0.6f, 0.3f)};
    candle.attenuationStart = key(0.33f);
    candle.attenuationEnd = key(0.97f);
    const auto l = evaluateM2Light(candle, 0, 0.0f, 0.0f, {}, glm::mat4(1.0f), {});
    REQUIRE(l.has_value());
    CHECK(l->attenuationEnd == Catch::Approx(kMinM2LightReach));
    CHECK(l->attenuationStart == Catch::Approx(0.33f * kWorldReachScale));
}

TEST_CASE("a fire without a light of its own is lit from the top of its box", "[rt][lights]") {
    const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 20.0f, 5.0f));
    const PointLight brazier = fireLight(glm::vec3(-1.0f, -1.0f, 0.0f), glm::vec3(1.0f, 1.0f, 2.0f), model,
                                         false, 0.0f, 0.0f);
    CHECK(brazier.position.x == Catch::Approx(10.0f));
    CHECK(brazier.position.y == Catch::Approx(20.0f));
    CHECK(brazier.position.z == Catch::Approx(6.6f));
    // Three times its size, held between its floor and ceiling.
    CHECK(brazier.attenuationEnd == Catch::Approx(6.0f * kWorldReachScale));
    CHECK(brazier.attenuationStart < brazier.attenuationEnd);
    CHECK(brazier.color.r > brazier.color.g);
    CHECK(brazier.color.g > brazier.color.b);
    // A huge bonfire stops at the ceiling.
    const PointLight bonfire = fireLight(glm::vec3(-10.0f), glm::vec3(10.0f), model, false, 0.0f, 0.0f);
    CHECK(bonfire.attenuationEnd == Catch::Approx(14.0f * kWorldReachScale));
    // It flickers, but never out.
    for (float t = 0.0f; t < 5000.0f; t += 37.0f) {
        const PointLight f = fireLight(glm::vec3(-1.0f), glm::vec3(1.0f), model, true, t, 3.0f);
        CHECK(f.color.r > 0.7f);
        CHECK(f.color.r <= 1.0f);
    }
}

TEST_CASE("a fire's light comes from its flames, not from the top of its box", "[rt][lights]") {
    // Orgrimmar's bonfire: the flames a yard up, smoke over them, a box to
    // 23 yards.
    auto emitter = [](glm::vec3 position, uint16_t bone, uint8_t blending) {
        pipeline::M2ParticleEmitter e{};
        e.position = position;
        e.bone = bone;
        e.blendingType = blending;
        return e;
    };
    glm::mat4 model(1.0f);
    model[3] = glm::vec4(100.0f, 200.0f, 10.0f, 1.0f);
    const auto carried = [&](uint32_t bone) {
        glm::mat4 m = model;
        if (bone == 1) m[3].z += 0.5f;  // a bone that lifts its flame half a yard
        return m;
    };
    const std::vector<pipeline::M2ParticleEmitter> bonfire = {
        emitter({0.0f, 0.0f, 1.0f}, 0, 4), emitter({2.0f, 0.0f, 1.5f}, 1, 4),
        emitter({0.0f, 0.0f, 9.0f}, 0, 2)};  // the smoke
    const auto flame = flameCentre(bonfire, carried);
    REQUIRE(flame);
    CHECK(flame->x == Catch::Approx(101.0f));
    CHECK(flame->y == Catch::Approx(200.0f));
    CHECK(flame->z == Catch::Approx(11.5f));
    // Where none is additive, all of them.
    const std::vector<pipeline::M2ParticleEmitter> smoky = {emitter({0.0f, 0.0f, 2.0f}, 0, 2),
                                                            emitter({0.0f, 0.0f, 4.0f}, 0, 1)};
    const auto smoke = flameCentre(smoky, carried);
    REQUIRE(smoke);
    CHECK(smoke->z == Catch::Approx(13.0f));
    // None without emitters: the box's top, as fireLight puts it.
    CHECK_FALSE(flameCentre({}, carried));
}

TEST_CASE("a lamp without a light of its own is lit at its glass, at night", "[rt][lights]") {
    // A street lamp: a post up the middle, the lantern out on an arm. Only
    // the lantern's glass glows.
    const std::vector<glm::vec3> positions = {
        {0.0f, 0.0f, 0.0f}, {0.2f, 0.0f, 0.0f}, {0.0f, 0.0f, 4.0f},     // the post
        {1.4f, 0.0f, 3.0f}, {1.6f, 0.0f, 3.0f}, {1.5f, 0.0f, 3.6f}};    // the glass
    const std::vector<uint16_t> indices = {0, 1, 2, 3, 4, 5};
    const glm::vec3 glass = lampGlowCentre(
        positions, indices, [](size_t i) { return i >= 3; }, glm::vec3(0.0f), glm::vec3(1.6f, 0.2f, 4.0f));
    CHECK(glass.x == Catch::Approx(1.5f));
    CHECK(glass.z == Catch::Approx(3.2f));
    // Nothing glows: the top of the box, as a fire's.
    const glm::vec3 top = lampGlowCentre(
        positions, indices, [](size_t) { return false; }, glm::vec3(0.0f), glm::vec3(1.6f, 0.2f, 4.0f));
    CHECK(top.x == Catch::Approx(0.8f));
    CHECK(top.z == Catch::Approx(3.2f));

    const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 20.0f, 30.0f));
    const PointLight night = lampLight(glass, model);
    CHECK(night.position.x == Catch::Approx(11.5f));
    CHECK(night.position.z == Catch::Approx(33.2f));
    CHECK(night.attenuationEnd == Catch::Approx(kLampReach * kWorldReachScale));
    CHECK(night.attenuationStart < night.attenuationEnd);
    CHECK(night.color.r > night.color.b);
    CHECK_FALSE(night.baked);
    CHECK(night.color.r == Catch::Approx(1.0f));
    // A lantern scaled down still reaches the ground.
    const PointLight small = lampLight(glass, glm::scale(model, glm::vec3(0.2f)));
    CHECK(small.attenuationEnd == Catch::Approx(3.0f * kWorldReachScale));
}

TEST_CASE("A lamp's light is sized to what of it glows: a candle is no street lamp", "[rt_point_lights]") {
    const glm::mat4 model(1.0f);
    const PointLight street = lampLight(glm::vec3(0.0f), model);
    // A street lamp's glass (Stormwind's, a yard), lanterns' (0.72 yd, a
    // long hanging one's 0.52): as before.
    for (float size : {1.02f, 0.72f, 0.52f, kLampFullSize}) {
        PointLight l = street;
        sizeLampToSource(l, size);
        CHECK(l.color.r == Catch::Approx(street.color.r));
        CHECK(l.attenuationEnd == Catch::Approx(street.attenuationEnd));
    }
    // Unknown: as before.
    PointLight unknown = street;
    sizeLampToSource(unknown, 0.0f);
    CHECK(unknown.attenuationEnd == Catch::Approx(street.attenuationEnd));
    // A candle: its flame and its glow particles, 0.08 and 0.44 yd across,
    // a third of a yard on the mean with the 0.06 yd between them.
    PointLight candle = street;
    sizeLampToSource(candle, 0.32f);
    const float share = 0.32f / kLampFullSize;
    CHECK(candle.attenuationEnd == Catch::Approx(street.attenuationEnd * share));
    CHECK(candle.attenuationStart == Catch::Approx(street.attenuationStart * share));
    CHECK(candle.color.r == Catch::Approx(street.color.r * share * share));
    CHECK(candle.color.r < 0.45f * street.color.r);
    // Nothing goes below the least share.
    PointLight speck = street;
    sizeLampToSource(speck, 0.001f);
    CHECK(speck.attenuationEnd == Catch::Approx(street.attenuationEnd * kLampMinShare));
    // The renderer sizes every lamp with no light of its own so.
    const std::string m2 = wowee::test::slurp("src/rendering/m2_renderer.cpp");
    CHECK(m2.find("rt_lights::sizeLampToSource(l, model.lampSourceSize * glm::length(glm::vec3(inst.modelMatrix[0])));") !=
          std::string::npos);
    CHECK(m2.find("gpuModel.lampSourceSize = size;") != std::string::npos);
}

TEST_CASE("A rug is a flat sheet; a table, a post and a plate on its edge are not", "[rt_point_lights]") {
    auto box = [](glm::vec3 lo, glm::vec3 hi) {
        std::vector<pipeline::M2Vertex> v(2);
        v[0].position = lo;
        v[1].position = hi;
        return v;
    };
    CHECK(isFlatSheet(box({0, 0, 0}, {3.0f, 2.0f, 0.02f})));   // a rug
    CHECK(isFlatSheet(box({0, 0, 0}, {0.8f, 0.6f, 0.05f})));   // a doormat
    CHECK_FALSE(isFlatSheet(box({0, 0, 0}, {2.0f, 1.0f, 0.9f})));   // a table
    CHECK_FALSE(isFlatSheet(box({0, 0, 0}, {0.2f, 0.2f, 3.0f})));   // a post
    CHECK_FALSE(isFlatSheet(box({0, 0, 0}, {0.3f, 0.3f, 0.01f})));  // a coin: too small to matter
    CHECK_FALSE(isFlatSheet(box({0, 0, 0}, {2.0f, 2.0f, 0.4f})));   // a low platform
    CHECK_FALSE(isFlatSheet({}));
}

TEST_CASE("A lamp's light follows the bone that holds its glass", "[rt_point_lights]") {
    std::vector<pipeline::M2Vertex> v(6);
    for (auto& x : v) {
        x.boneWeights[0] = 255;
        x.boneWeights[1] = x.boneWeights[2] = x.boneWeights[3] = 0;
        x.boneIndices[1] = x.boneIndices[2] = x.boneIndices[3] = 0;
    }
    // The chain on bone 0, the glass on bone 2.
    v[0].boneIndices[0] = v[1].boneIndices[0] = v[2].boneIndices[0] = 0;
    v[3].boneIndices[0] = v[4].boneIndices[0] = v[5].boneIndices[0] = 2;
    const std::vector<uint16_t> idx = {0, 1, 2, 3, 4, 5};
    CHECK(dominantBone(v, idx, [](size_t i) { return i >= 3; }) == 2u);
    CHECK(dominantBone(v, idx, [](size_t) { return true; }) == 0u);  // a tie: the lower bone
    CHECK(dominantBone(v, idx, [](size_t) { return false; }) == ~0u);

    // Carried by its bone's pose, or by the model alone without one.
    const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 0.0f, 0.0f));
    std::vector<glm::mat4> bones(3, glm::mat4(1.0f));
    bones[2] = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.5f, 0.0f));  // swung half a yard
    const glm::vec3 at = glm::vec3(boneCarried(model, bones, 2) * glm::vec4(0.0f, 0.0f, 3.0f, 1.0f));
    CHECK(at.x == Catch::Approx(10.0f));
    CHECK(at.y == Catch::Approx(0.5f));
    const glm::vec3 still = glm::vec3(boneCarried(model, {}, 2) * glm::vec4(0.0f, 0.0f, 3.0f, 1.0f));
    CHECK(still.y == Catch::Approx(0.0f));
}

TEST_CASE("A light the ground or a building stops gives nothing at any shadow strength", "[rt_point_lights]") {
    // The Goldshire inn's cellar under the hearth: every ray to its flames
    // meets the hall's floor, and at 70% shadows it took 30% of them.
    for (float s : {0.05f, 0.3f, 0.7f, 1.0f}) {
        const float hard = hardShadowVisibility(s);
        CHECK(shadowedShare(hard, s) == Catch::Approx(0.0f).margin(1e-6f));
        // As a shadow sample of the baked lamps (clamped), a whole shadow.
        CHECK(std::clamp(hard, 0.0f, 1.0f) == 0.0f);
        // Something in the room - a table - still lets 1 - s through, and an
        // open line all of it.
        CHECK(shadowedShare(0.0f, s) == Catch::Approx(1.0f - s));
        CHECK(shadowedShare(1.0f, s) == Catch::Approx(1.0f));
    }
    // A pixel's samples averaged by the filters: half its rays stopped by the
    // floor, half open, is half the light - not half plus 15%.
    const float s = 0.7f;
    const float mean = 0.5f * hardShadowVisibility(s) + 0.5f * 1.0f;
    CHECK(shadowedShare(mean, s) == Catch::Approx(0.5f));
    // No point shadows at all: nothing to make whole.
    CHECK(hardShadowVisibility(0.0f) == 0.0f);
    CHECK(shadowedShare(hardShadowVisibility(0.0f), 0.0f) == Catch::Approx(1.0f));
}

TEST_CASE("A light on a billboard bone stays put however the camera looks", "[rt_point_lights]") {
    // Bone 1 is a billboard under the root, bone 2 hangs from it, bone 3 is
    // on its own; a parent loop (4 <-> 5) ends the walk.
    const std::vector<int16_t> parents = {-1, 0, 1, 0, 5, 4};
    const std::vector<bool> billboard = {false, true, false, false, false, false};
    const auto owners = billboardOwners(parents, billboard);
    REQUIRE(owners.size() == 6);
    CHECK(owners[0] == ~0u);
    CHECK(owners[1] == 1u);
    CHECK(owners[2] == 1u);
    CHECK(owners[3] == ~0u);
    CHECK(owners[4] == ~0u);
    CHECK(owners[5] == ~0u);

    // The billboard turned two ways, as from two cameras, about its pivot,
    // after its animation moved it half a yard up.
    const glm::vec3 pivot(1.0f, 0.0f, 2.0f);
    const glm::vec3 local(1.3f, 0.0f, 2.0f);  // the glow, 0.3 yards in front of the pivot
    const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(100.0f, 50.0f, 0.0f));
    auto posed = [&](float turn) {
        std::vector<glm::mat4> bones(3, glm::mat4(1.0f));
        glm::mat4 b = glm::translate(glm::mat4(1.0f), pivot + glm::vec3(0.0f, 0.0f, 0.5f));
        b = glm::rotate(b, turn, glm::vec3(0.0f, 0.0f, 1.0f));
        bones[1] = glm::translate(b, -pivot);
        bones[2] = bones[1];
        return bones;
    };
    const auto a = posed(0.0f), b = posed(2.0f);
    // Carried as drawn, the light goes round with the card.
    const glm::vec3 drawnA = glm::vec3(boneCarried(model, a, 2) * glm::vec4(local, 1.0f));
    const glm::vec3 drawnB = glm::vec3(boneCarried(model, b, 2) * glm::vec4(local, 1.0f));
    CHECK(glm::length(drawnA - drawnB) > 0.3f);
    // Carried steadily, it is where the animation took it, from either view.
    const glm::vec3 steadyA = glm::vec3(steadyBoneCarried(model, a, 2, owners[2], pivot) * glm::vec4(local, 1.0f));
    const glm::vec3 steadyB = glm::vec3(steadyBoneCarried(model, b, 2, owners[2], pivot) * glm::vec4(local, 1.0f));
    CHECK(glm::length(steadyA - steadyB) < 1e-5f);
    CHECK(steadyA.x == Catch::Approx(101.3f));
    CHECK(steadyA.y == Catch::Approx(50.0f));
    CHECK(steadyA.z == Catch::Approx(2.5f));
    // Without a billboard above it, as boneCarried.
    const glm::vec3 plain = glm::vec3(steadyBoneCarried(model, a, 2, ~0u, pivot) * glm::vec4(local, 1.0f));
    CHECK(glm::length(plain - drawnA) < 1e-5f);
}

TEST_CASE("Two lights in one place become the stronger one", "[rt_lights]") {
    using wowee::rendering::rt_lights::PointLight;
    using wowee::rendering::rt_lights::keepOneLightPerPlace;
    PointLight weak, strong, apart;
    weak.position = glm::vec3(10.0f, 0.0f, 0.0f);
    weak.color = glm::vec3(0.2f);
    strong.position = glm::vec3(10.05f, 0.0f, 0.0f);
    strong.color = glm::vec3(0.9f);
    apart.position = glm::vec3(10.5f, 0.0f, 0.0f);
    apart.color = glm::vec3(0.5f);
    std::vector<PointLight> lights{weak, apart, strong};
    keepOneLightPerPlace(lights);
    REQUIRE(lights.size() == 2);
    CHECK(lights[0].color.r == Catch::Approx(0.9f));
    CHECK(lights[1].color.r == Catch::Approx(0.5f));
}

// U28: an instance portal's two emitter lights 0.03 yards apart at one x, both
// at the glow's strength ceiling; which one was kept - its reach 19 or 64
// yards - followed the order they came in, and changed from frame to frame.
TEST_CASE("Of two lights as strong in one place the farther reaching is kept, whatever the order (U28)",
          "[rt_lights]") {
    using wowee::rendering::rt_lights::PointLight;
    using wowee::rendering::rt_lights::keepOneLightPerPlace;
    PointLight shortReach, longReach, other;
    shortReach.position = glm::vec3(-6062.27f, -2955.0f, 218.60f);
    shortReach.color = glm::vec3(0.31f, 0.37f, 0.42f);
    shortReach.attenuationEnd = 8.25f;
    longReach = shortReach;
    longReach.position.z = 218.63f;
    longReach.attenuationEnd = 27.6f;
    other.position = glm::vec3(-6062.27f, -2940.0f, 218.6f);
    other.color = glm::vec3(0.3f);
    other.attenuationEnd = 5.0f;
    const std::vector<std::vector<PointLight>> orders{{shortReach, longReach, other},
                                                      {longReach, shortReach, other},
                                                      {other, shortReach, longReach},
                                                      {other, longReach, shortReach}};
    for (std::vector<PointLight> lights : orders) {
        keepOneLightPerPlace(lights);
        REQUIRE(lights.size() == 2);
        const PointLight& portal = lights[0].position.y < -2950.0f ? lights[0] : lights[1];
        CHECK(portal.attenuationEnd == 27.6f);
        CHECK(portal.position.z == 218.63f);
    }
}

// T443: a brazier's three parts a tenth of a yard apart came and went as the
// frame's spacing crossed kCoincidentLights - keepOneLightPerPlace kept the
// first part alone, a third of the light gone in a step.
TEST_CASE("Parts of one split light in one place are summed, not dropped (T443)", "[rt_lights]") {
    using wowee::rendering::rt_lights::PointLight;
    using wowee::rendering::rt_lights::addSplitPart;
    using wowee::rendering::rt_lights::keepOneLightPerPlace;
    const auto split = [](float spacing) {
        std::vector<PointLight> out;
        PointLight other;
        other.position = glm::vec3(0.0f, 0.0f, 19.0f);
        other.color = glm::vec3(0.3f);
        out.push_back(other);  // another source's, before the split
        std::optional<size_t> anchor;
        const float w[3] = {0.37f, 0.12f, 0.04f};
        for (int k = 0; k < 3; ++k) {
            PointLight part;
            part.position = glm::vec3(5.0f, 0.0f, 18.93f + spacing * static_cast<float>(k));
            part.color = glm::vec3(w[k]);
            const size_t at = addSplitPart(out, 1, anchor, part);
            if (!anchor) anchor = at;
        }
        keepOneLightPerPlace(out);
        float sum = 0.0f;
        for (const PointLight& l : out)
            if (l.position.x > 1.0f) sum += l.color.r;
        return std::pair<size_t, float>(out.size(), sum);
    };
    // Apart: three lights; in one place: fewer, but as strong together.
    const auto apart = split(0.101f);
    const auto close = split(0.099f);
    CHECK(apart.first == 4);
    CHECK(close.first < 4);
    CHECK(apart.second == Catch::Approx(0.53f));
    CHECK(close.second == Catch::Approx(0.53f));
    // Too faint: onto the first part.
    std::vector<PointLight> out;
    PointLight a, b;
    a.position = glm::vec3(0.0f);
    a.color = glm::vec3(0.5f);
    b.position = glm::vec3(0.0f, 0.0f, 3.0f);
    b.color = glm::vec3(0.01f);
    const size_t first = addSplitPart(out, 0, std::nullopt, a);
    CHECK(addSplitPart(out, 0, first, b) == first);
    REQUIRE(out.size() == 1);
    CHECK(out[0].color.r == Catch::Approx(0.51f));
}

TEST_CASE("a fire's light goes among its particles, not into its coals", "[rt][lights]") {
    pipeline::M2ParticleEmitter flame{};
    flame.emitterType = 1;   // a plane, straight up
    flame.blendingType = 4;
    EmitterStart start;
    start.speed = 2.0f;
    start.lifespan = 5.0f;
    // Born evenly over a second and none gone yet: half a second old on
    // average, a yard up at two yards a second.
    glm::vec3 cloud = particleCloudOffset(flame, start, 0.0f);
    CHECK(cloud.x == Catch::Approx(0.0f).margin(1e-4));
    CHECK(cloud.z == Catch::Approx(1.0f).margin(1e-3));
    // Gone after a quarter of a second: an eighth of a second old, a quarter
    // of a yard up.
    start.lifespan = 0.25f;
    cloud = particleCloudOffset(flame, start, 0.0f);
    CHECK(cloud.z == Catch::Approx(0.25f).margin(0.02));
    // Gravity pulls them back towards the emitter.
    start.lifespan = 5.0f;
    start.gravity = 2.0f;
    CHECK(particleCloudOffset(flame, start, 0.0f).z < 1.0f);
    // A spread sideways lifts them less but keeps them centred.
    start.gravity = 0.0f;
    start.verticalRange = 0.6f;
    start.horizontalRange = 3.14159f;
    cloud = particleCloudOffset(flame, start, 0.0f);
    CHECK(cloud.z < 1.0f);
    CHECK(std::abs(cloud.x) < 0.05f);
    CHECK(std::abs(cloud.y) < 0.05f);

    // flameCentre puts the light there.
    const auto carried = [](uint32_t) { return glm::mat4(1.0f); };
    flame.position = glm::vec3(0.0f, 0.0f, 0.5f);
    const std::vector<pipeline::M2ParticleEmitter> brazier = {flame};
    const std::vector<glm::vec3> clouds = {glm::vec3(0.0f, 0.0f, 1.0f)};
    const auto at = flameCentre(brazier, carried, &clouds);
    REQUIRE(at);
    CHECK(at->z == Catch::Approx(1.5f));
}

// U20: a light's track loops without a jump where it wraps - past its last
// key it runs on to the first key's value at the loop's end.
TEST_CASE("a light's flicker track has no jump at its wrap (U20)", "[rt][lights]") {
    namespace m2t = wowee::rendering::m2_track;
    pipeline::M2AnimationTrack t;
    t.interpolationType = 1;
    t.globalSequence = 0;
    t.sequences.resize(1);
    t.sequences[0].timestamps = {0, 400, 700};
    t.sequences[0].floatValues = {1.0f, 3.0f, 2.0f};
    const std::vector<uint32_t> globals = {1000};
    const auto at = [&](float g) { return m2t::sampleFloatLooped(t, 0, 0.0f, g, globals, 0.0f, 0.0f, 0.0f); };
    // Inside the keys as before.
    CHECK(at(200.0f) == Catch::Approx(2.0f));
    CHECK(at(550.0f) == Catch::Approx(2.5f));
    // From the last key (700) to the loop's end (1000) on to the first value.
    CHECK(at(850.0f) == Catch::Approx(1.5f));
    CHECK(at(999.9f) == Catch::Approx(1.0f).margin(0.01));
    CHECK(at(1000.0f) == Catch::Approx(1.0f));
    // No step anywhere along a lap: neighbouring samples stay close.
    float worst = 0.0f;
    for (float g = 0.0f; g < 3000.0f; g += 5.0f) worst = std::max(worst, std::abs(at(g + 5.0f) - at(g)));
    CHECK(worst < 0.05f);
    // A last key at the loop's end stands for the first.
    t.sequences[0].timestamps = {0, 500, 1000};
    t.sequences[0].floatValues = {1.0f, 3.0f, 5.0f};
    CHECK(at(750.0f) == Catch::Approx(2.0f));
    CHECK(at(999.0f) == Catch::Approx(1.0f).margin(0.01));
    // The model's own sampler holds the last key and jumps (unchanged).
    t.sequences[0].timestamps = {0, 400, 700};
    t.sequences[0].floatValues = {1.0f, 3.0f, 2.0f};
    CHECK(m2t::sampleFloat(t, 0, 0.0f, 850.0f, globals, 0.0f) == Catch::Approx(2.0f));
}

// U19: lights loaded together get phases of their own, the same light
// always the same one.
TEST_CASE("each light has its own stable flicker phase (U19)", "[rt][lights]") {
    const glm::vec3 a(1600.0f, -4380.0f, 12.0f), b(1603.0f, -4380.0f, 12.0f);
    CHECK(lightPhase01(a) == lightPhase01(a));
    CHECK(lightPhase01(a) != lightPhase01(b));
    for (const glm::vec3& p : {a, b}) {
        CHECK(lightPhase01(p) >= 0.0f);
        CHECK(lightPhase01(p) < 1.0f);
    }
    // Spread: a row of ten torches a yard apart does not share one phase.
    std::vector<float> phases;
    for (int i = 0; i < 10; ++i) phases.push_back(lightPhase01(glm::vec3(10.0f * i, 0.0f, 0.0f)));
    std::sort(phases.begin(), phases.end());
    CHECK(phases.back() - phases.front() > 0.3f);
    // Through an M2 light: two lights of one model at their own phases read
    // their tracks at different places.
    pipeline::M2Light l;
    l.type = 1;
    l.diffuseColor.sequences.resize(1);
    l.diffuseColor.sequences[0].timestamps = {0};
    l.diffuseColor.sequences[0].vec3Values = {glm::vec3(1.0f)};
    l.diffuseIntensity.interpolationType = 1;
    l.diffuseIntensity.globalSequence = 0;
    l.diffuseIntensity.sequences.resize(1);
    l.diffuseIntensity.sequences[0].timestamps = {0, 500};
    l.diffuseIntensity.sequences[0].floatValues = {0.5f, 1.5f};
    l.attenuationEnd.sequences.resize(1);
    l.attenuationEnd.sequences[0].timestamps = {0};
    l.attenuationEnd.sequences[0].floatValues = {5.0f};
    const std::vector<uint32_t> globals = {1000};
    const auto one = evaluateM2Light(l, 0, 0.0f, 0.0f, globals, glm::mat4(1.0f), {}, 1.0f, 0.0f, 0.0f);
    const auto two = evaluateM2Light(l, 0, 0.0f, 0.0f, globals, glm::mat4(1.0f), {}, 1.0f, 0.0f, 250.0f);
    REQUIRE(one.has_value());
    REQUIRE(two.has_value());
    CHECK(one->color.r == Catch::Approx(0.5f));
    CHECK(two->color.r == Catch::Approx(1.0f));
}

// U21 (the user's request): a crowded view first cuts its sources down to
// fewer lights each, so that every source still shines.
TEST_CASE("over the light budget a source gives up its own lights before any source goes", "[rt][lights][u21]") {
    const glm::vec3 eye(0.0f);
    const auto all = [](const glm::vec3&, float) { return true; };
    // Four fires of three lights each along the view, the nearer the first.
    const auto fires = [](int count, int parts) {
        std::vector<PointLight> out;
        for (int f = 0; f < count; ++f) {
            for (int k = 0; k < parts; ++k) {
                PointLight l;
                l.position = {10.0f + 10.0f * float(f), 0.2f * float(k), 0.0f};
                l.color = glm::vec3(1.0f - 0.2f * float(k), 0.5f, 0.1f);
                l.attenuationEnd = 6.0f + float(k);
                l.attenuationStart = 1.0f;
                l.group = m2SourceGroup(100u + uint32_t(f));
                l.groupPart = uint32_t(k);
                out.push_back(l);
            }
        }
        return out;
    };
    const auto groupsOf = [](const std::vector<PointLight>& lights) {
        std::vector<uint32_t> g;
        for (const auto& l : lights) g.push_back(l.group);
        std::sort(g.begin(), g.end());
        g.erase(std::unique(g.begin(), g.end()), g.end());
        return g;
    };
    const auto total = [](const std::vector<PointLight>& lights) {
        glm::vec3 c(0.0f);
        for (const auto& l : lights) c += l.color;
        return c;
    };

    // Within the budget: nothing merged.
    {
        auto kept = fires(4, 3);
        REQUIRE(selectLights(kept, eye, 200.0f, 12, all) == 12);
    }
    // Eight for four sources of three: each keeps two - its first, and the
    // rest merged - and all four still shine with all their light.
    {
        const auto lights = fires(4, 3);
        auto kept = lights;
        REQUIRE(selectLights(kept, eye, 200.0f, 8, all) == 8);
        CHECK(groupsOf(kept).size() == 4);
        CHECK(total(kept).r == Catch::Approx(total(lights).r));
        CHECK(total(kept).g == Catch::Approx(total(lights).g));
        for (const auto& l : kept) {
            const size_t perGroup =
                std::count_if(kept.begin(), kept.end(), [&](const PointLight& o) { return o.group == l.group; });
            CHECK(perGroup == 2u);
        }
    }
    // Six: one each and the two nearest sources one more.
    {
        auto kept = fires(4, 3);
        REQUIRE(selectLights(kept, eye, 200.0f, 6, all) == 6);
        CHECK(groupsOf(kept).size() == 4);
        const auto count = [&](uint32_t g) {
            return std::count_if(kept.begin(), kept.end(), [&](const PointLight& o) { return o.group == g; });
        };
        CHECK(count(m2SourceGroup(100)) == 2);
        CHECK(count(m2SourceGroup(101)) == 2);
        CHECK(count(m2SourceGroup(102)) == 1);
        CHECK(count(m2SourceGroup(103)) == 1);
    }
    // A source cut to one: the sum of its colours, at its strength-weighted
    // middle, as far as its farthest reach.
    {
        auto kept = fires(4, 3);
        REQUIRE(selectLights(kept, eye, 200.0f, 4, all) == 4);
        CHECK(groupsOf(kept).size() == 4);
        const auto one = std::find_if(kept.begin(), kept.end(),
                                      [](const PointLight& l) { return l.group == m2SourceGroup(100); });
        REQUIRE(one != kept.end());
        CHECK(one->color.r == Catch::Approx(1.0f + 0.8f + 0.6f));
        CHECK(one->color.g == Catch::Approx(1.5f));
        CHECK(one->attenuationEnd == Catch::Approx(8.0f));
        CHECK(one->position.x == Catch::Approx(10.0f));
        CHECK(one->position.y == Catch::Approx((0.0f * 1.0f + 0.2f * 0.8f + 0.4f * 0.6f) / 2.4f));
    }
    // Fewer than the sources: each as one, and the most important kept as
    // before - here the nearest three.
    {
        auto kept = fires(4, 3);
        REQUIRE(selectLights(kept, eye, 200.0f, 3, all) == 3);
        const auto g = groupsOf(kept);
        CHECK(g == std::vector<uint32_t>{m2SourceGroup(100), m2SourceGroup(101), m2SourceGroup(102)});
    }
    // The same lights in another order, as the gathering may hand them: the
    // same choice.
    {
        auto a = fires(4, 3);
        auto b = a;
        std::reverse(b.begin(), b.end());
        REQUIRE(selectLights(a, eye, 200.0f, 6, all) == 6);
        REQUIRE(selectLights(b, eye, 200.0f, 6, all) == 6);
        std::vector<glm::vec3> pa, pb;
        for (const auto& l : a) pa.push_back(l.position);
        for (const auto& l : b) pb.push_back(l.position);
        const auto byX = [](const glm::vec3& p, const glm::vec3& q) { return p.x != q.x ? p.x < q.x : p.y < q.y; };
        std::sort(pa.begin(), pa.end(), byX);
        std::sort(pb.begin(), pb.end(), byX);
        REQUIRE(pa.size() == pb.size());
        for (size_t i = 0; i < pa.size(); ++i) CHECK(pa[i] == pb[i]);
    }
    // A flicker that makes a later part brighter than the first does not
    // change which part stays a light of its own.
    {
        auto kept = fires(4, 3);
        kept[2].color *= 3.0f;  // fire 0's third part flares
        REQUIRE(selectLights(kept, eye, 200.0f, 8, all) == 8);
        const bool firstKept = std::any_of(kept.begin(), kept.end(), [](const PointLight& l) {
            return l.group == m2SourceGroup(100) && l.position == glm::vec3(10.0f, 0.0f, 0.0f) &&
                   l.color.r == Catch::Approx(1.0f);
        });
        CHECK(firstKept);
    }
}

TEST_CASE("lightsPerSource fills the budget evenly", "[rt][lights][u21]") {
    CHECK(lightsPerSource({3, 3, 3}, 9, {0, 1, 2}) == std::vector<size_t>{3, 3, 3});
    CHECK(lightsPerSource({3, 3, 3}, 3, {0, 1, 2}) == std::vector<size_t>{1, 1, 1});
    CHECK(lightsPerSource({3, 3, 3}, 5, {2, 0, 1}) == std::vector<size_t>{2, 1, 2});
    // A small source keeps all of its own; the room goes to the larger.
    CHECK(lightsPerSource({1, 6, 6}, 9, {0, 1, 2}) == std::vector<size_t>{1, 4, 4});
    CHECK(lightsPerSource({1, 6, 6}, 8, {2, 1, 0}) == std::vector<size_t>{1, 3, 4});
}

// U24: the Durotar campfire (OrcBrazier_LightpostBarrens.m2) burns among a
// bundle of logs standing over a rock pile; its light's point (the flame's
// mean path at half its life, z 1.86) sat inside the logs, and wherever they
// were in the traced scene they took the whole pool round it. Its shadow rays
// are now taken from the visible flame: the emitter's area (0.91 x 0.83,
// plane) plus a particle's half size (0.45 / 0.39 / 0.003 over its life),
// from the part up to the flame's top (the path's end, z 2.48).
TEST_CASE("A fire's light part carries its visible flame for the shadow rays (U24)", "[rt_lights][fire]") {
    const float life = 2.23f;
    const float speed = 0.5555556f;
    const auto at = [&](float age) { return glm::vec3(-0.06f, 0.29f, 1.2441511f + speed * age); };
    const std::vector<float> times = {0.0f, 0.5f, 1.0f};
    const std::vector<float> sizes = {0.4528056f, 0.3888889f, 0.0027778f};
    const auto halfSize = [&](float age) { return overLife(times, sizes, age / life, 1.0f); };
    const float areaHalf = 0.5f * 0.9133334f;
    // One light (the user's default): at half the life.
    const FlameVolume mid = flameVolumeAt(at, halfSize, areaHalf, 0.5f * life, life);
    CHECK(mid.radius == Catch::Approx(0.4567f + 0.3889f).margin(0.01f));
    // The top: the path's end, 2.48 (+0.003), above the part at 1.86.
    CHECK(mid.rise == Catch::Approx(0.62f).margin(0.02f));
    // The first of three, at a quarter: wider and from lower up to the same top.
    const FlameVolume first = flameVolumeAt(at, halfSize, areaHalf, 0.25f * life, life);
    CHECK(first.radius > mid.radius);
    CHECK(at(0.25f * life).z + first.rise == Catch::Approx(at(0.5f * life).z + mid.rise).margin(0.02f));
    // Nothing for a path without a life; a bonfire's held to its most.
    CHECK(flameVolumeAt(at, halfSize, areaHalf, 0.0f, 0.0f).radius == 0.0f);
    const auto huge = [](float) { return 50.0f; };
    CHECK(flameVolumeAt(at, huge, 40.0f, 0.0f, life).radius == kMaxFlameRadius);
    CHECK(flameVolumeAt(at, huge, 40.0f, 0.0f, life).rise == kMaxFlameRise);

    // Sent to the shader in the storey's place where there is no storey; a
    // storey keeps its own.
    PointLight l;
    l.position = glm::vec3(1.0f, 2.0f, 3.0f);
    l.attenuationEnd = 12.0f;
    l.flameRadius = mid.radius;
    l.flameRise = mid.rise;
    CHECK(toGpu(l).storey == glm::vec4(mid.radius, mid.rise, 0.0f, 0.0f));
    l.carried = true;
    CHECK(toGpu(l).storey.z == -1.0f);
    l.carried = false;
    l.hasStorey = true;
    l.storeyFloor = 1.0f;
    l.storeyCeiling = 4.0f;
    CHECK(toGpu(l).storey == glm::vec4(1.0f, 4.0f, 1.0f, 0.0f));

    // Parts summed into one, and lights merged for the budget, keep a
    // volume that takes in all of their flames.
    PointLight a, b;
    a.position = glm::vec3(0.0f, 0.0f, 1.0f);
    a.color = glm::vec3(0.5f);
    a.flameRadius = 0.5f;
    a.flameRise = 1.0f;
    b = a;
    b.position.z = 1.05f;
    b.flameRadius = 0.8f;
    b.flameRise = 1.5f;
    std::vector<PointLight> out;
    const size_t at0 = addSplitPart(out, 0, std::nullopt, a);
    CHECK(addSplitPart(out, 0, at0, b) == at0);
    REQUIRE(out.size() == 1);
    CHECK(out[0].flameRadius == 0.8f);
    CHECK(out[0].flameRise == Catch::Approx(1.55f));
    b.position.z = 3.0f;
    const PointLight merged = mergedLight({&a, &b});
    CHECK(merged.flameRadius == 0.8f);
    CHECK(merged.position.z + merged.flameRise == Catch::Approx(4.5f));
}

TEST_CASE("The trace takes a fixed flame's light from its flame (U24)", "[rt_lights][fire]") {
    const std::string trace = wowee::test::slurp("assets/shaders/rt_trace.comp.glsl");
    REQUIRE_FALSE(trace.empty());
    const size_t sel = trace.find("bool fixedLight = int(light.storey.w + 0.5) != RT_LIGHT_KIND_PARTICLE;");
    REQUIRE(sel != std::string::npos);
    const size_t toLight = trace.find("vec3 toLight = rtLightAim(light) + jitter - lampOrigin;", sel);
    REQUIRE(toLight != std::string::npos);
    const std::string block = trace.substr(sel, toLight - sel);
    // Only without a storey, for a fixed light's parts, from the part up.
    CHECK(block.find("light.storey.z < 0.5") != std::string::npos);
    CHECK(block.find("rtRandom(rng) * max(light.storey.y, 0.0)") != std::string::npos);
    CHECK(block.find("* light.storey.x") != std::string::npos);
    // The fixture is never passed by: its faces still stop the ray.
    CHECK(trace.find("rtFixtureFacesOnly = true;", toLight) != std::string::npos);
}

// T664: how much of the sphere round a lamp's point its own opaque faces
// close off. A closed box: all of it, so the lamp keeps the faces-only rule.
// A lantern of cap and base with glass sides: well under that. And the
// flag goes to the shader as a storey y of -1, which a flame's rise never is.
TEST_CASE("RT lamp: how closed in a lamp's point is", "[rt][lamp]") {
    using namespace wowee::rendering::rt_lights;
    std::vector<glm::vec3> p;
    std::vector<uint16_t> idx;
    auto quad = [&](glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d) {
        const uint16_t o = static_cast<uint16_t>(p.size());
        p.insert(p.end(), {a, b, c, d});
        idx.insert(idx.end(), {o, uint16_t(o + 1), uint16_t(o + 2), o, uint16_t(o + 2), uint16_t(o + 3)});
    };
    // Cap and base, 1 x 1, 0.5 over and under the point.
    quad({-1, -1, 0.5f}, {1, -1, 0.5f}, {1, 1, 0.5f}, {-1, 1, 0.5f});
    quad({-1, -1, -0.5f}, {-1, 1, -0.5f}, {1, 1, -0.5f}, {1, -1, -0.5f});
    const size_t capAndBase = idx.size();
    // Four glass sides.
    quad({-1, -1, -0.5f}, {1, -1, -0.5f}, {1, -1, 0.5f}, {-1, -1, 0.5f});
    quad({1, -1, -0.5f}, {1, 1, -0.5f}, {1, 1, 0.5f}, {1, -1, 0.5f});
    quad({1, 1, -0.5f}, {-1, 1, -0.5f}, {-1, 1, 0.5f}, {1, 1, 0.5f});
    quad({-1, 1, -0.5f}, {-1, -1, -0.5f}, {-1, -1, 0.5f}, {-1, 1, 0.5f});
    const glm::vec3 at(0.0f);
    const float lantern = enclosedShare(p, idx, [&](size_t i) { return i < capAndBase; }, at);
    const float box = enclosedShare(p, idx, [](size_t) { return true; }, at);
    CHECK(box == Catch::Approx(1.0f));
    CHECK(lantern > 0.2f);
    CHECK(lantern < kLampEnclosedShare);
    CHECK(enclosedShare(p, idx, [](size_t) { return false; }, at) == 0.0f);
    PointLight l;
    l.attenuationEnd = 10.0f;
    l.source = Source::Lamp;
    l.fixtureFacesOnly = true;
    CHECK(toGpu(l).storey.y == -1.0f);
    l.fixtureFacesOnly = false;
    l.flameRise = 0.4f;
    CHECK(toGpu(l).storey.y == Catch::Approx(0.4f));
    // In a building the storey takes x and y: z says it, 2 for faces only.
    l.hasStorey = true;
    l.storeyFloor = -45.0f;
    l.storeyCeiling = -36.0f;
    CHECK(toGpu(l).storey.z == 1.0f);
    CHECK(toGpu(l).storey.y == Catch::Approx(-36.0f));
    l.fixtureFacesOnly = true;
    CHECK(toGpu(l).storey.z == 2.0f);
}
