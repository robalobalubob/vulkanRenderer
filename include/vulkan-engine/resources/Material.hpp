#pragma once

#include "vulkan-engine/resources/ResourceManager.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.h>
#include <memory>

namespace vkeng {

class Texture;
class DescriptorPool;
class DescriptorSetLayout;

enum class AlphaMode {
    Opaque,
    Mask,
    Blend
};

/**
 * @brief Which lighting model the scene shader applies to a material.
 *
 * - CookTorrance: physically based metallic-roughness model (glTF's), the default.
 * - BlinnPhong: the older empirical model, driven by specularColor and shininess.
 *   RD scenes keep it, because the RD format specifies Phong-style shaders
 *   (matte, plastic, metal with Ka/Kd/Ks and a specular exponent).
 */
enum class ShadingModel {
    CookTorrance,
    BlinnPhong
};

struct MaterialFactors {
    glm::vec4 baseColorFactor{1.0f, 1.0f, 1.0f, 1.0f};
    glm::vec3 emissiveFactor{0.0f, 0.0f, 0.0f};
    glm::vec3 specularColor{0.35f, 0.35f, 0.35f};
    float metallicFactor = 0.0f;
    float roughnessFactor = 1.0f;
    float normalScale = 1.0f;
    float occlusionStrength = 1.0f;
    float alphaCutoff = 0.5f;
    float shininess = 32.0f;
    bool doubleSided = false;
    /// For a double-sided material, light back faces with the normal reversed,
    /// as glTF requires (a leaf seen from behind is lit as its back, not its
    /// front). RD materials turn this off to keep their existing look.
    bool flipBackFaceNormals = true;
    /// Skip lighting entirely; base color and emissive give the final color.
    /// Mirrors glTF's KHR_materials_unlit.
    bool unlit = false;
    /// Lighting model. CookTorrance reads metallic/roughness; BlinnPhong reads
    /// specularColor/shininess (roughness only widens its highlight).
    ShadingModel shadingModel = ShadingModel::CookTorrance;
};

struct MaterialTextures {
    std::shared_ptr<Texture> baseColor;
    std::shared_ptr<Texture> normal;
    std::shared_ptr<Texture> metallicRoughness;
    std::shared_ptr<Texture> occlusion;
    std::shared_ptr<Texture> emissive;
};

class Material : public Resource {
public:
    explicit Material(const std::string& name,
                      MaterialFactors factors = {},
                      AlphaMode alphaMode = AlphaMode::Opaque,
                      MaterialTextures textures = {});

    const MaterialFactors& getFactors() const { return m_factors; }
    MaterialFactors& getFactors() { return m_factors; }
    void setFactors(const MaterialFactors& factors) { m_factors = factors; }

    AlphaMode getAlphaMode() const { return m_alphaMode; }
    void setAlphaMode(AlphaMode alphaMode) { m_alphaMode = alphaMode; }

    const MaterialTextures& getTextures() const { return m_textures; }
    MaterialTextures& getTextures() { return m_textures; }
    void setTextures(const MaterialTextures& textures) { m_textures = textures; }

    void setBaseColorFactor(const glm::vec4& baseColorFactor) { m_factors.baseColorFactor = baseColorFactor; }
    void setEmissiveFactor(const glm::vec3& emissiveFactor) { m_factors.emissiveFactor = emissiveFactor; }
    void setSpecularColor(const glm::vec3& specularColor) { m_factors.specularColor = specularColor; }
    void setMetallicFactor(float metallicFactor) { m_factors.metallicFactor = metallicFactor; }
    void setRoughnessFactor(float roughnessFactor) { m_factors.roughnessFactor = roughnessFactor; }
    void setNormalScale(float normalScale) { m_factors.normalScale = normalScale; }
    void setOcclusionStrength(float occlusionStrength) { m_factors.occlusionStrength = occlusionStrength; }
    void setAlphaCutoff(float alphaCutoff) { m_factors.alphaCutoff = alphaCutoff; }
    void setShininess(float shininess) { m_factors.shininess = shininess; }
    void setDoubleSided(bool doubleSided) { m_factors.doubleSided = doubleSided; }
    void setFlipBackFaceNormals(bool flip) { m_factors.flipBackFaceNormals = flip; }
    void setUnlit(bool unlit) { m_factors.unlit = unlit; }
    void setShadingModel(ShadingModel model) { m_factors.shadingModel = model; }

    void setBaseColorTexture(std::shared_ptr<Texture> texture) { m_textures.baseColor = std::move(texture); }
    void setNormalTexture(std::shared_ptr<Texture> texture) { m_textures.normal = std::move(texture); }
    void setMetallicRoughnessTexture(std::shared_ptr<Texture> texture) { m_textures.metallicRoughness = std::move(texture); }
    void setOcclusionTexture(std::shared_ptr<Texture> texture) { m_textures.occlusion = std::move(texture); }
    void setEmissiveTexture(std::shared_ptr<Texture> texture) { m_textures.emissive = std::move(texture); }

    bool hasAnyTexture() const;

    VkDescriptorSet getDescriptorSet() const { return m_descriptorSet; }

    struct FallbackTextures {
        std::shared_ptr<Texture> white;            ///< 1x1 white (identity for base color, occlusion, emissive)
        std::shared_ptr<Texture> flatNormal;       ///< 1x1 (128,128,255) flat normal map
        std::shared_ptr<Texture> metallicRoughness; ///< 1x1 default metallic-roughness
    };

    /**
     * @brief Points an allocated texture-set descriptor at this material's
     *        textures, with fallbacks for empty slots. Renderer::createMaterialDescriptors
     *        allocates the set (opening a new pool when one fills) and calls this.
     */
    void writeDescriptorSet(VkDevice device,
                            VkDescriptorSet descriptorSet,
                            std::shared_ptr<DescriptorSetLayout> layout,
                            const FallbackTextures& fallbacks);

private:
    MaterialFactors m_factors;
    AlphaMode m_alphaMode = AlphaMode::Opaque;
    MaterialTextures m_textures;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;
};

} // namespace vkeng