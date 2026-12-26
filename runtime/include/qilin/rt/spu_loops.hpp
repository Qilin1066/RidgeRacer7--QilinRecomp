// Host versions of the hottest loops of the game's SPU programs, those that make its sound and one of its effects, which the lifter calls at the loops'
// heads (recomp/src/spu_loops.hpp says which, each known by a hash of its function's code).
//
// **What a call does.** The lifted loop stays as it is, and is what the loop means. At its head a kernel here may do the
// next iterations in its place: it gets the registers the loop goes round with by reference and leaves them, and the
// local store, as so many of the lifted iterations would, bit for bit. It never does the loop's last iteration, so every
// other register the loop writes gets its value from the lifted code, and it may always stop sooner, or do nothing.
//
// **Why the bits are the same.** `relaxed` (spu_fp.hpp) is the host's float unit, with a zero made +0 and lanes whose
// result reaches the largest exponents done again exactly. A kernel does the same adds and multiplies in the same order,
// more lanes at once and without a test of each result: it looks at the largest exponent among an iteration's inputs, and
// when that is so small that no result can reach those exponents, lifted code would have done nothing again either.
// Otherwise it stops there and the lifted code does the iteration. The one test that doesn't follow from the inputs is
// x86-64's fused form outside a checked run, whose test ors the product's exponent with the sum's (127 | 128 is 255): the
// kernels test those as the lifted code does (`Tested`). Which they are is written at each. A zero's sign can't matter
// between floats, so it is put right where a value is stored.
//
// **Memory.** A kernel does an iteration's loads before its stores and may do several iterations at once, so it only runs
// where that can't be told: every address a multiple of 16 inside the local store without wrapping, and what is written
// apart from what is read (or the same place, where it says so).
//
// QILIN_SPU_LOOPS=0 in the environment leaves every loop to the lifted code; tools/tests/spu_loops_check.py has
// the game's own functions both ways and compares all they leave.
//
// Included after spu_fp.hpp by the lifted program that has these loops. Runtime code: no std::format here.
#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <utility>

#include "qilin/rt/spu.hpp"
#include "qilin/rt/spu_fp.hpp"

#if QILIN_SPU_SSE2 && defined(__AVX2__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>  // (a build for the player's own processor: 256 bits at once)
#define QILIN_SPU_LOOPS_AVX2 1
#else
#define QILIN_SPU_LOOPS_AVX2 0
#endif

namespace qilin::rt::spu {

#if QILIN_SPU_HOST_SINGLE
namespace loops {

QILIN_SPU_INLINE bool on() { return g_loops_on && relaxed_run(); }

// ---- four floats, and eight where the host has them ----
using F4 = HostFloats;
QILIN_SPU_INLINE F4 floats(const SpuReg& r) { return f32(r); }
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE F4 load4(const uint8_t* p) { return _mm_loadu_ps(reinterpret_cast<const float*>(p)); }
QILIN_SPU_INLINE void put(uint8_t* p, F4 v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), plus_zero(v).v); }
QILIN_SPU_INLINE F4 add(F4 x, F4 y) { return _mm_add_ps(x, y); }
QILIN_SPU_INLINE F4 sub(F4 x, F4 y) { return _mm_sub_ps(x, y); }
QILIN_SPU_INLINE F4 mul(F4 x, F4 y) { return _mm_mul_ps(x, y); }
QILIN_SPU_INLINE F4 fused_add(F4 x, F4 y, F4 z) { return _mm_add_ps(_mm_mul_ps(x, y), z); }     // x * y + z
QILIN_SPU_INLINE F4 fused_from(F4 x, F4 y, F4 z) { return _mm_sub_ps(z, _mm_mul_ps(x, y)); }    // z - x * y
QILIN_SPU_INLINE F4 swapped(F4 x) { return _mm_shuffle_ps(x, x, _MM_SHUFFLE(2, 3, 0, 1)); }     // each pair's two the other way round
QILIN_SPU_INLINE F4 even_pairs(F4 x) { return _mm_shuffle_ps(x, x, _MM_SHUFFLE(2, 2, 0, 0)); }  // 0 0 2 2
QILIN_SPU_INLINE F4 low_halves(F4 x, F4 y) { return _mm_movelh_ps(x, y); }                      // x0 x1 y0 y1
QILIN_SPU_INLINE F4 high_halves(F4 x, F4 y) { return _mm_movehl_ps(y, x); }                     // x2 x3 y2 y3
QILIN_SPU_INLINE F4 evens(F4 x, F4 y) { return _mm_shuffle_ps(x, y, _MM_SHUFFLE(2, 0, 2, 0)); }  // x0 x2 y0 y2
QILIN_SPU_INLINE F4 odds(F4 x, F4 y) { return _mm_shuffle_ps(x, y, _MM_SHUFFLE(3, 1, 3, 1)); }   // x1 x3 y1 y3
QILIN_SPU_INLINE F4 zip_low(F4 x, F4 y) { return _mm_unpacklo_ps(x, y); }                       // x0 y0 x1 y1
QILIN_SPU_INLINE F4 zip_high(F4 x, F4 y) { return _mm_unpackhi_ps(x, y); }                      // x2 y2 x3 y3
QILIN_SPU_INLINE F4 pick(F4 x, F4 y, F4 mask) { return _mm_or_ps(_mm_andnot_ps(mask, x), _mm_and_ps(mask, y)); }  // y where the mask is ones
QILIN_SPU_INLINE F4 every(float v) { return _mm_set1_ps(v); }
QILIN_SPU_INLINE F4 zeros4() { return _mm_setzero_ps(); }
QILIN_SPU_INLINE F4 held_between(F4 x, F4 low, F4 high) { return _mm_min_ps(_mm_max_ps(x, low), high); }
// The largest exponent among the floats noted (as RunCheck has it).
struct Largest4 {
    __m128i most = _mm_setzero_si128();
    QILIN_SPU_INLINE void note(F4 v) {
        const __m128i w = _mm_castps_si128(v);
        most = _mm_max_epu8(most, _mm_add_epi32(w, w));
    }
    QILIN_SPU_INLINE bool reaches(int exponent) const {
        return (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_max_epu8(most, _mm_set1_epi8(static_cast<char>(exponent))), most)) & 0x8888) != 0;
    }
};
#else
QILIN_SPU_INLINE F4 load4(const uint8_t* p) { return vreinterpretq_f32_u8(vld1q_u8(p)); }
QILIN_SPU_INLINE void put(uint8_t* p, F4 v) { vst1q_u8(p, vreinterpretq_u8_u32(plus_zero(v).v)); }
QILIN_SPU_INLINE F4 add(F4 x, F4 y) { return vaddq_f32(x, y); }
QILIN_SPU_INLINE F4 sub(F4 x, F4 y) { return vsubq_f32(x, y); }
QILIN_SPU_INLINE F4 mul(F4 x, F4 y) { return vmulq_f32(x, y); }
QILIN_SPU_INLINE F4 fused_add(F4 x, F4 y, F4 z) { return vfmaq_f32(z, x, y); }
QILIN_SPU_INLINE F4 fused_from(F4 x, F4 y, F4 z) { return vfmsq_f32(z, x, y); }
QILIN_SPU_INLINE F4 swapped(F4 x) { return vrev64q_f32(x); }
QILIN_SPU_INLINE F4 even_pairs(F4 x) { return vtrn1q_f32(x, x); }
QILIN_SPU_INLINE F4 low_halves(F4 x, F4 y) { return vcombine_f32(vget_low_f32(x), vget_low_f32(y)); }
QILIN_SPU_INLINE F4 high_halves(F4 x, F4 y) { return vcombine_f32(vget_high_f32(x), vget_high_f32(y)); }
QILIN_SPU_INLINE F4 evens(F4 x, F4 y) { return vuzp1q_f32(x, y); }
QILIN_SPU_INLINE F4 odds(F4 x, F4 y) { return vuzp2q_f32(x, y); }
QILIN_SPU_INLINE F4 zip_low(F4 x, F4 y) { return vzip1q_f32(x, y); }
QILIN_SPU_INLINE F4 zip_high(F4 x, F4 y) { return vzip2q_f32(x, y); }
QILIN_SPU_INLINE F4 pick(F4 x, F4 y, F4 mask) { return vbslq_f32(vreinterpretq_u32_f32(mask), y, x); }
QILIN_SPU_INLINE F4 every(float v) { return vdupq_n_f32(v); }
QILIN_SPU_INLINE F4 zeros4() { return vdupq_n_f32(0.0f); }
QILIN_SPU_INLINE F4 held_between(F4 x, F4 low, F4 high) { return vminq_f32(vmaxq_f32(x, low), high); }
struct Largest4 {
    uint32x4_t most = vdupq_n_u32(0);
    QILIN_SPU_INLINE void note(F4 v) { most = vmaxq_u32(most, vshlq_n_u32(vreinterpretq_u32_f32(v), 1)); }
    QILIN_SPU_INLINE bool reaches(int exponent) const { return vmaxvq_u32(most) >= static_cast<uint32_t>(exponent) << 24; }
};
#endif

// A fused form as lifted code has it outside a checked run: on x86-64 a lane whose product's and sum's exponents or'd
// reach 254 has its four done exactly (spu_fp.hpp, relaxed_result): in double precision, where the product is exact and the
// sum, truncated twice, is truncated once. No number here is near the largest exponents, so the host's own conversions do
// (wide_lanes's care is for those), and flush what a single is too small for as it does. A transform of sound meets such
// lanes all the time, a product and a sum either side of 2. ARM64's test is of the sum alone, which the inputs' exponents
// have settled. (g_lanes_redone doesn't count the lanes done again here.)
#if QILIN_SPU_SSE2
template <bool negated>
QILIN_SPU_INLINE F4 fused_exactly(F4 x, F4 y, F4 z) {
#if QILIN_SPU_LOOPS_AVX2
    const __m256d product = _mm256_mul_pd(_mm256_cvtps_pd(x), _mm256_cvtps_pd(y)), addend = _mm256_cvtps_pd(z);
    return _mm256_cvtpd_ps(negated ? _mm256_sub_pd(addend, product) : _mm256_add_pd(product, addend));
#else
    const auto half = [](F4 a, F4 b, F4 c) {
        const __m128d product = _mm_mul_pd(_mm_cvtps_pd(a), _mm_cvtps_pd(b)), addend = _mm_cvtps_pd(c);
        return _mm_cvtpd_ps(negated ? _mm_sub_pd(addend, product) : _mm_add_pd(product, addend));
    };
    // (Not _mm_movelh_ps: spu_fp.hpp, fused_exact.)
    return _mm_castpd_ps(_mm_unpacklo_pd(_mm_castps_pd(half(x, y, z)), _mm_castps_pd(half(_mm_movehl_ps(x, x), _mm_movehl_ps(y, y), _mm_movehl_ps(z, z)))));
#endif
}
QILIN_SPU_INLINE int reaches_254(F4 product, F4 sum) {
    const __m128i both = _mm_and_si128(_mm_castps_si128(_mm_or_ps(product, sum)), _mm_set1_epi32(0x7fffffff));
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(both, _mm_set1_epi32(0x7effffff))));
}
QILIN_SPU_INLINE F4 fused_add_tested(F4 x, F4 y, F4 z) {
    const F4 product = _mm_mul_ps(x, y), sum = _mm_add_ps(product, z);
    if (reaches_254(product, sum)) [[unlikely]]
        return fused_exactly<false>(x, y, z);
    return sum;
}
QILIN_SPU_INLINE F4 fused_from_tested(F4 x, F4 y, F4 z) {
    const F4 product = _mm_mul_ps(x, y), sum = _mm_sub_ps(z, product);
    if (reaches_254(product, sum)) [[unlikely]]
        return fused_exactly<true>(x, y, z);
    return sum;
}
#else
QILIN_SPU_INLINE F4 fused_add_tested(F4 x, F4 y, F4 z) { return fused_add(x, y, z); }
QILIN_SPU_INLINE F4 fused_from_tested(F4 x, F4 y, F4 z) { return fused_from(x, y, z); }
template <bool negated>
QILIN_SPU_INLINE F4 fused_exactly(F4 x, F4 y, F4 z) { return negated ? fused_from(x, y, z) : fused_add(x, y, z); }  // (rounds once as it is)
#endif

