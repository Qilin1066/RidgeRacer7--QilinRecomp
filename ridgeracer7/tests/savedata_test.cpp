// The save data utility's list and fixed forms (savedata.cpp), as the game's replays use them: a replay saved through
// cellSaveDataListSave lands in a new save the game names while there is room and over the oldest when the list is
// full, cellSaveDataListLoad loads the latest, cellSaveDataFixedSave writes the save the game names, and
// cellSaveDataDelete deletes what the player chooses on its screen. (Each stopped the game: "which this runtime doesn't provide yet".) The game's own
// functions are played here by native ones that read and answer the structures at the offsets the game's do (USA
// 01.02: 00018b7c, 00018a6c, 00019fdc; savedata.cpp). Also: a save whose PARAM.SFO can't be read is new to the game
// rather than stopping it. No game.
#include <algorithm>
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
#include <thread>
#include <vector>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "held_save.hpp"
#include "kernel.hpp"
#include "machine.hpp"
#include "renderer.hpp"
#include "save_files.hpp"
#include "save_screens.hpp"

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
void put32(uint32_t a, uint32_t v) {
    for (uint32_t i = 0; i < 4; ++i) memory.at(a + i) = static_cast<uint8_t>(v >> (24 - i * 8));
}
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
uint32_t save_size_seen = 0, system_size_seen = 0, file_count_seen = 0;
uint32_t files_listed_seen = 0, file_list_seen = 0;
std::vector<std::pair<uint32_t, uint64_t>> guarded_writes;
uint32_t guard_address = 0;
uint64_t guard_bytes = 0;
std::string refuses = "bad";  // what the game's check of a file it read says no to
std::string payload = "replay one", read_back, load_file = "DATA.BIN";
std::string written_name = "DATA.BIN";  // the file the game's file function writes
uint32_t status_answer = 0;             // the status function's answer: 0 go on, 1 that's all (OK_LAST)
uint32_t fixed_answer = 0;
uint32_t status_description = kParam;
uint32_t shown_override = 0;
uint32_t file_answer = 1;
uint32_t recreate_mode = 0, write_room = 0x1000;
bool try_nested_load = false;
bool no_new_save = false;  // the saving list offers what is there alone
uint64_t nested_result = 0;
// The core token (kernel_sched.hpp), as the scheduler would see it: held by the calling thread, given up and taken
// back around a save's disk work.
bool core_held = true;
uint32_t cores_given_up = 0, cores_taken_back = 0;

uint64_t call(std::string_view name, std::initializer_list<uint64_t> args);
uint32_t opd(Function f);

