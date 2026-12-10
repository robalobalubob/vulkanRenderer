#pragma once

/**
 * @file Environment.hpp
 * @brief Image-based lighting: the light arriving from every direction around the scene
 *
 * An environment is a cube map of radiance: for each direction, how much light
 * arrives from it. Lighting a surface with it means integrating that light
 * against the BRDF over the hemisphere, which is far too slow per pixel. The
 * split-sum approximation (Karis, "Real Shading in Unreal Engine 4", 2013)
 * precomputes the integral in three parts:
 *
 *   irradiance cube   diffuse: the cosine-weighted average of the environment
 *                     around each normal (a heavy blur), stored as E / pi
 *   prefiltered cube  specular: the environment blurred by the GGX lobe, one
 *                     mip level per roughness step
 *   BRDF LUT          the rest of the specular integral, which depends only on
 *                     N.V and roughness: a scale and bias applied to F0
 *
 * The shader then lights a pixel with three texture reads:
 *   diffuse  = irradiance(N) * albedo
 *   specular = prefiltered(R, roughness) * (F0 * A + B)
 *
 * Until an environment is baked, every image is a 1x1 black fallback, so the
 * descriptors stay valid and the shader's IBL branch (switched off by
 * GlobalUbo::iblParams.x = 0) has something legal to bind.
 */

#include "vulkan-engine/core/Buffer.hpp"
#include "vulkan-engine/rendering/CommandPool.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.h>

#include <filesystem>
#include <memory>

namespace vkeng {

class VulkanDevice;
class MemoryManager;

class Environment {
public:
    Environment(VulkanDevice& device, std::shared_ptr<MemoryManager> memoryManager);
    ~Environment();

    Environment(const Environment&) = delete;
    Environment& operator=(const Environment&) = delete;

    /** @brief True once an environment has been baked; until then the images are black fallbacks. */
    bool isBaked() const { return m_baked; }

    /** @brief Radiance cube (the environment itself), for the skybox. */
    std::shared_ptr<Image> environmentMap() const { return m_baked ? m_environment : m_fallbackCube; }
    /** @brief Cosine-convolved environment, stored as irradiance / pi. */
    std::shared_ptr<Image> irradianceMap() const { return m_baked ? m_irradiance : m_fallbackCube; }
    /** @brief GGX-prefiltered environment; mip level = roughness * maxLod. */
    std::shared_ptr<Image> prefilteredMap() const { return m_baked ? m_prefiltered : m_fallbackCube; }
    /** @brief Split-sum BRDF table: u = N.V, v = roughness, rg = (A, B). */
    std::shared_ptr<Image> brdfLut() const { return m_baked ? m_brdfLut : m_fallbackLut; }

    /** @brief Trilinear, clamped sampler for the cubes (seamless across faces in Vulkan). */
    VkSampler cubeSampler() const { return m_cubeSampler; }
    /** @brief Bilinear, clamped sampler for the BRDF table. */
    VkSampler lutSampler() const { return m_lutSampler; }

    /** @brief Highest mip level of the prefiltered cube (roughness 1). */
    float prefilteredMaxLod() const { return m_prefilteredMaxLod; }

private:
    void createSamplers();
    void createFallbacks();

    VulkanDevice& m_device;
    std::shared_ptr<MemoryManager> m_memoryManager;
    std::unique_ptr<CommandPool> m_commandPool;

    VkSampler m_cubeSampler = VK_NULL_HANDLE;
    VkSampler m_lutSampler = VK_NULL_HANDLE;

    std::shared_ptr<Image> m_fallbackCube;
    std::shared_ptr<Image> m_fallbackLut;

    std::shared_ptr<Image> m_environment;
    std::shared_ptr<Image> m_irradiance;
    std::shared_ptr<Image> m_prefiltered;
    std::shared_ptr<Image> m_brdfLut;

    bool m_baked = false;
    float m_prefilteredMaxLod = 0.0f;
};

} // namespace vkeng
