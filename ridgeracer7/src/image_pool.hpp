// The images' memory: the renderer's textures' in a few large blocks, its surfaces' of their own.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include "render_pool.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace host = qilin::host;

// Textures' images in a few large blocks of the GPU's memory (render_pool.hpp says why): an image is bound at a place
// in a block of a memory type it takes, a new block made when none has room; one larger than a quarter of a block has
// memory of its own, as before. The RSX's thread only (images are made in draws and let go at flushes).
class TexturePool {
public:
    static constexpr VkDeviceSize kBlockBytes = VkDeviceSize{64} << 20;
    struct Slot {
        int32_t block = -1;  // -1: the image's own memory (host::Image::memory), or none yet
        VkDeviceSize at = 0, bytes = 0;  // (the bytes of its own memory too: bytes())
    };
    // Memory for an image that is only copied to and read: bound in a block (returned), or of its own (in `own`, the slot's
    // block -1). Where there is none left, `give_back` is asked for the blocks nothing is in, and it is tried again for some
    // three seconds: another program's hold on the memory passes, and the game stopped for it at once.
    Slot bind(const host::Gpu& gpu, VkImage image, VkDeviceMemory& own, const std::function<void()>& give_back) {
        return *try_bind(gpu, image, own, give_back, false);
    }
    // The same; `or_not`: none where there is still no memory after a tenth of a second, for one that can be done without.
    std::optional<Slot> try_bind(const host::Gpu& gpu, VkImage image, VkDeviceMemory& own, const std::function<void()>& give_back, bool or_not = true) {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(gpu.device, image, &req);
        if (req.size <= kBlockBytes / 4) {
            for (size_t i = 0; i <= blocks_.size(); ++i) {
                if (i == blocks_.size() || !blocks_[i].memory) {  // (one more, or a block let go made again)
                    const uint32_t type = gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                    mai.allocationSize = kBlockBytes, mai.memoryTypeIndex = type;
                    VkDeviceMemory memory = VK_NULL_HANDLE;
                    if (vkAllocateMemory(gpu.device, &mai, nullptr, &memory) != VK_SUCCESS) break;  // (no room for a block: its own, below)
                    if (i == blocks_.size()) blocks_.push_back(Block{memory, type, BlockSpace(kBlockBytes)});
                    else blocks_[i] = Block{memory, type, BlockSpace(kBlockBytes)};
                }
                Block& b = blocks_[i];
                if (!((req.memoryTypeBits >> b.type) & 1)) continue;
                if (const auto at = b.space.take(req.size, req.alignment)) {
                    host::check(vkBindImageMemory(gpu.device, image, b.memory, *at), "vkBindImageMemory");
                    bytes_ += req.size;
                    return Slot{static_cast<int32_t>(i), *at, req.size};
                }
            }
        }
        if (!own_memory(gpu, image, req, own, give_back, or_not)) return std::nullopt;
        bytes_ += req.size;
        return Slot{-1, 0, req.size};
    }
    // Memory of its own for an image that is drawn into, taken as it is bound; freed with it (host::Image::destroy). Never a
    // place in a block, nor memory taken ahead: with NVIDIA's 581.80 on a GTX 1080 Ti, an image to draw into, bound in
    // memory older than the last work submitted just after buffers were allocated in the GPU's memory that the CPU writes,
    // lost all that was drawn into it for as long as it lived. (One only copied to, a texture's, doesn't.) It costs about a
    // millisecond an image; a surface's is kept for good.
    // `or_not`: where there is none after a tenth of a second, false, for one that can be made smaller.
    bool bind_own(const host::Gpu& gpu, VkImage image, VkDeviceMemory& own, const std::function<void()>& give_back, bool or_not = false) {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(gpu.device, image, &req);
        return own_memory(gpu, image, req, own, give_back, or_not);
    }
    // The place a slot held, free again (its image destroyed first, and no batch in flight using it).
    void release(const Slot& s) {
        bytes_ -= s.bytes;
        if (s.block >= 0) blocks_[static_cast<size_t>(s.block)].space.give(s.at, s.bytes);
    }
    // What the images bound here take (bind), in all.
    uint64_t bytes() const { return bytes_; }
    // The blocks nothing is in, back to the system (their numbers stay: slots name blocks by them). No work on the GPU can
    // be using one: a place is given back only once none does.
    void let_go(const host::Gpu& gpu) {
        for (Block& b : blocks_)
            if (b.memory && b.space.empty()) vkFreeMemory(gpu.device, b.memory, nullptr), b.memory = VK_NULL_HANDLE;
    }

private:
    static bool own_memory(const host::Gpu& gpu, VkImage image, const VkMemoryRequirements& req, VkDeviceMemory& own, const std::function<void()>& give_back, bool or_not = false) {
        // (Where the GPU's own memory is full, the computer's: slower, but the game goes on.)
        VkResult r = host::image_memory(gpu, req, own);
        for (int tried = 0; tried < (or_not ? 3 : 60) && (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY); ++tried) {
            if (tried == 0) {
                qilin::rt::log("the graphics memory is full: %llu MB more is asked for again", static_cast<unsigned long long>(req.size >> 20));
                give_back();
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            r = host::image_memory(gpu, req, own);
        }
        if (or_not && (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY)) return false;
        host::check(r, "vkAllocateMemory");
        host::check(vkBindImageMemory(gpu.device, image, own, 0), "vkBindImageMemory");
        return true;
    }
    struct Block {
        VkDeviceMemory memory;
        uint32_t type;
        BlockSpace space;
    };
    uint64_t bytes_ = 0;
    std::vector<Block> blocks_;  // (kept: the game's textures come and go within them; let go only where memory is short)
};

}  // namespace rr7
