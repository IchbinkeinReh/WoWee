#version 450 core
// imgui_key.frag for the interface's own image under frame generation
// (imgui_blend.cpp): what passes the key covers what is under it.
layout(location = 0) out vec4 fColor;
layout(set=0, binding=0) uniform sampler2D sTexture;
layout(location = 0) in struct { vec4 Color; vec2 UV; } In;
void main()
{
    vec4 c = In.Color * texture(sTexture, In.UV.st);
    if (c.a < 224.0 / 255.0) discard;
    fColor = vec4(c.rgb, 1.0);
}
