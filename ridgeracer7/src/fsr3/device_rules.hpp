// What FSR 3's compute passes need of a device beyond what Vulkan promises, checked before they are made (Road Rage's): on
// a device without it the driver was handed a pipeline it can't run, which is undefined: a crash, or a broken picture.
#pragma once

#include <volk.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace rr7::fsr3 {

// What a device lacks for a compute pass, or empty: the storage images its
// layout binds, the workgroup its SPIR-V declares, and subgroup arithmetic
// where the SPIR-V asks for it. FSR 3's passes bind up to 12 storage images
// and have groups of 256, where Vulkan promises 4 and 128 and no subgroup
// arithmetic; the descriptors of other kinds are within what it promises.
inline std::string compute_lacks(std::span<const uint32_t> code, uint32_t storage_images, const VkPhysicalDeviceLimits& limits,
                                 VkSubgroupFeatureFlags subgroup) {
    if (storage_images > limits.maxPerStageDescriptorStorageImages)
        return "only " + std::to_string(limits.maxPerStageDescriptorStorageImages) + " storage images a shader, not " + std::to_string(storage_images);
    constexpr uint32_t kCapability = 17, kArithmetic = 63, kExecutionMode = 16, kLocalSize = 17, kFunction = 54;
    for (size_t at = 5; at < code.size();) {
        const uint32_t words = code[at] >> 16, op = code[at] & 0xFFFF;
        if (!words || words > code.size() - at || op == kFunction) break;
        if (op == kCapability && words == 2 && code[at + 1] == kArithmetic && !(subgroup & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT))
            return "no subgroup arithmetic";
        if (op == kExecutionMode && words == 6 && code[at + 2] == kLocalSize) {
            const uint32_t *size = &code[at + 3], *most = limits.maxComputeWorkGroupSize;
            const uint64_t all = uint64_t(size[0]) * size[1] * size[2];
            if (size[0] > most[0] || size[1] > most[1] || size[2] > most[2] || all > limits.maxComputeWorkGroupInvocations)
                return "no compute workgroups of " + std::to_string(all);
        }
        at += words;
    }
    return {};
}
// compute_lacks' limits, from the device.
struct ComputeLimits {
    VkPhysicalDeviceLimits limits{};
    VkSubgroupFeatureFlags subgroup = 0;
};
inline ComputeLimits compute_limits(VkPhysicalDevice gpu) {
    VkPhysicalDeviceSubgroupProperties subgroup{};
    subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    VkPhysicalDeviceProperties2 props{};
    props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, props.pNext = &subgroup;
    vkGetPhysicalDeviceProperties2(gpu, &props);
    return {props.properties.limits, subgroup.supportedOperations};
}

}  // namespace rr7::fsr3
