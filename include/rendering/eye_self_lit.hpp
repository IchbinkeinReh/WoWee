#pragma once

/// Lava and slime seen from outside, in the eye's adaptation.
///
/// Such a liquid shines by itself; measured with the rest of the picture,
/// a lava lake took the eye down and the lava with it - Blackrock
/// Mountain's 250 to 209. So the points of the measured grid that see a
/// liquid of that kind are left out of the measurement, and the more of
/// the view it fills, the more the exposure is held up to one: a floor over
/// the whole frame, never a mask over the liquid's pixels, so nothing drawn
/// over it - a particle, a name, a see-through surface - shows an edge.
///
/// A point sees the liquid when what the depth holds there - the surface
/// actually drawn - lies on one of its loaded surfaces. Lava behind a wall
/// or on another storey is not where the depth is and changes nothing; with
/// no such surface loaded nothing is asked at all.
///
/// Pure: tests/test_eye_adaptation.cpp.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include "rendering/eye_adaptation.hpp"

namespace wowee::rendering::eye_self_lit {

/// One liquid surface that shines by itself, as the grid it is drawn on:
/// its corner, its two cell steps on the ground and how many cells each
/// way, and the heights it spans. Per cell, row by row, where given: the
/// heights of its four corners (low, high), the cell not drawn where low is
/// over high - a WMO's liquid grid spans its whole group and is drawn only
/// on some tiles, the rest is floor at about the liquid's height.
struct Patch {
    glm::vec2 origin{0.0f};
    glm::vec2 stepX{1.0f, 0.0f};
    glm::vec2 stepY{0.0f, 1.0f};
    float cellsX = 0.0f;
    float cellsY = 0.0f;
    float zLow = 0.0f;
    float zHigh = 0.0f;
    std::vector<glm::vec2> cellZ;
};

/// How far over or under its surface a point still counts as on it: the
/// depth's own error at a few hundred yards, a wave, the surface's slope
/// within a cell.
inline constexpr float kHeightTolerance = 0.35f;

/// Whether `p` lies on the patch.
inline bool onPatch(const Patch& patch, const glm::vec3& p) {
    if (p.z < patch.zLow - kHeightTolerance || p.z > patch.zHigh + kHeightTolerance) return false;
    const float det = patch.stepX.x * patch.stepY.y - patch.stepX.y * patch.stepY.x;
    if (std::abs(det) < 1e-6f) return false;
    const glm::vec2 d = glm::vec2(p) - patch.origin;
    const float a = (d.x * patch.stepY.y - d.y * patch.stepY.x) / det;
    const float b = (patch.stepX.x * d.y - patch.stepX.y * d.x) / det;
    if (!(a >= 0.0f && a <= patch.cellsX && b >= 0.0f && b <= patch.cellsY)) return false;
    const int w = int(patch.cellsX), h = int(patch.cellsY);
    if (patch.cellZ.size() != size_t(w) * size_t(h) || w == 0 || h == 0) return true;
    const glm::vec2 z = patch.cellZ[size_t(std::min(int(b), h - 1)) * w + size_t(std::min(int(a), w - 1))];
    return z.x <= z.y && p.z >= z.x - kHeightTolerance && p.z <= z.y + kHeightTolerance;
}

/// The patch's box on the ground.
inline void groundBox(const Patch& p, glm::vec2& lo, glm::vec2& hi) {
    const glm::vec2 alongX = p.stepX * p.cellsX, alongY = p.stepY * p.cellsY;
    lo = glm::min(glm::min(p.origin, p.origin + alongX), glm::min(p.origin + alongY, p.origin + alongX + alongY));
    hi = glm::max(glm::max(p.origin, p.origin + alongX), glm::max(p.origin + alongY, p.origin + alongX + alongY));
}

/// The patches by where they lie on the ground: a grid of square cells,
/// each holding the patches whose box reaches into it, so a point asks the
/// few under it rather than every one loaded (a lava field is a hundred
/// map chunks). Built when the patches are gathered, not per frame.
struct Index {
    std::vector<Patch> patches;
    glm::vec2 low{0.0f};
    float cell = 1.0f;
    int cellsX = 0, cellsY = 0;
    std::vector<std::vector<uint32_t>> cells;

    /// A map chunk's width: a terrain surface lies in one cell, at most four.
    static constexpr float kCell = 33.3333f;
    /// Past this many cells a side the cells grow, so the grid stays small.
    static constexpr int kMaxCellsPerSide = 128;

    [[nodiscard]] bool empty() const { return patches.empty(); }

