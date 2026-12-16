#version 450

layout(set = 0, binding = 0) uniform PerFrame {
    mat4 view;
    mat4 projection;
    mat4 lightSpaceMatrix;
    vec4 lightDir;
    vec4 lightColor;
    vec4 ambientColor;
    vec4 viewPos;
    vec4 fogColor;
    vec4 fogParams;
    vec4 shadowParams;
};

#include "far_clip.glsli"

layout(push_constant) uniform Push {
    mat4 model;
} push;

// rendering::TerrainGpuVertex (terrain_vertex.hpp): what the mesh's vertex
// held besides these the program makes again here, to the same bits.
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec3 aNormal;
// MCCV's bytes and the vertex's grid code (row * 17 + column) in a; without
// MCCV a is 255 and the code is in r.
layout(location = 2) in uvec4 aShade;

layout(location = 0) out vec3 FragPos;
layout(location = 1) out vec3 Normal;
layout(location = 2) out vec2 TexCoord;
layout(location = 3) out vec2 LayerUV;
layout(location = 4) out vec3 Shading;

void main() {
    // kTerrainTexCoordScale, the mesh's repeats a chunk over the chunk's
    // size, by its bits so no decimal is rounded differently.
    float kTexCoordScale = uintBitsToFloat(0x3e75c290u);
    vec4 worldPos = push.model * vec4(aPosition, 1.0);
    FragPos = worldPos.xyz;
    Normal = aNormal;
    // World-aligned, as terrain_mesh.cpp made them: -position * the scale.
    TexCoord = vec2(-aPosition.y, -aPosition.x) * kTexCoordScale;
    // The alpha maps, 0 to 1 across the chunk: the grid offset over eight,
    // columns 9 to 16 shifted half a step on both axes.
    bool noShading = aShade.a == 255u;
    uint code = noShading ? aShade.r : aShade.a;
    uint row = code / 17u;
    uint col = code - row * 17u;
    vec2 offset = vec2(float(col), float(row));
    if (col > 8u) offset += vec2(-8.5, 0.5);
    LayerUV = offset * 0.125;
    // MCCV, 1 neutral: the byte over 127.5.
    Shading = noShading ? vec3(1.0) : vec3(aShade.rgb) / 127.5;
    vec4 viewSpace = view * worldPos;
    farClip(viewSpace);
    gl_Position = projection * viewSpace;
}
