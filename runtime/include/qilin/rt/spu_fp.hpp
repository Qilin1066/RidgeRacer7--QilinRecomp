// The SPU's floating point, for lifted SPU code. Written from IBM's "SPU
// Instruction Set Architecture" (version 1.2), section 9.
//
// **Single precision is not IEEE's.** It is the "extended-range mode":
//   - a word with a zero exponent is zero, whatever its sign and fraction
//     (there are no denormals);
//   - every other word is an ordinary number, the largest exponent too
//     (there are no infinities and no NaNs);
//   - results are truncated (rounded toward zero), the only mode there is;
//   - a result too large becomes the largest number of its sign
//     (0x7FFFFFFF or 0xFFFFFFFF); one too small becomes zero; and a zero
//     result is always +0.
// So it is done here in whole numbers: a product is exact in 48 bits, a sum
// is aligned with room to spare, and what is cut off is cut once.
//
// **The estimates** (frest, frsqest) give a base and a step for `fi` to
// interpolate with. `fi` is defined exactly by the document and is exact
// here. The base and step themselves are an implementation's own (the
// document gives their form and how good the result must be, not their
// values), and a console's are not known here. **The stated choice**: 32
// straight pieces to the binade for 1/x, and 64 (32 for each parity of the
// exponent) for 1/sqrt(x), each the line through the piece's ends lowered
// by half its error at the middle, rounded to the 13 and 10 bits the form
// has. It can differ from a console's result in the low bits; the test
// checks it against the document's own bound on the result after its
// Newton-Raphson step. *A console's tables, if they can be had, replace it.*
//
// **Double precision** is IEEE's, with two stated choices the document
// leaves to the implementation: a denormal operand is taken as zero (its
// sign kept), and a NaN result is always the default one. Rounding is to
// nearest: the status and control register is not kept, so the
// instructions that read and write it, and the fused double forms and
// double compares (which the game doesn't use), are outside the lifter's
// slice.
//
// The exact ways here are left to the compiler to inline or not: forced into every one of the game's 13,000 uses,
// they made the lifted SPU code take over twenty minutes to compile. On x86-64 and ARM64 the add, subtract, multiply,
// fused forms and compares are, in the relaxed way, the host's float unit forced inline (a few vector instructions);
// the exact ways are out of line (exact_single, exact_compare).
//
// **The host's float unit, where it can stand in (x86-64, ARM64).** The SPU's single precision is IEEE's with
// truncation, no denormals, +0 for every zero and no infinities or NaNs: a host float unit set to round toward zero,
// with denormals flushed to zero in and out, gives an add, subtract or multiply's result bit for bit, and a fused
// multiply-add's too (ARM64's own, which rounds once; on x86-64, which may lack one, done in double precision: the
// product of two singles is exact there, and truncating twice, to 53 bits and then to 24, is truncating once). What it
// gives otherwise is put right: a zero is made +0, and a lane with an operand whose exponent is 255 (a number to the
// SPU, infinity or NaN to the host) or a result whose exponent is 254 or more (where the SPU's range goes on and the
// host's saturates) is done again exactly, in double precision (wide_lanes). The double-precision instructions and the estimates' tables want
// rounding to nearest: they have it, for their own few instructions (NearestMode).
//
// **Three ways, one for the whole process** (FloatMode, set by enter_single_mode, which the runtime calls as each SPU
// thread starts; read once per instruction from a plain global, not the thread's own storage):
//   - `whole`: everything in whole numbers, whatever the float unit is set to. Exact; the differential test's.
//   - `exact`: the host's float unit, put right as above. Exact too, and the same results bit for bit as `whole`
//     (the differential test checks both); for a thread whose float unit enter_single_mode set.
//   - `relaxed`, for play (the default, as the owner chose): the host's float unit inline, a zero result made +0, and
//     a lane whose result has exponent 254 or 255 done again exactly, out of line (wide_lanes). That one test on the result
//     covers both of the host's shortfalls: with truncation a finite overflow stops at 0x7F7FFFFF (exponent 254), and an
//     operand with exponent 255 (an infinity or a NaN to the host) gives an infinity or a NaN (exponent 255) in every
//     operation here, 0 * infinity included. So an add, subtract or multiply is the SPU's bit for bit on every input,
//     as are ARM64's fused forms. x86-64's fused forms are a multiply and an add, each truncated (x86-64 need not have a
//     fused multiply-add), the product tested with the result: within two units of the last place of the larger of the
//     product and the addend, and exact past the host's range. The compares are the host's float compares (denormals
//     are zero to them too), and the exact ones when an operand is a NaN to the host. (Without the test, 0 * 0x7FFFFFFF,
//     which the SPU makes 0, was a NaN, and one NaN in the sound core's state made all its sound NaNs:
//     docs/recompiler-core.md.) Conversions, estimates and double precision are exact in every mode.
// QILIN_SPU_FLOAT=whole|exact|relaxed in the environment chooses at run time; QILIN_SPU_FLOAT_DEFAULT (0 whole,
// 1 exact, 2 relaxed) at build time. Without a host float unit (QILIN_SPU_PORTABLE, other hosts) every way is `whole`.
//
// Included by spu.hpp's users after it. Runtime code: no std::format here.
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "qilin/rt/spu.hpp"

#if defined(QILIN_SPU_NEON_TEST)
#include <immintrin.h>  // (the float unit's control register; spu.hpp has what the SSE2 helpers use)
#endif
#if QILIN_SPU_SSE2
#define QILIN_SPU_HOST_SINGLE 1
#elif QILIN_SPU_NEON
#define QILIN_SPU_HOST_SINGLE 1
#else
#define QILIN_SPU_HOST_SINGLE 0
#endif
#if !defined(QILIN_SPU_FLOAT_DEFAULT)
#define QILIN_SPU_FLOAT_DEFAULT 2
#endif

namespace qilin::rt::spu {

// ---- the way single precision is done (see the top) ----
enum class FloatMode : uint8_t { whole, exact, relaxed };
inline std::atomic<FloatMode> g_float_mode{FloatMode::whole};
// (MSVC stops inlining in a function as large as some lifted ones, and std::atomic's load is not forced inline: there it
// was a call before every float instruction. Its volatile load intrinsic is what that load is, inline always.)
static_assert(sizeof(std::atomic<FloatMode>) == sizeof(FloatMode));
QILIN_SPU_INLINE FloatMode float_mode() {
#if defined(_MSC_VER) && !defined(__clang__)
    return static_cast<FloatMode>(__iso_volatile_load8(reinterpret_cast<const volatile char*>(&g_float_mode)));
#else
    return g_float_mode.load(std::memory_order_relaxed);
#endif
}
// The way play uses: QILIN_SPU_FLOAT's, or the build's default.
inline FloatMode play_float_mode() {
    if (const char* const text = std::getenv("QILIN_SPU_FLOAT")) {
        if (std::strcmp(text, "whole") == 0) return FloatMode::whole;
        if (std::strcmp(text, "exact") == 0) return FloatMode::exact;
        if (std::strcmp(text, "relaxed") == 0) return FloatMode::relaxed;
    }
    return static_cast<FloatMode>(QILIN_SPU_FLOAT_DEFAULT);
}

// How many lanes the host's single precision couldn't stand in for, on this thread (wide_lanes, below, counts them; the
// runtime reads and clears it, by program).
inline thread_local uint64_t g_lanes_redone = 0;

// The host's float unit's control register, and the bits of it for SPU single precision: round toward zero, denormals
// zero in and out.
#if QILIN_SPU_SSE2 || defined(QILIN_SPU_NEON_TEST)
// (NEON's tested on x86-64: its float unit is SSE's.)
using FloatControl = unsigned;
inline constexpr FloatControl kSingleBits = 0x6000u | 0x8000u | 0x0040u, kSingleMask = kSingleBits;
inline FloatControl float_control() { return _mm_getcsr(); }
inline void set_float_control(FloatControl c) { _mm_setcsr(c); }
#elif QILIN_SPU_NEON
using FloatControl = uint64_t;
inline constexpr FloatControl kSingleBits = (uint64_t{3} << 22) | (uint64_t{1} << 24), kSingleMask = kSingleBits;
// (ACLE's system-register intrinsics, GCC 14 and Clang: no inline assembly, by the portability rule.)
inline FloatControl float_control() { return __arm_rsr64("fpcr"); }
inline void set_float_control(FloatControl c) { __arm_wsr64("fpcr", c); }
#endif

// The calling thread's float unit set for SPU single precision, and the process's way set to `mode` (every thread that
// runs lifted SPU code enters the same).
inline void enter_single_mode(FloatMode mode) {
#if QILIN_SPU_HOST_SINGLE
    if (mode != FloatMode::whole) set_float_control((float_control() & ~kSingleMask) | kSingleBits);
#endif
    g_float_mode.store(mode, std::memory_order_relaxed);
}
inline void enter_single_mode() {
    static const FloatMode mode = play_float_mode();
    enter_single_mode(mode);
}

// A value pinned in time against the float unit's mode changes. Float arithmetic is pure to a compiler, so it may be
// moved across a change of the rounding mode (set_float_control): Apple's Clang did so on ARM64, which computed in the
// mode before or after the one asked for. A volatile copy is never moved past another side effect: operands pinned after
// a change and results before the next keep the arithmetic between them. The copy has static storage (one a thread):
// GCC removes a volatile local whose address never escapes, and then folded such arithmetic at compile time.
template <typename T>
inline T pinned(T v) {
    static thread_local volatile T kept;
    kept = v;
    return kept;
}
inline SpuReg pinned(const SpuReg& v) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = pinned(v.w[i]);
    return r;
}

// For its own lifetime, the float unit as it is by default (round to nearest, denormals kept). Arithmetic meant to run
// under it pins its operands and results (pinned, above).
struct NearestMode {
#if QILIN_SPU_HOST_SINGLE
    FloatControl saved;
    NearestMode() : saved(float_control()) {
        if (saved & kSingleMask) set_float_control(saved & ~kSingleMask);
    }
    ~NearestMode() {
        if (saved & kSingleMask) set_float_control(saved);
    }
#else
    NearestMode() {}  // (no mode to change: the exact way is the only one)
#endif
    NearestMode(const NearestMode&) = delete;
    NearestMode& operator=(const NearestMode&) = delete;
};

