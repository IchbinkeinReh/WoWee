#version 450

// The rain's share of the reactive mask a temporal upscaler reads
// (Weather::recordReactive): drawn again with the drops' and the splashes'
// own vertex shaders, in the motion pass, over the scene's depth (tested).
// A streak lives for a few frames and moves far between them, with no
// motion vector of its own - the pixel's vector is the ground's behind it -
// so without this the upscaler takes it for flicker and blends it away into
// its history. Marked by how much the drop changes the picture: Mod2x leaves
// mid grey alone, so the colour's distance from it, after the fog, is what
// it shows (weather.frag.glsl).

layout(set = 1, binding = 0) uniform sampler2D uTexture;

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;
layout(location = 2) in float vFog;

layout(location = 1) out float outReactive;

void main() {
    vec4 c = texture(uTexture, vUV) * vColor;
    if (c.a < 1.0 / 255.0) discard;
    vec3 shown = mix(vec3(0.5), c.rgb, vFog);
    vec3 change = abs(shown * 2.0 - 1.0);
    float strength = max(change.r, max(change.g, change.b));
    // A twentieth of the way from grey is already a streak that shows -
    // the rain's colour is near the grey - so that and more is marked
    // whole; AMD's advice for the mask: no more than 0.9.
    outReactive = clamp(strength * 20.0, 0.0, 1.0) * 0.9;
}
