// Standalone Vulkan replay of the actual draw palette and GLSL against Blender.
// Run test_xr_twist <compiled test_xr_twist.comp.spv> <wrist_gpu_cases.py output>.
#include "xr/xr_wrist_twist.hpp"
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace wowee::xr;
using glm::mat4;
constexpr unsigned kBatch = 128;
struct Pose {
    mat4 palette[240];
    mat4 vertex[320];
};
static_assert(sizeof(Pose) == 560 * 64);

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
#define VK(call) check((call) == VK_SUCCESS, #call)

int main(int argc, char** argv) try {
    check(argc == 3, "expected SPIR-V and capture cases");
    std::ifstream shader(argv[1], std::ios::binary | std::ios::ate), cases(argv[2], std::ios::binary);
    check(shader && cases && shader.tellg() > 0, "input");
    std::vector<uint32_t> code(static_cast<size_t>(shader.tellg()) / 4);
    shader.seekg(0);
    shader.read(reinterpret_cast<char*>(code.data()), code.size()*4);

    VkInstanceCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    VkInstance instance;
    VK(vkCreateInstance(&ii, nullptr, &instance));
    uint32_t count = 0;
    VK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    check(count > 0, "no Vulkan device");
    std::vector<VkPhysicalDevice> devices(count);
    VK(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    const auto gpu = devices.front();
    VkPhysicalDeviceProperties prop;
    vkGetPhysicalDeviceProperties(gpu, &prop);
    std::cout << prop.deviceName << '\n';
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, nullptr);
    std::vector<VkQueueFamilyProperties> queues(count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, queues.data());
    uint32_t family = 0;
    while (family<count && !(queues[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
    check(family<count, "compute queue");
    float priority = 1;
    VkDeviceQueueCreateInfo qi{};
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkDeviceCreateInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    VkDevice device;
    VK(vkCreateDevice(gpu, &di, nullptr, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = kBatch * sizeof(Pose);
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer buffer;
    VK(vkCreateBuffer(device, &bi, nullptr, &buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mem);
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    constexpr auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    auto& type = alloc.memoryTypeIndex;
    while (type < mem.memoryTypeCount && (!(req.memoryTypeBits & (1u << type)) ||
           (mem.memoryTypes[type].propertyFlags & flags) != flags)) ++type;
    check(type < mem.memoryTypeCount, "host memory");
    VkDeviceMemory memory;
    VK(vkAllocateMemory(device, &alloc, nullptr, &memory));
    VK(vkBindBufferMemory(device, buffer, memory, 0));
    void* mapped;
    VK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped));

    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 1;
    li.pBindings = &binding;
    VkDescriptorSetLayout layout;
    VK(vkCreateDescriptorSetLayout(device, &li, nullptr, &layout));
    VkDescriptorPoolSize size{binding.descriptorType, 1};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = pi.poolSizeCount = 1;
    pi.pPoolSizes = &size;
    VkDescriptorPool pool;
    VK(vkCreateDescriptorPool(device, &pi, nullptr, &pool));
    VkDescriptorSetAllocateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    si.descriptorPool = pool;
    si.descriptorSetCount = 1;
    si.pSetLayouts = &layout;
    VkDescriptorSet set;
    VK(vkAllocateDescriptorSets(device, &si, &set));
    VkDescriptorBufferInfo buf{buffer, 0, bi.size};
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.descriptorCount = 1;
    write.descriptorType = binding.descriptorType;
    write.pBufferInfo = &buf;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    VkPipelineLayoutCreateInfo pli{};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &layout;
    VkPipelineLayout pipelineLayout;
    VK(vkCreatePipelineLayout(device, &pli, nullptr, &pipelineLayout));
    VkShaderModuleCreateInfo mi{};
    mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    mi.codeSize = code.size()*4;
    mi.pCode = code.data();
    VkShaderModule module;
    VK(vkCreateShaderModule(device, &mi, nullptr, &module));
    VkComputePipelineCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = pipelineLayout;
    VkPipeline pipeline;
    VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline));
    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = family;
    VkCommandPool commands;
    VK(vkCreateCommandPool(device, &cpi, nullptr, &commands));
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = commands;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(device, &cai, &cmd));

    std::vector<Pose> batch(kBatch);
    TwistHistory histories[2];
    unsigned poses = 0, vertices = 0, fallback = 0;
    float worst = 0;
    auto read = [&](void* dest, size_t length) {
        check(bool(cases.read(static_cast<char*>(dest), length)), "truncated case");
    };
    while (cases.peek() != EOF) {
        unsigned n = 0;
        for (; n<kBatch && cases.peek()!=EOF; ++n) {
            auto& p = batch[n];
            mat4 h[6];
            read(h, sizeof h);
            const auto& meta = h[0];
            check(meta[0].w == 0 || meta[0].w == 1, "side");
            const auto arm = int(meta[0].w);
            const auto ids = kTwistBones[arm];
            auto& history = histories[arm];
            if (meta[3].y != 0) history = {};
            check(meta[3].x > 0 && meta[3].x <= 320, "vertex count");
            read(p.palette, sizeof p.palette);
            std::fill_n(p.vertex, 320, mat4(0));
            read(p.vertex, size_t(meta[3].x)*sizeof(mat4));
            mat4 local[240]{};
            local[ids.half] = h[4];
            local[ids.end] = h[5];
            TwistPalette output[2]{};
            check(makeTwistPalette(output[arm], history, meta[1].w/1000.0, ids,
                meta[0], meta[1], meta[2], meta[2].w, h[1], h[2], h[3], p.palette, local), "roll");
            check(std::abs(history.angle - meta[3].z) < .0001f, "angle mismatch");
            std::memcpy(p.palette+kTwistFirst, output, sizeof output);
        }
        std::memcpy(mapped, batch.data(), n * sizeof(Pose));
        VK(vkResetCommandPool(device, commands, 0));
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, n, 1, 1);
        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &barrier, 0, nullptr, 0, nullptr);
        VK(vkEndCommandBuffer(cmd));
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        VK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK(vkQueueWaitIdle(queue));
        std::memcpy(batch.data(), mapped, n * sizeof(Pose));
        for (unsigned j=0; j<n; ++j) {
            for (auto& v : batch[j].vertex) {
                if (v[3].w == 0) continue;
                float err = glm::length(glm::vec3(v[0]-v[3]));
                check(std::isfinite(err) && std::isfinite(v[0].w), "nonfinite result");
                if (std::abs(v[0].w) <= 1e-6f) ++fallback;
                worst = std::max(worst, err);
                ++vertices;
            }
        }
        poses += n;
    }
    std::cout << "poses " << poses << " vertices " << vertices << " max error " << worst
              << " normal fallbacks " << fallback << '\n';
    vkDestroyCommandPool(device, commands, nullptr);
    vkDestroyPipeline(device, pipeline, nullptr);
    vkDestroyShaderModule(device, module, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
    vkDestroyDescriptorPool(device, pool, nullptr);
    vkDestroyDescriptorSetLayout(device, layout, nullptr);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, nullptr);
    vkFreeMemory(device, memory, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
    check(poses && vertices && worst < 1e-4f, "Blender position mismatch");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
