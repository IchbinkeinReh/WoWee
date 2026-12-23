#version 450

// The names over heads drawn over a temporal upscaler's output
// (WorldTextRenderer::renderAfterUpscale): world_text.vert through the
// unjittered projection, so the words stand still at the display's
// resolution.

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

layout(push_constant) uniform Push {
    mat4 unjitteredProjection;
    vec4 depthScale;  // render / display size (xy), depth tolerance (z)
} pc;

layout(location = 0) in vec3 aAnchor;
layout(location = 1) in vec2 aOffset;
layout(location = 2) in vec2 aUV;
layout(location = 3) in vec4 aColor;

layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;

void main() {
    vec4 p = view * vec4(aAnchor, 1.0);
    p.xy += aOffset;
    gl_Position = pc.unjitteredProjection * p;
    vUV = aUV;
    vColor = aColor;
}
