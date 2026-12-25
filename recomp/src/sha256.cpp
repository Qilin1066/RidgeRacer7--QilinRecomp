#include "sha256.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

// The processor's own SHA-256 instructions, where it has them (looked for as the program runs: every x86-64 since Zen and
// Ice Lake, every ARM64 but a few boards such as the Raspberry Pi 4); the plain rounds below do the work elsewhere.
#if defined(__x86_64__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#define QILIN_SHA_X86 1
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define QILIN_SHA_TARGET
#else
#include <cpuid.h>
#define QILIN_SHA_TARGET [[gnu::target("sha,sse4.1,ssse3")]]
#endif
#elif defined(_M_ARM64) || (defined(__aarch64__) && (defined(__ARM_FEATURE_SHA2) || !defined(__clang__) || __clang_major__ >= 16))
#define QILIN_SHA_ARM 1
#include <arm_neon.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__linux__)
#include <sys/auxv.h>
#endif
#if defined(_MSC_VER) || defined(__ARM_FEATURE_SHA2)
#define QILIN_SHA_TARGET
#elif defined(__clang__)
#define QILIN_SHA_TARGET [[gnu::target("sha2")]]
#else
#define QILIN_SHA_TARGET [[gnu::target("+crypto")]]
#endif
#endif

namespace qilin {

namespace {

alignas(16) constexpr uint32_t kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

void compress(std::array<uint32_t, 8>& h, const uint8_t* block) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = uint32_t(block[4 * i]) << 24 | uint32_t(block[4 * i + 1]) << 16 |
               uint32_t(block[4 * i + 2]) << 8 | uint32_t(block[4 * i + 3]);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t t1 = k + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) +
                            kRound[i] + w[i];
        const uint32_t t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    const uint32_t v[8] = {a, b, c, d, e, f, g, k};
    for (int i = 0; i < 8; ++i) h[i] += v[i];
}

void compress_plain(std::array<uint32_t, 8>& h, const uint8_t* data, size_t blocks) {
    for (; blocks; --blocks, data += 64) compress(h, data);
}

#if defined(QILIN_SHA_X86)

QILIN_SHA_TARGET void compress_fast(std::array<uint32_t, 8>& h, const uint8_t* data, size_t blocks) {
    const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0bll, 0x0405060700010203ll);
    // The instructions keep the eight words as (a b e f) and (c d g h), the first in the highest lane.
    const __m128i abcd = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(h.data())), 0xB1);      // b a d c
    const __m128i efgh = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(h.data() + 4)), 0x1B);  // h g f e
    __m128i abef = _mm_alignr_epi8(abcd, efgh, 8), cdgh = _mm_blend_epi16(efgh, abcd, 0xF0);
    for (; blocks; --blocks, data += 64) {
        const __m128i abef_before = abef, cdgh_before = cdgh;
        __m128i w[4];
        for (int i = 0; i < 4; ++i) w[i] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 16 * i)), swap);
        for (int i = 0; i < 16; ++i) {
            __m128i& now = w[i & 3];
            if (i >= 4) {
                // w[t] = s1(w[t-2]) + w[t-7] + s0(w[t-15]) + w[t-16], four at a time.
                const __m128i &back3 = w[(i + 1) & 3], &back2 = w[(i + 2) & 3], &back1 = w[(i + 3) & 3];
                now = _mm_sha256msg2_epu32(_mm_add_epi32(_mm_sha256msg1_epu32(now, back3), _mm_alignr_epi8(back1, back2, 4)), back1);
            }
            const __m128i sum = _mm_add_epi32(now, _mm_load_si128(reinterpret_cast<const __m128i*>(kRound + 4 * i)));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, sum);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(sum, 0x0E));
        }
        abef = _mm_add_epi32(abef, abef_before);
        cdgh = _mm_add_epi32(cdgh, cdgh_before);
    }
    const __m128i feba = _mm_shuffle_epi32(abef, 0x1B), dchg = _mm_shuffle_epi32(cdgh, 0xB1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h.data()), _mm_blend_epi16(feba, dchg, 0xF0));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h.data() + 4), _mm_alignr_epi8(dchg, feba, 8));
}

bool has_fast() {
#if defined(_MSC_VER) && !defined(__clang__)
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    const unsigned ecx = static_cast<unsigned>(r[2]);
    __cpuidex(r, 7, 0);
    const unsigned ebx = static_cast<unsigned>(r[1]);
#else
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
    unsigned ecx7 = 0;
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx7, &edx)) return false;
#endif
    return (ebx >> 29 & 1) && (ecx >> 19 & 1) && (ecx >> 9 & 1);  // SHA, SSE4.1, SSSE3
}

#elif defined(QILIN_SHA_ARM)

