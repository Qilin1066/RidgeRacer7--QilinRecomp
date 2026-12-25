// The graphics memory of FSR 3's many small images, in a few blocks: each had an allocation of its own (about 50 for frame
// generation, 23 for the upscaler), and a driver promises 4096 in all and takes its time over each one.
#pragma once

#include <volk.h>

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace rr7::fsr3 {

// Where an image goes: a block (an allocation) and its place in it.
struct ImagePlace {
    uint32_t block = 0;
    VkDeviceSize offset = 0;
};
struct ImageBlock {
    uint32_t type = 0;
    VkDeviceSize size = 0;
};

// Images of these requirements laid out in blocks of up to `most` bytes (a larger image: a block of its own), each block of
// one memory type: device-local where the image allows one, else the first it allows.
inline constexpr VkDeviceSize kImageBlockBytes = VkDeviceSize{64} << 20;
inline std::vector<ImagePlace> place_images(std::span<const VkMemoryRequirements> wants, const VkPhysicalDeviceMemoryProperties& memory,
                                            std::vector<ImageBlock>& blocks, VkDeviceSize most = kImageBlockBytes) {
    const auto type_of = [&](uint32_t allowed) {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((allowed & (1u << i)) && (memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if (allowed & (1u << i)) return i;
        return 0u;
    };
    blocks.clear();
    std::vector<ImagePlace> places;
    places.reserve(wants.size());
    for (const VkMemoryRequirements& want : wants) {
        const uint32_t type = type_of(want.memoryTypeBits);
        const VkDeviceSize align = std::max<VkDeviceSize>(want.alignment, 1);
        uint32_t at = 0;
        VkDeviceSize offset = 0;
        for (; at < blocks.size(); ++at) {
            offset = (blocks[at].size + align - 1) / align * align;
            if (blocks[at].type == type && offset + want.size <= most) break;
        }
        if (at == blocks.size()) blocks.push_back({type, 0}), offset = 0;
        blocks[at].size = offset + want.size;
        places.push_back({at, offset});
    }
    return places;
}

class ImageMemory {
public:
    // Memory for these images (each just made), bound to them. On a failure what was allocated stays until free().
    VkResult bind(VkDevice device, const VkPhysicalDeviceMemoryProperties& memory, std::span<const VkImage> images) {
        std::vector<VkMemoryRequirements> wants(images.size());
        for (size_t i = 0; i < images.size(); ++i) vkGetImageMemoryRequirements(device, images[i], &wants[i]);
        std::vector<ImageBlock> blocks;
        const std::vector<ImagePlace> places = place_images(wants, memory, blocks);
        const size_t first = blocks_.size();
        for (const ImageBlock& block : blocks) {
            VkMemoryAllocateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            info.allocationSize = block.size;
            info.memoryTypeIndex = block.type;
            VkDeviceMemory made = VK_NULL_HANDLE;
            if (const VkResult r = vkAllocateMemory(device, &info, nullptr, &made); r != VK_SUCCESS) return r;
            blocks_.push_back(made);
        }
        for (size_t i = 0; i < images.size(); ++i)
            if (const VkResult r = vkBindImageMemory(device, images[i], blocks_[first + places[i].block], places[i].offset); r != VK_SUCCESS) return r;
        return VK_SUCCESS;
    }
    // Once the images are destroyed.
    void free(VkDevice device) {
        for (const VkDeviceMemory m : blocks_) vkFreeMemory(device, m, nullptr);
        blocks_.clear();
    }

private:
    std::vector<VkDeviceMemory> blocks_;
};

}  // namespace rr7::fsr3
