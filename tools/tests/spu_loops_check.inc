// The rest of what spu_loops_check.py writes: every loop above from the same registers and memory, all made up, with its
// host version and without. Usage: <program> [cases a loop]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

using spu::quad, spu::splat;

static uint64_t g_random = 88172645463325252ull;
static uint32_t any() {
    g_random ^= g_random << 13, g_random ^= g_random >> 7, g_random ^= g_random << 17;
    return static_cast<uint32_t>(g_random >> 16);
}
static uint32_t below(uint32_t n) { return any() % n; }

// Floats: sound as it is, or with some of the hard ones among it (of any bits, denormal, zeros of both signs, about the
// exponents where a host version hands over, about where x86-64's test of or'd exponents is met, and the SPU's largest).
static uint32_t number(uint32_t hard_in) {
    const uint32_t sign = any() & 0x80000000u, fraction = any() & 0x7fffffu;
    if (hard_in == 0 || below(hard_in) != 0) return sign | (118 + below(12)) << 23 | fraction;
    static constexpr uint32_t kEdges[] = {0, 0, 1, 2, 60, 126, 127, 128, 165, 166, 179, 180, 181, 226, 227, 228, 252, 253, 254, 255};
    switch (below(4)) {
    case 0: return any();
    case 1: return sign | fraction;
    case 2: return sign;
    default: return sign | kEdges[below(20)] << 23 | (below(3) ? fraction : below(2) ? 0u : 0x7fffffu);
    }
}
static uint32_t factor(uint32_t hard_in) { return hard_in && below(hard_in) == 0 ? number(1) : (any() & 0x80000000u) | (120 + below(7)) << 23 | (any() & 0x7fffffu); }
static SpuReg four(uint32_t (*f)(uint32_t), uint32_t hard_in) {
    const uint32_t w0 = f(hard_in), w1 = f(hard_in), w2 = f(hard_in);
    return quad(w0, w1, w2, f(hard_in));
}
static SpuReg address(uint32_t a) { return quad(a, any(), any(), any()); }

alignas(64) static uint8_t g_start[kSpuLocalStore], g_with[kSpuLocalStore], g_without[kSpuLocalStore];

// Where a loop's memory goes: places of its own mostly, else anywhere: over each other, askew, or past the end.
struct Room {
    bool anywhere;
    uint32_t next = below(64) * 16;
    uint32_t take(uint32_t bytes) {
        if (anywhere) return below(4) == 0 ? any() & 0x3ffffu : (0x20000u + below(0x100) * 16u);
        const uint32_t at = next;
        next += bytes + below(4) * 16;
        return at;
    }
};

