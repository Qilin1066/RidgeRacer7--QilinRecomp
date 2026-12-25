// The host's unpacker of the archive's packs (qilin/rt/native_unpack.hpp) against the plain decoder below, which copies a
// byte at a time as the game's code does: the same memory left, to the last byte past the output, unpacked apart from the
// input and over it, in one go and in slices of time; and what it must leave to the lifted body.
#include <cstdio>
#include <cstring>
#include <vector>

#include "qilin/rt/cpu.hpp"
#include "qilin/rt/native_unpack.hpp"

namespace {

using namespace qilin::rt;

int failures = 0;
#define CHECK(x) \
    do { \
        if (!(x)) std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), ++failures; \
    } while (0)

constexpr uint32_t kState = 0x100, kOutput = 0x1000;
constexpr uint32_t kMemory = 0x80000;

uint32_t g_random = 12345;
uint32_t random_below(uint32_t n) {
    g_random = g_random * 1664525u + 1013904223u;
    return (g_random >> 8) % n;
}

uint64_t g_ticks = 0;
uint64_t ticks(Cpu&) { return g_ticks += 100; }

// Random packed data that unpacks to `size` bytes or a little more; the distances kept inside what is there.
std::vector<uint8_t> make_pack(uint32_t size, uint32_t& unpacked) {
    std::vector<uint8_t> in;
    unpacked = 0;
    while (unpacked < size) {
        if (unpacked == 0 || random_below(3) == 0) {
            const uint32_t n = random_below(8) == 0 ? 1 + random_below(256) : 1 + random_below(12);
            in.push_back(static_cast<uint8_t>(n - 1));
            in.push_back(0xFF);
            for (uint32_t i = 0; i < n; ++i) in.push_back(static_cast<uint8_t>(random_below(256)));
            unpacked += n;
        } else {
            const uint32_t furthest = unpacked < 2040 ? unpacked : 2040;
            const uint32_t back = random_below(2) ? 1 + random_below(furthest < 20 ? furthest : 20) : 1 + random_below(furthest);
            const uint32_t token = (back - 1) << 5 | random_below(32);
            if (token > 0xFEFF) continue;
            in.push_back(static_cast<uint8_t>(token));
            in.push_back(static_cast<uint8_t>(token >> 8));
            unpacked += (token & 31) + 3;
        }
    }
    return in;
}

// The game's own way, one token.
void plain_token(uint8_t* m) {
    uint32_t src = unpack_detail::be32(m + kState + 4), dst = unpack_detail::be32(m + kState + 12);
    const uint32_t token = m[src] | uint32_t{m[src + 1]} << 8;
    src += 2;
    if (token > 0xFEFF) {
        const uint32_t n = (token & 0xFF) + 1;
        std::memmove(m + dst, m + src, n);
        src += n, dst += n;
    } else {
        for (uint32_t i = 0, n = (token & 31) + 3; i < n; ++i, ++dst) m[dst] = m[dst - (token >> 5) - 1];
    }
    unpack_detail::put_be32(m + kState + 4, src);
    unpack_detail::put_be32(m + kState + 12, dst);
}
bool done(const uint8_t* m) { return unpack_detail::be32(m + kState + 4) >= unpack_detail::be32(m + kState); }

std::vector<uint8_t> laid_out(const std::vector<uint8_t>& in, uint32_t at) {
    std::vector<uint8_t> m(kMemory, 0xA5);
    std::memcpy(m.data() + at, in.data(), in.size());
    unpack_detail::put_be32(m.data() + kState, at + static_cast<uint32_t>(in.size()));
    unpack_detail::put_be32(m.data() + kState + 4, at);
    unpack_detail::put_be32(m.data() + kState + 12, kOutput);
    return m;
}

}  // namespace

int main() {
    CpuHooks hooks{};
    hooks.time_base = ticks;
    Cpu c{};
    c.hooks = &hooks;
    for (int round = 0; round < 120; ++round) {
        uint32_t unpacked = 0;
        const std::vector<uint8_t> in = make_pack(1 + random_below(round < 40 ? 300 : 100000), unpacked);
        const auto stored = static_cast<uint32_t>(in.size());
        // After the output, or over it as the game has it: the input's end at (or a little past) the output's.
        const bool apart = round % 3 == 0, timed = round % 2 == 0;
        const uint32_t gap = random_below(64) + (stored > unpacked ? stored - unpacked : 0);
        const uint32_t at = apart ? kOutput + unpacked + 7 : kOutput + unpacked + gap - stored;
        std::vector<uint8_t> want = laid_out(in, at), got = laid_out(in, at);
        while (!done(want.data())) plain_token(want.data());
        c.mem = got.data();
        g_ticks = 0xFFFFFF80u;  // (the 32 bits it keeps wrap on the way)
        unsigned calls = 0;
        do {
            c.r[3] = kState;
            c.r[4] = timed ? 250 : 0x7FFFFFFF;
            if (!native_unpack(c)) plain_token(got.data());  // (a run over its own input: the lifted body's)
            else if (!timed) CHECK(c.r[3] == 1);
            CHECK(++calls < 100000);
        } while (!done(got.data()) && calls < 100000);
        CHECK(want == got);
        // (Over its input with less room than the data needs, the output overtakes it, for both alike.)
        if (apart) CHECK(unpack_detail::be32(got.data() + kState + 12) == kOutput + unpacked);
        if (timed && unpacked > 90000) CHECK(calls > 2);  // (it stopped when its time was up)
    }
    // Input whose end isn't at a token's: past it, and the game's answer is 0.
    {
        std::vector<uint8_t> m = laid_out({0x05, 0xFF, 1, 2, 3, 4, 5, 6}, 0x4000);
        unpack_detail::put_be32(m.data() + kState, 0x4004);
        c.mem = m.data(), c.r[3] = kState, c.r[4] = 0x7FFFFFFF;
        CHECK(native_unpack(c) && c.r[3] == 0 && unpack_detail::be32(m.data() + kState + 4) == 0x4008);
    }
    // Output about to run over the state, and a distance from before address 0: the state as it was, for the lifted body.
    {
        std::vector<uint8_t> m = laid_out({0x05, 0xFF, 1, 2, 3, 4, 5, 6}, 0x4000);
        unpack_detail::put_be32(m.data() + kState + 12, kState - 3);
        const std::vector<uint8_t> before = m;
        c.mem = m.data(), c.r[3] = kState, c.r[4] = 0x7FFFFFFF;
        CHECK(!native_unpack(c) && m == before);
        m = laid_out({0xE0, 0xFE}, 0x4000);
        unpack_detail::put_be32(m.data() + kState + 12, 8);
        const std::vector<uint8_t> low = m;
        CHECK(!native_unpack(c) && m == low);
    }
    if (failures) return std::printf("%d failure(s)\n", failures), 1;
    std::puts("native_unpack: as the plain decoder");
    return 0;
}
