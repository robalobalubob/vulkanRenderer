#include "vulkan-engine/examples/ModelViewerApp.hpp"

#include "vulkan-engine/components/Light.hpp"
#include "vulkan-engine/components/MeshRenderer.hpp"
#include "vulkan-engine/core/InputManager.hpp"
#include "vulkan-engine/core/Logger.hpp"
#include "vulkan-engine/core/RuntimePaths.hpp"
#include "vulkan-engine/resources/Material.hpp"
#include "vulkan-engine/resources/Mesh.hpp"
#include "vulkan-engine/resources/MeshLoader.hpp"
#include "vulkan-engine/resources/PrimitiveFactory.hpp"
#include "vulkan-engine/resources/Texture.hpp"
#include "vulkan-engine/resources/TextureLoader.hpp"
#include "vulkan-engine/scene/GltfSceneLoader.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <stdexcept>

namespace vkeng {

namespace {
const char* toString(DebugShadingMode mode) {
    switch (mode) {
        case DebugShadingMode::Lit:
            return "lit";
        case DebugShadingMode::Unlit:
            return "unlit";
        case DebugShadingMode::Normals:
            return "normals";
    }

    return "unknown";
}

const char* toString(MeshNormalSource source) {
    switch (source) {
        case MeshNormalSource::Authored:
            return "authored normals";
        case MeshNormalSource::GeneratedSmooth:
            return "generated smooth normals";
        case MeshNormalSource::GeneratedFlat:
            return "generated flat normals";
    }

    return "unknown normals";
}

} // namespace

ModelViewerApp::ModelViewerApp(const Config& config) : Engine(config) {}

ModelViewerApp::~ModelViewerApp() = default;

void ModelViewerApp::onInit() {
    initScene();
}

void ModelViewerApp::onShutdown() {
    defaultMaterial_.reset();
    referenceMaterial_.reset();
    floorMaterial_.reset();
    materialGridMaterials_.clear();
    gltfMaterials_.clear();
}

std::filesystem::path ModelViewerApp::resolveModelPath() const {
    const std::filesystem::path configuredPath = config_.viewer.modelPath.empty()
        ? std::filesystem::path("cube.obj")
        : std::filesystem::path(config_.viewer.modelPath);

    if (configuredPath.is_absolute()) {
        return configuredPath;
    }

    if (std::filesystem::exists(configuredPath)) {
        return configuredPath;
    }

    const auto assetBasePath = resolveAssetBasePath(config_.assets.assetsPath);
    return assetBasePath / stripLeadingDirectoryPrefix(configuredPath, "assets");
}

void ModelViewerApp::initScene() {
    meshLoader_ = std::make_unique<MeshLoader>(memoryManager_);
    loadedModelPath_ = resolveModelPath();
    LOG_INFO(GENERAL, "Loading model viewer asset from {}", loadedModelPath_.string());

    defaultMaterial_ = std::make_shared<Material>(loadedModelPath_.stem().string() + "_default_material");
    defaultMaterial_->setBaseColorFactor(glm::vec4(0.85f, 0.85f, 0.9f, 1.0f));
    defaultMaterial_->setSpecularColor(glm::vec3(0.45f, 0.45f, 0.45f));
    defaultMaterial_->setShininess(48.0f);
    defaultMaterial_->setMetallicFactor(0.0f);
    defaultMaterial_->setRoughnessFactor(0.9f);

    referenceMaterial_ = std::make_shared<Material>("viewer_reference_material");
    referenceMaterial_->setBaseColorFactor(glm::vec4(0.88f, 0.86f, 0.82f, 1.0f));
    referenceMaterial_->setSpecularColor(glm::vec3(0.4f, 0.4f, 0.4f));
    referenceMaterial_->setShininess(48.0f);
    referenceMaterial_->setMetallicFactor(0.0f);
    referenceMaterial_->setRoughnessFactor(0.9f);

    // Create descriptor sets for materials
    renderer_->createMaterialDescriptors(*defaultMaterial_);
    renderer_->createMaterialDescriptors(*referenceMaterial_);

    std::string extension = loadedModelPath_.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), ::tolower);
    gltfMode_ = extension == ".gltf" || extension == ".glb";

    rootNode_ = std::make_shared<SceneNode>("ModelViewerRoot");
    if (gltfMode_) {
        // A glTF file is a whole scene with its own materials: show it on its
        // own, without the OBJ comparison sphere.
        loadGltfScene();
        rootNode_->addChild(modelNode_);
    } else {
        loadModelMesh();
        referenceMesh_ = PrimitiveFactory::createUvSphere(memoryManager_, 1.0f, 24, 48);
        modelNode_ = std::make_shared<SceneNode>(loadedModelPath_.stem().string());
        referenceNode_ = std::make_shared<SceneNode>("SmoothReferenceSphere");
        modelNode_->addComponent<MeshRenderer>(loadedMesh_, defaultMaterial_);
        referenceNode_->addComponent<MeshRenderer>(referenceMesh_, referenceMaterial_);
        rootNode_->addChild(modelNode_);
        rootNode_->addChild(referenceNode_);
    }
    if (config_.viewer.checkerFloor) {
        addCheckerFloor();
    }
    if (config_.viewer.materialGrid) {
        addMaterialGrid();
    }

    // --- Lights ---
    // Directional sun (matches the old hardcoded values)
    auto sunNode = std::make_shared<SceneNode>("Sun");
    sunNode->getTransform().setRotation(glm::vec3(glm::radians(-60.0f), glm::radians(-30.0f), 0.0f));
    auto sunLight = sunNode->addComponent<Light>();
    sunLight->setType(LightType::Directional);
    sunLight->setColor({1.0f, 0.98f, 0.95f});
    sunLight->setIntensity(1.35f);
    if (materialGridNode_) {
        // At full strength the sun saturates the dielectric row's diffuse body
        // after tone mapping, hiding its faint white highlights and Fresnel rims.
        sunLight->setIntensity(0.6f);
    }
    if (!furnaceMode()) {
        rootNode_->addChild(sunNode);   // the furnace test has no lights at all
    }

    // The light shines along its node's -Z; the sky's sun sits the other way.
    const glm::vec3 lightDirection = glm::normalize(sunNode->getTransform().getRotation() * glm::vec3(0.0f, 0.0f, -1.0f));
    setupEnvironment(-lightDirection);

    layoutComparisonScene();
    setDebugShadingMode(debugShadingMode_);
    logViewerControls();
}

