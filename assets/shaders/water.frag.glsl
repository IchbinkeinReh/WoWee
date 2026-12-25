#version 460
// The ray traced water (water_rt.glsli), the only water this client draws
// itself: the rest is the client's liquid (WaterRenderer's client
// path). Built twice: as it is, through the software tracer, and with
// RT_HARDWARE through ray queries (water_rt_hw.frag.spv).
#ifdef RT_HARDWARE
#extension GL_EXT_ray_query : require
#endif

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
    vec4 playerPos;   // xyz = player world position, w = horizontal speed
    vec4 playerWake;  // xyz = trailing player position (springback reference)
    vec4 volumetricParams;  // x = on, y = near, z = 1 / ln(far / near), w = slices
    vec4 rtParams;          // z, w: the Debug Graphics split (rt_lighting.glsli's rtSplitOff)
    vec4 cameraFogColor;    // the camera's fog, its interior's blended in
    // Unread here; declared so the cascades below land where the renderer writes them.
    vec4 averagedDirectColor;
    vec4 averagedAmbientColor;
    vec4 windowLight;
    vec4 specularColor;
    // The shadow cascades (shadow_csm.glsli): the traced sun reads the units'
    // tile of them (rtwUnitsLit).
    mat4 cascadeMatrix[4];
    vec4 cascadeRect[4];
    vec4 cascadeTexel[4];
    vec4 cascadeInfo;
    // The irradiance probes (vk_frame_data.hpp, rt_gi.glsli) and the
    // lighting's strengths after them, as the surface shaders read them:
    // the traced water lights its hits and its body by the same ambient as
    // the ground drawn beside it (rtwAmbientAt).
    vec4 giVolume[2];
    vec4 giVolumeMod[2];
    vec4 giSky;
    vec4 giGround;
    vec4 giParams;
    vec4 rtTune;
    vec4 lightTune;
    vec4 rtTune2;
};

layout(set = 0, binding = 1) uniform sampler2DShadow uShadowMap;
layout(set = 0, binding = 2) uniform sampler3D uFogVolume;
layout(set = 0, binding = 4) uniform sampler2D uRtGiProbes;
#include "shadow_csm.glsli"

layout(push_constant) uniform Push {
    // The light's ramp for this liquid: rgb and alpha in the shallows, then in
    // the deep - ch14/ch15 with the ocean alphas for an ocean, ch16/ch17 with
    // the water alphas for the rest. A building's interior water, traced, has
    // its one colour in closeColor.
    vec4 closeColor;
    vec4 farColor;
    float waveAmp;
    float waveFreq;
    float waveSpeed;
    float liquidBasicType;
    vec2 screenSize;  // size of the target being drawn into
    vec2 depthRange;  // the camera's own near and far, for linearising SceneDepth
    float sceneValid; // 1 once the refraction capture holds a frame, 0 before it
    float lightColors; // 1: closeColor and farColor hold the light's ramp
    float interiorFog; // 1: a building's interior liquid, fogged as its rooms are; 2 of a group painted with its light (vertex colours)
    float pad2;        // > 0: physics waves, the wind in m/s (water_waves.glsli)
    // x 1: the shore waves (water_waves.glsli's evaluatePhysicalWavesShore)
    // and their surf (surfFoam), y how rough the weather makes the sea
    // (wave_spectrum::WeatherWaves' amplitudeScale, 1 calm); z the shortest
    // wave the physics waves keep in the normal for the weather, yards (0
    // in rain and storm), w how much of the hand-made detail normal goes on
    // them (wave_surface::WaveParams' normalMinWavelength and detail).
    vec4 shore;
    // x the physics waves' upper rung's share, y its wind, z the lower rung's
    // place (water_waves.glsli's pwWindBlend, wave_surface::WaveParams'
    // windUpperShare, windUpper and windRung).
    vec4 windBlend;
} push;

layout(set = 1, binding = 0) uniform WaterMaterial {
    vec4 waterColor;
    float waterAlpha;
    float shimmerStrength;
    float alphaScale;
    float bodyFloor;   // least the water's own colour shows, however shallow
};

layout(set = 2, binding = 0) uniform sampler2D SceneColor;
layout(set = 2, binding = 1) uniform sampler2D SceneDepth;
// Binding 2 was the planar reflection, gone with the enhanced water.
#include "water_frame.glsli"
// An interior liquid (the end of main): how fast its colour takes over with the
// depth along the view, per yard (the underwater fade's above); how far over the
// shore it fades in, yards; how much a wave's slope shades it; the most it mirrors.
const float RT_INTERIOR_ABSORB = 0.35;
const float RT_INTERIOR_SHORE = 0.4;
const float RT_INTERIOR_SLOPE = 1.0;
const float RT_INTERIOR_MIRROR = 0.6;

layout(location = 0) in vec3 FragPos;
layout(location = 1) in vec3 Normal;
layout(location = 2) in vec2 TexCoord;
layout(location = 3) in float WaveOffset;
layout(location = 4) in vec2 ScreenUV;
layout(location = 5) in vec2 WaveBase;
// The bed under this point (water.vert): x its depth, yz the way to the
// shallows, w its slope.
layout(location = 6) in vec4 BedInfo;
// The swash (water.vert, water.tese): x the level the waterline is raised
// by here, y how fast it changes, yards a second; 0 with the shore waves off.
layout(location = 7) in vec2 SwashInfo;

layout(location = 0) out vec4 outColor;

#include "water_waves.glsli"

// ============================================================
// Dual-scroll detail normals (multi-octave ripple overlay)
// ============================================================
float noiseValue(vec2 p);  // defined below; used to bend the wave fronts

// `amp` and `freq` scale the octaves' heights and closeness (the settings'
// Wave amplitude and Wave frequency; their slope goes as both).
vec3 dualScrollWaveNormal(vec2 p, float time, float amp, float freq) {
    // Three wave octaves at different angles, frequencies, and speeds.
    // Directions are non-axis-aligned to prevent visible tiling patterns.
    // Frequency increases and amplitude decreases per octave (standard
    // multi-octave noise layering for natural water appearance).
    vec2 d1 = normalize(vec2(0.86, 0.51));   // ~30° from +X
    vec2 d2 = normalize(vec2(-0.47, 0.88));  // ~118° (opposing cross-wave)
    vec2 d3 = normalize(vec2(0.32, -0.95));  // ~-71° (third axis for variety)
    float f1 = 0.19 * freq, f2 = 0.43 * freq, f3 = 0.72 * freq;  // spatial frequency (higher = tighter ripples)
    float s1 = 0.95, s2 = 1.73, s3 = 2.40;  // scroll speed (higher octaves move faster)
    float a1 = 0.22 * amp, a2 = 0.10 * amp, a3 = 0.05 * amp;  // amplitude (decreasing for natural falloff)

    vec2 p1 = p + d1 * (time * s1 * 4.0);
    vec2 p2 = p + d2 * (time * s2 * 4.0);
    vec2 p3 = p + d3 * (time * s3 * 4.0);

    // Bend the wave fronts. Each octave on its own is a pure cosine, which is a
    // set of infinitely long straight ridges - in perspective those read as
    // bright parallel lines running to the horizon, and the specular highlight
    // rides along each crest. Perturbing the phase with low-frequency noise
    // makes the crests wander, at the same wavelength, amplitude and speed. The
    // noise is much coarser than the waves, so it curves them rather than
    // roughening them.
    float warp = noiseValue(p * 0.018 + vec2(time * 0.015)) * 6.28318;
    float c1 = cos(dot(p1, d1) * f1 + warp);
    float c2 = cos(dot(p2, d2) * f2 + warp * 1.7);
    float c3 = cos(dot(p3, d3) * f3 + warp * 2.6);

    float dHx = c1 * d1.x * f1 * a1 + c2 * d2.x * f2 * a2 + c3 * d3.x * f3 * a3;
    float dHy = c1 * d1.y * f1 * a1 + c2 * d2.y * f2 * a2 + c3 * d3.y * f3 * a3;

    return normalize(vec3(-dHx, -dHy, 1.0));
}

// ============================================================
// GGX/Cook-Torrance BRDF
// ============================================================
float DistributionGGX(vec3 N, vec3 H, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH * NdotH;
    float denom = NdotH2 * (a2 - 1.0) + 1.0;
    return a2 / (3.14159265 * denom * denom + 1e-7);
}

float GeometrySmith(float NdotV, float NdotL, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    float ggx1 = NdotV / (NdotV * (1.0 - k) + k);
    float ggx2 = NdotL / (NdotL * (1.0 - k) + k);
    return ggx1 * ggx2;
}

vec3 fresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness) {
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

#define RT_SCENE_SET 3
// How deep the bed straight under the water is asked for (rtwDepthBelow),
// yards: past the shore's widest mask (shallowBand's 2.2).
const float RTW_SHORE_DEPTH_REACH = 3.0;
#define RT_SCENE_HAS_CONTENT (rtWater.w > 0.5)

// ============================================================
// Linearize depth
// ============================================================
// The depth is reversed (depth_convention.hpp): near at 1, far at 0.
float linearizeDepth(float d, float near, float far) {
    return near * far / (d * (far - near) + near);
}

// ============================================================
// Noise functions for foam
// ============================================================
float hash21(vec2 p) {
    return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453);
}

