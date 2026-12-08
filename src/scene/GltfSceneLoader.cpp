#include "vulkan-engine/scene/GltfSceneLoader.hpp"

#include "vulkan-engine/components/Light.hpp"
#include "vulkan-engine/components/MeshRenderer.hpp"
#include "vulkan-engine/core/Logger.hpp"
#include "vulkan-engine/math/Transform.hpp"
#include "vulkan-engine/rendering/Vertex.hpp"
#include "vulkan-engine/resources/GltfDocument.hpp"
#include "vulkan-engine/resources/Mesh.hpp"
#include "vulkan-engine/resources/TextureLoader.hpp"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <tuple>

namespace vkeng {

namespace {

/// Thrown inside the builder only; load() turns it into a Result error.
struct BuildError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

float maxAbsDifference(const glm::mat4& a, const glm::mat4& b) {
    float d = 0.0f;
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) d = std::max(d, std::fabs(a[c][r] - b[c][r]));
    return d;
}

/// Builds engine objects from a validated document. Everything is created
/// lazily and cached, so shared meshes, materials and images upload once.
class Builder {
public:
    Builder(const gltf::Document& doc, std::shared_ptr<MemoryManager> memoryManager, VulkanDevice& device,
            std::string label, GltfScene& scene)
        : m_doc(doc), m_memoryManager(memoryManager), m_textureLoader(memoryManager, device),
          m_label(std::move(label)), m_scene(scene), m_materials(doc.materials.size()) {}

    void build() {
        m_scene.root = std::make_shared<SceneNode>(m_label);

        // The default scene, else scene 0, else every root node.
        std::vector<uint32_t> roots;
        if (m_doc.scene >= 0) {
            roots = m_doc.scenes[m_doc.scene].nodes;
        } else if (!m_doc.scenes.empty()) {
            roots = m_doc.scenes[0].nodes;
        } else {
            std::vector<bool> isChild(m_doc.nodes.size(), false);
            for (const auto& n : m_doc.nodes)
                for (uint32_t c : n.children) isChild[c] = true;
            for (uint32_t i = 0; i < m_doc.nodes.size(); ++i)
                if (!isChild[i]) roots.push_back(i);
            if (!roots.empty()) warn("the file has no scenes; drawing every root node");
        }
        for (uint32_t r : roots) buildNode(r, m_scene.root, glm::mat4(1.0f));

        if (m_boundsMin.x <= m_boundsMax.x) {
            m_scene.boundsCenter = (m_boundsMin + m_boundsMax) * 0.5f;
            m_scene.boundsRadius = std::max(glm::length(m_boundsMax - m_boundsMin) * 0.5f, 0.001f);
        } else {
            warn("the scene has no drawable geometry");
        }
    }

private:
    const gltf::Document& m_doc;
    std::shared_ptr<MemoryManager> m_memoryManager;
    TextureLoader m_textureLoader;
    std::string m_label;
    GltfScene& m_scene;

    std::map<std::pair<int32_t, bool>, std::shared_ptr<Texture>> m_textures;   ///< (image, sRGB)
    std::vector<std::shared_ptr<Material>> m_materials;
    std::shared_ptr<Material> m_defaultMaterial;
    std::map<std::tuple<int32_t, int32_t, bool>, std::shared_ptr<Mesh>> m_meshes;   ///< (mesh, primitive, mirrored)

    glm::vec3 m_boundsMin{std::numeric_limits<float>::max()};
    glm::vec3 m_boundsMax{std::numeric_limits<float>::lowest()};

    void warn(const std::string& text) {
        if (std::find(m_scene.warnings.begin(), m_scene.warnings.end(), text) == m_scene.warnings.end()) {
            m_scene.warnings.push_back(text);
        }
    }

    // ========================================================================
    // Textures
    // ========================================================================

