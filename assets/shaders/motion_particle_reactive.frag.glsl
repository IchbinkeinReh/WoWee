#version 450
// A particle's share of the reactive mask (M2Renderer::recordMotion): as much
// as it covers, so the upscaler leans on this frame where a particle is
// rather than smear it from the last. Drawn with m2_particle.vert.glsl, over
// the scene's depth (tested), in the motion pass.

layout(set = 1, binding = 0) uniform sampler2D uTexture;

layout(push_constant) uniform Push {
    vec2 tileCount;
    int alphaKey;
    int lit;
    int fogMode;
} push;

layout(location = 0) in vec4 vColor;
layout(location = 1) in float vTile;
layout(location = 2) in float vFogVisibility;
layout(location = 3) in vec2 vCorner;

layout(location = 1) out float outReactive;

void main() {
    float tile = floor(vTile);
    float tx = mod(tile, push.tileCount.x);
    float ty = floor(tile / push.tileCount.x);
    vec2 uv = (vec2(tx, ty) + vCorner) / push.tileCount;
    float alpha = texture(uTexture, uv).a * vColor.a;
    if (push.alphaKey != 0 && alpha < 224.0 / 255.0) discard;
    if (push.fogMode == 0) alpha *= vFogVisibility;
    // AMD's advice for the mask: no more than 0.9.
    outReactive = clamp(alpha, 0.0, 1.0) * 0.9;
}
