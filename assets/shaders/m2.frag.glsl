#version 450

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
    vec4 rtParams;
    vec4 cameraFogColor;  // the camera's fog, its interior's blended in
    // Unread here; declared so the cascades below land where the renderer writes them.
    vec4 averagedDirectColor;
    vec4 averagedAmbientColor;
    vec4 windowLight;
    vec4 specularColor;
    // The shadow cascades (shadow_csm.glsli); GPUPerFrameData ends with them.
    mat4 cascadeMatrix[4];
    vec4 cascadeRect[4];
    vec4 cascadeTexel[4];
    vec4 cascadeInfo;
    // The probe volume (rt_lighting.glsli); GPUPerFrameData ends with it.
    vec4 giVolume[2];
    vec4 giVolumeMod[2];
    vec4 giSky;
    vec4 giGround;
    vec4 giParams;
    vec4 rtTune;
    vec4 lightTune;
    vec4 rtTune2;
};

#include "rt_lighting.glsli"
#define TEXTURE_MIP_SCALE (lightColor.w)
#include "texture_filter.glsli"
#include "shadow_csm.glsli"
#include "model_light.glsli"

layout(set = 1, binding = 0) uniform sampler2D uTexture;
layout(set = 1, binding = 3) uniform sampler2D uTexture2;

layout(set = 1, binding = 2) uniform M2Material {
    int hasTexture;
    int alphaTest;
    int combiners;     // stage modes in bits 0-3 and 4-7, stage count in 8-9
    float unused1;     // was the colour key's threshold
    int unlit;
    int blendMode;
    float fadeAlpha;
    float unused4;     // was interiorDarken, always 0: the client has no such darkening
    float specularIntensity;
    float emissiveBoost;
    float tintR;
    float tintG;
    float tintB;
    int unused3;       // was a WoWee-only light-beam softening; kept for the layout
    int unused2;       // was a WoWee-only fire-card fade; kept for the layout
    int unfogged;      // material flag 0x2: the client draws it without fog
};

// The 3.3.5a client's M2 blends: 3 NoAlphaAdd and 4 Add add to the scene,
// 5 Mod and 6 Mod2x multiply it, 7 is plain alpha. A multiply's factors
// ignore alpha, and white (Mod) or mid-grey (Mod2x) leaves the scene as it is.
bool blendAdds() { return blendMode == 3 || blendMode == 4; }
bool blendMultiplies() { return blendMode == 5 || blendMode == 6; }

layout(set = 0, binding = 1) uniform sampler2DShadow uShadowMap;
layout(set = 0, binding = 2) uniform sampler3D uFogVolume;

layout(location = 0) in vec3 FragPos;
layout(location = 1) in vec3 Normal;
layout(location = 2) in vec2 TexCoord;
layout(location = 3) in vec2 TexCoord2;
// The instance's fade; lifted by 2 for an opaque or alpha key layer of a
// faded instance drawn blended in the transparent pass (fadeBlended), which
// blends by it instead of dithering.
layout(location = 5) in float vFadeAlphaIn;
layout(location = 6) flat in int vSkyMode;
layout(location = 7) flat in float vHighlight;
layout(location = 8) flat in vec4 vColorMul;
layout(location = 9) flat in int vInteriorLit;
layout(location = 10) flat in vec3 vInteriorAmbient;
layout(location = 11) flat in vec4 vInteriorDirect;
layout(location = 12) flat in float vDetailLit;
// The client's point lights summed at this vertex (m2.vert, m2_vertex_lights.hpp).
layout(location = 13) in vec3 vPointLight;

layout(location = 0) out vec4 outColor;

// The client's texture stages, as its Combiners_*.bls pixel programs apply
// them: each stage to the running colour, the vertex colour first. A batch's
// shader id names the program by its pair of modes. By mode, the colour op and
// the alpha op, which the exe's own fixed-function stand-ins share: 0 multiply,
// 1 multiply by two, 2 add, 3 keep the current, 4 Decal: the current over the
// texture by the current alpha, 5 Fade: the texture over the current by the
// vertex alpha.
const int kCombinerColorOp[8] = int[8](0, 0, 4, 2, 1, 5, 1, 2);
const int kCombinerAlphaOp[8] = int[8](3, 0, 3, 2, 1, 3, 3, 3);

