// Exercise the real game-data import with synthetic guest callbacks. No game or GPU.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "kernel.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"
#include "sfo.hpp"

namespace {
std::vector<uint8_t> memory(1u << 20);
rr7::GameInfo info;
int32_t answer = 1;
bool expected_new = true;
bool reenter = false, collision = false, collision_has_file = true;
unsigned callbacks = 0;
unsigned block_writes = 0, active_writes = 0;

void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); std::exit(1); }
}

uint64_t run_check(uint32_t version = 0);

void callback(rr7::Cpu& c, uint32_t target) {
    check(block_writes == callbacks + 1 && active_writes == 0, "game-data callback receives a guarded, released guest block");
    check(target == 0x1234 && c.r[2] == 0x5678, "callback descriptor");
    check(rr7::load32(static_cast<uint32_t>(c.r[4]) + 4) == (expected_new ? 1u : 0u), "new/existing data flag");
    // gameDataPath, which the game keeps (0x1a6a0) and lists at start-up for its downloadable content (0x1b3f8).
    check(std::strcmp(reinterpret_cast<const char*>(memory.data() + c.r[4] + 8 + 1055), "/dev_hdd0/game/BLJS10001/USRDIR") == 0,
          "the folder's USRDIR is handed to the game");
    rr7::store32(static_cast<uint32_t>(c.r[3]), static_cast<uint32_t>(answer));
    // A valid description is deliberately supplied even for OK_CANCEL: it must
    // neither create new data nor overwrite existing data on that result.
    rr7::store32(static_cast<uint32_t>(c.r[5]), 0x2000);
    if (reenter) check(run_check() == 0x8002b607u, "nested utility call fails without deadlocking the callback");
    if (collision) {
        const auto folder = info.hdd / "game" / "BLJS10001";
        std::filesystem::create_directories(folder);
        if (collision_has_file) {
            std::ofstream other(folder / "external.txt");
            other << "created concurrently";
        }
    }
    c.lr = 0xdead;
    ++callbacks;
}

