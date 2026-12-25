// VMX (AltiVec) for lifted PPU code: the part of it the game uses.
//
// A vector register is four words, element 0 first (the guest's order),
// each held as a host integer. Bytes are numbered as the guest numbers them:
// byte 0 is the top byte of word 0. Everything but the relaxed mode's
// floating point (below) is plain portable C++ on fixed-size arrays, which
// compilers vectorise.
//
// Floating point is single precision, element by element, bit-exact:
//   - a NaN operand gives the first NaN operand (vA, then vB, then vC), made
//     quiet; an invalid operation gives the default NaN;
//   - vmaddfp and vnmsubfp are fused: the product is not rounded (it is
//     taken exactly in a double, and one sum rounded once, as fp.hpp does);
//   - **the "non-Java" mode is assumed on** (VSCR's NJ bit set, as public
//     descriptions say an LV2 thread starts): a denormal operand is taken as
//     zero and a denormal result becomes zero, each with its sign. The game
//     never touches the VSCR, so it runs in whatever mode its threads start
//     in. *To be confirmed against RPCS3*; `kNonJava` below is the switch.
// The VSCR's saturation bit is not kept, and the instructions that read or
// write the VSCR are not in the lifter's slice.
//
// **vrefp and vrsqrtefp are estimates**: the architecture asks only that
// they be within one part in 4,096 of 1/x and 1/sqrt(x), and what a PPU
// gives exactly comes from tables of its own, which are not known here.
// The stated choice: **the correctly rounded value**, which is within the
// architecture's bound and is one definite thing a reference can check.
// It can differ from a console's result in the low bits. *If the PPU's
// tables can be had, they replace this.*
//
// **The two modes** (fp.hpp, QILIN_FP_EXACT): all of the above is the exact
// mode (vmx::exact), which the differential test runs. The relaxed mode
// (vmx::relaxed, the game's build) is the host's single precision: no NaN
// rules, no denormal flush of its own (the host's flush-to-zero mode, set
// once per thread by fp::enter_thread_mode, does that), vmaddfp and
// vnmsubfp as the host's fused single multiply-add where it has one (ARM64,
// x86 built for FMA) and else the double sum of the exact product rounded to
// single (within one unit), vrefp and vrsqrtefp as the host's division and
// square root, vmaxfp and vminfp as a compare and a choice. It is SSE on
// x86-64 and NEON on ARM64, with a portable twin (vmx::portable, the plain
// C++ elsewhere and with QILIN_VMX_PORTABLE) that gives the same results.
// The integer, logical and permute instructions, and the conversions, are
// the same in both modes.
//
// Included by cpu.hpp. Runtime code: no std::format here.
#pragma once

#if !defined(QILIN_VMX_PORTABLE) && (defined(__x86_64__) || defined(_M_X64))
#include <emmintrin.h>
#if defined(__SSSE3__) || defined(__AVX__) || (defined(_MSC_VER) && !defined(__clang__))
#include <tmmintrin.h>
#define QILIN_VMX_SHUFFLE 1  // (byte shuffles: the project's x86-64 baseline, cmake/toolchain.cmake)
#endif
#if defined(__FMA__) || defined(__AVX2__)
// (Clang has the multiply-add as a builtin, without the header, which is slow to read and read by every lifted file.)
#if defined(__clang__) && defined(__has_builtin)
#if __has_builtin(__builtin_elementwise_fma)
#define QILIN_VMX_FMA(a, b, c) __builtin_elementwise_fma(a, b, c)
#define QILIN_VMX_FMS(a, b, c) __builtin_elementwise_fma(a, b, -(c))  // (as its immintrin.h has _mm_fmsub_ps)
#endif
#endif
#ifndef QILIN_VMX_FMA
#include <immintrin.h>
#define QILIN_VMX_FMA(a, b, c) _mm_fmadd_ps(a, b, c)
#define QILIN_VMX_FMS(a, b, c) _mm_fmsub_ps(a, b, c)
#endif
#endif
#define QILIN_VMX_SSE 1
#elif !defined(QILIN_VMX_PORTABLE) && (defined(__aarch64__) || defined(_M_ARM64))
#include <arm_neon.h>
#define QILIN_VMX_NEON 1
#endif

namespace qilin::rt::vmx {

inline constexpr bool kNonJava = true;

// ---- bytes ----
QILIN_INLINE unsigned byte(const Vec& v, unsigned i) { return (v.w[i >> 2] >> (24 - 8 * (i & 3))) & 0xffu; }
QILIN_INLINE void set_byte(Vec& v, unsigned i, unsigned b) {
    const unsigned shift = 24 - 8 * (i & 3);
    v.w[i >> 2] = (v.w[i >> 2] & ~(0xffu << shift)) | ((b & 0xffu) << shift);
}

// ---- memory: lvx and stvx ignore the low four bits of the address ----
// (A whole vector at once where the host can shuffle bytes: the four words, each swapped.)
#if QILIN_VMX_SHUFFLE
QILIN_INLINE __m128i swapped_words(__m128i x) { return _mm_shuffle_epi8(x, _mm_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3)); }
QILIN_INLINE __m128i si(const Vec& v) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(v.w)); }
QILIN_INLINE Vec vec_of(__m128i x) {
    Vec r;
    _mm_storeu_si128(reinterpret_cast<__m128i*>(r.w), x);
    return r;
}
QILIN_INLINE Vec lvx(const uint8_t* m, uint32_t ea) { return vec_of(swapped_words(_mm_loadu_si128(reinterpret_cast<const __m128i*>(m + (ea & ~15u))))); }
QILIN_INLINE void stvx(uint8_t* m, uint32_t ea, const Vec& v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(m + (ea & ~15u)), swapped_words(si(v))); }
#elif QILIN_VMX_NEON
QILIN_INLINE uint8x16_t bytes_of(const Vec& v) { return vreinterpretq_u8_u32(vld1q_u32(v.w)); }
QILIN_INLINE Vec vec_of(uint8x16_t x) {
    Vec r;
    vst1q_u32(r.w, vreinterpretq_u32_u8(x));
    return r;
}
QILIN_INLINE Vec lvx(const uint8_t* m, uint32_t ea) { return vec_of(vrev32q_u8(vld1q_u8(m + (ea & ~15u)))); }
QILIN_INLINE void stvx(uint8_t* m, uint32_t ea, const Vec& v) { vst1q_u8(m + (ea & ~15u), vrev32q_u8(bytes_of(v))); }
#else
QILIN_INLINE Vec lvx(const uint8_t* m, uint32_t ea) {
    ea &= ~15u;
    return {{static_cast<uint32_t>(read32(m, ea)), static_cast<uint32_t>(read32(m, ea + 4)), static_cast<uint32_t>(read32(m, ea + 8)),
             static_cast<uint32_t>(read32(m, ea + 12))}};
}
QILIN_INLINE void stvx(uint8_t* m, uint32_t ea, const Vec& v) {
    ea &= ~15u;
    for (unsigned i = 0; i < 4; ++i) write32(m, ea + 4 * i, v.w[i]);
}
#endif
// The permute controls for unaligned access: sixteen consecutive byte numbers, from the address's low four bits (at
// most 31 each, so four are added in one word without a carry between them).
QILIN_INLINE Vec consecutive(uint32_t first) {
    const uint32_t w = 0x00010203u + 0x01010101u * first;
    return {{w, w + 0x04040404u, w + 0x08080808u, w + 0x0C0C0C0Cu}};
}
QILIN_INLINE Vec lvsl(uint32_t ea) { return consecutive(ea & 15); }
QILIN_INLINE Vec lvsr(uint32_t ea) { return consecutive(16 - (ea & 15)); }

