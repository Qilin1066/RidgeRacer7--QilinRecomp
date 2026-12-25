// The films' pixel work with the host's vectors (SSE2 or NEON), in place of FFmpeg's portable C: the inverse DCT and the
// half-pixel motion compensation, together over half of a 1280x720 picture's decoding (docs/runtime.md, "Films").
//
// FFmpeg's own assembly needs an assembler on every machine that builds the game (NASM for x86-64), so these are
// intrinsics, one source for both processors, compiled into qilin_ffmpeg. cmake/ffmpeg.cmake renames FFmpeg's two set-up
// functions (qilin_c_...); the ones here call them and put these in their tables. Every result is the C's, bit for bit,
// its wrapping of large coefficients and its shorter way for a row of only a first coefficient among them:
// ridgeracer7_ffmpeg_dsp_test holds each against the C.
#include <string.h>

#include "libavcodec/hpeldsp.h"
#include "libavcodec/idctdsp.h"
#include "libavcodec/simple_idct.h"

void qilin_c_hpeldsp_init(HpelDSPContext *c, int flags);
void qilin_c_idctdsp_init(IDCTDSPContext *c, struct AVCodecContext *avctx);

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define QILIN_VIDEO_SIMD 1

typedef __m128i Bytes;   // 16 bytes
typedef __m128i Shorts;  // 8 signed 16-bit numbers
typedef struct { __m128i low, high; } Ints;  // 8 signed 32-bit numbers

static inline Bytes load16(const uint8_t *p) { return _mm_loadu_si128((const __m128i *)p); }
static inline Bytes load8(const uint8_t *p) { return _mm_loadl_epi64((const __m128i *)p); }
static inline void store16(uint8_t *p, Bytes v) { _mm_storeu_si128((__m128i *)p, v); }
static inline void store8(uint8_t *p, Bytes v) { _mm_storel_epi64((__m128i *)p, v); }
static inline Bytes average(Bytes a, Bytes b) { return _mm_avg_epu8(a, b); }

// The sums of each byte and its right neighbour, and a quarter of two rows of them, rounded.
static inline Shorts neighbours_low(Bytes a, Bytes b) {
    const __m128i zero = _mm_setzero_si128();
    return _mm_add_epi16(_mm_unpacklo_epi8(a, zero), _mm_unpacklo_epi8(b, zero));
}
static inline Shorts neighbours_high(Bytes a, Bytes b) {
    const __m128i zero = _mm_setzero_si128();
    return _mm_add_epi16(_mm_unpackhi_epi8(a, zero), _mm_unpackhi_epi8(b, zero));
}
static inline Shorts quarter(Shorts a, Shorts b) {
    return _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(a, b), _mm_set1_epi16(2)), 2);
}
static inline Bytes narrow(Shorts low, Shorts high) { return _mm_packus_epi16(low, high); }

static inline Shorts load_shorts(const int16_t *p) { return _mm_loadu_si128((const __m128i *)p); }
static inline Shorts or_shorts(Shorts a, Shorts b) { return _mm_or_si128(a, b); }
static inline Shorts is_zero(Shorts a) { return _mm_cmpeq_epi16(a, _mm_setzero_si128()); }
static inline Shorts choose(Shorts mask, Shorts yes, Shorts no) {
    return _mm_or_si128(_mm_and_si128(mask, yes), _mm_andnot_si128(mask, no));
}
static inline Shorts times8(Shorts a) { return _mm_slli_epi16(a, 3); }
static inline int only_first(Shorts first_row, Shorts other_rows) {
    const __m128i rest = _mm_or_si128(other_rows, _mm_srli_si128(first_row, 2));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(rest, _mm_setzero_si128())) == 0xffff;
}
// x * a + y * b in 32 bits
static inline Ints products(Shorts x, Shorts y, int a, int b) {
    const __m128i factors = _mm_set1_epi32((int)(((unsigned)b << 16) | ((unsigned)a & 0xffffu)));
    Ints r = {_mm_madd_epi16(_mm_unpacklo_epi16(x, y), factors), _mm_madd_epi16(_mm_unpackhi_epi16(x, y), factors)};
    return r;
}
static inline Ints add(Ints a, Ints b) {
    Ints r = {_mm_add_epi32(a.low, b.low), _mm_add_epi32(a.high, b.high)};
    return r;
}
static inline Ints subtract(Ints a, Ints b) {
    Ints r = {_mm_sub_epi32(a.low, b.low), _mm_sub_epi32(a.high, b.high)};
    return r;
}
static inline Ints add_constant(Ints a, int k) {
    const __m128i v = _mm_set1_epi32(k);
    Ints r = {_mm_add_epi32(a.low, v), _mm_add_epi32(a.high, v)};
    return r;
}
// Shifted right by 11, the low 16 bits kept (as the C's store to an int16_t: not saturated); and by 20, which fit.
static inline Shorts down11(Ints a) {
    return _mm_packs_epi32(_mm_srai_epi32(_mm_slli_epi32(a.low, 5), 16), _mm_srai_epi32(_mm_slli_epi32(a.high, 5), 16));
}
static inline Shorts down20(Ints a) { return _mm_packs_epi32(_mm_srai_epi32(a.low, 20), _mm_srai_epi32(a.high, 20)); }

