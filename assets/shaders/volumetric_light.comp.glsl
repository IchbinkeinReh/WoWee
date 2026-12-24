#version 460

// The light the air scatters toward the eye along each pixel's ray: the sun's
// (or at night the moon's) where it reaches the air, and every lamp's within
// its reach. See volumetric_light.hpp.
//
// Each invocation is one texel of the march's image (a half or a quarter of
// the screen a side), its ray from the camera to the nearest surface it
// covers (volumetric_light_depth.comp.glsl). Two gatherings along it:
//
//   the sky body   a fixed number of samples over the near air, each lit
//                  only where the sun (moon) itself reaches that point - the
//                  shadow map's cascades, or with the ray traced lighting on
//                  ray queries a ray to it - so whatever is opaque cuts the
//                  shafts, and a room lit by no opening has none; and a lit
//                  one counts only while a point beside it, across the
//                  light, lies in shade and in the air the eye sees
//                  (volumetric_light::shaftRadius, besideInAir): the shafts
//                  beside the shade, nothing in the open;
//   each lamp      where the ray runs through the lamp's reach, a fixed
//                  number of samples over that stretch, placed as densely as
//                  the glow is bright (volumetric_light::glowSample), all
//                  weighed and only some asking whether the lamp is in sight
//                  (volumetric_light::lampRaysFor; a glow too faint to see
//                  asks none, lampNegligible) - a traced ray to a
//                  point of the lamp's flame or glass (its size, as the
//                  traced lamps' own soft shadows) with the ray traced
//                  lighting, otherwise a few steps toward it against the
//                  scene's depth.
//
// The samples are spread by a pattern over the screen that moves on every
// frame (screen.z, the frame's number): the blur that follows
// (volumetric_light_blur.comp.glsl) evens it out within the frame, and the
// history (volumetric_light_temporal.comp.glsl) over the last frames
// (U23: the user allowed it; the lamps' glow was grainy).
//
// Built three ways: as it is (the shadow map and the depth only), with
// VL_TRACE (the compute tracer, rt_trace_sw.glsli) and with VL_TRACE and
// RT_HARDWARE (ray queries, rt_trace_hw.glsli).

#ifdef RT_HARDWARE
#extension GL_EXT_ray_query : require
#endif

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform PerFrame {
    mat4 view;
    mat4 projection;
    mat4 lightSpaceMatrix;
    vec4 lightDir;
    vec4 lightColor;
    vec4 ambientColor;
    vec4 viewPos;
    vec4 fogColor;
    vec4 fogParams;
    vec4 shadowParams;
    vec4 playerPos;
    vec4 playerWake;
    vec4 volumetricParams;
    vec4 rtParams;
    vec4 cameraFogColor;
    vec4 averagedDirectColor;
    vec4 averagedAmbientColor;
    vec4 windowLight;
    vec4 specularColor;
    // The shadow cascades (shadow_csm.glsli); declared so they land where the
    // renderer writes them.
    mat4 cascadeMatrix[4];
    vec4 cascadeRect[4];
    vec4 cascadeTexel[4];
    vec4 cascadeInfo;
};

// One lamp, as rt_lights::PointLightGPU (rt_point_lights.hpp): position and
// reach (negative for a building's baked light), colour and full-strength
// radius, and the storey with in w what gave it (z -1: carried by a unit).
struct VLLight {
    vec4 positionEnd;
    vec4 colorStart;
    vec4 storey;
};

// VolumetricLight's VLParamsGPU: a storage buffer, as 512 lamps pass the
// 16 KiB a uniform buffer is sure of; every member a vec4 or of them, so
// std430 lays it out as std140 did.
layout(std430, set = 1, binding = 0) readonly buffer VLParams {
    mat4 invViewProj;   // clip (reversed depth) to world
    mat4 viewProj;
    vec4 camPos;        // xyz = the eye, w = how far the sky body's light is gathered
    vec4 camForward;    // xyz = the view's forward axis, w = rays per lamp (lampRaysFor)
    vec4 bodyDir;       // xyz = toward the sun or moon, w = its share (0: none this frame)
    vec4 bodyColor;     // rgb = its light, w = the forward lobe's share (1)
    vec4 air;           // x = sky body scatter per yard, y = lamp scatter per yard,
                        // z = sky body samples, w = samples per lamp
    ivec4 modes;        // x = lamps, y = sky body occlusion (0 none, 1 shadow map, 2 traced),
                        // z = lamp occlusion (1 the depth, 2 traced), w = the traced scene has content
    vec4 screen;        // xy = the march's size, z = the frame's number (0..1023), w = history usable
    VLLight lights[512];  // volumetric_light::kMaxLights
} vl;

