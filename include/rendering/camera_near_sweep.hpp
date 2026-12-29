#pragma once

/// Where the camera's collision lets it be, as the client sweeps it.
///
/// The line from the pivot to the camera is cut where it first meets the world.
/// Then the near clip's rectangle of the camera standing there - at its own
/// size and at 1.75 times it, about its centre - is swept as a whole box from
/// the camera to the pivot, every triangle in it clipped to it, and the camera
/// comes in until its near rectangle lies past the triangle reaching nearest
/// the pivot. Whatever shortened the distance, the camera is drawn in a further
/// ninth of a yard. So the near plane never reaches into anything: eight rays
/// from the rectangle's corners and sides, starting a fifth of a yard clear,
/// let a slab edge between them into the near plane and the world outside the
/// building showed (T529).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

#include <glm/glm.hpp>

namespace wowee::rendering::camera_sweep {

/// The ninth of a yard the client takes off a distance the sweep shortened.
inline constexpr float kPullback = 1.0f / 9.0f;
/// The larger of the two rectangles the client sweeps, over the near clip's.
inline constexpr float kNearRectScale = 1.75f;

/// The world's share of the camera's field of view.
inline constexpr float kWorldFovShare = 0.6f;

/// The vertical angle, in degrees, of the rectangle the client sweeps: not the
/// world's 0.6 of the camera's field of view but the whole of it over sqrt(1 +
/// aspect^2) - 54 degrees at 4:3, about 44 at 16:9, so on a wide window the
/// swept rectangle is smaller than the drawn near plane and still inside its
/// 1.75 times. `worldFovDegrees` is the angle the world is drawn with (WoWee's
/// setting, 54 by default), the camera's own being that over kWorldFovShare.
inline float sweptFovDegrees(float worldFovDegrees, float aspect) {
    return worldFovDegrees / kWorldFovShare / std::sqrt(1.0f + aspect * aspect);
}

/// The near clip's half-extents (right, up) for a vertical field of view in
/// degrees and a width-over-height aspect.
inline glm::vec2 nearHalfExtents(float nearClip, float fovYDegrees, float aspect) {
    const float halfH = nearClip * std::tan(glm::radians(fovYDegrees) * 0.5f);
    return {halfH * aspect, halfH};
}

/// The box the client sweeps: the near clip's rectangle of a camera standing
/// where the line left it and looking at the pivot, scaled about its centre,
/// and that rectangle moved on by the distance less the near clip
/// - so its far face lies at the pivot. The larger size is swept
/// against all but the liquids, the near clip's own against them alone (flags &
/// ~0x30000 and & 0x30000).
struct Box {
    glm::vec3 origin{0.0f};      ///< the near rectangle's centre at the camera
    glm::vec3 side{1.0f, 0, 0};  ///< the rectangle's width (view x)
    glm::vec3 up{0, 0, 1.0f};    ///< its height (view y)
    glm::vec3 along{0, 1.0f, 0}; ///< toward the pivot
    float halfW = 0.0f, halfH = 0.0f, length = 0.0f;
};

/// The box for a camera at `camera` looking at `pivot`. The client gives the
/// look-at its "up" as along x (1,0,0), or along x (0,1,0) where that is under
/// 0.001 long; the look-at takes side = along x up, up = side x along. No box
/// (length 0) where the camera is not beyond the near clip.
inline Box box(const glm::vec3& camera, const glm::vec3& pivot, float nearClip, float fovYDegrees,
               float aspect, float scale) {
    Box b;
    const glm::vec3 way = pivot - camera;
    const float d = std::sqrt(glm::dot(way, way));
    if (d - nearClip < 0.001f || d < 1e-4f) return b;
    b.along = way / d;
    glm::vec3 hint = glm::cross(b.along, glm::vec3(1.0f, 0.0f, 0.0f));
    if (glm::dot(hint, hint) < 0.001f) hint = glm::cross(b.along, glm::vec3(0.0f, 1.0f, 0.0f));
    hint = glm::normalize(hint);
    b.side = glm::normalize(glm::cross(b.along, hint));
    b.up = glm::cross(b.side, b.along);
    const glm::vec2 h = nearHalfExtents(nearClip, fovYDegrees, aspect) * scale;
    b.halfW = h.x;
    b.halfH = h.y;
    b.origin = camera + b.along * nearClip;
    b.length = d - nearClip;
    return b;
}

/// The world-space bounds of a box, for gathering its triangles.
inline void bounds(const Box& b, glm::vec3& lo, glm::vec3& hi) {
    const glm::vec3 ext = glm::abs(b.side) * b.halfW + glm::abs(b.up) * b.halfH;
    const glm::vec3 tip = b.origin + b.along * b.length;
    lo = glm::min(b.origin, tip) - ext;
    hi = glm::max(b.origin, tip) + ext;
}

/// How far toward the pivot (0 at the camera's rectangle, 1 at the pivot) a
/// triangle reaches inside the box, or a negative number where none of it is in
/// the box: the triangle, put in the box's own frame, clipped to it plane by
/// plane, and the largest of what is left along the sweep. Both sides of a face
/// count.
inline float reach(const Box& b, const glm::vec3& p0, const glm::vec3& p1, const glm::vec3& p2) {
    if (b.length <= 0.0f || b.halfW <= 0.0f || b.halfH <= 0.0f) return -1.0f;
    const auto local = [&](const glm::vec3& p) {
        const glm::vec3 r = p - b.origin;
        return glm::vec3(glm::dot(r, b.side) / b.halfW, glm::dot(r, b.up) / b.halfH, glm::dot(r, b.along) / b.length);
    };
    // Up to 3 + 6 points after six planes.
    std::array<glm::vec3, 12> poly{local(p0), local(p1), local(p2)};
    std::array<glm::vec3, 12> next{};
    size_t n = 3;
    // Quick reject: all three beyond one plane.
    for (int axis = 0; axis < 3; ++axis) {
        const float lo = axis == 2 ? 0.0f : -1.0f;
        if (poly[0][axis] < lo && poly[1][axis] < lo && poly[2][axis] < lo) return -1.0f;
        if (poly[0][axis] > 1.0f && poly[1][axis] > 1.0f && poly[2][axis] > 1.0f) return -1.0f;
    }
    for (int plane = 0; plane < 6 && n > 0; ++plane) {
        const int axis = plane >> 1;
        const bool upper = (plane & 1) != 0;
        const float limit = upper ? 1.0f : (axis == 2 ? 0.0f : -1.0f);
        // Inside where dist >= 0.
        const auto dist = [&](const glm::vec3& v) { return upper ? limit - v[axis] : v[axis] - limit; };
        size_t m = 0;
        for (size_t i = 0; i < n; ++i) {
            const glm::vec3& a = poly[i];
            const glm::vec3& c = poly[(i + 1) % n];
            const float da = dist(a), dc = dist(c);
            if (da >= 0.0f && m < next.size()) next[m++] = a;
            if ((da >= 0.0f) != (dc >= 0.0f) && m < next.size()) {
                const float t = da / (da - dc);
                next[m++] = a + (c - a) * t;
            }
        }
        poly = next;
        n = m;
    }
    if (n == 0) return -1.0f;
    float best = 0.0f;
    for (size_t i = 0; i < n; ++i) best = std::max(best, poly[i].z);
    return std::min(best, 1.0f);
}

/// The distance once the box found something `reached` of the way toward the
/// pivot: the distance less that share of distance-minus-near-clip, never under
/// 0.
inline float boxDistance(float distance, float nearClip, float reached) {
    if (reached <= 0.0f) return distance;
    return std::max(0.0f, distance - reached * (distance - nearClip));
}

/// The camera's distance once the sweep is done: the nearest of what the line
/// and the rectangle's sample points met (each at most `wanted`), less the
/// ninth of a yard when that is short of `wanted`, and never under `minimum`.
inline float sweptDistance(float wanted, float nearestHit, float minimum) {
    if (nearestHit >= wanted) return wanted;
    return std::max(minimum, nearestHit - kPullback);
}

// ---------------------------------------------------------------------------
// A wanted departure from the 3.3.5a client (user decision 2026-12-29).
//
// The sweep lets the distance fall to nothing, the eye at the pivot. A
// character pressed against a wall can have its pivot nearer the drawn face
// than the near plane: at Dalaran's stair landing by the toy shop the pivot
// is 0.11 yd from the facade and the near clip is 0.2, so the near plane
// lies beyond the facade and the far side of the wall shows. The client
// does the same there (the user saw it look a little through), but WoWee
// should not. So once the sweep has drawn the camera in that close, the eye
// is kept the near plane's reach off every face near it - moved straight
// away from the nearest point, a few times over for a corner - and nothing
// else changes: further out the sweep already keeps the near plane clear,
// and the near clip stays the 3.3.5a client's 0.2.
// ---------------------------------------------------------------------------

/// How far the drawn near plane reaches from the eye: to its corners.
inline float nearPlaneReach(float nearClip, float fovYDegrees, float aspect) {
    const glm::vec2 h = nearHalfExtents(nearClip, fovYDegrees, aspect);
    return std::sqrt(nearClip * nearClip + h.x * h.x + h.y * h.y);
}

/// What is added to that reach so the near plane does not lie on a face.
inline constexpr float kWallMargin = 0.02f;

/// The point of the triangle a, b, c nearest to p.
inline glm::vec3 closestOnTriangle(const glm::vec3& p, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    const glm::vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = glm::dot(ab, ap), d2 = glm::dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) return a;
    const glm::vec3 bp = p - b;
    const float d3 = glm::dot(ab, bp), d4 = glm::dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) return b;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) return a + ab * (d1 / (d1 - d3));
    const glm::vec3 cp = p - c;
    const float d5 = glm::dot(ab, cp), d6 = glm::dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) return c;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) return a + ac * (d2 / (d2 - d6));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const float denom = 1.0f / (va + vb + vc);
    return a + ab * (vb * denom) + ac * (vc * denom);
}

