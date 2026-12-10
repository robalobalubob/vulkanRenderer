/**
 * @file Renderer.cpp
 * @brief Implementation of main rendering system managing frame rendering and presentation
 * 
 * This file implements the Renderer class which orchestrates the complete frame rendering
 * pipeline including command buffer recording, synchronization, uniform buffer updates,
 * and swap chain presentation. It manages multiple frames in flight for optimal performance.
 */

#include "vulkan-engine/rendering/Renderer.hpp"
#include "vulkan-engine/scene/SceneNode.hpp"
#include "vulkan-engine/components/MeshRenderer.hpp"
#include "vulkan-engine/components/Light.hpp"
#include "vulkan-engine/rendering/Camera.hpp"
#include "vulkan-engine/resources/Mesh.hpp"
#include "vulkan-engine/resources/Material.hpp"
#include "vulkan-engine/resources/Texture.hpp"
#include "vulkan-engine/rendering/Uniforms.hpp"
#include "vulkan-engine/core/Buffer.hpp"
#include "vulkan-engine/rendering/CommandPool.hpp"
#include "vulkan-engine/rendering/GlobalDescriptors.hpp"
#include "vulkan-engine/rendering/ShaderModule.hpp"
#include "vulkan-engine/core/Logger.hpp"
#include <glm/geometric.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <stdexcept>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace vkeng {

// ============================================================================
// Constructor and Destructor
// ============================================================================

Renderer::Renderer(IWindow* window, VulkanDevice& device, VulkanSwapChain& swapChain,
                   std::shared_ptr<MemoryManager> memoryManager,
                   const ShaderPaths& shaders,
                   const Material::FallbackTextures& fallbacks,
                   uint32_t msaaSamples)
    : m_window(window), m_device(device), m_swapChain(swapChain),
      m_memoryManager(std::move(memoryManager)), m_fallbacks(fallbacks) {

    // Create command pool for allocating command buffers
    m_commandPool = std::make_unique<CommandPool>(m_device.getDevice(), m_device.getGraphicsFamily());

    // The scene pass renders into PostProcess's HDR image and leaves it ready to
    // sample; PostProcess then bloom-filters and tone-maps it into the swapchain.
    m_postProcess = std::make_unique<PostProcess>(m_device.getDevice(), m_memoryManager,
                                                  m_swapChain.imageFormat(), shaders.post);
    m_msaaSamples = clampSampleCount(msaaSamples);
    LOG_INFO(VULKAN, "Scene MSAA: {}x (device limit {}x)", static_cast<uint32_t>(m_msaaSamples),
             static_cast<uint32_t>(m_device.maxUsableSampleCount()));
    createSceneRenderPass();

    // Initialize all rendering resources
    createPipelineResources(shaders);
    createFrameResources();
    createFallbackDescriptorSet();
    createLightingResources();
    createFramebuffers();    // HDR scene framebuffer and post-process targets
    createCommandBuffers();  // Command buffers for multi-frame rendering
    createSyncObjects();     // Synchronization primitives for frame coordination

    // Initialize size tracking for polling-based resize detection (WSL2 workaround)
    m_window->getFramebufferSize(m_lastKnownWidth, m_lastKnownHeight);
    LOG_INFO(VULKAN, "Initial window size: {}x{}", m_lastKnownWidth, m_lastKnownHeight);

    // Register resize callback (may not work in WSL2/WSLg)
    m_window->setResizeCallback([this](int width, int height) {
        m_framebufferResized = true;
        m_lastResizeTime = std::chrono::steady_clock::now();
        LOG_INFO(VULKAN, "Window resize callback: {}x{}", width, height);
    });
}

/**
 * @brief Destroys renderer and cleans up all Vulkan resources
 * 
 * Ensures proper cleanup of framebuffers and synchronization objects, then
 * releases pipelines before the descriptor layouts they were created from.
 * Command pool cleanup is handled automatically by the unique_ptr.
 */
Renderer::~Renderer() {
    vkDestroyFramebuffer(m_device.getDevice(), m_sceneFramebuffer, nullptr);
    m_msaaColor.reset();
    m_msaaDepth.reset();
    m_postProcess.reset();
    for (auto& frame : m_frames) {
        vkDestroySemaphore(m_device.getDevice(), frame.imageAvailableSemaphore, nullptr);
        vkDestroyFence(m_device.getDevice(), frame.inFlightFence, nullptr);
    }
    destroyRenderFinishedSemaphores();

    m_shadowPass.reset();
    destroySkyboxPipeline();
    m_environment.reset();
    m_pipelineManager.reset();
    m_materialDescriptorPool.reset();
    m_lightingDescriptorPool.reset();
    m_textureSetLayout.reset();
    m_lightingSetLayout.reset();

    if (m_globalDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(m_device.getDevice(), m_globalDescriptorPool, nullptr);
    }
    if (m_globalSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(m_device.getDevice(), m_globalSetLayout, nullptr);
    }
}

// ============================================================================
// Resource Creation
// ============================================================================

void Renderer::createPipelineResources(const ShaderPaths& shaders) {
    m_environmentShaders = shaders.environment;
    m_skyboxVertexShader = shaders.skyboxVertex;
    m_skyboxFragmentShader = shaders.skyboxFragment;

    // Set 1: per-material textures, plus the pool their sets come from
    m_textureSetLayout = DescriptorManager::get().createCombinedLayout({
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // baseColor
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // normal
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // metallicRoughness
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // occlusion
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // emissive
    });
    m_materialDescriptorPool = DescriptorManager::get().createPool(32);

    // Set 2: what lights the scene besides the light list. The shadow map (a
    // comparison sampler) and the environment's images for image-based
    // lighting. Every binding always holds a valid image: the environment
    // starts as 1x1 black fallbacks.
    m_lightingSetLayout = DescriptorManager::get().createCombinedLayout({
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // shadow map
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // irradiance cube
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // prefiltered cube
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // BRDF LUT
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // environment (skybox)
    });
    m_lightingDescriptorPool = DescriptorManager::get().createPool(1);

    // Set 0: per-frame globals
    m_globalSetLayout = createGlobalSetLayout(m_device.getDevice());

    m_pipelineManager = std::make_unique<PipelineManager>(m_device.getDevice(), m_globalSetLayout,
                                                          m_textureSetLayout->getHandle(),
                                                          m_lightingSetLayout->getHandle());

    m_defaultConfig.vertShaderPath = shaders.vertex;
    m_defaultConfig.fragShaderPath = shaders.fragment;
    m_defaultConfig.blendMode = BlendMode::Opaque;
    m_defaultConfig.cullMode = CullMode::Back;
    m_defaultConfig.depthWriteEnable = true;
    m_defaultConfig.depthTestEnable = true;

    // Shadow pipeline: depth-only, front-face cull (reduces peter-panning)
    m_shadowConfig.vertShaderPath = shaders.shadowVertex;
    m_shadowConfig.fragShaderPath = shaders.shadowFragment;
    m_shadowConfig.blendMode = BlendMode::Opaque;
    m_shadowConfig.cullMode = CullMode::Front;
    m_shadowConfig.depthWriteEnable = true;
    m_shadowConfig.depthTestEnable = true;
    m_shadowConfig.depthOnly = true;
}