float hash22x(vec2 p) {
    return fract(sin(dot(p, vec2(269.5, 183.3))) * 43758.5453);
}

float noiseValue(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + vec2(1.0, 0.0));
    float c = hash21(i + vec2(0.0, 1.0));
    float d = hash21(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float fbmNoise(vec2 p, float time) {
    float v = 0.0;
    v += noiseValue(p * 3.0 + time * 0.3) * 0.5;
    v += noiseValue(p * 6.0 - time * 0.5) * 0.25;
    v += noiseValue(p * 12.0 + time * 0.7) * 0.125;
    return v;
}

// ============================================================
// Gradient (Perlin) noise + rotated fractal - for the magma/slime flow
// ============================================================
// Value noise (noiseValue above) samples a scalar per lattice point and
// interpolates it, so its features sit square on the integer grid and read as
// axis-aligned blocks up close - which is what made the slime motion look like
// tiles. Gradient noise instead interpolates a random gradient that is zero at
// each lattice point, so neighbouring cells blend through zero without the flat
// plateaus, and rotating every octave keeps the separate lattices from ever
// lining up. The result is a fractal flow rather than a grid of squares.
vec2 gradHash(vec2 p) {
    p = vec2(dot(p, vec2(127.1, 311.7)), dot(p, vec2(269.5, 183.3)));
    return -1.0 + 2.0 * fract(sin(p) * 43758.5453123);
}

float gradNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    float a = dot(gradHash(i + vec2(0.0, 0.0)), f - vec2(0.0, 0.0));
    float b = dot(gradHash(i + vec2(1.0, 0.0)), f - vec2(1.0, 0.0));
    float c = dot(gradHash(i + vec2(0.0, 1.0)), f - vec2(0.0, 1.0));
    float d = dot(gradHash(i + vec2(1.0, 1.0)), f - vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y) * 0.5 + 0.5;
}

// Same octave structure and value range as fbmNoise, but on gradient noise and
// with a small rotation between octaves so no two lattices align.
float fbmGrad(vec2 p, float time) {
    const mat2 R = mat2(0.80, -0.60, 0.60, 0.80);   // ~37° per octave
    float v = 0.0;
    v += gradNoise(p * 3.0 + time * 0.3) * 0.5;   p = R * p;
    v += gradNoise(p * 6.0 - time * 0.5) * 0.25;  p = R * p;
    v += gradNoise(p * 12.0 + time * 0.7) * 0.125;
    return v;
}

// Voronoi-like cellular noise for foam particles
// jitter parameter controls how much cell points deviate from grid centers
// (0.0 = regular grid, 1.0 = fully random within cell)
float cellularFoam(vec2 p, float jitter) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    float minDist = 1.0;
    for (int y = -1; y <= 1; y++) {
        for (int x = -1; x <= 1; x++) {
            vec2 neighbor = vec2(float(x), float(y));
            vec2 cellId = i + neighbor;
            // Jittered cell point - higher jitter = more irregular placement
            vec2 point = vec2(hash21(cellId), hash22x(cellId)) * jitter
                       + vec2(0.5) * (1.0 - jitter);
            float d = length(neighbor + point - f);
            minDist = min(minDist, d);
        }
    }
    return minDist;
}
float cellularFoam(vec2 p) { return cellularFoam(p, 1.0); }

// The air between the camera and this point, out of the fog volume: rgb is
// the light it scatters toward the camera, a how much of the point shows
// through it. See VolumetricFog.
vec4 fogVolumeAt(vec3 worldPos) {
    vec4 clip = projection * view * vec4(worldPos, 1.0);
    float depth = max(clip.w, 1e-4);
    vec2 uv = clip.xy / depth * 0.5 + 0.5;
    float slice = log(max(depth, volumetricParams.y) / volumetricParams.y) * volumetricParams.z;
    // Each slice holds the air up to its far edge, so a point is read half a
    // slice back from where it stands.
    return textureLod(uFogVolume, vec3(uv, slice - 0.5 / volumetricParams.w), 0.0);
}

// The zone's distance fog, then the air in front of it. The distance fog is the
// far haze the sky is painted to meet, so it goes on first; the volume is
// everything between the camera and that, sunlit shafts included.
// `distanceFog`: the zone's fog colour here. The fog colour this liquid is
// drawn into: an interior liquid's the camera's, its building's fog blended in,
// as the room around it is (wmo.frag's fogPass); the zone's otherwise.
vec3 waterFogColour() {
    return push.interiorFog > 0.5 ? cameraFogColor.rgb : fogColor.rgb;
}

vec3 applyFog(vec3 color, vec3 worldPos, float dist, vec3 distanceFog) {
    // Raised to fogColor.w: 1 before map 530, the later fog's exponent after.
    float fogFactor = pow(clamp((fogParams.y - dist) / (fogParams.y - fogParams.x), 0.0, 1.0), max(fogColor.w, 1.0));
    color = mix(distanceFog, color, fogFactor);
    if (volumetricParams.x > 0.5) {
        vec4 air = fogVolumeAt(worldPos);
        color = color * air.a + air.rgb;
    }
    return color;
}

#include "rt_gi.glsli"

// What the probes make of the zone's ambient at p for a surface facing n, as
// the drawn ground there gets it: their ratio against an open field over it
// (rt_lighting.glsli's rtGiRatio, without its debug views). 1 where the
// probes are off; outside their volume too, and toward its edge a blend of
// the two by the probes' cover (giAmbientRatio), so no line shows there.
vec3 rtwGiRatio(vec3 p, vec3 n) {
    if (giParams.x < 0.5) return vec3(1.0);
    vec4 e = giIrradiance(uRtGiProbes, giVolume[0], giVolumeMod[0], giVolume[1], giVolumeMod[1], p, n,
                          normalize(viewPos.xyz - p));
    float lift = texelFetch(uRtGiProbes, GI_EXPOSURE_TEXEL, 0).r;
    vec3 ratio = giAmbientRatio(e, giSky.rgb, giGround.rgb, n, giSky.w, giGround.w, giParams.z,
                                lift > 0.0 ? lift : 1.0, giParams.w);
    return mix(vec3(1.0), ratio, rtTune.w > 0.5 ? rtTune2.x : 1.0);
}

// The zone's ambient at p, as the drawn ground there gets it. Under a cave's
// roof the ground took the probes' and the traced water's hits did not.
vec3 rtwAmbientAt(vec3 p, vec3 n) { return ambientColor.rgb * rtwGiRatio(p, n); }
// This pixel's ambient at the surface, which the traced hits seen from it
// take too (water_rt.glsli's rtwLitHit): the probes asked once per pixel.
vec3 rtwHitAmbient = vec3(0.0);

#include "rt_gbuffer.glsli"

#include "rt_lamp_light.glsli"

// What the tracing makes of a room's painted light at the water's surface
// point p: the factor the apply pass scales a building's baked colour by
// (rt_apply.glsli) - the baked light's strength and the room's own light
// (rtInteriorShade: its lamps' light, down to the base where none reaches),
// held to the floor of the traced darkening (Minimum brightness) - for a
// floor facing up at p. The lamps are the ones that reach the room's water
// (rt_room_water::choose), each as the trace lights a floor with it
// (rt_trace.comp's point lights: its falloff, realistic or not, its wrap,
// and the fade of a light level with or under the floor), so the water at
// the shore takes the shade of the rock beside it. No lamp's shadow on the
// open surface. Read off the bed behind the water instead, the shade was
// the deep bed's, which the lamps do not reach: Booty Bay's lamplit cave
// drew its water at half its brightness. 1 where nothing is traced, or with
// the split's untraced side.
float rtwRoomShade(vec3 p) {
    if (rtParams.x < 0.5 || (rtParams.w > 0.0 && gl_FragCoord.x * rtParams.z >= rtParams.w)) return 1.0;
    float tuned = rtTune.w > 0.5 ? 1.0 : 0.0;
    float wrap = roomLampInfo.y;
    bool realistic = roomLampInfo.z > 0.5;
    int count = clamp(int(roomLampInfo.x + 0.5), 0, MAX_ROOM_LAMPS);
    vec3 point = vec3(0.0);
    for (int i = 0; i < count; ++i) {
        vec3 toLight = roomLampAt[i].xyz - p;
        float d = length(toLight);
        float end = roomLampAt[i].w;
        if (d >= end) continue;
        float rise = d > 1e-4 ? toLight.z / d : 1.0;
        // rt_trace's RT_FLOOR_FACE_FADE_LOW and _HIGH.
        float faceFade = d > 1e-4 ? smoothstep(-0.02, 0.10, rise) : 1.0;
        float ndl = d > 1e-4 ? (rise + wrap) / (1.0 + wrap) : 1.0;
        if (faceFade <= 0.0 || ndl <= 0.0) continue;
        float start = roomLampColour[i].a;
        float falloff = realistic ? rtLightFalloffRealistic(d, start, end) : rtLightFalloff(d, start, end);
        point += roomLampColour[i].rgb * (falloff * ndl * faceFade);
    }
    float room = rtInteriorShade(point, 1.0, mix(1.0, rtTune2.y, tuned), mix(1.0, rtTune2.z, tuned));
    return mix(1.0, lightTune.x, tuned) * max(room, rtSunRay.w);
}

