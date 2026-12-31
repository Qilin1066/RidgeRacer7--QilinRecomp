#include "textures.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "texture_simd.hpp"

namespace rr7 {

namespace {

std::string what(const char* format, uint32_t value) {
    char text[160];
    std::snprintf(text, sizeof text, format, value);
    return text;
}

// The formats taken (the format word's bits 8 to 12), with their bytes per texel, or per 4 by 4 block when compressed.
// B8 (1) is NV40's L8: its byte is in source channel B, the only one Mesa's nouveau driver reads (its nv30_format.c), so a
// remap that takes another channel of it is refused.
enum : uint32_t { kB8 = 1, kA1R5G5B5 = 2, kA4R4G4B4 = 3, kR5G6B5 = 4, kA8R8G8B8 = 5, kDxt1 = 6, kDxt23 = 7, kDxt45 = 8, kX32Float = kTextureX32Float,
                kG8B8 = 11, kR6G5B5 = 15, kR5G5B5A1 = 23, kD1R5G5B5 = 29, kD8R8G8B8 = 30 };
constexpr uint32_t kMaxTextureSide = 4096;
bool compressed(uint32_t f) { return f == kDxt1 || f == kDxt23 || f == kDxt45; }
uint32_t unit_bytes(uint32_t f) {
    switch (f) {
    case kB8: return 1;
    case kA1R5G5B5: case kA4R4G4B4: case kR5G6B5: case kG8B8: case kR6G5B5: case kR5G5B5A1: case kD1R5G5B5: return 2;
    case kA8R8G8B8: case kX32Float: case kD8R8G8B8: return 4;
    case kDxt1: return 8;
    case kDxt23: case kDxt45: return 16;
    default: return 0;
    }
}

constexpr uint32_t expand(uint32_t v, unsigned bits) {  // the low n bits to 8 by repeating the high ones (*a stated choice*)
    v &= (1u << bits) - 1;
    uint32_t out = v << (8 - bits);
    for (unsigned have = bits; have < 8; have += bits) out |= v << (8 - bits) >> have;
    return out;
}

using simd::Bytes;
using Pick = std::array<uint8_t, 4>;  // each channel out (R, G, B, A) as an index into {A, R, G, B, 0, 255} (TextureLayout)

// A pick as a shuffle of four texels at once: the byte each byte out is, `at(texel, channel)`'s in sixteen (or none: zero),
// and the bytes that are 255 whatever the texel.
template <class At>
simd::Table picked(const Pick& pick, At at) {
    simd::Table from{};
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned channel = pick[i % 4];
        from[i] = channel < 4 ? at(i / 4, channel) : uint8_t{0x80};
    }
    return from;
}
simd::Table ones(const Pick& pick) {
    simd::Table fill{};
    for (unsigned i = 0; i < 16; ++i) fill[i] = pick[i % 4] == 5 ? 255 : 0;
    return fill;
}
uint32_t pick_one(const simd::Table& pick, const uint8_t (&argb)[4]) {
    const uint8_t choices[6] = {argb[0], argb[1], argb[2], argb[3], 0, 255};
    uint32_t pixel = 0;
    for (unsigned c = 0; c < 4; ++c) pixel |= uint32_t{choices[pick[c]]} << (8 * c);
    return pixel;
}

// ---- Uncompressed texels ----
// Each kind of texel turns eight that follow one another in guest memory into two vectors of four pixels, or one into a
// pixel; the two loops below walk a level's texels, in rows or in the swizzled layout. What a kind needs of the remap is
// made once a level.

// 32-bit texels: a shuffle of their bytes. A8R8G8B8 is A, R, G, B in memory; X32_FLOAT is a big-endian word, turned round
// (its remap is the image view's).
struct Texels32 {
    static constexpr uint32_t kBytes = 4;
    explicit Texels32(const Pick& p)
        : pick{p[0], p[1], p[2], p[3]}, from(simd::load(picked(p, [](unsigned t, unsigned c) { return static_cast<uint8_t>(4 * t + c); }))), fill(simd::load(ones(p))) {}
    void eight(const uint8_t* p, Bytes& first, Bytes& second) const {
        first = simd::either(simd::shuffle(simd::load(p), from), fill);
        second = simd::either(simd::shuffle(simd::load(p + 16), from), fill);
    }
    uint32_t one(const uint8_t* p) const { return pick_one(pick, {p[0], p[1], p[2], p[3]}); }
    simd::Table pick;  // (its first four: sixteen bytes, so that the shuffles after it need no padding)
    Bytes from, fill;
};

// 16-bit texels, big-endian. A field of 5 bits at the top of its lane times 264 is, in the product's upper half, the field
// widened to 8 bits as expand does (8.25 times it, rounded down); one of 6 bits below 5 others times 8320 likewise.
template <uint32_t Format>
struct Texels16 {
    static constexpr uint32_t kBytes = 2;
    explicit Texels16(const Pick& p)
        : pick{p[0], p[1], p[2], p[3]}, from(simd::load(picked(p, [](unsigned t, unsigned c) { return static_cast<uint8_t>(4 * t + c); }))), fill(simd::load(ones(p))) {}
    void eight(const uint8_t* p, Bytes& first, Bytes& second) const {
        const Bytes stored = simd::load(p);
        Bytes low, high;  // four texels each, as A, R, G, B bytes
        if constexpr (Format == kA4R4G4B4) {
            const Bytes mask = simd::all16(0x0f0f);
            const Bytes a_g = simd::both(simd::shift_right16<4>(stored), mask), r_b = simd::both(stored, mask);
            const auto twice = [](Bytes nibbles) { return simd::either(nibbles, simd::shift_left16<4>(nibbles)); };
            low = twice(simd::zip_low8(a_g, r_b)), high = twice(simd::zip_high8(a_g, r_b));
        } else {
            const Bytes texels = simd::either(simd::shift_left16<8>(stored), simd::shift_right16<8>(stored));
            const Bytes top5 = simd::all16(0xf800), widen5 = simd::all16(264);
            const Bytes blue = simd::mul_high16(simd::shift_left16<11>(texels), widen5);
            Bytes alpha, red, green;
            if constexpr (Format == kR5G6B5) {
                alpha = simd::all16(255);
                red = simd::mul_high16(simd::both(texels, top5), widen5);
                green = simd::mul_high16(simd::both(texels, simd::all16(0x07e0)), simd::all16(8320));
            } else {
                alpha = simd::shift_right16<8>(simd::shift_right_signed16<15>(texels));
                red = simd::mul_high16(simd::both(simd::shift_left16<1>(texels), top5), widen5);
                green = simd::mul_high16(simd::both(simd::shift_left16<6>(texels), top5), widen5);
            }
            const Bytes a_r = simd::either(alpha, simd::shift_left16<8>(red)), g_b = simd::either(green, simd::shift_left16<8>(blue));
            low = simd::zip_low16(a_r, g_b), high = simd::zip_high16(a_r, g_b);
        }
        first = simd::either(simd::shuffle(low, from), fill);
        second = simd::either(simd::shuffle(high, from), fill);
    }
    uint32_t one(const uint8_t* p) const {
        const uint32_t h = (uint32_t{p[0]} << 8) | p[1];
        uint32_t a, r, g, b;
        if constexpr (Format == kA4R4G4B4) a = expand(h >> 12, 4), r = expand(h >> 8, 4), g = expand(h >> 4, 4), b = expand(h, 4);
        else if constexpr (Format == kA1R5G5B5) a = (h >> 15) * 255, r = expand(h >> 10, 5), g = expand(h >> 5, 5), b = expand(h, 5);
        else a = 255, r = expand(h >> 11, 5), g = expand(h >> 5, 6), b = expand(h, 5);
        return pick_one(pick, {static_cast<uint8_t>(a), static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b)});
    }
    simd::Table pick;  // (its first four: sixteen bytes, so that the shuffles after it need no padding)
    Bytes from, fill;
};

