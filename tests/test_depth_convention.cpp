// The scene's reversed depth and the camera's near-plane sweep: the two halves
// of keeping the camera from seeing into a building through its wall at the
// client's 0.2 near clip without distant surfaces fighting.

#include <catch_amalgamated.hpp>

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "rendering/camera.hpp"
#include "rendering/camera_near_sweep.hpp"
#include "rendering/depth_convention.hpp"
#include "test_support.hpp"

namespace {

using namespace wowee::rendering;

float depthAt(const glm::mat4& proj, float viewDistance) {
    const glm::vec4 clip = proj * glm::vec4(0.0f, 0.0f, -viewDistance, 1.0f);
    return clip.z / clip.w;
}

// The next float after `d` in the direction away from the near plane, and the
// view distance it stands for: the smallest step in distance a 32-bit depth
// buffer can tell apart there.
float resolvableStep(const glm::mat4& proj, float viewDistance, bool reversed) {
    const float d = depthAt(proj, viewDistance);
    const float next = std::nextafter(d, reversed ? 0.0f : 1.0f);
    // Invert by bisection on the projection itself.
    float lo = viewDistance, hi = viewDistance * 2.0f;
    for (int i = 0; i < 200; ++i) {
        const float mid = 0.5f * (lo + hi);
        const float dm = depthAt(proj, mid);
        const bool past = reversed ? (dm <= next) : (dm >= next);
        if (past) hi = mid; else lo = mid;
    }
    return hi - viewDistance;
}

}  // namespace

TEST_CASE("the camera's projection puts the near plane at 1 and the far plane at 0", "[depth]") {
    Camera camera;
    const glm::mat4& proj = camera.getProjectionMatrix();
    CHECK(camera.getNearPlane() == Catch::Approx(0.2f));
    CHECK(depthAt(proj, camera.getNearPlane()) == Catch::Approx(depth::kNear).margin(1e-5));
    CHECK(depthAt(proj, camera.getFarPlane()) == Catch::Approx(depth::kFar).margin(1e-5));
    // Nearer is larger, which is what the scene's depth tests ask.
    CHECK(depthAt(proj, 10.0f) > depthAt(proj, 11.0f));
    CHECK(depth::kNearer == VK_COMPARE_OP_GREATER);
    CHECK(depth::kNearerOrEqual == VK_COMPARE_OP_GREATER_OR_EQUAL);
}

TEST_CASE("reversing a projection leaves the screen position and the view distance alone", "[depth]") {
    const glm::mat4 forward = glm::perspective(glm::radians(54.0f), 16.0f / 9.0f, 0.2f, 30000.0f);
    const glm::mat4 rev = depth::reversed(forward);
    const glm::vec4 p(3.0f, -2.0f, -57.0f, 1.0f);
    const glm::vec4 a = forward * p;
    const glm::vec4 b = rev * p;
    CHECK(b.x == Catch::Approx(a.x));
    CHECK(b.y == Catch::Approx(a.y));
    CHECK(b.w == Catch::Approx(a.w));
    CHECK(b.z / b.w == Catch::Approx(1.0f - a.z / a.w).margin(1e-6));
    // And the distance comes back out of the depth.
    CHECK(depth::viewDistance(b.z / b.w, 0.2f, 30000.0f) == Catch::Approx(57.0f).epsilon(1e-3));
}

TEST_CASE("at the client's near clip, reversed depth resolves distant surfaces finer than before", "[depth]") {
    // Before: standard depth, near 0.5. Now: reversed, near 0.2.
    glm::mat4 before = glm::perspective(glm::radians(54.0f), 16.0f / 9.0f, 0.5f, 30000.0f);
    Camera camera;
    const glm::mat4& now = camera.getUnjitteredProjectionMatrix();
    for (float distance : {50.0f, 300.0f, 1000.0f, 1583.0f}) {
        const float stepBefore = resolvableStep(before, distance, false);
        const float stepNow = resolvableStep(now, distance, true);
        INFO("distance " << distance << ": before " << stepBefore << ", now " << stepNow);
        CHECK(stepNow < stepBefore);
        // And within a thousandth of the distance everywhere.
        CHECK(stepNow < 1e-3f * distance);
    }
}