// Which of a vector's quadwords have their fused form tested so (`last_often`: the last, where lanes are done again so often
// that it is quicker to do it each time and choose than to go two ways).
enum class Tested : uint8_t { none, last, last_often, every };

#if QILIN_SPU_LOOPS_AVX2
using F8 = __m256;
QILIN_SPU_INLINE F8 load8(const uint8_t* p) { return _mm256_loadu_ps(reinterpret_cast<const float*>(p)); }
QILIN_SPU_INLINE F8 clean(F8 v) { return _mm256_and_ps(v, _mm256_cmp_ps(v, _mm256_setzero_ps(), _CMP_NEQ_UQ)); }
QILIN_SPU_INLINE void put(uint8_t* p, F8 v) { _mm256_storeu_ps(reinterpret_cast<float*>(p), clean(v)); }
QILIN_SPU_INLINE F8 add(F8 x, F8 y) { return _mm256_add_ps(x, y); }
QILIN_SPU_INLINE F8 sub(F8 x, F8 y) { return _mm256_sub_ps(x, y); }
QILIN_SPU_INLINE F8 mul(F8 x, F8 y) { return _mm256_mul_ps(x, y); }
// (Two roundings, as the lifted code's on x86-64: not the processor's fused instruction.)
QILIN_SPU_INLINE F8 fused_add(F8 x, F8 y, F8 z) { return _mm256_add_ps(_mm256_mul_ps(x, y), z); }
QILIN_SPU_INLINE F8 fused_from(F8 x, F8 y, F8 z) { return _mm256_sub_ps(z, _mm256_mul_ps(x, y)); }
QILIN_SPU_INLINE F8 held_between(F8 x, F8 low, F8 high) { return _mm256_min_ps(_mm256_max_ps(x, low), high); }
QILIN_SPU_INLINE F8 swapped(F8 x) { return _mm256_permute_ps(x, _MM_SHUFFLE(2, 3, 0, 1)); }
QILIN_SPU_INLINE F8 even_pairs(F8 x) { return _mm256_moveldup_ps(x); }
QILIN_SPU_INLINE F8 low_halves(F8 x, F8 y) { return _mm256_shuffle_ps(x, y, _MM_SHUFFLE(1, 0, 1, 0)); }
QILIN_SPU_INLINE F8 high_halves(F8 x, F8 y) { return _mm256_shuffle_ps(x, y, _MM_SHUFFLE(3, 2, 3, 2)); }
QILIN_SPU_INLINE F8 pick(F8 x, F8 y, F8 mask) { return _mm256_blendv_ps(x, y, mask); }
QILIN_SPU_INLINE F8 joined(F4 low, F4 high) { return _mm256_insertf128_ps(_mm256_castps128_ps256(low), high, 1); }
QILIN_SPU_INLINE F4 low(F8 v) { return _mm256_castps256_ps128(v); }
QILIN_SPU_INLINE F4 high(F8 v) { return _mm256_extractf128_ps(v, 1); }
struct Largest8 {
    __m256i most = _mm256_setzero_si256();
    QILIN_SPU_INLINE void note(F8 v) {
        const __m256i w = _mm256_castps_si256(v);
        most = _mm256_max_epu8(most, _mm256_add_epi32(w, w));
    }
    QILIN_SPU_INLINE bool reaches(int exponent) const {
        return (static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_max_epu8(most, _mm256_set1_epi8(static_cast<char>(exponent))), most))) & 0x88888888u) != 0;
    }
};
QILIN_SPU_INLINE F8 tested_add8(F8 x, F8 y, F8 z, F8 sum, int lanes) {
    const F4 first = lanes & 0x0f ? fused_add_tested(low(x), low(y), low(z)) : low(sum), second = lanes & 0xf0 ? fused_add_tested(high(x), high(y), high(z)) : high(sum);
    return joined(first, second);
}
QILIN_SPU_INLINE F8 tested_from8(F8 x, F8 y, F8 z, F8 sum, int lanes) {
    const F4 first = lanes & 0x0f ? fused_from_tested(low(x), low(y), low(z)) : low(sum), second = lanes & 0xf0 ? fused_from_tested(high(x), high(y), high(z)) : high(sum);
    return joined(first, second);
}
QILIN_SPU_INLINE int reaches_254(F8 product, F8 sum) {
    const __m256i both = _mm256_and_si256(_mm256_castps_si256(_mm256_or_ps(product, sum)), _mm256_set1_epi32(0x7fffffff));
    return _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpgt_epi32(both, _mm256_set1_epi32(0x7effffff))));
}
template <Tested tested>
QILIN_SPU_INLINE F8 fused_add_as(F8 x, F8 y, F8 z) {
    const F8 product = _mm256_mul_ps(x, y), sum = _mm256_add_ps(product, z);
    if constexpr (tested == Tested::none) return sum;
    if constexpr (tested == Tested::last_often) {
        const __m256i again = _mm256_set1_epi32(-int{(reaches_254(product, sum) & 0xf0) != 0});
        const F4 exact = fused_exactly<false>(high(x), high(y), high(z));
        return _mm256_insertf128_ps(sum, _mm_blendv_ps(high(sum), exact, _mm_castsi128_ps(_mm256_castsi256_si128(again))), 1);
    }
    if (const int lanes = reaches_254(product, sum) & (tested == Tested::last ? 0xf0 : 0xff)) [[unlikely]]
        return tested_add8(x, y, z, sum, lanes);
    return sum;
}
template <Tested tested>
QILIN_SPU_INLINE F8 fused_from_as(F8 x, F8 y, F8 z) {
    const F8 product = _mm256_mul_ps(x, y), sum = _mm256_sub_ps(z, product);
    if constexpr (tested == Tested::none) return sum;
    if (const int lanes = reaches_254(product, sum) & (tested == Tested::last ? 0xf0 : 0xff)) [[unlikely]]
        return tested_from8(x, y, z, sum, lanes);
    return sum;
}
#endif
template <Tested tested>
QILIN_SPU_INLINE F4 fused_add_as(F4 x, F4 y, F4 z) {
    if constexpr (tested == Tested::none) return fused_add(x, y, z);
    else return fused_add_tested(x, y, z);
}
template <Tested tested>
QILIN_SPU_INLINE F4 fused_from_as(F4 x, F4 y, F4 z) {
    if constexpr (tested == Tested::none) return fused_from(x, y, z);
    else return fused_from_tested(x, y, z);
}

// The widest vector here, by name for the loops that take 32 bytes an iteration as one or as two.
#if QILIN_SPU_LOOPS_AVX2
struct Wide8 {
    using F = F8;
    using Largest = Largest8;
    static constexpr uint32_t kBytes = 32;
    static QILIN_SPU_INLINE F load(const uint8_t* p) { return load8(p); }
    static QILIN_SPU_INLINE F both(F4 v) { return joined(v, v); }
};
using Widest = Wide8;
#else
struct Wide4 {
    using F = F4;
    using Largest = Largest4;
    static constexpr uint32_t kBytes = 16;
    static QILIN_SPU_INLINE F load(const uint8_t* p) { return load4(p); }
    static QILIN_SPU_INLINE F both(F4 v) { return v; }
};
using Widest = Wide4;
#endif

// What a kernel returns: 0, or how many times round the lifted loop goes before it is asked again, when it wouldn't do any
// (where a loop's memory is laid out so that it can't, asking at every iteration would cost more than the iteration).
inline constexpr uint32_t kHoldOff = 32;

// ---- addresses ----
// `bytes` from `at` lie in the local store, at a multiple of 16, without wrapping.
QILIN_SPU_INLINE bool inside(uint32_t at, uint64_t bytes) { return (at & 15u) == 0 && uint64_t{at} + bytes <= kSpuLocalStore; }
QILIN_SPU_INLINE bool apart(uint32_t x, uint64_t x_bytes, uint32_t y, uint64_t y_bytes) { return uint64_t{x} + x_bytes <= y || uint64_t{y} + y_bytes <= x; }
// A register whose four words went up by `by` a time, `times` times.
QILIN_SPU_INLINE void advance(SpuReg& r, uint32_t by, uint32_t times) { r = a(r, splat(by * times)); }
QILIN_SPU_INLINE void advance(SpuReg& r, const SpuReg& by, uint32_t times) {
    r = a(r, quad(by.w[0] * times, by.w[1] * times, by.w[2] * times, by.w[3] * times));
}
// The exponents below which a kernel's inputs keep every result of an iteration far below 254: sums of sixteen products
// with factors below 2^2 (kFactor), or products of two inputs (kProduct).
inline constexpr int kLarge = 227, kProduct = 180, kFactor = 128;
QILIN_SPU_INLINE bool factors_fit(std::initializer_list<const SpuReg*> factors) {
    Largest4 most;
    for (const SpuReg* const f : factors) most.note(floats(*f));
    return !most.reaches(kFactor + 1);
}

// ---- the mixer: to[i] += from[i], two quadwords an iteration while `end` is above `i` (which goes up by two) ----
QILIN_SPU_NOINLINE inline uint32_t mix(uint8_t* ls, SpuReg& to, SpuReg& from, SpuReg& i, const SpuReg& end) {
    if (!on()) return kHoldOff;
    const int64_t left = (int64_t{static_cast<int32_t>(end.w[0])} - static_cast<int32_t>(i.w[0]) + 1) / 2 - 1;
    const uint32_t d = to.w[0], s = from.w[0];
    if (left < 1) return 0;
    if (left > kSpuLocalStore / 32) return kHoldOff;
    const auto n = static_cast<uint32_t>(left);
    if (!inside(d, 32u * n) || !inside(s, 32u * n) || (d != s && !apart(d, 32u * n, s, 32u * n))) return kHoldOff;
    uint32_t k = 0;
    // (An add's one test is of its result: exponent 254 or more, here a few iterations' together.)
    constexpr uint32_t kAtOnce = 4;
    for (; k + kAtOnce <= n; k += kAtOnce) {
        using W = Widest;
        W::Largest most;
        W::F sums[kAtOnce * 32 / W::kBytes];
        for (uint32_t j = 0; j < kAtOnce * 32 / W::kBytes; ++j) {
            const uint32_t at = 32 * k + j * W::kBytes;
            sums[j] = add(W::load(ls + d + at), W::load(ls + s + at));
            most.note(sums[j]);
        }
        if (most.reaches(254)) [[unlikely]] break;
        for (uint32_t j = 0; j < kAtOnce * 32 / W::kBytes; ++j) put(ls + d + 32 * k + j * W::kBytes, sums[j]);
    }
    advance(to, 32, k), advance(from, 32, k), advance(i, 2, k);
    return 0;
}
// base[i] += from[i], a quadword an iteration; `offset` is from `base`, and `i` goes up by one below `end`.
QILIN_SPU_NOINLINE inline uint32_t accumulate(uint8_t* ls, SpuReg& offset, SpuReg& from, SpuReg& i, const SpuReg& base, const SpuReg& end) {
    if (!on()) return kHoldOff;
    const int64_t left = int64_t{static_cast<int32_t>(end.w[0])} - static_cast<int32_t>(i.w[0]) - 1;
    const uint32_t d = offset.w[0] + base.w[0], s = from.w[0];
    if (left < 1) return 0;
    if (left > kSpuLocalStore / 16) return kHoldOff;
    const auto n = static_cast<uint32_t>(left);
    if (!inside(d, 16u * n) || !inside(s, 16u * n) || (d != s && !apart(d, 16u * n, s, 16u * n))) return kHoldOff;
    uint32_t k = 0;
    for (; k + 2 <= n; k += 2) {
        const F4 x = add(load4(ls + d + 16 * k), load4(ls + s + 16 * k)), y = add(load4(ls + d + 16 * k + 16), load4(ls + s + 16 * k + 16));
        Largest4 most;
        most.note(x), most.note(y);
        if (most.reaches(254)) [[unlikely]] break;
        put(ls + d + 16 * k, x), put(ls + d + 16 * k + 16, y);
    }
    advance(offset, 16, k), advance(from, 16, k), advance(i, 1, k);
    return 0;
}

