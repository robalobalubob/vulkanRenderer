#include "vulkan-engine/rendering/Environment.hpp"

#include "vulkan-engine/core/Logger.hpp"
#include "vulkan-engine/core/MemoryManager.hpp"
#include "vulkan-engine/core/VulkanDevice.hpp"

#include <stb_image.h>

#include <chrono>
#include <fstream>
#include <stdexcept>

namespace vkeng {

namespace {

std::vector<char> readSpirv(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("Environment: cannot open shader " + path.string());
    }
    const auto size = static_cast<size_t>(file.tellg());
    std::vector<char> code(size);
    file.seekg(0);
    file.read(code.data(), static_cast<std::streamsize>(size));
    return code;
}

VkPipeline createComputePipeline(VkDevice device, VkPipelineLayout layout, const std::filesystem::path& path) {
    const auto code = readSpirv(path);
    VkShaderModuleCreateInfo moduleInfo{};
    moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    moduleInfo.codeSize = code.size();
    moduleInfo.pCode = reinterpret_cast<const uint32_t*>(code.data());
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &moduleInfo, nullptr, &module) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create shader module " + path.string());
    }

    VkComputePipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    info.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vkDestroyShaderModule(device, module, nullptr);   // the pipeline keeps its own copy
    if (result != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create compute pipeline " + path.string());
    }
    return pipeline;
}

/** @brief One image barrier over a range of mips and all layers. */
void imageBarrier(VkCommandBuffer cmd, const Image& image, uint32_t baseMip, uint32_t mipCount,
                  VkImageLayout oldLayout, VkImageLayout newLayout,
                  VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                  VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image.getHandle();
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, baseMip, mipCount, 0, image.getArrayLayers()};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

uint32_t mipCountFor(uint32_t size) {
    uint32_t levels = 1;
    while (size > 1) {
        size /= 2;
        ++levels;
    }
    return levels;
}

constexpr uint32_t IRRADIANCE_SAMPLES = 512;
constexpr uint32_t PREFILTER_SAMPLES = 1024;
constexpr uint32_t BRDF_LUT_SAMPLES = 1024;
constexpr VkFormat CUBE_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;

} // namespace

// ============================================================================
// Construction
// ============================================================================

Environment::Environment(VulkanDevice& device, std::shared_ptr<MemoryManager> memoryManager,
                         const ShaderPaths& shaders)
    : m_device(device), m_memoryManager(std::move(memoryManager)), m_shaders(shaders) {
    m_commandPool = std::make_unique<CommandPool>(m_device.getDevice(), m_device.getGraphicsFamily());
    createSamplers();
    createFallbacks();
}

Environment::~Environment() {
    VkDevice device = m_device.getDevice();
    for (VkPipeline pipeline : {m_sourcePipeline, m_irradiancePipeline, m_prefilterPipeline, m_brdfLutPipeline}) {
        if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, nullptr);
    }
    if (m_bakeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, m_bakeLayout, nullptr);
    if (m_bakePool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, m_bakePool, nullptr);
    if (m_bakeSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, m_bakeSetLayout, nullptr);

    if (m_environmentStorageView != VK_NULL_HANDLE) vkDestroyImageView(device, m_environmentStorageView, nullptr);
    if (m_irradianceStorageView != VK_NULL_HANDLE) vkDestroyImageView(device, m_irradianceStorageView, nullptr);
    for (VkImageView view : m_prefilteredStorageViews) {
        if (view != VK_NULL_HANDLE) vkDestroyImageView(device, view, nullptr);
    }

    for (VkSampler sampler : {m_cubeSampler, m_lutSampler, m_equirectSampler}) {
        if (sampler != VK_NULL_HANDLE) vkDestroySampler(device, sampler, nullptr);
    }
}

void Environment::createSamplers() {
    // Cubes: trilinear, so the prefiltered cube can be read between roughness
    // levels. Address modes do not matter for cube lookups (the direction picks
    // a face and a point inside it, and Vulkan filters across face edges).
    VkSamplerCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = VK_FILTER_LINEAR;
    info.minFilter = VK_FILTER_LINEAR;
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.maxAnisotropy = 1.0f;
    info.minLod = 0.0f;
    info.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(m_device.getDevice(), &info, nullptr, &m_cubeSampler) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create cube sampler");
    }

    // The LUT is a smooth function sampled at arbitrary (N.V, roughness):
    // bilinear, no mips, clamped so N.V = 1 does not wrap around to N.V = 0.
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.maxLod = 0.0f;
    if (vkCreateSampler(m_device.getDevice(), &info, nullptr, &m_lutSampler) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create LUT sampler");
    }

    // Equirect images: longitude wraps around (u = 0 and u = 1 are the same
    // meridian), latitude stops at the poles.
    info.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    if (vkCreateSampler(m_device.getDevice(), &info, nullptr, &m_equirectSampler) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create equirect sampler");
    }
}

