// The SPU's state and the helpers lifted SPU code calls.
//
// An SPU has 128 registers of 128 bits and 256 KiB of memory of its own
// (the local store), and reaches the rest of the machine only through
// channels and the stop instruction. A register is four words, word 0
// first (the "preferred slot", which scalar code uses); bytes and
// halfwords are numbered from the most significant end, as the SPU
// numbers them.
//
// Each helper is one instruction's meaning, written from the SPU's
// instruction set as published (IBM's "SPU Instruction Set Architecture").
// The integer part is here; floating point is in spu_fp.hpp.
//
// **The host's vector unit.** A register is also the host's 128-bit vector
// (`SpuReg::v`, word 0 in its lowest lane), so lifted code, which keeps the
// registers a function uses in locals (spu_lift.hpp), holds them in the
// host's vector registers. On x86-64 the common helpers are SSE2, and the
// byte shuffles (`shufb`, the whole-register byte shifts) SSSE3 where the
// build may use it (`QILIN_SPU_SSSE3`: MSVC always, as every x86-64 CPU
// the game could run on has it, checked when the first SPU thread starts;
// GCC and Clang when built for it). On ARM64 (little-endian, GCC or Clang)
// they are NEON, which every ARM64 processor has: `shufb` is one table
// lookup of the two operands (`tbx`), the byte shifts one of a table, the
// element shifts the host's per-lane shifts. Elsewhere, and for the rarer
// instructions, the helpers are plain C++ on the four words, which stay the
// reference: QILIN_SPU_PORTABLE builds them on any host, and the
// differential test runs them. The two views of a register are one union:
// type punning through a union is what GCC, Clang and MSVC all define.
//
// **The local store is kept in the host's word order**: each aligned word
// of it is a host `uint32_t` (on a little-endian host, the bytes of each
// word reversed from the SPU's order), so a quadword's load or store is a
// plain 16-byte copy into a register's words. SPU byte `a` is host byte
// `ls_index(a)`. Whatever moves bytes between the local store and anything
// in the SPU's byte order (memory transfers, the program's loading, the
// system's reads and writes of it) goes through `ls_read` and `ls_write`.
//
// Runtime code: no std::format here.
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>

// (QILIN_SPU_PORTABLE: the plain C++ everywhere, as on a host with neither, for testing it. QILIN_SPU_NEON_TEST=<header>:
// the NEON helpers on another host, through a header that provides NEON's intrinsics there, such as SIMDe's
// <simde/arm/neon.h> with its native aliases, for testing them where there is no ARM64 machine.)
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(QILIN_SPU_PORTABLE) && !defined(QILIN_SPU_NEON_TEST)
#include <emmintrin.h>
#define QILIN_SPU_SSE2 1
#if !defined(QILIN_SPU_SSSE3)
#if defined(__SSSE3__) || (defined(_MSC_VER) && !defined(__clang__))
#define QILIN_SPU_SSSE3 1
#else
#define QILIN_SPU_SSSE3 0
#endif
#endif
#if QILIN_SPU_SSSE3
#include <tmmintrin.h>
#endif
#if defined(__SSE4_1__)  // (a build for the player's own processor: -march=native; not all of immintrin.h, which takes a compiler longer than all else here)
#include <smmintrin.h>
#endif
#if defined(_WIN32)  // (MinGW too: its <intrin.h>, which SDL includes, has a __cpuid that <cpuid.h>'s macro would break)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#else
#define QILIN_SPU_SSE2 0
#define QILIN_SPU_SSSE3 0
#endif
#if defined(QILIN_SPU_NEON_TEST)
#include QILIN_SPU_NEON_TEST
#define QILIN_SPU_NEON 1
#elif defined(__aarch64__) && !defined(__ARM_BIG_ENDIAN) && (defined(__GNUC__) || defined(__clang__)) && !defined(QILIN_SPU_PORTABLE)
#include <arm_acle.h>
#include <arm_neon.h>
#define QILIN_SPU_NEON 1
#else
#define QILIN_SPU_NEON 0
#endif
// A register is also the host's vector (SSE2 or NEON).
#define QILIN_SPU_HOST_VECTOR (QILIN_SPU_SSE2 || QILIN_SPU_NEON)

// The helpers are forced inline: lifted code is one call of them per instruction. The bulky ones, which loop over the
// sixteen bytes, are left to the compiler with MSVC: forced into the lifted programs' longest functions they took MSVC
// 10 GB of memory and six and a half minutes for one file (spu_p24), against 0.6 GB and well under a minute when not.
#if !defined(QILIN_SPU_INLINE)
#if defined(_MSC_VER)
#define QILIN_SPU_INLINE __forceinline
#else
#define QILIN_SPU_INLINE inline __attribute__((always_inline))
#endif
#endif
#if !defined(QILIN_SPU_BULKY)
#if defined(_MSC_VER)
#define QILIN_SPU_BULKY inline
#else
#define QILIN_SPU_BULKY QILIN_SPU_INLINE
#endif
#endif
// Kept out of lifted code: what it reaches rarely (cold), and what it reaches only in a way play doesn't use (noinline).
#if !defined(QILIN_SPU_NOINLINE)
#if defined(_MSC_VER)
#define QILIN_SPU_NOINLINE __declspec(noinline)
#else
#define QILIN_SPU_NOINLINE __attribute__((noinline))
#endif
#endif
#if !defined(QILIN_SPU_COLD)
#if defined(_MSC_VER)
#define QILIN_SPU_COLD __declspec(noinline)
#else
#define QILIN_SPU_COLD __attribute__((noinline, cold))
#endif
#endif

namespace qilin::rt {

struct Spu;

// Where lifted SPU code leaves what was known at build time. Lifted code keeps the registers a function uses in locals:
// they are in `Spu::r` for `native_call` (and for every function the program calls), but not for the others, which
// must not look at the registers.
struct SpuHooks {
    uint32_t (*read_channel)(Spu&, uint32_t channel, uint32_t pc);               // rdch
    void (*write_channel)(Spu&, uint32_t channel, uint32_t value, uint32_t pc);  // wrch
    uint32_t (*channel_count)(Spu&, uint32_t channel, uint32_t pc);              // rchcnt
    void (*stop)(Spu&, uint32_t code, uint32_t pc);  // stop and signal; if it returns, the program goes on
    void (*halt)(Spu&, uint32_t pc, const char* why);  // a halt instruction that fired, or code that can't go on; must not return
    // A call through a register to an address that is no function of the program's (a system's code in its memory, such as
    // SPURS's kernel): the runtime's to answer as a function would ($3 on), or to halt.
    void (*native_call)(Spu&, uint32_t target, uint32_t pc);
};

union SpuReg {
    uint32_t w[4];
#if QILIN_SPU_SSE2
    __m128i v;
#elif QILIN_SPU_NEON
    uint32x4_t v;  // (word 0 in lane 0)
#endif
};

inline constexpr uint32_t kSpuLocalStore = 0x40000;

struct Spu {
    SpuReg r[128] = {};
    uint8_t* ls = nullptr;  // the local store: kSpuLocalStore bytes, in the host's word order (above)
    uint32_t fpscr[4] = {};
    // The last words written to channels 16 to 22, a memory transfer's parts and the tags asked about, by the channel less
    // 16: lifted code writes them here itself, and calls the hook only for the command (21) and what else a channel does.
    uint32_t transfer[7] = {};
    const SpuHooks* hooks = nullptr;
    void* owner = nullptr;  // the runtime's own object for this SPU
};

namespace spu {

// Whether a write to a channel only keeps the word (Spu::transfer).
constexpr bool transfer_part(uint32_t channel) { return channel >= 16 && channel <= 22 && channel != 21; }

// ---- the local store's order ----
// Where SPU byte `a` of the local store is.
inline constexpr uint32_t kLsSwizzle = std::endian::native == std::endian::little ? 3u : 0u;
constexpr uint32_t ls_index(uint32_t a) { return a ^ kLsSwizzle; }
// Sixteen bytes with each word's four reversed for local-store copies.
#if QILIN_SPU_SSSE3
#define QILIN_SPU_SWAP16 1
inline void swap_words16(uint8_t* to, const uint8_t* from) {
    const __m128i reversed = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(to), _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(from)), reversed));
}
#elif QILIN_SPU_SSE2
#define QILIN_SPU_SWAP16 1
inline void swap_words16(uint8_t* to, const uint8_t* from) {
    const __m128i words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from));
    const __m128i halves = _mm_or_si128(_mm_slli_epi16(words, 8), _mm_srli_epi16(words, 8));
    constexpr int order = _MM_SHUFFLE(2, 3, 0, 1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(to), _mm_shufflehi_epi16(_mm_shufflelo_epi16(halves, order), order));
}
#elif QILIN_SPU_NEON
#define QILIN_SPU_SWAP16 1
inline void swap_words16(uint8_t* to, const uint8_t* from) { vst1q_u8(to, vrev32q_u8(vld1q_u8(from))); }
#else
#define QILIN_SPU_SWAP16 0
#endif
#if QILIN_SPU_SSE2 && defined(__AVX2__) && (defined(__GNUC__) || defined(__clang__))
// (And thirty-two, in a build for a processor that has AVX2: by the compiler's vectors, whose shuffle is one instruction.)
#define QILIN_SPU_SWAP32 1
inline void swap_words32(uint8_t* to, const uint8_t* from) {
    using Bytes [[gnu::vector_size(32)]] = unsigned char;
    Bytes b;
    std::memcpy(&b, from, 32);
    b = __builtin_shufflevector(b, b, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 19, 18, 17, 16, 23, 22, 21, 20, 27, 26, 25, 24, 31, 30, 29, 28);
    std::memcpy(to, &b, 32);
}
#else
#define QILIN_SPU_SWAP32 0
#endif
// `n` bytes in the SPU's order to and from the local store at SPU address `at` (within it).
inline void ls_write(uint8_t* ls, uint32_t at, const uint8_t* from, size_t n) {
    if constexpr (kLsSwizzle == 0) {
        std::memcpy(ls + at, from, n);
    } else {
        for (; n && (at & 3); --n) ls[ls_index(at++)] = *from++;
#if QILIN_SPU_SWAP32
        for (; n >= 32; n -= 32, at += 32, from += 32) swap_words32(ls + at, from);
#endif
#if QILIN_SPU_SWAP16
        for (; n >= 16; n -= 16, at += 16, from += 16) swap_words16(ls + at, from);
#endif
        for (; n >= 4; n -= 4, at += 4, from += 4) {
            uint32_t w;
            std::memcpy(&w, from, 4);
            w = std::byteswap(w);
            std::memcpy(ls + at, &w, 4);
        }
        for (; n; --n) ls[ls_index(at++)] = *from++;
    }
}
inline void ls_read(const uint8_t* ls, uint32_t at, uint8_t* to, size_t n) {
    if constexpr (kLsSwizzle == 0) {
        std::memcpy(to, ls + at, n);
    } else {
        for (; n && (at & 3); --n) *to++ = ls[ls_index(at++)];
#if QILIN_SPU_SWAP32
        for (; n >= 32; n -= 32, at += 32, to += 32) swap_words32(to, ls + at);
#endif
#if QILIN_SPU_SWAP16
        for (; n >= 16; n -= 16, at += 16, to += 16) swap_words16(to, ls + at);
#endif
        for (; n >= 4; n -= 4, at += 4, to += 4) {
            uint32_t w;
            std::memcpy(&w, ls + at, 4);
            w = std::byteswap(w);
            std::memcpy(to, &w, 4);
        }
        for (; n; --n) *to++ = ls[ls_index(at++)];
    }
}
// An aligned word of the local store (as the SPU reads it).
inline uint32_t ls_word(const uint8_t* ls, uint32_t at) {
    uint32_t w;
    std::memcpy(&w, ls + at, 4);
    return w;
}
inline void set_ls_word(uint8_t* ls, uint32_t at, uint32_t w) { std::memcpy(ls + at, &w, 4); }

