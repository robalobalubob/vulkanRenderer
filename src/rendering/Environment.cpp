#include "vulkan-engine/rendering/Environment.hpp"

#include "vulkan-engine/core/MemoryManager.hpp"
#include "vulkan-engine/core/VulkanDevice.hpp"

#include <stdexcept>

namespace vkeng {

Environment::Environment(VulkanDevice& device, std::shared_ptr<MemoryManager> memoryManager)
    : m_device(device), m_memoryManager(std::move(memoryManager)) {
    m_commandPool = std::make_unique<CommandPool>(m_device.getDevice(), m_device.getGraphicsFamily());
    createSamplers();
    createFallbacks();
}

Environment::~Environment() {
    VkDevice device = m_device.getDevice();
    if (m_cubeSampler != VK_NULL_HANDLE) vkDestroySampler(device, m_cubeSampler, nullptr);
    if (m_lutSampler != VK_NULL_HANDLE) vkDestroySampler(device, m_lutSampler, nullptr);
}

void Environment::createSamplers() {
    // Cubes: trilinear, so the prefiltered cube can be read between roughness
    // levels. Address modes do not matter for cube lookups (the direction picks
    // a face and a point inside it), but clamping keeps the LUT honest.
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
    // bilinear, no mips, clamped so N.V = 1 does not wrap to N.V = 0.
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.maxLod = 0.0f;
    if (vkCreateSampler(m_device.getDevice(), &info, nullptr, &m_lutSampler) != VK_SUCCESS) {
        throw std::runtime_error("Environment: failed to create LUT sampler");
    }
}

void Environment::createFallbacks() {
    VkDevice device = m_device.getDevice();
    VmaAllocator allocator = m_memoryManager->getAllocator();
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    auto cube = Image::createCube(device, allocator, 1, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
    if (!cube) throw std::runtime_error("Environment: " + cube.getError().message);
    auto lut = Image::create(device, allocator, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
    if (!lut) throw std::runtime_error("Environment: " + lut.getError().message);
    m_fallbackCube = cube.getValue();
    m_fallbackLut = lut.getValue();

    // Clear both to black and leave them ready to sample. A freshly created
    // image's contents are undefined, and a descriptor must never point at that.
    auto cmdResult = m_commandPool->beginSingleTimeCommands();
    if (!cmdResult) throw std::runtime_error("Environment: " + cmdResult.getError().message);
    VkCommandBuffer cmd = cmdResult.getValue();

    for (const auto& image : {m_fallbackCube, m_fallbackLut}) {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, image->getArrayLayers()};

        VkImageMemoryBarrier toTransfer{};
        toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toTransfer.srcAccessMask = 0;
        toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toTransfer.image = image->getHandle();
        toTransfer.subresourceRange = range;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toTransfer);

        const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 0.0f}};
        vkCmdClearColorImage(cmd, image->getHandle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);

        VkImageMemoryBarrier toShader = toTransfer;
        toShader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toShader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toShader.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toShader);
    }

    auto endResult = m_commandPool->endSingleTimeCommands(cmd, m_device.getGraphicsQueue());
    if (!endResult) throw std::runtime_error("Environment: " + endResult.getError().message);
}

} // namespace vkeng
