// FSR 3's compute pipelines made side by side: the renderer's thread waits for all of them the first time FSR 3 or its frame
// generation is turned on, and made them one after the other.
#pragma once

#include <volk.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

namespace rr7::fsr3 {

struct PassToCompile {
    std::span<const uint32_t> code;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;  // made
    VkResult result = VK_SUCCESS;
};

inline void compile_pass(VkDevice device, VkPipelineCache cache, PassToCompile& p) {
    VkShaderModuleCreateInfo mi{};
    mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    mi.codeSize = p.code.size_bytes();
    mi.pCode = p.code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    p.result = vkCreateShaderModule(device, &mi, nullptr, &module);
    if (p.result != VK_SUCCESS) return;
    VkComputePipelineCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "CS";  // the SDK's entry point (tools/fsr3_sdk.py keeps it)
    ci.layout = p.layout;
    p.result = vkCreateComputePipelines(device, cache, 1, &ci, nullptr, &p.pipeline);
    vkDestroyShaderModule(device, module, nullptr);
}

// All of them, on up to four threads (this one among them); each one's result is in it. (The game's own threads and the
// renderer's compilers want the other processors.)
inline void compile_passes(VkDevice device, VkPipelineCache cache, std::span<PassToCompile> passes) {
    std::atomic<size_t> next{0};
    const auto work = [&] {
        for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < passes.size();) compile_pass(device, cache, passes[i]);
    };
    std::vector<std::thread> helpers;
    const size_t want = std::min<size_t>({passes.size(), std::max(1u, std::thread::hardware_concurrency()), 4});
    helpers.reserve(want);
    try {
        while (helpers.size() + 1 < want) helpers.emplace_back(work);
    } catch (const std::system_error&) {
        // (No more threads to be had: those there are do it.)
    }
    work();
    for (std::thread& t : helpers) t.join();
}

}  // namespace rr7::fsr3