// ---- elements ----
// The floating-point status and control register: the bits the instruction set defines, word by word (bits 20-23 the
// double-precision rounding modes, 29-31, 50-55, 61-63, 82-87, 93-95, 116-119 and 125-127 sticky flags). fscrwr keeps
// only those (the others are undefined: zero, *a stated choice*), fscrrd reads them. *The flags are only what was
// written: the runtime doesn't keep them as arithmetic would set them, a stated choice.*
inline constexpr uint32_t kFpscrDefined[4] = {0x00000F07u, 0x00003F07u, 0x00003F07u, 0x00000F07u};
QILIN_SPU_INLINE void fscrwr(Spu& s, const SpuReg& a) {
    for (unsigned i = 0; i < 4; ++i) s.fpscr[i] = a.w[i] & kFpscrDefined[i];
}
QILIN_SPU_INLINE SpuReg fscrrd(const Spu& s) {
    SpuReg v;
    for (unsigned i = 0; i < 4; ++i) v.w[i] = s.fpscr[i] & kFpscrDefined[i];
    return v;
}

#if QILIN_SPU_SSE2
QILIN_SPU_INLINE SpuReg vec(__m128i v) {
    SpuReg r;
    r.v = v;
    return r;
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE SpuReg vec(uint32x4_t v) {
    SpuReg r;
    r.v = v;
    return r;
}
// The other views of a vector (no instructions: the same register).
QILIN_SPU_INLINE SpuReg vec(uint16x8_t v) { return vec(vreinterpretq_u32_u16(v)); }
QILIN_SPU_INLINE SpuReg vec(uint8x16_t v) { return vec(vreinterpretq_u32_u8(v)); }
QILIN_SPU_INLINE SpuReg vec(int32x4_t v) { return vec(vreinterpretq_u32_s32(v)); }
QILIN_SPU_INLINE SpuReg vec(int16x8_t v) { return vec(vreinterpretq_u32_s16(v)); }
QILIN_SPU_INLINE SpuReg vec(int8x16_t v) { return vec(vreinterpretq_u32_s8(v)); }
QILIN_SPU_INLINE uint8x16_t u8(const SpuReg& x) { return vreinterpretq_u8_u32(x.v); }
QILIN_SPU_INLINE int8x16_t s8(const SpuReg& x) { return vreinterpretq_s8_u32(x.v); }
QILIN_SPU_INLINE uint16x8_t u16(const SpuReg& x) { return vreinterpretq_u16_u32(x.v); }
QILIN_SPU_INLINE int16x8_t s16(const SpuReg& x) { return vreinterpretq_s16_u32(x.v); }
QILIN_SPU_INLINE int32x4_t s32(const SpuReg& x) { return vreinterpretq_s32_u32(x.v); }
#endif
// A register of four words, word 0 first.
QILIN_SPU_INLINE SpuReg quad(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
#if QILIN_SPU_SSE2
    return vec(_mm_setr_epi32(static_cast<int>(w0), static_cast<int>(w1), static_cast<int>(w2), static_cast<int>(w3)));
#elif QILIN_SPU_NEON
    return vec(uint32x4_t{w0, w1, w2, w3});
#else
    return {{w0, w1, w2, w3}};
#endif
}
// A word in the preferred slot, the rest zeroes.
QILIN_SPU_INLINE SpuReg scalar(uint32_t w0) {
#if QILIN_SPU_SSE2
    return vec(_mm_cvtsi32_si128(static_cast<int>(w0)));
#elif QILIN_SPU_NEON
    return vec(vsetq_lane_u32(w0, vdupq_n_u32(0), 0));
#else
    return {{w0, 0, 0, 0}};
#endif
}
QILIN_SPU_INLINE uint32_t byte(const SpuReg& v, unsigned i) { return (v.w[i >> 2] >> (24 - 8 * (i & 3))) & 0xffu; }
QILIN_SPU_INLINE void set_byte(SpuReg& v, unsigned i, uint32_t b) {
    const unsigned shift = 24 - 8 * (i & 3);
    v.w[i >> 2] = (v.w[i >> 2] & ~(0xffu << shift)) | ((b & 0xffu) << shift);
}
// Each word as its two halfwords, the upper first, through `f(halfword)`.
template <typename F>
QILIN_SPU_INLINE SpuReg halves(const SpuReg& a, F f) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = ((f(a.w[i] >> 16) & 0xffffu) << 16) | (f(a.w[i] & 0xffffu) & 0xffffu);
    return r;
}
template <typename F>
QILIN_SPU_INLINE SpuReg halves(const SpuReg& a, const SpuReg& b, F f) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = ((f(a.w[i] >> 16, b.w[i] >> 16) & 0xffffu) << 16) | (f(a.w[i] & 0xffffu, b.w[i] & 0xffffu) & 0xffffu);
    return r;
}
template <typename F>
QILIN_SPU_INLINE SpuReg words(const SpuReg& a, F f) {
    return {{f(a.w[0]), f(a.w[1]), f(a.w[2]), f(a.w[3])}};
}
template <typename F>
QILIN_SPU_INLINE SpuReg words(const SpuReg& a, const SpuReg& b, F f) {
    return {{f(a.w[0], b.w[0]), f(a.w[1], b.w[1]), f(a.w[2], b.w[2]), f(a.w[3], b.w[3])}};
}
template <typename F>
QILIN_SPU_BULKY SpuReg bytes(const SpuReg& a, const SpuReg& b, F f) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t w = 0;
        for (unsigned k = 0; k < 4; ++k) {
            const unsigned shift = 24 - 8 * k;
            w |= (f((a.w[i] >> shift) & 0xffu, (b.w[i] >> shift) & 0xffu) & 0xffu) << shift;
        }
        r.w[i] = w;
    }
    return r;
}
QILIN_SPU_INLINE SpuReg splat(uint32_t word) {
#if QILIN_SPU_SSE2
    return vec(_mm_set1_epi32(static_cast<int>(word)));
#elif QILIN_SPU_NEON
    return vec(vdupq_n_u32(word));
#else
    return {{word, word, word, word}};
#endif
}
QILIN_SPU_INLINE uint32_t sext16(uint32_t h) { return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(h))); }

// ---- the local store ----
// A quadword's address: within the local store, at a multiple of 16. Its four words are a register's, in order.
QILIN_SPU_INLINE uint32_t quad_address(uint32_t a) { return a & 0x3fff0u; }
QILIN_SPU_INLINE SpuReg load(const uint8_t* ls, uint32_t address) {
#if QILIN_SPU_SSE2
    return vec(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ls + quad_address(address))));
#elif QILIN_SPU_NEON
    return vec(vld1q_u8(ls + quad_address(address)));
#else
    SpuReg r;
    std::memcpy(r.w, ls + quad_address(address), 16);
    return r;
#endif
}
QILIN_SPU_INLINE void store(uint8_t* ls, uint32_t address, const SpuReg& v) {
#if QILIN_SPU_SSE2
    _mm_storeu_si128(reinterpret_cast<__m128i*>(ls + quad_address(address)), v.v);
#elif QILIN_SPU_NEON
    vst1q_u8(ls + quad_address(address), u8(v));
#else
    std::memcpy(ls + quad_address(address), v.w, 16);
#endif
}
QILIN_SPU_INLINE SpuReg load(const Spu& s, uint32_t address) { return load(s.ls, address); }
QILIN_SPU_INLINE void store(Spu& s, uint32_t address, const SpuReg& v) { store(s.ls, address, v); }

