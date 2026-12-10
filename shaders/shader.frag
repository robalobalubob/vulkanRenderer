#version 450

const uint MAX_LIGHTS = 8;

struct Light {
    vec4 positionAndType;
    vec4 directionAndRange;
    vec4 colorAndIntensity;
    vec4 spotParams;
};

layout(set = 0, binding = 0) uniform GlobalUbo {
    mat4 view;
    mat4 proj;
    mat4 lightSpaceMatrix;
    vec4 cameraPosition;
    vec4 ambientColor;
    vec4 debugView;
    uint lightCount;
    uint _pad0;
    uint _pad1;
    uint _pad2;
    Light lights[MAX_LIGHTS];
    vec4 iblParams;   // x = IBL intensity (0 = flat ambient), y = prefiltered max mip
} ubo;

// Boolean material properties (must match MaterialFlagBits in Uniforms.hpp)
const uint MATERIAL_FLAG_UNLIT      = 1u;
const uint MATERIAL_FLAG_ALPHA_MASK = 2u;
const uint MATERIAL_FLAG_COOK_TORRANCE = 4u;
const uint MATERIAL_FLAG_FLIP_BACK_FACE_NORMALS = 8u;
const uint MATERIAL_FLAG_NORMAL_MAP = 16u;

const float PI = 3.14159265359;

struct Material {
    vec4 baseColorFactor;
    vec4 emissiveAndCutoff;       // rgb = emissive, a = alpha cutoff
    vec4 specularAndShininess;    // rgb = specular color, a = shininess
    vec4 pbrFactors;              // metallic(x), roughness(y), normalScale(z), occlusionStrength(w)
    uvec4 flags;                  // x = MATERIAL_FLAG_* bitfield
};

layout(std430, set = 0, binding = 1) readonly buffer MaterialBuffer {
    Material materials[];
} materialBuffer;

layout(push_constant) uniform PushConstants {
    mat4 modelMatrix;
    uvec4 materialIndex;          // x = index into materialBuffer
} pushConstants;

layout(set = 1, binding = 0) uniform sampler2D texBaseColor;
layout(set = 1, binding = 1) uniform sampler2D texNormal;
layout(set = 1, binding = 2) uniform sampler2D texMetallicRoughness;
layout(set = 1, binding = 3) uniform sampler2D texOcclusion;
layout(set = 1, binding = 4) uniform sampler2D texEmissive;

layout(set = 2, binding = 0) uniform sampler2DShadow texShadowMap;
// Image-based lighting (see Environment.hpp). Black 1x1 fallbacks until an
// environment is baked; only read when ubo.iblParams.x > 0.
layout(set = 2, binding = 1) uniform samplerCube texIrradiance;
layout(set = 2, binding = 2) uniform samplerCube texPrefiltered;
layout(set = 2, binding = 3) uniform sampler2D texBrdfLut;

layout(location = 0) in vec3 fragColor;
layout(location = 1) in vec3 fragWorldPosition;
layout(location = 2) in vec3 fragWorldNormal;
layout(location = 3) in vec2 fragTexCoord;
layout(location = 4) in vec3 fragWorldTangent;
layout(location = 5) in vec3 fragWorldBitangent;

layout(location = 0) out vec4 outColor;

// This shader writes linear HDR radiance into a float target. Tone mapping
// (ACES) happens later in composite.frag, and the sRGB swapchain applies gamma
// encoding on write, so nothing here may tone-map or gamma-correct.