void Renderer::createFrameResources() {
    m_uniformBuffers.resize(MAX_FRAMES_IN_FLIGHT);
    for (size_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        auto result = m_memoryManager->createUniformBuffer(sizeof(GlobalUbo));
        if (!result) {
            throw std::runtime_error("Failed to create uniform buffer: " + result.getError().message);
        }
        m_uniformBuffers[i] = result.getValue();
    }

    // One material buffer per frame in flight. Capacity is fixed so the
    // descriptor written below never needs rewriting as scenes change.
    m_materialBuffers.resize(MAX_FRAMES_IN_FLIGHT);
    for (size_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        auto result = m_memoryManager->createStorageBuffer(sizeof(GpuMaterial) * MAX_MATERIALS, true);
        if (!result) {
            throw std::runtime_error("Failed to create material storage buffer: " +
                                     result.getError().message);
        }
        m_materialBuffers[i] = result.getValue();
    }

    m_globalDescriptorPool = createGlobalDescriptorPool(m_device.getDevice(), MAX_FRAMES_IN_FLIGHT);
    createGlobalDescriptorSets(m_device.getDevice(), MAX_FRAMES_IN_FLIGHT,
                               m_globalDescriptorPool, m_globalSetLayout, m_uniformBuffers,
                               m_materialBuffers, m_globalDescriptorSets);
}

void Renderer::createFallbackDescriptorSet() {
    auto setResult = m_materialDescriptorPool->allocateDescriptorSet(m_textureSetLayout);
    if (!setResult) throw std::runtime_error("Failed to allocate fallback texture descriptor set");
    m_fallbackTextureDescriptorSet = setResult.getValue();

    DescriptorSet fallbackDescSet(m_device.getDevice(), m_fallbackTextureDescriptorSet, m_textureSetLayout);
    fallbackDescSet.writeImage(0, m_fallbacks.white->getImage(), m_fallbacks.white->getSampler());
    fallbackDescSet.writeImage(1, m_fallbacks.flatNormal->getImage(), m_fallbacks.flatNormal->getSampler());
    fallbackDescSet.writeImage(2, m_fallbacks.metallicRoughness->getImage(), m_fallbacks.metallicRoughness->getSampler());
    fallbackDescSet.writeImage(3, m_fallbacks.white->getImage(), m_fallbacks.white->getSampler());
    fallbackDescSet.writeImage(4, m_fallbacks.white->getImage(), m_fallbacks.white->getSampler());
    fallbackDescSet.update();
}

void Renderer::createLightingResources() {
    m_shadowPass = std::make_unique<ShadowPass>(m_device.getDevice(), m_device.getPhysicalDevice(), m_memoryManager);
    m_environment = std::make_unique<Environment>(m_device, m_memoryManager, m_environmentShaders);

    auto setResult = m_lightingDescriptorPool->allocateDescriptorSet(m_lightingSetLayout);
    if (!setResult) throw std::runtime_error("Failed to allocate lighting descriptor set");
    m_lightingDescriptorSet = setResult.getValue();
    writeLightingDescriptors();
}

void Renderer::bakeEnvironment(const std::function<void(Environment&)>& bake) {
    // Frames in flight read the environment's images and set 2: finish them
    // before the bake overwrites the images and set 2 is rewritten.
    vkDeviceWaitIdle(m_device.getDevice());
    bake(*m_environment);
    writeLightingDescriptors();
}

void Renderer::setEnvironmentSky(const Environment::SkySettings& sky) {
    bakeEnvironment([&](Environment& env) { env.bakeSky(sky); });
}

void Renderer::setEnvironmentUniform(const glm::vec3& radiance) {
    bakeEnvironment([&](Environment& env) { env.bakeUniform(radiance); });
}

Result<void> Renderer::setEnvironmentFromFile(const std::filesystem::path& path, float intensity) {
    Result<void> result;
    bakeEnvironment([&](Environment& env) { result = env.bakeEquirect(path, intensity); });
    return result;
}