// ---- constants ----
// fsmbi: each of 16 bits makes a byte of ones or zeros, the top bit the first byte.
// (Each four bits make a word: of a table of the sixteen.)
inline constexpr std::array<uint32_t, 16> kByteMasks = [] {
    std::array<uint32_t, 16> masks{};
    for (unsigned n = 0; n < 16; ++n)
        for (unsigned k = 0; k < 4; ++k)
            if (n & (8u >> k)) masks[n] |= 0xffu << (24 - 8 * k);
    return masks;
}();
QILIN_SPU_INLINE SpuReg fsmbi(uint32_t bits) {
    return quad(kByteMasks[(bits >> 12) & 0xfu], kByteMasks[(bits >> 8) & 0xfu], kByteMasks[(bits >> 4) & 0xfu], kByteMasks[bits & 0xfu]);
}
// (By the host's vectors: the preferred word in every lane, each lane's own bit of it kept and compared.)
#if QILIN_SPU_SSSE3
QILIN_SPU_INLINE SpuReg fsmb(const SpuReg& a) {
    // (SPU bytes 0 to 7 take the bits of the halfword's upper byte, host byte 1; 8 to 15 those of its lower, host byte 0.)
    const __m128i spread = _mm_shuffle_epi8(a.v, _mm_setr_epi8(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0));
    const __m128i bits = _mm_setr_epi8(0x10, 0x20, 0x40, -128, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, -128, 0x01, 0x02, 0x04, 0x08);
    return vec(_mm_cmpeq_epi8(_mm_and_si128(spread, bits), bits));
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE SpuReg fsmb(const SpuReg& a) {
    const uint8x16_t from = {1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8x16_t bits = {0x10, 0x20, 0x40, 0x80, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x01, 0x02, 0x04, 0x08};
    return vec(vtstq_u8(vqtbl1q_u8(u8(a), from), bits));
}
#else
QILIN_SPU_INLINE SpuReg fsmb(const SpuReg& a) { return fsmbi(a.w[0] & 0xffffu); }
#endif
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE SpuReg fsmh(const SpuReg& a) {
    const __m128i bits = _mm_setr_epi16(0x40, 0x80, 0x10, 0x20, 0x04, 0x08, 0x01, 0x02);
    return vec(_mm_cmpeq_epi16(_mm_and_si128(_mm_shuffle_epi32(_mm_shufflelo_epi16(a.v, 0), 0), bits), bits));
}
QILIN_SPU_INLINE SpuReg fsm(const SpuReg& a) {
    const __m128i bits = _mm_setr_epi32(8, 4, 2, 1);
    return vec(_mm_cmpeq_epi32(_mm_and_si128(_mm_shuffle_epi32(a.v, 0), bits), bits));
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE SpuReg fsmh(const SpuReg& a) {
    const uint16x8_t bits = {0x40, 0x80, 0x10, 0x20, 0x04, 0x08, 0x01, 0x02};
    return vec(vtstq_u16(vdupq_laneq_u16(u16(a), 0), bits));
}
QILIN_SPU_INLINE SpuReg fsm(const SpuReg& a) {
    const uint32x4_t bits = {8, 4, 2, 1};
    return vec(vtstq_u32(vdupq_laneq_u32(a.v, 0), bits));
}
#else
QILIN_SPU_INLINE SpuReg fsmh(const SpuReg& a) {
    SpuReg r{};
    for (unsigned i = 0; i < 8; ++i)
        if (a.w[0] & (0x80u >> i)) r.w[i >> 1] |= 0xffffu << (16 - 16 * (i & 1));
    return r;
}
QILIN_SPU_INLINE SpuReg fsm(const SpuReg& a) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = (a.w[0] & (8u >> i)) ? 0xffffffffu : 0u;
    return r;
}
#endif
// gbb, gbh, gb: the lowest bit of each byte, halfword or word, gathered into the preferred word. (The bits' bytes put in
// the result's order, each lowest bit moved to its byte's top, and the tops gathered: `movemask`; NEON: each bit shifted
// to its place, and the lanes added.)
#if QILIN_SPU_SSSE3
QILIN_SPU_INLINE SpuReg gbb(const SpuReg& a) {
    const __m128i order = _mm_setr_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);
    return scalar(static_cast<uint32_t>(_mm_movemask_epi8(_mm_slli_epi16(_mm_shuffle_epi8(a.v, order), 7))));
}
QILIN_SPU_INLINE SpuReg gbh(const SpuReg& a) {
    const __m128i order = _mm_setr_epi8(12, 14, 8, 10, 4, 6, 0, 2, -128, -128, -128, -128, -128, -128, -128, -128);
    return scalar(static_cast<uint32_t>(_mm_movemask_epi8(_mm_slli_epi16(_mm_shuffle_epi8(a.v, order), 7))));
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE SpuReg gbb(const SpuReg& a) {
    const int8x16_t places = {4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3};
    const uint8x16_t bits = vshlq_u8(vandq_u8(u8(a), vdupq_n_u8(1)), places);
    return scalar((uint32_t{vaddv_u8(vget_low_u8(bits))} << 8) | vaddv_u8(vget_high_u8(bits)));
}
QILIN_SPU_INLINE SpuReg gbh(const SpuReg& a) {
    const int16x8_t places = {6, 7, 4, 5, 2, 3, 0, 1};
    return scalar(vaddvq_u16(vshlq_u16(vandq_u16(u16(a), vdupq_n_u16(1)), places)));
}
#else
QILIN_SPU_BULKY SpuReg gbb(const SpuReg& a) {
    uint32_t bits = 0;
    for (unsigned i = 0; i < 16; ++i) bits |= (byte(a, i) & 1u) << (15 - i);
    return {{bits, 0, 0, 0}};
}
QILIN_SPU_BULKY SpuReg gbh(const SpuReg& a) {
    uint32_t bits = 0;
    for (unsigned i = 0; i < 8; ++i) bits |= ((a.w[i >> 1] >> (16 - 16 * (i & 1))) & 1u) << (7 - i);
    return {{bits, 0, 0, 0}};
}
#endif
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE SpuReg gb(const SpuReg& a) {
    return scalar(static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_slli_epi32(_mm_shuffle_epi32(a.v, _MM_SHUFFLE(0, 1, 2, 3)), 31)))));
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE SpuReg gb(const SpuReg& a) {
    const int32x4_t places = {3, 2, 1, 0};
    return scalar(vaddvq_u32(vshlq_u32(vandq_u32(a.v, vdupq_n_u32(1)), places)));
}
#else
QILIN_SPU_INLINE SpuReg gb(const SpuReg& a) { return {{((a.w[0] & 1u) << 3) | ((a.w[1] & 1u) << 2) | ((a.w[2] & 1u) << 1) | (a.w[3] & 1u), 0, 0, 0}}; }
#endif