// ---- single precision, extended range ----
// A number that isn't zero is mantissa * 2^exponent, with its sign apart.
struct Single {
    bool zero = true, negative = false;
    uint32_t mantissa = 0;  // 2^23 to 2^24 - 1
    int exponent = 0;
};
inline Single unpack(uint32_t w) {
    const uint32_t e = (w >> 23) & 0xffu;
    if (e == 0) return {};
    return {false, (w >> 31) != 0, (w & 0x007fffffu) | 0x00800000u, static_cast<int>(e) - 150};
}
// The single nearest zero-wards to magnitude * 2^exponent: saturated if too large, +0 if too small or nothing.
inline uint32_t pack(bool negative, uint64_t magnitude, int exponent) {
    if (magnitude == 0) return 0;
    const int top = 63 - std::countl_zero(magnitude);
    if (top > 23) magnitude >>= top - 23;
    else magnitude <<= 23 - top;
    const int biased = exponent + top + 127;
    if (biased > 255) return negative ? 0xffffffffu : 0x7fffffffu;
    if (biased < 1) return 0;
    return (negative ? 0x80000000u : 0u) | (static_cast<uint32_t>(biased) << 23) | (static_cast<uint32_t>(magnitude) & 0x007fffffu);
}
// x + y, where each is a magnitude below 2^62 with at least 14 zero bits at its low end, times a power of two.
inline uint32_t sum(bool x_negative, uint64_t x, int x_exponent, bool y_negative, uint64_t y, int y_exponent) {
    if (x_exponent < y_exponent) {
        std::swap(x_negative, y_negative);
        std::swap(x, y);
        std::swap(x_exponent, y_exponent);
    }
    // y to x's scale: what falls off its end is remembered, not kept.
    const int down = x_exponent - y_exponent;
    bool lost = false;
    if (down >= 64) lost = y != 0, y = 0;
    else if (down > 0) lost = (y & ((uint64_t{1} << down) - 1)) != 0, y >>= down;
    if (x_negative == y_negative) return pack(x_negative, x + y, x_exponent);
    if (x > y) return pack(x_negative, x - y - (lost ? 1 : 0), x_exponent);  // (a little less than x - y: the next whole number down)
    return pack(y_negative, y - x, x_exponent);                              // (nothing was lost when y is the larger: its low bits were zeros)
}
inline uint32_t add32(uint32_t a, uint32_t b, bool subtract) {
    const Single x = unpack(a), y = unpack(b);
    if (x.zero && y.zero) return 0;
    if (y.zero) return a;
    if (x.zero) return subtract ? b ^ 0x80000000u : b;
    return sum(x.negative, uint64_t{x.mantissa} << 38, x.exponent - 38, y.negative != subtract, uint64_t{y.mantissa} << 38, y.exponent - 38);
}
inline uint32_t multiply32(uint32_t a, uint32_t b) {
    const Single x = unpack(a), y = unpack(b);
    if (x.zero || y.zero) return 0;
    return pack(x.negative != y.negative, uint64_t{x.mantissa} * y.mantissa, x.exponent + y.exponent);
}
// a * b + c, the product exact; with `negate_product` c - a * b, with `negate_addend` a * b - c.
inline uint32_t fused32(uint32_t a, uint32_t b, uint32_t c, bool negate_product, bool negate_addend) {
    const Single x = unpack(a), y = unpack(b), z = unpack(c);
    const bool product_zero = x.zero || y.zero, product_negative = (x.negative != y.negative) != negate_product;
    if (product_zero) return z.zero ? 0u : (negate_addend ? c ^ 0x80000000u : c);
    const uint64_t product = uint64_t{x.mantissa} * y.mantissa;  // 47 or 48 bits
    if (z.zero) return pack(product_negative, product, x.exponent + y.exponent);
    return sum(product_negative, product << 14, x.exponent + y.exponent - 14, z.negative != negate_addend, uint64_t{z.mantissa} << 38, z.exponent - 38);
}
#if QILIN_SPU_HOST_SINGLE
// The host's float unit for the add, subtract, multiply and fused forms, and their results put right (`exact`): zeros
// made +0, and the lanes the host can't stand in for (an operand's exponent 255, the result's 254 or more) done again
// the exact way, out of line (they are rare).
enum class HostOp : uint8_t { Add, Subtract, Multiply, Fused, FusedNegateProduct, FusedNegateAddend };
// (The vectors in the host's vector registers, so that lifted code keeps its own there around the call.)
#if defined(_MSC_VER)
#define QILIN_SPU_VECTORCALL __vectorcall
#else
#define QILIN_SPU_VECTORCALL
#endif
#if QILIN_SPU_SSE2
using HostVector = __m128i;
using HostFloats = __m128;
#else
using HostVector = uint32x4_t;
using HostFloats = float32x4_t;
#endif
// `result` with the lanes in `lanes` done in whole numbers (`whole`'s way).
QILIN_SPU_COLD inline HostVector QILIN_SPU_VECTORCALL exact_lanes(HostVector result, HostVector x, HostVector y, HostVector z, int lanes, HostOp op) {
    SpuReg out = vec(result);
    const SpuReg a = vec(x), b = vec(y), c = vec(z);
    for (unsigned i = 0; i < 4; ++i) {
        if (!(lanes & (1 << i))) continue;
        switch (op) {
        case HostOp::Add: out.w[i] = add32(a.w[i], b.w[i], false); break;
        case HostOp::Subtract: out.w[i] = add32(a.w[i], b.w[i], true); break;
        case HostOp::Multiply: out.w[i] = multiply32(a.w[i], b.w[i]); break;
        case HostOp::Fused: out.w[i] = fused32(a.w[i], b.w[i], c.w[i], false, false); break;
        case HostOp::FusedNegateProduct: out.w[i] = fused32(a.w[i], b.w[i], c.w[i], true, false); break;
        case HostOp::FusedNegateAddend: out.w[i] = fused32(a.w[i], b.w[i], c.w[i], false, true); break;
        }
    }
    return out.v;
}
// The lanes the host's single precision can't stand in for (`lanes`: an operand's exponent 255, a result past its
// range), done in the host's double precision, all four at once (wide_lanes, below, for each host): an SPU single, its
// largest exponent an ordinary number, is a double exactly; a product of two is exact in a double; with the float unit
// truncating, a sum or a fused result is truncated to 53 bits and then to 24, which is truncating it once; and the way
// back to a single gives the SPU's extended range (an exponent of 255) and its saturation. The same results bit for bit
// as the whole numbers' (the differential test runs it in the `exact` way), at a few dozen vector instructions where
// the whole numbers took a few hundred: a race meets about a million such lanes a second (SPU_Sound_r.elf most).
QILIN_SPU_INLINE void count_redone(int lanes) {
    const unsigned mask = static_cast<unsigned>(lanes);
#if QILIN_SPU_SSE2
    // A movemask has four bits. Sum each pair, then the two pair counts.
    const unsigned pairs = (mask & 5u) + ((mask >> 1) & 5u);
    g_lanes_redone += (pairs & 3u) + (pairs >> 2);
#else
    g_lanes_redone += static_cast<uint64_t>(std::popcount(mask));
#endif
}
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE __m128 f32(const SpuReg& x) { return _mm_castsi128_ps(x.v); }
QILIN_SPU_INLINE __m128i exponents(__m128i v) { return _mm_and_si128(v, _mm_set1_epi32(0x7f800000)); }
QILIN_SPU_INLINE __m128i top_exponent(const SpuReg& v) { return _mm_cmpeq_epi32(exponents(v.v), _mm_set1_epi32(0x7f800000)); }
QILIN_SPU_INLINE __m128i either(__m128i x, __m128i y) { return _mm_or_si128(x, y); }
QILIN_SPU_INLINE __m128 host_add(__m128 x, __m128 y) { return _mm_add_ps(x, y); }
QILIN_SPU_INLINE __m128 host_subtract(__m128 x, __m128 y) { return _mm_sub_ps(x, y); }
QILIN_SPU_INLINE __m128 host_multiply(__m128 x, __m128 y) { return _mm_mul_ps(x, y); }
// Four SPU singles as doubles (words 0 and 1 in `low`). Their sign stays in the top bit, and the exponent bias
// changes from 127 to 1023. A zero exponent is flushed before use, and exponent 255 stays finite.
struct Wide {
    __m128d low, high;
};
QILIN_SPU_INLINE Wide widen(__m128i w) {
    const __m128i zero = _mm_setzero_si128();
    const __m128i sign = _mm_set1_epi64x(INT64_MIN);
    const __m128i exponent_bias = _mm_set1_epi64x(int64_t{1023 - 127} << 52);
    const __m128i flush = _mm_cmpeq_epi32(_mm_and_si128(w, _mm_set1_epi32(0x7f800000)), zero);
    const auto half = [=](__m128i words, __m128i mask) {
        const __m128i magnitude = _mm_srli_epi64(_mm_andnot_si128(sign, words), 3);
        const __m128i normal = _mm_or_si128(_mm_add_epi64(magnitude, exponent_bias), _mm_and_si128(sign, words));
        return _mm_castsi128_pd(_mm_andnot_si128(mask, normal));
    };
    return {half(_mm_unpacklo_epi32(zero, w), _mm_unpacklo_epi32(flush, flush)),
            half(_mm_unpackhi_epi32(zero, w), _mm_unpackhi_epi32(flush, flush))};
}
// Four finite doubles back as SPU singles. Drop the low fraction bits to truncate, keep exponent 255, and clamp
// magnitudes outside the SPU's range. The operands from widen and their sums and products are finite in double precision.
QILIN_SPU_INLINE __m128i narrow(const Wide& r) {
    const __m128i low = _mm_castpd_si128(r.low), high = _mm_castpd_si128(r.high);
    // SHUFPS can gather the same word of each 64-bit lane from both halves.
    const __m128i upper_words = _mm_castps_si128(
        _mm_shuffle_ps(_mm_castsi128_ps(low), _mm_castsi128_ps(high), _MM_SHUFFLE(3, 1, 3, 1)));
    const __m128i kept_bits = _mm_castps_si128(
        _mm_shuffle_ps(_mm_castsi128_ps(_mm_srli_epi64(low, 29)), _mm_castsi128_ps(_mm_srli_epi64(high, 29)), _MM_SHUFFLE(2, 0, 2, 0)));
    const __m128i exponent = _mm_and_si128(upper_words, _mm_set1_epi32(0x7ff00000));
    const __m128i sign = _mm_and_si128(upper_words, _mm_set1_epi32(INT32_MIN));
    constexpr int exponent_offset = 1023 - 127;
    const __m128i normal = _mm_sub_epi32(kept_bits, _mm_set1_epi32(std::bit_cast<int32_t>(static_cast<uint32_t>(exponent_offset) << 23)));
    const __m128i too_small = _mm_cmpgt_epi32(_mm_set1_epi32((exponent_offset + 1) << 20), exponent);
    const __m128i too_large = _mm_cmpgt_epi32(exponent, _mm_set1_epi32((exponent_offset + 255) << 20));
    const __m128i magnitude = _mm_and_si128(_mm_or_si128(too_large, normal), _mm_set1_epi32(INT32_MAX));
    return _mm_andnot_si128(too_small, _mm_or_si128(magnitude, sign));
}
QILIN_SPU_COLD inline HostVector QILIN_SPU_VECTORCALL wide_lanes(HostVector x, HostVector y, HostVector z, int lanes, HostOp op) {
    count_redone(lanes);
    const Wide a = widen(x), b = widen(y);
    switch (op) {
    case HostOp::Add: return narrow({_mm_add_pd(a.low, b.low), _mm_add_pd(a.high, b.high)});
    case HostOp::Subtract: return narrow({_mm_sub_pd(a.low, b.low), _mm_sub_pd(a.high, b.high)});
    case HostOp::Multiply: return narrow({_mm_mul_pd(a.low, b.low), _mm_mul_pd(a.high, b.high)});
    default: break;
    }
    const Wide c = widen(z), product{_mm_mul_pd(a.low, b.low), _mm_mul_pd(a.high, b.high)};
    if (op == HostOp::FusedNegateProduct) return narrow({_mm_sub_pd(c.low, product.low), _mm_sub_pd(c.high, product.high)});
    if (op == HostOp::FusedNegateAddend) return narrow({_mm_sub_pd(product.low, c.low), _mm_sub_pd(product.high, c.high)});
    return narrow({_mm_add_pd(product.low, c.low), _mm_add_pd(product.high, c.high)});
}
QILIN_SPU_INLINE SpuReg host_result(__m128 result, __m128i bad_operands, HostOp op, const SpuReg& a, const SpuReg& b, const SpuReg& c) {
    const __m128i r = _mm_castps_si128(result);
    const __m128i e = exponents(r);
    const __m128i bad = _mm_or_si128(bad_operands, _mm_cmpgt_epi32(e, _mm_set1_epi32(253 << 23)));
    const __m128i out = _mm_andnot_si128(_mm_cmpeq_epi32(e, _mm_setzero_si128()), r);
    if (const int lanes = _mm_movemask_ps(_mm_castsi128_ps(bad))) return vec(wide_lanes(a.v, b.v, c.v, lanes, op));
    return vec(out);
}
// A zero made +0 (to the float unit -0 is equal to 0; results are never denormal, flushed as they are).
QILIN_SPU_INLINE SpuReg plus_zero(__m128 r) { return vec(_mm_castps_si128(_mm_and_ps(r, _mm_cmpneq_ps(r, _mm_setzero_ps())))); }
// `relaxed`'s result: made +0 if zero, and the lanes where `check` (the result, or the result and the product or'd: the
// or's exponent is at least each one's) has exponent 254 or 255 done again the exact way.
QILIN_SPU_INLINE SpuReg relaxed_result(__m128 result, __m128i check, HostOp op, const SpuReg& a, const SpuReg& b, const SpuReg& c) {
    const SpuReg out = plus_zero(result);
    const __m128i top = _mm_cmpgt_epi32(_mm_and_si128(check, _mm_set1_epi32(0x7fffffff)), _mm_set1_epi32(0x7effffff));
    if (const int lanes = _mm_movemask_ps(_mm_castsi128_ps(top))) [[unlikely]]
        return vec(wide_lanes(a.v, b.v, c.v, lanes, op));
    return out;
}
QILIN_SPU_INLINE SpuReg relaxed_two(__m128 result, HostOp op, const SpuReg& a, const SpuReg& b) { return relaxed_result(result, _mm_castps_si128(result), op, a, b, b); }
// Whether a lane of either operand is a NaN to the host (its exponent 255 and its fraction not zero).
QILIN_SPU_INLINE bool host_nan(const SpuReg& a, const SpuReg& b) { return _mm_movemask_ps(_mm_cmpunord_ps(f32(a), f32(b))) != 0; }
// a * b + c (with `negate_product` c - a * b, with `negate_addend` a * b - c), in double precision.
QILIN_SPU_INLINE __m128 fused_exact(const SpuReg& a, const SpuReg& b, const SpuReg& c, bool negate_product, bool negate_addend) {
    const __m128 x = f32(a), y = f32(b), z = f32(c);
    const auto half = [&](__m128d px, __m128d py, __m128d pz) {
        __m128d product = _mm_mul_pd(px, py);
        if (negate_product) product = _mm_sub_pd(_mm_setzero_pd(), product);
        return negate_addend ? _mm_sub_pd(product, pz) : _mm_add_pd(product, pz);
    };
    const __m128d low = half(_mm_cvtps_pd(x), _mm_cvtps_pd(y), _mm_cvtps_pd(z));
    const __m128d high = half(_mm_cvtps_pd(_mm_movehl_ps(x, x)), _mm_cvtps_pd(_mm_movehl_ps(y, y)), _mm_cvtps_pd(_mm_movehl_ps(z, z)));
    // (Not _mm_movelh_ps: MSVC 19.44 can lose its first operand when the result's first lane is then splatted.)
    return _mm_castpd_ps(_mm_unpacklo_pd(_mm_castps_pd(_mm_cvtpd_ps(low)), _mm_castps_pd(_mm_cvtpd_ps(high))));
}
// The same as a multiply then an add or subtract, each truncated (relaxed: x86-64 need not have a fused multiply-add); a
// product past the host's range is tested with the result, so that the sum of an overflowing product is exact too.
QILIN_SPU_INLINE SpuReg fused_relaxed(const SpuReg& a, const SpuReg& b, const SpuReg& c, bool negate_product, bool negate_addend, HostOp op) {
    const __m128 product = _mm_mul_ps(f32(a), f32(b));
    const __m128 r = negate_product ? _mm_sub_ps(f32(c), product) : negate_addend ? _mm_sub_ps(product, f32(c)) : _mm_add_ps(product, f32(c));
    return relaxed_result(r, _mm_or_si128(_mm_castps_si128(product), _mm_castps_si128(r)), op, a, b, c);
}
#else
QILIN_SPU_INLINE float32x4_t f32(const SpuReg& x) { return vreinterpretq_f32_u32(x.v); }
QILIN_SPU_INLINE uint32x4_t exponents(uint32x4_t v) { return vandq_u32(vshrq_n_u32(v, 23), vdupq_n_u32(0xff)); }
QILIN_SPU_INLINE uint32x4_t top_exponent(const SpuReg& v) { return vceqq_u32(exponents(v.v), vdupq_n_u32(0xff)); }
QILIN_SPU_INLINE uint32x4_t either(uint32x4_t x, uint32x4_t y) { return vorrq_u32(x, y); }
QILIN_SPU_INLINE float32x4_t host_add(float32x4_t x, float32x4_t y) { return vaddq_f32(x, y); }
QILIN_SPU_INLINE float32x4_t host_subtract(float32x4_t x, float32x4_t y) { return vsubq_f32(x, y); }
QILIN_SPU_INLINE float32x4_t host_multiply(float32x4_t x, float32x4_t y) { return vmulq_f32(x, y); }
// (As x86-64's, below: the lanes past the host's range in double precision.)
struct Wide {
    float64x2_t low, high;
};
QILIN_SPU_INLINE Wide widen(uint32x4_t w) {
    const uint32x4_t e = exponents(w);
    const uint32x4_t top = vandq_u32(vceqq_u32(e, vdupq_n_u32(0xff)), vdupq_n_u32(0x00800000));
    const float32x4_t v = vreinterpretq_f32_u32(vsubq_u32(vbicq_u32(w, vceqzq_u32(e)), top));
    const float32x4_t scale = vreinterpretq_f32_u32(vaddq_u32(vdupq_n_u32(0x3f800000), top));
    return {vmulq_f64(vcvt_f64_f32(vget_low_f32(v)), vcvt_f64_f32(vget_low_f32(scale))), vmulq_f64(vcvt_high_f64_f32(v), vcvt_high_f64_f32(scale))};
}
QILIN_SPU_INLINE uint32x4_t narrow(const Wide& r) {
    const float32x4_t f = vcvt_high_f32_f64(vcvt_f32_f64(r.low), r.high);
    const float64x2_t half = vdupq_n_f64(0.5);
    const uint32x4_t g = vreinterpretq_u32_f32(vcvt_high_f32_f64(vcvt_f32_f64(vmulq_f64(r.low, half)), vmulq_f64(r.high, half)));
    const uint32x4_t big = vcgtq_u32(vshlq_n_u32(g, 1), vdupq_n_u32(0xfdffffffu));
    const uint32x4_t small = vbicq_u32(vreinterpretq_u32_f32(f), vceqzq_f32(f));
    return vbslq_u32(big, vaddq_u32(g, vdupq_n_u32(0x00800000)), small);
}
QILIN_SPU_COLD inline HostVector QILIN_SPU_VECTORCALL wide_lanes(HostVector x, HostVector y, HostVector z, int lanes, HostOp op) {
    count_redone(lanes);
    const Wide a = widen(x), b = widen(y);
    const auto one = [op](float64x2_t p, float64x2_t q, float64x2_t r) {
        switch (op) {
        case HostOp::Add: return vaddq_f64(p, q);
        case HostOp::Subtract: return vsubq_f64(p, q);
        case HostOp::Multiply: return vmulq_f64(p, q);
        case HostOp::Fused: return vaddq_f64(vmulq_f64(p, q), r);
        case HostOp::FusedNegateProduct: return vsubq_f64(r, vmulq_f64(p, q));
        case HostOp::FusedNegateAddend: return vsubq_f64(vmulq_f64(p, q), r);
        }
        return p;
    };
    const Wide c = op == HostOp::Add || op == HostOp::Subtract || op == HostOp::Multiply ? a : widen(z);
    return narrow({one(a.low, b.low, c.low), one(a.high, b.high, c.high)});
}
QILIN_SPU_INLINE SpuReg host_result(float32x4_t result, uint32x4_t bad_operands, HostOp op, const SpuReg& a, const SpuReg& b, const SpuReg& c) {
    const uint32x4_t r = vreinterpretq_u32_f32(result);
    const uint32x4_t e = exponents(r);
    const uint32x4_t bad = vorrq_u32(bad_operands, vcgtq_u32(e, vdupq_n_u32(253)));
    const uint32x4_t out = vbicq_u32(r, vceqzq_u32(e));
    if (vmaxvq_u32(bad)) {
        const uint32x4_t lane_bits = {1, 2, 4, 8};
        return vec(wide_lanes(a.v, b.v, c.v, static_cast<int>(vaddvq_u32(vandq_u32(bad, lane_bits))), op));
    }
    return vec(out);
}
QILIN_SPU_INLINE SpuReg plus_zero(float32x4_t r) { return vec(vbicq_u32(vreinterpretq_u32_f32(r), vceqzq_f32(r))); }
// (As x86-64's, above: the word shifted left by one, the sign gone, is above 0xFDFFFFFF when the exponent is 254 or 255.)
QILIN_SPU_INLINE SpuReg relaxed_result(float32x4_t result, uint32x4_t check, HostOp op, const SpuReg& a, const SpuReg& b, const SpuReg& c) {
    const SpuReg out = plus_zero(result);
    const uint32x4_t top = vcgtq_u32(vshlq_n_u32(check, 1), vdupq_n_u32(0xfdffffffu));
    if (vmaxvq_u32(top)) [[unlikely]] {
        const uint32x4_t lane_bits = {1, 2, 4, 8};
        return vec(wide_lanes(a.v, b.v, c.v, static_cast<int>(vaddvq_u32(vandq_u32(top, lane_bits))), op));
    }
    return out;
}
QILIN_SPU_INLINE SpuReg relaxed_two(float32x4_t result, HostOp op, const SpuReg& a, const SpuReg& b) {
    return relaxed_result(result, vreinterpretq_u32_f32(result), op, a, b, b);
}
QILIN_SPU_INLINE bool host_nan(const SpuReg& a, const SpuReg& b) { return vminvq_u32(vandq_u32(vceqq_f32(f32(a), f32(a)), vceqq_f32(f32(b), f32(b)))) == 0; }
// ARM64's fused multiply-add rounds once, as the SPU's does: exact and relaxed alike.
QILIN_SPU_INLINE float32x4_t fused_exact(const SpuReg& a, const SpuReg& b, const SpuReg& c, bool negate_product, bool negate_addend) {
    if (negate_product) return vfmsq_f32(f32(c), f32(a), f32(b));
    return vfmaq_f32(negate_addend ? vnegq_f32(f32(c)) : f32(c), f32(a), f32(b));
}
QILIN_SPU_INLINE SpuReg fused_relaxed(const SpuReg& a, const SpuReg& b, const SpuReg& c, bool negate_product, bool negate_addend, HostOp op) {
    const float32x4_t r = fused_exact(a, b, c, negate_product, negate_addend);
    return relaxed_result(r, vreinterpretq_u32_f32(r), op, a, b, c);
}
#endif
// The exact ways, out of line: `exact`'s float unit put right, or `whole`'s whole numbers. Each instruction's inline
// form is play's, `relaxed`, a few instructions and a test of the result; the others are a call (a test and a branch the processor predicts, the
// way being the same all through). Inline as well, they made the lifted SPU code's largest file take MSVC 60% longer
// to compile and a third more memory, for the ways play doesn't use.
template <HostOp op>
QILIN_SPU_NOINLINE HostVector QILIN_SPU_VECTORCALL exact_single(HostVector x, HostVector y, HostVector z) {
    if (float_mode() == FloatMode::whole) return exact_lanes(x, x, y, z, 15, op);
    const SpuReg a = vec(x), b = vec(y), c = vec(z);
    if constexpr (op == HostOp::Add) return host_result(host_add(f32(a), f32(b)), either(top_exponent(a), top_exponent(b)), op, a, b, c).v;
    else if constexpr (op == HostOp::Subtract) return host_result(host_subtract(f32(a), f32(b)), either(top_exponent(a), top_exponent(b)), op, a, b, c).v;
    else if constexpr (op == HostOp::Multiply) return host_result(host_multiply(f32(a), f32(b)), either(top_exponent(a), top_exponent(b)), op, a, b, c).v;
    else
        return host_result(fused_exact(a, b, c, op == HostOp::FusedNegateProduct, op == HostOp::FusedNegateAddend), either(either(top_exponent(a), top_exponent(b)), top_exponent(c)),
                           op, a, b, c)
            .v;
}
QILIN_SPU_INLINE SpuReg fa(const SpuReg& a, const SpuReg& b) {
    if (float_mode() != FloatMode::relaxed) [[unlikely]]
        return vec(exact_single<HostOp::Add>(a.v, b.v, b.v));
    return relaxed_two(host_add(f32(a), f32(b)), HostOp::Add, a, b);
}
QILIN_SPU_INLINE SpuReg fs(const SpuReg& a, const SpuReg& b) {
    if (float_mode() != FloatMode::relaxed) [[unlikely]]
        return vec(exact_single<HostOp::Subtract>(a.v, b.v, b.v));
    return relaxed_two(host_subtract(f32(a), f32(b)), HostOp::Subtract, a, b);
}
QILIN_SPU_INLINE SpuReg fm(const SpuReg& a, const SpuReg& b) {
    if (float_mode() != FloatMode::relaxed) [[unlikely]]
        return vec(exact_single<HostOp::Multiply>(a.v, b.v, b.v));
    return relaxed_two(host_multiply(f32(a), f32(b)), HostOp::Multiply, a, b);
}
// a * b + c, the product exact; with `negate_product` c - a * b, with `negate_addend` a * b - c.
template <bool negate_product, bool negate_addend>
QILIN_SPU_INLINE SpuReg fused(const SpuReg& a, const SpuReg& b, const SpuReg& c) {
    constexpr HostOp op = negate_product ? HostOp::FusedNegateProduct : negate_addend ? HostOp::FusedNegateAddend : HostOp::Fused;
    if (float_mode() != FloatMode::relaxed) [[unlikely]]
        return vec(exact_single<op>(a.v, b.v, c.v));
    return fused_relaxed(a, b, c, negate_product, negate_addend, op);
}
// ---- checked runs: the lifter's straight-line runs of float instructions (recomp/src/spu_lift.cpp) ----
// In a run of instructions that only write registers, the `relaxed` way's test of each result needn't branch: each add,
// subtract, multiply and fused form keeps the largest exponent its results (and its products) gave in each lane in a
// RunCheck, two instructions a result, and makes a zero +0 as it does; the run tests the RunCheck once, at its end. If
// any lane reached 254 (a result the host can't stand in for: see the top), the run's inputs are put back and it is
// done again as outside a run, each instruction tested as it goes. So a run's results are `relaxed`'s: bit for bit, but
// for x86-64's fused forms, whose product and sum a run tests each where an instruction alone tests the two or'd (whose
// exponent can look 254 when neither's is, and then the lane is done exactly): a run keeps the multiply and add each
// truncated there, as `relaxed` does in range. The way is read once a run (relaxed_run): in `whole` and `exact` a run
// is done as outside one from the start. (Branching at every instruction, and an and, a compare and an or to test each,
// the sound core's reverb FFT took 14.3 us a call with MSVC and 11.5 with the players' Clang.)
QILIN_SPU_INLINE bool relaxed_run() { return float_mode() == FloatMode::relaxed; }
// A result in a run that the lifter found only float instructions read before the run overwrites it (spu_lift.cpp,
// zero_blind): its zero may stay -0 (to an add, subtract, multiply, fused form or float compare -0 is +0, and no other
// result depends on a zero's sign), so it isn't made +0. Its preferred word's local is (word0_plus_zero).
struct AnyZero {};
inline constexpr AnyZero any_zero{};
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE __m128i vec_bits(__m128 r) { return _mm_castps_si128(r); }
// (Each word doubled, its sign shifted out, has its exponent in its top byte: the bytes' running maximum, two
// instructions a result, has in each word's top byte the largest exponent the run gave in that lane.)
struct RunCheck {
    __m128i most = _mm_setzero_si128();
    QILIN_SPU_INLINE void note(__m128i result) { most = _mm_max_epu8(most, _mm_add_epi32(result, result)); }
    QILIN_SPU_INLINE void note_pair(__m128i product, __m128i result) {
        // Combine the two exponents before updating the running maximum, so the run has one dependent max per fused operation.
        const __m128i pair = _mm_max_epu8(_mm_add_epi32(product, product), _mm_add_epi32(result, result));
        most = _mm_max_epu8(most, pair);
    }
    QILIN_SPU_INLINE bool any() const {
        const __m128i top = _mm_cmpeq_epi8(_mm_max_epu8(most, _mm_set1_epi8(static_cast<char>(0xfe))), most);  // (bytes of 254 or more)
        return (_mm_movemask_epi8(top) & 0x8888) != 0;
    }
};
QILIN_SPU_INLINE SpuReg checked(__m128 result, __m128i check, RunCheck& run) {
    run.note(check);
    return plus_zero(result);
}
QILIN_SPU_INLINE SpuReg checked(__m128 result, __m128i check, RunCheck& run, AnyZero) {
    run.note(check);
    return vec(_mm_castps_si128(result));
}
template <bool negate_product, bool negate_addend, typename... Zero>
QILIN_SPU_INLINE SpuReg fused(const SpuReg& a, const SpuReg& b, const SpuReg& c, RunCheck& run, Zero...) {
    const __m128 product = _mm_mul_ps(f32(a), f32(b));
    const __m128 r = negate_product ? _mm_sub_ps(f32(c), product) : negate_addend ? _mm_sub_ps(product, f32(c)) : _mm_add_ps(product, f32(c));
    run.note_pair(_mm_castps_si128(product), _mm_castps_si128(r));
    if constexpr (sizeof...(Zero) == 0) return plus_zero(r);
    else return vec(_mm_castps_si128(r));
}
#else
QILIN_SPU_INLINE uint32x4_t vec_bits(float32x4_t r) { return vreinterpretq_u32_f32(r); }
// (As x86-64's: the largest of each lane's results doubled, its exponent in the top byte.)
struct RunCheck {
    uint32x4_t most = vdupq_n_u32(0);
    QILIN_SPU_INLINE void note(uint32x4_t result) { most = vmaxq_u32(most, vshlq_n_u32(result, 1)); }
    QILIN_SPU_INLINE bool any() const { return vmaxvq_u32(most) > 0xfdffffffu; }
};
QILIN_SPU_INLINE SpuReg checked(float32x4_t result, uint32x4_t check, RunCheck& run) {
    run.note(check);
    return plus_zero(result);
}
QILIN_SPU_INLINE SpuReg checked(float32x4_t result, uint32x4_t check, RunCheck& run, AnyZero) {
    run.note(check);
    return vec(vreinterpretq_u32_f32(result));
}
template <bool negate_product, bool negate_addend, typename... Zero>
QILIN_SPU_INLINE SpuReg fused(const SpuReg& a, const SpuReg& b, const SpuReg& c, RunCheck& run, Zero... zero) {
    const float32x4_t r = fused_exact(a, b, c, negate_product, negate_addend);
    return checked(r, vreinterpretq_u32_f32(r), run, zero...);
}
#endif
template <typename... Zero>
QILIN_SPU_INLINE SpuReg fa(const SpuReg& a, const SpuReg& b, RunCheck& run, Zero... zero) {
    const HostFloats r = host_add(f32(a), f32(b));
    return checked(r, vec_bits(r), run, zero...);
}
template <typename... Zero>
QILIN_SPU_INLINE SpuReg fs(const SpuReg& a, const SpuReg& b, RunCheck& run, Zero... zero) {
    const HostFloats r = host_subtract(f32(a), f32(b));
    return checked(r, vec_bits(r), run, zero...);
}
template <typename... Zero>
QILIN_SPU_INLINE SpuReg fm(const SpuReg& a, const SpuReg& b, RunCheck& run, Zero... zero) {
    const HostFloats r = host_multiply(f32(a), f32(b));
    return checked(r, vec_bits(r), run, zero...);
}
#else
inline SpuReg fa(const SpuReg& a, const SpuReg& b) { return words(a, b, [](uint32_t p, uint32_t q) { return add32(p, q, false); }); }
inline SpuReg fs(const SpuReg& a, const SpuReg& b) { return words(a, b, [](uint32_t p, uint32_t q) { return add32(p, q, true); }); }
inline SpuReg fm(const SpuReg& a, const SpuReg& b) { return words(a, b, [](uint32_t p, uint32_t q) { return multiply32(p, q); }); }
template <bool negate_product, bool negate_addend>
inline SpuReg fused(const SpuReg& a, const SpuReg& b, const SpuReg& c) {
    return {{fused32(a.w[0], b.w[0], c.w[0], negate_product, negate_addend), fused32(a.w[1], b.w[1], c.w[1], negate_product, negate_addend),
             fused32(a.w[2], b.w[2], c.w[2], negate_product, negate_addend), fused32(a.w[3], b.w[3], c.w[3], negate_product, negate_addend)}};
}
#endif
#if !QILIN_SPU_HOST_SINGLE
// (Checked runs without a host float unit: never relaxed, so a run is always done the exact way; these only compile.)
inline bool relaxed_run() { return false; }
struct RunCheck {
    bool any() const { return false; }
};
struct AnyZero {};
inline constexpr AnyZero any_zero{};
template <typename... Zero>
inline SpuReg fa(const SpuReg& a, const SpuReg& b, RunCheck&, Zero...) { return fa(a, b); }
template <typename... Zero>
inline SpuReg fs(const SpuReg& a, const SpuReg& b, RunCheck&, Zero...) { return fs(a, b); }
template <typename... Zero>
inline SpuReg fm(const SpuReg& a, const SpuReg& b, RunCheck&, Zero...) { return fm(a, b); }
template <bool negate_product, bool negate_addend, typename... Zero>
inline SpuReg fused(const SpuReg& a, const SpuReg& b, const SpuReg& c, RunCheck&, Zero...) { return fused<negate_product, negate_addend>(a, b, c); }
#endif
template <typename... Zero>
QILIN_SPU_INLINE SpuReg fma(const SpuReg& a, const SpuReg& b, const SpuReg& c, RunCheck& run, Zero... zero) { return fused<false, false>(a, b, c, run, zero...); }
template <typename... Zero>
QILIN_SPU_INLINE SpuReg fms(const SpuReg& a, const SpuReg& b, const SpuReg& c, RunCheck& run, Zero... zero) { return fused<false, true>(a, b, c, run, zero...); }
template <typename... Zero>
QILIN_SPU_INLINE SpuReg fnms(const SpuReg& a, const SpuReg& b, const SpuReg& c, RunCheck& run, Zero... zero) { return fused<true, false>(a, b, c, run, zero...); }
// The preferred word of a result left -0 (any_zero): as the SPU has it, +0.
QILIN_SPU_INLINE uint32_t word0_plus_zero(const SpuReg& r) {
    const uint32_t w = r.w[0];
    return w == 0x80000000u ? 0u : w;
}
QILIN_SPU_INLINE SpuReg fma(const SpuReg& a, const SpuReg& b, const SpuReg& c) { return fused<false, false>(a, b, c); }
QILIN_SPU_INLINE SpuReg fms(const SpuReg& a, const SpuReg& b, const SpuReg& c) { return fused<false, true>(a, b, c); }
QILIN_SPU_INLINE SpuReg fnms(const SpuReg& a, const SpuReg& b, const SpuReg& c) { return fused<true, false>(a, b, c); }

