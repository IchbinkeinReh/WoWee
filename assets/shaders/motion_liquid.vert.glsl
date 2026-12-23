#version 450
// A liquid's surface for the reactive mask (WaterRenderer::recordReactive):
// where it is in front of the scene, the upscaler leans on this frame. The
// waves are left out; the mask needs where the water is, not its shape.

layout(set = 0, binding = 0) uniform PerFrame {
    mat4 view;
    mat4 projection;
};

layout(location = 0) in vec3 aPos;

void main() {
    gl_Position = projection * view * vec4(aPos, 1.0);
}