// ---- logical, select, permute, shift, merge, splat ----
QILIN_INLINE Vec vand(const Vec& a, const Vec& b) { return {{a.w[0] & b.w[0], a.w[1] & b.w[1], a.w[2] & b.w[2], a.w[3] & b.w[3]}}; }
QILIN_INLINE Vec vandc(const Vec& a, const Vec& b) { return {{a.w[0] & ~b.w[0], a.w[1] & ~b.w[1], a.w[2] & ~b.w[2], a.w[3] & ~b.w[3]}}; }
QILIN_INLINE Vec vor(const Vec& a, const Vec& b) { return {{a.w[0] | b.w[0], a.w[1] | b.w[1], a.w[2] | b.w[2], a.w[3] | b.w[3]}}; }
QILIN_INLINE Vec vxor(const Vec& a, const Vec& b) { return {{a.w[0] ^ b.w[0], a.w[1] ^ b.w[1], a.w[2] ^ b.w[2], a.w[3] ^ b.w[3]}}; }
QILIN_INLINE Vec vnor(const Vec& a, const Vec& b) { return {{~(a.w[0] | b.w[0]), ~(a.w[1] | b.w[1]), ~(a.w[2] | b.w[2]), ~(a.w[3] | b.w[3])}}; }
// Each bit from b where c has a 1, else from a.
QILIN_INLINE Vec vsel(const Vec& a, const Vec& b, const Vec& c) {
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = (a.w[i] & ~c.w[i]) | (b.w[i] & c.w[i]);
    return r;
}
// Each byte chosen from the 32 of a and b by the low five bits of c's byte.
inline Vec vperm_bytes(const Vec& a, const Vec& b, const Vec& c) {
    uint8_t from[32] = {};
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t x = std::byteswap(a.w[i]), y = std::byteswap(b.w[i]);
        std::memcpy(from + 4 * i, &x, 4);
        std::memcpy(from + 16 + 4 * i, &y, 4);
    }
    Vec r;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t control = c.w[i];
        r.w[i] = uint32_t{from[(control >> 24) & 31]} << 24 | uint32_t{from[(control >> 16) & 31]} << 16 | uint32_t{from[(control >> 8) & 31]} << 8 |
                 from[control & 31];
    }
    return r;
}
// (The guest's byte n is the host's n ^ 3 of a vector, words being host integers; so is each control's place.)
#if QILIN_VMX_SHUFFLE
QILIN_INLINE Vec vperm(const Vec& a, const Vec& b, const Vec& c) {
    const __m128i pick = _mm_xor_si128(_mm_and_si128(si(c), _mm_set1_epi8(31)), _mm_set1_epi8(3));  // 0 to 15 from a, 16 to 31 from b
    // With 0x70 added, a byte number of 16 or more has its top bit set, for which the shuffle gives zero.
    const __m128i from_a = _mm_shuffle_epi8(si(a), _mm_add_epi8(pick, _mm_set1_epi8(0x70)));
    const __m128i from_b = _mm_shuffle_epi8(si(b), _mm_add_epi8(_mm_xor_si128(pick, _mm_set1_epi8(16)), _mm_set1_epi8(0x70)));
    return vec_of(_mm_or_si128(from_a, from_b));
}
#elif QILIN_VMX_NEON
QILIN_INLINE Vec vperm(const Vec& a, const Vec& b, const Vec& c) {
    const uint8x16x2_t from = {{bytes_of(a), bytes_of(b)}};
    return vec_of(vqtbl2q_u8(from, veorq_u8(vandq_u8(bytes_of(c), vdupq_n_u8(31)), vdupq_n_u8(3))));
}
#else
QILIN_INLINE Vec vperm(const Vec& a, const Vec& b, const Vec& c) { return vperm_bytes(a, b, c); }
#endif
// Sixteen bytes of a and b end to end, from byte `shift` (0 to 15): whole words, and the bytes between two.
QILIN_INLINE Vec vsldoi(const Vec& a, const Vec& b, unsigned shift) {
    const uint32_t w[8] = {a.w[0], a.w[1], a.w[2], a.w[3], b.w[0], b.w[1], b.w[2], b.w[3]};
    const unsigned word = shift >> 2, bits = 8 * (shift & 3);
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = bits ? (w[word + i] << bits) | (w[word + i + 1] >> (32 - bits)) : w[word + i];
    return r;
}
QILIN_INLINE Vec vmrghw(const Vec& a, const Vec& b) { return {{a.w[0], b.w[0], a.w[1], b.w[1]}}; }
QILIN_INLINE Vec vmrglw(const Vec& a, const Vec& b) { return {{a.w[2], b.w[2], a.w[3], b.w[3]}}; }
QILIN_INLINE Vec vspltw(const Vec& b, unsigned element) { return {{b.w[element], b.w[element], b.w[element], b.w[element]}}; }
QILIN_INLINE Vec vspltisw(int32_t value) {
    const uint32_t w = static_cast<uint32_t>(value);
    return {{w, w, w, w}};
}

// ---- integer ----
QILIN_INLINE Vec vadduwm(const Vec& a, const Vec& b) { return {{a.w[0] + b.w[0], a.w[1] + b.w[1], a.w[2] + b.w[2], a.w[3] + b.w[3]}}; }
QILIN_INLINE Vec vcmpequw(const Vec& a, const Vec& b) {
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = a.w[i] == b.w[i] ? 0xffffffffu : 0u;
    return r;
}
// CR6 after a recording compare: bit 0 if every element is true, bit 2 if none is.
QILIN_INLINE uint32_t cr6(const Vec& mask) {
    const uint32_t all = mask.w[0] & mask.w[1] & mask.w[2] & mask.w[3], any = mask.w[0] | mask.w[1] | mask.w[2] | mask.w[3];
    return (all == 0xffffffffu ? 8u : 0u) | (any == 0 ? 2u : 0u);
}

