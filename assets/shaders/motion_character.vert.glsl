#version 450
// A unit drawn again for its motion vectors (CharacterRenderer::recordMotion),
// with this frame's and the previous frame's transform and bones, skinned as
// character.vert.glsl skins it.

#define MAX_BONES 240u  // must match CharacterRenderer::MAX_BONES

#include "motion_frame.glsli"

// This frame's bones: the instance's own buffer of this frame.
layout(set = 1, binding = 0) readonly buffer BoneSSBO {
    mat4 bones[];
};
// The draw's entry - camera-relative model, previous model, then
// (previous bones' index here, their count) - and the previous bones.
layout(set = 2, binding = 0) readonly buffer MotionData {
    mat4 data[];
};
layout(push_constant) uniform Push {
    int entry;
} push;

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aBoneWeights;
layout(location = 2) in uvec4 aBoneIndices;

layout(location = 0) out vec4 vCurr;
layout(location = 1) out vec4 vPrev;

mat4 prevBone(uint i, ivec4 meta) {
    return i < uint(meta.y) ? data[meta.x + int(i)] : mat4(1.0);
}

void main() {
    mat4 model = data[push.entry];
    mat4 prevModel = data[push.entry + 1];
    ivec4 meta = floatBitsToInt(data[push.entry + 2][0]);
    uvec4 bi = min(aBoneIndices, uvec4(MAX_BONES - 1u));
    mat4 skin = bones[bi.x] * aBoneWeights.x + bones[bi.y] * aBoneWeights.y +
                bones[bi.z] * aBoneWeights.z + bones[bi.w] * aBoneWeights.w;
    mat4 prevSkin = prevBone(bi.x, meta) * aBoneWeights.x + prevBone(bi.y, meta) * aBoneWeights.y +
                    prevBone(bi.z, meta) * aBoneWeights.z + prevBone(bi.w, meta) * aBoneWeights.w;
    vec4 world = model * (skin * vec4(aPos, 1.0));
    vec4 prevWorld = prevModel * (prevSkin * vec4(aPos, 1.0));
    gl_Position = motion.jitteredViewProj * world;
    vCurr = motion.currViewProj * world;
    vPrev = motion.prevViewProj * prevWorld;
}
