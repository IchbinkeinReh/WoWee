#version 450

// The scene's depth at the points the eye adaptation measures: one value a
// point of its grid (EyeAdaptationPass's kWidth x kHeight over its region of
// the screen), each at its cell's middle, written where the CPU reads it two
// frames later with the picture's own measurement. What it looks for there
// is lava or slime seen from outside (eye_self_lit.hpp): a point whose depth
// lies on such a liquid's surface is left out of the measurement.
//
// The depth can be smaller than the screen (an upscaler) and is found by
// place on screen. Built with EYE_MSAA for a multisampled depth left
// unresolved, its first sample standing for the pixel, as the clip mask
// reads it (eye_highlight_mask.comp.glsl).

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#ifdef EYE_MSAA
layout(set = 0, binding = 0) uniform sampler2DMS uDepth;
#else
layout(set = 0, binding = 0) uniform sampler2D uDepth;
#endif
layout(set = 0, binding = 1, std430) writeonly buffer DepthOut {
    float depthAt[];
};

layout(push_constant) uniform Push {
    vec4 region;  // left, top, right, bottom, as fractions of the screen
    ivec2 grid;
} pc;

void main() {
    ivec2 g = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(g, pc.grid))) return;
#ifdef EYE_MSAA
    ivec2 depthSize = textureSize(uDepth);
#else
    ivec2 depthSize = textureSize(uDepth, 0);
#endif
    vec2 f = (vec2(g) + 0.5) / vec2(pc.grid);
    vec2 uv = mix(pc.region.xy, pc.region.zw, f);
    ivec2 p = min(ivec2(uv * vec2(depthSize)), depthSize - 1);
    depthAt[g.y * pc.grid.x + g.x] = texelFetch(uDepth, p, 0).r;
}
