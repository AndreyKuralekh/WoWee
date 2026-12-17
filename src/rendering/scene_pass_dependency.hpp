#pragma once

#include <vulkan/vulkan.h>

namespace wowee::rendering {

// Keep render-pass compatibility across the main scene, the continuation
// for water/particles and the reflection pass using scene pipelines.
inline VkSubpassDependency sceneAttachmentDependency() {
    // These framebuffers share their depth, MSAA colour and depth-resolve
    // images across frames. UNDEFINED discards contents, but does not order
    // the new layout transition after the previous frame's writes. Include
    // prior layout transitions as well as attachment writes in availability,
    // and wait for readers (HiZ, water copies and post-processing) to finish.
    // Depth resolves use COLOR_ATTACHMENT_OUTPUT, while depth stores can run
    // in LATE_FRAGMENT_TESTS. The old zero source access mask left both reuse
    // and the resolve at vkCmdEndRenderPass with write-after-write hazards.
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dependency.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    return dependency;
}

} // namespace wowee::rendering
