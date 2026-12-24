#include "textures.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#if defined(__SSSE3__) || (defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64))
#include <tmmintrin.h>
#define RR7_TEXTURE_SSSE3 1
#if !defined(__SSSE3__)
#include <intrin.h>
#endif
#endif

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
enum : uint32_t { kB8 = 1, kA1R5G5B5 = 2, kA4R4G4B4 = 3, kR5G6B5 = 4, kA8R8G8B8 = 5, kDxt1 = 6, kDxt23 = 7, kDxt45 = 8, kX32Float = kTextureX32Float };
constexpr uint32_t kMaxTextureSide = 4096;
bool compressed(uint32_t f) { return f == kDxt1 || f == kDxt23 || f == kDxt45; }
uint32_t unit_bytes(uint32_t f) {
    switch (f) {
    case kB8: return 1;
    case kA1R5G5B5: case kA4R4G4B4: case kR5G6B5: return 2;
    case kA8R8G8B8: case kX32Float: return 4;
    case kDxt1: return 8;
    case kDxt23: case kDxt45: return 16;
    default: return 0;
    }
}

uint8_t expand(uint32_t v, unsigned bits) {  // n bits to 8 by repeating the high bits (*a stated choice*)
    v &= (1u << bits) - 1;
    uint32_t out = v << (8 - bits);
    for (unsigned have = bits; have < 8; have += bits) out |= v << (8 - bits) >> have;
    return static_cast<uint8_t>(out);
}

// One texel of an uncompressed format, big-endian in memory, as A, R, G, B.
void texel(uint32_t f, const uint8_t* p, uint8_t* argb) {
    const uint32_t h = (uint32_t{p[0]} << 8) | p[1];
    switch (f) {
    case kA8R8G8B8: argb[0] = p[0], argb[1] = p[1], argb[2] = p[2], argb[3] = p[3]; break;
    case kA1R5G5B5: argb[0] = (h >> 15) ? 255 : 0, argb[1] = expand(h >> 10, 5), argb[2] = expand(h >> 5, 5), argb[3] = expand(h, 5); break;
    case kA4R4G4B4: argb[0] = expand(h >> 12, 4), argb[1] = expand(h >> 8, 4), argb[2] = expand(h >> 4, 4), argb[3] = expand(h, 4); break;
    case kR5G6B5: argb[0] = 255, argb[1] = expand(h >> 11, 5), argb[2] = expand(h >> 5, 6), argb[3] = expand(h, 5); break;
    default: break;
    }
}

#if defined(RR7_TEXTURE_SSSE3)
bool can_shuffle_texture_bytes() {
#if defined(__SSSE3__)
    return true;
#else
    static const bool supported = [] {
        int features[4]{};
        __cpuid(features, 1);
        return (features[2] & (1 << 9)) != 0;
    }();
    return supported;
#endif
}

constexpr auto kDxtRowShuffle = [] {
    std::array<std::array<uint8_t, 16>, 256> rows{};
    for (unsigned indices = 0; indices < rows.size(); ++indices)
        for (unsigned texel = 0; texel < 4; ++texel) {
            const unsigned palette_offset = 4 * ((indices >> (2 * texel)) & 3);
            for (unsigned byte = 0; byte < 4; ++byte)
                rows[indices][4 * texel + byte] = static_cast<uint8_t>(palette_offset + byte);
        }
    return rows;
}();

#if defined(_MSC_VER)
__declspec(noinline)
#endif
void apply_dxt3_alpha(const uint8_t* p, uint8_t (*argb)[4]) {
    const auto bytes = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p));
    const auto mask = _mm_set1_epi8(0x0f);
    const auto low = _mm_and_si128(bytes, mask);
    const auto high = _mm_and_si128(_mm_srli_epi16(bytes, 4), mask);
    const auto nibbles = _mm_unpacklo_epi8(low, high);
    auto alpha = _mm_or_si128(nibbles, _mm_slli_epi16(nibbles, 4));
    const auto clear_alpha = _mm_set1_epi32(-256);
    const auto zero = _mm_setzero_si128();
    for (unsigned row = 0; row < 4; ++row) {
        const auto rgb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(argb[4 * row]));
        const auto a = _mm_unpacklo_epi16(_mm_unpacklo_epi8(alpha, zero), zero);
        const auto combined = _mm_or_si128(_mm_and_si128(rgb, clear_alpha), a);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(argb[4 * row]), combined);
        alpha = _mm_srli_si128(alpha, 4);
    }
}

#endif