void Environment::createFallbacks() {
    VkDevice device = m_device.getDevice();
    VmaAllocator allocator = m_memoryManager->getAllocator();
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    auto cube = Image::createCube(device, allocator, 1, CUBE_FORMAT, usage);
    if (!cube) throw std::runtime_error("Environment: " + cube.getError().message);
    auto lut = Image::create(device, allocator, 1, 1, CUBE_FORMAT, usage);
    if (!lut) throw std::runtime_error("Environment: " + lut.getError().message);
    m_fallbackCube = cube.getValue();
    m_fallbackLut = lut.getValue();

    // Clear both to black and leave them ready to sample. A freshly created
    // image's contents are undefined, and a descriptor must never point at that.
    auto cmdResult = m_commandPool->beginSingleTimeCommands();
    if (!cmdResult) throw std::runtime_error("Environment: " + cmdResult.getError().message);
    VkCommandBuffer cmd = cmdResult.getValue();

    for (const auto& image : {m_fallbackCube, m_fallbackLut}) {
        imageBarrier(cmd, *image, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     0, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 0.0f}};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, image->getArrayLayers()};
        vkCmdClearColorImage(cmd, image->getHandle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        imageBarrier(cmd, *image, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }

    auto endResult = m_commandPool->endSingleTimeCommands(cmd, m_device.getGraphicsQueue());
    if (!endResult) throw std::runtime_error("Environment: " + endResult.getError().message);
}

VkImageView Environment::createLayerView(const Image& image, uint32_t mipLevel) const {
    VkImageViewCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = image.getHandle();
    info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    info.format = image.getFormat();
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mipLevel, 1, 0, image.getArrayLayers()};
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(m_device.getDevice(), &info, nullptr, &view) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create storage view");
    }
    return view;
}

void Environment::createBakeResources() {
    if (m_bakeLayout != VK_NULL_HANDLE) return;
    VkDevice device = m_device.getDevice();

    // The bake runs on the graphics queue. Vulkan only promises that *some*
    // family does both graphics and compute, so check this one does.
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(m_device.getPhysicalDevice(), &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(m_device.getPhysicalDevice(), &familyCount, families.data());
    if ((families[m_device.getGraphicsFamily()].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0) {
        throw std::runtime_error("Environment: the graphics queue family does not support compute");
    }

    // One layout for every bake shader: binding 0 is what it reads, binding 1
    // what it writes. Shaders that read nothing leave binding 0 unused.
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo setLayoutInfo{};
    setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    setLayoutInfo.bindingCount = 2;
    setLayoutInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(device, &setLayoutInfo, nullptr, &m_bakeSetLayout) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create bake set layout");
    }

    // One set per dispatch, and a bake has 1 + 1 + PREFILTERED_MIPS + 1 of them.
    // The pool is reset at the start of every bake.
    constexpr uint32_t maxSets = 16;
    VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, maxSets},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, maxSets},
    };
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = maxSets;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_bakePool) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create bake descriptor pool");
    }

    VkPushConstantRange pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BakeParams)};
    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &m_bakeSetLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_bakeLayout) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create bake pipeline layout");
    }

    m_sourcePipeline = createComputePipeline(device, m_bakeLayout, m_shaders.source);
    m_irradiancePipeline = createComputePipeline(device, m_bakeLayout, m_shaders.irradiance);
    m_prefilterPipeline = createComputePipeline(device, m_bakeLayout, m_shaders.prefilter);
    m_brdfLutPipeline = createComputePipeline(device, m_bakeLayout, m_shaders.brdfLut);

    // Images. STORAGE so compute shaders can write them, SAMPLED so later
    // passes and the scene can read them; the environment also needs TRANSFER
    // for the blits that build its mip chain.
    VmaAllocator allocator = m_memoryManager->getAllocator();
    const VkImageUsageFlags written = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    auto environment = Image::createCube(device, allocator, ENVIRONMENT_SIZE, CUBE_FORMAT,
                                         written | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                         mipCountFor(ENVIRONMENT_SIZE));
    auto irradiance = Image::createCube(device, allocator, IRRADIANCE_SIZE, CUBE_FORMAT, written);
    auto prefiltered = Image::createCube(device, allocator, PREFILTERED_SIZE, CUBE_FORMAT, written, PREFILTERED_MIPS);
    auto lut = Image::create(device, allocator, BRDF_LUT_SIZE, BRDF_LUT_SIZE, CUBE_FORMAT, written);
    for (const auto* result : {&environment, &irradiance, &prefiltered, &lut}) {
        if (!*result) throw std::runtime_error("Environment: " + result->getError().message);
    }
    m_environment = environment.getValue();
    m_irradiance = irradiance.getValue();
    m_prefiltered = prefiltered.getValue();
    m_brdfLut = lut.getValue();

    m_environmentStorageView = createLayerView(*m_environment, 0);
    m_irradianceStorageView = createLayerView(*m_irradiance, 0);
    for (uint32_t mip = 0; mip < PREFILTERED_MIPS; ++mip) {
        m_prefilteredStorageViews[mip] = createLayerView(*m_prefiltered, mip);
    }
}

