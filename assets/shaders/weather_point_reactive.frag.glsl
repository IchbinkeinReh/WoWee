#version 450

// Snow's flakes and sand's grains in the reactive mask
// (Weather::recordReactive): as much as they cover, as the particles'
// (motion_particle_reactive.frag.glsl). Drawn with weather_point.vert.glsl
// in the motion pass, over the scene's depth (tested).

layout(set = 1, binding = 0) uniform sampler2D uTexture;

layout(push_constant) uniform Push {
    vec4 color;
    vec4 params;  // y = 0 snow, 1 sand
} push;

layout(location = 0) in vec4 vColor;

layout(location = 1) out float outReactive;

void main() {
    vec4 c = push.params.y < 0.5 ? texture(uTexture, gl_PointCoord) * vColor : vColor;
    if (c.a < 1.0 / 255.0) discard;
    outReactive = clamp(c.a, 0.0, 1.0) * 0.9;
}