// ---- a volume ramp over eight channels: to = from * gain, the gain's two quadwords each going up by a step first ----
QILIN_SPU_NOINLINE inline uint32_t ramp(uint8_t* ls, SpuReg& to, SpuReg& from, SpuReg& i, SpuReg& gain0, SpuReg& gain1, const SpuReg& step0, const SpuReg& step1, const SpuReg& end) {
    if (!on()) return kHoldOff;
    const int64_t left = (int64_t{static_cast<int32_t>(end.w[0])} - static_cast<int32_t>(i.w[0]) + 1) / 2 - 1;
    const uint32_t d = to.w[0], s = from.w[0];
    if (left < 1) return 0;
    if (left > kSpuLocalStore / 32) return kHoldOff;
    const auto n = static_cast<uint32_t>(left);
    if (!inside(d, 32u * n) || !inside(s, 32u * n) || (d != s && !apart(d, 32u * n, s, 32u * n))) return kHoldOff;
    {
        // The gains can't grow past the sum of their start and every step: below 2^53 + 2^53 * 8192.
        Largest4 most;
        most.note(floats(gain0)), most.note(floats(gain1)), most.note(floats(step0)), most.note(floats(step1));
        if (most.reaches(kProduct - 14)) return kHoldOff;
    }
    uint32_t k = 0;
#if QILIN_SPU_LOOPS_AVX2
    F8 gain = joined(floats(gain0), floats(gain1));
    const F8 step = joined(floats(step0), floats(step1));
    for (; k < n; ++k) {
        const F8 x = load8(ls + s + 32 * k), next = add(gain, step);
        Largest8 most;
        most.note(x);
        if (most.reaches(kProduct)) [[unlikely]] break;
        gain = next;
        put(ls + d + 32 * k, mul(x, gain));
    }
    if (k == 0) return kHoldOff;
    gain0 = vec(_mm_castps_si128(low(gain))), gain1 = plus_zero(high(gain));
#else
    F4 g0 = floats(gain0), g1 = floats(gain1);
    const F4 up0 = floats(step0), up1 = floats(step1);
    for (; k < n; ++k) {
        const F4 x = load4(ls + s + 32 * k), y = load4(ls + s + 32 * k + 16);
        Largest4 most;
        most.note(x), most.note(y);
        if (most.reaches(kProduct)) [[unlikely]] break;
        g0 = add(g0, up0), g1 = add(g1, up1);
        put(ls + d + 32 * k, mul(x, g0)), put(ls + d + 32 * k + 16, mul(y, g1));
    }
    if (k == 0) return kHoldOff;
    gain0 = vec(vec_bits(g0)), gain1 = plus_zero(g1);
#endif
    // (The first's zero stays as the add left it: the lifted loop's does, as nothing can tell. The second's is put right there.)
    advance(to, 32, k), advance(from, 32, k), advance(i, 2, k);
    return 0;
}

// ---- the resampler: eight channels a frame, between the frames either side of `position`, which goes up by `step` ----
// frame = from[whole] * (1 - part) + from[whole + 1] * part. Of the two fused forms the second quadword's is tested.
QILIN_SPU_NOINLINE inline uint32_t resample(uint8_t* ls, SpuReg& to, SpuReg& position, SpuReg& i, const SpuReg& from, const SpuReg& step, const SpuReg& end) {
    if (!on()) return kHoldOff;
    // (The loop ends where `i` is `end`: it goes round at least once more.)
    const uint32_t left = end.w[0] - i.w[0] - 1, d = to.w[0], s = from.w[0];
    if (left < 1) return 0;
    if (left > kSpuLocalStore / 32 || !inside(d, 32u * left) || (s & 15u)) return kHoldOff;
    // The position's other lanes hold whatever was beside it, and are added too: none may grow large.
    Largest4 most;
    most.note(floats(position)), most.note(floats(step));
    if (most.reaches(127 + 23)) return kHoldOff;
    F4 at = floats(position);
    const F4 up = floats(step);
    uint32_t k = 0;
    for (; k < left; ++k) {
#if QILIN_SPU_SSE2
        const int32_t whole = _mm_cvttss_si32(at);
        const F4 floor = _mm_cvtepi32_ps(_mm_shuffle_epi32(_mm_cvttps_epi32(at), 0)), here = _mm_shuffle_ps(at, at, 0);
#else
        const int32_t whole = vcvts_s32_f32(vgetq_lane_f32(at, 0));
        const F4 floor = vcvtq_f32_s32(vdupq_n_s32(whole)), here = vdupq_laneq_f32(at, 0);
#endif
        // (Past 2^23, where the lifted code takes the position as whole, it isn't here: no frame is so far.)
        if (whole < 0 || whole > static_cast<int32_t>(kSpuLocalStore / 32)) break;
        const uint32_t source = s + 32u * static_cast<uint32_t>(whole), target = d + 32 * k;
        if (uint64_t{source} + 64 > kSpuLocalStore || !apart(source, 64, target, 32)) break;
        const F4 part = sub(here, floor), rest = sub(every(1.0f), part);
#if QILIN_SPU_LOOPS_AVX2
        const F8 x = load8(ls + source), y = load8(ls + source + 32);
        Largest8 large;
        large.note(x), large.note(y);
        if (large.reaches(kLarge)) [[unlikely]] break;
        put(ls + target, fused_add_as<Tested::last>(y, joined(part, part), mul(x, joined(rest, rest))));
#else
        const F4 x0 = load4(ls + source), x1 = load4(ls + source + 16), y0 = load4(ls + source + 32), y1 = load4(ls + source + 48);
        Largest4 large;
        large.note(x0), large.note(x1), large.note(y0), large.note(y1);
        if (large.reaches(kLarge)) [[unlikely]] break;
        put(ls + target, fused_add(y0, part, mul(x0, rest)));
        put(ls + target + 16, fused_add_tested(y1, part, mul(x1, rest)));
#endif
        at = add(at, up);
    }
    if (k == 0) return kHoldOff;
    position = plus_zero(at);
    advance(to, 32, k), advance(i, 1, k);
    return 0;
}

