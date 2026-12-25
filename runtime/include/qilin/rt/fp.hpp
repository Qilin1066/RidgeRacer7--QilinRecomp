// Floating point for lifted PPU code: bit-exact with the guest.
//
// A floating-point register holds a double. What the host's own arithmetic
// doesn't give by itself, and this header adds:
//
//   - NaNs. PowerPC's result for a NaN operand is the first NaN operand in
//     the architecture's order (frA, frB, frC), made quiet, and for an
//     invalid operation the positive default NaN. Hosts differ from that and
//     from each other, so every operation checks its result and, if it is a
//     NaN, works it out here.
//   - Single-precision arithmetic (fadds and its kin) rounds the exact result
//     of its double operands once, to single. When the operands are
//     themselves singles (nearly always: they came from single loads and
//     single operations) the host's float arithmetic is exactly that. When
//     they aren't, rounding the double result again would round twice, so
//     the slow path finds which side of the double result the exact one lies
//     on (by error-free transformations) and rounds to single through
//     "round to odd", which makes the second rounding harmless.
//   - Loads and stores of singles convert formats without rounding or
//     quieting, as the architecture's own conversions do.
//
// **Two modes** (QILIN_FP_EXACT, a build-time switch, the same for the lifted
// code and the runtime): exact (1), all of the above, which the differential
// test runs; and relaxed (0, the default: the game's build), the host's own
// float and double arithmetic and fma (multiply_add) with none of the corrections. Both
// are always defined, in fp::exact and fp::relaxed; the mode picks which one
// fp::fadds and the rest name. What relaxed gives up, and its bounds
// (docs/recompiler-core.md, "Relaxed floating point"):
//   - NaNs are the host's: its default NaN (negative on x86), its choice
//     among NaN operands; a signalling NaN loaded as a single is made quiet.
//   - A single-precision operation on operands that are not singles rounds
//     twice (to double, then to single): within one unit in the last place of
//     the single. On singles (nearly always) add, subtract, multiply, divide
//     and square root are exactly the guest's (a double holds more than twice
//     a single's digits plus two, so the second rounding is harmless).
//   - The single fused forms round the double sum of the exact product:
//     within one unit of the single, equal except on a halfway point.
//   - stfs of a register that doesn't hold a single rounds it, where the
//     guest selects bits.
//   - Denormals: enter_thread_mode sets the host to flush them to zero, in
//     and out, once per thread (what VMX's non-Java mode asks anyway; scalar
//     arithmetic on denormals, which the guest keeps, then gives zero).
//
// The rounding mode is round to nearest, the mode a program starts in; the
// FPSCR's exception and result flags are not kept. Instructions that read or
// write the FPSCR are not in the lifter's slice yet, so a function that would
// notice is not lifted (docs/recompiler-core.md).
//
// Runtime code: no std::format here.
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

#ifndef QILIN_FP_EXACT
#define QILIN_FP_EXACT 0  // relaxed: the game's build; the differential test defines it 1
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>  // the float unit's mode (MXCSR)
#elif defined(_M_ARM64)
#include <float.h>
#elif defined(__aarch64__)
#include <arm_acle.h>  // the float unit's mode (FPCR), by ACLE's intrinsics: no inline assembly
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define QILIN_FP_INLINE __forceinline
#define QILIN_FP_SLOW __declspec(noinline) inline
#else
#define QILIN_FP_INLINE [[gnu::always_inline]] inline
#define QILIN_FP_SLOW [[gnu::noinline, gnu::cold]] inline
#endif