vec3 combineRgb(int op, vec3 cur, float curA, vec3 tex, float diffA) {
    if (op == 0) return tex * cur;
    if (op == 1) return tex * cur * 2.0;
    if (op == 2) return tex + cur;
    if (op == 4) return cur * curA + tex * (1.0 - curA);
    if (op == 5) return tex * diffA + cur * (1.0 - diffA);
    return cur;
}

float combineA(int op, float cur, float tex, float diffA) {
    if (op == 0) return tex * cur;
    if (op == 1) return tex * cur * 2.0;
    if (op == 2) return tex + cur;
    if (op == 5) return tex * diffA + cur * (1.0 - diffA);
    return cur;
}

// The batch's textures over a diffuse of `d`, stage by stage.
vec4 combineStages(vec4 d, vec4 t0, vec4 t1) {
    int m0 = combiners & 7;
    vec4 cur = vec4(combineRgb(kCombinerColorOp[m0], d.rgb, d.a, t0.rgb, d.a),
                    combineA(kCombinerAlphaOp[m0], d.a, t0.a, d.a));
    if (((combiners >> 8) & 3) > 1) {
        int m1 = (combiners >> 4) & 15;
        if (m1 == 8) {
            // Combiners_Opaque_Mod2xNA_Alpha (0x8001): the second texture
            // doubled over the first where the first's alpha is clear.
            cur.rgb = mix(cur.rgb * t1.rgb * 2.0, cur.rgb, t0.a);
        } else if (m1 == 9) {
            // Combiners_Opaque_AddAlpha (0x8002): the second added by its alpha.
            cur.rgb += t1.rgb * t1.a;
        } else if (m1 == 10) {
            // Combiners_Opaque_AddAlpha_Alpha (0x8003): the same, lit, and only
            // where the first texture's alpha is clear.
            cur.rgb += t1.rgb * t1.a * (1.0 - t0.a) * d.rgb;
        } else {
            m1 &= 7;
            cur = vec4(combineRgb(kCombinerColorOp[m1], cur.rgb, cur.a, t1.rgb, d.a),
                       combineA(kCombinerAlphaOp[m1], cur.a, t1.a, d.a));
        }
    }
    return cur;
}

// 4x4 Bayer dither matrix (normalized to 0..1)
float bayerDither4x4(ivec2 p) {
    int idx = (p.x & 3) + (p.y & 3) * 4;
    float m[16] = float[16](
         0.0/16.0,  8.0/16.0,  2.0/16.0, 10.0/16.0,
        12.0/16.0,  4.0/16.0, 14.0/16.0,  6.0/16.0,
         3.0/16.0, 11.0/16.0,  1.0/16.0,  9.0/16.0,
        15.0/16.0,  7.0/16.0, 13.0/16.0,  5.0/16.0
    );
    return m[idx];
}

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
// `distanceFog`: the zone's fog colour, or the camera's for an interior group
// and what stands in one.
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

// How much of a colour applyFog lets through: it takes c to c * fogShare + the
// fog's own light. The ray traced lighting's G-buffer scales what it writes
// by it (rtSurfaceScale).
float fogShare(vec3 worldPos, float dist) {
    float share = pow(clamp((fogParams.y - dist) / (fogParams.y - fogParams.x), 0.0, 1.0), max(fogColor.w, 1.0));
    if (volumetricParams.x > 0.5) share *= fogVolumeAt(worldPos).a;
    return share;
}

// The whole depth of the fog volume at this point of the screen, for the sky:
// it lies behind everything, so it takes all the air there is.
vec4 fogVolumeSky(vec2 uv) {
    return textureLod(uFogVolume, vec3(uv, 1.0), 0.0);
}

