#version 450

// Skybox: one fullscreen triangle (as in fullscreen.vert) placed at depth 1.0,
// the far plane. Drawn after the opaque objects with depth test LESS_OR_EQUAL
// and no depth write, so it only fills pixels that nothing else covered, and
// transparent objects drawn after it still blend over it.
//
// Each corner carries the world-space direction its pixel looks along. The
// rasterizer interpolates it linearly, which is exact here: every corner has
// w = 1, and points on the far plane are an affine function of screen position.

layout(set = 0, binding = 0) uniform GlobalUbo {
    mat4 view;
    mat4 proj;
    // Only the members this shader needs. The offset is pinned by a
    // static_assert on GlobalUbo::iblParams in Uniforms.hpp.
    layout(offset = 768) vec4 iblParams;
} ubo;

layout(location = 0) out vec3 fragDirection;

void main() {
    vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    vec2 ndc = uv * 2.0 - 1.0;
    // z = w: depth exactly 1.0 after the divide.
    gl_Position = vec4(ndc, 1.0, 1.0);

    // Un-project the corner to a point on the far plane in view space...
    vec4 viewPoint = inverse(ubo.proj) * vec4(ndc, 1.0, 1.0);
    // ...and rotate it into world space. The camera's position does not matter:
    // the sky is infinitely far away, so only the view's rotation applies, and
    // the inverse of a rotation is its transpose.
    fragDirection = transpose(mat3(ubo.view)) * (viewPoint.xyz / viewPoint.w);
}