void game_function(rr7::Cpu& c, uint32_t target) {
    check(!guard_bytes, "the renderer write guard is released before the guest callback");
    const uint32_t result = static_cast<uint32_t>(c.r[3]), get = static_cast<uint32_t>(c.r[4]), set = static_cast<uint32_t>(c.r[5]);
    put32(result, 0);
    switch (target) {
    case kList: {  // as 00018b7c: everything listed shown, a new save while there's room, else the oldest
        list_count_seen = get32(get + 0), listed_seen = get32(get + 4);
        put32(set + 8, get32(get + 4));
        put32(set + 12, get32(get + 8));
        put32(set + 4, 0);
        if (no_new_save || get32(get + 4) > 2) {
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
        list_count_seen = get32(get + 0), listed_seen = get32(get + 4);
        if (get32(get + 4) == 0) {
            put32(result, static_cast<uint32_t>(-4));
            break;
        }
        put32(set + 8, get32(get + 4));
        put32(set + 12, shown_override ? shown_override : get32(get + 8));
        put32(set + 0, 3);
        put32(set + 16, 0);
        break;
    case kFixed:  // as 00018a6c: the name it keeps
        put32(set + 0, kFixedName);
        put32(result, fixed_answer);
        break;
    case kStatus:  // the description; no recreating
        if (try_nested_load) {
            try_nested_load = false;
            nested_result = call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0});
        }
        save_size_seen = get32(get + 1620);
        system_size_seen = get32(get + 1624);
        file_count_seen = get32(get + 1628);
        files_listed_seen = get32(get + 1632);
        file_list_seen = get32(get + 1636);
        put32(set + 0, status_description);
        put32(set + 4, recreate_mode);
        put32(result, status_answer);
        file_calls = 0;
        break;
    case kFile:  // one file written, then done
        if (file_calls++ == 1) {
            put32(result, file_answer);
            break;
        }
        put32(set + 0, 1);  // written, emptied first
        put32(set + 8, 1);  // a normal file
        put32(set + 28, 0x2e0);
        put_text(0x2e0, written_name);
        put32(set + 32, 0);
        put32(set + 36, static_cast<uint32_t>(payload.size()));
        put32(set + 40, write_room);
        put32(set + 44, kFileData);
        std::memcpy(memory.data() + kFileData, payload.data(), payload.size());
        break;
    case kLoadFile:  // the file read back, then done
        if (file_calls++ == 1) {
            read_back = std::string(reinterpret_cast<const char*>(memory.data() + kFileData), get32(get + 0));
            put32(result, read_back.starts_with(refuses) ? static_cast<uint32_t>(-2) : 1);  // (as 00018854: its check of what it read)
            break;
        }
        put32(set + 0, 0);
        put32(set + 8, 1);
        put32(set + 28, 0x2e0);
        put_text(0x2e0, load_file);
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
    if (address >= 0x10000 && address < 0x11000)
        check(guard_bytes && address >= guard_address && uint64_t{address} + 4 <= guard_address + guard_bytes,
              "the runtime writes callback fields under the renderer guard");
    put32(address, value);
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
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) {
    check(!guard_bytes, "the runtime cannot acquire nested renderer write guards");
    guard_address = address;
    guard_bytes = bytes;
    guarded_writes.emplace_back(address, bytes);
}
RendererGuestWrite::~RendererGuestWrite() { guard_bytes = 0; }
bool holds_core() { return core_held; }
void give_up_core() {
    check(core_held, "the core token is given up only by its holder");
    check(!guard_bytes, "the core token isn't given up inside a renderer write guard");
    core_held = false;
    ++cores_given_up;
}
void take_core() {
    check(!core_held, "the core token is taken back only once given up");
    core_held = true;
    ++cores_taken_back;
}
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
    rr7::pick_writes_over_unasked = true;
    check(list_save() == 0 && listed_seen == 3 && list_count_seen == 3, "only the game's prefix is listed");
    rr7::pick_writes_over_unasked = false;
    check(file(saves() / names[0] / "DATA.BIN") == "replay 3", "a full list's save goes over the oldest");
    check(file(saves() / names[1] / "DATA.BIN") == "replay 1", "the others are left alone");

    // Loading takes the latest: the one just written over.
    read_back.clear();
    check(list_load() == 0 && read_back == "replay 3", "a list load reads the latest save");

    // Status counts the files the guest can open and rounds each contribution separately.
    const auto existing_save = saves() / names[0];
    std::ofstream(existing_save / "EXTRA.BIN", std::ios::binary) << std::string(1025, 'x');
    std::ofstream(existing_save / "notes from another system.txt", std::ios::binary) << "this is not a guest file";
    stdfs::create_directory(existing_save / "IGNORED");
#ifdef _WIN32
    const std::wstring unmatched(1, static_cast<wchar_t>(0xd800));
    stdfs::create_directory(saves() / unmatched);
    { std::ofstream extra(existing_save / (unmatched + L".BIN"), std::ios::binary); extra << "also not a guest file"; }
    check(stdfs::is_regular_file(existing_save / (unmatched + L".BIN")), "create a file with a name outside the Unicode character set");
#endif
    check(list_load() == 0 && file_count_seen == 2 && save_size_seen == system_size_seen + 3,
          "save status counts guest files and rounds their sizes in KiB");
    check(files_listed_seen == 2 && file_list_seen == kBuffer, "save status returns the populated file list");
    const std::array media{"ICON0.PNG", "ICON1.PAM", "PIC1.PNG", "SND0.AT3"};
    for (const char* name : media) std::ofstream(existing_save / name) << "preview";
    put32(kSetBuf + 4, 6);
    guarded_writes.clear();
    check(list_load() == 0 && files_listed_seen == 6, "save status includes its four preview files");
    for (uint32_t i = 0; i < media.size(); ++i) {
        check(get32(kBuffer + (i + 2) * 56) == i + 2, "save status reports the corresponding media type");
        stdfs::remove(existing_save / media[i]);
    }
    const auto guarded = [](uint32_t at, uint64_t bytes) {
        return std::ranges::find(guarded_writes, std::pair{at, bytes}) != guarded_writes.end();
    };
    check(guarded(kBuffer, 3 * 48) && guarded(kBuffer + 56, 56) && guarded(kFileData, read_back.size()),
          "the save directory list, file list and loaded bytes are written under renderer guards");
    put32(kSetBuf + 4, 4);

    put32(kSetBuf + 36, UINT32_MAX);
    check(list_load() == 0x8002b401u && list_count_seen == 3 && listed_seen == 0,
          "directory entries that cannot fit in guest memory are omitted");
    put_text(kFixedName, names[0]);
    status_answer = 1;
    check(call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}) == 0 &&
              file_count_seen == 2 && files_listed_seen == 0 && file_list_seen == 0,
          "file entries that cannot fit in guest memory are omitted");
    status_answer = 0;
    put32(kSetBuf + 36, kBuffer);
    shown_override = UINT32_MAX;
    check(list_load() == 0x8002b404u, "a selection callback must supply a complete list in guest memory");
    shown_override = 0;
    check(call("cellSaveDataAutoLoad", {0, kFixedName, 0, UINT32_MAX, opd(kStatus), opd(kLoadFile), 0}) == 0x8002b404u &&
              call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, UINT32_MAX, opd(kLoadFile), 0}) == 0x8002b404u &&
              call("cellSaveDataListLoad", {0, UINT32_MAX, kSetBuf, opd(kLoadList), opd(kStatus), opd(kLoadFile), 0}) == 0x8002b404u,
          "save operations require complete argument records and callback descriptors");

    // The fixed form writes the save the game names.
    put_text(kFixedName, "BLUS30001REPLAY09");
    payload = "fixed";
    fixed_answer = 3;
    check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0x8002b404u &&
              !stdfs::exists(saves() / "BLUS30001REPLAY09"),
          "an invalid selection result cannot write a save");
    fixed_answer = 0;
    try_nested_load = true;
    check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0, "a fixed save is written");
    check(nested_result == 0x8002b408u, "a save callback calling the utility again receives busy and the outer save can finish");
    check(file(saves() / "BLUS30001REPLAY09" / "DATA.BIN") == "fixed", "the fixed save holds what the game wrote");
    {
        const auto fixed_save = [] { return call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}); };
        payload = "unpublished";
        status_answer = 3;
        check(fixed_save() == 0x8002b404u && file_calls == 0, "an invalid status result stops before the file callback");
        status_answer = 0;
        status_description = UINT32_MAX;
        check(fixed_save() == 0x8002b404u && file_calls == 0, "an incomplete description stops before the file callback");
        status_description = kParam;
        file_answer = 3;
        check(fixed_save() == 0x8002b404u, "an invalid file result aborts the staged write");
        file_answer = 1;
        recreate_mode = 0xff;
        check(fixed_save() == 0x8002b404u && file_calls == 0, "an unknown recreate mode stops before the file callback");
        recreate_mode = 0;
        write_room = 1;
        check(fixed_save() == 0x8002b404u, "a write larger than its buffer returns an error");
        write_room = 0x1000;
        const auto description = saves() / "BLUS30001REPLAY09" / "PARAM.SFO";
        const std::string saved_description = file(description);
        status_description = 0;
        for (const char* name : {"PARAM.SFO", "PARAM.PFD", "DATA.BIN."}) {
            written_name = name;
            check(fixed_save() == 0x8002b404u, "a normal save file cannot use a metadata or trailing-dot name");
        }
        check(file(description) == saved_description, "a file callback cannot overwrite the save description");
        status_description = kParam;
        written_name = "DATA.BIN";
        check(file(saves() / "BLUS30001REPLAY09" / "DATA.BIN") == "fixed", "rejected callbacks preserve the saved file");
    }
    put_text(kFixedName, "../ESCAPE");
    check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0x8002b404u,
          "a fixed save's name outside the save folder is refused");

    // A broken description: the save is new to the game (it stopped the game), and saving over it works.
    put_text(kFixedName, "BLUS30001GAME");
    payload = "fresh";
    check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0,
          "a save whose PARAM.SFO can't be read is written anew");
    check(file(saves() / "BLUS30001GAME" / "DATA.BIN") == "fresh", "the broken save is replaced");

    {
        const auto fixed_save = [] { return call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}); };
        const auto folder = saves() / "BLUS30001GAME";
        std::ofstream(folder / "KEEP.BIN") << "keep";
        recreate_mode = 1;
        payload = "updated";
        check(fixed_save() == 0 && file(folder / "DATA.BIN") == "updated" && file(folder / "KEEP.BIN") == "keep",
              "NO_NOBROKEN updates existing saves while preserving their other files");
        recreate_mode = 0;
        status_description = 0;
        put_text(kFixedName, "BLUS30001NODESC");
        check(fixed_save() == 0x8002b404u && file_calls == 0 && !stdfs::exists(saves() / "BLUS30001NODESC"),
              "a new save needs a description before it can write its first file");
        status_answer = 1;
        check(fixed_save() == 0 && !stdfs::exists(saves() / "BLUS30001NODESC"),
              "a status callback can finish without creating a save");
        status_answer = 0;
        status_description = kParam;
    }

    // A damaged save of the game's: the newest copy it can read is what it goes on with, and takes the save's place.
    {
        const std::string name = "BLUS30001DAMAGED";
        put_text(kFixedName, name);
        const auto folder = saves() / name, history = hdd.parent_path() / "save-history" / name;
        const auto save = [&](const char* what) {
            payload = what;
            check(call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}) == 0, "a save is written");
        };
        const auto load = [] {
            read_back.clear();
            return call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0});
        };
        const auto spoil = [&](const char* what) { std::ofstream(folder / "DATA.BIN", std::ios::binary) << what; };
        save("day one");
        spoil("bad one");
        check(load() == 0x8002b401u && file(folder / "DATA.BIN") == "bad one" && rr7::take_save_note().empty(), "damaged with no copy: the game's own answer");
        spoil("day one");
        save("day two"), save("day three");
        check(load() == 0 && read_back == "day three" && rr7::take_save_note().empty(), "a good save is read as it is");
        spoil("bad three");
        check(load() == 0 && read_back == "day two" && file(folder / "DATA.BIN") == "day two", "the newest copy takes a damaged save's place");
        check(file(history / "damaged" / "1" / "DATA.BIN") == "bad three" && file(history / "1" / "DATA.BIN") == "day two", "the damaged one and the copies are kept");
        check(rr7::take_save_note().starts_with("The save " + name + " was damaged"), "the player is told");
        check(load() == 0 && read_back == "day two" && rr7::take_save_note().empty(), "once");
        // Its file gone, its description gone or no description: as damaged.
        stdfs::remove(folder / "DATA.BIN");
        check(load() == 0 && read_back == "day two" && file(folder / "DATA.BIN") == "day two", "a file gone");
        stdfs::remove(folder / "PARAM.SFO");
        check(load() == 0 && read_back == "day two" && stdfs::exists(folder / "PARAM.SFO"), "the description gone");
        std::ofstream(folder / "PARAM.SFO", std::ios::binary | std::ios::trunc) << std::string(416, '\0');
        check(load() == 0 && read_back == "day two" && file(folder / "PARAM.SFO") != std::string(416, '\0'), "the description all zeros, as a power cut leaves it");
        // A damaged copy is passed over; none good: the game's own answer, and the save left alone.
        spoil("bad four");
        std::ofstream(history / "1" / "DATA.BIN", std::ios::binary) << "bad copy";
        check(load() == 0 && read_back == "day one", "the next copy, where the newest is damaged too");
        for (const auto& slot : {"1", "2"}) std::ofstream(history / slot / "DATA.BIN", std::ios::binary) << "bad copy";
        spoil("bad five");
        check(load() == 0x8002b401u && read_back == "bad five" && file(folder / "DATA.BIN") == "bad five", "no good copy: the save is left as it is");
        rr7::take_save_note();
        // The save's folder taken away by the player: a new game, not the copies. Its files taken away, with what the system
        // keeps of its own in a folder left there: the same.
        stdfs::remove_all(folder);
        std::ofstream(history / "1" / "DATA.BIN", std::ios::binary) << "day two";
        check(load() != 0 && !stdfs::exists(folder), "a save taken away stays away");
        stdfs::create_directories(folder);
        std::ofstream(folder / "desktop.ini") << "[.ShellClassInfo]";
        check(load() != 0 && !stdfs::exists(folder / "DATA.BIN"), "a save's files taken away stay away");