TEST_CASE("the camera sweep holds the near plane at 1.75 times its size", "[camera]") {
    const glm::vec2 h = camera_sweep::nearHalfExtents(0.2f, 54.0f, 16.0f / 9.0f);
    CHECK(h.y == Catch::Approx(0.2f * std::tan(glm::radians(27.0f))));
    CHECK(h.x == Catch::Approx(h.y * 16.0f / 9.0f));
    // Camera 5 yards south of the pivot, looking north (+y) level.
    const glm::vec3 pivot(0.0f, 0.0f, 10.0f), eye(0.0f, -5.0f, 10.0f);
    const auto b = camera_sweep::box(eye, pivot, 0.2f, 54.0f, 16.0f / 9.0f, camera_sweep::kNearRectScale);
    CHECK(b.halfW == Catch::Approx(h.x * 1.75f));
    CHECK(b.halfH == Catch::Approx(h.y * 1.75f));
    CHECK(b.length == Catch::Approx(4.8f));
    CHECK(b.origin.y == Catch::Approx(-4.8f));
    // Level: the rectangle's width lies level, its height upright.
    CHECK(std::abs(b.side.z) < 1e-5f);
    CHECK(std::abs(std::abs(b.up.z) - 1.0f) < 1e-5f);
    // The near clip's own, which the liquids are swept with.
    const auto own = camera_sweep::box(eye, pivot, 0.2f, 54.0f, 16.0f / 9.0f, 1.0f);
    CHECK(own.halfW * camera_sweep::kNearRectScale == Catch::Approx(b.halfW));
    // Not beyond the near clip: no box.
    CHECK(camera_sweep::box(pivot - glm::vec3(0, 0.1f, 0), pivot, 0.2f, 54.0f, 1.0f, 1.0f).length == 0.0f);
}

// T533 (FIXER CJ): the swept rectangle's angle is the camera's pi/2 over sqrt(1
// + aspect^2), not the world's 54 degrees - on a 16:9 window about 44, so a
// wall a third of a yard beside the head no longer holds the camera there.
TEST_CASE("the camera sweep's rectangle takes the camera's angle over the window's diagonal", "[camera]") {
    CHECK(camera_sweep::sweptFovDegrees(54.0f, 4.0f / 3.0f) == Catch::Approx(54.0f));
    const float wide = camera_sweep::sweptFovDegrees(54.0f, 16.0f / 9.0f);
    CHECK(wide == Catch::Approx(90.0f / std::sqrt(1.0f + (16.0f / 9.0f) * (16.0f / 9.0f))));
    CHECK(wide < 45.0f);
    // Still wider than the drawn near plane at 1.75 times.
    const glm::vec2 drawn = camera_sweep::nearHalfExtents(0.2f, 54.0f, 16.0f / 9.0f);
    const glm::vec2 swept = camera_sweep::nearHalfExtents(0.2f, wide, 16.0f / 9.0f) * camera_sweep::kNearRectScale;
    CHECK(swept.x > drawn.x);
    CHECK(swept.y > drawn.y);
    // A wall 0.3 yd beside the line at the pivot: in the world's box, not in the camera's.
    const glm::vec3 pivot(0.0f, 0.0f, 10.0f), eye(0.0f, -5.0f, 10.0f);
    const auto world = camera_sweep::box(eye, pivot, 0.2f, 54.0f, 16.0f / 9.0f, camera_sweep::kNearRectScale);
    const auto own = camera_sweep::box(eye, pivot, 0.2f, wide, 16.0f / 9.0f, camera_sweep::kNearRectScale);
    const glm::vec3 a(0.3f, -2.0f, 0.0f), b(0.3f, 2.0f, 0.0f), c(0.3f, 0.0f, 20.0f);
    CHECK(camera_sweep::reach(world, a, b, c) == Catch::Approx(1.0f));
    CHECK(camera_sweep::reach(own, a, b, c) < 0.0f);
}