uint64_t run_check(uint32_t version) {
    rr7::Cpu c;
    const qilin::rt::CpuHooks hooks{callback, nullptr, nullptr, nullptr, nullptr};
    c.hooks = &hooks;
    c.r[2] = 0xabcd; c.lr = 0xef01;
    c.r[3] = version; c.r[4] = 0x1000; c.r[5] = 0; c.r[6] = 0x1100;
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
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) {
    check(address == 0x8000 && bytes == 16 + 5192 + 8, "guard the complete game-data callback block");
    ++block_writes;
    ++active_writes;
}
RendererGuestWrite::~RendererGuestWrite() { --active_writes; }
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

    check(run_check(1) == 0x8002b604u && callbacks == 0, "unsupported ABI version is rejected before the callback");
    std::memset(memory.data() + 0x1000, 'A', 32);
    check(run_check() == 0x8002b604u && callbacks == 0, "32-byte folder name must have a terminator");
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x1000), "BLJS10001");
    reenter = true;
    check(run_check() == 0, "OK_CANCEL must return CELL_OK for absent data (issue #2)");
    reenter = false;
    check(!std::filesystem::exists(folder), "OK_CANCEL must not create data");
    answer = -1;
    check(run_check() == 0x8002b601u, "callback failures use the GameData error domain");
    check(!std::filesystem::exists(folder), "failed callback must not create data");
    answer = 0;
    check(run_check() == 0, "OK must succeed");
    check(std::filesystem::is_directory(folder / "USRDIR"), "OK creates USRDIR");
    expected_new = false;
    answer = 1;
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x2000), "Replacement title");
    check(run_check() == 0, "OK_CANCEL must return CELL_OK for existing data");
    auto sfo = qilin::Sfo::load(folder / "PARAM.SFO");
    check(sfo && sfo->text("TITLE") == "Original title", "OK_CANCEL must not overwrite the description");
    check(callbacks == 4, "all checks invoked the callback");
    const auto write_sfo = [&](const qilin::Sfo& metadata) {
        const auto bytes = metadata.bytes();
        std::ofstream out(folder / "PARAM.SFO", std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        check(bool(out), "fixture metadata write");
    };
    sfo->entries.push_back({"X_EXTENSION", false, 0, "Keep this"});
    const std::string array_value("abc\0def", 7);
    sfo->entries.push_back({"X_ARRAY", false, 0, "abc", qilin::SfoArray{array_value, 16}});
    write_sfo(*sfo);
    answer = 0;
    check(run_check() == 0, "existing data update");
    sfo = qilin::Sfo::load(folder / "PARAM.SFO");
    check(sfo && sfo->text("X_EXTENSION") == "Keep this" && sfo->text("TITLE") == "Replacement title",
          "metadata update retains unrelated original keys");
    const auto array = std::ranges::find(sfo->entries, "X_ARRAY", &qilin::SfoEntry::key);
    check(array != sfo->entries.end() && array->array && array->array->bytes == array_value && array->array->capacity == 16,
          "metadata updates preserve byte arrays and their reserved size");
    const auto type = std::ranges::find(sfo->entries, "CATEGORY", &qilin::SfoEntry::key);
    check(type != sfo->entries.end(), "installed category present");
    type->text = "SD";
    write_sfo(*sfo);
    check(run_check() == 0x8002b606u && callbacks == 5, "a save-data description cannot pass as game data");

    // Downloadable content as `qilin dlc` installs it: the package's own description (game data, GD) and decrypted
    // EDATs in USRDIR. The game's check-only callback answers OK_CANCEL; the utility must return 0 (not an error, whose
    // sign bit at 0x1ac38 would skip the content listing and leave DISC 2: Net DISC greyed out).
    type->text = "GD";
    write_sfo(*sfo);
    { std::ofstream track(folder / "USRDIR" / "BGM0000000000003.nub.edat.unedat", std::ios::binary); track << "track"; }
    answer = 1;
    check(run_check() == 0 && callbacks == 6, "installed downloadable content passes the start-up check");
    // Content copied by hand, without its package's PARAM.SFO or with another kind's: taken as game data, where a folder
    // that holds none is broken data (issue 9).
    type->text = "SD";
    write_sfo(*sfo);
    check(run_check() == 0 && callbacks == 7, "content beside another kind's description passes the start-up check");
    std::filesystem::remove(folder / "PARAM.SFO");
    check(run_check() == 0 && callbacks == 8 && !std::filesystem::exists(folder / "PARAM.SFO"), "content without a PARAM.SFO passes too, and nothing is written");
    { std::ofstream bad(folder / "PARAM.SFO", std::ios::binary); bad << "not an SFO"; }
    check(run_check() == 0 && callbacks == 9, "content beside an unreadable PARAM.SFO passes too");
    std::filesystem::remove(folder / "USRDIR" / "BGM0000000000003.nub.edat.unedat");
    check(run_check() == 0x8002b606u && callbacks == 9, "without content it is broken data");
    answer = 0;

    std::filesystem::remove(folder / "PARAM.SFO");
    std::filesystem::remove(folder / "USRDIR");
    std::filesystem::remove(folder);
    expected_new = true;
    collision = true;
    check(run_check() == 0x8002b602u && std::filesystem::exists(folder / "external.txt") &&
          !std::filesystem::exists(folder / "PARAM.SFO"), "failed install preserves a folder created during the callback");
    std::filesystem::remove(folder / "external.txt");
    std::filesystem::remove(folder);
    collision_has_file = false;
    check(run_check() == 0x8002b602u && std::filesystem::is_empty(folder), "an empty folder created during the callback is also preserved");
    for (const auto& entry : std::filesystem::directory_iterator(folder.parent_path()))
        check(entry.path() == folder, "failed installation leaves no staging folder");
    std::filesystem::remove_all(info.hdd);
    std::puts("game-data regression passed");
}