// ---- single-precision elements ----
inline constexpr uint32_t kQuiet32 = 0x00400000u, kDefaultNan32 = 0x7fc00000u;
QILIN_INLINE bool nan32(uint32_t w) { return (w & 0x7fffffffu) > 0x7f800000u; }
QILIN_INLINE bool denormal32(uint32_t w) { return (w & 0x7f800000u) == 0 && (w & 0x007fffffu) != 0; }
// An operand: a denormal is zero in non-Java mode.
QILIN_INLINE uint32_t operand(uint32_t w) { return kNonJava && denormal32(w) ? w & 0x80000000u : w; }
QILIN_INLINE double value(uint32_t w) { return static_cast<double>(std::bit_cast<float>(w)); }
// A result that is a single held in a double (not a NaN), to its bits; a denormal becomes zero in non-Java mode.
QILIN_INLINE uint32_t result(double r) {
    const uint32_t w = std::bit_cast<uint32_t>(static_cast<float>(r));
    return kNonJava && denormal32(w) ? w & 0x80000000u : w;
}

// a + b, or a - b with `subtract`.
QILIN_INLINE uint32_t add32(uint32_t a, uint32_t b, bool subtract) {
    if (nan32(a)) return a | kQuiet32;
    if (nan32(b)) return b | kQuiet32;
    const float x = std::bit_cast<float>(operand(a)), y = std::bit_cast<float>(operand(b));
    const float r = subtract ? x - y : x + y;
    return r == r ? result(r) : kDefaultNan32;  // infinity less infinity
}
// a * c + b, or a * c - b, fused; the negative of it with `negate`.
// The general case: NaNs and infinities among the operands, and sums whose rounding needs the two-sum.
QILIN_FP_SLOW uint32_t fused32_slow(uint32_t a, uint32_t c, uint32_t b, bool subtract, bool negate) {
    if (nan32(a)) return a | kQuiet32;
    if (nan32(b)) return b | kQuiet32;
    if (nan32(c)) return c | kQuiet32;
    const double product = value(operand(a)) * value(operand(c));  // exact: 24 bits by 24
    if (product != product) return kDefaultNan32;                  // infinity times zero
    const double addend = value(operand(b));
    const double r = fp::add_to_single(product, subtract ? -addend : addend);
    if (r != r) return kDefaultNan32;
    return result(negate ? -r : r);
}
// The usual case first: finite operands (a denormal is a zero) and a sum that rounds once to a normal single or
// zero (fp::rounds_once_to_single), so no denormal result to flush either.
QILIN_INLINE uint32_t fused32(uint32_t a, uint32_t c, uint32_t b, bool subtract, bool negate) {
    if (((a & 0x7f800000u) != 0x7f800000u) & ((b & 0x7f800000u) != 0x7f800000u) & ((c & 0x7f800000u) != 0x7f800000u)) {
        const double product = value(operand(a)) * value(operand(c));  // exact: 24 bits by 24
        const double addend = value(operand(b));
        const double r = product + (subtract ? -addend : addend);
        if (fp::rounds_once_to_single(r)) {
            const uint32_t w = std::bit_cast<uint32_t>(static_cast<float>(r));
            return negate ? w ^ 0x80000000u : w;
        }
    }
    return fused32_slow(a, c, b, subtract, negate);
}
// A normal single or a zero: what the whole-vector fast paths below take, with no NaN, infinity or denormal to mind.
// (Written with & and | on whole numbers, not && and ||: a compiler then tests four elements without a branch each.)
QILIN_INLINE unsigned plain32(uint32_t w) { return static_cast<unsigned>(((w >> 23) & 0xffu) - 1u < 254u) | static_cast<unsigned>((w << 1) == 0); }
// The four elements by the general path, out of line: what the fast path below leaves.
QILIN_FP_SLOW Vec fused_vec_slow(const Vec& a, const Vec& c, const Vec& b, bool subtract, bool negate) {
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = fused32(a.w[i], c.w[i], b.w[i], subtract, negate);
    return r;
}
// a * c + b (or - b, negated with `negate`), all four elements: with plain operands, each sum in a double from the
// exact product, and rounded once to single where fp::rounds_once_to_single says it may be; else element by element,
// out of line (so that the inline code in a long lifted function stays small).
QILIN_INLINE Vec fused_vec(const Vec& a, const Vec& c, const Vec& b, bool subtract, bool negate) {
    unsigned plain = 1;
    for (unsigned i = 0; i < 4; ++i) plain &= plain32(a.w[i]) & plain32(b.w[i]) & plain32(c.w[i]);
    if (plain) {
        Vec r;
        unsigned fine = 1;
        for (unsigned i = 0; i < 4; ++i) {
            const double addend = value(b.w[i]);
            const double sum = value(a.w[i]) * value(c.w[i]) + (subtract ? -addend : addend);
            fine &= fp::single_once(sum);
            r.w[i] = std::bit_cast<uint32_t>(static_cast<float>(sum)) ^ (negate ? 0x80000000u : 0u);
        }
        if (fine) return r;
    }
    return fused_vec_slow(a, c, b, subtract, negate);
}
namespace exact {
// (Element by element: a whole-vector fast path, as fused_vec has, measured slower with MSVC and no faster with Clang.)
QILIN_INLINE Vec vaddfp(const Vec& a, const Vec& b) {
    return {{add32(a.w[0], b.w[0], false), add32(a.w[1], b.w[1], false), add32(a.w[2], b.w[2], false), add32(a.w[3], b.w[3], false)}};
}
QILIN_INLINE Vec vsubfp(const Vec& a, const Vec& b) {
    return {{add32(a.w[0], b.w[0], true), add32(a.w[1], b.w[1], true), add32(a.w[2], b.w[2], true), add32(a.w[3], b.w[3], true)}};
}
// vD = vA * vC + vB
QILIN_INLINE Vec vmaddfp(const Vec& a, const Vec& c, const Vec& b) { return fused_vec(a, c, b, false, false); }
// vD = -(vA * vC - vB)
QILIN_INLINE Vec vnmsubfp(const Vec& a, const Vec& c, const Vec& b) { return fused_vec(a, c, b, true, true); }
// vD = vA * vC + (+0), where the lifter knows vB to be a zeroed register.
QILIN_INLINE Vec vmaddfp_zero(const Vec& a, const Vec& c) { return vmaddfp(a, c, Vec{}); }
}  // namespace exact
// ---- the estimates (see the top of the file) ----
// 1/x. A double holds more than twice a single's digits and two more, so its quotient rounds to the single's correctly.
QILIN_INLINE uint32_t reciprocal32(uint32_t w) {
    if (nan32(w)) return w | kQuiet32;
    w = operand(w);
    const uint32_t sign = w & 0x80000000u, magnitude = w & 0x7fffffffu;
    if (magnitude == 0) return sign | 0x7f800000u;
    if (magnitude == 0x7f800000u) return sign;
    return result(1.0 / value(w));
}
// How m * m * x compares with 2^power, exactly: -1 less, 0 equal, 1 greater. (m below 2^26, x below 2^24.)
QILIN_INLINE int compare_square(uint64_t m, uint32_t x, int power) {
    const uint64_t square = m * m;  // below 2^52
    const uint64_t low = (square & 0xffffffffu) * x, high = (square >> 32) * x + (low >> 32);  // the product is high * 2^32 + low's bottom half
    const uint32_t bottom = static_cast<uint32_t>(low);
    if (power >= 96) return -1;
    if (power < 0) return 1;
    if (power >= 32) {
        const uint64_t limit = uint64_t{1} << (power - 32);
        return high < limit ? -1 : high > limit || bottom != 0 ? 1 : 0;
    }
    const uint32_t limit = uint32_t{1} << power;
    return high != 0 || bottom > limit ? 1 : bottom < limit ? -1 : 0;
}
// 1/sqrt(x): the double's value is within a hair of it, and the two singles' midpoints either side settle the rounding exactly.
inline uint32_t reciprocal_root32(uint32_t w) {
    if (nan32(w)) return w | kQuiet32;
    w = operand(w);
    if ((w & 0x7fffffffu) == 0) return (w & 0x80000000u) | 0x7f800000u;
    if (w >> 31) return kDefaultNan32;
    if (w == 0x7f800000u) return 0;
    uint32_t f = std::bit_cast<uint32_t>(static_cast<float>(1.0 / std::sqrt(value(w))));
    const uint32_t x = (w & 0x007fffffu) | 0x00800000u;  // x = this * 2^ex
    const int ex = static_cast<int>(w >> 23) - 150;
    const uint32_t F = (f & 0x007fffffu) | 0x00800000u;  // f = F * 2^q
    const int q = static_cast<int>(f >> 23) - 150;
    // The true value is above a midpoint M * 2^g just when M * M * x is below 2^-(2g + ex).
    if (compare_square(2ull * F + 1, x, -(2 * (q - 1) + ex)) < 0) return f + 1;                    // above the midpoint over f
    if (F > 0x00800000u ? compare_square(2ull * F - 1, x, -(2 * (q - 1) + ex)) > 0                 // below the midpoint under f
                        : compare_square(4ull * F - 1, x, -(2 * (q - 2) + ex)) > 0)                // (closer, under a power of two)
        return f - 1;
    return f;
}
namespace exact {
QILIN_INLINE Vec vrefp(const Vec& b) { return {{reciprocal32(b.w[0]), reciprocal32(b.w[1]), reciprocal32(b.w[2]), reciprocal32(b.w[3])}}; }
QILIN_INLINE Vec vrsqrtefp(const Vec& b) {
    return {{reciprocal_root32(b.w[0]), reciprocal_root32(b.w[1]), reciprocal_root32(b.w[2]), reciprocal_root32(b.w[3])}};
}
}  // namespace exact

