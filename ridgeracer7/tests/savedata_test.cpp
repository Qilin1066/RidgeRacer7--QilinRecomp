// The save data utility's list and fixed forms (savedata.cpp), as the game's replays use them: a replay saved through
// cellSaveDataListSave lands in a new save the game names while there is room and over the oldest when the list is
// full, cellSaveDataListLoad loads the latest, cellSaveDataFixedSave writes the save the game names, and
// cellSaveDataDelete backs out. (Each stopped the game: "which this runtime doesn't provide yet".) The game's own
// functions are played here by native ones that read and answer the structures at the offsets the game's do (USA
// 01.02: 00018b7c, 00018a6c, 00019fdc; savedata.cpp). Also: a save whose PARAM.SFO can't be read is new to the game
// rather than stopping it. No game.
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "kernel.hpp"
#include "renderer.hpp"
#include "save_files.hpp"

namespace stdfs = std::filesystem;

namespace {

std::array<uint8_t, 0x20000> memory{};
stdfs::path hdd;
int failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "savedata_test: %s\n", what);
    ++failures;
}

uint32_t get32(uint32_t a) { return rr7::load32(a); }
void put32(uint32_t a, uint32_t v) { rr7::store32(a, v); }
void put_text(uint32_t a, std::string_view s) {
    std::memcpy(memory.data() + a, s.data(), s.size());
    memory[a + s.size()] = 0;
}

// Where the test's structures are.
constexpr uint32_t kOpds = 0x100;                       // the game's functions' descriptors, 8 bytes each
constexpr uint32_t kSetList = 0x200, kSetBuf = 0x220;   // CellSaveDataSetList, CellSaveDataSetBuf
constexpr uint32_t kPrefix = 0x260, kNewName = 0x280, kNewData = 0x2a0, kFixedName = 0x2c0, kParam = 0x400;
constexpr uint32_t kBuffer = 0x1000;                    // the list's and the files' buffer (99 * 48 bytes)
constexpr uint32_t kFileData = 0x3000;                  // what is written and read
enum Function : uint32_t { kList = 1, kLoadList, kFixed, kStatus, kFile, kLoadFile };

// What the game's functions are asked to do, and what they saw.
int file_calls = 0;
uint32_t listed_seen = 0, list_count_seen = 0;
std::string payload = "replay one", read_back;
std::string written_name = "DATA.BIN";  // the file the game's file function writes
uint32_t status_answer = 0;             // the status function's answer: 0 go on, 1 that's all (OK_LAST)

void game_function(rr7::Cpu& c, uint32_t target) {
    const uint32_t result = static_cast<uint32_t>(c.r[3]), get = static_cast<uint32_t>(c.r[4]), set = static_cast<uint32_t>(c.r[5]);
    put32(result, 0);
    switch (target) {
    case kList: {  // as 00018b7c: everything listed shown, a new save while there's room, else the oldest
        list_count_seen = get32(get + 0), listed_seen = get32(get + 4);
        put32(set + 8, get32(get + 4));
        put32(set + 12, get32(get + 8));
        put32(set + 4, 0);
        if (get32(get + 4) > 2) {
            put32(set + 0, 4);  // the oldest
            put32(set + 16, 0);
        } else {
            put32(set + 0, 5);  // the new save
            put32(set + 16, kNewData);
            put32(kNewData + 4, kNewName);
        }
        break;
    }
    case kLoadList:  // as 00019fdc: no data (-4) if there's none, else the latest
        if (get32(get + 4) == 0) {
            put32(result, static_cast<uint32_t>(-4));
            break;
        }
        put32(set + 8, get32(get + 4));
        put32(set + 12, get32(get + 8));
        put32(set + 0, 3);
        put32(set + 16, 0);
        break;
    case kFixed:  // as 00018a6c: the name it keeps
        put32(set + 0, kFixedName);
        break;
    case kStatus:  // the description; no recreating
        put32(set + 0, kParam);
        put32(set + 4, 0);
        put32(result, status_answer);
        file_calls = 0;
        break;
    case kFile:  // one file written, then done
        if (file_calls++ == 1) {
            put32(result, 1);
            break;
        }
        put32(set + 0, 1);  // written, emptied first
        put32(set + 8, 1);  // a normal file
        put32(set + 28, 0x2e0);
        put_text(0x2e0, written_name);
        put32(set + 32, 0);
        put32(set + 36, static_cast<uint32_t>(payload.size()));
        put32(set + 40, 0x1000);
        put32(set + 44, kFileData);
        std::memcpy(memory.data() + kFileData, payload.data(), payload.size());
        break;
    case kLoadFile:  // the file read back, then done
        if (file_calls++ == 1) {
            read_back = std::string(reinterpret_cast<const char*>(memory.data() + kFileData), get32(get + 0));
            put32(result, 1);
            break;
        }
        put32(set + 0, 0);
        put32(set + 8, 1);
        put32(set + 28, 0x2e0);
        put_text(0x2e0, "DATA.BIN");
        put32(set + 32, 0);
        put32(set + 36, 0x100);
        put32(set + 40, 0x1000);
        put32(set + 44, kFileData);
        std::memset(memory.data() + kFileData, 0, 0x100);
        break;
    default: check(false, "a call to an unknown function");
    }
}

