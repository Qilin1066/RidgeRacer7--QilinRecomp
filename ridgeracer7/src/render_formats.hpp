// What the renderer converts between guest memory and the GPU: colour surfaces' pixels, depth words, vertex attributes.
// Pure functions, so that their channel and byte orders are pinned by tests without a GPU (ridgeracer7/tests/render_test.cpp).
//
// Runtime code: no std::format.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#if defined(__SSSE3__) || (defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64))
#include <tmmintrin.h>
#define RR7_RENDER_SSSE3 1
#if !defined(__SSSE3__)
#include <intrin.h>
#endif
#endif

namespace rr7 {

// A colour surface's pixels, guest memory to the image's bytes and back. A8R8G8B8 (format 8) is A, R, G, B in memory and
// R, G, B, A in the image, as a texture of the same bytes decodes (textures.hpp: the renderer copies a surface's image to a
// texture's on the GPU, so the two must agree); F_X32 (13) is a big-endian float. (As words, on a little-endian host as
// load32 and store32 assume: A8R8G8B8 is a rotation by a byte, a float a byte swap.)
#if defined(__SSE2__) || defined(_M_X64)
inline __m128i swap_words(__m128i packed) {
    const __m128i halves = _mm_or_si128(_mm_slli_epi16(packed, 8), _mm_srli_epi16(packed, 8));
    return _mm_or_si128(_mm_slli_epi32(halves, 16), _mm_srli_epi32(halves, 16));
}
#endif

template <int Rotation>
void map_words(const uint8_t* from, uint8_t* to, size_t pixels) {
    size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64)
    for (; pixels - i >= 4; i += 4) {
        const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + 4 * i));
        __m128i mapped;
        if constexpr (Rotation == 0) {
            const auto halves = _mm_or_si128(_mm_slli_epi16(words, 8), _mm_srli_epi16(words, 8));
            constexpr int swap_halfwords = _MM_SHUFFLE(2, 3, 0, 1);
            mapped = _mm_shufflehi_epi16(_mm_shufflelo_epi16(halves, swap_halfwords), swap_halfwords);
        } else mapped = _mm_or_si128(_mm_slli_epi32(words, Rotation), _mm_srli_epi32(words, 32 - Rotation));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(to + 4 * i), mapped);
    }
#endif
    for (; i < pixels; ++i) {
        uint32_t w;
        std::memcpy(&w, from + 4 * i, 4);
        if constexpr (Rotation == 0) w = std::byteswap(w);
        else w = std::rotl(w, Rotation);
        std::memcpy(to + 4 * i, &w, 4);
    }
}
inline void pixels_to_host(uint32_t format, const uint8_t* from, uint8_t* to, size_t pixels) {
    if (format == 8) map_words<24>(from, to, pixels);
    else map_words<0>(from, to, pixels);
}
inline void pixels_to_guest(uint32_t format, const uint8_t* from, uint8_t* to, size_t pixels) {
    if (format == 8) map_words<8>(from, to, pixels);
    else map_words<0>(from, to, pixels);
}

// A Z24S8 surface's depth (a big-endian word's top 24 bits) as the depth aspect's word, and back. With D24_UNORM_S8_UINT
// (`unorm`) the word holds the 24 bits as they are; with D32_SFLOAT_S8_UINT a float, depth / (2^24 - 1) (*then the test
// compares floats, not 24-bit numbers: a stated difference. Each 24-bit depth is a float of its own, so order and the value
// written back are kept; a fragment exactly at a stored depth may test otherwise than on the RSX*).
inline uint32_t depth_to_host(uint32_t depth24, bool unorm) {
    // (Through a signed conversion, exact below 2^24, which unlike an unsigned one is a vector instruction.)
    return unorm ? depth24 : std::bit_cast<uint32_t>(static_cast<float>(static_cast<int32_t>(depth24 & 0xffffffu)) / 16777215.0f);
}
inline uint32_t depth_to_guest(uint32_t host, bool unorm) {
    if (unorm) return host & 0xffffffu;
    // (Rounded half away from zero, as lround, on a non-negative float below 2^24, in floats: the fraction left after the
    // whole part is taken away is exact. The same as adding a half in a double, for every float but NaN, which is taken
    // as 0: checked exhaustively. Written with no call and no unsigned conversion, so that a row of them is vector code.)
    const float f = std::bit_cast<float>(host);
    const float v = (f > 0.0f ? (f < 1.0f ? f : 1.0f) : 0.0f) * 16777215.0f;
    const int32_t whole = static_cast<int32_t>(v);
    return static_cast<uint32_t>(whole + (v - static_cast<float>(whole) >= 0.5f ? 1 : 0));
}