// The larger, or the smaller: of zeros of both signs, +0 is the larger.
QILIN_INLINE uint32_t extreme32(uint32_t a, uint32_t b, bool larger) {
    if (nan32(a)) return a | kQuiet32;
    if (nan32(b)) return b | kQuiet32;
    a = operand(a);
    b = operand(b);
    const float x = std::bit_cast<float>(a), y = std::bit_cast<float>(b);
    if (x == y) return larger ? a & b : a | b;  // equal: the same bits, or zeros whose signs differ
    return (x > y) == larger ? a : b;
}
namespace exact {
QILIN_INLINE Vec vmaxfp(const Vec& a, const Vec& b) {
    return {{extreme32(a.w[0], b.w[0], true), extreme32(a.w[1], b.w[1], true), extreme32(a.w[2], b.w[2], true), extreme32(a.w[3], b.w[3], true)}};
}
QILIN_INLINE Vec vminfp(const Vec& a, const Vec& b) {
    return {{extreme32(a.w[0], b.w[0], false), extreme32(a.w[1], b.w[1], false), extreme32(a.w[2], b.w[2], false), extreme32(a.w[3], b.w[3], false)}};
}
// Equal, element by element: a NaN equals nothing, zeros of both signs are equal, a denormal counts as zero in non-Java mode.
QILIN_INLINE Vec vcmpeqfp(const Vec& a, const Vec& b) {
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = std::bit_cast<float>(operand(a.w[i])) == std::bit_cast<float>(operand(b.w[i])) ? 0xffffffffu : 0u;
    return r;
}
}  // namespace exact
// Signed integers to singles, divided by 2^scale: one rounding, of the exact quotient. (Both modes. The conversion
// rounds; the division by a power of two, from at least 1 to at least 2^-31, is exact.)
QILIN_INLINE Vec vcfsx(const Vec& b, unsigned scale) {
    const float factor = 1.0f / static_cast<float>(uint32_t{1} << scale);
#if QILIN_VMX_SHUFFLE
    return vec_of(_mm_castps_si128(_mm_mul_ps(_mm_cvtepi32_ps(si(b)), _mm_set1_ps(factor))));
#else
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = std::bit_cast<uint32_t>(static_cast<float>(static_cast<int32_t>(b.w[i])) * factor);
    return r;
#endif
}
namespace exact {
// Singles times 2^scale to signed integers, toward zero, saturating; a NaN gives 0.
QILIN_INLINE Vec vctsxs(const Vec& b, unsigned scale) {
    const double factor = static_cast<double>(uint64_t{1} << scale);
    Vec r;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t w = operand(b.w[i]);
        const double v = value(w) * factor;  // exact
        r.w[i] = nan32(w) ? 0u : v >= 2147483648.0 ? 0x7fffffffu : v <= -2147483648.0 ? 0x80000000u : static_cast<uint32_t>(static_cast<int32_t>(v));
    }
    return r;
}
}  // namespace exact

