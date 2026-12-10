#version 450

// The strip's texture (the row's MsslTrgtArcTexture) in white, by each
// vertex's alpha; blend mode 3 adds it by its alpha, with that mode's alpha
// ref of 1.

layout(set = 1, binding = 0) uniform sampler2D uArc;

layout(location = 0) in vec2 vUV;
layout(location = 1) in float vAlpha;
layout(location = 0) out vec4 outColor;

void main() {
    vec4 texel = texture(uArc, vUV);
    float alpha = texel.a * vAlpha;
    if (alpha < 1.0 / 255.0) discard;
    outColor = vec4(texel.rgb, alpha);
}
