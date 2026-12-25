// The host versions of SPU loops (runtime/include/qilin/rt/spu_loops.hpp) against the same loops written plainly here, a
// quadword at a time with the helpers lifted code uses. Made-up sound, no game: tools/tests/spu_loops_check.py holds them
// to the game's own loops, on a computer that has it; this one runs everywhere, ARM64 too.
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include "qilin/rt/spu.hpp"
#include "qilin/rt/spu_fp.hpp"
#include "qilin/rt/spu_loops.hpp"

#if QILIN_SPU_HOST_SINGLE
using namespace qilin::rt;
using spu::quad, spu::splat, spu::load, spu::store, spu::fa, spu::fs, spu::fm, spu::fma, spu::fnms;

namespace {

uint32_t below(uint32_t n) {
    static uint64_t random = 88172645463325252ull;
    random ^= random << 13, random ^= random >> 7, random ^= random << 17;
    return static_cast<uint32_t>(random >> 16) % n;
}
// Sound: about 1, a zero now and then; many a product and sum on either side of 2 (x86-64's test of a fused form).
uint32_t number() { return below(50) == 0 ? below(2) << 31 : below(2) << 31 | (120 + below(9)) << 23 | below(1u << 23); }
SpuReg numbers() { return quad(number(), number(), number(), number()); }
uint32_t bits(float v) { return std::bit_cast<uint32_t>(v); }

alignas(64) uint8_t g_start[kSpuLocalStore], g_host[kSpuLocalStore], g_plain[kSpuLocalStore];
int g_wrong = 0;

void begin() {
    for (uint32_t at = 0; at < kSpuLocalStore; at += 16) store(g_start, at, numbers());
}
void ready() { std::memcpy(g_host, g_start, sizeof g_start), std::memcpy(g_plain, g_start, sizeof g_start); }
void compare(const char* what, uint32_t done, uint32_t expected) {
    if (done == expected && std::memcmp(g_host, g_plain, sizeof g_host) == 0) return;
    ++g_wrong;
    std::printf("%s: did %u of %u iterations%s\n", what, done, expected, done == expected ? ", and not as the plain loop does them" : "");
}
void same(const char* what, const SpuReg& got, uint32_t expected) {
    if (got.w[0] == expected) return;
    ++g_wrong;
    std::printf("%s: a register is %08x, not %08x\n", what, got.w[0], expected);
}

SpuReg swapped(const SpuReg& x) { return spu::shuffle<0x04050607u, 0x00010203u, 0x0C0D0E0Fu, 0x08090A0Bu>(x, x); }
SpuReg even_pairs(const SpuReg& x) { return spu::shuffle<0x00010203u, 0x00010203u, 0x08090A0Bu, 0x08090A0Bu>(x, x); }

void mixer() {
    for (const uint32_t count : {2u, 5u, 6u, 9u, 64u}) {
        const uint32_t to = 0x1000, from = below(2) ? to : 0x4000;
        ready();
        SpuReg d = splat(to), s = splat(from), i = splat(0);
        spu::loops::mix(g_host, d, s, i, splat(2 * count));
        const uint32_t done = i.w[0] / 2, whole = (count - 1) / 4 * 4;  // (it does four at once, and leaves the last)
        for (uint32_t at = 0; at < 32 * done; at += 16) store(g_plain, to + at, fa(load(g_plain, to + at), load(g_plain, from + at)));
        compare("mix", done, whole), same("mix", d, to + 32 * done), same("mix", s, from + 32 * done);

        ready();
        SpuReg offset = splat(0x100), other = splat(0x5000), j = splat(0);
        spu::loops::accumulate(g_host, offset, other, j, splat(0x800), splat(count));
        for (uint32_t at = 0; at < 16 * j.w[0]; at += 16) store(g_plain, 0x900 + at, fa(load(g_plain, 0x900 + at), load(g_plain, 0x5000 + at)));
        compare("accumulate", j.w[0], (count - 1) / 2 * 2);
    }
}
void ramps() {
    for (const uint32_t count : {2u, 7u, 128u}) {
        ready();
        SpuReg d = splat(0x1000), s = splat(0x4000), i = splat(0), g0 = numbers(), g1 = numbers();
        const SpuReg step0 = splat(bits(0.001f)), step1 = splat(bits(-0.002f));
        SpuReg p0 = g0, p1 = g1;
        spu::loops::ramp(g_host, d, s, i, g0, g1, step0, step1, splat(2 * count));
        for (uint32_t k = 0; k < i.w[0] / 2; ++k) {
            p0 = fa(p0, step0), p1 = fa(p1, step1);
            store(g_plain, 0x1000 + 32 * k, fm(load(g_plain, 0x4000 + 32 * k), p0)), store(g_plain, 0x1010 + 32 * k, fm(load(g_plain, 0x4010 + 32 * k), p1));
        }
        compare("ramp", i.w[0] / 2, count - 1), same("ramp", g0, p0.w[0]), same("ramp", g1, p1.w[0]);
    }
}
void resampler() {
    for (const float step : {0.5f, 0.9187f, 1.0f, 2.3f}) {
        ready();
        const uint32_t count = 100;
        SpuReg d = splat(0x1000), at = quad(bits(3.25f), 0, 0, 0), i = splat(0), plain = at;
        const SpuReg up = quad(bits(step), 0, 0, 0), one = splat(bits(1.0f));
        spu::loops::resample(g_host, d, at, i, splat(0x8000), up, splat(count));
        for (uint32_t k = 0; k < i.w[0]; ++k) {
            const auto whole = static_cast<uint32_t>(std::bit_cast<float>(plain.w[0]));
            const SpuReg part = fs(splat(plain.w[0]), splat(bits(static_cast<float>(whole)))), rest = fs(one, part);
            const uint32_t from = 0x8000 + 32 * whole;
            spu::RunCheck run;
            store(g_plain, 0x1000 + 32 * k, fma(load(g_plain, from + 32), part, fm(load(g_plain, from), rest, run), run));
            store(g_plain, 0x1010 + 32 * k, fma(load(g_plain, from + 48), part, fm(load(g_plain, from + 16), rest)));
            plain = fa(plain, up);
        }
        compare("resample", i.w[0], count - 1), same("resample", at, plain.w[0]);
    }
}
void spectra() {
    ready();
    const uint32_t count = 65;
    const SpuReg swap = quad(0x04050607u, 0x00010203u, 0x0C0D0E0Fu, 0x08090A0Bu), low = quad(0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u),
                 high = quad(0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu);
    SpuReg d = splat(0x1000), x = splat(0x4000), y = splat(0x8000), i = splat(0);
    spu::loops::multiply_spectra(g_host, d, x, y, i, splat(count), swap, low, high);
    for (uint32_t at = 0; at < 32 * i.w[0]; at += 16) {
        const SpuReg u = load(g_plain, 0x4000 + at), v = load(g_plain, 0x8000 + at), r = fm(u, v), s = fm(swapped(u), v);
        const SpuReg real = fs(even_pairs(r), even_pairs(swapped(r))), imaginary = fa(even_pairs(s), even_pairs(swapped(s)));
        store(g_plain, 0x1000 + at, spu::selb(real, imaginary, quad(0, 0xffffffffu, 0, 0xffffffffu)));
    }
    compare("multiply_spectra", i.w[0], count - 1);

    ready();
    SpuReg from = splat(0x4000), real = splat(0x100), imaginary = splat(0x900), j = splat(0);
    const SpuReg scale = splat(0x3DCCCCCCu);
    spu::loops::accumulate_parts(g_host, from, real, imaginary, j, splat(0x1000), scale, splat(count));
    for (uint32_t k = 0; k < j.w[0]; ++k) {
        const SpuReg a = fm(load(g_plain, 0x4000 + 32 * k), scale), b = fm(load(g_plain, 0x4010 + 32 * k), scale);
        store(g_plain, 0x1100 + 16 * k, fa(quad(a.w[0], a.w[2], b.w[0], b.w[2]), load(g_plain, 0x1100 + 16 * k)));
        store(g_plain, 0x1900 + 16 * k, fa(quad(a.w[1], a.w[3], b.w[1], b.w[3]), load(g_plain, 0x1900 + 16 * k)));
    }
    compare("accumulate_parts", j.w[0], count - 1);
}

// A quadword of a butterfly: `alone` if y3's fused form is outside the checked run.
void plain_butterfly(const uint32_t (&x)[4], const uint32_t (&y)[4], uint32_t at, const spu::loops::Factors& f, const SpuReg* scale, bool alone) {
    spu::RunCheck run;
    const SpuReg x0 = load(g_plain, x[0] + at), x1 = load(g_plain, x[1] + at), x2 = load(g_plain, x[2] + at), x3 = load(g_plain, x[3] + at);
    const SpuReg d = fs(x0, x2), e = fs(x1, x3), s = fa(x0, x2), t = fa(x1, x3);
    const SpuReg e_turned = fma(f.third_b, swapped(e), fm(e, f.third_a, run), run), d_turned = fma(f.second_b, swapped(d), fm(d, f.second_a, run), run);
    const SpuReg u = fs(s, t), v = fs(d_turned, e_turned);
    SpuReg out[4] = {fa(s, t), fma(f.first_b, swapped(u), fm(f.first_a, u, run), run), fa(d_turned, e_turned), {}};
    out[3] = alone ? fma(f.first_b, swapped(v), fm(f.first_a, v)) : fma(f.first_b, swapped(v), fm(f.first_a, v, run), run);
    for (unsigned j = 0; j < 4; ++j) store(g_plain, y[j] + at, scale ? fm(out[j], *scale) : out[j]);
}
SpuReg factor() {
    const auto one = [] { return below(2) << 31 | (118 + below(9)) << 23 | below(1u << 23); };
    return quad(one(), one(), one(), one());
}
void transform() {
    for (const bool scaled : {false, true})
        for (const bool in_place : {false, true}) {
            ready();
            const uint32_t count = 40, x[4] = {0x1000, 0x2000, 0x3000, 0x4000};
            const uint32_t y[4] = {in_place ? x[0] : 0x8000, in_place ? x[2] : 0x9000, in_place ? x[1] : 0xa000, in_place ? x[3] : 0xb000};
            const spu::loops::Factors f{factor(), factor(), factor(), factor(), factor(), factor()};
            const SpuReg scale = splat(bits(0.03125f));
            SpuReg i = splat(0), a[4], b[4];
            for (unsigned j = 0; j < 4; ++j) a[j] = splat(x[j]), b[j] = splat(y[j]);
            if (scaled)
                spu::loops::fft_group_scaled(g_host, i, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], splat(count), f.second_a, f.second_b, f.third_a, f.third_b, f.first_a, f.first_b, scale);
            else
                spu::loops::fft_group(g_host, i, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], splat(count), f.second_a, f.second_b, f.third_a, f.third_b, f.first_a, f.first_b);
            for (uint32_t k = 0; k < i.w[0]; ++k)
                for (const uint32_t half : {0u, 16u}) plain_butterfly(x, y, 32 * k + half, f, scaled ? &scale : nullptr, half == 16 && !scaled);
            compare(scaled ? "fft_group_scaled" : "fft_group", i.w[0], count - 1), same("fft_group", b[3], y[3] + 32 * i.w[0]);

