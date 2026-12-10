// Shared by the image-based lighting bake shaders (see Environment.hpp).
// Included with GL_GOOGLE_include_directive; CMake lists it as a dependency of
// every shader that includes it, so editing it recompiles them.

const float PI = 3.14159265359;

// The world direction through the centre of texel id.xy on cube face id.z, for
// faces `size` texels across. Vulkan uses OpenGL's cube map table: faces in
// the order +X, -X, +Y, -Y, +Z, -Z; on each face s runs along the listed axis
// and t runs *down* the image. Inverting that table gives these directions,
// where u and v are -1..1 across the face (v = -1 at the top row).
vec3 cubeDirection(uvec3 id, float size) {
    vec2 uv = (vec2(id.xy) + 0.5) / size * 2.0 - 1.0;
    float u = uv.x;
    float v = uv.y;
    vec3 d;
    switch (id.z) {
        case 0u: d = vec3( 1.0,   -v,   -u); break;  // +X
        case 1u: d = vec3(-1.0,   -v,    u); break;  // -X
        case 2u: d = vec3(   u,  1.0,    v); break;  // +Y
        case 3u: d = vec3(   u, -1.0,   -v); break;  // -Y
        case 4u: d = vec3(   u,   -v,  1.0); break;  // +Z
        default: d = vec3(  -u,   -v, -1.0); break;  // -Z
    }
    return normalize(d);
}

// Solid angle of one texel of a cube face `size` texels across, on average
// (the whole sphere, 4 pi steradians, shared by 6 * size^2 texels).
float cubeTexelSolidAngle(float size) {
    return 4.0 * PI / (6.0 * size * size);
}

// Point i of an n-point Hammersley set: i/n on one axis, the bit-reversed i
// (van der Corput radical inverse) on the other. Better spread than random
// numbers, so fewer samples give a smooth result, and deterministic, so a
// bake gives the same image every time.
float radicalInverse(uint bits) {
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;  // / 2^32
}

vec2 hammersley(uint i, uint n) {
    return vec2(float(i) / float(n), radicalInverse(i));
}

// Columns: tangent, bitangent, n. Turns a direction given around +Z into one
// around n.
mat3 basisAround(vec3 n) {
    vec3 up = abs(n.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    vec3 t = normalize(cross(up, n));
    vec3 b = cross(n, t);
    return mat3(t, b, n);
}

// GGX normal distribution, alpha = roughness^2 (same as shader.frag).
float distributionGGX(float NdotH, float alpha) {
    float a2 = alpha * alpha;
    float d = NdotH * NdotH * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d);
}

// A half vector around +Z drawn with probability D(h) * cos(theta_h): dense
// where GGX puts its microfacets, so samples go where the lobe has its weight.
vec3 importanceSampleGGX(vec2 xi, float alpha) {
    float a2 = alpha * alpha;
    float phi = 2.0 * PI * xi.x;
    float cosTheta = sqrt((1.0 - xi.y) / (1.0 + (a2 - 1.0) * xi.y));
    float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
    return vec3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
}
