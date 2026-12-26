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

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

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

// The arrays a draw's vertices are in, one after another: the bytes a vertex of each (multiples of 4, at most 16).
struct VertexStreams {
    uint8_t count = 0;
    std::array<uint8_t, 16> stride{};
    auto operator<=>(const VertexStreams&) const = default;
    uint32_t bytes() const {  // a vertex's, in all of them
        uint32_t n = 0;
        for (size_t i = 0; i < count; ++i) n += stride[i];
        return n;
    }
};

// Room for draws' vertices such that the vertex buffers bound for one serve the next. Meshes with the same arrays share a
// slab: in it each array has a stretch of its own, and a mesh the same vertex numbers (its cell) in every one of them. So
// where the arrays begin is the slab's, and only the first vertex's number is the mesh's, which a draw call takes by itself.
// An array of a cell is taken and let go by itself (a mesh's texture coordinates may be rewritten and its positions not).
// The slabs' own room comes from the caller (`room`: bytes -> Region or none; `give`: a Region and its bytes given back).
class VertexSlabs {
public:
    struct Region {
        int32_t block = -1;
        uint64_t at = 0;
    };
    // (Four vertices of 4 bytes or more: every array of every cell begins on 16 bytes, and no two share 16.)
    static constexpr uint32_t kUnit = 4;
    // A slab is as large as the others of its arrays together, within these: few of them, and at most about half of them unused.
    static constexpr uint64_t kLeastSlab = uint64_t{256} << 10, kMostSlab = uint64_t{8} << 20;

    // A cell for so many vertices in each of these arrays, none of them taken yet (use one, or it is never let go); -1 if there
    // is no room.
    template <typename Room>
    int32_t take(const VertexStreams& streams, uint32_t vertices, Room&& room) {
        const uint64_t unit_bytes = uint64_t{streams.bytes()} * kUnit, units = (uint64_t{vertices} + kUnit - 1) / kUnit;
        if (!unit_bytes || !units || units * unit_bytes > kMostSlab) return -1;
        std::vector<int32_t>& known = by_streams_[streams];
        uint64_t bytes = 0;
        for (size_t i = known.size(); i-- > 0;) {
            Slab& s = slabs_[static_cast<size_t>(known[i])];
            if (const auto at = s.space.take(units, 1)) return cell(known[i], *at, units);
            bytes += s.space.size() * unit_bytes;
        }
        for (uint64_t want = std::clamp(bytes, kLeastSlab, kMostSlab);; want /= 2) {
            const uint64_t slab_units = std::max(units, want / unit_bytes);
            if (const std::optional<Region> region = room(slab_units * unit_bytes)) {
                const int32_t number = slot(slabs_, free_slabs_);
                Slab& s = slabs_[static_cast<size_t>(number)];
                s.streams = streams, s.region = *region, s.space = BlockSpace(slab_units);
                uint64_t at = region->at;
                for (size_t i = 0; i < streams.count; ++i) s.base[i] = at, at += slab_units * kUnit * streams.stride[i];
                known.push_back(number);
                return cell(number, *s.space.take(units, 1), units);
            }
            if (slab_units == units) return -1;
        }
    }
    void use(int32_t c, uint32_t stream) { at(c).used |= 1u << stream; }
    bool used(int32_t c, uint32_t stream) const { return (at(c).used >> stream & 1) != 0; }
    const VertexStreams& streams(int32_t c) const { return slab(c).streams; }
    int32_t block(int32_t c) const { return slab(c).region.block; }
    uint64_t base(int32_t c, uint32_t stream) const { return slab(c).base[stream]; }  // where the array begins in the block
    uint32_t first(int32_t c) const { return at(c).first; }                             // the cell's first vertex in it
    // An array of a cell let go; the cell with the last of them, and the slab with its last cell.
    template <typename Give>
    void let_go(int32_t c, uint32_t stream, Give&& give) {
        Cell& cell = at(c);
        cell.used &= ~(1u << stream);
        if (cell.used) return;
        const int32_t number = cell.slab;
        Slab& s = slabs_[static_cast<size_t>(number)];
        s.space.give(cell.first / kUnit, cell.units);
        free_cells_.push_back(c);
        if (!s.space.empty()) return;
        std::erase(by_streams_[s.streams], number);
        give(s.region, s.space.size() * kUnit * s.streams.bytes());
        free_slabs_.push_back(number);
    }

private:
    struct Slab {
        VertexStreams streams;
        Region region;
        std::array<uint64_t, 16> base{};
        BlockSpace space{0};  // in units
    };
    struct Cell {
        int32_t slab = -1;
        uint32_t first = 0, units = 0;
        uint32_t used = 0;  // the arrays taken, a bit each
    };
    template <typename T>
    static int32_t slot(std::vector<T>& all, std::vector<int32_t>& unused) {
        if (unused.empty()) return all.emplace_back(), static_cast<int32_t>(all.size() - 1);
        const int32_t n = unused.back();
        unused.pop_back();
        return n;
    }
    int32_t cell(int32_t slab, uint64_t at_unit, uint64_t units) {
        const int32_t c = slot(cells_, free_cells_);
        cells_[static_cast<size_t>(c)] = {slab, static_cast<uint32_t>(at_unit * kUnit), static_cast<uint32_t>(units), 0};
        return c;
    }
    Cell& at(int32_t c) { return cells_[static_cast<size_t>(c)]; }
    const Cell& at(int32_t c) const { return cells_[static_cast<size_t>(c)]; }
    const Slab& slab(int32_t c) const { return slabs_[static_cast<size_t>(at(c).slab)]; }
    std::vector<Slab> slabs_;
    std::vector<Cell> cells_;
    std::vector<int32_t> free_slabs_, free_cells_;
    std::map<VertexStreams, std::vector<int32_t>> by_streams_;
};

}  // namespace rr7
