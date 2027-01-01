// What font.cpp asks of a font file and of a character before FreeType has either: pure, for ridgeracer7_font_test.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

namespace rr7 {

// Whether the tables a TrueType file can't be drawn without lie inside it. (One cut short in copying can still be opened,
// and only the characters past the cut are then missing.) Another table cut is no matter.
inline bool whole_font_file(std::span<const uint8_t> file) {
    const auto be = [&](size_t at, unsigned bytes) {
        uint64_t v = 0;
        for (unsigned i = 0; i < bytes; ++i) v = v << 8 | file[at + i];
        return v;
    };
    if (file.size() < 12) return false;
    const size_t tables = be(4, 2);
    if (tables == 0 || file.size() < 12 + 16 * tables) return false;
    for (size_t i = 0; i < tables; ++i) {
        const auto name = static_cast<uint32_t>(be(12 + 16 * i, 4));
        // glyf, loca, CFF, cmap, head, hhea, hmtx, maxp
        bool needed = false;
        for (const uint32_t one : {0x676c7966u, 0x6c6f6361u, 0x43464620u, 0x636d6170u, 0x68656164u, 0x68686561u, 0x686d7478u, 0x6d617870u}) needed |= name == one;
        if (needed && be(12 + 16 * i + 8, 4) + be(12 + 16 * i + 12, 4) > file.size()) return false;
    }
    return true;
}

// The console's fonts a text of any of its languages is looked for in, in font.cpp's order.
inline constexpr const char* kConsoleFonts[] = {"SCE-PS3-NR-R-JPN.TTF", "SCE-PS3-NR-R-EXT.TTF", "SCE-PS3-RD-R-LATIN2.TTF", "SCE-PS3-VR-R-LATIN2.TTF", "SCE-PS3-YG-R-KOR.TTF", "SCE-PS3-DH-R-CGB.TTF"};
inline std::filesystem::path console_font(const std::filesystem::path& flash, const char* name) { return flash / "data" / "font" / name; }

// Whether a character no font has is to be shown as a question mark: one that would be seen. Not the control characters,
// the joiners, marks of direction and variation, and the private ones, which were never drawn and mustn't be.
inline bool wants_stand_in(uint32_t code) {
    if (code < 0xa1 || code == 0xad) return false;
    if ((code >= 0x300 && code <= 0x36f) || (code >= 0x200b && code <= 0x200f) || (code >= 0x2028 && code <= 0x202e) || (code >= 0x2060 && code <= 0x206f)) return false;
    if ((code >= 0xe000 && code <= 0xf8ff) || (code >= 0xfe00 && code <= 0xfe0f) || code == 0xfeff || code >= 0xe0000) return false;
    return !(code >= 0x1f3fb && code <= 0x1f3ff);  // (an emoji's skin colour)
}

}  // namespace rr7