// ---- the reverb's transform: radix-4 passes from one buffer to the other ----
// One of its butterflies on a vector of complex numbers: from x0..x3 (a quarter of the buffer apart) to y0..y3, with three
// factors, each as its real parts (`a`) and its imaginary parts with the signs the transform's direction asks for (`b`).
struct Factors {
    SpuReg second_a, second_b, third_a, third_b, first_a, first_b;  // for x0 - x2, for x1 - x3, and for the sums and differences of those
};
template <typename W>
struct WideFactors {
    typename W::F second_a, second_b, third_a, third_b, first_a, first_b;
    explicit QILIN_SPU_INLINE WideFactors(const Factors& f)
        : second_a(W::both(floats(f.second_a))), second_b(W::both(floats(f.second_b))), third_a(W::both(floats(f.third_a))), third_b(W::both(floats(f.third_b))),
          first_a(W::both(floats(f.first_a))), first_b(W::both(floats(f.first_b))) {}
};
struct Places {
    const uint8_t* x[4];
    uint8_t* y[4];
};
// (`last`: which of y3's fused forms lifted code does outside a checked run.)
template <typename W, bool scaled, Tested last>
QILIN_SPU_INLINE void butterfly(const Places& p, uint32_t at, const WideFactors<W>& f, typename W::F scale) {
    using F = typename W::F;
    const F x0 = W::load(p.x[0] + at), x1 = W::load(p.x[1] + at), x2 = W::load(p.x[2] + at), x3 = W::load(p.x[3] + at);
    const F d = sub(x0, x2), e = sub(x1, x3), s = add(x0, x2), t = add(x1, x3);
    const F e_turned = fused_add(f.third_b, swapped(e), mul(e, f.third_a)), d_turned = fused_add(f.second_b, swapped(d), mul(d, f.second_a));
    const F u = sub(s, t), v = sub(d_turned, e_turned);
    F y0 = add(s, t), y2 = add(d_turned, e_turned);
    F y1 = fused_add(f.first_b, swapped(u), mul(f.first_a, u));
    F y3 = fused_add_as<last>(f.first_b, swapped(v), mul(f.first_a, v));
    if constexpr (scaled) y0 = mul(y0, scale), y1 = mul(y1, scale), y2 = mul(y2, scale), y3 = mul(y3, scale);
    put(p.y[0] + at, y0), put(p.y[1] + at, y1), put(p.y[2] + at, y2), put(p.y[3] + at, y3);
}
// An iteration of the lifted loops: 32 bytes of each, whose second quadword's y3 is outside the checked run, but where the
// results are scaled (the forms outside runs are then plain multiplies). False, and nothing written (the places read may be
// those written), if an input is too large.
template <bool scaled>
QILIN_SPU_INLINE bool butterflies(const Places& p, uint32_t at, const WideFactors<Widest>& f, Widest::F scale) {
    Widest::Largest most;
    for (const uint8_t* const x : p.x)
        for (uint32_t part = 0; part < 32; part += Widest::kBytes) most.note(Widest::load(x + at + part));
    if (most.reaches(kLarge)) [[unlikely]]
        return false;
#if QILIN_SPU_LOOPS_AVX2
    butterfly<Wide8, scaled, scaled ? Tested::none : Tested::last_often>(p, at, f, scale);
#else
    butterfly<Wide4, scaled, Tested::none>(p, at, f, scale);
    butterfly<Wide4, scaled, scaled ? Tested::none : Tested::last>(p, at + 16, f, scale);
#endif
    return true;
}
// What is written apart from what is read, or just there (an iteration reads all four places before it writes them, and no
// other iteration reads or writes there).
QILIN_SPU_INLINE bool all_apart(const uint32_t (&x)[4], uint32_t x_bytes, const uint32_t (&y)[4], uint32_t y_bytes) {
    for (unsigned j = 0; j < 4; ++j) {
        if (!inside(x[j], x_bytes) || !inside(y[j], y_bytes)) return false;
        for (unsigned k = 0; k < 4; ++k) {
            if (x[k] != y[j] && !apart(x[k], x_bytes, y[j], y_bytes)) return false;
            if (k < j && !apart(y[k], y_bytes, y[j], y_bytes)) return false;
        }
    }
    return true;
}
// One group of butterflies with the same factors: `i` goes up to `end`. `scale` multiplies the results, if there is one.
template <bool scaled>
QILIN_SPU_NOINLINE uint32_t group(uint8_t* ls, SpuReg& i, SpuReg& x0, SpuReg& x1, SpuReg& x2, SpuReg& x3, SpuReg& y0, SpuReg& y1, SpuReg& y2, SpuReg& y3, const SpuReg& end,
                              const Factors& factors, const SpuReg& scale) {
    if (!on()) return kHoldOff;
    const uint32_t left = end.w[0] - i.w[0] - 1;
    if (left < 1) return 0;
    if (left > kSpuLocalStore / 32) return kHoldOff;
    const uint32_t x[4] = {x0.w[0], x1.w[0], x2.w[0], x3.w[0]}, y[4] = {y0.w[0], y1.w[0], y2.w[0], y3.w[0]};
    if (!all_apart(x, 32 * left, y, 32 * left)) return kHoldOff;
    if (!factors_fit({&factors.second_a, &factors.second_b, &factors.third_a, &factors.third_b, &factors.first_a, &factors.first_b}) || (scaled && !factors_fit({&scale}))) return kHoldOff;
    const Places places{{ls + x[0], ls + x[1], ls + x[2], ls + x[3]}, {ls + y[0], ls + y[1], ls + y[2], ls + y[3]}};
    const WideFactors<Widest> wide(factors);
    const Widest::F by = Widest::both(floats(scale));
    uint32_t k = 0;
    while (k < left && butterflies<scaled>(places, 32 * k, wide, by)) ++k;
    if (k == 0) return kHoldOff;
    for (SpuReg* const r : {&x0, &x1, &x2, &x3, &y0, &y1, &y2, &y3}) advance(*r, 32, k);
    advance(i, 1, k);
    return 0;
}
QILIN_SPU_INLINE uint32_t fft_group(uint8_t* ls, SpuReg& i, SpuReg& x0, SpuReg& x1, SpuReg& x2, SpuReg& x3, SpuReg& y0, SpuReg& y1, SpuReg& y2, SpuReg& y3, const SpuReg& end,
                                const SpuReg& second_a, const SpuReg& second_b, const SpuReg& third_a, const SpuReg& third_b, const SpuReg& first_a, const SpuReg& first_b) {
    return group<false>(ls, i, x0, x1, x2, x3, y0, y1, y2, y3, end, {second_a, second_b, third_a, third_b, first_a, first_b}, first_a);
}
QILIN_SPU_INLINE uint32_t fft_group_scaled(uint8_t* ls, SpuReg& i, SpuReg& x0, SpuReg& x1, SpuReg& x2, SpuReg& x3, SpuReg& y0, SpuReg& y1, SpuReg& y2, SpuReg& y3, const SpuReg& end,
                                       const SpuReg& second_a, const SpuReg& second_b, const SpuReg& third_a, const SpuReg& third_b, const SpuReg& first_a, const SpuReg& first_b,
                                       const SpuReg& scale) {
    return group<true>(ls, i, x0, x1, x2, x3, y0, y1, y2, y3, end, {second_a, second_b, third_a, third_b, first_a, first_b}, scale);
}
// A pass's groups after its first, all but the last: group `g` (in units of `per_group`, up to `half`) reads on where the
// one before stopped and writes 32 * `quarter` bytes at 16 * g. Its factors come from the table at 4 * g and 8 * g, their
// signs by `signs` (ones and minus ones) and `minus` (ones where the first factor's imaginary part changes sign).
// `third_at` is where its third quarter of outputs goes, less `to`; it goes up by `apart_by`.
QILIN_SPU_NOINLINE inline uint32_t fft_groups(uint8_t* ls, SpuReg& g, SpuReg& third_at, SpuReg& x0, SpuReg& x1, SpuReg& x2, SpuReg& x3, const SpuReg& to, const SpuReg& table,
                                          const SpuReg& quarter, const SpuReg& per_group, const SpuReg& half, const SpuReg& count, const SpuReg& apart_by, const SpuReg& fourth_offset,
                                          const SpuReg& signs, const SpuReg& minus) {
    if (!on()) return kHoldOff;
    const uint32_t m = quarter.w[0], step = per_group.w[0], limit = half.w[0], each = count.w[0], out = to.w[0], factors = table.w[0], first = g.w[0];
    // The shape every pass has; anything else is the lifted code's.
    if (m < 4 || m > 0x4000 || (m & 3u) || step != 2 * m || each != m / 4 || limit > 0x8000 || first == 0 || first >= limit || first % step != 0 || limit % step != 0 ||
        third_at.w[0] != 16 * first + 8 * m || apart_by.w[0] != 32 * m || fourth_offset.w[0] != 24 * m)
        return kHoldOff;
    const uint32_t groups = (limit - first) / step - 1;  // (the last is left)
    if (groups < 1) return 0;
    const uint32_t x[4] = {x0.w[0], x1.w[0], x2.w[0], x3.w[0]}, bytes = groups * each * 32;
    if (!inside(out, uint64_t{16} * limit) || !inside(factors, uint64_t{8} * limit) || !apart(factors, uint64_t{8} * limit, out, uint64_t{16} * limit)) return kHoldOff;
    for (const uint32_t from : x)
        if (!inside(from, bytes) || !apart(from, bytes, out, uint64_t{16} * limit)) return kHoldOff;
    if (!factors_fit({&signs})) return kHoldOff;
    uint32_t done = 0;
    for (; done < groups; ++done) {
        const uint32_t at = first + done * step;
        const SpuReg near = load(ls, factors + 4 * at), far = load(ls, factors + 8 * at);
        const F4 near_a = floats(splat(near.w[0])), near_b = floats(splat(near.w[1])), far_a = floats(splat(far.w[0])), far_b = floats(splat(far.w[1]));
        Largest4 most;
        most.note(floats(near)), most.note(floats(far));
        if (most.reaches(kFactor + 1)) break;
        const Factors f{vec(vec_bits(near_a)),
                        vec(vec_bits(mul(near_b, floats(signs)))),
                        vec(vec_bits(sub(zeros4(), near_b))),
                        vec(vec_bits(mul(near_a, floats(signs)))),
                        vec(vec_bits(far_a)),
                        vec(vec_bits(pick(far_b, sub(zeros4(), far_b), floats(minus))))};
        const uint32_t read = done * each * 32;
        uint8_t* const write = ls + out + 16 * at;
        const Places places{{ls + x[0] + read, ls + x[1] + read, ls + x[2] + read, ls + x[3] + read}, {write, write + 16 * m, write + 8 * m, write + 24 * m}};
        const WideFactors<Widest> wide(f);
        uint32_t k = 0;
        while (k < each && butterflies<false>(places, 32 * k, wide, wide.first_a)) ++k;
        if (k < each) [[unlikely]] break;  // (the lifted code does the whole group: its inputs are as they were)
    }
    if (done == 0) return kHoldOff;
    for (SpuReg* const r : {&x0, &x1, &x2, &x3}) advance(*r, each * 32, done);
    advance(g, per_group, done), advance(third_at, apart_by, done);
    return 0;
}
// The first pass, each butterfly with factors of its own: two an iteration, their four results side by side. The table's
// numbers at `i4` and a half further are the second's and third's, those at `far` the first's.
template <typename W>
struct FirstPass {
    using F = typename W::F;
    F y0, y1, y2, y3;
    typename W::Largest most;
    QILIN_SPU_INLINE FirstPass(F x0, F x1, F x2, F x3, F near, F half, F far0_a, F far0_b, F far1_a, F far1_b, F minus, F zero, F near_b, F half_b) {
        // (near_b, half_b: the imaginary parts doubled, each second or first of them negated: the caller's shuffle.)
        most.note(x0), most.note(x1), most.note(x2), most.note(x3), factor.note(near), factor.note(half), factor.note(far0_a), factor.note(far0_b), factor.note(far1_a), factor.note(far1_b);
        const F d = sub(x0, x2), e = sub(x1, x3), s = add(x0, x2), t = add(x1, x3);
        const F d_turned = fused_add(swapped(d), near_b, mul(d, even_pairs(near))), e_turned = fused_add(swapped(e), half_b, mul(e, even_pairs(half)));
        const F s0 = low_halves(s, d_turned), s1 = high_halves(s, d_turned), t0 = low_halves(t, e_turned), t1 = high_halves(t, e_turned);
        const F u0 = sub(s0, t0), u1 = sub(s1, t1);
        y0 = add(s0, t0), y2 = add(s1, t1);
        y1 = fused_add_as<Tested::every>(pick(far0_b, sub(zero, far0_b), minus), swapped(u0), mul(far0_a, u0));
        y3 = fused_add_as<Tested::every>(pick(far1_b, sub(zero, far1_b), minus), swapped(u1), mul(far1_a, u1));
    }
    typename W::Largest factor;
    QILIN_SPU_INLINE bool fits() const { return !most.reaches(kLarge) && !factor.reaches(kFactor + 1); }
};
QILIN_SPU_NOINLINE inline uint32_t fft_first(uint8_t* ls, SpuReg& to, SpuReg& far, SpuReg& offset, SpuReg& i, const SpuReg& from, const SpuReg& table, const SpuReg& quarter,
                                         const SpuReg& half, const SpuReg& three, const SpuReg& end, const SpuReg& choose, const SpuReg& minus) {
    if (!on()) return kHoldOff;
    const uint32_t limit = end.w[0], at = i.w[0], bytes = quarter.w[0], x = from.w[0], y = to.w[0], factors = table.w[0], last = far.w[0], o = offset.w[0];
    if (limit > 0x8000 || at >= limit || (limit & 3u) || (at & 3u)) return kHoldOff;
    const uint32_t left = (limit - at) / 4 - 1;
    if (left < 2) return 0;
    if (bytes != 4 * limit || half.w[0] != 2 * bytes || three.w[0] != 3 * bytes) return kHoldOff;
    const uint32_t x_bytes = 16 * left;
    if (o > bytes || !inside(x + o, uint64_t{3} * bytes + x_bytes) || !inside(y, 64 * left) || !inside(factors + o, uint64_t{bytes} + x_bytes) || !inside(last, 32 * left)) return kHoldOff;
    if (!apart(x + o, uint64_t{3} * bytes + x_bytes, y, 64 * left) || !apart(factors + o, uint64_t{bytes} + x_bytes, y, 64 * left) || !apart(last, 32 * left, y, 64 * left)) return kHoldOff;
    // How the imaginary parts are doubled, the control's two forms: (b, -b) and (-b, b) of each pair.
    const bool second = choose.w[0] == 0x04050607u && choose.w[1] == 0x14151617u && choose.w[2] == 0x0C0D0E0Fu && choose.w[3] == 0x1C1D1E1Fu;
    const bool first = choose.w[0] == 0x14151617u && choose.w[1] == 0x04050607u && choose.w[2] == 0x1C1D1E1Fu && choose.w[3] == 0x0C0D0E0Fu;
    if (!second && !first) return kHoldOff;
    const SpuReg negated = second ? quad(0, 0xffffffffu, 0, 0xffffffffu) : quad(0xffffffffu, 0, 0xffffffffu, 0);
    const uint8_t* const p = ls + x + o;
    const uint8_t* const near = ls + factors + o;
    const uint8_t* const own = ls + last;
    uint8_t* const q = ls + y;
    uint32_t k = 0;
#if QILIN_SPU_LOOPS_AVX2
    const F8 negate = joined(floats(negated), floats(negated)), signs = joined(floats(minus), floats(minus)), zero = _mm256_setzero_ps();
    const auto imaginary = [&](F8 w) {
        const F8 twice = _mm256_movehdup_ps(w);
        return pick(twice, sub(zero, twice), negate);
    };
    for (; k + 2 <= left; k += 2) {
        const uint32_t a16 = 16 * k;
        const F8 n = load8(near + a16), h = load8(near + bytes + a16);
        // Of each quadword at `own` the first two words, doubled: iterations k and k + 1, each a first and a second.
        const F4 w0 = load4(own + 32 * k), w1 = load4(own + 32 * k + 16), w2 = load4(own + 32 * k + 32), w3 = load4(own + 32 * k + 48);
        const F8 w02 = joined(w0, w2), w13 = joined(w1, w3);
        const FirstPass<Wide8> b(load8(p + a16), load8(p + bytes + a16), load8(p + 2 * bytes + a16), load8(p + 3 * bytes + a16), n, h, _mm256_permute_ps(w02, 0x00),
                                 _mm256_permute_ps(w02, 0x55), _mm256_permute_ps(w13, 0x00), _mm256_permute_ps(w13, 0x55), signs, zero, imaginary(n), imaginary(h));
        if (!b.fits()) [[unlikely]] break;
        const F8 y0 = clean(b.y0), y1 = clean(b.y1), y2 = clean(b.y2), y3 = clean(b.y3);
        const auto store8 = [&](uint32_t to_byte, F8 v) { _mm256_storeu_ps(reinterpret_cast<float*>(q + 64 * k + to_byte), v); };
        store8(0, _mm256_permute2f128_ps(y0, y1, 0x20)), store8(32, _mm256_permute2f128_ps(y2, y3, 0x20));
        store8(64, _mm256_permute2f128_ps(y0, y1, 0x31)), store8(96, _mm256_permute2f128_ps(y2, y3, 0x31));
    }
#else
    const F4 negate = floats(negated), signs = floats(minus), zero = zeros4();
    const auto imaginary = [&](F4 w) {
        const F4 twice = even_pairs(swapped(w));
        return pick(twice, sub(zero, twice), negate);
    };
    const auto word = [](const uint8_t* w) { return floats(splat(ls_word(w, 0))); };
    for (; k < left; ++k) {
        const uint32_t a16 = 16 * k;
        const F4 n = load4(near + a16), h = load4(near + bytes + a16);
        const uint8_t* const w = own + 32 * k;
        const FirstPass<Wide4> b(load4(p + a16), load4(p + bytes + a16), load4(p + 2 * bytes + a16), load4(p + 3 * bytes + a16), n, h, word(w), word(w + 4), word(w + 16), word(w + 20), signs,
                                 zero, imaginary(n), imaginary(h));
        if (!b.fits()) [[unlikely]] break;
        put(q + 64 * k, b.y0), put(q + 64 * k + 16, b.y1), put(q + 64 * k + 32, b.y2), put(q + 64 * k + 48, b.y3);
    }
#endif
    if (k == 0) return kHoldOff;
    advance(to, 64, k), advance(far, 32, k), advance(offset, 16, k), advance(i, 4, k);
    return 0;
}
// The pass of two that a size of an odd power of two ends with, 64 bytes of each half an iteration: sums and differences,
// `scale` times each input where there is one (its last difference is tested). In place is fine: each iteration writes
// where it read.
template <bool scaled>
QILIN_SPU_NOINLINE uint32_t halves_joined(uint8_t* ls, SpuReg& i, SpuReg& x0, SpuReg& x1, SpuReg& y0, SpuReg& y1, const SpuReg& end, const SpuReg& scale) {
    if (!on()) return kHoldOff;
    const uint32_t left = end.w[0] - i.w[0] - 1;
    if (left < 1) return 0;
    if (left > kSpuLocalStore / 64) return kHoldOff;
    const uint32_t from[2] = {x0.w[0], x1.w[0]}, to[2] = {y0.w[0], y1.w[0]}, bytes = 64 * left;
    for (unsigned j = 0; j < 2; ++j) {
        if (!inside(from[j], bytes) || !inside(to[j], bytes)) return kHoldOff;
        for (unsigned k = 0; k < 2; ++k)
            if (from[k] != to[j] && !apart(from[k], bytes, to[j], bytes)) return kHoldOff;
    }
    if (!apart(to[0], bytes, to[1], bytes) || (scaled && !factors_fit({&scale}))) return kHoldOff;
    using W = Widest;
    constexpr uint32_t kParts = 64 / W::kBytes;
    const W::F by = W::both(floats(scale));
    uint32_t k = 0;
    for (; k < left; ++k) {
        W::F x[kParts], y[kParts];
        W::Largest most;
        for (uint32_t j = 0; j < kParts; ++j) {
            x[j] = W::load(ls + from[0] + 64 * k + j * W::kBytes), y[j] = W::load(ls + from[1] + 64 * k + j * W::kBytes);
            most.note(x[j]), most.note(y[j]);
        }
        if (most.reaches(kLarge)) [[unlikely]] break;
        for (uint32_t j = 0; j < kParts; ++j) {
            W::F sum, difference;
            if constexpr (scaled) {
                const W::F once = mul(x[j], by);
                sum = fused_add(y[j], by, once);
                difference = j + 1 == kParts ? fused_from_as<Tested::last>(y[j], by, once) : fused_from(y[j], by, once);
            } else {
                sum = add(x[j], y[j]), difference = sub(x[j], y[j]);
            }
            put(ls + to[0] + 64 * k + j * W::kBytes, sum), put(ls + to[1] + 64 * k + j * W::kBytes, difference);
        }
    }
    if (k == 0) return kHoldOff;
    for (SpuReg* const r : {&x0, &x1, &y0, &y1}) advance(*r, 64, k);
    advance(i, 1, k);
    return 0;
}
QILIN_SPU_INLINE uint32_t fft_two(uint8_t* ls, SpuReg& i, SpuReg& x0, SpuReg& x1, SpuReg& y0, SpuReg& y1, const SpuReg& end) { return halves_joined<false>(ls, i, x0, x1, y0, y1, end, end); }
QILIN_SPU_INLINE uint32_t fft_two_scaled(uint8_t* ls, SpuReg& i, SpuReg& x0, SpuReg& x1, SpuReg& y0, SpuReg& y1, const SpuReg& end, const SpuReg& scale) {
    return halves_joined<true>(ls, i, x0, x1, y0, y1, end, scale);
}

