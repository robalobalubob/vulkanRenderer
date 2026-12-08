#include "vulkan-engine/core/VulkanDevice.hpp"
#include <stdexcept>
#include <vector>
#include <cstring>

namespace vkeng {
    namespace {
        const std::vector<const char*> kRequiredDeviceExtensions = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME
        };

        bool hasRequiredExtensions(VkPhysicalDevice device) {
            uint32_t extensionCount = 0;
            vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);

            std::vector<VkExtensionProperties> availableExtensions(extensionCount);
            vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, availableExtensions.data());

            for (const char* requiredExtension : kRequiredDeviceExtensions) {
                bool found = false;
                for (const auto& extension : availableExtensions) {
                    if (std::strcmp(requiredExtension, extension.extensionName) == 0) {
                        found = true;
                        break;
                    }
                }

                if (!found) {
                    return false;
                }
            }

            return true;
        }

        bool findGraphicsPresentQueueFamily(VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t& graphicsFamily) {
            uint32_t queueFamilyCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, nullptr);

            std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
            vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, queueFamilies.data());

            for (uint32_t i = 0; i < queueFamilies.size(); i++) {
                if ((queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
                    continue;
                }

                VkBool32 presentSupport = false;
                vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presentSupport);
                if (presentSupport) {
                    graphicsFamily = i;
                    return true;
                }
            }

            return false;
        }

        bool hasSwapChainSupport(VkPhysicalDevice device, VkSurfaceKHR surface) {
            uint32_t formatCount = 0;
            vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount, nullptr);

            uint32_t presentModeCount = 0;
            vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &presentModeCount, nullptr);

            return formatCount > 0 && presentModeCount > 0;
        }
    }

    /**
     * @brief Constructor that orchestrates the device setup process.
     */
    VulkanDevice::VulkanDevice(VkInstance instance, VkSurfaceKHR surface) {
        pickPhysicalDevice(instance, surface);
        createLogicalDevice();
    }

    /**
     * @brief Destructor that ensures the logical device is properly destroyed.
     */
    VulkanDevice::~VulkanDevice() noexcept {
        if (device_ != VK_NULL_HANDLE) {
            vkDestroyDevice(device_, nullptr);
        }
    }

    /**
     * @brief Selects a suitable physical device (GPU) from the available hardware.
     * @details This function iterates through available GPUs and picks the first one
     * that supports both graphics operations and presentation to the given surface.
     */
    void VulkanDevice::pickPhysicalDevice(VkInstance instance, VkSurfaceKHR surface) {
        uint32_t deviceCount = 0;
        vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);
        
        if (deviceCount == 0) {
            throw std::runtime_error("Failed to find GPUs with Vulkan support!");
        }
        
        std::vector<VkPhysicalDevice> devices(deviceCount);
        vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data());
        
        for (const auto& device : devices) {
            uint32_t graphicsFamily = UINT32_MAX;
            if (!hasRequiredExtensions(device)) {
                continue;
            }

            if (!findGraphicsPresentQueueFamily(device, surface, graphicsFamily)) {
                continue;
            }

            if (!hasSwapChainSupport(device, surface)) {
                continue;
            }

            physicalDevice_ = device;
            graphicsFamily_ = graphicsFamily;
            return;
        }
        
        throw std::runtime_error("Failed to find a suitable GPU!");
    }

    /**
     * @brief Creates the logical device interface and retrieves the graphics queue.
     */
    void VulkanDevice::createLogicalDevice() {
        VkDeviceQueueCreateInfo queueCreateInfo{};
        queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueCreateInfo.queueFamilyIndex = graphicsFamily_;
        queueCreateInfo.queueCount = 1;
        
        float queuePriority = 1.0f;
        queueCreateInfo.pQueuePriorities = &queuePriority;
        
        // Enable the optional features we use, but only where the device offers
        // them. Requesting an unsupported feature makes vkCreateDevice fail, so
        // each one is gated on the query and mirrored into a flag that callers
        // consult before relying on it.
        VkPhysicalDeviceFeatures supported{};
        vkGetPhysicalDeviceFeatures(physicalDevice_, &supported);

        fillModeNonSolid_ = supported.fillModeNonSolid == VK_TRUE;
        wideLines_        = supported.wideLines == VK_TRUE;
        largePoints_      = supported.largePoints == VK_TRUE;
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physicalDevice_, &properties);
        if (supported.samplerAnisotropy == VK_TRUE) {
            maxSamplerAnisotropy_ = properties.limits.maxSamplerAnisotropy;
        }

        // MSAA: the scene pass needs the same count for its color and depth
        // attachments, so only counts both support are usable.
        const VkSampleCountFlags counts = properties.limits.framebufferColorSampleCounts
                                        & properties.limits.framebufferDepthSampleCounts;
        maxSampleCount_ = VK_SAMPLE_COUNT_1_BIT;
        for (VkSampleCountFlagBits candidate : {VK_SAMPLE_COUNT_64_BIT, VK_SAMPLE_COUNT_32_BIT,
                                                VK_SAMPLE_COUNT_16_BIT, VK_SAMPLE_COUNT_8_BIT,
                                                VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT}) {
            if (counts & candidate) {
                maxSampleCount_ = candidate;
                break;
            }
        }

        VkPhysicalDeviceFeatures deviceFeatures{};
        deviceFeatures.fillModeNonSolid = fillModeNonSolid_ ? VK_TRUE : VK_FALSE;
        deviceFeatures.wideLines        = wideLines_ ? VK_TRUE : VK_FALSE;
        deviceFeatures.largePoints      = largePoints_ ? VK_TRUE : VK_FALSE;
        deviceFeatures.samplerAnisotropy = maxSamplerAnisotropy_ > 1.0f ? VK_TRUE : VK_FALSE;

        VkDeviceCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        createInfo.pQueueCreateInfos = &queueCreateInfo;
        createInfo.queueCreateInfoCount = 1;
        createInfo.pEnabledFeatures = &deviceFeatures;
        
        // Enable necessary device extensions. The swapchain extension is essential for rendering.
        createInfo.enabledExtensionCount = static_cast<uint32_t>(kRequiredDeviceExtensions.size());
        createInfo.ppEnabledExtensionNames = kRequiredDeviceExtensions.data();
        
        if (vkCreateDevice(physicalDevice_, &createInfo, nullptr, &device_) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create logical device!");
        }
        
        // Retrieve a handle to the newly created graphics queue.
        vkGetDeviceQueue(device_, graphicsFamily_, 0, &graphicsQueue_);
    }
} // namespace vkeng