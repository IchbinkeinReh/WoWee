#pragma once

/// Where a ray first meets a skinned model's triangles, on the CPU: what the
/// 3.3.5a client asks of every model under the pointer before anything else. Of
/// two units standing in one another the one whose body is in front at the
/// pointer is the one pointed at; a bounding sphere ranked by its centre always
/// gave the same one wherever the pointer was on them.
///
/// Pure: tests/test_ray_mesh.cpp checks it.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

namespace wowee::rendering::ray_mesh {

/// Möller-Trumbore, both faces: the distance along `dir` - in its own units,
/// so an unnormalised direction keeps the caller's parameter - at which the
/// ray meets triangle (a, b, c), if it does in front of the origin.
inline std::optional<float> rayTriangle(const glm::vec3& origin, const glm::vec3& dir, const glm::vec3& a,
                                        const glm::vec3& b, const glm::vec3& c) {
    const glm::vec3 e1 = b - a;
    const glm::vec3 e2 = c - a;
    const glm::vec3 p = glm::cross(dir, e2);
    const float det = glm::dot(e1, p);
    if (std::abs(det) < 1e-12f) return std::nullopt;
    const float inv = 1.0f / det;
    const glm::vec3 s = origin - a;
    const float u = glm::dot(s, p) * inv;
    if (u < 0.0f || u > 1.0f) return std::nullopt;
    const glm::vec3 q = glm::cross(s, e1);
    const float v = glm::dot(dir, q) * inv;
    if (v < 0.0f || u + v > 1.0f) return std::nullopt;
    const float t = glm::dot(e2, q) * inv;
    if (t < 0.0f) return std::nullopt;
    return t;
}

/// A vertex as the vertex shader skins it (character.vert): the bones'
/// matrices weighted by bytes out of 255, an index past the bones taken as
/// the last one. Any type with `position`, `boneIndices[4]` and
/// `boneWeights[4]` (pipeline::M2Vertex).
struct SkinnedVertex {
    glm::vec3 position{0.0f};
    uint8_t boneWeights[4] = {0, 0, 0, 0};
    uint8_t boneIndices[4] = {0, 0, 0, 0};
};

template <class Vertex>
glm::vec3 skin(const Vertex& v, const std::vector<glm::mat4>& bones) {
    if (bones.empty()) return v.position;
    glm::mat4 m(0.0f);
    float total = 0.0f;
    for (int k = 0; k < 4; ++k) {
        if (v.boneWeights[k] == 0) continue;
        const float w = static_cast<float>(v.boneWeights[k]) / 255.0f;
        m += bones[std::min<size_t>(v.boneIndices[k], bones.size() - 1)] * w;
        total += w;
    }
    if (total <= 0.0f) return v.position;
    return glm::vec3(m * glm::vec4(v.position, 1.0f));
}

/// The nearest hit of a world ray on the triangles of `indices` within
/// `ranges` (first index, count), the model posed by `bones` and placed by
/// `model`. The ray is taken into the model's space rather than every vertex
/// into the world's, so the distance is the world ray's own. None past
/// `maxT`, or where it meets nothing.
template <class Vertex>
std::optional<float> rayHitSkinned(const std::vector<Vertex>& vertices,
                                          const std::vector<uint16_t>& indices,
                                          const std::vector<std::pair<uint32_t, uint32_t>>& ranges,
                                          const std::vector<glm::mat4>& bones, const glm::mat4& model,
                                          const glm::vec3& origin, const glm::vec3& dir, float maxT) {
    const glm::mat4 toModel = glm::inverse(model);
    const glm::vec3 o = glm::vec3(toModel * glm::vec4(origin, 1.0f));
    const glm::vec3 d = glm::vec3(toModel * glm::vec4(dir, 0.0f));
    // Each vertex skinned once, as a range first needs it.
    std::vector<glm::vec3> posed(vertices.size());
    std::vector<uint8_t> done(vertices.size(), 0);
    auto at = [&](uint16_t i) -> const glm::vec3& {
        if (!done[i]) {
            posed[i] = skin(vertices[i], bones);
            done[i] = 1;
        }
        return posed[i];
    };
    std::optional<float> best;
    float limit = maxT;
    for (const auto& [first, count] : ranges) {
        const size_t end = std::min<size_t>(size_t(first) + count, indices.size());
        for (size_t i = first; i + 2 < end; i += 3) {
            const uint16_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
            if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size()) continue;
            const auto t = rayTriangle(o, d, at(a), at(b), at(c));
            if (t && *t <= limit) {
                limit = *t;
                best = *t;
            }
        }
    }
    return best;
}