void main() {
    const bool fadeBlended = vFadeAlphaIn > 1.5;
    const float vFadeAlpha = fadeBlended ? vFadeAlphaIn - 2.0 : vFadeAlphaIn;
    // In a G-buffer pipeline every fragment writes the G-buffer; what is not
    // lit as a surface of the tracing's writes none (rt_lighting.glsli).
    rtWriteGbuffer(rtSurfaceNone(), vec3(0.0));
    const int filterMode = textureFilterMode(viewPos.w);
    const vec4 tex0 = hasTexture != 0 ? textureFiltered(uTexture, TexCoord, filterMode) : vec4(1.0);
    const vec4 tex1 = ((combiners >> 8) & 3) > 1 ? textureFiltered(uTexture2, TexCoord2, filterMode) : vec4(1.0);
    // The batch's authored colour. A glow card is painted white and coloured
    // here - Orgrimmar's bonfire carries (1.0, 0.329, 0.0) - so without it
    // every fire in the world burns white. It is the diffuse the stages
    // combine over, with the light.
    //
    // The client takes the batch's colour and alpha every draw, so a track that
    // moves is sampled per frame and handed in per instance; otherwise the
    // material carries its one value.
    const bool batchAnimated = vColorMul.a >= 0.0;
    const vec3 tint = batchAnimated ? vColorMul.rgb : vec3(tintR, tintG, tintB);
    // The distance fade and the batch's own alpha together: what a blended
    // batch is drawn at, and the diffuse's alpha.
    const float batchFade = vFadeAlpha * (batchAnimated ? vColorMul.a : fadeAlpha);
    // The stages' alpha, and the same over the batch's alpha: what the alpha
    // reference (224/255 of the batch's alpha) is measured against.
    const float stageAlpha = combineStages(vec4(1.0, 1.0, 1.0, batchFade), tex0, tex1).a;
    vec4 texColor = vec4(1.0, 1.0, 1.0, stageAlpha / max(batchFade, 1e-6));
    // A batch whose alpha has run to zero is not drawn, whatever it blends
    // as: that is how a model hides a part for the length of a sequence.
    if (batchAnimated && vColorMul.a < 1.0 / 255.0) discard;

    // Original client sky M2s carry their authored colour and alpha, and are
    // taken as they are. They are camera-centered and unlit, and must not be
    // swallowed by world-distance fog.
    //
    // This used to sit below the three discards, which meant the sky was not
    // taken as it is. The alpha test in particular rescales alpha by its own
    // screen-space derivative:
    //
    //     float aGrad = fwidth(texColor.a);
    //     texColor.a = clamp((texColor.a - alphaCutoff) / max(aGrad, 0.001) ...
    //
    // fwidth is how fast alpha changes from one pixel to the next, so it
    // changes whenever the view does - and a nebula's alpha ramp is gentle,
    // which makes the divisor tiny and the result a hard edge. Turning the
    // camera moved that edge, so Hellfire's sky flickered while the view moved
    // and stood still when it did not, on its blended layers alone. The rescale
    // is for foliage cutouts, where a hard edge is the point.
    if (vSkyMode != 0) {
        // An opaque layer's alpha channel says nothing - it was never
        // blended - so only the fade is its alpha. That matters while the
        // sky crossfades between zones, when every layer is drawn blended.
        float skyAlpha = (blendMode == 0) ? 1.0 : texColor.a;
        // Behind all the air there is, as the procedural sky is. An
        // additive layer only loses what the air hides of it; the air's own
        // light is already in the layer it is added to.
        vec3 skyColor = combineStages(vec4(tint, batchFade), tex0, tex1).rgb;
        if (volumetricParams.x > 0.5) {
            vec4 clip = projection * view * vec4(FragPos, 1.0);
            vec4 air = fogVolumeSky(clip.xy / max(clip.w, 1e-4) * 0.5 + 0.5);
            skyColor = (blendAdds()) ? skyColor * air.a : skyColor * air.a + air.rgb;
        }
        if (blendMultiplies()) {
            skyColor = combineStages(vec4(vec3(blendMode == 5 ? 1.0 : 0.5), batchFade), tex0, tex1).rgb;
        }
        outColor = vec4(skyColor, skyAlpha * batchFade);
        return;
    }

    if ((vInteriorLit & 8) != 0) {
        // Ground cover, as DetailDoodad.bls draws it: one texture, lit by the
        // terrain's face normal under it and the terrain's colour there -
        // clamp(c11 + sat(N.L) x c12) x colour - and 0.7 + 0.3 x its shadow,
        // the colour's alpha (MCSH). Its alpha fades from 85% of
        // groundEffectDist to all of it by view depth (c9) and is tested
        // against 0x80.
        float depth = -(view * vec4(FragPos, 1.0)).z;
        float fadeDist = vInteriorDirect.w;
        float fade = fadeDist > 0.0 ? clamp((fadeDist - depth) / (0.15 * fadeDist), 0.0, 1.0) : 1.0;
        float alpha = tex0.a * fade;
        if (alpha < 128.0 / 255.0) discard;
        vec3 toSun = normalize(-lightDir.xyz);
        vec3 terrainN = normalize(vInteriorDirect.xyz);
        float nl = clamp(dot(terrainN, toSun), 0.0, 1.0);
        // Drawn into the G-buffer, with the traced terms neutral.
        RtLight rt = kGbuffer ? rtNeutral() : rtLightAt(FragPos);
        const vec3 ambientLit = rtAmbient(rt, ambientColor.rgb, FragPos, terrainN);
        vec3 light = min(ambientLit + nl * lightColor.rgb, vec3(1.0)) * vInteriorAmbient.rgb;
        // The ground's painted shadow under it, as strong as the terrain's
        // (ambientColor.w, terrain.frag).
        float shade = 1.0 - (1.0 - vDetailLit) * max(ambientColor.w, 0.0);
        if (shadowParams.x > 0.5) {
            // The shadow variants: the shadow map's light, no more than the
            // baked shadow lets through, and a face edge-on to the sun let
            // out of it by sat(|1.2 - |N.L||^4).
            // Offset along the terrain's normal, as the ground under it is.
            float mapLit = mix(1.0, csmShadow(uShadowMap, FragPos, terrainN,
                                              dot(terrainN, toSun), 0.0005), shadowParams.y);
            // The map alone, as on the ground under it (terrain.frag): the
            // baked mask beside it is a second, offline sun's shadows.
            // The edge-on lift for the map's shadow only (rtEdgeOnLift).
            shade = rtShadowEdgeOn(rt, mapLit, terrainN, toSun);
        } else {
            // No map: the traced shadow where there is one, as on the
            // ground under it, and the baked one where there is not. Not
            // lifted: the traced shadow has no acne to clear, and on the
            // grass of a field under a low light the lift took half of every
            // tree's and house's shadow back out.
            shade = mix(shade, rt.sun, rt.weight);
        }
        const float shadeScale = rtShadowScale(rt, shade);
        vec3 rgb = tex0.rgb * (light * shadeScale + rtPointLight(rt));
        rgb = applyFog(rgb, FragPos, depth, (vInteriorLit & 2) != 0 ? cameraFogColor.rgb : fogColor.rgb);
        outColor = vec4(rtGiDebug(rgb), alpha);
        if (kGbuffer) {
            // The traced terms as they will change it: all of it by the sun's
            // shadow, the occlusion inside the light's clamp, the point lights
            // on the texture.
            RtSurface s = rtSurfaceNone();
            s.normal = terrainN;
            s.map = shade;
            s.flags = RT_GB_VALID | RT_GB_SUN;
            s.g = tex0.rgb * light * shadeScale;
            rtSurfaceOcclusion(s, ambientLit, nl * lightColor.rgb, vec3(1.0));
            s.occY *= tex0.rgb * vInteriorAmbient.rgb * shadeScale;
            s.occE *= tex0.rgb * vInteriorAmbient.rgb * shadeScale;
            s.kp = tex0.rgb;
            rtSurfaceScale(s, vec3(fogShare(FragPos, depth)));
            rtWriteGbuffer(s, outColor.rgb);
        }
        return;
    }

    // The client's alpha reference: 224/255 of the batch's alpha for an alpha
    // key, which against an output alpha of texture times that same batch alpha
    // is the texture's alpha against 224/255, for every model alike: the client
    // draws a batch by its material.
    const float alphaCutoff = 0.8784314;
    if (alphaTest != 0) {
        // Screen-space sharpened alpha: rescale so the cutoff maps to the
        // texel boundary. With MSAA + alpha-to-coverage on the cutout
        // pipeline this dithers the edge band across samples, smoothing
        // leaf silhouettes instead of the old hard binary discard.
        float aGrad = fwidth(texColor.a);
        texColor.a = clamp((texColor.a - alphaCutoff) / max(aGrad, 0.001) * 0.5 + 0.5, 0.0, 1.0);
        if (texColor.a < 1.0 / 255.0) discard;
        // A faded layer with one sample (no alpha-to-coverage): cut where it
        // crosses half - the texture's alpha against the cutoff - and draw
        // the rest whole.
        if (kHardKey) {
            if (texColor.a < 0.5) discard;
            texColor.a = 1.0;
        }
    } else if (blendMode >= 2 && stageAlpha < 1.0 / 255.0) {
        // Every blended mode is alpha tested at 1/255 in the client: what is
        // fully transparent is not drawn at all, so it writes no depth.
        // Nothing is discarded for being dark: the client draws the batch by
        // its blend mode and never keys by colour.
        discard;
    }
    if (blendMode == 1 && texColor.a < 0.004) discard;

    // The vertex normal as it is, on either face: the client lights M2s per
    // vertex with the fixed-function light, which never knows which side of a
    // two-sided batch is showing.
    vec3 norm = normalize(Normal);

    vec3 ldir = normalize(-lightDir.xyz);

    // The game object highlight: the client sets the model's +0x18c..0x194 to
    // the light's ambient bytes, and the client adds that into the model's
    // ambient (+0x1ac) on top of the scene's.
    const vec3 highlightAmbient = vHighlight > 0.0
        ? round(clamp(ambientColor.rgb, 0.0, 1.0) * 255.0) / 255.0 : vec3(0.0);

    // The light the diffuse carries, which the stages then combine with, and
    // how the traced terms will change it (rt_gbuffer.glsli), in its units.
    vec3 light;
    RtSurface rtSurface = rtSurfaceNone();
    if (unlit != 0) {
        // No light: the client draws an unlit batch with the batch colour alone
        // and adds nothing.
        light = vec3(1.0);
    } else {
        // Drawn into the G-buffer, with the traced terms neutral. A layer of
        // a faded instance (fadeBlended) is in no G-buffer, so the trace has
        // no texel of its own: what lies within the distance match behind it
        // - the ground in its own shadow, seen from the sunny side - turned a
        // rock nearly black the moment its fade began. It takes no
        // traced term, as where nothing matches: lit as without the tracing,
        // the probes' ambient kept.
        RtLight rt = kGbuffer ? rtNeutral() : fadeBlended ? rtLightDebug(rtUntraced()) : rtLightAt(FragPos);
        // A game object takes its own light, as a unit does: the light at its
        // feet eased in, its direct light scaled in the terrain's baked shadow,
        // an interior floor's colour where it stands on one (16). A doodad of a
        // WMO interior group takes its MODD colour; any other doodad the zone's
        // (model_light.glsli).
        const bool worldObject = (vInteriorLit & 4) != 0;
        if ((vInteriorLit & 1) != 0) {
            light = modelBakedLight(rt, norm, vInteriorAmbient + highlightAmbient, vInteriorDirect.rgb,
                                    vInteriorDirect.w, (vInteriorLit & 16) != 0, rtSurface);
        } else {
            float shadow = 1.0;
            if (shadowParams.x > 0.5) {
                float nl = dot(norm, ldir);
                float bias = max(0.0005 * (1.0 - abs(nl)), 0.00005);
                shadow = csmShadow(uShadowMap, FragPos, norm, nl, bias);
                shadow = mix(1.0, shadow, shadowParams.y);
            }
            const vec3 ambient = (worldObject ? vInteriorAmbient : ambientColor.rgb) + highlightAmbient;
            const vec3 direct = worldObject ? vInteriorDirect.rgb : lightColor.rgb;
            light = modelZoneLight(rt, norm, FragPos, shadow, ambient, direct, rtSurface);
        }
        // A blended batch is drawn over the trace and reads the light the
        // surface behind it was given: by a light inside the model - a mage
        // portal's own glow - many times the light's colour, which burnt the
        // portal's picture to white. Held as the vertex programs hold
        // the point lights without the tracing (vPointLight, below): the sum
        // no more than 1, or the light without them where that is more.
        if (!kGbuffer && blendMode >= 2) {
            const vec3 points = (vInteriorLit & 1) != 0 ? rtPointLightOwn(rt) : rtPointLight(rt);
            const vec3 without = light - points;
            light = min(light, max(without, vec3(1.0)));
        }
    }
    // The client's M2 point lights outside the ray traced lighting: added to
    // what the zone or the room gives, and the sum held to 1 as the vertex
    // programs hold it - where that sum is already past 1 it is left as it
    // is. None under the tracing (the buffer holds none then) or unlit.
    if (unlit == 0) light = min(light + vPointLight, max(light, vec3(1.0)));
    vec3 result = combineStages(vec4(light * tint, batchFade), tex0, tex1).rgb;
    // The stages are affine in the diffuse: what multiplies the light on its
    // way through them multiplies the traced terms' part of it too.
    if (kGbuffer) {
        rtSurface.normal = norm;
        rtSurfaceScale(rtSurface, combineStages(vec4(tint, batchFade), tex0, tex1).rgb -
                                  combineStages(vec4(vec3(0.0), batchFade), tex0, tex1).rgb);
    }

    // The fog's distance is the view depth: every vertex program takes it from the
    // model-view matrix's z row (c33) into ((end - z) / (end - start))^exp (c30),
    // not the distance to the eye.
    float dist = -(view * vec4(FragPos, 1.0)).z;
    // The client's fog per blend mode: the world's fog for opaque, alpha key
    // and alpha; black for the adds, white for Mod and grey for Mod2x - the
    // colour that leaves the scene as it is - and none at all for an unfogged
    // material (flag 0x2). Mode 7 reads past the table's end and gets none.
    const bool fogOn = unfogged == 0 && blendMode != 7;
    const float fogFactor = pow(clamp((fogParams.y - dist) / (fogParams.y - fogParams.x), 0.0, 1.0), max(fogColor.w, 1.0));
    if (!fogOn) {
        // Drawn as it is.
    } else if (blendAdds()) {
        // Additive. Mixing toward the fog colour would give the card's black
        // corners the fog's colour, and additive then adds that to the scene -
        // the whole quad shows up as a lit rectangle hanging in the air, which
        // is what Orgrimmar's bonfire glow was doing to the wall behind it.
        // Distance can only take an additive contribution away, and so can
        // the air in front of it: its own light is already in the scene
        // behind the card.
        result *= fogFactor;
        if (volumetricParams.x > 0.5) result *= fogVolumeAt(FragPos).a;
    } else if (!blendMultiplies()) {
        // A multiply fogs toward its neutral colour, below with its output. In
        // a group of the camera's interior pass, the camera's fog colour.
        result = applyFog(result, FragPos, dist, (vInteriorLit & 2) != 0 ? cameraFogColor.rgb : fogColor.rgb);
        if (kGbuffer) rtSurfaceScale(rtSurface, vec3(fogShare(FragPos, dist)));
    }

    float outAlpha = stageAlpha;
    // Cutout materials output the sharpened coverage alpha computed above -
    // alpha-to-coverage turns it into per-sample coverage for smooth edges.
    // The distance fade, for a batch drawn with no blending to fade through.
    // Sixteen ordered steps against the fragment's own screen position: a tree
    // at the edge of the draw distance thins out rather than switching off,
    // and it reads the same at every sample count, where leaving the fade in
    // the coverage alone would give two steps at 2x MSAA and none with MSAA
    // off. Multiplying it into the coverage as well would take the leaf edges
    // with it, so the cutout keeps its own alpha.
    if (alphaTest != 0 && blendMode <= 1) {
        // Drawn blended (fadeBlended), as the client blends a faded model's
        // alpha key batches: the opaque pass's key as it is, which the faded
        // pipeline's alpha-to-coverage turns into the opaque pass's coverage,
        // and the fade as its blend constant (m2_fade_blend.hpp). Into the
        // blend itself, the thin end of the key's ramp - drawn solid by the
        // opaque pass - came out nearly clear.
        if (!fadeBlended) {
            if (vFadeAlpha <= bayerDither4x4(ivec2(gl_FragCoord.xy))) discard;
        }
        outAlpha = texColor.a;
    } else if (fadeBlended && blendMode <= 1) {
        // An opaque layer of a faded instance: covered whole, the fade the
        // blend constant.
        outAlpha = 1.0;
    }
    if (blendMultiplies()) {
        // The client draws a multiply unlit, with no diffuse and an emissive of
        // 1.0 (Mod) or 0.5 (Mod2x), whatever the alpha: Mod2x's doubling then
        // makes its net effect dst * texture.
        result = combineStages(vec4(vec3(blendMode == 5 ? 1.0 : 0.5), batchFade), tex0, tex1).rgb;
        if (fogOn) result = mix(vec3(blendMode == 5 ? 1.0 : 0.5019608), result, fogFactor);
        // The instance's fade - in at the edge of the draw distance, out as it
        // goes - has no alpha to work through in a multiply's factors: it
        // moves toward 1 (Mod) or 0.5 (Mod2x), which leave the scene as it is,
        // as the character shader's layers do. Without it these batches
        // popped on and off while the rest of the doodad faded.
        result = mix(vec3(blendMode == 5 ? 1.0 : 0.5019608), result, clamp(vFadeAlpha, 0.0, 1.0));
    } else if (blendMode == 3) {
        // NoAlphaAdd ignores alpha: the fade has to be in the colour.
        result *= vFadeAlpha;
    }
    outColor = vec4(rtGiDebug(result), outAlpha);
    rtWriteGbuffer(rtSurface, outColor.rgb);
}