void ModelViewerApp::loadModelMesh() {
    if (!meshLoader_) {
        throw std::runtime_error("Mesh loader is not initialized");
    }

    const MissingNormalMode missingNormalMode = generateFlatNormalsForMissingData_
        ? MissingNormalMode::Flat
        : MissingNormalMode::Smooth;

    auto meshResult = meshLoader_->loadWithOptions(loadedModelPath_.string(), missingNormalMode);
    if (!meshResult) {
        throw std::runtime_error("Failed to load viewer model: " + loadedModelPath_.string());
    }

    loadedMesh_ = meshResult.getValue();
    if (!loadedMesh_) {
        throw std::runtime_error("Loaded model is invalid: " + loadedModelPath_.string());
    }

    if (modelNode_) {
        if (auto meshRenderer = modelNode_->getComponent<MeshRenderer>()) {
            meshRenderer->setMesh(loadedMesh_);
        }
        layoutComparisonScene();
    }

    LOG_INFO(GENERAL, "Viewer mesh loaded with {}", toString(loadedMesh_->getNormalSource()));
}

void ModelViewerApp::loadGltfScene() {
    GltfSceneLoader loader(memoryManager_, *device_);
    auto result = loader.load(loadedModelPath_.string());
    if (!result) {
        throw std::runtime_error("Failed to load glTF scene: " + result.getError().message);
    }
    GltfScene& scene = result.getValue();
    for (const auto& material : scene.materials) {
        renderer_->createMaterialDescriptors(*material);
    }
    gltfMaterials_ = scene.materials;
    gltfBoundsCenter_ = scene.boundsCenter;
    gltfBoundsRadius_ = scene.boundsRadius;
    modelNode_ = scene.root;
}

