// How much of the graphics card's memory the picture takes at a render resolution, and the largest that fits. Drivers don't
// refuse what is too much: they keep the rest in the computer's memory and fetch it as it is used, and the game crawls. So it
// is reckoned before. Apart from the renderer, so that a test can go through it (picture_rules_test).
#pragma once
#include <cstdint>
#include <span>

namespace rr7 {
// What takes graphics memory by the picture's size beside the game's own surfaces.
struct PictureExtras {
    bool fsr3 = false, frame_generation = false;
    uint8_t between = 0;  // with pictures drawn between the game's: how many are kept for the window (InterpolationCadence::pictures); 0 without
    bool operator==(const PictureExtras&) const = default;
};
struct GraphicsMemory {
    uint64_t may = UINT64_MAX, used = 0;  // what this program may have, and has, in bytes
    bool told = false;                    // by the driver (VK_EXT_memory_budget); else a guess from the card's size
};

// One of the graphics device's kinds of memory.
struct MemoryHeap {
    uint64_t size = 0, budget = 0, used = 0;  // (budget 0: not told)
    bool device_local = false;
};
// What a program may have of them for pictures: a card's own largest. A chip in the processor (`shared`) has no memory of its own:
// all of its kinds are the computer's, some systems call a small part of it the device's (a few hundred MB, as set in the BIOS), and pictures
// go into the rest as well (host::image_memory). By that part alone, a render resolution that works there was refused.
constexpr GraphicsMemory graphics_memory_of(std::span<const MemoryHeap> heaps, bool shared) {
    GraphicsMemory all{0, 0, true}, largest{0, 0, true};
    uint64_t size = 0;
    bool any = false;
    for (const MemoryHeap& h : heaps) {
        if (!h.size || (!shared && !h.device_local)) continue;
        // (Not told: three quarters of it, for this program and all else that is on the screen.)
        const uint64_t may = h.budget ? h.budget : h.size / 4 * 3;
        all.may += may, all.used += h.used, all.told = all.told && h.budget != 0;
        if (h.size > size) size = h.size, largest = {may, h.used, h.budget != 0};
        any = true;
    }
    return !any ? GraphicsMemory{} : shared ? all : largest;
}

// The surfaces' images, the frames kept for the window and FSR 3's, at `scale` times 1920 by 1080 each way, `wide` times wider.
constexpr uint64_t picture_bytes(uint32_t scale, float wide, const PictureExtras& extras) {
    const double pixels = 1920.0 * 1080.0 * scale * scale * static_cast<double>(wide);
    return static_cast<uint64_t>(pixels * (40.0 + (extras.fsr3 ? 60.0 : 0.0) + (extras.frame_generation ? 60.0 : 0.0) + (extras.between ? 24.0 + 4.0 * (extras.between - 3) : 0.0)));
}
// The most, up to `asked` and at least 1, that the memory holds. `held`: what the picture there is now has of it, given back for the
// new one. A part is left for what the game loads: more before it has drawn anything (`first`).
constexpr uint32_t scale_that_fits(uint32_t asked, float wide, const PictureExtras& extras, uint64_t held, const GraphicsMemory& memory, bool first) {
    const uint64_t others = memory.used > held ? memory.used - held : 0, spare = uint64_t{first ? 512u : 192u} << 20;
    uint32_t scale = asked ? asked : 1;
    while (scale > 1 && (memory.may < others + spare || picture_bytes(scale, wide, extras) > memory.may - others - spare)) --scale;
    return scale;
}
}  // namespace rr7
