#version 450
// See motion_liquid.vert.glsl. Its moving texture, reflections and refraction
// have no vectors; this much of the frame's own picture keeps them from
// smearing without giving up the upscaler's history altogether.

layout(location = 1) out float outReactive;

void main() {
    outReactive = 0.6;
}
