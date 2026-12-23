#version 460
// The scene's depth and the opaque surfaces' G-buffer -> the tracer's
// G-buffer, at trace resolution: per block of scene pixels (2x2 at half
// resolution, the pixel at full, rtBlockDims) the nearest or, on every other texel, the
// farthest surface of the tracing's (RT_GB_VALID; any surface where the block has
// none of those, so the ground under grass is still traced), its normal
// rebuilt from the depth, its distance from the camera (0 for sky), which
// pixel of the block it is and whether it is the tracing's (rtGbufValid).
//
// The normal is the geometric one, from the depth, rather than the shading
// normal the G-buffer holds: a ray leaves along it, and a smoothed or
// normal-mapped normal points rays into the surface they start from. The
// point lights take the shading normal, which goes to rt_trace in the image
// it writes the point lights' light to (uPointNormal), turned to the side
// of the geometric face (not toward the camera: see below), and beside it
// whether the surface is a building's baked colour (rtGbufStoreyBound),
// which the building's lights shade from their own storey only (rt_trace,
// rt_light_storey.hpp).
//
// Built with RT_MSAA when the scene is multisampled; sample 0 stands for the
// pixel then.

#include "rt_common.glsli"

#ifdef RT_MSAA
layout(set = 0, binding = 1) uniform sampler2DMS uSceneDepth;
layout(set = 0, binding = 13) uniform sampler2DMS uSceneGbuf0;
layout(set = 0, binding = 14) uniform sampler2DMS uSceneGbuf1;
#else
layout(set = 0, binding = 1) uniform sampler2D uSceneDepth;
layout(set = 0, binding = 13) uniform sampler2D uSceneGbuf0;
layout(set = 0, binding = 14) uniform sampler2D uSceneGbuf1;
#endif
layout(set = 0, binding = 2, rgba16f) uniform writeonly image2D uGbuf;
#ifdef RT_MSAA
// Per scene pixel, whether its samples hold more than one surface (rt_apply:
// an edge is applied per sample, the rest once per pixel). Written without a
// format (shaderStorageImageWriteWithoutFormat, enabled where offered), so the
// image can be R8_UINT where the device stores to it, else R32_UINT
// (RtLighting::createGbuffer); rt_apply reads it sampled (binding 17).
layout(set = 0, binding = 16) uniform writeonly uimage2D uEdge;

// Two samples of one surface carry the same G-buffer: its attributes are the
// pixel's, interpolated once, whatever sample they cover.
bool pixelIsEdge(ivec2 p) {
    int n = textureSamples(uSceneGbuf0);
    vec4 a0 = texelFetch(uSceneGbuf0, p, 0);
    vec4 a1 = texelFetch(uSceneGbuf1, p, 0);
    for (int s = 1; s < n; ++s) {
        if (texelFetch(uSceneGbuf0, p, s) != a0 || texelFetch(uSceneGbuf1, p, s) != a1) return true;
    }
    return false;
}
#endif
layout(set = 0, binding = 11, rgba16f) uniform writeonly image2D uPointNormal;

layout(local_size_x = 8, local_size_y = 8) in;

float loadDepth(ivec2 p) {
    p = clamp(p, ivec2(0), ivec2(pass.sceneExtent.xy) - 1);
    return texelFetch(uSceneDepth, p, 0).r;
}

bool surfaceValid(ivec2 p) {
    return (rtGbufFlags(texelFetch(uSceneGbuf0, p, 0)) & RT_GB_VALID) != 0u;
}

// Relative to the camera (rtRelFromDepth): the normal is made from the
// differences between neighbours, which world coordinates would round away.
vec3 relAt(ivec2 p, float depth) {
    return rtRelFromDepth((vec2(p) + 0.5) * pass.sceneExtent.zw, depth);
}

void main() {
    ivec2 px = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(px, ivec2(pass.extent.xy)))) return;

    // A surface of the tracing's in this texel's block of scene pixels, else
    // any: the nearest, or the farthest on every other texel in a
    // checkerboard fixed to the screen (rtTakesFarthest), so that along an
    // edge both the object in front and what lies behind it keep texels of
    // their own (rt_upsample.glsli). The sky is never taken while there is
    // a surface.
    // The block is rtBlockDims() pixels on each axis: the pixel itself at
    // full resolution, 2x2 at half, about 10x10 at a tenth. Up to four
    // candidates an axis, spread evenly over it (every pixel of a block up
    // to 4 across, x fastest - the 2x2 block's four in the order they always
    // had).
    ivec2 base = rtBlockBase(px);
    const ivec2 dims = rtBlockDims();
    const ivec2 last = ivec2(pass.sceneExtent.xy) - 1;