void Renderer::writeLightingDescriptors() {
    DescriptorSet set(m_device.getDevice(), m_lightingDescriptorSet, m_lightingSetLayout);
    set.writeImage(0, m_shadowPass->getDepthImage(), m_shadowPass->getSampler(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    set.writeImage(1, m_environment->irradianceMap(), m_environment->cubeSampler());
    set.writeImage(2, m_environment->prefilteredMap(), m_environment->cubeSampler());
    set.writeImage(3, m_environment->brdfLut(), m_environment->lutSampler());
    set.writeImage(4, m_environment->environmentMap(), m_environment->cubeSampler());
    set.update();
}

void Renderer::createMaterialDescriptors(Material& material) {
    material.createDescriptorSet(m_device.getDevice(), m_materialDescriptorPool, m_textureSetLayout, m_fallbacks);
}

// ============================================================================
// Main Rendering Interface
// ============================================================================

/**
 * @brief Renders a complete frame with scene traversal and presentation
 * 
 * Orchestrates the complete frame rendering process:
 * 1. Waits for previous frame completion with CPU-GPU synchronization
 * 2. Acquires next available swap chain image
 * 3. Records rendering commands with scene traversal
 * 4. Updates uniform buffers with current frame data
 * 5. Submits command buffer with proper synchronization
 * 6. Presents rendered image to display
 * 7. Handles swap chain recreation when needed
 * 
 * @param rootNode Root of the scene graph hierarchy to render
 * @param camera Camera providing view and projection matrices
 */
void Renderer::drawFrame(SceneNode& rootNode, Camera& camera) {

    // Check for resize by polling (WSL2/WSLg workaround - callbacks may not fire)
    int currentWidth, currentHeight;
    m_window->getFramebufferSize(currentWidth, currentHeight);
    if (currentWidth != m_lastKnownWidth || currentHeight != m_lastKnownHeight) {
        LOG_INFO(VULKAN, "Window size changed (polled): {}x{} -> {}x{}", 
                 m_lastKnownWidth, m_lastKnownHeight, currentWidth, currentHeight);
        m_lastKnownWidth = currentWidth;
        m_lastKnownHeight = currentHeight;
        m_framebufferResized = true;
    }

    // Handle resize BEFORE acquiring an image to avoid leaving semaphore signaled
    // (If we acquire then return early, the semaphore stays signaled causing validation errors)
    if (m_framebufferResized) {
        LOG_INFO(VULKAN, "Framebuffer resize detected, recreating swapchain...");
        m_framebufferResized = false;
        recreateSwapChain(camera);
        return;
    }

    // 1. Get the command buffer and sync objects for the CURRENT FRAME IN FLIGHT.
    FrameData& frame = m_frames[m_currentFrame];
    vkWaitForFences(m_device.getDevice(), 1, &frame.inFlightFence, VK_TRUE, UINT64_MAX);

    // 2. Acquire an available image from the swap chain.
    uint32_t imageIndex;
    VkResult result = vkAcquireNextImageKHR(m_device.getDevice(), m_swapChain.swapChain(), UINT64_MAX,
                                        frame.imageAvailableSemaphore, VK_NULL_HANDLE, &imageIndex);

    // Handle swapchain out of date (semaphore is NOT signaled in this case per Vulkan spec)
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        LOG_INFO(VULKAN, "Swapchain out of date on acquire, recreating...");
        recreateSwapChain(camera);
        return;
    } else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        throw std::runtime_error("failed to acquire swap chain image!");
    }

    // 3. Record commands into the command buffer for the CURRENT FRAME IN FLIGHT,
    //    telling it to draw to the acquired SWAPCHAIN IMAGE.
    vkResetFences(m_device.getDevice(), 1, &frame.inFlightFence);
    vkResetCommandBuffer(frame.commandBuffer, 0);
    recordCommandBuffer(frame.commandBuffer, imageIndex, rootNode, camera);

    // 4. Submit the command buffer for the CURRENT FRAME IN FLIGHT.
    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    VkSemaphore waitSemaphores[] = {frame.imageAvailableSemaphore};
    VkPipelineStageFlags waitStages[] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
    submitInfo.waitSemaphoreCount = 1;
    submitInfo.pWaitSemaphores = waitSemaphores;
    submitInfo.pWaitDstStageMask = waitStages;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &frame.commandBuffer;
    VkSemaphore signalSemaphores[] = {m_renderFinishedSemaphores[imageIndex]};
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = signalSemaphores;

    if (vkQueueSubmit(m_device.getGraphicsQueue(), 1, &submitInfo, frame.inFlightFence) != VK_SUCCESS) {
        throw std::runtime_error("failed to submit draw command buffer!");
    }

    // 5. Present the SWAPCHAIN IMAGE.
    VkPresentInfoKHR presentInfo{};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = signalSemaphores;
    VkSwapchainKHR swapChains[] = {m_swapChain.swapChain()};
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = swapChains;
    presentInfo.pImageIndices = &imageIndex;

    result = vkQueuePresentKHR(m_device.getGraphicsQueue(), &presentInfo);
    m_lastPresentedImage = imageIndex;  // captureFrame reads this image back

    // Handle present errors - OUT_OF_DATE requires recreation, SUBOPTIMAL can continue
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        LOG_INFO(VULKAN, "Swapchain out of date on present, recreating...");
        recreateSwapChain(camera);
    } else if (result == VK_SUBOPTIMAL_KHR) {
        // Suboptimal is OK - we can continue rendering but should recreate soon
        LOG_DEBUG(VULKAN, "Swapchain suboptimal, will recreate on next resize");
        m_framebufferResized = true; // Mark for recreation on next frame
        m_lastResizeTime = std::chrono::steady_clock::now();
    } else if (result != VK_SUCCESS) {
        throw std::runtime_error("failed to present swap chain image!");
    }

    // 6. Advance to the next FRAME IN FLIGHT.
    m_currentFrame = (m_currentFrame + 1) % MAX_FRAMES_IN_FLIGHT;
}

void Renderer::recordCommandBuffer(VkCommandBuffer commandBuffer, uint32_t imageIndex, SceneNode& rootNode, Camera& camera) {
    // Collect lights from the scene graph (before UBO upload)
    m_collectedLights.clear();
    collectLights(rootNode, m_collectedLights);

    // Extract frustum planes once per frame for culling during scene traversal
    m_frustum = camera.getFrustum();
    m_drawnCount = 0;
    m_culledCount = 0;

    // Collect draw calls from scene graph (deferred rendering). Materials are
    // interned during the walk, so index 0 must be claimed first: it is the
    // default every draw without a material falls back to.
    m_opaqueDrawCalls.clear();
    m_transparentDrawCalls.clear();
    m_frameMaterials.clear();
    m_materialIndices.clear();
    m_shadowEntries.clear();
    internMaterial(nullptr);
    collectDrawCalls(rootNode, camera.getPosition());

    // The shadow map is fitted to the geometry the walk above found, so this
    // must follow it, and the UBO that carries the matrix must follow this.
    m_lightSpaceMatrix = computeLightSpaceMatrix(rootNode, camera);

    // Use m_currentFrame (not imageIndex) for per-frame resources.
    updateGlobalUbo(m_currentFrame, camera);

    // Upload before recording: the GPU reads this buffer during the draws below
    uploadMaterials(m_currentFrame);

    // Sort transparent draw calls back-to-front
    std::sort(m_transparentDrawCalls.begin(), m_transparentDrawCalls.end(),
        [](const DrawCall& a, const DrawCall& b) {
            return a.distanceToCamera > b.distanceToCamera;
        });

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    if (vkBeginCommandBuffer(commandBuffer, &beginInfo) != VK_SUCCESS) {
        throw std::runtime_error("failed to begin recording command buffer!");
    }

    // ---- Pass 1: Shadow pass (depth-only) ----
    if (m_shadowPass) {
        recordShadowPass(commandBuffer, m_globalDescriptorSets[m_currentFrame]);
    }

    // ---- Pass 2: Scene pass into the HDR target ----
    VkExtent2D extent = m_swapChain.extent();

    VkRenderPassBeginInfo renderPassInfo{};
    renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    renderPassInfo.renderPass = m_renderPass->get();
    renderPassInfo.framebuffer = m_sceneFramebuffer;
    renderPassInfo.renderArea.offset = {0, 0};
    renderPassInfo.renderArea.extent = extent;

    std::array<VkClearValue, 2> clearValues{};
    // The background is tone-mapped with everything else, so clear to the HDR
    // value that tone-maps back to the color the scene asked for.
    const glm::vec3 hdrClear = PostProcess::inverseTonemap(m_clearColor, m_postProcess->getExposure());
    clearValues[0].color = {{hdrClear.r, hdrClear.g, hdrClear.b, 1.0f}};
    clearValues[1].depthStencil = {1.0f, 0};

    renderPassInfo.clearValueCount = static_cast<uint32_t>(clearValues.size());
    renderPassInfo.pClearValues = clearValues.data();

    vkCmdBeginRenderPass(commandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);

    // Set dynamic viewport and scissor
    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(extent.width);
    viewport.height = static_cast<float>(extent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = extent;
    vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

    // Bind global UBO descriptor set (set 0)
    VkPipelineLayout layout = m_pipelineManager->getLayout();
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &m_globalDescriptorSets[m_currentFrame], 0, nullptr);

    // Bind the shadow map and environment (set 2)
    if (m_lightingDescriptorSet != VK_NULL_HANDLE) {
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 2, 1, &m_lightingDescriptorSet, 0, nullptr);
    }

    // Issue draw calls with correct pipeline binding
    issueDrawCalls(commandBuffer);

    vkCmdEndRenderPass(commandBuffer);

    // ---- Passes 3+: bloom, then tone-map into the swapchain image ----
    m_postProcess->record(commandBuffer, imageIndex);

    if (vkEndCommandBuffer(commandBuffer) != VK_SUCCESS) {
        throw std::runtime_error("failed to record command buffer!");
    }
}

