#version 450
// The motion pass's debug view (WOWEE_MOTION_DEBUG): 1 the vectors, 2 the
// reactive mask. Vectors in render pixels: olive (half red, half green, no
// blue) is still, red to the right
// and cyan to the left (x), green down and magenta up (y); full strength at
// four pixels a frame. Blue rises with the length to sixteen pixels.

layout(set = 0, binding = 0) uniform sampler2D motionTex;
layout(set = 0, binding = 1) uniform sampler2D reactiveTex;

layout(push_constant) uniform Push {
    vec4 params;  // x mode, yz render size
} push;

layout(location = 0) in vec2 TexCoord;
layout(location = 0) out vec4 outColor;

void main() {
    if (push.params.x > 1.5) {
        float r = texture(reactiveTex, TexCoord).r;
        outColor = vec4(vec3(r), 1.0);
        return;
    }
    vec2 px = texture(motionTex, TexCoord).rg * push.params.yz;
    vec2 v = clamp(px / 4.0, -1.0, 1.0);
    outColor = vec4(0.5 + 0.5 * v.x, 0.5 + 0.5 * v.y, clamp(length(px) / 16.0, 0.0, 1.0), 1.0);
}
