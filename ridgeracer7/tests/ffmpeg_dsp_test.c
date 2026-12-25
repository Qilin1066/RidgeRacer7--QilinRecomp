// The host's vector code in FFmpeg's decoders (ridgeracer7/src/ffmpeg) against FFmpeg's portable C, on random and extreme
// input: the same bytes and the same bits, and nothing written outside the block. No game files.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libavcodec/atrac3plus.h"
#include "libavcodec/avcodec.h"
#include "libavcodec/hpeldsp.h"
#include "libavcodec/idctdsp.h"
#include "libavutil/tx.h"

void qilin_c_hpeldsp_init(HpelDSPContext *c, int flags);
void qilin_c_idctdsp_init(IDCTDSPContext *c, AVCodecContext *avctx);
void qilin_c_atrac3p_ipqf(AVTXContext *dct_ctx, av_tx_fn dct_fn, Atrac3pIPQFChannelCtx *hist, const float *in, float *out);

static uint64_t state = 0x9E3779B97F4A7C15ull;
static uint32_t next(void) {
    state ^= state << 13, state ^= state >> 7, state ^= state << 17;
    return (uint32_t)(state >> 32);
}
static int failed = 0;
#define CHECK(condition, ...) do { if (!(condition)) { if (failed++ < 10) { printf(__VA_ARGS__); printf("\n"); } } } while (0)

enum { kStride = 48, kRows = 24, kPicture = kStride * kRows };

static void motion(void) {
    HpelDSPContext plain, ours;
    static const char *const names[4] = {"whole", "half x", "half y", "half both"};
    qilin_c_hpeldsp_init(&plain, 0);
    ff_hpeldsp_init(&ours, 0);
    for (int round = 0; round < 400; ++round) {
        uint8_t from[kPicture], a[kPicture], b[kPicture];
        const int extreme = round % 3;
        for (int i = 0; i < kPicture; ++i) {
            const uint32_t r = next();
            from[i] = extreme == 1 ? (uint8_t)(r & 1 ? 255 : 0) : extreme == 2 ? (uint8_t)(r & 1 ? 255 : 254) : (uint8_t)r;
            a[i] = b[i] = (uint8_t)(r >> 8);
        }
        for (int average = 0; average < 2; ++average)
            for (int size = 0; size < 2; ++size)
                for (int way = 0; way < 4; ++way) {
                    const int height = size ? (round & 1 ? 4 : 8) : (round & 1 ? 8 : 16);
                    const uint8_t *source = from + kStride + 1 + (round & 7);  // (at any address, as the vectors point)
                    uint8_t *to_a = a + 2 * kStride + 16, *to_b = b + 2 * kStride + 16;
                    (average ? plain.avg_pixels_tab : plain.put_pixels_tab)[size][way](to_a, source, kStride, height);
                    (average ? ours.avg_pixels_tab : ours.put_pixels_tab)[size][way](to_b, source, kStride, height);
                    CHECK(memcmp(a, b, sizeof a) == 0, "motion: %s, %s, %d wide, %d rows", average ? "averaged" : "put", names[way], size ? 8 : 16, height);
                    memcpy(b, a, sizeof b);
                }
    }
}

static void inverse_dct(void) {
    AVCodecContext *avctx = avcodec_alloc_context3(NULL);
    IDCTDSPContext plain, ours;
    if (!avctx) { ++failed; return; }
    qilin_c_idctdsp_init(&plain, avctx);
    ff_idctdsp_init(&ours, avctx);
    CHECK(memcmp(plain.idct_permutation, ours.idct_permutation, sizeof plain.idct_permutation) == 0, "the coefficients' order differs");
    for (int round = 0; round < 60000; ++round) {
        DECLARE_ALIGNED(32, int16_t, block)[64] = {0};
        DECLARE_ALIGNED(32, int16_t, x)[64];
        DECLARE_ALIGNED(32, int16_t, y)[64];
        uint8_t a[16 * 10], b[16 * 10];
        // A few coefficients, as a film's blocks have; rows with their first alone; the whole block; and values past
        // any film's, which wrap.
        const int kind = round % 6;
        const int count = kind == 0 ? 1 : kind == 1 ? 3 : kind == 2 ? 8 : 64;
        const int limit = kind == 5 ? 32768 : kind == 4 ? 2048 : 300;
        for (int i = 0; i < count; ++i) {
            const int at = kind == 0 ? 0 : kind == 2 ? 8 * i : kind == 1 ? (int)(next() % 20) : i;
            block[at] = (int16_t)((int)(next() % (2u * (unsigned)limit)) - limit);
        }
        if (kind == 0) block[0] = (int16_t)(round % 4096 - 2048);
        for (size_t i = 0; i < sizeof a; ++i) a[i] = b[i] = (uint8_t)next();
        memcpy(x, block, sizeof x), memcpy(y, block, sizeof y);
        plain.idct_put(a + 20, 16, x), ours.idct_put(b + 20, 16, y);
        CHECK(memcmp(a, b, sizeof a) == 0, "inverse DCT, put, kind %d", kind);
        memcpy(b, a, sizeof b);
        memcpy(x, block, sizeof x), memcpy(y, block, sizeof y);
        plain.idct_add(a + 20, 16, x), ours.idct_add(b + 20, 16, y);
        CHECK(memcmp(a, b, sizeof a) == 0, "inverse DCT, add, kind %d", kind);
    }
    avcodec_free_context(&avctx);
}

static void filter_bank(void) {
    AVTXContext *context = NULL;
    av_tx_fn transform = NULL;
    const float scale = 32.0f / 32768.0f;
    static Atrac3pIPQFChannelCtx a, b;
    DECLARE_ALIGNED(32, static float, in)[ATRAC3P_FRAME_SAMPLES];
    DECLARE_ALIGNED(32, static float, out_a)[ATRAC3P_FRAME_SAMPLES];
    DECLARE_ALIGNED(32, static float, out_b)[ATRAC3P_FRAME_SAMPLES];
    if (av_tx_init(&context, &transform, AV_TX_FLOAT_MDCT, 1, 16, &scale, 0) < 0) { ++failed; return; }
    for (int round = 0; round < 40; ++round) {
        const int subbands = round % 4 == 3 ? 2 : 16;  // (a bass channel's few)
        memset(in, 0, sizeof in);
        for (int i = 0; i < subbands * ATRAC3P_SUBBAND_SAMPLES; ++i) in[i] = (float)((int32_t)next()) / 65536.0f;
        qilin_c_atrac3p_ipqf(context, transform, &a, in, out_a);
        ff_atrac3p_ipqf(context, transform, &b, in, out_b);
        CHECK(memcmp(out_a, out_b, sizeof out_a) == 0, "the filter bank's samples differ (frame %d)", round);
        CHECK(memcmp(&a, &b, sizeof a) == 0, "the filter bank's history differs (frame %d)", round);
    }
    av_tx_uninit(&context);
}

int main(void) {
    motion();
    inverse_dct();
    filter_bank();
    if (failed) {
        printf("ffmpeg_dsp_test: %d checks failed\n", failed);
        return 1;
    }
    printf("ffmpeg_dsp_test: all passed\n");
    return 0;
}
