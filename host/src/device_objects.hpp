// Every object made on the graphics device, kept count of from its creation to its destruction, so that a device lost while
// the game runs can be let go of whole (Gpu::destroy): Vulkan wants a device's objects destroyed before it, and they are the
// renderer's, the window's and FSR 3's by the thousand. The functions that make and destroy them are wrapped as the device is
// made (volk's pointers, which everything here calls). ImGui has its own pointers, and destroys what it made.
//
// Not kept: what goes with its pool (command buffers, descriptor sets), and queues.
#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "volk.h"

namespace qilin::host::detail {

inline std::mutex& objects_mutex() {
    static std::mutex* const mutex = new std::mutex;  // (never destroyed: threads run as the process ends)
    return *mutex;
}

// One kind of object: made by the function volk has at `kMake`, destroyed by the one at `kDestroy`.
template <auto* kMake, auto* kDestroy, typename Info, typename Handle>
struct ObjectsOf {
    static inline VkResult(VKAPI_PTR* make)(VkDevice, const Info*, const VkAllocationCallbacks*, Handle*) = nullptr;
    static inline void(VKAPI_PTR* destroy)(VkDevice, Handle, const VkAllocationCallbacks*) = nullptr;
    static std::unordered_set<Handle>& all() {
        static auto* const set = new std::unordered_set<Handle>;
        return *set;
    }
    static void note(Handle h) {
        const std::lock_guard lock(objects_mutex());
        all().insert(h);
    }
    static VkResult VKAPI_PTR made(VkDevice device, const Info* info, const VkAllocationCallbacks* allocator, Handle* out) {
        const VkResult r = make(device, info, allocator, out);
        if (r == VK_SUCCESS) note(*out);
        return r;
    }
    static void VKAPI_PTR destroyed(VkDevice device, Handle h, const VkAllocationCallbacks* allocator) {
        if (h) {
            const std::lock_guard lock(objects_mutex());
            all().erase(h);
        }
        destroy(device, h, allocator);
    }
    static void wrap_destroy() {
        destroy = *kDestroy;
        if (destroy) *kDestroy = destroyed;
    }
    static void wrap() {
        make = *kMake;
        if (make) *kMake = made;
        wrap_destroy();
    }
    static void let_go(VkDevice device) {
        std::unordered_set<Handle> left;
        {
            const std::lock_guard lock(objects_mutex());
            left.swap(all());
        }
        for (const Handle h : left) destroy(device, h, nullptr);
    }
};

#define QILIN_OBJECTS(Name, Info) ObjectsOf<&vkCreate##Name, &vkDestroy##Name, Info, Vk##Name>
using Swapchains = ObjectsOf<&vkCreateSwapchainKHR, &vkDestroySwapchainKHR, VkSwapchainCreateInfoKHR, VkSwapchainKHR>;
using Memories = ObjectsOf<&vkAllocateMemory, &vkFreeMemory, VkMemoryAllocateInfo, VkDeviceMemory>;
// (Pipelines are made several at a time, by two functions: only their destruction is the template's.)
struct Pipelines {
    // (Its `make` is never called: any function of that shape does for the template.)
    using Kept = ObjectsOf<&vkCreatePipelineLayout, &vkDestroyPipeline, VkPipelineLayoutCreateInfo, VkPipeline>;
    static inline PFN_vkCreateGraphicsPipelines graphics = nullptr;
    static inline PFN_vkCreateComputePipelines compute = nullptr;
    static void note(uint32_t count, const VkPipeline* out) {
        for (uint32_t i = 0; i < count; ++i)
            if (out[i]) Kept::note(out[i]);
    }
    static VkResult VKAPI_PTR made_graphics(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
                                            const VkAllocationCallbacks* allocator, VkPipeline* out) {
        const VkResult r = graphics(device, cache, count, infos, allocator, out);
        if (r == VK_SUCCESS) note(count, out);
        return r;
    }
    static VkResult VKAPI_PTR made_compute(VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos,
                                           const VkAllocationCallbacks* allocator, VkPipeline* out) {
        const VkResult r = compute(device, cache, count, infos, allocator, out);
        if (r == VK_SUCCESS) note(count, out);
        return r;
    }
    static void wrap() {
        graphics = vkCreateGraphicsPipelines, compute = vkCreateComputePipelines;
        vkCreateGraphicsPipelines = made_graphics, vkCreateComputePipelines = made_compute;
        Kept::wrap_destroy();
    }
    static void let_go(VkDevice device) { Kept::let_go(device); }
};

template <typename... Kinds>
struct AllKinds {
    static void wrap() { (Kinds::wrap(), ...); }
    static void let_go(VkDevice device) { (Kinds::let_go(device), ...); }
};
// In the order they are let go of: what is made of others before those.
using DeviceObjects =
    AllKinds<Swapchains, Pipelines, QILIN_OBJECTS(PipelineLayout, VkPipelineLayoutCreateInfo), QILIN_OBJECTS(DescriptorPool, VkDescriptorPoolCreateInfo),
             QILIN_OBJECTS(DescriptorSetLayout, VkDescriptorSetLayoutCreateInfo), QILIN_OBJECTS(PipelineCache, VkPipelineCacheCreateInfo),
             QILIN_OBJECTS(ShaderModule, VkShaderModuleCreateInfo), QILIN_OBJECTS(Sampler, VkSamplerCreateInfo), QILIN_OBJECTS(ImageView, VkImageViewCreateInfo),
             QILIN_OBJECTS(Image, VkImageCreateInfo), QILIN_OBJECTS(Buffer, VkBufferCreateInfo), Memories, QILIN_OBJECTS(CommandPool, VkCommandPoolCreateInfo),
             QILIN_OBJECTS(QueryPool, VkQueryPoolCreateInfo), QILIN_OBJECTS(Fence, VkFenceCreateInfo), QILIN_OBJECTS(Semaphore, VkSemaphoreCreateInfo)>;
#undef QILIN_OBJECTS

}  // namespace qilin::host::detail