// ---- arithmetic ----
// (Each helper's three forms: the plain C++ on the words, SSE2, NEON; the build takes one.)
#if QILIN_SPU_SSE2
#define QILIN_SPU_VECTOR(scalar_form, sse_form, neon_form) return sse_form
#elif QILIN_SPU_NEON
#define QILIN_SPU_VECTOR(scalar_form, sse_form, neon_form) return neon_form
#else
#define QILIN_SPU_VECTOR(scalar_form, sse_form, neon_form) return scalar_form
#endif
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE __m128i ones() { return _mm_set1_epi32(-1); }
// (Unsigned compares as signed ones, with the top bits flipped.)
QILIN_SPU_INLINE __m128i flip(__m128i v, int top) { return _mm_xor_si128(v, _mm_set1_epi32(top)); }
QILIN_SPU_INLINE __m128i flip32(__m128i v) { return flip(v, static_cast<int>(0x80000000u)); }
#endif
QILIN_SPU_INLINE SpuReg a(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p + q; }), vec(_mm_add_epi32(x.v, y.v)), vec(vaddq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg ah(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(halves(x, y, [](uint32_t p, uint32_t q) { return p + q; }), vec(_mm_add_epi16(x.v, y.v)), vec(vaddq_u16(u16(x), u16(y))));
}
// sf, sfh: "subtract from": b - a.
QILIN_SPU_INLINE SpuReg sf(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return q - p; }), vec(_mm_sub_epi32(y.v, x.v)), vec(vsubq_u32(y.v, x.v)));
}
QILIN_SPU_INLINE SpuReg sfh(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(halves(x, y, [](uint32_t p, uint32_t q) { return q - p; }), vec(_mm_sub_epi16(y.v, x.v)), vec(vsubq_u16(u16(y), u16(x))));
}
// addx, sfx: with the carry in the lowest bit of the target's old value. cg, bg, cgx, bgx: the carry out, or "no borrow".
#if QILIN_SPU_HOST_VECTOR
QILIN_SPU_INLINE SpuReg low_bits(const SpuReg& t) {
    QILIN_SPU_VECTOR(t, vec(_mm_and_si128(t.v, _mm_set1_epi32(1))), vec(vandq_u32(t.v, vdupq_n_u32(1))));
}
QILIN_SPU_INLINE SpuReg addx(const SpuReg& x, const SpuReg& y, const SpuReg& t) { return a(a(x, y), low_bits(t)); }
// (y + ~x is y - x - 1.)
QILIN_SPU_INLINE SpuReg sfx(const SpuReg& x, const SpuReg& y, const SpuReg& t) { return a(sf(x, y), a(low_bits(t), splat(0xffffffffu))); }
#else
QILIN_SPU_INLINE SpuReg addx(const SpuReg& x, const SpuReg& y, const SpuReg& t) {
    return {{x.w[0] + y.w[0] + (t.w[0] & 1u), x.w[1] + y.w[1] + (t.w[1] & 1u), x.w[2] + y.w[2] + (t.w[2] & 1u), x.w[3] + y.w[3] + (t.w[3] & 1u)}};
}
QILIN_SPU_INLINE SpuReg sfx(const SpuReg& x, const SpuReg& y, const SpuReg& t) {
    return {{y.w[0] + ~x.w[0] + (t.w[0] & 1u), y.w[1] + ~x.w[1] + (t.w[1] & 1u), y.w[2] + ~x.w[2] + (t.w[2] & 1u), y.w[3] + ~x.w[3] + (t.w[3] & 1u)}};
}
#endif
// (A carry out of p + q is a sum below p.)
QILIN_SPU_INLINE SpuReg cg(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return static_cast<uint32_t>((uint64_t{p} + q) >> 32); }),
                     vec(_mm_srli_epi32(_mm_cmpgt_epi32(flip32(x.v), flip32(_mm_add_epi32(x.v, y.v))), 31)), vec(vshrq_n_u32(vcltq_u32(vaddq_u32(x.v, y.v), x.v), 31)));
}
QILIN_SPU_INLINE SpuReg bg(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p <= q ? 1u : 0u; }), vec(_mm_andnot_si128(_mm_cmpgt_epi32(flip32(x.v), flip32(y.v)), _mm_set1_epi32(1))),
                     vec(vshrq_n_u32(vcleq_u32(x.v, y.v), 31)));
}
#if QILIN_SPU_HOST_VECTOR
// (The carry of x + y, or that of adding the carry in to a sum of all ones: never both.)
QILIN_SPU_INLINE SpuReg cgx(const SpuReg& x, const SpuReg& y, const SpuReg& t) {
    const SpuReg sum = a(x, y), in = low_bits(t);
    QILIN_SPU_VECTOR(sum, vec(_mm_or_si128(cg(x, y).v, _mm_and_si128(_mm_cmpeq_epi32(sum.v, ones()), in.v))),
                     vec(vorrq_u32(cg(x, y).v, vandq_u32(vceqq_u32(sum.v, vdupq_n_u32(0xffffffffu)), in.v))));
}
QILIN_SPU_INLINE SpuReg bgx(const SpuReg& x, const SpuReg& y, const SpuReg& t) {
    QILIN_SPU_VECTOR(x, cgx(vec(_mm_xor_si128(x.v, ones())), y, t), cgx(vec(vmvnq_u32(x.v)), y, t));
}
#else
QILIN_SPU_INLINE SpuReg cgx(const SpuReg& x, const SpuReg& y, const SpuReg& t) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = static_cast<uint32_t>((uint64_t{x.w[i]} + y.w[i] + (t.w[i] & 1u)) >> 32);
    return r;
}
QILIN_SPU_INLINE SpuReg bgx(const SpuReg& x, const SpuReg& y, const SpuReg& t) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = static_cast<uint32_t>((uint64_t{y.w[i]} + static_cast<uint32_t>(~x.w[i]) + (t.w[i] & 1u)) >> 32);
    return r;
}
#endif
// The multiplies: of 16-bit halves of each word. (SSE2 multiplies halfwords to their low and high halves, `low` and
// `high`: a word's lower halfword is the even one, its upper the odd. NEON narrows the words to the halves wanted and
// multiplies them out to words.)
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE __m128i products_of_lower(__m128i low, __m128i high) { return _mm_or_si128(_mm_slli_epi32(high, 16), _mm_and_si128(low, _mm_set1_epi32(0xffff))); }
QILIN_SPU_INLINE __m128i products_of_upper(__m128i low, __m128i high) {
    return _mm_or_si128(_mm_and_si128(high, _mm_set1_epi32(static_cast<int>(0xffff0000u))), _mm_srli_epi32(low, 16));
}
#endif
QILIN_SPU_INLINE SpuReg mpy(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return sext16(p) * sext16(q); }), vec(products_of_lower(_mm_mullo_epi16(x.v, y.v), _mm_mulhi_epi16(x.v, y.v))),
                     vec(vmull_s16(vmovn_s32(s32(x)), vmovn_s32(s32(y)))));
}
QILIN_SPU_INLINE SpuReg mpyu(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return (p & 0xffffu) * (q & 0xffffu); }), vec(products_of_lower(_mm_mullo_epi16(x.v, y.v), _mm_mulhi_epu16(x.v, y.v))),
                     vec(vmull_u16(vmovn_u32(x.v), vmovn_u32(y.v))));
}
QILIN_SPU_INLINE SpuReg mpyh(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return ((p >> 16) * (q & 0xffffu)) << 16; }), vec(_mm_slli_epi32(_mm_mullo_epi16(_mm_srli_epi32(x.v, 16), y.v), 16)),
                     vec(vshlq_n_u32(vmull_u16(vshrn_n_u32(x.v, 16), vmovn_u32(y.v)), 16)));
}
QILIN_SPU_INLINE SpuReg mpys(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return static_cast<uint32_t>(static_cast<int32_t>(sext16(p) * sext16(q)) >> 16); }),
                     vec(_mm_srai_epi32(_mm_slli_epi32(_mm_mulhi_epi16(x.v, y.v), 16), 16)), vec(vshrq_n_s32(vmull_s16(vmovn_s32(s32(x)), vmovn_s32(s32(y))), 16)));
}
QILIN_SPU_INLINE SpuReg mpyhh(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return sext16(p >> 16) * sext16(q >> 16); }), vec(products_of_upper(_mm_mullo_epi16(x.v, y.v), _mm_mulhi_epi16(x.v, y.v))),
                     vec(vmull_s16(vshrn_n_s32(s32(x), 16), vshrn_n_s32(s32(y), 16))));
}
QILIN_SPU_INLINE SpuReg mpyhhu(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return (p >> 16) * (q >> 16); }), vec(products_of_upper(_mm_mullo_epi16(x.v, y.v), _mm_mulhi_epu16(x.v, y.v))),
                     vec(vmull_u16(vshrn_n_u32(x.v, 16), vshrn_n_u32(y.v, 16))));
}
// clz per word, the ones in each byte, averages and differences of bytes, sums of bytes.
#if QILIN_SPU_NEON
QILIN_SPU_INLINE SpuReg clz(const SpuReg& x) { return vec(vclzq_u32(x.v)); }
QILIN_SPU_INLINE SpuReg cntb(const SpuReg& x) { return vec(vcntq_u8(u8(x))); }
#else
QILIN_SPU_INLINE SpuReg clz(const SpuReg& x) { return words(x, [](uint32_t p) { return static_cast<uint32_t>(std::countl_zero(p)); }); }
#if QILIN_SPU_SSSE3
// (Each half of a byte looked up in a table of sixteen counts.)
QILIN_SPU_INLINE SpuReg cntb(const SpuReg& x) {
    const __m128i counts = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4), low = _mm_set1_epi8(0x0f);
    return vec(_mm_add_epi8(_mm_shuffle_epi8(counts, _mm_and_si128(x.v, low)), _mm_shuffle_epi8(counts, _mm_and_si128(_mm_srli_epi16(x.v, 4), low))));
}
#else
QILIN_SPU_BULKY SpuReg cntb(const SpuReg& x) {
    return bytes(x, x, [](uint32_t p, uint32_t) { return static_cast<uint32_t>(std::popcount(p)); });
}
#endif
#endif
QILIN_SPU_INLINE SpuReg avgb(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(bytes(x, y, [](uint32_t p, uint32_t q) { return (p + q + 1) >> 1; }), vec(_mm_avg_epu8(x.v, y.v)), vec(vrhaddq_u8(u8(x), u8(y))));
}
QILIN_SPU_INLINE SpuReg absdb(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(bytes(x, y, [](uint32_t p, uint32_t q) { return p > q ? p - q : q - p; }), vec(_mm_or_si128(_mm_subs_epu8(x.v, y.v), _mm_subs_epu8(y.v, x.v))),
                     vec(vabdq_u8(u8(x), u8(y))));
}
// sumb: of each word, the sum of b's four bytes in the upper halfword and of a's in the lower.
#if QILIN_SPU_SSE2
// (Each word's bytes summed: the even ones and the odd ones as halfwords, then the two halfwords.)
QILIN_SPU_INLINE __m128i byte_sums(__m128i v) {
    const __m128i even = _mm_set1_epi16(0x00ff);
    return _mm_madd_epi16(_mm_add_epi16(_mm_and_si128(v, even), _mm_and_si128(_mm_srli_epi16(v, 8), even)), _mm_set1_epi16(1));
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE uint32x4_t byte_sums(const SpuReg& v) { return vpaddlq_u16(vpaddlq_u8(u8(v))); }
#endif
QILIN_SPU_BULKY SpuReg sumb(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y,
                           [](uint32_t p, uint32_t q) {
                               const auto sum = [](uint32_t v) { return (v >> 24) + ((v >> 16) & 0xffu) + ((v >> 8) & 0xffu) + (v & 0xffu); };
                               return (sum(q) << 16) | sum(p);
                           }),
                     vec(_mm_or_si128(_mm_slli_epi32(byte_sums(y.v), 16), byte_sums(x.v))), vec(vorrq_u32(vshlq_n_u32(byte_sums(y), 16), byte_sums(x))));
}
// Sign extensions: of the lower byte of each halfword, halfword of each word, word of each doubleword.
QILIN_SPU_INLINE SpuReg xsbh(const SpuReg& x) {
    QILIN_SPU_VECTOR(halves(x, [](uint32_t h) { return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(h))); }), vec(_mm_srai_epi16(_mm_slli_epi16(x.v, 8), 8)),
                     vec(vshrq_n_s16(vshlq_n_s16(s16(x), 8), 8)));
}
QILIN_SPU_INLINE SpuReg xshw(const SpuReg& x) {
    QILIN_SPU_VECTOR(words(x, [](uint32_t p) { return sext16(p); }), vec(_mm_srai_epi32(_mm_slli_epi32(x.v, 16), 16)), vec(vshrq_n_s32(vshlq_n_s32(s32(x), 16), 16)));
}
// (The odd words, each with its sign in the even word before it.)
QILIN_SPU_INLINE SpuReg xswd(const SpuReg& x) {
    QILIN_SPU_VECTOR(quad(static_cast<uint32_t>(static_cast<int32_t>(x.w[1]) >> 31), x.w[1], static_cast<uint32_t>(static_cast<int32_t>(x.w[3]) >> 31), x.w[3]),
                     vec(_mm_shuffle_epi32(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(_mm_srai_epi32(x.v, 31)), _mm_castsi128_ps(x.v), _MM_SHUFFLE(3, 1, 3, 1))),
                                           _MM_SHUFFLE(3, 1, 2, 0))),
                     vec(vtrn2q_u32(vreinterpretq_u32_s32(vshrq_n_s32(s32(x), 31)), x.v)));
}

