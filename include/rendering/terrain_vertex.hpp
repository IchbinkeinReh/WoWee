#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "core/coordinates.hpp"
#include "pipeline/terrain_mesh.hpp"
#include "rendering/vertex_layout.hpp"

namespace wowee {
namespace rendering {

/// The terrain vertex as the GPU reads it: 28 bytes where the mesh's
/// pipeline::TerrainVertex is 60 (memory_round2 item 12). The mesh keeps its
/// own (the ray traced scene, the bounds); uploadChunk packs this from it.
///
/// Nothing the shader ends up with changes. The position and the normal stay
/// floats - the normal is not quantised at all. What goes is what the shader
/// can make again exactly:
///  - the texture coordinates, which the mesh makes as -position * a scale
///    (terrain_mesh.cpp), one multiply the vertex program does with the same
///    float (kTerrainTexCoordScale);
///  - the layer coordinates, the vertex's place in the 9x9 + 8x8 grid over
///    eight, from its code in that grid (terrainGridCode);
///  - MCCV, which was its bytes over 127.5 and is now the bytes.
struct TerrainGpuVertex {
    float position[3];
    float normal[3];
    /// MCCV's bytes in the order of TerrainVertex::shading and the grid code
    /// in the fourth. A vertex without MCCV (shading 1, 1, 1) has
    /// kTerrainNoShading there and its grid code in the first.
    uint8_t shade[4];
};
static_assert(sizeof(TerrainGpuVertex) == 28, "the terrain's GPU vertex is 28 bytes");

/// The fourth shade byte of a vertex without MCCV; a grid code is at most 144.
inline constexpr uint8_t kTerrainNoShading = 255;
/// Vertices in a chunk's grid: 9 x 9 outer and 8 x 8 inner, 17 to a row.
inline constexpr uint32_t kTerrainGridVertices = 145;

/// The mesh's texture coordinate scale, as terrain_mesh.cpp spells it: the
/// repeats a chunk over the chunk's size (TerrainMeshGenerator::CHUNK_SIZE).
inline constexpr float kTerrainTexCoordScale =
    pipeline::kTerrainTextureRepeatsPerChunk / (core::coords::TILE_SIZE / 16.0f);
/// Its bits, which terrain.vert.glsl writes as uintBitsToFloat of them so that
/// no compiler rounds a decimal differently (test_vertex_layouts holds both).
inline constexpr uint32_t kTerrainTexCoordScaleBits = 0x3e75c290u;

/// A vertex's code in the chunk's grid, row * 17 + column, from its layer
/// coordinates - the inverse of what terrain_mesh.cpp makes of the column
/// and row (columns 9 to 16 shifted half a step on both axes, all over 8).
/// kTerrainGridVertices for coordinates off the grid.
inline uint32_t terrainGridCode(const float layerUV[2]) {
    const float offX = layerUV[0] * 8.0f;
    const float offY = layerUV[1] * 8.0f;
    const bool inner = offY != std::floor(offY);
    const float col = inner ? offX + 8.5f : offX;
    const float row = inner ? offY - 0.5f : offY;
    if (!(col >= 0.0f && col <= 16.0f && row >= 0.0f && row <= 8.0f) || col != std::floor(col) ||
        row != std::floor(row) || (inner && col <= 8.0f) || (!inner && col > 8.0f)) {
        return kTerrainGridVertices;
    }
    const uint32_t code = static_cast<uint32_t>(row) * 17u + static_cast<uint32_t>(col);
    return code < kTerrainGridVertices ? code : kTerrainGridVertices;
}

/// The layer coordinates of a grid code, as terrain.vert.glsl works them out
/// and as terrain_mesh.cpp makes them (terrainLayerUV of each offset).
inline void terrainLayerUVFromCode(uint32_t code, float out[2]) {
    const uint32_t row = code / 17u;
    const uint32_t col = code % 17u;
    float offX = static_cast<float>(col);
    float offY = static_cast<float>(row);
    if (col > 8u) {
        offX += -8.5f;
        offY += 0.5f;
    }
    out[0] = offX * 0.125f;
    out[1] = offY * 0.125f;
}

/// The GPU vertex of a mesh vertex. `indexInChunk` stands in for the grid
/// code if the layer coordinates are off the grid (never, from the mesh).
inline TerrainGpuVertex packTerrainGpuVertex(const pipeline::TerrainVertex& v, uint32_t indexInChunk) {
    TerrainGpuVertex out{};
    for (int i = 0; i < 3; ++i) {
        out.position[i] = v.position[i];
        out.normal[i] = v.normal[i];
    }
    uint32_t code = terrainGridCode(v.layerUV);
    if (code >= kTerrainGridVertices) code = indexInChunk < kTerrainGridVertices ? indexInChunk : 0u;
    if (v.shading[0] == 1.0f && v.shading[1] == 1.0f && v.shading[2] == 1.0f) {
        // No byte over 127.5 is 1, so this is the neutral colour of a chunk
        // without MCCV.
        out.shade[0] = static_cast<uint8_t>(code);
        out.shade[3] = kTerrainNoShading;
    } else {
        for (int i = 0; i < 3; ++i) {
            const long b = std::lround(v.shading[i] * 127.5f);
            out.shade[i] = static_cast<uint8_t>(b < 0 ? 0 : (b > 255 ? 255 : b));
        }
        out.shade[3] = static_cast<uint8_t>(code);
    }
    return out;
}

/// What assets/shaders/terrain.vert.glsl declares, in its order.
inline constexpr std::array<VertexAttribute, 3> kTerrainVertexAttributes = {{
    {.location = 0, .componentCount = 3, .offset = static_cast<uint32_t>(offsetof(TerrainGpuVertex, position))},
    {.location = 1, .componentCount = 3, .offset = static_cast<uint32_t>(offsetof(TerrainGpuVertex, normal))},
    {.location = 2, .componentCount = 4, .offset = static_cast<uint32_t>(offsetof(TerrainGpuVertex, shade)),
     .uintBytes = true},
}};

/// The same geometry through the shared shadow shader, which declares a
/// texture coordinate and bone inputs terrain has none of.
///
/// They point at the position, which is the earliest field and so always in
/// bounds. The terrain's shadow pipeline has no fragment stage and useBones
/// is 0, so nothing reads them; a declared input with no description would
/// make the pipeline invalid.
inline constexpr std::array<VertexAttribute, 4> kTerrainShadowVertexAttributes = {{
    {.location = 0, .componentCount = 3, .offset = static_cast<uint32_t>(offsetof(TerrainGpuVertex, position))},
    {.location = 1, .componentCount = 2, .offset = static_cast<uint32_t>(offsetof(TerrainGpuVertex, position))},
    {.location = 2, .componentCount = 4, .offset = static_cast<uint32_t>(offsetof(TerrainGpuVertex, position))},
    {.location = 3, .componentCount = 4, .offset = static_cast<uint32_t>(offsetof(TerrainGpuVertex, position))},
}};

}  // namespace rendering
}  // namespace wowee