    std::shared_ptr<Texture> texture(const gltf::TextureRef& ref, TextureColorSpace colorSpace, const char* slot,
                                     const std::string& materialName) {
        if (ref.index < 0) return nullptr;
        const gltf::Texture& tex = m_doc.textures[ref.index];
        if (tex.source < 0) {
            warn("texture " + std::to_string(ref.index) + " has no image; " + materialName + "." + slot + " left empty");
            return nullptr;
        }
        if (ref.texCoord != 0) {
            // Only TEXCOORD_0 is loaded; sampling with it is wrong but visible, which beats dropping the texture.
            warn(materialName + "." + slot + " uses TEXCOORD_" + std::to_string(ref.texCoord) +
                 ", which is not loaded; TEXCOORD_0 is used instead");
        }
        const bool srgb = colorSpace == TextureColorSpace::Srgb;
        const auto key = std::make_pair(tex.source, srgb);
        if (auto it = m_textures.find(key); it != m_textures.end()) return it->second;

        const gltf::Image& image = m_doc.images[tex.source];
        const std::string name = m_label + " image " + std::to_string(tex.source) +
                                 (image.name.empty() ? "" : " (" + image.name + ")");
        auto result = m_textureLoader.loadFromMemory(name, image.encoded.data(), image.encoded.size(), colorSpace);
        std::shared_ptr<Texture> texture;
        if (result) {
            texture = result.getValue();
        } else {
            // Real files carry WebP or KTX2 images behind optional extensions; keep
            // the rest of the material rather than failing the whole load.
            warn("image " + std::to_string(tex.source) + " could not be decoded (" + result.getError().message +
                 "); the slots using it are left empty");
        }
        m_textures[key] = texture;
        return texture;
    }

    // ========================================================================
    // Materials
    // ========================================================================

    std::shared_ptr<Material> material(int32_t index) {
        if (index < 0) {
            if (!m_defaultMaterial) {
                // glTF's default material: white, metallic 1, roughness 1
                MaterialFactors factors;
                factors.metallicFactor = 1.0f;
                factors.roughnessFactor = 1.0f;
                m_defaultMaterial = std::make_shared<Material>(m_label + " default material", factors);
                m_scene.materials.push_back(m_defaultMaterial);
            }
            return m_defaultMaterial;
        }
        if (m_materials[index]) return m_materials[index];

        const gltf::Material& src = m_doc.materials[index];
        const std::string name = src.name.empty() ? "material " + std::to_string(index) : src.name;

        MaterialFactors factors;
        factors.baseColorFactor = src.baseColorFactor;
        factors.emissiveFactor = src.emissiveFactor;
        factors.metallicFactor = src.metallicFactor;
        factors.roughnessFactor = src.roughnessFactor;
        factors.normalScale = src.normalTexture.scale;
        factors.occlusionStrength = src.occlusionTexture.scale;
        factors.alphaCutoff = src.alphaCutoff;
        factors.doubleSided = src.doubleSided;
        factors.flipBackFaceNormals = true;
        factors.shadingModel = ShadingModel::CookTorrance;

        const AlphaMode alphaMode = src.alphaMode == gltf::AlphaMode::Mask    ? AlphaMode::Mask
                                    : src.alphaMode == gltf::AlphaMode::Blend ? AlphaMode::Blend
                                                                              : AlphaMode::Opaque;
        auto mat = std::make_shared<Material>(m_label + " " + name, factors, alphaMode);

        // Colour images are sRGB; normal, metallic-roughness and occlusion hold data.
        mat->setBaseColorTexture(texture(src.baseColorTexture, TextureColorSpace::Srgb, "baseColorTexture", name));
        mat->setEmissiveTexture(texture(src.emissiveTexture, TextureColorSpace::Srgb, "emissiveTexture", name));
        mat->setNormalTexture(texture(src.normalTexture, TextureColorSpace::Linear, "normalTexture", name));
        mat->setMetallicRoughnessTexture(
            texture(src.metallicRoughnessTexture, TextureColorSpace::Linear, "metallicRoughnessTexture", name));
        mat->setOcclusionTexture(texture(src.occlusionTexture, TextureColorSpace::Linear, "occlusionTexture", name));

        m_materials[index] = mat;
        m_scene.materials.push_back(mat);
        return mat;
    }

    // ========================================================================
    // Meshes
    // ========================================================================

