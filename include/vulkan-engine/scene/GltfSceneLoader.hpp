/**
 * @file GltfSceneLoader.hpp
 * @brief Builds a scene graph from a glTF 2.0 file
 *
 * GltfDocument reads the file; this class turns the document into engine
 * objects: SceneNodes with transforms, Meshes, Materials and Textures.
 *
 * Key Concepts:
 * - One MeshRenderer per node holds one mesh and one material, so a glTF mesh
 *   with several primitives becomes one child node per primitive.
 * - Colour textures (base colour, emissive) upload as sRGB; data textures
 *   (normal, metallic-roughness, occlusion) as linear. One image used in both
 *   roles gets two textures.
 * - Mirrored nodes (negative determinant) get their triangle winding reversed,
 *   because the pipeline treats counter-clockwise as the front face.
 * - KHR_lights_punctual lights become Light components on their nodes, with
 *   intensity divided by pi to match the engine's light units.
 * - Missing normals become flat normals (the spec's rule), missing tangents are
 *   computed, and a primitive without a material uses glTF's default material.
 */

#pragma once

#include "vulkan-engine/core/MemoryManager.hpp"
#include "vulkan-engine/core/Result.hpp"
#include "vulkan-engine/core/VulkanDevice.hpp"
#include "vulkan-engine/resources/Material.hpp"
#include "vulkan-engine/scene/SceneNode.hpp"

#include <glm/glm.hpp>

#include <memory>
#include <string>
#include <vector>

namespace vkeng {

/**
 * @struct GltfScene
 * @brief The result of loading a glTF file
 */
struct GltfScene {
    std::shared_ptr<SceneNode> root;                    ///< Holds the scene's root nodes
    std::vector<std::shared_ptr<Material>> materials;   ///< Every material created; each needs createMaterialDescriptors
    glm::vec3 boundsCenter{0.0f};                       ///< World-space center of all geometry
    float boundsRadius = 1.0f;                          ///< World-space bounding radius
    uint32_t lightCount = 0;                            ///< KHR_lights_punctual lights placed in the scene
    std::vector<std::string> warnings;                  ///< Features skipped while loading
};

/**
 * @class GltfSceneLoader
 * @brief Loads .gltf and .glb files into a scene graph
 */
class GltfSceneLoader {
public:
    GltfSceneLoader(std::shared_ptr<MemoryManager> memoryManager, VulkanDevice& device)
        : m_memoryManager(std::move(memoryManager)), m_device(device) {}

    /**
     * @brief Loads a file and builds its default scene (or scene 0)
     * @param path A .gltf or .glb file
     * @return The scene, or an error from parsing, validation or GPU upload
     */
    Result<GltfScene> load(const std::string& path);

private:
    std::shared_ptr<MemoryManager> m_memoryManager;
    VulkanDevice& m_device;
};

} // namespace vkeng