// ---- compares: every word with a zero exponent is the one zero ----
inline int64_t ordered(uint32_t w) {
    if (((w >> 23) & 0xffu) == 0) return 0;
    const int64_t magnitude = w & 0x7fffffffu;
    return (w >> 31) ? -magnitude : magnitude;
}
#if QILIN_SPU_HOST_SINGLE
// The exact compares (both exact ways), out of line as the arithmetic's are: the same order as signed words, zero for a
// zero exponent and the magnitude with the sign's (as ordered()). `relaxed` compares as the host's floats do, but for
// operands of which a lane is a NaN to the host: those are compared exactly (an infinity is ordered as the SPU orders it).
enum class Compare : uint8_t { equal, greater, magnitude_equal, magnitude_greater };
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE __m128i ordered_words(__m128i w, bool magnitude) {
    const __m128i zero = _mm_cmpeq_epi32(_mm_and_si128(w, _mm_set1_epi32(0x7f800000)), _mm_setzero_si128());
    const __m128i m = _mm_andnot_si128(zero, w);
    const __m128i size = _mm_and_si128(m, _mm_set1_epi32(0x7fffffff));
    if (magnitude) return size;
    const __m128i sign = _mm_srai_epi32(m, 31);
    return _mm_sub_epi32(_mm_xor_si128(size, sign), sign);
}
template <Compare k>
QILIN_SPU_NOINLINE __m128i QILIN_SPU_VECTORCALL exact_compare(__m128i x, __m128i y) {
    constexpr bool magnitude = k == Compare::magnitude_equal || k == Compare::magnitude_greater;
    const __m128i p = ordered_words(x, magnitude), q = ordered_words(y, magnitude);
    return k == Compare::equal || k == Compare::magnitude_equal ? _mm_cmpeq_epi32(p, q) : _mm_cmpgt_epi32(p, q);
}
QILIN_SPU_INLINE __m128 magnitudes(const SpuReg& a) { return _mm_and_ps(f32(a), _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff))); }
QILIN_SPU_INLINE __m128i relaxed_equal(const SpuReg& a, const SpuReg& b) { return _mm_castps_si128(_mm_cmpeq_ps(f32(a), f32(b))); }
QILIN_SPU_INLINE __m128i relaxed_greater(const SpuReg& a, const SpuReg& b) { return _mm_castps_si128(_mm_cmpgt_ps(f32(a), f32(b))); }
QILIN_SPU_INLINE __m128i relaxed_magnitude_equal(const SpuReg& a, const SpuReg& b) { return _mm_castps_si128(_mm_cmpeq_ps(magnitudes(a), magnitudes(b))); }
QILIN_SPU_INLINE __m128i relaxed_magnitude_greater(const SpuReg& a, const SpuReg& b) { return _mm_castps_si128(_mm_cmpgt_ps(magnitudes(a), magnitudes(b))); }
#else
QILIN_SPU_INLINE int32x4_t ordered_words(uint32x4_t w, bool magnitude) {
    const uint32x4_t m = vandq_u32(w, vtstq_u32(w, vdupq_n_u32(0x7f800000)));
    const int32x4_t size = vreinterpretq_s32_u32(vandq_u32(m, vdupq_n_u32(0x7fffffff)));
    if (magnitude) return size;
    const int32x4_t sign = vshrq_n_s32(vreinterpretq_s32_u32(m), 31);
    return vsubq_s32(veorq_s32(size, sign), sign);
}
template <Compare k>
QILIN_SPU_NOINLINE uint32x4_t exact_compare(uint32x4_t x, uint32x4_t y) {
    constexpr bool magnitude = k == Compare::magnitude_equal || k == Compare::magnitude_greater;
    const int32x4_t p = ordered_words(x, magnitude), q = ordered_words(y, magnitude);
    return k == Compare::equal || k == Compare::magnitude_equal ? vceqq_s32(p, q) : vcgtq_s32(p, q);
}
QILIN_SPU_INLINE uint32x4_t relaxed_equal(const SpuReg& a, const SpuReg& b) { return vceqq_f32(f32(a), f32(b)); }
QILIN_SPU_INLINE uint32x4_t relaxed_greater(const SpuReg& a, const SpuReg& b) { return vcgtq_f32(f32(a), f32(b)); }
QILIN_SPU_INLINE uint32x4_t relaxed_magnitude_equal(const SpuReg& a, const SpuReg& b) { return vceqq_f32(vabsq_f32(f32(a)), vabsq_f32(f32(b))); }
QILIN_SPU_INLINE uint32x4_t relaxed_magnitude_greater(const SpuReg& a, const SpuReg& b) { return vcagtq_f32(f32(a), f32(b)); }
#endif
#define QILIN_SPU_COMPARE(name, kind)                                                       \
    QILIN_SPU_INLINE SpuReg name(const SpuReg& a, const SpuReg& b) {                        \
        if (float_mode() != FloatMode::relaxed || host_nan(a, b)) [[unlikely]]              \
            return vec(exact_compare<Compare::kind>(a.v, b.v));                             \
        return vec(relaxed_##kind(a, b));                                                   \
    }
QILIN_SPU_COMPARE(fceq, equal)
QILIN_SPU_COMPARE(fcgt, greater)
QILIN_SPU_COMPARE(fcmeq, magnitude_equal)
QILIN_SPU_COMPARE(fcmgt, magnitude_greater)
#undef QILIN_SPU_COMPARE
#else
inline SpuReg fceq(const SpuReg& a, const SpuReg& b) { return words(a, b, [](uint32_t p, uint32_t q) { return ordered(p) == ordered(q) ? 0xffffffffu : 0u; }); }
inline SpuReg fcgt(const SpuReg& a, const SpuReg& b) { return words(a, b, [](uint32_t p, uint32_t q) { return ordered(p) > ordered(q) ? 0xffffffffu : 0u; }); }
inline SpuReg fcmeq(const SpuReg& a, const SpuReg& b) {
    return words(a, b, [](uint32_t p, uint32_t q) { return ordered(p & 0x7fffffffu) == ordered(q & 0x7fffffffu) ? 0xffffffffu : 0u; });
}
inline SpuReg fcmgt(const SpuReg& a, const SpuReg& b) {
    return words(a, b, [](uint32_t p, uint32_t q) { return ordered(p & 0x7fffffffu) > ordered(q & 0x7fffffffu) ? 0xffffffffu : 0u; });
}
#endif

// ---- conversions with whole numbers: `scale` is the number of bits after the binary point (0 to 127) ----
// Word by word, in whole numbers (`whole`'s way, and a scale past the host's range); below, the host's float unit.
inline SpuReg csflt_words(const SpuReg& a, int scale) {
    return words(a, [scale](uint32_t w) {
        const bool negative = (w >> 31) != 0;
        return pack(negative, negative ? uint64_t{0u - w} : uint64_t{w}, -scale);
    });
}
inline SpuReg cuflt_words(const SpuReg& a, int scale) { return words(a, [scale](uint32_t w) { return pack(false, w, -scale); }); }
// The whole part of |x| * 2^scale, or 2^32 if it is that or more.
inline uint64_t whole(const Single& x, int scale) {
    const int up = x.exponent + scale;
    if (up > 8) return uint64_t{1} << 32;
    if (up >= 0) return uint64_t{x.mantissa} << up;
    return up <= -32 ? 0 : uint64_t{x.mantissa} >> -up;
}
inline SpuReg cflts_words(const SpuReg& a, int scale) {
    return words(a, [scale](uint32_t w) -> uint32_t {
        const Single x = unpack(w);
        if (x.zero) return 0;
        const uint64_t magnitude = whole(x, scale);
        if (x.negative) return magnitude >= 0x80000000u ? 0x80000000u : 0u - static_cast<uint32_t>(magnitude);
        return magnitude > 0x7fffffffu ? 0x7fffffffu : static_cast<uint32_t>(magnitude);
    });
}
#if QILIN_SPU_HOST_SINGLE
// With the float unit set for the SPU (round toward zero, denormals zero in and out), the host's own conversions give
// the SPU's results bit for bit (the differential test checks them in the relaxed way). A whole number to a single is
// truncated as the SPU truncates it, and the scale is a power of two, exact (a result too small is flushed to zero, as
// the SPU's is: only its sign is put right). A single to a whole number: scaled (exact, or saturated, which converts
// as out of range), then truncated; out of range (and an operand with exponent 255, a NaN or an infinity to the host)
// is 0x80000000 to SSE, made 0x7FFFFFFF for a positive word; ARM64's saturates itself, but for a NaN.
// (Each was a call, a lane at a time, in the sound core's resampling loop: 7% of its time.)
QILIN_SPU_INLINE SpuReg csflt(const SpuReg& a, int scale) {
    if (float_mode() == FloatMode::whole || scale > 126) [[unlikely]]
        return csflt_words(a, scale);
#if QILIN_SPU_SSE2
    __m128 r = _mm_cvtepi32_ps(a.v);
    if (scale) r = _mm_mul_ps(r, _mm_castsi128_ps(_mm_set1_epi32((127 - scale) << 23)));
#else
    float32x4_t r = vcvtq_f32_s32(vreinterpretq_s32_u32(a.v));
    if (scale) r = vmulq_f32(r, vreinterpretq_f32_u32(vdupq_n_u32(static_cast<uint32_t>(127 - scale) << 23)));
#endif
    return plus_zero(r);
}
QILIN_SPU_INLINE SpuReg cflts(const SpuReg& a, int scale) {
    if (float_mode() == FloatMode::whole) [[unlikely]]
        return cflts_words(a, scale);
#if QILIN_SPU_SSE2
    __m128 x = f32(a);
    if (scale) x = _mm_mul_ps(x, _mm_castsi128_ps(_mm_set1_epi32((127 + scale) << 23)));
    const __m128i r = _mm_cvttps_epi32(x);
    const __m128i positive_out = _mm_and_si128(_mm_cmpeq_epi32(r, _mm_set1_epi32(INT32_MIN)), _mm_cmpgt_epi32(a.v, _mm_set1_epi32(-1)));
    return vec(_mm_add_epi32(r, positive_out));  // (0x80000000 - 1)
#else
    float32x4_t x = f32(a);
    if (scale) x = vmulq_f32(x, vreinterpretq_f32_u32(vdupq_n_u32(static_cast<uint32_t>(127 + scale) << 23)));
    const uint32x4_t r = vreinterpretq_u32_s32(vcvtq_s32_f32(x));
    const uint32x4_t saturated = veorq_u32(vdupq_n_u32(0x7fffffffu), vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_u32(a.v), 31)));
    return vec(vbslq_u32(vmvnq_u32(vceqq_f32(x, x)), saturated, r));