// ---- the relaxed mode (see the top) ----
// The portable twin: plain C++ on the four elements, what the host's vector code below must give too.
namespace portable {
QILIN_INLINE float f(uint32_t w) { return std::bit_cast<float>(w); }
QILIN_INLINE uint32_t u(float x) { return std::bit_cast<uint32_t>(x); }
QILIN_INLINE Vec vaddfp(const Vec& a, const Vec& b) {
    return {{u(f(a.w[0]) + f(b.w[0])), u(f(a.w[1]) + f(b.w[1])), u(f(a.w[2]) + f(b.w[2])), u(f(a.w[3]) + f(b.w[3]))}};
}
QILIN_INLINE Vec vsubfp(const Vec& a, const Vec& b) {
    return {{u(f(a.w[0]) - f(b.w[0])), u(f(a.w[1]) - f(b.w[1])), u(f(a.w[2]) - f(b.w[2])), u(f(a.w[3]) - f(b.w[3]))}};
}
// The exact product in a double, the sum rounded to double and then to single.
QILIN_INLINE uint32_t madd(uint32_t a, uint32_t c, uint32_t b) { return u(static_cast<float>(value(a) * value(c) + value(b))); }
QILIN_INLINE uint32_t nmsub(uint32_t a, uint32_t c, uint32_t b) { return u(static_cast<float>(value(a) * value(c) - value(b))) ^ 0x80000000u; }
QILIN_INLINE Vec vmaddfp(const Vec& a, const Vec& c, const Vec& b) {
    return {{madd(a.w[0], c.w[0], b.w[0]), madd(a.w[1], c.w[1], b.w[1]), madd(a.w[2], c.w[2], b.w[2]), madd(a.w[3], c.w[3], b.w[3])}};
}
QILIN_INLINE Vec vnmsubfp(const Vec& a, const Vec& c, const Vec& b) {
    return {{nmsub(a.w[0], c.w[0], b.w[0]), nmsub(a.w[1], c.w[1], b.w[1]), nmsub(a.w[2], c.w[2], b.w[2]), nmsub(a.w[3], c.w[3], b.w[3])}};
}
QILIN_INLINE Vec vmaddfp_zero(const Vec& a, const Vec& c) { return vmaddfp(a, c, Vec{}); }
QILIN_INLINE Vec vrefp(const Vec& b) { return {{u(1.0f / f(b.w[0])), u(1.0f / f(b.w[1])), u(1.0f / f(b.w[2])), u(1.0f / f(b.w[3]))}}; }
QILIN_INLINE Vec vrsqrtefp(const Vec& b) {
    return {{u(1.0f / std::sqrt(f(b.w[0]))), u(1.0f / std::sqrt(f(b.w[1]))), u(1.0f / std::sqrt(f(b.w[2]))), u(1.0f / std::sqrt(f(b.w[3])))}};
}
// a where a > b, else b (so b for a NaN); of equal operands the bits of both ANDed (max) or ORed (min), so +0 is
// the larger of two zeros, as the guest has it.
QILIN_INLINE Vec vmaxfp(const Vec& a, const Vec& b) {
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = f(a.w[i]) == f(b.w[i]) ? a.w[i] & b.w[i] : f(a.w[i]) > f(b.w[i]) ? a.w[i] : b.w[i];
    return r;
}
QILIN_INLINE Vec vminfp(const Vec& a, const Vec& b) {
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = f(a.w[i]) == f(b.w[i]) ? a.w[i] | b.w[i] : f(a.w[i]) < f(b.w[i]) ? a.w[i] : b.w[i];
    return r;
}
QILIN_INLINE Vec vcmpeqfp(const Vec& a, const Vec& b) {
    Vec r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = f(a.w[i]) == f(b.w[i]) ? 0xffffffffu : 0u;
    return r;
}
// Saturating, a NaN 0, as in exact mode (the product by 2^scale is exact in a single, or past the range anyway).
QILIN_INLINE Vec vctsxs(const Vec& b, unsigned scale) {
    const float factor = static_cast<float>(uint32_t{1} << scale);
    Vec r;
    for (unsigned i = 0; i < 4; ++i) {
        const float v = f(b.w[i]) * factor;
        r.w[i] = v != v ? 0u : v >= 2147483648.0f ? 0x7fffffffu : v <= -2147483648.0f ? 0x80000000u : static_cast<uint32_t>(static_cast<int32_t>(v));
    }
    return r;
}
}  // namespace portable

