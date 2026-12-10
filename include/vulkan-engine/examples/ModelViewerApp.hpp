#pragma once

#include "vulkan-engine/core/Buffer.hpp"
#include "vulkan-engine/core/Engine.hpp"
#include "vulkan-engine/rendering/OrbitCameraController.hpp"
#include "vulkan-engine/rendering/Uniforms.hpp"
#include "vulkan-engine/resources/Material.hpp"
#include "vulkan-engine/scene/SceneNode.hpp"

#include <filesystem>
#include <memory>

namespace vkeng {

class Mesh;
class MeshLoader;

/**
 * @class ModelViewerApp
 * @brief Dedicated application for loading and inspecting a single model.
 */
class ModelViewerApp : public Engine {
public:
    explicit ModelViewerApp(const Config& config);
    ~ModelViewerApp() override;

protected:
    void onInit() override;
    void onUpdate(float deltaTime) override;
    void onRender() override;
    void onShutdown() override;

private:
    void initScene();
    std::filesystem::path resolveModelPath() const;
    void loadModelMesh();
    void loadGltfScene();
    void layoutComparisonScene();
    void configureCameraForScene(const glm::vec3& sceneCenter, float sceneRadius,
                                 float yawDegrees = 45.0f, float pitchDegrees = 20.0f);
    void setDebugShadingMode(DebugShadingMode mode);
    void toggleGeneratedNormalMode();
    void logViewerControls() const;
    void addCheckerFloor();
    void addMaterialGrid();
    /** @brief Bakes config_.viewer.environment (sky, furnace or an .hdr path), if set. */
    void setupEnvironment(const glm::vec3& towardSun);
    /** @brief True for the white furnace test: uniform environment, no lights, white grid. */
    bool furnaceMode() const { return config_.viewer.environment == "furnace"; }

    std::shared_ptr<Mesh> loadedMesh_{};
    std::shared_ptr<Mesh> referenceMesh_{};
    std::shared_ptr<Material> defaultMaterial_{};
    std::shared_ptr<Material> referenceMaterial_{};
    std::filesystem::path loadedModelPath_{};
    std::shared_ptr<SceneNode> rootNode_{};
    std::shared_ptr<SceneNode> modelNode_{};
    std::shared_ptr<SceneNode> referenceNode_{};
    std::shared_ptr<SceneNode> floorNode_{};          ///< Only with --checker-floor
    std::shared_ptr<Material> floorMaterial_{};
    std::shared_ptr<SceneNode> materialGridNode_{};   ///< Only with --material-grid
    std::vector<std::shared_ptr<Material>> materialGridMaterials_{};
    bool gltfMode_ = false;                           ///< The model is a .gltf/.glb scene
    std::vector<std::shared_ptr<Material>> gltfMaterials_{};
    glm::vec3 gltfBoundsCenter_{0.0f};
    float gltfBoundsRadius_ = 1.0f;

    std::unique_ptr<MeshLoader> meshLoader_{};
    std::shared_ptr<OrbitCameraController> orbitController_{};
    std::unique_ptr<PerspectiveCamera> camera_{};
    DebugShadingMode debugShadingMode_ = DebugShadingMode::Lit;
    bool generateFlatNormalsForMissingData_ = false;

    uint32_t frameCount_ = 0;
    static constexpr uint32_t DEBUG_FRAME_INTERVAL = 60;
};

} // namespace vkeng