TEST_CASE("the camera box sweep takes every triangle inside it", "[camera]") {
    const glm::vec3 pivot(0.0f, 0.0f, 10.0f), eye(0.0f, -5.0f, 10.0f);
    const auto b = camera_sweep::box(eye, pivot, 0.2f, 54.0f, 16.0f / 9.0f, camera_sweep::kNearRectScale);
    // A wall across the whole line 2 yards in front of the camera's rectangle.
    const float y = -4.8f + 2.0f;
    const float wall = camera_sweep::reach(b, {-5.0f, y, 0.0f}, {5.0f, y, 0.0f}, {0.0f, y, 20.0f});
    CHECK(wall == Catch::Approx(2.0f / 4.8f).margin(1e-4));
    // The camera comes in until its rectangle lies past it.
    CHECK(camera_sweep::boxDistance(5.0f, 0.2f, wall) == Catch::Approx(5.0f - 2.0f).margin(1e-4));
    // A slab edge poking a little into the box between the corners and the
    // side middles, near the pivot - which eight rays passed by.
    const float sx = b.halfW * 0.5f, sz = 10.0f - b.halfH * 0.8f;
    const float slab = camera_sweep::reach(b, {sx - 0.05f, -1.0f, sz - 1.0f}, {sx + 0.05f, -1.0f, sz - 1.0f},
                                           {sx, -0.5f, sz + 0.02f});
    CHECK(slab > 0.85f);
    CHECK(slab < 1.0f);
    // Beside the box: nothing.
    CHECK(camera_sweep::reach(b, {3.0f, -3.0f, 0.0f}, {4.0f, -3.0f, 0.0f}, {3.5f, -2.0f, 20.0f}) < 0.0f);
    // Behind the camera: nothing.
    CHECK(camera_sweep::reach(b, {-5.0f, -6.0f, 0.0f}, {5.0f, -6.0f, 0.0f}, {0.0f, -6.0f, 20.0f}) < 0.0f);
    // Nothing found: the distance stays.
    CHECK(camera_sweep::boxDistance(5.0f, 0.2f, -1.0f) == 5.0f);
    glm::vec3 lo, hi;
    camera_sweep::bounds(b, lo, hi);
    CHECK(lo.y == Catch::Approx(-4.8f));
    CHECK(hi.y == Catch::Approx(0.0f).margin(1e-5));
}

TEST_CASE("the sweep draws a shortened camera a ninth of a yard further in", "[camera]") {
    // Nothing in the way: as far as wanted.
    CHECK(camera_sweep::sweptDistance(8.0f, 8.0f, 0.5f) == 8.0f);
    // A wall 3 yards out.
    CHECK(camera_sweep::sweptDistance(8.0f, 3.0f, 0.5f) == Catch::Approx(3.0f - 1.0f / 9.0f));
    // Never inside the minimum.
    CHECK(camera_sweep::sweptDistance(8.0f, 0.3f, 0.5f) == 0.5f);
}

