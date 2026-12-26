// The ATRAC3plus decoder's last step with the host's vectors (SSE2 or NEON), in place of FFmpeg's portable C: the filter
// bank that makes the samples from the 16 subbands, half of a frame's decoding (the music in every race and menu).
//
// This file is compiled in place of FFmpeg's libavcodec/atrac3plusdsp.c, which it includes: the filter's coefficients are
// that file's own. The arithmetic is FFmpeg's, operation for operation, in single precision with nothing fused, so each
// sample is the C's bit for bit (ridgeracer7_ffmpeg_dsp_test); only where it is done differs: the transforms of four
// samples in time are done at once, one in each lane, and the filter's sums four outputs at once.
#define ff_atrac3p_ipqf qilin_c_atrac3p_ipqf
#include "libavcodec/atrac3plusdsp.c"
#undef ff_atrac3p_ipqf

#define TX_FLOAT
#include "libavutil/tx_priv.h"

#if defined(__SSE2__) || defined(_M_X64)
#include <xmmintrin.h>
#define QILIN_ATRAC_SIMD 1
typedef __m128 Four;
static inline Four load4(const float *p) { return _mm_loadu_ps(p); }
static inline void store4(float *p, Four v) { _mm_storeu_ps(p, v); }
static inline Four same4(float v) { return _mm_set1_ps(v); }
static inline Four add4(Four a, Four b) { return _mm_add_ps(a, b); }
static inline Four sub4(Four a, Four b) { return _mm_sub_ps(a, b); }
static inline Four mul4(Four a, Four b) { return _mm_mul_ps(a, b); }
static inline Four reverse4(Four a) { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(0, 1, 2, 3)); }
static inline void transpose4(Four v[4]) { _MM_TRANSPOSE4_PS(v[0], v[1], v[2], v[3]); }
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define QILIN_ATRAC_SIMD 1
typedef float32x4_t Four;
static inline Four load4(const float *p) { return vld1q_f32(p); }
static inline void store4(float *p, Four v) { vst1q_f32(p, v); }
static inline Four same4(float v) { return vdupq_n_f32(v); }
static inline Four add4(Four a, Four b) { return vaddq_f32(a, b); }
static inline Four sub4(Four a, Four b) { return vsubq_f32(a, b); }
static inline Four mul4(Four a, Four b) { return vmulq_f32(a, b); }
static inline Four reverse4(Four a) {
    const Four pairs = vrev64q_f32(a);
    return vextq_f32(pairs, pairs, 2);
}
static inline void transpose4(Four v[4]) {
    const float32x4x2_t a = vzipq_f32(v[0], v[2]), b = vzipq_f32(v[1], v[3]);
    const float32x4x2_t c = vzipq_f32(a.val[0], b.val[0]), d = vzipq_f32(a.val[1], b.val[1]);
    v[0] = c.val[0], v[1] = c.val[1], v[2] = d.val[0], v[3] = d.val[1];
}
#endif

#ifdef QILIN_ATRAC_SIMD
extern float ff_tx_tab_8_float[];

typedef struct { Four re, im; } Complex4;

// Whether the context is the one these follow: the 16-long inverse MDCT over a complex transform of 8.
static int known_transform(const AVTXContext *s) {
    return s->len == 16 && s->inv && s->map && s->exp && s->nb_sub == 1 && s->sub && s->sub[0].len == 8;
}