// ---- the reverb: a spectrum times a spectrum, complex numbers of two floats, 32 bytes an iteration ----
QILIN_SPU_NOINLINE inline uint32_t multiply_spectra(uint8_t* ls, SpuReg& to, SpuReg& x, SpuReg& y, SpuReg& i, const SpuReg& end, const SpuReg& swap, const SpuReg& low_zip, const SpuReg& high_zip) {
    if (!on()) return kHoldOff;
    const int64_t count = int64_t{static_cast<int32_t>(end.w[0])} - static_cast<int32_t>(i.w[0]) - 1;
    if (count < 1) return 0;
    if (count > kSpuLocalStore / 32) return kHoldOff;
    const auto left = static_cast<uint32_t>(count);
    const auto is = [](const SpuReg& r, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) { return r.w[0] == w0 && r.w[1] == w1 && r.w[2] == w2 && r.w[3] == w3; };
    if (!is(swap, 0x04050607u, 0x00010203u, 0x0C0D0E0Fu, 0x08090A0Bu) || !is(low_zip, 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u) ||
        !is(high_zip, 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu))
        return kHoldOff;
    const uint32_t d = to.w[0], p = x.w[0], q = y.w[0], bytes = 32 * left;
    if (!inside(d, bytes) || !inside(p, bytes) || !inside(q, bytes) || !apart(d, bytes, p, bytes) || !apart(d, bytes, q, bytes)) return kHoldOff;
    uint32_t k = 0;
    for (; k < left; ++k) {
#if QILIN_SPU_LOOPS_AVX2
        const F8 u = load8(ls + p + 32 * k), v = load8(ls + q + 32 * k);
        Largest8 most;
        most.note(u), most.note(v);
        if (most.reaches(kProduct)) [[unlikely]] break;
        // (r0 r1 r2 r3 the products, s the crossed ones: r0 - r1, s0 + s1, r2 - r3, s2 + s3.)
        const F8 r = mul(v, u), s = mul(v, swapped(u));
        const F8 first = _mm256_blend_ps(r, _mm256_moveldup_ps(s), 0xaa), second = _mm256_blend_ps(_mm256_movehdup_ps(r), s, 0xaa);
        put(ls + d + 32 * k, _mm256_addsub_ps(first, second));
#else
        const F4 u0 = load4(ls + p + 32 * k), u1 = load4(ls + p + 32 * k + 16), v0 = load4(ls + q + 32 * k), v1 = load4(ls + q + 32 * k + 16);
        Largest4 most;
        most.note(u0), most.note(u1), most.note(v0), most.note(v1);
        if (most.reaches(kProduct)) [[unlikely]] break;
        const F4 r0 = mul(v0, u0), r1 = mul(v1, u1), s0 = mul(v0, swapped(u0)), s1 = mul(v1, swapped(u1));
        const F4 real = sub(evens(r0, r1), odds(r0, r1)), imaginary = add(evens(s0, s1), odds(s0, s1));
        put(ls + d + 32 * k, zip_low(real, imaginary)), put(ls + d + 32 * k + 16, zip_high(real, imaginary));
#endif
    }
    if (k == 0) return kHoldOff;
    for (SpuReg* const r : {&to, &x, &y}) advance(*r, 32, k);
    advance(i, 1, k);
    return 0;
}
// Complex numbers scaled and added to two buffers, the real parts to one and the imaginary to the other (offsets from `base`).
QILIN_SPU_NOINLINE inline uint32_t accumulate_parts(uint8_t* ls, SpuReg& from, SpuReg& real, SpuReg& imaginary, SpuReg& i, const SpuReg& base, const SpuReg& scale, const SpuReg& end) {
    if (!on()) return kHoldOff;
    const int64_t count = int64_t{static_cast<int32_t>(end.w[0])} - static_cast<int32_t>(i.w[0]) - 1;
    if (count < 1) return 0;
    if (count > kSpuLocalStore / 32) return kHoldOff;
    const auto left = static_cast<uint32_t>(count);
    const uint32_t s = from.w[0], d = real.w[0] + base.w[0], e = imaginary.w[0] + base.w[0];
    if (!inside(s, 32 * left) || !inside(d, 16 * left) || !inside(e, 16 * left) || !apart(s, 32 * left, d, 16 * left) || !apart(s, 32 * left, e, 16 * left) ||
        !apart(d, 16 * left, e, 16 * left) || !factors_fit({&scale}))
        return kHoldOff;
    const F4 by = floats(scale);
    uint32_t k = 0;
    for (; k < left; ++k) {
        const F4 x = load4(ls + s + 32 * k), y = load4(ls + s + 32 * k + 16), a0 = load4(ls + d + 16 * k), b0 = load4(ls + e + 16 * k);
        Largest4 most;
        most.note(x), most.note(y), most.note(a0), most.note(b0);
        if (most.reaches(kLarge)) [[unlikely]] break;
        const F4 p = mul(by, x), q = mul(by, y);
        put(ls + d + 16 * k, add(evens(p, q), a0)), put(ls + e + 16 * k, add(odds(p, q), b0));
    }
    if (k == 0) return kHoldOff;
    advance(from, 32, k), advance(real, 16, k), advance(imaginary, 16, k), advance(i, 1, k);
    return 0;
}

// ==== the race's engine sounds (SPU_Sound_r, once a frame) ====
// Four recordings of up to 12,288 samples, each scaled, faded in and out and added up; that sum added into 1/60 s of sound
// and what follows it, once for every place in a list; that filtered, held between -1 and 1 and scaled. A block of a
// recording is 4,096 samples (`limit`, in the unit of the count, is where it ends), so most loops have two ends.

// How many times round a loop goes before its last, whose count goes up by `step` while it is below both ends.
QILIN_SPU_INLINE uint32_t rounds_but_one(uint32_t from, uint32_t end, uint32_t other_end, uint32_t step) {
    const uint32_t to = end < other_end ? end : other_end;
    return from < to && to <= kSpuLocalStore ? (to - from + step - 1) / step - 1 : 0;
}
// Whether the floats of `bytes` from `at` (to the ends of their quadwords) all have exponents below `exponent`.
QILIN_SPU_INLINE bool all_below(const uint8_t* ls, uint32_t at, uint32_t bytes, int exponent) {
    Largest4 most;
    for (uint32_t a = at & ~15u; a < at + bytes; a += 16) most.note(load4(ls + a));
    return !most.reaches(exponent);
}
QILIN_SPU_INLINE F4 word4(const uint8_t* ls, uint32_t at) { return floats(splat(ls_word(ls, at))); }