/// The box swept as the drawn view is turned: its width along the view's
/// right, level, its height along the view's up - where the 3.3.5a client's
/// look-at "up" along x (box) turns the rectangle about the line, a quarter
/// turn when it looks along x, so its narrow side lies across the view and
/// a face the drawn near plane cuts can lie outside it. `half` is the drawn
/// near plane's half-extents. No box (length 0) straight up or down, or not
/// beyond the near clip.
inline Box viewBox(const glm::vec3& camera, const glm::vec3& pivot, float nearClip, const glm::vec2& half) {
    Box b;
    const glm::vec3 way = pivot - camera;
    const float d = std::sqrt(glm::dot(way, way));
    if (d - nearClip < 0.001f || d < 1e-4f) return b;
    b.along = way / d;
    const glm::vec3 right = glm::cross(b.along, glm::vec3(0.0f, 0.0f, 1.0f));
    if (glm::dot(right, right) < 1e-6f) return b;
    b.side = glm::normalize(right);
    b.up = glm::cross(b.side, b.along);
    b.halfW = half.x;
    b.halfH = half.y;
    b.origin = camera + b.along * nearClip;
    b.length = d - nearClip;
    return b;
}

/// Whether the triangle cuts the box's first rectangle - the near plane's,
/// where the camera stands: some of it within the rectangle's four sides
/// lies on both sides of its plane.
inline bool cutsNearRect(const Box& b, const glm::vec3& p0, const glm::vec3& p1, const glm::vec3& p2) {
    if (b.length <= 0.0f || b.halfW <= 0.0f || b.halfH <= 0.0f) return false;
    const auto local = [&](const glm::vec3& p) {
        const glm::vec3 r = p - b.origin;
        return glm::vec3(glm::dot(r, b.side) / b.halfW, glm::dot(r, b.up) / b.halfH, glm::dot(r, b.along));
    };
    std::array<glm::vec3, 12> poly{local(p0), local(p1), local(p2)};
    std::array<glm::vec3, 12> next{};
    size_t n = 3;
    for (int plane = 0; plane < 4 && n > 0; ++plane) {
        const int axis = plane >> 1;
        const bool upper = (plane & 1) != 0;
        const auto dist = [&](const glm::vec3& v) { return upper ? 1.0f - v[axis] : v[axis] + 1.0f; };
        size_t m = 0;
        for (size_t i = 0; i < n; ++i) {
            const glm::vec3& a = poly[i];
            const glm::vec3& c = poly[(i + 1) % n];
            const float da = dist(a), dc = dist(c);
            if (da >= 0.0f && m < next.size()) next[m++] = a;
            if ((da >= 0.0f) != (dc >= 0.0f) && m < next.size()) next[m++] = a + (c - a) * (da / (da - dc));
        }
        poly = next;
        n = m;
    }
    if (n == 0) return false;
    float lo = poly[0].z, hi = poly[0].z;
    for (size_t i = 1; i < n; ++i) {
        lo = std::min(lo, poly[i].z);
        hi = std::max(hi, poly[i].z);
    }
    return lo <= 0.0f && hi >= 0.0f;
}