#endif
}
// (No conversion of whole numbers without a sign on SSE2: the halves apart, each exact in a single, and their sum
// truncated once, which is the word truncated. AVX-512 has it, but no compiler here is asked for that.)
QILIN_SPU_INLINE SpuReg cuflt(const SpuReg& a, int scale) {
    if (float_mode() == FloatMode::whole || scale > 126) [[unlikely]]
        return cuflt_words(a, scale);
#if QILIN_SPU_SSE2
    const __m128 high = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(a.v, 16)), _mm_set1_ps(65536.0f));
    __m128 r = _mm_add_ps(high, _mm_cvtepi32_ps(_mm_and_si128(a.v, _mm_set1_epi32(0xffff))));
    if (scale) r = _mm_mul_ps(r, _mm_castsi128_ps(_mm_set1_epi32((127 - scale) << 23)));
    return vec(_mm_castps_si128(r));  // (never -0: no word is negative)
#else
    float32x4_t r = vcvtq_f32_u32(a.v);
    if (scale) r = vmulq_f32(r, vreinterpretq_f32_u32(vdupq_n_u32(static_cast<uint32_t>(127 - scale) << 23)));
    return vec(vreinterpretq_u32_f32(r));
#endif
}
#else
inline SpuReg cuflt(const SpuReg& a, int scale) { return cuflt_words(a, scale); }
inline SpuReg csflt(const SpuReg& a, int scale) { return csflt_words(a, scale); }
inline SpuReg cflts(const SpuReg& a, int scale) { return cflts_words(a, scale); }
#endif
inline SpuReg cfltu(const SpuReg& a, int scale) {
    return words(a, [scale](uint32_t w) -> uint32_t {
        const Single x = unpack(w);
        if (x.zero || x.negative) return 0;
        const uint64_t magnitude = whole(x, scale);
        return magnitude > 0xffffffffu ? 0xffffffffu : static_cast<uint32_t>(magnitude);
    });
}