// Sixty-four bytes an iteration, scaled where they are: `offset` is from `base`; the scale is read again for every
// quadword, from `scale_at`, so it may not lie among them.
QILIN_SPU_INLINE uint32_t scaled_in_place(uint8_t* ls, uint32_t d, uint32_t rounds, uint32_t scale_at) {
    if ((scale_at & 3u) || !inside(scale_at & ~15u, 16) || !inside(d, uint64_t{64} * rounds) || !apart(scale_at & ~15u, 16, d, uint64_t{64} * rounds)) return 0;
    const F4 scale = word4(ls, scale_at);
    Largest4 factor;
    factor.note(scale);
    if (factor.reaches(kFactor + 1)) return 0;
    using W = Widest;
    const W::F by = W::both(scale);
    uint32_t k = 0;
    for (; k < rounds; ++k) {
        W::F x[64 / W::kBytes];
        W::Largest most;
        for (uint32_t j = 0; j < 64 / W::kBytes; ++j) x[j] = W::load(ls + d + 64 * k + j * W::kBytes), most.note(x[j]);
        if (most.reaches(kLarge)) [[unlikely]] break;
        for (uint32_t j = 0; j < 64 / W::kBytes; ++j) put(ls + d + 64 * k + j * W::kBytes, mul(x[j], by));
    }
    return k;
}
QILIN_SPU_NOINLINE inline uint32_t grain_scale(uint8_t* ls, SpuReg& offset, SpuReg& i, const SpuReg& base, const SpuReg& scale_at, const SpuReg& limit, const SpuReg& quarter) {
    if (!on()) return kHoldOff;
    const uint32_t rounds = rounds_but_one(i.w[0], limit.w[0], quarter.w[0], 4);
    if (rounds < 1) return 0;
    const uint32_t k = scaled_in_place(ls, offset.w[0] + base.w[0], rounds, scale_at.w[0]);
    if (k == 0) return kHoldOff;
    advance(offset, 64, k), advance(i, 4, k);
    return 0;
}

// x / d as the SPU's compilers write it: the estimate (its interpolated half here, `e`) times x, and one step towards what
// is left. Every fused form of these loops is in a checked run, or has a product far below its sum: neither tests them
// falsely while d's four lanes are what the loops ask below.
template <typename F>
QILIN_SPU_INLINE F divided(F x, F d, F e) {
    const F near = mul(x, e);
    return fused_add(fused_from(near, d, x), e, near);
}
QILIN_SPU_INLINE SpuReg estimate(const SpuReg& d) { return fi(d, frest(d)); }
// Whole numbers from `first` on (all below 2^23: exact), a lane each, and as many more.
template <typename W>
QILIN_SPU_INLINE typename W::F counting(uint32_t first) {
    alignas(32) float v[8];
    for (uint32_t j = 0; j < 8; ++j) v[j] = static_cast<float>(static_cast<int32_t>(first + j));
    return W::load(reinterpret_cast<const uint8_t*>(v));
}

// The fade in: sample i times i / length. The loop's iterations do four samples and go on by one, so that all but the
// first and last three samples are multiplied four times over (the game's own doing, and how it sounds).
QILIN_SPU_NOINLINE inline uint32_t grain_rise(uint8_t* ls, SpuReg& i, SpuReg& at, const SpuReg& length, const SpuReg& end) {
    if (!on()) return kHoldOff;
    const uint32_t first = i.w[0], rounds = rounds_but_one(first, end.w[0], end.w[0], 1), d = at.w[0];
    if (rounds < 1) return 0;
    if (rounds < 8 || (d & 3u) || !inside(d & ~15u, uint64_t{4} * rounds + 32) || i.w[1] != first || i.w[2] != first || i.w[3] != first) return kHoldOff;
    // (All four lanes of the length are divided by, and one past the largest exponents would have the others done exactly.
    // Whole numbers no less than a sixteenth of what they divide leave quotients below 16.)
    for (const uint32_t w : length.w)
        if (w < 0x3F800000u || w > 0x4F800000u || std::bit_cast<float>(w) * 16.0f < static_cast<float>(static_cast<int32_t>(first + rounds + 3))) return kHoldOff;
    if (!all_below(ls, d, 4 * rounds + 12, kProduct)) return kHoldOff;
    const F4 by = floats(splat(length.w[0])), e = floats(splat(estimate(length).w[0]));
    uint8_t* const p = ls + d;
    const auto sample = [&](uint32_t j, uint32_t times) {
        const F4 factor = divided(every(static_cast<float>(static_cast<int32_t>(first + j))), by, e);
        F4 x = word4(ls, d + 4 * j);
        for (; times; --times) x = mul(x, factor);
        set_ls_word(ls, d + 4 * j, plus_zero(x).w[0]);
    };
    for (uint32_t j = 0; j < 3; ++j) sample(j, j + 1), sample(rounds + 2 - j, j + 1);
    using W = Widest;
    constexpr uint32_t kAtOnce = W::kBytes / 4;
    const W::F by_all = W::both(by), e_all = W::both(e), on_by = W::both(every(static_cast<float>(kAtOnce)));
    W::F n = counting<W>(first + 3);
    uint32_t j = 3;
    for (; j + kAtOnce <= rounds; j += kAtOnce) {
        const W::F factor = divided(n, by_all, e_all), x = W::load(p + 4 * j);
        put(p + 4 * j, mul(mul(mul(mul(x, factor), factor), factor), factor));
        n = add(n, on_by);
    }
    for (; j < rounds; ++j) sample(j, 4);
    advance(i, 1, rounds), advance(at, 4, rounds);
    return 0;
}
// The fade out: sample i times the square of (end - i) / (end - from), four an iteration, the first at `at` + 16 (the
// loop's head is where it goes on, not where it is come to).
QILIN_SPU_NOINLINE inline uint32_t grain_fall(uint8_t* ls, SpuReg& at, SpuReg& i, const SpuReg& end, const SpuReg& from, const SpuReg& limit) {
    if (!on()) return kHoldOff;
    const uint32_t first = i.w[0], rounds = rounds_but_one(first, limit.w[0], end.w[0], 4), d = at.w[0] + 16;
    if (rounds < 1) return 0;
    if (at.w[0] > kSpuLocalStore || (d & 3u) || !inside(d & ~15u, uint64_t{16} * rounds + 16) || end.w[0] > kSpuLocalStore || from.w[0] >= end.w[0]) return kHoldOff;
    const SpuReg length = sf(from, end);
    for (const uint32_t w : length.w)
        if (w == 0) return kHoldOff;  // (as above: a lane's estimate is past the largest exponents then)
    // (Other lanes' quotients reach 2^32, and are multiplied in twice.)
    if (!all_below(ls, d, 16 * rounds, kProduct)) return kHoldOff;
    const SpuReg by = cuflt(length, 0), e = estimate(by);
    using W = Widest;
    constexpr uint32_t kAtOnce = W::kBytes / 4;
    const W::F by_all = W::both(floats(splat(by.w[0]))), e_all = W::both(floats(splat(e.w[0])));
    const W::F ends = W::both(every(static_cast<float>(static_cast<int32_t>(end.w[0])))), on_by = W::both(every(static_cast<float>(kAtOnce)));
    W::F n = counting<W>(first);
    const uint32_t done = rounds * 16 / W::kBytes * (W::kBytes / 16);  // (in whole vectors)
    if (done == 0) return kHoldOff;
    for (uint32_t byte = 0; byte < 16 * done; byte += W::kBytes) {
        const W::F factor = divided(sub(ends, n), by_all, e_all);
        put(ls + d + byte, mul(factor, mul(factor, W::load(ls + d + byte))));
        n = add(n, on_by);
    }
    advance(at, 16, done), advance(i, 4, done);
    return 0;
}

// A recording added to the others: sixty-four bytes an iteration, to base + 16 * i.
QILIN_SPU_NOINLINE inline uint32_t grain_add(uint8_t* ls, SpuReg& from, SpuReg& i, const SpuReg& base, const SpuReg& samples, const SpuReg& limit) {
    if (!on()) return kHoldOff;
    const uint32_t rounds = rounds_but_one(i.w[0], limit.w[0], samples.w[0] >> 2, 4), bytes = 64 * rounds;
    if (rounds < 1) return 0;
    const uint32_t d = base.w[0] + 16 * i.w[0], s = from.w[0];
    if (!inside(d, bytes) || !inside(s, bytes) || !apart(d, bytes, s, bytes)) return kHoldOff;
    using W = Widest;
    uint32_t k = 0;
    for (; k < rounds; ++k) {
        W::F x[64 / W::kBytes];
        W::Largest most;
        for (uint32_t j = 0; j < 64 / W::kBytes; ++j) {
            x[j] = add(W::load(ls + d + 64 * k + j * W::kBytes), W::load(ls + s + 64 * k + j * W::kBytes));
            most.note(x[j]);
        }
        if (most.reaches(254)) [[unlikely]] break;
        for (uint32_t j = 0; j < 64 / W::kBytes; ++j) put(ls + d + 64 * k + j * W::kBytes, x[j]);
    }
    if (k == 0) return kHoldOff;
    advance(from, 64, k), advance(i, 4, k);
    return 0;
}

// Where the sound of the frame and after lies in that program.
inline constexpr uint32_t kGrainSound = 0x1DC80;
// The sum of the recordings added in at one of its places: 64 bytes an iteration, each fused form outside a checked run.
QILIN_SPU_NOINLINE inline uint32_t grain_mix(uint8_t* ls, SpuReg& offset, SpuReg& from, SpuReg& i, const SpuReg& scale, const SpuReg& end) {
    if (!on()) return kHoldOff;
    const uint32_t rounds = rounds_but_one(i.w[0], end.w[0], end.w[0], 4), bytes = 64 * rounds, d = offset.w[0] + kGrainSound, s = from.w[0];
    if (rounds < 1) return 0;
    if (!inside(d, bytes) || !inside(s, bytes) || !apart(d, bytes, s, bytes) || !factors_fit({&scale})) return kHoldOff;
    using W = Widest;
    const W::F by = W::both(floats(scale));
    uint32_t k = 0;
    for (; k < rounds; ++k) {
        constexpr uint32_t kParts = 64 / W::kBytes;
        W::F x[kParts], y[kParts];
        W::Largest most;
        for (uint32_t j = 0; j < kParts; ++j) {
            x[j] = W::load(ls + s + 64 * k + j * W::kBytes), y[j] = W::load(ls + d + 64 * k + j * W::kBytes);
            most.note(x[j]), most.note(y[j]);
        }
        if (most.reaches(kLarge)) [[unlikely]] break;
        for (uint32_t j = 0; j < kParts; ++j) put(ls + d + 64 * k + j * W::kBytes, fused_add_as<Tested::every>(x[j], by, y[j]));
    }
    if (k == 0) return kHoldOff;
    advance(offset, 64, k), advance(from, 64, k), advance(i, 4, k);
    return 0;
}

// The frame's sound held between -1 and 1, and scaled by the word at `at` + 0x1C: sixteen samples an iteration, to 200.
QILIN_SPU_NOINLINE inline uint32_t grain_clip(uint8_t* ls, SpuReg& offset, SpuReg& from, SpuReg& i, const SpuReg& at) {
    if (!on()) return kHoldOff;
    const uint32_t rounds = (i.w[0] & 3u) == 0 ? rounds_but_one(i.w[0], 200, 200, 4) : 0, d = from.w[0], scale_at = at.w[0] + 0x1C;
    if (rounds < 1) return 0;
    if (offset.w[0] + kGrainSound != d || (scale_at & 3u) || !inside(scale_at & ~15u, 16) || !inside(d, 64 * rounds) || !apart(scale_at & ~15u, 16, d, 64 * rounds)) return kHoldOff;
    const F4 scale = word4(ls, scale_at);
    Largest4 factor;
    factor.note(scale);
    if (factor.reaches(kFactor + 1)) return kHoldOff;
    // (A number of the largest exponent is none to the host: its compare is the lifted code's.)
    if (!all_below(ls, d, 64 * rounds, 255)) return kHoldOff;
    using W = Widest;
    const W::F by = W::both(scale), one = W::both(every(1.0f)), minus_one = W::both(every(-1.0f));
    for (uint32_t byte = 0; byte < 64 * rounds; byte += W::kBytes) put(ls + d + byte, mul(held_between(W::load(ls + d + byte), minus_one, one), by));
    advance(offset, 64, rounds), advance(from, 64, rounds), advance(i, 4, rounds);
    return 0;
}