// One 4 by 4 block of DXT1, 3 or 5 (as on a PC: little-endian; *the RSX's byte order for them is a stated reading, to
// be confirmed by the picture*), as sixteen A, R, G, B texels in rows. Interpolated values round down (*a stated choice*).
template <uint32_t Format>
void block(const uint8_t* p, uint8_t (*argb)[4], [[maybe_unused]] bool packed_colors) {
    const uint8_t* colour = Format == kDxt1 ? p : p + 8;
    const uint32_t c0 = colour[0] | (uint32_t{colour[1]} << 8), c1 = colour[2] | (uint32_t{colour[3]} << 8);
    const uint32_t indices = colour[4] | (uint32_t{colour[5]} << 8) | (uint32_t{colour[6]} << 16) | (uint32_t{colour[7]} << 24);
    uint8_t palette[4][4];
    const auto rgb = [](uint32_t c, uint8_t* out) { out[0] = 255, out[1] = expand(c >> 11, 5), out[2] = expand(c >> 5, 6), out[3] = expand(c, 5); };
    rgb(c0, palette[0]);
    if constexpr (Format == kDxt1) {
        if (indices == 0) {
            // Every texel selects the first color, whatever the other endpoint.
            for (unsigned i = 0; i < 16; ++i) std::memcpy(argb[i], palette[0], 4);
            return;
        }
    }
    rgb(c1, palette[1]);
    const bool four = Format != kDxt1 || c0 > c1;  // DXT3 and 5 always take four colours
    for (unsigned k = 1; k < 4; ++k) {
        palette[2][k] = static_cast<uint8_t>(four ? (2 * palette[0][k] + palette[1][k]) / 3 : (palette[0][k] + palette[1][k]) / 2);
        palette[3][k] = static_cast<uint8_t>(four ? (palette[0][k] + 2 * palette[1][k]) / 3 : 0);
    }
    palette[2][0] = 255;
    palette[3][0] = four ? 255 : 0;
#if defined(RR7_TEXTURE_SSSE3)
    if (packed_colors) {
        const auto colors = _mm_loadu_si128(reinterpret_cast<const __m128i*>(palette));
        for (unsigned row = 0; row < 4; ++row) {
            const auto& selection = kDxtRowShuffle[(indices >> (8 * row)) & 0xff];
            const auto pattern = _mm_loadu_si128(reinterpret_cast<const __m128i*>(selection.data()));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(argb[4 * row]), _mm_shuffle_epi8(colors, pattern));
        }
    } else
#endif
    {
        for (unsigned i = 0; i < 16; ++i) std::copy_n(palette[(indices >> (2 * i)) & 3], 4, argb[i]);
    }
    if constexpr (Format == kDxt23) {
#if defined(RR7_TEXTURE_SSSE3)
        if (packed_colors) {
            apply_dxt3_alpha(p, argb);
            return;
        }
#endif
        for (unsigned i = 0; i < 8; ++i) {
            const unsigned pair = p[i];
            argb[2 * i][0] = static_cast<uint8_t>((pair & 15) * 17);
            argb[2 * i + 1][0] = static_cast<uint8_t>((pair >> 4) * 17);
        }
    } else if constexpr (Format == kDxt45) {
        const uint32_t a0 = p[0], a1 = p[1];
        uint64_t bits = 0;
        for (unsigned i = 0; i < 6; ++i) bits |= uint64_t{p[2 + i]} << (8 * i);
        uint32_t alpha[8] = {a0, a1};
        for (unsigned k = 2; k < 8; ++k) alpha[k] = a0 > a1 ? ((8 - k) * a0 + (k - 1) * a1) / 7 : k < 6 ? ((6 - k) * a0 + (k - 1) * a1) / 5 : k == 6 ? 0 : 255;
        for (unsigned i = 0; i < 16; ++i) argb[i][0] = static_cast<uint8_t>(alpha[(bits >> (3 * i)) & 7]);
    }
}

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

void argb_pair_to_rgba(const uint8_t* src, uint8_t* dest) {
    // Rotate each 32-bit little-endian texel by one byte.
    uint64_t pair;
    std::memcpy(&pair, src, sizeof pair);
    pair = ((pair >> 8) & 0x00ffffff00ffffffull) | ((pair & 0x000000ff000000ffull) << 24);
    std::memcpy(dest, &pair, sizeof pair);
}

void argb_four_to_rgba(const uint8_t* src, uint8_t* dest) {
#if defined(__SSE2__) || defined(_M_X64)
    const auto pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
    const auto converted = _mm_or_si128(_mm_srli_epi32(pixels, 8), _mm_slli_epi32(pixels, 24));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dest), converted);
#else
    argb_pair_to_rgba(src, dest);
    argb_pair_to_rgba(src + 8, dest + 8);
#endif
}

void argb_single_to_rgba(const uint8_t* src, uint8_t* dst) {
    uint32_t pixel;
    std::memcpy(&pixel, src, sizeof pixel);
    pixel = std::rotr(pixel, 8);
    std::memcpy(dst, &pixel, sizeof pixel);
}

void decode_linear_argb(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch) {
    // Tight rows form one contiguous run, including a swizzled single column.
    if (pitch == w * 4) {
        w *= h;
        h = 1;
    } else if (w == 1) {
        for (uint32_t y = 0; y < h; ++y)
            argb_single_to_rgba(level + size_t{y} * pitch, rgba + size_t{y} * 4);
        return;
    }
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = level + size_t{y} * pitch;
        uint32_t x = 0;
#if defined(__SSE2__) || defined(_M_X64)
        for (; x + 3 < w; x += 4) {
            argb_four_to_rgba(row + size_t{x} * 4, rgba);
            rgba += 16;
        }
#endif
        for (; x + 1 < w; x += 2) {
            argb_pair_to_rgba(row + size_t{x} * 4, rgba);
            rgba += 8;
        }
        if (x < w) {
            argb_single_to_rgba(row + size_t{x} * 4, rgba);
            rgba += 4;
        }
    }
}