// The 16-bit kinds no texture seen here has, one at a time: G8B8 (its G is input A too, its B input R), R6G5B5 (no alpha)
// and R5G5B5A1 (alpha the lowest bit).
template <uint32_t Format>
struct TexelsRare16 {
    static constexpr uint32_t kBytes = 2;
    explicit TexelsRare16(const Pick& p) : pick{p[0], p[1], p[2], p[3]} {}
    void eight(const uint8_t* p, Bytes& first, Bytes& second) const {
        uint32_t pixels[8];
        for (unsigned i = 0; i < 8; ++i) pixels[i] = one(p + 2 * i);
        uint8_t bytes[sizeof pixels];
        std::memcpy(bytes, pixels, sizeof pixels);
        first = simd::load(bytes), second = simd::load(bytes + 16);
    }
    uint32_t one(const uint8_t* p) const {
        const uint32_t h = (uint32_t{p[0]} << 8) | p[1];
        uint32_t a, r, g, b;
        if constexpr (Format == kG8B8) a = g = p[0], r = b = p[1];
        else if constexpr (Format == kR6G5B5) a = 255, r = expand(h >> 10, 6), g = expand(h >> 5, 5), b = expand(h, 5);
        else a = (h & 1) * 255, r = expand(h >> 11, 5), g = expand(h >> 6, 5), b = expand(h >> 1, 5);
        return pick_one(pick, {static_cast<uint8_t>(a), static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b)});
    }
    simd::Table pick;
};
// D1R5G5B5 and D8R8G8B8: A1R5G5B5 and A8R8G8B8 whose alpha is one.
Pick no_alpha(Pick pick) {
    for (auto& p : pick)
        if (p == 0) p = 5;
    return pick;
}

// B8: its byte is input B; a remap that reads another was refused (texture_layout_validated).
struct Texels8 {
    static constexpr uint32_t kBytes = 1;
    explicit Texels8(const Pick& p)
        : pick{p[0], p[1], p[2], p[3]}, from_first(simd::load(picked(p, [](unsigned t, unsigned c) { return static_cast<uint8_t>(c == 3 ? t : 0x80); }))),
          from_second(simd::load(picked(p, [](unsigned t, unsigned c) { return static_cast<uint8_t>(c == 3 ? 4 + t : 0x80); }))),
          fill(simd::load(ones(p))) {}
    void eight(const uint8_t* p, Bytes& first, Bytes& second) const {
        const Bytes texels = simd::load_low(p);
        first = simd::either(simd::shuffle(texels, from_first), fill);
        second = simd::either(simd::shuffle(texels, from_second), fill);
    }
    uint32_t one(const uint8_t* p) const { return pick_one(pick, {0, 0, 0, *p}); }
    simd::Table pick;  // (its first four: sixteen bytes, so that the shuffles after it need no padding)
    Bytes from_first, from_second, fill;
};

