#include "vulkan-engine/rendering/RenderPass.hpp"
#include <stdexcept>
#include <vector>

namespace vkeng {

    // ============================================================================
    // RenderPass Implementation
    // ============================================================================

    /**
     * @brief Constructs a new RenderPass.
     * @details This constructor sets up a simple render pass with one color attachment
     * and one subpass. It defines how the framebuffer attachments are used during rendering.
     * @param device The logical device.
     * @param colorFormat The format of the color attachment (e.g., the swap chain's format).
     * @param depthFormat The format of the depth attachment.
     * @param colorFinalLayout Layout the rendered (or resolved) color ends in.
     * @param samples Samples per pixel. Above 1, attachment 0 is a multisampled
     * color image, attachment 1 a multisampled depth image, and attachment 2 the
     * single-sample image the color is resolved into.
     */
    RenderPass::RenderPass(VkDevice device, VkFormat colorFormat, VkFormat depthFormat,
                           VkImageLayout colorFinalLayout, VkSampleCountFlagBits samples)
        : device_(device), samples_(samples) {

        const bool multisampled = samples != VK_SAMPLE_COUNT_1_BIT;

        // 1. Define the color attachment.
        // With MSAA this is the multisampled image: every sample is cleared and
        // drawn to, then averaged into the resolve attachment at the end of the
        // subpass. Its per-sample contents are never needed again, so they are
        // not stored (on tiled GPUs they never leave on-chip memory).
        VkAttachmentDescription colorAttachment{};
        colorAttachment.format = colorFormat;
        colorAttachment.samples = samples;
        colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // Clear the attachment at the start.
        colorAttachment.storeOp = multisampled ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                               : VK_ATTACHMENT_STORE_OP_STORE;
        colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;      // We don't care about the previous layout.
        // Presentable, or sampleable by a later pass. The multisampled image is
        // never read outside the pass, so it just stays an attachment.
        colorAttachment.finalLayout = multisampled ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                                   : colorFinalLayout;

        VkAttachmentDescription depthAttachment{};
        depthAttachment.format = depthFormat;
        depthAttachment.samples = samples;  // Must match the color attachment's count.
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depthAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depthAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depthAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depthAttachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // The single-sample image that receives the resolved (averaged) color.
        // Every pixel is overwritten by the resolve, so its old contents are
        // irrelevant (DONT_CARE load), but the result must be kept (STORE).
        VkAttachmentDescription resolveAttachment{};
        resolveAttachment.format = colorFormat;
        resolveAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
        resolveAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        resolveAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        resolveAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        resolveAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        resolveAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        resolveAttachment.finalLayout = colorFinalLayout;

        // 2. Create a reference to the attachment for the subpass.
        VkAttachmentReference colorAttachmentRef{};
        colorAttachmentRef.attachment = 0; // Index into the pAttachments array.
        colorAttachmentRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; // Layout during the subpass.

        VkAttachmentReference depthAttachmentRef{};
        depthAttachmentRef.attachment = 1;
        depthAttachmentRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference resolveAttachmentRef{};
        resolveAttachmentRef.attachment = 2;
        resolveAttachmentRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        // 3. Define the subpass.
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorAttachmentRef;
        subpass.pDepthStencilAttachment = &depthAttachmentRef;
        // The resolve happens at the end of the subpass, as part of the
        // color-attachment-output stage, so the dependencies below cover it.
        subpass.pResolveAttachments = multisampled ? &resolveAttachmentRef : nullptr;

        // 4. Create a subpass dependency.
        // This ensures that the render pass waits for the image to be available before
        // writing to it.
        // When the color target is sampled later (the HDR scene image), it is also
        // sampled by the previous frame's post-processing, so the incoming
        // dependency must also wait for those fragment-shader reads to finish
        // before this pass overwrites the image.
        // The color (or multisampled color) and depth images are shared by both
        // frames in flight, so the previous frame's attachment writes are also
        // made available before this pass writes them again (write-after-write).
        const bool sampledAfterwards = colorFinalLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        std::vector<VkSubpassDependency> dependencies(1);
        VkSubpassDependency& dependency = dependencies[0];
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL; // Implicit subpass before the render pass
        dependency.dstSubpass = 0;                   // Our first (and only) subpass
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                                | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        if (sampledAfterwards) {
            dependency.srcStageMask |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        }
        dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                 | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                                | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                 | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                 | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        if (sampledAfterwards) {
            // Outgoing: the color writes (or the resolve, which also counts as a
            // color attachment write) must land before a later pass samples them.
            VkSubpassDependency out{};
            out.srcSubpass = 0;
            out.dstSubpass = VK_SUBPASS_EXTERNAL;
            out.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            out.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            out.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            out.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            dependencies.push_back(out);
        }

        // 5. Create the render pass.
        VkRenderPassCreateInfo renderPassInfo{};
        renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        std::vector<VkAttachmentDescription> attachments = {colorAttachment, depthAttachment};
        if (multisampled) {
            attachments.push_back(resolveAttachment);
        }
        renderPassInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
        renderPassInfo.pAttachments = attachments.data();
        renderPassInfo.subpassCount = 1;
        renderPassInfo.pSubpasses = &subpass;
        renderPassInfo.dependencyCount = static_cast<uint32_t>(dependencies.size());
        renderPassInfo.pDependencies = dependencies.data();

        if (vkCreateRenderPass(device_, &renderPassInfo, nullptr, &renderPass_) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create render pass!");
        }
    }

    /**
     * @brief Destroys the render pass object.
     */
    RenderPass::~RenderPass() noexcept {
        if (renderPass_ != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device_, renderPass_, nullptr);
        }
    }

} // namespace vkeng