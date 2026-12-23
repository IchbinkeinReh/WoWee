#version 450

// world_text.frag with the scene's depth test done here: the overlay pass has
// no depth attachment, and the scene's depth is at the render size. Reversed
// depth - nearer is greater - so a scene pixel nearer than the text hides it,
// as the world batch's depth test does.

layout(set = 1, binding = 0) uniform sampler2D uFont;
layout(set = 2, binding = 0) uniform sampler2D uSceneDepth;

layout(push_constant) uniform Push {
    mat4 unjitteredProjection;
    vec4 depthScale;  // render / display size (xy), depth tolerance (z)
} pc;

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;

layout(location = 0) out vec4 outColor;

void main() {
    ivec2 size = textureSize(uSceneDepth, 0);
    ivec2 at = clamp(ivec2(gl_FragCoord.xy * pc.depthScale.xy), ivec2(0), size - 1);
    float scene = texelFetch(uSceneDepth, at, 0).r;
    if (scene > gl_FragCoord.z * (1.0 + pc.depthScale.z)) discard;
    vec4 c = vColor * texture(uFont, vUV);
    if (c.a < 1.0 / 255.0) discard;
    outColor = c;
}