// The swizzled layout's offset of texel (x, y), in texels, for sides of 2^lw by 2^lh: the bits of x and y interleaved, x's
// first, the longer side's last bits on their own.
uint32_t swizzled(uint32_t x, uint32_t y, uint32_t lw, uint32_t lh) {
    uint32_t offset = 0, bit = 0;
    for (uint32_t i = 0; i < std::max(lw, lh); ++i) {
        if (i < lw) offset |= ((x >> i) & 1) << bit++;
        if (i < lh) offset |= ((y >> i) & 1) << bit++;
    }
    return offset;
}
// The places along one side of a swizzled level, `step` texels apart, in bytes: the next is ((at - mask) & mask), a count in
// the bits of the offset that are that side's.
struct SwizzleSteps {
    SwizzleSteps(uint32_t w, uint32_t h, uint32_t step_x, uint32_t step_y, uint32_t bytes) {
        const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
        x = size_t{swizzled(w - step_x, 0, lw, lh)} * bytes, y = size_t{swizzled(0, h - step_y, lw, lh)} * bytes;
    }
    static size_t next(size_t at, size_t mask) { return (at - mask) & mask; }
    size_t x, y;
};

// Texels in rows `pitch` bytes apart. (The kind by value here and below: its shuffles stay in registers, where a store of
// pixels, bytes that may be anything's, would have them read again each time.)
template <class Kind>
void decode_rows(const Kind kind, const uint8_t* level, uint8_t* rgba, size_t w, size_t h, size_t pitch) {
    if (pitch == w * Kind::kBytes) w *= h, h = 1;  // (rows that follow one another are one run)
    for (size_t y = 0; y < h; ++y, level += pitch, rgba += w * 4) {
        Bytes first, second;
        const auto eight = [&](size_t at) {
            kind.eight(level + at * Kind::kBytes, first, second);
            simd::store(rgba + at * 4, first);
            simd::store(rgba + at * 4 + 16, second);
        };
        size_t x = 0;
        for (; x + 8 <= w; x += 8) eight(x);
        if (x < w && w >= 8) eight(w - 8);  // (the last ones, with some done already)
        else
            for (; x < w; ++x) {
                const uint32_t pixel = kind.one(level + x * Kind::kBytes);
                std::memcpy(rgba + x * 4, &pixel, 4);
            }
    }
}

// Texels in the swizzled layout, tightly packed: any eight from a multiple of eight are a tile of 4 by 2 (its left half's
// two rows, then its right half's).
template <class Kind>
void decode_swizzle(const Kind kind, const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h) {
    if (w == 1 || h == 1) return decode_rows(kind, level, rgba, size_t{w} * h, 1, size_t{w} * h * Kind::kBytes);
    const size_t pitch = size_t{w} * 4;
    size_t row = 0;
    if (w >= 4) {
        const SwizzleSteps steps(w, h, 4, 2, Kind::kBytes);
        for (uint32_t y = 0; y < h; y += 2, row = SwizzleSteps::next(row, steps.y)) {
            uint8_t* const top = rgba + y * pitch;
            uint8_t* const bottom = top + pitch;
            size_t column = 0;
            for (size_t x = 0; x < pitch; x += 16, column = SwizzleSteps::next(column, steps.x)) {
                Bytes left, right;
                kind.eight(level + row + column, left, right);
                simd::store(top + x, simd::zip_low64(left, right));
                simd::store(bottom + x, simd::zip_high64(left, right));
            }
        }
        return;
    }
    const SwizzleSteps steps(w, h, 1, 1, Kind::kBytes);
    for (uint32_t y = 0; y < h; ++y, row = SwizzleSteps::next(row, steps.y)) {
        size_t column = 0;
        for (size_t x = 0; x < pitch; x += 4, column = SwizzleSteps::next(column, steps.x)) {
            const uint32_t pixel = kind.one(level + row + column);
            std::memcpy(rgba + y * pitch + x, &pixel, 4);
        }
    }
}

template <class Kind>
void decode_level(const Kind& kind, const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch, bool linear) {
    if (linear) decode_rows(kind, level, rgba, w, h, pitch);
    else decode_swizzle(kind, level, rgba, w, h);
}

// ---- DXT ----
// The four colours a row of a block takes, by the row's eight index bits.
constexpr auto kDxtRowShuffle = [] {
    std::array<simd::Table, 256> rows{};
    for (unsigned indices = 0; indices < rows.size(); ++indices)
        for (unsigned byte = 0; byte < 16; ++byte)
            rows[indices][byte] = static_cast<uint8_t>(4 * ((indices >> (2 * (byte / 4))) & 3) + byte % 4);
    return rows;
}();

// Blocks of 4 by 4 texels of DXT1, 3 or 5 (as on a PC: little-endian; *the RSX's byte order for them is a stated reading, to
// be confirmed by the picture*), each to four rows of pixels. Interpolated values round down (*a stated choice*). The remap
// is applied to a block's four colours, not to its sixteen texels.
template <uint32_t Format>
struct Blocks {
    static constexpr uint32_t kBytes = Format == kDxt1 ? 8 : 16;
    static constexpr bool kOwnAlpha = Format != kDxt1;  // (the block's alpha apart from its colours)
    explicit Blocks(const Pick& pick)
        : colour_from(simd::load(picked(pick, [](unsigned t, unsigned c) { return static_cast<uint8_t>(c == 0 && kOwnAlpha ? 0x80 : 4 * t + c); }))),
          fill(simd::load(ones(pick))) {
        for (unsigned y = 0; y < 4; ++y)
            alpha_from[y] = simd::load(picked(pick, [&](unsigned t, unsigned c) { return static_cast<uint8_t>(c == 0 ? 4 * y + t : 0x80); }));
    }