// The frame's sound less or as its running mean over `length` samples: sample by sample, the sum's four lanes each over a
// quadword's words turned round to start at the sample (only the first is used). `ahead` is `length` samples past `at`.
template <bool less>
QILIN_SPU_INLINE uint32_t running_mean(uint8_t* ls, SpuReg& at, SpuReg& ahead, SpuReg& sum, SpuReg& old, SpuReg& i, const SpuReg& length, const SpuReg& end) {
    if (!on()) return kHoldOff;
    const uint32_t rounds = rounds_but_one(i.w[0], end.w[0], end.w[0], 1), d = at.w[0], s = ahead.w[0];
    if (rounds < 1) return 0;
    const uint32_t bytes = 4 * rounds;
    if ((d & 3u) || (s & 3u) || !inside(d & ~15u, uint64_t{bytes} + 16) || !inside(s & ~15u, uint64_t{bytes} + 16) || s < d + 32) return kHoldOff;
    // Each lane of the length is divided by. Those that are a whole number have quotients no larger than the sum. The last
    // is zero in one of the two (it is the word that chooses between them), whose estimate is past the host's range: that
    // lane then has the whole quadword's products done exactly (below).
    for (unsigned j = 0; j < 4; ++j)
        if ((length.w[j] < 0x3F800000u || length.w[j] > 0x4F800000u) && !(j == 3 && length.w[j] == 0)) return kHoldOff;
    // (No sum of so many of these can then be large, nor their means, which are read again.)
    Largest4 most;
    most.note(floats(sum)), most.note(floats(old));
    if (most.reaches(150) || !all_below(ls, d, bytes, 150) || !all_below(ls, s, bytes, 150)) return kHoldOff;
    const SpuReg e = estimate(length);
    const F4 by = floats(splat(length.w[0])), e0 = floats(splat(e.w[0]));
    const bool past = length.w[3] == 0;
    // The estimate of a zero as a number: 2^128 and more. Where it takes the sum's lane to 2^128, the second product is
    // past the range too. (A sum of zero, or small, isn't: the first and the last are, always.)
    const double huge = past ? std::bit_cast<double>((uint64_t{(e.w[3] >> 23 & 255u) + 1023 - 127} << 52) | uint64_t{e.w[3] & 0x7fffffu} << 29) : 1.0;
    if (past && (e.w[3] >> 23 & 255u) != 255) return kHoldOff;
    F4 total = floats(sum);
    SpuReg before = old;
    for (uint32_t k = 0; k < rounds; ++k) {
        const uint32_t to = d + 4 * k;
        total = sub(total, floats(before));
        total = add(total, floats(rotqby(load(ls, (s + 4 * k) & ~15u), s + 4 * k)));
        before = rotqby(load(ls, to & ~15u), to);
        const F4 near = mul(total, e0);
        F4 mean;
        if (past) {
            const SpuReg lanes = vec(vec_bits(total));
            const double fourth = static_cast<double>(std::bit_cast<float>(lanes.w[3] & 0x7fffffffu));
            const F4 rest = fourth * huge >= 0x1p128 ? fused_exactly<true>(near, by, total) : fused_from(near, by, total);
            mean = fused_exactly<false>(rest, e0, near);
        } else {
            mean = fused_add(fused_from(near, by, total), e0, near);
        }
        if constexpr (less) mean = sub(floats(before), mean);
        set_ls_word(ls, to, plus_zero(mean).w[0]);
    }
    sum = plus_zero(total), old = before;
    advance(at, 4, rounds), advance(ahead, 4, rounds), advance(i, 1, rounds);
    return 0;
}
QILIN_SPU_NOINLINE inline uint32_t grain_mean(uint8_t* ls, SpuReg& at, SpuReg& ahead, SpuReg& sum, SpuReg& old, SpuReg& i, const SpuReg& length, const SpuReg& end) {
    return running_mean<false>(ls, at, ahead, sum, old, i, length, end);
}
QILIN_SPU_NOINLINE inline uint32_t grain_less_mean(uint8_t* ls, SpuReg& at, SpuReg& ahead, SpuReg& sum, SpuReg& old, SpuReg& i, const SpuReg& length, const SpuReg& end) {
    return running_mean<true>(ls, at, ahead, sum, old, i, length, end);
}

// ---- the light trails behind the cars (LightBlurCreateVertex_r) ----
// Halfwords of the local store, which is in the host's word order; `at` even.
QILIN_SPU_INLINE uint32_t ls_half(const uint8_t* ls, uint32_t at) { return at & 2u ? ls_word(ls, at & ~3u) & 0xffffu : ls_word(ls, at & ~3u) >> 16; }
QILIN_SPU_INLINE void set_ls_half(uint8_t* ls, uint32_t at, uint32_t h) {
    const uint32_t w = ls_word(ls, at & ~3u);
    set_ls_word(ls, at & ~3u, at & 2u ? (w & 0xffff0000u) | (h & 0xffffu) : (w & 0xffffu) | h << 16);
}
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE SpuReg whole_numbers(F4 v) { return vec(_mm_cvttps_epi32(_mm_max_ps(v, _mm_setzero_ps()))); }  // (0 below 0; each below 2^31)
#else
QILIN_SPU_INLINE SpuReg whole_numbers(F4 v) { return vec(vcvtq_u32_f32(v)); }
#endif

// Four words from or to memory of the host's own, and a vector with its last word put in.
QILIN_SPU_INLINE SpuReg load_words(const uint32_t* p) {
    SpuReg r;
    std::memcpy(&r, p, 16);
    return r;
}
QILIN_SPU_INLINE void store_words(uint32_t* p, const SpuReg& v) { std::memcpy(p, &v, 16); }
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE SpuReg with_last(const SpuReg& v, uint32_t w) {
    return vec(_mm_or_si128(_mm_srli_si128(_mm_slli_si128(v.v, 4), 4), _mm_slli_si128(_mm_cvtsi32_si128(static_cast<int>(w)), 12)));
}
#else
QILIN_SPU_INLINE SpuReg with_last(const SpuReg& v, uint32_t w) { return vec(vsetq_lane_u32(w, v.v, 3)); }
#endif

