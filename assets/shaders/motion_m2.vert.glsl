#version 450
// A doodad drawn again for its motion vectors (M2Renderer::recordMotion), with
// this frame's and the previous frame's transform and bones, skinned as
// m2.vert.glsl skins it.

#include "motion_frame.glsli"

// This frame's bones: the mega bone buffer of this frame's slot.
layout(set = 1, binding = 0) readonly buffer BoneSSBO {
    mat4 bones[];
};
// The draw's entry - camera-relative model, previous model, then
// (bone base, previous bones' index here, bone count, skinned) - and the
// previous bones.
layout(set = 2, binding = 0) readonly buffer MotionData {
    mat4 data[];
};
layout(push_constant) uniform Push {
    int entry;
} push;

layout(location = 0) in vec3 aPos;
layout(location = 3) in vec4 aBoneWeights;
layout(location = 4) in vec4 aBoneIndicesF;

layout(location = 0) out vec4 vCurr;
layout(location = 1) out vec4 vPrev;

void main() {
    mat4 model = data[push.entry];
    mat4 prevModel = data[push.entry + 1];
    ivec4 meta = floatBitsToInt(data[push.entry + 2][0]);
    vec4 pos = vec4(aPos, 1.0);
    vec4 prevPos = pos;
    if (meta.w != 0) {
        int count = max(meta.z, 1);
        ivec4 bi = clamp(ivec4(aBoneIndicesF), ivec4(0), ivec4(count - 1));
        mat4 skin = bones[meta.x + bi.x] * aBoneWeights.x + bones[meta.x + bi.y] * aBoneWeights.y +
                    bones[meta.x + bi.z] * aBoneWeights.z + bones[meta.x + bi.w] * aBoneWeights.w;
        mat4 prevSkin = data[meta.y + bi.x] * aBoneWeights.x + data[meta.y + bi.y] * aBoneWeights.y +
                        data[meta.y + bi.z] * aBoneWeights.z + data[meta.y + bi.w] * aBoneWeights.w;
        pos = skin * pos;
        prevPos = prevSkin * prevPos;
    }
    vec4 world = model * pos;
    vec4 prevWorld = prevModel * prevPos;
    gl_Position = motion.jitteredViewProj * world;
    vCurr = motion.currViewProj * world;
    vPrev = motion.prevViewProj * prevWorld;
}
