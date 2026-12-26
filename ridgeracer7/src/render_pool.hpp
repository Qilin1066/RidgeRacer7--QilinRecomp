// Room in a block of memory: where a piece of a given size and alignment can go, and the piece given back. The renderer
// keeps textures' images in a few large blocks of the GPU's memory this way (image_pool.hpp: TexturePool), so a new texture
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
#include <utility>

namespace rr7 {

class BlockSpace {
public:
    explicit BlockSpace(uint64_t size) : size_(size), free_upper_bound_(size) {
        if (size) free_.emplace(0, size);
    }
    uint64_t size() const { return size_; }
    // Nothing taken: its memory can be let go.
    bool empty() const { return free_.size() == 1 && free_.begin()->second == size_; }
    uint64_t free_bytes() const {
        uint64_t n = 0;
        for (const auto& [at, bytes] : free_) n += bytes;
        return n;
    }
    // The offset of `bytes` (more than 0) at a multiple of `alignment` (a power of two), or none if no free piece holds it.
    std::optional<uint64_t> take(uint64_t bytes, uint64_t alignment) {
        if (!bytes || bytes > free_upper_bound_ || !alignment || (alignment & (alignment - 1))) return std::nullopt;
        uint64_t largest = 0;
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            const uint64_t from = it->first, available = it->second, end = from + available;
            const uint64_t at = (from + alignment - 1) & ~(alignment - 1);
            if (at < from || at > end || end - at < bytes) {
                if (available > largest) largest = available;
                continue;
            }
            const uint64_t after = at + bytes;
            if (at > from) {
                if (after < end) free_.emplace_hint(std::next(it), after, end - after);
                it->second = at - from;
            } else if (after < end) {
                const auto next = std::next(it);
                auto tail = free_.extract(it);
                tail.key() = after;
                tail.mapped() = end - after;
                free_.insert(next, std::move(tail));
            } else {
                free_.erase(it);
            }
            return at;
        }
        free_upper_bound_ = largest;
        return std::nullopt;
    }
    // A piece take gave, given back.
    void give(uint64_t at, uint64_t bytes) {
        if (!bytes || at > size_ || bytes > size_ - at) return;
        const uint64_t end = at + bytes;
        auto next = free_.lower_bound(at);
        if (next != free_.end() && next->first < end) return;
        if (next != free_.begin()) {
            auto before = std::prev(next);
            const uint64_t before_end = before->first + before->second;
            if (before_end > at) return;
            if (before_end == at) {  // (joins the free piece before it)
                before->second += bytes;
                if (next != free_.end() && end == next->first) {
                    before->second += next->second;
                    free_.erase(next);
                }
                if (before->second > free_upper_bound_) free_upper_bound_ = before->second;
                return;
            }
        }
        if (next != free_.end() && end == next->first) {  // (and the one after)
            const auto after = std::next(next);
            auto joined = free_.extract(next);
            joined.key() = at;
            joined.mapped() += bytes;
            if (joined.mapped() > free_upper_bound_) free_upper_bound_ = joined.mapped();
            free_.insert(after, std::move(joined));
            return;
        }
        free_.emplace(at, bytes);
        if (bytes > free_upper_bound_) free_upper_bound_ = bytes;
    }

private:
    uint64_t size_;
    // A failed full scan tightens this bound. Allocation can only shrink free pieces.
    uint64_t free_upper_bound_;
    std::map<uint64_t, uint64_t> free_;  // offset -> bytes
};

}  // namespace rr7