static inline void transpose(Shorts r[8]) {
    const __m128i a0 = _mm_unpacklo_epi16(r[0], r[4]), a1 = _mm_unpackhi_epi16(r[0], r[4]);
    const __m128i a2 = _mm_unpacklo_epi16(r[1], r[5]), a3 = _mm_unpackhi_epi16(r[1], r[5]);
    const __m128i a4 = _mm_unpacklo_epi16(r[2], r[6]), a5 = _mm_unpackhi_epi16(r[2], r[6]);
    const __m128i a6 = _mm_unpacklo_epi16(r[3], r[7]), a7 = _mm_unpackhi_epi16(r[3], r[7]);
    const __m128i b0 = _mm_unpacklo_epi16(a0, a4), b1 = _mm_unpackhi_epi16(a0, a4);
    const __m128i b2 = _mm_unpacklo_epi16(a1, a5), b3 = _mm_unpackhi_epi16(a1, a5);
    const __m128i b4 = _mm_unpacklo_epi16(a2, a6), b5 = _mm_unpackhi_epi16(a2, a6);
    const __m128i b6 = _mm_unpacklo_epi16(a3, a7), b7 = _mm_unpackhi_epi16(a3, a7);
    r[0] = _mm_unpacklo_epi16(b0, b4), r[1] = _mm_unpackhi_epi16(b0, b4);
    r[2] = _mm_unpacklo_epi16(b1, b5), r[3] = _mm_unpackhi_epi16(b1, b5);
    r[4] = _mm_unpacklo_epi16(b2, b6), r[5] = _mm_unpackhi_epi16(b2, b6);
    r[6] = _mm_unpacklo_epi16(b3, b7), r[7] = _mm_unpackhi_epi16(b3, b7);
}
static inline void put_row(uint8_t *to, Shorts v) { store8(to, _mm_packus_epi16(v, v)); }
static inline void add_row(uint8_t *to, Shorts v) {
    const __m128i was = _mm_unpacklo_epi8(load8(to), _mm_setzero_si128());
    put_row(to, _mm_add_epi16(was, v));
}
static inline Shorts all(int v) { return _mm_set1_epi16((short)v); }

#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define QILIN_VIDEO_SIMD 1

typedef uint8x16_t Bytes;
typedef int16x8_t Shorts;
typedef struct { int32x4_t low, high; } Ints;

static inline Bytes load16(const uint8_t *p) { return vld1q_u8(p); }
static inline Bytes load8(const uint8_t *p) { return vcombine_u8(vld1_u8(p), vdup_n_u8(0)); }
static inline void store16(uint8_t *p, Bytes v) { vst1q_u8(p, v); }
static inline void store8(uint8_t *p, Bytes v) { vst1_u8(p, vget_low_u8(v)); }
static inline Bytes average(Bytes a, Bytes b) { return vrhaddq_u8(a, b); }