void Renderer::updateGlobalUbo(uint32_t currentImage, Camera& camera) {
    GlobalUbo ubo{};
    ubo.view = camera.getViewMatrix();
    ubo.proj = camera.getProjectionMatrix();
    ubo.lightSpaceMatrix = m_lightSpaceMatrix;
    ubo.cameraPosition = glm::vec4(camera.getPosition(), 1.0f);
    ubo.ambientColor = m_ambientColor;
    float shadowsEnabled = (m_shadowPass != nullptr) ? 1.0f : 0.0f;
    ubo.debugView = glm::vec4(static_cast<float>(m_debugShadingMode), shadowsEnabled, 0.0f, 0.0f);

    // Environment lighting applies only once an environment is baked.
    const bool ibl = m_environment && m_environment->isBaked() && m_iblIntensity > 0.0f;
    ubo.iblParams = glm::vec4(ibl ? m_iblIntensity : 0.0f,
                              m_environment ? m_environment->prefilteredMaxLod() : 0.0f,
                              0.0f, 0.0f);

    // Collect lights from the scene graph into the UBO
    ubo.lightCount = static_cast<uint32_t>(m_collectedLights.size());
    for (uint32_t i = 0; i < ubo.lightCount; i++) {
        ubo.lights[i] = m_collectedLights[i];
    }

    m_uniformBuffers[currentImage]->copyData(&ubo, sizeof(ubo));
}

// --- Private Methods ---

uint32_t Renderer::internMaterial(const Material* material) {
    auto it = m_materialIndices.find(material);
    if (it != m_materialIndices.end()) {
        return it->second;
    }

    if (m_frameMaterials.size() >= MAX_MATERIALS) {
        // Falling back to index 0 keeps rendering rather than corrupting the
        // draw; the warning is what makes the cap visible instead of silent.
        LOG_WARN(RENDERING, "Scene exceeds MAX_MATERIALS ({}); extra materials render with defaults",
                 MAX_MATERIALS);
        return 0;
    }

    GpuMaterial gpu{};
    if (material) {
        const auto& factors = material->getFactors();
        gpu.baseColorFactor = factors.baseColorFactor;
        gpu.emissiveAndCutoff = glm::vec4(factors.emissiveFactor, factors.alphaCutoff);
        gpu.specularAndShininess = glm::vec4(factors.specularColor, factors.shininess);
        gpu.pbrFactors = glm::vec4(factors.metallicFactor, factors.roughnessFactor,
                                   factors.normalScale, factors.occlusionStrength);

        uint32_t flags = 0;
        if (factors.unlit) flags |= MaterialFlagUnlit;
        if (material->getAlphaMode() == AlphaMode::Mask) flags |= MaterialFlagAlphaMask;
        if (factors.shadingModel == ShadingModel::CookTorrance) flags |= MaterialFlagCookTorrance;
        if (factors.doubleSided && factors.flipBackFaceNormals) flags |= MaterialFlagFlipBackFaceNormals;
        // Without a normal texture the shader skips normal mapping. Sampling the flat
        // fallback instead is not exact: 8-bit 128 decodes to 0.0039, not 0, which
        // tilted every unmapped surface by ~0.3 degrees along its tangent frame.
        if (material->getTextures().normal) flags |= MaterialFlagNormalMap;
        gpu.flags.x = flags;
    }
    // A null material keeps GpuMaterial's defaults: white, opaque, lit.

    const uint32_t index = static_cast<uint32_t>(m_frameMaterials.size());
    m_frameMaterials.push_back(gpu);
    m_materialIndices.emplace(material, index);
    return index;
}

void Renderer::uploadMaterials(size_t frameIndex) {
    if (m_frameMaterials.empty()) return;
    m_materialBuffers[frameIndex]->copyData(m_frameMaterials.data(),
                                            sizeof(GpuMaterial) * m_frameMaterials.size());
}

void Renderer::collectDrawCalls(const SceneNode& node, const glm::vec3& cameraPos) {
    if (!node.isActive()) return;

    auto meshRenderer = node.getComponent<MeshRenderer>();
    if (meshRenderer) {
        auto mesh = meshRenderer->getMesh();
        if (mesh) {
            const glm::mat4& worldMatrix = node.getWorldMatrix();

            // Every mesh goes to the shadow fit, seen by the camera or not: an
            // off-screen caster can still throw a shadow into view. Only solid
            // surfaces cast. The shadow pass rasterizes triangles filled, so a
            // line or point mesh would be misread as triangles, and a wireframe
            // sphere would cast the shadow of a solid one. Transparent surfaces
            // cast none (a known gap) but still receive, so they count for the fit.
            {
                auto material = meshRenderer->getMaterial();
                const bool blended = material && material->getAlphaMode() == AlphaMode::Blend;
                const bool wireframe = meshRenderer->isWireframe() && m_device.supportsNonSolidFill();
                m_shadowEntries.push_back({mesh, worldMatrix,
                                           mesh->isSurface() && !blended && !wireframe});
            }

            // Frustum culling: test bounding sphere against camera frustum
            if (m_cullingEnabled) {
                glm::vec3 worldCenter = glm::vec3(
                    worldMatrix * glm::vec4(mesh->getBoundsCenter(), 1.0f));

                float maxScale = std::max({
                    glm::length(glm::vec3(worldMatrix[0])),
                    glm::length(glm::vec3(worldMatrix[1])),
                    glm::length(glm::vec3(worldMatrix[2]))
                });
                float worldRadius = mesh->getBoundingRadius() * maxScale;

                if (!m_frustum.intersectsSphere(worldCenter, worldRadius)) {
                    m_culledCount++;
                    // Still recurse into children (no aggregate bounding volumes yet)
                    for (const auto& child : node.getChildren()) {
                        collectDrawCalls(*child, cameraPos);
                    }
                    return;
                }
            }
            m_drawnCount++;

            DrawCall dc{};
            dc.mesh = mesh;
            dc.pushConstants.modelMatrix = worldMatrix;
            dc.textureDescriptorSet = m_fallbackTextureDescriptorSet;
            dc.blendMode = BlendMode::Opaque;
            dc.cullMode = CullMode::Back;
            dc.topology = mesh->getTopology();
            dc.polygonMode = PolygonMode::Fill;

            // Lines and points have no facing, so culling them is meaningless;
            // leaving Back set would still create a redundant pipeline variant.
            if (!mesh->isSurface()) {
                dc.cullMode = CullMode::None;
            }

            if (auto material = meshRenderer->getMaterial()) {
                dc.pushConstants.materialIndex.x = internMaterial(material.get());

                if (material->getDescriptorSet() != VK_NULL_HANDLE) {
                    dc.textureDescriptorSet = material->getDescriptorSet();
                }

                // Determine pipeline variant from material alpha mode
                switch (material->getAlphaMode()) {
                    case AlphaMode::Opaque:
                        dc.blendMode = BlendMode::Opaque;
                        break;
                    case AlphaMode::Mask:
                        dc.blendMode = BlendMode::AlphaMask;
                        break;
                    case AlphaMode::Blend:
                        dc.blendMode = BlendMode::AlphaBlend;
                        break;
                }

                if (material->getFactors().doubleSided) {
                    dc.cullMode = CullMode::None;
                }
            } else {
                // No material: index 0 is reserved for engine defaults
                dc.pushConstants.materialIndex.x = internMaterial(nullptr);
            }

            // Wireframe is render state on the component, not a surface
            // property. It needs fillModeNonSolid; where the device lacks it,
            // fall back to solid rather than creating an invalid pipeline.
            if (meshRenderer->isWireframe() && mesh->isSurface() &&
                m_device.supportsNonSolidFill()) {
                dc.polygonMode = PolygonMode::Line;
                dc.cullMode = CullMode::None;  // show the back edges too
            }

            // Compute distance to camera for transparent sorting
            glm::vec3 meshWorldPos = glm::vec3(worldMatrix[3]);
            dc.distanceToCamera = glm::length(meshWorldPos - cameraPos);

            if (dc.blendMode == BlendMode::AlphaBlend) {
                m_transparentDrawCalls.push_back(std::move(dc));
            } else {
                m_opaqueDrawCalls.push_back(std::move(dc));
            }
        }
    }

    for (const auto& child : node.getChildren()) {
        collectDrawCalls(*child, cameraPos);
    }
}

