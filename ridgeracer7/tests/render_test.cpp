// The renderer's pure parts, held to the formats' definitions: each texture format's channel order and byte order, the
// remap's slots and selectors, the swizzled layout, a colour surface's pixels as the image holds them (which must agree
// with a texture of the same bytes: the renderer copies one into the other on the GPU), vertex attributes and depth words.
// No GPU and no game files.
//
// The definitions: PSL1GHT's public headers for the texture format word and the remap (CELL_GCM_TEXTURE_REMAP: output A,
// R, G, B in bits 0-1, 2-3, 4-5, 6-7 each taking input A 0, R 1, G 2 or B 3; their kinds in bits 8-15, 0 zero, 1 one, 2 the
// input); the formats' channels as their names give them, 16-bit texels big-endian; DXT as on a PC.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "render_formats.hpp"
#include "render_state.hpp"
#include "rsx_state.hpp"
#include "render_pool.hpp"
#include "textures.hpp"
#include "turns.hpp"
#include "interpolation_cadence.hpp"
#include "interpolation_ease.hpp"
#include "picture_schedule.hpp"

namespace {

int failures = 0;
#define CHECK(x)                                                                 \
    do {                                                                         \
        if (!(x)) {                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

using rr7::Texels;
using rr7::TextureUnit;
using Rgba = std::array<uint8_t, 4>;

constexpr uint32_t kIdentity = 0xaae4;  // every output its own input (A from A, R from R...), each of kind "the input"
constexpr uint32_t kLinear = 0x20;      // the format byte's LN bit
// The format bytes (bits 8 to 15 of the format word), as CELL_GCM_TEXTURE_... gives them.
constexpr uint32_t kB8 = 0x81, kA1R5G5B5 = 0x82, kA4R4G4B4 = 0x83, kR5G6B5 = 0x84, kA8R8G8B8 = 0x85, kDxt1 = 0x86, kDxt23 = 0x87, kDxt45 = 0x88;

// A 2D texture in the RSX's memory at guest address 0, of one level.
TextureUnit unit(uint32_t format_byte, uint32_t width, uint32_t height, uint32_t pitch, uint32_t remap) {
    TextureUnit t;
    t.format = 1u | (2u << 4) | (format_byte << 8) | (1u << 16);  // location 1, two dimensions, one level
    t.rect = (width << 16) | height;
    t.control3 = (1u << 20) | pitch;  // depth 1
    t.remap = remap;
    t.control0 = 1u << 31;
    return t;
}

Texels decode(const TextureUnit& t, const std::vector<uint8_t>& memory) {
    auto out = rr7::decode_texture(t, memory.data());
    if (!out) std::fprintf(stderr, "decode_texture: %s\n", out.error().c_str());
    CHECK(out.has_value());
    return out ? std::move(*out) : Texels{};
}
Rgba texel(const Texels& t, uint32_t x, uint32_t y) {
    const size_t at = (size_t{y} * t.width + x) * 4;
    if (at + 4 > t.rgba.size()) return {};
    return {t.rgba[at], t.rgba[at + 1], t.rgba[at + 2], t.rgba[at + 3]};
}

// A remap of every output from its own input but `output`, which takes `input` (A 0, R 1, G 2, B 3 for both).
uint32_t remap_one(unsigned output, unsigned input) { return (kIdentity & ~(3u << (2 * output))) | (input << (2 * output)); }

void test_a8r8g8b8() {
    // A, R, G, B in memory; R, G, B, A in the image.
    const std::vector<uint8_t> memory{0x11, 0x22, 0x33, 0x44, 0xa0, 0xb0, 0xc0, 0xd0};
    const Texels t = decode(unit(kA8R8G8B8 | kLinear, 2, 1, 8, kIdentity), memory);
    CHECK(t.width == 2 && t.height == 1 && t.levels == 1);
    CHECK(texel(t, 0, 0) == (Rgba{0x22, 0x33, 0x44, 0x11}));
    CHECK(texel(t, 1, 0) == (Rgba{0xb0, 0xc0, 0xd0, 0xa0}));
    // One vector, one pair and one final texel per row. The second row is
    // deliberately unaligned and there is no padding after the last texel.
    std::vector<uint8_t> pitched(57);
    for (size_t i = 0; i < pitched.size(); ++i) pitched[i] = static_cast<uint8_t>(i);
    const Texels odd = decode(unit(kA8R8G8B8 | kLinear, 7, 2, 29, kIdentity), pitched);
    for (uint32_t y = 0; y < 2; ++y) {
        for (uint32_t x = 0; x < 7; ++x) {
            const size_t at = y * 29 + x * 4;
            CHECK(texel(odd, x, y) == (Rgba{pitched[at + 1], pitched[at + 2], pitched[at + 3], pitched[at]}));
        }
    }
    // Each output slot from each input: the image's channel (R 0, G 1, B 2, A 3) for output A 0, R 1, G 2, B 3 is the
    // memory byte (A 0, R 1, G 2, B 3) of its input.
    static constexpr unsigned kImageChannel[4] = {3, 0, 1, 2};
    for (unsigned output = 0; output < 4; ++output)
        for (unsigned input = 0; input < 4; ++input) {
            const Texels r = decode(unit(kA8R8G8B8 | kLinear, 2, 1, 8, remap_one(output, input)), memory);
            CHECK(texel(r, 0, 0)[kImageChannel[output]] == memory[input]);
            for (unsigned other = 0; other < 4; ++other)
                if (other != output) CHECK(texel(r, 0, 0)[kImageChannel[other]] == memory[other]);
        }
    // Red and blue exchanged by the remap: output R from input B, output B from input R.
    CHECK(texel(decode(unit(kA8R8G8B8 | kLinear, 2, 1, 8, 0xaa6c), memory), 0, 0) == (Rgba{0x44, 0x33, 0x22, 0x11}));
    // The kinds: output A one, output R zero, G and B their inputs.
    CHECK(texel(decode(unit(kA8R8G8B8 | kLinear, 2, 1, 8, 0xa1e4), memory), 0, 0) == (Rgba{0x00, 0x33, 0x44, 0xff}));
    // A kind of 3 is no kind: refused.
    CHECK(!rr7::decode_texture(unit(kA8R8G8B8 | kLinear, 2, 1, 8, 0xeae4), memory.data()));
}

void test_x32_float() {
    // Issue #7's exact format word: linear X32_FLOAT, one level, 2D.
    TextureUnit t = unit(0x9c | kLinear, 2, 2, 12, kIdentity);
    CHECK(t.format == 0x0001bc21);  // the report also has bit 3 set
    t.format |= 8;
    CHECK(t.format == 0x0001bc29);
    const std::vector<uint8_t> memory{
        0x3e, 0xaa, 0xaa, 0xab, 0xc0, 0x20, 0, 0, 0xff, 0xff, 0xff, 0xff,
        0x40, 0x60, 0, 0, 0x80, 0, 0, 0, 0xff, 0xff, 0xff, 0xff};
    const auto layout = rr7::texture_layout(t);
    CHECK(layout && layout->scalar_float() && layout->bytes == 16 && layout->guest_bytes == 24);
    const Texels decoded = decode(t, memory);
    const auto word = [&](size_t i) {
        uint32_t bits = 0;
        if ((i + 1) * 4 <= decoded.rgba.size()) std::memcpy(&bits, decoded.rgba.data() + i * 4, 4);
        return bits;
    };
    CHECK(word(0) == 0x3eaaaaab && word(1) == 0xc0200000 && word(2) == 0x40600000 && word(3) == 0x80000000);
    CHECK(!rr7::texture_extent(unit(0xbc, 2, 2, 7, kIdentity)));
    CHECK(!rr7::texture_is_plain_argb(t));
    // The view applies zero/one selectors; scalar source selectors all read X.
    const auto remapped = rr7::texture_layout(unit(0xbc, 2, 2, 8, 0xa1e4));
    CHECK(remapped && remapped->pick == (std::array<uint8_t, 4>{4, 2, 3, 5}));
    // Swizzled mip chain: four texels followed by the 1x1 level, no RGBA expansion.
    t = unit(0x9c, 2, 2, 0, kIdentity);
    t.format += 1u << 16;
    const std::vector<uint8_t> chain{0x3f,0x80,0,0, 0x40,0,0,0, 0x40,0x40,0,0, 0x40,0x80,0,0, 0x40,0xa0,0,0};
    const Texels mip = decode(t, chain);
    CHECK(mip.rgba.size() == 20 && mip.level_offset == (std::vector<size_t>{0, 16}));
    uint32_t last = 0;
    if (mip.rgba.size() == 20) std::memcpy(&last, mip.rgba.data() + 16, 4);
    CHECK(last == 0x40a00000);
    // Rectangular Morton order differs from row order; include an unaligned guest base.
    t = unit(0x9c, 4, 2, 0, kIdentity);
    t.address = 3;
    const std::array<uint32_t, 8> special{0, 0x80000000, 0x00000001, 0x007fffff, 0x7f800000, 0xff800000, 0x7fc01234, 0x3eaaaaab};
    std::vector<uint8_t> stored(3 + 32);
    for (size_t i = 0; i < special.size(); ++i)
        for (unsigned b = 0; b < 4; ++b) stored[3 + i * 4 + b] = static_cast<uint8_t>(special[i] >> (24 - b * 8));
    const Texels rectangular = decode(t, stored);
    const std::array<size_t, 8> order{0, 1, 4, 5, 2, 3, 6, 7};
    for (size_t i = 0; i < order.size() && rectangular.rgba.size() == 32; ++i) {
        uint32_t bits;
        std::memcpy(&bits, rectangular.rgba.data() + i * 4, 4);
        CHECK(bits == special[order[i]]);
    }
    CHECK(rectangular.rgba.size() == 32);
    // Cube faces are padded to 128 guest bytes, but packed tightly in the upload.
    t = unit(0x9c, 1, 1, 0, kIdentity);
    t.format |= 4;
    stored.assign(5 * 128 + 4, 0xcd);
    for (size_t face = 0; face < 6; ++face) {
        stored[face * 128] = 0x3f;
        stored[face * 128 + 1] = 0x80;
        stored[face * 128 + 2] = 0;
        stored[face * 128 + 3] = static_cast<uint8_t>(face);
    }
    const auto cube_layout = rr7::texture_layout(t);
    CHECK(cube_layout && cube_layout->guest_bytes == stored.size() && cube_layout->bytes == 24);
    if (cube_layout) {
        std::vector<uint8_t> guarded(24 + 16, 0xa5);
        rr7::decode_texels(*cube_layout, stored.data(), guarded.data() + 8);
        for (size_t face = 0; face < 6; ++face) {
            uint32_t bits;
            std::memcpy(&bits, guarded.data() + 8 + face * 4, 4);
            CHECK(bits == (0x3f800000u | face));
            CHECK(cube_layout->level_offset[face] == face * 4);
        }
        CHECK(std::all_of(guarded.begin(), guarded.begin() + 8, [](uint8_t b) { return b == 0xa5; }));
        CHECK(std::all_of(guarded.end() - 8, guarded.end(), [](uint8_t b) { return b == 0xa5; }));
    }
    CHECK(!rr7::texture_layout(unit(0xbc, 0, 2, 8, kIdentity)));
    CHECK(!rr7::texture_layout(unit(0xbc, 2, 2, 8, 0xeae4)));
    CHECK(!rr7::texture_layout(unit(0x9c, 3, 2, 0, kIdentity)));
}

void test_sixteen_bits() {
    // Big-endian halves: R5G6B5's red, green and blue at their tops; alpha one.
    {
        const std::vector<uint8_t> memory{0xf8, 0x00, 0x07, 0xe0, 0x00, 0x1f, 0x84, 0x10};
        const Texels t = decode(unit(kR5G6B5 | kLinear, 4, 1, 8, kIdentity), memory);
        CHECK(texel(t, 0, 0) == (Rgba{0xff, 0x00, 0x00, 0xff}));
        CHECK(texel(t, 1, 0) == (Rgba{0x00, 0xff, 0x00, 0xff}));
        CHECK(texel(t, 2, 0) == (Rgba{0x00, 0x00, 0xff, 0xff}));
        CHECK(texel(t, 3, 0) == (Rgba{0x84, 0x82, 0x84, 0xff}));  // 10000 100000 10000: the high bits repeated
    }
    // A1R5G5B5: alpha the top bit.
    {
        const std::vector<uint8_t> memory{0xfc, 0x00, 0x03, 0xe0, 0x80, 0x1f, 0x00, 0x00};
        const Texels t = decode(unit(kA1R5G5B5 | kLinear, 4, 1, 8, kIdentity), memory);
        CHECK(texel(t, 0, 0) == (Rgba{0xff, 0x00, 0x00, 0xff}));
        CHECK(texel(t, 1, 0) == (Rgba{0x00, 0xff, 0x00, 0x00}));
        CHECK(texel(t, 2, 0) == (Rgba{0x00, 0x00, 0xff, 0xff}));
        CHECK(texel(t, 3, 0) == (Rgba{0x00, 0x00, 0x00, 0x00}));
    }
    // A4R4G4B4: a nibble each, alpha the top.
    {
        const std::vector<uint8_t> memory{0x12, 0x34};
        CHECK(texel(decode(unit(kA4R4G4B4 | kLinear, 1, 1, 2, kIdentity), memory), 0, 0) == (Rgba{0x22, 0x33, 0x44, 0x11}));
        // And through the remap, as A8R8G8B8 is: output R from input B.
        CHECK(texel(decode(unit(kA4R4G4B4 | kLinear, 1, 1, 2, remap_one(1, 3)), memory), 0, 0) == (Rgba{0x44, 0x33, 0x44, 0x11}));
        std::vector<uint8_t> tile{0x12,0x34, 0x23,0x45, 0x34,0x56, 0x45,0x67,
                                  0x56,0x78, 0x67,0x89, 0x78,0x9a, 0x89,0xab};
        const std::vector<uint8_t> line{0x12,0x34, 0x23,0x45, 0x34,0x56, 0x45,0x67, 0x56,0x78, 0xff};
        const auto padded_line = decode(unit(kA4R4G4B4 | kLinear, 5, 1, 11, remap_one(1, 3)), line);
        for (unsigned x = 0; x < 5; ++x) {
            const auto base = static_cast<uint8_t>(x * 17);
            CHECK(texel(padded_line, x, 0) ==
                  (Rgba{uint8_t(base + 0x44), uint8_t(base + 0x33), uint8_t(base + 0x44), uint8_t(base + 0x11)}));
        }
        const auto width_four = decode(unit(kA4R4G4B4, 4, 2, 0, remap_one(1, 3)), tile);
        constexpr std::array<unsigned, 8> morton{0, 1, 4, 5, 2, 3, 6, 7};
        for (unsigned i = 0; i < morton.size(); ++i) {
            const auto base = static_cast<uint8_t>(morton[i] * 17);
            CHECK(texel(width_four, i % 4, i / 4) ==
                  (Rgba{uint8_t(base + 0x44), uint8_t(base + 0x33), uint8_t(base + 0x44), uint8_t(base + 0x11)}));
        }
    }
}

void test_rarer_formats() {
    // Each on its own and as eight at once, in rows; and in the swizzled layout, where eight are a tile of 4 by 2.
    const auto check = [](uint32_t format, std::vector<uint8_t> one, Rgba want) {
        const uint32_t bytes = static_cast<uint32_t>(one.size());
        CHECK(texel(decode(unit(format | kLinear, 1, 1, bytes, kIdentity), one), 0, 0) == want);
        std::vector<uint8_t> many;
        for (int i = 0; i < 16; ++i) many.insert(many.end(), one.begin(), one.end());
        const Texels rows = decode(unit(format | kLinear, 16, 1, bytes * 16, kIdentity), many), tile = decode(unit(format, 4, 4, 0, kIdentity), many);
        for (unsigned i = 0; i < 16; ++i) CHECK(texel(rows, i, 0) == want && texel(tile, i % 4, i / 4) == want);
    };
    check(0x8b, {0x12, 0x34}, {0x34, 0x12, 0x34, 0x12});              // G8B8
    check(0x8f, {0x84, 0x1f}, {0x86, 0x00, 0xff, 0xff});              // R6G5B5: 100001 00000 11111
    check(0x97, {0xf8, 0x01}, {0xff, 0x00, 0x00, 0xff});              // R5G5B5A1
    check(0x97, {0x07, 0xfe}, {0x00, 0xff, 0xff, 0x00});
    check(0x9d, {0x7c, 0x00}, {0xff, 0x00, 0x00, 0xff});              // D1R5G5B5: no alpha, whatever its bit
    check(0x9e, {0x11, 0x22, 0x33, 0x44}, {0x22, 0x33, 0x44, 0xff});  // D8R8G8B8
}

void test_packed_16bit_words() {
    // Exercise every source word, including the alpha bit and both widths of the green channel.
    constexpr unsigned side = 256;
    std::vector<uint8_t> guest(side * side * 2);
    for (unsigned word = 0; word < side * side; ++word) {
        guest[word * 2] = static_cast<uint8_t>(word >> 8);
        guest[word * 2 + 1] = static_cast<uint8_t>(word);
    }
    for (const bool opaque : {false, true}) {
        const auto format = opaque ? kR5G6B5 : kA1R5G5B5;
        const auto t = decode(unit(format | kLinear, side, side, side * 2, kIdentity), guest);
        const auto five = [](unsigned value) { return static_cast<uint8_t>((value << 3) | (value >> 2)); };
        for (unsigned word = 0; word < side * side; ++word) {
            const auto r = five((word >> (opaque ? 11 : 10)) & 31);
            const auto g = opaque ? static_cast<uint8_t>(((word >> 5) & 63) * 4 + ((word >> 9) & 3))
                                  : five((word >> 5) & 31);
            const uint8_t a = opaque || (word & 0x8000) ? 255 : 0;
            CHECK(texel(t, word % side, word / side) == (Rgba{r, g, five(word & 31), a}));
        }
    }
}

void test_b8() {
    // B8's byte is input B: every output from B gives it in all four; output A of kind one gives 255 there.
    const std::vector<uint8_t> memory{0x5a, 0xc3};
    const Texels all = decode(unit(kB8 | kLinear, 2, 1, 2, 0xaaff), memory);
    CHECK(texel(all, 0, 0) == (Rgba{0x5a, 0x5a, 0x5a, 0x5a}));
    CHECK(texel(all, 1, 0) == (Rgba{0xc3, 0xc3, 0xc3, 0xc3}));
    CHECK(texel(decode(unit(kB8 | kLinear, 2, 1, 2, 0xa9ff), memory), 1, 0) == (Rgba{0xc3, 0xc3, 0xc3, 0xff}));
    const std::vector<uint8_t> morton{0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    const auto tiled = decode(unit(kB8, 4, 2, 0, 0xa5ff), morton);
    constexpr std::array<uint8_t, 8> raster{0x10, 0x20, 0x50, 0x60, 0x30, 0x40, 0x70, 0x80};
    for (unsigned i = 0; i < raster.size(); ++i)
        CHECK(texel(tiled, i % 4, i / 4) == (Rgba{0xff, raster[i], raster[i], 0xff}));
    for (const bool vertical : {false, true}) {
        const auto strip = decode(unit(kB8, vertical ? 1 : 8, vertical ? 8 : 1, 0, 0xa5ff), morton);
        for (unsigned i = 0; i < morton.size(); ++i)
            CHECK(texel(strip, vertical ? 0 : i, vertical ? i : 0) == (Rgba{0xff, morton[i], morton[i], 0xff}));
    }
    const std::vector<uint8_t> padded{1,2,3,4,5,6,7,255,255, 8,9,10,11,12,13,14,255,255};
    const auto linear = decode(unit(kB8 | kLinear, 7, 2, 9, 0xa5ff), padded);
    for (unsigned i = 0; i < 14; ++i) {
        const auto value = static_cast<uint8_t>(i + 1);
        CHECK(texel(linear, i % 7, i / 7) == (Rgba{0xff, value, value, 0xff}));
    }
    std::vector<uint8_t> wide_guest(72, 255);
    for (unsigned i = 0; i < 66; ++i) wide_guest[36 * (i / 33) + i % 33] = static_cast<uint8_t>(i);
    const auto wide = decode(unit(kB8 | kLinear, 33, 2, 36, 0xa5ff), wide_guest);
    for (unsigned i = 0; i < 66; ++i) {
        const auto value = static_cast<uint8_t>(i);
        CHECK(texel(wide, i % 33, i / 33) == (Rgba{0xff, value, value, 0xff}));
    }
    // A remap that reads another input of it is refused (Mesa's driver reads only B: what the others hold isn't known here).
    CHECK(!rr7::decode_texture(unit(kB8 | kLinear, 2, 1, 2, kIdentity), memory.data()));
}

void test_dxt() {
    // DXT1: endpoints little-endian R5G6B5 (red 0xf800, blue 0x001f), then the sixteen 2-bit indices, texel 0 lowest.
    {
        const std::vector<uint8_t> memory{0x00, 0xf8, 0x1f, 0x00, 0xe4, 0x00, 0x00, 0x00};
        const Texels t = decode(unit(kDxt1, 4, 4, 0, kIdentity), memory);
        CHECK(texel(t, 0, 0) == (Rgba{0xff, 0x00, 0x00, 0xff}));
        CHECK(texel(t, 1, 0) == (Rgba{0x00, 0x00, 0xff, 0xff}));
        CHECK(texel(t, 2, 0) == (Rgba{0xaa, 0x00, 0x55, 0xff}));  // two thirds of the first
        CHECK(texel(t, 3, 0) == (Rgba{0x55, 0x00, 0xaa, 0xff}));
        CHECK(texel(t, 0, 1) == (Rgba{0xff, 0x00, 0x00, 0xff}));
    }
    {
        constexpr std::array<Rgba, 4> colors{Rgba{0xff, 0, 0, 0xff}, Rgba{0, 0, 0xff, 0xff},
                                            Rgba{0xaa, 0, 0x55, 0xff}, Rgba{0x55, 0, 0xaa, 0xff}};
        std::vector<uint8_t> block{0x00, 0xf8, 0x1f, 0x00, 0, 0, 0, 0};
        for (unsigned indices = 0; indices < 256; ++indices) {
            for (unsigned y = 0; y < 4; ++y) block[4 + y] = static_cast<uint8_t>(indices ^ (y * 0x55u));
            const auto t = decode(unit(kDxt1, 4, 4, 0, kIdentity), block);
            for (unsigned y = 0; y < 4; ++y)
                for (unsigned x = 0; x < 4; ++x)
                    CHECK(texel(t, x, y) == colors[(block[4 + y] >> (2 * x)) & 3]);
        }
    }
    for (const bool red_first : {false, true}) {
        std::vector<uint8_t> block{0x00, 0xf8, 0x1f, 0x00, 0, 0, 0, 0};
        if (!red_first) {
            std::swap(block[0], block[2]);
            std::swap(block[1], block[3]);
        }
        const auto t = decode(unit(kDxt1, 4, 4, 0, kIdentity), block);
        const auto colour = red_first ? Rgba{255, 0, 0, 255} : Rgba{0, 0, 255, 255};
        for (unsigned i = 0; i < 16; ++i) CHECK(texel(t, i % 4, i / 4) == colour);
    }
    // With the first endpoint not above the second: three colours and transparent black.
    {
        const std::vector<uint8_t> memory{0x1f, 0x00, 0x00, 0xf8, 0xe4, 0x00, 0x00, 0x00};
        const Texels t = decode(unit(kDxt1, 4, 4, 0, kIdentity), memory);
        CHECK(texel(t, 2, 0) == (Rgba{0x7f, 0x00, 0x7f, 0xff}));
        const auto remapped = decode(unit(kDxt1, 4, 4, 0, remap_one(1, 0)), memory);
        CHECK(texel(remapped, 2, 0) == (Rgba{0xff, 0x00, 0x7f, 0xff}));
        CHECK(texel(remapped, 3, 0) == (Rgba{0x00, 0x00, 0x00, 0x00}));
        CHECK(texel(t, 3, 0) == (Rgba{0x00, 0x00, 0x00, 0x00}));
    }
    // A clipped remapped row must not write the unused texels into the next row.
    for (const unsigned width : {5u, 6u, 7u}) {
        const auto layout = rr7::texture_layout(unit(kDxt1 | kLinear, width, 3, 16, remap_one(1, 3)));
        CHECK(layout && layout->bytes == width * 3 * 4);
        if (!layout) continue;
        const std::array<uint8_t, 16> blocks{0, 0xf8, 0, 0, 0, 0, 0, 0, 0x1f, 0, 0, 0, 0, 0, 0, 0};
        std::vector<uint8_t> out(layout->bytes + 2, 0xcc);
        rr7::decode_texels(*layout, blocks.data(), out.data() + 1);
        for (unsigned y = 0; y < 3; ++y)
            for (unsigned x = 0; x < width; ++x) {
                const auto* pixel = out.data() + 1 + (y * width + x) * 4;
                const uint8_t rb = x >= 4 ? 255 : 0;
                CHECK(pixel[0] == rb && pixel[1] == 0 && pixel[2] == rb && pixel[3] == 255);
            }
        CHECK(out.front() == 0xcc && out.back() == 0xcc);
    }
    // DXT3: sixteen 4-bit alphas first, texel 0 the low nibble; then a colour block (white).
    {
        const std::vector<uint8_t> memory{0x2f, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        const Texels t = decode(unit(kDxt23, 4, 4, 0, kIdentity), memory);
        CHECK(texel(t, 0, 0) == (Rgba{0xff, 0xff, 0xff, 0xff}));
        CHECK(texel(t, 1, 0) == (Rgba{0xff, 0xff, 0xff, 0x22}));
        const auto remapped = decode(unit(kDxt23, 4, 4, 0, remap_one(1, 0)), memory);
        CHECK(texel(remapped, 1, 0) == (Rgba{0x22, 0xff, 0xff, 0x22}));
        CHECK(texel(t, 2, 0) == (Rgba{0xff, 0xff, 0xff, 0x00}));
    }
    {
        std::vector<uint8_t> block(16, 0);
        block[8] = block[9] = 0xff;
        for (unsigned packed = 0; packed < 256; ++packed) {
            for (unsigned i = 0; i < 8; ++i) block[i] = static_cast<uint8_t>(packed ^ (i * 17));
            const auto t = decode(unit(kDxt23, 4, 4, 0, kIdentity), block);
            for (unsigned i = 0; i < 16; ++i) {
                const auto alpha = static_cast<uint8_t>(((block[i / 2] >> (4 * (i % 2))) & 15) * 17);
                CHECK(texel(t, i % 4, i / 4) == (Rgba{0xff, 0xff, 0xff, alpha}));
            }
        }
    }
    // DXT5: two alpha endpoints, then 3-bit indices little-endian (texel 0 code 0, texel 1 code 1, texel 2 code 2).
    {
        const std::vector<uint8_t> memory{0xff, 0x00, 0x88, 0, 0, 0, 0, 0, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        const Texels t = decode(unit(kDxt45, 4, 4, 0, kIdentity), memory);
        CHECK(texel(t, 0, 0)[3] == 0xff && texel(t, 1, 0)[3] == 0x00 && texel(t, 2, 0)[3] == (6 * 255) / 7);
        CHECK(texel(t, 2, 0)[0] == 0xff);
        const auto remapped = decode(unit(kDxt45, 4, 4, 0, remap_one(1, 0)), memory);
        CHECK(texel(remapped, 2, 0) == (Rgba{(6 * 255) / 7, 0xff, 0xff, (6 * 255) / 7}));
    }
}

void test_float_texture() {
    // X32_FLOAT words stay floating point on upload; padding is not a texel.
    const auto t = unit(0x9c | kLinear, 2, 2, 12, kIdentity);
    CHECK(rr7::texture_extent(t) == 24u);
    const auto layout = rr7::texture_layout(t);
    CHECK(layout && layout->bytes == 16);
    const std::vector<uint8_t> memory{0x80,0,0,0, 0x3f,0,0,0, 0xde,0xad,0xbe,0xef,
                                      0x40,0x10,0,0, 0x7f,0xc1,0x23,0x45, 0,0,0,0};
    if (layout) {
        std::array<uint32_t,4> words{};
        rr7::decode_texels(*layout, memory.data(), reinterpret_cast<uint8_t*>(words.data()));
        CHECK(words == (std::array<uint32_t,4>{0x80000000,0x3f000000,0x40100000,0x7fc12345}));
        const auto preview = rr7::decode_texture_preview(t, memory.data()).value();
        CHECK(texel(preview,0,0) == (Rgba{0,0,0,0}));
        CHECK(texel(preview,1,0) == (Rgba{128,128,128,128}));
        CHECK(texel(preview,0,1) == (Rgba{255,255,255,255}));
        CHECK(texel(preview,1,1) == (Rgba{0,0,0,0}));
    }
    constexpr std::array<uint32_t, 10> wide_words{
        0x80000000, 0x3f000000, 0x40100000, 0x7fc12345, 0xff800000,
        0x00000001, 0x007fffff, 0x7fa01234, 0x12345678, 0xabcd0123};
    const auto wide = rr7::texture_layout(unit(0x9c | kLinear, 5, 2, 23, kIdentity));
    CHECK(wide && wide->bytes == wide_words.size() * 4 && wide->guest_bytes == 46);
    if (wide) {
        std::array<uint8_t, 47> source{};
        std::array<uint8_t, 42> output{};
        output.fill(0xcc);
        for (size_t i = 0; i < wide_words.size(); ++i)
            for (unsigned byte = 0; byte < 4; ++byte)
                source[1 + i / 5 * 23 + i % 5 * 4 + byte] = static_cast<uint8_t>(wide_words[i] >> (24 - byte * 8));
        rr7::decode_texels(*wide, source.data() + 1, output.data() + 1);
        std::array<uint32_t, 10> actual{};
        std::memcpy(actual.data(), output.data() + 1, wide->bytes);
        CHECK(actual == wide_words && output.front() == 0xcc && output.back() == 0xcc);
    }

    for (const auto& [w, h] : {std::pair{4u, 8u}, {8u, 4u}, {1u, 8u}, {8u, 1u}}) {
        const auto swizzled = rr7::texture_layout(unit(0x9c, w, h, 0, kIdentity));
        CHECK(swizzled && swizzled->bytes == w * h * 4);
        if (!swizzled) continue;
        std::array<uint8_t, 129> source{};
        std::array<uint32_t, 32> decoded{};
        for (unsigned i = 0; i < w * h; ++i) {
            source[1 + i * 4] = 0x7f;
            source[2 + i * 4] = 0xc0;
            source[3 + i * 4] = static_cast<uint8_t>(0x70 - i);
            source[4 + i * 4] = static_cast<uint8_t>(i);
        }
        rr7::decode_texels(*swizzled, source.data() + 1, reinterpret_cast<uint8_t*>(decoded.data()));
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned x = 0; x < w; ++x) {
                const unsigned i = w == 1 ? y : h == 1 ? x :
                    (x & 1u) | ((y & 1u) << 1) | ((x & 2u) << 1) |
                    ((y & 2u) << 2) | ((x | y) & 4u) << 2;
                CHECK(decoded[y * w + x] == (0x7fc00000u | ((0x70 - i) << 8) | i));
            }
        }
    }

    // The descriptor that stopped the reporter's race must be a recognized layout.
    auto reported = unit(0x9c | kLinear, 16, 16, 64, kIdentity);
    reported.format = 0x0001bc29;
    CHECK(rr7::texture_layout(reported).has_value());
}

void test_constant_texture_remap() {
    auto t = unit(kA8R8G8B8, 8, 8, 0, 0x1100);
    t.format |= 4 | (2u << 16);  // cube faces and three levels
    const auto layout = rr7::texture_layout(t);
    CHECK(layout && layout->faces == 6 && layout->levels == 3);
    if (!layout) return;
    std::vector<uint8_t> out(layout->bytes + 2, 0xcc);
    rr7::decode_texels(*layout, nullptr, out.data() + 1);
    constexpr Rgba green{0, 255, 0, 255};
    for (size_t i = 0; i < layout->bytes; i += 4)
        CHECK(std::equal(green.begin(), green.end(), out.data() + 1 + i));
    CHECK(out.front() == 0xcc && out.back() == 0xcc);
}
void test_remapped_argb_pairs() {
    const auto test = [](bool linear, unsigned width, unsigned height) {
        const unsigned pitch = linear ? width * 4 + 4 : 0;
        std::vector<uint8_t> memory((linear ? pitch : width * 4) * height, 0xcc);
        const auto argb = [](unsigned x, unsigned y) {
            const auto base = static_cast<uint8_t>(16 * y + 4 * x + 40);
            return std::array<uint8_t, 6>{base, uint8_t(base + 1), uint8_t(base + 2), uint8_t(base + 3), 0, 255};
        };
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x) {
                // 4 × 2 Morton tiles are pairs in x, pairs in y, then the next pair in x.
                const unsigned at = linear ? y * pitch + x * 4 : (width == 1 ? y : ((x & 1) + 2 * y + 4 * (x >> 1))) * 4;
                const auto pixel = argb(x, y);
                std::copy_n(pixel.begin(), 4, memory.begin() + at);
            }
        for (unsigned pattern = 0; pattern < 6 * 6 * 6 * 6; ++pattern) {
            unsigned digits = pattern, remap = 0;
            std::array<unsigned, 4> pick{};
            for (unsigned output = 0; output < 4; ++output) {
                const unsigned choice = digits % 6;
                digits /= 6;
                pick[(output + 3) % 4] = choice;
                const unsigned kind = choice < 4 ? 2 : choice - 4;
                remap |= kind << (8 + 2 * output);
                if (kind == 2) remap |= choice << (2 * output);
            }
            const auto texture = decode(unit(kA8R8G8B8 | (linear ? kLinear : 0), width, height, pitch, remap), memory);
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const auto pixel = argb(x, y);
                    CHECK(texel(texture, x, y) == (Rgba{pixel[pick[0]], pixel[pick[1]], pixel[pick[2]], pixel[pick[3]]}));
                }
        }
    };
    test(true, 3, 3);
    test(true, 7, 3);
    test(false, 4, 2);
    test(false, 8, 2);
    test(false, 1, 4);
    test(false, 1, 16);
}

void test_swizzled() {
    // Swizzled (no LN bit): the bits of x and y interleaved, x's first, the longer side's last on their own. Texel k in
    // memory has red k.
    std::vector<uint8_t> memory(4 * 8);
    for (uint8_t k = 0; k < 8; ++k) memory[4 * k + 1] = k;
    const Texels t = decode(unit(kA8R8G8B8, 4, 2, 0, kIdentity), memory);
    CHECK(texel(t, 1, 0)[0] == 1 && texel(t, 0, 1)[0] == 2 && texel(t, 1, 1)[0] == 3 && texel(t, 2, 0)[0] == 4 && texel(t, 3, 1)[0] == 7);
    const Texels tall = decode(unit(kA8R8G8B8, 2, 4, 0, kIdentity), memory);
    const Texels column = decode(unit(kA8R8G8B8, 1, 8, 0, kIdentity), memory);
    CHECK(texel(tall, 1, 2)[0] == 5 && texel(tall, 0, 3)[0] == 6);
    for (uint32_t y = 0; y < 8; ++y) CHECK(texel(column, 0, y)[0] == y);
}

// The layout the renderer decodes into its arena by: levels and faces one after the other, each w * h * 4 bytes; the
// texels decode_texels writes there the ones decode_texture gives; more levels than taken refused.
void test_texture_layout() {
    TextureUnit t = unit(kDxt1, 16, 8, 0, kIdentity);
    t.format = (t.format & 0xffffu) | (4u << 16);  // four levels: 16 by 8, 8 by 4, 4 by 2, 2 by 1
    const auto layout = rr7::texture_layout(t);
    CHECK(layout && layout->levels == 4 && layout->faces == 1);
    CHECK(layout && layout->bytes == (16 * 8 + 8 * 4 + 4 * 2 + 2 * 1) * 4);
    CHECK(layout && layout->level_offset[1] == 16 * 8 * 4 && layout->level_offset[3] == (16 * 8 + 8 * 4 + 4 * 2) * 4);
    std::vector<uint8_t> memory(256);
    for (size_t i = 0; i < memory.size(); ++i) memory[i] = static_cast<uint8_t>(i * 29 + 3);
    if (layout) {
        std::vector<uint8_t> into(layout->bytes, 0xcd);
        rr7::decode_texels(*layout, memory.data(), into.data());
        CHECK(into == decode(t, memory).rgba);
    }
    TextureUnit cube = unit(kA8R8G8B8, 4, 4, 0, kIdentity);
    cube.format |= 4;  // a cube map: six faces of one level
    const auto faces = rr7::texture_layout(cube);
    CHECK(faces && faces->faces == 6 && faces->bytes == 6 * 4 * 4 * 4 && faces->level_offset[5] == 5 * 4 * 4 * 4);
    TextureUnit compressed_cube = unit(kDxt1, 16, 16, 0, kIdentity);
    compressed_cube.format = (compressed_cube.format & 0xffffu) | (4u << 16) | 4;
    constexpr size_t cube_bytes = 5 * 256 + 176;
    CHECK(rr7::texture_extent(compressed_cube) == cube_bytes);
    compressed_cube.address = UINT32_MAX - static_cast<uint32_t>(cube_bytes) + 1;
    CHECK(rr7::texture_extent(compressed_cube) == cube_bytes);
    ++compressed_cube.address;
    CHECK(!rr7::texture_extent(compressed_cube));
    TextureUnit deep = unit(kA8R8G8B8, 4, 4, 0, kIdentity);
    deep.format = (deep.format & 0xffffu) | (17u << 16);
    CHECK(!rr7::texture_layout(deep));
    TextureUnit past_terminal = unit(kDxt1, 4, 2, 0, kIdentity);
    past_terminal.format = (past_terminal.format & 0xffffu) | (3u << 16);
    CHECK(rr7::texture_layout(past_terminal));
    past_terminal.format += 1u << 16;
    CHECK(!rr7::texture_layout(past_terminal));
    CHECK(rr7::texture_extent(unit(kDxt1, 4096, 1, 0, kIdentity)));
    CHECK(!rr7::texture_extent(unit(kDxt1, 4097, 1, 0, kIdentity)));
    CHECK(!rr7::texture_extent(unit(kDxt1, 1, 4097, 0, kIdentity)));
    CHECK(!rr7::decode_texture(t, nullptr));
    CHECK(!rr7::decode_texture_preview(t, nullptr));
}

// The texture pool's room in a block: aligned places, pieces given back joining their neighbours, a full block refusing.
void test_block_space() {
    rr7::BlockSpace b(1024);
    const auto x = b.take(100, 64), y = b.take(100, 256), z = b.take(600, 64);
    CHECK(x && *x == 0 && y && *y == 256 && z && *z == 384);
    CHECK(!b.take(200, 64));                    // (free: 100 to 256, 356 to 384, 984 to 1024: none holds 200 at 64)
    CHECK(b.free_bytes() == 1024 - 800);
    b.give(95, 10);  // overlaps the free piece after it
    b.give(255, 4);  // overlaps the free piece before it
    b.give(1000, 50);
    b.give(0, 0);
    CHECK(b.free_bytes() == 1024 - 800);
    b.give(*y, 100);
    b.give(*y, 100);
    CHECK(b.free_bytes() == 1024 - 700);
    const auto again = b.take(128, 128);        // (256 is free again: 128 bytes at 256)
    CHECK(again && *again == 128);
    b.give(*again, 128), b.give(*x, 100), b.give(*z, 600);
    CHECK(b.free_bytes() == 1024 && b.empty());
    const auto all = b.take(1024, 1024);        // (every piece joined into one)
    CHECK(all && *all == 0 && !b.take(1, 1));
    CHECK(!b.empty());
    CHECK(!b.take(0, 16) && !b.take(16, 3));    // (nothing, or an alignment no power of two)
}

// The same against a map of its bytes: whatever is taken and given back, no two pieces overlap, a place is refused only when
// no free piece holds it, and all of it is one piece again at the end.
void test_block_space_many() {
    constexpr uint64_t kSize = 4096;
    rr7::BlockSpace b(kSize);
    std::vector<uint8_t> used(kSize, 0);
    std::vector<std::pair<uint64_t, uint64_t>> held;
    uint32_t seed = 12345;
    const auto random = [&](uint32_t n) { return (seed = seed * 1664525u + 1013904223u) / 65536u % n; };
    bool right = true;
    for (int step = 0; step < 20000 && right; ++step) {
        if (held.empty() || random(100) < 55) {
            const uint64_t bytes = 1 + random(random(8) ? 60 : 700), alignment = uint64_t{1} << random(8);
            const auto at = b.take(bytes, alignment);
            if (at) {
                right = *at % alignment == 0 && *at + bytes <= kSize;
                for (uint64_t i = *at; right && i < *at + bytes; ++i) right = !used[i], used[i] = 1;
                held.emplace_back(*at, bytes);
            } else {
                for (uint64_t from = 0; right && from + bytes <= kSize; from += alignment)
                    right = std::find(used.begin() + static_cast<ptrdiff_t>(from), used.begin() + static_cast<ptrdiff_t>(from + bytes), 1) != used.begin() + static_cast<ptrdiff_t>(from + bytes);
            }
        } else {
            const size_t i = random(static_cast<uint32_t>(held.size()));
            b.give(held[i].first, held[i].second);
            std::fill_n(used.begin() + static_cast<ptrdiff_t>(held[i].first), held[i].second, uint8_t{0});
            held[i] = held.back(), held.pop_back();
        }
        if (step % 64 == 0) right = right && b.free_bytes() == static_cast<uint64_t>(std::count(used.begin(), used.end(), 0));
    }
    CHECK(right);
    for (const auto& [at, bytes] : held) b.give(at, bytes);
    CHECK(b.empty() && b.free_bytes() == kSize);
}

void test_surfaces_as_textures() {
    // A colour surface's pixels as its image holds them are a linear A8R8G8B8 texture's of the same bytes with the remap as
    // stored: the renderer copies one to the other on the GPU (texture_is_plain_argb), so the two orders must agree.
    std::vector<uint8_t> memory(4 * 16);
    for (size_t i = 0; i < memory.size(); ++i) memory[i] = static_cast<uint8_t>(i * 37 + 11);
    const Texels t = decode(unit(kA8R8G8B8 | kLinear, 16, 1, 64, kIdentity), memory);
    std::vector<uint8_t> image(memory.size()), back(memory.size());
    rr7::pixels_to_host(8, memory.data(), image.data(), 16);
    CHECK(image == t.rgba);
    rr7::pixels_to_guest(8, image.data(), back.data(), 16);
    CHECK(back == memory);
    // F_X32: a big-endian float, and back.
    const std::vector<uint8_t> one{0x3f, 0x80, 0x00, 0x00};
    std::vector<uint8_t> f(4), f_back(4);
    rr7::pixels_to_host(13, one.data(), f.data(), 1);
    float v = 0;
    std::memcpy(&v, f.data(), 4);
    CHECK(v == 1.0f);
    rr7::pixels_to_guest(13, f.data(), f_back.data(), 1);
    CHECK(f_back == one);
    // Four vector pixels and a scalar tail at an unaligned row offset, with untouched surrounding bytes.
    const std::vector<uint8_t> odd_row{0xab, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 0xab};
    const std::vector<uint8_t> odd_rgba{0xab, 2, 3, 4, 1, 6, 7, 8, 5, 10, 11, 12, 9, 14, 15, 16, 13, 18, 19, 20, 17, 0xab};
    const std::vector<uint8_t> odd_float{0xab, 4, 3, 2, 1, 8, 7, 6, 5, 12, 11, 10, 9, 16, 15, 14, 13, 20, 19, 18, 17, 0xab};
    std::vector<uint8_t> odd_host(odd_row.size(), 0xab), odd_back(odd_row.size(), 0xab);
    for (const unsigned format : {8u, 13u}) {
        rr7::pixels_to_host(format, odd_row.data() + 1, odd_host.data() + 1, 5);
        CHECK(odd_host == (format == 8 ? odd_rgba : odd_float));
        rr7::pixels_to_guest(format, odd_host.data() + 1, odd_back.data() + 1, 5);
        CHECK(odd_back == odd_row);
    }
    // Which textures take that path: only the remap as stored, linear, one level.
    CHECK(rr7::texture_is_plain_argb(unit(kA8R8G8B8 | kLinear, 16, 1, 64, kIdentity)));
    CHECK(!rr7::texture_is_plain_argb(unit(kA8R8G8B8 | kLinear, 16, 1, 64, 0xaa6c)));
    CHECK(!rr7::texture_is_plain_argb(unit(kA8R8G8B8 | kLinear, 16, 1, 64, 0xa1e4)));
    CHECK(!rr7::texture_is_plain_argb(unit(kA8R8G8B8, 16, 1, 64, kIdentity)));
    CHECK(!rr7::texture_is_plain_argb(unit(kR5G6B5 | kLinear, 16, 1, 64, kIdentity)));
    // A cube map of six such faces (the game's reflections, drawn a face at a time): each face's pitch times its height
    // apart, on 128 bytes (as texture_extent lays the faces out).
    TextureUnit cube = unit(kA8R8G8B8 | kLinear, 256, 256, 1024, kIdentity);
    cube.format |= 4;
    size_t face_bytes = 0;
    CHECK(!rr7::texture_is_plain_argb(cube));
    CHECK(rr7::texture_surface_faces(cube, &face_bytes) == 6 && face_bytes == 256u * 1024u);
    CHECK(rr7::texture_extent(cube) == 6u * 256u * 1024u);
    TextureUnit odd = unit(kA8R8G8B8 | kLinear, 5, 5, 20, kIdentity);
    odd.format |= 4;
    CHECK(rr7::texture_surface_faces(odd, &face_bytes) == 6 && face_bytes == 128u && rr7::texture_extent(odd) == 5u * 128u + 100u);
    CHECK(rr7::texture_surface_faces(unit(kA8R8G8B8 | kLinear, 16, 1, 64, kIdentity)) == 1);
    CHECK(rr7::texture_surface_faces(unit(kA8R8G8B8, 16, 1, 64, kIdentity)) == 0);
    TextureUnit invalid_surface = unit(kA8R8G8B8 | kLinear, 4, 4, 16, kIdentity);
    invalid_surface.address = UINT32_MAX - 15;
    face_bytes = 42;
    CHECK(!rr7::texture_surface_faces(invalid_surface, &face_bytes) && face_bytes == 42);
    invalid_surface.address = 0;
    invalid_surface.format &= ~3u;
    CHECK(!rr7::texture_surface_faces(invalid_surface, &face_bytes) && face_bytes == 42);
}

void test_format_word() {
    // The format byte's LN (0x20) is the linear layout and UN (0x40) unnormalised coordinates (refused); bits 8-12 the format.
    CHECK(rr7::texture_extent(unit(kA8R8G8B8 | kLinear, 4, 4, 16, kIdentity)) == 64u);
    CHECK(rr7::texture_extent(unit(kA8R8G8B8, 4, 4, 0, kIdentity)) == 64u);
    CHECK(!rr7::texture_extent(unit(kA8R8G8B8 | kLinear | 0x40, 4, 4, 16, kIdentity)));
    CHECK(!rr7::texture_extent(unit(0x9a /* W16_Z16_Y16_X16_FLOAT */, 4, 4, 0, kIdentity)));
    CHECK(rr7::texture_extent(unit(kDxt1, 8, 8, 0, kIdentity)) == 32u);
    // A sampler's fields: the filters, mip mode and wrap (wrap 1 to 4; filters 1 nearest, 2 linear, and min's mip modes).
    TextureUnit sampled = unit(kA8R8G8B8, 4, 4, 0, kIdentity);
    sampled.wrap = 0x030201, sampled.filter = (2u << 24) | (6u << 16);
    const auto fields = rr7::decode_sampler(sampled);
    CHECK(fields && fields->mag == 1 && fields->min == 1 && fields->mip == 2 && fields->wrap == (std::array<uint32_t, 3>{1, 2, 3}));
    sampled.wrap = 0x050505;
    CHECK(!rr7::decode_sampler(sampled));
}

void test_attributes() {
    // UB: bytes in memory order as x, y, z, w (a colour's R, G, B, A as stored), as fractions of 255.
    const uint8_t ub[] = {255, 0, 51, 102};
    float out[8] = {};
    CHECK(rr7::decode_attributes(4 | (4 << 4), ub, 4, 1, out));
    CHECK(out[0] == 1.0f && out[1] == 0.0f && out[2] == 51.0f / 255.0f && out[3] == 102.0f / 255.0f);
    // F, big-endian; two components, the rest 0 and 1.
    const uint8_t fl[] = {0x3f, 0x80, 0, 0, 0xc0, 0, 0, 0};
    CHECK(rr7::decode_attributes(2 | (2 << 4), fl, 8, 1, out));
    CHECK(out[0] == 1.0f && out[1] == -2.0f && out[2] == 0.0f && out[3] == 1.0f);
    // S1: signed 16-bit fractions of 32767, -32768 clamped to -1.
    const uint8_t s1[] = {0x7f, 0xff, 0x80, 0x00};
    CHECK(rr7::decode_attributes(1 | (2 << 4), s1, 4, 1, out));
    CHECK(out[0] == 1.0f && out[1] == -1.0f);
    // CMP (6) is not taken.
    CHECK(!rr7::decode_attributes(6 | (1 << 4), ub, 4, 1, out));
    // Formats with more than four components leave even a padded destination untouched.
    const uint8_t oversized[] = {11, 22, 33, 44, 55};
    std::array<float, 8> padded;
    padded.fill(3.0f);
    CHECK(!rr7::decode_attributes(7 | (5 << 4), oversized, 5, 1, padded.data()));
    CHECK(std::all_of(padded.begin(), padded.end(), [](float value) { return value == 3.0f; }));
    CHECK(rr7::vertex_source_span(2 | (3 << 4), 20, 2) == 32);  // trailing padding is outside the read
    CHECK(rr7::vertex_source_span(1 | (4 << 4), 0, 9) == 8);    // repeated vertex still reads its components
    CHECK(rr7::vertex_source_span(4 | (4 << 4), 2, 3) == 8);    // overlapping vertices cover the last component
    CHECK(rr7::vertex_source_span(2 | (3 << 4), 20, 0) == 0);
    // Halves.
    const uint8_t h[][2] = {{0x3c, 0x00}, {0xc0, 0x00}, {0x00, 0x01}, {0x7c, 0x00}, {0x7b, 0xff}};
    CHECK(rr7::half_float(h[0]) == 1.0f && rr7::half_float(h[1]) == -2.0f && rr7::half_float(h[2]) == std::ldexp(1.0f, -24));
    CHECK(std::isinf(rr7::half_float(h[3])) && rr7::half_float(h[4]) == 65504.0f);
    const uint8_t tiny_negative[]{0x80, 0x01}, negative_zero[]{0x80, 0x00};
    CHECK(rr7::half_float(tiny_negative) == -0x1p-24f);
    CHECK(rr7::half_float(negative_zero) == 0.0f && std::signbit(rr7::half_float(negative_zero)));
}

// An attribute in its own format (encode_attributes), read as the GPU reads its format (Vulkan's conversions: SNORM
// max(c / 32767, -1), UNORM c / 255, SCALED the number itself, floats as they are; components a format lacks 0, 0, 0, 1),
// must be the four floats decode_attributes makes of it, bit for bit, for every type and size.
void test_native_attributes() {
    const uint8_t colors[]{1, 2, 3, 4, 5, 6, 7, 8};
    std::array<uint8_t, 9> packed_colors{};
    packed_colors.back() = 99;
    rr7::encode_attributes(4 | (4 << 4), colors, 4, 2, packed_colors.data());
    CHECK(std::equal(std::begin(colors), std::end(colors), packed_colors.begin()) && packed_colors.back() == 99);
    constexpr uint32_t kVertices = 7, kStride = 20;
    uint8_t guest[kVertices * kStride];
    uint32_t seed = 12345;
    for (uint8_t& b : guest) seed = seed * 1103515245u + 12345u, b = static_cast<uint8_t>(seed >> 16);
    CHECK(!rr7::vertex_format_native(6 | 1 << 4) && !rr7::vertex_format_native(2) && !rr7::vertex_format_native(2 | 5 << 4) && !rr7::vertex_format_native(rr7::kVertexFloats));
    for (const uint32_t type : {1u, 2u, 3u, 4u, 5u, 7u})
        for (uint32_t size = 1; size <= 4; ++size) {
            const auto f = static_cast<uint8_t>(type | size << 4);
            CHECK(rr7::vertex_format_native(f));
            const uint32_t bytes = type == 2 ? 4 : type == 4 || type == 7 ? 1 : 2;
            const uint32_t given = bytes < 4 && size == 3 ? 4 : size;  // (three 8- or 16-bit components given as four)
            const uint32_t stride = rr7::native_stride(f);
            CHECK(stride % 4 == 0 && stride >= bytes * given && stride < bytes * given + 4);
            std::vector<uint8_t> native(size_t{kVertices} * stride);
            rr7::encode_attributes(f, guest, kStride, kVertices, native.data());
            if (given == size && stride == bytes * size) {
                std::vector<uint8_t> packed(native.size()), packed_native(native.size());
                for (uint32_t v = 0; v < kVertices; ++v)
                    std::memcpy(packed.data() + size_t{v} * stride, guest + size_t{v} * kStride, stride);
                rr7::encode_attributes(f, packed.data(), stride, kVertices, packed_native.data());
                CHECK(packed_native == native);
            }
            float floats[kVertices * 4];
            CHECK(rr7::decode_attributes(type | size << 4, guest, kStride, kVertices, floats));
            for (uint32_t v = 0; v < kVertices; ++v) {
                const uint8_t* p = native.data() + size_t{v} * stride;
                float read[4] = {0, 0, 0, 1};
                for (uint32_t c = 0; c < given; ++c) {
                    const uint8_t* q = p + bytes * c;
                    int16_t s16;
                    std::memcpy(&s16, q, 2);
                    switch (type) {
                    case 1: read[c] = std::max(-1.0f, static_cast<float>(s16) / 32767.0f); break;
                    case 2: std::memcpy(&read[c], q, 4); break;
                    case 3: {
                        const uint8_t big[2] = {q[1], q[0]};
                        read[c] = rr7::half_float(big);
                        break;
                    }
                    case 4: read[c] = static_cast<float>(q[0]) / 255.0f; break;
                    case 5: read[c] = static_cast<float>(s16); break;
                    default: read[c] = static_cast<float>(q[0]); break;
                    }
                }
                if (std::memcmp(read, floats + 4 * v, sizeof read) != 0) {
                    std::fprintf(stderr, "type %u size %u vertex %u: read %g %g %g %g, decoded %g %g %g %g\n", type, size, v, read[0], read[1], read[2], read[3], floats[4 * v],
                                 floats[4 * v + 1], floats[4 * v + 2], floats[4 * v + 3]);
                    ++failures;
                }
            }
        }
}

void test_depth() {
    // Every 24-bit depth comes back as it went, as a float or as itself.
    bool all = true;
    for (uint32_t d = 0; d < (1u << 24); d += 97) all = all && rr7::depth_to_guest(rr7::depth_to_host(d, false), false) == d;
    CHECK(all);
    CHECK(rr7::depth_to_guest(rr7::depth_to_host(0xffffff, false), false) == 0xffffff);
    CHECK(rr7::depth_to_host(0x123456, true) == 0x123456 && rr7::depth_to_guest(0xab123456u, true) == 0x123456);
    const uint8_t guest[]{0xee, 0,0,0,0x12, 0x12,0x34,0x56,0x23, 0xff,0xff,0xff,0x34, 0,0,1,0x45, 0x80,0,0,0x56};
    constexpr std::array<uint32_t, 5> expected_depth{0, 0x123456, 0xffffff, 1, 0x800000};
    for (const bool unorm : {false, true}) {
        std::array<uint32_t, 6> depth{};
        std::array<uint8_t, 6> stencil{};
        depth.back() = 0xa5a5a5a5;
        stencil.back() = 0xa5;
        rr7::depth_row_to_host(guest + 1, depth.data(), stencil.data(), expected_depth.size(), unorm);
        for (size_t i = 0; i < expected_depth.size(); ++i) {
            CHECK(depth[i] == rr7::depth_to_host(expected_depth[i], unorm));
            CHECK(stencil[i] == guest[4 * (i + 1)]);
        }
        CHECK(depth.back() == 0xa5a5a5a5 && stencil.back() == 0xa5);
        std::array<uint8_t, sizeof guest + 1> roundtrip;
        roundtrip.fill(0xa5);
        rr7::depth_row_to_guest(depth.data(), stencil.data(), roundtrip.data() + 1, expected_depth.size(), unorm);
        CHECK(std::equal(std::begin(guest) + 1, std::end(guest), roundtrip.begin() + 1));
        CHECK(roundtrip.front() == 0xa5 && roundtrip.back() == 0xa5);
    }
}


using Indices = std::vector<uint32_t>;
Indices iota(uint32_t n) {
    Indices v(n);
    for (uint32_t i = 0; i < n; ++i) v[i] = i;
    return v;
}

void test_assembly() {
    using rr7::assemble, rr7::Provoking, rr7::Topology, rr7::kRestart;
    Indices made;
    // What Vulkan has is drawn as it is: triangles, strips, lines, points.
    {
        const Indices order = iota(6);
        const auto a = assemble(5, order, false, Provoking::any, made);
        CHECK(a && a->topology == Topology::triangles && !a->indexed && !a->made);
        const auto strip = assemble(6, order, true, Provoking::any, made);
        CHECK(strip && strip->topology == Topology::triangle_strip && strip->indexed && !strip->made);
    }
    // Quads, quad strips, fans and polygons as triangles: (a, b, c), (a, c, d); (v, v + 1, v + 3), (v, v + 3, v + 2); about the first.
    {
        const auto q = assemble(8, iota(8), false, Provoking::any, made);
        CHECK(q && q->topology == Topology::triangles && q->indexed && q->made && made == (Indices{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7}));
        CHECK(assemble(9, iota(6), false, Provoking::any, made) && made == (Indices{0, 1, 3, 0, 3, 2, 2, 3, 5, 2, 5, 4}));
        CHECK(assemble(7, iota(5), false, Provoking::any, made) && made == (Indices{0, 1, 2, 0, 2, 3, 0, 3, 4}));
        CHECK(assemble(10, iota(5), false, Provoking::any, made) && made == (Indices{0, 1, 2, 0, 2, 3, 0, 3, 4}));
    }
    // Primitive restart: a strip drawn as it is with Vulkan's; anything else each piece its own primitive in a list, a strip
    // made one when flat (its triangles keeping their alternate windings).
    {
        const Indices order{0, 1, 2, 3, kRestart, 4, 5, 6};
        const auto a = assemble(6, order, true, Provoking::any, made);
        const auto with_known_restart = assemble(6, order, true, Provoking::any, made, true);
        CHECK(with_known_restart && with_known_restart->restart && !with_known_restart->made);
        CHECK(a && a->topology == Topology::triangle_strip && !a->made && a->restart && made.empty());
        const auto flat = assemble(6, order, true, Provoking::first, made);
        CHECK(flat && flat->topology == Topology::triangles && flat->made && !flat->restart && made == (Indices{0, 1, 2, 1, 3, 2, 4, 5, 6}));
        // Pieces too short for a triangle make nothing (and never hand the GPU a restart index).
        const auto none = assemble(5, Indices{0, 1, kRestart, 2}, true, Provoking::any, made);
        CHECK(none && none->made && made.empty());
        // A line strip as a triangle strip; points with restarts: a list.
        const auto lines = assemble(4, Indices{0, 1, 2, kRestart, 3, 4}, true, Provoking::any, made);
        CHECK(lines && lines->topology == Topology::line_strip && lines->restart && !lines->made);
        const auto points = assemble(1, Indices{0, kRestart, 1}, true, Provoking::any, made);
        CHECK(points && points->topology == Topology::points && made == (Indices{0, 1}));
    }
    // Told there is no restart (gather_draw found none): the same lists, the order not searched.
    {
        Indices with;
        CHECK(assemble(8, iota(8), true, Provoking::any, with) && assemble(8, iota(8), true, Provoking::any, made, false) && made == with);
        CHECK(assemble(6, iota(5), true, Provoking::last, with) && assemble(6, iota(5), true, Provoking::last, made, false) && made == with);
        const auto strip = assemble(6, iota(5), true, Provoking::any, made, false);
        CHECK(strip && strip->topology == Topology::triangle_strip && !strip->made);
    }
    // A loop closes each run of vertices, and the closing edge uses the same flat-shading rule.
    {
        const auto loop = assemble(3, iota(4), false, Provoking::any, made);
        CHECK(loop && loop->topology == Topology::lines && loop->indexed && loop->made && !loop->restart);
        CHECK(made == (Indices{0, 1, 1, 2, 2, 3, 3, 0}));
        const Indices split{8, 13, 21, kRestart, 34, kRestart, kRestart, 55, 89, kRestart};
        CHECK(assemble(3, split, true, Provoking::first, made) && made == (Indices{8, 13, 13, 21, 21, 8, 55, 89, 89, 55}));
        CHECK(assemble(3, split, true, Provoking::last, made) && made == (Indices{13, 8, 21, 13, 8, 21, 89, 55, 55, 89}));
        CHECK(assemble(3, iota(1), false, Provoking::any, made) && made.empty());
    }
    CHECK(!assemble(11, iota(4), false, Provoking::any, made));
}

void test_rasterisation() {
    using rr7::PolygonMode, rr7::PolygonState, rr7::rasterisation;
    PolygonState s;
    s.offset_fill = true;
    // Filled (0 as the system leaves it, or FILL): polygon offset is the fill enable's.
    auto r = rasterisation(5, s);
    CHECK(r && r->mode == PolygonMode::fill && r->depth_bias);
    // Both faces as lines: the line enable's.
    s.front_mode = s.back_mode = 0x1b01;
    r = rasterisation(6, s);
    CHECK(r && r->mode == PolygonMode::line && !r->depth_bias);
    s.offset_line = true;
    CHECK(rasterisation(6, s) && rasterisation(6, s)->depth_bias);
    // Points and lines aren't polygons.
    r = rasterisation(2, s);
    CHECK(r && r->mode == PolygonMode::fill && !r->depth_bias);
    // Faces in different modes: refused while both are drawn, the drawn one's when the other is culled.
    s.front_mode = 0x1b00, s.back_mode = 0x1b02;
    CHECK(!rasterisation(5, s));
    s.cull = true, s.cull_face = 0x405;
    r = rasterisation(5, s);
    CHECK(r && r->mode == PolygonMode::point);
    s.cull_face = 0x404;
    r = rasterisation(5, s);
    CHECK(r && r->mode == PolygonMode::fill && r->depth_bias);
    // Quads and polygons as lines or points (they would be drawn as triangles), and lines with the edge flag off.
    s.cull = false, s.front_mode = s.back_mode = 0x1b01;
    CHECK(!rasterisation(8, s) && !rasterisation(10, s) && rasterisation(7, s));
    s.edge_flag = false;
    CHECK(!rasterisation(5, s));
    // A mode that isn't one.
    s.front_mode = s.back_mode = 0x1b03;
    CHECK(!rasterisation(5, s));
}

void test_window() {
    rr7::Draw d;
    d.color.width = 100, d.color.height = 50;
    d.viewport_scale = {50, 25, 0.5f, 0}, d.viewport_offset = {50, 25, 0.5f, 0};
    d.scissor_width = 100, d.scissor_height = 50, d.window_height = 50;
    // A viewport covering the surface: clip x = x / 50 - 1 + ..., as the vertex programs take it.
    rr7::WindowMapping w = rr7::window_mapping(d);
    CHECK(w.push[0] == 1.0f && w.push[1] == 1.0f && w.push[2] == 0.0f && w.push[3] == 0.0f && w.push[4] == 0.5f && w.push[5] == 0.5f);
    CHECK(w.x0 == 0 && w.y0 == 0 && w.x1 == 100 && w.y1 == 50);
    // The window offset moves the viewport and the scissor alike, the scissor clipped to the surface.
    d.window_offset_x = 10, d.window_offset_y = 4;
    w = rr7::window_mapping(d);
    CHECK(std::abs(w.push[2] - 0.2f) < 1e-6f && std::abs(w.push[3] - 0.16f) < 1e-6f);
    CHECK(w.x0 == 10 && w.y0 == 4 && w.x1 == 100 && w.y1 == 50);
    // Window y up from the bottom: the scissor's rows counted from the window's top, then moved.
    d.origin_bottom = true, d.scissor_height = 20;
    w = rr7::window_mapping(d);
    CHECK(w.y0 == 34 && w.y1 == 50 && w.push[1] == -1.0f);
    // A scissor wholly off the surface is empty.
    d.origin_bottom = false, d.window_offset_x = 0, d.scissor_x = 200, d.scissor_width = 10;
    w = rr7::window_mapping(d);
    CHECK(w.x0 == 200 && w.x1 == 200);
}

void test_depth_range() {
    rr7::Draw d;
    d.color.width = 100, d.color.height = 50;
    d.scissor_width = 100, d.scissor_height = 50, d.window_height = 50;
    // cellGcmSetViewport's default: z scale and offset 0.5 over a range of [0, 1], as before.
    d.viewport_scale = {50, 25, 0.5f, 0}, d.viewport_offset = {50, 25, 0.5f, 0};
    rr7::WindowMapping w = rr7::window_mapping(d);
    CHECK(w.depth_min == 0.0f && w.depth_max == 1.0f && w.push[4] == 0.5f && w.push[5] == 0.5f);
    // A range never set (both 0) and an empty one: taken as [0, 1].
    d.clip_min = d.clip_max = 0.0f;
    w = rr7::window_mapping(d);
    CHECK(w.depth_min == 0.0f && w.depth_max == 1.0f && w.push[4] == 0.5f && w.push[5] == 0.5f);
    // A range of [0.25, 0.75] with the frustum mapped into it (scale 0.25, offset 0.5): Vulkan's viewport takes the range,
    // and clip_z maps window z over it to [0, 1], so a vertex at the near plane (z/w -1) lands on window z 0.25 and one
    // at the far plane on 0.75, and nothing beyond them is drawn past the range (clipped at 0 and 1 of clip_z).
    d.clip_min = 0.25f, d.clip_max = 0.75f;
    d.viewport_scale[2] = 0.25f, d.viewport_offset[2] = 0.5f;
    w = rr7::window_mapping(d);
    CHECK(w.depth_min == 0.25f && w.depth_max == 0.75f);
    const auto window_z = [&](float ndc) { return w.depth_min + (ndc * w.push[4] + w.push[5]) * (w.depth_max - w.depth_min); };
    CHECK(std::abs(window_z(-1.0f) - 0.25f) < 1e-6f && std::abs(window_z(1.0f) - 0.75f) < 1e-6f && std::abs(window_z(0.0f) - 0.5f) < 1e-6f);
    CHECK(std::abs((-1.0f * w.push[4] + w.push[5]) - 0.0f) < 1e-6f && std::abs((1.0f * w.push[4] + w.push[5]) - 1.0f) < 1e-6f);
    // A range past [0, 1] is clamped to it (Vulkan's viewport takes no more without an extension); NaN is ignored.
    d.clip_min = -1.0f, d.clip_max = 2.0f, d.viewport_scale[2] = 0.5f, d.viewport_offset[2] = 0.5f;
    w = rr7::window_mapping(d);
    CHECK(w.depth_min == 0.0f && w.depth_max == 1.0f && w.push[4] == 0.5f && w.push[5] == 0.5f);
    d.clip_min = std::nanf(""), d.clip_max = 0.5f;
    w = rr7::window_mapping(d);
    CHECK(w.depth_min == 0.0f && w.depth_max == 1.0f);
}

void test_logic_op() {
    // OpenGL's CLEAR to SET are Vulkan's VkLogicOp in the same order: COPY 0x1503 is 3, XOR 0x1506 6, SET 0x150F 15.
    CHECK(rr7::logic_op(0x1500) == 0u && rr7::logic_op(0x1503) == 3u && rr7::logic_op(0x1506) == 6u && rr7::logic_op(0x150f) == 15u);
    CHECK(!rr7::logic_op(0x14ff) && !rr7::logic_op(0x1510) && !rr7::logic_op(0));
}

// A triangle that is the other's vertices in the same cyclic order: the same winding.
bool same_winding(const uint32_t* a, const uint32_t* b) {
    for (unsigned r = 0; r < 3; ++r)
        if (a[0] == b[r] && a[1] == b[(r + 1) % 3] && a[2] == b[(r + 2) % 3]) return true;
    return false;
}

void test_provoking() {
    using rr7::assemble, rr7::Provoking, rr7::Topology;
    Indices made;
    // OpenGL's last-vertex convention (SET_FLAT_SHADE_OP 0): each primitive's last vertex first, its winding kept.
    CHECK(assemble(5, iota(6), false, Provoking::last, made) && made == (Indices{2, 0, 1, 5, 3, 4}));
    CHECK(assemble(6, iota(5), false, Provoking::last, made) && made == (Indices{2, 0, 1, 3, 2, 1, 4, 2, 3}));
    CHECK(assemble(7, iota(4), false, Provoking::last, made) && made == (Indices{2, 0, 1, 3, 0, 2}));
    CHECK(assemble(8, iota(4), false, Provoking::last, made) && made == (Indices{3, 0, 1, 3, 1, 2}));
    CHECK(assemble(9, iota(4), false, Provoking::last, made) && made == (Indices{3, 2, 0, 3, 0, 1}));
    CHECK(assemble(10, iota(4), false, Provoking::last, made) && made == (Indices{0, 1, 2, 0, 2, 3}));  // a polygon's is its first
    const auto lines = assemble(2, iota(4), false, Provoking::last, made);
    CHECK(lines && lines->topology == Topology::lines && made == (Indices{1, 0, 3, 2}));
    const auto strip = assemble(4, iota(3), false, Provoking::last, made);
    CHECK(strip && strip->topology == Topology::lines && made == (Indices{1, 0, 2, 1}));
    // The first-vertex convention (1): a strip's triangle's first, a fan triangle's second, a quad's first.
    CHECK(assemble(6, iota(5), false, Provoking::first, made) && made == (Indices{0, 1, 2, 1, 3, 2, 2, 3, 4}));
    CHECK(assemble(7, iota(4), false, Provoking::first, made) && made == (Indices{1, 2, 0, 2, 3, 0}));
    CHECK(assemble(8, iota(4), false, Provoking::first, made) && made == (Indices{0, 1, 2, 0, 2, 3}));
    // Over longer strips and fans, either way, every triangle keeps the winding the smooth one has.
    for (const uint32_t primitive : {5u, 6u, 7u})
        for (const Provoking p : {Provoking::first, Provoking::last}) {
            Indices smooth;
            CHECK(assemble(primitive, iota(14), false, Provoking::any, smooth));
            if (smooth.empty())  // (drawn as they are: made here as Vulkan takes them, a strip's triangle v (v - 2, v - 1, v) or, odd, (v - 1, v - 2, v))
                for (uint32_t v = 2; v < 14; ++v) {
                    if (primitive == 5 && v % 3 != 2) continue;
                    if (primitive == 5 || v % 2 == 0) smooth.insert(smooth.end(), {v - 2, v - 1, v});
                    else smooth.insert(smooth.end(), {v - 1, v - 2, v});
                }
            CHECK(assemble(primitive, iota(14), false, p, made) && made.size() == smooth.size());
            bool kept = made.size() == smooth.size();
            for (size_t t = 0; kept && t + 3 <= made.size(); t += 3) kept = same_winding(&made[t], &smooth[t]);
            CHECK(kept);
        }
    // With restarts, each piece's own.
    CHECK(assemble(5, Indices{0, 1, 2, rr7::kRestart, 3, 4, 5}, true, Provoking::last, made) && made == (Indices{2, 0, 1, 5, 3, 4}));
}

// The indices read with vector code (read_indices) as the plain loop reads them: every count to 40 and some longer, both
// sizes, restarts on and off, at every byte alignment, over random values and values near the edges.
void test_read_indices() {
    uint64_t seed = 0x243f6a8885a308d3ull;
    const auto next = [&] { return seed = seed * 6364136223846793005ull + 1442695040888963407ull, static_cast<uint32_t>(seed >> 32); };
    std::vector<uint8_t> bytes(4 * 600 + 16);
    std::vector<uint32_t> fast(600), plain(600);
    int differ = 0;
    for (uint32_t count : {0u, 1u, 3u, 4u, 5u, 7u, 8u, 9u, 15u, 16u, 17u, 31u, 33u, 40u, 255u, 600u})
        for (const bool sixteen : {true, false})
            for (const bool restart : {false, true})
                for (unsigned shift = 0; shift < 4; ++shift)
                    for (unsigned kind = 0; kind < 4; ++kind) {
                        const uint32_t restart_index = kind == 3 ? 0x7fffffffu : sixteen ? 0xffffu : 0xffffffffu;
                        for (uint8_t& b : bytes) b = static_cast<uint8_t>(next());
                        for (uint32_t i = 0; i < count; ++i) {
                            uint32_t v = next();
                            if (kind == 1) v = (next() & 3) == 0 ? restart_index : v;  // (restarts among them)
                            if (kind == 2) v = (next() & 1) ? 0x80000000u + (next() & 3) : 0x7ffffffeu + (next() & 3);  // (near the sign bit)
                            if (kind == 3) v = (next() & 1) ? restart_index : 0xffffffffu - (next() & 7);
                            if (sixteen) v &= 0xffff;
                            uint8_t* at = bytes.data() + shift + (sixteen ? 2 : 4) * size_t{i};
                            if (sixteen) at[0] = static_cast<uint8_t>(v >> 8), at[1] = static_cast<uint8_t>(v);
                            else at[0] = static_cast<uint8_t>(v >> 24), at[1] = static_cast<uint8_t>(v >> 16), at[2] = static_cast<uint8_t>(v >> 8), at[3] = static_cast<uint8_t>(v);
                        }
                        const rr7::IndexRange a = rr7::read_indices(fast.data(), bytes.data() + shift, count, sixteen, restart, restart_index);
                        const rr7::IndexRange b = rr7::read_indices_plain(plain.data(), bytes.data() + shift, count, sixteen, restart, restart_index);
                        if (a.lowest != b.lowest || a.highest != b.highest || a.restarts != b.restarts ||
                            !std::equal(fast.begin(), fast.begin() + count, plain.begin()))
                            ++differ;
                    }
    CHECK(differ == 0);
    // The plain loop's own answer, by hand: restarts made kRestart and left out of the range.
    const uint8_t sample[] = {0x00, 0x05, 0xff, 0xff, 0x00, 0x02, 0x01, 0x00};
    std::array<uint32_t, 4> out{};
    const rr7::IndexRange r = rr7::read_indices(out.data(), sample, 4, true, true, 0xffff);
    CHECK(r.lowest == 2 && r.highest == 0x100 && r.restarts && out == (std::array<uint32_t, 4>{5, rr7::kRestart, 2, 0x100}));
    const rr7::IndexRange none = rr7::read_indices(out.data(), sample + 2, 1, true, true, 0xffff);
    CHECK(none.lowest > none.highest);
    std::array<uint8_t, 16> end_indices;
    end_indices.fill(0xff);
    std::array<uint32_t, 8> end_out{};
    const auto all_max = rr7::read_indices(end_out.data(), end_indices.data(), 8, true, true, UINT32_MAX);
    CHECK(all_max.lowest == UINT16_MAX && all_max.highest == UINT16_MAX && !all_max.restarts);
    CHECK(std::ranges::all_of(end_out, [](uint32_t v) { return v == UINT16_MAX; }));
    const auto all_restart = rr7::read_indices(end_out.data(), end_indices.data(), 8, true, true, UINT16_MAX);
    CHECK(all_restart.lowest > all_restart.highest && all_restart.restarts);
    CHECK(std::ranges::all_of(end_out, [](uint32_t v) { return v == rr7::kRestart; }));
    end_indices[0] = 0x90;
    const auto mixed = rr7::read_indices(end_out.data(), end_indices.data(), 8, true, true, UINT16_MAX);
    CHECK(mixed.lowest == 0x90ff && mixed.highest == 0x90ff && mixed.restarts);
    constexpr std::array<uint8_t, 16> wide_indices{0xff,0xff,0xff,0xfc, 0xff,0xff,0xff,0xff, 0,0,0,7, 0xff,0xff,0xff,0xfd};
    std::array<uint32_t, 4> rebased{};
    const auto wide = rr7::read_indices(rebased.data(), wide_indices.data(), 4, false, true, 7);
    CHECK(wide.restarts && wide.lowest == 0xfffffffcu && wide.highest == UINT32_MAX);
    rr7::rebase_indices_with_max(rebased, wide_indices.data(), wide.lowest, 7);
    CHECK(rebased == (std::array<uint32_t, 4>{0, 3, rr7::kRestart, 1}));
}

void test_shader_program_key() {
    std::array<uint8_t, 83> program{};
    for (size_t i = 0; i < program.size(); ++i) program[i] = static_cast<uint8_t>(37 * i);
    program[5] = 2;                         // inline constant at [16, 32)
    program[32 + 5] = 2;
    program[32 + 10] = 0x80;                // a branch, which does not consume a constant
    program[48 + 9] = 2;                    // inline constant at [64, 80)
    const auto reference = [](std::span<const uint8_t> bytes) {
        uint64_t key = 0xcbf29ce484222325ull;
        for (const uint8_t byte : bytes) key = (key ^ byte) * 0x100000001b3ull;
        return key;
    };
    CHECK(rr7::shader_program_key(program, true) == reference(program));
    auto masked = program;
    std::fill_n(masked.begin() + 16, 16, uint8_t{0});
    CHECK(rr7::shader_program_key(std::span(program).first(70), false) == reference(std::span(masked).first(70)));
    std::fill_n(masked.begin() + 64, 16, uint8_t{0});
    CHECK(rr7::shader_program_key(program, false) == reference(masked));
}

void test_vertex_constant_packets() {
    struct Acts {
        bool trace = false;
        void draw(uint32_t, uint32_t, bool, uint32_t) {}
        void inline_word(uint32_t, uint32_t, uint32_t) {}
        void method(uint32_t, uint32_t, uint32_t) {}
    } acts;
    constexpr std::array<uint32_t, 7> words{
        0x80000000u, 0x7f800000u, 0x7fc01234u, 0xffc04321u, 0x00000001u, 0x3f800000u, 0x80000001u,
    };
    std::array<uint8_t, 1 + words.size() * 4> packed{};
    for (size_t i = 0; i < words.size(); ++i)
        for (unsigned j = 0; j < 4; ++j)
            packed[1 + 4 * i + j] = static_cast<uint8_t>(words[i] >> (24 - 8 * j));
    for (const bool same : {false, true}) {
        rr7::RsxState s;
        s.constants.fill(2.0f);
        s.constant_at = 3;
        rr7::run_command(s, 0x1f00, static_cast<uint32_t>(words.size()), same, packed.data() + 1, 0, acts);
        CHECK(s.constant_at == 3 + words.size() && s.constants_version == words.size());
        CHECK(s.constants[2] == 2.0f && s.constants[3 + words.size()] == 2.0f);
        for (size_t i = 0; i < words.size(); ++i)
            CHECK(std::bit_cast<uint32_t>(s.constants[3 + i]) == words[i]);
    }
}

// SET_BEGIN_END's ranges (#14): a primitive longer than a method's 256 comes as ranges that follow on, one draw of them all
// (a strip drawn a range at a time lost the two triangles across each join: holes in the scenery); ranges that don't follow
// on, or that switch between indices and arrays, stay draws of their own.
void test_draw_ranges() {
    struct Drawn {
        uint32_t first, count;
        bool indexed;
        bool operator==(const Drawn&) const = default;
    };
    struct Acts {
        bool trace = false;
        std::vector<Drawn> drawn;
        void draw(uint32_t first, uint32_t count, bool indexed, uint32_t) { drawn.push_back({first, count, indexed}); }
        void inline_word(uint32_t, uint32_t, uint32_t) {}
        void method(uint32_t, uint32_t, uint32_t) {}
    };
    const auto range = [](uint32_t first, uint32_t count) { return ((count - 1) << 24) | first; };
    // A command's arguments, as the RSX reads them (big-endian), all to one method.
    const auto command = [](rr7::RsxState& s, Acts& acts, uint32_t method, std::initializer_list<uint32_t> args) {
        std::vector<uint8_t> bytes;
        for (const uint32_t a : args) bytes.insert(bytes.end(), {static_cast<uint8_t>(a >> 24), static_cast<uint8_t>(a >> 16), static_cast<uint8_t>(a >> 8), static_cast<uint8_t>(a)});
        rr7::run_command(s, method, static_cast<uint32_t>(args.size()), true, bytes.data(), 0, acts);
    };
    {  // a strip of 600 indices from 10: 256, 256 and 88, in one command as libgcm writes them
        rr7::RsxState s;
        Acts acts;
        rr7::run_method(s, 0x1808, 6, 0, acts);
        command(s, acts, 0x1824, {range(10, 256), range(266, 256), range(522, 88)});
        rr7::run_method(s, 0x1808, 0, 0, acts);
        CHECK(acts.drawn == (std::vector<Drawn>{{10, 600, true}}));
        CHECK(s.primitive == 0 && s.ranges.empty());
    }
    {  // the same of arrays, one method at a time; then the next primitive begins afresh
        rr7::RsxState s;
        Acts acts;
        rr7::run_method(s, 0x1808, 5, 0, acts);
        for (const uint32_t r : {range(0, 256), range(256, 256), range(512, 1)}) rr7::run_method(s, 0x1814, r, 0, acts);
        rr7::run_method(s, 0x1808, 0, 0, acts);
        rr7::run_method(s, 0x1808, 5, 0, acts);
        rr7::run_method(s, 0x1814, range(513, 3), 0, acts);
        rr7::run_method(s, 0x1808, 0, 0, acts);
        CHECK(acts.drawn == (std::vector<Drawn>{{0, 513, false}, {513, 3, false}}));
    }
    {  // ranges apart, or arrays after indices: draws of their own
        rr7::RsxState s;
        Acts acts;
        rr7::run_method(s, 0x1808, 6, 0, acts);
        command(s, acts, 0x1824, {range(0, 4), range(8, 4), range(12, 4)});
        rr7::run_method(s, 0x1814, range(16, 4), 0, acts);
        rr7::run_method(s, 0x1808, 0, 0, acts);
        CHECK(acts.drawn == (std::vector<Drawn>{{0, 4, true}, {8, 8, true}, {16, 4, false}}));
    }
}

// Halfway between two frames (turns.hpp): a wheel keeps its size, seen through a camera and a lens, whichever way it is scaled;
// what isn't a turn is left alone.
using Matrix4 = std::array<double, 16>;  // by rows

Matrix4 product(const Matrix4& a, const Matrix4& b) {
    Matrix4 m{};
    for (size_t i = 0; i < 4; ++i)
        for (size_t j = 0; j < 4; ++j)
            for (size_t k = 0; k < 4; ++k) m[4 * i + j] += a[4 * i + k] * b[4 * k + j];
    return m;
}

std::array<float, 16> columns(const Matrix4& m) {
    std::array<float, 16> c{};
    for (size_t i = 0; i < 16; ++i) c[4 * (i % 4) + i / 4] = static_cast<float>(m[i]);
    return c;
}

Matrix4 spin(double degrees) {  // about x, a wheel's axle
    const double a = degrees * 3.14159265358979 / 180, c = std::cos(a), s = std::sin(a);
    return {1, 0, 0, 0, 0, c, -s, 0, 0, s, c, 0, 0, 0, 0, 1};
}

void test_interpolation_cadence() {
    rr7::InterpolationCadence cadence;
    CHECK(cadence.next(60).count == 0);
    const auto at_120 = cadence.next(120);
    CHECK(at_120.count == 1 && at_120.phases[0] == 0.5f);
    const auto first_90 = cadence.next(90), second_90 = cadence.next(90);
    CHECK(first_90.count == 1 && std::fabs(first_90.phases[0] - 2.0f / 3.0f) < 1e-5f);
    CHECK(second_90.count == 1 && std::fabs(second_90.phases[0] - 1.0f / 3.0f) < 1e-5f);
    for (const int rate : {90, 120, 144, 165, 240}) {
        cadence.reset();
        int rendered = 0;
        double previous = 0.0;
        for (int frame_number = 0; frame_number < 60; ++frame_number) {
            const auto samples = cadence.next(rate);
            for (size_t i = 0; i < samples.count; ++i) {
                const double at = frame_number + double(samples.phases[i]);
                CHECK(samples.phases[i] > 0 && samples.phases[i] < 1 && at > previous);
                CHECK(std::fabs(at * rate / 60.0 - std::round(at * rate / 60.0)) < 1e-4);
                previous = at;
                ++rendered;
            }
        }
        CHECK(rendered > 0 && rendered < rate);
    }
    CHECK(cadence.next(1000).count == 3);
    CHECK(cadence.next(0).count == 0);
    CHECK(cadence.next(120).phases[0] == .5f);
}

// When the pictures are shown: from one refresh of the display to the next the motion goes on by the same step, wherever
// between two flips the refreshes fall.
void test_picture_schedule() {
    using Schedule = rr7::PictureSchedule<double>;  // (a picture: the moment it shows, in the game's frames)
    const Schedule::Clock::time_point start{};
    const auto period = std::chrono::duration_cast<Schedule::Clock::duration>(std::chrono::nanoseconds(16'666'667));
    CHECK(rr7::InterpolationCadence::lead(120) == 0.5f && rr7::InterpolationCadence::lead(119.88) == 0.5f && rr7::InterpolationCadence::lead(240) == 0.25f);
    for (const int rate : {75, 90, 120, 144, 165, 240}) {
        const double step = 60.0 / rate, lead = double{rr7::InterpolationCadence::lead(rate)};
        for (const double offset : {0.1, 0.37, 0.5, 0.83}) {
            rr7::InterpolationCadence cadence;
            Schedule schedule;
            double shown = -1, before = -1;
            int refresh = 0, uneven = 0;
            const auto refreshes_until = [&](double end) {
                for (; (refresh + offset) * step < end; ++refresh) {
                    schedule.take_due(start + std::chrono::duration_cast<Schedule::Clock::duration>(period * ((refresh + offset) * step)), [&](double at) { shown = at; });
                    if (refresh > rate / 10 && std::fabs(shown - before - step) > 1e-4) ++uneven;
                    before = shown;
                }
            };
            for (int flip = 0; flip < 60; ++flip) {
                refreshes_until(flip);
                const auto samples = cadence.next(rate);
                const auto now = start + period * flip;
                for (size_t i = 0; i < samples.count; ++i) schedule.add(flip + double(samples.phases[i]), now, period, double(samples.phases[i]), lead);
                if (samples.native) schedule.add(flip + 1.0, now, period, 1.0, lead);
            }
            if (uneven) std::fprintf(stderr, "%d Hz, refreshes at %.2f: %d uneven steps\n", rate, offset, uneven);
            CHECK(uneven == 0);
        }
    }
}

// The pictures between the game's, fewer where the game is late with them all.
void test_interpolation_ease() {
    rr7::InterpolationEase ease;
    const auto seconds = [&](double hz, double flips, int n, bool film = false) {
        double rate = 0;
        for (int k = 0; k < n; ++k) rate = ease.next(hz, flips, film);
        return rate;
    };
    CHECK(seconds(60, 60, 5) == 60);                                   // (the cadence makes none of these)
    CHECK(seconds(240, 60, 30) == 240 && seconds(240, 50, 1) == 240);  // in time; one late second alone
    CHECK(seconds(240, 60, 1) == 240 && seconds(240, 50, 2) == 120);
    CHECK(seconds(240, 50, 2) == 80 && seconds(240, 50, 2) == 0 && seconds(240, 50, 20) == 0);
    CHECK(seconds(240, 60, 9) == 0 && seconds(240, 60, 1) == 80);      // tried again after ten seconds in time
    CHECK(seconds(240, 50, 2) == 0 && seconds(240, 60, 19) == 0 && seconds(240, 60, 1) == 80);  // and after twenty once that failed
    CHECK(seconds(144, 0, 1) == 144 && seconds(144, 3, 20) == 144 && seconds(144, 30, 20, true) == 144);  // another display; loading; a film
    CHECK(seconds(144, 45, 2) == 72 && seconds(144, 60, 10) == 144);
    CHECK(seconds(144, 30, 2) == 72 && seconds(144, 60, 20) == 144 && seconds(144, 19.98, 2) == 72);  // two and three refreshes for each frame
    CHECK(seconds(0, 60, 1) == 0 && seconds(144, 60, 1) == 144);
}

void test_turns() {
    const auto yaw = [](double degrees, double x, double y, double z) {
        const double a = degrees * 3.14159265358979 / 180, c = std::cos(a), s = std::sin(a);
        return Matrix4{c, 0, s, x, 0, 1, 0, y, -s, 0, c, z, 0, 0, 0, 1};
    };
    const Matrix4 lens{1.3, 0, 0, 0, 0, 2.3, 0, 0, 0, 0, -1.001, -0.5, 0, 0, -1, 0};
    const Matrix4 scale{0.9, 0, 0, 0, 0, 1.4, 0, 0, 0, 0, 1.1, 0, 0, 0, 0, 1};
    const Matrix4 one = spin(0);
    for (const Matrix4& outside : {product(lens, yaw(25, 1, -0.5, -8)), yaw(25, 1, -0.5, -8)})  // (mWVP, and mWV or mWorld)
        for (const Matrix4& shape : {one, scale})
            for (const double degrees : {5.0, 36.0, 90.0, 125.0, 170.0, -90.0}) {
                const Matrix4 place = product(outside, shape);
                const auto was = columns(product(place, spin(10))), is = columns(product(place, spin(10 + degrees)));
                const auto wanted = columns(product(place, spin(10 + degrees / 2)));
                std::array<float, 16> halfway{};
                for (size_t i = 0; i < 16; ++i) halfway[i] = 0.5f * (was[i] + is[i]);
                rr7::Turn turn;
                CHECK(rr7::turn_between(was.data(), is.data(), turn));
                CHECK(std::fabs(turn.cosine - std::cos(degrees * 3.14159265358979 / 180)) < 1e-3);
                rr7::turn_halfway(was.data(), is.data(), turn, halfway.data());
                for (size_t i = 0; i < 16; ++i) CHECK(std::fabs(halfway[i] - wanted[i]) < 2e-3f);
            }
    const auto turns = [](const Matrix4& a, const Matrix4& b) {
        const auto was = columns(a), is = columns(b);
        rr7::Turn turn;
        return rr7::turn_between(was.data(), is.data(), turn);
    };
    CHECK(!turns(yaw(10, 0, 0, 0), yaw(10, 5, 0, 0)));                  // moved, not turned
    CHECK(!turns(yaw(10, 0, 0, 0), yaw(12, 0, 0, 0)));                  // hardly turned
    CHECK(!turns(yaw(10, 0, 0, 0), product(yaw(60, 0, 0, 0), scale)));  // resized as well
    CHECK(!turns(Matrix4{}, yaw(60, 0, 0, 0)));                         // no matrix
    CHECK(!turns(Matrix4{1, 2, 3, 4, 5, 6, 7, 8, 9, 1, 2, 3, 4, 5, 6, 7}, Matrix4{3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3}));  // other numbers
    CHECK(!turns(yaw(10, 0, 0, 0), product(yaw(60, 0, 0, 0), Matrix4{-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1})));             // mirrored
    for (const float phase : {0.25f, 0.75f}) {
        const auto was = columns(spin(0)), is = columns(spin(90)), wanted = columns(spin(90 * phase));
        auto blended = was;
        rr7::Turn turn;
        CHECK(rr7::turn_between(was.data(), is.data(), turn));
        rr7::turn_at(was.data(), is.data(), turn, phase, blended.data());
        for (size_t i = 0; i < blended.size(); ++i) CHECK(std::fabs(blended[i] - wanted[i]) < 2e-3f);
    }
    // Half a revolution: no way round is nearer, and nothing may collapse.
    const auto was = columns(spin(0)), is = columns(spin(180));
    std::array<float, 16> halfway{};
    rr7::Turn turn;
    CHECK(rr7::turn_between(was.data(), is.data(), turn));
    rr7::turn_halfway(was.data(), is.data(), turn, halfway.data());
    CHECK(std::fabs(std::hypot(halfway[5], halfway[6]) - 1) < 1e-3f);
}

}  // namespace

int main() {
    test_float_texture();
    test_constant_texture_remap();
    test_remapped_argb_pairs();
    test_read_indices();
    test_shader_program_key();
    test_a8r8g8b8();
    test_x32_float();
    test_sixteen_bits();
    test_rarer_formats();
    test_packed_16bit_words();
    test_b8();
    test_dxt();
    test_swizzled();
    test_block_space();
    test_block_space_many();
    test_texture_layout();
    test_surfaces_as_textures();
    test_format_word();
    test_attributes();
    test_native_attributes();
    test_depth();
    test_assembly();
    test_rasterisation();
    test_window();
    test_depth_range();
    test_logic_op();
    test_provoking();
    test_vertex_constant_packets();
    test_draw_ranges();
    test_turns();
    test_interpolation_cadence();
    test_interpolation_ease();
    test_picture_schedule();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("render tests passed");
    return 0;
}