// ---- the estimates, and the interpolation that uses them ----
// fi: b is a sign, an exponent, a base 1.BBBBBBBBBBBBB and a step 0.000SSSSSSSSSS; Y is a's low 19 bits as a
// fraction. The result is (base - step * Y) * 2^(exponent - 127), exactly, then cut to a single.
inline uint32_t interpolate32(uint32_t a, uint32_t b) {
    const uint64_t base = 0x2000u | ((b >> 10) & 0x1fffu), step = b & 0x3ffu, y = a & 0x7ffffu;
    return pack((b >> 31) != 0, (base << 19) - step * y, static_cast<int>((b >> 23) & 0xffu) - 127 - 32);
}
inline SpuReg fi_words(const SpuReg& a, const SpuReg& b) { return words(a, b, [](uint32_t p, uint32_t q) { return interpolate32(p, q); }); }
#if QILIN_SPU_HOST_VECTOR
// The same four at once. The base in 2^-32 units is 2^32 to 2^33 and the fall at most 2^29.01, so the result's top bit is
// the base's or the one below it: base - step * Y, cut to 24 bits, from the 32-bit fraction `f` below the base's top bit,
// (base's low bits << 19) - step * Y modulo 2^32. Where that has no borrow the result is 1.f, its fraction f's top 23 bits;
// where it has, 2^32 less the borrow's f gives the fraction one place further down, and the exponent is one less. An
// exponent that leaves the range (0, or 1 with a borrow) gives 0; none can pass 255.
QILIN_SPU_INLINE SpuReg fi(const SpuReg& a, const SpuReg& b) {
#if QILIN_SPU_SSE2
    const __m128i low = _mm_slli_epi32(_mm_and_si128(b.v, _mm_set1_epi32(0x007ffc00)), 9);
    // step * Y, 10 bits by 19: Y's low 16 bits and its high 3 apart, each product within a word.
    const __m128i step = _mm_and_si128(b.v, _mm_set1_epi32(0x3ff)), y = _mm_and_si128(a.v, _mm_set1_epi32(0x7ffff));
    const __m128i low_product = _mm_or_si128(_mm_mullo_epi16(step, y), _mm_slli_epi32(_mm_mulhi_epu16(step, y), 16));
    const __m128i fall = _mm_add_epi32(low_product, _mm_slli_epi32(_mm_mullo_epi16(step, _mm_srli_epi32(y, 16)), 16));
    // (Both below 2^32, the base's part a multiple of 2^19 below it: compared without their signs.)
    const __m128i flip = _mm_set1_epi32(INT32_MIN), f = _mm_sub_epi32(low, fall);
    const __m128i borrow = _mm_cmpgt_epi32(_mm_xor_si128(fall, flip), _mm_xor_si128(low, flip));
    const __m128i exponent = _mm_add_epi32(_mm_and_si128(_mm_srli_epi32(b.v, 23), _mm_set1_epi32(0xff)), borrow);
    const __m128i fraction = _mm_or_si128(_mm_andnot_si128(borrow, _mm_srli_epi32(f, 9)), _mm_and_si128(borrow, _mm_and_si128(_mm_srli_epi32(f, 8), _mm_set1_epi32(0x7fffff))));
    const __m128i number = _mm_or_si128(_mm_or_si128(_mm_and_si128(b.v, flip), _mm_slli_epi32(exponent, 23)), fraction);
    return vec(_mm_and_si128(number, _mm_cmpgt_epi32(exponent, _mm_setzero_si128())));
#else
    const uint32x4_t low = vshlq_n_u32(vandq_u32(b.v, vdupq_n_u32(0x007ffc00u)), 9);
    const uint32x4_t fall = vmulq_u32(vandq_u32(b.v, vdupq_n_u32(0x3ffu)), vandq_u32(a.v, vdupq_n_u32(0x7ffffu)));
    const uint32x4_t f = vsubq_u32(low, fall), borrow = vcgtq_u32(fall, low);
    const uint32x4_t exponent = vaddq_u32(vandq_u32(vshrq_n_u32(b.v, 23), vdupq_n_u32(0xffu)), borrow);
    const uint32x4_t fraction = vbslq_u32(borrow, vandq_u32(vshrq_n_u32(f, 8), vdupq_n_u32(0x7fffffu)), vshrq_n_u32(f, 9));
    const uint32x4_t number = vorrq_u32(vorrq_u32(vandq_u32(b.v, vdupq_n_u32(0x80000000u)), vshlq_n_u32(exponent, 23)), fraction);
    return vec(vandq_u32(number, vcgtq_s32(vreinterpretq_s32_u32(exponent), vdupq_n_s32(0))));
#endif
}
#else
inline SpuReg fi(const SpuReg& a, const SpuReg& b) { return fi_words(a, b); }
#endif