TEST_CASE("pressed to Dalaran's stair wall the box meets the drawn facade at the pivot", "[camera]") {
    // Measured at the stair landing by the toy shop (map 571), the character
    // walked against the wall: the pivot, and the facade's detail face (MOPY
    // 0x64) the camera's mask 0x82 keeps and the movement's 0x84 leaves out,
    // which stands 0.39 yd before the collision wall (0x48) the body met.
    using namespace wowee::rendering::camera_sweep;
    const glm::vec3 pivot(5801.26f, 701.36f, 644.63f);
    const glm::vec3 a(5801.31f, 701.407f, 638.457f), b(5801.33f, 701.189f, 647.084f), c(5807.16f, 701.169f, 638.47f);
    // The facade is 0.1 to 0.2 yd from the pivot.
    const glm::vec3 n = glm::normalize(glm::cross(b - a, c - a));
    CHECK(std::abs(glm::dot(pivot - a, n)) < 0.25f);
    // The camera 8 yd out on the open side, 30 degrees off the facade's
    // plane and pitched 20 degrees: the line from the pivot meets nothing.
    const float side = glm::dot(pivot - a, n) < 0.0f ? -1.0f : 1.0f;
    const glm::vec3 away = glm::normalize(glm::vec3(n.x, n.y, 0.0f)) * side;
    // Along it toward the facade's far corner (+x).
    glm::vec3 along = glm::normalize(glm::cross(glm::vec3(0, 0, 1), away));
    if (along.x < 0.0f) along = -along;
    const glm::vec3 flat = away * std::sin(glm::radians(30.0f)) + along * std::cos(glm::radians(30.0f));
    const glm::vec3 dir = glm::normalize(flat * std::cos(glm::radians(20.0f)) + glm::vec3(0, 0, std::sin(glm::radians(20.0f))));
    CHECK(glm::dot(dir, n) * glm::dot(pivot - a, n) > 0.0f);
    const float fov = sweptFovDegrees(54.0f, 1920.0f / 1032.0f);
    const Box box1 = box(pivot + dir * 8.0f, pivot, 0.2f, fov, 1920.0f / 1032.0f, kNearRectScale);
    // The rectangle at 1.75 is a quarter yard each side of the line.
    CHECK(box1.halfW == Catch::Approx(0.254f).margin(0.01f));
    CHECK(box1.halfH == Catch::Approx(0.137f).margin(0.01f));
    // It takes the facade at its pivot end, the whole way: reach 1, distance 0.
    const float r = reach(box1, a, b, c);
    CHECK(r == Catch::Approx(1.0f));
    CHECK(boxDistance(8.0f, 0.2f, r) == Catch::Approx(0.2f));
    CHECK(sweptDistance(8.0f, boxDistance(8.0f, 0.2f, r), 0.0f) < 0.1f);
}