void Renderer::issueDrawCalls(VkCommandBuffer commandBuffer) {
    VkExtent2D extent = m_swapChain.extent();
    VkPipelineLayout layout = m_pipelineManager->getLayout();
    VkPipeline lastBoundPipeline = VK_NULL_HANDLE;

    auto issueBatch = [&](const std::vector<DrawCall>& drawCalls) {
        for (const auto& dc : drawCalls) {
            // Determine the pipeline config for this draw call
            PipelineConfig config = m_defaultConfig;
            config.blendMode = dc.blendMode;
            config.cullMode = dc.cullMode;
            config.topology = dc.topology;
            config.polygonMode = dc.polygonMode;
            config.samples = m_renderPass->samples();  // Pipelines must match the pass's MSAA count
            // Transparent objects: read depth but don't write (allows correct layering)
            if (dc.blendMode == BlendMode::AlphaBlend) {
                config.depthWriteEnable = false;
            }

            auto pipeline = m_pipelineManager->getPipeline(config, m_renderPass->get(), extent);
            VkPipeline vkPipeline = pipeline->getPipeline();

            // Only rebind pipeline if it changed
            if (vkPipeline != lastBoundPipeline) {
                vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkPipeline);
                lastBoundPipeline = vkPipeline;
            }

            vkCmdPushConstants(commandBuffer, layout,
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                0, sizeof(MeshPushConstants), &dc.pushConstants);

            if (dc.textureDescriptorSet != VK_NULL_HANDLE) {
                vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    layout, 1, 1, &dc.textureDescriptorSet, 0, nullptr);
            }

            dc.mesh->bind(commandBuffer);
            vkCmdDrawIndexed(commandBuffer, dc.mesh->getIndexCount(), 1, 0, 0, 0);
        }
    };

    // Opaque objects first, then the sky into whatever they left uncovered, then
    // transparent objects (back-to-front, already sorted) so they blend over both.
    issueBatch(m_opaqueDrawCalls);
    recordSkybox(commandBuffer);
    lastBoundPipeline = VK_NULL_HANDLE;   // the skybox may have bound its own
    issueBatch(m_transparentDrawCalls);
}

void Renderer::recordSkybox(VkCommandBuffer commandBuffer) {
    if (!m_skyboxVisible || m_iblIntensity <= 0.0f || !m_environment || !m_environment->isBaked()) {
        return;
    }
    if (m_skyboxPipeline == VK_NULL_HANDLE) {
        createSkyboxPipeline();
    }
    // Same layout as the scene pipelines, so sets 0 (globals) and 2 (the
    // environment) bound for them are still bound here.
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_skyboxPipeline);
    vkCmdDraw(commandBuffer, 3, 1, 0, 0);
}

void Renderer::createSkyboxPipeline() {
    VkDevice device = m_device.getDevice();
    VkShaderModule vert = loadShaderModule(device, m_skyboxVertexShader);
    VkShaderModule frag = loadShaderModule(device, m_skyboxFragmentShader);

    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";

    // No vertex buffer: the vertex shader builds the triangle from gl_VertexIndex.
    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;

    // Must match the scene pass. With MSAA each sample is depth-tested on its
    // own, so the resolve blends sky and object along their edges.
    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = m_renderPass->samples();

    // Depth 1.0 passes LESS_OR_EQUAL only where the clear value (1.0) is still
    // there. No write: the sky is infinitely far, and transparent objects
    // drawn next must still test against the opaque depth.
    VkPipelineDepthStencilStateCreateInfo depth{};
    depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth.depthTestEnable = VK_TRUE;
    depth.depthWriteEnable = VK_FALSE;
    depth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo colorBlend{};
    colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blend;

    std::array<VkDynamicState, 2> dynamicStates = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
    dynamic.pDynamicStates = dynamicStates.data();

    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.stageCount = static_cast<uint32_t>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &inputAssembly;
    info.pViewportState = &viewportState;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &colorBlend;
    info.pDynamicState = &dynamic;
    info.layout = m_pipelineManager->getLayout();
    info.renderPass = m_renderPass->get();
    info.subpass = 0;

    const VkResult result = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_skyboxPipeline);
    vkDestroyShaderModule(device, vert, nullptr);
    vkDestroyShaderModule(device, frag, nullptr);
    if (result != VK_SUCCESS) {
        throw std::runtime_error("Failed to create skybox pipeline");
    }
}

void Renderer::destroySkyboxPipeline() {
    // Callers idle the device first (MSAA change, swapchain rebuild, shutdown).
    if (m_skyboxPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(m_device.getDevice(), m_skyboxPipeline, nullptr);
        m_skyboxPipeline = VK_NULL_HANDLE;
    }
}