void decode_swizzled_argb(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h) {
    const auto lw = static_cast<uint32_t>(std::countr_zero(w));
    const auto lh = static_cast<uint32_t>(std::countr_zero(h));
#if defined(__SSE2__) || defined(_M_X64)
    if (w >= 4 && h >= 2) {
        // Two consecutive Morton tiles contain two rows of four texels.
        const uint32_t xmask = swizzled(w - 4, 0, lw, lh) * 4;
        const uint32_t ymask = swizzled(0, h - 2, lw, lh) * 4;
        const size_t pitch = size_t{w} * 4;
        uint32_t row_offset = 0;
        for (uint32_t y = 0; y < h; y += 2) {
            const uint8_t* row = level + row_offset;
            uint8_t* top = rgba + size_t{y} * pitch;
            uint8_t* bottom = top + pitch;
            uint32_t column = 0;
            for (uint32_t x = 0; x < w; x += 4) {
                const auto left = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + column));
                const auto right = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + column + 16));
                const auto rotate = [](__m128i pixels) {
                    return _mm_or_si128(_mm_srli_epi32(pixels, 8), _mm_slli_epi32(pixels, 24));
                };
                const auto first = rotate(left), second = rotate(right);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(top + size_t{x} * 4), _mm_unpacklo_epi64(first, second));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(bottom + size_t{x} * 4), _mm_unpackhi_epi64(first, second));
                column = (column - xmask) & xmask;
            }
            row_offset = (row_offset - ymask) & ymask;
        }
        return;
    }
    if (h > 1) {
        // A 2 by 2 tile is four consecutive texels. Write its two horizontal pairs to their separate rows.
        const uint32_t xmask = swizzled(w - 2, 0, lw, lh) * 4;
        const uint32_t ymask = swizzled(0, h - 2, lw, lh) * 4;
        const size_t pitch = size_t{w} * 4;
        uint32_t row_offset = 0;
        for (uint32_t y = 0; y < h; y += 2) {
            const uint8_t* row = level + row_offset;
            uint8_t* top = rgba + size_t{y} * pitch;
            uint8_t* bottom = top + pitch;
            uint32_t column = 0;
            for (uint32_t x = 0; x < w; x += 2) {
                const auto pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + column));
                const auto converted = _mm_or_si128(_mm_srli_epi32(pixels, 8), _mm_slli_epi32(pixels, 24));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(top + size_t{x} * 4), converted);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(bottom + size_t{x} * 4), _mm_srli_si128(converted, 8));
                column = (column - xmask) & xmask;
            }
            row_offset = (row_offset - ymask) & ymask;
        }
        return;
    }
#endif
    // The two texels in each horizontal pair are adjacent in the swizzle.
    // Walk pairs by incrementing only the higher interleaved x bits.
    const uint32_t xmask = swizzled(w - 2, 0, lw, lh) * 4;
    const uint32_t ymask = swizzled(0, h - 1, lw, lh) * 4;
    uint32_t y_offset = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = level + y_offset;
        uint32_t x_offset = 0;
        for (uint32_t x = 0; x < w; x += 2) {
            argb_pair_to_rgba(row + x_offset, rgba);
            rgba += 8;
            x_offset = (x_offset - xmask) & xmask;
        }
        y_offset = (y_offset - ymask) & ymask;
    }
}

#if defined(RR7_TEXTURE_SSSE3)
struct TextureShuffle {
    __m128i indices, fill;
};

TextureShuffle texture_shuffle(const std::array<uint8_t, 4>& pick) {
    std::array<uint8_t, 16> indices{}, fill{};
    for (unsigned i = 0; i < indices.size(); ++i) {
        const unsigned channel = pick[i % 4];
        indices[i] = static_cast<uint8_t>(channel < 4 ? (i & ~3u) + channel : 0x80);
        fill[i] = channel == 5 ? 0xff : 0;
    }
    return {_mm_loadu_si128(reinterpret_cast<const __m128i*>(indices.data())),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(fill.data()))};
}

__m128i remap_texture_words(__m128i words, const TextureShuffle& remap) {
    return _mm_or_si128(_mm_shuffle_epi8(words, remap.indices), remap.fill);
}