// ============================================================================
// Baking
// ============================================================================

void Environment::bakeSky(const SkySettings& sky) {
    BakeParams params;
    params.a = glm::vec4(glm::normalize(sky.sunDirection), sky.intensity);
    params.b.x = 0.0f;
    bake(params, VK_NULL_HANDLE);
}

void Environment::bakeUniform(const glm::vec3& radiance) {
    BakeParams params;
    params.a = glm::vec4(radiance, 0.0f);
    params.b.x = 1.0f;
    bake(params, VK_NULL_HANDLE);
}

Result<void> Environment::bakeEquirect(const std::filesystem::path& path, float intensity) {
    int width = 0, height = 0, channels = 0;
    float* pixels = stbi_loadf(path.string().c_str(), &width, &height, &channels, 4);
    if (!pixels) {
        return Result<void>(Error("Environment: cannot read " + path.string() + ": " + stbi_failure_reason()));
    }

    // Upload as 32-bit float RGBA: .hdr values span far more than 16-bit
    // floats need, but the source is only read once, by the bake.
    auto imageResult = m_memoryManager->createImage(
        static_cast<uint32_t>(width), static_cast<uint32_t>(height), VK_FORMAT_R32G32B32A32_SFLOAT,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!imageResult) {
        stbi_image_free(pixels);
        return Result<void>(imageResult.getError());
    }
    auto source = imageResult.getValue();
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4 * sizeof(float);
    auto upload = m_memoryManager->uploadToImage(source, pixels, bytes,
                                                 static_cast<uint32_t>(width), static_cast<uint32_t>(height));
    stbi_image_free(pixels);
    if (!upload) return upload;

    BakeParams params;
    params.a = glm::vec4(0.0f, 0.0f, 0.0f, intensity);
    params.b.x = 2.0f;
    bake(params, source->getImageView());
    LOG_INFO(VULKAN, "Environment: baked {} ({}x{})", path.string(), width, height);
    return Result<void>();
}

void Environment::dispatch(VkCommandBuffer cmd, VkPipeline pipeline, VkImageView input, VkSampler inputSampler,
                           VkImageView output, const BakeParams& params, uint32_t size, uint32_t layers) {
    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool = m_bakePool;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &m_bakeSetLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(m_device.getDevice(), &allocInfo, &set) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to allocate bake descriptor set");
    }

    // A pass with nothing to read still gets a valid image in binding 0. It
    // must be a 2D view: the source shader declares binding 0 as sampler2D
    // (for equirect input), and a view must match the shader's declaration
    // even in a branch that never runs.
    VkDescriptorImageInfo inputInfo{};
    inputInfo.sampler = input != VK_NULL_HANDLE ? inputSampler : m_lutSampler;
    inputInfo.imageView = input != VK_NULL_HANDLE ? input : m_fallbackLut->getImageView();
    inputInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo outputInfo{};
    outputInfo.imageView = output;
    outputInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;   // storage images are written in GENERAL

    VkWriteDescriptorSet writes[2]{};
    for (int i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = static_cast<uint32_t>(i);
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &inputInfo;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = &outputInfo;
    vkUpdateDescriptorSets(m_device.getDevice(), 2, writes, 0, nullptr);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_bakeLayout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, m_bakeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BakeParams), &params);
    // 8x8 threads per group (the shaders' local size), one group layer per face.
    const uint32_t groups = (size + 7) / 8;
    vkCmdDispatch(cmd, groups, groups, layers);
}

