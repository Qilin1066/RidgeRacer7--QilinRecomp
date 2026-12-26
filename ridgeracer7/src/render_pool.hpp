// Room in a block of memory: where a piece of a given size and alignment can go, and the piece given back. The renderer
// keeps textures' images in a few large blocks of the GPU's memory this way (image_pool.hpp: TexturePool), so a new texture
// is no allocation of the driver's (a third of a millisecond each, and as much again to free one: where new scenery came
// into view on Lakeshore Drive a frame made 17 and let 8 go).
//
// The free pieces are kept by offset, where a piece given back finds the neighbours it joins, and by size: a piece goes in
// the smallest that holds it, found at once. (Gone through by offset for the first that fits, the kept vertices' blocks,
// thousands of small pieces after a race, cost the next race's first frame 70 to 250 ms.) No Vulkan here: the render test
// checks it on its own.
#pragma once

#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace rr7 {

class BlockSpace {
public:
    explicit BlockSpace(uint64_t size) : size_(size) {
        if (size) add(0, size);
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
        if (!bytes || !alignment || (alignment & (alignment - 1))) return std::nullopt;
        // (The first is the one, unless its offset leaves too little past the alignment.)
        for (auto it = by_size_.lower_bound({bytes, 0}); it != by_size_.end(); ++it) {
            const uint64_t from = it->second, end = from + it->first;
            const uint64_t at = (from + alignment - 1) & ~(alignment - 1);
            if (at < from || at > end || end - at < bytes) continue;
            const uint64_t after = at + bytes;
            const auto piece = free_.find(from);
            if (at > from) {
                resize(piece, from, at - from);
                if (after < end) add(after, end - after);
            } else if (after < end) {
                resize(piece, after, end - after);
            } else {
                remove(piece);
            }
            return at;
        }
        return std::nullopt;
    }
    // A piece take gave, given back.
    void give(uint64_t at, uint64_t bytes) {
        if (!bytes || at > size_ || bytes > size_ - at) return;
        const uint64_t end = at + bytes;
        const auto next = free_.lower_bound(at);
        if (next != free_.end() && next->first < end) return;
        const bool joins_next = next != free_.end() && next->first == end;
        if (next != free_.begin()) {
            const auto before = std::prev(next);
            const uint64_t before_end = before->first + before->second;
            if (before_end > at) return;
            if (before_end == at) {  // (joins the free piece before it, and the one after)
                const uint64_t joined = before->second + bytes + (joins_next ? next->second : 0);
                if (joins_next) remove(next);
                resize(before, before->first, joined);
                return;
            }
        }
        if (joins_next) resize(next, at, bytes + next->second);
        else add(at, bytes);
    }

private:
    using Pieces = std::map<uint64_t, uint64_t>;  // offset -> bytes
    void add(uint64_t at, uint64_t bytes) { free_.emplace(at, bytes), by_size_.emplace(bytes, at); }
    void remove(Pieces::iterator piece) { by_size_.erase({piece->second, piece->first}), free_.erase(piece); }
    // A free piece's new offset (still between its neighbours') and size, in the nodes it has.
    void resize(Pieces::iterator piece, uint64_t at, uint64_t bytes) {
        auto sized = by_size_.extract({piece->second, piece->first});
        sized.value() = {bytes, at};
        by_size_.insert(std::move(sized));
        piece->second = bytes;
        if (piece->first == at) return;
        const auto after = std::next(piece);
        auto placed = free_.extract(piece);
        placed.key() = at;
        free_.insert(after, std::move(placed));
    }
    uint64_t size_;
    Pieces free_;
    std::set<std::pair<uint64_t, uint64_t>> by_size_;  // (bytes, offset) of the same pieces
};

}  // namespace rr7