// The base and step (as the low 23 bits of a result) for each of 32 pieces of [1, 2), as the top of the file says, written
// out: worked out at run time, each lookup went through the test of a table made at first use, for each of the four words
// apart. (The differential test, run.cpp, works them out from their functions and holds these to them.) The root's by the exponent's lowest bit and the fraction's top five, as they lie in the word: an
// even exponent's (an odd power of two: sqrt(2)/sqrt(m)), then an odd one's (2/sqrt(m)).
inline constexpr std::array<uint32_t, 32> kReciprocalTable{
    0x7ffbe1, 0x7f87a7, 0x70ef71, 0x708b40, 0x638b13, 0x633aea, 0x5792c4, 0x574aa0,
    0x4cca7f, 0x4c8e61, 0x430a45, 0x42d62a, 0x3a2e12, 0x39fdfb, 0x3215e5, 0x31edd1,
    0x2aa9be, 0x2a85ac, 0x23d59b, 0x23b58b, 0x1d897c, 0x1d6d6e, 0x17b561, 0x179954,
    0x124949, 0x12313d, 0x0d3d32, 0x0d2928, 0x08891e, 0x087515, 0x04210c, 0x041104,
};
inline constexpr std::array<uint32_t, 64> kReciprocalRootTable{
    0x350562, 0x34e552, 0x2f9d43, 0x2f8136, 0x2aa929, 0x2a911d, 0x261d12, 0x260908,
    0x21e8fe, 0x21d4f5, 0x1e00ed, 0x1df0e4, 0x1a60dd, 0x1a50d6, 0x16fccf, 0x16ecc8,
    0x13ccc2, 0x13c0bc, 0x10d0b7, 0x10c4b1, 0x0e00ac, 0x0df8a7, 0x0b58a3, 0x0b509f,
    0x08d49a, 0x08cc96, 0x067492, 0x066c8f, 0x04348b, 0x042c88, 0x020c85, 0x020482,
    0x7ffdf4, 0x7fd1de, 0x7859c9, 0x7835b6, 0x7159a4, 0x713994, 0x6aed84, 0x6acd75,
    0x64f968, 0x64dd5b, 0x5f754f, 0x5f5d43, 0x5a5138, 0x5a3d2e, 0x558524, 0x55711b,
    0x510512, 0x50f50a, 0x4ccd02, 0x4cbcfb, 0x48d0f4, 0x48c4ed, 0x4510e6, 0x4504e0,
    0x4184da, 0x4178d5, 0x3e28cf, 0x3e1cca, 0x3af4c5, 0x3aecc0, 0x37e8bc, 0x37e0b7,
};
inline uint32_t reciprocal_estimate32(uint32_t w) {
    const uint32_t sign = w & 0x80000000u, exponent = (w >> 23) & 0xffu;
    if (exponent == 0) return sign | 0x7fffffffu;  // 1/0: the largest there is
    if (exponent >= 253) return 0;                 // too small to hold
    return sign | ((253 - exponent) << 23) | kReciprocalTable[(w >> 18) & 31u];
}
inline uint32_t reciprocal_root_estimate32(uint32_t w) {
    const uint32_t exponent = (w >> 23) & 0xffu;
    if (exponent == 0) return 0x7fffffffu;
    // x = m * 2^e. With e even, 1/sqrt(x) = (2/sqrt(m)) * 2^(-e/2 - 1); with e odd, (sqrt(2)/sqrt(m)) * 2^(-(e-1)/2 - 1).
    const int e = static_cast<int>(exponent) - 127;
    const int half = ((e & 1) ? e - 1 : e) / 2;
    return (static_cast<uint32_t>(126 - half) << 23) | kReciprocalRootTable[(w >> 18) & 63u];
}
#if QILIN_SPU_SSE2
// The table's entry for each word's fraction (and exponent's lowest bit) top bits.
template <size_t n>
QILIN_SPU_INLINE __m128i estimates(const std::array<uint32_t, n>& table, __m128i w) {
    const __m128i index = _mm_and_si128(_mm_srli_epi32(w, 18), _mm_set1_epi32(static_cast<int>(n - 1)));
    const uint64_t low = static_cast<uint64_t>(_mm_cvtsi128_si64(index)), high = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_unpackhi_epi64(index, index)));
    const auto entry = [&](uint64_t i) { return _mm_cvtsi32_si128(static_cast<int>(table[static_cast<uint32_t>(i)])); };
    return _mm_unpacklo_epi64(_mm_unpacklo_epi32(entry(low), entry(low >> 32)), _mm_unpacklo_epi32(entry(high), entry(high >> 32)));
}
QILIN_SPU_INLINE SpuReg frest(const SpuReg& a) {
    const __m128i e = _mm_and_si128(_mm_srli_epi32(a.v, 23), _mm_set1_epi32(0xff)), sign = _mm_and_si128(a.v, _mm_set1_epi32(INT32_MIN));
    const __m128i normal = _mm_or_si128(_mm_or_si128(sign, _mm_slli_epi32(_mm_sub_epi32(_mm_set1_epi32(253), e), 23)), estimates(kReciprocalTable, a.v));
    const __m128i zero = _mm_cmpeq_epi32(e, _mm_setzero_si128()), small = _mm_cmpgt_epi32(e, _mm_set1_epi32(252));
    return vec(_mm_or_si128(_mm_andnot_si128(_mm_or_si128(zero, small), normal), _mm_and_si128(zero, _mm_or_si128(sign, _mm_set1_epi32(INT32_MAX)))));
}
QILIN_SPU_INLINE SpuReg frsqest(const SpuReg& a) {
    const __m128i e = _mm_and_si128(_mm_srli_epi32(a.v, 23), _mm_set1_epi32(0xff)), half = _mm_srai_epi32(_mm_sub_epi32(e, _mm_set1_epi32(127)), 1);
    const __m128i normal = _mm_or_si128(_mm_slli_epi32(_mm_sub_epi32(_mm_set1_epi32(126), half), 23), estimates(kReciprocalRootTable, a.v));
    const __m128i zero = _mm_cmpeq_epi32(e, _mm_setzero_si128());
    return vec(_mm_or_si128(_mm_andnot_si128(zero, normal), _mm_and_si128(zero, _mm_set1_epi32(INT32_MAX))));
}
#else
QILIN_SPU_INLINE SpuReg frest(const SpuReg& a) {
    return {{reciprocal_estimate32(a.w[0]), reciprocal_estimate32(a.w[1]), reciprocal_estimate32(a.w[2]), reciprocal_estimate32(a.w[3])}};
}
QILIN_SPU_INLINE SpuReg frsqest(const SpuReg& a) {
    return {{reciprocal_root_estimate32(a.w[0]), reciprocal_root_estimate32(a.w[1]), reciprocal_root_estimate32(a.w[2]), reciprocal_root_estimate32(a.w[3])}};
}
#endif