// Four of av_tx's 16-long inverse MDCTs, one in each lane: `in` 16 vectors apart by `step` floats, `out` 16 vectors.
static inline void inverse_mdct16(const AVTXContext *s, const float *in, ptrdiff_t step, Four out[16]) {
    const TXComplex *turn = s->exp;
    const Four w = same4(ff_tx_tab_8_float[1]);
    Complex4 a[8], z[8];
    Four t1, t2, t3, t4, t5, t6, t7, t8, r0, i0, r1, i1;
    int i;
    for (i = 0; i < 8; ++i) {
        const int k = s->map[i];
        const Four re = load4(in + (15 - k) * step), im = load4(in + k * step);
        const Four c = same4(turn[i].re), d = same4(turn[i].im);
        a[i].re = sub4(mul4(re, c), mul4(im, d));
        a[i].im = add4(mul4(re, d), mul4(im, c));
    }
    // The first four, a transform of 4.
    t3 = sub4(a[0].re, a[1].re), t1 = add4(a[0].re, a[1].re);
    t8 = sub4(a[3].re, a[2].re), t6 = add4(a[3].re, a[2].re);
    z[2].re = sub4(t1, t6), z[0].re = add4(t1, t6);
    t4 = sub4(a[0].im, a[1].im), t2 = add4(a[0].im, a[1].im);
    t7 = sub4(a[2].im, a[3].im), t5 = add4(a[2].im, a[3].im);
    z[3].im = sub4(t4, t8), z[1].im = add4(t4, t8);
    z[3].re = sub4(t3, t7), z[1].re = add4(t3, t7);
    z[2].im = sub4(t2, t5), z[0].im = add4(t2, t5);
    // The other two pairs.
    t1 = add4(a[4].re, a[5].re), z[5].re = sub4(a[4].re, a[5].re);
    t2 = add4(a[4].im, a[5].im), z[5].im = sub4(a[4].im, a[5].im);
    t5 = add4(a[6].re, a[7].re), z[7].re = sub4(a[6].re, a[7].re);
    t6 = add4(a[6].im, a[7].im), z[7].im = sub4(a[6].im, a[7].im);
#define COMBINE(p, q, r, s_)                                    \
    r0 = z[p].re, i0 = z[p].im, r1 = z[q].re, i1 = z[q].im;     \
    t3 = sub4(t5, t1), t5 = add4(t5, t1);                       \
    z[r].re = sub4(r0, t5), z[p].re = add4(r0, t5);             \
    z[s_].im = sub4(i1, t3), z[q].im = add4(i1, t3);            \
    t4 = sub4(t2, t6), t6 = add4(t2, t6);                       \
    z[s_].re = sub4(r1, t4), z[q].re = add4(r1, t4);            \
    z[r].im = sub4(i0, t6), z[p].im = add4(i0, t6)
    COMBINE(0, 2, 4, 6);
    t1 = add4(mul4(z[5].re, w), mul4(z[5].im, w)), t2 = sub4(mul4(z[5].im, w), mul4(z[5].re, w));
    t5 = sub4(mul4(z[7].re, w), mul4(z[7].im, w)), t6 = add4(mul4(z[7].re, w), mul4(z[7].im, w));
    COMBINE(1, 3, 5, 7);
#undef COMBINE
    turn += 8;
    for (i = 0; i < 4; ++i) {
        const int p = 4 + i, q = 3 - i;
        const Four pc = same4(turn[p].im), pd = same4(turn[p].re), qc = same4(turn[q].im), qd = same4(turn[q].re);
        out[2 * q] = sub4(mul4(z[q].im, qc), mul4(z[q].re, qd));
        out[2 * p + 1] = add4(mul4(z[q].im, qd), mul4(z[q].re, qc));
        out[2 * p] = sub4(mul4(z[p].im, pc), mul4(z[p].re, pd));
        out[2 * q + 1] = add4(mul4(z[p].im, pd), mul4(z[p].re, pc));
    }
}

// The 12 taps' sums for one time slot's 16 samples.
static inline void filter(const Atrac3pIPQFChannelCtx *hist, float *out) {
    int now = hist->pos, next = mod23_lut[now + 2], t;
    Four s0 = same4(0.0f), s1 = s0, s2 = s0, s3 = s0;
    for (t = 0; t < ATRAC3P_PQF_FIR_LEN; ++t) {
        const Four a0 = load4(hist->buf1[now]), a1 = load4(hist->buf1[now] + 4);
        const Four b0 = load4(hist->buf2[next]), b1 = load4(hist->buf2[next] + 4);
        const float *c = ipqf_coeffs1[t], *d = ipqf_coeffs2[t];
        s0 = add4(s0, add4(mul4(a0, load4(c)), mul4(b0, load4(d))));
        s1 = add4(s1, add4(mul4(a1, load4(c + 4)), mul4(b1, load4(d + 4))));
        s2 = add4(s2, add4(mul4(reverse4(a1), load4(c + 8)), mul4(reverse4(b1), load4(d + 8))));
        s3 = add4(s3, add4(mul4(reverse4(a0), load4(c + 12)), mul4(reverse4(b0), load4(d + 12))));
        now = mod23_lut[next + 2];
        next = mod23_lut[now + 2];
    }
    store4(out, s0), store4(out + 4, s1), store4(out + 8, s2), store4(out + 12, s3);
}
#endif

void ff_atrac3p_ipqf(AVTXContext *dct_ctx, av_tx_fn dct_fn, Atrac3pIPQFChannelCtx *hist, const float *in, float *out) {
#ifdef QILIN_ATRAC_SIMD
    if (known_transform(dct_ctx)) {
        int s, lane, i;
        for (s = 0; s < ATRAC3P_SUBBAND_SAMPLES; s += 4) {
            Four v[16];
            inverse_mdct16(dct_ctx, in + s, ATRAC3P_SUBBAND_SAMPLES, v);
            for (i = 0; i < 16; i += 4) transpose4(v + i);  // (v[4 * k + lane]: outputs 4k to 4k + 3 of that lane's time)
            for (lane = 0; lane < 4; ++lane) {
                store4(hist->buf1[hist->pos], v[8 + lane]), store4(hist->buf1[hist->pos] + 4, v[12 + lane]);
                store4(hist->buf2[hist->pos], reverse4(v[4 + lane])), store4(hist->buf2[hist->pos] + 4, reverse4(v[lane]));
                filter(hist, out + (s + lane) * 16);
                hist->pos = mod23_lut[hist->pos];
            }
        }
        return;
    }
#endif
    qilin_c_atrac3p_ipqf(dct_ctx, dct_fn, hist, in, out);
}