#if defined(_WIN32)
        // A good save whose file opens and can't be read (a part of it locked, a cloud folder's file not here just now) isn't
        // damaged: its copy doesn't take its place, and nothing is written over it.
        save("day nine");
        const HANDLE locked = CreateFileW((folder / "DATA.BIN").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        check(locked != INVALID_HANDLE_VALUE && LockFile(locked, 0, 0, 64, 0), "a file's bytes locked");
        check(load() == 0x8002b402u && read_back.empty(), "a file that can't be read just now isn't taken for damaged");
        payload = "a new game";
        check(call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}) == 0x8002b402u, "nor written over");
        CloseHandle(locked);
        check(file(folder / "DATA.BIN") == "day nine" && load() == 0 && read_back == "day nine", "it is there the next time");
#endif
        rr7::take_save_note();
        // Two discs' programs, each finding the other's save broken, with one folder: each goes on with its own newest.
        stdfs::remove_all(folder), stdfs::remove_all(history);
        for (const char* what : {"eu one", "eu two", "us one", "us two"}) save(what);
        refuses = "us";
        check(load() == 0 && read_back == "eu two", "the other disc's own copy");
        refuses = "eu";
        check(load() == 0 && read_back == "us two" && file(folder / "DATA.BIN") == "us two", "and back: the save set aside, not an older one");
        refuses = "bad";
        rr7::take_save_note();
        put_text(kFixedName, "BLUS30001GAME");
    }

    // The game's own save: what it never wrote (zeros, a PS3's encryption) passes its own look, so it is judged here.
    {
        put_text(kFixedName, "BLJS10001GAME");
        const auto folder = saves() / "BLJS10001GAME";
        written_name = load_file = "GAME";
        const auto save = [&](const std::string& what) {
            payload = what;
            check(call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}) == 0, "the game's save is written");
        };
        const auto load = [] { return call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}); };
        const std::string good = "\x77 one", zeros(6, '\0');
        save(good);
        std::ofstream(folder / "GAME", std::ios::binary) << zeros;
        check(load() == 0 && read_back == zeros && rr7::take_save_note().starts_with("The save BLJS10001GAME can't be used"), "zeros with no copy: the game begins anew, and the player is told");
        save(good);
        save("\x77 two");
        std::ofstream(folder / "GAME", std::ios::binary) << zeros;
        check(load() == 0 && read_back == good && file(folder / "GAME") == good && rr7::take_save_note().starts_with("The save BLJS10001GAME was damaged"),
              "zeros with a copy: the copy");
        written_name = load_file = "DATA.BIN";
        std::filesystem::remove_all(folder);
        std::filesystem::remove_all(saves().parent_path().parent_path().parent_path().parent_path() / "save-history" / "BLJS10001GAME");
    }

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
        file_answer = static_cast<uint32_t>(-1);
        check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0x8002b401u &&
                  rr7::game_controller_config() == 0 && !stdfs::exists(saves() / "BLJS10001GAME"),
              "an aborted first write leaves the controller configuration unchanged and creates no save directory");
        file_answer = 1;
        check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0 &&
                  rr7::game_controller_config() == 4,
              "the game's own save written with D: D known");
        written_name = "DATA.BIN";
    }

    // The screen for deleting saves, answered from another thread as the window's does. The game is always told that the player
    // backed out (1): at any other answer its Save menu waits for good.
    {
        const auto histories = saves().parent_path().parent_path().parent_path().parent_path() / "save-history";
        std::vector<rr7::DeleteScreen> shown;
        bool closed = false;
        const auto deleting = [&](std::vector<std::string> answers) {
            shown.clear();
            uint64_t result = 0;
            std::thread player([&] {
                rr7::DeleteScreen screen;
                for (const std::string& answer : answers) {
                    const uint64_t last = screen.id;
                    for (bool there; !(there = rr7::delete_screen(screen)) || screen.id == last;) closed = closed || (last && !there), std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    shown.push_back(screen);
                    rr7::answer_delete_screen(screen.id + 1, "NOT-THIS-SCREEN");
                    rr7::answer_delete_screen(screen.id, answer);
                }
            });
            result = call("cellSaveDataDelete", {0});
            player.join();
            return result;
        };
        const auto lists = [](const rr7::DeleteScreen& screen, const std::string& name) { return std::ranges::any_of(screen.saves, [&](const rr7::DeletableSave& s) { return s.name == name; }); };
        const auto load = [] { return call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}); };
        const auto save = [] { return call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}); };
        put_text(kFixedName, "BLUS30001GONE");
        payload = "first";
        check(save() == 0, "a save to delete");
        payload = "second";
        check(save() == 0, "written twice, so that it has a copy");
        stdfs::create_directories(saves() / "BLUS30001BROKEN");
        std::ofstream(saves() / "BLUS30001BROKEN" / "DATA.BIN") << "no description";
        check(deleting({""}) == 1 && lists(shown[0], "BLUS30001GONE") && lists(shown[0], "BLUS30001BROKEN") && lists(shown[0], "BLJS10001GAME"), "backed out of: cancelled; every save was listed");
        for (const auto& each : shown[0].saves) check(each.games_own == each.name.ends_with("GAME") && each.label.find(each.name) != std::string::npos && each.label.find(", saved 2") != std::string::npos, "each by name and date, the game's own known");
        check(load() == 0 && read_back == "second", "nothing was deleted");
        check(deleting({"SOMETHING-ELSE"}) == 1, "a save that isn't on the list isn't deleted");
        check(deleting({"BLUS30001GONE", "BLUS30001BROKEN", ""}) == 1 && shown[1].note.starts_with("The save BLUS30001GONE was deleted.") && !lists(shown[1], "BLUS30001GONE") && !lists(shown[2], "BLUS30001BROKEN"), "two deleted, and the list shows it");
        check(!closed, "the screen stays while a save is being deleted");
        check(!stdfs::exists(saves() / "BLUS30001GONE") && file(histories / "BLUS30001GONE" / "1" / "DATA.BIN") == "second", "gone from the saves, kept in the history");
        check(load() == 0x8002b40bu, "the game finds no such save");
        payload = "anew";
        check(save() == 0, "the game makes a new one");
        stdfs::remove(saves() / "BLUS30001GONE" / "DATA.BIN");
        check(load() != 0 && !stdfs::exists(saves() / "BLUS30001GONE" / "DATA.BIN"), "found damaged, it isn't followed by the deleted one");