uint64_t call(std::string_view name, std::initializer_list<uint64_t> args) {
    static const qilin::rt::CpuHooks hooks{game_function, nullptr, nullptr, nullptr, nullptr};
    rr7::Cpu cpu;
    cpu.hooks = &hooks;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    for (const auto& import : rr7::savedata_imports())
        if (name == import.name) {
            import.handler(cpu);
            return cpu.r[3];
        }
    check(false, "missing save data import");
    return ~0ull;
}

uint32_t opd(Function f) { return kOpds + 8 * f; }
uint64_t list_save() { return call("cellSaveDataListSave", {0, kSetList, kSetBuf, opd(kList), opd(kStatus), opd(kFile), 0}); }
uint64_t list_load() { return call("cellSaveDataListLoad", {0, kSetList, kSetBuf, opd(kLoadList), opd(kStatus), opd(kLoadFile), 0}); }

stdfs::path saves() { return hdd / "home" / "00000001" / "savedata"; }
std::string file(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t address) {
    uint32_t value = 0;
    for (uint32_t i = 0; i < 4; ++i) value = (value << 8) | memory.at(address + i);
    return value;
}
void store32(uint32_t address, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) memory.at(address + i) = static_cast<uint8_t>(value >> (24 - i * 8));
}
void store64(uint32_t address, uint64_t value) {
    store32(address, static_cast<uint32_t>(value >> 32));
    store32(address + 4, static_cast<uint32_t>(value));
}
uint32_t allocate(uint32_t size, uint32_t) {
    if (size > 0x10000) std::abort();
    return 0x10000;
}
void renderer_guest_access(uint32_t, uint64_t) {}
const GameInfo& game() {
    static const GameInfo info{"BLUS30001", 7, {}, {}, hdd};
    return info;
}
}  // namespace rr7

