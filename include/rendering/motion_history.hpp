#pragma once

// The arithmetic of the motion vectors a temporal upscaler reads
// (MotionVectorPass): the sub-pixel jitter, the matrices the vectors are made
// with, and when the upscaler's history has to start over. Header-only, so the
// tests check the same code the renderer runs.

#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>

namespace wowee {
namespace rendering {
namespace motion_history {

// ---------------------------------------------------------------------------
// Jitter
//
// The upscalers (FSR 3.1, XeSS) take the jitter as a pixel offset (jx, jy) in
// [-0.5, 0.5): the picture's content shifted by jx pixels to the right and jy
// pixels down. Camera::setJitter(a, b) adds a and b to the projection's
// [2][0] and [2][1]; with the camera's right-handed view (w = -z) that moves
// the content by -a and -b in normalised device coordinates, and Vulkan's
// device y runs down the framebuffer as the pixels do. So the projection
// offset for (jx, jy) is (-2 jx / width, -2 jy / height).

/// How many jitter positions one cycle has: 8 x the square of the upscale
/// factor, rounded up. FSR 3.1 is given AMD's own count, which rounds down
/// (Fsr3Upscaler::jitterPhaseCount).
inline uint32_t jitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth) {
    if (renderWidth == 0) return 1;
    const double ratio = static_cast<double>(displayWidth) / static_cast<double>(renderWidth);
    const double n = std::ceil(8.0 * ratio * ratio);
    return n < 1.0 ? 1u : static_cast<uint32_t>(n);
}

/// The radical inverse of index in base: the Halton sequence's value. The
/// volumetric fog's jitter uses it too.
inline float halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
        index /= base;
    }
    return r;
}

/// The jitter of a frame in pixels, Halton (2, 3) from index 1, centred on 0.
inline glm::vec2 jitterPixels(uint64_t frame, uint32_t phaseCount) {
    const uint32_t i = static_cast<uint32_t>(frame % (phaseCount == 0 ? 1u : phaseCount)) + 1u;
    return {halton(i, 2) - 0.5f, halton(i, 3) - 0.5f};
}

/// What Camera::setJitter takes for a pixel jitter at this render size.
inline glm::vec2 jitterProjectionOffset(glm::vec2 pixels, uint32_t width, uint32_t height) {
    return {-2.0f * pixels.x / static_cast<float>(width == 0 ? 1u : width),
            -2.0f * pixels.y / static_cast<float>(height == 0 ? 1u : height)};
}

// ---------------------------------------------------------------------------
// Matrices
//
// A world position out where some cities are (|x| near 17000) holds a float
// to about a hundredth of a yard, too coarse to take one frame's motion of a
// slow unit from. So nothing the shaders get has the world's origin in it:
// the camera's matrices are taken in double and moved to the camera's own
// position, the objects' to the same point, and the depth buffer goes to the
// previous frame in one matrix that never names a world position at all.

struct MotionMatrices {
    /// (ndc x, ndc y, depth, 1) of this frame's jittered picture to the
    /// previous frame's unjittered clip space, and to this frame's.
    glm::mat4 depthToPrevClip{1.0f};
    glm::mat4 depthToCurrClip{1.0f};
    /// Camera-relative (world minus camera position) to clip space: this
    /// frame's jittered, this frame's unjittered, the previous frame's
    /// unjittered.
    glm::mat4 jitteredViewProj{1.0f};
    glm::mat4 currViewProj{1.0f};
    glm::mat4 prevViewProj{1.0f};
};

inline glm::dmat4 translationOf(const glm::dvec3& t) {
    glm::dmat4 m(1.0);
    m[3] = glm::dvec4(t, 1.0);
    return m;
}

/// The matrices for one frame. prevUnjitteredViewProj is the previous frame's
/// unjittered projection x view; with no previous frame pass this frame's, and
/// every vector is the jitter's alone - none.
inline MotionMatrices buildMotionMatrices(const glm::dmat4& jitteredViewProj, const glm::dmat4& unjitteredViewProj,
                                          const glm::dmat4& prevUnjitteredViewProj, const glm::dvec3& cameraPos) {
    MotionMatrices m;
    const glm::dmat4 toWorld = glm::inverse(jitteredViewProj);
    m.depthToPrevClip = glm::mat4(prevUnjitteredViewProj * toWorld);
    m.depthToCurrClip = glm::mat4(unjitteredViewProj * toWorld);
    const glm::dmat4 fromCamera = translationOf(cameraPos);
    m.jitteredViewProj = glm::mat4(jitteredViewProj * fromCamera);
    m.currViewProj = glm::mat4(unjitteredViewProj * fromCamera);
    m.prevViewProj = glm::mat4(prevUnjitteredViewProj * fromCamera);
    return m;
}

/// An object's model matrix moved to the camera's position (see above).
inline glm::mat4 cameraRelative(const glm::mat4& model, const glm::dvec3& cameraPos) {
    return glm::mat4(translationOf(-cameraPos) * glm::dmat4(model));
}

/// The motion vector the shaders write: from this frame's position to the
/// previous frame's, in UV (the picture's width and height are 1), y down.
inline glm::vec2 motionOf(const glm::vec4& currClip, const glm::vec4& prevClip) {
    return 0.5f * (glm::vec2(prevClip) / prevClip.w - glm::vec2(currClip) / currClip.w);
}

// ---------------------------------------------------------------------------
// History
//
// The upscaler's history is the previous frames' picture moved along the
// vectors; where they cannot say where a pixel was, it has to start over or
// it smears the old picture over the new one.

/// Farther than this between two frames is a teleport, not a step: the same
/// 15 yards the volumetric light's history is cut at.
inline constexpr float kCutDistance = 15.0f;
/// A turn of more than 60 degrees between two frames is a camera cut.
inline constexpr float kCutCosine = 0.5f;

struct HistoryFrame {
    uint64_t frame = 0;  ///< counts every frame, drawn through the upscaler or not
    glm::vec3 cameraPos{0.0f};
    glm::vec3 forward{0.0f, 1.0f, 0.0f};
    uint32_t width = 0;
    uint32_t height = 0;
};

/// Whether this frame starts the history over: nothing before it, the frame
/// before it not drawn through the upscaler (a loading screen, the method or
/// the render size changed), a jump past kCutDistance, a turn past
/// kCutCosine, or a reset asked for outright.
inline bool historyCut(bool havePrevious, const HistoryFrame& previous, const HistoryFrame& now, bool requested) {
    if (requested || !havePrevious) return true;
    if (now.frame != previous.frame + 1) return true;
    if (now.width != previous.width || now.height != previous.height) return true;
    const glm::vec3 moved = now.cameraPos - previous.cameraPos;
    if (glm::dot(moved, moved) > kCutDistance * kCutDistance) return true;
    const float lp = glm::length(previous.forward);
    const float ln = glm::length(now.forward);
    if (lp <= 0.0f || ln <= 0.0f) return true;
    return glm::dot(previous.forward, now.forward) / (lp * ln) < kCutCosine;
}

}  // namespace motion_history
}  // namespace rendering
}  // namespace wowee
