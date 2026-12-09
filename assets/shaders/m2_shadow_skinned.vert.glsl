#version 450

// The M2 caster side of the shadow map for an animated doodad: drawn in the
// pose its bones hold this frame, as m2.vert draws it. shadow.vert.glsl and
// m2_shadow.vert.glsl draw the bind pose, which for a model the bones move is
// a shape that stands nowhere: a bird whose flight path is its root bone's
// translation cast a still bird on the grass at its doodad's origin while
// the bird itself flew its circle elsewhere (T657, Culling of Stratholme).
layout(push_constant) uniform Push {
    mat4 lightSpaceModel;   // light-space * model, multiplied on the CPU
    vec4 sway;              // unused; kept so the layout shared with ShadowPush holds
    ivec4 flags;            // x useTexture, y alphaTest, z first bone, w bone count
    vec4 wind;              // unused, as sway
} push;

// The main pass's bone buffer (M2Renderer::megaBoneSet_), this frame's.
layout(set = 1, binding = 0) readonly buffer BoneSSBO {
    mat4 bones[];
};

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aTexCoord;
layout(location = 2) in vec4 aBoneWeights;
layout(location = 3) in vec4 aBoneIndicesF;

layout(location = 0) out vec2 TexCoord;

void main() {
    vec4 pos = vec4(aPos, 1.0);
    const int base = push.flags.z;
    const int count = max(push.flags.w, 1);
    ivec4 bi = clamp(ivec4(aBoneIndicesF), ivec4(0), ivec4(count - 1));
    mat4 skin = bones[base + bi.x] * aBoneWeights.x
              + bones[base + bi.y] * aBoneWeights.y
              + bones[base + bi.z] * aBoneWeights.z
              + bones[base + bi.w] * aBoneWeights.w;
    pos = skin * pos;

    TexCoord = aTexCoord;
    gl_Position = push.lightSpaceModel * pos;
}