#if defined(_WIN32)
        {
            const HANDLE held = CreateFileW((saves() / "BLUS30001GONE" / "PARAM.SFO").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            check(deleting({"BLUS30001GONE", ""}) == 1 && shown[1].note.find("couldn't be deleted") != std::string::npos && lists(shown[1], "BLUS30001GONE"), "one another program holds: said, and it is still there");
            CloseHandle(held);
        }
#endif
        check(deleting({"BLUS30001GONE", ""}) == 1 && !stdfs::exists(saves() / "BLUS30001GONE"), "let go, it is deleted");
        // None at all: the screen says so, and the game goes on as from a cancelled one.
        const auto away = saves().parent_path() / "away";
        stdfs::rename(saves(), away);
        check(deleting({""}) == 1 && shown[0].saves.empty(), "nothing to delete");
        stdfs::rename(away, saves());
        (void)rr7::take_save_note();
    }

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
        check(call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}) == 0x8002b40bu && file_calls == 0,
              "continuing a load for an absent save returns no data");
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

    // The list with somebody to ask: the save the player picks is loaded, or written over, not the one at the cursor; backed out of, none.
    {
        const auto picking = [&](bool saving, const std::string& answer, rr7::PickScreen& shown) {
            uint64_t result = 0;
            std::thread player([&] {
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while ((!rr7::pick_screen(shown) || !shown.id) && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                rr7::answer_pick_screen(shown.id + 1, answer);
                rr7::answer_pick_screen(shown.id, "NOT-ON-THE-LIST");
                if (answer == "nobody") rr7::pick_screen_drawn(false);
                else rr7::answer_pick_screen(shown.id, answer);
            });
            result = saving ? list_save() : list_load();
            player.join();
            return result;
        };
        rr7::pick_screen_drawn(true);
        rr7::PickScreen load_screen, save_screen, back, gone;
        const std::string other = "replay 1", latest = file(saves() / names[0] / "DATA.BIN");
        check(picking(false, names[1], load_screen) == 0 && read_back == other, "the replay picked is loaded");
        const auto& at = load_screen.saves.at(load_screen.cursor);
        check(!load_screen.saving && load_screen.saves.size() >= 3 && at.label.starts_with(at.name + ", saved 2") && !at.fresh, "the cursor is on a save, each with its name and date");
        read_back = "untouched";
        check(picking(false, "", back) == 1 && read_back == "untouched", "backed out: nothing is loaded");
        const std::string cursor_was = file(saves() / names[2] / "DATA.BIN");
        payload = "picked over";
        check(picking(true, names[1], save_screen) == 0 && save_screen.saving && file(saves() / names[1] / "DATA.BIN") == "picked over" && file(saves() / names[2] / "DATA.BIN") == cursor_was,
              "the replay picked is written over, the others stay");
        check(file(hdd.parent_path() / "save-history" / names[1] / "1" / "DATA.BIN") == other, "and is in the history");
        check(picking(true, "", back) == 1 && file(saves() / names[1] / "DATA.BIN") == "picked over", "backed out: nothing is written");
        // The only one listed, and no new one offered: written over only once the player has said so.
        put_text(kPrefix, names[1]);
        no_new_save = true, payload = "over the only one";
        rr7::PickScreen only, only_back, leaving;
        check(picking(true, "", only_back) == 1 && only_back.saves.size() == 1 && file(saves() / names[1] / "DATA.BIN") == "picked over", "the only save is asked about, and backed out of");
        check(picking(true, names[1], only) == 0 && file(saves() / names[1] / "DATA.BIN") == "over the only one", "and written over when picked");
        payload = "unasked";
        check(picking(true, "nobody", leaving) == 1 && file(saves() / names[1] / "DATA.BIN") == "over the only one", "the menu gone as it waits: nothing is written over");
        rr7::pick_screen_drawn(true);
        put_text(kPrefix, "BLUS30001REPLAY");
        no_new_save = false;
        // The menu gone, and every list after that: what is there stays, as a full list has nothing but that.
        rr7::pick_screen_drawn(false);
        const std::string oldest_was = file(saves() / names[2] / "DATA.BIN"), others_were = file(saves() / names[0] / "DATA.BIN");
        for (int n = 0; n < 2; ++n)
            check(list_save() == 1 && file(saves() / names[2] / "DATA.BIN") == oldest_was && file(saves() / names[0] / "DATA.BIN") == others_were &&
                      file(saves() / names[1] / "DATA.BIN") == "over the only one", "with nobody to ask nothing is written over");
        rr7::pick_screen_drawn(true);
        check(picking(false, "nobody", gone) == 0 && read_back == file(saves() / gone.saves.at(gone.cursor).name / "DATA.BIN"), "the menu gone as it waits: the one at the cursor");
    }
    (void)rr7::take_save_note();

    // A replay that can't be read: named, and nothing given in its place. All zeros are what a power cut leaves of any save.
    {
        const auto replay = saves() / names[1];
        const auto newest = [&] { stdfs::last_write_time(replay / "PARAM.SFO", stdfs::file_time_type::clock::now() + std::chrono::hours(1)); };
        newest();
        std::ofstream(replay / "DATA.BIN", std::ios::binary) << std::string(200, '\0');
        read_back = "untouched";
        check(list_load() == 0x8002b402u && read_back == "untouched", "a replay of zeros isn't handed to the game");
        check(rr7::take_save_note().find(std::string(names[1]) + " can't be loaded") != std::string::npos, "and is named");
        stdfs::remove(replay / "DATA.BIN");
        check(list_load() == 0x8002b402u && rr7::take_save_note().find(names[1]) != std::string::npos && !stdfs::exists(replay / "DATA.BIN"), "nor is one without its file");
        std::ofstream(replay / "DATA.BIN", std::ios::binary) << "replay 1";
    }
    {
        // Another release's own save, by whatever name: zeros are followed by its copy.
        put_text(kFixedName, "BCES00009GAME");
        written_name = load_file = "GAME";
        const auto save = [&](const char* what) { payload = what; return call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}); };
        const auto load = [] { read_back.clear(); return call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}); };
        check(save("one") == 0 && save("two") == 0, "another release's save");
        std::ofstream(saves() / "BCES00009GAME" / "GAME", std::ios::binary) << std::string(200, '\0');
        check(load() == 0 && read_back == "one" && rr7::take_save_note().find("was damaged") != std::string::npos, "its zeros are followed by the copy");
        // (Zeros where the game reads first and its own bytes after them: a whole save.)
        const std::string later = std::string(0x100, '\0') + "the rest";
        std::ofstream(saves() / "BCES00009GAME" / "GAME", std::ios::binary) << later;
        check(load() == 0 && read_back == later.substr(0, 0x100) && rr7::take_save_note().empty(), "a file that only begins with zeros is no damaged one");
        // The play data alone, without its description and with no copy: it is the player's progress all the same.
        const auto folder = saves() / "BLJS10001GAME";
        stdfs::remove_all(folder), stdfs::remove_all(hdd.parent_path() / "save-history" / "BLJS10001GAME");
        stdfs::create_directories(folder);
        put_text(kFixedName, "BLJS10001GAME");
        const std::string play = "\x77" + std::string(0x200, 'p');
        std::ofstream(folder / "GAME", std::ios::binary) << play;
        check(load() == 0 && play.starts_with(read_back) && read_back.size() == 0x100 && rr7::take_save_note().empty(), "GAME alone is loaded");
        std::ofstream(folder / "GAME", std::ios::binary) << "something else";
        check(load() == 0x8002b40bu && rr7::take_save_note().find("PARAM.SFO is missing") != std::string::npos, "what isn't the game's is no save, and the player is told");
        check(save("\x77 anew") == 0 && file(hdd.parent_path() / "save-history" / "BLJS10001GAME" / "1" / "GAME") == "something else", "it is kept as the game saves");
        // With copies there too: what it holds is newer than any of them.
        (void)rr7::take_save_note();
        std::ofstream(folder / "GAME", std::ios::binary) << play;
        stdfs::remove(folder / "PARAM.SFO");
        check(load() == 0 && !read_back.empty() && play.starts_with(read_back) && file(folder / "GAME") == play && rr7::take_save_note().empty(), "its copies don't take the place of a GAME that is good");
        written_name = load_file = "DATA.BIN";
        (void)rr7::take_save_note();
    }

    // The drive the saves are on away as the game looks: never "no save", and nothing is written until it has read it.
    {
        put_text(kFixedName, "BLUS30001AWAY");
        const auto load = [] { read_back.clear(); return call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}); };
        const auto save = [](const char* what) { payload = what; return call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}); };
        check(save("the player's") == 0, "a save on a drive");
        (void)rr7::take_save_note();
        const auto away = hdd.parent_path() / "away";
        stdfs::rename(hdd, away);
        check(load() == 0x8002b402u && rr7::take_save_note().find("is its drive connected") != std::string::npos, "the drive away: an error, not a save that isn't there");
        (void)list_load();
        check(rr7::take_save_note().find("is its drive connected") != std::string::npos, "the list says so too");
        check(save("a new game's") == 0x8002b402u && !stdfs::exists(hdd), "nothing is made where the drive was");
        stdfs::rename(away, hdd);
        check(save("a new game's") == 0x8002b402u && file(saves() / "BLUS30001AWAY" / "DATA.BIN") == "the player's", "back, it isn't written over before it was read");
        check(load() == 0 && read_back == "the player's" && save("played on") == 0, "and then as ever");
        // Away as the game saves what it has read: kept, and written once it is back.
        rr7::refused_save_wait_ms = 100000;
        (void)rr7::take_save_note();
        stdfs::rename(hdd, away);
        check(save("played away") == 0x8002b402u && !stdfs::exists(hdd) && rr7::take_save_note().find("couldn't be saved") != std::string::npos, "the drive away as the game saves");
        stdfs::rename(away, hdd);
        check(rr7::write_refused_saves() && file(saves() / "BLUS30001AWAY" / "DATA.BIN") == "played away", "what it saved is written once it is back");
        check(load() == 0 && read_back == "played away", "and is a whole save");
        // A new player's, with no save on the drive: away at the load, back at the save.
        put_text(kFixedName, "BLUS30001NEW");
        stdfs::rename(hdd, away);
        check(load() == 0x8002b402u, "the drive away at a new player's first load");
        stdfs::rename(away, hdd);
        check(save("the first") == 0 && file(saves() / "BLUS30001NEW" / "DATA.BIN") == "the first", "back, with no such save on it: it is made");
        (void)rr7::take_save_note();
    }

    // The room told where the drive won't say: a gigabyte, not none, at which the game refuses to save.
    {
        const stdfs::space_info full{1000, 0, 0}, some{1 << 20, 1 << 19, 1 << 19}, nothing{0, 0, 0};
        const auto unknown = static_cast<uintmax_t>(-1);
        check(rr7::room_to_tell_kb(full, {}) == 0 && rr7::room_to_tell_kb(some, {}) == 512, "a drive that says");
        check(rr7::room_to_tell_kb(nothing, {}) == 1 << 20 && rr7::room_to_tell_kb({unknown, unknown, unknown}, {}) == 1 << 20 &&
                  rr7::room_to_tell_kb(full, std::make_error_code(std::errc::io_error)) == 1 << 20, "one that doesn't");
    }

    // A save the disk didn't take: kept, and written once it can be, unless the game has saved since.
    {
        put_text(kFixedName, "BLUS30001LATER");
        const auto folder = saves() / "BLUS30001LATER", kept = hdd.parent_path() / "save-history" / "BLUS30001LATER";
        const auto load = [] { read_back.clear(); return call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}); };
        const auto save = [](const char* what) { payload = what; return call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}); };
        rr7::refused_save_wait_ms = 100000;  // (by hand here)
        check(save("one") == 0 && save("two") == 0, "a save");
        // (A file where the history's folder would be is what the disk refuses it for, on every system.)
        const auto refuse = [&] { stdfs::rename(kept, kept.native() + stdfs::path(".aside").native()); std::ofstream(kept) << "in the way"; };
        const auto let_go = [&] { stdfs::remove(kept); stdfs::rename(kept.native() + stdfs::path(".aside").native(), kept); };
        refuse();
        check(save("three") == 0x8002b402u && file(folder / "DATA.BIN") == "two" && rr7::take_save_note().find("couldn't be saved") != std::string::npos, "refused, and said");
        check(!rr7::write_refused_saves() && file(folder / "DATA.BIN") == "two", "still refused");
        let_go();
        check(rr7::write_refused_saves() && file(folder / "DATA.BIN") == "three" && file(kept / "1" / "DATA.BIN") == "two", "let go, it is written, the one before it kept");
        check(rr7::take_save_note().find("is written now") != std::string::npos && rr7::write_refused_saves() && rr7::take_save_note().empty(), "once, and said");
        {   // A replay isn't kept: another may be in its slot by the time the disk takes it.
            refuse();
            payload = "a replay";
            check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0x8002b402u && rr7::take_save_note().find("couldn't be saved") != std::string::npos, "a replay refused, and said");
            let_go();
            std::ofstream(folder / "DATA.BIN", std::ios::binary) << "another replay";
            check(rr7::write_refused_saves() && file(folder / "DATA.BIN") == "another replay" && rr7::take_save_note().empty(), "what is in its slot now isn't written over");
            check(save("three") == 0, "saved again");
        }
        refuse();
        check(save("four") == 0x8002b402u, "refused again");
        let_go();
        check(save("five") == 0 && rr7::write_refused_saves() && file(folder / "DATA.BIN") == "five", "a newer save isn't written over by it");
        refuse();
        check(save("six") == 0x8002b402u, "and again");
        let_go();
        check(load() == 0 && read_back == "six", "a load has it, not the one before");
        // Two refused one after the other, each with a file of its own: both files are written.
        refuse();
        written_name = "MORE.BIN";
        check(save("more") == 0x8002b402u, "refused, one file");
        written_name = "DATA.BIN";
        check(save("seven") == 0x8002b402u, "refused, another");
        let_go();
        check(rr7::write_refused_saves() && file(folder / "MORE.BIN") == "more" && file(folder / "DATA.BIN") == "seven", "the first one's file isn't lost with it");
        // Deleted while it waits to be tried again: it stays deleted. (The other thread stands at the lock as the save goes.)
        for (int n = 0; n < 12; ++n) {
            check(save("to go") == 0, "a save to delete");
            refuse();
            check(save("refused") == 0x8002b402u, "and a later one refused");
            let_go();
            std::thread again([&] {
                while (stdfs::exists(folder)) std::this_thread::yield();
                (void)rr7::write_refused_saves();
            });
            std::thread player([&] {
                rr7::DeleteScreen screen;
                for (const char* const answer : {"BLUS30001LATER", ""}) {
                    const uint64_t last = screen.id;
                    while (!rr7::delete_screen(screen) || screen.id == last) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    rr7::answer_delete_screen(screen.id, answer);
                }
            });
            (void)call("cellSaveDataDelete", {0});
            player.join(), again.join();
            check(!stdfs::exists(folder) && rr7::write_refused_saves() && !stdfs::exists(folder), "a deleted save doesn't come back");
            stdfs::remove_all(folder);
        }
        (void)rr7::take_save_note();
    }