/// A run of a mesh's triangles, and where its vertices can be once posed:
/// skin() puts a vertex at the sum, over its weighted bones, of the weight
/// times where that bone moves it, so it lies within the weighted sum of the
/// boxes its bones move their vertices' unposed box to. A ray missing that
/// misses every triangle of the run, which is then not posed nor met at all:
/// the nearest hit is the one of the runs it does reach.
struct TriangleRun {
    struct BoneBox {
        uint8_t bone = 0;  ///< as the vertices name it; clamped as skin() does
        glm::vec3 lo{0.0f}, hi{0.0f};
    };
    uint32_t first = 0, count = 0;  ///< indices
    std::vector<BoneBox> boneBoxes;
    float weightMin = 1.0f, weightMax = 1.0f;  ///< a weighted vertex's summed weight
    bool unweighted = false;                   ///< a vertex skin() leaves where it is
    glm::vec3 rawLo{0.0f}, rawHi{0.0f};        ///< every vertex unposed
};

/// Triangles per run: the fountain of Dalaran's 21,693 in 340 runs.
inline constexpr uint32_t kTrianglesPerRun = 64;

template <class Vertex>
std::vector<TriangleRun> triangleRuns(const std::vector<Vertex>& vertices, const std::vector<uint16_t>& indices) {
    std::vector<TriangleRun> runs;
    const uint32_t step = kTrianglesPerRun * 3;
    for (uint32_t first = 0; first < indices.size(); first += step) {
        TriangleRun run;
        run.first = first;
        run.count = std::min<uint32_t>(step, static_cast<uint32_t>(indices.size()) - first);
        bool anyRaw = false, anyWeighted = false;
        for (uint32_t i = first; i < first + run.count; ++i) {
            if (indices[i] >= vertices.size()) continue;
            const Vertex& v = vertices[indices[i]];
            const glm::vec3 p = v.position;
            run.rawLo = anyRaw ? glm::min(run.rawLo, p) : p;
            run.rawHi = anyRaw ? glm::max(run.rawHi, p) : p;
            anyRaw = true;
            float total = 0.0f;
            for (int k = 0; k < 4; ++k) {
                if (v.boneWeights[k] == 0) continue;
                total += static_cast<float>(v.boneWeights[k]) / 255.0f;
                auto box = std::find_if(run.boneBoxes.begin(), run.boneBoxes.end(),
                                        [&](const TriangleRun::BoneBox& b) { return b.bone == v.boneIndices[k]; });
                if (box == run.boneBoxes.end()) {
                    run.boneBoxes.push_back({v.boneIndices[k], p, p});
                } else {
                    box->lo = glm::min(box->lo, p);
                    box->hi = glm::max(box->hi, p);
                }
            }
            if (total <= 0.0f) {
                run.unweighted = true;
            } else {
                run.weightMin = anyWeighted ? std::min(run.weightMin, total) : total;
                run.weightMax = anyWeighted ? std::max(run.weightMax, total) : total;
                anyWeighted = true;
            }
        }
        runs.push_back(std::move(run));
    }
    return runs;
}