// ---- logic ----
QILIN_SPU_INLINE SpuReg and_(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p & q; }), vec(_mm_and_si128(x.v, y.v)), vec(vandq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg andc(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p & ~q; }), vec(_mm_andnot_si128(y.v, x.v)), vec(vbicq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg or_(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p | q; }), vec(_mm_or_si128(x.v, y.v)), vec(vorrq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg orc(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p | ~q; }), vec(_mm_or_si128(x.v, _mm_xor_si128(y.v, ones()))), vec(vornq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg xor_(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p ^ q; }), vec(_mm_xor_si128(x.v, y.v)), vec(veorq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg nand(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return ~(p & q); }), vec(_mm_xor_si128(_mm_and_si128(x.v, y.v), ones())), vec(vmvnq_u32(vandq_u32(x.v, y.v))));
}
QILIN_SPU_INLINE SpuReg nor(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return ~(p | q); }), vec(_mm_xor_si128(_mm_or_si128(x.v, y.v), ones())), vec(vmvnq_u32(vorrq_u32(x.v, y.v))));
}
QILIN_SPU_INLINE SpuReg eqv(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return ~(p ^ q); }), vec(_mm_xor_si128(_mm_xor_si128(x.v, y.v), ones())), vec(vmvnq_u32(veorq_u32(x.v, y.v))));
}
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE SpuReg orx(const SpuReg& x) {
    const __m128i two = _mm_or_si128(x.v, _mm_shuffle_epi32(x.v, _MM_SHUFFLE(3, 2, 3, 2)));
    return vec(_mm_and_si128(_mm_or_si128(two, _mm_shuffle_epi32(two, _MM_SHUFFLE(1, 1, 1, 1))), _mm_setr_epi32(-1, 0, 0, 0)));
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE SpuReg orx(const SpuReg& x) {
    const uint32x4_t two = vorrq_u32(x.v, vextq_u32(x.v, x.v, 2));
    return vec(vandq_u32(vorrq_u32(two, vdupq_laneq_u32(two, 1)), uint32x4_t{0xffffffffu, 0, 0, 0}));
}
#else
QILIN_SPU_INLINE SpuReg orx(const SpuReg& x) { return {{x.w[0] | x.w[1] | x.w[2] | x.w[3], 0, 0, 0}}; }
#endif
// selb: each bit from b where the mask c is set, from a where it is clear.
QILIN_SPU_INLINE SpuReg selb(const SpuReg& x, const SpuReg& y, const SpuReg& c) {
#if QILIN_SPU_SSE2
    return vec(_mm_or_si128(_mm_and_si128(c.v, y.v), _mm_andnot_si128(c.v, x.v)));
#elif QILIN_SPU_NEON
    return vec(vbslq_u32(c.v, y.v, x.v));
#else
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = (c.w[i] & y.w[i]) | (~c.w[i] & x.w[i]);
    return r;
#endif
}
// shufb: each byte of c picks a byte of a (0-15) or b (16-31), or is a constant: 10xxxxxx 0x00, 110xxxxx 0xff, 111xxxxx 0x80.
// (Built a word at a time, each byte read straight from its word. By the host's byte shuffles: SPU byte j is host byte
// j ^ 3 of the vector, so a control byte's pick is the host's index into a and b side by side once its low two bits are
// flipped; masked with 0x9f, a constant's control is 128 or more, an index past them both, and the constant itself is
// a table's by the control's top three bits.)
QILIN_SPU_BULKY SpuReg shufb_words(const SpuReg& x, const SpuReg& y, const SpuReg& c) {
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t w = 0;
        for (unsigned k = 0; k < 4; ++k) {
            const uint32_t pick = (c.w[i] >> (24 - 8 * k)) & 0xffu;
            uint32_t value;
            if (pick >= 0x80u) value = pick < 0xc0u ? 0x00u : pick < 0xe0u ? 0xffu : 0x80u;
            else value = (((pick & 0x10u) ? y : x).w[(pick >> 2) & 3u] >> (24 - 8 * (pick & 3u))) & 0xffu;
            w |= value << (24 - 8 * k);
        }
        r.w[i] = w;
    }
    return r;
}
#if QILIN_SPU_SSSE3
QILIN_SPU_INLINE __m128i shufb_constants(const SpuReg& c) {
    return _mm_shuffle_epi8(_mm_setr_epi8(0, 0, 0, 0, 0, 0, -1, -128, 0, 0, 0, 0, 0, 0, 0, 0), _mm_and_si128(_mm_srli_epi16(c.v, 5), _mm_set1_epi8(0x07)));
}
// (pshufb gives zero for an index of 128 or more and otherwise reads its low four bits. Adding 0x70, with saturation, to
// an index of a's (0-15) leaves it below 128, to one of b's (16-31) or a constant's takes it to 128 or more; with bit 4
// flipped first, the same picks b's.)
QILIN_SPU_INLINE SpuReg shufb(const SpuReg& x, const SpuReg& y, const SpuReg& c) {
    const __m128i index = _mm_xor_si128(_mm_and_si128(c.v, _mm_set1_epi8(static_cast<char>(0x9f))), _mm_set1_epi8(0x03));
    const __m128i from_a = _mm_shuffle_epi8(x.v, _mm_adds_epu8(index, _mm_set1_epi8(0x70)));
    const __m128i from_b = _mm_shuffle_epi8(y.v, _mm_adds_epu8(_mm_xor_si128(index, _mm_set1_epi8(0x10)), _mm_set1_epi8(0x70)));
    return vec(_mm_or_si128(_mm_or_si128(from_a, from_b), shufb_constants(c)));
}
// By a control the lifter knows to be all picks (every byte below 32): no constants to put in, no saturating.
QILIN_SPU_INLINE SpuReg shufb_picks(const SpuReg& x, const SpuReg& y, const SpuReg& c) {
    const __m128i index = _mm_xor_si128(c.v, _mm_set1_epi8(0x03));
    return vec(_mm_or_si128(_mm_shuffle_epi8(x.v, _mm_add_epi8(index, _mm_set1_epi8(0x70))), _mm_shuffle_epi8(y.v, _mm_sub_epi8(index, _mm_set1_epi8(0x10)))));
}
// Both input banks name the same bytes. pshufb already ignores bits 4 to 6.
QILIN_SPU_INLINE SpuReg shufb_same(const SpuReg& x, const SpuReg& c) {
    const __m128i index = _mm_xor_si128(c.v, _mm_set1_epi8(0x03));
    return vec(_mm_or_si128(_mm_shuffle_epi8(x.v, index), shufb_constants(c)));
}
#elif QILIN_SPU_NEON
QILIN_SPU_INLINE uint8x16_t shufb_constants(const SpuReg& c) {
    const uint8x16_t constants = {0, 0, 0, 0, 0, 0, 0xff, 0x80, 0, 0, 0, 0, 0, 0, 0, 0};
    return vqtbl1q_u8(constants, vshrq_n_u8(u8(c), 5));
}
// (tbx keeps what it had for an index of 32 or more: the constant.)
QILIN_SPU_INLINE SpuReg shufb(const SpuReg& x, const SpuReg& y, const SpuReg& c) {
    const uint8x16_t index = veorq_u8(vandq_u8(u8(c), vdupq_n_u8(0x9f)), vdupq_n_u8(0x03));
    const uint8x16x2_t both = {{u8(x), u8(y)}};
    return vec(vqtbx2q_u8(shufb_constants(c), both, index));
}
QILIN_SPU_INLINE SpuReg shufb_picks(const SpuReg& x, const SpuReg& y, const SpuReg& c) {
    const uint8x16x2_t both = {{u8(x), u8(y)}};
    return vec(vqtbl2q_u8(both, veorq_u8(u8(c), vdupq_n_u8(0x03))));
}
QILIN_SPU_INLINE SpuReg shufb_same(const SpuReg& x, const SpuReg& c) {
    const uint8x16_t index = veorq_u8(vandq_u8(u8(c), vdupq_n_u8(0x8f)), vdupq_n_u8(0x03));
    return vec(vqtbx1q_u8(shufb_constants(c), u8(x), index));
}
#else
QILIN_SPU_INLINE SpuReg shufb(const SpuReg& x, const SpuReg& y, const SpuReg& c) { return shufb_words(x, y, c); }
QILIN_SPU_INLINE SpuReg shufb_picks(const SpuReg& x, const SpuReg& y, const SpuReg& c) { return shufb_words(x, y, c); }
QILIN_SPU_INLINE SpuReg shufb_same(const SpuReg& x, const SpuReg& c) { return shufb_words(x, x, c); }
#endif

// shufb by a control the lifter knows (its four words), each byte's pick a constant: the host's own shuffle for it, which
// the compiler chooses (an interleave, a word shuffle, one byte shuffle), where the general form is a dozen instructions.
#if QILIN_SPU_HOST_VECTOR && (defined(__GNUC__) || defined(__clang__))
struct KnownShuffle {
    // Of the two operands side by side, the host byte each host byte takes; and of that result beside `constants`, likewise.
    std::array<int, 16> pick{}, keep{};
    std::array<uint8_t, 16> constants{};
    bool any_constant = false, any_pick = false;
};
constexpr KnownShuffle known_shuffle(std::array<uint32_t, 4> control) {
    KnownShuffle k;
    for (unsigned h = 0; h < 16; ++h) {
        const unsigned j = h ^ 3u;  // (SPU byte j is host byte j ^ 3)
        const uint32_t c = (control[j >> 2] >> (24 - 8 * (j & 3u))) & 0xffu;
        const int place = static_cast<int>(h);
        if (c >= 0x80u) {
            k.any_constant = true;
            k.constants[h] = static_cast<uint8_t>(c < 0xc0u ? 0x00u : c < 0xe0u ? 0xffu : 0x80u);
            k.pick[h] = place;
            k.keep[h] = 16 + place;
        } else {
            k.any_pick = true;
            k.pick[h] = static_cast<int>((c & 0x10u) + ((c & 0x0fu) ^ 3u));
            k.keep[h] = place;
        }
    }
    return k;
}
using HostBytes [[gnu::vector_size(16)]] = unsigned char;
template <uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3, size_t... h>
QILIN_SPU_INLINE SpuReg shuffle_known(const SpuReg& x, const SpuReg& y, std::index_sequence<h...>) {
    constexpr KnownShuffle k = known_shuffle({c0, c1, c2, c3});
    constexpr HostBytes constants = {k.constants[h]...};
    HostBytes result = constants;
    if constexpr (k.any_pick) {
        result = __builtin_shufflevector(reinterpret_cast<HostBytes>(x.v), reinterpret_cast<HostBytes>(y.v), k.pick[h]...);
        if constexpr (k.any_constant) result = __builtin_shufflevector(result, constants, k.keep[h]...);
    }
    SpuReg r;
    r.v = reinterpret_cast<decltype(r.v)>(result);
    return r;
}
template <uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3>
QILIN_SPU_INLINE SpuReg shuffle(const SpuReg& x, const SpuReg& y) {
    return shuffle_known<c0, c1, c2, c3>(x, y, std::make_index_sequence<16>{});
}
#else
#if QILIN_SPU_SSSE3
// (MSVC, which neither folds the general form's arithmetic on the control nor chooses a shuffle: chosen here. Whole words
// by one instruction where there is one; otherwise a byte shuffle of each operand that is picked from.)
struct KnownShuffle {
    std::array<int, 4> word{-1, -1, -1, -1};  // the word each takes, 4 to 7 the second operand's; -1 if it isn't a whole one
    alignas(16) std::array<uint8_t, 16> from_x{}, from_y{}, constants{};
    bool any_x = false, any_y = false, any_constant = false;
};
constexpr KnownShuffle known_shuffle(std::array<uint32_t, 4> control) {
    KnownShuffle k;
    for (unsigned i = 0; i < 4; ++i)
        if ((control[i] & 0xe3e3e3e3u) == 0x00010203u && ((control[i] >> 2) & 0x07070707u) == ((control[i] >> 26) & 7u) * 0x01010101u)
            k.word[i] = static_cast<int>((control[i] >> 26) & 7u);
    for (unsigned h = 0; h < 16; ++h) {
        const unsigned j = h ^ 3u;  // (SPU byte j is host byte j ^ 3)
        const uint32_t c = (control[j >> 2] >> (24 - 8 * (j & 3u))) & 0xffu;
        k.from_x[h] = k.from_y[h] = 0x80;
        if (c >= 0x80u) {
            k.any_constant = true;
            k.constants[h] = static_cast<uint8_t>(c < 0xc0u ? 0x00u : c < 0xe0u ? 0xffu : 0x80u);
        } else {
            (c & 0x10u ? k.any_y : k.any_x) = true;
            (c & 0x10u ? k.from_y : k.from_x)[h] = static_cast<uint8_t>((c & 0x0fu) ^ 3u);
        }
    }
    return k;
}
template <uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3>
inline constexpr KnownShuffle kKnownShuffle = known_shuffle({c0, c1, c2, c3});
template <uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3>
QILIN_SPU_INLINE SpuReg shuffle(const SpuReg& x, const SpuReg& y) {
    constexpr std::array<int, 4> w = kKnownShuffle<c0, c1, c2, c3>.word;
    constexpr bool words_only = w[0] >= 0 && w[1] >= 0 && w[2] >= 0 && w[3] >= 0;
    constexpr int order = words_only ? (w[0] & 3) | (w[1] & 3) << 2 | (w[2] & 3) << 4 | (w[3] & 3) << 6 : 0;
    constexpr int sides = words_only ? (w[0] >> 2) | (w[1] >> 2) << 1 | (w[2] >> 2) << 2 | (w[3] >> 2) << 3 : 0;  // (a bit where the second's)
    if constexpr (words_only && sides == 0) return vec(_mm_shuffle_epi32(x.v, order));
    else if constexpr (words_only && sides == 15) return vec(_mm_shuffle_epi32(y.v, order));
    else if constexpr (words_only && sides == 12) return vec(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(x.v), _mm_castsi128_ps(y.v), order)));
    else if constexpr (words_only && sides == 3) return vec(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(y.v), _mm_castsi128_ps(x.v), order)));
    else if constexpr (words_only && sides == 10 && order == _MM_SHUFFLE(1, 1, 0, 0)) return vec(_mm_unpacklo_epi32(x.v, y.v));
    else if constexpr (words_only && sides == 10 && order == _MM_SHUFFLE(3, 3, 2, 2)) return vec(_mm_unpackhi_epi32(x.v, y.v));
    else {
        const KnownShuffle& k = kKnownShuffle<c0, c1, c2, c3>;
        const auto bytes_of = [](const std::array<uint8_t, 16>& a) { return _mm_load_si128(reinterpret_cast<const __m128i*>(a.data())); };
        __m128i r = _mm_setzero_si128();
        if constexpr (kKnownShuffle<c0, c1, c2, c3>.any_x) r = _mm_shuffle_epi8(x.v, bytes_of(k.from_x));
        if constexpr (kKnownShuffle<c0, c1, c2, c3>.any_y) {
            const __m128i second = _mm_shuffle_epi8(y.v, bytes_of(k.from_y));
            r = kKnownShuffle<c0, c1, c2, c3>.any_x ? _mm_or_si128(r, second) : second;
        }
        if constexpr (kKnownShuffle<c0, c1, c2, c3>.any_constant) r = _mm_or_si128(r, bytes_of(k.constants));
        return vec(r);
    }
}
#else
template <uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3>
QILIN_SPU_INLINE SpuReg shuffle(const SpuReg& x, const SpuReg& y) {
    return shufb(x, y, quad(c0, c1, c2, c3));
}
#endif
#endif

