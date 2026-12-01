// Room in a block of memory: where a piece of a given size and alignment can go, and the piece given back. The renderer
// keeps textures' images in a few large blocks of the GPU's memory this way (renderer.cpp: TexturePool), so a new texture
// is no allocation of the driver's (a third of a millisecond each, and as much again to free one: where new scenery came
// into view on Lakeshore Drive a frame made 17 and let 8 go).
//
// First fit over the free pieces, kept by offset; a piece given back joins its free neighbours. No Vulkan here: the
// render test checks it on its own.
#pragma once

#include <cstdint>
#include <iterator>
#include <map>
#include <optional>

namespace rr7 {

class BlockSpace {
public:
    explicit BlockSpace(uint64_t size) : size_(size) {
        if (size) free_.emplace(0, size);
    }
    uint64_t size() const { return size_; }
    uint64_t free_bytes() const {
        uint64_t n = 0;
        for (const auto& [at, bytes] : free_) n += bytes;
        return n;
    }
    // The offset of `bytes` (more than 0) at a multiple of `alignment` (a power of two), or none if no free piece holds it.
    std::optional<uint64_t> take(uint64_t bytes, uint64_t alignment) {
        if (!bytes || !alignment || (alignment & (alignment - 1))) return std::nullopt;
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            const uint64_t from = it->first, end = from + it->second;
            const uint64_t at = (from + alignment - 1) & ~(alignment - 1);
            if (at < from || at > end || end - at < bytes) continue;
            free_.erase(it);
            if (at > from) free_.emplace(from, at - from);              // (the gap before it)
            if (at + bytes < end) free_.emplace(at + bytes, end - at - bytes);  // (and what is left after it)
            return at;
        }
        return std::nullopt;
    }
    // A piece take gave, given back.
    void give(uint64_t at, uint64_t bytes) {
        auto next = free_.lower_bound(at);
        if (next != free_.begin()) {
            const auto before = std::prev(next);
            if (before->first + before->second == at) {  // (joins the free piece before it)
                at = before->first, bytes += before->second;
                free_.erase(before);
            }
        }
        if (next != free_.end() && at + bytes == next->first) {  // (and the one after)
            bytes += next->second;
            free_.erase(next);
        }
        free_.emplace(at, bytes);
    }

private:
    uint64_t size_;
    std::map<uint64_t, uint64_t> free_;  // offset -> bytes
};

}  // namespace rr7