int main() {
    hdd = stdfs::temp_directory_path() / ("rr7_savedata_test_" + std::to_string(std::random_device{}())) / "dev_hdd0";
    stdfs::create_directories(hdd);
    for (uint32_t f = kList; f <= kLoadFile; ++f) put32(kOpds + 8 * f, f);
    put_text(kPrefix, "BLUS30001REPLAY");
    put32(kSetList + 0, 0), put32(kSetList + 4, 0), put32(kSetList + 8, kPrefix);
    put32(kSetBuf + 0, 99), put32(kSetBuf + 4, 4), put32(kSetBuf + 32, 99 * 48), put32(kSetBuf + 36, kBuffer);
    put_text(kParam, "RIDGE RACER 7");

    // Loading with nothing saved: the game's answer (no data) is the utility's error, and nothing stops.
    check(list_load() == 0x8002b401u, "a list load with no saves gives the game's own error");

    // Three replays saved as new saves; the fourth, the list holding three ("full" here), goes over the oldest.
    const char* names[] = {"BLUS30001REPLAY00", "BLUS30001REPLAY01", "BLUS30001REPLAY02"};
    for (int i = 0; i < 3; ++i) {
        put_text(kNewName, names[i]);
        payload = "replay " + std::to_string(i);
        check(list_save() == 0, "a list save is written");
        check(file(saves() / names[i] / "DATA.BIN") == payload, "the new save holds what the game wrote");
        check(stdfs::exists(saves() / names[i] / "PARAM.SFO"), "the new save is described");
        // (Distinct times to sort by, on file systems with coarse ones.)
        stdfs::last_write_time(saves() / names[i] / "PARAM.SFO", stdfs::file_time_type::clock::now() - std::chrono::hours(10 - i));
    }
    check(list_count_seen == 2 && listed_seen == 2, "the game is shown the saves already there");
    // A save of another prefix isn't listed.
    stdfs::create_directories(saves() / "BLUS30001GAME");
    std::ofstream(saves() / "BLUS30001GAME" / "PARAM.SFO", std::ios::binary) << "not a description";
    payload = "replay 3";
    check(list_save() == 0 && listed_seen == 3 && list_count_seen == 3, "only the game's prefix is listed");
    check(file(saves() / names[0] / "DATA.BIN") == "replay 3", "a full list's save goes over the oldest");
    check(file(saves() / names[1] / "DATA.BIN") == "replay 1", "the others are left alone");

    // Loading takes the latest: the one just written over.
    read_back.clear();
    check(list_load() == 0 && read_back == "replay 3", "a list load reads the latest save");

    // The fixed form writes the save the game names.
    put_text(kFixedName, "BLUS30001REPLAY09");
    payload = "fixed";
    check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0, "a fixed save is written");
    check(file(saves() / "BLUS30001REPLAY09" / "DATA.BIN") == "fixed", "the fixed save holds what the game wrote");
    put_text(kFixedName, "../ESCAPE");
    check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0x8002b404u,
          "a fixed save's name outside the save folder is refused");

    // A broken description: the save is new to the game (it stopped the game), and saving over it works.
    put_text(kFixedName, "BLUS30001GAME");
    payload = "fresh";
    check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0,
          "a save whose PARAM.SFO can't be read is written anew");
    check(file(saves() / "BLUS30001GAME" / "DATA.BIN") == "fresh", "the broken save is replaced");

    // The game's controller configuration (its options), from its own save's GAME at 0x109: 1 to 5 for A to E.
    {
        std::string game(0x200, '\0');
        check(rr7::game_controller_config() == 0, "no configuration known before the save is read");
        game[0x109] = 1;
        check(rr7::controller_config_in_save(reinterpret_cast<const uint8_t*>(game.data()), game.size()) == 1, "a new save's A");
        check(rr7::controller_config_in_save(reinterpret_cast<const uint8_t*>(game.data()), 0x109) == 0, "a file too short says nothing");
        game[0x109] = 6;
        check(rr7::controller_config_in_save(reinterpret_cast<const uint8_t*>(game.data()), game.size()) == 0, "6 isn't a configuration");
        game[0x109] = 4;
        payload = game;
        written_name = "GAME";
        put_text(kFixedName, "BLUS30001GAME");
        check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0 &&
                  rr7::game_controller_config() == 0,
              "another save's GAME is left alone");
        put_text(kFixedName, "BLJS10001GAME");
        check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0 &&
                  rr7::game_controller_config() == 4,
              "the game's own save written with D: D known");
        written_name = "DATA.BIN";
    }

    // The console's screen for deleting saves: there is none; the game is told the player backed out.
    check(call("cellSaveDataDelete", {0}) == 1, "deleting saves backs out");
    check(stdfs::exists(saves() / names[1]), "nothing is deleted");

    // The status function's "that's all" (OK_LAST): its file function isn't called. Loading a save that isn't there with
    // it is no error (it stopped the game), and saving writes the description only.
    {
        status_answer = 1;
        file_calls = 0;
        put_text(kFixedName, "BLUS30001REPLAY77");
        check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0 && file_calls == 0,
              "a save answered OK_LAST calls no file function");
        check(stdfs::exists(saves() / "BLUS30001REPLAY77" / "PARAM.SFO") && !stdfs::exists(saves() / "BLUS30001REPLAY77" / "DATA.BIN"),
              "a save answered OK_LAST is described, with no files");
        put_text(kFixedName, "BLUS30001NOTHERE");
        check(call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}) == 0 && file_calls == 0,
              "loading a save that isn't there, answered OK_LAST, reads nothing and goes on");
        status_answer = 0;
    }

    // A save cut short: its PARAM.SFO there, the file the game reads not. The game is told it can't be read (it stopped
    // the game, at every start).
    {
        std::error_code gone;
        stdfs::remove(saves() / "BLUS30001REPLAY09" / "DATA.BIN", gone);
        put_text(kFixedName, "BLUS30001REPLAY09");
        check(!gone && call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}) == 0x8002b402u,
              "a save missing the file the game reads is an access error, not the end of the game");
    }

    std::error_code ignored;
    stdfs::remove_all(hdd.parent_path(), ignored);
    if (failures) return 1;
    std::puts("savedata_test: ok");
    return 0;
}
