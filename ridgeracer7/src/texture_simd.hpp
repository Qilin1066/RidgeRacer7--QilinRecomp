// Sixteen bytes at a time, on both processors the game runs on: SSSE3 on x86-64 (the project's baseline: cmake/toolchain.cmake)
// and NEON on ARM64. Only what the texture decode, the vertices' conversion and the packs' mip levels use, so that each of
// their loops is written once. (Lanes are little-endian in both.)
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#include <tmmintrin.h>
#define RR7_SIMD_X86 1
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#else
#error "x86-64 or ARM64 (docs/roadmap-and-design-targets.md)"
#endif

namespace rr7::simd {

static_assert(std::endian::native == std::endian::little);

using Table = std::array<uint8_t, 16>;   // sixteen bytes known when compiled (`static constexpr`: MSVC
                                         // fills a plain local one on the stack at each use), or made once a level
using Words16 = std::array<uint16_t, 8>;

#if defined(RR7_SIMD_X86)
using Bytes = __m128i;

inline Bytes all16(uint16_t v) { return _mm_set1_epi16(static_cast<int16_t>(v)); }  // eight lanes of it
inline Bytes load(const void* p) { return _mm_loadu_si128(static_cast<const __m128i*>(p)); }
inline Bytes load_low(const void* p) { return _mm_loadl_epi64(static_cast<const __m128i*>(p)); }  // eight bytes, then zeros
inline void store(void* p, Bytes v) { _mm_storeu_si128(static_cast<__m128i*>(p), v); }
inline void store_low(void* p, Bytes v) { _mm_storel_epi64(static_cast<__m128i*>(p), v); }
inline void store_high(void* p, Bytes v) { _mm_storel_epi64(static_cast<__m128i*>(p), _mm_unpackhi_epi64(v, v)); }
// Each byte of `v` at the place `at` names (0 to 15), or zero where `at` has its top bit set.
inline Bytes shuffle(Bytes v, Bytes at) { return _mm_shuffle_epi8(v, at); }
inline Bytes either(Bytes a, Bytes b) { return _mm_or_si128(a, b); }
inline Bytes both(Bytes a, Bytes b) { return _mm_and_si128(a, b); }
inline Bytes zip_low8(Bytes a, Bytes b) { return _mm_unpacklo_epi8(a, b); }
inline Bytes zip_high8(Bytes a, Bytes b) { return _mm_unpackhi_epi8(a, b); }
inline Bytes zip_low16(Bytes a, Bytes b) { return _mm_unpacklo_epi16(a, b); }
inline Bytes zip_high16(Bytes a, Bytes b) { return _mm_unpackhi_epi16(a, b); }
inline Bytes zip_low32(Bytes a, Bytes b) { return _mm_unpacklo_epi32(a, b); }
inline Bytes zip_high32(Bytes a, Bytes b) { return _mm_unpackhi_epi32(a, b); }
inline Bytes zip_low64(Bytes a, Bytes b) { return _mm_unpacklo_epi64(a, b); }
inline Bytes zip_high64(Bytes a, Bytes b) { return _mm_unpackhi_epi64(a, b); }
inline Bytes swap_halves(Bytes v) { return _mm_shuffle_epi32(v, 0x4e); }
inline Bytes add16(Bytes a, Bytes b) { return _mm_add_epi16(a, b); }
inline Bytes mul_low16(Bytes a, Bytes b) { return _mm_mullo_epi16(a, b); }
inline Bytes mul_high16(Bytes a, Bytes b) { return _mm_mulhi_epu16(a, b); }  // the products' upper halves, unsigned
template <int N> Bytes shift_left16(Bytes v) { return _mm_slli_epi16(v, N); }
template <int N> Bytes shift_right16(Bytes v) { return _mm_srli_epi16(v, N); }
template <int N> Bytes shift_right_signed16(Bytes v) { return _mm_srai_epi16(v, N); }
inline Bytes pack16(Bytes a, Bytes b) { return _mm_packus_epi16(a, b); }  // sixteen lanes of at most 255 to bytes
inline Bytes add_pairs8(Bytes v) { return _mm_maddubs_epi16(v, _mm_set1_epi8(1)); }  // neighbouring bytes' sums
#else
using Bytes = uint8x16_t;

inline Bytes all16(uint16_t v) { return vreinterpretq_u8_u16(vdupq_n_u16(v)); }
inline Bytes load(const void* p) { return vld1q_u8(static_cast<const uint8_t*>(p)); }
inline Bytes load_low(const void* p) { return vcombine_u8(vld1_u8(static_cast<const uint8_t*>(p)), vdup_n_u8(0)); }
inline void store(void* p, Bytes v) { vst1q_u8(static_cast<uint8_t*>(p), v); }
inline void store_low(void* p, Bytes v) { vst1_u8(static_cast<uint8_t*>(p), vget_low_u8(v)); }
inline void store_high(void* p, Bytes v) { vst1_u8(static_cast<uint8_t*>(p), vget_high_u8(v)); }
inline Bytes shuffle(Bytes v, Bytes at) { return vqtbl1q_u8(v, at); }  // (zero for any place past 15)
inline Bytes either(Bytes a, Bytes b) { return vorrq_u8(a, b); }
inline Bytes both(Bytes a, Bytes b) { return vandq_u8(a, b); }
inline Bytes zip_low8(Bytes a, Bytes b) { return vzip1q_u8(a, b); }
inline Bytes zip_high8(Bytes a, Bytes b) { return vzip2q_u8(a, b); }
inline uint16x8_t as16(Bytes v) { return vreinterpretq_u16_u8(v); }
inline Bytes from16(uint16x8_t v) { return vreinterpretq_u8_u16(v); }
inline Bytes zip_low16(Bytes a, Bytes b) { return from16(vzip1q_u16(as16(a), as16(b))); }
inline Bytes zip_high16(Bytes a, Bytes b) { return from16(vzip2q_u16(as16(a), as16(b))); }
inline Bytes zip_low32(Bytes a, Bytes b) { return vreinterpretq_u8_u32(vzip1q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b))); }
inline Bytes zip_high32(Bytes a, Bytes b) { return vreinterpretq_u8_u32(vzip2q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b))); }
inline Bytes zip_low64(Bytes a, Bytes b) { return vreinterpretq_u8_u64(vzip1q_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b))); }
inline Bytes zip_high64(Bytes a, Bytes b) { return vreinterpretq_u8_u64(vzip2q_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b))); }
inline Bytes swap_halves(Bytes v) { return vextq_u8(v, v, 8); }
inline Bytes add16(Bytes a, Bytes b) { return from16(vaddq_u16(as16(a), as16(b))); }
inline Bytes mul_low16(Bytes a, Bytes b) { return from16(vmulq_u16(as16(a), as16(b))); }
inline Bytes mul_high16(Bytes a, Bytes b) {
    const uint32x4_t low = vmull_u16(vget_low_u16(as16(a)), vget_low_u16(as16(b))), high = vmull_high_u16(as16(a), as16(b));
    return from16(vuzp2q_u16(vreinterpretq_u16_u32(low), vreinterpretq_u16_u32(high)));
}
template <int N> Bytes shift_left16(Bytes v) { return from16(vshlq_n_u16(as16(v), N)); }
template <int N> Bytes shift_right16(Bytes v) { return from16(vshrq_n_u16(as16(v), N)); }
template <int N> Bytes shift_right_signed16(Bytes v) { return vreinterpretq_u8_s16(vshrq_n_s16(vreinterpretq_s16_u8(v), N)); }
inline Bytes pack16(Bytes a, Bytes b) { return vqmovn_high_u16(vqmovn_u16(as16(a)), as16(b)); }
inline Bytes add_pairs8(Bytes v) { return from16(vpaddlq_u8(v)); }
#endif

inline Bytes load(const Table& t) { return load(static_cast<const void*>(t.data())); }
inline Bytes load(const Words16& t) { return load(static_cast<const void*>(t.data())); }

}  // namespace rr7::simd