#if defined(_WIN32)
    // A save another program holds (a virus scanner, a cloud folder): waited for; held for longer, an access error and
    // never "no data", said on screen, and nothing written over it until the game has read it.
    {
        struct Held {
            HANDLE file;
            explicit Held(const stdfs::path& p) : file(CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr)) {}
            ~Held() { release(); }
            Held(const Held&) = delete;
            Held& operator=(const Held&) = delete;
            void release() {
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                file = INVALID_HANDLE_VALUE;
            }
        };
        const auto folder = saves() / "BLUS30001HELD";
        const auto load = [] { return call("cellSaveDataAutoLoad", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kLoadFile), 0}); };
        const auto save = [] { return call("cellSaveDataAutoSave", {0, kFixedName, 0, kSetBuf, opd(kStatus), opd(kFile), 0}); };
        put_text(kFixedName, "BLUS30001HELD");
        payload = "the player's";
        check(save() == 0 && load() == 0 && read_back == "the player's", "a save to hold");
        (void)rr7::take_save_note();
        qilin::saves::held_wait_ms = 600;
        {
            Held held(folder / "PARAM.SFO");
            payload = "played on";
            const auto from = std::chrono::steady_clock::now();
            check(save() == 0x8002b402u && file(folder / "DATA.BIN") == "the player's" && rr7::take_save_note().find("BLUS30001HELD") != std::string::npos, "held longer as the game saves");
            check(std::chrono::steady_clock::now() - from < std::chrono::milliseconds(1100), "and waited for once");
            held.release();
            check(rr7::write_refused_saves() && file(folder / "DATA.BIN") == "played on", "what it saved is written once it is let go");
            payload = "the player's";
            check(save() == 0 && load() == 0, "as before");
            (void)rr7::take_save_note();
        }
        {
            Held held(folder / "PARAM.SFO");
            std::thread release([&] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); held.release(); });
            const bool loaded = load() == 0 && read_back == "the player's";
            release.join();
            check(loaded && rr7::take_save_note().empty(), "a save held for a moment is waited for");
        }
        payload = "a new game's";
        for (const char* name : {"PARAM.SFO", "DATA.BIN"}) {
            Held held(folder / name);
            const std::filesystem::path whole = std::filesystem::absolute(folder / name).make_preferred();
            check(qilin::saves::held_by_another(L"\\\\?\\" + whole.native()), "held, also by its name in Windows' long form");
            check(load() == 0x8002b402u, "a save held for longer is an access error, not a save that isn't there");
            check(rr7::take_save_note().find("BLUS30001HELD") != std::string::npos, "and the player is told");
            held.release();
            check(save() == 0x8002b402u && file(folder / "DATA.BIN") == "the player's", "it isn't written over before the game has read it");
            check(!rr7::take_save_note().empty(), "which is said too");
            check(load() == 0 && read_back == "the player's", "let go, it loads as it was");
        }
        {   // A replay held as the list is made: the game takes its name for a free one. It stays, also once it is let go.
            const auto replay = saves() / names[0];
            const std::string was = file(replay / "DATA.BIN");
            put_text(kPrefix, names[0]), put_text(kNewName, names[0]), put_text(kFixedName, names[0]);
            payload = "a new replay";
            Held held(replay / "PARAM.SFO");
            check(list_save() == 0x8002b402u && rr7::take_save_note().find(names[0]) != std::string::npos, "a held replay's name isn't a new save's");
            check(call("cellSaveDataFixedSave", {0, kSetList, kSetBuf, opd(kFixed), opd(kStatus), opd(kFile), 0}) == 0x8002b402u, "nor is it kept to be written over it");
            held.release();
            check(rr7::write_refused_saves() && !was.empty() && file(replay / "DATA.BIN") == was, "let go, the replay is as it was");
            put_text(kPrefix, "BLUS30001REPLAY"), put_text(kFixedName, "BLUS30001HELD");
            payload = "a new game's";
            (void)rr7::take_save_note();
        }
        {   // another file of the save read meanwhile is not the one the game couldn't read
            std::ofstream(folder / "MORE.BIN", std::ios::binary) << "more";
            Held held(folder / "DATA.BIN");
            check(load() == 0x8002b402u, "one file of a save held");
            held.release();
            load_file = "MORE.BIN";
            check(load() == 0 && read_back == "more", "its other file is read");
            check(save() == 0x8002b402u && file(folder / "DATA.BIN") == "the player's", "the one that wasn't read is still not written over");
            (void)rr7::take_save_note();
            load_file = "DATA.BIN";
            check(load() == 0 && read_back == "the player's", "until it is read too");
        }
        check(save() == 0 && file(folder / "DATA.BIN") == "a new game's", "and is written again once read");
        {
            Held held(saves() / names[1] / "PARAM.SFO");
            (void)list_load();
            check(rr7::take_save_note().find(names[1]) != std::string::npos, "a save left out of the list as it is held is named");
        }
        {   // two at once: both named
            Held one(saves() / names[1] / "PARAM.SFO"), two(folder / "PARAM.SFO");
            check(load() == 0x8002b402u, "with another save held as well, it is still an access error");
            (void)list_load();
            const std::string said = rr7::take_save_note();
            check(said.find(names[1]) != std::string::npos && said.find("BLUS30001HELD") != std::string::npos, "two saves held at once are both named");
        }
        check(load() == 0, "and both are let go");
        qilin::saves::held_wait_ms = 2000;
    }
#endif

    // Every save's disk work was done with the core token given up (other guest threads ran meanwhile), and the
    // token was back before the call returned to the game.
    check(cores_given_up > 0 && cores_given_up == cores_taken_back && core_held,
          "a save gives the core token up for its disk work and takes it back");

    std::error_code ignored;
    stdfs::remove_all(hdd.parent_path(), ignored);
    if (failures) return 1;
    std::puts("savedata_test: ok");
    return 0;
}