    // The endpoints widened as expand widens them (Texels16), then the two colours between: (2a + b) / 3 by the product
    // with 21846 (a third of 65536, rounded up), exact for every sum of three bytes.
    Bytes colours(const uint8_t* p) const {
        static constexpr simd::Table spread{0, 1, 0, 1, 0, 1, 0, 1, 2, 3, 2, 3, 2, 3, 2, 3};
        static constexpr simd::Words16 blue_up{0, 1, 1, 2048, 0, 1, 1, 2048}, fields{0, 0xf800, 0x07e0, 0xf800, 0, 0xf800, 0x07e0, 0xf800};
        static constexpr simd::Words16 widen{0, 264, 8320, 264, 0, 264, 8320, 264}, opaque{255, 0, 0, 0, 255, 0, 0, 0};
        const Bytes stored = simd::shuffle(simd::load_low(p), simd::load(spread));
        const Bytes ends = simd::either(simd::mul_high16(simd::both(simd::mul_low16(stored, simd::load(blue_up)), simd::load(fields)), simd::load(widen)),
                                        simd::load(opaque));
        const Bytes sum = simd::add16(ends, simd::swap_halves(ends));
        const bool four = kOwnAlpha || (p[0] | (uint32_t{p[1]} << 8)) > (p[2] | (uint32_t{p[3]} << 8));  // (DXT3 and 5 always)
        Bytes between;
        if (four) {
            between = simd::mul_high16(simd::add16(sum, ends), simd::all16(21846));
        } else {  // their mean, and transparent black
            static constexpr simd::Words16 third{0xffff, 0xffff, 0xffff, 0xffff, 0, 0, 0, 0};
            between = simd::both(simd::shift_right16<1>(sum), simd::load(third));
        }
        return simd::either(simd::shuffle(simd::pack16(ends, between), colour_from), fill);
    }

    // A block's sixteen alphas, in the texels' order.
    static Bytes alphas(const uint8_t* p) {
        const Bytes stored = simd::load_low(p);
        if constexpr (Format == kDxt23) {
            const Bytes mask = simd::all16(0x0f0f);
            const Bytes nibbles = simd::zip_low8(simd::both(stored, mask), simd::both(simd::shift_right16<4>(stored), mask));
            return simd::either(nibbles, simd::shift_left16<4>(nibbles));
        } else {
            // The eight alphas: weighted sums of the two given, over 7 or 5 by a product rounded down (exact for these sums).
            static constexpr simd::Words16 first7{7, 0, 6, 5, 4, 3, 2, 1}, second7{0, 7, 1, 2, 3, 4, 5, 6};
            static constexpr simd::Words16 first5{5, 0, 4, 3, 2, 1, 0, 0}, second5{0, 5, 1, 2, 3, 4, 0, 0}, last{0, 0, 0, 0, 0, 0, 0, 255};
            const bool eight = p[0] > p[1];
            const Bytes a0 = simd::all16(p[0]), a1 = simd::all16(p[1]);
            const Bytes sums = simd::add16(simd::mul_low16(a0, simd::load(eight ? first7 : first5)), simd::mul_low16(a1, simd::load(eight ? second7 : second5)));
            Bytes table = simd::mul_high16(sums, simd::all16(eight ? 9363 : 13108));
            if (!eight) table = simd::either(table, simd::load(last));
            // The 3-bit indices: each lane the two bytes its index is in, moved up to the lane's top, then down.
            static constexpr simd::Table lanes_first{2, 3, 2, 3, 2, 3, 3, 4, 3, 4, 3, 4, 4, 5, 4, 5}, lanes_second{5, 6, 5, 6, 5, 6, 6, 7, 6, 7, 6, 7, 7, 8, 7, 8};
            static constexpr simd::Words16 to_top{1 << 13, 1 << 10, 1 << 7, 1 << 12, 1 << 9, 1 << 6, 1 << 11, 1 << 8};
            const auto indices = [&](const simd::Table& lanes) {
                return simd::shift_right16<13>(simd::mul_low16(simd::shuffle(stored, simd::load(lanes)), simd::load(to_top)));
            };
            return simd::shuffle(simd::pack16(table, table), simd::pack16(indices(lanes_first), indices(lanes_second)));
        }
    }

    // One block to rows `pitch` bytes apart.
    void block(const uint8_t* p, uint8_t* rgba, size_t pitch) const {
        const uint8_t* const colour = p + (kBytes - 8);
        const Bytes palette = colours(colour);
        if constexpr (kOwnAlpha) {
            const Bytes alpha = alphas(p);
            for (unsigned y = 0; y < 4; ++y)
                simd::store(rgba + y * pitch, simd::either(simd::shuffle(palette, simd::load(kDxtRowShuffle[colour[4 + y]])), simd::shuffle(alpha, alpha_from[y])));
        } else {
            for (unsigned y = 0; y < 4; ++y) simd::store(rgba + y * pitch, simd::shuffle(palette, simd::load(kDxtRowShuffle[colour[4 + y]])));
        }
    }
    Bytes colour_from, fill;
    Bytes alpha_from[4];
};

}  // namespace