    void build(std::vector<Patch> all) {
        patches = std::move(all);
        cells.clear();
        cellsX = cellsY = 0;
        if (patches.empty()) return;
        std::vector<glm::vec4> boxes;  // lo.x, lo.y, hi.x, hi.y
        boxes.reserve(patches.size());
        glm::vec2 lo(1e30f), hi(-1e30f);
        for (const Patch& p : patches) {
            glm::vec2 a, b;
            groundBox(p, a, b);
            boxes.emplace_back(a.x, a.y, b.x, b.y);
            lo = glm::min(lo, a);
            hi = glm::max(hi, b);
        }
        low = lo;
        const glm::vec2 span = glm::max(hi - lo, glm::vec2(1e-3f));
        cell = std::max(kCell, std::max(span.x, span.y) / float(kMaxCellsPerSide));
        cellsX = std::max(1, int(std::ceil(span.x / cell)));
        cellsY = std::max(1, int(std::ceil(span.y / cell)));
        cells.assign(size_t(cellsX) * cellsY, {});
        for (uint32_t i = 0; i < boxes.size(); ++i) {
            const int x0 = std::clamp(int((boxes[i].x - low.x) / cell), 0, cellsX - 1);
            const int y0 = std::clamp(int((boxes[i].y - low.y) / cell), 0, cellsY - 1);
            const int x1 = std::clamp(int((boxes[i].z - low.x) / cell), 0, cellsX - 1);
            const int y1 = std::clamp(int((boxes[i].w - low.y) / cell), 0, cellsY - 1);
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) cells[size_t(y) * cellsX + x].push_back(i);
        }
    }

    /// Whether `p` lies on any of them.
    [[nodiscard]] bool covers(const glm::vec3& p) const {
        if (cellsX == 0) return false;
        const float fx = (p.x - low.x) / cell, fy = (p.y - low.y) / cell;
        if (fx < 0.0f || fy < 0.0f || fx >= float(cellsX) || fy >= float(cellsY)) return false;
        for (uint32_t i : cells[size_t(int(fy)) * cellsX + size_t(int(fx))]) {
            if (onPatch(patches[i], p)) return true;
        }
        return false;
    }
};

/// The measured part of the screen, as fractions of it: left, top, right,
/// bottom (EyeAdaptationPass's region).
struct Region {
    float left = 0.0f, top = 0.0f, right = 1.0f, bottom = 1.0f;
};

/// Which points of the measured grid - `width` x `height`, row by row, each
/// at its cell's middle - see such a liquid, from the scene's depth there
/// (reversed: 0 is the sky) and the inverse of the view and projection that
/// frame was drawn with (Vulkan's: y down, depth 0..1). Writes one byte a
/// point into `seen` and answers the share of them.
inline float classify(const Index& index, const float* depth, uint32_t width, uint32_t height,
                      const Region& region, const glm::mat4& inverseViewProjection, std::vector<uint8_t>& seen) {
    seen.assign(size_t(width) * height, 0);
    if (index.empty() || !depth || width == 0 || height == 0) return 0.0f;
    size_t count = 0;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = size_t(y) * width + x;
            const float d = depth[i];
            if (!(d > 0.0f)) continue;  // the sky
            const float u = region.left + (region.right - region.left) * ((float(x) + 0.5f) / float(width));
            const float v = region.top + (region.bottom - region.top) * ((float(y) + 0.5f) / float(height));
            const glm::vec4 h = inverseViewProjection * glm::vec4(2.0f * u - 1.0f, 2.0f * v - 1.0f, d, 1.0f);
            if (std::abs(h.w) < 1e-12f) continue;
            if (index.covers(glm::vec3(h) / h.w)) {
                seen[i] = 1;
                ++count;
            }
        }
    }
    return static_cast<float>(count) / static_cast<float>(size_t(width) * height);
}

/// From this share of the measured view on, the floor is whole.
inline constexpr float kFullShare = 0.25f;

/// The share the floor follows, eased at the eye's own pace: up as the eye
/// opens into the dark, down as it closes into the light (eye_adaptation's
/// toDarkerSeconds and toBrighterSeconds), so turning toward lava or away
/// from it never steps.
inline float easeShare(float eased, float share, float dt, const eye_adaptation::Params& p) {
    if (!(dt > 0.0f)) return eased;
    const float tau = share > eased ? p.toDarkerSeconds : p.toBrighterSeconds;
    const float k = 1.0f - std::exp(-dt / std::max(tau, 1e-3f));
    return eased + (share - eased) * k;
}

/// The exposure held up toward one by the share of the view such a liquid
/// fills: none, as it was; from kFullShare on, at least one. Smooth between,
/// no threshold. An exposure over one (a dark view) is left as it is.
inline float withFloor(float exposure, float easedShare) {
    if (exposure >= 1.0f || !(easedShare > 0.0f)) return exposure;
    const float t = std::clamp(easedShare / kFullShare, 0.0f, 1.0f);
    const float s = t * t * (3.0f - 2.0f * t);
    return exposure + (1.0f - exposure) * s;
}

}  // namespace wowee::rendering::eye_self_lit

namespace wowee::rendering::eye_self_lit {
/// classify over the patches as they come, indexed on the spot (tests).
inline float classify(const std::vector<Patch>& patches, const float* depth, uint32_t width, uint32_t height,
                      const Region& region, const glm::mat4& inverseViewProjection, std::vector<uint8_t>& seen) {
    Index index;
    index.build(patches);
    return classify(index, depth, width, height, region, inverseViewProjection, seen);
}
}  // namespace wowee::rendering::eye_self_lit
