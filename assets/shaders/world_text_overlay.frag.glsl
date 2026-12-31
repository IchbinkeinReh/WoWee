#version 450

// world_text.frag with the scene's depth test done here: the overlay pass has
// no depth attachment, and the scene's depth is at the render size. Reversed
// depth - nearer is greater - so a scene pixel nearer than the text hides it,
// as the world batch's depth test does.

layout(set = 1, binding = 0) uniform sampler2D uFont;
// WORLD_TEXT_RESTORE: the names' pixels given back over the eye's exposure
// from the frame as it was before it (WorldTextRenderer::renderOverExposure),
// the text's coverage as the alpha. WORLD_TEXT_MSAA: a multisampled depth
// left unresolved, its first sample.
#ifdef WORLD_TEXT_RESTORE
layout(set = 3, binding = 0) uniform sampler2D uFrameBefore;
#endif
#ifdef WORLD_TEXT_MSAA
layout(set = 2, binding = 0) uniform sampler2DMS uSceneDepth;
#else
layout(set = 2, binding = 0) uniform sampler2D uSceneDepth;
#endif

layout(push_constant) uniform Push {
    mat4 unjitteredProjection;
    // render / display size (xy), depth tolerance (z); with w 1, xy is the
    // display's size and the depth's own size gives the scale.
    vec4 depthScale;
} pc;

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;

layout(location = 0) out vec4 outColor;

void main() {
#ifdef WORLD_TEXT_MSAA
    ivec2 size = textureSize(uSceneDepth);
#else
    ivec2 size = textureSize(uSceneDepth, 0);
#endif
    vec2 scale = pc.depthScale.w > 0.5 ? vec2(size) / pc.depthScale.xy : pc.depthScale.xy;
    ivec2 at = clamp(ivec2(gl_FragCoord.xy * scale), ivec2(0), size - 1);
    float scene = texelFetch(uSceneDepth, at, 0).r;
    if (scene > gl_FragCoord.z * (1.0 + pc.depthScale.z)) discard;
    vec4 c = vColor * texture(uFont, vUV);
    if (c.a < 1.0 / 255.0) discard;
#ifdef WORLD_TEXT_RESTORE
    outColor = vec4(texelFetch(uFrameBefore, ivec2(gl_FragCoord.xy), 0).rgb, c.a);
#else
    outColor = c;
#endif
}
