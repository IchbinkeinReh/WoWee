#version 450
// The camera's motion vectors (MotionVectorPass): every pixel's point, from
// the depth buffer, taken to where the previous frame's camera saw it. What
// moves on its own is drawn over this afterwards (motion_object.frag).

layout(local_size_x = 8, local_size_y = 8) in;

#include "motion_frame.glsli"

layout(set = 1, binding = 0, rg16f) uniform writeonly image2D motionOut;

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= int(motion.renderSize.x) || p.y >= int(motion.renderSize.y)) return;
    float depth = texelFetch(sceneDepth, p, 0).r;
    vec2 ndc = (vec2(p) + 0.5) * motion.renderSize.zw * 2.0 - 1.0;
    vec4 h = vec4(ndc, depth, 1.0);
    vec4 prevClip = motion.depthToPrevClip * h;
    vec4 currClip = motion.depthToCurrClip * h;
    vec2 mv = vec2(0.0);
    if (abs(prevClip.w) > 1e-12 && abs(currClip.w) > 1e-12) mv = motionOf(currClip, prevClip);
    imageStore(motionOut, p, vec4(mv, 0.0, 0.0));
}
