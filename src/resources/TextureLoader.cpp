#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include <algorithm>
#include "vulkan-engine/resources/TextureLoader.hpp"
#include "vulkan-engine/core/Logger.hpp"

namespace vkeng {

TextureLoader::TextureLoader(std::shared_ptr<MemoryManager> memoryManager, VulkanDevice& device)
    : m_memoryManager(memoryManager), m_device(device) {}

bool TextureLoader::canLoad(const std::string& path) {
    const std::vector<std::string> extensions = {".png", ".jpg", ".jpeg", ".bmp", ".tga"};
    std::string path_lower = path;
    std::transform(path_lower.begin(), path_lower.end(), path_lower.begin(), ::tolower);

    for (const auto& ext : extensions) {
        if (path_lower.length() >= ext.length()) {
            if (0 == path_lower.compare(path_lower.length() - ext.length(), ext.length(), ext)) {
                return true;
            }
        }
    }
    return false;
}

namespace {

/// Largest anisotropy we ask for. 16x is the usual hardware ceiling and past
/// it the extra samples stop being visible.
constexpr float kPreferredAnisotropy = 16.0f;

/// Number of levels in a full mip chain: halve the larger side until it is 1.
/// A 1024x512 image gets 11 levels (1024, 512, ..., 2, 1).
uint32_t fullMipChainLength(uint32_t width, uint32_t height) {
    uint32_t levels = 1;
    uint32_t size = std::max(width, height);
    while (size > 1) {
        size /= 2;
        ++levels;
    }
    return levels;
}

/// Barrier for a range of mip levels of a colour image.
VkImageMemoryBarrier mipBarrier(VkImage image, uint32_t baseLevel, uint32_t levelCount,
                                VkImageLayout oldLayout, VkImageLayout newLayout,
                                VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = baseLevel;
    barrier.subresourceRange.levelCount = levelCount;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    return barrier;
}

/**
 * Records the upload of level 0 and the generation of every smaller level.
 *
 * Each level is made by blitting the one above it at half size with linear
 * filtering, so level i is a 2x2 box filter of level i-1. Level i-1 must be
 * fully written before it is read, so the chain is serial: one barrier per
 * level turns the level just written from TRANSFER_DST into TRANSFER_SRC for
 * the next blit, and once that blit has read it, a second barrier hands it to
 * the fragment shader. The last level is never a blit source and goes straight
 * from TRANSFER_DST to SHADER_READ_ONLY.
 *
 * For an sRGB format the blit decodes to linear before filtering and encodes
 * after, so the averaging happens in linear light, as it should.
 */
void recordUploadWithMips(VkCommandBuffer cmd, VkBuffer staging, VkImage image,
                          uint32_t width, uint32_t height, uint32_t mipLevels) {
    // Every level starts undefined; make them all copy/blit destinations.
    VkImageMemoryBarrier toDst = mipBarrier(image, 0, mipLevels,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        0, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &toDst);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(cmd, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    int32_t srcWidth = static_cast<int32_t>(width);
    int32_t srcHeight = static_cast<int32_t>(height);

    for (uint32_t level = 1; level < mipLevels; ++level) {
        // Wait for level-1 to be written (by the copy or the previous blit), then read it.
        VkImageMemoryBarrier toSrc = mipBarrier(image, level - 1, 1,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toSrc);

        int32_t dstWidth = std::max(srcWidth / 2, 1);
        int32_t dstHeight = std::max(srcHeight / 2, 1);

        VkImageBlit blit{};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.mipLevel = level - 1;
        blit.srcSubresource.layerCount = 1;
        blit.srcOffsets[1] = {srcWidth, srcHeight, 1};
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.mipLevel = level;
        blit.dstSubresource.layerCount = 1;
        blit.dstOffsets[1] = {dstWidth, dstHeight, 1};
        vkCmdBlitImage(cmd,
                       image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &blit, VK_FILTER_LINEAR);

        // level-1 is finished: hand it to the fragment shader.
        VkImageMemoryBarrier toShader = mipBarrier(image, level - 1, 1,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toShader);

        srcWidth = dstWidth;
        srcHeight = dstHeight;
    }

    // The last level was only ever written (by the copy when there is one level).
    VkImageMemoryBarrier lastToShader = mipBarrier(image, mipLevels - 1, 1,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &lastToShader);
}

} // namespace

Result<std::shared_ptr<Texture>> TextureLoader::load(const std::string& path) {
    LOG_DEBUG(RENDERING, "Loading texture from path: {}", path);

    int texWidth, texHeight, texChannels;
    // Force 4 channels (RGBA) for consistency with Vulkan formats
    stbi_uc* pixels = stbi_load(path.c_str(), &texWidth, &texHeight, &texChannels, STBI_rgb_alpha);
    
    if (!pixels) {
        return Result<std::shared_ptr<Texture>>(Error("Failed to load texture image: " + path));
    }

    const uint32_t width = static_cast<uint32_t>(texWidth);
    const uint32_t height = static_cast<uint32_t>(texHeight);
    const VkDeviceSize imageSize = static_cast<VkDeviceSize>(width) * height * 4;
    const VkFormat format = VK_FORMAT_R8G8B8A8_SRGB; // sRGB: the sampler decodes to linear

    // Mips are generated on the GPU by blitting with linear filtering, which the
    // format must support in optimal tiling. Every desktop GPU does for RGBA8
    // sRGB, but it is optional in the spec, so fall back to a single level.
    uint32_t mipLevels = fullMipChainLength(width, height);
    VkFormatProperties formatProps{};
    vkGetPhysicalDeviceFormatProperties(m_device.getPhysicalDevice(), format, &formatProps);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT
                                      | VK_FORMAT_FEATURE_BLIT_DST_BIT
                                      | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((formatProps.optimalTilingFeatures & needed) != needed) {
        LOG_WARN(RENDERING, "Linear blits unsupported for texture format; loading {} without mipmaps", path);
        mipLevels = 1;
    }

    // TRANSFER_SRC as well as DST: each mip level is blitted from the one above it.
    auto imageResult = m_memoryManager->createImage(
        width, height, format,
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        false, mipLevels);

    if (!imageResult) {
        stbi_image_free(pixels);
        return Result<std::shared_ptr<Texture>>(imageResult.getError());
    }
    auto textureImage = imageResult.getValue();

    auto stagingResult = m_memoryManager->createStagingBuffer(imageSize);
    if (!stagingResult) {
        stbi_image_free(pixels);
        return Result<std::shared_ptr<Texture>>(stagingResult.getError());
    }
    auto staging = stagingResult.getValue();
    auto copyResult = staging->copyData(pixels, imageSize);

    // The pixels are in the staging buffer now (or the copy failed); either way we are done with them.
    stbi_image_free(pixels);

    if (!copyResult) {
        return Result<std::shared_ptr<Texture>>(copyResult.getError());
    }

    // One submit: copy level 0, then build the chain. executeTransfer waits for
    // the queue, so the staging buffer outlives the commands that read it.
    auto uploadResult = m_memoryManager->executeTransfer([&](VkCommandBuffer cmd) {
        recordUploadWithMips(cmd, staging->getHandle(), textureImage->getHandle(),
                             width, height, mipLevels);
    });
    if (!uploadResult) {
        return Result<std::shared_ptr<Texture>>(uploadResult.getError());
    }

    const float anisotropy = std::min(kPreferredAnisotropy, m_device.getMaxSamplerAnisotropy());
    auto texture = std::make_shared<Texture>(path, m_device.getDevice(), textureImage, anisotropy);

    LOG_INFO(RENDERING, "Loaded texture {} ({}x{}, {} mip levels, {}x anisotropy)",
             path, width, height, mipLevels, anisotropy);
    return Result(texture);
}

} // namespace vkeng