void decode_linear_remapped_argb(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch,
                                 const std::array<uint8_t, 4>& pick) {
    const auto remap = texture_shuffle(pick);
    for (uint32_t y = 0; y < h; ++y) {
        const auto* row = level + size_t{y} * pitch;
        uint32_t x = 0;
        for (; x + 4 <= w; x += 4) {
            const auto pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + size_t{x} * 4));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba), remap_texture_words(pixels, remap));
            rgba += 16;
        }
        for (; x < w; ++x) {
            const auto* pixel = row + size_t{x} * 4;
            const uint8_t channels[] = {pixel[0], pixel[1], pixel[2], pixel[3], 0, 0xff};
            for (unsigned c = 0; c < 4; ++c) rgba[c] = channels[pick[c]];
            rgba += 4;
        }
    }
}
void decode_swizzled_remapped_argb(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h,
                                   const std::array<uint8_t, 4>& pick) {
    if (w == 1 || h == 1) {
        decode_linear_remapped_argb(level, rgba, w * h, 1, w * h * 4, pick);
        return;
    }
    const auto remap = texture_shuffle(pick);
    const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
    const size_t xmask = size_t{swizzled(w - 2, 0, lw, lh)} * 4;
    const size_t ymask = size_t{swizzled(0, h - 2, lw, lh)} * 4;
    const size_t pitch = size_t{w} * 4;
    size_t row_offset = 0;
    for (uint32_t y = 0; y < h; y += 2) {
        const uint8_t* src = level + row_offset;
        uint8_t* top = rgba + size_t{y} * pitch;
        uint8_t* bottom = top + pitch;
        size_t column = 0;
        for (uint32_t x = 0; x < w; x += 2) {
            const auto pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + column));
            const auto converted = remap_texture_words(pixels, remap);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(top + size_t{x} * 4), converted);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(bottom + size_t{x} * 4), _mm_srli_si128(converted, 8));
            column = (column - xmask) & xmask;
        }
        row_offset = (row_offset - ymask) & ymask;
    }
}
template <uint32_t Format>
__m128i packed_color_words(const uint8_t* src) {
    const auto words = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src));
    if constexpr (Format == kA4R4G4B4) {
        const auto mask = _mm_set1_epi8(0x0f);
        const auto high = _mm_and_si128(_mm_srli_epi16(words, 4), mask);
        const auto low = _mm_and_si128(words, mask);
        const auto nibbles = _mm_unpacklo_epi8(high, low);
        return _mm_or_si128(nibbles, _mm_slli_epi16(nibbles, 4));
    } else {
        const auto native = _mm_or_si128(_mm_slli_epi16(words, 8), _mm_srli_epi16(words, 8));
        const auto mask5 = _mm_set1_epi16(31);
        const auto b = _mm_and_si128(native, mask5);
        constexpr int r_shift = Format == kR5G6B5 ? 11 : 10;
        const auto r = _mm_and_si128(_mm_srli_epi16(native, r_shift), mask5);
        const auto expand5 = [](__m128i v) { return _mm_or_si128(_mm_slli_epi16(v, 3), _mm_srli_epi16(v, 2)); };
        const auto g_low = _mm_srli_epi16(native, 5);
        const auto g = [&] {
            if constexpr (Format == kR5G6B5) {
                const auto g6 = _mm_and_si128(g_low, _mm_set1_epi16(63));
                return _mm_or_si128(_mm_slli_epi16(g6, 2), _mm_srli_epi16(g6, 4));
            } else {
                return expand5(_mm_and_si128(g_low, mask5));
            }
        }();
        const auto alpha = [&] {
            if constexpr (Format == kR5G6B5) return _mm_set1_epi16(255);
            else return _mm_and_si128(_mm_srai_epi16(native, 15), _mm_set1_epi16(255));
        }();
        const auto a_r = _mm_packus_epi16(alpha, expand5(r));
        const auto g_b = _mm_packus_epi16(g, expand5(b));
        const auto ga = _mm_unpacklo_epi8(a_r, g_b);
        const auto rb = _mm_unpackhi_epi8(a_r, g_b);
        return _mm_unpacklo_epi8(ga, rb);
    }
}
template <uint32_t Format>
#if defined(_MSC_VER)
__declspec(noinline)
#endif
void decode_linear_16bit(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch,
                         const std::array<uint8_t, 4>& pick) {
    const auto remap = texture_shuffle(pick);
    for (uint32_t y = 0; y < h; ++y) {
        const auto* row = level + size_t{y} * pitch;
        uint32_t x = 0;
        for (; x + 4 <= w; x += 4) {
            const auto pixels = remap_texture_words(packed_color_words<Format>(row + size_t{x} * 2), remap);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba), pixels);
            rgba += 16;
        }
        for (; x < w; ++x) {
            uint8_t channels[6]{0, 0, 0, 0, 0, 255};
            texel(Format, row + size_t{x} * 2, channels);
            for (unsigned c = 0; c < 4; ++c) rgba[c] = channels[pick[c]];
            rgba += 4;
        }
    }
}

template <uint32_t Format>
#if defined(_MSC_VER)
__declspec(noinline)
#endif
void decode_swizzled_16bit(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h,
                          const std::array<uint8_t, 4>& pick) {
    const auto remap = texture_shuffle(pick);
    const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
    const size_t xmask = size_t{swizzled(w - 2, 0, lw, lh)} * 2;
    const size_t ymask = size_t{swizzled(0, h - 2, lw, lh)} * 2;
    const size_t pitch = size_t{w} * 4;
    size_t row_offset = 0;
    for (uint32_t y = 0; y < h; y += 2) {
        const uint8_t* src = level + row_offset;
        uint8_t* top = rgba + size_t{y} * pitch;
        uint8_t* bottom = top + pitch;
        size_t column = 0;
        for (uint32_t x = 0; x < w; x += 2) {
            const auto pixels = remap_texture_words(packed_color_words<Format>(src + column), remap);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(top + size_t{x} * 4), pixels);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(bottom + size_t{x} * 4), _mm_srli_si128(pixels, 8));
            column = (column - xmask) & xmask;
        }
        row_offset = (row_offset - ymask) & ymask;
    }
}
#endif