static void set_up(const Loop& l, SpuReg* r, uint32_t hard_in, uint32_t hard_factor) {
    const std::string_view kernel = l.kernel;
    const int* const n = l.r;
    Room room{below(8) == 0};
    const uint32_t count = 1 + below(below(4) == 0 ? 120 : 20);
    const auto at = [&](int k, uint32_t a) { r[n[k]] = address(a); };
    const auto counter = [&](int i, int end, uint32_t step) {
        const uint32_t from = below(3) * step;
        r[n[i]] = address(from), r[n[end]] = address(from + step * count - (step == 2 ? below(2) : 0));
    };
    const auto ones = [&](int k) { r[n[k]] = below(2) ? quad(0x3F800000u, 0xBF800000u, 0x3F800000u, 0xBF800000u) : quad(0xBF800000u, 0x3F800000u, 0xBF800000u, 0x3F800000u); };
    const auto mask = [&](int k) { r[n[k]] = below(2) ? quad(0xffffffffu, 0, 0xffffffffu, 0) : quad(0, 0xffffffffu, 0, 0xffffffffu); };
    if (kernel == "mix") {
        at(0, room.take(32 * count)), at(1, below(8) ? room.take(32 * count) : r[n[0]].w[0]), counter(2, 3, 2);
    } else if (kernel == "accumulate") {
        const uint32_t base = room.take(0);
        at(3, base), at(0, room.take(16 * count) - base), at(1, room.take(16 * count)), counter(2, 4, 1);
    } else if (kernel == "ramp") {
        at(0, room.take(32 * count)), at(1, below(4) ? room.take(32 * count) : r[n[0]].w[0]), counter(2, 7, 2);
        for (int k = 3; k < 7; ++k) r[n[k]] = four(factor, hard_factor);
    } else if (kernel == "resample") {
        at(0, room.take(32 * count));
        const uint32_t from = room.take(0);
        at(3, from), counter(2, 5, 1);
        static constexpr float kSteps[] = {0.5f, 1.0f, 0.9187f, 1.3333f, 2.7f, 0.0f, -0.4f};
        r[n[1]] = four(factor, hard_factor), r[n[4]] = four(factor, hard_factor);
        r[n[1]].w[0] = hard_factor && below(hard_factor) == 0 ? number(1) : std::bit_cast<uint32_t>(static_cast<float>(below(3000)) * 0.01f);
        r[n[4]].w[0] = std::bit_cast<uint32_t>(kSteps[below(7)]);
        r[16] = splat(0x3F800000u), r[17] = splat(0x4B000000u);
    } else if (kernel == "multiply_spectra") {
        for (int k = 0; k < 3; ++k) at(k, room.take(32 * count));
        counter(3, 4, 1);
        r[n[5]] = quad(0x04050607u, 0x00010203u, 0x0C0D0E0Fu, 0x08090A0Bu), r[n[6]] = quad(0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u);
        r[n[7]] = quad(0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu);
    } else if (kernel == "accumulate_parts") {
        const uint32_t base = room.take(0);
        at(4, base), at(0, room.take(32 * count)), at(1, room.take(16 * count) - base), at(2, room.take(16 * count) - base), counter(3, 6, 1);
        r[n[5]] = below(2) ? splat(0x3DCCCCCCu) : four(factor, hard_factor);
    } else if (kernel == "fft_two" || kernel == "fft_two_scaled") {
        const uint32_t x = room.take(64 * count), y = room.take(64 * count);
        const bool same = below(2) != 0;
        at(1, x), at(2, y), at(3, same ? x : room.take(64 * count)), at(4, same ? y : room.take(64 * count)), counter(0, 5, 1);
        if (kernel == "fft_two_scaled") r[n[6]] = four(factor, hard_factor);
    } else if (kernel == "fft_group" || kernel == "fft_group_scaled") {
        const bool same = below(2) != 0;
        for (int k = 1; k < 5; ++k) at(k, room.take(32 * count));
        static constexpr int kOther[] = {1, 3, 2, 4};
        for (int k = 0; k < 4; ++k) at(5 + k, same ? r[n[kOther[k]]].w[0] : room.take(32 * count));
        counter(0, 9, 1);
        for (int k = 10; k < (kernel == "fft_group" ? 16 : 17); ++k) r[n[k]] = four(factor, hard_factor);
    } else if (kernel == "fft_first") {
        const uint32_t limit = 16u << below(6), bytes = 4 * limit;
        at(0, room.take(16 * limit)), at(4, room.take(16 * limit)), at(5, room.take(8 * limit)), at(1, below(4) ? r[n[5]].w[0] : room.take(8 * limit));
        r[n[2]] = splat(0), r[n[3]] = splat(0), at(6, bytes), at(7, 2 * bytes), at(8, 3 * bytes), at(9, limit);
        r[n[10]] = below(2) ? quad(0x04050607u, 0x14151617u, 0x0C0D0E0Fu, 0x1C1D1E1Fu) : quad(0x14151617u, 0x04050607u, 0x1C1D1E1Fu, 0x0C0D0E0Fu);
        mask(11), r[22] = splat(0);
    } else if (kernel == "fft_groups") {
        const uint32_t m = 4u << (2 * below(3)), step = 2 * m, limit = step * (2 + below(8));
        at(6, room.take(16 * limit)), at(7, room.take(8 * limit)), at(8, m), at(9, step), at(10, limit), at(11, m / 4), at(12, 32 * m), at(13, 24 * m);
        at(0, step), at(1, 16 * step + 8 * m);
        for (int k = 2; k < 6; ++k) at(k, room.take(8 * limit));
        ones(14), mask(15), r[46] = splat(0), r[47] = splat(1);
    } else if (kernel == "grain_scale") {
        const uint32_t base = room.take(0), i = 4 * below(50), scale_at = below(8) ? room.take(16) + 4 * below(4) : base + 16 * i + 4 * below(200);
        at(0, 16 * i), at(1, i), at(2, base), at(3, scale_at), at(4, i + 1 + below(4 * count)), at(5, below(2) ? 4096 : i + 1 + below(4 * count));
        const uint32_t w = factor(hard_factor);
        if (scale_at + 4 <= kSpuLocalStore && (scale_at & 3u) == 0) std::memcpy(g_start + scale_at, &w, 4);
    } else if (kernel == "grain_rise") {
        const uint32_t length = count * 5, i = below(3) ? below(20) : below(length);
        r[n[0]] = splat(i), at(1, room.take(4 * length + 64) + 4 * i), at(3, length);
        r[n[3]].w[1] = below(4000), r[n[3]].w[2] = below(12000), r[n[3]].w[3] = below(8) ? 0x40000000u + below(1u << 24) : below(2);
        r[n[2]] = spu::cuflt(r[n[3]], 0);
    } else if (kernel == "grain_fall") {
        const uint32_t from = below(300), i = from + 4 * below(20), end = i + 1 + below(4 * count);
        at(0, room.take(16 * count + 32) + 4 * below(4)), at(1, i), at(4, below(2) ? 0x3000 : i + 1 + below(4 * count));
        r[n[2]] = quad(end, 100, from, 0x40000000u + below(1u << 24)), r[n[3]] = quad(from, 0x40000000u + below(1u << 24), below(8) ? end : from, 100);
    } else if (kernel == "grain_add") {
        const uint32_t i = 4 * below(50);
        at(0, room.take(64 * count)), at(1, i), at(2, room.take(64 * count) - 16 * i), at(3, 4 * i + 1 + below(16 * count)), at(4, below(2) ? 3072 : i + 1 + below(4 * count));
    } else if (kernel == "grain_mix") {
        const uint32_t i = 4 * below(20);
        at(0, below(8) ? 16 * below(64) : room.take(0) - 0x1DC80u), at(1, room.take(64 * count) & 0xffff), at(2, i), r[n[3]] = splat(factor(hard_factor)), at(4, i + 1 + below(4 * count));
    } else if (kernel == "grain_clip") {
        const uint32_t i = 4 * below(49), offset = 16 * i;
        at(0, offset), at(1, below(16) ? 0x1DC80 + offset : 0x20000), at(2, i), at(3, below(8) ? 16 * below(0x1000) : 0x1DC80 + 16 * below(200));
        r[10] = splat(0x1C), r[11] = splat(0xBF800000u), r[12] = splat(0x3F800000u);
        for (uint32_t a = 0x1DC80; a < 0x1DC80 + 3200; a += 4) {  // (many past 1)
            const uint32_t w = number(hard_factor ? 200 : 0) + (below(3) == 0 ? 0x01000000u : 0u);
            std::memcpy(g_start + a, &w, 4);
        }
        const uint32_t w = factor(hard_factor);
        std::memcpy(g_start + (r[n[3]].w[0] & 0x3fff0u) + 0x1C, &w, 4);
    } else if (kernel == "grain_mean" || kernel == "grain_less_mean") {
        const uint32_t rounds = below(4) ? 1 + below(400) : 800, i = 800 - rounds, length = below(8) ? 8 + below(60) : 1 + below(8);
        const uint32_t to = room.take(4 * (rounds + 64)) + 4 * below(4);
        at(0, to), at(1, to + 4 * length), at(4, i), at(6, 800);  // (the end is in the code as a number, too)
        // (The words beside the length: which of the two loops, among them, and numbers as bits.)
        r[n[5]] = spu::cuflt(quad(length, 0x40000000u + below(1u << 24), 0x3F000000u + below(1u << 23), kernel == "grain_mean" ? below(8) == 0 : 1), 0);
        r[n[2]] = four(below(2) ? number : factor, hard_in);
    } else if (kernel == "light_trail") {
        // One of a car's trails: up to sixteen points at up to fifteen past places, and the program's numbers.
        const uint32_t points = 1 + below(16), from = below(4), turns = from + 1 + below(16), kind = below(2);
        const auto half = [](uint32_t a, uint32_t h) {
            uint8_t* const p = g_start + ((a & (kSpuLocalStore - 1)) ^ 2u);
            const auto v = static_cast<uint16_t>(h);
            std::memcpy(p, &v, 2);
        };
        at(0, room.take(32 * (points + 1) * (turns - from))), r[n[1]] = splat(from * 0x00010001u), r[n[2]] = splat(below(16) * 0x00010001u);
        r[n[3]] = splat(room.take(256)), r[n[4]] = splat(room.take(256)), at(5, turns), at(6, room.take(0x230)), at(7, room.take(0x580)), at(8, room.take(0x400));
        r[n[9]] = four(factor, hard_factor), r[n[10]] = splat(4 * kind), at(11, room.take(16)), at(12, room.take(16) + 8 * kind), at(13, room.take(16) + 2 * kind - 0x9980u);
        at(14, below(16) ? 0x3000 : 0x3004);
        half(r[n[6]].w[0] + 4, below(16) ? points : below(18));
        for (uint32_t k = 0; k < 16; ++k) half(r[n[7]].w[0] + 0x50 * k + 0x48, below(16));
        const uint32_t record = r[n[11]].w[0] & 0x3fff0u, first = below(200), indices = room.take(4 * (points + 1) * (turns - from) + 0x200) + (below(16) ? 0 : below(4));
        std::memcpy(g_start + record, &indices, 4);
        half(record + 8, first), half(r[n[13]].w[0] + 0x9980u, below(200)), half(r[n[12]].w[0] + 4, below(64) ? below(200) : 0xfff0);
        std::memcpy(r[47].w, g_start + record, 16);
        r[20] = r[n[11]], r[29] = r[47], r[42] = splat(8), r[46] = splat(4), r[48] = splat(0x9980), r[49] = splat(0xC), r[57] = splat(0xFFFF);
    } else if (kernel == "fill_quads" || kernel == "copy_quads" || kernel == "copy_askew") {
        const uint32_t rounds = below(6) ? 1 + below(60) : 1 + below(0x1000), step = static_cast<uint32_t>(n[4]);
        at(0, room.take(16 * rounds) + (below(8) ? 0 : below(16)));
        if (n[1] >= 0) at(1, below(8) ? room.take(16 * rounds + 16) + below(16) : r[n[0]].w[0] + 16 * below(40));
        if (kernel == "fill_quads") r[n[2]] = below(2) ? splat(0) : four(number, hard_in);
        if (kernel == "copy_askew") {
            const uint32_t from = below(16) * 0x01010101u;
            r[n[2]] = below(4) ? spu::a(quad(0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu), splat(from)) : four(number, hard_in);
        }
        at(3, rounds * step + (n[5] ? 0 : below(step)));
    } else if (kernel == "voice_steps") {
        const uint32_t to = room.take(0x100) + (below(8) ? 0 : 4 * below(4));
        at(1, to), at(2, room.take(32) + below(16)), at(3, below(16));
        const uint32_t i = below(8) ? 0 : below(14);
        r[n[0]] = quad(0, i, 0, i);
        r[21] = quad(0, 1, 0, 1), r[20] = quad(0, 14, 0, 14), r[18] = splat(0xFFFF8000u), r[17] = splat(0xFFFF0000u);
    } else if (kernel == "voice_filter") {
        const uint32_t to = room.take(0x100) + (below(4) ? 0 : 4 * below(4)), past = below(8) ? 0 : 4 * below(28);
        r[n[0]] = four(number, hard_in), r[n[1]] = four(number, hard_in);
        r[n[2]] = splat(to + past), r[n[5]] = splat(to + 0x70);
        for (const int k : {3, 4}) r[n[k]] = quad(any() & 0x80000000u | (122 + below(6)) << 23 | (any() & 0x7fffffu), factor(hard_factor), factor(hard_factor), factor(hard_factor));
    } else if (kernel == "voice_out") {
        const uint32_t i = below(4) ? 0 : below(28), done = below(300);
        at(0, done), at(1, i), at(2, room.take(0x100) + (below(4) ? 0 : 4 * below(4))), at(3, room.take(32 * 28)), at(4, 27 - i), at(5, done + 1 + below(60)), r[n[6]] = splat(factor(hard_factor));
    } else if (kernel == "nitro_places") {
        const uint32_t rounds = below(4) ? 16 : 1 + below(16), from = room.take(80 * rounds);
        at(1, from), at(2, from + 80), at(3, from + 80 * rounds + 80), at(0, below(3) ? room.take(80 * rounds) : from + 80 * below(3) - 80);
    } else if (kernel == "fill_ahead") {
        // (Then, by pairs to the end: other registers the loop reads, and the constant each holds.)
        const uint32_t from = below(2) ? 0 : below(30), limit = below(8) ? from + below(300) : below(0x10000), count_at = room.take(16) + 16 * below(64) - static_cast<uint32_t>(n[4]);
        r[n[0]] = splat(from * 0x00010001u), at(1, below(8) ? count_at + 0x1000 + 16 * below(64) : any() & 0x3ffffu), at(3, count_at);
        r[n[2]] = below(2) ? splat(0xffffffffu) : four(number, hard_in);
        for (int k = 5; n[k + 1] != 0; k += 2) r[n[k]] = splat(static_cast<uint32_t>(n[k + 1]));
        const SpuReg count = splat(limit * 0x00010001u);
        std::memcpy(g_start + ((count_at + static_cast<uint32_t>(n[4])) & 0x3fff0u), &count, 16);
    } else {
        std::printf("spu_loops_check: no registers known for %s\n", l.kernel);
        std::exit(2);
    }
}

