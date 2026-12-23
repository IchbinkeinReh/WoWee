#version 450
// An object's motion vector (MotionVectorPass), over the camera's. Kept only
// where this fragment is the surface the depth buffer holds: an object drawn
// again here may be hidden behind another, cut out by its alpha, or one of
// its sections not drawn at all, and none of that may write a vector.

#include "motion_frame.glsli"

layout(location = 0) in vec4 vCurr;
layout(location = 1) in vec4 vPrev;

layout(location = 0) out vec2 outMotion;

void main() {
    float scene = texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
    float z = gl_FragCoord.z;
    if (abs(z - scene) > motion.params.x * max(z, scene) + 1e-7) discard;
    outMotion = motionOf(vCurr, vPrev);
}
