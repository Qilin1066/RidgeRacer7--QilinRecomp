// The decoders' samples (FFmpeg's planes of floats, a plane a channel) as the console's libraries give them: interleaved,
// big-endian. The films' sound (film.cpp) and the music (atrac.cpp).
//
// Runtime code: no std::format.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#if defined(__SSSE3__)
#include <tmmintrin.h>
#endif
#define RR7_PCM_SIMD 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define RR7_PCM_SIMD 1
#endif

namespace rr7::audio {

#if defined(__SSE2__) || defined(_M_X64)
using PcmWords = __m128i;
inline PcmWords pcm_load(const float* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
inline void pcm_store(uint8_t* p, PcmWords v) {
#if defined(__SSSE3__)
    v = _mm_shuffle_epi8(v, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
#else
    v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
    v = _mm_shufflehi_epi16(_mm_shufflelo_epi16(v, 0xb1), 0xb1);
#endif
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v);
}
inline PcmWords pcm_zip_low(PcmWords a, PcmWords b) { return _mm_unpacklo_epi32(a, b); }
inline PcmWords pcm_zip_high(PcmWords a, PcmWords b) { return _mm_unpackhi_epi32(a, b); }
inline PcmWords pcm_low_halves(PcmWords a, PcmWords b) { return _mm_unpacklo_epi64(a, b); }
inline PcmWords pcm_high_halves(PcmWords a, PcmWords b) { return _mm_unpackhi_epi64(a, b); }
inline PcmWords pcm_low_and_high(PcmWords a, PcmWords b) {  // a's low half, b's high half
    return _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(b), _mm_castsi128_pd(a)));
}
#elif defined(RR7_PCM_SIMD)
using PcmWords = uint32x4_t;
inline PcmWords pcm_load(const float* p) { return vreinterpretq_u32_f32(vld1q_f32(p)); }
inline void pcm_store(uint8_t* p, PcmWords v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_u32(v))); }
inline PcmWords pcm_zip_low(PcmWords a, PcmWords b) { return vzip1q_u32(a, b); }
inline PcmWords pcm_zip_high(PcmWords a, PcmWords b) { return vzip2q_u32(a, b); }
inline PcmWords pcm_low_halves(PcmWords a, PcmWords b) { return vcombine_u32(vget_low_u32(a), vget_low_u32(b)); }
inline PcmWords pcm_high_halves(PcmWords a, PcmWords b) { return vcombine_u32(vget_high_u32(a), vget_high_u32(b)); }
inline PcmWords pcm_low_and_high(PcmWords a, PcmWords b) { return vcombine_u32(vget_low_u32(a), vget_high_u32(b)); }
#endif

template <size_t Channels>
void pack_pcm_channels(const float* const* planes, size_t samples, uint8_t* out) {
    size_t i = 0;
#if defined(RR7_PCM_SIMD)
    for (; samples - i >= 4; i += 4) {
        uint8_t* const to = out + 4 * Channels * i;
        if constexpr (Channels == 1) {
            pcm_store(to, pcm_load(planes[0] + i));
        } else if constexpr (Channels == 2) {
            const PcmWords left = pcm_load(planes[0] + i), right = pcm_load(planes[1] + i);
            pcm_store(to, pcm_zip_low(left, right));
            pcm_store(to + 16, pcm_zip_high(left, right));
        } else {
            static_assert(Channels == 6);
            // Pairs of channels, two samples in each: samples 0 and 1, then 2 and 3.
            const auto pairs = [&](size_t channel) { return pcm_load(planes[channel] + i); };
            const PcmWords a = pairs(0), b = pairs(1), c = pairs(2), d = pairs(3), e = pairs(4), f = pairs(5);
            const PcmWords ab0 = pcm_zip_low(a, b), cd0 = pcm_zip_low(c, d), ef0 = pcm_zip_low(e, f);
            const PcmWords ab1 = pcm_zip_high(a, b), cd1 = pcm_zip_high(c, d), ef1 = pcm_zip_high(e, f);
            pcm_store(to, pcm_low_halves(ab0, cd0));
            pcm_store(to + 16, pcm_low_and_high(ef0, ab0));
            pcm_store(to + 32, pcm_high_halves(cd0, ef0));
            pcm_store(to + 48, pcm_low_halves(ab1, cd1));
            pcm_store(to + 64, pcm_low_and_high(ef1, ab1));
            pcm_store(to + 80, pcm_high_halves(cd1, ef1));
        }
    }
#endif
    for (; i < samples; ++i)
        for (size_t channel = 0; channel < Channels; ++channel) {
            uint32_t v = std::bit_cast<uint32_t>(planes[channel][i]);
            if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
            std::memcpy(out + (i * Channels + channel) * 4, &v, 4);
        }
}

// 1, 2 or 6 channels: `planes` in the order they are given out.
inline void pack_pcm(const float* const* planes, int channels, size_t samples, uint8_t* out) {
    if (channels == 1) pack_pcm_channels<1>(planes, samples, out);
    else if (channels == 2) pack_pcm_channels<2>(planes, samples, out);
    else pack_pcm_channels<6>(planes, samples, out);
}

#undef RR7_PCM_SIMD

}  // namespace rr7::audio