void ModelViewerApp::configureCameraForScene(const glm::vec3& sceneCenter, float sceneRadius,
                                             float yawDegrees, float pitchDegrees) {
    const float aspectRatio = static_cast<float>(swapChain_->extent().width) / static_cast<float>(swapChain_->extent().height);
    const float safeSceneRadius = std::max(sceneRadius, 0.5f);

    camera_ = std::make_unique<PerspectiveCamera>(45.0f, aspectRatio, 0.1f, std::max(100.0f, safeSceneRadius * 20.0f));

    const float verticalFovRadians = glm::radians(camera_->getFieldOfView());
    const float horizontalFovRadians = 2.0f * std::atan(std::tan(verticalFovRadians * 0.5f) * aspectRatio);
    const float distanceForHeight = safeSceneRadius / std::tan(verticalFovRadians * 0.5f);
    const float distanceForWidth = safeSceneRadius / std::tan(horizontalFovRadians * 0.5f);
    const float framedDistance = std::max(distanceForHeight, distanceForWidth) * 1.5f;

    camera_->setPosition(sceneCenter + glm::vec3(framedDistance, framedDistance * 0.35f, framedDistance));
    camera_->lookAt(sceneCenter);

    if (config_.viewer.overrideView) {
        yawDegrees = config_.viewer.viewYaw;
        pitchDegrees = config_.viewer.viewPitch;
    }
    orbitController_ = std::make_shared<OrbitCameraController>(*camera_, *inputManager_, sceneCenter);
    orbitController_->setHomeView(sceneCenter, framedDistance, yawDegrees, pitchDegrees);
    orbitController_->reset();

    LOG_INFO(CAMERA, "Framed comparison scene at center ({}, {}, {}) with radius {} and distance {}",
             sceneCenter.x, sceneCenter.y, sceneCenter.z, safeSceneRadius, framedDistance);
}

// The material grid's layout (addMaterialGrid builds it, layoutComparisonScene frames it)
constexpr int kMaterialGridColumns = 6;
constexpr float kMaterialGridSpacing = 2.5f;
constexpr float kMaterialGridHalfWidth = 0.5f * (kMaterialGridColumns - 1) * kMaterialGridSpacing + 1.0f;

void ModelViewerApp::layoutComparisonScene() {
    if (materialGridNode_) {
        // The grid replaces the comparison scene: frame it head-on (yaw 90 puts
        // the camera on +z, see OrbitCameraController) so every sphere is seen
        // from the same angle and only its material differs.
        // configureCameraForScene leaves a 1.5x margin around the radius it's given;
        // the grid needs less, so it passes a smaller radius.
        configureCameraForScene(glm::vec3(0.0f), kMaterialGridHalfWidth * 0.75f, 90.0f, 0.0f);
        return;
    }
    if (gltfMode_) {
        // Frame the file's own bounds. The radius is half the bounding box diagonal,
        // which overestimates most scenes, and configureCameraForScene adds a 1.5x margin,
        // which a single scene doesn't need, so pass a slightly smaller radius.
        if (floorNode_) {
            floorNode_->getTransform().setPosition(
                glm::vec3(0.0f, gltfBoundsCenter_.y - gltfBoundsRadius_ - 0.01f, 0.0f));
        }
        configureCameraForScene(gltfBoundsCenter_, gltfBoundsRadius_ * 0.55f);
        return;
    }
    if (!loadedMesh_ || !referenceMesh_ || !modelNode_ || !referenceNode_) {
        return;
    }

    const float modelRadius = std::max(loadedMesh_->getBoundingRadius(), 0.5f);
    const float comparisonSpacing = std::max(modelRadius * 2.4f, 1.75f);
    const float referenceScale = modelRadius;
    const glm::vec3 modelTargetCenter(-comparisonSpacing, 0.0f, 0.0f);
    const glm::vec3 referenceCenter(comparisonSpacing, 0.0f, 0.0f);

    modelNode_->getTransform().setPosition(modelTargetCenter - loadedMesh_->getBoundsCenter());
    modelNode_->getTransform().setScale(1.0f);

    referenceNode_->getTransform().setPosition(referenceCenter);
    referenceNode_->getTransform().setScale(referenceScale);

    if (floorNode_) {
        // Just below the lowest point of either object
        floorNode_->getTransform().setPosition(glm::vec3(0.0f, -modelRadius - 0.01f, 0.0f));
    }

    const glm::vec3 sceneCenter = (modelTargetCenter + referenceCenter) * 0.5f;
    const float sceneRadius = comparisonSpacing + modelRadius;
    configureCameraForScene(sceneCenter, sceneRadius);
}

