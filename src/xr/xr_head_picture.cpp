// The picture on the sheet fixed to the head. See xr/xr_head_picture.hpp.

#include "xr/xr_head_picture.hpp"
#include "xr/xr_wrist_anchor.hpp"

#include "core/logger.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"

#include <imgui.h>

#include <cstddef>
#include <cstring>

namespace wowee::xr {

static_assert(rendering::MAX_FRAMES_IN_FLIGHT <= 2, "HeadPicture keeps buffers for two frames");

void HeadPicture::set(const ImDrawList& list, float width, float height, VkDescriptorSet texture) {
    texture_ = texture;
    vertices_.clear();
    indices_.clear();
    if (width <= 0.0f || height <= 0.0f) return;
    if (list.VtxBuffer.Size > static_cast<int>(kMaxVertices) || list.IdxBuffer.Size > static_cast<int>(kMaxIndices)) {
        static bool said = false;
        if (!said) LOG_WARNING("VR head picture: too many triangles - not drawn");
        said = true;
        return;
    }
    vertices_.reserve(static_cast<size_t>(list.VtxBuffer.Size));
    for (const ImDrawVert& v : list.VtxBuffer) {
        vertices_.push_back({v.pos.x / width * 2.0f - 1.0f, v.pos.y / height * 2.0f - 1.0f, v.col, v.uv.x, v.uv.y});
    }
    indices_.assign(list.IdxBuffer.begin(), list.IdxBuffer.end());
}

bool HeadPicture::create(rendering::VkContext& ctx, VkFormat format) {
    const VkDevice device = ctx.getDevice();
    image_ = rendering::createImage(device, ctx.getAllocator(), extent_.width, extent_.height, format,
                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        (overlay_ ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0u));
    if (image_.image == VK_NULL_HANDLE) return false;

    VkAttachmentDescription attachment{};
    attachment.format = format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = overlay_ ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = overlay_ ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;
    // One image for all frames: the last frame's copy out of it comes before,
    // this frame's after.
    VkSubpassDependency order[2]{};
    order[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    order[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    order[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    order[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    order[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    order[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    order[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    order[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    order[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    order[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo passInfo{};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    passInfo.attachmentCount = 1;
    passInfo.pAttachments = &attachment;
    passInfo.subpassCount = 1;
    passInfo.pSubpasses = &subpass;
    passInfo.dependencyCount = 2;
    passInfo.pDependencies = order;
    if (vkCreateRenderPass(device, &passInfo, nullptr, &pass_) != VK_SUCCESS) return false;

    VkFramebufferCreateInfo framebufferInfo{};
    framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebufferInfo.renderPass = pass_;
    framebufferInfo.attachmentCount = 1;
    framebufferInfo.pAttachments = &image_.imageView;
    framebufferInfo.width = extent_.width;
    framebufferInfo.height = extent_.height;
    framebufferInfo.layers = 1;
    if (vkCreateFramebuffer(device, &framebufferInfo, nullptr, &framebuffer_) != VK_SUCCESS) return false;

    // The layout the interface's textures are made for.
    VkDescriptorSetLayoutBinding binding{};
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    setLayout_ = rendering::createDescriptorSetLayout(device, {binding});
    if (!setLayout_) return false;
    layout_ = rendering::createPipelineLayout(device, {setLayout_}, {});
    rendering::VkShaderModule vert, frag, art;
    if (!layout_ || !vert.loadFromFile(device, "assets/shaders/vr_head.vert.spv") ||
        !frag.loadFromFile(device, "assets/shaders/vr_head.frag.spv") ||
        !art.loadFromFile(device, "assets/shaders/vr_head_art.frag.spv")) {
        return false;
    }
    const auto build = [&](const rendering::VkShaderModule& shade, bool under = false, bool erase = false) {
        auto blend = rendering::PipelineBuilder::blendAlpha();
        if (erase) {
            // Zero premultiplied RGB as well as alpha in the negative space.
            blend.blendEnable = VK_TRUE;
            blend.srcColorBlendFactor = blend.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            blend.srcAlphaBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        } else if (under) {
            // Premultiplied UI over a local solid backing. Keep every marker
            // and leave the source window and all other wrist pixels alone.
            blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
            blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        }
        return rendering::PipelineBuilder()
                    .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                shade.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                    .setVertexInput({{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX}},
                                    {{0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, x)},
                                     {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, colour)},
                                     {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, u)}})
                    .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                    .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                    .setNoDepthTest()
                    .setColorBlendAttachment(blend)
                    .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                    .setLayout(layout_)
                    .setRenderPass(pass_)
                    .setDynamicStates(rendering::viewportAndScissorDynamic())
                    .build(device, ctx.getPipelineCache());
    };
    pipeline_ = build(frag, overlay_);
    artPipeline_ = build(art);
    if (overlay_ && meridianMode()) cutoutPipeline_ = build(frag,false,true);
    vert.destroy();
    frag.destroy();
    art.destroy();
    if (!pipeline_ || !artPipeline_) return false;

    for (uint32_t i = 0; i < kFrames; ++i) {
        vertexBuffer_[i] = rendering::createBuffer(ctx.getAllocator(), kMaxVertices * sizeof(Vertex),
                                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
        indexBuffer_[i] = rendering::createBuffer(ctx.getAllocator(), kMaxIndices * sizeof(uint32_t),
                                                  VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
        if (!vertexBuffer_[i].info.pMappedData || !indexBuffer_[i].info.pMappedData) return false;
    }
    LOG_INFO("VR head picture: ", extent_.width, "x", extent_.height);
    return true;
}

bool HeadPicture::record(rendering::VkContext& ctx, VkCommandBuffer cmd, VkFormat format,
                         VkImage source, const VkImageBlit* regions, uint32_t count, bool backing, uint32_t cutoutIndices) {
    if (overlay_ && (!source || !regions || !count)) return false;
    if (failed_ || indices_.empty()) return false;
    if (pipeline_ == VK_NULL_HANDLE && !create(ctx, format)) {
        LOG_WARNING("VR head picture: not created - what it shows goes on the panel");
        destroy(ctx);
        failed_ = true;
        return false;
    }
    const uint32_t backingCount = cutoutIndices ? 12u : 6u;
    if (cutoutIndices && (!cutoutPipeline_ || cutoutIndices+backingCount > indices_.size())) return false;
    const uint32_t frame = ctx.getCurrentFrame();
    const auto fill = [&](const rendering::AllocatedBuffer& buffer, const void* data, size_t bytes) {
        std::memcpy(buffer.info.pMappedData, data, bytes);
        vmaFlushAllocation(ctx.getAllocator(), buffer.allocation, 0, bytes);
    };
    fill(vertexBuffer_[frame], vertices_.data(), vertices_.size() * sizeof(Vertex));
    fill(indexBuffer_[frame], indices_.data(), indices_.size() * sizeof(uint32_t));

    if (overlay_) {
        // The wrist copies only small, non-overlapping regions of the finished UI.
        // Reuse one offscreen image, waiting for the previous transfer out.
        const auto barrier = [&](VkImageLayout from, VkImageLayout to) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image_.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier(VK_IMAGE_LAYOUT_UNDEFINED, dst);
        const VkClearColorValue ink{{0.055f, 0.094f, 0.114f, 1.0f}};
        const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, image_.image, dst, &ink, 1, &whole);
        barrier(dst, dst);
        vkCmdBlitImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image_.image, dst,
                       count, regions, VK_FILTER_LINEAR);
        barrier(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    const VkClearValue clear{};
    VkRenderPassBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = pass_;
    begin.framebuffer = framebuffer_;
    begin.renderArea.extent = extent_;
    begin.clearValueCount = 1;
    begin.pClearValues = &clear;
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent_.width), static_cast<float>(extent_.height),
                              0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, extent_};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, texture_ ? artPipeline_ : pipeline_);
    if (texture_) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &texture_, 0, nullptr);
    }
    const VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer_[frame].buffer, &zero);
    vkCmdBindIndexBuffer(cmd, indexBuffer_[frame].buffer, 0, VK_INDEX_TYPE_UINT32);
    // The first quads back the map and, for Meridian, the portrait.
    uint32_t first = 0;
    if (overlay_ && backing && texture_ && indices_.size() >= backingCount) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
        vkCmdDrawIndexed(cmd, backingCount, 1, 0, 0, 0);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, artPipeline_);
        first = backingCount;
    }
    const auto end = static_cast<uint32_t>(indices_.size()) - cutoutIndices;
    vkCmdDrawIndexed(cmd, end - first, 1, first, 0, 0);
    if (cutoutIndices) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cutoutPipeline_);
        vkCmdDrawIndexed(cmd, cutoutIndices, 1, end, 0, 0);
    }
    vkCmdEndRenderPass(cmd);
    drop();
    return true;
}