int main(int argc, char** argv) {
    const int cases = argc > 1 ? std::atoi(argv[1]) : 2000;
    spu::enter_single_mode();
    int wrong = 0;
    for (const Loop& l : kLoops) {
        int ran = 0, bad = 0;
        for (int c = 0; c < cases; ++c) {
            // A quarter all sound, the rest with a hard one in so many (all of them, at the last).
            static constexpr uint32_t kHard[] = {0, 2000, 200, 1}, kHardFactors[] = {0, 0, 0, 100, 5};
            const uint32_t hard_in = kHard[c & 3], hard_factor = kHardFactors[below(5)];
            for (uint32_t a = 0; a < kSpuLocalStore; a += 4) {
                const uint32_t w = number(hard_in);
                std::memcpy(g_start + a, &w, 4);
            }
            SpuReg start[128]{}, with[128], without[128];
            uint32_t p_with[128]{}, p_without[128]{};
            for (SpuReg& r : start) r = four(number, hard_in);
            set_up(l, start, hard_in, hard_factor);
            if (std::string_view(l.kernel).starts_with("fft_first") || std::string_view(l.kernel) == "fft_groups") {
                // Their factors are in memory: numbers of that size, mostly.
                const uint32_t table = start[l.r[std::string_view(l.kernel) == "fft_first" ? 5 : 7]].w[0] & 0x3fff0u;
                for (uint32_t a = table; a < table + 0x2000 && a < kSpuLocalStore; a += 4) {
                    const uint32_t w = factor(hard_factor);
                    std::memcpy(g_start + a, &w, 4);
                }
            }
            // Whether the host version does anything here.
            std::memcpy(with, start, sizeof start), std::memcpy(g_with, g_start, sizeof g_start);
            spu::g_loops_on = true;
            l.host(with, p_with, g_with);
            ran += std::memcmp(with[l.r[0]].w, start[l.r[0]].w, 16) != 0;

            std::memcpy(with, start, sizeof start), std::memcpy(without, start, sizeof start);
            std::memcpy(g_with, g_start, sizeof g_start), std::memcpy(g_without, g_start, sizeof g_start);
            l.lifted(with, p_with, g_with);
            spu::g_loops_on = false;
            l.lifted(without, p_without, g_without);
            const char* what = std::memcmp(g_with, g_without, sizeof g_with) != 0 ? "memory" : nullptr;
            int which = 0;
            for (int r = 0; r < 128 && !what; ++r) {
                // (A zero's sign may differ in a register, where nothing can tell.)
                for (int w = 0; w < 4; ++w)
                    if (with[r].w[w] != without[r].w[w] && ((with[r].w[w] | without[r].w[w]) & 0x7fffffffu) != 0) what = "register", which = r;
                if (!what && p_with[r] != p_without[r]) what = "scalar", which = r;
            }
            if (what && ++bad <= 3) std::printf("  %s %s, case %d: %s %d differs\n", l.kernel, l.name, c, what, which);
        }
        std::printf("%-18s %s: %d cases, the host version ran in %d, %d differ\n", l.kernel, l.name, cases, ran, bad);
        wrong += bad + (ran * 4 < cases);  // (one that hardly runs proves nothing)
    }
    std::printf(wrong ? "FAILED\n" : "ok\n");
    return wrong != 0;
}