/// The camera's distance drawn in until the drawn near plane cuts none of
/// `tris` (three points each): each round, of the faces it cuts, the one
/// reaching nearest the pivot in the view's own box (viewBox), and the
/// near plane taken just past it - a few rounds for what it meets on the
/// way. Unchanged where it cuts none, so everything else stays as the
/// client's sweep left it.
inline float clearNearRect(float distance, const glm::vec3& pivot, const glm::vec3& camDir, float nearClip,
                           const glm::vec2& half, const std::vector<glm::vec3>& tris) {
    for (int round = 0; round < 4; ++round) {
        const Box b = viewBox(pivot + camDir * distance, pivot, nearClip, half);
        if (b.length <= 0.0f) break;
        float reached = -1.0f;
        for (size_t i = 0; i + 2 < tris.size(); i += 3) {
            if (!cutsNearRect(b, tris[i], tris[i + 1], tris[i + 2])) continue;
            reached = std::max(reached, reach(b, tris[i], tris[i + 1], tris[i + 2]));
        }
        if (reached < 0.0f) break;
        // Just past it: the rectangle is already the margin wider than drawn.
        distance = std::max(0.0f, distance - reached * b.length - 1e-3f);
    }
    return distance;
}

/// How much of clearOfFaces' move the eye takes at `distance` from the
/// pivot: all of it within `clearance`, none from `clearance + fade` on,
/// smoothly between - so the eye moves on continuously as the distance
/// crosses where the step begins.
inline float nearHeadShare(float distance, float clearance, float fade) {
    if (distance <= clearance) return 1.0f;
    if (fade <= 0.0f || distance >= clearance + fade) return 0.0f;
    const float t = 1.0f - (distance - clearance) / fade;
    return t * t * (3.0f - 2.0f * t);
}

/// The eye moved off the faces in `tris` (three points each) until none is
/// nearer than `clearance`: each round away from the nearest point by what
/// is missing, `away` (a unit vector, back from where it looks) when the eye
/// lies on a face. Untouched where nothing is that near.
inline glm::vec3 clearOfFaces(glm::vec3 eye, const std::vector<glm::vec3>& tris, float clearance,
                              const glm::vec3& away) {
    for (int round = 0; round < 4; ++round) {
        float nearest = clearance;
        glm::vec3 from(0.0f);
        for (size_t i = 0; i + 2 < tris.size(); i += 3) {
            const glm::vec3 q = closestOnTriangle(eye, tris[i], tris[i + 1], tris[i + 2]);
            const float d = glm::length(eye - q);
            if (d < nearest) {
                nearest = d;
                from = q;
            }
        }
        if (nearest >= clearance) break;
        const glm::vec3 dir = nearest > 1e-5f ? (eye - from) / nearest : away;
        eye += dir * (clearance - nearest);
    }
    return eye;
}

}  // namespace wowee::rendering::camera_sweep
