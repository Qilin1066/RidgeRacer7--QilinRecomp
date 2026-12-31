// Where a program keeps what its cameras are made with: the 16:9 (widescreen makes it wider) and the scene's depth limit
// (the draw distance), each once for the race's views and once for a view's defaults. Every build of the game has its own
// addresses, so they are found by the numbers that stand beside them in the program's table of constants, which the
// compiler lays out from the same source in each: Europe's disc, whose addresses nobody had written down, was held to 16:9.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace rr7 {

struct ProgramPart {
    uint32_t address = 0;
    std::span<const uint8_t> bytes;
};

struct CameraConstants {
    std::array<uint32_t, 2> aspects{}, distances{};  // the race's views', a view's defaults'
    bool known = false;
    std::vector<uint32_t> candidates;  // every place that holds 16:9 (for the log of a program whose cameras aren't found)
};

inline constexpr uint32_t kAspect16By9 = 0x3FE38E39u, kStockDistance = 0x461C4000u;  // 16/9 and 10,000, as floats

// Each of the two is taken only where its companions and the depth limit are within 128 bytes of a 16:9, and only one place
// is so (the USA's and Japan's programs hold 16:9 nine times).
inline CameraConstants find_camera_constants(std::span<const ProgramPart> parts) {
    // The race's: 32:9 (two players, one above the other) and 2.72. The defaults': the field of view (0.838, 48 degrees) and
    // the near plane (0.3).
    static constexpr std::array<uint32_t, 2> kRace{0x40638E39u, 0x402E38E4u}, kDefaults{0x3F567744u, 0x3E99999Au};
    CameraConstants found;
    std::array<unsigned, 2> times{};
    for (const ProgramPart& part : parts) {
        const auto word = [&](size_t at) {
            return uint32_t{part.bytes[at]} << 24 | uint32_t{part.bytes[at + 1]} << 16 | uint32_t{part.bytes[at + 2]} << 8 | part.bytes[at + 3];
        };
        const size_t end = part.bytes.size() & ~size_t{3};
        for (size_t at = 0; at < end; at += 4) {
            if (part.bytes[at] != kAspect16By9 >> 24 || word(at) != kAspect16By9) continue;
            found.candidates.push_back(part.address + static_cast<uint32_t>(at));
            const size_t from = at - std::min<size_t>(at, 128), to = std::min(end, at + 132);
            const auto nearest = [&](uint32_t wanted) {
                size_t best = end;
                for (size_t k = from; k < to; k += 4)
                    if (word(k) == wanted && (best == end || (k > at ? k - at : at - k) < (best > at ? best - at : at - best))) best = k;
                return best;
            };
            const size_t distance = nearest(kStockDistance);
            if (distance == end) continue;
            const auto all_there = [&](std::span<const uint32_t> beside) {
                return std::ranges::all_of(beside, [&](uint32_t w) { return nearest(w) != end; });
            };
            for (size_t which = 0; which < 2; ++which) {
                if (!(which ? all_there(kDefaults) : all_there(kRace))) continue;
                ++times[which];
                found.aspects[which] = part.address + static_cast<uint32_t>(at), found.distances[which] = part.address + static_cast<uint32_t>(distance);
            }
        }
    }
    found.known = times[0] == 1 && times[1] == 1 && found.aspects[0] != found.aspects[1];
    if (!found.known) found.aspects = found.distances = {};
    return found;
}

}  // namespace rr7
