#version 450

// FSR 3 frame generation: the interface's own image laid over a copy of the
// frame, for a screenshot or the recording (Renderer::composeFrameGeneration-
// Capture). The image is premultiplied; the pipeline blends it so. Same size
// as the frame, sampled at its texel centres.

layout(location = 0) in vec2 TexCoord;
layout(location = 0) out vec4 FragColor;

layout(set = 0, binding = 0) uniform sampler2D interfaceImage;

void main() {
    FragColor = texture(interfaceImage, TexCoord);
}