// Decode two adjacent ARGB texels while applying the same channel selection to both.
void decode_remapped_argb(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch,
                          bool linear, const std::array<uint8_t, 4>& pick) {
#if defined(RR7_TEXTURE_SSSE3)
    if ((linear ? w >= 4 : w * h >= 16) && can_shuffle_texture_bytes()) {
        if (linear) decode_linear_remapped_argb(level, rgba, w, h, pitch, pick);
        else decode_swizzled_remapped_argb(level, rgba, w, h, pick);
        return;
    }
#endif
    constexpr uint64_t channel = 0x000000ff000000ffull;
    using Pack = std::array<uint64_t, 6>;
    const auto convert = [&](uint64_t texels) {
        const Pack choices{texels & channel, (texels >> 8) & channel, (texels >> 16) & channel,
                           (texels >> 24) & channel, 0, channel};
        return choices[pick[0]] | (choices[pick[1]] << 8) | (choices[pick[2]] << 16) | (choices[pick[3]] << 24);
    };
    const auto lw = static_cast<uint32_t>(std::countr_zero(w));
    const auto lh = static_cast<uint32_t>(std::countr_zero(h));
    const uint32_t xmask = linear || w == 1 ? 0 : swizzled(w - 2, 0, lw, lh) * 4;
    const uint32_t ymask = linear ? 0 : swizzled(0, h - 1, lw, lh) * 4;
    size_t row_offset = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = level + row_offset;
        uint32_t x = 0, column = 0;
        for (; x + 1 < w; x += 2) {
            uint64_t texels;
            std::memcpy(&texels, row + column, 8);
            if constexpr (std::endian::native == std::endian::big) texels = std::byteswap(texels);
            uint64_t result = convert(texels);
            if constexpr (std::endian::native == std::endian::big) result = std::byteswap(result);
            std::memcpy(rgba, &result, 8);
            rgba += 8;
            column = linear ? column + 8 : (column - xmask) & xmask;
        }
        if (x < w) {
            uint32_t texel;
            std::memcpy(&texel, row + column, 4);
            if constexpr (std::endian::native == std::endian::big) texel = std::byteswap(texel);
            uint32_t result = static_cast<uint32_t>(convert(texel));
            if constexpr (std::endian::native == std::endian::big) result = std::byteswap(result);
            std::memcpy(rgba, &result, 4);
            rgba += 4;
        }
        row_offset = linear ? row_offset + pitch : (row_offset - ymask) & ymask;
    }
}

#if defined(__SSE2__) || defined(_M_X64)
__m128i swap_texture_words(__m128i words) {
    const auto halves = _mm_or_si128(_mm_slli_epi16(words, 8), _mm_srli_epi16(words, 8));
    return _mm_or_si128(_mm_slli_epi32(halves, 16), _mm_srli_epi32(halves, 16));
}
#endif

// Linear float words are adjacent within a row, with guest byte order and optional row padding.
void decode_linear_float(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch) {
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* src = level + size_t{y} * pitch;
        uint8_t* dst = rgba + size_t{y} * w * 4;
        uint32_t x = 0;
#if defined(__SSE2__) || defined(_M_X64)
        for (; x + 4 <= w; x += 4) {
            const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size_t{x} * 4));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size_t{x} * 4), swap_texture_words(words));
        }
#endif
        for (; x < w; ++x) {
            uint32_t bits;
            std::memcpy(&bits, src + size_t{x} * 4, 4);
            if constexpr (std::endian::native == std::endian::little) bits = std::byteswap(bits);
            std::memcpy(dst + size_t{x} * 4, &bits, 4);
        }
    }
}

void decode_swizzled_float(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h) {
    if (w == 1 || h == 1) {
        decode_linear_float(level, rgba, w * h, 1, w * h * 4);
        return;
    }
    const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
    const size_t pitch = size_t{w} * 4;
    size_t row_offset = 0;
#if defined(__SSE2__) || defined(_M_X64)
    // Each pair of rows takes one half of every consecutive 2 by 2 Morton tile.
    const size_t xmask = size_t{swizzled(w - 2, 0, lw, lh)} * 4;
    const size_t ymask = size_t{swizzled(0, h - 2, lw, lh)} * 4;
    for (uint32_t y = 0; y < h; y += 2) {
        const uint8_t* src = level + row_offset;
        uint8_t* top = rgba + size_t{y} * pitch;
        uint8_t* bottom = top + pitch;
        size_t column = 0;
        for (uint32_t x = 0; x < w; x += 2) {
            const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + column));
            const auto swapped = swap_texture_words(words);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(top + size_t{x} * 4), swapped);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(bottom + size_t{x} * 4), _mm_srli_si128(swapped, 8));
            column = (column - xmask) & xmask;
        }
        row_offset = (row_offset - ymask) & ymask;
    }