std::expected<size_t, std::string> texture_extent(const TextureUnit& t) {
    const uint32_t f = (t.format >> 8) & 0x1f;
    const bool linear = (t.format >> 13) & 1;
    if ((t.format & 3) != 1 && (t.format & 3) != 2) return std::unexpected(what("a texture in location %u", t.format & 3));
    if (((t.format >> 4) & 0xf) != 2) return std::unexpected(what("a texture of %u dimensions", (t.format >> 4) & 0xf));
    if ((t.format >> 14) & 1) return std::unexpected(std::string("unnormalised texture coordinates"));
    const uint32_t unit = unit_bytes(f);
    if (!unit) return std::unexpected(what("texture format %u", f));
    const bool blocks = compressed(f);
    const bool cube = (t.format & 4) != 0;
    if (cube && (t.rect >> 16) != (t.rect & 0xffff)) return std::unexpected(std::string("a cube map that isn't square"));
    const uint32_t width = t.rect >> 16, height = t.rect & 0xffff, levels = (t.format >> 16) & 0xffff, depth = t.control3 >> 20, pitch = t.control3 & 0xfffff;
    if (!width || !height || !levels) return std::unexpected(what("a texture with no texels (%08x)", t.rect));
    if (width > kMaxTextureSide || height > kMaxTextureSide) return std::unexpected(what("a texture exceeding the RSX dimensions (%08x)", t.rect));
    if (levels > kMostTextureLevels) return std::unexpected(what("a texture of %u levels", levels));
    if (levels > static_cast<uint32_t>(std::bit_width(std::max(width, height))))
        return std::unexpected(what("a texture with %u mip levels past its terminal level", levels));
    if (depth != 1) return std::unexpected(what("a texture of depth %u", depth));
    if (linear && !blocks && levels > 1) return std::unexpected(std::string("a linear texture with mipmaps"));
    if (!linear && !blocks && !(std::has_single_bit(width) && std::has_single_bit(height))) return std::unexpected(std::string("a swizzled texture whose sides aren't powers of two"));
    size_t face_bytes = 0;
    if (blocks) {
        const uint32_t top_row = (width + 3) / 4 * unit;
        const uint32_t top_stride = linear && pitch ? pitch : top_row;
        if (top_stride < top_row) return std::unexpected(what("a compressed texture's pitch %u", pitch));
        face_bytes = size_t{top_stride} * ((height + 3) / 4);
        for (uint32_t l = 1; l < levels; ++l) {
            const uint32_t w = std::max(1u, width >> l), h = std::max(1u, height >> l);
            face_bytes += size_t{(w + 3) / 4} * ((h + 3) / 4) * unit;
        }
    } else if (linear) {
        if (pitch < width * unit) return std::unexpected(what("a linear texture's pitch %u", pitch));
        face_bytes = size_t{pitch} * height;
    } else {
        const uint32_t top_texels = width * height;
        uint32_t texels = top_texels;
        if (levels > 1) {
            // Area quarters until the shorter side reaches one, then halves along the remaining side.
            const uint32_t last_quartered_level = std::min(levels - 1, static_cast<uint32_t>(std::countr_zero(std::min(width, height))));
            const uint32_t last_quartered_area = top_texels >> (2 * last_quartered_level);
            const uint32_t half_levels = levels - 1 - last_quartered_level;
            texels = (4 * top_texels - last_quartered_area) / 3
                     + last_quartered_area - (last_quartered_area >> half_levels);
        }
        face_bytes = size_t{texels} * unit;
    }
    // All cube faces have the same layout. Align the start of each face and end at the last face's actual bytes.
    const size_t at = cube ? 5 * ((face_bytes + 127) & ~size_t{127}) + face_bytes : face_bytes;
    if (at > (uint64_t{1} << 32) - t.address) return std::unexpected(std::string("a texture extending beyond guest memory"));
    return at;
}

static bool texture_may_be_surface(const TextureUnit& t) {
    const uint32_t f = (t.format >> 8) & 0x1f, levels = (t.format >> 16) & 0xffff;
    const bool linear = (t.format >> 13) & 1;
    // The remap as stored: each output (A, R, G, B) its own input.
    return f == kA8R8G8B8 && linear && levels == 1 && t.remap == 0xaae4u;
}

uint32_t texture_surface_faces_validated(const TextureUnit& t, size_t* face_bytes) {
    if (!texture_may_be_surface(t)) return 0;
    const uint32_t height = t.rect & 0xffff, pitch = t.control3 & 0xfffff;
    // (Each face begins on 128 bytes, as texture_extent lays them out.)
    if (face_bytes) *face_bytes = (size_t{pitch} * height + 127) & ~size_t{127};
    return (t.format & 4) != 0 ? 6 : 1;
}

uint32_t texture_surface_faces(const TextureUnit& t, size_t* face_bytes) {
    if (!texture_may_be_surface(t) || !texture_extent(t)) return 0;
    return texture_surface_faces_validated(t, face_bytes);
}

bool texture_is_plain_argb(const TextureUnit& t) { return (t.format & 4) == 0 && texture_surface_faces(t) == 1; }

std::expected<TextureLayout, std::string> texture_layout(const TextureUnit& t) {
    const auto extent = texture_extent(t);
    if (!extent) return std::unexpected(extent.error());
    return texture_layout_validated(t, *extent);
}

