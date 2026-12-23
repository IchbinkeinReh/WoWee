#version 450 core
// imgui_add.frag for the interface's own image under frame generation
// (imgui_blend.cpp): an opaque draw covers what is under it, so the layer is
// opaque there whatever the texture's alpha.
layout(location = 0) out vec4 fColor;
layout(set=0, binding=0) uniform sampler2D sTexture;
layout(location = 0) in struct { vec4 Color; vec2 UV; } In;
void main()
{
    fColor = vec4((In.Color * texture(sTexture, In.UV.st)).rgb, 1.0);
}