float calculateShadow(vec3 worldPos, vec3 geomNormal, vec3 lightDir) {
    // debugView.y: 1.0 = shadows enabled
    if (ubo.debugView.y < 0.5) return 1.0;

    // The shadow map is refitted to the scene every frame, so its texel size
    // and depth range change with the scene. Both biases below are therefore
    // set in shadow texels, measured from the matrix, not as fixed numbers.
    // The light projection is orthographic: row 0 scales world units to NDC x
    // (2 / box width), and row 2 scales them to depth (1 / depth range).
    mat4 M = ubo.lightSpaceMatrix;
    float texelWorld = 2.0 / (length(vec3(M[0][0], M[1][0], M[2][0])) *
                              float(textureSize(texShadowMap, 0).x));
    float depthPerWorld = length(vec3(M[0][2], M[1][2], M[2][2]));

    // Normal offset: look the shadow up from a point pushed off the surface,
    // further where the light grazes it. A texel covers a patch of surface
    // whose depth varies across it by up to texel * tan(angle), and pushing
    // along the normal clears that, where a pure depth bias would have to be
    // large enough to detach shadows from their casters.
    float cosTheta = clamp(dot(geomNormal, lightDir), 0.0, 1.0);
    float sinTheta = sqrt(1.0 - cosTheta * cosTheta);
    vec3 offsetPos = worldPos + geomNormal * texelWorld * (0.5 + 1.5 * sinTheta);
    vec4 lightSpacePos = M * vec4(offsetPos, 1.0);

    // Orthographic, so w is 1; divide anyway in case that ever changes
    vec3 projCoords = lightSpacePos.xyz / lightSpacePos.w;

    // Transform from [-1,1] to [0,1] UV space (depth is already 0..1)
    projCoords.xy = projCoords.xy * 0.5 + 0.5;

    // Fragments outside the shadow map are lit (border color = white handles this,
    // but explicit check avoids edge artifacts)
    if (projCoords.x < 0.0 || projCoords.x > 1.0 ||
        projCoords.y < 0.0 || projCoords.y > 1.0 ||
        projCoords.z > 1.0) {
        return 1.0;
    }

    // A small constant depth bias on top, one texel's worth
    float biasedDepth = projCoords.z - depthPerWorld * texelWorld;

    // 3x3 PCF (percentage-closer filtering) for softer shadow edges
    float shadow = 0.0;
    vec2 texelSize = 1.0 / textureSize(texShadowMap, 0);
    for (int x = -1; x <= 1; x++) {
        for (int y = -1; y <= 1; y++) {
            vec2 offset = vec2(x, y) * texelSize;
            // sampler2DShadow: texture() returns comparison result [0,1]
            shadow += texture(texShadowMap, vec3(projCoords.xy + offset, biasedDepth));
        }
    }
    shadow /= 9.0;

    return shadow;
}

// ============================================================================
// Cook-Torrance microfacet BRDF (metallic-roughness, as in glTF)
//
//   f = kD * albedo / PI  +  D * G * F / (4 * NdotL * NdotV)
//
// D: how many microfacets face the half vector (GGX / Trowbridge-Reitz)
// G: how many of those are neither shadowed nor masked (Smith, Schlick-GGX)
// F: how much light a facet reflects rather than refracts (Schlick's Fresnel)
// ============================================================================

float distributionGGX(float NdotH, float alpha) {
    float a2 = alpha * alpha;
    float d = NdotH * NdotH * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d);
}

// Schlick-GGX for one direction. k = (roughness + 1)^2 / 8 is the remapping
// Karis (UE4, 2013) recommends for analytic lights; it keeps very smooth
// surfaces from going "hot" at grazing angles.
float geometrySchlickGGX(float NdotX, float k) {
    return NdotX / (NdotX * (1.0 - k) + k);
}

float geometrySmith(float NdotV, float NdotL, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return geometrySchlickGGX(NdotV, k) * geometrySchlickGGX(NdotL, k);
}

vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Fresnel for light arriving from the whole hemisphere (Lagarde 2011): a rough
// surface's microfacets face many ways, so its grazing-angle reflectance never
// reaches 1. Used for environment lighting only, where there is no single
// half vector to evaluate Fresnel at.
vec3 fresnelSchlickRoughness(float NdotV, vec3 F0, float roughness) {
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
}

vec3 getNormal(float normalScale) {
    vec3 N = normalize(fragWorldNormal);
    vec3 T = normalize(fragWorldTangent);
    vec3 B = normalize(fragWorldBitangent);
    mat3 TBN = mat3(T, B, N);

    // Sample normal map and decode from [0,1] to [-1,1]
    vec3 tangentNormal = texture(texNormal, fragTexCoord).rgb * 2.0 - 1.0;

    // Apply normal scale to the XY components
    tangentNormal.xy *= normalScale;
    tangentNormal = normalize(tangentNormal);

    return normalize(TBN * tangentNormal);
}