// A row of a Z24S8 surface: the image's depth words and stencil bytes (its two aspects, as copied out) to guest memory's
// big-endian words, and back.
#if defined(RR7_RENDER_SSSE3)
inline bool can_shuffle_guest_words() {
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

#endif

// The texel of a row (or column) of `from` that texel `at` of one of `to` is nearest to, as vkCmdBlitImage's nearest filter
// takes it: the one its centre falls in.
constexpr uint32_t nearest_texel(uint32_t at, uint32_t to, uint32_t from) {
    return static_cast<uint32_t>((uint64_t{2} * at + 1) * from / (uint64_t{2} * to));
}
template <typename T>
void resample_row(const T* source, uint32_t from, T* target, uint32_t to, uint32_t begin = 0, uint32_t end = UINT32_MAX) {
    for (uint32_t x = begin; x < to && x < end; ++x) target[x] = source[nearest_texel(x, to, from)];
}

inline void depth_row_to_guest(const uint32_t* depth, const uint8_t* stencil, uint8_t* to, size_t pixels, bool unorm) {
    const auto row = [&](auto as_unorm, [[maybe_unused]] auto shuffle) {
        size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64)
        const __m128i zero = _mm_setzero_si128(), one = _mm_set1_epi32(1);
        const __m128 upper = _mm_set1_ps(1.0f), half = _mm_set1_ps(0.5f), scale = _mm_set1_ps(16777215.0f);
#if defined(RR7_RENDER_SSSE3)
        const __m128i depth_mask = _mm_setr_epi8(2, 1, 0, -128, 6, 5, 4, -128,
                                                10, 9, 8, -128, 14, 13, 12, -128);
        const __m128i stencil_mask = _mm_setr_epi8(-128, -128, -128, 0, -128, -128, -128, 1,
                                                  -128, -128, -128, 2, -128, -128, -128, 3);
#endif
        for (; pixels - i >= 4; i += 4) {
            __m128i words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(depth + i));
            if constexpr (!decltype(as_unorm)::value) {
                const __m128 floats = _mm_castsi128_ps(words);
                const __m128 clamped = _mm_min_ps(upper, _mm_max_ps(floats, _mm_setzero_ps()));
                const __m128 scaled = _mm_mul_ps(clamped, scale);
                const __m128i whole = _mm_cvttps_epi32(scaled);
                const __m128 fraction = _mm_sub_ps(scaled, _mm_cvtepi32_ps(whole));
                words = _mm_add_epi32(whole, _mm_and_si128(_mm_castps_si128(_mm_cmpge_ps(fraction, half)), one));
            }
            int32_t packed_stencil;
            std::memcpy(&packed_stencil, stencil + i, 4);
#if defined(RR7_RENDER_SSSE3)
            if constexpr (decltype(shuffle)::value) {
                const __m128i z24 = _mm_shuffle_epi8(words, depth_mask);
                const __m128i s8 = _mm_shuffle_epi8(_mm_cvtsi32_si128(packed_stencil), stencil_mask);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(to + 4 * i), _mm_or_si128(z24, s8));
            } else
#endif
            {
                const __m128i s16 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(packed_stencil), zero);
                const __m128i s32 = _mm_unpacklo_epi16(s16, zero);
                const __m128i packed = _mm_or_si128(_mm_slli_epi32(words, 8), s32);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(to + 4 * i), swap_words(packed));
            }
        }
#endif
        for (; i < pixels; ++i) {
            const uint32_t w = std::byteswap((depth_to_guest(depth[i], as_unorm) << 8) | stencil[i]);
            std::memcpy(to + 4 * i, &w, 4);
        }
    };
#if defined(RR7_RENDER_SSSE3)
    if (!unorm && pixels >= 4 && can_shuffle_guest_words()) {
        row(std::false_type{}, std::true_type{});
        return;
    }
#endif
    if (unorm) row(std::true_type{}, std::false_type{});
    else row(std::false_type{}, std::false_type{});
}
#if defined(RR7_RENDER_SSSE3)
template <bool Unorm>
size_t shuffle_guest_depth(const uint8_t* from, uint32_t* depth, uint8_t* stencil, size_t pixels) {
    const __m128i depth_mask = _mm_setr_epi8(2, 1, 0, -128, 6, 5, 4, -128,
                                            10, 9, 8, -128, 14, 13, 12, -128);
    const __m128i stencil_mask = _mm_setr_epi8(3, 7, 11, 15, -128, -128, -128, -128,
                                              -128, -128, -128, -128, -128, -128, -128, -128);
    size_t i = 0;
    for (; pixels - i >= 4; i += 4) {
        const __m128i packed = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + 4 * i));
        const __m128i d24 = _mm_shuffle_epi8(packed, depth_mask);
        if constexpr (Unorm) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(depth + i), d24);
        } else {
            const auto floats = _mm_div_ps(_mm_cvtepi32_ps(d24), _mm_set1_ps(16777215.0f));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(depth + i), _mm_castps_si128(floats));
        }
        const uint32_t st = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_shuffle_epi8(packed, stencil_mask)));
        std::memcpy(stencil + i, &st, 4);
    }
    return i;
}
#endif

