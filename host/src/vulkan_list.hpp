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

}  // namespace qilin::host::detail