// ---- shifts and rotates of elements ----
// The count is each element's own in the register forms (`n` is then that register). NEON's shifts take a count per
// lane, a negative one shifting right, and give zero (or the sign) for one past the lane's width, as the SPU's do.
#if QILIN_SPU_NEON
QILIN_SPU_INLINE int16x8_t counts16(const SpuReg& n, int16_t mask) { return vandq_s16(s16(n), vdupq_n_s16(mask)); }
QILIN_SPU_INLINE int32x4_t counts32(const SpuReg& n, int32_t mask) { return vandq_s32(s32(n), vdupq_n_s32(mask)); }
// (rothm and the like: the negative of the count.)
QILIN_SPU_INLINE int16x8_t down16(const SpuReg& n, int16_t mask) { return vnegq_s16(vandq_s16(vnegq_s16(s16(n)), vdupq_n_s16(mask))); }
QILIN_SPU_INLINE int32x4_t down32(const SpuReg& n, int32_t mask) { return vnegq_s32(vandq_s32(vnegq_s32(s32(n)), vdupq_n_s32(mask))); }
// A rotate: the shift left by `by` and the one right by width - by.
QILIN_SPU_INLINE uint16x8_t rotate16(uint16x8_t x, int16x8_t by) { return vorrq_u16(vshlq_u16(x, by), vshlq_u16(x, vsubq_s16(by, vdupq_n_s16(16)))); }
QILIN_SPU_INLINE uint32x4_t rotate32(uint32x4_t x, int32x4_t by) { return vorrq_u32(vshlq_u32(x, by), vshlq_u32(x, vsubq_s32(by, vdupq_n_s32(32)))); }
#endif
QILIN_SPU_INLINE SpuReg shlh(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(vshlq_u16(u16(x), counts16(n, 0x1f)));
#else
    return halves(x, n, [](uint32_t p, uint32_t c) { return (c & 0x1fu) > 15 ? 0u : p << (c & 0x1fu); });
#endif
}
QILIN_SPU_INLINE SpuReg shl(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(vshlq_u32(x.v, counts32(n, 0x3f)));
#else
    return words(x, n, [](uint32_t p, uint32_t c) { return (c & 0x3fu) > 31 ? 0u : p << (c & 0x3fu); });
#endif
}
QILIN_SPU_INLINE SpuReg roth(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(rotate16(u16(x), counts16(n, 0xf)));
#else
    return halves(x, n, [](uint32_t p, uint32_t c) {
        const uint32_t by = c & 0xfu;
        return by ? (p << by) | ((p & 0xffffu) >> (16 - by)) : p;
    });
#endif
}
QILIN_SPU_INLINE SpuReg rot(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(rotate32(x.v, counts32(n, 0x1f)));
#else
    return words(x, n, [](uint32_t p, uint32_t c) { return std::rotl(p, static_cast<int>(c & 0x1fu)); });
#endif
}
// rothm, rotm: a logical shift right by the negative of the count. rotmah, rotma: an arithmetic one.
QILIN_SPU_INLINE SpuReg rothm(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(vshlq_u16(u16(x), down16(n, 0x1f)));
#else
    return halves(x, n, [](uint32_t p, uint32_t c) {
        const uint32_t by = (0u - c) & 0x1fu;
        return by > 15 ? 0u : p >> by;
    });
#endif
}
QILIN_SPU_INLINE SpuReg rotm(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(vshlq_u32(x.v, down32(n, 0x3f)));
#else
    return words(x, n, [](uint32_t p, uint32_t c) {
        const uint32_t by = (0u - c) & 0x3fu;
        return by > 31 ? 0u : p >> by;
    });
#endif
}
QILIN_SPU_INLINE SpuReg rotmah(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(vshlq_s16(s16(x), down16(n, 0x1f)));
#else
    return halves(x, n, [](uint32_t p, uint32_t c) {
        const uint32_t by = (0u - c) & 0x1fu;
        return static_cast<uint32_t>(static_cast<int32_t>(sext16(p)) >> (by > 15 ? 15 : by));
    });
#endif
}
QILIN_SPU_INLINE SpuReg rotma(const SpuReg& x, const SpuReg& n) {
#if QILIN_SPU_NEON
    return vec(vshlq_s32(s32(x), down32(n, 0x3f)));
#else
    return words(x, n, [](uint32_t p, uint32_t c) {
        const uint32_t by = (0u - c) & 0x3fu;
        return static_cast<uint32_t>(static_cast<int32_t>(p) >> (by > 31 ? 31 : by));
    });
#endif
}
// The immediate forms: one count `c` (the instruction's field) for every element, so a shift of the whole vector. The
// host's shifts give zero (or the sign) for a count past the element's width, as the SPU's do. (NEON: the register
// forms with the count in every lane, which the compiler makes its shifts by an immediate.)
#if QILIN_SPU_SSE2
QILIN_SPU_INLINE __m128i shift_count(uint32_t c) { return _mm_cvtsi32_si128(static_cast<int>(c)); }
#endif
QILIN_SPU_INLINE SpuReg shlhi(const SpuReg& x, uint32_t c) {
    QILIN_SPU_VECTOR(shlh(x, splat((c & 0xffffu) * 0x10001u)), vec(_mm_sll_epi16(x.v, shift_count(c & 0x1fu))), shlh(x, splat((c & 0x1fu) * 0x10001u)));
}
QILIN_SPU_INLINE SpuReg shli(const SpuReg& x, uint32_t c) { QILIN_SPU_VECTOR(shl(x, splat(c)), vec(_mm_sll_epi32(x.v, shift_count(c & 0x3fu))), shl(x, splat(c))); }
QILIN_SPU_INLINE SpuReg rothi(const SpuReg& x, uint32_t c) {
    QILIN_SPU_VECTOR(roth(x, splat((c & 0xffffu) * 0x10001u)), vec(_mm_or_si128(_mm_sll_epi16(x.v, shift_count(c & 0xfu)), _mm_srl_epi16(x.v, shift_count(16 - (c & 0xfu))))),
                     roth(x, splat((c & 0xfu) * 0x10001u)));
}
QILIN_SPU_INLINE SpuReg roti(const SpuReg& x, uint32_t c) {
    QILIN_SPU_VECTOR(rot(x, splat(c)), vec(_mm_or_si128(_mm_sll_epi32(x.v, shift_count(c & 0x1fu)), _mm_srl_epi32(x.v, shift_count(32 - (c & 0x1fu))))), rot(x, splat(c)));
}
QILIN_SPU_INLINE SpuReg rothmi(const SpuReg& x, uint32_t c) {
    QILIN_SPU_VECTOR(rothm(x, splat((c & 0xffffu) * 0x10001u)), vec(_mm_srl_epi16(x.v, shift_count((0u - c) & 0x1fu))), vec(vshlq_u16(u16(x), vdupq_n_s16(static_cast<int16_t>(-static_cast<int>((0u - c) & 0x1fu))))));
}
QILIN_SPU_INLINE SpuReg rotmi(const SpuReg& x, uint32_t c) {
    QILIN_SPU_VECTOR(rotm(x, splat(c)), vec(_mm_srl_epi32(x.v, shift_count((0u - c) & 0x3fu))), vec(vshlq_u32(x.v, vdupq_n_s32(-static_cast<int32_t>((0u - c) & 0x3fu)))));
}
QILIN_SPU_INLINE SpuReg rotmahi(const SpuReg& x, uint32_t c) {
    QILIN_SPU_VECTOR(rotmah(x, splat((c & 0xffffu) * 0x10001u)), vec(_mm_sra_epi16(x.v, shift_count((0u - c) & 0x1fu))),
                     vec(vshlq_s16(s16(x), vdupq_n_s16(static_cast<int16_t>(-static_cast<int>((0u - c) & 0x1fu))))));
}
QILIN_SPU_INLINE SpuReg rotmai(const SpuReg& x, uint32_t c) {
    QILIN_SPU_VECTOR(rotma(x, splat(c)), vec(_mm_sra_epi32(x.v, shift_count((0u - c) & 0x3fu))), vec(vshlq_s32(s32(x), vdupq_n_s32(-static_cast<int32_t>((0u - c) & 0x3fu)))));
}

