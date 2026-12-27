#pragma once

// A picture of coloured triangles drawn once a frame into an image of its
// own, for a sheet that is fixed to the head. It is not part of the interface:
// the panel, the windows cut out of it and the pointer know nothing of it.

#include "rendering/vk_utils.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <vector>

struct ImDrawList;

namespace wowee::rendering {
class VkContext;
}

namespace wowee::xr {

class HeadPicture {
public:
    HeadPicture() = default;
    explicit HeadPicture(VkExtent2D extent) : extent_(extent), overlay_(true) {}
    /// The next frame's triangles, in units of a `width` by `height` canvas.
    /// `texture` is a set of VkContext::uploadImGuiTexture for all of them, or
    /// null when only their colours count. Clip rectangles are ignored.
    void set(const ImDrawList& list, float width, float height, VkDescriptorSet texture);
    [[nodiscard]] bool pending() const { return !indices_.empty(); }
    void drop() { indices_.clear(); }

    /// Draws what was set and forgets it. `cmd` is outside any render pass;
    /// the image is left in TRANSFER_SRC. False when nothing was drawn.
    bool record(rendering::VkContext& ctx, VkCommandBuffer cmd, VkFormat format,
                VkImage source = VK_NULL_HANDLE, const VkImageBlit* regions = nullptr, uint32_t count = 0, bool backing = false,
                uint32_t cutoutIndices = 0);
    void destroy(rendering::VkContext& ctx);

    [[nodiscard]] VkImage image() const { return image_.image; }
    [[nodiscard]] bool failed() const { return failed_; }

    static constexpr VkExtent2D kExtent{2400, 1275};

private:
    static constexpr uint32_t kFrames = 2;
    static constexpr uint32_t kMaxVertices = 32768;
    static constexpr uint32_t kMaxIndices = 131072;

    struct Vertex {
        float x, y;
        uint32_t colour;
        float u, v;
    };
    bool create(rendering::VkContext& ctx, VkFormat format);

    std::vector<Vertex> vertices_;
    std::vector<uint32_t> indices_;
    rendering::AllocatedImage image_{};
    VkRenderPass pass_ = VK_NULL_HANDLE;
    VkFramebuffer framebuffer_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;  // colours alone
    VkPipeline artPipeline_ = VK_NULL_HANDLE;
    VkPipeline cutoutPipeline_ = VK_NULL_HANDLE;
    VkDescriptorSet texture_ = VK_NULL_HANDLE;
    std::array<rendering::AllocatedBuffer, kFrames> vertexBuffer_{};
    std::array<rendering::AllocatedBuffer, kFrames> indexBuffer_{};
    VkExtent2D extent_ = kExtent;
    bool overlay_ = false;
    bool failed_ = false;
};

}  // namespace wowee::xr