void ModelViewerApp::setDebugShadingMode(DebugShadingMode mode) {
    debugShadingMode_ = mode;
    renderer_->setDebugShadingMode(mode);

    LOG_INFO(RENDERING, "Viewer debug shading mode set to {}", toString(mode));
}

void ModelViewerApp::toggleGeneratedNormalMode() {
    if (!loadedMesh_) {
        return;
    }

    if (!loadedMesh_->usesGeneratedNormals()) {
        LOG_INFO(GENERAL, "Current mesh uses authored normals; generated normal toggle is ignored");
        return;
    }

    generateFlatNormalsForMissingData_ = !generateFlatNormalsForMissingData_;
    loadModelMesh();
}

void ModelViewerApp::logViewerControls() const {
    LOG_INFO(GENERAL, "Model viewer controls: 1=lit, 2=unlit, 3=normal debug, N=toggle generated smooth/flat normals, C=toggle frustum culling, R/F=reset camera, H=repeat controls");
    LOG_INFO(GENERAL, "Reference sphere remains on the right side of the scene to compare smooth interpolation against the loaded mesh");
}

void ModelViewerApp::onUpdate(float deltaTime) {
    if (inputManager_->isKeyTriggered(GLFW_KEY_1)) {
        setDebugShadingMode(DebugShadingMode::Lit);
    }
    if (inputManager_->isKeyTriggered(GLFW_KEY_2)) {
        setDebugShadingMode(DebugShadingMode::Unlit);
    }
    if (inputManager_->isKeyTriggered(GLFW_KEY_3)) {
        setDebugShadingMode(DebugShadingMode::Normals);
    }
    if (inputManager_->isKeyTriggered(GLFW_KEY_N)) {
        toggleGeneratedNormalMode();
    }
    if (inputManager_->isKeyTriggered(GLFW_KEY_H)) {
        logViewerControls();
    }
    if (inputManager_->isKeyTriggered(GLFW_KEY_C)) {
        bool enabled = !renderer_->isCullingEnabled();
        renderer_->setCullingEnabled(enabled);
        LOG_INFO(RENDERING, "Frustum culling {}", enabled ? "enabled" : "disabled");
    }

    if (orbitController_) {
        orbitController_->update(deltaTime);
    }

    if (inputManager_->isKeyTriggered(GLFW_KEY_R) || inputManager_->isKeyTriggered(GLFW_KEY_F)) {
        if (orbitController_) {
            orbitController_->reset();
        }
    }

    if (rootNode_) {
        rootNode_->update(deltaTime);
    }

    if (frameCount_ % DEBUG_FRAME_INTERVAL == 0) {
        LOG_TRACE(GENERAL, "Model viewer frame #{}, deltaTime={}", frameCount_, deltaTime);
        if (renderer_->isCullingEnabled()) {
            LOG_DEBUG(RENDERING, "Culling stats: {} drawn, {} culled",
                      renderer_->getDrawnCount(), renderer_->getCulledCount());
        }
    }
}

void ModelViewerApp::onRender() {
    renderer_->drawFrame(*rootNode_, *camera_);
    frameCount_++;
}