/// Whether the ray `o + t d`, 0 <= t <= maxT, can reach the run's box, posed
/// by `bones`. Never no where a triangle of the run is met: the box is the
/// bound above, widened for rounding.
inline bool runReachable(const TriangleRun& run, const std::vector<glm::mat4>& bones, const glm::vec3& o,
                         const glm::vec3& d, float maxT) {
    glm::vec3 lo, hi;
    if (bones.empty()) {
        lo = run.rawLo;
        hi = run.rawHi;
    } else {
        bool any = false;
        glm::vec3 L(0.0f), H(0.0f);
        for (const auto& box : run.boneBoxes) {
            const glm::mat4& m = bones[std::min<size_t>(box.bone, bones.size() - 1)];
            const glm::vec3 c = (box.lo + box.hi) * 0.5f;
            const glm::vec3 e = (box.hi - box.lo) * 0.5f;
            const glm::vec3 mc = glm::vec3(m * glm::vec4(c, 1.0f));
            glm::vec3 me;
            for (int a = 0; a < 3; ++a)
                me[a] = std::abs(m[0][a]) * e.x + std::abs(m[1][a]) * e.y + std::abs(m[2][a]) * e.z;
            L = any ? glm::min(L, mc - me) : mc - me;
            H = any ? glm::max(H, mc + me) : mc + me;
            any = true;
        }
        if (any) {
            lo = glm::min(L * run.weightMin, L * run.weightMax);
            hi = glm::max(H * run.weightMin, H * run.weightMax);
            if (run.unweighted) {
                lo = glm::min(lo, run.rawLo);
                hi = glm::max(hi, run.rawHi);
            }
        } else {
            lo = run.rawLo;
            hi = run.rawHi;
        }
    }
    const float size = std::max({std::abs(lo.x), std::abs(lo.y), std::abs(lo.z), std::abs(hi.x), std::abs(hi.y),
                                 std::abs(hi.z), 1.0f});
    const glm::vec3 pad(1e-3f * size);
    lo -= pad;
    hi += pad;
    float t0 = 0.0f, t1 = maxT;
    for (int a = 0; a < 3; ++a) {
        if (std::abs(d[a]) < 1e-20f) {
            if (o[a] < lo[a] || o[a] > hi[a]) return false;
            continue;
        }
        float ta = (lo[a] - o[a]) / d[a];
        float tb = (hi[a] - o[a]) / d[a];
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
    }
    const float slack = 1e-4f * std::max(1.0f, std::abs(t1));
    return t0 <= t1 + slack;
}

/// rayHitSkinned over a mesh's runs, asking only the triangles of the runs
/// the ray reaches: the same nearest hit, as the skipped ones are met by no ray.
template <class Vertex>
std::optional<float> rayHitSkinnedRuns(const std::vector<Vertex>& vertices, const std::vector<uint16_t>& indices,
                                       const std::vector<TriangleRun>& runs, const std::vector<glm::mat4>& bones,
                                       const glm::mat4& model, const glm::vec3& origin, const glm::vec3& dir,
                                       float maxT) {
    const glm::mat4 toModel = glm::inverse(model);
    const glm::vec3 o = glm::vec3(toModel * glm::vec4(origin, 1.0f));
    const glm::vec3 d = glm::vec3(toModel * glm::vec4(dir, 0.0f));
    std::optional<float> best;
    float limit = maxT;
    for (const auto& run : runs) {
        if (!runReachable(run, bones, o, d, maxT)) continue;
        const size_t end = std::min<size_t>(size_t(run.first) + run.count, indices.size());
        for (size_t i = run.first; i + 2 < end; i += 3) {
            const uint16_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
            if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size()) continue;
            const auto t = rayTriangle(o, d, skin(vertices[a], bones), skin(vertices[b], bones),
                                       skin(vertices[c], bones));
            if (t && *t <= limit) {
                limit = *t;
                best = *t;
            }
        }
    }
    return best;
}

/// Of the units a ray's spheres met, the one it meets first on their
/// triangles: `hits` as (precise distance or none, index). The index of the
/// nearest precise hit, or none when the ray met no triangle of any - which
/// the caller answers by the spheres, as before.
inline std::optional<size_t> nearestPrecise(const std::vector<std::optional<float>>& hits) {
    std::optional<size_t> best;
    for (size_t i = 0; i < hits.size(); ++i) {
        if (!hits[i]) continue;
        if (!best || *hits[i] < *hits[*best]) best = i;
    }
    return best;
}

}  // namespace wowee::rendering::ray_mesh