    /// Reads an attribute after checking its shape and element count.
    std::vector<float> attribute(int32_t accessor, const char* name, std::initializer_list<uint32_t> components,
                                 size_t expectedCount, const std::string& where) {
        const gltf::Accessor& a = m_doc.accessors[accessor];
        if (std::find(components.begin(), components.end(), a.components) == components.end() || a.components > 4) {
            throw BuildError(where + ": " + name + " has type " + a.type);
        }
        if (expectedCount != 0 && a.count != expectedCount) {
            throw BuildError(where + ": " + name + " has " + std::to_string(a.count) + " elements, POSITION has " +
                             std::to_string(expectedCount));
        }
        auto values = gltf::readFloats(m_doc, static_cast<uint32_t>(accessor));
        if (!values) throw BuildError(where + ": " + values.getError().message);
        return values.getValue();
    }

    /// The engine mesh for one primitive, or nullptr if it is skipped.
    std::shared_ptr<Mesh> mesh(int32_t meshIndex, int32_t primIndex, bool mirrored) {
        const auto key = std::make_tuple(meshIndex, primIndex, mirrored);
        if (auto it = m_meshes.find(key); it != m_meshes.end()) return it->second;

        const gltf::Primitive& prim = m_doc.meshes[meshIndex].primitives[primIndex];
        const std::string meshName = m_doc.meshes[meshIndex].name.empty() ? "mesh " + std::to_string(meshIndex)
                                                                          : m_doc.meshes[meshIndex].name;
        const std::string where = meshName + " primitive " + std::to_string(primIndex);

        if (prim.mode != gltf::kTriangles) {
            warn(where + ": mode " + std::to_string(prim.mode) + " is not triangles; skipped");
            m_meshes[key] = nullptr;
            return nullptr;
        }
        if (prim.position < 0) {
            warn(where + ": no POSITION; skipped");
            m_meshes[key] = nullptr;
            return nullptr;
        }

        // ---- Attributes ------------------------------------------------------
        const std::vector<float> positions = attribute(prim.position, "POSITION", {3}, 0, where);
        const size_t count = m_doc.accessors[prim.position].count;
        std::vector<Vertex> vertices(count);
        for (size_t i = 0; i < count; ++i) {
            vertices[i].pos = glm::vec3(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2]);
        }
        if (prim.normal >= 0) {
            const auto n = attribute(prim.normal, "NORMAL", {3}, count, where);
            for (size_t i = 0; i < count; ++i) vertices[i].normal = glm::vec3(n[i * 3], n[i * 3 + 1], n[i * 3 + 2]);
        }
        if (prim.texcoord0 >= 0) {
            // glTF's UV origin is the top-left corner, like Vulkan's: no V flip (OBJ needs one).
            const auto t = attribute(prim.texcoord0, "TEXCOORD_0", {2}, count, where);
            for (size_t i = 0; i < count; ++i) vertices[i].texCoord = glm::vec2(t[i * 2], t[i * 2 + 1]);
        }
        if (prim.color0 >= 0) {
            const uint32_t comps = m_doc.accessors[prim.color0].components;
            const auto c = attribute(prim.color0, "COLOR_0", {3, 4}, count, where);
            for (size_t i = 0; i < count; ++i) {
                vertices[i].color = glm::vec3(c[i * comps], c[i * comps + 1], c[i * comps + 2]);
            }
            if (comps == 4) warn(where + ": COLOR_0 alpha is ignored");
        }
        const bool hasTangents = prim.tangent >= 0;
        if (hasTangents) {
            const auto t = attribute(prim.tangent, "TANGENT", {4}, count, where);
            for (size_t i = 0; i < count; ++i) {
                vertices[i].tangent = glm::vec4(t[i * 4], t[i * 4 + 1], t[i * 4 + 2], t[i * 4 + 3]);
            }
        }