            ready();
            SpuReg n = splat(0), p = splat(x[0]), q = splat(x[1]), sum = splat(in_place ? x[0] : 0x8000), difference = splat(in_place ? x[1] : 0x9000);
            const uint32_t to = sum.w[0], other = difference.w[0];
            if (scaled) spu::loops::fft_two_scaled(g_host, n, p, q, sum, difference, splat(count), scale);
            else spu::loops::fft_two(g_host, n, p, q, sum, difference, splat(count));
            for (uint32_t at = 0; at < 64 * n.w[0]; at += 16) {
                const SpuReg v = load(g_plain, x[0] + at), w = load(g_plain, x[1] + at);
                spu::RunCheck run;
                const SpuReg once = fm(v, scale);
                store(g_plain, to + at, scaled ? fma(w, scale, once, run) : fa(v, w));
                store(g_plain, other + at, !scaled ? fs(v, w) : at % 64 == 48 ? fnms(w, scale, once) : fnms(w, scale, once, run));
            }
            compare(scaled ? "fft_two_scaled" : "fft_two", n.w[0], count - 1);
        }
}
// A pass's groups, and its first pass, whose factors are read from memory.
void passes() {
    for (const bool forward : {false, true}) {
        const SpuReg signs = forward ? quad(0x3F800000u, 0xBF800000u, 0x3F800000u, 0xBF800000u) : quad(0xBF800000u, 0x3F800000u, 0xBF800000u, 0x3F800000u);
        const SpuReg minus = forward ? quad(0, 0xffffffffu, 0, 0xffffffffu) : quad(0xffffffffu, 0, 0xffffffffu, 0);
        for (uint32_t at = 0x20000; at < 0x24000; at += 16) store(g_start, at, factor());
        const SpuReg zero = splat(0);
        const auto turned = [&](const SpuReg& b) { return spu::selb(b, fs(zero, b), minus); };
        for (const uint32_t m : {4u, 16u}) {
            ready();
            const uint32_t step = 2 * m, limit = 8 * step, to = 0x10000, x[4] = {0x1000, 0x3000, 0x5000, 0x7000};
            SpuReg g = splat(step), third = splat(16 * step + 8 * m), a[4];
            for (unsigned j = 0; j < 4; ++j) a[j] = splat(x[j]);
            spu::loops::fft_groups(g_host, g, third, a[0], a[1], a[2], a[3], splat(to), splat(0x20000), splat(m), splat(step), splat(limit), splat(m / 4), splat(32 * m), splat(24 * m), signs, minus);
            const uint32_t done = (g.w[0] - step) / step;
            for (uint32_t k = 0; k < done; ++k) {
                const uint32_t at = step * (k + 1), out = to + 16 * at, read = 8 * m * k;
                const SpuReg near = load(g_plain, 0x20000 + 4 * at), far = load(g_plain, 0x20000 + 8 * at);
                const spu::loops::Factors f{splat(near.w[0]), fm(splat(near.w[1]), signs), fs(zero, splat(near.w[1])), fm(splat(near.w[0]), signs), splat(far.w[0]), turned(splat(far.w[1]))};
                const uint32_t from[4] = {x[0] + read, x[1] + read, x[2] + read, x[3] + read}, y[4] = {out, out + 16 * m, out + 8 * m, out + 24 * m};
                for (uint32_t byte = 0; byte < 8 * m; byte += 16) plain_butterfly(from, y, byte, f, nullptr, byte % 32 == 16);
            }
            compare("fft_groups", done, 6), same("fft_groups", a[3], x[3] + 8 * m * done), same("fft_groups", third, 16 * step + 8 * m + 32 * m * done);
        }
        ready();
        const uint32_t limit = 128, quarter = 4 * limit, x = 0x1000, to = 0x10000, table = 0x20000;
        SpuReg out = splat(to), far = splat(table), offset = zero, i = zero;
        const SpuReg choose = forward ? quad(0x04050607u, 0x14151617u, 0x0C0D0E0Fu, 0x1C1D1E1Fu) : quad(0x14151617u, 0x04050607u, 0x1C1D1E1Fu, 0x0C0D0E0Fu);
        spu::loops::fft_first(g_host, out, far, offset, i, splat(x), splat(table), splat(quarter), splat(2 * quarter), splat(3 * quarter), splat(limit), choose, minus);
        const uint32_t done = i.w[0] / 4;
        for (uint32_t k = 0; k < done; ++k) {
            const auto part = [&](uint32_t base) { return load(g_plain, base + 16 * k); };
            const SpuReg x0 = part(x), x1 = part(x + quarter), x2 = part(x + 2 * quarter), x3 = part(x + 3 * quarter), n = part(table), h = part(table + quarter);
            const SpuReg own0 = load(g_plain, table + 32 * k), own1 = load(g_plain, table + 32 * k + 16);
            const auto odd = [&](const SpuReg& w) { return turned(even_pairs(swapped(w))); };
            spu::RunCheck run;
            const SpuReg d = fs(x0, x2), e = fs(x1, x3), s = fa(x0, x2), t = fa(x1, x3);
            const SpuReg d_turned = fma(swapped(d), odd(n), fm(d, even_pairs(n), run), run), e_turned = fma(swapped(e), odd(h), fm(e, even_pairs(h), run), run);
            const auto low = [](const SpuReg& p, const SpuReg& q) { return quad(p.w[0], p.w[1], q.w[0], q.w[1]); };
            const auto high = [](const SpuReg& p, const SpuReg& q) { return quad(p.w[2], p.w[3], q.w[2], q.w[3]); };
            const SpuReg s0 = low(s, d_turned), s1 = high(s, d_turned), t0 = low(t, e_turned), t1 = high(t, e_turned), u0 = fs(s0, t0), u1 = fs(s1, t1);
            store(g_plain, to + 64 * k, fa(s0, t0)), store(g_plain, to + 64 * k + 32, fa(s1, t1));
            store(g_plain, to + 64 * k + 16, fma(turned(splat(own0.w[1])), swapped(u0), fm(splat(own0.w[0]), u0)));
            store(g_plain, to + 64 * k + 48, fma(turned(splat(own1.w[1])), swapped(u1), fm(splat(own1.w[0]), u1)));
        }
        const uint32_t left = limit / 4 - 1;
        compare("fft_first", done, done == left ? left : left - 1);  // (two at once where vectors are of eight)
    }
}
// x / d as the SPU's compilers write it, in one checked run: done again exactly if a lane is past the host's range.
SpuReg plain_divided(const SpuReg& x, const SpuReg& d, const SpuReg& e) {
    spu::RunCheck run;
    const SpuReg near = fm(x, e, run, spu::any_zero), rest = fnms(near, d, x, run, spu::any_zero), mean = fma(rest, e, near, run);
    if (!run.any()) return mean;
    const SpuReg exact = fm(x, e);
    return fma(fnms(exact, d, x), e, exact);
}
SpuReg plain_estimate(const SpuReg& d) { return spu::fi(d, spu::frest(d)); }
SpuReg from_word(const uint8_t* ls, uint32_t at) { return spu::rotqby(load(ls, at & ~15u), at); }

