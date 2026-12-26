#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "textures.hpp"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

// Every format's decode, whatever loop it takes for its size, held to the format's definition a texel at a time, with the
// guest's bytes ending where the memory does.
using Argb = std::array<uint32_t, 4>;
uint32_t wide(uint32_t v, unsigned bits) { return bits == 5 ? (v << 3) | (v >> 2) : bits == 6 ? (v << 2) | (v >> 4) : v * 17; }
Argb rgb565(uint32_t c) { return {255, wide(c >> 11, 5), wide((c >> 5) & 63, 6), wide(c & 31, 5)}; }

Argb dxt_texel(uint32_t f, const uint8_t* p, uint32_t x, uint32_t y) {
    const uint8_t* const c = f == 6 ? p : p + 8;
    const uint32_t c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8, index = (c[4 + y] >> (2 * x)) & 3, i = 4 * y + x;
    const Argb a = rgb565(c0), b = rgb565(c1);
    Argb out = index == 0 ? a : b;
    if (index > 1) {
        const bool four = f != 6 || c0 > c1;
        for (unsigned k = 1; k < 4; ++k) out[k] = four ? (index == 2 ? 2 * a[k] + b[k] : a[k] + 2 * b[k]) / 3 : index == 2 ? (a[k] + b[k]) / 2 : 0;
        out[0] = four || index == 2 ? 255 : 0;
    }
    if (f == 7) out[0] = ((p[i / 2] >> (4 * (i % 2))) & 15) * 17;
    if (f == 8) {
        uint64_t bits = 0;
        for (unsigned k = 0; k < 6; ++k) bits |= uint64_t{p[2 + k]} << (8 * k);
        const uint32_t k = (bits >> (3 * i)) & 7, a0 = p[0], a1 = p[1];
        out[0] = k == 0 ? a0 : k == 1 ? a1 : a0 > a1 ? ((8 - k) * a0 + (k - 1) * a1) / 7 : k < 6 ? ((6 - k) * a0 + (k - 1) * a1) / 5 : k == 6 ? 0 : 255;
    }
    return out;
}

size_t morton(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    size_t at = 0;
    unsigned bit = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (w >> (i + 1)) at |= size_t{(x >> i) & 1} << bit++;
        if (h >> (i + 1)) at |= size_t{(y >> i) & 1} << bit++;
    }
    return at;
}

bool decodes_as_defined(uint32_t f, uint32_t w, uint32_t h, uint32_t levels, bool linear, uint32_t pad, uint32_t remap) {
    const bool blocks = f >= 6 && f <= 8;
    const uint32_t unit = f == 1 ? 1 : f < 5 ? 2 : f == 6 ? 8 : blocks ? 16 : 4;
    const uint32_t pitch = !linear ? 0 : (blocks ? (w + 3) / 4 : w) * unit + pad;
    rr7::TextureUnit t;
    t.format = 1u | (2u << 4) | ((0x80u | (linear ? 0x20u : 0u) | f) << 8) | (levels << 16);
    t.rect = (w << 16) | h, t.control3 = (1u << 20) | pitch, t.remap = remap;
    const auto extent = rr7::texture_extent(t);
    if (!extent) return false;
    // (Exactly its bytes: a tool that watches the heap sees a read past them.)
    std::vector<uint8_t> guest(*extent);
    static uint32_t seed = 1;
    for (uint8_t& b : guest) seed = seed * 1664525 + 1013904223, b = static_cast<uint8_t>(seed >> 24);
    const auto got = rr7::decode_texture(t, guest.data());
    if (!got) return false;
    size_t level = 0;
    for (uint32_t l = 0; l < levels; ++l) {
        const uint32_t lw = std::max(1u, w >> l), lh = std::max(1u, h >> l);
        const size_t row = blocks ? (l == 0 && linear ? pitch : (lw + 3) / 4 * unit) : linear ? pitch : 0;
        for (uint32_t y = 0; y < lh; ++y)
            for (uint32_t x = 0; x < lw; ++x) {
                const uint8_t* p = guest.data() + level;
                Argb in{};
                if (blocks) in = dxt_texel(f, p + y / 4 * row + size_t{x / 4} * unit, x % 4, y % 4);
                else {
                    p += linear ? y * row + size_t{x} * unit : morton(x, y, lw, lh) * unit;
                    const uint32_t v = unit > 1 ? p[0] << 8 | p[1] : 0;
                    if (f == 1) in = {0, 0, 0, p[0]};
                    if (f == 2) in = {(v >> 15) * 255, wide((v >> 10) & 31, 5), wide((v >> 5) & 31, 5), wide(v & 31, 5)};
                    if (f == 3) in = {wide(v >> 12, 4), wide((v >> 8) & 15, 4), wide((v >> 4) & 15, 4), wide(v & 15, 4)};
                    if (f == 4) in = rgb565(v);
                    if (f == 5 || f == 28) in = {p[0], p[1], p[2], p[3]};
                }
                const uint8_t* const out = got->rgba.data() + got->level_offset[l] + (size_t{y} * lw + x) * 4;
                for (unsigned c = 0; c < 4; ++c) {
                    const unsigned o = (c + 1) % 4, kind = (remap >> (8 + 2 * o)) & 3;  // (the remap's outputs are A, R, G, B)
                    const uint32_t want = f == 28 ? in[3 - c] : kind == 0 ? 0 : kind == 1 ? 255 : in[(remap >> (2 * o)) & 3];
                    if (out[c] != want) {
                        std::fprintf(stderr, "format %u, %ux%u%s remap %04x: level %u (%u, %u) channel %u is %u, not %u\n", f, w, h,
                                     linear ? " linear" : "", remap, l, x, y, c, out[c], want);
                        return false;
                    }
                }
            }
        level += blocks ? row * ((lh + 3) / 4) : linear ? row * lh : size_t{lw} * lh * unit;
    }
    return true;
}