TEST_CASE("fallen to the head, the eye keeps the near plane off the wall (wanted departure)", "[camera]") {
    // User decision 2026-12-29: the 3.3.5a client shows a little of the far side
    // at Dalaran's stair wall; WoWee should not.
    using namespace wowee::rendering::camera_sweep;
    const float aspect = 1920.0f / 1032.0f;
    const float reachOf = nearPlaneReach(0.2f, 54.0f, aspect);
    // The drawn near plane's corners: about 0.29 yd from the eye.
    CHECK(reachOf == Catch::Approx(std::sqrt(0.04f + std::pow(0.2f * std::tan(glm::radians(27.0f)), 2.0f) *
                                                         (1.0f + aspect * aspect))));
    CHECK(reachOf > 0.25f);
    CHECK(reachOf < 0.35f);
    const float clearance = reachOf + kWallMargin;

    // The facade measured at the stair landing, the eye at the pivot.
    const glm::vec3 pivot(5801.26f, 701.36f, 644.63f);
    const glm::vec3 a(5801.31f, 701.407f, 638.457f), b(5801.33f, 701.189f, 647.084f), c(5807.16f, 701.169f, 638.47f);
    const glm::vec3 n = glm::normalize(glm::cross(b - a, c - a));
    // The measured triangle ends just short of the pivot; the facade goes on
    // past it, so the wall here is that plane, four yards each way about
    // the pivot.
    const glm::vec3 u = glm::normalize(c - a), v = glm::cross(n, u);
    const glm::vec3 foot = pivot - n * glm::dot(pivot - a, n);
    const glm::vec3 q0 = foot - u * 4.0f - v * 4.0f, q1 = foot + u * 4.0f - v * 4.0f;
    const glm::vec3 q2 = foot + u * 4.0f + v * 4.0f, q3 = foot - u * 4.0f + v * 4.0f;
    const std::vector<glm::vec3> facade = {a, b, c, q0, q1, q2, q0, q2, q3};
    const float before = glm::dot(pivot - a, n);
    CHECK(std::abs(before) < clearance);
    const glm::vec3 eye = clearOfFaces(pivot, facade, clearance, glm::vec3(0, 1, 0));
    // No face of it nearer than the near plane reaches.
    for (size_t i = 0; i + 2 < facade.size(); i += 3)
        CHECK(glm::length(eye - closestOnTriangle(eye, facade[i], facade[i + 1], facade[i + 2])) >=
              reachOf + kWallMargin - 1e-3f);
    // Moved straight off the facade, on the pivot's side, the reach away.
    const float after = glm::dot(eye - a, n);
    CHECK(after * before > 0.0f);
    CHECK(std::abs(after) == Catch::Approx(clearance).margin(1e-3f));
    CHECK(glm::length(glm::cross(eye - pivot, n)) < 1e-3f);
    // So no corner of the near plane reaches the facade, whichever way it looks.
    for (int deg = 0; deg < 360; deg += 15) {
        INFO(deg);
        const float yaw = glm::radians(static_cast<float>(deg));
        const glm::vec3 fwd(std::cos(yaw), std::sin(yaw), 0.0f);
        const glm::vec3 right(std::sin(yaw), -std::cos(yaw), 0.0f), up(0, 0, 1);
        const glm::vec2 h = nearHalfExtents(0.2f, 54.0f, aspect);
        for (const float sx : {-1.0f, 1.0f}) {
            for (const float sy : {-1.0f, 1.0f}) {
                const glm::vec3 corner = eye + fwd * 0.2f + right * (sx * h.x) + up * (sy * h.y);
                CHECK(glm::dot(corner - a, n) * before > 0.0f);
            }
        }
    }

    // Nothing that near: the eye stays where the sweep left it.
    const glm::vec3 open = pivot + n * (before < 0.0f ? -1.0f : 1.0f) * 2.0f;
    CHECK(clearOfFaces(open, facade, clearance, glm::vec3(0, 1, 0)) == open);
    // In a corner, off both walls.
    const std::vector<glm::vec3> corner = {
        glm::vec3(0, 0, -5), glm::vec3(0, 10, -5), glm::vec3(0, 0, 5),      // the wall x = 0
        glm::vec3(-10, 0, -5), glm::vec3(0, 0, 5), glm::vec3(0, 0, -5)};  // the wall y = 0
    const glm::vec3 inCorner = clearOfFaces(glm::vec3(-0.1f, 0.1f, 0.0f), corner, clearance, glm::vec3(-1, 0, 0));
    CHECK(-inCorner.x >= clearance - 2e-3f);
    CHECK(inCorner.y >= clearance - 2e-3f);
    // On a face: back, the way given.
    const glm::vec3 onFace = clearOfFaces(glm::vec3(0.0f, 2.0f, 0.0f), corner, clearance, glm::vec3(-1, 0, 0));
    CHECK(onFace.x == Catch::Approx(-clearance).margin(2e-3f));

    // The controller does it only when the camera has fallen inside that
    // reach (or is zoomed into the head), with the 3.3.5a client's near clip.
    const std::string body = wowee::test::slurp("src/rendering/camera_controller.cpp");
    CHECK(body.find("if (actualDist < clearance + kFade && (wmoRenderer || m2Renderer || terrainManager))") !=
          std::string::npos);
    CHECK(body.find("camera_sweep::clearOfFaces(actualCam, nearFaces, clearance, camDir);") != std::string::npos);
    CHECK(body.find("camera_sweep::nearHeadShare(actualDist, clearance, kFade)") != std::string::npos);
    CHECK(wowee::test::slurp("include/rendering/camera.hpp").find("float nearPlane = 0.2f;") != std::string::npos);
}