#ifdef RT_MSAA
    for (int ey = 0; ey < dims.y; ++ey) {
        for (int ex = 0; ex < dims.x; ++ex) {
            ivec2 ep = base + ivec2(ex, ey);
            if (any(greaterThanEqual(ep, ivec2(pass.sceneExtent.xy)))) continue;
            imageStore(uEdge, ep, uvec4(pixelIsEdge(ep) ? 1u : 0u));
        }
    }
#endif
    ivec2 sub = ivec2(0);
    float d = 0.0;  // reversed depth: 0 is the sky, nearer is larger
    bool valid = false;
    bool found = false;
    const ivec2 cand = min(dims, ivec2(4));
    const int samples = cand.x * cand.y;
    const bool farthest = rtTakesFarthest(px);
    for (int i = 0; i < samples; ++i) {
        ivec2 k = ivec2(i % cand.x, i / cand.x);
        ivec2 sp = clamp(base + (k * dims) / cand, ivec2(0), last);
        float di = loadDepth(sp);
        if (di <= 0.0) continue;
        bool vi = surfaceValid(sp);
        if (rtBlockPrefers(farthest, found, d, valid, di, vi)) {
            d = di;
            sub = sp - base;
            valid = vi;
            found = true;
        }
    }
    if (d <= 0.0) {
        imageStore(uGbuf, px, vec4(0.0, 0.0, 0.0, 0.0));
        return;
    }
    ivec2 sp = base + sub;
    vec3 p = relAt(sp, d);

    // Pick, on each axis, the neighbour on the same surface - the one whose
    // depth continues the slope best - so edges do not bend the normal.
    float dl = loadDepth(sp + ivec2(-1, 0)), dr = loadDepth(sp + ivec2(1, 0));
    float dd = loadDepth(sp + ivec2(0, -1)), du = loadDepth(sp + ivec2(0, 1));
    vec3 n = rtSlopeNormal(p, d, dl, relAt(sp + ivec2(-1, 0), dl), dr, relAt(sp + ivec2(1, 0), dr),
                           dd, relAt(sp + ivec2(0, -1), dd), du, relAt(sp + ivec2(0, 1), du));

    // The normal the point lights' N.L takes: the surface's own (its vertex
    // normal, a normal map's), turned to the side of the geometric face, and
    // the geometric one where the two disagree by more than 60 degrees.
    // Turned by the view instead - toward the camera - a normal that leans
    // across the face flipped as the camera moved, and lit or blacked out
    // patches of floor with it: the Goldshire inn's interior floors carry
    // vertex normals tilted far off up near the walls and doors (averaged
    // with the walls'), and the patches turned with the camera.
    vec3 shading = n;
    uint storeyBound = 0u;
    // A room's baked colour carries the normal the lamps light it by
    // already (rtInteriorLampNormal, the face's where its own leans off it):
    // rt_trace takes it as it is rather than blend it toward the face again.
    float resolved = 0.0;
    if (valid) {
        vec4 gb0 = texelFetch(uSceneGbuf0, sp, 0);
        shading = rtGbufShadingNormal(gb0);
        if (dot(shading, n) < 0.0) shading = -shading;
        if (dot(shading, n) < 0.5) shading = n;
        storeyBound = rtGbufStoreyBound(gb0, texelFetch(uSceneGbuf1, sp, 0));
        const uint room = RT_GB_BAKED | RT_GB_INTERIOR;
        if ((rtGbufFlags(gb0) & room) == room) storeyBound |= RT_GB_SHARE_ROOM;
        resolved = (rtGbufFlags(gb0) & RT_GB_INTERIOR) != 0u || (storeyBound & RT_GB_SHARE_LAMP_NORMAL) != 0u
                       ? 1.0 : 0.0;
    }
    imageStore(uPointNormal, px, vec4(rtOctEncode(shading), float(storeyBound), resolved));
    imageStore(uGbuf, px, vec4(rtOctEncode(n), length(p), rtGbufEncodeSub(sub, valid)));
}
