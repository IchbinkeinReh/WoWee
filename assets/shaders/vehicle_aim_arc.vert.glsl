#version 450

// A vehicle's aim preview strip (0x006fdfb0): the path's points through the
// view, with their texture coordinates and alpha. Unlit and without fog
// (states 0x11 and 0xc off).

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

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in float aAlpha;

layout(location = 0) out vec2 vUV;
layout(location = 1) out float vAlpha;

void main() {
    gl_Position = projection * (view * vec4(aPos, 1.0));
    vUV = aUV;
    vAlpha = aAlpha;
}