static inline Shorts neighbours_low(Bytes a, Bytes b) { return vreinterpretq_s16_u16(vaddl_u8(vget_low_u8(a), vget_low_u8(b))); }
static inline Shorts neighbours_high(Bytes a, Bytes b) { return vreinterpretq_s16_u16(vaddl_u8(vget_high_u8(a), vget_high_u8(b))); }
static inline Shorts quarter(Shorts a, Shorts b) {
    return vreinterpretq_s16_u16(vrshrq_n_u16(vreinterpretq_u16_s16(vaddq_s16(a, b)), 2));
}
static inline Bytes narrow(Shorts low, Shorts high) { return vcombine_u8(vqmovun_s16(low), vqmovun_s16(high)); }

static inline Shorts load_shorts(const int16_t *p) { return vld1q_s16(p); }
static inline Shorts or_shorts(Shorts a, Shorts b) { return vorrq_s16(a, b); }
static inline Shorts is_zero(Shorts a) { return vreinterpretq_s16_u16(vceqq_s16(a, vdupq_n_s16(0))); }
static inline Shorts choose(Shorts mask, Shorts yes, Shorts no) { return vbslq_s16(vreinterpretq_u16_s16(mask), yes, no); }
static inline Shorts times8(Shorts a) { return vshlq_n_s16(a, 3); }
static inline int only_first(Shorts first_row, Shorts other_rows) {
    const uint64x2_t rest = vreinterpretq_u64_s16(vorrq_s16(other_rows, vextq_s16(first_row, vdupq_n_s16(0), 1)));
    return (vgetq_lane_u64(rest, 0) | vgetq_lane_u64(rest, 1)) == 0;
}
static inline Ints products(Shorts x, Shorts y, int a, int b) {
    Ints r = {vmlal_n_s16(vmull_n_s16(vget_low_s16(x), (int16_t)a), vget_low_s16(y), (int16_t)b),
              vmlal_n_s16(vmull_n_s16(vget_high_s16(x), (int16_t)a), vget_high_s16(y), (int16_t)b)};
    return r;
}
static inline Ints add(Ints a, Ints b) {
    Ints r = {vaddq_s32(a.low, b.low), vaddq_s32(a.high, b.high)};
    return r;
}
static inline Ints subtract(Ints a, Ints b) {
    Ints r = {vsubq_s32(a.low, b.low), vsubq_s32(a.high, b.high)};
    return r;
}
static inline Ints add_constant(Ints a, int k) {
    const int32x4_t v = vdupq_n_s32(k);
    Ints r = {vaddq_s32(a.low, v), vaddq_s32(a.high, v)};
    return r;
}
static inline Shorts down11(Ints a) { return vcombine_s16(vshrn_n_s32(a.low, 11), vshrn_n_s32(a.high, 11)); }
static inline Shorts down20(Ints a) { return vcombine_s16(vmovn_s32(vshrq_n_s32(a.low, 20)), vmovn_s32(vshrq_n_s32(a.high, 20))); }

static inline void transpose(Shorts r[8]) {
    const int16x8x2_t a = vzipq_s16(r[0], r[4]), b = vzipq_s16(r[1], r[5]), c = vzipq_s16(r[2], r[6]), d = vzipq_s16(r[3], r[7]);
    const int16x8x2_t e = vzipq_s16(a.val[0], c.val[0]), f = vzipq_s16(a.val[1], c.val[1]);
    const int16x8x2_t g = vzipq_s16(b.val[0], d.val[0]), h = vzipq_s16(b.val[1], d.val[1]);
    const int16x8x2_t i = vzipq_s16(e.val[0], g.val[0]), j = vzipq_s16(e.val[1], g.val[1]);
    const int16x8x2_t k = vzipq_s16(f.val[0], h.val[0]), l = vzipq_s16(f.val[1], h.val[1]);
    r[0] = i.val[0], r[1] = i.val[1], r[2] = j.val[0], r[3] = j.val[1];
    r[4] = k.val[0], r[5] = k.val[1], r[6] = l.val[0], r[7] = l.val[1];
}
static inline void put_row(uint8_t *to, Shorts v) { vst1_u8(to, vqmovun_s16(v)); }
static inline void add_row(uint8_t *to, Shorts v) {
    vst1_u8(to, vqmovun_s16(vreinterpretq_s16_u16(vaddw_u8(vreinterpretq_u16_s16(v), vld1_u8(to)))));
}
static inline Shorts all(int v) { return vdupq_n_s16((int16_t)v); }
#endif