std::expected<TextureLayout, std::string> texture_layout_validated(const TextureUnit& t, size_t guest_bytes, uint32_t native) {
    TextureLayout out;
    out.format = (t.format >> 8) & 0x1f;
    out.float32 = out.format == kX32Float;
    if (out.float32) out.form = TexelForm::float32;
    else if (out.format == kB8 && (native & kNativeR8)) out.form = TexelForm::r8;
    else if (out.format == kDxt1 && (native & kNativeBc1)) out.form = TexelForm::bc1;
    else if (out.format == kDxt23 && (native & kNativeBc2)) out.form = TexelForm::bc2;
    else if (out.format == kDxt45 && (native & kNativeBc3)) out.form = TexelForm::bc3;
    out.linear = (t.format >> 13) & 1;
    // (Linear only: a swizzled texture's texels still need moving, which the decode does as it turns them.)
    if (out.format == kA8R8G8B8 && out.linear && (native & kNativeArgb)) out.form = TexelForm::argb8;
    // (Checked by texture_extent.)
    out.width = t.rect >> 16, out.height = t.rect & 0xffff, out.levels = (t.format >> 16) & 0xffff, out.pitch = t.control3 & 0xfffff;
    out.faces = (t.format & 4) ? 6 : 1;
    out.address = t.address, out.guest_bytes = guest_bytes;
    // The remap: each output (A, R, G, B) zero, one, or one of the inputs (A, R, G, B).
    uint32_t source[4], kind[4];
    for (unsigned c = 0; c < 4; ++c) source[c] = (t.remap >> (2 * c)) & 3, kind[c] = (t.remap >> (8 + 2 * c)) & 3;
    for (unsigned c = 0; c < 4; ++c)
        if (kind[c] == 3) return std::unexpected(what("texture remap %08x", t.remap));
    if (t.remap >> 17) return std::unexpected(what("texture remap %08x", t.remap));
    if (out.format == kB8)
        for (unsigned c = 0; c < 4; ++c)
            if (kind[c] == 2 && source[c] != 3) return std::unexpected(what("a B8 texture's remap %08x, which reads a channel other than B", t.remap));
    // Output R is the remap's channel 1, G 2, B 3, A 0.
    for (unsigned c = 0; c < 4; ++c) {
        const unsigned o = c == 3 ? 0 : c + 1;
        out.pick[c] = static_cast<uint8_t>(kind[o] == 0 ? 4 : kind[o] == 1 ? 5 : source[o]);
    }
    size_t face_bytes = 0;
    for (uint32_t l = 0; l < out.levels; ++l) {
        const uint32_t w = std::max(1u, out.width >> l), h = std::max(1u, out.height >> l);
        out.level_offset[l] = face_bytes;
        switch (out.form) {
        case TexelForm::rgba8: case TexelForm::float32: case TexelForm::argb8: face_bytes += size_t{w} * h * 4; break;
        // (Each level of a native form begins on 16 bytes: a block's size, a multiple of 4 as copies to images want.)
        case TexelForm::r8: face_bytes += (size_t{w} * h + 15) & ~size_t{15}; break;
        case TexelForm::bc1: face_bytes += size_t{(w + 3) / 4} * ((h + 3) / 4) * 8; face_bytes = (face_bytes + 15) & ~size_t{15}; break;
        case TexelForm::bc2: case TexelForm::bc3: face_bytes += size_t{(w + 3) / 4} * ((h + 3) / 4) * 16; break;
        }
    }
    out.level_offset.faces_apart(face_bytes, out.levels);
    out.bytes = face_bytes * out.faces;
    return out;
}

// Where a B8G8R8A8 image holding A8R8G8B8's bytes as they are has each of the texel's A, R, G, B: its bytes A, R, G, B are
// the image's B, G, R, A.
static constexpr uint8_t kArgbChannel[4] = {2, 1, 0, 3};

std::array<uint8_t, 4> texture_components(const TextureLayout& layout) {
    // pick: an index into {A, R, G, B, 0, 1} of the guest's texel. R8 holds B8's B in its R; BC's R, G, B, A are DXT's.
    std::array<uint8_t, 4> out{};
    for (unsigned c = 0; c < 4; ++c) {
        const uint8_t p = layout.pick[c];
        if (p >= 4) out[c] = p;
        else if (layout.form == TexelForm::r8) out[c] = 0;  // (B8's remap reads only B: texture_layout_validated)
        else if (layout.form == TexelForm::argb8) out[c] = kArgbChannel[p];
        else out[c] = p == 0 ? 3 : static_cast<uint8_t>(p - 1);
    }
    return out;
}

// B8 as R8: its bytes, rows put together (linear) or the swizzle undone.
static void copy_b8_level(const uint8_t* level, uint8_t* out, uint32_t w, uint32_t h, uint32_t pitch, bool linear) {
    if (linear) {
        if (pitch == w) std::memcpy(out, level, size_t{w} * h);
        else
            for (uint32_t y = 0; y < h; ++y) std::memcpy(out + size_t{y} * w, level + size_t{y} * pitch, w);
        return;
    }
    if (w == 1 || h == 1) {
        std::memcpy(out, level, size_t{w} * h);
        return;
    }
    size_t row = 0;
    if (w >= 8 && h >= 4) {
        // Any 32 texels from a multiple of 32 are a tile of 8 by 4: two of 4 by 4, each four rows of four bytes once its
        // pairs are put in order.
        static constexpr simd::Table rows{0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15};
        const Bytes in_rows = simd::load(rows);
        const SwizzleSteps steps(w, h, 8, 4, 1);
        for (uint32_t y = 0; y < h; y += 4, row = SwizzleSteps::next(row, steps.y)) {
            uint8_t* to = out + size_t{y} * w;
            size_t column = 0;
            for (uint32_t x = 0; x < w; x += 8, to += 8, column = SwizzleSteps::next(column, steps.x)) {
                const uint8_t* const tile = level + row + column;
                const Bytes left = simd::shuffle(simd::load(tile), in_rows), right = simd::shuffle(simd::load(tile + 16), in_rows);
                const Bytes upper = simd::zip_low32(left, right), lower = simd::zip_high32(left, right);
                simd::store_low(to, upper);
                simd::store_high(to + w, upper);
                simd::store_low(to + size_t{w} * 2, lower);
                simd::store_high(to + size_t{w} * 3, lower);
            }
        }
        return;
    }
    const SwizzleSteps steps(w, h, 1, 1, 1);
    for (uint32_t y = 0; y < h; ++y, row = SwizzleSteps::next(row, steps.y)) {
        size_t column = 0;
        for (uint32_t x = 0; x < w; ++x, column = SwizzleSteps::next(column, steps.x)) *out++ = level[row + column];
    }
}