// ============================================================================
// Material grid (PBR test)
// ============================================================================

void ModelViewerApp::addMaterialGrid() {
    // The standard way to check a PBR shader: one base colour, with roughness
    // rising left to right (0.1 to 1.0) and metallic 1 on the top row, 0 on the
    // bottom. What to look for:
    // - Highlights grow wider and dimmer to the right, but stay about as bright
    //   in total (the GGX distribution is normalized).
    // - Top row (metal): the highlight takes the base colour, and the body is
    //   dark, because metals have no diffuse part and there is no environment
    //   lighting yet to reflect.
    // - Bottom row (dielectric): a coloured diffuse body with small white
    //   highlights (F0 = 4%, colourless), visible on the smooth spheres and
    //   spread too thin to see on the rough ones.
    // The base colour is roughly the measured F0 of gold, in linear values.
    modelNode_->setActive(false);
    if (referenceNode_) referenceNode_->setActive(false);   // absent in glTF mode

    // In the furnace test the spheres are white, so each one's brightness
    // against the background is its total reflectance.
    const glm::vec4 gold = furnaceMode() ? glm::vec4(1.0f) : glm::vec4(1.0f, 0.766f, 0.336f, 1.0f);
    auto sphereMesh = PrimitiveFactory::createUvSphere(memoryManager_, 1.0f, 48, 96);
    materialGridNode_ = std::make_shared<SceneNode>("MaterialGrid");

    for (int row = 0; row < 2; ++row) {
        const float metallic = (row == 0) ? 1.0f : 0.0f;
        const float y = (row == 0) ? 0.5f * kMaterialGridSpacing : -0.5f * kMaterialGridSpacing;
        for (int column = 0; column < kMaterialGridColumns; ++column) {
            const float roughness = 0.1f + 0.9f * static_cast<float>(column) / (kMaterialGridColumns - 1);
            auto material = std::make_shared<Material>(
                "grid_m" + std::to_string(row == 0 ? 1 : 0) + "_r" + std::to_string(column));
            material->setBaseColorFactor(gold);
            material->setMetallicFactor(metallic);
            material->setRoughnessFactor(roughness);
            renderer_->createMaterialDescriptors(*material);
            materialGridMaterials_.push_back(material);

            auto node = std::make_shared<SceneNode>("GridSphere_" + std::to_string(row) + "_" + std::to_string(column));
            const float x = (static_cast<float>(column) - 0.5f * (kMaterialGridColumns - 1)) * kMaterialGridSpacing;
            node->getTransform().setPosition(glm::vec3(x, y, 0.0f));
            node->addComponent<MeshRenderer>(sphereMesh, material);
            materialGridNode_->addChild(node);
        }
    }

    // Two white point lights in front, up left and lower right, so each sphere
    // shows two highlights of different shapes besides the sun's. At about 10
    // units, inverse-square falloff leaves each light near 0.15 at the spheres,
    // dim next to the sun (1.35) but enough for a visible highlight.
    const glm::vec3 lightPositions[] = {{-6.0f, 5.0f, 8.0f}, {7.0f, -2.0f, 7.0f}};
    const float lightIntensities[] = {20.0f, 12.0f};
    for (int i = 0; i < (furnaceMode() ? 0 : 2); ++i) {
        auto lightNode = std::make_shared<SceneNode>("GridLight" + std::to_string(i));
        lightNode->getTransform().setPosition(lightPositions[i]);
        auto light = lightNode->addComponent<Light>();
        light->setType(LightType::Point);
        light->setColor({1.0f, 1.0f, 1.0f});
        light->setIntensity(lightIntensities[i]);
        light->setRange(40.0f);
        materialGridNode_->addChild(lightNode);
    }

    rootNode_->addChild(materialGridNode_);
    LOG_INFO(GENERAL, "Added material grid: {} roughness steps x metallic 0/1", kMaterialGridColumns);
}

// ============================================================================
// Checker floor (texture filtering test)
// ============================================================================