layout(set = 1, binding = 1) uniform sampler2D uShadowDepth;
layout(set = 1, binding = 3, r32f) uniform readonly image2D uLowDepth;
layout(set = 1, binding = 4, rgba16f) uniform writeonly image2D uMarch;

#ifdef VL_TRACE
#define RT_SCENE_SET 2
#define RT_SCENE_HAS_CONTENT (vl.modes.w > 0)
#include "rt_sampling.glsli"
#ifdef RT_HARDWARE
#include "rt_trace_hw.glsli"
#else
#include "rt_trace_sw.glsli"
#endif
#endif

const int RT_LIGHT_KIND_UNIT = 4;  // rt_lights::Source::Unit
const int RT_LIGHT_KIND_LAMP = 2;  // rt_lights::Source::Lamp
const int kMaxLampSteps = 16;       // volumetric_light::kMaxLampSteps
// volumetric_light::kLampNegligibleTotal: what the lamps a texel skips as too
// faint may add up to; each lamp's glow under its share of it (its brightest
// channel, unshadowed) asks no ray (lampNegligible).
const float kLampNegligibleTotal = 9.6e-4;
// The lamps' summed glow held softly under a ceiling (volumetric_light::
// lampCapped, kLampInScatterCap): in units of the lamp scatter.
const float kLampInScatterCap = 100.0;
vec3 vlLampCapped(vec3 s, float scatter) {
    float cap = kLampInScatterCap * scatter;
    float peak = max(max(s.r, s.g), s.b);
    if (!(cap > 0.0) || !(peak > 0.0)) return s;
    return s * (cap / (cap + peak));
}

vec3 unproject(vec2 uv, float depth) {
    vec4 w = vl.invViewProj * vec4(uv * 2.0 - 1.0, depth, 1.0);
    return w.xyz / w.w;
}

// Where a point lies across cascade c's tile: -1..1 (volumetric_fog_inject).
vec2 cascadeTileCoord(int c, vec2 uv) {
    vec4 rect = cascadeRect[c];
    return (uv - rect.xy) / (rect.zw - rect.xy) * 2.0 - 1.0;
}

// What the shadow map the surfaces use says of p: the finest cascade whose
// tile holds it, one tap - 1 lit, 0 shaded - with `held` false where no
// cascade holds it. Above everything the map holds (in front of its near
// plane) nothing stands between the point and the sky, as the surfaces' own
// shadow lookup takes it.
float mapLookup(vec3 p, out bool held) {
    held = false;
    if (shadowParams.x < 0.5) return 0.0;
    int count = min(int(cascadeInfo.x + 0.5), 4);
    for (int c = 0; c < count; ++c) {
        vec4 ls = cascadeMatrix[c] * vec4(p, 1.0);
        vec3 proj = ls.xyz / ls.w;
        vec2 tile = abs(cascadeTileCoord(c, proj.xy));
        vec2 inset = 2.0 * cascadeTexel[c].yz / (cascadeRect[c].zw - cascadeRect[c].xy);
        if (tile.x > 1.0 - inset.x || tile.y > 1.0 - inset.y) continue;
        held = true;
        if (proj.z < 0.0) return 1.0;
        if (proj.z > 1.0) return 0.0;
        float stored = textureLod(uShadowDepth, proj.xy, 0.0).r;
        return (proj.z - 0.0005 <= stored) ? 1.0 : 0.0;
    }
    return 0.0;
}