// DXT's blocks as BC's: the same bytes (both little-endian: textures.cpp's block), a linear top level's pitch taken out.
static size_t copy_blocks_level(const uint8_t* level, uint8_t* out, uint32_t w, uint32_t h, uint32_t pitch, uint32_t block_bytes) {
    const uint32_t bh = (h + 3) / 4, row = (w + 3) / 4 * block_bytes;
    const uint32_t stride = pitch ? pitch : row;  // (not below a row: texture_extent)
    if (stride == row) std::memcpy(out, level, size_t{row} * bh);
    else
        for (uint32_t y = 0; y < bh; ++y) std::memcpy(out + size_t{y} * row, level + size_t{y} * stride, row);
    return size_t{stride} * bh;
}

template <uint32_t Format>
static size_t decode_dxt_level(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch, const Pick& pick) {
    const Blocks<Format> blocks(pick);
    const size_t bw = (w + 3) / 4, bh = (h + 3) / 4, row = size_t{w} * 4;
    const size_t stride = pitch ? pitch : bw * blocks.kBytes;  // (not below a row: texture_extent)
    for (size_t by = 0; by < bh; ++by) {
        const uint8_t* from = level + by * stride;
        uint8_t* to = rgba + by * 4 * row;
        const size_t rows = std::min<size_t>(4, h - by * 4), whole = rows == 4 ? w / 4 : 0;
        for (size_t bx = 0; bx < whole; ++bx, from += blocks.kBytes, to += 16) blocks.block(from, to, row);
        for (size_t bx = whole; bx < bw; ++bx, from += blocks.kBytes, to += 16) {
            uint8_t texels[4 * 16];  // (a block the level's edge cuts: block writes all of it)
            blocks.block(from, texels, 16);
            const size_t bytes = std::min<size_t>(4, w - bx * 4) * 4;
            for (size_t y = 0; y < rows; ++y) std::memcpy(to + y * row, texels + y * 16, bytes);
        }
    }
    return stride * bh;
}

void decode_texels(const TextureLayout& layout, const uint8_t* memory, uint8_t* out) {
    if (layout.native()) {
        // As guest memory holds them, level by level, as the decode below walks them.
        size_t at = 0;
        for (uint32_t face = 0; face < layout.faces; ++face) {
            if (layout.faces > 1) at = (at + 127) & ~size_t{127};
            for (uint32_t l = 0; l < layout.levels; ++l) {
                const uint32_t w = std::max(1u, layout.width >> l), h = std::max(1u, layout.height >> l);
                uint8_t* const to = out + layout.level_offset[size_t{face} * layout.levels + l];
                const uint8_t* level = memory + layout.address + at;
                if (layout.form == TexelForm::r8) {
                    copy_b8_level(level, to, w, h, layout.pitch, layout.linear);
                    at += layout.linear ? size_t{layout.pitch} * h : size_t{w} * h;
                } else if (layout.form == TexelForm::argb8) {
                    // (Linear: every level's rows `pitch` apart, as the decode reads them.)
                    const size_t row = size_t{w} * 4;
                    if (layout.pitch == row) std::memcpy(to, level, row * h);
                    else
                        for (uint32_t y = 0; y < h; ++y) std::memcpy(to + y * row, level + size_t{y} * layout.pitch, row);
                    at += size_t{layout.pitch} * h;
                } else {
                    const uint32_t stride = layout.linear && l == 0 ? layout.pitch : 0;
                    at += copy_blocks_level(level, to, w, h, stride, layout.form == TexelForm::bc1 ? 8 : 16);
                }
            }
        }
        return;
    }
    const uint32_t remap = std::bit_cast<uint32_t>(layout.pick);
    constexpr uint32_t constant_bits = 0x04040404u;
    if ((remap & constant_bits) == constant_bits && !layout.float32) {
        const uint32_t pixel = (remap & 0x01010101u) * 255u;
        if (pixel == 0 || pixel == UINT32_MAX) {
            std::memset(out, static_cast<uint8_t>(pixel), layout.bytes);
        } else {
            std::array<uint32_t, 16> pixels;
            pixels.fill(pixel);
            size_t i = 0;
            for (; layout.bytes - i >= sizeof pixels; i += sizeof pixels) std::memcpy(out + i, pixels.data(), sizeof pixels);
            if (i < layout.bytes) std::memcpy(out + i, pixels.data(), layout.bytes - i);
        }
        return;
    }
    size_t at = 0;  // in guest memory, from the texture's start
    const auto walk = [&](auto level_of) {
        for (uint32_t face = 0; face < layout.faces; ++face) {
            if (layout.faces > 1) at = (at + 127) & ~size_t{127};
            for (uint32_t l = 0; l < layout.levels; ++l) {
                const uint32_t w = std::max(1u, layout.width >> l), h = std::max(1u, layout.height >> l);
                at += level_of(memory + layout.address + at, out + layout.level_offset[size_t{face} * layout.levels + l], w, h, l);
            }
        }
    };
    const auto texels = [&](const auto& kind) {
        walk([&](const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t) {
            decode_level(kind, level, rgba, w, h, layout.pitch, layout.linear);
            return layout.linear ? size_t{layout.pitch} * h : size_t{w} * h * kind.kBytes;
        });
    };
    const auto blocks = [&]<uint32_t Format>() {
        walk([&](const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t l) {
            return decode_dxt_level<Format>(level, rgba, w, h, layout.linear && l == 0 ? layout.pitch : 0, layout.pick);
        });
    };
    switch (layout.format) {
    case kB8: return texels(Texels8(layout.pick));
    case kA1R5G5B5: return texels(Texels16<kA1R5G5B5>(layout.pick));
    case kA4R4G4B4: return texels(Texels16<kA4R4G4B4>(layout.pick));
    case kR5G6B5: return texels(Texels16<kR5G6B5>(layout.pick));
    case kA8R8G8B8: return texels(Texels32(layout.pick));
    case kD1R5G5B5: return texels(Texels16<kA1R5G5B5>(no_alpha(layout.pick)));
    case kD8R8G8B8: return texels(Texels32(no_alpha(layout.pick)));
    case kG8B8: return texels(TexelsRare16<kG8B8>(layout.pick));
    case kR6G5B5: return texels(TexelsRare16<kR6G5B5>(layout.pick));
    case kR5G5B5A1: return texels(TexelsRare16<kR5G5B5A1>(layout.pick));
    case kX32Float: return texels(Texels32(Pick{3, 2, 1, 0}));  // (big-endian words turned round: their fourth byte first)
    case kDxt1: return blocks.template operator()<kDxt1>();
    case kDxt23: return blocks.template operator()<kDxt23>();
    case kDxt45: return blocks.template operator()<kDxt45>();
    default: return;  // (refused by texture_extent)
    }
}

