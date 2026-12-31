// Which of the game's functions a run entered, for a test build lifted with `qilin lift --coverage` (nothing else includes
// this). With RR7_COVERAGE=<file> the file is written again every two seconds while the game runs, a line each:
// "ppu 00010200", "spu 03 00a80" (the program's number and the address in it). tools/coverage.py puts runs together and
// names what none of them reached.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace qilin::rt {

inline constexpr uint32_t kCoveredCode = 32u << 20, kCoveredPrograms = 256, kSpuStore = 256u << 10;
inline uint8_t covered_ppu[kCoveredCode / 4];
inline uint8_t covered_spu[kCoveredPrograms * (kSpuStore / 4)];

// (Plain stores: any thread's write of the same 1 will do.)
inline void entered(uint32_t address) {
    if (address < kCoveredCode) covered_ppu[address / 4] = 1;
}
inline void entered_spu(uint32_t program, uint32_t address) {
    if (program < kCoveredPrograms) covered_spu[(program * kSpuStore + (address & (kSpuStore - 1))) / 4] = 1;
}

inline void write_coverage(const std::string& path) {
    const std::string made = path + ".new";
    std::FILE* const f = std::fopen(made.c_str(), "wb");
    if (!f) return;
    for (uint32_t i = 0; i < sizeof covered_ppu; ++i)
        if (covered_ppu[i]) std::fprintf(f, "ppu %08x\n", i * 4);
    for (uint32_t i = 0; i < sizeof covered_spu; ++i)
        if (covered_spu[i]) std::fprintf(f, "spu %02x %05x\n", i * 4 / kSpuStore, i * 4 % kSpuStore);
    if (std::fclose(f) != 0) return;
    std::remove(path.c_str());
    (void)std::rename(made.c_str(), path.c_str());
}
inline const bool coverage_started = [] {
    const char* const path = std::getenv("RR7_COVERAGE");
    if (!path || !*path) return false;
    std::thread([file = std::string(path)] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            write_coverage(file);
        }
    }).detach();
    return true;
}();

}  // namespace qilin::rt
