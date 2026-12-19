#pragma once

#include <vulkan/vulkan.h>

namespace wowee::rendering {

// An upload on another queue is not covered by a graphics-queue barrier,
// even when the two queues have the same family index.
struct UploadOrder {
    bool secondQueue;
    bool waitOnHost;
};

constexpr UploadOrder uploadOrder(bool hasSecondQueue, bool requestSecondQueue, bool forceWait) {
    const bool separate = hasSecondQueue && requestSecondQueue;
    return {separate, separate || forceWait};
}

inline VkMemoryBarrier2 uploadDependency() {
    VkMemoryBarrier2 barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    // Includes vertex/index fetch, shader reads, later copies and RT builds.
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    return barrier;
}

} // namespace wowee::rendering
