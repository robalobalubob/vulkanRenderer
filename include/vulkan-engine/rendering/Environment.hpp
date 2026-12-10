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
 * Baking runs compute shaders once, when an environment is set (a few tens of
 * milliseconds), not every frame. Until then every image is a 1x1 black
 * fallback, so the descriptors stay valid and the shader's IBL branch
 * (switched off by GlobalUbo::iblParams.x = 0) has something legal to bind.
 */

#include "vulkan-engine/core/Buffer.hpp"
#include "vulkan-engine/core/Result.hpp"
#include "vulkan-engine/rendering/CommandPool.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.h>

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace vkeng {

class VulkanDevice;
class MemoryManager;

class Environment {
public:
    /** @brief Compiled compute shaders for the bake. */
    struct ShaderPaths {
        std::filesystem::path source;      ///< Fills the environment cube (sky, uniform or equirect)
        std::filesystem::path irradiance;  ///< Diffuse convolution
        std::filesystem::path prefilter;   ///< GGX prefiltering, one mip per roughness
        std::filesystem::path brdfLut;     ///< Split-sum BRDF table
    };

    /** @brief The procedural test sky. */
    struct SkySettings {
        glm::vec3 sunDirection{0.4f, 0.6f, 0.7f};  ///< World direction *toward* the sun
        float intensity = 1.0f;                    ///< Multiplies the whole sky
    };

    // Sizes. The environment needs enough resolution for sharp reflections;
    // the convolved maps are smooth, so they can be small.
    static constexpr uint32_t ENVIRONMENT_SIZE = 512;
    static constexpr uint32_t IRRADIANCE_SIZE = 32;
    static constexpr uint32_t PREFILTERED_SIZE = 128;
    static constexpr uint32_t PREFILTERED_MIPS = 6;   ///< 128 down to 4: roughness 0, 0.2, ... 1
    static constexpr uint32_t BRDF_LUT_SIZE = 256;

    Environment(VulkanDevice& device, std::shared_ptr<MemoryManager> memoryManager,
                const ShaderPaths& shaders);
    ~Environment();

    Environment(const Environment&) = delete;
    Environment& operator=(const Environment&) = delete;

    /**
     * @brief Bakes the procedural sky.
     * @warning Overwrites images the GPU may be reading: idle the device first.
     */
    void bakeSky(const SkySettings& sky);

    /**
     * @brief Bakes an environment of one radiance in every direction.
     *
     * The "white furnace": a white, energy-conserving surface in it reflects
     * exactly the radiance it receives, so it disappears against the
     * background. Anything darker or brighter is lost or invented energy.
     */
    void bakeUniform(const glm::vec3& radiance);

    /**
     * @brief Bakes an equirectangular (latitude-longitude) HDR image, e.g. a .hdr file.
     * @param path Image stb_image can read as floats (Radiance .hdr; LDR files are linearized)
     * @param intensity Multiplies the image
     * @return An error if the file cannot be read; the previous environment then stays.
     */
    Result<void> bakeEquirect(const std::filesystem::path& path, float intensity = 1.0f);

    /** @brief True once an environment has been baked; until then the images are black fallbacks. */
    bool isBaked() const { return m_baked; }

    /** @brief Radiance cube (the environment itself), for the skybox. */
    std::shared_ptr<Image> environmentMap() const { return m_baked ? m_environment : m_fallbackCube; }
    /** @brief Cosine-convolved environment, stored as irradiance / pi. */
    std::shared_ptr<Image> irradianceMap() const { return m_baked ? m_irradiance : m_fallbackCube; }
    /** @brief GGX-prefiltered environment; mip level = roughness * prefilteredMaxLod(). */
    std::shared_ptr<Image> prefilteredMap() const { return m_baked ? m_prefiltered : m_fallbackCube; }
    /** @brief Split-sum BRDF table: u = N.V, v = roughness, rg = (A, B). */
    std::shared_ptr<Image> brdfLut() const { return m_baked ? m_brdfLut : m_fallbackLut; }

    /** @brief Trilinear, clamped sampler for the cubes (Vulkan filters seamlessly across faces). */
    VkSampler cubeSampler() const { return m_cubeSampler; }
    /** @brief Bilinear, clamped sampler for the BRDF table. */
    VkSampler lutSampler() const { return m_lutSampler; }

    /** @brief Highest mip level of the prefiltered cube (roughness 1). */
    float prefilteredMaxLod() const { return static_cast<float>(PREFILTERED_MIPS - 1); }

private:
    /** @brief Push constants shared by every bake shader: two vec4s whose meaning each shader documents. */
    struct BakeParams {
        glm::vec4 a{0.0f};
        glm::vec4 b{0.0f};
    };

    void createSamplers();
    void createFallbacks();
    void createBakeResources();   // pipelines, images and views, on the first bake
    VkImageView createLayerView(const Image& image, uint32_t mipLevel) const;

    /** @brief Runs a whole bake: the source pass, then mips, irradiance, prefilter and (once) the LUT. */
    void bake(const BakeParams& sourceParams, VkImageView sourceInput);

    void dispatch(VkCommandBuffer cmd, VkPipeline pipeline, VkImageView input, VkSampler inputSampler,
                  VkImageView output, const BakeParams& params, uint32_t size, uint32_t layers);
    void recordEnvironmentMips(VkCommandBuffer cmd);

    VulkanDevice& m_device;
    std::shared_ptr<MemoryManager> m_memoryManager;
    std::unique_ptr<CommandPool> m_commandPool;
    ShaderPaths m_shaders;

    VkSampler m_cubeSampler = VK_NULL_HANDLE;
    VkSampler m_lutSampler = VK_NULL_HANDLE;
    VkSampler m_equirectSampler = VK_NULL_HANDLE;   // wraps around in longitude

    std::shared_ptr<Image> m_fallbackCube;
    std::shared_ptr<Image> m_fallbackLut;

    std::shared_ptr<Image> m_environment;
    std::shared_ptr<Image> m_irradiance;
    std::shared_ptr<Image> m_prefiltered;
    std::shared_ptr<Image> m_brdfLut;

    // Storage views: a compute shader writes one mip level of a cube as a
    // 2D array of six layers (a CUBE view cannot be a storage image).
    VkImageView m_environmentStorageView = VK_NULL_HANDLE;
    VkImageView m_irradianceStorageView = VK_NULL_HANDLE;
    std::array<VkImageView, PREFILTERED_MIPS> m_prefilteredStorageViews{};

    VkDescriptorSetLayout m_bakeSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_bakePool = VK_NULL_HANDLE;
    VkPipelineLayout m_bakeLayout = VK_NULL_HANDLE;
    VkPipeline m_sourcePipeline = VK_NULL_HANDLE;
    VkPipeline m_irradiancePipeline = VK_NULL_HANDLE;
    VkPipeline m_prefilterPipeline = VK_NULL_HANDLE;
    VkPipeline m_brdfLutPipeline = VK_NULL_HANDLE;

    bool m_baked = false;
    bool m_lutBaked = false;
};

} // namespace vkeng
