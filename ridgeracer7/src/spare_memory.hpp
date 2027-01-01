// Graphics memory for what the game can go on without, and what is given back first where memory is short. Apart from the
// renderer, so that a test can go through it (picture_rules_test).
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

#include "picture_memory.hpp"
#include "qilin/host/vulkan.hpp"

namespace rr7 {

// A buffer in memory of exactly these properties, mapped if the CPU writes it; none (its `buffer` null) where there is no memory for it,
// asked for once: the caller goes on without.
inline qilin::host::Buffer spare_buffer(const qilin::host::Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties) {
    qilin::host::Buffer b;
    b.size = size;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size, info.usage = usage;
    if (vkCreateBuffer(gpu.device, &info, nullptr, &b.buffer) != VK_SUCCESS) return {};
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(gpu.device, b.buffer, &need);
    constexpr VkMemoryPropertyFlags kNotOurs = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT;  // (host::image_memory)
    VkDeviceSize largest = 0;
    for (uint32_t i = 0; i < gpu.memory.memoryHeapCount; ++i) {
        const VkMemoryHeap& heap = gpu.memory.memoryHeaps[i];
        if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && heap.size > largest) largest = heap.size;
    }
    for (uint32_t i = 0; i < gpu.memory.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags has = gpu.memory.memoryTypes[i].propertyFlags;
        if (!((need.memoryTypeBits >> i) & 1) || (has & properties) != properties || (has & kNotOurs)) continue;
        // (Nor, for what only the GPU uses, the small window some cards give the CPU onto their memory: the driver and the arenas need it.)
        if (!(properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (has & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            gpu.memory.memoryHeaps[gpu.memory.memoryTypes[i].heapIndex].size < largest / 2)
            continue;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = need.size, mai.memoryTypeIndex = i;
        if (vkAllocateMemory(gpu.device, &mai, nullptr, &b.memory) != VK_SUCCESS) {
            b.memory = VK_NULL_HANDLE;
            continue;
        }
        if (vkBindBufferMemory(gpu.device, b.buffer, b.memory, 0) == VK_SUCCESS &&
            (!(properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || vkMapMemory(gpu.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped) == VK_SUCCESS))
            return b;
        break;
    }
    if (b.memory) vkFreeMemory(gpu.device, b.memory, nullptr);
    vkDestroyBuffer(gpu.device, b.buffer, nullptr);
    return {};
}

// A kept texture no draw has had for long: for how many batches, and its image's bytes.
struct UnusedTexture {
    uint64_t batches = 0, bytes = 0;
};
// Of these, the longest unused first, how many are let go of for the cache to be within its number and its bytes again.
constexpr size_t textures_to_let_go(std::span<const UnusedTexture> longest_first, size_t over_number, uint64_t over_bytes) {
    size_t n = 0;
    for (uint64_t freed = 0; n < longest_first.size() && (n < over_number || freed < over_bytes); ++n) freed += longest_first[n].bytes;
    return n;
}
// The textures' bytes past which those long unused are let go: half of what the program may have. (By their number alone, a texture
// pack's large pictures filled any card's memory long before there were too many of them.)
// `decoded`: the GPU takes none of the game's compressed forms, and its textures are four to eight times as large there: the 37 MB a
// race's frame has are up to 296. Three quarters then, and at least 1 GB, or a lap's were let go of and decoded again at the next.
constexpr uint64_t most_texture_bytes(const GraphicsMemory& memory, bool decoded) {
    const uint64_t least = uint64_t{decoded ? 1024u : 256u} << 20, part = decoded ? memory.may / 4 * 3 : memory.may / 2;
    return part > least ? part : least;
}

// More graphics memory in use than this program may have, looked at every two seconds or so: what is done about it.
enum class MemoryStep { none, textures, smaller, say };
// `over`: how many looks in a row found it so, this one with them. First the textures long unused, which nobody misses; where it goes
// on for ten seconds the picture a step smaller, or, where there is no smaller one, a line in the log, once.
constexpr MemoryStep memory_step(uint32_t over, bool can_shrink) {
    constexpr uint32_t kShrinkAfter = 5;
    if (over == 0) return MemoryStep::none;
    if (over == kShrinkAfter) return can_shrink ? MemoryStep::smaller : MemoryStep::say;
    return over < kShrinkAfter ? MemoryStep::textures : MemoryStep::none;
}

// The replacements of a texture pack that go up in one flip's frame: at least one, and others while they are no more than kMost bytes
// together. (A course begins with hundreds read at once: all in one frame, it stood still for them, and the memory they go through
// grew to hundreds of MB for good. Their textures are drawn as the game has them for a few frames more.)
class PackRoom {
public:
    static constexpr uint64_t kMost = uint64_t{32} << 20;
    constexpr bool holds(uint64_t flip, uint64_t bytes) {
        if (flip_ != flip) flip_ = flip, bytes_ = 0;
        return !bytes_ || bytes_ + bytes <= kMost;
    }
    constexpr void add(uint64_t bytes) { bytes_ += bytes; }

private:
    uint64_t flip_ = UINT64_MAX, bytes_ = 0;
};

// Whether something that can be turned off has been off for so many flips: true once, at the flip its memory is given back.
class OffFor {
public:
    static constexpr uint32_t kFlips = 300, kFlipsEased = 5 * 60 * 60;  // (five seconds; five minutes, where it may come back by itself)
    constexpr bool turn(bool off, uint32_t after = kFlips) {
        if (!off) return flips_ = 0, given_ = false;
        if (given_ || ++flips_ < after) return false;
        return given_ = true;
    }

private:
    uint32_t flips_ = 0;
    bool given_ = true;  // (never on yet: nothing to give back)
};

}  // namespace rr7
