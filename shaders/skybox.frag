#version 450

// Skybox: the environment's radiance in the direction this pixel looks, at the
// same intensity that lights the scene, so what reflects in a mirror sphere is
// what shows behind it. Written as linear HDR, like shader.frag; bloom and
// tone mapping happen later (composite.frag).

layout(set = 0, binding = 0) uniform GlobalUbo {
    mat4 view;
    mat4 proj;
    layout(offset = 768) vec4 iblParams;   // x = IBL intensity
} ubo;

layout(set = 2, binding = 4) uniform samplerCube texEnvironment;

layout(location = 0) in vec3 fragDirection;
layout(location = 0) out vec4 outColor;

void main() {
    // Implicit level of detail: where the direction changes faster than one
    // texel per pixel (a narrow window, a wide field of view), the sampler
    // moves to a smaller mip instead of aliasing.
    vec3 radiance = texture(texEnvironment, normalize(fragDirection)).rgb;
    outColor = vec4(radiance * ubo.iblParams.x, 1.0);
}
