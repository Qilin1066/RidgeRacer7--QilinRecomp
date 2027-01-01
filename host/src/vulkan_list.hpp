#pragma once

#include <volk.h>

#include <vector>

namespace qilin::host::detail {

// The available entries can change between the size query and the read.
template <class T, class Query>
VkResult vulkan_list(std::vector<T>& entries, Query&& query) {
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint32_t count = 0;
        const VkResult measured = query(&count, nullptr);
        if (measured != VK_SUCCESS) return measured;
        std::vector<T> next(count);
        if (count) {
            const VkResult read = query(&count, next.data());
            if (read == VK_INCOMPLETE) continue;
            if (read != VK_SUCCESS) return read;
            if (count > next.size()) return VK_ERROR_INITIALIZATION_FAILED;
            next.resize(count);
        }
        entries.swap(next);
        return VK_SUCCESS;
    }
    return VK_INCOMPLETE;
}

// Whether a graphics device is to be taken over the best so far: by its kind, and of two of a kind (two cards, where the
// first listed was taken, even the weaker) the one with more memory of its own.
inline bool better_device(int score, VkDeviceSize memory, int best_score, VkDeviceSize best_memory) {
    return score != best_score ? score > best_score : memory > best_memory;
}
inline VkDeviceSize own_memory(const VkPhysicalDeviceMemoryProperties& m) {
    VkDeviceSize most = 0;
    for (uint32_t i = 0; i < m.memoryHeapCount; ++i)
        if ((m.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && m.memoryHeaps[i].size > most) most = m.memoryHeaps[i].size;
    return most;
}

}  // namespace qilin::host::detail