Result<void> Renderer::captureFrame(const std::string& path) {
    // Everything below assumes nothing is in flight touching the swapchain image
    vkDeviceWaitIdle(m_device.getDevice());

    const auto& images = m_swapChain.images();
    if (m_lastPresentedImage >= images.size()) {
        return Result<void>(Error("captureFrame: no frame has been presented yet"));
    }
    const VkImage source = images[m_lastPresentedImage];
    const VkExtent2D extent = m_swapChain.extent();
    const VkDeviceSize bufferSize =
        static_cast<VkDeviceSize>(extent.width) * extent.height * 4;

    // Readback goes through the MemoryManager like every other allocation, so
    // VMA stays the single owner of device memory. TransferDst, not the staging
    // helper: staging buffers are TRANSFER_SRC for uploads, and this is a
    // download.
    BufferCreateInfo readbackInfo{};
    readbackInfo.size = bufferSize;
    readbackInfo.usage = BufferUsage::TransferDst;
    readbackInfo.hostVisible = true;
    readbackInfo.debugName = "frame_capture_readback";

    auto bufferResult = m_memoryManager->createBuffer(readbackInfo);
    if (!bufferResult) {
        return Result<void>(Error("captureFrame: failed to create readback buffer: " +
                                  bufferResult.getError().message));
    }
    auto readback = bufferResult.getValue();

    auto cmdResult = m_commandPool->beginSingleTimeCommands();
    if (!cmdResult) {
        return Result<void>(cmdResult.getError());
    }
    VkCommandBuffer cmd = cmdResult.getValue();

    // The presented image sits in PRESENT_SRC_KHR; move it to TRANSFER_SRC for
    // the copy and put it back so presentation can continue afterwards.
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = source;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;    // tightly packed
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {extent.width, extent.height, 1};
    vkCmdCopyImageToBuffer(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           readback->getHandle(), 1, &region);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);

    auto endResult = m_commandPool->endSingleTimeCommands(cmd, m_device.getGraphicsQueue());
    if (!endResult) {
        return Result<void>(endResult.getError());
    }

    auto mapResult = readback->map();
    if (!mapResult) {
        return Result<void>(Error("captureFrame: failed to map readback buffer: " +
                                  mapResult.getError().message));
    }

    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) {
        readback->unmap();
        return Result<void>(Error("captureFrame: failed to open " + path));
    }

    // The swapchain format is sRGB, so the bytes are already gamma-encoded and
    // go straight into the file. Only the channel order needs fixing.
    const bool bgra = m_swapChain.imageFormat() == VK_FORMAT_B8G8R8A8_SRGB ||
                      m_swapChain.imageFormat() == VK_FORMAT_B8G8R8A8_UNORM;

    out << "P6\n" << extent.width << " " << extent.height << "\n255\n";
    const auto* pixels = static_cast<const uint8_t*>(mapResult.getValue());
    std::vector<uint8_t> row(static_cast<size_t>(extent.width) * 3);
    for (uint32_t y = 0; y < extent.height; ++y) {
        const uint8_t* src = pixels + static_cast<size_t>(y) * extent.width * 4;
        for (uint32_t x = 0; x < extent.width; ++x) {
            const uint8_t* px = src + static_cast<size_t>(x) * 4;
            row[x * 3 + 0] = bgra ? px[2] : px[0];
            row[x * 3 + 1] = px[1];
            row[x * 3 + 2] = bgra ? px[0] : px[2];
        }
        out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
    }
    out.close();
    readback->unmap();

    LOG_INFO(RENDERING, "Captured frame to {} ({}x{})", path, extent.width, extent.height);
    return Result<void>();
}

void Renderer::collectLights(const SceneNode& root, std::vector<GpuLight>& outLights) {
    if (!root.isActive()) return;
    if (outLights.size() >= MAX_LIGHTS) return;

    auto light = root.getComponent<Light>();
    if (light && light->isEnabled()) {
        GpuLight gpu{};

        glm::vec3 worldPos = root.getWorldPosition();
        glm::quat worldRot = root.getWorldRotation();
        // Forward vector is local -Z rotated by world rotation
        glm::vec3 forward = glm::normalize(worldRot * glm::vec3(0.0f, 0.0f, -1.0f));

        gpu.positionAndType = glm::vec4(worldPos, static_cast<float>(light->getType()));
        gpu.directionAndRange = glm::vec4(forward, light->getRange());
        gpu.colorAndIntensity = glm::vec4(light->getColor(), light->getIntensity());

        if (light->getType() == LightType::Spot) {
            gpu.spotParams = glm::vec4(
                std::cos(light->getInnerConeAngle()),
                std::cos(light->getOuterConeAngle()),
                0.0f, 0.0f);
        }

        outLights.push_back(gpu);
    }

    for (const auto& child : root.getChildren()) {
        if (outLights.size() >= MAX_LIGHTS) break;
        collectLights(*child, outLights);
    }
}

VkSampleCountFlagBits Renderer::clampSampleCount(uint32_t requested) const {
    // Round down to a power of two, then to what the device supports.
    uint32_t count = 1;
    while (count * 2 <= requested && count < 64) {
        count *= 2;
    }
    const auto deviceMax = static_cast<uint32_t>(m_device.maxUsableSampleCount());
    return static_cast<VkSampleCountFlagBits>(std::min(count, deviceMax));
}

void Renderer::createSceneRenderPass() {
    m_renderPass = std::make_unique<RenderPass>(m_device.getDevice(), PostProcess::HDR_FORMAT,
                                                m_swapChain.depthFormat(),
                                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                m_msaaSamples);
}

void Renderer::setMsaaSamples(uint32_t samples) {
    const VkSampleCountFlagBits clamped = clampSampleCount(samples);
    if (clamped != static_cast<VkSampleCountFlagBits>(samples)) {
        LOG_INFO(VULKAN, "MSAA {}x requested; using {}x (device limit {}x)", samples,
                 static_cast<uint32_t>(clamped), static_cast<uint32_t>(m_device.maxUsableSampleCount()));
    }
    if (clamped == m_msaaSamples) {
        return;
    }

    // The sample count is baked into the render pass, the framebuffer's images
    // and every scene pipeline, so all three are rebuilt. The device is idled
    // first because in-flight frames still use the old ones.
    vkDeviceWaitIdle(m_device.getDevice());
    m_msaaSamples = clamped;
    vkDestroyFramebuffer(m_device.getDevice(), m_sceneFramebuffer, nullptr);
    m_sceneFramebuffer = VK_NULL_HANDLE;
    m_pipelineManager->invalidateAll();
    destroySkyboxPipeline();
    createSceneRenderPass();
    createFramebuffers();
    LOG_INFO(VULKAN, "MSAA set to {}x", static_cast<uint32_t>(m_msaaSamples));
}

void Renderer::createFramebuffers() {
    VkExtent2D extent = m_swapChain.extent();
    LOG_INFO(VULKAN, "Creating scene framebuffer and post-process targets at {}x{}",
             extent.width, extent.height);

    // Post-process owns the HDR image, so size it first.
    m_postProcess->resize(extent, m_swapChain.imageViews());

    // One scene framebuffer serves every swapchain image: the scene no longer
    // renders into the swapchain directly, only the composite pass does.
    std::vector<VkImageView> attachments;
    m_msaaColor.reset();
    m_msaaDepth.reset();
    if (m_msaaSamples == VK_SAMPLE_COUNT_1_BIT) {
        attachments = {m_postProcess->getHdrImageView(), m_swapChain.depthImageView()};
    } else {
        // MSAA: draw into multisampled color and depth images, and let the render
        // pass resolve (average) the color into PostProcess's HDR image, which the
        // bloom and composite passes then sample exactly as before. The resolve is
        // a plain average of linear HDR values, so an edge against a very bright
        // pixel (an emissive light, say) stays nearly as hard as without MSAA: the
        // average is still bright enough to tone-map to white. Neither image
        // outlives the pass, so both are transient attachments.
        const VkImageUsageFlags transient = VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
        auto colorResult = m_memoryManager->createImage(
            extent.width, extent.height, PostProcess::HDR_FORMAT,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | transient, false, 1, m_msaaSamples);
        if (!colorResult) {
            throw std::runtime_error("Failed to create MSAA color target: " + colorResult.getError().message);
        }
        auto depthResult = m_memoryManager->createImage(
            extent.width, extent.height, m_swapChain.depthFormat(),
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | transient, false, 1, m_msaaSamples);
        if (!depthResult) {
            throw std::runtime_error("Failed to create MSAA depth target: " + depthResult.getError().message);
        }
        m_msaaColor = colorResult.getValue();
        m_msaaDepth = depthResult.getValue();
        // Order matches RenderPass: color, depth, resolve.
        attachments = {m_msaaColor->getImageView(), m_msaaDepth->getImageView(),
                       m_postProcess->getHdrImageView()};
    }

    VkFramebufferCreateInfo framebufferInfo{};
    framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebufferInfo.renderPass = m_renderPass->get();
    framebufferInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
    framebufferInfo.pAttachments = attachments.data();
    framebufferInfo.width = extent.width;
    framebufferInfo.height = extent.height;
    framebufferInfo.layers = 1;
    if (vkCreateFramebuffer(m_device.getDevice(), &framebufferInfo, nullptr, &m_sceneFramebuffer) != VK_SUCCESS) {
        throw std::runtime_error("failed to create scene framebuffer!");
    }
}