namespace qilin::rt::fp {

QILIN_FP_INLINE uint64_t bits(double x) { return std::bit_cast<uint64_t>(x); }
QILIN_FP_INLINE double from_bits(uint64_t b) { return std::bit_cast<double>(b); }

inline constexpr uint64_t kSign = 0x8000000000000000ull, kQuiet = 0x0008000000000000ull, kDefaultNan = 0x7FF8000000000000ull;

QILIN_FP_INLINE bool is_nan(double x) { return x != x; }
QILIN_FP_INLINE bool finite(double x) { return (bits(x) & 0x7FF0000000000000ull) != 0x7FF0000000000000ull; }

// The NaN an operation gives: the first NaN among its operands, in the
// architecture's order, made quiet; with none (an invalid operation), the default.
QILIN_FP_SLOW double nan_of(double a) { return is_nan(a) ? from_bits(bits(a) | kQuiet) : from_bits(kDefaultNan); }
QILIN_FP_SLOW double nan_of(double a, double b) { return is_nan(a) ? from_bits(bits(a) | kQuiet) : nan_of(b); }
QILIN_FP_SLOW double nan_of(double a, double b, double c) { return is_nan(a) ? from_bits(bits(a) | kQuiet) : nan_of(b, c); }

// ---- moves: bits, never arithmetic (a signalling NaN stays one) ----
QILIN_FP_INLINE double fneg(double x) { return from_bits(bits(x) ^ kSign); }
QILIN_FP_INLINE double fabs(double x) { return from_bits(bits(x) & ~kSign); }
QILIN_FP_INLINE double fnabs(double x) { return from_bits(bits(x) | kSign); }

// ---- a * c + b, rounded once: multiply_add ----
// The double fused forms (fmadd and its kin) and the slow paths' error terms. Where the host has the instruction
// (x86-64 built with FMA, ARM64) std::fma is that instruction; elsewhere it is a call into the C library, and not
// every library's rounds once. zig 0.17's compiler_rt fma (the libm of its MinGW and musl targets, Dekker's
// algorithm after FreeBSD's) returns b when the product's exponent is more than 53 below b's, but the gap below a
// power of two is half the gap above: 2 - 0.91 * 2^-52 came out 2, not 2 - 2^-52 (the differential test's fmadd
// and fmsub on a power-of-two frB, one unit off). glibc's, Apple's and the UCRT's round once. On the other
// libraries, without the instruction, soft_multiply_add: the exact sum in 128-bit integers, rounded once to nearest.
#if defined(__SIZEOF_INT128__)
#define QILIN_FP_HAS_SOFT_FMA 1
__extension__ typedef unsigned __int128 Wide;
inline double soft_multiply_add(double x, double y, double z) {
    if (!finite(x) || !finite(y)) return x * y + z;  // an infinite or NaN factor: no rounding to get wrong
    if (!finite(z)) return z;                        // a finite product: the addend's infinity or NaN
    if (x == 0 || y == 0) return x * y + z;          // an exact zero product, with its sign
    if (z == 0) return x * y;                        // the product rounded once, keeping its sign if it rounds to 0
    // |v| = m 2^e, with m in [2^52, 2^53) (a denormal's normalised).
    const auto unpack = [](double v, uint64_t& m, int& e) {
        const uint64_t b = bits(v);
        const int field = static_cast<int>((b >> 52) & 0x7FF);
        m = b & 0x000FFFFFFFFFFFFFull;
        if (field != 0) {
            m |= 0x0010000000000000ull;
            e = field - 1075;
        } else {
            const int up = std::countl_zero(m) - 11;
            m <<= up;
            e = -1074 - up;
        }
    };
    uint64_t mx, my, mz;
    int ex, ey, ez;
    unpack(x, mx, ex);
    unpack(y, my, ey);
    unpack(z, mz, ez);
    // The product (106 bits) and the addend both brought to [2^124, 2^126): a sum doesn't carry out of 128 bits,
    // and each has 20 or more zero bits at the bottom, so a shift by 20 or fewer (all that a cancellation of the
    // leading bits allows) is exact.
    Wide p = (static_cast<Wide>(mx) * my) << 20, q = static_cast<Wide>(mz) << 72;
    const int ep = ex + ey - 20, eq = ez - 72;
    const int e = ep > eq ? ep : eq;
    // The smaller shifted to the larger's exponent; what it loses kept as one sticky bit. It loses bits only on a
    // shift of more than 20, which leaves the result over 2^122 and its rounding place 70 bits or more above the
    // sticky bit; and the other operand is even, so the sum's position between two halfway points is kept.
    const auto shift_right = [](Wide v, int n) -> Wide {
        if (n <= 0) return v;
        if (n >= 128) return static_cast<Wide>(v != 0);
        return (v >> n) | static_cast<Wide>((v << (128 - n)) != 0);
    };
    p = shift_right(p, e - ep);
    q = shift_right(q, e - eq);
    const bool p_negative = ((bits(x) ^ bits(y)) & kSign) != 0, q_negative = (bits(z) & kSign) != 0;
    Wide s;
    bool negative;
    if (p_negative == q_negative) {
        s = p + q;
        negative = p_negative;
    } else if (p >= q) {
        s = p - q;
        negative = p_negative;
    } else {
        s = q - p;
        negative = q_negative;
    }
    if (s == 0) return 0.0;  // an exact cancellation: +0, rounding to nearest
    const uint64_t s_high = static_cast<uint64_t>(s >> 64);
    const int high = s_high != 0 ? 127 - std::countl_zero(s_high) : 63 - std::countl_zero(static_cast<uint64_t>(s));
    const int top = high + e;  // the exact result is in [2^top, 2^(top + 1))
    if (top > 1023) return negative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
    const int exponent = top > -1022 ? top : -1022;  // a denormal's exponent is the smallest normal's
    const int shift = exponent - 52 - e;          // s's bits below the result's last place
    uint64_t m;
    if (shift <= 0) {
        m = static_cast<uint64_t>(s << -shift);  // exact
    } else if (shift > 128) {
        m = 0;  // below half the smallest denormal
    } else {
        const Wide kept = shift == 128 ? 0 : s >> shift;
        const Wide rest = shift == 128 ? s : s & ((static_cast<Wide>(1) << shift) - 1), half = static_cast<Wide>(1) << (shift - 1);
        m = static_cast<uint64_t>(kept) + static_cast<uint64_t>(rest > half || (rest == half && (kept & 1) != 0));  // to nearest, ties to even
    }
    // The exponent's field, with m's leading 1 (or a carry out of rounding up, or a denormal's into the smallest
    // normal) adding into it; a carry out of the largest finite gives the infinity's bits.
    return from_bits(((static_cast<uint64_t>(exponent + 1022) << 52) + m) | (negative ? kSign : 0));
}
#else
#define QILIN_FP_HAS_SOFT_FMA 0
#endif

#ifndef QILIN_FP_SOFT_FMA
#if QILIN_FP_HAS_SOFT_FMA && !defined(__FMA__) && !defined(__aarch64__) && (defined(__MINGW32__) || (defined(__linux__) && !defined(__GLIBC__)))
#define QILIN_FP_SOFT_FMA 1  // a library call into MinGW's or a non-glibc Linux's fma: not trusted to round once
#else
#define QILIN_FP_SOFT_FMA 0
#endif
#endif
QILIN_FP_INLINE double multiply_add(double a, double c, double b) {
#if QILIN_FP_SOFT_FMA
    return soft_multiply_add(a, c, b);
#else
    return std::fma(a, c, b);
#endif
}

// ---- the exact mode (see the top): what the differential test checks ----
namespace exact {

// ---- double precision ----
QILIN_FP_INLINE double fadd(double a, double b) {
    const double r = a + b;
    return r == r ? r : nan_of(a, b);
}
QILIN_FP_INLINE double fsub(double a, double b) {
    const double r = a - b;
    return r == r ? r : nan_of(a, b);
}
QILIN_FP_INLINE double fmul(double a, double c) {
    const double r = a * c;
    return r == r ? r : nan_of(a, c);
}
QILIN_FP_INLINE double fdiv(double a, double b) {
    const double r = a / b;
    return r == r ? r : nan_of(a, b);
}
QILIN_FP_INLINE double fsqrt(double b) {
    const double r = std::sqrt(b);
    return r == r ? r : nan_of(b);
}
// a * c + b and its kin, fused: one rounding. (The operands' order in a NaN's choice is frA, frB, frC.)
QILIN_FP_INLINE double fmadd(double a, double c, double b) {
    const double r = multiply_add(a, c, b);
    return r == r ? r : nan_of(a, b, c);
}
QILIN_FP_INLINE double fmsub(double a, double c, double b) {
    const double r = multiply_add(a, c, -b);
    return r == r ? r : nan_of(a, b, c);
}
QILIN_FP_INLINE double fnmadd(double a, double c, double b) {  // the negative, except of a NaN
    const double r = multiply_add(a, c, b);
    return r == r ? -r : nan_of(a, b, c);
}
QILIN_FP_INLINE double fnmsub(double a, double c, double b) {
    const double r = multiply_add(a, c, -b);
    return r == r ? -r : nan_of(a, b, c);
}

}  // namespace exact

// ---- single precision ----
// Is the double exactly a single? (False for a NaN.)
QILIN_FP_INLINE bool is_single(double x) { return static_cast<double>(static_cast<float>(x)) == x; }

// `r` is the exact value V rounded to double, and `side` the sign of V - r.
// The single nearest V: r moved, if it is inexact and even, to its odd
// neighbour on V's side, then rounded to single.
QILIN_FP_SLOW double single_from(double r, int side) {
    const uint64_t b = bits(r);
    const uint64_t magnitude = b & ~kSign;
    // Below 2^-500 the single is zero or the smallest whatever the last bit; infinity stays.
    if (side != 0 && !(b & 1) && finite(r) && magnitude > 0x20B0000000000000ull) {
        const bool away = (side > 0) == !(b & kSign);  // V is further from zero than r
        r = from_bits(away ? b + 1 : b - 1);
    }
    return static_cast<double>(static_cast<float>(r));
}

// The sign of the exact sum of up to four doubles (Shewchuk's expansion: each
// addition's rounding error is kept as a term of its own).
QILIN_FP_SLOW int sum_sign(const double* terms, int count) {
    double e[4];
    int n = 0;
    for (int t = 0; t < count; ++t) {
        double q = terms[t];
        int m = 0;
        for (int i = 0; i < n; ++i) {
            const double sum = q + e[i];
            const double bv = sum - q, av = sum - bv;
            const double error = (q - av) + (e[i] - bv);
            if (error != 0) e[m++] = error;
            q = sum;
        }
        e[m++] = q;
        n = m;
    }
    for (int i = n - 1; i >= 0; --i)
        if (e[i] != 0) return e[i] > 0 ? 1 : -1;
    return 0;
}

QILIN_FP_SLOW double fadds_slow(double a, double b) {
    const double r = a + b;
    if (r != r) return nan_of(a, b);
    if (!finite(r)) return r;
    const double terms[] = {a, b, -r};
    return single_from(r, sum_sign(terms, 3));
}
QILIN_FP_SLOW double fmuls_slow(double a, double c) {
    const double r = a * c;
    if (r != r) return nan_of(a, c);
    if (!finite(r)) return r;
    const double error = multiply_add(a, c, -r);  // exact, where r is far from underflow (single_from ignores the rest)
    return single_from(r, error > 0 ? 1 : error < 0 ? -1 : 0);
}
QILIN_FP_SLOW double fdivs_slow(double a, double b) {
    const double r = a / b;
    if (r != r) return nan_of(a, b);
    if (!finite(r) || !finite(a) || !finite(b)) return static_cast<double>(static_cast<float>(r));
    if ((bits(a) & ~kSign) < 0x0790000000000000ull) {
        // A dividend below 2^-900: scaled up (exactly, both operands alike) so that the remainder doesn't underflow.
        const double scale = 0x1p600;
        if (!finite(b * scale)) return static_cast<double>(static_cast<float>(r));  // (the quotient is then far below any single)
        a *= scale;
        b *= scale;
    }
    const double remainder = multiply_add(-r, b, a);  // a - r*b, exact; the quotient is off by remainder / b
    const int sign = remainder > 0 ? 1 : remainder < 0 ? -1 : 0;
    return single_from(r, b < 0 ? -sign : sign);
}
QILIN_FP_SLOW double fsqrts_slow(double b) {
    const double r = std::sqrt(b);
    if (r != r) return nan_of(b);
    if (!finite(r)) return r;
    const double remainder = multiply_add(-r, r, b);
    return single_from(r, remainder > 0 ? 1 : remainder < 0 ? -1 : 0);
}
// a * c + b rounded once to single (`b` already negated for the subtracting forms; the NaN's operands are the originals).
QILIN_FP_SLOW double fmadds_slow(double a, double c, double b, double nan_a, double nan_b, double nan_c) {
    const double r = multiply_add(a, c, b);
    if (r != r) return nan_of(nan_a, nan_b, nan_c);
    const double p = a * c;
    if (!finite(r) || !finite(p)) return static_cast<double>(static_cast<float>(r));
    if ((bits(p) & ~kSign) < 0x03F0000000000000ull) {
        // The product is below 2^-960, where its rounding error can't be had exactly. But then it
        // is far below half a unit of any b that matters: r is b, and the true value lies on the
        // product's side of it. (With no product at all, r is b exactly. And when r isn't b, both
        // are too small for the side to change the single.)
        if (a == 0 || c == 0) return static_cast<double>(static_cast<float>(r));
        const int product_side = ((bits(a) ^ bits(c)) & kSign) ? -1 : 1;
        return single_from(r, r == b ? product_side : 0);
    }
    const double terms[] = {p, multiply_add(a, c, -p), b, -r};  // the product exactly, as two terms; then b; less r
    return single_from(r, sum_sign(terms, 4));
}

namespace exact {

QILIN_FP_INLINE double fadds(double a, double b) {
    if (is_single(a) && is_single(b)) {
        const float r = static_cast<float>(a) + static_cast<float>(b);
        if (r == r) return r;
    }
    return fadds_slow(a, b);
}
QILIN_FP_INLINE double fsubs(double a, double b) {
    if (is_single(a) && is_single(b)) {
        const float r = static_cast<float>(a) - static_cast<float>(b);
        if (r == r) return r;
    }
    if (is_nan(a) || is_nan(b)) return nan_of(a, b);
    return fadds_slow(a, -b);
}
QILIN_FP_INLINE double fmuls(double a, double c) {
    if (is_single(a) && is_single(c)) {
        const float r = static_cast<float>(a) * static_cast<float>(c);
        if (r == r) return r;
    }
    return fmuls_slow(a, c);
}
QILIN_FP_INLINE double fdivs(double a, double b) {
    if (is_single(a) && is_single(b)) {
        const float r = static_cast<float>(a) / static_cast<float>(b);
        if (r == r) return r;
    }
    return fdivs_slow(a, b);
}
QILIN_FP_INLINE double fsqrts(double b) {
    if (is_single(b)) {
        const float r = std::sqrt(static_cast<float>(b));
        if (r == r) return r;
    }
    return fsqrts_slow(b);
}

}  // namespace exact
// x + y rounded once to single, for an exact x and y that are not NaNs: the
// sum in double, the error of that sum (exactly, by Knuth's two-sum), and
// from the error's sign the single nearest the true sum.
//
// Most sums skip the two-sum: rounding the double to single gives the single nearest the true sum unless the
// double is exactly halfway between two singles (any such halfway point is itself a double, so none can lie
// between the true sum and its nearest double). That holds wherever a single's last place is a fixed bit of the
// double: in the singles' normal range, [2^-126, 2^128), so the test is the low 29 bits of the double's
// fraction. A zero is exact (a sum rounds to zero only when it is zero).
// (single_once is the same test as 0 or 1, without branches, for testing four at once.)
QILIN_FP_INLINE unsigned single_once(double r) {
    const uint64_t b = bits(r) & ~kSign;
    return static_cast<unsigned>(b == 0) |
           (static_cast<unsigned>(b - 0x3810000000000000ull < 0x47F0000000000000ull - 0x3810000000000000ull) & static_cast<unsigned>((b & 0x1FFFFFFFull) != 0x10000000ull));
}
QILIN_FP_INLINE bool rounds_once_to_single(double r) { return single_once(r) != 0; }
QILIN_FP_INLINE double add_to_single(double x, double y) {
    const double r = x + y;
    if (rounds_once_to_single(r)) return static_cast<double>(static_cast<float>(r));
    if (!finite(r)) return r == r ? r : from_bits(kDefaultNan);  // an infinity, or infinity less infinity
    const double bv = r - x, av = r - bv;
    const double error = (x - av) + (y - bv);
    if (error == 0) return static_cast<double>(static_cast<float>(r));
    return single_from(r, error > 0 ? 1 : -1);
}
namespace exact {

// The fused forms. With frA and frC singles (as they nearly always are) their
// product is exact in a double, and what is left is one sum to round once.
// The host's single-precision fma is not used: not every C library's rounds
// once (the differential test found one that rounds twice).
QILIN_FP_INLINE double fmadds(double a, double c, double b) {
    if (is_single(a) && is_single(c) && !is_nan(b)) {
        const double product = a * c;
        if (product == product) return add_to_single(product, b);
    }
    return fmadds_slow(a, c, b, a, b, c);
}
QILIN_FP_INLINE double fmsubs(double a, double c, double b) {
    if (is_single(a) && is_single(c) && !is_nan(b)) {
        const double product = a * c;
        if (product == product) return add_to_single(product, fneg(b));
    }
    return fmadds_slow(a, c, fneg(b), a, b, c);
}
QILIN_FP_INLINE double fnmadds(double a, double c, double b) {
    const double r = fmadds(a, c, b);
    return r == r ? -r : r;
}
QILIN_FP_INLINE double fnmsubs(double a, double c, double b) {
    const double r = fmsubs(a, c, b);
    return r == r ? -r : r;
}

// frsp: round to single. A NaN is made quiet and keeps what of its payload a single holds.
QILIN_FP_INLINE double frsp(double b) {
    if (is_nan(b)) return from_bits((bits(b) | kQuiet) & 0xFFFFFFFFE0000000ull);
    return static_cast<double>(static_cast<float>(b));
}

}  // namespace exact

// ---- conversions (one way for both modes: exact, and cheap) ----
// fcfid: the register's bits as a signed integer, to double.
QILIN_FP_INLINE double fcfid(double b) { return static_cast<double>(static_cast<int64_t>(bits(b))); }
// The integral double nearest b, ties to even, for |b| below 2^52: |b| added to 2^52 (where a double's last place is
// 1) and taken away again, in the mode in force (to nearest); the sign put back.
QILIN_FP_INLINE double round_even(double b) {
    const double rounded = (from_bits(bits(b) & ~kSign) + 0x1p52) - 0x1p52;
    return from_bits(bits(rounded) | (bits(b) & kSign));
}
// To an integer in the register's bits, saturating; a NaN gives the most negative (every compare with a NaN is
// false). The word forms leave the upper half undefined: here, 0xFFF80000. (Before, std::trunc and std::nearbyint
// and a call out of line: library calls with MSVC.)
QILIN_FP_INLINE double word_result(uint32_t w) { return from_bits(0xFFF8000000000000ull | w); }
QILIN_FP_INLINE double fctiwz(double b) {  // toward zero
    if (b > -2147483649.0 && b < 2147483648.0) return word_result(static_cast<uint32_t>(static_cast<int32_t>(b)));
    return word_result(b >= 2147483648.0 ? 0x7FFFFFFFu : 0x80000000u);
}
QILIN_FP_INLINE double fctiw(double b) {  // to nearest, ties to even: the mode in force
    if (b >= -2147483648.5 && b < 2147483647.5) return word_result(static_cast<uint32_t>(static_cast<int32_t>(round_even(b))));
    return word_result(b >= 2147483647.5 ? 0x7FFFFFFFu : 0x80000000u);
}
QILIN_FP_INLINE double fctidz(double b) {  // (no double lies between -2^63 and the next one below it, -2^63 - 2^11)
    if (b >= -9223372036854775808.0 && b < 9223372036854775808.0) return from_bits(static_cast<uint64_t>(static_cast<int64_t>(b)));
    return from_bits(b >= 9223372036854775808.0 ? 0x7FFFFFFFFFFFFFFFull : kSign);
}
QILIN_FP_INLINE double fctid(double b) {  // (from 2^52 up every double is an integer already)
    if (b >= -9223372036854775808.0 && b < 9223372036854775808.0)
        return from_bits(static_cast<uint64_t>(static_cast<int64_t>((bits(b) & ~kSign) < 0x4330000000000000ull ? round_even(b) : b)));
    return from_bits(b >= 9223372036854775808.0 ? 0x7FFFFFFFFFFFFFFFull : kSign);
}

// fsel: frC if frA >= 0 (minus zero counts; a NaN doesn't), else frB. Read from the bits: with denormals flushed
// (relaxed mode) the host's compare took a negative denormal for zero and chose frC.
QILIN_FP_INLINE double fsel(double a, double c, double b) {
    const uint64_t u = bits(a);  // (above infinity's bits: a NaN, or negative)
    return u <= 0x7FF0000000000000ull || u == kSign ? c : b;
}

// Compares as the PPU's float unit makes them, on denormals too: in relaxed mode the thread runs with denormals
// treated as zero (DAZ), so the host's own compare took a denormal for zero (equal to 0, and a positive one not
// greater than a negative one). But only ever so: a denormal beside a normal number, a zero for it or not, orders the
// same, and two denormals or a denormal and a zero come out equal. So where the host says less, greater or unordered,
// that is the answer; where it says equal (seldom), the bits settle it: each double turned into an integer in the order
// of its value, both zeros the same. Exact mode never flushes: the host's compare.
QILIN_FP_INLINE bool fnan(double x) { return x != x; }
QILIN_FP_INLINE int64_t fkey(double x) {
    const uint64_t u = bits(x), magnitude = u & ~kSign;
    return (u & kSign) ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
}
QILIN_FP_INLINE bool ordered_lt(double a, double b) { return a < b || (a == b && fkey(a) < fkey(b)); }
QILIN_FP_INLINE bool ordered_gt(double a, double b) { return a > b || (a == b && fkey(a) > fkey(b)); }
QILIN_FP_INLINE bool ordered_eq(double a, double b) { return a == b && fkey(a) == fkey(b); }
#if QILIN_FP_EXACT
QILIN_FP_INLINE bool flt(double a, double b) { return a < b; }
QILIN_FP_INLINE bool fgt(double a, double b) { return a > b; }
QILIN_FP_INLINE bool feq(double a, double b) { return a == b; }
#else
QILIN_FP_INLINE bool flt(double a, double b) { return ordered_lt(a, b); }
QILIN_FP_INLINE bool fgt(double a, double b) { return ordered_gt(a, b); }
QILIN_FP_INLINE bool feq(double a, double b) { return ordered_eq(a, b); }
#endif
// A compare's CR field: less, greater, equal, unordered.
QILIN_FP_INLINE uint32_t fcompare(double a, double b) { return flt(a, b) ? 8u : fgt(a, b) ? 4u : feq(a, b) ? 2u : 1u; }

namespace exact {

// ---- singles in memory ----
// lfs: the single's value as a double, with a NaN's bits carried over as they are.
QILIN_FP_INLINE double load_single(uint64_t word) {
    const uint32_t w = static_cast<uint32_t>(word);
    if ((w & 0x7F800000u) == 0x7F800000u && (w & 0x007FFFFFu))
        return from_bits((uint64_t{w & 0x80000000u} << 32) | 0x7FF0000000000000ull | (uint64_t{w & 0x007FFFFFu} << 29));
    return static_cast<double>(std::bit_cast<float>(w));
}
// stfs: the register's value in single format, by the architecture's
// conversion: no rounding (the fraction's top 23 bits), a value too small
// for a single normal shifted into a denormal. A register that doesn't hold a
// single (too large, or too small even for a denormal) gives what the
// hardware's bit selection gives in the first case and, in the second (left
// undefined), zero with the sign.
QILIN_FP_INLINE uint64_t store_single(double value) {
    const uint64_t b = bits(value);
    const unsigned exponent = static_cast<unsigned>(b >> 52) & 0x7FF;
    if (exponent > 896 || (b & ~kSign) == 0) return ((b >> 32) & 0xC0000000u) | ((b >> 29) & 0x3FFFFFFFu);
    if (exponent >= 874) {
        const uint64_t fraction = (b & 0x000FFFFFFFFFFFFFull) | 0x0010000000000000ull;
        return ((b >> 32) & 0x80000000u) | ((fraction >> (896 - exponent + 30)) & 0x007FFFFFu);
    }
    return (b >> 32) & 0x80000000u;
}

}  // namespace exact

// ---- the relaxed mode (see the top): the host's arithmetic, for play ----
namespace relaxed {

QILIN_FP_INLINE double to_single(double r) { return static_cast<double>(static_cast<float>(r)); }

QILIN_FP_INLINE double fadd(double a, double b) { return a + b; }
QILIN_FP_INLINE double fsub(double a, double b) { return a - b; }
QILIN_FP_INLINE double fmul(double a, double c) { return a * c; }
QILIN_FP_INLINE double fdiv(double a, double b) { return a / b; }
QILIN_FP_INLINE double fsqrt(double b) { return std::sqrt(b); }
QILIN_FP_INLINE double fmadd(double a, double c, double b) { return multiply_add(a, c, b); }
QILIN_FP_INLINE double fmsub(double a, double c, double b) { return multiply_add(a, c, -b); }
QILIN_FP_INLINE double fnmadd(double a, double c, double b) { return -multiply_add(a, c, b); }
QILIN_FP_INLINE double fnmsub(double a, double c, double b) { return -multiply_add(a, c, -b); }
// In double, then to single: on singles that is one rounding (see the top), else two.
QILIN_FP_INLINE double fadds(double a, double b) { return to_single(a + b); }
QILIN_FP_INLINE double fsubs(double a, double b) { return to_single(a - b); }
QILIN_FP_INLINE double fmuls(double a, double c) { return to_single(a * c); }
QILIN_FP_INLINE double fdivs(double a, double b) { return to_single(a / b); }
QILIN_FP_INLINE double fsqrts(double b) { return static_cast<double>(std::sqrt(static_cast<float>(b))); }
// The product of singles is exact in a double; the sum is rounded to double, then to single.
QILIN_FP_INLINE double fmadds(double a, double c, double b) { return to_single(a * c + b); }
QILIN_FP_INLINE double fmsubs(double a, double c, double b) { return to_single(a * c - b); }
QILIN_FP_INLINE double fnmadds(double a, double c, double b) { return -to_single(a * c + b); }
QILIN_FP_INLINE double fnmsubs(double a, double c, double b) { return -to_single(a * c - b); }
QILIN_FP_INLINE double frsp(double b) { return to_single(b); }
QILIN_FP_INLINE double load_single(uint64_t word) { return static_cast<double>(std::bit_cast<float>(static_cast<uint32_t>(word))); }
QILIN_FP_INLINE uint64_t store_single(double value) { return std::bit_cast<uint32_t>(static_cast<float>(value)); }

}  // namespace relaxed

// The mode's helpers are the ones fp::fadds and the rest name.
#if QILIN_FP_EXACT
using namespace exact;
#else
using namespace relaxed;
#endif
inline constexpr bool kExact = QILIN_FP_EXACT != 0;

// The calling thread's float unit set to flush denormals to zero, as operands and as results (x86's DAZ and FTZ,
// ARM's FZ), for both precisions.
inline void flush_denormals() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_setcsr(_mm_getcsr() | 0x8040u);
#elif defined(__aarch64__) && !defined(_MSC_VER)
    __arm_wsr64("fpcr", __arm_rsr64("fpcr") | (uint64_t{1} << 24));
#elif defined(_M_ARM64)
    unsigned int control = 0;
    _controlfp_s(&control, _DN_FLUSH, _MCW_DN);
#endif
}
// The calling thread's float unit set for the mode, once per thread (the runtime calls it before it runs lifted
// code): in relaxed mode, denormals flushed. In exact mode it changes nothing.
inline void enter_thread_mode() {
#if !QILIN_FP_EXACT
    thread_local bool entered = false;
    if (entered) return;
    entered = true;
    flush_denormals();
#endif
}

}  // namespace qilin::rt::fp