QILIN_SHA_TARGET void compress_fast(std::array<uint32_t, 8>& h, const uint8_t* data, size_t blocks) {
    uint32x4_t abcd = vld1q_u32(h.data()), efgh = vld1q_u32(h.data() + 4);
    for (; blocks; --blocks, data += 64) {
        const uint32x4_t abcd_before = abcd, efgh_before = efgh;
        uint32x4_t w[4];
        for (int i = 0; i < 4; ++i) w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16 * i)));
        for (int i = 0; i < 16; ++i) {
            uint32x4_t& now = w[i & 3];
            if (i >= 4) now = vsha256su1q_u32(vsha256su0q_u32(now, w[(i + 1) & 3]), w[(i + 2) & 3], w[(i + 3) & 3]);
            const uint32x4_t sum = vaddq_u32(now, vld1q_u32(kRound + 4 * i)), first = abcd;
            abcd = vsha256hq_u32(abcd, efgh, sum);
            efgh = vsha256h2q_u32(efgh, first, sum);
        }
        abcd = vaddq_u32(abcd, abcd_before);
        efgh = vaddq_u32(efgh, efgh_before);
    }
    vst1q_u32(h.data(), abcd);
    vst1q_u32(h.data() + 4, efgh);
}

bool has_fast() {
#if defined(_WIN32)
    return IsProcessorFeaturePresent(30) != 0;  // PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE
#elif defined(__linux__)
    return (getauxval(AT_HWCAP) & (1ul << 6)) != 0;  // HWCAP_SHA2
#elif defined(__ARM_FEATURE_SHA2)
    return true;  // (every ARM64 Mac)
#else
    return false;
#endif
}

#endif

using Compress = void (*)(std::array<uint32_t, 8>&, const uint8_t*, size_t);

Compress pick_compress() {
#if defined(QILIN_SHA_X86) || defined(QILIN_SHA_ARM)
    if (has_fast()) return compress_fast;
#endif
    return compress_plain;
}

void compress_blocks(std::array<uint32_t, 8>& h, const uint8_t* data, size_t blocks) {
    static const Compress best = pick_compress();
    best(h, data, blocks);
}

}  // namespace

void Sha256::update(std::span<const uint8_t> data) {
    if (data.empty()) return;
    const size_t held = static_cast<size_t>(size_ % 64);
    size_ += data.size();
    if (held) {
        const size_t n = std::min(data.size(), 64 - held);
        std::memcpy(block_ + held, data.data(), n);
        data = data.subspan(n);
        if (held + n < 64) return;
        compress_blocks(h_, block_, 1);
    }
    if (const size_t blocks = data.size() / 64) {
        compress_blocks(h_, data.data(), blocks);
        data = data.subspan(blocks * 64);
    }
    if (!data.empty()) std::memcpy(block_, data.data(), data.size());
}

std::array<uint8_t, 32> Sha256::finish() {
    // Final block(s): the rest, 0x80, zeros, then the length in bits (big-endian).
    uint8_t tail[128] = {};
    const size_t rest = static_cast<size_t>(size_ % 64);
    std::memcpy(tail, block_, rest);
    tail[rest] = 0x80;
    const size_t blocks = rest + 1 + 8 <= 64 ? 1 : 2;
    const uint64_t bits = size_ * 8;
    for (size_t k = 0; k < 8; ++k) tail[blocks * 64 - 1 - k] = static_cast<uint8_t>(bits >> (8 * k));
    compress_blocks(h_, tail, blocks);

    std::array<uint8_t, 32> out{};
    for (size_t k = 0; k < 8; ++k)
        for (size_t b = 0; b < 4; ++b) out[4 * k + b] = static_cast<uint8_t>(h_[k] >> (24 - 8 * b));
    return out;
}

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    Sha256 hash;
    hash.update(data);
    return hash.finish();
}

std::array<uint8_t, 32> sha256_plain(std::span<const uint8_t> data) {
    // (Whole blocks straight through, the last ones by the same padding as above.)
    std::array<uint32_t, 8> h = Sha256::kStart;
    compress_plain(h, data.data(), data.size() / 64);
    const std::span<const uint8_t> rest = data.subspan(data.size() / 64 * 64);
    uint8_t tail[128] = {};
    if (!rest.empty()) std::memcpy(tail, rest.data(), rest.size());
    tail[rest.size()] = 0x80;
    const size_t blocks = rest.size() + 1 + 8 <= 64 ? 1 : 2;
    const uint64_t bits = uint64_t{data.size()} * 8;
    for (size_t k = 0; k < 8; ++k) tail[blocks * 64 - 1 - k] = static_cast<uint8_t>(bits >> (8 * k));
    compress_plain(h, tail, blocks);
    std::array<uint8_t, 32> out{};
    for (size_t k = 0; k < 8; ++k)
        for (size_t b = 0; b < 4; ++b) out[4 * k + b] = static_cast<uint8_t>(h[k] >> (24 - 8 * b));
    return out;
}

std::string to_hex(const std::array<uint8_t, 32>& hash) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(64);
    for (const uint8_t b : hash) {
        s += kHex[b >> 4];
        s += kHex[b & 15];
    }
    return s;
}

std::string sha256_hex(std::span<const uint8_t> data) { return to_hex(sha256(data)); }

}  // namespace qilin