void Renderer::createCommandBuffers() {
    m_frames.resize(MAX_FRAMES_IN_FLIGHT);
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_commandPool->getPool();
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    for (size_t i = 0; i < m_frames.size(); i++) {
        if (vkAllocateCommandBuffers(m_device.getDevice(), &allocInfo, &m_frames[i].commandBuffer) != VK_SUCCESS) {
            throw std::runtime_error("failed to allocate command buffers!");
        }
    }
}

void Renderer::createSyncObjects() {
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (size_t i = 0; i < m_frames.size(); i++) {
        if (vkCreateSemaphore(m_device.getDevice(), &semaphoreInfo, nullptr, &m_frames[i].imageAvailableSemaphore) != VK_SUCCESS ||
            vkCreateFence(m_device.getDevice(), &fenceInfo, nullptr, &m_frames[i].inFlightFence) != VK_SUCCESS) {
            throw std::runtime_error("failed to create synchronization objects for a frame!");
        }
    }

    createRenderFinishedSemaphores();
}

void Renderer::createRenderFinishedSemaphores() {
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    m_renderFinishedSemaphores.resize(m_swapChain.imageViews().size());
    for (auto& semaphore : m_renderFinishedSemaphores) {
        if (vkCreateSemaphore(m_device.getDevice(), &semaphoreInfo, nullptr, &semaphore) != VK_SUCCESS) {
            throw std::runtime_error("failed to create render-finished semaphore!");
        }
    }
}

void Renderer::destroyRenderFinishedSemaphores() {
    for (auto semaphore : m_renderFinishedSemaphores) {
        vkDestroySemaphore(m_device.getDevice(), semaphore, nullptr);
    }
    m_renderFinishedSemaphores.clear();
}

void Renderer::recreateSwapChain(Camera& camera) {
    int width = 0, height = 0;
    m_window->getFramebufferSize(width, height);
    while (width == 0 || height == 0) {
        m_window->getFramebufferSize(width, height);
        m_window->waitEvents();
    }

    vkDeviceWaitIdle(m_device.getDevice());

    vkDestroyFramebuffer(m_device.getDevice(), m_sceneFramebuffer, nullptr);
    m_sceneFramebuffer = VK_NULL_HANDLE;

    m_swapChain.recreate(width, height);

    // Per-image semaphores must track the (possibly changed) image count;
    // safe to recreate here because the device is idle
    destroyRenderFinishedSemaphores();
    createRenderFinishedSemaphores();

    // Get the actual extent from swapchain (this is the source of truth)
    VkExtent2D extent = m_swapChain.extent();
    LOG_INFO(VULKAN, "SwapChain recreated: {}x{} (requested {}x{})", 
             extent.width, extent.height, width, height);

    // The render pass references the swapchain formats and pipelines reference
    // the render pass. The on-disk PipelineCache survives invalidation.
    m_pipelineManager->invalidateAll();
    destroySkyboxPipeline();
    createSceneRenderPass();

    // Update camera aspect ratio using swapchain extent (source of truth)
    if (camera.getType() == CameraType::Perspective) {
        auto& perspectiveCamera = static_cast<PerspectiveCamera&>(camera);
        float aspectRatio = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        perspectiveCamera.setAspectRatio(aspectRatio);
        LOG_INFO(VULKAN, "Camera aspect ratio updated: {}", aspectRatio);
    }

    // Re-create the scene framebuffer and resize the post-process targets
    createFramebuffers();
}

// ============================================================================
// Shadow Mapping
// ============================================================================

namespace {

/** @brief An axis-aligned box grown one point at a time. */
struct Box3 {
    glm::vec3 lo{std::numeric_limits<float>::max()};
    glm::vec3 hi{std::numeric_limits<float>::lowest()};

    void add(const glm::vec3& p) { lo = glm::min(lo, p); hi = glm::max(hi, p); }
    bool empty() const { return lo.x > hi.x; }
};

/** @brief Adds the eight corners of a mesh's local bounds, carried into another space. */
void addTransformedBounds(Box3& box, const glm::mat4& toSpace, const Mesh& mesh) {
    const glm::vec3& a = mesh.getBoundsMin();
    const glm::vec3& b = mesh.getBoundsMax();
    for (int i = 0; i < 8; ++i) {
        const glm::vec3 corner((i & 1) ? b.x : a.x, (i & 2) ? b.y : a.y, (i & 4) ? b.z : a.z);
        box.add(glm::vec3(toSpace * glm::vec4(corner, 1.0f)));
    }
}

} // namespace

