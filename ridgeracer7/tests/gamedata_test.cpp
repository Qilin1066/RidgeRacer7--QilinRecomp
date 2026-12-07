// Exercise the real game-data import with synthetic guest callbacks. No game or GPU.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

#include "kernel.hpp"
#include "qilin/rt/report.hpp"
#include "sfo.hpp"

namespace {
std::vector<uint8_t> memory(1u << 20);
rr7::GameInfo info;
int32_t answer = 1;
bool expected_new = true;
unsigned callbacks = 0;

void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); std::exit(1); }
}

void callback(rr7::Cpu& c, uint32_t target) {
    check(target == 0x1234 && c.r[2] == 0x5678, "callback descriptor");
    check(rr7::load32(static_cast<uint32_t>(c.r[4]) + 4) == (expected_new ? 1u : 0u), "new/existing data flag");
    rr7::store32(static_cast<uint32_t>(c.r[3]), static_cast<uint32_t>(answer));
    // A valid description is deliberately supplied even for OK_CANCEL: it must
    // neither create new data nor overwrite existing data on that result.
    rr7::store32(static_cast<uint32_t>(c.r[5]), 0x2000);
    c.lr = 0xdead;
    ++callbacks;
}

uint64_t run_check() {
    rr7::Cpu c;
    const qilin::rt::CpuHooks hooks{callback, nullptr, nullptr, nullptr, nullptr};
    c.hooks = &hooks;
    c.r[2] = 0xabcd; c.lr = 0xef01;
    c.r[3] = 0; c.r[4] = 0x1000; c.r[5] = 0; c.r[6] = 0x1100;
    const auto imports = rr7::gamedata_imports();
    check(imports.size() == 1, "game-data import");
    imports[0].handler(c);
    check(c.r[2] == 0xabcd && c.lr == 0xef01, "callback restores TOC and LR");
    return c.r[3];
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
const GameInfo& game() { return info; }
uint32_t load32(uint32_t at) { return static_cast<uint32_t>(qilin::rt::read32(memory.data(), at)); }
void store32(uint32_t at, uint32_t value) { qilin::rt::write32(memory.data(), at, value); }
uint32_t allocate(uint32_t size, uint32_t) { check(size < 0x8000, "allocation size"); return 0x8000; }
}  // namespace rr7

namespace qilin::rt {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char* format, ...) { std::fprintf(stderr, "unexpected fatal: %s\n", format); std::abort(); }
}  // namespace qilin::rt

int main() {
    info.hdd = std::filesystem::temp_directory_path() /
        ("qilin-rr7-gamedata-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(info.hdd);
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x1000), "BLJS10001");
    rr7::store32(0x1100, 0x1234); rr7::store32(0x1104, 0x5678);
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x2000), "Original title");
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x2000 + 2688), "BLJS10001");
    const auto folder = info.hdd / "game" / "BLJS10001";

    check(run_check() == 0, "OK_CANCEL must return CELL_OK for absent data (issue #2)");
    check(!std::filesystem::exists(folder), "OK_CANCEL must not create data");
    answer = -1;
    check(run_check() == 0x8002cb01u, "callback errors must still fail");
    check(!std::filesystem::exists(folder), "failed callback must not create data");
    answer = 0;
    check(run_check() == 0, "OK must succeed");
    check(std::filesystem::is_directory(folder / "USRDIR"), "OK creates USRDIR");
    expected_new = false;
    answer = 1;
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x2000), "Replacement title");
    check(run_check() == 0, "OK_CANCEL must return CELL_OK for existing data");
    const auto sfo = qilin::Sfo::load(folder / "PARAM.SFO");
    check(sfo && sfo->text("TITLE") == "Original title", "OK_CANCEL must not overwrite the description");
    check(callbacks == 4, "all checks invoked the callback");
    std::filesystem::remove_all(info.hdd);
    std::puts("game-data regression passed");
}
