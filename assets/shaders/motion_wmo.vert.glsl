#version 450
// A moving building - a ship, a zeppelin, a lift - drawn again for its
// motion vectors (WMORenderer::recordMotion).

#include "motion_frame.glsli"

layout(push_constant) uniform Push {
    mat4 model;      // camera-relative
    mat4 prevModel;  // camera-relative, the previous frame's
} push;

layout(location = 0) in vec3 aPos;

layout(location = 0) out vec4 vCurr;
layout(location = 1) out vec4 vPrev;

void main() {
    vec4 world = push.model * vec4(aPos, 1.0);
    vec4 prevWorld = push.prevModel * vec4(aPos, 1.0);
    gl_Position = motion.jitteredViewProj * world;
    vCurr = motion.currViewProj * world;
    vPrev = motion.prevViewProj * prevWorld;
}
