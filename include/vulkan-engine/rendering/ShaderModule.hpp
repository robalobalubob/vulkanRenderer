#pragma once

#include <vulkan/vulkan.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace vkeng {

/**
 * @brief Loads a compiled SPIR-V file into a shader module. Throws on failure.
 *
 * The caller owns the module. A pipeline keeps what it needs from its modules,
 * so they can be destroyed as soon as the pipeline is created.
 */
inline VkShaderModule loadShaderModule(VkDevice device, const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::ate | std::ios::binary);
    if (!file.is_open()) {
        throw std::runtime_error("Failed to open shader: " + path.string());
    }
    const size_t size = static_cast<size_t>(file.tellg());
    std::vector<char> code(size);
    file.seekg(0);
    file.read(code.data(), static_cast<std::streamsize>(size));

    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = code.size();
    info.pCode = reinterpret_cast<const uint32_t*>(code.data());
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &info, nullptr, &module) != VK_SUCCESS) {
        throw std::runtime_error("Failed to create shader module: " + path.string());
    }
    return module;
}

} // namespace vkeng