// The race's engine sounds (SPU_Sound_r): recordings scaled, faded, added and mixed in, held between -1 and 1.
void engine_sounds() {
    for (const uint32_t count : {3u, 8u, 33u}) {
        ready();
        const SpuReg scale = splat(bits(0.731f));
        spu::set_ls_word(g_host, 0x800, scale.w[0]), spu::set_ls_word(g_plain, 0x800, scale.w[0]);
        SpuReg offset = splat(0), i = splat(0);
        spu::loops::grain_scale(g_host, offset, i, splat(0x1000), splat(0x800), splat(4 * count), splat(4096));
        for (uint32_t at = 0; at < 16 * i.w[0]; at += 16) store(g_plain, 0x1000 + at, fm(load(g_plain, 0x1000 + at), scale));
        compare("grain_scale", i.w[0], 4 * (count - 1)), same("grain_scale", offset, 64 * (count - 1));

        ready();
        SpuReg from = splat(0x4000), j = splat(0);
        spu::loops::grain_add(g_host, from, j, splat(0x1000), splat(16 * count), splat(3072));
        for (uint32_t at = 0; at < 16 * j.w[0]; at += 16) store(g_plain, 0x1000 + at, fa(load(g_plain, 0x1000 + at), load(g_plain, 0x4000 + at)));
        compare("grain_add", j.w[0], 4 * (count - 1)), same("grain_add", from, 0x4000 + 64 * (count - 1));

        ready();
        const uint32_t sound = spu::loops::kGrainSound;
        SpuReg to = splat(0x40), mixed = splat(0x4000), k = splat(0);
        spu::loops::grain_mix(g_host, to, mixed, k, scale, splat(4 * count));
        for (uint32_t at = 0; at < 16 * k.w[0]; at += 16) store(g_plain, sound + 0x40 + at, fma(load(g_plain, 0x4000 + at), scale, load(g_plain, sound + 0x40 + at)));
        compare("grain_mix", k.w[0], 4 * (count - 1)), same("grain_mix", to, 0x40 + 64 * (count - 1));

        ready();
        const uint32_t first = 200 - 4 * count;
        SpuReg out = splat(16 * first), in = splat(sound + 16 * first), n = splat(first);
        spu::loops::grain_clip(g_host, out, in, n, splat(0x800));
        const SpuReg one = splat(bits(1.0f)), minus_one = splat(bits(-1.0f)), last = splat(spu::ls_word(g_plain, 0x81C));
        for (uint32_t at = sound + 16 * first; at < sound + 16 * n.w[0]; at += 16) {
            SpuReg x = load(g_plain, at);
            x = spu::selb(x, minus_one, spu::fcgt(minus_one, x)), x = spu::selb(x, one, spu::fcgt(x, one));
            store(g_plain, at, fm(x, last));
        }
        compare("grain_clip", n.w[0] - first, 4 * (count - 1));
    }
}
void engine_fades() {
    for (const uint32_t length : {24u, 61u, 256u}) {
        // The fade in: four samples an iteration, and on by one.
        ready();
        const uint32_t d = 0x1004;
        const SpuReg by = splat(bits(static_cast<float>(length))), e = plain_estimate(by);
        SpuReg i = splat(0), at = splat(d);
        spu::loops::grain_rise(g_host, i, at, by, splat(length));
        for (uint32_t k = 0; k < i.w[0]; ++k) {
            const SpuReg factor = plain_divided(spu::cuflt(quad(k, k + 1, k + 2, k + 3), 0), by, e);
            for (uint32_t j = 0; j < 4; ++j) spu::set_ls_word(g_plain, d + 4 * (k + j), fm(splat(spu::ls_word(g_plain, d + 4 * (k + j))), splat(factor.w[j])).w[0]);
        }
        compare("grain_rise", i.w[0], length - 1), same("grain_rise", at, d + 4 * (length - 1));

        // The fade out: the square of what is left of it.
        ready();
        const uint32_t from = 40, end = from + length;
        SpuReg to = splat(d), n = splat(from);
        spu::loops::grain_fall(g_host, to, n, splat(end), splat(from), splat(0x3000));
        for (uint32_t k = from; k < n.w[0]; k += 4) {
            const SpuReg factor = plain_divided(fs(spu::cuflt(splat(end), 0), spu::cuflt(quad(k, k + 1, k + 2, k + 3), 0)), by, e);
            for (uint32_t j = 0; j < 4; ++j) {
                const uint32_t a = d + 16 + 4 * (k - from + j);
                spu::set_ls_word(g_plain, a, fm(splat(factor.w[j]), fm(splat(factor.w[j]), splat(spu::ls_word(g_plain, a)))).w[0]);
            }
        }
        const uint32_t rounds = (length + 3) / 4 - 1, done = (n.w[0] - from) / 4;
        compare("grain_fall", done, done == rounds ? rounds : rounds / 2 * 2);  // (two at once where vectors are of eight)
        same("grain_fall", to, d + 16 * done);
    }
}
void engine_means() {
    for (const bool less : {false, true})
        for (const uint32_t length : {8u, 23u}) {
            ready();
            const uint32_t d = 0x1008, first = 500, end = 800;
            // (The length's last word is zero in one of the two loops: its lane is divided by nothing, exactly.)
            const SpuReg by = quad(bits(static_cast<float>(length)), bits(1.0f), bits(3.0f), less ? bits(1.0f) : 0u), e = plain_estimate(by);
            SpuReg at = splat(d), ahead = splat(d + 4 * length), sum = numbers(), old = numbers(), i = splat(first), total = sum, before = old;
            const uint32_t held = less ? spu::loops::grain_less_mean(g_host, at, ahead, sum, old, i, by, splat(end)) : spu::loops::grain_mean(g_host, at, ahead, sum, old, i, by, splat(end));
            for (uint32_t k = 0; k < i.w[0] - first; ++k) {
                const uint32_t a = d + 4 * k;
                total = fa(fs(total, before), from_word(g_plain, a + 4 * length)), before = from_word(g_plain, a);
                const SpuReg mean = plain_divided(total, by, e);
                spu::set_ls_word(g_plain, a, (less ? fs(before, mean) : mean).w[0]);
            }
            const char* const what = less ? "grain_less_mean" : "grain_mean";
            compare(what, i.w[0] - first, end - first - 1), same(what, sum, total.w[0]), same(what, old, before.w[0]), same(what, splat(held), 0);
        }
}
uint32_t half(const uint8_t* ls, uint32_t at) { return at & 2u ? spu::ls_word(ls, at - 2) & 0xffffu : spu::ls_word(ls, at) >> 16; }
void set_half(uint8_t* ls, uint32_t at, uint32_t h) {
    const uint32_t w = spu::ls_word(ls, at & ~3u);
    spu::set_ls_word(ls, at & ~3u, at & 2u ? (w & 0xffff0000u) | (h & 0xffffu) : (w & 0xffffu) | h << 16);
}
// The light trails behind the cars: a strip of vertices and its indices, from a trail's points and a car's past places.
void trails() {
    for (const uint32_t count : {1u, 4u, 7u, 16u}) {
        constexpr uint32_t kPoints = 0x1000, kCar = 0x2000, kMatrices = 0x3000, kTo = 0x8000, kIndices = 0x20000, kRecord = 0x5000, kVertices = 0x5100, kNext = 0x5200;
        const uint32_t rounds = 1 + below(12), first = 2 * below(50), odd = below(2), before = below(16), alpha_at = 4 * below(2), strip = 2 * (count + 1);
        set_half(g_start, kPoints + 4, count);
        for (uint32_t k = 0; k < 16; ++k) set_half(g_start, kCar + 0x50 * k + 0x48, below(16));
        spu::set_ls_word(g_start, kRecord, kIndices + 2 * odd), set_half(g_start, kRecord + 8, first), set_half(g_start, kNext, 7), set_half(g_start, kVertices + 4, 3);
        ready();
        const SpuReg colour = numbers();
        SpuReg vertex = splat(kTo), turn = splat(0), place = splat(before * 0x00010001u), then = splat(0x6000), now = splat(0x7000);
        spu::loops::light_trail(g_host, vertex, turn, place, then, now, splat(rounds + 1), splat(kPoints), splat(kCar), splat(kMatrices), colour, splat(alpha_at), splat(kRecord), splat(kVertices),
                                splat(kNext - 0x9980u), splat(0x3f000));
        uint32_t last = 0x6000, moved = 0x7000, to = kTo;
        // (All its arithmetic is in the lifted code's checked runs, which test their results once, at the end.)
        spu::RunCheck check;
        const auto mul = [&](const SpuReg& a, const SpuReg& b) { return fm(a, b, check, spu::any_zero); };
        const auto add = [&](const SpuReg& a, const SpuReg& b) { return fa(a, b, check, spu::any_zero); };
        const auto mul_add = [&](const SpuReg& a, const SpuReg& b, const SpuReg& c) { return fma(a, b, c, check, spu::any_zero); };
        const auto word = [&](uint32_t at) { return splat(spu::ls_word(g_plain, at)); };
        const auto whole = [&](const SpuReg& v) { return spu::cfltu(mul(v, splat(bits(255.0f))), 0); };
        for (uint32_t k = 0; k < rounds; ++k, to += 16 * strip, std::swap(last, moved)) {
            const uint32_t at = kCar + 0x50 * ((before + 1 + k) & 15u), matrix = kMatrices + 64 * half(g_plain, at + 0x48);
            const SpuReg m0 = load(g_plain, matrix), m1 = load(g_plain, matrix + 16), m2 = load(g_plain, matrix + 32), m3 = load(g_plain, matrix + 48);
            const auto turned = [&](uint32_t row) { return mul_add(m2, word(at + 16 * row + 8), mul_add(m1, word(at + 16 * row + 4), mul(m0, word(at + 16 * row)))); };
            const SpuReg c0 = turned(0), c1 = turned(1), c2 = turned(2), c3 = add(mul_add(m2, word(at + 56), mul(m0, word(at + 48))), mul_add(m1, word(at + 52), m3));
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t point = kPoints + 0x10 + 32 * i;
                SpuReg v = add(mul_add(c2, word(point + 8), mul(c0, word(point))), mul_add(c1, word(point + 4), c3));
                const SpuReg tinted = mul(load(g_plain, point + 16), colour), opaque = whole(tinted);
                const SpuReg alpha = whole(mul(mul(splat(tinted.w[3]), word(at + 0x40 + alpha_at)), splat(bits(0.5f))));
                for (uint32_t& w : v.w) w = w == 0x80000000u ? 0u : w;
                v.w[3] = (opaque.w[0] & 0xffu) << 24 | (opaque.w[1] & 0xffu) << 16 | (opaque.w[2] & 0xffu) << 8 | (alpha.w[0] & 0xffu);
                store(g_plain, to + 32 * i, load(g_plain, last + 16 * i)), store(g_plain, to + 32 * i + 16, v), store(g_plain, moved + 16 * i, v);
            }
            store(g_plain, to + 32 * count, load(g_plain, last)), store(g_plain, to + 32 * count + 16, load(g_plain, moved));
        }
        if (check.any()) ++g_wrong, std::puts("light_trail: numbers past the test's range");
        for (uint32_t i = 0; i < strip * rounds; ++i) set_half(g_plain, kIndices + 2 * (odd + first + i), 7 + i);
        set_half(g_plain, kRecord + 8, first + strip * rounds), set_half(g_plain, kNext, 7 + strip * rounds), set_half(g_plain, kVertices + 4, 3 + strip * rounds);
        compare("light_trail", turn.w[0] & 0xffffu, rounds), same("light_trail", vertex, to), same("light_trail", then, last), same("light_trail", now, moved);
        same("light_trail", place, ((before + rounds) & 15u) * 0x00010001u);
    }
}
// Memory filled with one quadword, but for the last.
void fills() {
    for (const uint32_t count : {0u, 1u, 2u, 3u, 300u}) {
        ready();
        spu::set_ls_word(g_host, 0x1008, count), spu::set_ls_word(g_plain, 0x1008, count);
        const SpuReg value = below(2) ? splat(0xffffffffu) : numbers();
        const uint32_t next = below(3), expected = count > next + 1 ? count - next - 1 : 0;
        const uint32_t done = spu::fill_ahead(g_host, 0x2000, splat(next * 0x00010001u), value, 0x1000, 8);
        for (uint32_t i = 0; i < expected; ++i) store(g_plain, 0x2000 + 16 * (next + i), value);
        compare("fill_ahead", done, expected);
        // (Its count in what it would fill, and past the end of the memory.)
        if (count == 300) {
            compare("fill_ahead over its count", spu::fill_ahead(g_host, 0x800, splat(0), value, 0x1000, 8), 0);
            compare("fill_ahead past the end", spu::fill_ahead(g_host, 0x3ff00, splat(0), value, 0x1000, 8), 0);
        }
    }
}
void copies() {
    for (const uint32_t rounds : {4u, 5u, 40u}) {
        ready();
        const SpuReg value = below(2) ? splat(0) : numbers(), shift = spu::a(quad(0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu), splat(below(16) * 0x01010101u));
        const uint32_t filled = spu::fill_quads(g_host, 0x2000, value, rounds), copied = spu::copy_quads(g_host, 0x4000, 0x6000, rounds), turned = spu::copy_askew(g_host, 0x5000, 0x7003, shift, rounds);
        for (uint32_t k = 0; k + 1 < rounds; ++k) {
            store(g_plain, 0x2000 + 16 * k, value), store(g_plain, 0x4000 + 16 * k, load(g_plain, 0x6000 + 16 * k));
            store(g_plain, 0x5000 + 16 * k, spu::shufb(load(g_plain, 0x7000 + 16 * k), load(g_plain, 0x7010 + 16 * k), shift));
        }
        compare("fill_quads", filled, rounds - 1), compare("copy_quads", copied, rounds - 1), compare("copy_askew", turned, rounds - 1);
        compare("copy_quads over itself", spu::copy_quads(g_host, 0x4010, 0x4000, 8), 0), compare("copy_askew over itself", spu::copy_askew(g_host, 0x4010, 0x4000, shift, 8), 0);
        compare("fill_quads past the end", spu::fill_quads(g_host, 0x3ffe0, value, 8), 0), compare("copy_askew past the end", spu::copy_askew(g_host, 0x4000, 0x3ffe0, shift, 3), 0);
    }
}
// The sound core's compressed voices: a block taken apart, filtered, and given to the channels.
void voices() {
    for (const uint32_t shift : {0u, 5u, 12u, 15u}) {
        const uint32_t block = 0x1002, samples = 0x2010 + 4 * below(4), bytes = 13;
        ready();
        SpuReg i = splat(0), to = splat(samples - 0x10);
        spu::loops::voice_steps(g_host, i, to, splat(block), splat(shift));
        for (uint32_t k = 0; k < 2 * bytes; ++k) {
            const uint32_t half = g_plain[spu::ls_index(block + k / 2)] >> (k % 2 ? 4 : 0) & 15u;
            const auto whole = static_cast<int32_t>(half >= 8 ? half * 4096 - 65536 : half * 4096);
            spu::set_ls_word(g_plain, samples + 4 * k, bits(static_cast<float>(whole >> shift)));
        }
        compare("voice_steps", i.w[1], bytes), same("voice_steps", to, samples - 0x10 + 8 * bytes);

        ready();
        SpuReg older = numbers(), old = numbers(), at = splat(samples - 0x10), s1 = older, s0 = old;
        const SpuReg k0 = splat(bits(1.796875f)), k1 = splat(bits(-0.8125f));
        spu::loops::voice_filter(g_host, older, old, at, k0, k1, splat(samples - 0x10 + 0x70));
        spu::RunCheck check;
        for (uint32_t k = 0; k < 27; ++k) {
            const SpuReg v = fa(spu::rotqby(load(g_plain, (samples + 4 * k) & ~15u), samples + 4 * k), fma(s0, k0, fm(s1, k1, check, spu::any_zero), check, spu::any_zero), check, spu::any_zero);
            spu::set_ls_word(g_plain, samples + 4 * k, v.w[0] == 0x80000000u ? 0 : v.w[0]);
            s1 = s0, s0 = v;
        }
        compare("voice_filter", (at.w[0] + 0x10 - samples) / 4, 27);
        for (uint32_t w = 0; w < 4; ++w) same("voice_filter", splat(old.w[w] & 0x7fffffffu), s0.w[w] & 0x7fffffffu), same("voice_filter", splat(older.w[w] & 0x7fffffffu), s1.w[w] & 0x7fffffffu);

        ready();
        const uint32_t first = below(20), wanted = 1 + below(40), rounds = std::min(28 - first, wanted) - 1;
        const SpuReg volume = splat(number());
        SpuReg done = splat(100), n = splat(first), from = splat(samples - 0x10), out = splat(0x8000), left = splat(27 - first);
        spu::loops::voice_out(g_host, done, n, from, out, left, splat(100 + wanted), volume);
        for (uint32_t k = 0; k < 2 * rounds; ++k) store(g_plain, 0x8000 + 16 * k, fm(splat(spu::ls_word(g_plain, samples + 4 * (k / 2))), volume));
        compare("voice_out", done.w[0] - 100, rounds), same("voice_out", n, first + rounds), same("voice_out", from, samples - 0x10 + 4 * rounds);
        same("voice_out", out, 0x8000 + 32 * rounds), same("voice_out", left, 27 - first - rounds);
    }
}
// The nitro's flames: the first 66 bytes of each record of 80.
void records() {
    for (const uint32_t rounds : {1u, 2u, 16u}) {
        ready();
        SpuReg to = splat(0x2000), from = splat(0x4000), next = splat(0x4050);
        spu::loops::nitro_places(g_host, to, from, next, splat(0x4050 + 0x50 * rounds));
        for (uint32_t k = 0; k + 1 < rounds; ++k)
            for (uint32_t b = 0; b < 66; ++b) g_plain[spu::ls_index(0x2000 + 0x50 * k + b)] = g_plain[spu::ls_index(0x4000 + 0x50 * k + b)];
        compare("nitro_places", (to.w[0] - 0x2000) / 0x50, rounds - 1), same("nitro_places", from, 0x4000 + 0x50 * (rounds - 1)), same("nitro_places", next, 0x4050 + 0x50 * (rounds - 1));
    }
}
// Where a loop's memory overlaps, wraps or is askew, or its floats are large, nothing may be done.
void refusals() {
    ready();
    const auto refused = [](const char* what, uint32_t to, uint32_t from) {
        SpuReg d = splat(to), s = splat(from), i = splat(0);
        spu::loops::mix(g_host, d, s, i, splat(64));
        compare(what, i.w[0], 0);
    };
    refused("mix over itself", 0x1010, 0x1000), refused("mix askew", 0x1004, 0x4000), refused("mix past the end", 0x3ff00, 0x4000);
    spu::set_ls_word(g_host, 0x1008, 0x7f7fffffu), spu::set_ls_word(g_plain, 0x1008, 0x7f7fffffu);
    refused("mix of the largest", 0x1000, 0x4000);
    spu::g_loops_on = false;
    refused("mix turned off", 0x2000, 0x4000);
    spu::g_loops_on = true;
}

}  // namespace

int main() {
    spu::g_loops_on = true;
    spu::enter_single_mode();
    if (!spu::relaxed_run()) return std::puts("spu_loops: not the relaxed mode, nothing to check"), 0;
    for (int round = 0; round < 20; ++round) begin(), mixer(), ramps(), resampler(), spectra(), transform(), passes(), engine_sounds(), engine_fades(), engine_means(), trails(), fills(), copies(), voices(), records(), refusals();
    std::puts(g_wrong ? "spu_loops: FAILED" : "spu_loops: ok");
    return g_wrong != 0;
}
#else
int main() {
    std::puts("spu_loops: this host has no vectors: no host versions");
    return 0;
}
#endif
