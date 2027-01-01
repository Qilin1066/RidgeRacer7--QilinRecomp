// A cellAudio port's blocks, as the mixer (audio.cpp) reads them: pure, for ridgeracer7_audio_test.
//
// A block is 256 samples of 2 or 8 channels, big-endian 32-bit floats. Once the mixer has taken a block it fills it
// with a pattern (kUnwritten in every word) rather than zeroes, as the console's clearing would: the game copies a
// whole block over it each time it writes one, so a block still holding the pattern is one the game hasn't written
// yet, which the mixer waits for (audio_pacer.hpp) instead of playing a gap. *A stated choice:* the pattern is a NaN
// (as a float) that no sum of sound gives, and a block taken with it is played as silence.
//
// Runtime code: no std::format.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define RR7_AUDIO_NEON 1
#endif

#if defined(__SSSE3__) || (defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64))
#include <tmmintrin.h>
#define RR7_AUDIO_SSSE3 1
#if !defined(__SSSE3__)
#include <intrin.h>
#endif
#endif

namespace rr7::audio {

constexpr uint32_t kBlockSamples = 256;
constexpr double kMinus3dB = 0.70710678;
constexpr uint32_t kUnwritten = std::endian::native == std::endian::little ? std::byteswap(0x7FA5A5A5u) : 0x7FA5A5A5u;

constexpr size_t block_bytes(uint32_t channels) { return size_t{kBlockSamples} * channels * 4; }

inline void mark_unwritten(uint8_t* block, size_t bytes) {
    constexpr uint32_t markers[] = {kUnwritten, kUnwritten, kUnwritten, kUnwritten};
    size_t i = 0;
    for (; bytes - i >= sizeof markers; i += sizeof markers) std::memcpy(block + i, markers, sizeof markers);
    for (; bytes - i >= 4; i += 4) std::memcpy(block + i, &kUnwritten, 4);
}

// Whether the game has written the block since it was marked: its first, middle and last words have all changed (a
// copy in progress, front to back or back to front, has changed one end but not the other).
inline bool written(const uint8_t* block, size_t bytes) {
    if (!block || bytes < 4 || bytes % 4) return false;
    const auto word = [&](size_t at) {
        uint32_t v;
        std::memcpy(&v, block + at, 4);
        return v;
    };
    return word(0) != kUnwritten && word((bytes / 8) * 4) != kUnwritten && word(bytes - 4) != kUnwritten;
}

inline float guest_float(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    return std::bit_cast<float>(v);
}

// Adds a block's samples, at `level`, to `mix` (256 left-right pairs). An 8-channel block (front left and right,
// centre, bass, surround left and right, back left and right) is mixed down with the centre and surrounds at -3 dB and
// no bass: *a stated choice (the usual coefficients), to be compared with the console's own down-mixer.*
template <uint32_t channels, bool add = true>
inline void mix_channels(const uint8_t* block, float level, double* mix) {
    const auto sample = [&](uint32_t frame, uint32_t channel) {
        const float value = guest_float(block + (size_t{frame} * channels + channel) * 4);
        return std::isfinite(value) ? static_cast<double>(value) : 0.0;
    };
    for (uint32_t i = 0; i < kBlockSamples; ++i) {
        double left, right;
        if constexpr (channels == 2) {
            left = sample(i, 0), right = sample(i, 1);
        } else {
            const double centre = sample(i, 2) * kMinus3dB;
            left = sample(i, 0) + centre + (sample(i, 4) + sample(i, 6)) * kMinus3dB;
            right = sample(i, 1) + centre + (sample(i, 5) + sample(i, 7)) * kMinus3dB;
        }
        mix[2 * i] = (add ? mix[2 * i] : 0.0) + left * level;
        mix[2 * i + 1] = (add ? mix[2 * i + 1] : 0.0) + right * level;
    }
}

#if defined(__SSE2__) || defined(_M_X64)
template <bool shuffle>
inline __m128 read_audio_samples(const uint8_t* block, __m128i exponent) {
    const __m128i words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(block));
    __m128i native;
#if defined(RR7_AUDIO_SSSE3)
    if constexpr (shuffle) {
        const auto reverse_words = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
        native = _mm_shuffle_epi8(words, reverse_words);
    } else
#endif
    {
        const __m128i halves = _mm_or_si128(_mm_slli_epi16(words, 8), _mm_srli_epi16(words, 8));
        native = _mm_shufflehi_epi16(_mm_shufflelo_epi16(halves, 0xb1), 0xb1);
    }
    const __m128i nonfinite = _mm_cmpeq_epi32(_mm_and_si128(native, exponent), exponent);
    return _mm_castsi128_ps(_mm_andnot_si128(nonfinite, native));
}