// ---- double precision: two to a register ----
inline constexpr uint64_t kDefaultNan64 = 0x7ff8000000000000ull;
inline uint64_t pair(const SpuReg& v, unsigned i) { return (uint64_t{v.w[2 * i]} << 32) | v.w[2 * i + 1]; }
inline bool nan64(uint64_t d) { return (d & 0x7fffffffffffffffull) > 0x7ff0000000000000ull; }
// An operand: a denormal is zero, with its sign.
inline double operand64(uint64_t d) {
    if ((d & 0x7ff0000000000000ull) == 0) d &= 0x8000000000000000ull;
    return std::bit_cast<double>(d);
}
template <typename F>
inline SpuReg doubles(const SpuReg& a, const SpuReg& b, F f) {
    const NearestMode nearest;
    SpuReg r;
    for (unsigned i = 0; i < 2; ++i) {
        const uint64_t x = pair(a, i), y = pair(b, i);
        uint64_t bits = kDefaultNan64;
        if (!nan64(x) && !nan64(y)) {
            const double value = pinned(f(pinned(operand64(x)), pinned(operand64(y))));
            if (value == value) bits = std::bit_cast<uint64_t>(value);
        }
        r.w[2 * i] = static_cast<uint32_t>(bits >> 32);
        r.w[2 * i + 1] = static_cast<uint32_t>(bits);
    }
    return r;
}
inline SpuReg dfa(const SpuReg& a, const SpuReg& b) { return doubles(a, b, [](double x, double y) { return x + y; }); }
inline SpuReg dfs(const SpuReg& a, const SpuReg& b) { return doubles(a, b, [](double x, double y) { return x - y; }); }
inline SpuReg dfm(const SpuReg& a, const SpuReg& b) { return doubles(a, b, [](double x, double y) { return x * y; }); }
// fesd: the single in the left word of each pair, as a double. frds: each double as a single in the left word, zeros in the right.
inline SpuReg fesd(const SpuReg& a) {
    const NearestMode nearest;
    SpuReg r;
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t w = a.w[2 * i];
        uint64_t bits;
        if ((w & 0x7fffffffu) > 0x7f800000u) {
            bits = kDefaultNan64;
        } else {
            if ((w & 0x7f800000u) == 0) w &= 0x80000000u;
            bits = std::bit_cast<uint64_t>(static_cast<double>(std::bit_cast<float>(w)));
        }
        r.w[2 * i] = static_cast<uint32_t>(bits >> 32);
        r.w[2 * i + 1] = static_cast<uint32_t>(bits);
    }
    return r;
}
inline SpuReg frds(const SpuReg& a) {
    const NearestMode nearest;
    SpuReg r;
    for (unsigned i = 0; i < 2; ++i) {
        const uint64_t d = pair(a, i);
        r.w[2 * i] = nan64(d) ? 0x7fc00000u : pinned(std::bit_cast<uint32_t>(static_cast<float>(pinned(operand64(d)))));
        r.w[2 * i + 1] = 0;
    }
    return r;
}