void HeadPicture::destroy(rendering::VkContext& ctx) {
    const VkDevice device = ctx.getDevice();
    for (auto* buffers : {&vertexBuffer_, &indexBuffer_}) {
        for (rendering::AllocatedBuffer& buffer : *buffers) {
            if (buffer.buffer != VK_NULL_HANDLE) rendering::destroyBuffer(ctx.getAllocator(), buffer);
            buffer = {};
        }
    }
    if (pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline_, nullptr);
    if (cutoutPipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(device, cutoutPipeline_, nullptr);
    cutoutPipeline_ = VK_NULL_HANDLE;
    if (artPipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(device, artPipeline_, nullptr);
    if (setLayout_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, setLayout_, nullptr);
    if (layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, layout_, nullptr);
    if (framebuffer_ != VK_NULL_HANDLE) vkDestroyFramebuffer(device, framebuffer_, nullptr);
    if (pass_ != VK_NULL_HANDLE) vkDestroyRenderPass(device, pass_, nullptr);
    if (image_.image != VK_NULL_HANDLE) rendering::destroyImage(device, ctx.getAllocator(), image_);
    pipeline_ = VK_NULL_HANDLE;
    artPipeline_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    layout_ = VK_NULL_HANDLE;
    framebuffer_ = VK_NULL_HANDLE;
    pass_ = VK_NULL_HANDLE;
    image_ = {};
    drop();
}

}  // namespace wowee::xr