#ifdef QILIN_VIDEO_SIMD

// ---- The inverse DCT: simple_idct's 8-bit arithmetic (libavcodec/simple_idct_template.c), eight rows, then eight
// columns at once.
enum { W1 = 22725, W2 = 21407, W3 = 19266, W4 = 16383, W5 = 12873, W6 = 8867, W7 = 4520 };

// One dimension: `x` holds the eight coefficients, a vector for each; the sums before their shift.
static inline void butterfly(const Shorts x[8], int rounding, Ints out[8]) {
    const Ints even0 = add_constant(products(x[0], x[4], W4, W4), rounding), even1 = add_constant(products(x[0], x[4], W4, -W4), rounding);
    const Ints twist0 = products(x[2], x[6], W2, W6), twist1 = products(x[2], x[6], W6, -W2);
    const Ints a0 = add(even0, twist0), a3 = subtract(even0, twist0), a1 = add(even1, twist1), a2 = subtract(even1, twist1);
    const Ints b0 = add(products(x[1], x[3], W1, W3), products(x[5], x[7], W5, W7));
    const Ints b1 = add(products(x[1], x[3], W3, -W7), products(x[5], x[7], -W1, -W5));
    const Ints b2 = add(products(x[1], x[3], W5, -W1), products(x[5], x[7], W7, W3));
    const Ints b3 = add(products(x[1], x[3], W7, -W5), products(x[5], x[7], W3, -W1));
    out[0] = add(a0, b0), out[7] = subtract(a0, b0);
    out[1] = add(a1, b1), out[6] = subtract(a1, b1);
    out[2] = add(a2, b2), out[5] = subtract(a2, b2);
    out[3] = add(a3, b3), out[4] = subtract(a3, b3);
}

// The block's samples, a vector a row. Returns 1 if the block is one flat value (v[0] alone is set).
static inline int inverse(const int16_t *block, Shorts v[8]) {
    Ints sums[8];
    Shorts rest;
    int i;
    for (i = 0; i < 8; ++i) v[i] = load_shorts(block + 8 * i);
    rest = or_shorts(or_shorts(or_shorts(v[1], v[2]), or_shorts(v[3], v[4])), or_shorts(or_shorts(v[5], v[6]), v[7]));
    if (only_first(v[0], rest)) {
        const int first = (int16_t)(unsigned short)((unsigned)block[0] << 3);
        v[0] = all((W4 * (first + 32)) >> 20);
        return 1;
    }
    transpose(v);
    // (A row with only its first coefficient is that times 8 in the C, not quite what the sums give past 1024.)
    rest = or_shorts(or_shorts(or_shorts(v[1], v[2]), or_shorts(v[3], v[4])), or_shorts(or_shorts(v[5], v[6]), v[7]));
    {
        const Shorts flat = is_zero(rest), first = times8(v[0]);
        butterfly(v, 1 << 10, sums);
        for (i = 0; i < 8; ++i) v[i] = choose(flat, first, down11(sums[i]));
    }
    transpose(v);
    butterfly(v, W4 * 32, sums);
    for (i = 0; i < 8; ++i) v[i] = down20(sums[i]);
    return 0;
}

static void idct_put(uint8_t *to, ptrdiff_t stride, int16_t *block) {
    Shorts v[8];
    const int flat = inverse(block, v);
    int i;
    for (i = 0; i < 8; ++i, to += stride) put_row(to, v[flat ? 0 : i]);
}
static void idct_add(uint8_t *to, ptrdiff_t stride, int16_t *block) {
    Shorts v[8];
    const int flat = inverse(block, v);
    int i;
    for (i = 0; i < 8; ++i, to += stride) add_row(to, v[flat ? 0 : i]);
}

// ---- Motion compensation: a block copied, or averaged with its neighbours for half-pixel vectors, and either stored or
// averaged with what is there (`mean`).
#define ROWS(width, value)                                                                                 \
    for (; h > 0; --h, to += stride, from += stride) {                                                     \
        const Bytes v = (value);                                                                           \
        store##width(to, mean ? average(load##width(to), v) : v);                                          \
    }