// ---- a block's double-precision instructions together (recomp/src/spu_lift.cpp, DoubleGroup) ----
// Each of the instructions above sets the float unit to round to nearest for itself and puts it back, its operands and its
// result pinned a word at a time: dozens of cycles around one sum (the sound core's reverb has forty of them in the loop
// that steps its twiddle factors). The lifter puts a block's into functions of their own, never inlined: the float unit set
// once (DoubleMode), the inputs read after that and the outputs written before it is put back (pinned_in, pinned_out:
// volatile, so that no compiler moves the arithmetic between them out from under the mode), and the sums and products
// between them the host's own. The results are the ones above, bit for bit: a denormal operand is a zero of its sign (by
// the float unit on x86-64, by hand on ARM64, whose flush would take the results too), a denormal result is kept, and a
// NaN is the default one: the host's NaNs, whichever they are, go through as NaNs and are made the default at the outputs.
#if QILIN_SPU_HOST_SINGLE
struct DoubleMode {
#if QILIN_SPU_SSE2 || defined(QILIN_SPU_NEON_TEST)
    static constexpr FloatControl kWanted = QILIN_SPU_SSE2 ? 0x0040u : 0u;  // (operands' denormals zero, results' kept)
#else
    static constexpr FloatControl kWanted = 0;
#endif
    FloatControl saved;
    DoubleMode() : saved(float_control()) { set_float_control((saved & ~kSingleMask) | kWanted); }
    ~DoubleMode() { set_float_control(saved); }
    DoubleMode(const DoubleMode&) = delete;
    DoubleMode& operator=(const DoubleMode&) = delete;
};
#else
struct DoubleMode {
    DoubleMode() {}
    DoubleMode(const DoubleMode&) = delete;
    DoubleMode& operator=(const DoubleMode&) = delete;
};
#endif
QILIN_SPU_INLINE SpuReg pinned_in(const SpuReg& from) {
    SpuReg r;
#if QILIN_SPU_HOST_VECTOR && (defined(__GNUC__) || defined(__clang__))
    r.v = *const_cast<const volatile decltype(r.v)*>(&from.v);
#else
    for (unsigned i = 0; i < 4; ++i) r.w[i] = *const_cast<const volatile uint32_t*>(&from.w[i]);
#endif
    return r;
}
QILIN_SPU_INLINE void pinned_out(SpuReg& to, const SpuReg& value) {
#if QILIN_SPU_HOST_VECTOR && (defined(__GNUC__) || defined(__clang__))
    *const_cast<volatile decltype(to.v)*>(&to.v) = value.v;
#else
    for (unsigned i = 0; i < 4; ++i) *const_cast<volatile uint32_t*>(&to.w[i]) = value.w[i];
#endif
}
#if QILIN_SPU_SSE2
// (A register's two doubles are its words' pairs, the first the higher: the host has them the other way round.)
QILIN_SPU_INLINE __m128d to_doubles(const SpuReg& x) { return _mm_castsi128_pd(_mm_shuffle_epi32(x.v, _MM_SHUFFLE(2, 3, 0, 1))); }
QILIN_SPU_INLINE __m128d doubles_add(__m128d x, __m128d y) { return _mm_add_pd(x, y); }
QILIN_SPU_INLINE __m128d doubles_subtract(__m128d x, __m128d y) { return _mm_sub_pd(x, y); }
QILIN_SPU_INLINE __m128d doubles_multiply(__m128d x, __m128d y) { return _mm_mul_pd(x, y); }
QILIN_SPU_INLINE __m128d singles_to_doubles(const SpuReg& x) { return _mm_cvtps_pd(_mm_castsi128_ps(_mm_shuffle_epi32(x.v, _MM_SHUFFLE(2, 0, 2, 0)))); }
QILIN_SPU_INLINE __m128 doubles_to_singles(__m128d x) { return _mm_cvtpd_ps(x); }
QILIN_SPU_INLINE SpuReg doubles_result(__m128d r) {
    const __m128d nan = _mm_cmpunord_pd(r, r), kept = _mm_or_pd(_mm_andnot_pd(nan, r), _mm_and_pd(nan, _mm_castsi128_pd(_mm_set1_epi64x(int64_t{0x7ff8} << 48))));
    return vec(_mm_shuffle_epi32(_mm_castpd_si128(kept), _MM_SHUFFLE(2, 3, 0, 1)));
}
QILIN_SPU_INLINE SpuReg singles_result(__m128 r) {
    const __m128 nan = _mm_cmpunord_ps(r, r), kept = _mm_or_ps(_mm_andnot_ps(nan, r), _mm_and_ps(nan, _mm_castsi128_ps(_mm_set1_epi32(0x7fc00000))));
    return vec(_mm_castps_si128(_mm_unpacklo_ps(kept, _mm_setzero_ps())));
}
#elif QILIN_SPU_NEON && QILIN_SPU_HOST_SINGLE
QILIN_SPU_INLINE float64x2_t flushed(float64x2_t x) {
    const uint64x2_t bits = vreinterpretq_u64_f64(x);
    return vreinterpretq_f64_u64(vandq_u64(bits, vorrq_u64(vtstq_u64(bits, vdupq_n_u64(uint64_t{0x7ff} << 52)), vdupq_n_u64(uint64_t{1} << 63))));
}
QILIN_SPU_INLINE float64x2_t to_doubles(const SpuReg& x) { return vreinterpretq_f64_u32(vrev64q_u32(x.v)); }
QILIN_SPU_INLINE float64x2_t doubles_add(float64x2_t x, float64x2_t y) { return vaddq_f64(flushed(x), flushed(y)); }
QILIN_SPU_INLINE float64x2_t doubles_subtract(float64x2_t x, float64x2_t y) { return vsubq_f64(flushed(x), flushed(y)); }
QILIN_SPU_INLINE float64x2_t doubles_multiply(float64x2_t x, float64x2_t y) { return vmulq_f64(flushed(x), flushed(y)); }
QILIN_SPU_INLINE float64x2_t singles_to_doubles(const SpuReg& x) {
    const uint32x4_t bits = vandq_u32(x.v, vorrq_u32(vtstq_u32(x.v, vdupq_n_u32(0x7f800000u)), vdupq_n_u32(0x80000000u)));
    return vcvt_f64_f32(vget_low_f32(vreinterpretq_f32_u32(vuzp1q_u32(bits, bits))));
}
QILIN_SPU_INLINE float32x4_t doubles_to_singles(float64x2_t x) { return vcombine_f32(vcvt_f32_f64(flushed(x)), vdup_n_f32(0.0f)); }
QILIN_SPU_INLINE SpuReg doubles_result(float64x2_t r) {
    const uint64x2_t bits = vbslq_u64(vceqq_f64(r, r), vreinterpretq_u64_f64(r), vdupq_n_u64(kDefaultNan64));
    return vec(vrev64q_u32(vreinterpretq_u32_u64(bits)));
}
QILIN_SPU_INLINE SpuReg singles_result(float32x4_t r) {
    const uint32x4_t bits = vbslq_u32(vceqq_f32(r, r), vreinterpretq_u32_f32(r), vdupq_n_u32(0x7fc00000u));
    return vec(vzip1q_u32(bits, vdupq_n_u32(0)));
}
#else
struct TwoDoubles {
    double of[2];
};
struct TwoSingles {
    float of[2];
};
inline double flushed(double x) { return operand64(std::bit_cast<uint64_t>(x)); }
inline TwoDoubles to_doubles(const SpuReg& x) { return {{std::bit_cast<double>(pair(x, 0)), std::bit_cast<double>(pair(x, 1))}}; }
inline TwoDoubles doubles_add(TwoDoubles x, TwoDoubles y) { return {{flushed(x.of[0]) + flushed(y.of[0]), flushed(x.of[1]) + flushed(y.of[1])}}; }
inline TwoDoubles doubles_subtract(TwoDoubles x, TwoDoubles y) { return {{flushed(x.of[0]) - flushed(y.of[0]), flushed(x.of[1]) - flushed(y.of[1])}}; }
inline TwoDoubles doubles_multiply(TwoDoubles x, TwoDoubles y) { return {{flushed(x.of[0]) * flushed(y.of[0]), flushed(x.of[1]) * flushed(y.of[1])}}; }
inline TwoDoubles singles_to_doubles(const SpuReg& x) {
    const auto one = [](uint32_t w) { return static_cast<double>(std::bit_cast<float>((w & 0x7f800000u) ? w : w & 0x80000000u)); };
    return {{one(x.w[0]), one(x.w[2])}};
}
inline TwoSingles doubles_to_singles(TwoDoubles x) { return {{static_cast<float>(flushed(x.of[0])), static_cast<float>(flushed(x.of[1]))}}; }
inline SpuReg doubles_result(TwoDoubles r) {
    const auto bits = [](double x) { return x == x ? std::bit_cast<uint64_t>(x) : kDefaultNan64; };
    const uint64_t first = bits(r.of[0]), second = bits(r.of[1]);
    return {{static_cast<uint32_t>(first >> 32), static_cast<uint32_t>(first), static_cast<uint32_t>(second >> 32), static_cast<uint32_t>(second)}};
}
inline SpuReg singles_result(TwoSingles r) {
    const auto bits = [](float x) { return x == x ? std::bit_cast<uint32_t>(x) : 0x7fc00000u; };
    return {{bits(r.of[0]), 0, bits(r.of[1]), 0}};
}
#endif

}  // namespace qilin::rt::spu