// Whether the sun (moon) reaches p, off the shadow map. The mist's
// sunVisibility, except that a point the map does not cover is dark rather
// than lit: with no word on what stands between it and the sky, it takes
// none of the sky's light (the user's rule: sun and moon only where they
// reach). Toward the edge of the outer cascade the light fades out smoothly
// (volumetric_light::coverageFade) rather than stopping on a line: the cut
// drew a hard-edged cone round the moon (T434).
float mapVisibility(vec3 p) {
    if (shadowParams.x < 0.5) return 0.0;
    int count = min(int(cascadeInfo.x + 0.5), 4);
    if (count < 1) return 0.0;
    int last = count - 1;
    vec4 lsOuter = cascadeMatrix[last] * vec4(p, 1.0);
    vec2 outer = abs(cascadeTileCoord(last, lsOuter.xy / lsOuter.w));
    float edge = max(outer.x, outer.y);
    if (edge >= 1.0) return 0.0;
    float t = clamp((edge - 0.8) / 0.2, 0.0, 1.0);
    float cover = 1.0 - t * t * (3.0 - 2.0 * t);
    if (cover <= 0.0) return 0.0;
    bool held;
    float lit = mapLookup(p, held);
    return held ? lit * cover : 0.0;
}

// How shaded p is by the map: 1 where a cascade holds it and something
// stands between it and the sky, 0 where it is lit - and 0 where nothing
// holds it, which says nothing of shade (else the map's own edge would wear
// a rim of light).
float mapShade(vec3 p) {
    bool held;
    float lit = mapLookup(p, held);
    return held ? 1.0 - lit : 0.0;
}

// volumetric_light::phaseHG.
float phaseHG(float cosTheta, float g) {
    float g2 = g * g;
    return (1.0 - g2) / pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5);
}

// volumetric_light::bodyPhase (kBodyLobeG, kBodyLobeCap).
float vlBodyPhase(float cosTheta) {
    const float cap = 16.0;
    float p = phaseHG(cosTheta, 0.8);
    return cap * p / (cap + p);
}

// volumetric_light::shaftRadius.
float vlShaftRadius(float t) {
    return clamp(0.1 * t, 2.0, 8.0);
}

// volumetric_light::besideInAir: whether q is air the eye sees, in front of
// what the screen shows there. Inside the ground, a wall or a crown it is in
// their shade without standing for shade in the air; off the screen or
// behind the eye nothing is known.
bool besideInAir(vec3 q) {
    vec4 clip = vl.viewProj * vec4(q, 1.0);
    if (clip.w <= 0.05) return false;
    vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) return false;
    ivec2 size = ivec2(vl.screen.xy);
    ivec2 texel = clamp(ivec2(uv * vec2(size)), ivec2(0), size - 1);
    float d = imageLoad(uLowDepth, texel).r;
    float pointDepth = dot(q - vl.camPos.xyz, vl.camForward.xyz);
    if (!(pointDepth > 0.0)) return false;
    if (d <= 0.0) return true;  // sky
    vec3 s = unproject((vec2(texel) + 0.5) / vec2(size), d);
    float sceneDepth = dot(s - vl.camPos.xyz, vl.camForward.xyz);
    return pointDepth < sceneDepth - 0.1;
}

// lit: whether the sun (moon) reaches x; otherwise how shaded x is from it.
// With the ray traced lighting a ray from the air to the sky, which whatever
// is opaque stops, a unit included; otherwise the shadow map.
float vlBodyAsk(vec3 x, vec3 toBody, bool lit, inout uint rng) {
#ifdef VL_TRACE
    if (vl.modes.y == 2) {
        bool blocked = rtOccluded(x, toBody, 2000.0, rng);
        return (blocked != lit) ? 1.0 : 0.0;
    }
#endif
    return lit ? mapVisibility(x) : mapShade(x);
}

// A hash to 0..1 for the turning of the point beside each step.
float vlHash(uvec3 v) {
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    return float(v.x & 0x00FFFFFFu) / 16777216.0;
}

// volumetric_light::glowCore.
float vlGlowCore(float end) {
    return clamp(0.125 * end, 0.5, 1.5);
}

// volumetric_light::glowFalloff.
float vlGlowFalloff(float d, float end) {
    if (!(end > 0.0) || !(d < end)) return 0.0;
    float core = vlGlowCore(end);
    float q = d / core;
    float x = d / end;
    float w = 1.0 - x * x * x * x;
    return min(2.0 * w * w / (1.0 + q * q), 2.0);
}

