#pragma once

#include "vulkan-engine/resources/ResourceManager.hpp"
#include "vulkan-engine/resources/Texture.hpp"
#include "vulkan-engine/core/MemoryManager.hpp"
#include "vulkan-engine/core/VulkanDevice.hpp"

namespace vkeng {

    class TextureLoader : public ResourceLoader<Texture> {
    public:
        explicit TextureLoader(std::shared_ptr<MemoryManager> memoryManager, VulkanDevice& device);

        Result<std::shared_ptr<Texture>> load(const std::string& path) override;
        bool canLoad(const std::string& path) override;

        /**
         * @brief Creates a texture from RGBA8 pixels already in memory
         * @param name Resource name (a file path for loaded textures)
         * @param pixels width * height * 4 bytes, rows top to bottom
         * @param width Width in texels
         * @param height Height in texels
         * @param format VK_FORMAT_R8G8B8A8_SRGB for colour data, _UNORM for data maps
         * @return The texture, or an error if the image could not be created or uploaded
         *
         * @details load() decodes a file and calls this, so procedural textures
         * (such as the model viewer's checker floor) take exactly the same
         * upload path as file textures.
         */
        Result<std::shared_ptr<Texture>> createFromPixels(const std::string& name, const void* pixels,
                                                          uint32_t width, uint32_t height,
                                                          VkFormat format = VK_FORMAT_R8G8B8A8_SRGB);

    private:
        std::shared_ptr<MemoryManager> m_memoryManager;
        VulkanDevice& m_device;
    };

} // namespace vkeng