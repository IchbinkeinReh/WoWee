// The motion vectors' arithmetic (motion_history.hpp): the jitter's sign and
// size against what Camera::setJitter does to the picture, the matrices the
// vectors are made with, and when the upscaler's history starts over.
#include <catch_amalgamated.hpp>

#include "rendering/camera.hpp"
#include "rendering/motion_history.hpp"

#include <cmath>

using namespace wowee::rendering;
namespace mh = wowee::rendering::motion_history;

namespace {

// A point's place in the picture, in pixels from the top left, y down.
glm::vec2 pixelOf(const glm::mat4& viewProj, const glm::vec3& world, float w, float h) {
    const glm::vec4 c = viewProj * glm::vec4(world, 1.0f);
    const glm::vec2 ndc = glm::vec2(c) / c.w;
    return (ndc * 0.5f + 0.5f) * glm::vec2(w, h);
}

glm::vec3 ndcOf(const glm::mat4& viewProj, const glm::vec3& world) {
    const glm::vec4 c = viewProj * glm::vec4(world, 1.0f);
    return glm::vec3(c) / c.w;
}

Camera cameraAt(const glm::vec3& pos, float yaw, float pitch) {
    Camera cam;
    cam.setAspectRatio(16.0f / 9.0f);
    cam.setPosition(pos);
    cam.setRotation(yaw, pitch);
    return cam;
}

}  // namespace

TEST_CASE("Jitter moves the picture's content by the pixel offset the upscalers take", "[motion]") {
    const float w = 1477.0f, h = 831.0f;
    Camera cam = cameraAt({100.0f, 200.0f, 50.0f}, 30.0f, -10.0f);
    const glm::vec3 point = cam.getPosition() + 20.0f * cam.getForward() + glm::vec3(1.0f, -2.0f, 0.5f);
    const glm::vec2 before = pixelOf(cam.getViewProjectionMatrix(), point, w, h);
    for (uint64_t frame = 0; frame < 16; ++frame) {
        const glm::vec2 px = mh::jitterPixels(frame, 16);
        REQUIRE(std::abs(px.x) <= 0.5f);
        REQUIRE(std::abs(px.y) <= 0.5f);
        const glm::vec2 off = mh::jitterProjectionOffset(px, static_cast<uint32_t>(w), static_cast<uint32_t>(h));
        cam.setJitter(off.x, off.y);
        const glm::vec2 after = pixelOf(cam.getViewProjectionMatrix(), point, w, h);
        // Content shifted by (+jx, +jy): right and down.
        REQUIRE(after.x - before.x == Catch::Approx(px.x).margin(2e-3));
        REQUIRE(after.y - before.y == Catch::Approx(px.y).margin(2e-3));
        // The unjittered matrix is untouched by it.
        const glm::vec2 plain = pixelOf(cam.getUnjitteredViewProjectionMatrix(), point, w, h);
        REQUIRE(plain.x == Catch::Approx(before.x).margin(1e-3));
        REQUIRE(plain.y == Catch::Approx(before.y).margin(1e-3));
    }
    cam.clearJitter();
}

TEST_CASE("Jitter phases: 8 x the square of the upscale, Halton (2, 3) centred", "[motion]") {
    REQUIRE(mh::jitterPhaseCount(1920, 1920) == 8);
    REQUIRE(mh::jitterPhaseCount(1280, 1920) == 18);
    REQUIRE(mh::jitterPhaseCount(960, 1920) == 32);
    const glm::vec2 first = mh::jitterPixels(0, 8);
    REQUIRE(first.x == Catch::Approx(0.0f));            // halton(1, 2) = 1/2
    REQUIRE(first.y == Catch::Approx(1.0f / 3.0f - 0.5f));  // halton(1, 3) = 1/3
    REQUIRE(mh::jitterPixels(8, 8) == first);  // the cycle repeats
}