// Whether something drawn on screen stands between p and the lamp at l: four
// points along the way projected into the march's depth, and one counted as
// hidden when the scene there is nearer the eye than it by more than a hand
// and by less than four yards - a wall, a pillar or a floor the line passes
// through, not something far in front of it. What the screen does not show
// cannot be asked, and is taken as open.
bool depthOccluded(vec3 p, vec3 l) {
    ivec2 size = ivec2(vl.screen.xy);
    for (int k = 1; k <= 4; ++k) {
        vec3 q = mix(p, l, float(k) / 5.0);
        vec4 clip = vl.viewProj * vec4(q, 1.0);
        if (clip.w <= 0.05) continue;
        vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) continue;
        ivec2 texel = clamp(ivec2(uv * vec2(size)), ivec2(0), size - 1);
        float d = imageLoad(uLowDepth, texel).r;
        if (d <= 0.0) continue;  // sky
        vec3 s = unproject((vec2(texel) + 0.5) / vec2(size), d);
        float sceneDepth = dot(s - vl.camPos.xyz, vl.camForward.xyz);
        float pointDepth = dot(q - vl.camPos.xyz, vl.camForward.xyz);
        float gap = pointDepth - sceneDepth;
        if (gap > 0.25 && gap < 4.0) return true;
    }
    return false;
}

// What the air's light image keeps: nothing below 0, no NaN or infinity
// (an empty step's 0/0, a slider at 1000 %), and no more than a half float
// holds with room to blend (65504).
vec3 vlFinite(vec3 c) {
    if (any(isnan(c)) || any(isinf(c))) return vec3(0.0);
    return clamp(c, vec3(0.0), vec3(32768.0));
}

void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = ivec2(vl.screen.xy);
    if (any(greaterThanEqual(pixel, size))) return;
#ifdef VL_TRACE
    // Every ray here starts in the air, never on a unit's body: a point in
    // a unit's box is not the unit (rtInGroup), and the unit stops the ray
    // as it does from outside its box. Taken for the unit, the air inside
    // its box saw past its body to the lamps and the sun that the air beside
    // it did not, and the box stood in the light with straight, upright
    // sides (the earth elemental at Ragefire Chasm's entrance).
    rtBoxIsSelf = false;
#endif

    vec2 uv = (vec2(pixel) + 0.5) / vec2(size);
    float depth = imageLoad(uLowDepth, pixel).r;
    vec3 eye = vl.camPos.xyz;
    // The sky has no surface: the ray runs to the far plane, which the reach
    // below cuts short anyway.
    vec3 surface = unproject(uv, max(depth, 1e-7));
    vec3 toSurface = surface - eye;
    float dist = length(toSurface);
    if (dist < 1e-3) {
        imageStore(uMarch, pixel, vec4(0.0));
        return;
    }
    vec3 dir = toSurface / dist;

    // The same fraction of a step for every sample of this texel, from a
    // pattern over the screen (interleaved gradient noise) moved on by the
    // golden ratio every frame, so the history gathers other places.
    uint frameNo = uint(vl.screen.z + 0.5);
    float offset = fract(52.9829189 * fract(dot(vec2(pixel), vec2(0.06711056, 0.00583715))) +
                         0.61803399 * float(frameNo));
#ifdef VL_TRACE
    uint rng = rtHash(uint(pixel.x) * 1973u + uint(pixel.y) * 9277u + 26699u + frameNo * 7919u);
#else
    uint rng = 0u;  // only the traced rays draw on it