// ---- shifts and rotates of the whole register ----
// Left by bits (0 to 7), with what leaves the top lost (shift) or brought round (rotate): each word shifted, with the
// top bits of the word after it (word 0 is the most significant).
QILIN_SPU_INLINE SpuReg shift_left_bits(const SpuReg& x, unsigned bits, bool rotate) {
#if QILIN_SPU_SSE2
    const __m128i next = rotate ? _mm_shuffle_epi32(x.v, _MM_SHUFFLE(0, 3, 2, 1)) : _mm_srli_si128(x.v, 4);
    return vec(_mm_or_si128(_mm_sll_epi32(x.v, shift_count(bits)), _mm_srl_epi32(next, shift_count(32 - bits))));
#elif QILIN_SPU_NEON
    const uint32x4_t next = vextq_u32(x.v, rotate ? x.v : vdupq_n_u32(0), 1);
    const int by = static_cast<int>(bits);
    return vec(vorrq_u32(vshlq_u32(x.v, vdupq_n_s32(by)), vshlq_u32(next, vdupq_n_s32(by - 32))));
#else
    if (bits == 0) return x;
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t next = i < 3 ? x.w[i + 1] : (rotate ? x.w[0] : 0u);
        r.w[i] = (x.w[i] << bits) | (next >> (32 - bits));
    }
    return r;
#endif
}
QILIN_SPU_INLINE SpuReg shift_right_bits(const SpuReg& x, unsigned bits) {
#if QILIN_SPU_SSE2
    return vec(_mm_or_si128(_mm_srl_epi32(x.v, shift_count(bits)), _mm_sll_epi32(_mm_slli_si128(x.v, 4), shift_count(32 - bits))));
#elif QILIN_SPU_NEON
    const int by = static_cast<int>(bits);
    return vec(vorrq_u32(vshlq_u32(x.v, vdupq_n_s32(-by)), vshlq_u32(vextq_u32(vdupq_n_u32(0), x.v, 3), vdupq_n_s32(32 - by))));
#else
    if (bits == 0) return x;
    SpuReg r;
    for (unsigned i = 0; i < 4; ++i) r.w[i] = (x.w[i] >> bits) | (i > 0 ? x.w[i - 1] << (32 - bits) : 0u);
    return r;
#endif
}
// The register as a 128-bit number, its first byte the most significant, and its shifts by 0 to 127 bits.
struct SpuQuad {
    uint64_t hi, lo;
};
QILIN_SPU_INLINE SpuQuad as_quad(const SpuReg& x) { return {(uint64_t{x.w[0]} << 32) | x.w[1], (uint64_t{x.w[2]} << 32) | x.w[3]}; }
QILIN_SPU_INLINE SpuReg from_quad(SpuQuad q) {
    return {{static_cast<uint32_t>(q.hi >> 32), static_cast<uint32_t>(q.hi), static_cast<uint32_t>(q.lo >> 32), static_cast<uint32_t>(q.lo)}};
}
QILIN_SPU_INLINE SpuQuad quad_left(SpuQuad q, unsigned bits) {
    if (bits == 0) return q;
    if (bits >= 64) return {q.lo << (bits - 64), 0};
    return {(q.hi << bits) | (q.lo >> (64 - bits)), q.lo << bits};
}
QILIN_SPU_INLINE SpuQuad quad_right(SpuQuad q, unsigned bits) {
    if (bits == 0) return q;
    if (bits >= 64) return {0, q.hi >> (bits - 64)};
    return {q.hi >> bits, (q.lo >> bits) | (q.hi << (64 - bits))};
}
#if QILIN_SPU_SSSE3 || QILIN_SPU_NEON
// The host's shuffles for the whole-register byte shifts, by count: [0] rotates left, [1] shifts left, [2] shifts right
// (SPU byte j is host byte j ^ 3; 0x80 makes a zero, for pshufb and NEON's tbl alike).
struct alignas(16) SpuShuffle {
    uint8_t index[16];
};
inline constexpr auto kByteShifts = [] {
    std::array<std::array<SpuShuffle, 32>, 3> t{};
    for (int n = 0; n < 32; ++n)
        for (int h = 0; h < 16; ++h) {
            const int j = h ^ 3, rotated = (j + n) & 15, left = j + n, right = j - n;
            t[0][static_cast<size_t>(n)].index[h] = static_cast<uint8_t>(rotated ^ 3);
            t[1][static_cast<size_t>(n)].index[h] = static_cast<uint8_t>(left > 15 ? 0x80 : left ^ 3);
            t[2][static_cast<size_t>(n)].index[h] = static_cast<uint8_t>(right < 0 ? 0x80 : right ^ 3);
        }
    return t;
}();
QILIN_SPU_INLINE SpuReg shuffle_bytes(const SpuReg& x, unsigned table, unsigned count) {
#if QILIN_SPU_SSSE3
    return vec(_mm_shuffle_epi8(x.v, _mm_load_si128(reinterpret_cast<const __m128i*>(kByteShifts[table][count].index))));
#else
    return vec(vqtbl1q_u8(u8(x), vld1q_u8(kByteShifts[table][count].index)));
#endif
}
// Left by bytes: 16 or more leaves nothing of a shift; a rotate's count is 0 to 15. Right by bytes: a shift, 0 to 31.
QILIN_SPU_INLINE SpuReg shift_left_bytes(const SpuReg& x, unsigned count, bool rotate) { return shuffle_bytes(x, rotate ? 0 : 1, count & 31u); }
QILIN_SPU_INLINE SpuReg shift_right_bytes(const SpuReg& x, unsigned count) { return shuffle_bytes(x, 2, count & 31u); }
#else
// Left by bytes: 16 or more leaves nothing of a shift; a rotate's count is 0 to 15. Right by bytes: a shift, 0 to 31.
QILIN_SPU_BULKY SpuReg shift_left_bytes(const SpuReg& x, unsigned count, bool rotate) {
    if (rotate) {
        const unsigned bits = 8 * (count & 15u);
        if (bits == 0) return x;
        const SpuQuad left = quad_left(as_quad(x), bits), right = quad_right(as_quad(x), 128 - bits);
        return from_quad({left.hi | right.hi, left.lo | right.lo});
    }
    return count >= 16 ? SpuReg{} : from_quad(quad_left(as_quad(x), 8 * count));
}
QILIN_SPU_BULKY SpuReg shift_right_bytes(const SpuReg& x, unsigned count) { return count >= 16 ? SpuReg{} : from_quad(quad_right(as_quad(x), 8 * count)); }
#endif
QILIN_SPU_INLINE SpuReg shlqbi(const SpuReg& x, uint32_t n) { return shift_left_bits(x, n & 7u, false); }
QILIN_SPU_INLINE SpuReg shlqby(const SpuReg& x, uint32_t n) { return shift_left_bytes(x, n & 0x1fu, false); }
QILIN_SPU_INLINE SpuReg shlqbybi(const SpuReg& x, uint32_t n) { return shift_left_bytes(x, (n >> 3) & 0x1fu, false); }
QILIN_SPU_INLINE SpuReg rotqbi(const SpuReg& x, uint32_t n) { return shift_left_bits(x, n & 7u, true); }
QILIN_SPU_INLINE SpuReg rotqby(const SpuReg& x, uint32_t n) { return shift_left_bytes(x, n & 0xfu, true); }
QILIN_SPU_INLINE SpuReg rotqbybi(const SpuReg& x, uint32_t n) { return shift_left_bytes(x, (n >> 3) & 0xfu, true); }
QILIN_SPU_INLINE SpuReg rotqmbi(const SpuReg& x, uint32_t n) { return shift_right_bits(x, (0u - n) & 7u); }
QILIN_SPU_INLINE SpuReg rotqmby(const SpuReg& x, uint32_t n) { return shift_right_bytes(x, (0u - n) & 0x1fu); }
QILIN_SPU_INLINE SpuReg rotqmbybi(const SpuReg& x, uint32_t n) { return shift_right_bytes(x, (0u - (n >> 3)) & 0x1fu); }
// The preferred word of `rotqby(load(ls, a), a)`, a quadword loaded and turned to put the word at `a` first (a pointer
// followed): the word at `a`, wrapping within its quadword. One load when `a` is a word's, without waiting for the
// shuffle; lifted code has it so (spu_lift.cpp).
QILIN_SPU_INLINE uint32_t word_at(const uint8_t* ls, uint32_t a) {
    if ((a & 3u) == 0) [[likely]]
        return ls_word(ls, a & 0x3fffcu);
    return rotqby(load(ls, a), a).w[0];
}

// ---- loops the host does ----
// Whether they are (spu_loops.hpp has the others): QILIN_SPU_LOOPS=0 in the environment leaves them to the lifted code.
inline bool g_loops_on = [] {
    const char* const text = std::getenv("QILIN_SPU_LOOPS");
    return !(text && std::strcmp(text, "0") == 0);
}();
// A lifted loop stores `value` at to + 16 * i for a halfword i that goes on by one and stays below a count, the preferred
// halfword (the first word's second) of the quadword at `count_at` turned by `turn` bytes, which it reads every time. With i's next value in
// `i`: fills in all but the last of those left, and says how many. None where that could be told from the loop's own: the
// memory wraps, or the count lies in it.
QILIN_SPU_NOINLINE inline uint32_t fill_ahead(uint8_t* ls, uint32_t to, const SpuReg& i, const SpuReg& value, uint32_t count_at, uint32_t turn) {
    const uint32_t count = rotqby(load(ls, count_at), turn).w[0] & 0xffffu, next = i.w[0] & 0xffffu;
    if (count < next + 2 || !g_loops_on) return 0;
    const uint32_t n = count - next - 1, from = (to + 16 * next) & 0x3fff0u, bytes = 16 * n, count_quad = count_at & 0x3fff0u;
    if (bytes > kSpuLocalStore - from || (count_quad >= from && count_quad < from + bytes)) return 0;
    uint8_t* const p = ls + from;
    const uint32_t w = value.w[0];
    if (w == (w & 0xffu) * 0x01010101u && w == value.w[1] && w == value.w[2] && w == value.w[3]) {
        std::memset(p, static_cast<int>(w & 0xffu), bytes);
        return n;
    }
    const SpuReg v = value;
    for (uint32_t at = 0; at < bytes; at += 16) std::memcpy(p + at, &v, 16);
    return n;
}