#include "rt_sampling.glsli"
#ifdef RT_HARDWARE
#include "rt_trace_hw.glsli"
#else
#include "rt_trace_sw.glsli"
#endif
#include "water_rt.glsli"

// Rain on the traced water (rain_ripple.hpp, which holds these numbers and
// the ring): the surface cut into cells, one drop a cycle in each at a place
// and a moment of its own, falling in a cycle only while that cycle's draw
// lies under the rain's strength. Two layers of cells, offset and of
// different sizes, so the drops keep no grid. Slope only, as the swimmer's.
const float RAIN_CELL = 0.55;
const float RAIN_PERIOD = 0.9;
const float RAIN_MAX_RADIUS = 0.3;
const float RAIN_RING_WIDTH = 0.045;
const float RAIN_SECOND_LAYER = 0.73;
const float RAIN_RING_SLOPE = 0.35;
const float RAIN_FADE_NEAR = 25.0;
const float RAIN_FADE_FAR = 70.0;

float rainHash1(vec2 p) {
    p = fract(p * vec2(0.1031, 0.1030));
    p += dot(p, p.yx + 33.33);
    return fract((p.x + p.y) * p.x);
}

vec2 rainHash2(vec2 p) {
    vec3 q = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    q += dot(q, q.yzx + 33.33);
    return fract((q.xx + q.yz) * q.zy);
}

float rainRingSlope(float dist, float age) {
    float x = (dist - age * RAIN_MAX_RADIUS) / RAIN_RING_WIDTH;
    float fade = (1.0 - age) * (1.0 - age);
    return exp(-x * x) * sin(x * 3.0) * fade * RAIN_RING_SLOPE;
}

vec2 rainRippleTilt(vec2 p, float t, float strength) {
    vec2 tilt = vec2(0.0);
    for (int layer = 0; layer < 2; ++layer) {
        float cell = RAIN_CELL * (layer == 0 ? 1.0 : RAIN_SECOND_LAYER);
        vec2 offset = layer == 0 ? vec2(0.0) : vec2(17.31, 41.73);
        vec2 q = p / cell + offset;
        vec2 base = floor(q);
        for (int j = -1; j <= 1; ++j) {
            for (int i = -1; i <= 1; ++i) {
                vec2 c = base + vec2(float(i), float(j));
                float cycle = t / RAIN_PERIOD + rainHash1(c);
                float n = floor(cycle);
                float age = cycle - n;
                if (rainHash1(c + n * vec2(3.17, 7.73) + 0.5) >= strength) continue;
                vec2 at = (c + 0.15 + 0.7 * rainHash2(c + n * vec2(5.31, 1.97))) - offset;
                vec2 from = p - at * cell;
                float d = length(from);
                tilt -= (from / max(d, 0.001)) * rainRingSlope(d, age);
            }
        }
    }
    return tilt;
}

#include "water_interaction.glsli"

// Interactive water: the bow wave and the Kelvin wake of every trail near
// the pixel (see main), as a surface slope.
vec2 kelvinWake(vec2 at) {
    // Physics waves (swimWaveInfo.z = 1, the points' z their age in
    // seconds): every point of every trail an impulse (impulseRingTilt),
    // summed.
    if (swimWaveInfo.z > 0.5) {
        const float PHYS_REACH = 12.0;
        vec2 physTilt = vec2(0.0);
        int pcount = clamp(int(wakeBounds.w), 0, MAX_WAKE_POINTS);
        int pgroups = clamp(int(wakeBounds.x), 0, MAX_WATER_GROUPS);
        for (int g = 0; g < pgroups; ++g) {
            vec2 toGroup = at - wakeGroups[g].xy;
            if (dot(toGroup, toGroup) >= wakeGroups[g].z * wakeGroups[g].z) continue;
            int first = clamp(int(wakeGroups[g].w), 0, pcount);
            int end = g + 1 < pgroups ? clamp(int(wakeGroups[g + 1].w), first, pcount) : pcount;
            for (int i = first; i < end; ++i) {
                vec4 wp = wakePoints[i];
                vec2 from = at - wp.xy;
                if (dot(from, from) >= PHYS_REACH * PHYS_REACH) continue;
                float s = wp.w * WAKE_RING_STRENGTH * wakeRingFade(wp.z);
                if (s < 1e-4) continue;
                physTilt += impulseRingTilt(from, wp.z, 0.45, s);
            }
        }
        return physTilt;
    }
    const float KELVIN_REACH = 7.0;
    vec2 tilt = vec2(0.0);
    int count = clamp(int(wakeBounds.w), 0, MAX_WAKE_POINTS);
    int groups = clamp(int(wakeBounds.x), 0, MAX_WATER_GROUPS);
    for (int g = 0; g < groups; ++g) {
        int first = clamp(int(wakeGroups[g].w), 0, count);
        int end = g + 1 < groups ? clamp(int(wakeGroups[g + 1].w), first, count) : count;
        if (end - first < 1) continue;
        vec2 head = wakePoints[end - 1].xy;
        // The points' z is their age in seconds; the newest's, how long ago
        // the trail last moved on (wakeClassicFade, WAKE_CLASSIC_SPREAD).
        float headAge = wakePoints[end - 1].z;
        vec2 toHead = at - head;
        if (dot(toHead, toHead) >= KELVIN_REACH * KELVIN_REACH) continue;
        for (int i = first; i < end; ++i) {
            vec4 wp = wakePoints[i];
            float radius = 0.2 + length(head - wp.xy) / 3.0 + WAKE_CLASSIC_SPREAD * headAge;
            vec2 from = at - wp.xy;
            float d = length(from);
            float along = (d - radius) / 0.32;
            if (abs(along) > 3.0) continue;
            float crest = exp(-along * along) * sin(along * 3.2);
            float amp = wp.w * wakeClassicFade(wp.z) * 0.14 / (1.0 + 0.6 * radius);
            tilt -= (from / max(d, 0.01)) * crest * amp;
        }
        // The bow: a crest round the head, on the side it moves to.
        if (end - first >= 3) {
            vec2 fwd = head - wakePoints[end - 3].xy;
            float fl = length(fwd);
            if (fl > 0.05) {
                fwd /= fl;
                float d = length(toHead);
                float ahead = dot(toHead / max(d, 0.01), fwd);
                float along = (d - 0.55) / 0.22;
                float crest = exp(-along * along) * sin(along * 3.2);
                tilt -= (toHead / max(d, 0.01)) * crest * 0.2 * wakePoints[end - 1].w * bowFade(headAge) *
                        smoothstep(-0.3, 0.7, ahead);
            }
        }
    }
    return tilt;
}

// ============================================================
// Surf - the white water where the shore waves break
// ============================================================
// Out to SURF_FADE_NEAR yards the surf is drawn whole, fading out by
// SURF_FADE_FAR, as the wave detail does.
const float SURF_FADE_NEAR = 300.0;
const float SURF_FADE_FAR = 1200.0;
// The foam's colour: white, a little blue.
const vec3 SURF_ALBEDO = vec3(0.90, 0.95, 1.0);
// The least of the swash's rim surfFoam keeps, as a share of the sea's
// (shallow_water.hpp's kSurfRimFloor).
const float SURF_RIM_FLOOR = 0.6;