template <bool add>
inline void store_mix_pair(double* mix, __m128d samples) {
    const auto previous = add ? _mm_loadu_pd(mix) : _mm_setzero_pd();
    _mm_storeu_pd(mix, _mm_add_pd(previous, samples));
}

template <bool scale, bool add, bool shuffle>
inline void mix_stereo(const uint8_t* block, float level, double* mix) {
    const __m128i exponent = _mm_set1_epi32(0x7f800000);
    const __m128d gain = _mm_set1_pd(level);
    for (uint32_t i = 0; i < 2 * kBlockSamples; i += 4) {
        const __m128 samples = read_audio_samples<shuffle>(block + size_t{i} * 4, exponent);
        __m128d low = _mm_cvtps_pd(samples), high = _mm_cvtps_pd(_mm_movehl_ps(samples, samples));
        if constexpr (scale) low = _mm_mul_pd(low, gain), high = _mm_mul_pd(high, gain);
        store_mix_pair<add>(mix + i, low);
        store_mix_pair<add>(mix + i + 2, high);
    }
}

template <bool scale, bool add, bool shuffle>
inline void mix_surround(const uint8_t* block, float level, double* mix) {
    const __m128i exponent = _mm_set1_epi32(0x7f800000);
    const __m128d gain = _mm_set1_pd(level), attenuation = _mm_set1_pd(kMinus3dB);
    for (uint32_t i = 0; i < kBlockSamples; ++i) {
        const uint8_t* frame = block + size_t{i} * 32;
        const __m128 front = read_audio_samples<shuffle>(frame, exponent);
        const __m128 surround = read_audio_samples<shuffle>(frame + 16, exponent);
        const __m128d centre = _mm_mul_pd(_mm_cvtps_pd(_mm_shuffle_ps(front, front, _MM_SHUFFLE(2, 2, 2, 2))), attenuation);
        const __m128d sides = _mm_mul_pd(_mm_add_pd(_mm_cvtps_pd(surround), _mm_cvtps_pd(_mm_movehl_ps(surround, surround))), attenuation);
        const __m128d stereo = _mm_add_pd(_mm_add_pd(_mm_cvtps_pd(front), centre), sides);
        const __m128d samples = scale ? _mm_mul_pd(stereo, gain) : stereo;
        store_mix_pair<add>(mix + 2 * i, samples);
    }
}
template <bool add, bool shuffle>
inline void mix_packed(const uint8_t* block, uint32_t channels, float level, double* mix) {
    if (level == 1.0f) {
        if (channels == 2) mix_stereo<false, add, shuffle>(block, level, mix);
        else if (channels == 8) mix_surround<false, add, shuffle>(block, level, mix);
    } else {
        if (channels == 2) mix_stereo<true, add, shuffle>(block, level, mix);
        else if (channels == 8) mix_surround<true, add, shuffle>(block, level, mix);
    }
}
#endif

#if defined(RR7_AUDIO_NEON)
// Four samples in the host's order, those not finite as 0.
inline float32x4_t read_audio_samples(const uint8_t* block) {
    const uint32x4_t native = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block)));
    const uint32x4_t exponent = vdupq_n_u32(0x7f800000);
    return vreinterpretq_f32_u32(vbicq_u32(native, vceqq_u32(vandq_u32(native, exponent), exponent)));
}
// The same sums as mix_channels, in the same order, left and right at once.
template <bool add>
inline void mix_neon(const uint8_t* block, uint32_t channels, float level, double* mix) {
    const auto store = [&](uint32_t frame, float64x2_t stereo) {
        const float64x2_t was = add ? vld1q_f64(mix + 2 * frame) : vdupq_n_f64(0.0);
        vst1q_f64(mix + 2 * frame, vaddq_f64(was, vmulq_n_f64(stereo, level)));
    };
    if (channels == 2) {
        for (uint32_t i = 0; i < kBlockSamples; i += 2) {
            const float32x4_t samples = read_audio_samples(block + size_t{i} * 8);
            store(i, vcvt_f64_f32(vget_low_f32(samples)));
            store(i + 1, vcvt_high_f64_f32(samples));
        }
    } else if (channels == 8) {
        for (uint32_t i = 0; i < kBlockSamples; ++i) {
            const float32x4_t front = read_audio_samples(block + size_t{i} * 32), sides = read_audio_samples(block + size_t{i} * 32 + 16);
            const float64x2_t centre = vmulq_n_f64(vcvt_f64_f32(vdup_laneq_f32(front, 2)), kMinus3dB);
            const float64x2_t surround = vmulq_n_f64(vaddq_f64(vcvt_f64_f32(vget_low_f32(sides)), vcvt_high_f64_f32(sides)), kMinus3dB);
            store(i, vaddq_f64(vaddq_f64(vcvt_f64_f32(vget_low_f32(front)), centre), surround));
        }
    }
}
#endif