// The host's vector unit, where it has one; else the portable twin.
namespace relaxed {
// (On the host's own vector type, `Host`, as the lifted code holds a register, and on Vecs round it.)
#if QILIN_VMX_SSE
using Host = __m128i;
QILIN_INLINE Host host(const Vec& v) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(v.w)); }
QILIN_INLINE Vec words(Host x) {
    Vec r;
    _mm_storeu_si128(reinterpret_cast<__m128i*>(r.w), x);
    return r;
}
QILIN_INLINE __m128 ps(Host x) { return _mm_castsi128_ps(x); }
QILIN_INLINE Host bits(__m128 x) { return _mm_castps_si128(x); }
QILIN_INLINE Host vaddfp(Host a, Host b) { return bits(_mm_add_ps(ps(a), ps(b))); }
QILIN_INLINE Host vsubfp(Host a, Host b) { return bits(_mm_sub_ps(ps(a), ps(b))); }
// Zero, as a value MSVC can't see: it takes _mm_add_ps(x, 0) for x, which is wrong for a -0 (-0 + 0 is +0) and leaves
// a denormal unflushed. (Clang and GCC keep such an addition.)
#if defined(_MSC_VER) && !defined(__clang__)
inline Vec g_zero{};  // (never written; not const, so its value isn't assumed)
QILIN_INLINE Host hidden_zero() { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(g_zero.w)); }
#else
QILIN_INLINE Host hidden_zero() { return _mm_setzero_si128(); }
#endif
#if defined(__FMA__) || defined(__AVX2__)
QILIN_INLINE Host vmaddfp(Host a, Host c, Host b) { return bits(QILIN_VMX_FMA(ps(a), ps(c), ps(b))); }
QILIN_INLINE Host vnmsubfp(Host a, Host c, Host b) { return bits(_mm_xor_ps(QILIN_VMX_FMS(ps(a), ps(c), ps(b)), _mm_set1_ps(-0.0f))); }
QILIN_INLINE Host vmaddfp_zero(Host a, Host c) { return vmaddfp(a, c, hidden_zero()); }
#else
// a * c + b (or minus) in doubles, two elements at a time: the product is exact, the sum rounded twice.
QILIN_INLINE __m128 fused(__m128 a, __m128 c, __m128 b, bool subtract) {
    const __m128d lo = _mm_mul_pd(_mm_cvtps_pd(a), _mm_cvtps_pd(c)), hi = _mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(a, a)), _mm_cvtps_pd(_mm_movehl_ps(c, c)));
    const __m128d blo = _mm_cvtps_pd(b), bhi = _mm_cvtps_pd(_mm_movehl_ps(b, b));
    const __m128d slo = subtract ? _mm_sub_pd(lo, blo) : _mm_add_pd(lo, blo), shi = subtract ? _mm_sub_pd(hi, bhi) : _mm_add_pd(hi, bhi);
    // (Not _mm_movelh_ps: MSVC 19.44 drops its first operand where element 0 of the result is then splatted.)
    return _mm_castpd_ps(_mm_unpacklo_pd(_mm_castps_pd(_mm_cvtpd_ps(slo)), _mm_castps_pd(_mm_cvtpd_ps(shi))));
}
QILIN_INLINE Host vmaddfp(Host a, Host c, Host b) { return bits(fused(ps(a), ps(c), ps(b), false)); }
QILIN_INLINE Host vnmsubfp(Host a, Host c, Host b) { return bits(_mm_xor_ps(fused(ps(a), ps(c), ps(b), true), _mm_set1_ps(-0.0f))); }
// a * c + 0, as most of the game's products are written: the exact product rounded once is what a single multiply gives,
// but for a zero's sign. An exact zero (an operand is one) plus +0 is +0; a product too small for a single rounds to a
// zero that keeps its sign.
QILIN_INLINE Host vmaddfp_zero(Host a, Host c) {
    const __m128 x = ps(a), y = ps(c), product = _mm_mul_ps(x, y), zero = _mm_setzero_ps();
    const __m128 exact_zero = _mm_and_ps(_mm_cmpeq_ps(product, zero), _mm_or_ps(_mm_cmpeq_ps(x, zero), _mm_cmpeq_ps(y, zero)));
    return bits(_mm_andnot_ps(exact_zero, product));
}
#endif
QILIN_INLINE Host vrefp(Host b) { return bits(_mm_div_ps(_mm_set1_ps(1.0f), ps(b))); }
QILIN_INLINE Host vrsqrtefp(Host b) { return bits(_mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(ps(b)))); }
// maxps/minps give b for equal operands: of zeros whose signs differ, the sign bits are ANDed (max) or ORed (min).
QILIN_INLINE Host vmaxfp(Host a, Host b) {
    const __m128 x = ps(a), y = ps(b), same = _mm_cmpeq_ps(x, y);
    return bits(_mm_or_ps(_mm_andnot_ps(same, _mm_max_ps(x, y)), _mm_and_ps(same, _mm_and_ps(x, y))));
}
QILIN_INLINE Host vminfp(Host a, Host b) {
    const __m128 x = ps(a), y = ps(b), same = _mm_cmpeq_ps(x, y);
    return bits(_mm_or_ps(_mm_andnot_ps(same, _mm_min_ps(x, y)), _mm_and_ps(same, _mm_or_ps(x, y))));
}
QILIN_INLINE Host vcmpeqfp(Host a, Host b) { return bits(_mm_cmpeq_ps(ps(a), ps(b))); }
// cvttps2dq gives 0x80000000 for a NaN and past either end: the top end is turned into 0x7fffffff, a NaN into 0.
QILIN_INLINE Host vctsxs(Host b, unsigned scale) {
    const __m128 v = _mm_mul_ps(ps(b), _mm_set1_ps(static_cast<float>(uint32_t{1} << scale)));
    const __m128i w = _mm_xor_si128(_mm_cvttps_epi32(v), _mm_castps_si128(_mm_cmpge_ps(v, _mm_set1_ps(2147483648.0f))));
    return _mm_and_si128(w, bits(_mm_cmpord_ps(v, v)));
}
#elif QILIN_VMX_NEON
using Host = uint32x4_t;
QILIN_INLINE Host host(const Vec& v) { return vld1q_u32(v.w); }
QILIN_INLINE Vec words(Host x) {
    Vec r;
    vst1q_u32(r.w, x);
    return r;
}
QILIN_INLINE float32x4_t ps(Host x) { return vreinterpretq_f32_u32(x); }
QILIN_INLINE Host bits(float32x4_t x) { return vreinterpretq_u32_f32(x); }
QILIN_INLINE Host vaddfp(Host a, Host b) { return bits(vaddq_f32(ps(a), ps(b))); }
QILIN_INLINE Host vsubfp(Host a, Host b) { return bits(vsubq_f32(ps(a), ps(b))); }
// The host's fused single multiply-add: one rounding, as the guest's.
QILIN_INLINE Host vmaddfp(Host a, Host c, Host b) { return bits(vfmaq_f32(ps(b), ps(a), ps(c))); }
QILIN_INLINE Host vnmsubfp(Host a, Host c, Host b) { return bits(vnegq_f32(vfmaq_f32(vnegq_f32(ps(b)), ps(a), ps(c)))); }
QILIN_INLINE Host vmaddfp_zero(Host a, Host c) { return vmaddfp(a, c, vdupq_n_u32(0)); }
QILIN_INLINE Host vrefp(Host b) { return bits(vdivq_f32(vdupq_n_f32(1.0f), ps(b))); }
QILIN_INLINE Host vrsqrtefp(Host b) { return bits(vdivq_f32(vdupq_n_f32(1.0f), vsqrtq_f32(ps(b)))); }
QILIN_INLINE Host vmaxfp(Host a, Host b) { return vbslq_u32(vceqq_f32(ps(a), ps(b)), vandq_u32(a, b), vbslq_u32(vcgtq_f32(ps(a), ps(b)), a, b)); }
QILIN_INLINE Host vminfp(Host a, Host b) { return vbslq_u32(vceqq_f32(ps(a), ps(b)), vorrq_u32(a, b), vbslq_u32(vcltq_f32(ps(a), ps(b)), a, b)); }
QILIN_INLINE Host vcmpeqfp(Host a, Host b) { return vceqq_f32(ps(a), ps(b)); }
// fcvtzs saturates, and gives 0 for a NaN: the guest's rule.
QILIN_INLINE Host vctsxs(Host b, unsigned scale) {
    return vreinterpretq_u32_s32(vcvtq_s32_f32(vmulq_f32(ps(b), vdupq_n_f32(static_cast<float>(uint32_t{1} << scale)))));
}
#endif
#if QILIN_VMX_SSE || QILIN_VMX_NEON
QILIN_INLINE Vec vaddfp(const Vec& a, const Vec& b) { return words(vaddfp(host(a), host(b))); }
QILIN_INLINE Vec vsubfp(const Vec& a, const Vec& b) { return words(vsubfp(host(a), host(b))); }
QILIN_INLINE Vec vmaddfp(const Vec& a, const Vec& c, const Vec& b) { return words(vmaddfp(host(a), host(c), host(b))); }
QILIN_INLINE Vec vnmsubfp(const Vec& a, const Vec& c, const Vec& b) { return words(vnmsubfp(host(a), host(c), host(b))); }
QILIN_INLINE Vec vmaddfp_zero(const Vec& a, const Vec& c) { return words(vmaddfp_zero(host(a), host(c))); }
QILIN_INLINE Vec vrefp(const Vec& b) { return words(vrefp(host(b))); }
QILIN_INLINE Vec vrsqrtefp(const Vec& b) { return words(vrsqrtefp(host(b))); }
QILIN_INLINE Vec vmaxfp(const Vec& a, const Vec& b) { return words(vmaxfp(host(a), host(b))); }
QILIN_INLINE Vec vminfp(const Vec& a, const Vec& b) { return words(vminfp(host(a), host(b))); }
QILIN_INLINE Vec vcmpeqfp(const Vec& a, const Vec& b) { return words(vcmpeqfp(host(a), host(b))); }
QILIN_INLINE Vec vctsxs(const Vec& b, unsigned scale) { return words(vctsxs(host(b), scale)); }
#else
using portable::vaddfp, portable::vsubfp, portable::vmaddfp, portable::vnmsubfp, portable::vmaddfp_zero, portable::vrefp, portable::vrsqrtefp, portable::vmaxfp, portable::vminfp,
    portable::vcmpeqfp, portable::vctsxs;