void Environment::recordEnvironmentMips(VkCommandBuffer cmd) {
    // Each level is a 2x2 box filter of the one above, all six faces per blit.
    // The irradiance and prefilter shaders read these to average wide areas
    // with few samples (filtered importance sampling).
    const Image& env = *m_environment;
    const uint32_t levels = env.getMipLevels();
    imageBarrier(cmd, env, 0, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    imageBarrier(cmd, env, 1, levels - 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    int32_t size = static_cast<int32_t>(env.getWidth());
    for (uint32_t level = 1; level < levels; ++level) {
        const int32_t half = std::max(size / 2, 1);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 6};
        blit.srcOffsets[1] = {size, size, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 6};
        blit.dstOffsets[1] = {half, half, 1};
        vkCmdBlitImage(cmd, env.getHandle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       env.getHandle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        // This level is the next blit's source.
        imageBarrier(cmd, env, level, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        size = half;
    }
    imageBarrier(cmd, env, 0, levels, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

void Environment::bake(const BakeParams& sourceParams, VkImageView sourceInput) {
    createBakeResources();
    const auto start = std::chrono::steady_clock::now();
    vkResetDescriptorPool(m_device.getDevice(), m_bakePool, 0);

    auto cmdResult = m_commandPool->beginSingleTimeCommands();
    if (!cmdResult) throw std::runtime_error("Environment: " + cmdResult.getError().message);
    VkCommandBuffer cmd = cmdResult.getValue();

    // Every image starts from UNDEFINED: a bake rewrites all of it, so the
    // old contents can be discarded.
    const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    const VkPipelineStageFlags readers = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;

    // 1. The environment itself, mip 0, then its mip chain.
    imageBarrier(cmd, *m_environment, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
    dispatch(cmd, m_sourcePipeline, sourceInput, m_equirectSampler, m_environmentStorageView,
             sourceParams, ENVIRONMENT_SIZE, 6);
    recordEnvironmentMips(cmd);

    // 2. Irradiance (diffuse).
    BakeParams irradianceParams;
    irradianceParams.a = glm::vec4(static_cast<float>(ENVIRONMENT_SIZE), static_cast<float>(IRRADIANCE_SAMPLES), 0.0f, 0.0f);
    imageBarrier(cmd, *m_irradiance, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
    dispatch(cmd, m_irradiancePipeline, m_environment->getImageView(), m_cubeSampler, m_irradianceStorageView,
             irradianceParams, IRRADIANCE_SIZE, 6);
    imageBarrier(cmd, *m_irradiance, 0, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, compute, readers);

    // 3. Prefiltered specular: mip m holds roughness m / (mips - 1).
    imageBarrier(cmd, *m_prefiltered, 0, PREFILTERED_MIPS, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
    for (uint32_t mip = 0; mip < PREFILTERED_MIPS; ++mip) {
        BakeParams params;
        params.a = glm::vec4(static_cast<float>(mip) / static_cast<float>(PREFILTERED_MIPS - 1),
                             static_cast<float>(ENVIRONMENT_SIZE), static_cast<float>(PREFILTER_SAMPLES), 0.0f);
        dispatch(cmd, m_prefilterPipeline, m_environment->getImageView(), m_cubeSampler,
                 m_prefilteredStorageViews[mip], params, std::max(PREFILTERED_SIZE >> mip, 1u), 6);
    }
    imageBarrier(cmd, *m_prefiltered, 0, PREFILTERED_MIPS, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, compute, readers);

    // 4. The BRDF table does not depend on the environment: once is enough.
    if (!m_lutBaked) {
        BakeParams params;
        params.a = glm::vec4(0.0f, static_cast<float>(BRDF_LUT_SAMPLES), 0.0f, 0.0f);
        imageBarrier(cmd, *m_brdfLut, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
        dispatch(cmd, m_brdfLutPipeline, VK_NULL_HANDLE, VK_NULL_HANDLE, m_brdfLut->getImageView(),
                 params, BRDF_LUT_SIZE, 1);
        imageBarrier(cmd, *m_brdfLut, 0, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, compute, readers);
    }

    // Submits and waits, so the images are complete when this returns.
    auto endResult = m_commandPool->endSingleTimeCommands(cmd, m_device.getGraphicsQueue());
    if (!endResult) throw std::runtime_error("Environment: " + endResult.getError().message);
    m_baked = true;
    m_lutBaked = true;

    const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    LOG_INFO(VULKAN, "Environment: bake took {} ms", static_cast<int>(ms + 0.5));
}

} // namespace vkeng