static inline void copy_16(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) { ROWS(16, load16(from)) }
static inline void copy_8(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) { ROWS(8, load8(from)) }
static inline void half_x_16(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) {
    ROWS(16, average(load16(from), load16(from + 1)))
}
static inline void half_x_8(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) {
    ROWS(8, average(load8(from), load8(from + 1)))
}
static inline void half_y_16(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) {
    ROWS(16, average(load16(from), load16(from + stride)))
}
static inline void half_y_8(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) {
    ROWS(8, average(load8(from), load8(from + stride)))
}
static inline void half_xy_16(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) {
    Bytes a = load16(from), b = load16(from + 1);
    Shorts low = neighbours_low(a, b), high = neighbours_high(a, b);
    for (; h > 0; --h, to += stride) {
        Shorts next_low, next_high;
        Bytes v;
        from += stride;
        a = load16(from), b = load16(from + 1);
        next_low = neighbours_low(a, b), next_high = neighbours_high(a, b);
        v = narrow(quarter(low, next_low), quarter(high, next_high));
        store16(to, mean ? average(load16(to), v) : v);
        low = next_low, high = next_high;
    }
}
static inline void half_xy_8(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h, int mean) {
    Shorts sums = neighbours_low(load8(from), load8(from + 1));
    for (; h > 0; --h, to += stride) {
        Shorts next, q;
        Bytes v;
        from += stride;
        next = neighbours_low(load8(from), load8(from + 1));
        q = quarter(sums, next);
        v = narrow(q, q);
        store8(to, mean ? average(load8(to), v) : v);
        sums = next;
    }
}
#undef ROWS

#define PAIR(name)                                                                                                        \
    static void put_##name(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h) { name(to, from, stride, h, 0); }  \
    static void avg_##name(uint8_t *to, const uint8_t *from, ptrdiff_t stride, int h) { name(to, from, stride, h, 1); }
PAIR(copy_16) PAIR(half_x_16) PAIR(half_y_16) PAIR(half_xy_16)
PAIR(copy_8) PAIR(half_x_8) PAIR(half_y_8) PAIR(half_xy_8)
#undef PAIR
#endif  // QILIN_VIDEO_SIMD

void ff_hpeldsp_init(HpelDSPContext *c, int flags) {
    qilin_c_hpeldsp_init(c, flags);
#ifdef QILIN_VIDEO_SIMD
    c->put_pixels_tab[0][0] = put_copy_16, c->put_pixels_tab[0][1] = put_half_x_16;
    c->put_pixels_tab[0][2] = put_half_y_16, c->put_pixels_tab[0][3] = put_half_xy_16;
    c->put_pixels_tab[1][0] = put_copy_8, c->put_pixels_tab[1][1] = put_half_x_8;
    c->put_pixels_tab[1][2] = put_half_y_8, c->put_pixels_tab[1][3] = put_half_xy_8;
    c->avg_pixels_tab[0][0] = avg_copy_16, c->avg_pixels_tab[0][1] = avg_half_x_16;
    c->avg_pixels_tab[0][2] = avg_half_y_16, c->avg_pixels_tab[0][3] = avg_half_xy_16;
    c->avg_pixels_tab[1][0] = avg_copy_8, c->avg_pixels_tab[1][1] = avg_half_x_8;
    c->avg_pixels_tab[1][2] = avg_half_y_8, c->avg_pixels_tab[1][3] = avg_half_xy_8;
#endif
}

void ff_idctdsp_init(IDCTDSPContext *c, struct AVCodecContext *avctx) {
    qilin_c_idctdsp_init(c, avctx);
#ifdef QILIN_VIDEO_SIMD
    // (Only in place of the 8-bit arithmetic they are; its coefficients come in the plain order.)
    if (c->idct_put == ff_simple_idct_put_int16_8bit) c->idct_put = idct_put;
    if (c->idct_add == ff_simple_idct_add_int16_8bit) c->idct_add = idct_add;
#endif
}