static std::expected<Texels, std::string> decode_texture_impl(const TextureUnit& t, const uint8_t* memory, bool preview) {
    if (!memory) return std::unexpected(std::string("texture has no guest memory"));
    const auto layout = texture_layout(t);
    if (!layout) return std::unexpected(layout.error());
    const size_t placed = size_t{layout->faces} * layout->levels;
    Texels out{layout->width, layout->height, layout->levels, layout->faces, std::vector<uint8_t>(layout->bytes),
               std::vector<size_t>(placed), layout->guest_bytes};
    for (size_t i = 0; i < placed; ++i) out.level_offset[i] = layout->level_offset[i];
    decode_texels(*layout, memory, out.rgba.data());
    if (preview && layout->float32) {
        // This convenience reader is for RGBA8 previews. The renderer uses decode_texels directly.
        for (size_t at = 0; at < out.rgba.size(); at += 4) {
            float value;
            std::memcpy(&value, out.rgba.data() + at, 4);
            const uint8_t grey = std::isnan(value) || value <= 0 ? 0 : value >= 1 ? 255 : static_cast<uint8_t>(std::lround(value * 255));
            for (unsigned c = 0; c < 4; ++c) out.rgba[at + c] = layout->pick[c] < 4 ? grey : layout->pick[c] == 4 ? 0 : 255;
        }
    }
    return out;
}

std::expected<Texels, std::string> decode_texture(const TextureUnit& t, const uint8_t* memory) {
    return decode_texture_impl(t, memory, false);
}
std::expected<Texels, std::string> decode_texture_preview(const TextureUnit& t, const uint8_t* memory) {
    return decode_texture_impl(t, memory, true);
}

std::expected<SamplerFields, std::string> decode_sampler(const TextureUnit& t) {
    SamplerFields out;
    // The wrap word: S, T, R at bits 0, 8, 16; gamma at 20 and the depth comparison at 28 (only for depth formats).
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t mode = (t.wrap >> (8 * i)) & 0xf;
        if (mode < 1 || mode > 4) return std::unexpected(what("texture wrap mode %u", mode));
        out.wrap[i] = mode;
    }
    if (t.wrap & 0x0ff0f0f0u) return std::unexpected(what("texture wrap word %08x (gamma, or fields not known here)", t.wrap));
    // The filter word: the LOD bias (bits 0 to 12, signed, 8 bits of fraction: *a stated reading*), the convolution
    // (13, 14: used only by the convolution filters), min (16 to 19), mag (24 to 27).
    const uint32_t min = (t.filter >> 16) & 0xf, mag = (t.filter >> 24) & 0xf;
    if (t.filter & 0xf0f08000u) return std::unexpected(what("texture filter word %08x (fields not known here)", t.filter));
    if (mag != 1 && mag != 2) return std::unexpected(what("texture magnification filter %u", mag));
    if (min < 1 || min > 6) return std::unexpected(what("texture minification filter %u", min));
    out.mag = mag - 1;
    out.min = (min == 2 || min == 4 || min == 6) ? 1 : 0;
    out.mip = min <= 2 ? 0 : (min == 3 || min == 4) ? 1 : 2;
    const int32_t bias = static_cast<int32_t>((t.filter & 0x1fff) << 19) >> 19;
    out.bias = static_cast<float>(bias) / 256.0f;
    // Control 0: enabled (31), the LOD range (4.8 fixed point: min at 19, max at 7), the anisotropy (4 to 6: 1, 2, 4, 6, 8,
    // 10, 12, 16 times).
    out.min_lod = static_cast<float>((t.control0 >> 19) & 0xfff) / 256.0f;
    out.max_lod = static_cast<float>((t.control0 >> 7) & 0xfff) / 256.0f;
    static constexpr uint32_t kAnisotropy[8] = {1, 2, 4, 6, 8, 10, 12, 16};
    out.anisotropy = kAnisotropy[(t.control0 >> 4) & 7];
    if (t.control0 & 0xf) return std::unexpected(what("texture control word %08x (fields not known here)", t.control0));
    out.border = t.border;
    return out;
}

}  // namespace rr7
