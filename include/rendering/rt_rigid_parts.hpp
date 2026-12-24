#pragma once

/// A skinned model as the ray tracer can afford to move it: cut into rigid
/// pieces, one per bone, each placed every frame by that bone's matrix.
///
/// Skinning the vertices and rebuilding a bottom level per character per
/// frame costs, on the CPU, a few hundred microseconds a character, and on
/// the GPU a skinning pass plus a BLAS rebuild - and the software tracer would
/// need its hierarchy refitted on the CPU besides. Cut into pieces instead,
/// the geometry never changes: a piece is built once per model, and a pose is
/// only a transform per piece, which the dynamic top level takes as it takes
/// any instance. The joints part a little where a triangle spans two bones;
/// in a shadow on the ground that does not show.
///
/// Each triangle goes with the bone that carries most of its three vertices'
/// weight. Bones that would carry only a sliver - a finger, an eyelid - hand
/// their triangles to the nearest ancestor that carries enough, so a hand is
/// one piece and a character some fifteen to thirty.
///
/// Pure: tests/test_rt_rigid_parts.cpp checks it.

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace wowee::rendering::rt_parts {

struct Part {
    uint32_t bone = 0;                  // the bone whose matrix places it
    std::vector<uint32_t> triangles;    // indices into the input triangles
};

/// `boneIndices` and `boneWeights`: four per vertex. `triangles`: three
/// vertex indices per triangle. `parents`: one per bone, -1 for a root.
/// Parts come out ordered by bone.
///
/// `overlapShare` above 0: a triangle also goes, as a copy, with every other
/// piece whose bone carries at least that share of its weight. Where a cloth
/// hangs between two bones - a robe's skirt between the thighs - each piece
/// then carries the seam with it, and as the legs part the two copies
/// overlap where one alone left a hole the ray went through (the swimmer's
/// robe seen through the water). Each triangle is in its main piece first.
inline std::vector<Part> splitByBone(std::span<const std::array<uint8_t, 4>> boneIndices,
                                     std::span<const std::array<uint8_t, 4>> boneWeights,
                                     std::span<const uint32_t> triangles,
                                     std::span<const int16_t> parents, uint32_t minTriangles,
                                     float overlapShare = 0.0f) {
    const size_t boneCount = parents.size();
    const size_t triCount = triangles.size() / 3;
    std::vector<uint32_t> triBone(triCount, 0);
    // The other bones that carry at least overlapShare of each triangle.
    std::vector<std::vector<uint32_t>> triAlso(overlapShare > 0.0f ? triCount : 0);
    std::vector<uint32_t> perBone(std::max<size_t>(boneCount, 1), 0);
    for (size_t t = 0; t < triCount; ++t) {
        // The weight each bone has across the triangle's corners; four
        // bones a vertex, so twelve at most.
        std::array<uint32_t, 12> bones{};
        std::array<uint32_t, 12> weight{};
        size_t n = 0;
        for (int c = 0; c < 3; ++c) {
            const uint32_t v = triangles[t * 3 + c];
            if (v >= boneIndices.size() || v >= boneWeights.size()) continue;
            for (int k = 0; k < 4; ++k) {
                const uint32_t b = boneIndices[v][k];
                const uint32_t w = boneWeights[v][k];
                if (w == 0 || b >= boneCount) continue;
                size_t j = 0;
                while (j < n && bones[j] != b) ++j;
                if (j == n) {
                    bones[n] = b;
                    weight[n] = 0;
                    ++n;
                }
                weight[j] += w;
            }
        }
        uint32_t best = 0, bestWeight = 0;
        for (size_t j = 0; j < n; ++j) {
            // Ties to the lower bone, which is nearer the root.
            if (weight[j] > bestWeight || (weight[j] == bestWeight && bones[j] < best)) {
                best = bones[j];
                bestWeight = weight[j];
            }
        }
        triBone[t] = best;
        if (best < perBone.size()) ++perBone[best];
        if (overlapShare > 0.0f) {
            uint32_t total = 0;
            for (size_t j = 0; j < n; ++j) total += weight[j];
            for (size_t j = 0; j < n; ++j) {
                if (bones[j] != best && total > 0 &&
                    static_cast<float>(weight[j]) >= overlapShare * static_cast<float>(total)) {
                    triAlso[t].push_back(bones[j]);
                }
            }
        }
    }

    // Small pieces up the hierarchy, judged by what each bone had to begin
    // with so the result does not depend on the order of the walk.
    std::vector<uint32_t> target(perBone.size());
    for (size_t b = 0; b < perBone.size(); ++b) {
        uint32_t cur = static_cast<uint32_t>(b);
        for (size_t guard = 0; guard < boneCount && perBone[cur] < minTriangles; ++guard) {
            const int16_t p = cur < parents.size() ? parents[cur] : int16_t(-1);
            if (p < 0 || static_cast<size_t>(p) >= boneCount) break;
            cur = static_cast<uint32_t>(p);
        }
        target[b] = cur;
    }

    std::vector<int32_t> partOf(perBone.size(), -1);
    std::vector<Part> parts;
    for (size_t b = 0; b < perBone.size(); ++b) {
        if (perBone[b] == 0) continue;
        const uint32_t to = target[b];
        if (partOf[to] < 0) {
            partOf[to] = 0;  // placeholder: numbered below, in bone order
        }
    }
    for (size_t b = 0; b < partOf.size(); ++b) {
        if (partOf[b] < 0) continue;
        partOf[b] = static_cast<int32_t>(parts.size());
        Part p;
        p.bone = static_cast<uint32_t>(b);
        parts.push_back(std::move(p));
    }
    for (size_t t = 0; t < triCount; ++t) {
        const uint32_t to = target[triBone[t]];
        parts[static_cast<size_t>(partOf[to])].triangles.push_back(static_cast<uint32_t>(t));
    }
    // The copies, after every piece's own: each piece once, and not where a
    // bone hands its triangles up to the piece that has the original.
    for (size_t t = 0; t < triAlso.size(); ++t) {
        const uint32_t own = target[triBone[t]];
        std::array<uint32_t, 12> done{};
        size_t doneCount = 0;
        for (uint32_t b : triAlso[t]) {
            if (b >= target.size()) continue;
            const uint32_t to = target[b];
            if (to == own || partOf[to] < 0) continue;
            if (std::find(done.begin(), done.begin() + doneCount, to) != done.begin() + doneCount) continue;
            done[doneCount++] = to;
            parts[static_cast<size_t>(partOf[to])].triangles.push_back(static_cast<uint32_t>(t));
        }
    }
    return parts;
}

/// Which bones never move: neither the bone nor any bone above it has a
/// transform track or turns to the camera (`moves`, one per bone). A piece
/// on such a bone stands where the model stands in every pose, so it can be
/// traced as part of the model's own mesh at every distance rather than
/// placed by its bone near the camera only. A Teldrassil tree whose wisp
/// hangs on a turning bone is an animated model; its trunk and its 260-yard
/// canopy are on the root, and left out past 60 yards they cast nothing
/// (T447). A bone whose parent is out of range counts as a root; a parent
/// chain that loops counts as moving.
inline std::vector<bool> steadyBones(std::span<const int16_t> parents, const std::vector<bool>& moves) {
    const size_t n = parents.size();
    std::vector<bool> steady(n, false);
    for (size_t b = 0; b < n; ++b) {
        bool still = true;
        bool ended = false;
        size_t cur = b;
        for (size_t steps = 0; steps <= n; ++steps) {
            if (cur < moves.size() && moves[cur]) { still = false; break; }
            const int16_t p = parents[cur];
            if (p < 0 || static_cast<size_t>(p) >= n) { ended = true; break; }
            cur = static_cast<size_t>(p);
        }
        steady[b] = still && ended;
    }
    return steady;
}

}  // namespace wowee::rendering::rt_parts