        // ---- Indices -----------------------------------------------------------
        std::vector<uint32_t> indices;
        if (prim.indices >= 0) {
            auto read = gltf::readIndices(m_doc, static_cast<uint32_t>(prim.indices));
            if (!read) throw BuildError(where + ": " + read.getError().message);
            indices = std::move(read.getValue());
        } else {
            indices.resize(count);
            std::iota(indices.begin(), indices.end(), 0u);   // non-indexed: vertices in order
        }
        if (indices.size() % 3 != 0) {
            throw BuildError(where + ": " + std::to_string(indices.size()) + " indices is not a whole number of triangles");
        }
        for (uint32_t index : indices) {
            if (index >= count) {
                throw BuildError(where + ": index " + std::to_string(index) + " is past the last vertex (" +
                                 std::to_string(count) + " vertices)");
            }
        }

        // ---- Missing normals: the spec says flat normals --------------------------
        // Flat shading needs each triangle's own vertices, so un-share them first.
        // Face normals come from the *file's* winding, before any mirroring below.
        MeshNormalSource normalSource = MeshNormalSource::Authored;
        if (prim.normal < 0) {
            std::vector<Vertex> flat;
            flat.reserve(indices.size());
            for (size_t t = 0; t < indices.size(); t += 3) {
                Vertex a = vertices[indices[t]], b = vertices[indices[t + 1]], c = vertices[indices[t + 2]];
                const glm::vec3 n = glm::cross(b.pos - a.pos, c.pos - a.pos);
                const float len = glm::length(n);
                const glm::vec3 faceNormal = len > 1e-12f ? n / len : glm::vec3(0.0f, 0.0f, 1.0f);
                a.normal = b.normal = c.normal = faceNormal;
                flat.push_back(a);
                flat.push_back(b);
                flat.push_back(c);
            }
            vertices = std::move(flat);
            indices.resize(vertices.size());
            std::iota(indices.begin(), indices.end(), 0u);
            normalSource = MeshNormalSource::GeneratedFlat;
        }

        if (!hasTangents) Vertex::computeTangents(vertices, indices);

        // ---- Mirrored nodes -----------------------------------------------------
        // A negative-determinant transform turns counter-clockwise triangles
        // clockwise on screen, and the pipeline would cull their front faces.
        // Reverse each triangle. The shader's bitangent, cross(N, T) * w, also
        // changes handedness under a mirror, so negate w to keep normal maps right.
        if (mirrored) {
            for (size_t t = 0; t < indices.size(); t += 3) std::swap(indices[t + 1], indices[t + 2]);
            for (auto& v : vertices) v.tangent.w = -v.tangent.w;
        }

        auto result = std::make_shared<Mesh>(m_label + " " + where + (mirrored ? " (mirrored)" : ""),
                                             m_memoryManager, vertices, indices, normalSource);
        m_meshes[key] = result;
        return result;
    }

    // ========================================================================
    // Nodes
    // ========================================================================