glm::mat4 Renderer::computeLightSpaceMatrix(const SceneNode& root, const Camera& camera) const {
    // Find the first directional light in the scene
    glm::vec3 lightDir(0.0f, -1.0f, 0.0f); // Default: straight down
    bool found = false;

    std::function<void(const SceneNode&)> findDirLight = [&](const SceneNode& node) {
        if (found || !node.isActive()) return;
        auto light = node.getComponent<Light>();
        if (light && light->isEnabled() && light->getType() == LightType::Directional) {
            glm::quat worldRot = node.getWorldRotation();
            lightDir = glm::normalize(worldRot * glm::vec3(0.0f, 0.0f, -1.0f));
            found = true;
            return;
        }
        for (const auto& child : node.getChildren()) {
            findDirLight(*child);
        }
    };
    findDirLight(root);

    // Light view: a rotation only, looking along the light. Its position does
    // not matter for an orthographic projection, and leaving it at the origin
    // keeps the texel grid fixed in the world while the camera moves (see the
    // snapping below). Pick an up vector the light is not parallel to.
    const glm::vec3 up = std::abs(lightDir.y) > 0.99f ? glm::vec3(0.0f, 0.0f, 1.0f)
                                                      : glm::vec3(0.0f, 1.0f, 0.0f);
    const glm::mat4 lightView = glm::lookAt(glm::vec3(0.0f), lightDir, up);

    // Bounds in light space. View space looks down -Z, so a larger z is closer
    // to the light.
    Box3 casters;   // what can throw a shadow
    Box3 scene;     // everything that can receive one
    for (const auto& entry : m_shadowEntries) {
        const glm::mat4 toLight = lightView * entry.modelMatrix;
        addTransformedBounds(scene, toLight, *entry.mesh);
        if (entry.castsShadow) addTransformedBounds(casters, toLight, *entry.mesh);
    }

    if (casters.empty()) {
        // Nothing casts, so the map stays clear and every lookup reads "lit".
        // Any valid matrix will do.
        return glm::orthoRH_ZO(-1.0f, 1.0f, -1.0f, 1.0f, 0.0f, 1.0f) * lightView;
    }

    // The part of the camera's view that shadows are drawn for: the frustum,
    // cut off at the shadow distance. Unprojecting the NDC cube's corners gives
    // the near and far planes (glm here uses the -1..1 depth convention).
    const glm::mat4 invViewProj = glm::inverse(camera.getProjectionMatrix() * camera.getViewMatrix());
    const glm::vec3 camPos = camera.getPosition();
    const glm::vec3 camForward = glm::normalize(-glm::vec3(glm::inverse(camera.getViewMatrix())[2]));
    Box3 view;
    for (int i = 0; i < 4; ++i) {
        const float x = (i & 1) ? 1.0f : -1.0f;
        const float y = (i & 2) ? 1.0f : -1.0f;
        auto unproject = [&](float z) {
            const glm::vec4 p = invViewProj * glm::vec4(x, y, z, 1.0f);
            return glm::vec3(p) / p.w;
        };
        const glm::vec3 nearPt = unproject(-1.0f);
        glm::vec3 farPt = unproject(1.0f);

        // Distance along the view axis grows linearly along each frustum edge,
        // so cutting the edge at the shadow distance is a single lerp.
        if (m_shadowDistance > 0.0f) {
            const float nearDist = glm::dot(nearPt - camPos, camForward);
            const float farDist = glm::dot(farPt - camPos, camForward);
            if (farDist > m_shadowDistance && farDist > nearDist) {
                const float t = (m_shadowDistance - nearDist) / (farDist - nearDist);
                farPt = glm::mix(nearPt, farPt, glm::clamp(t, 0.0f, 1.0f));
            }
        }
        view.add(glm::vec3(lightView * glm::vec4(nearPt, 1.0f)));
        view.add(glm::vec3(lightView * glm::vec4(farPt, 1.0f)));
    }

    // Across the light (x, y): only where the view and the geometry overlap
    // can a shadow be seen. If they do not overlap the camera sees no geometry,
    // so the fit falls back to the whole scene and the result goes unused.
    glm::vec2 lo = glm::max(glm::vec2(view.lo), glm::vec2(scene.lo));
    glm::vec2 hi = glm::min(glm::vec2(view.hi), glm::vec2(scene.hi));
    if (lo.x >= hi.x || lo.y >= hi.y) {
        lo = glm::vec2(scene.lo);
        hi = glm::vec2(scene.hi);
    }

    // Along the light (z): from the caster nearest the light, which may be
    // outside the view, to the farthest receiver the view can see.
    // A caster beyond that receiver is cut by the far plane, which is fine: it
    // could only shadow things the camera cannot see.
    const float zNear = casters.hi.z;
    const float zFar = std::min(std::max(scene.lo.z, view.lo.z), zNear - 1e-3f);
    const float depthMargin = 0.01f * (zNear - zFar) + 0.01f;

    // Stabilize. As the camera moves, a box fitted exactly would change size
    // and slide by fractions of a texel every frame, so shadow edges would
    // shimmer. Two fixes: the side length only takes values on a fixed ladder
    // (four steps per doubling, so at most 19% of the map goes unused), and the
    // box's corner snaps to whole texels. Then the texels stay put in the
    // world until the size steps, which happens rarely.
    const float mapSize = static_cast<float>(ShadowPass::SHADOW_MAP_SIZE);
    float side = std::max(hi.x - lo.x, hi.y - lo.y);
    side *= mapSize / (mapSize - 4.0f);   // two texels of border each side for the 3x3 PCF
    side = std::max(side, 1e-3f);
    side = std::exp2(std::ceil(std::log2(side) * 4.0f) / 4.0f);
    const float texel = side / mapSize;
    const glm::vec2 center = 0.5f * (lo + hi);
    const glm::vec2 corner = glm::floor((center - 0.5f * side) / texel) * texel;

    // orthoRH_ZO maps depth to 0..1, Vulkan's range, which is what the shader
    // compares against. near and far are distances along -Z.
    const glm::mat4 lightProj = glm::orthoRH_ZO(corner.x, corner.x + side,
                                                corner.y, corner.y + side,
                                                -zNear - depthMargin, -zFar + depthMargin);
    return lightProj * lightView;
}

void Renderer::recordShadowPass(VkCommandBuffer commandBuffer, VkDescriptorSet uboDescriptorSet) {
    VkExtent2D shadowExtent = m_shadowPass->getExtent();

    VkRenderPassBeginInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpInfo.renderPass = m_shadowPass->getRenderPass();
    rpInfo.framebuffer = m_shadowPass->getFramebuffer();
    rpInfo.renderArea.offset = {0, 0};
    rpInfo.renderArea.extent = shadowExtent;

    VkClearValue depthClear{};
    depthClear.depthStencil = {1.0f, 0};
    rpInfo.clearValueCount = 1;
    rpInfo.pClearValues = &depthClear;

    vkCmdBeginRenderPass(commandBuffer, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);

    // Set viewport and scissor to shadow map dimensions
    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(shadowExtent.width);
    viewport.height = static_cast<float>(shadowExtent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = shadowExtent;
    vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

    // Get shadow pipeline (depth-only, front-face culling to reduce peter-panning)
    auto shadowPipeline = m_pipelineManager->getPipeline(
        m_shadowConfig, m_shadowPass->getRenderPass(), shadowExtent);
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline->getPipeline());

    VkPipelineLayout layout = m_pipelineManager->getLayout();

    // Bind UBO descriptor set (set 0) — shadow.vert reads lightSpaceMatrix from here
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
        layout, 0, 1, &uboDescriptorSet, 0, nullptr);

    // Draw every caster, including ones the camera culled: a caster outside the
    // view can shadow something inside it. collectDrawCalls decides which
    // meshes cast (solid, filled, not transparent) and says why.
    for (const auto& entry : m_shadowEntries) {
        if (!entry.castsShadow) continue;

        MeshPushConstants pc{};
        pc.modelMatrix = entry.modelMatrix;  // shadow.vert reads only the matrix
        vkCmdPushConstants(commandBuffer, layout,
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0, sizeof(MeshPushConstants), &pc);

        entry.mesh->bind(commandBuffer);
        vkCmdDrawIndexed(commandBuffer, entry.mesh->getIndexCount(), 1, 0, 0, 0);
    }

    vkCmdEndRenderPass(commandBuffer);
}

} // namespace vkeng