// The first audible port can write every sample before later ports add to the mix.
template <bool add = true>
inline void mix_block(const uint8_t* block, uint32_t channels, float level, double* mix) {
#if defined(__SSSE3__)
    mix_packed<add, true>(block, channels, level, mix);
#elif defined(RR7_AUDIO_SSSE3)
    static const bool have_shuffle = [] {
        int registers[4];
        __cpuid(registers, 1);
        return (registers[2] & (1 << 9)) != 0;
    }();
    if (have_shuffle) mix_packed<add, true>(block, channels, level, mix);
    else mix_packed<add, false>(block, channels, level, mix);
#elif defined(__SSE2__) || defined(_M_X64)
    mix_packed<add, false>(block, channels, level, mix);
#elif defined(RR7_AUDIO_NEON)
    mix_neon<add>(block, channels, level, mix);
#else
    if (channels == 2) mix_channels<2, add>(block, level, mix);
    else if (channels == 8) mix_channels<8, add>(block, level, mix);
#endif
}

#undef RR7_AUDIO_SSSE3

template <int ramp>
inline float fade_gain(size_t frame, size_t frames) {
    if constexpr (ramp == 0) {
        return 1.0f;
    } else {
        const float progress = float(frame + 1) / float(frames);
        return ramp > 0 ? progress : 1.0f - progress;
    }
}

// From the last frame played down to silence (the next that comes is faded in).
// Plain zeroes clicked at both their ends.
inline void fade_from(int16_t left, int16_t right, int16_t* out, size_t frames) {
    for (size_t i = 0; i < frames; ++i) {
        const float k = 1.0f - float(i + 1) / float(frames);
        out[2 * i] = static_cast<int16_t>(float(left) * k), out[2 * i + 1] = static_cast<int16_t>(float(right) * k);
    }
}

// To 16 bits; returns how many samples were beyond full scale (clipped). `ramp`: -1 fades out across the block, 1 fades
// in (after a pause or the port's start, so that the sound's first step doesn't click), 0 neither.
template <int ramp>
inline uint32_t convert_s16(const double* mix, int16_t* out, size_t frames) {
    uint32_t clipped = 0;
    for (size_t i = 0; i < frames; ++i) {
        const float k = fade_gain<ramp>(i, frames);
        for (size_t j = 0; j < 2; ++j) {
            const double v = mix[2 * i + j] * k;
            if (!(std::fabs(v) <= 1.0f)) ++clipped;  // (a NaN counts, and becomes 0)
            const float c = std::isnan(v) ? 0.0f : static_cast<float>(std::clamp(v, -1.0, 1.0));
            const float scaled = c * 32767.0f;
            // The clamped result fits in int16_t. Round ties away from zero
            // with a double offset so values just below a tie stay below it.
            const double biased = static_cast<double>(scaled) + (scaled < 0.0f ? -0.5 : 0.5);
            out[2 * i + j] = static_cast<int16_t>(biased);
        }
    }
    return clipped;
}
#if defined(__SSE2__) || defined(_M_X64)
template <int ramp, bool full_block = false>
inline uint32_t convert_s16_sse2(const double* mix, int16_t* out, size_t frames) {
    if constexpr (full_block) frames = kBlockSamples;
    const __m128d one = _mm_set1_pd(1.0), sign = _mm_set1_pd(-0.0);
    const __m128d minus_one = _mm_set1_pd(-1.0);
    const __m128 scale = _mm_set1_ps(32767.0f);
    uint32_t clipped = 0;
    const auto limited = [&](size_t at) {
        __m128d samples = _mm_loadu_pd(mix + 2 * at);
        if constexpr (ramp != 0) samples = _mm_mul_pd(samples, _mm_set1_pd(fade_gain<ramp>(at, frames)));
        const __m128d ordered = _mm_cmpord_pd(samples, samples);
        const __m128d samples_or_zero = _mm_and_pd(samples, ordered);
        const auto over = _mm_cmpgt_pd(_mm_andnot_pd(sign, samples_or_zero), one);
        const unsigned clipped_mask = unsigned(_mm_movemask_pd(over)) | (3u ^ unsigned(_mm_movemask_pd(ordered)));
        clipped += (clipped_mask & 1u) + (clipped_mask >> 1);
        return _mm_cvtpd_ps(_mm_min_pd(one, _mm_max_pd(minus_one, samples_or_zero)));
    };
    size_t frame = 0;
    for (; frame + 1 < frames; frame += 2) {
        const __m128 first = limited(frame);
        const __m128 second = limited(frame + 1);
        const __m128 scaled = _mm_mul_ps(_mm_movelh_ps(first, second), scale);
        const __m128i truncated = _mm_cvttps_epi32(scaled);
        // Truncation leaves an exactly representable fraction. Test it directly so values below half stay below it.
        const __m128 fraction = _mm_sub_ps(scaled, _mm_cvtepi32_ps(truncated));
        const __m128i round = _mm_castps_si128(_mm_cmpge_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), fraction), _mm_set1_ps(0.5f)));
        const __m128i step = _mm_or_si128(_mm_srai_epi32(_mm_castps_si128(scaled), 31), _mm_set1_epi32(1));
        const __m128i pcm = _mm_add_epi32(truncated, _mm_and_si128(round, step));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 2 * frame), _mm_packs_epi32(pcm, _mm_setzero_si128()));
    }
    // The final frame uses the endpoint gain, also reached by a one-frame ramp.
    if (frame < frames) clipped += convert_s16<ramp>(mix + 2 * frame, out + 2 * frame, 1);
    return clipped;
}
#endif