// How white the water is at `at` (0-1), from the shore waves there (`waves`,
// evaluatePhysicalWavesShore or evaluateGerstnerWavesShore), the bed under it
// (`bed`), the screen's depth there and the swash's front (main's
// shoreDepth, swashDepth), and how rough the weather is (`storm`, 1 calm).
// Three kinds: the breaking crests, white where the breaker index passes 1;
// the foam they leave behind, which thins to a lace and is gone before the
// next wave comes in, and thins out toward the beach; and the swash's line
// where the run-up turns. The foam left moves with the waves' shore phase,
// each wave's a pattern of its own.
float surfFoam(GerstnerResult waves, vec4 bed, vec2 at, float shoreDepth, float swashDepth, float rim, float time,
               float storm) {
    // A still pond's ripples make little surf; a lake's chop a thin rim of it,
    // the open sea's swell a great deal. A storm breaks the waves sooner and
    // whitens more of the water. (From 0.03 to 0.40 yards this left a lake
    // at the default 7 m/s - 0.13 yards - a fifth of its foam, which the
    // night took the rest of: no foam at any lake's shore.)
    float sea = smoothstep(0.01, 0.16, waves.seaHeight);
    if (sea <= 0.0) return 0.0;
    float rough = clamp(storm - 1.0, 0.0, 2.0);
    float breaker = waves.breaking * (1.0 + 0.15 * rough);
    float breaking = smoothstep(0.70, 1.0, breaker);
    float depth = bed.x;
    // The swash's line, where the screen's depth meets the run-up's front;
    // only on a shallow bed (not at a bridge's pier over deep water).
    float swashOff = (shoreDepth - swashDepth) / 0.07;
    float swash = exp(-swashOff * swashOff) * (1.0 - smoothstep(0.8, 1.6, depth));
    if (breaking <= 0.0 && swash <= 0.001) return 0.0;

    // Where this point is in the passing of the waves: the shore part's
    // phase in cycles since the last crest went by (0 as one passes, rising
    // toward 1 as the next comes in). Without a shore part (the hand-made
    // waves, a flat bed) there are no crests to follow, and the foam left
    // behind is kept, thinner, as a field that drifts.
    float shoreness = smoothstep(0.10, 0.40, waves.shoreWeight);
    float cycles = (1.5707963 - waves.shorePhase) / 6.2831853;
    float lag = fract(cycles);
    // The crests' and the swash's foam drift slowly with the water; it is
    // only the crests' place that the waves move.
    vec2 drift = at + vec2(time * 0.11, -time * 0.07);
    // The foam a wave leaves is a pattern of its own (one per wave, changed
    // as the last one's has all but gone, at lag 0.9), carried a yard and a
    // half shoreward over the wave's passing.
    float waveId = floor(cycles + 0.1);
    vec2 seed = vec2(hash21(vec2(waveId, 7.0)), hash22x(vec2(waveId, 3.0))) * 37.0;
    vec2 carried = at + bed.yz * (lag * 1.5) + seed;

    // The crests: high on the surface for the height the depth holds.
    float held = SW_GAMMA * max(depth, 0.05) * min(breaker, 1.0);
    float crest = smoothstep(0.10, 0.45, waves.waveHeight / max(held, 0.02));
    // The foam left behind: fresh as the crest passes, gone by the time the
    // next one comes, less of it toward the beach where the bore has spent
    // itself.
    float fresh = exp(-3.5 * lag) * (1.0 - smoothstep(0.60, 0.88, lag));
    float inner = mix(1.0, 0.35, smoothstep(1.3, 3.5, breaker));

    vec2 warp = vec2(noiseValue(drift * 0.6) - 0.5, noiseValue(drift * 0.6 + vec2(19.0)) - 0.5) * 1.4;
    float cells = cellularFoam((drift + warp) * 1.7);
    float fine = cellularFoam((drift - warp) * 4.3);
    float streaks = fbmNoise(drift * 0.21, time * 0.15);

    // The breaking crest is thick white, broken at its edges.
    float crestFoam = crest * breaking * (1.0 - smoothstep(0.35, 0.75, cells)) * smoothstep(0.20, 0.55, streaks);
    // The foam left: most of the water while fresh, thinning to the cells'
    // borders (a lace) as it goes.
    float leftCells = cellularFoam(carried * 1.7 + warp);
    float lace = smoothstep(0.55 - 0.45 * fresh, 0.70 - 0.45 * fresh, leftCells);
    float leftFoam = fresh * shoreness * lace;
    // Where there are no crests to follow, a thinner field that stays.
    float stayFoam = (1.0 - shoreness) * 0.35 * smoothstep(0.55, 0.70, cells);
    leftFoam = (leftFoam + stayFoam) * inner * breaking;
    // The swash's line: a fine, broken rim.
    float swashFoam = swash * rim * (1.0 - smoothstep(0.18, 0.42, fine)) * (0.6 + 0.4 * streaks);

    // The swash's rim is there on any open water, however small its waves
    // (SURF_RIM_FLOOR of it on a still pond): the water laps at every shore.
    // Held to the sea's share it went with it - at the wave slider's 50% a
    // lake's rim was a tenth of itself and no foam showed at any lake.
    float foam = max(max(crestFoam, leftFoam * 0.8) * sea, swashFoam * 0.9 * max(sea, SURF_RIM_FLOOR)) *
                 (1.0 + 0.4 * rough);
    return clamp(foam, 0.0, 0.95);
}

