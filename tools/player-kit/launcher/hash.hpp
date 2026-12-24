// SHA-256 (FIPS 180-4), the launcher's own: what decides a rebuild (the
// kit's files, each lifted source) and the folder lock's name. Header-only
// and portable, so the launcher folder needs nothing from the project it is
// copied into. Tested by launcher_test.cpp (kit).
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// x86 processors' own SHA-256 instructions (Intel since Ice Lake, AMD since
// Zen), used where the processor has them: several times as fast, and a disc
// is gigabytes. Asked for at run time, as the download is built for any x86-64.
#if defined(__x86_64__) || defined(_M_X64)
#define QILIN_SHA256_X86 1
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define QILIN_SHA256_TARGET
#else
#include <cpuid.h>
#define QILIN_SHA256_TARGET __attribute__((target("sha,sse4.1,ssse3")))
#endif
#endif

namespace qilin::launcher {

class Sha256 {
public:
    // Whether this processor has instructions for it. (`accelerate` false: the
    // portable code, for the test that holds the two against each other.)
    static bool accelerated() {
#if defined(QILIN_SHA256_X86)
        static const bool has = [] {
            unsigned leaf1_c = 0, leaf7_b = 0;
#if defined(_MSC_VER) && !defined(__clang__)
            int r[4] = {};
            __cpuid(r, 0);
            if (r[0] < 7) return false;
            __cpuid(r, 1);
            leaf1_c = static_cast<unsigned>(r[2]);
            __cpuidex(r, 7, 0);
            leaf7_b = static_cast<unsigned>(r[1]);
#else
            unsigned a = 0, b = 0, c = 0, d = 0;
            if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
            leaf1_c = c;
            if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
            leaf7_b = b;
#endif
            constexpr unsigned ssse3 = 1u << 9, sse41 = 1u << 19, sha = 1u << 29;
            return (leaf1_c & ssse3) && (leaf1_c & sse41) && (leaf7_b & sha);
        }();
        return has;
#else
        return false;
#endif
    }

    explicit Sha256(bool accelerate = true) : accelerate_(accelerate && accelerated()) {}

    void add(std::span<const std::uint8_t> data) {
        std::size_t i = 0;
        if (used_) {
            while (used_ < 64 && i < data.size()) block_[used_++] = data[i++];
            if (used_ < 64) {
                length_ += data.size();
                return;
            }
            compress(block_.data());
            used_ = 0;
        }
        const std::size_t whole = (data.size() - i) / 64;
        if (whole) compress(data.data() + i, whole);
        i += whole * 64;
        while (i < data.size()) block_[used_++] = data[i++];
        length_ += data.size();
    }
    void add(std::string_view text) { add(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); }

    // Return a digest of the bytes added so far without finalizing this object.
    std::string hex() const {
        auto snapshot = *this;
        return snapshot.finish_hex();
    }

private:
    std::string finish_hex() {
        const std::uint64_t bits = length_ * 8;
        block_[used_++] = 0x80;
        if (used_ > 56) {
            while (used_ < 64) block_[used_++] = 0;
            compress(block_.data());
            used_ = 0;
        }
        while (used_ < 56) block_[used_++] = 0;
        for (int k = 7; k >= 0; --k) block_[used_++] = static_cast<std::uint8_t>(bits >> (8 * k));
        compress(block_.data());
        static constexpr char kHex[] = "0123456789abcdef";
        std::string s;
        s.reserve(64);
        for (const std::uint32_t word : h_)
            for (int shift = 28; shift >= 0; shift -= 4) s += kHex[(word >> shift) & 15];
        return s;
    }

    std::array<std::uint32_t, 8> h_ = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<std::uint8_t, 64> block_{};
    std::size_t used_ = 0;
    std::uint64_t length_ = 0;
    bool accelerate_;

    void compress(const std::uint8_t* block, std::size_t count = 1) {
#if defined(QILIN_SHA256_X86)
        if (accelerate_) {
            compress_x86(h_.data(), block, count);
            return;
        }
#endif
        for (; count; --count, block += 64) compress_portable(block);
    }

    static constexpr std::uint32_t kRound[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };

#if defined(QILIN_SHA256_X86)
    // Four rounds at a time; the state is kept as the instructions want it (ABEF, CDGH).
    QILIN_SHA256_TARGET static void compress_x86(std::uint32_t* h, const std::uint8_t* block, std::size_t count) {
        const __m128i big_endian = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
        const __m128i low = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(h)), 0xB1);
        const __m128i high = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(h + 4)), 0x1B);
        __m128i abef = _mm_alignr_epi8(low, high, 8);
        __m128i cdgh = _mm_blend_epi16(high, low, 0xF0);
        for (; count; --count, block += 64) {
            const __m128i abef_before = abef, cdgh_before = cdgh;
            __m128i w[4];
            for (int i = 0; i < 16; ++i) {
                __m128i& now = w[i & 3];  // (still the words from four steps before)
                if (i < 4) {
                    now = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16 * i)), big_endian);
                } else {
                    const __m128i last = w[(i - 1) & 3];
                    const __m128i sum = _mm_add_epi32(_mm_sha256msg1_epu32(now, w[(i - 3) & 3]), _mm_alignr_epi8(last, w[(i - 2) & 3], 4));
                    now = _mm_sha256msg2_epu32(sum, last);
                }
                const __m128i add = _mm_add_epi32(now, _mm_loadu_si128(reinterpret_cast<const __m128i*>(kRound + 4 * i)));
                cdgh = _mm_sha256rnds2_epu32(cdgh, abef, add);
                abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(add, 0x0E));
            }
            abef = _mm_add_epi32(abef, abef_before);
            cdgh = _mm_add_epi32(cdgh, cdgh_before);
        }
        const __m128i feba = _mm_shuffle_epi32(abef, 0x1B);
        const __m128i dchg = _mm_shuffle_epi32(cdgh, 0xB1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h), _mm_blend_epi16(feba, dchg, 0xF0));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h + 4), _mm_alignr_epi8(dchg, feba, 8));
    }
#endif

    void compress_portable(const std::uint8_t* block) {
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = std::uint32_t(block[4 * i]) << 24 | std::uint32_t(block[4 * i + 1]) << 16 | std::uint32_t(block[4 * i + 2]) << 8 |
                   std::uint32_t(block[4 * i + 3]);
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], k = h_[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t t1 = k + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) + kRound[i] + w[i];
            const std::uint32_t t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            k = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        const std::uint32_t v[8] = {a, b, c, d, e, f, g, k};
        for (int i = 0; i < 8; ++i) h_[i] += v[i];
    }
};

inline std::string sha256_hex(std::span<const std::uint8_t> data) {
    Sha256 h;
    h.add(data);
    return h.hex();
}

inline std::string sha256_hex(std::string_view text) {
    Sha256 h;
    h.add(text);
    return h.hex();
}

}  // namespace qilin::launcher
