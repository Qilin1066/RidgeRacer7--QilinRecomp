// How lifted functions are called (cpu.hpp's QILIN_GUEST_FN, where it has one: a calling convention in which the function
// called saves nothing for its caller): what a caller holds, in general and in vector registers, outlives the call; so does
// what the runtime holds that called it, and when a C++ exception of the game's leaves lifted code half way.
#include <bit>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "qilin/rt/cpu.hpp"

#ifndef QILIN_GUEST_FN
#define QILIN_GUEST_FN
#endif

using namespace qilin::rt;

namespace {
int failures = 0;
void check(bool good, const char* what) {
    if (good) return;
    std::fprintf(stderr, "guest_abi_test: %s\n", what);
    ++failures;
}
volatile uint32_t g_pad = 0;  // the landing pad the deepest call sends an exception to (0: it returns)
constexpr uint32_t kFrame = 0x1000, kPad = 0x20000, kOther = 0x30000;
}  // namespace

// Declared with it and defined without, as the lifter writes them.
QILIN_GUEST_FN void guest_outer(Cpu& c);
QILIN_GUEST_FN void guest_middle(Cpu& c);
QILIN_GUEST_FN void guest_inner(Cpu& c);

// Uses every register there is, and calls the runtime.
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
void guest_inner(Cpu& c) {
    uint64_t r[14];
    double f[14];
    for (int i = 0; i < 14; ++i) r[i] = c.r[i] * 3 + 1, f[i] = c.f[i] * 0.5;
    for (int round = 0; round < 5; ++round)
        for (int i = 0; i < 14; ++i) r[i] += r[(i + 5) % 14] ^ static_cast<uint64_t>(round), f[i] += f[(i + 3) % 14];
    c.hooks->system_call(c, 0);
    if (g_pad) {
        c.lr = g_pad;
        c.r[1] = kFrame;
        eh_return(c);
    }
    for (int i = 0; i < 14; ++i) c.r[16 + i] = r[i], c.f[16 + i] = f[i];
}

#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
void guest_middle(Cpu& c) {
    const uint64_t a = c.r[3], b = c.r[4], d = c.r[5], e = c.r[6], g = c.r[7], h = c.r[8], k = c.r[9], l = c.r[10];
    const double p = c.f[1], q = c.f[2], s = c.f[3], t = c.f[4], u = c.f[5], v = c.f[6], w = c.f[7], x = c.f[8];
    guest_inner(c);
    c.r[11] = a + 2 * b + 3 * d + 4 * e + 5 * g + 6 * h + 7 * k + 8 * l;
    c.f[11] = p + 2 * q + 3 * s + 4 * t + 5 * u + 6 * v + 7 * w + 8 * x;
    guest_inner(c);
    c.r[12] = (a ^ b) + (d ^ e) + (g ^ h) + (k ^ l);
}

namespace {
void start(Cpu& c) {
    const uint64_t kept = c.r[3] * 7;
    guest_middle(c);
    c.r[13] = kept;
}
void at_pad(Cpu& c, uint32_t pad) { c.r[13] = pad; }
}  // namespace

void guest_outer(Cpu& c) {
    static constexpr uint32_t kPads[] = {kPad};
    run_with_landing_pads(c, &start, &at_pad, kPads);
}

int main() {
    alignas(16) static uint8_t memory[0x2000];
    static const CpuHooks hooks{[](Cpu&, uint32_t) {}, [](Cpu& c, uint32_t) { ++c.r[15]; }, [](Cpu&, uint32_t, const char*) {}, [](Cpu&) { return uint64_t{0}; },
                                [](Cpu&, uint32_t) {}};
    const LiftedFunction functions[] = {{0x10000, &guest_outer}};  // (called through a pointer, as the runtime does)
    uint64_t held[12];
    double floats[12];
    for (int i = 0; i < 12; ++i) held[i] = 0x1111111111111111ull * static_cast<unsigned>(i + 1), floats[i] = 1.25 * i;
    for (const uint32_t pad : {0u, kPad, kOther}) {
        Cpu c;
        c.mem = memory;
        c.hooks = &hooks;
        c.r[1] = 0x1100;
        write64(memory, kFrame, 0x1100);  // the frame's back chain: this activation's
        for (unsigned i = 3; i <= 10; ++i) c.r[i] = i * 1000 + 7, c.f[i - 2] = i * 0.75;
        g_pad = pad;
        bool passed = false;
        try {
            functions[0].fn(c);
        } catch (const GuestUnwind& e) {
            passed = e.pad == kOther && e.sp == kFrame;
        }
        for (int i = 0; i < 12; ++i) held[i] = std::rotl(held[i], 3), floats[i] += 1;
        check(passed == (pad == kOther), "an exception for a pad nobody here has goes on to the runtime, and no other does");
        check(c.r[15] == (pad ? 1u : 2u), "the runtime was called from lifted code");
        if (pad == 0) {
            uint64_t sum = 0;
            double weighed = 0;
            for (unsigned i = 3; i <= 10; ++i) sum += (i - 2) * (i * 1000 + 7), weighed += (i - 2) * (i * 0.75);
            check(c.r[11] == sum && c.f[11] == weighed, "what lifted code holds outlives a call");
            check(c.r[13] == (3 * 1000 + 7) * 7, "what the body of a function with landing pads holds outlives a call");
        }
        if (pad == kPad) check(c.r[13] == kPad, "an exception reaches its landing pad");
    }
    for (int i = 0; i < 12; ++i)
        check(held[i] == std::rotl(0x1111111111111111ull * static_cast<unsigned>(i + 1), 9) && floats[i] == 1.25 * i + 3, "what the runtime holds outlives lifted code");
    if (!failures) std::puts("guest_abi: all checks passed");
    return failures != 0;
}