TEST_CASE("looking along Dalaran's facade the drawn near plane never cuts it, and the eye moves on smoothly",
          "[camera]") {
    using namespace wowee::rendering::camera_sweep;
    const float aspect = 1920.0f / 1032.0f;
    const float nearClip = 0.2f;
    // The facade at the toy shop's stair landing, a plane eight yards each
    // way about the foot of the pivot, as in the case above.
    const glm::vec3 pivot(5802.92f, 701.425f, 645.017f);
    const glm::vec3 a(5801.31f, 701.407f, 638.457f), b(5801.33f, 701.189f, 647.084f), c(5807.16f, 701.169f, 638.47f);
    const glm::vec3 n = glm::normalize(glm::cross(b - a, c - a));
    const glm::vec3 u = glm::normalize(c - a), v = glm::cross(n, u);
    const glm::vec3 foot = pivot - n * glm::dot(pivot - a, n);
    const glm::vec3 q0 = foot - u * 8.0f - v * 8.0f, q1 = foot + u * 8.0f - v * 8.0f;
    const glm::vec3 q2 = foot + u * 8.0f + v * 8.0f, q3 = foot - u * 8.0f + v * 8.0f;
    const std::vector<glm::vec3> facade = {q0, q1, q2, q0, q2, q3};
    const float pivotSide = glm::dot(pivot - a, n);

    // As measured (CAMCOL, pitch 20, yaw 38 from the facing): the line
    // nearly along the facade, the 3.3.5a client's sweep left the eye 0.86 yd out.
    const glm::vec3 dir(-0.939127f, -0.0326116f, 0.34202f);
    const glm::vec2 drawn = nearHalfExtents(nearClip, 54.0f, aspect);
    const glm::vec2 half = drawn + glm::vec2(kWallMargin);
    // The client's box is its rectangle turned a quarter about the line
    // when it looks along x: its width stands upright, its narrow side
    // lies across the view - toward the facade.
    const Box client = box(pivot + dir * 8.0f, pivot, nearClip, sweptFovDegrees(54.0f, aspect), aspect, kNearRectScale);
    CHECK(std::abs(client.side.z) > 0.9f);
    CHECK(client.halfH < drawn.x);
    // The drawn near plane there cuts the facade.
    const Box left = viewBox(pivot + dir * 0.86f, pivot, nearClip, half);
    CHECK((cutsNearRect(left, q0, q1, q2) || cutsNearRect(left, q0, q2, q3)));
    // Drawn in until it does not.
    const float d = clearNearRect(0.86f, pivot, dir, nearClip, half, facade);
    CHECK(d < 0.86f);
    if (d > nearClip + 0.001f) {
        const Box at = viewBox(pivot + dir * d, pivot, nearClip, half);
        for (size_t i = 0; i + 2 < facade.size(); i += 3) CHECK_FALSE(cutsNearRect(at, facade[i], facade[i + 1], facade[i + 2]));
    }
    // Out in the open nothing changes.
    const glm::vec3 open = glm::normalize(glm::vec3(n.x, n.y, 0.0f) * (pivotSide < 0.0f ? -1.0f : 1.0f) +
                                          glm::vec3(0, 0, 0.36f));
    CHECK(clearNearRect(8.0f, pivot, open, nearClip, half, facade) == 8.0f);

    // Turning along the facade in quarter degrees, the whole departure -
    // the near plane's rectangle, then the near-head step faded in - moves
    // the eye on without a hop, and the drawn near plane cuts nothing.
    const float clearance = nearPlaneReach(nearClip, 54.0f, aspect) + kWallMargin;
    const float baseYaw = std::atan2(dir.y, dir.x);
    glm::vec3 last(0.0f);
    bool first = true;
    for (int k = -80; k <= 80; ++k) {
        INFO(k);
        const float yaw = baseYaw + glm::radians(0.25f * static_cast<float>(k));
        const glm::vec3 line(std::cos(yaw) * std::cos(glm::radians(20.0f)), std::sin(yaw) * std::cos(glm::radians(20.0f)),
                             std::sin(glm::radians(20.0f)));
        // Only on the pivot's side of the facade: the other way the line
        // goes into the wall, which the 3.3.5a client's line test meets.
        if (glm::dot(line, n) * pivotSide < 0.0f) continue;
        const float dist = clearNearRect(8.0f, pivot, line, nearClip, half, facade);
        glm::vec3 eye = pivot + line * dist;
        eye = glm::mix(eye, clearOfFaces(eye, facade, clearance, line), nearHeadShare(dist, clearance, 0.3f));
        if (!first) CHECK(glm::length(eye - last) < 0.15f);
        first = false;
        last = eye;
    }
    // The fade: whole within the clearance, none past it and the fade, smooth.
    CHECK(nearHeadShare(0.2f, 0.3f, 0.3f) == 1.0f);
    CHECK(nearHeadShare(0.6f, 0.3f, 0.3f) == 0.0f);
    for (int i = 0; i < 100; ++i)
        CHECK(std::abs(nearHeadShare(0.3f + 0.003f * (i + 1), 0.3f, 0.3f) - nearHeadShare(0.3f + 0.003f * i, 0.3f, 0.3f)) <
              0.03f);
}
