#include <cstdio>
#include <cstdint>
#include <vector>
#include "textures.hpp"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

int main() {
    rr7::TextureUnit t;
    t.format = 1u | (2u << 4) | (0x81u << 8) | (17u << 16);
    t.rect = (1u << 16) | 1u;
    t.control3 = 1u << 20;
    t.remap = 0xaaff;
    int failed = 0;
    {
        auto crossing = t;
        crossing.format = 1u | (2u << 4) | (0x85u << 8) | (1u << 16);
        crossing.rect = (2u << 16) | 1u;
        crossing.address = 0xfffffffcu;
        if (rr7::texture_extent(crossing)) { ++failed; std::fprintf(stderr, "accepted texture beyond the guest address space\n"); }
    }
    for (const unsigned levels : {17u, 32u, 65535u}) {
        t.format = (t.format & 0xffffu) | (levels << 16);
        if (rr7::texture_extent(t)) { ++failed; std::fprintf(stderr, "accepted excessive texture levels: %u\n", levels); }
    }
#if defined(_WIN32)
    // The only guest byte is immediately followed by inaccessible memory.
    SYSTEM_INFO info{}; GetSystemInfo(&info);
    auto* pages = static_cast<uint8_t*>(VirtualAlloc(nullptr, info.dwPageSize * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!pages) return 2;
    DWORD previous = 0;
    if (!VirtualProtect(pages + info.dwPageSize, info.dwPageSize, PAGE_NOACCESS, &previous)) { VirtualFree(pages, 0, MEM_RELEASE); return 2; }
    auto* byte = pages + info.dwPageSize - 1;
    *byte = 0x7b;
    t.format = 1u | (2u << 4) | (0xa1u << 8) | (1u << 16); // linear B8, one byte
    t.control3 |= 1;
    const auto result = rr7::decode_texture(t, byte);
    if (!result || result->rgba != std::vector<uint8_t>({0x7b,0x7b,0x7b,0x7b})) ++failed;
    VirtualFree(pages, 0, MEM_RELEASE);
#endif
    return failed ? 1 : 0;
}