#else
    const size_t xmask = size_t{swizzled(w - 1, 0, lw, lh)} * 4;
    const size_t ymask = size_t{swizzled(0, h - 1, lw, lh)} * 4;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* src = level + row_offset;
        uint8_t* dst = rgba + size_t{y} * pitch;
        size_t column = 0;
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t bits;
            std::memcpy(&bits, src + column, 4);
            if constexpr (std::endian::native == std::endian::little) bits = std::byteswap(bits);
            std::memcpy(dst + size_t{x} * 4, &bits, 4);
            column = (column - xmask) & xmask;
        }
        row_offset = (row_offset - ymask) & ymask;
    }
#endif
}

#if defined(__SSE2__) || defined(_M_X64)
#if defined(_MSC_VER)
__declspec(noinline)
#endif
void decode_b8_strip(const uint8_t* level, uint8_t* rgba, uint32_t count, uint32_t mask, uint32_t fill) {
    const auto keep = _mm_set1_epi32(std::bit_cast<int32_t>(mask));
    const auto opaque = _mm_set1_epi32(std::bit_cast<int32_t>(fill));
    const auto store = [&](size_t index, __m128i words) {
        const auto pixels = _mm_or_si128(_mm_and_si128(words, keep), opaque);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba + index * 4), pixels);
    };
    uint32_t i = 0;
    for (; i + 16 <= count; i += 16) {
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(level + i));
        const auto low = _mm_unpacklo_epi8(bytes, bytes);
        const auto high = _mm_unpackhi_epi8(bytes, bytes);
        store(i, _mm_unpacklo_epi16(low, low));
        store(i + 4, _mm_unpackhi_epi16(low, low));
        store(i + 8, _mm_unpacklo_epi16(high, high));
        store(i + 12, _mm_unpackhi_epi16(high, high));
    }
    for (; i < count; i += 4) {
        int32_t packed;
        std::memcpy(&packed, level + i, sizeof packed);
        const auto bytes = _mm_cvtsi32_si128(packed);
        const auto pairs = _mm_unpacklo_epi8(bytes, bytes);
        store(i, _mm_unpacklo_epi16(pairs, pairs));
    }
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
void decode_b8_linear(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch,
                      uint32_t mask, uint32_t fill) {
    if (w == pitch) {
        w *= h;
        h = 1;
    }
    const uint32_t packed = w & ~3u;
    for (uint32_t y = 0; y < h; ++y) {
        const auto* row = level + size_t{y} * pitch;
        decode_b8_strip(row, rgba, packed, mask, fill);
        rgba += size_t{packed} * 4;
        for (uint32_t x = packed; x < w; ++x) {
            const uint32_t pixel = (row[x] * 0x01010101u & mask) | fill;
            std::memcpy(rgba, &pixel, sizeof pixel);
            rgba += sizeof pixel;
        }
    }
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
void decode_b8_tiles(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t mask, uint32_t fill) {
    const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
    const size_t xmask = swizzled(w - 2, 0, lw, lh), ymask = swizzled(0, h - 2, lw, lh);
    const auto keep = _mm_set1_epi32(std::bit_cast<int32_t>(mask));
    const auto opaque = _mm_set1_epi32(std::bit_cast<int32_t>(fill));
    const size_t pitch = size_t{w} * 4;
    size_t row_offset = 0;
    for (uint32_t y = 0; y < h; y += 2) {
        const uint8_t* src = level + row_offset;
        uint8_t* top = rgba + size_t{y} * pitch;
        uint8_t* bottom = top + pitch;
        size_t column = 0;
        for (uint32_t x = 0; x < w; x += 2) {
            int32_t tile;
            std::memcpy(&tile, src + column, sizeof tile);
            const auto bytes = _mm_cvtsi32_si128(tile);
            const auto pairs = _mm_unpacklo_epi8(bytes, bytes);
            const auto pixels = _mm_or_si128(_mm_and_si128(_mm_unpacklo_epi16(pairs, pairs), keep), opaque);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(top + size_t{x} * 4), pixels);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(bottom + size_t{x} * 4), _mm_srli_si128(pixels, 8));
            column = (column - xmask) & xmask;
        }
        row_offset = (row_offset - ymask) & ymask;
    }
}
#endif