int check_definitions() {
    int failed = 0;
    for (const uint32_t f : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 28u}) {
        const std::array<uint32_t, 4> remaps = f == 1 ? std::array<uint32_t, 4>{0xaaff, 0xa9ff, 0x86ff, 0x55ff}   // (B8: input B or a constant)
                                                      : std::array<uint32_t, 4>{0xaae4, 0xaa1b, 0x69e4, 0xa28d};  // (as stored, reversed, constants)
        for (const uint32_t remap : remaps) {
            for (const auto [w, h] : {std::array{1u, 1u}, {1u, 16u}, {16u, 1u}, {2u, 8u}, {4u, 2u}, {8u, 2u}, {8u, 32u}, {64u, 16u}, {32u, 32u}}) {
                const uint32_t levels = static_cast<uint32_t>(std::bit_width(std::max(w, h)));
                failed += !decodes_as_defined(f, w, h, levels, false, 0, remap);
            }
            const bool blocks = f >= 6 && f <= 8;
            for (const auto [w, h] : {std::array{1u, 3u}, {3u, 5u}, {7u, 2u}, {8u, 3u}, {13u, 9u}, {30u, 6u}})
                for (const uint32_t pad : {0u, 16u}) failed += !decodes_as_defined(f, w, h, blocks ? 2 : 1, true, pad, remap);
        }
    }
    return failed;
}

// B8 kept as R8 must hold the byte the decode puts in each pixel, at every size.
int check_native_b8() {
    int failed = 0;
    for (uint32_t lw = 0; lw < 7; ++lw)
        for (uint32_t lh = 0; lh < 7; ++lh) {
            rr7::TextureUnit t;
            t.format = 1u | (2u << 4) | (0x81u << 8) | (static_cast<uint32_t>(std::max(lw, lh) + 1) << 16);
            t.rect = (1u << (lw + 16)) | (1u << lh), t.control3 = 1u << 20, t.remap = 0xaaff;
            std::vector<uint8_t> guest(*rr7::texture_extent(t));
            for (size_t i = 0; i < guest.size(); ++i) guest[i] = static_cast<uint8_t>(i * 167 + (i >> 8));
            const auto native = rr7::texture_layout_validated(t, guest.size(), rr7::kNativeR8);
            const auto wide_texels = rr7::decode_texture(t, guest.data());
            if (!native || !wide_texels) return 1;
            std::vector<uint8_t> out(native->bytes);
            rr7::decode_texels(*native, guest.data(), out.data());
            for (uint32_t l = 0; l < native->levels; ++l) {
                const size_t n = size_t{std::max(1u, native->width >> l)} * std::max(1u, native->height >> l);
                for (size_t i = 0; i < n; ++i)
                    if (out[native->level_offset[l] + i] != wide_texels->rgba[wide_texels->level_offset[l] + 4 * i]) {
                        std::fprintf(stderr, "B8 as R8, 2^%u by 2^%u: level %u byte %zu\n", lw, lh, l, i);
                        ++failed;
                        break;
                    }
            }
        }
    return failed;
}

}  // namespace

int main() {
    rr7::TextureUnit t;
    t.format = 1u | (2u << 4) | (0x81u << 8) | (17u << 16);
    t.rect = (1u << 16) | 1u;
    t.control3 = 1u << 20;
    t.remap = 0xaaff;
    int failed = check_definitions() + check_native_b8();
    {
        auto crossing = t;
        crossing.format = 1u | (2u << 4) | (0x85u << 8) | (1u << 16);
        crossing.rect = (2u << 16) | 1u;
        crossing.address = 0xfffffffcu;
        if (rr7::texture_extent(crossing)) { ++failed; std::fprintf(stderr, "accepted texture beyond the guest address space\n"); }
    }
    for (const unsigned levels : {17u, 32u, 65535u}) {
        t.format = (t.format & 0xffffu) | (levels << 16);
        if (rr7::texture_extent(t)) { ++failed; std::fprintf(stderr, "accepted excessive texture levels: %u\n", levels); }
    }
#if defined(_WIN32)
    // The only guest byte is immediately followed by inaccessible memory.
    SYSTEM_INFO info{}; GetSystemInfo(&info);
    auto* pages = static_cast<uint8_t*>(VirtualAlloc(nullptr, info.dwPageSize * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!pages) return 2;
    DWORD previous = 0;
    if (!VirtualProtect(pages + info.dwPageSize, info.dwPageSize, PAGE_NOACCESS, &previous)) { VirtualFree(pages, 0, MEM_RELEASE); return 2; }
    auto* byte = pages + info.dwPageSize - 1;
    *byte = 0x7b;
    t.format = 1u | (2u << 4) | (0xa1u << 8) | (1u << 16); // linear B8, one byte
    t.control3 |= 1;
    const auto result = rr7::decode_texture(t, byte);
    if (!result || result->rgba != std::vector<uint8_t>({0x7b,0x7b,0x7b,0x7b})) ++failed;
    VirtualFree(pages, 0, MEM_RELEASE);
#endif
    return failed ? 1 : 0;
}