    void includeBounds(const Mesh& mesh, const glm::mat4& world) {
        const glm::vec3 lo = mesh.getBoundsMin(), hi = mesh.getBoundsMax();
        for (int corner = 0; corner < 8; ++corner) {
            const glm::vec3 p((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y, (corner & 4) ? hi.z : lo.z);
            const glm::vec3 w = glm::vec3(world * glm::vec4(p, 1.0f));
            m_boundsMin = glm::min(m_boundsMin, w);
            m_boundsMax = glm::max(m_boundsMax, w);
        }
    }

    void buildNode(uint32_t index, const std::shared_ptr<SceneNode>& parent, const glm::mat4& parentWorld) {
        const gltf::Node& src = m_doc.nodes[index];
        const glm::mat4 local = src.localTransform();
        const glm::mat4 world = parentWorld * local;

        auto node = std::make_shared<SceneNode>(src.name.empty() ? "node " + std::to_string(index) : src.name);
        if (src.hasMatrix) {
            // The spec requires a node matrix to be decomposable into T * R * S.
            glm::vec3 position, scale;
            glm::quat rotation;
            TransformUtils::decomposeMatrix(src.matrix, position, rotation, scale);
            node->getTransform().setPosition(position);
            node->getTransform().setRotation(rotation);
            node->getTransform().setScale(scale);
        } else {
            node->getTransform().setPosition(src.translation);
            node->getTransform().setRotation(src.rotation);
            node->getTransform().setScale(src.scale);
        }
        parent->addChild(node);

        // The engine rebuilds the world matrix from each node's Transform. Check it
        // agrees with the file, including shear from rotated children of
        // non-uniformly scaled parents and matrices that did not decompose cleanly.
        const float difference = maxAbsDifference(node->getWorldMatrix(), world);
        if (difference > 1e-4f) {
            warn("node " + std::to_string(index) + " (" + node->getName() + "): engine transform differs from the file by " +
                 std::to_string(difference));
        }

        if (src.mesh >= 0) {
            const bool mirrored = glm::determinant(glm::mat3(world)) < 0.0f;
            const auto& prims = m_doc.meshes[src.mesh].primitives;
            for (size_t p = 0; p < prims.size(); ++p) {
                auto engineMesh = mesh(src.mesh, static_cast<int32_t>(p), mirrored);
                if (!engineMesh) continue;
                // One MeshRenderer per node: extra primitives get identity child nodes.
                std::shared_ptr<SceneNode> holder = node;
                if (prims.size() > 1) {
                    holder = std::make_shared<SceneNode>(node->getName() + " primitive " + std::to_string(p));
                    node->addChild(holder);
                }
                holder->addComponent<MeshRenderer>(engineMesh, material(prims[p].material));
                includeBounds(*engineMesh, world);
            }
        }

        if (src.light >= 0) addLight(m_doc.lights[src.light], *node);

        for (uint32_t child : src.children) buildNode(child, node, world);
    }

    void addLight(const gltf::Light& src, SceneNode& node) {
        auto light = node.addComponent<Light>();
        light->setColor(src.color);

        // KHR_lights_punctual's reference shading multiplies the BRDF by the
        // intensity (lux, or candela over distance squared) directly. The
        // engine folds pi into the light instead, so intensity 1 lights a white
        // Lambertian surface to 1; dividing by pi gives the same image.
        light->setIntensity(src.intensity / glm::pi<float>());

        // Range 0 means unlimited. The shader's window needs a radius, and one
        // this large leaves inverse-square falloff unchanged at any scene scale.
        light->setRange(src.range > 0.0f ? src.range : 1.0e6f);

        switch (src.type) {
            case gltf::Light::Type::Directional:
                light->setType(LightType::Directional);
                break;
            case gltf::Light::Type::Spot:
                light->setType(LightType::Spot);
                light->setConeAngles(src.innerConeAngle, src.outerConeAngle);
                break;
            case gltf::Light::Type::Point:
                light->setType(LightType::Point);
                break;
        }
        // Both glTF and the engine aim a light down its node's local -Z.
        ++m_scene.lightCount;
    }
};

} // namespace

Result<GltfScene> GltfSceneLoader::load(const std::string& path) {
    auto doc = gltf::loadFile(path);
    if (!doc) return Result<GltfScene>(doc.getError());

    GltfScene scene;
    scene.warnings = doc.getValue().warnings;
    for (const auto& ext : doc.getValue().extensionsUsed) {
        if (ext == "KHR_lights_punctual") continue;   // loaded
        // Optional by definition (required ones were rejected), but say so: the file
        // may look different in a viewer that supports it.
        scene.warnings.push_back("optional extension " + ext + " ignored");
    }
    const std::string label = std::filesystem::u8path(path).filename().u8string();
    try {
        Builder builder(doc.getValue(), m_memoryManager, m_device, label, scene);
        builder.build();
    } catch (const BuildError& e) {
        return Result<GltfScene>(Error("glTF " + label + ": " + e.what()));
    }

    for (const auto& w : scene.warnings) LOG_WARN(GENERAL, "glTF {}: {}", label, w);
    LOG_INFO(GENERAL, "Loaded glTF {}: {} materials, {} lights, bounds radius {}", label, scene.materials.size(),
             scene.lightCount, scene.boundsRadius);
    return Result<GltfScene>(std::move(scene));
}

} // namespace vkeng