inline void depth_row_to_host(const uint8_t* from, uint32_t* depth, uint8_t* stencil, size_t pixels, bool unorm) {
    const auto row = [&](auto as_unorm) {
        size_t i = 0;
#if defined(RR7_RENDER_SSSE3)
        if (pixels >= 4 && can_shuffle_guest_words())
            i = shuffle_guest_depth<decltype(as_unorm)::value>(from, depth, stencil, pixels);
#endif
#if defined(__SSE2__) || defined(_M_X64)
        const __m128i stencil_mask = _mm_set1_epi32(0xff), zero = _mm_setzero_si128();
        const __m128 scale = _mm_set1_ps(16777215.0f);
        for (; pixels - i >= 4; i += 4) {
            const __m128i packed = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + i * 4));
            const __m128i words = swap_words(packed);
            const __m128i depth24 = _mm_srli_epi32(words, 8);
            if constexpr (decltype(as_unorm)::value) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(depth + i), depth24);
            } else {
                const __m128 value = _mm_div_ps(_mm_cvtepi32_ps(depth24), scale);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(depth + i), _mm_castps_si128(value));
            }
            const __m128i s16 = _mm_packs_epi32(_mm_and_si128(words, stencil_mask), zero);
            const uint32_t s8 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(s16, zero)));
            std::memcpy(stencil + i, &s8, 4);
        }
#endif
        for (; i < pixels; ++i) {
            uint32_t w;
            std::memcpy(&w, from + 4 * i, 4);
            w = std::byteswap(w);
            depth[i] = depth_to_host(w >> 8, as_unorm);
            stencil[i] = static_cast<uint8_t>(w);
        }
    };
    if (unorm) row(std::true_type{});
    else row(std::false_type{});
}

// A half (big-endian bytes) as a float. A normal one is built from its bits (exactly 1.m times 2 to the e - 15).
float half_float(const uint8_t* p);

// A vertex attribute's `count` vertices from `p`, `stride` bytes apart, as four floats each (missing components 0, 0, 0, 1),
// by its format word (SET_VERTEX_DATA_ARRAY_FORMAT: the type in bits 0 to 3, CELL_GCM_VERTEX_...; the size in 4 to 7), its
// components big-endian. Unsupported types and sizes above four leave the output untouched and return false.
bool decode_attributes(uint32_t format, const uint8_t* p, size_t stride, uint32_t count, float* out);
// Whether decode_attributes takes an attribute of this format word (any, of size 0).
inline bool decodable_attribute(uint32_t format) {
    const uint32_t type = format & 0xf, size = (format >> 4) & 0xf;
    // (Sizes 1 to 4 only: the RSX has no others, and a 5 to 15 wrote past the 16 bytes each vertex has in its run.)
    return size == 0 || (size <= 4 && type >= 1 && type <= 7 && type != 6);
}

// How a vertex attribute is given to the GPU, as a byte (the renderer's pipeline keys hold one for each attribute): its own
// format, the RSX's type | size << 4 (type 1 to 7 but 6, size 1 to 4), each component in the GPU's format of the same kind
// (renderer_pipelines.cpp: vertex_input); or kVertexFloats, four floats made by decode_attributes (a size past four, or a
// format the GPU can't read); or kVertexConstant, no array: one value, 0, 0, 0, 1, for every vertex. 0: not read.
inline constexpr uint8_t kVertexFloats = 0xff, kVertexConstant = 0xfe;
inline constexpr bool vertex_format_native(uint8_t f) {
    const uint32_t type = f & 0xf, size = f >> 4;
    return f != kVertexFloats && f != kVertexConstant && type >= 1 && type <= 7 && type != 6 && size >= 1 && size <= 4;
}
inline constexpr uint32_t vertex_component_bytes(uint32_t type) {
    return type == 2 ? 4 : type == 4 || type == 7 ? 1 : 2;
}
// The occupied guest range ends at the last vertex's final component.
inline constexpr uint64_t vertex_source_span(uint32_t format, uint32_t stride, uint32_t count) {
    const uint32_t components = (format >> 4) & 0xf;
    return count ? uint64_t{count - 1} * stride + components * vertex_component_bytes(format & 0xf) : 0;
}

// The bytes a vertex takes in an attribute's own format (its components' bytes, three made four: the GPU's formats of
// three 8- and 16-bit components are not required to exist), a whole number of words.
inline constexpr uint32_t native_stride(uint8_t f) {
    const uint32_t type = f & 0xf, size = f >> 4;
    const uint32_t bytes = vertex_component_bytes(type) * (type != 2 && size == 3 ? 4 : size);
    return (bytes + 3) / 4 * 4;
}
// An attribute's `count` vertices from `p`, `stride` bytes apart, in its own format (vertex_format_native): each component
// in the host's byte order, a fourth component of 1 where three are given, native_stride(f) bytes a vertex.
void encode_attributes(uint8_t f, const uint8_t* p, size_t stride, uint32_t count, uint8_t* out);

}  // namespace rr7