#if defined(RR7_AUDIO_NEON)
// convert_s16 four samples at once (its rounding, ties away from zero, is one instruction here).
template <int ramp>
inline uint32_t convert_s16_neon(const double* mix, int16_t* out, size_t frames) {
    const float64x2_t one = vdupq_n_f64(1.0);
    uint64x2_t over = vdupq_n_u64(0);  // (each sample past full scale takes 1 off its lane)
    const auto limited = [&](size_t frame) {
        float64x2_t v = vld1q_f64(mix + 2 * frame);
        if constexpr (ramp != 0) v = vmulq_n_f64(v, fade_gain<ramp>(frame, frames));
        const uint64x2_t within = vcleq_f64(vabsq_f64(v), one);  // (not so for a NaN)
        over = vaddq_u64(over, vreinterpretq_u64_u32(vmvnq_u32(vreinterpretq_u32_u64(within))));
        const float64x2_t ordered = vreinterpretq_f64_u64(vandq_u64(vreinterpretq_u64_f64(v), vceqq_f64(v, v)));
        return vcvt_f32_f64(vmaxq_f64(vminq_f64(ordered, one), vnegq_f64(one)));
    };
    size_t frame = 0;
    for (; frame + 1 < frames; frame += 2) {
        const float32x2_t first = limited(frame), second = limited(frame + 1);
        vst1_s16(out + 2 * frame, vmovn_s32(vcvtaq_s32_f32(vmulq_n_f32(vcombine_f32(first, second), 32767.0f))));
    }
    const auto clipped = static_cast<uint32_t>(0 - (vgetq_lane_u64(over, 0) + vgetq_lane_u64(over, 1)));
    // The final frame uses the endpoint gain, also reached by a one-frame ramp.
    return frame < frames ? clipped + convert_s16<ramp>(mix + 2 * frame, out + 2 * frame, 1) : clipped;
}
#endif

inline uint32_t to_s16(const double* mix, int16_t* out, size_t frames, int ramp = 0) {
#if defined(__SSE2__) || defined(_M_X64)
    if (ramp == 0) return convert_s16_sse2<0>(mix, out, frames);
    if (frames == kBlockSamples)
        return ramp > 0 ? convert_s16_sse2<1, true>(mix, out, frames) : convert_s16_sse2<-1, true>(mix, out, frames);
    if (ramp > 0) return convert_s16_sse2<1>(mix, out, frames);
    return convert_s16_sse2<-1>(mix, out, frames);
#elif defined(RR7_AUDIO_NEON)
    if (ramp == 0) return convert_s16_neon<0>(mix, out, frames);
    return ramp > 0 ? convert_s16_neon<1>(mix, out, frames) : convert_s16_neon<-1>(mix, out, frames);
#else
    if (ramp == 0) return convert_s16<0>(mix, out, frames);
    if (ramp > 0) return convert_s16<1>(mix, out, frames);
    return convert_s16<-1>(mix, out, frames);
#endif
}

#undef RR7_AUDIO_NEON

// The blocks given to the card, one after another, and what is faded so that a gap among them doesn't click: where one
// never came, the sound goes down to silence from where it was, if it still plays, and the next block comes up from it.
class Joined {
public:
    // The next block, `mix` or (null) one that never came, into `out`. `playing`: the card still has sound queued. It has
    // mostly run dry by the time a late block is given up, and a fade then would begin with a step of its own. Returns
    // the samples clipped.
    uint32_t next(const double* mix, int16_t* out, size_t frames, bool playing) {
        if (!mix) {
            if (!playing) silence();
            fade_from(last_[0], last_[1], out, frames);
            silence();
            return 0;
        }
        const uint32_t clipped = to_s16(mix, out, frames, up_ ? 1 : 0);
        up_ = false;
        last_ = {out[2 * frames - 2], out[2 * frames - 1]};
        return clipped;
    }
    // Silence comes before the next block (a pause, or the queue filled again after a stall).
    void silence() { last_ = {}, up_ = true; }

private:
    std::array<int16_t, 2> last_{};  // the last frame played
    bool up_ = false;
};

}  // namespace rr7::audio