void main() {
    Material material = materialBuffer.materials[pushConstants.materialIndex.x];

    // Sample textures
    vec4 texColor = texture(texBaseColor, fragTexCoord);
    vec3 baseColor = fragColor * material.baseColorFactor.rgb * texColor.rgb;
    float alpha = material.baseColorFactor.a * texColor.a;

    if ((material.flags.x & MATERIAL_FLAG_ALPHA_MASK) != 0u &&
        alpha < material.emissiveAndCutoff.a) {
        discard;
    }

    // Points, lines and curves have no surface normal to light, so the drawing
    // colour is the final colour: emissive * vertex colour (exactly one of the
    // two is white). Tone mapping still applies in the composite pass, so an
    // unlit white line matches a fully lit white surface instead of overshooting it.
    if ((material.flags.x & MATERIAL_FLAG_UNLIT) != 0u) {
        outColor = vec4(fragColor * material.emissiveAndCutoff.rgb, alpha);
        return;
    }

    // PBR material factors from textures and the material buffer
    float metallic = material.pbrFactors.x;
    float roughness = material.pbrFactors.y;
    float occlusionStrength = material.pbrFactors.w;

    // Sample metallic-roughness texture (glTF convention: G=roughness, B=metallic)
    vec4 mrSample = texture(texMetallicRoughness, fragTexCoord);
    roughness *= mrSample.g;
    metallic *= mrSample.b;

    // Sample occlusion texture (R channel)
    float occlusion = texture(texOcclusion, fragTexCoord).r;

    // Sample emissive texture
    vec3 emissiveTexColor = texture(texEmissive, fragTexCoord).rgb;
    vec3 emissive = material.emissiveAndCutoff.rgb * emissiveTexColor;

    // Get normal (with normal mapping)
    vec3 normal = (material.flags.x & MATERIAL_FLAG_NORMAL_MAP) != 0u
        ? getNormal(material.pbrFactors.z)
        : normalize(fragWorldNormal);
    // A double-sided surface seen from behind is lit as its back side (glTF rule).
    // Reversing N after the TBN is the same as reversing T, B and N first.
    if ((material.flags.x & MATERIAL_FLAG_FLIP_BACK_FACE_NORMALS) != 0u && !gl_FrontFacing) {
        normal = -normal;
    }

    // --- Debug views (bypass lighting) ---
    if (ubo.debugView.x > 1.5) {
        outColor = vec4(normal * 0.5 + 0.5, 1.0);
        return;
    }

    if (ubo.debugView.x > 0.5) {
        // Unlit: raw linear color (now tone-mapped by the composite pass like everything else)
        outColor = vec4(baseColor + emissive, alpha);
        return;
    }

    // --- Lit shading ---
    // Two lighting models share the light loop: Cook-Torrance (physically
    // based, the default) and Blinn-Phong (kept for RD scenes, whose format
    // specifies Phong-style shaders). MATERIAL_FLAG_COOK_TORRANCE picks one.
    bool cookTorrance = (material.flags.x & MATERIAL_FLAG_COOK_TORRANCE) != 0u;

    vec3 viewDir = normalize(ubo.cameraPosition.xyz - fragWorldPosition);

    // Metals have no diffuse body: their colour is all in the specular reflection.
    vec3 effectiveDiffuseColor = baseColor * (1.0 - metallic);

    // Blinn-Phong inputs
    vec3 specColor = material.specularAndShininess.rgb;
    float shininess = max(material.specularAndShininess.a, 1.0);
    vec3 effectiveSpecColor = mix(specColor, baseColor, metallic);
    float effectiveShininess = max(shininess * max(1.0 - roughness, 0.01), 1.0);

    // Cook-Torrance inputs.
    // F0 is the reflectance looking straight at the surface: about 4% for
    // dielectrics (plastic, paint, stone), the base colour itself for metals.
    vec3 F0 = mix(vec3(0.04), baseColor, metallic);
    // Clamp roughness away from 0: a perfect mirror lit by a point light gives
    // a one-pixel spike of enormous value, which bloom turns into fireflies.
    float perceptualRoughness = clamp(roughness, 0.045, 1.0);
    // alpha = roughness^2 makes the roughness slider perceptually even
    // (Burley, Disney 2012).
    float alphaRoughness = perceptualRoughness * perceptualRoughness;
    float NdotV = max(dot(normal, viewDir), 1e-4);

    vec3 ambient;
    if (cookTorrance && ubo.iblParams.x > 0.0) {
        // Image-based lighting, split sum (see Environment.hpp). The maps hold
        // radiance, so no pi appears: a white Lambertian surface under a uniform
        // environment of radiance L reflects exactly L.
        vec3 F = fresnelSchlickRoughness(NdotV, F0, perceptualRoughness);
        vec3 kD = vec3(1.0) - F;   // what the surface does not reflect is diffused
        vec3 diffuse = kD * effectiveDiffuseColor * texture(texIrradiance, normal).rgb;

        vec3 R = reflect(-viewDir, normal);
        vec3 prefiltered = textureLod(texPrefiltered, R, perceptualRoughness * ubo.iblParams.y).rgb;
        vec2 envBrdf = texture(texBrdfLut, vec2(NdotV, perceptualRoughness)).rg;
        vec3 specular = prefiltered * (F0 * envBrdf.x + envBrdf.y);

        // Occlusion darkens both: a crevice hides the sky from reflections too.
        ambient = (diffuse + specular) * ubo.iblParams.x;
        ambient = mix(ambient, ambient * occlusion, occlusionStrength);
    } else {
        // Flat ambient: a fill light on the diffuse body only, so metals (no
        // diffuse) get none and look dark away from their highlights.
        ambient = ubo.ambientColor.rgb * effectiveDiffuseColor;
        ambient = mix(ambient, ambient * occlusion, occlusionStrength);
    }
    vec3 lighting = ambient;

    // Compute shadow factor once (applies to first directional light)
    float shadowFactor = 1.0;
    bool shadowApplied = false;

    for (uint i = 0u; i < ubo.lightCount && i < MAX_LIGHTS; i++) {
        Light light = ubo.lights[i];
        float lightType = light.positionAndType.w;

        vec3 L;
        float attenuation = 1.0;

        if (lightType < 0.5) {
            // --- Directional light ---
            L = normalize(-light.directionAndRange.xyz);

            // Apply shadow mapping to the first directional light
            if (!shadowApplied) {
                shadowFactor = calculateShadow(fragWorldPosition, normalize(fragWorldNormal), L);
                shadowApplied = true;
            }
        } else {
            // --- Point or Spot light ---
            vec3 toLight = light.positionAndType.xyz - fragWorldPosition;
            float dist = length(toLight);
            L = toLight / max(dist, 0.0001);

            // Physically-based inverse-square falloff with a smooth range window
            // (zero at the range boundary so lights never pop at the cutoff)
            float range = light.directionAndRange.w;
            float rangeRatio = clamp(dist / max(range, 0.0001), 0.0, 1.0);
            float window = 1.0 - rangeRatio * rangeRatio;
            attenuation = (window * window) / max(dist * dist, 0.0001);

            if (lightType > 1.5) {
                // --- Spot light angular falloff ---
                float cosTheta = dot(L, normalize(-light.directionAndRange.xyz));
                float cosInner = light.spotParams.x;
                float cosOuter = light.spotParams.y;
                attenuation *= smoothstep(cosOuter, cosInner, cosTheta);
            }
        }

        float NdotL = max(dot(normal, L), 0.0);
        float lightShadow = (lightType < 0.5) ? shadowFactor : 1.0;
        vec3 lightColor = light.colorAndIntensity.rgb * light.colorAndIntensity.a
                        * attenuation * lightShadow;

        vec3 reflected;
        if (cookTorrance) {
            // Light units: a light's "intensity" is what a white Lambertian
            // surface facing it reflects (the convention the Blinn-Phong path
            // has always used). The textbook BRDF's diffuse term is albedo / PI,
            // so PI is folded into the light: diffuse loses its 1/PI and the
            // specular term gains a factor PI. Their ratio is unchanged, and
            // existing light intensities keep their meaning.
            vec3 H = normalize(L + viewDir);
            float NdotH = max(dot(normal, H), 0.0);
            float VdotH = max(dot(viewDir, H), 0.0);

            float D = distributionGGX(NdotH, alphaRoughness);
            float G = geometrySmith(NdotV, NdotL, perceptualRoughness);
            vec3  F = fresnelSchlick(VdotH, F0);

            vec3 specularBrdf = (D * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
            // Energy conservation: light reflected at the surface (F) is not
            // available for diffuse scattering.
            vec3 kD = vec3(1.0) - F;

            reflected = (kD * effectiveDiffuseColor + PI * specularBrdf) * NdotL;
        } else {
            // Blinn-Phong: Lambertian diffuse plus a cosine-power highlight.
            vec3 diffuse = effectiveDiffuseColor * NdotL;
            float spec = 0.0;
            if (NdotL > 0.0) {
                vec3 H = normalize(L + viewDir);
                spec = pow(max(dot(normal, H), 0.0), effectiveShininess);
            }
            reflected = diffuse + effectiveSpecColor * spec;
        }

        lighting += reflected * lightColor;
    }

    // Add emissive (unaffected by lighting)
    lighting += emissive;

    // Linear HDR radiance: values above 1.0 are kept for bloom. The composite
    // pass (composite.frag) applies exposure and tone mapping.
    outColor = vec4(lighting, alpha);
}