template <uint32_t Format>
void decode_16bit_texels(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch, bool linear,
                         const std::array<uint8_t, 4>& pick) {
    const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
    const size_t xmask = linear ? 0 : size_t{swizzled(w - 1, 0, lw, lh)} * 2;
    const size_t ymask = linear ? 0 : size_t{swizzled(0, h - 1, lw, lh)} * 2;
    size_t row_offset = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const auto* row = level + row_offset;
        size_t column = 0;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t channels[6]{0, 0, 0, 0, 0, 255};
            texel(Format, row + column, channels);
            for (unsigned c = 0; c < 4; ++c) rgba[c] = channels[pick[c]];
            rgba += 4;
            column = linear ? column + 2 : (column - xmask) & xmask;
        }
        row_offset = linear ? row_offset + pitch : (row_offset - ymask) & ymask;
    }
}
void decode_b8(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch, bool linear,
               const std::array<uint8_t, 4>& pick) {
    std::array<uint8_t, 4> keep{}, opaque{};
    for (unsigned c = 0; c < keep.size(); ++c) {
        keep[c] = pick[c] == 3 ? 255 : 0;
        opaque[c] = pick[c] == 5 ? 255 : 0;
    }
    const uint32_t mask = std::bit_cast<uint32_t>(keep), fill = std::bit_cast<uint32_t>(opaque);
#if defined(__SSE2__) || defined(_M_X64)
    if (linear && w >= 4) {
        decode_b8_linear(level, rgba, w, h, pitch, mask, fill);
        return;
    }
    if (!linear && (w == 1 || h == 1) && w * h >= 4) {
        decode_b8_strip(level, rgba, w * h, mask, fill);
        return;
    }
    if (!linear && w >= 2 && h >= 2) {
        decode_b8_tiles(level, rgba, w, h, mask, fill);
        return;
    }
#endif
    const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
    const uint32_t xmask = linear ? 0 : swizzled(w - 1, 0, lw, lh);
    const uint32_t ymask = linear ? 0 : swizzled(0, h - 1, lw, lh);
    size_t row_offset = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = level + row_offset;
        uint32_t column = 0;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t pixel = (row[column] * 0x01010101u & mask) | fill;
            std::memcpy(rgba, &pixel, sizeof pixel);
            rgba += sizeof pixel;
            column = linear ? column + 1 : (column - xmask) & xmask;
        }
        row_offset = linear ? row_offset + pitch : (row_offset - ymask) & ymask;
    }
}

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
    else if (compressed(out.format) && (native & kNativeBc))
        out.form = out.format == kDxt1 ? TexelForm::bc1 : out.format == kDxt23 ? TexelForm::bc2 : TexelForm::bc3;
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
    out.as_stored = out.pick == std::array<uint8_t, 4>{1, 2, 3, 0};  // R, G, B, A as they are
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
    for (uint32_t face = 1; face < out.faces; ++face) {
        const size_t base = face * face_bytes;
        for (uint32_t l = 0; l < out.levels; ++l)
            out.level_offset[size_t{face} * out.levels + l] = base + out.level_offset[l];
    }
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
    const auto lw = static_cast<uint32_t>(std::countr_zero(w)), lh = static_cast<uint32_t>(std::countr_zero(h));
    const uint32_t xmask = swizzled(w - 1, 0, lw, lh), ymask = swizzled(0, h - 1, lw, lh);
    uint32_t row_offset = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = level + row_offset;
        uint32_t column = 0;
        for (uint32_t x = 0; x < w; ++x) {
            *out++ = row[column];
            column = (column - xmask) & xmask;
        }
        row_offset = (row_offset - ymask) & ymask;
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
static size_t decode_dxt_level(const uint8_t* level, uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pitch,
                               bool as_stored, const std::array<uint8_t, 4>& pick) {
    constexpr uint32_t block_bytes = Format == kDxt1 ? 8 : 16;
    const auto put = [&](uint32_t x, uint32_t y, const uint8_t* argb) {
        const uint8_t choices[6] = {argb[0], argb[1], argb[2], argb[3], 0, 255};
        uint8_t* q = rgba + (size_t{y} * w + x) * 4;
        for (unsigned c = 0; c < 4; ++c) q[c] = choices[pick[c]];
    };
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, row = bw * block_bytes;
    const uint32_t stride = pitch ? pitch : row;  // (not below a row: texture_extent)
#if defined(RR7_TEXTURE_SSSE3)
    const bool packed_colors = can_shuffle_texture_bytes();
    const bool remap_full_rows = !as_stored && w >= 4 && packed_colors;
    const auto remap = remap_full_rows ? texture_shuffle(pick) : TextureShuffle{};
#else
    constexpr bool packed_colors = false;
#endif
    for (uint32_t by = 0; by < bh; ++by)
        for (uint32_t bx = 0; bx < bw; ++bx) {
            uint8_t argb[16][4];  // block fills every channel of all 16 texels
            block<Format>(level + size_t{by} * stride + size_t{bx} * block_bytes, argb, packed_colors);
            const uint32_t first_x = bx * 4, first_y = by * 4;
            const uint32_t cols = std::min(4u, w - first_x), rows = std::min(4u, h - first_y);
            if (as_stored && cols == 4) {
                for (uint32_t y = 0; y < rows; ++y)
                    argb_four_to_rgba(argb[4 * y], rgba + (size_t{first_y + y} * w + first_x) * 4);
#if defined(RR7_TEXTURE_SSSE3)
            } else if (remap_full_rows) {
                for (uint32_t y = 0; y < rows; ++y) {
                    const auto pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(argb[4 * y]));
                    auto* dst = rgba + (size_t{first_y + y} * w + first_x) * 4;
                    const auto mapped = remap_texture_words(pixels, remap);
                    if (cols == 4) {
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), mapped);
                    } else {
                        alignas(16) uint8_t clipped_pixels[16];
                        _mm_store_si128(reinterpret_cast<__m128i*>(clipped_pixels), mapped);
                        std::memcpy(dst, clipped_pixels, size_t{cols} * 4);
                    }
                }