#endif

    vec3 light = vec3(0.0);

    // The sun or the moon.
    if (vl.modes.y > 0 && vl.bodyDir.w > 0.0) {
        float reach = min(dist, vl.camPos.w);
        int steps = max(int(vl.air.z + 0.5), 1);
        float dt = reach / float(steps);
        vec3 toBody = normalize(vl.bodyDir.xyz);
        // Across the light: the plane square to the way to the sky body.
        vec3 across1 = cross(toBody, vec3(0.0, 0.0, 1.0));
        across1 = dot(across1, across1) > 1e-4 ? normalize(across1) : vec3(1.0, 0.0, 0.0);
        vec3 across2 = cross(across1, toBody);
        // Mostly forward, as off dust and haze: toward the sun the air takes
        // many times the light it does seen from the side, and seen from
        // the side or with the back to it next to none - no even floor
        // under it, which laid a veil over the whole picture (T434). Its
        // peak held smoothly under sixteen times even
        // (volumetric_light::bodyPhase): no flat top with a ring round it.
        float phase = vlBodyPhase(dot(dir, toBody)) * vl.bodyColor.w;
        float spin = vlHash(uvec3(uint(pixel.x), uint(pixel.y), frameNo));
        float shown = 0.0;
        // A step adds only where it is lit AND shade lies beside it, so the
        // two rays are asked in the order likelier to end early: the one
        // that answered "no" at the last step first (lit open air: the
        // shade beside; under a roof or a crown: the light itself). Only
        // fewer rays - the sum is the same whichever comes first.
        bool litFirst = true;
        for (int i = 0; i < steps; ++i) {
            float t = (float(i) + offset) * dt;
            vec3 p = eye + dir * t;
            // Does shade lie beside it? One point across the light, its
            // direction turned from step to step and frame to frame
            // (volumetric_light::shaftStep). Open air has none beside it and
            // adds nothing - no veil over the open sky or a plain (T434);
            // a gap in a crown, a window, a ridge before a low sun do. The
            // point must be air the eye sees: a lookup in the screen's
            // depth, asked before either ray.
            float angle = 6.28318530718 * fract(spin + 0.61803399 * float(i));
            vec3 q = p + (cos(angle) * across1 + sin(angle) * across2) * vlShaftRadius(t);
            if (!besideInAir(q)) continue;
            // One call site per ray, so the tracer is inlined twice as before.
            float first = vlBodyAsk(litFirst ? p : q, toBody, litFirst, rng);
            if (first <= 0.0) continue;
            float second = vlBodyAsk(litFirst ? q : p, toBody, !litFirst, rng);
            if (second <= 0.0) {
                litFirst = !litFirst;
                continue;
            }
            shown += first * second;
        }
        light += vl.bodyColor.rgb * (phase * shown * dt * vl.air.x * vl.bodyDir.w);
    }

    // The lamps.
    vec3 lampLight = vec3(0.0);
    int lamps = min(vl.modes.x, 512);  // volumetric_light::kMaxLights
    float lampNegligible = kLampNegligibleTotal / float(max(lamps, 1));
    int lampSteps = clamp(int(vl.air.w + 0.5), 1, kMaxLampSteps);
    int lampRays = clamp(int(vl.camForward.w + 0.5), 1, lampSteps);
    for (int i = 0; i < lamps; ++i) {
        vec3 lp = vl.lights[i].positionEnd.xyz;
        float end = abs(vl.lights[i].positionEnd.w);
        // Where the ray runs inside its reach (volumetric_light::segmentThroughSphere).
        vec3 oc = eye - lp;
        float b = dot(oc, dir);
        float c = dot(oc, oc) - end * end;
        float disc = b * b - c;
        if (disc <= 0.0) continue;
        float s = sqrt(disc);
        float t0 = max(-b - s, 0.0);
        float t1 = min(-b + s, dist);
        if (t1 <= t0) continue;
        // The samples as dense as the glow is bright (volumetric_light::
        // glowSample): the glow comes out smooth, its edge the lamp's own
        // soft one, with no grain to blur into blotches (T436).
        float along = -b;
        float across = sqrt(max(dot(oc, oc) - b * b, 0.0));
        float core = vlGlowCore(end);
        float h = sqrt(across * across + core * core);
        float a0 = atan((t0 - along) / h);
        float a1 = atan((t1 - along) / h);
        // First every sample's glow, unshadowed: the samples cost a few
        // instructions each, the rays to the lamp nearly all of the time.
        float f[kMaxLampSteps];
        float total = 0.0;
        for (int k = 0; k < lampSteps; ++k) {
            float a = mix(a0, a1, (float(k) + offset) / float(lampSteps));
            float x = h * tan(a);
            float weight = (a1 - a0) * (h * h + x * x) / h;
            vec3 p = eye + dir * (along + x);
            f[k] = vlGlowFalloff(length(lp - p), end) * weight;
            total += max(f[k], 0.0);
        }
        if (!(total > 0.0)) continue;
        vec3 unshadowed = vl.lights[i].colorStart.rgb * (total / float(lampSteps) * vl.air.y);
        // A glow too faint to change the picture even unshadowed asks no
        // ray (volumetric_light::lampNegligible): it adds nothing, as if
        // its lamp were hidden - so it never lights what a ray would have
        // found shaded.
        if (max(max(unshadowed.r, unshadowed.g), unshadowed.b) < lampNegligible) continue;
        // Then whether the lamp is in sight: a ray from only some of the
        // samples (vl.camForward.w of them, every stride-th, which ones
        // moving from frame to frame and from lamp to lamp), their glow-
        // weighted share in sight standing for the whole stretch
        // (volumetric_light::lampRaysFor, lampGlowSeen). Where nothing shades the lamp
        // that is exact; at a shadow's edge in the air the history gathers
        // the other samples' rays over the next frames.
        // A count that does not divide the samples (3 or 5 of 8, the "VL lamp
        // rays" row) takes that many spread evenly from the same moving start
        // (volumetric_light::lampRaySample); one that does, every stride-th
        // as always, so 1, 2 and 4 ask the same samples in the same order.
        float turn = fract(offset + 0.38196601 * float(i));
        int stride = max(lampSteps / lampRays, 1);
        bool evenStride = lampSteps % lampRays == 0;
        int pick = int(turn * float(stride)) % stride;
        float asked = 0.0;
        float inSight = 0.0;
        for (int j = 0; j < lampRays; ++j) {
            int k = evenStride ? pick + j * stride
                               : min(int((float(j) + turn) * float(lampSteps) / float(lampRays)), lampSteps - 1);
            if (f[k] <= 0.0) continue;
            float a = mix(a0, a1, (float(k) + offset) / float(lampSteps));
            vec3 p = eye + dir * (along + h * tan(a));
            bool hidden = false;
#ifdef VL_TRACE
            if (vl.modes.z == 2) {
                // To a point of the flame or the glass, each sample its own:
                // a lamp has a size (rtLightRadius), and its housing's shadow
                // in the air a soft edge, as the traced lamps' shadows on the
                // ground have - not a hard wedge (T436).
                float sourceRadius = clamp(0.04 * end, 0.15, 0.5);
                float u1 = rtRandom(rng), u2 = rtRandom(rng), u3 = rtRandom(rng);
                float z = 1.0 - 2.0 * u1;
                float r = sqrt(max(1.0 - z * z, 0.0));
                float phi = 6.28318530718 * u2;
                vec3 target = lp + vec3(r * cos(phi), r * sin(phi), z) * (sourceRadius * pow(u3, 1.0 / 3.0));
                vec3 toTarget = target - p;
                float dT = length(toTarget);
                if (dT > 0.4) {
                    // Short of the lamp by its standoff, so its own lantern
                    // and the hand that holds it do not stop the ray; fixed
                    // lamps meet the fixtures by their faces turned toward
                    // the light only, as rt_trace's point light rays do.
                    rtSkipFixtures = int(vl.lights[i].storey.w + 0.5) != RT_LIGHT_KIND_UNIT &&
                                     vl.lights[i].storey.z > -0.5;
                    rtFixtureFacesOnly = true;
                    rtFixtureAllFaces = rtLampMeetsAllFaces(vl.lights[i].storey, RT_LIGHT_KIND_LAMP);
                    hidden = rtOccluded(p, toTarget / dT, dT - 0.35, rng);
                    rtFixtureAllFaces = false;
                    rtFixtureFacesOnly = false;
                    rtSkipFixtures = false;
                }
            } else
#endif
            if (vl.modes.z == 1) {
                hidden = depthOccluded(p, lp);
            }
            asked += f[k];
            if (!hidden) inSight += f[k];
        }
        // No sample asked (all of the picked ones without glow): nothing is
        // known of the lamp's sight, and it adds nothing this frame.
        if (!(asked > 0.0)) continue;
        lampLight += unshadowed * (inSight / asked);
    }
    light += vlLampCapped(lampLight, vl.air.y);

    // Up to ten times the scatter (the Debug Glow sliders at 1000 %): kept
    // finite and inside the half-float image's range (vlFinite).
    imageStore(uMarch, pixel, vec4(vlFinite(light), 1.0));
}