void main() {
    float time = fogParams.z;
    pwWindBlend = push.windBlend.xyz;
    // The short waves' variety for the weather (water_waves.glsli).
    pwVariety = push.pad2 > 0.0 ? pwVarietyFromDetail(push.shore.w) : 0.0;
    // Only the waves' slope is read here (the normal, the glint's hidden
    // slopes), and their height only by the surf where they break.
    pwHeightUnused = true;
    float basicType = push.liquidBasicType;

    // ============================================================
    // Magma / Slime - self-luminous flowing surfaces, skip water path
    // ============================================================
    if (basicType > 1.5) {
        float dist = length(viewPos.xyz - FragPos);
        vec2 flowUV = FragPos.xy;

        bool isMagma = basicType < 2.5;

        // Multi-octave flowing noise for organic lava/slime look. Gradient-noise
        // fractal (fbmGrad/gradNoise) rather than value noise (fbmNoise/
        // noiseValue): same scales, weights and scroll, but the flow reads as a
        // fractal instead of the axis-aligned squares the grid basis produced.
        float n1 = fbmGrad(flowUV * 0.06 + vec2(time * 0.02, time * 0.03), time * 0.4);
        float n2 = fbmGrad(flowUV * 0.10 + vec2(-time * 0.015, time * 0.025), time * 0.3);
        float n3 = gradNoise(flowUV * 0.25 + vec2(time * 0.04, -time * 0.02));
        float flow = n1 * 0.45 + n2 * 0.35 + n3 * 0.20;

        // Dark crust vs bright molten core
        vec3 crustColor, hotColor, coreColor;
        if (isMagma) {
            crustColor = vec3(0.15, 0.04, 0.01);   // dark cooled rock
            hotColor   = vec3(1.0, 0.45, 0.05);     // orange molten
            coreColor  = vec3(1.0, 0.85, 0.3);      // bright yellow-white core
        } else {
            crustColor = vec3(0.05, 0.15, 0.02);
            hotColor   = vec3(0.3, 0.8, 0.15);
            coreColor  = vec3(0.5, 1.0, 0.3);
        }

        // Three-tier color: crust → molten → hot core
        float crustMask = smoothstep(0.25, 0.50, flow);
        float coreMask  = smoothstep(0.60, 0.80, flow);
        vec3 color = mix(crustColor, hotColor, crustMask);
        color = mix(color, coreColor, coreMask);

        // Subtle pulsing emissive glow
        float pulse = 1.0 + 0.15 * sin(time * 1.5 + flow * 6.0);
        color *= pulse;

        // Emissive brightening for hot areas
        color *= 1.0 + coreMask * 0.6;

        color = applyFog(color, FragPos, dist, waterFogColour());
        outColor = vec4(color, 0.97);
        return;
    }

    // Derived from the render target, NOT from textureSize(SceneColor): the
    // refraction copy is kept at half resolution, so its size would put every
    // screen-space lookup at twice the intended UV.
    vec2 screenUV = gl_FragCoord.xy / max(push.screenSize, vec2(1.0));

    float dist = length(viewPos.xyz - FragPos);

    // --- Normal computation ---
    // The waves' normal taken here, where this pixel stood before they
    // moved it, not the vertices' normals blended across the triangle: the
    // liquid's grid is coarse, and blended its normal bent at every
    // triangle's edge - a straight crease the sun's or the moon's glint was
    // cut along, which crept over the lake as the waves ran (Stonebull
    // Lake at 22:00). The same waves, so the same normal at the vertices.
    // The physics waves (pad2 = the wind) give the normal every wave of the
    // spectrum, the short ones the vertex stage leaves out included.
    // With the shore waves on, the waves over the bed, as the vertex stage
    // has them.
    bool shoreWaves = push.shore.x > 0.5;
    // The physics waves' slope only down to the wave this pixel can show - a
    // few of its widths on the water - and, in calm weather, down to the
    // weather's shortest (push.shore.z): pwSlopeCutoff.
    if (push.pad2 > 0.0) {
        float footprint = max(length(dFdx(WaveBase)), length(dFdy(WaveBase)));
        pwSlopeCutoff = max(3.0 * footprint, push.shore.z);
    }
    GerstnerResult pixelWaves;
    if (shoreWaves) {
        pixelWaves = push.pad2 > 0.0
            ? evaluatePhysicalWavesShore(WaveBase, time, push.waveAmp, push.waveFreq, push.pad2, push.waveSpeed,
                                         0.0, 0.0, BedInfo)
            : evaluateGerstnerWavesShore(WaveBase, time, push.waveAmp, push.waveFreq, push.waveSpeed,
                                         push.liquidBasicType, BedInfo);
    } else {
        pixelWaves = push.pad2 > 0.0
            ? evaluatePhysicalWaves(WaveBase, time, push.waveAmp, push.waveFreq, push.pad2, push.waveSpeed, 0.0)
            : evaluateGerstnerWaves(WaveBase, time, push.waveAmp, push.waveFreq,
                                    push.waveSpeed, push.liquidBasicType);
    }
    // cross(binormal, tangent) faces down (flat: (0, 1, 0) x (1, 0, 0) is
    // (0, 0, -1)); turned over here, before anything is laid on it. Mixed as
    // it was with the detail normal, which faces up, the two all but cancelled:
    // the normal pointed down wherever the detail had less than half the say
    // - the physics waves in calm weather (a quarter of 0.55 of it), and every
    // water past the detail's fade - and the sun's and the moon's glint, which
    // needs the normal toward the light, was gone; where the detail had more,
    // the waves' tilt was reversed and the glint a blob by the shore. The
    // reflection's (waveN below) was turned over already.
    vec3 meshNorm = normalize(cross(pixelWaves.binormal, pixelWaves.tangent));
    if (meshNorm.z < 0.0) meshNorm = -meshNorm;
    // The vertex stage's (Normal) is the same at the vertices.
    vec3 detailNorm = dualScrollWaveNormal(FragPos.xy, time, rtWater2.z, rtWater2.w);
    // Wave detail is a scrolling pattern with a finite period. Held at full
    // strength to the horizon it does two things the eye picks up immediately:
    // the tiling repeats visibly, and the highlights land smaller than a pixel
    // and alias into shimmer. Fade the detail back toward the flat surface
    // normal with distance so what is left far away is a smooth sheet for the
    // fog to take, which is also where the specular sparkle goes quiet.
    float detailFade = 1.0 - smoothstep(250.0, 1400.0, dist);
    // On the physics waves, whose normal has the short waves already, only
    // the weather's share of it (push.shore.w): in calm weather its three
    // fixed crossing ripples were a second, regular chop over the wind's.
    if (push.pad2 > 0.0) detailFade *= push.shore.w;
    vec3 norm = normalize(mix(meshNorm, detailNorm, 0.55 * detailFade));

    // The swimmer's small waves (swim_wave.hpp): a ring going out from where
    // a hand or the body moved at the surface, slope only.
    vec2 swimTilt = vec2(0.0);
    // Clamped, not trusted, as the trail's below.
    int swimWaveCount = clamp(int(swimWaveInfo.x), 0, MAX_SWIM_WAVES);
    int swimGroupCount = clamp(int(wakeBounds.y), 0, MAX_WATER_GROUPS);
    for (int g = 0; g < swimGroupCount; ++g) {
        vec4 grp = swimWaveGroups[g];
        vec2 toGroup = FragPos.xy - grp.xy;
        if (dot(toGroup, toGroup) >= grp.z * grp.z) continue;
        int first = clamp(int(grp.w), 0, swimWaveCount);
        int end = g + 1 < swimGroupCount ? clamp(int(swimWaveGroups[g + 1].w), first, swimWaveCount) : swimWaveCount;
        for (int i = first; i < end; ++i) {
            vec4 w = swimWaves[i];
            vec2 fromWave = FragPos.xy - w.xy;
            // Physics waves: a stroke's deep-water rings (impulseRingTilt),
            // a hand's a quarter yard across.
            if (swimWaveInfo.z > 0.5) {
                swimTilt += impulseRingTilt(fromWave, w.z, 0.25, w.w * swimRingFade(w.z));
                continue;
            }
            float d = length(fromWave);
            float along = (d - (0.15 + w.z * 1.7)) / (0.28 + w.z * 0.25);
            float crest = exp(-along * along) * sin(along * 4.0);
            float slope = crest * w.w * 0.22 * swimRingFade(w.z);
            swimTilt -= (fromWave / max(d, 0.01)) * slope;
        }
    }
    // Rain's rings (rainRippleTilt), on the traced water and ocean seen from
    // above, near enough to show, and only where the rain reaches the
    // surface: one ray straight up, which the ground, the buildings and the
    // doodads stop (a roof, a bridge, the rock over a cave, a pavilion's or a
    // dock's boards - a doodad's, which the ground and the buildings alone
    // left out: the rings fell under a pavilion standing in a lake). A cutout
    // by its mask, as the sun's shadow takes it: a tent's cloth is one, and
    // let all the rain through; a canopy's gaps still do. Not a unit, nor on
    // a building's interior water, nor right of the Debug Graphics split.
    float rainStrength = rtWater2.y;
    if (rainStrength > 0.0 && rtWater.x > 0.5 && basicType < 1.5 && push.interiorFog < 0.5 &&
        viewPos.z > FragPos.z && dist < RAIN_FADE_FAR &&
        !(rtParams.w > 0.0 && gl_FragCoord.x * rtParams.z >= rtParams.w)) {
        uint rainRng = uint(gl_FragCoord.x) * 7919u + uint(gl_FragCoord.y) * 104729u;
        rtSkipUnits = true;
        bool covered = rtOccluded(FragPos + vec3(0.0, 0.0, 0.1), vec3(0.0, 0.0, 1.0), 150.0, rainRng);
        rtSkipUnits = false;
        if (!covered) {
            float rainNear = 1.0 - smoothstep(RAIN_FADE_NEAR, RAIN_FADE_FAR, dist);
            swimTilt += rainRippleTilt(FragPos.xy, time, rainStrength) * rainNear;
        }
    }
    // Interactive water (WoWee only, wakeBounds.z): a bow wave before each
    // trail's newest point and a V of waves behind it. Every point of a
    // trail sends out a ring that has spread a third as far as the trail
    // has gone on since the point was laid - the far-field wave of a body
    // moving over deep water, whose rings' envelope is Kelvin's wedge
    // (asin(1/3), 19.47 degrees either side), whatever the speed. Summed,
    // the rings of a crowd cross and interfere. From the trails' points
    // alone, each a stored event with its age: no wave state is kept.
    if (wakeBounds.z > 0.5) {
        swimTilt += kelvinWake(FragPos.xy);
    }
    norm = normalize(norm + vec3(swimTilt, 0.0));

    vec3 viewDir = normalize(viewPos.xyz - FragPos);
    vec3 ldir = normalize(-lightDir.xyz);
    float NdotV = max(dot(norm, viewDir), 0.001);
    float NdotL = max(dot(norm, ldir), 0.0);
    // The body's ambient as the ground at the surface gets it (rtwAmbientAt).
    // A building's traced interior water is drawn by its own branch below,
    // from the client's colour and the room's shade, which neither this nor
    // what comes through the surface reaches: no lookup there, and nothing
    // traced through it (unless the debug view shows what comes through).
    bool rtInteriorBranch = rtWater.x > 0.5 && basicType < 1.5 && push.interiorFog > 0.5 &&
                            !(rtParams.w > 0.0 && gl_FragCoord.x * rtParams.z >= rtParams.w);
    bool rtThroughUnused = rtInteriorBranch && !(rtWater.y > 1.5 && rtWater.y < 2.5);
    vec3 bodyAmbient = rtThroughUnused ? ambientColor.rgb : rtwAmbientAt(FragPos, vec3(0.0, 0.0, 1.0));
    rtwHitAmbient = bodyAmbient;

    // --- Schlick Fresnel ---
    const vec3 F0 = vec3(0.02);
    float fresnel = F0.x + (1.0 - F0.x) * pow(1.0 - NdotV, 5.0);

    // ============================================================
    // Refraction (screen-space from scene history)
    // ============================================================
    vec2 refractOffset = norm.xy * (0.02 + 0.03 * fresnel);
    vec2 refractUV = clamp(screenUV + refractOffset, vec2(0.001), vec2(0.999));
    // The capture is taken after the scene is drawn and before the water goes
    // over it, so it holds no water and has had no display post-processing
    // applied yet. That means a single sharp tap is correct: there is no
    // feedback loop to smear out, and no baked-in brightness to divide back off.
    vec3 sceneRefract = texture(SceneColor, refractUV).rgb;

    float sceneDepth = texture(SceneDepth, refractUV).r;

    // The camera's own planes, handed in rather than written out again here.
    //
    // This said 0.05 while the camera's near plane is 0.5, so every depth read
    // out of the buffer linearised to about a tenth of its real distance. The
    // shoreline masks are thresholds in yards - foam out to 1.8, the wet band
    // to 0.7 - and against a depth ten times too shallow they matched water far
    // out into the lake instead of a strip along its edge. What was left of the
    // boundary followed whatever the depth texture did at the lake bed's own
    // triangle edges, which is where the hard lines came from.
    float near = push.depthRange.x;
    float far = push.depthRange.y;
    float sceneLinDepth = linearizeDepth(sceneDepth, near, far);
    float waterLinDepth = linearizeDepth(gl_FragCoord.z, near, far);
    float depthDiff = max(sceneLinDepth - waterLinDepth, 0.0);

    // Convert screen-space depth difference to approximate vertical water depth.
    // depthDiff is along the view ray; multiply by the vertical component of
    // the view direction so grazing angles don't falsely trigger shoreline foam
    // on occluding geometry (bridges, posts) that isn't at the waterline.
    float verticalFactor = abs(viewDir.z);  // 1.0 looking straight down, ~0 at grazing
    float verticalDepth = depthDiff * max(verticalFactor, 0.05);

    // Shoreline masks use depth sampled straight down the pixel rather than
    // through the refraction offset. The refracted sample wanders with the wave
    // normal, and near the beach it lands on dry ground, so the depth it reports
    // collapses to nothing along wandering lines - which is where the foam and
    // wet sand were picking up hard tile-like edges. The refraction colour still
    // uses the offset sample; only the masks need a depth that stays put.
    float shoreLinDepth = linearizeDepth(texture(SceneDepth, screenUV).r, near, far);
    float shoreDepth = max(shoreLinDepth - waterLinDepth, 0.0) * max(verticalFactor, 0.05);

    // ============================================================
    // Beer-Lambert absorption
    // ============================================================
    vec3 absorptionCoeff = vec3(0.46, 0.09, 0.06);
    if (basicType > 0.5 && basicType < 1.5) {
        absorptionCoeff = vec3(0.35, 0.06, 0.04);
    }
    vec3 absorbed = exp(-absorptionCoeff * verticalDepth);

    // Underwater blue fog - geometry below the waterline fades to a blue haze
    // with depth, masking occlusion edge artifacts and giving a natural look.
    // The light's own water colours where it has them - they darken at night
    // and differ by zone - and the material's otherwise (magma, slime).
    bool lightRamp = push.lightColors > 0.5;
    vec3 underwaterFogColor = lightRamp ? push.farColor.rgb
                                        : waterColor.rgb * 0.5 + vec3(0.04, 0.10, 0.20);
    float underwaterFogFade = 1.0 - exp(-verticalDepth * 0.35);
    vec3 foggedScene = mix(sceneRefract, underwaterFogColor, underwaterFogFade);

    vec3 shallowColor = lightRamp ? push.closeColor.rgb : waterColor.rgb * 1.2;
    vec3 deepColor = lightRamp ? push.farColor.rgb : waterColor.rgb * vec3(0.3, 0.5, 0.7);
    float depthFade = max(1.0 - exp(-verticalDepth * 0.15), bodyFloor);
    vec3 waterBody = mix(shallowColor, deepColor, depthFade);

    // Whether the refraction capture holds a frame is a fact the renderer
    // knows, handed in as one. It used to be inferred per pixel from the
    // captured colour being brighter than 0.003, so every dark pixel in the
    // scene - a cave mouth, the night - flipped that pixel of water onto the
    // no-refraction path, and the two paths speckled against each other.
    bool hasSceneData = push.sceneValid > 0.5;

    // Animated caustic shimmer - only without refraction (refraction already provides movement)
    if (!hasSceneData) {
        float caustic1 = noiseValue(FragPos.xy * 1.8 + time * vec2(0.3, 0.15));
        float caustic2 = noiseValue(FragPos.xy * 3.2 - time * vec2(0.2, 0.35));
        float causticPattern = caustic1 * 0.6 + caustic2 * 0.4;
        vec3 causticTint = vec3(0.08, 0.18, 0.28) * smoothstep(0.35, 0.75, causticPattern);
        waterBody += causticTint;
    }

    vec3 refractedColor;
    if (hasSceneData) {
        refractedColor = mix(foggedScene * absorbed, waterBody, depthFade * 0.7);
        if (verticalDepth < 0.01) {
            float opticalDepth = 1.0 - exp(-dist * 0.004);
            refractedColor = mix(foggedScene, waterBody, opticalDepth * 0.6);
        }
    } else {
        // No refraction data - use lit water body with animated variation
        vec3 litWater = waterBody * (bodyAmbient * 0.8 + NdotL * lightColor.rgb * 0.6);
        float normalShift = dot(detailNorm.xy, vec2(0.5, 0.5));
        litWater += vec3(0.02, 0.06, 0.10) * normalShift;
        refractedColor = litWater;
    }

    vec3 litBase = waterBody * (bodyAmbient * 0.7 + NdotL * lightColor.rgb * 0.5);
    refractedColor = mix(refractedColor, litBase, clamp(depthFade * 0.3, 0.0, 0.5));

    // The ray traced water (water_rt.glsli): the reflection and what comes up
    // through the water traced at this pixel's wave normal, by Fresnel. From
    // under the surface the two trade places - the reflection goes down into
    // the water, what comes through comes from the air - and past the
    // critical angle all of it is reflection.
    // Water and ocean; magma and slime are opaque and keep their own look.
    // Right of the Debug Graphics split (a WoWee-only view), as without it.
    bool rtSplitRight = rtParams.w > 0.0 && gl_FragCoord.x * rtParams.z >= rtParams.w;
    bool rtOn = rtWater.x > 0.5 && basicType < 1.5 && !rtSplitRight;
    vec3 rtReflect = vec3(0.0);
    float rtFresnel = 0.0;
    // Whether the sun reaches this point of the surface, for its glint and
    // the light it scatters through the crests: with the tracing, one ray
    // toward it. Without, it is taken to (the water has no shadow map).
    float sunOnWater = 1.0;
    if (rtOn) {
        // Over a building's interior water this reuse is off: read off a capture
        // of the finished frame, unchecked, a mirror took the liquid and last
        // frame's reflection back in, patches with straight edges and trails as
        // the camera turned. Its mirror reads the capture only where that cannot
        // hold water (rtwMirrorSeen), and is the body past that.
        rtwScreenReuse = rtWater.y < 2.5 && push.interiorFog < 0.5;
        uint rng = uint(gl_FragCoord.x) * 1973u + uint(gl_FragCoord.y) * 9277u + uint(time * 60.0);
        // The wave normal, facing up (meshNorm is turned over above), with
        // the detail and the ripples on it: the shading's own.
        vec3 waveN = norm;
        // Under the water's plane, looking up at it.
        bool below = viewPos.z < FragPos.z;
        vec3 n = below ? -waveN : waveN;
        float cosI = max(dot(n, viewDir), 0.0);
        vec3 r = reflect(-viewDir, n);
        vec3 t = refract(-viewDir, n, below ? RTW_IOR : 1.0 / RTW_IOR);
        bool tir = dot(t, t) < 1e-6;
        rtFresnel = tir ? 1.0 : rtwFresnel(cosI);
        bool bedShown;
        // A hill or a house between the sun and the water: no glint. The
        // sun low behind Southshore's hill still laid its bright streak
        // over the bay in the hill's shade.
        // Toward the sun the land's shadows fall from, not the light's
        // direction: along that the ray met pines that shade nothing there,
        // and Thunder Bluff's pond lost its glint to them in hard-edged shards.
        vec3 sunRay = normalize(rtSunRay.xyz);
        if (!below && sunRay.z > 0.0) {
            sunOnWater = rtwSunThroughAir(FragPos, sunRay, false, rng);
        }
        // The shore's masks and the refraction's start by the bed straight
        // under this point (rtwDepthBelow), out to where they reach: the
        // screen's depth only says how deep the bed is where the view's ray
        // meets it. Not on a building's interior water, which has no shore.
        bool depthBelowKnown = false;
        if (!below && push.interiorFog < 0.5 && shoreDepth < RTW_SHORE_DEPTH_REACH) {
            float under = rtwDepthBelow(FragPos, RTW_SHORE_DEPTH_REACH, rng);
            shoreDepth = under >= 0.0 ? under : RTW_SHORE_DEPTH_REACH;
            depthBelowKnown = true;
        }
        if (!below) {
            // Not under the water's own plane: a wave can tip the mirror
            // past it.
            r.z = max(r.z, 0.02);
            rtReflect = rtwReflection(FragPos + n * 0.05, normalize(r), ldir, rng);
            if (!tir && !rtThroughUnused) {
                // Started under the bed, as a fixed step down from the surface does
                // where the water is thinner than it, the ray met nothing and the
                // pixel took all the water's own colour: a dark band along the shore.
                rtwUnfogFrame = true;
                vec4 traced = rtwRefraction(FragPos - n * min(0.05, 0.5 * shoreDepth), t, ldir, absorptionCoeff, litBase,
                                            rng, bedShown);
                rtwUnfogFrame = false;
                refractedColor = traced.rgb;
                // The water's own colour over the path by the bed's depth where
                // the trace met it, not by what the frame shows straight down:
                // that is a swimmer's body wherever one is under the surface,
                // and the water over it took the shallows' colour, lighter -
                // the submerged body drawn a second time, unbent, under the
                // bent one (Mulgore's Stonebull Lake at 19:30). The shore's
                // masks below go by the same depth.
                // The floor of the water's own colour below and the lamps' light
                // through the water likewise.
                vec3 bodyBase = litBase;
                if (rtwBedDepth >= 0.0) {
                    float bedFade = max(1.0 - exp(-rtwBedDepth * 0.15), bodyFloor);
                    bodyBase = mix(shallowColor, deepColor, bedFade) *
                               (bodyAmbient * 0.7 + NdotL * lightColor.rgb * 0.5 * sunOnWater);
                    refractedColor += (bodyBase - litBase) * (1.0 - exp(-absorptionCoeff * traced.a));
                    if (!depthBelowKnown) shoreDepth = max(shoreDepth, rtwBedDepth);
                    absorbed = exp(-absorptionCoeff * rtwBedDepth);
                }
                // A canal's or a building's water keeps the floor of its own
                // colour it has drawn without the tracing (bodyFloor): the
                // client draws it as its ramp colour at the river's alpha over
                // the bed, not as clear glass. Traced alone, a cave's shallow
                // pool showed its orange bed bare where the client shows the
                // pool's green (the Pools of Vision). A building's interior
                // water as the client draws it there: unlit, its ramp colour
                // whole.
                refractedColor = mix(refractedColor, push.interiorFog > 0.5 ? waterBody : bodyBase, bodyFloor);
            }
        } else {
            // The mirror of the water below, from the traced scene
            // (rtwFromBelow).
            rtwFromBelow = true;
            rtReflect = rtwRefraction(FragPos + n * 0.05, r, ldir, absorptionCoeff, litBase, rng, bedShown).rgb;
            rtwFromBelow = false;
            if (!tir) refractedColor = rtwReflection(FragPos - n * 0.05, t, ldir, rng);
        }
    }

    // ============================================================
    // Shoreline - wet sand and moving sediment
    // ============================================================
    // The last half metre of depth is where a beach reads as wet rather than
    // submerged: sand darkens and loses a little saturation, and light moving
    // on the surface throws slow banding across it. Both are keyed on depth, so
    // they exist only at the edge and leave open water untouched.
    // The surf front, as a depth contour that runs up the beach and back. Both
    // the wet sand and the foam key off this so they move together; the phase is
    // offset by low-frequency noise along the shore so one stretch breaks before
    // another rather than the whole shoreline pulsing as a ring.
    float swashPhase = sin(time * 0.55 + noiseValue(FragPos.xy * 0.12) * 6.28);
    float swashDepth = 0.30 + 0.18 * swashPhase;
    float swashRim = 1.0;
    // With the shore waves the water's edge itself runs up the beach and
    // back (the swash, SwashInfo: the surface is raised there, and the depth
    // under it is the moved surface's), so the rim rides at the edge: a
    // little wider and whiter while the water rushes up, a thin line as it
    // draws back, and the sand just left bare drains lighter under the film.
    if (push.shore.x > 0.5) {
        float uprush = 0.5 + 0.5 * SwashInfo.y / (abs(SwashInfo.y) + 0.03);
        swashDepth = mix(0.04, 0.16, uprush);
        swashRim = mix(0.55, 1.0, uprush);
    }

    float wetBand = 1.0 - smoothstep(0.0, 0.70, shoreDepth);
    float shallowBand = 1.0 - smoothstep(0.0, 2.20, shoreDepth);
    // How thoroughly the surf currently covers this point. Sand deeper than the
    // front is under the run-up and soaked; sand shallower has just been
    // uncovered and is draining, so it lightens as the water pulls back. Keying
    // the darkening on depth alone left the wet zone fixed while the water
    // visibly moved over it.
    float coveredness = smoothstep(swashDepth - 0.12, swashDepth + 0.08, shoreDepth);
    if (basicType < 1.5 && shallowBand > 0.001) {
        float sediment = noiseValue(FragPos.xy * 1.6 + time * vec2(0.10, 0.06)) * 0.6
                       + noiseValue(FragPos.xy * 3.4 - time * vec2(0.07, 0.13)) * 0.4;
        float banding = smoothstep(0.42, 0.78, sediment);
        refractedColor *= 1.0 + banding * 0.18 * shallowBand;
        float soak = wetBand * (0.42 + 0.58 * coveredness);
        refractedColor = mix(refractedColor,
                             refractedColor * vec3(0.62, 0.60, 0.56),
                             soak * 0.80);
    }


    // The surf where the shore waves break (surfFoam): it whitens the water
    // over what comes through and what it mirrors, roughens the glint and
    // hides what lies under it. Water and ocean on the ground's water only.
    float surf = 0.0;
    if (shoreWaves && basicType < 1.5 && push.interiorFog < 0.5 && dist < SURF_FADE_FAR) {
        surf = surfFoam(pixelWaves, BedInfo, WaveBase, shoreDepth, swashDepth, swashRim, time, push.shore.y) *
               (1.0 - smoothstep(SURF_FADE_NEAR, SURF_FADE_FAR, dist));
    }

    // ============================================================
    // GGX Specular
    // ============================================================
    // The glint is the sun's disc, or by night the moon's, mirrored in the
    // waves (rtGlint: toward the one in the sky, w how much of it is above
    // the horizon), not the zone's light direction: by night that is the
    // night's light, and the moon stood elsewhere. Where the traced scene
    // stands between the water and the body, none (one ray toward it, the
    // sun's own above when it is the sun).
    // The surface's own roughness (0.18), widened by the slopes of the waves
    // the normal leaves out (pixelWaves.hiddenSlope2: too short for the pixel,
    // or for the calm), which are under the pixel all the same: a mean square
    // slope adds to GGX's alpha squared. Dropped instead, the waves the glint
    // is made of were gone with them and the calm lake mirrored the sun as a
    // pane of glass, a point that showed nowhere the camera looked.
    float glintAlpha = sqrt(0.18 * 0.18 * 0.18 * 0.18 + pixelWaves.hiddenSlope2);
    float roughness = min(sqrt(glintAlpha), 0.6);
    if (surf > 0.0) roughness = mix(roughness, 0.6, surf);
    vec3 glintDir = normalize(rtGlint.xyz);
    float glintNdotL = max(dot(norm, glintDir), 0.0);
    vec3 halfDir = normalize(glintDir + viewDir);
    float D = DistributionGGX(norm, halfDir, roughness);
    float G = GeometrySmith(NdotV, glintNdotL, roughness);
    vec3 F = fresnelSchlickRoughness(max(dot(halfDir, viewDir), 0.0), F0, roughness);
    vec3 specular = (D * G * F) / (4.0 * NdotV * glintNdotL + 0.001) * lightColor.rgb * glintNdotL;
    specular = min(specular, vec3(2.0)) * rtGlint.w;
    if (rtOn && max(specular.r, max(specular.g, specular.b)) > 1.0 / 1024.0 && viewPos.z > FragPos.z) {
        float glintSeen = sunOnWater;
        if (dot(glintDir, normalize(rtSunRay.xyz)) < 0.9999) {
            uint glintRng = uint(gl_FragCoord.x) * 4721u + uint(gl_FragCoord.y) * 7537u;
            glintSeen = rtOccluded(FragPos + vec3(0.0, 0.0, 0.1), glintDir, 400.0, glintRng) ? 0.0 : 1.0;
        }
        specular *= glintSeen;
    }

    // Noise-based sparkle. Its features are far smaller than the wave detail, so
    // it aliases sooner - fade it out over the near half of the detail range,
    // otherwise flattening the normals just leaves the sparkle field behind as
    // the visible pattern.
    if (dist < 700.0) {  // where the fade below still leaves any of it
        float sparkleNoise = fbmNoise(FragPos.xy * 4.0 + time * 0.5, time * 1.5);
        float sparkle = pow(max(sparkleNoise - 0.55, 0.0) / 0.45, 3.0) * shimmerStrength * 0.10;
        specular += sparkle * lightColor.rgb * (1.0 - smoothstep(150.0, 700.0, dist)) * sunOnWater;
    }

    // ============================================================
    // Subsurface scattering
    // ============================================================
    float sssBase = pow(max(dot(viewDir, -ldir), 0.0), 4.0);
    float sss = sssBase * max(0.0, WaveOffset * 3.0) * 0.25;
    vec3 sssColor = vec3(0.05, 0.55, 0.35) * sss * lightColor.rgb * sunOnWater;

    // ============================================================
    // Combine - what comes through and the reflection, by Fresnel
    // ============================================================
    vec3 color = rtOn ? mix(refractedColor, rtReflect, rtFresnel) : refractedColor;
    color += specular + sssColor;

    // The lamps by the water: on the bed, through what the depth absorbs, and a
    // little off the surface. Without it a mount's glow lit the bank and
    // stopped dead at the water's edge.
    if (rtOn) {
        vec3 lamps = vec3(0.0);
        int lampCount = clamp(int(swimWaveInfo.y), 0, MAX_WATER_LAMPS);
        for (int i = 0; i < lampCount; ++i) {
            vec3 toLamp = waterLampAt[i].xyz - FragPos;
            float d = length(toLamp);
            float end = waterLampAt[i].w;
            if (d >= end) continue;
            float t = clamp((end - d) / max(end - waterLampColour[i].a, 0.01), 0.0, 1.0);
            lamps += waterLampColour[i].rgb * (t * t * (3.0 - 2.0 * t));
        }
        color += (refractedColor * absorbed * (1.0 - rtFresnel) + vec3(0.05)) * lamps;
    }

    float crest = smoothstep(0.5, 1.0, WaveOffset) * 0.04;
    color += vec3(crest);

    // The surf, lit as a rough white surface: by the sky and by the sun where
    // it reaches the water (sunOnWater).
    if (surf > 0.0) {
        float foamSun = max(ldir.z, 0.0) * mix(0.4, 1.0, sunOnWater);
        vec3 foamLit = SURF_ALBEDO * (ambientColor.rgb * 0.85 + lightColor.rgb * (0.25 + 0.75 * foamSun) * 0.75);
        color = mix(color, foamLit, surf);
    }

    // ============================================================
    // Wake froth - water churned up by something moving through it
    // Not gated on shoreDepth: wading happens wherever the water is shallow
    // enough to stand in, which is not only at the beach.
    // ============================================================
    float wakeFoam = 0.0;
    const float WAKE_FROTH_LIFE = 2.5;
    if (wakeBounds.w > 0.5) {
        // One cheap reject per trail keeps this off every other water pixel
        // on screen - a trail covers a few yards, the sheet covers miles.
        // Clamped, not trusted: an unmapped UBO would leave a garbage count
        // here and run this loop off the end of the array.
        int wakeCount = clamp(int(wakeBounds.w), 0, MAX_WAKE_POINTS);
        int wakeGroupCount = clamp(int(wakeBounds.x), 0, MAX_WATER_GROUPS);
        bool nearWake = false;
        for (int g = 0; g < wakeGroupCount; ++g) {
            vec4 grp = wakeGroups[g];
            vec2 toWake = FragPos.xy - grp.xy;
            if (dot(toWake, toWake) >= grp.z * grp.z) continue;
            nearWake = true;
            int first = clamp(int(grp.w), 0, wakeCount);
            int end = g + 1 < wakeGroupCount ? clamp(int(wakeGroups[g + 1].w), first, wakeCount) : wakeCount;
            for (int i = first; i < end; ++i) {
                vec4 wp = wakePoints[i];
                // The point's age (z, seconds) as a share of the froth's
                // life. Read as a share itself, the froth grew past its reach
                // and went negative after a second.
                float age = clamp(wp.z / WAKE_FROTH_LIFE, 0.0, 1.0);
                // Churn spreads as it dies, the way a disturbed patch does.
                float radius = mix(0.40, 1.45, age);
                float d = length(FragPos.xy - wp.xy);
                // Falls off from the centre out, with no plateau. A flat middle
                // is what made these read as painted discs rather than froth.
                float disc = 1.0 - smoothstep(0.0, radius, d);
                // Thinning away to nothing, with no edge in time: (1 - age)
                // squared, over WAKE_FROTH_LIFE.
                wakeFoam += disc * disc * wp.w * (1.0 - age) * (1.0 - age);
            }
        }
        if (nearWake) {
            wakeFoam = clamp(wakeFoam, 0.0, 1.0);

            if (wakeFoam > 0.002) {
                vec2 churnWarp = vec2(
                    noiseValue(FragPos.xy * 3.4 + time * 0.5) - 0.5,
                    noiseValue(FragPos.xy * 3.4 + vec2(23.0) - time * 0.44) - 0.5
                ) * 0.9;
                vec2 churnUV = FragPos.xy + churnWarp;

                // cellularFoam returns distance to the nearest cell point, so a
                // low threshold marks only the few pixels sitting on a point -
                // specks, which left the patch between them to be filled solid.
                // Thresholding across the middle of the range inverts that: most
                // of the patch is foam and the gaps between cells are the
                // texture, which is what aerated water actually looks like.
                float cells = cellularFoam(churnUV * 12.0 + time * vec2(0.25, -0.18));
                float cover = 1.0 - smoothstep(0.08, 0.38, cells);

                float fine = cellularFoam(churnUV * 29.0 - time * vec2(0.14, 0.30));
                cover = max(cover * 0.85, (1.0 - smoothstep(0.05, 0.22, fine)) * 0.5);

                // Clumping, so the trail thins and thickens along its length.
                cover *= 0.55 + 0.45 * noiseValue(churnUV * 2.2 + time * 0.35);

                wakeFoam *= cover;
                // Aerated water is lighter than the surface around it but it is
                // still water. Near-opaque white read as paint lying on top.
                wakeFoam = min(wakeFoam, 0.60);
                color = mix(color, vec3(0.86, 0.91, 0.95), wakeFoam);
            }
        }
    }

    // ============================================================
    // Wave crest foam (ocean only) - particle-based
    // ============================================================
    // Only on a crest: the mask is zero below half wave height, and the
    // cellular field it would multiply is the expensive part.
    if (basicType > 0.5 && basicType < 1.5 && push.waveAmp > 0.0 && WaveOffset > 0.5) {
        float crestMask = smoothstep(0.5, 1.0, WaveOffset);
        vec2 crestWarp = vec2(
            noiseValue(FragPos.xy * 1.8 + time * 0.1) - 0.5,
            noiseValue(FragPos.xy * 1.8 + vec2(53.0) + time * 0.07) - 0.5
        ) * 2.0;
        float crestCells = cellularFoam((FragPos.xy + crestWarp) * 6.0 + time * vec2(0.12, 0.08));
        float crestFoam = (1.0 - smoothstep(0.0, 0.18, crestCells)) * crestMask;
        float crestNoise = noiseValue(FragPos.xy * 3.0 - time * 0.3);
        crestFoam *= smoothstep(0.3, 0.6, crestNoise);
        color = mix(color, vec3(0.68, 0.78, 0.88), crestFoam * 0.30);
    }

    // ============================================================
    // Alpha and fog
    // ============================================================
    float baseAlpha = lightRamp
        ? mix(push.closeColor.a, push.farColor.a, depthFade)
        : mix(waterAlpha, min(1.0, waterAlpha * 1.5), depthFade);
    float alpha = mix(baseAlpha, min(1.0, baseAlpha * 1.3), fresnel) * alphaScale;
    alpha = clamp(alpha, 0.15, 0.92);
    // Wet sand is a band on the beach, not a film of water, so it needs enough
    // presence to darken what is under it.
    alpha = max(alpha, wetBand * 0.42 * smoothstep(0.0, 0.05, shoreDepth));
    alpha = max(alpha, wakeFoam * 0.55);
    alpha = max(alpha, surf * 0.9);
    // Dissolve the sheet before the water geometry runs out, so the ocean fades
    // into the horizon haze instead of ending on a hard line. This has to come
    // after the clamp - clamping afterwards restored the 0.15 floor and put the
    // edge straight back.
    // The traced water holds what lies under it already: drawn whole, but
    // for the last few hundredths of a yard at the shore, where the sheet's
    // edge would otherwise show as a line.
    if (rtOn) alpha = max(alpha, smoothstep(0.0, 0.08, shoreDepth));
    alpha *= smoothstep(2400.0, 600.0, dist);

    // The debug views: the reflection alone, or what comes through alone.
    if (rtOn && rtWater.y > 0.5) {
        outColor = vec4(rtWater.y < 1.5 || rtWater.y > 2.5 ? rtReflect : refractedColor, 1.0);
        return;
    }
    // A building's interior water is traced too, as one colour (closeColor, the
    // client's liquid averaged) that shows more the deeper the water is along
    // the view: shallow is the bed, deep is the colour. The bed is the frame
    // already there, as painted, by the same share: traced, a cave's bed was
    // bare and orange. The depth is by the capture's own camera, so the shore
    // keeps its place while the view turns. With no texture on it a wave shows
    // in the mirror and in the slope's shade. The mirror goes over the two by
    // Fresnel, written so that one blend gives each its share.
    if (rtOn && push.interiorFog > 0.5) {
        vec4 at = projection * view * vec4(FragPos, 1.0);
        vec2 atUV = at.xy / max(at.w, 0.1) * 0.5 + 0.5;
        float path = max(linearizeDepth(texture(SceneDepth, atUV).r, near, far) - at.w, 0.0);
        float share = 1.0 - exp(-path * RT_INTERIOR_ABSORB);
        // The client draws this colour unlit, and so does the tracing - but
        // in a room painted with its light (a group with vertex colours,
        // interiorFog 2) the tracing darkens the floor beside it by the
        // room's traced shade, and the water takes the same factor there
        // (rtwRoomShade), nothing else: Blackfathom's lake stood three times
        // as bright as the rock on its shore, a hard seam at the water's
        // edge. Where the room is lit as painted the factor is 1 and the
        // water the client's. A group without them is lit by the zone's
        // light, whose traced change is the occlusion, which a surface open
        // to the room does not have: the client's colour as it is.
        float roomShade = push.interiorFog > 1.5 ? rtwRoomShade(FragPos) : 1.0;
        vec3 body = push.closeColor.rgb * roomShade *
                    (1.0 + RT_INTERIOR_SLOPE * dot(norm.xy, normalize(viewDir.xy + 1e-4)));
        // From under the surface there is no mirror to show: the rays there
        // meet the bare bed.
        float f = viewPos.z < FragPos.z ? 0.0 : min(rtFresnel, RT_INTERIOR_MIRROR) * rtwReflectionSeen;
        float cover = 1.0 - (1.0 - share) * (1.0 - f);
        vec3 water = (body * (share * (1.0 - f)) + (f > 0.0 ? rtReflect : vec3(0.0)) * f) / max(cover, 1e-3);
        outColor = vec4(applyFog(water + specular, FragPos, dist, waterFogColour()),
                        cover * smoothstep(0.0, RT_INTERIOR_SHORE, path) * smoothstep(2400.0, 600.0, dist));
        return;
    }
    color = applyFog(color, FragPos, dist, waterFogColour());

    outColor = vec4(color, alpha);
}