// The rounds a loop has left whose counter goes down by `step` a round and that goes on while it isn't 0 (`to_zero`), or
// while it is at least `step`. 0 if that is never, or later than here.
QILIN_SPU_INLINE uint32_t rounds_down(uint32_t counter, uint32_t step, bool to_zero) { return to_zero && counter % step ? 0 : counter / step; }
// A lifted loop stores `value` at `to` and on, a quadword a round: does all but the last of the rounds left, and says how
// many (none where few are left, or the memory wraps).
QILIN_SPU_NOINLINE inline uint32_t fill_quads(uint8_t* ls, uint32_t to, const SpuReg& value, uint32_t rounds) {
    const uint32_t n = rounds - 1;
    to &= 0x3fff0u;
    if (!g_loops_on || n > (kSpuLocalStore - to) / 16) return 0;
    const SpuReg v = value;
    uint8_t* const p = ls + to;
    if ((v.w[0] | v.w[1] | v.w[2] | v.w[3]) == 0) std::memset(p, 0, 16 * size_t{n});
    else for (uint32_t i = 0; i < n; ++i) std::memcpy(p + 16 * i, &v, 16);
    return n;
}
// One that copies: from `from` to `to`, a quadword a round. (None where one runs into the other.)
QILIN_SPU_NOINLINE inline uint32_t copy_quads(uint8_t* ls, uint32_t to, uint32_t from, uint32_t rounds) {
    const uint32_t n = rounds - 1;
    to &= 0x3fff0u, from &= 0x3fff0u;
    if (!g_loops_on || n > (kSpuLocalStore - to) / 16 || n > (kSpuLocalStore - from) / 16 || (to < from + 16 * n && from < to + 16 * n)) return 0;
    std::memcpy(ls + to, ls + from, 16 * size_t{n});
    return n;
}
// One that copies what lies askew: each quadword from two neighbours, by the shuffle `control`.
QILIN_SPU_NOINLINE inline uint32_t copy_askew(uint8_t* ls, uint32_t to, uint32_t from, const SpuReg& control, uint32_t rounds) {
    const uint32_t n = rounds - 1;
    to &= 0x3fff0u, from &= 0x3fff0u;
    if (!g_loops_on || n > (kSpuLocalStore - to) / 16 || n >= (kSpuLocalStore - from) / 16 || (to < from + 16 * n + 16 && from < to + 16 * n)) return 0;
    const SpuReg by = control;
    SpuReg before = load(ls, from);
    for (uint32_t i = 0; i < n; ++i) {
        const SpuReg after = load(ls, from + 16 * i + 16);
        store(ls, to + 16 * i, shufb(before, after, by));
        before = after;
    }
    return n;
}

// ---- compares: all ones where true ----
QILIN_SPU_INLINE SpuReg ceq(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p == q ? 0xffffffffu : 0u; }), vec(_mm_cmpeq_epi32(x.v, y.v)), vec(vceqq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg cgt(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return static_cast<int32_t>(p) > static_cast<int32_t>(q) ? 0xffffffffu : 0u; }),
                     vec(_mm_cmpgt_epi32(x.v, y.v)), vec(vcgtq_s32(s32(x), s32(y))));
}
QILIN_SPU_INLINE SpuReg clgt(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(words(x, y, [](uint32_t p, uint32_t q) { return p > q ? 0xffffffffu : 0u; }), vec(_mm_cmpgt_epi32(flip32(x.v), flip32(y.v))), vec(vcgtq_u32(x.v, y.v)));
}
QILIN_SPU_INLINE SpuReg ceqh(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(halves(x, y, [](uint32_t p, uint32_t q) { return p == q ? 0xffffu : 0u; }), vec(_mm_cmpeq_epi16(x.v, y.v)), vec(vceqq_u16(u16(x), u16(y))));
}
QILIN_SPU_INLINE SpuReg cgth(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(halves(x, y, [](uint32_t p, uint32_t q) { return static_cast<int16_t>(p) > static_cast<int16_t>(q) ? 0xffffu : 0u; }),
                     vec(_mm_cmpgt_epi16(x.v, y.v)), vec(vcgtq_s16(s16(x), s16(y))));
}
QILIN_SPU_INLINE SpuReg clgth(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(halves(x, y, [](uint32_t p, uint32_t q) { return p > q ? 0xffffu : 0u; }),
                     vec(_mm_cmpgt_epi16(flip(x.v, static_cast<int>(0x80008000u)), flip(y.v, static_cast<int>(0x80008000u)))), vec(vcgtq_u16(u16(x), u16(y))));
}
QILIN_SPU_INLINE SpuReg ceqb(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(bytes(x, y, [](uint32_t p, uint32_t q) { return p == q ? 0xffu : 0u; }), vec(_mm_cmpeq_epi8(x.v, y.v)), vec(vceqq_u8(u8(x), u8(y))));
}
QILIN_SPU_INLINE SpuReg cgtb(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(bytes(x, y, [](uint32_t p, uint32_t q) { return static_cast<int8_t>(p) > static_cast<int8_t>(q) ? 0xffu : 0u; }), vec(_mm_cmpgt_epi8(x.v, y.v)),
                     vec(vcgtq_s8(s8(x), s8(y))));
}
QILIN_SPU_INLINE SpuReg clgtb(const SpuReg& x, const SpuReg& y) {
    QILIN_SPU_VECTOR(bytes(x, y, [](uint32_t p, uint32_t q) { return p > q ? 0xffu : 0u; }),
                     vec(_mm_cmpgt_epi8(flip(x.v, static_cast<int>(0x80808080u)), flip(y.v, static_cast<int>(0x80808080u)))), vec(vcgtq_u8(u8(x), u8(y))));
}

// ---- masks for inserting one element with shufb (cbd, chd, cwd, cdd and their indexed forms) ----
// The mask takes every byte from the second operand, but for the element at `address`'s place in a quadword, taken from
// the first's preferred slot. (Of a table: by the element's size and the address's last four bits.)
inline constexpr auto kInsertionMasks = [] {
    std::array<std::array<std::array<uint32_t, 4>, 16>, 4> masks{};
    for (unsigned k = 0; k < 4; ++k)
        for (unsigned address = 0; address < 16; ++address) {
            std::array<uint32_t, 4>& r = masks[k][address];
            r = {0x10111213u, 0x14151617u, 0x18191a1bu, 0x1c1d1e1fu};
            const unsigned size = 1u << k, at = address & ~(size - 1);
            for (unsigned i = 0; i < size; ++i) {
                const unsigned b = at + i, shift = 24 - 8 * (b & 3), value = size == 8 ? i : 4 - size + i;
                r[b >> 2] = (r[b >> 2] & ~(0xffu << shift)) | (value << shift);
            }
        }
    return masks;
}();
QILIN_SPU_INLINE SpuReg insertion_mask(uint32_t address, unsigned size) {
    const std::array<uint32_t, 4>& m = kInsertionMasks[size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3][address & 0xfu];
#if QILIN_SPU_SSE2
    return vec(_mm_loadu_si128(reinterpret_cast<const __m128i*>(m.data())));
#elif QILIN_SPU_NEON
    return vec(vld1q_u32(m.data()));
#else
    return {{m[0], m[1], m[2], m[3]}};
#endif
}

// shufb by such a mask, known by the lifter to be one: `value`'s preferred element put into `quad` at `address`'s place. The
// element in every place, and a select by a table's mask, where a shufb by any control is a dozen instructions.
// (insertion_select is worked out where the cbd or its like stands, whose address registers may change before the shufb.)
inline constexpr auto kInsertionSelects = [] {
    std::array<std::array<std::array<uint32_t, 4>, 16>, 4> selects{};
    for (unsigned k = 0; k < 4; ++k)
        for (unsigned address = 0; address < 16; ++address)
            for (unsigned b = 0; b < 16; ++b)
                if (b >> k == address >> k) selects[k][address][b >> 2] |= 0xffu << (24 - 8 * (b & 3));
    return selects;
}();
QILIN_SPU_INLINE SpuReg insertion_select(uint32_t address, unsigned size) {
    const std::array<uint32_t, 4>& m = kInsertionSelects[size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3][address & 0xfu];
#if QILIN_SPU_SSE2
    return vec(_mm_loadu_si128(reinterpret_cast<const __m128i*>(m.data())));
#elif QILIN_SPU_NEON
    return vec(vld1q_u32(m.data()));
#else
    return {{m[0], m[1], m[2], m[3]}};
#endif
}
template <unsigned size>
QILIN_SPU_INLINE SpuReg every_element(const SpuReg& value) {
    static_assert(size == 1 || size == 2 || size == 4 || size == 8);
#if QILIN_SPU_SSE2
    if constexpr (size == 8) return vec(_mm_shuffle_epi32(value.v, _MM_SHUFFLE(1, 0, 1, 0)));
    else if constexpr (size == 4) return vec(_mm_shuffle_epi32(value.v, 0));
    else if constexpr (size == 2) return vec(_mm_shuffle_epi32(_mm_shufflelo_epi16(value.v, 0), 0));
#if QILIN_SPU_SSSE3
    else return vec(_mm_shuffle_epi8(value.v, _mm_setzero_si128()));
#else
    else return splat((value.w[0] & 0xffu) * 0x01010101u);
#endif
#elif QILIN_SPU_NEON
    if constexpr (size == 8) return vec(vreinterpretq_u32_u64(vdupq_laneq_u64(vreinterpretq_u64_u32(value.v), 0)));
    else if constexpr (size == 4) return vec(vdupq_laneq_u32(value.v, 0));
    else if constexpr (size == 2) return vec(vdupq_laneq_u16(u16(value), 0));
    else return vec(vdupq_laneq_u8(u8(value), 0));
#else
    if constexpr (size == 8) return {{value.w[0], value.w[1], value.w[0], value.w[1]}};
    else if constexpr (size == 4) return splat(value.w[0]);
    else if constexpr (size == 2) return splat((value.w[0] & 0xffffu) * 0x10001u);
    else return splat((value.w[0] & 0xffu) * 0x01010101u);
#endif
}
template <unsigned size>
QILIN_SPU_INLINE SpuReg insert(const SpuReg& value, const SpuReg& quadword, const SpuReg& select) {
#if QILIN_SPU_SSE2 && defined(__SSE4_1__)
    return vec(_mm_blendv_epi8(quadword.v, every_element<size>(value).v, select.v));
#else
    return selb(quadword, every_element<size>(value), select);
#endif
}

#undef QILIN_SPU_VECTOR

// Whether this host can run what the helpers were built to use (SSSE3, where QILIN_SPU_SSSE3 is set without the
// compiler having been told the host has it): the runtime asks before the first SPU program runs.
inline bool host_has_ssse3() {
#if QILIN_SPU_SSE2 && defined(_WIN32)
    int info[4];
    __cpuid(info, 1);
    return (info[2] & (1 << 9)) != 0;
#elif QILIN_SPU_SSE2
    unsigned a = 0, b = 0, c = 0, d = 0;
    return __get_cpuid(1, &a, &b, &c, &d) && (c & (1u << 9)) != 0;
#else
    return true;
#endif
}

}  // namespace spu

}  // namespace qilin::rt