#endif
            } else {
                for (uint32_t y = 0; y < rows; ++y)
                    for (uint32_t x = 0; x < cols; ++x) put(first_x + x, first_y + y, argb[4 * y + x]);
            }
        }
    return size_t{stride} * bh;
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
    const uint32_t f = layout.format, width = layout.width, height = layout.height, pitch = layout.pitch;
    const bool linear = layout.linear;
    const std::array<uint8_t, 4> pick = layout.pick;
    size_t at = 0;  // in guest memory, from the texture's start
    for (uint32_t face = 0; face < layout.faces; ++face) {
        if (layout.faces > 1) at = (at + 127) & ~size_t{127};
        for (uint32_t l = 0; l < layout.levels; ++l) {
            const uint32_t w = std::max(1u, width >> l), h = std::max(1u, height >> l);
            uint8_t* const rgba = out + layout.level_offset[size_t{face} * layout.levels + l];
            const uint8_t* level = memory + layout.address + at;
            if (compressed(f)) {
                const uint32_t stride = linear && l == 0 ? pitch : 0;
                switch (f) {
                case kDxt1: at += decode_dxt_level<kDxt1>(level, rgba, w, h, stride, layout.as_stored, pick); break;
                case kDxt23: at += decode_dxt_level<kDxt23>(level, rgba, w, h, stride, layout.as_stored, pick); break;
                case kDxt45: at += decode_dxt_level<kDxt45>(level, rgba, w, h, stride, layout.as_stored, pick); break;
                }
            } else if (f == kA8R8G8B8 && layout.as_stored) {
                if (linear || w == 1 || h == 1) decode_linear_argb(level, rgba, w, h, linear ? pitch : w * 4);
                else decode_swizzled_argb(level, rgba, w, h);
                at += linear ? size_t{pitch} * h : size_t{w} * h * 4;
            } else if (f == kA8R8G8B8) {
                decode_remapped_argb(level, rgba, w, h, pitch, linear, pick);
                at += linear ? size_t{pitch} * h : size_t{w} * h * 4;
#if defined(RR7_TEXTURE_SSSE3)
            } else if (f == kA4R4G4B4 && !linear && w >= 2 && h >= 2 && can_shuffle_texture_bytes()) {
                decode_swizzled_16bit<kA4R4G4B4>(level, rgba, w, h, pick);
                at += size_t{w} * h * 2;
#endif
            } else if (f == kB8) {
                decode_b8(level, rgba, w, h, pitch, linear, pick);
                at += linear ? size_t{pitch} * h : size_t{w} * h;
            } else if (layout.float32 && linear) {
                decode_linear_float(level, rgba, w, h, pitch);
                at += size_t{pitch} * h;
            } else if (layout.float32) {
                decode_swizzled_float(level, rgba, w, h);
                at += size_t{w} * h * 4;
            } else {
#if defined(RR7_TEXTURE_SSSE3)
                const bool packed_4444 = f == kA4R4G4B4 && (linear ? w >= 4 : w * h >= 4) && can_shuffle_texture_bytes();
                if (packed_4444) {
                    if (linear) decode_linear_16bit<kA4R4G4B4>(level, rgba, w, h, pitch, pick);
                    else decode_linear_16bit<kA4R4G4B4>(level, rgba, w * h, 1, w * h * 2, pick);
                    at += linear ? size_t{pitch} * h : size_t{w} * h * 2;
                    continue;
                }
#endif
#if defined(RR7_TEXTURE_SSSE3)
                if ((f == kA1R5G5B5 || f == kR5G6B5) && (linear ? w >= 4 : w * h >= 4) && can_shuffle_texture_bytes()) {
                    const auto decode = [&]<uint32_t Format>() {
                        if (linear) decode_linear_16bit<Format>(level, rgba, w, h, pitch, pick);
                        else if (w == 1 || h == 1) decode_linear_16bit<Format>(level, rgba, w * h, 1, w * h * 2, pick);
                        else decode_swizzled_16bit<Format>(level, rgba, w, h, pick);
                    };
                    if (f == kA1R5G5B5) decode.template operator()<kA1R5G5B5>();
                    else decode.template operator()<kR5G6B5>();
                    at += linear ? size_t{pitch} * h : size_t{w} * h * 2;
                    continue;
                }
#endif
                switch (f) {
                case kA4R4G4B4: decode_16bit_texels<kA4R4G4B4>(level, rgba, w, h, pitch, linear, pick); break;
                case kA1R5G5B5: decode_16bit_texels<kA1R5G5B5>(level, rgba, w, h, pitch, linear, pick); break;
                case kR5G6B5: decode_16bit_texels<kR5G6B5>(level, rgba, w, h, pitch, linear, pick); break;
                }
                at += linear ? size_t{pitch} * h : size_t{w} * h * 2;
            }
        }
    }
}

static std::expected<Texels, std::string> decode_texture_impl(const TextureUnit& t, const uint8_t* memory, bool preview) {
    if (!memory) return std::unexpected(std::string("texture has no guest memory"));
    const auto layout = texture_layout(t);
    if (!layout) return std::unexpected(layout.error());
    const size_t placed = size_t{layout->faces} * layout->levels;
    Texels out{layout->width, layout->height, layout->levels, layout->faces, std::vector<uint8_t>(layout->bytes),
               std::vector<size_t>(layout->level_offset.begin(), layout->level_offset.begin() + static_cast<std::ptrdiff_t>(placed)), layout->guest_bytes};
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