void ModelViewerApp::setupEnvironment(const glm::vec3& towardSun) {
    const std::string& environment = config_.viewer.environment;
    if (environment.empty()) {
        return;
    }
    if (environment == "sky") {
        Environment::SkySettings sky;
        sky.sunDirection = towardSun;
        renderer_->setEnvironmentSky(sky);
        // tools/equirect_check.py reads this line to bake the same sky into a file.
        LOG_INFO(GENERAL, "Sky sun direction: {} {} {}", towardSun.x, towardSun.y, towardSun.z);
    } else if (environment == "furnace") {
        // Radiance 0.5 tone-maps to mid-grey, away from both ends of the 8-bit
        // range, so a capture can be inverse-tone-mapped and measured
        // (tools/furnace_check.py). Bloom off: it would blur the measurement.
        renderer_->setEnvironmentUniform(glm::vec3(0.5f));
        renderer_->setBloomStrength(0.0f);
    } else {
        auto result = renderer_->setEnvironmentFromFile(environment);
        if (!result) {
            throw std::runtime_error(result.getError().message);
        }
    }
    renderer_->setSkyboxVisible(config_.viewer.skybox);
    LOG_INFO(GENERAL, "Image-based lighting: {}", environment);
}

void ModelViewerApp::addCheckerFloor() {
    // A large floor seen at a grazing angle is the classic texture-filtering
    // stress test: far away, many texels land in each pixel. Without mipmaps
    // the sampler picks one of them per pixel and the checks break up into
    // moire; with mipmaps but no anisotropic filtering they blur to grey too
    // early, because each pixel's footprint is long and thin.
    //
    // A 1024x1024 texture with 2-texel squares, repeated 8 times across a
    // 400-unit plane: each texel is about 0.05 units and each square 0.1.
    // Texels that small need the smaller mip levels even with 16x anisotropic
    // filtering, so the test image changes if either feature breaks.
    constexpr uint32_t kSize = 1024;
    constexpr uint32_t kSquare = 2;
    constexpr float kRepeat = 8.0f;
    std::vector<uint8_t> pixels(static_cast<size_t>(kSize) * kSize * 4);
    for (uint32_t y = 0; y < kSize; ++y) {
        for (uint32_t x = 0; x < kSize; ++x) {
            const bool light = ((x / kSquare) + (y / kSquare)) % 2 == 0;
            const uint8_t value = light ? 230 : 40;
            uint8_t* texel = &pixels[(static_cast<size_t>(y) * kSize + x) * 4];
            texel[0] = value;
            texel[1] = value;
            texel[2] = value;
            texel[3] = 255;
        }
    }

    TextureLoader textureLoader(memoryManager_, *device_);
    auto textureResult = textureLoader.createFromPixels("checker_floor", pixels.data(), kSize, kSize);
    if (!textureResult) {
        throw std::runtime_error("Failed to create checker floor texture: " + textureResult.getError().message);
    }

    floorMaterial_ = std::make_shared<Material>("checker_floor_material");
    floorMaterial_->setBaseColorFactor(glm::vec4(1.0f));
    floorMaterial_->setBaseColorTexture(textureResult.getValue());
    floorMaterial_->setSpecularColor(glm::vec3(0.05f));
    floorMaterial_->setShininess(8.0f);
    floorMaterial_->setMetallicFactor(0.0f);
    floorMaterial_->setRoughnessFactor(1.0f);
    renderer_->createMaterialDescriptors(*floorMaterial_);

    auto floorMesh = PrimitiveFactory::createPlane(memoryManager_, 400.0f, 400.0f, 1, 1, kRepeat);
    floorNode_ = std::make_shared<SceneNode>("CheckerFloor");
    floorNode_->addComponent<MeshRenderer>(floorMesh, floorMaterial_);
    rootNode_->addChild(floorNode_);
    LOG_INFO(GENERAL, "Added checker floor ({}x{} texture, {}-texel squares)", kSize, kSize, kSquare);
}

} // namespace vkeng