#endif
}  // namespace relaxed

#if QILIN_FP_EXACT
using namespace exact;
#else
using namespace relaxed;
#endif

// ---- the lifted code's own form of all this: a vector register held in a host's ----
// A lifted function's vector locals are `Reg`s: the host's vector type itself where the host has byte shuffles, else a
// Vec. (A Vec is four words in memory to MSVC, which then stores and loads one for nearly every operation, and four
// words one at a time for a splat, a merge or a shift.) `get` and `put` read and write a register of the Cpu's. The
// operations have the names and the results of those on Vecs above, bit for bit, in both modes; an immediate is a
// template argument, as the host's shuffles need it.
#if QILIN_VMX_SHUFFLE || QILIN_VMX_NEON
#if QILIN_VMX_SHUFFLE
using Reg = __m128i;
QILIN_INLINE Reg get(const Vec& v) { return si(v); }
QILIN_INLINE void put(Vec& v, Reg x) { _mm_storeu_si128(reinterpret_cast<__m128i*>(v.w), x); }
QILIN_INLINE Reg every(uint32_t w) { return _mm_set1_epi32(static_cast<int32_t>(w)); }
QILIN_INLINE Reg zero() { return relaxed::hidden_zero(); }
QILIN_INLINE Reg load_reg(const uint8_t* at) { return swapped_words(_mm_loadu_si128(reinterpret_cast<const __m128i*>(at))); }
QILIN_INLINE void store_reg(uint8_t* at, Reg v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(at), swapped_words(v)); }
QILIN_INLINE Reg consecutive_reg(uint32_t first) { return _mm_add_epi32(every(0x01010101u * first), _mm_set_epi32(0x0C0D0E0F, 0x08090A0B, 0x04050607, 0x00010203)); }
QILIN_INLINE Reg vand(Reg a, Reg b) { return _mm_and_si128(a, b); }
QILIN_INLINE Reg vandc(Reg a, Reg b) { return _mm_andnot_si128(b, a); }
QILIN_INLINE Reg vor(Reg a, Reg b) { return _mm_or_si128(a, b); }
QILIN_INLINE Reg vxor(Reg a, Reg b) { return _mm_xor_si128(a, b); }
QILIN_INLINE Reg vnor(Reg a, Reg b) { return _mm_xor_si128(_mm_or_si128(a, b), _mm_set1_epi32(-1)); }
QILIN_INLINE Reg vsel(Reg a, Reg b, Reg c) { return _mm_or_si128(_mm_andnot_si128(c, a), _mm_and_si128(c, b)); }
QILIN_INLINE Reg vperm(Reg a, Reg b, Reg c) {  // (as the one on Vecs)
    const __m128i pick = _mm_xor_si128(_mm_and_si128(c, _mm_set1_epi8(31)), _mm_set1_epi8(3));
    const __m128i from_a = _mm_shuffle_epi8(a, _mm_add_epi8(pick, _mm_set1_epi8(0x70)));
    const __m128i from_b = _mm_shuffle_epi8(b, _mm_add_epi8(_mm_xor_si128(pick, _mm_set1_epi8(16)), _mm_set1_epi8(0x70)));
    return _mm_or_si128(from_a, from_b);
}
template <unsigned Word>
QILIN_INLINE Reg from_word(Reg a, Reg b) {  // four words of a and b end to end, from word 0 to 4
    if constexpr (Word == 4) return b;
    else return _mm_alignr_epi8(b, a, 4 * Word);
}
template <unsigned Shift>
QILIN_INLINE Reg vsldoi(Reg a, Reg b) {
    static_assert(Shift < 16);
    constexpr unsigned kWord = Shift / 4, kBits = 8 * (Shift % 4);
    if constexpr (kBits == 0) return from_word<kWord>(a, b);
    else return _mm_or_si128(_mm_slli_epi32(from_word<kWord>(a, b), static_cast<int>(kBits)), _mm_srli_epi32(from_word<kWord + 1>(a, b), static_cast<int>(32 - kBits)));
}
QILIN_INLINE Reg vmrghw(Reg a, Reg b) { return _mm_unpacklo_epi32(a, b); }
QILIN_INLINE Reg vmrglw(Reg a, Reg b) { return _mm_unpackhi_epi32(a, b); }
template <unsigned Element>
QILIN_INLINE Reg vspltw(Reg b) {
    static_assert(Element < 4);
    return _mm_shuffle_epi32(b, static_cast<int>(Element * 0x55));
}
QILIN_INLINE Reg vadduwm(Reg a, Reg b) { return _mm_add_epi32(a, b); }
QILIN_INLINE Reg vcmpequw(Reg a, Reg b) { return _mm_cmpeq_epi32(a, b); }
QILIN_INLINE uint32_t cr6(Reg mask) {  // (of a compare's result: each element all ones or all zeros)
    const int signs = _mm_movemask_ps(_mm_castsi128_ps(mask));
    return (signs == 15 ? 8u : 0u) | (signs == 0 ? 2u : 0u);
}
#else
using Reg = uint32x4_t;
QILIN_INLINE Reg get(const Vec& v) { return vld1q_u32(v.w); }
QILIN_INLINE void put(Vec& v, Reg x) { vst1q_u32(v.w, x); }
QILIN_INLINE Reg every(uint32_t w) { return vdupq_n_u32(w); }
QILIN_INLINE Reg zero() { return vdupq_n_u32(0); }
QILIN_INLINE Reg load_reg(const uint8_t* at) { return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(at))); }
QILIN_INLINE void store_reg(uint8_t* at, Reg v) { vst1q_u8(at, vrev32q_u8(vreinterpretq_u8_u32(v))); }
QILIN_INLINE Reg consecutive_reg(uint32_t first) { return get(consecutive(first)); }
QILIN_INLINE Reg vand(Reg a, Reg b) { return vandq_u32(a, b); }
QILIN_INLINE Reg vandc(Reg a, Reg b) { return vbicq_u32(a, b); }
QILIN_INLINE Reg vor(Reg a, Reg b) { return vorrq_u32(a, b); }
QILIN_INLINE Reg vxor(Reg a, Reg b) { return veorq_u32(a, b); }
QILIN_INLINE Reg vnor(Reg a, Reg b) { return vmvnq_u32(vorrq_u32(a, b)); }
QILIN_INLINE Reg vsel(Reg a, Reg b, Reg c) { return vbslq_u32(c, b, a); }
QILIN_INLINE Reg vperm(Reg a, Reg b, Reg c) {
    const uint8x16x2_t from = {{vreinterpretq_u8_u32(a), vreinterpretq_u8_u32(b)}};
    return vreinterpretq_u32_u8(vqtbl2q_u8(from, veorq_u8(vandq_u8(vreinterpretq_u8_u32(c), vdupq_n_u8(31)), vdupq_n_u8(3))));
}
template <unsigned Word>
QILIN_INLINE Reg from_word(Reg a, Reg b) {
    if constexpr (Word == 4) return b;
    else return vextq_u32(a, b, Word);
}
template <unsigned Shift>
QILIN_INLINE Reg vsldoi(Reg a, Reg b) {
    static_assert(Shift < 16);
    constexpr unsigned kWord = Shift / 4, kBits = 8 * (Shift % 4);
    if constexpr (kBits == 0) return from_word<kWord>(a, b);
    else return vorrq_u32(vshlq_n_u32(from_word<kWord>(a, b), kBits), vshrq_n_u32(from_word<kWord + 1>(a, b), 32 - kBits));
}
QILIN_INLINE Reg vmrghw(Reg a, Reg b) { return vzip1q_u32(a, b); }
QILIN_INLINE Reg vmrglw(Reg a, Reg b) { return vzip2q_u32(a, b); }
template <unsigned Element>
QILIN_INLINE Reg vspltw(Reg b) {
    static_assert(Element < 4);
    return vdupq_laneq_u32(b, Element);
}
QILIN_INLINE Reg vadduwm(Reg a, Reg b) { return vaddq_u32(a, b); }
QILIN_INLINE Reg vcmpequw(Reg a, Reg b) { return vceqq_u32(a, b); }
QILIN_INLINE uint32_t cr6(Reg mask) { return (vminvq_u32(mask) == 0xffffffffu ? 8u : 0u) | (vmaxvq_u32(mask) == 0 ? 2u : 0u); }
#endif
#if QILIN_VMX_SHUFFLE
QILIN_INLINE Reg vcfsx(Reg b, unsigned scale) {
    return _mm_castps_si128(_mm_mul_ps(_mm_cvtepi32_ps(b), _mm_set1_ps(1.0f / static_cast<float>(uint32_t{1} << scale))));
}
#else
QILIN_INLINE Reg vcfsx(Reg b, unsigned scale) {
    return vreinterpretq_u32_f32(vmulq_f32(vcvtq_f32_s32(vreinterpretq_s32_u32(b)), vdupq_n_f32(1.0f / static_cast<float>(uint32_t{1} << scale))));
}
#endif
#if QILIN_FP_EXACT  // (the relaxed mode's take a Reg themselves)
QILIN_INLINE Vec from_reg(Reg x) {
    Vec v;
    put(v, x);
    return v;
}
QILIN_INLINE Reg vaddfp(Reg a, Reg b) { return get(vaddfp(from_reg(a), from_reg(b))); }
QILIN_INLINE Reg vsubfp(Reg a, Reg b) { return get(vsubfp(from_reg(a), from_reg(b))); }
QILIN_INLINE Reg vmaddfp(Reg a, Reg c, Reg b) { return get(vmaddfp(from_reg(a), from_reg(c), from_reg(b))); }
QILIN_INLINE Reg vnmsubfp(Reg a, Reg c, Reg b) { return get(vnmsubfp(from_reg(a), from_reg(c), from_reg(b))); }
QILIN_INLINE Reg vmaddfp_zero(Reg a, Reg c) { return get(vmaddfp_zero(from_reg(a), from_reg(c))); }
QILIN_INLINE Reg vrefp(Reg b) { return get(vrefp(from_reg(b))); }
QILIN_INLINE Reg vrsqrtefp(Reg b) { return get(vrsqrtefp(from_reg(b))); }
QILIN_INLINE Reg vmaxfp(Reg a, Reg b) { return get(vmaxfp(from_reg(a), from_reg(b))); }
QILIN_INLINE Reg vminfp(Reg a, Reg b) { return get(vminfp(from_reg(a), from_reg(b))); }
QILIN_INLINE Reg vcmpeqfp(Reg a, Reg b) { return get(vcmpeqfp(from_reg(a), from_reg(b))); }
QILIN_INLINE Reg vctsxs(Reg b, unsigned scale) { return get(vctsxs(from_reg(b), scale)); }
#endif
#else
using Reg = Vec;
QILIN_INLINE Reg get(const Vec& v) { return v; }
QILIN_INLINE void put(Vec& v, const Reg& x) { v = x; }
QILIN_INLINE Reg every(uint32_t w) { return {{w, w, w, w}}; }
QILIN_INLINE Reg zero() { return {}; }
QILIN_INLINE Reg load_reg(const uint8_t* at) { return lvx(at, 0u); }
QILIN_INLINE void store_reg(uint8_t* at, const Reg& v) { stvx(at, 0u, v); }
QILIN_INLINE Reg consecutive_reg(uint32_t first) { return consecutive(first); }
template <unsigned Shift>
QILIN_INLINE Reg vsldoi(const Reg& a, const Reg& b) { return vsldoi(a, b, Shift); }
template <unsigned Element>
QILIN_INLINE Reg vspltw(const Reg& b) { return vspltw(b, Element); }
#endif
// lvx, and both at a register and a displacement that is a multiple of 16 (so that it may be added after the low bits
// are cut off): not wrapped to 32 bits again, as cpu.hpp's place() has it, so that the host's compiler sees which two
// are one place.
QILIN_INLINE Reg lvx_reg(const uint8_t* m, uint32_t ea) { return load_reg(m + (ea & ~15u)); }
QILIN_INLINE Reg lvx_reg(const uint8_t* m, uint64_t base, int32_t disp) { return load_reg(m + (static_cast<uint32_t>(base) & ~15u) + disp); }
QILIN_INLINE void stvx(uint8_t* m, uint64_t base, int32_t disp, Reg v) { store_reg(m + (static_cast<uint32_t>(base) & ~15u) + disp, v); }
#if QILIN_VMX_SHUFFLE || QILIN_VMX_NEON
QILIN_INLINE void stvx(uint8_t* m, uint32_t ea, Reg v) { store_reg(m + (ea & ~15u), v); }
#endif
QILIN_INLINE Reg lvsl_reg(uint32_t ea) { return consecutive_reg(ea & 15); }
QILIN_INLINE Reg lvsr_reg(uint32_t ea) { return consecutive_reg(16 - (ea & 15)); }

}  // namespace qilin::rt::vmx
