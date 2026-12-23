#version 450 core
// GxBlend_Mod for the interface's own image under frame generation
// (imgui_blend.cpp). The image is a premultiplied layer the swap chain lays
// over the world: shown = C + (1 - A) * world. Multiplying all of it by m
// takes C * m (the colour blend, DST_COLOR) and 1 - A' = (1 - A) * m, which
// the alpha blend (ONE, ONE_MINUS_SRC_ALPHA) makes of this alpha, 1 - m:
// exact for a grey m, the channels' mean for a coloured one.
layout(location = 0) out vec4 fColor;
layout(set=0, binding=0) uniform sampler2D sTexture;
layout(location = 0) in struct { vec4 Color; vec2 UV; } In;
void main()
{
    vec3 m = (In.Color * texture(sTexture, In.UV.st)).rgb;
    fColor = vec4(m, 1.0 - (m.r + m.g + m.b) / 3.0);
}