// One of a car's past places an iteration: the trail's points there, moved by the place's matrix (`place`, one of sixteen
// in a ring) after the lamp's, and a strip between them and those of the place before: two vertices a point, and the
// first point's again to close it, with their running indices. A vertex is a place and a colour, whose alpha the place
// scales. The points moved last are kept in one of two buffers in turn (`now`, `then`).
//
// All its float instructions are in checked runs, so its fused forms aren't tested one by one. What its inputs are held
// to keeps every result below 2^80; a colour past 2^31 stops it, where the conversion to whole numbers is the SPU's own.
QILIN_SPU_NOINLINE inline uint32_t light_trail(uint8_t* ls, SpuReg& vertex, SpuReg& turn, SpuReg& place, SpuReg& then, SpuReg& now, const SpuReg& turns, const SpuReg& points,
                                               const SpuReg& car, const SpuReg& matrices, const SpuReg& colour, const SpuReg& alpha_at, const SpuReg& index, const SpuReg& vertices,
                                               const SpuReg& next, const SpuReg& stack) {
    if (!on()) return kHoldOff;
    const int64_t left = int64_t{static_cast<int32_t>(turns.w[0])} - static_cast<int32_t>(turn.w[0] & 0xffffu) - 1;
    if (left < 1) return 0;
    constexpr uint32_t kMostPoints = 16, kMostPlaces = 16;
    const uint32_t from = points.w[0], ring = car.w[0], to = vertex.w[0], next_at = next.w[0] + 0x9980u, vertices_at = vertices.w[0] + 4, index_at = index.w[0];
    if (left > kMostPlaces || !inside(from, 0x10 + 32 * kMostPoints + 16) || !inside(ring, 0x500) || !inside(index_at, 16) || (stack.w[0] & 15u)) return kHoldOff;
    if ((next_at & 1u) || next_at >= kSpuLocalStore || (vertices_at & 1u) || vertices_at >= kSpuLocalStore || (alpha_at.w[0] & ~12u)) return kHoldOff;
    const uint32_t rounds = static_cast<uint32_t>(left), count = ls_half(ls, from + 4), strip = 2 * (count + 1);
    if (count == 0 || count > kMostPoints) return kHoldOff;
    const uint32_t first_index = ls_half(ls, index_at + 8), first_vertex = ls_half(ls, next_at), vertices_before = ls_half(ls, vertices_at);
    const uint32_t indices = ls_word(ls, index_at) + 2 * first_index;
    if ((indices & 1u) || first_index + strip * rounds > 0xffff || first_vertex + strip * rounds > 0xffff || vertices_before + strip * rounds > 0xffff) return kHoldOff;
    const auto place_at = [&](uint32_t k) { return ring + 0x50 * ((place.w[0] + 1 + k) & 15u); };
    uint32_t last_matrix = 0;
    for (uint32_t k = 0; k < rounds; ++k) last_matrix = std::max(last_matrix, ls_half(ls, place_at(k) + 0x48));
    // What is written apart from what is read, and each thing written from the others.
    struct Range {
        uint32_t at, bytes;
    };
    const Range ranges[] = {{to, 16 * strip * rounds}, {indices & ~15u, 2 * strip * rounds + (indices & 15u)}, {then.w[0], 16 * count}, {now.w[0], 16 * count}, {index_at, 16}, {next_at & ~15u, 16}, {vertices_at & ~15u, 16},
                            {from, 0x10 + 32 * count + 16}, {ring, 0x500}, {matrices.w[0], 64 * (last_matrix + 1)}};
    constexpr size_t kWritten = 7;
    for (const Range& r : ranges)
        if (!inside(r.at, r.bytes)) return kHoldOff;
    for (size_t i = 0; i < kWritten; ++i)
        for (size_t j = i + 1; j < std::size(ranges); ++j)
            if (!apart(ranges[i].at, ranges[i].bytes, ranges[j].at, ranges[j].bytes)) return kHoldOff;

    using W = Widest;
    constexpr uint32_t kEach = W::kBytes / 16;
    constexpr int kInput = 150;
    // The points, whose colours but for the alpha are the same at every place.
    W::F x[kMostPoints / kEach] = {}, y[kMostPoints / kEach] = {}, z[kMostPoints / kEach] = {};
    alignas(16) uint32_t opaque[kMostPoints] = {}, alphas[kMostPoints] = {};
    const F4 tint = floats(colour), full = every(255.0f);
    Largest4 most;
    most.note(tint);
    for (uint32_t i = 0; i < kMostPoints; i += kEach) {
        const auto lanes = [&](uint32_t axis) {
            const auto one = [&](uint32_t p) { return word4(ls, from + 0x10 + 32 * (p < count ? p : 0) + 4 * axis); };
#if QILIN_SPU_LOOPS_AVX2
            return joined(one(i), one(i + 1));
#else
            return one(i);
#endif
        };
        if (i >= count) break;
        x[i / kEach] = lanes(0), y[i / kEach] = lanes(1), z[i / kEach] = lanes(2);
        for (uint32_t p = i; p < i + kEach && p < count; ++p) {
            const SpuReg at = load(ls, from + 0x10 + 32 * p);
            most.note(floats(quad(at.w[0], at.w[1], at.w[2], 0)));
        }
    }
    Largest4 largest_colour;
    for (uint32_t i = 0; i < count; ++i) {
        const F4 own = load4(ls + from + 0x20 + 32 * i);
        most.note(own);
        const F4 tinted = mul(own, tint), scaled = mul(tinted, full);
        const SpuReg numbers = plus_zero(tinted), bytes = whole_numbers(scaled);
        largest_colour.note(floats(quad(numbers.w[0], numbers.w[1], numbers.w[2], 0)));
        opaque[i] = (bytes.w[0] & 0xffu) << 24 | (bytes.w[1] & 0xffu) << 16 | (bytes.w[2] & 0xffu) << 8;
        alphas[i] = numbers.w[3];
    }
    if (most.reaches(kInput) || largest_colour.reaches(150)) return kHoldOff;  // (times 255 below 2^31)

    uint32_t k = 0;
    uint8_t *before = ls + then.w[0], *moved = ls + now.w[0], *out = ls + to;
    for (; k < rounds; ++k) {
        const uint32_t at = place_at(k), matrix = matrices.w[0] + 64 * ls_half(ls, at + 0x48);
        const F4 m0 = load4(ls + matrix), m1 = load4(ls + matrix + 16), m2 = load4(ls + matrix + 32), m3 = load4(ls + matrix + 48);
        const F4 alpha = word4(ls, at + 0x40 + alpha_at.w[0]);
        Largest4 inputs;
        inputs.note(m0), inputs.note(m1), inputs.note(m2), inputs.note(m3), inputs.note(alpha);
        for (uint32_t row = 0; row < 4; ++row) {
            const SpuReg r = load(ls, at + 16 * row);
            inputs.note(floats(quad(r.w[0], r.w[1], r.w[2], 0)));
        }
        if (inputs.reaches(kInput)) [[unlikely]] break;
        // The alphas: four points at once.
        alignas(16) uint32_t colours[kMostPoints];
        Largest4 largest_alpha;
        for (uint32_t i = 0; i < count; i += 4) {
            const F4 scaled = mul(mul(mul(load4(reinterpret_cast<const uint8_t*>(alphas + i)), alpha), every(0.5f)), full);
            largest_alpha.note(scaled);
            const SpuReg whole = whole_numbers(scaled);
            store_words(colours + i, or_(and_(whole, splat(0xffu)), load_words(opaque + i)));
        }
        if (largest_alpha.reaches(158)) [[unlikely]] break;
        // The two matrices' product: its columns, and its move added the way the program does.
        const auto turned = [&](uint32_t row) { return fused_add(m2, word4(ls, at + 16 * row + 8), fused_add(m1, word4(ls, at + 16 * row + 4), mul(m0, word4(ls, at + 16 * row)))); };
        const W::F c0 = W::both(turned(0)), c1 = W::both(turned(1)), c2 = W::both(turned(2));
        const W::F c3 = W::both(add(fused_add(m2, word4(ls, at + 56), mul(m0, word4(ls, at + 48))), fused_add(m1, word4(ls, at + 52), m3)));
        for (uint32_t i = 0; i < count; i += kEach) {
            const W::F sum = add(fused_add(c2, z[i / kEach], mul(c0, x[i / kEach])), fused_add(c1, y[i / kEach], c3));
            const auto vertex_of = [&](F4 p, uint32_t n) {
                const SpuReg v = with_last(plus_zero(p), colours[n]);
                std::memcpy(out + 32 * n, before + 16 * n, 16);
                std::memcpy(out + 32 * n + 16, &v, 16);
                std::memcpy(moved + 16 * n, &v, 16);
            };
#if QILIN_SPU_LOOPS_AVX2
            vertex_of(low(sum), i);
            if (i + 1 < count) vertex_of(high(sum), i + 1);
#else
            vertex_of(sum, i);
#endif
        }
        std::memcpy(out + 32 * count, before, 16);
        std::memcpy(out + 32 * count + 16, moved, 16);
        out += 16 * strip;
        std::swap(before, moved);
    }
    if (k == 0) return kHoldOff;
    // The indices only count up, and so do the three counts kept in memory.
    // (A trail's first index is as often in the second half of a word as in the first.)
    const uint32_t all = strip * k;
    uint32_t i = indices >> 1 & 1u;
    if (i) set_ls_half(ls, indices, first_vertex);
    const auto pair = [&] { return (first_vertex + i) << 16 | (first_vertex + i + 1); };
    SpuReg four = quad(pair(), pair() + 0x00020002u, pair() + 0x00040004u, pair() + 0x00060006u);
    for (; i + 8 <= all; i += 8) {
        std::memcpy(ls + indices + 2 * i, &four, 16);
        four = spu::a(four, splat(0x00080008u));
    }
    for (; i + 2 <= all; i += 2) set_ls_word(ls, indices + 2 * i, pair());
    if (i < all) set_ls_half(ls, indices + 2 * i, first_vertex + i);
    set_ls_half(ls, index_at + 8, first_index + strip * k), set_ls_half(ls, next_at, first_vertex + strip * k), set_ls_half(ls, vertices_at, vertices_before + strip * k);
    advance(vertex, 16 * strip, k);
    turn = ah(turn, splat(0x00010001u * k));
    place = and_(ah(place, splat(0x00010001u * k)), splat(0x000F000Fu));
    if (k & 1u) std::swap(then, now);
    return 0;
}

// ---- the sound core's compressed voices ----
// A block is 28 samples in 14 bytes, the first in a byte's low half: four bits, as the top ones of 16, moved down by the
// block's shift. Does the first 13 bytes, from the block's start only.
QILIN_SPU_NOINLINE inline uint32_t voice_steps(uint8_t* ls, SpuReg& i, SpuReg& to, const SpuReg& bytes, const SpuReg& shift) {
    constexpr uint32_t kBytes = 13;
    const uint32_t d = to.w[0] + 0x10, from = bytes.w[0], by = shift.w[0];
    if ((i.w[0] | i.w[1] | i.w[2] | i.w[3]) != 0) return 0;
    if (!on() || by > 15 || (d & 3u) || d > kSpuLocalStore - 8 * kBytes || from > kSpuLocalStore - 16) return kHoldOff;
    if (!apart(d, 8 * kBytes, from, kBytes)) return kHoldOff;
    for (uint32_t k = 0; k < kBytes; ++k) {
        const uint32_t byte = ls[ls_index(from + k)];
        const auto sample = [&](uint32_t half) { return static_cast<float>(static_cast<int32_t>(half << 28) >> 16 >> by); };
        const float two[2] = {sample(byte & 15u), sample(byte >> 4)};
        std::memcpy(ls + d + 8 * k, two, 8);
    }
    advance(to, 8, kBytes);
    i = quad(0, kBytes, 0, kBytes);
    return 0;
}
// Each sample and the two before it, by the block's two factors, in place. All its arithmetic is in a checked run, which
// what its inputs are held to keeps in range: at most 28 samples, none more than eight times the largest before it.
QILIN_SPU_NOINLINE inline uint32_t voice_filter(uint8_t* ls, SpuReg& older, SpuReg& old, SpuReg& to, const SpuReg& by_old, const SpuReg& by_older, const SpuReg& end) {
    const uint32_t d = to.w[0] + 0x10, bytes = end.w[0] - to.w[0], rounds = bytes / 4 - 1;
    if (rounds == 0) return 0;
    if (!on() || (bytes & 3u) || rounds > 27 || (d & 3u) || d > kSpuLocalStore - bytes - 16) return kHoldOff;
    Largest4 sizes, factors;
    sizes.note(floats(older)), sizes.note(floats(old)), factors.note(floats(by_old)), factors.note(floats(by_older));
    for (uint32_t at = d & ~15u; at < d + bytes; at += 16) sizes.note(load4(ls + at));
    if (sizes.reaches(150) || factors.reaches(129)) return kHoldOff;
    const F4 k0 = floats(by_old), k1 = floats(by_older);
    F4 s0 = floats(old), s1 = floats(older);
    for (uint32_t k = 0; k < rounds;) {
        // (A quadword's samples from one load of it: a load for each would wait for the store before it.)
        const uint32_t at = d + 4 * k;
        SpuReg four = load(ls, at);
        for (uint32_t lane = (at & 15u) / 4; lane < 4 && k < rounds; ++lane, ++k) {
            const F4 here = floats(plus_zero(add(floats(rotqby(four, 4 * lane)), fused_add(s0, k0, mul(s1, k1)))));
            four = insert<4>(vec(vec_bits(here)), four, insertion_select(4 * lane, 4));
            s1 = s0, s0 = here;
        }
        store(ls, at, four);
    }
    old = vec(vec_bits(s0)), older = vec(vec_bits(s1));
    advance(to, 4, rounds);
    return 0;
}
// Each sample, by the voice's volume, to all eight channels of a frame.
QILIN_SPU_NOINLINE inline uint32_t voice_out(uint8_t* ls, SpuReg& done, SpuReg& i, SpuReg& from, SpuReg& to, SpuReg& left, const SpuReg& wanted, const SpuReg& volume) {
    const int64_t more = std::min(int64_t{28} - static_cast<int32_t>(i.w[0]), int64_t{static_cast<int32_t>(wanted.w[0])} - static_cast<int32_t>(done.w[0])) - 1;
    if (more < 1) return 0;
    const uint32_t s = from.w[0] + 0x10, d = to.w[0];
    if (!on() || more > 28 || (s & 3u) || s > kSpuLocalStore - 4 * 28) return kHoldOff;
    const uint32_t rounds = static_cast<uint32_t>(more);
    if (!inside(d, 32 * rounds) || !apart(d, 32 * rounds, s & ~15u, 4 * rounds + 16)) return kHoldOff;
    Largest4 most;
    most.note(floats(volume));
    for (uint32_t k = 0; k < rounds; ++k) most.note(word4(ls, s + 4 * k));
    if (most.reaches(180)) return kHoldOff;
    const F4 by = floats(volume);
    for (uint32_t k = 0; k < rounds; ++k) {
        const F4 v = mul(word4(ls, s + 4 * k), by);
        put(ls + d + 32 * k, v), put(ls + d + 32 * k + 16, v);
    }
    advance(done, 1, rounds), advance(i, 1, rounds), advance(from, 4, rounds), advance(to, 32, rounds), advance(left, 0xffffffffu, rounds);
    return 0;
}

// ---- the nitro's flames (NitroFrameMove_r) ----
// Records of 80 bytes copied one after another, the first 66 bytes of each.
QILIN_SPU_NOINLINE inline uint32_t nitro_places(uint8_t* ls, SpuReg& to, SpuReg& from, SpuReg& next, const SpuReg& end) {
    constexpr uint32_t kRecord = 0x50, kMost = 64;
    const uint32_t d = to.w[0], s = from.w[0], bytes = end.w[0] - next.w[0];
    if (!g_loops_on || bytes % kRecord || next.w[0] != s + kRecord) return kHoldOff;
    const uint32_t rounds = bytes / kRecord - 1;
    if (rounds == 0) return 0;
    if (rounds > kMost || !inside(d, kRecord * rounds) || !inside(s, kRecord * rounds) || (d < s + kRecord && s < d + kRecord)) return kHoldOff;
    for (uint32_t k = 0; k < rounds; ++k) {
        const uint8_t* const old = ls + s + kRecord * k;
        uint8_t* const place = ls + d + kRecord * k;
        std::memcpy(place, old, 64);
        set_ls_half(ls, d + kRecord * k + 64, ls_half(ls, s + kRecord * k + 64));
    }
    advance(to, kRecord, rounds);
    from = a(next, splat(kRecord * (rounds - 1)));
    advance(next, kRecord, rounds);
    return 0;
}

}  // namespace loops
#endif  // QILIN_SPU_HOST_SINGLE

}  // namespace qilin::rt::spu