TEST_CASE("A still scene's vectors are zero under jitter; a moved camera's match the reprojection",
          "[motion]") {
    // Far from the origin, where the matrices' rounding would show.
    const glm::vec3 eye(-9461.3f, 412.8f, 95.25f);
    Camera prevCam = cameraAt(eye, 75.0f, -5.0f);
    Camera cam = cameraAt(eye + glm::vec3(0.12f, 0.05f, 0.0f), 75.6f, -5.1f);
    const glm::vec2 off = mh::jitterProjectionOffset({0.31f, -0.27f}, 1280, 720);
    cam.setJitter(off.x, off.y);
    const glm::vec3 point = eye + 35.0f * cam.getForward() + glm::vec3(0.4f, -1.3f, 2.0f);

    const glm::dmat4 jit(cam.getViewProjectionMatrix());
    const glm::dmat4 unj(cam.getUnjitteredViewProjectionMatrix());
    const glm::dmat4 prev(prevCam.getUnjitteredViewProjectionMatrix());
    const glm::dvec3 camPos(cam.getPosition());

    // What the camera's compute pass does with the depth buffer.
    const glm::vec3 jittered = ndcOf(cam.getViewProjectionMatrix(), point);
    const glm::vec4 h(jittered, 1.0f);
    {
        const mh::MotionMatrices still = mh::buildMotionMatrices(jit, unj, unj, camPos);
        const glm::vec2 mv = mh::motionOf(still.depthToCurrClip * h, still.depthToPrevClip * h);
        REQUIRE(std::abs(mv.x) < 1e-6f);
        REQUIRE(std::abs(mv.y) < 1e-6f);
    }
    const mh::MotionMatrices m = mh::buildMotionMatrices(jit, unj, prev, camPos);
    const glm::vec2 mv = mh::motionOf(m.depthToCurrClip * h, m.depthToPrevClip * h);
    const glm::vec2 currUv = glm::vec2(ndcOf(cam.getUnjitteredViewProjectionMatrix(), point)) * 0.5f + 0.5f;
    const glm::vec2 prevUv = glm::vec2(ndcOf(prevCam.getUnjitteredViewProjectionMatrix(), point)) * 0.5f + 0.5f;
    REQUIRE(mv.x == Catch::Approx(prevUv.x - currUv.x).margin(2e-5));
    REQUIRE(mv.y == Catch::Approx(prevUv.y - currUv.y).margin(2e-5));
    REQUIRE(glm::length(mv) > 1e-3f);

    // What the object passes do: camera-relative transforms give the same.
    glm::mat4 model(1.0f);
    model[3] = glm::vec4(point, 1.0f);
    const glm::mat4 rel = mh::cameraRelative(model, camPos);
    const glm::vec4 origin(0.0f, 0.0f, 0.0f, 1.0f);
    const glm::vec2 objMv = mh::motionOf(m.currViewProj * (rel * origin), m.prevViewProj * (rel * origin));
    REQUIRE(objMv.x == Catch::Approx(mv.x).margin(2e-5));
    REQUIRE(objMv.y == Catch::Approx(mv.y).margin(2e-5));
    // And the jittered one lands where the scene drew it.
    const glm::vec4 drawn = m.jitteredViewProj * (rel * origin);
    REQUIRE(drawn.x / drawn.w == Catch::Approx(jittered.x).margin(1e-5));
    REQUIRE(drawn.y / drawn.w == Catch::Approx(jittered.y).margin(1e-5));
    REQUIRE(drawn.z / drawn.w == Catch::Approx(jittered.z).epsilon(1e-4));
}

TEST_CASE("The history starts over at a teleport, a camera cut, a gap or a new size", "[motion]") {
    mh::HistoryFrame a;
    a.frame = 100;
    a.cameraPos = {10.0f, 10.0f, 10.0f};
    a.forward = {0.0f, 1.0f, 0.0f};
    a.width = 1280;
    a.height = 720;
    mh::HistoryFrame b = a;
    b.frame = 101;
    b.cameraPos += glm::vec3(0.5f, 0.0f, 0.0f);
    REQUIRE_FALSE(mh::historyCut(true, a, b, false));
    REQUIRE(mh::historyCut(false, a, b, false));  // nothing before
    REQUIRE(mh::historyCut(true, a, b, true));    // asked for: a loading screen, a switch
    mh::HistoryFrame gap = b;
    gap.frame = 102;  // a frame without the upscaler in between
    REQUIRE(mh::historyCut(true, a, gap, false));
    mh::HistoryFrame jump = b;
    jump.cameraPos = a.cameraPos + glm::vec3(0.0f, 15.5f, 0.0f);
    REQUIRE(mh::historyCut(true, a, jump, false));
    mh::HistoryFrame step = b;
    step.cameraPos = a.cameraPos + glm::vec3(0.0f, 14.5f, 0.0f);
    REQUIRE_FALSE(mh::historyCut(true, a, step, false));
    mh::HistoryFrame turn = b;
    turn.forward = {std::sin(1.1f), std::cos(1.1f), 0.0f};  // 63 degrees
    REQUIRE(mh::historyCut(true, a, turn, false));
    turn.forward = {std::sin(0.9f), std::cos(0.9f), 0.0f};  // 52 degrees
    REQUIRE_FALSE(mh::historyCut(true, a, turn, false));
    mh::HistoryFrame resized = b;
    resized.width = 1920;
    REQUIRE(mh::historyCut(true, a, resized, false));
}
