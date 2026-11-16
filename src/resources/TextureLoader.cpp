#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include <algorithm>
#include <cstdint>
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

Result<std::shared_ptr<Texture>> TextureLoader::load(const std::string& path) {
    LOG_DEBUG(RENDERING, "Loading texture from path: {}", path);

    int texWidth, texHeight, texChannels;
    // Force 4 channels (RGBA) for consistency with Vulkan formats
    stbi_uc* pixels = stbi_load(path.c_str(), &texWidth, &texHeight, &texChannels, STBI_rgb_alpha);

    if (!pixels) {
        return Result<std::shared_ptr<Texture>>(Error("Failed to load texture image: " + path));
    }

    // sRGB format: colour textures are authored gamma-encoded, and the sampler
    // decodes them to linear on read.
    auto result = createFromPixels(path, pixels, static_cast<uint32_t>(texWidth),
                                   static_cast<uint32_t>(texHeight), VK_FORMAT_R8G8B8A8_SRGB);

    // The pixels have been copied into a staging buffer by now.
    stbi_image_free(pixels);

    if (result) {
        LOG_INFO(RENDERING, "Successfully loaded texture: {} ({}x{})", path, texWidth, texHeight);
    }
    return result;
}

Result<std::shared_ptr<Texture>> TextureLoader::loadFromMemory(const std::string& name, const uint8_t* encoded,
                                                              size_t size, TextureColorSpace colorSpace) {
    if (size > static_cast<size_t>(INT32_MAX)) {
        return Result<std::shared_ptr<Texture>>(Error("Encoded image too large: " + name));
    }
    int texWidth, texHeight, texChannels;
    stbi_uc* pixels = stbi_load_from_memory(encoded, static_cast<int>(size), &texWidth, &texHeight,
                                            &texChannels, STBI_rgb_alpha);
    if (!pixels) {
        return Result<std::shared_ptr<Texture>>(
            Error("Failed to decode image " + name + ": " + stbi_failure_reason()));
    }

    const VkFormat format = colorSpace == TextureColorSpace::Srgb ? VK_FORMAT_R8G8B8A8_SRGB
                                                                  : VK_FORMAT_R8G8B8A8_UNORM;
    auto result = createFromPixels(name, pixels, static_cast<uint32_t>(texWidth),
                                   static_cast<uint32_t>(texHeight), format);
    stbi_image_free(pixels);

    if (result) {
        LOG_INFO(RENDERING, "Decoded texture: {} ({}x{}, {})", name, texWidth, texHeight,
                 colorSpace == TextureColorSpace::Srgb ? "sRGB" : "linear");
    }
    return result;
}

Result<std::shared_ptr<Texture>> TextureLoader::createFromPixels(const std::string& name, const void* pixels,
                                                                uint32_t width, uint32_t height,
                                                                VkFormat format) {
    const VkDeviceSize imageSize = static_cast<VkDeviceSize>(width) * height * 4;

    // A full mip chain halves down to 1x1: floor(log2(largest side)) + 1 levels.
    // The chain is built by linear-filtered blits, which the format must
    // support; otherwise fall back to a single level (still correct, just aliased).
    uint32_t mipLevels = 1;
    VkFormatProperties formatProps;
    vkGetPhysicalDeviceFormatProperties(m_device.getPhysicalDevice(), format, &formatProps);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((formatProps.optimalTilingFeatures & needed) == needed) {
        for (uint32_t side = std::max(width, height); side > 1; side /= 2) ++mipLevels;
    } else {
        LOG_WARN(RENDERING, "Format {} cannot be blit-filtered; {} gets no mipmaps",
                 static_cast<int>(format), name);
    }

    // Device-local image. TRANSFER_SRC because each level is read to make the next.
    auto imageResult = m_memoryManager->createImage(
        width, height, format,
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        false, mipLevels);
    if (!imageResult) {
        return Result<std::shared_ptr<Texture>>(imageResult.getError());
    }
    auto textureImage = imageResult.getValue();

    // Upload the pixel data (this handles staging and command buffers)
    auto uploadResult = m_memoryManager->uploadToImage(textureImage, pixels, imageSize, width, height);
    if (!uploadResult) {
        return Result<std::shared_ptr<Texture>>(uploadResult.getError());
    }

    LOG_DEBUG(RENDERING, "Texture {}: {}x{}, {} mip levels, {}x anisotropy",
              name, width, height, mipLevels, m_device.maxSamplerAnisotropy());

    // The Texture resource holds the image and a sampler
    // Use the device's full anisotropy (16x on desktop GPUs); 1.0 if unsupported
    auto texture = std::make_shared<Texture>(name, m_device.getDevice(), textureImage,
                                             m_device.maxSamplerAnisotropy());
    return Result(texture);
}

} // namespace vkeng
