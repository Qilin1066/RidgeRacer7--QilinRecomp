// Real file and thread syscalls, with guest memory and the renderer stood in.
// No game files, window, sound device or GPU are needed.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "guest_thread.hpp"
#include "kernel.hpp"
#include "read_ahead.hpp"
#include "renderer.hpp"
#include "save_screens.hpp"
#include "qilin/host/cache_file.hpp"
#include "title.hpp"
#include "qilin/rt/report.hpp"

namespace {
using namespace std::chrono_literals;
using rr7::Cpu;
std::vector<uint8_t> memory(1u << 20);
std::vector<std::string> tty_messages;
rr7::GameInfo info;
thread_local uint32_t thread_id = rr7::kFirstThreadId;
thread_local std::string thread_called;  // (set_current_thread's name)
std::string worker_called;               // (the last guest thread's, as it ran)
thread_local const Cpu* active_cpu = nullptr;
std::mutex gate_mutex;
std::condition_variable gate_changed;
bool entered = false, released = false;
std::atomic<bool> block_read{false};
std::atomic<uint32_t> block_only{0};  // if set, only a read into this guest address parks (the others go on)
std::atomic<bool> measure_stack{false};  // the "stack" case: the guest thread measures and uses its host stack
std::atomic<size_t> guest_stack{0}, stack_used{0};
uint32_t watched_output = 0;
uint64_t prepared_bytes = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::_Exit(1);  // a negative test may still have a parked worker
    }
}
void park() {
    std::unique_lock lock(gate_mutex);
    entered = true;
    gate_changed.notify_all();
    check(gate_changed.wait_for(lock, 5s, [] { return released; }), "worker release timed out");
}
void wait_entered() {
    std::unique_lock lock(gate_mutex);
    check(gate_changed.wait_for(lock, 5s, [] { return entered; }), "worker did not start");
}
void release() {
    const std::lock_guard lock(gate_mutex);
    released = true;
    gate_changed.notify_all();
}
void reset_gate() {
    const std::lock_guard lock(gate_mutex);
    entered = released = false;
}
using Handler = void (*)(Cpu&);
Handler file_call(const char* name) {
    for (const auto& entry : rr7::fs_imports())
        if (std::strcmp(entry.name, name) == 0) return entry.handler;
    check(false, "missing file syscall");
    return nullptr;
}
Handler thread_call(uint32_t number) {
    for (const auto& entry : rr7::thread_system_calls())
        if (entry.number == number) return entry.handler;
    check(false, "missing thread syscall");
    return nullptr;
}
uint64_t open_file(const char* name, uint32_t flags, uint32_t& fd) {
    const std::string path = std::string("/dev_hdd0/") + name;
    std::memcpy(memory.data() + 0x1000, path.c_str(), path.size() + 1);
    Cpu cpu;
    cpu.r[3] = 0x1000; cpu.r[4] = flags; cpu.r[5] = 0x2000;
    file_call("cellFsOpen")(cpu);
    if (cpu.r[3] == rr7::kOk) fd = rr7::load32(0x2000);
    return cpu.r[3];
}
void close_file(uint32_t fd) {
    Cpu cpu;
    cpu.r[3] = fd;
    file_call("cellFsClose")(cpu);
    check(cpu.r[3] == rr7::kOk, "close failed");
}
void full_table() {
    std::vector<uint32_t> descriptors;
    uint32_t fd = 0;
    for (unsigned i = 0; i < 253; ++i) {
        check(open_file("probe.bin", 0, fd) == rr7::kOk, "fill descriptor table");
        descriptors.push_back(fd);
    }
    check(open_file("probe.bin", 1 | 01000, fd) == 0x8001002Cu, "full table must report too many files before truncating");
    std::ifstream input(info.hdd / "probe.bin", std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    check(bytes == "hello", "failed open truncated the existing file");
    check(open_file("new.bin", 1 | 0100, fd) == 0x8001002Cu, "full table must report too many files before creating");
    check(!std::filesystem::exists(info.hdd / "new.bin"), "failed open created a file");
    for (uint32_t descriptor : descriptors) close_file(descriptor);
}
void read_close() {
    uint32_t fd = 0;
    check(open_file("probe.bin", 0, fd) == rr7::kOk, "open for read/close");
    reset_gate();
    block_read = true;
    std::thread reader([fd] {
        Cpu cpu;
        cpu.r[3] = fd; cpu.r[4] = 0x3000; cpu.r[5] = 5; cpu.r[6] = 0x4000;
        file_call("cellFsRead")(cpu);
        check(cpu.r[3] == rr7::kOk, "read failed");
    });
    wait_entered();
    check(std::memcmp(memory.data() + 0x3000, "\0\0\0\0\0", 5) == 0,
          "file data is not published before the renderer write guard is available");
    std::promise<void> started;
    auto ready = started.get_future();
    auto closer = std::async(std::launch::async, [fd, &started] {
        started.set_value();
        close_file(fd);
    });
    ready.wait();
    check(closer.wait_for(200ms) == std::future_status::timeout, "close released the file during an active read");
    release();
    reader.join();
    check(closer.wait_for(5s) == std::future_status::ready, "close remained blocked after read");
    closer.get();
    block_read = false;
    check(rr7::load64(0x4000) == 5 && std::memcmp(memory.data() + 0x3000, "hello", 5) == 0, "read data changed");
}
// A read under way on one file (parked as it publishes its bytes, its descriptor's lock held) doesn't hold up another
// file's calls: one lock over every file held a film's 64 KB read behind a 2 MB load of another for 1.5 s.
void read_other() {
    { std::ofstream output(info.hdd / "other.bin", std::ios::binary); output << "world"; }
    uint32_t first = 0, second = 0;
    check(open_file("probe.bin", 0, first) == rr7::kOk && open_file("other.bin", 0, second) == rr7::kOk, "open two files");
    reset_gate();
    block_only = 0x3000;
    block_read = true;
    std::thread reader([first] {
        Cpu cpu;
        cpu.r[3] = first; cpu.r[4] = 0x3000; cpu.r[5] = 5; cpu.r[6] = 0x4000;
        file_call("cellFsRead")(cpu);
        check(cpu.r[3] == rr7::kOk, "the parked read failed");
    });
    wait_entered();
    auto other = std::async(std::launch::async, [second] {
        Cpu read_call;
        read_call.r[3] = second; read_call.r[4] = 0x5000; read_call.r[5] = 5; read_call.r[6] = 0x5100;
        file_call("cellFsRead")(read_call);
        check(read_call.r[3] == rr7::kOk, "read of the other file");
        Cpu seek_call;
        seek_call.r[3] = second; seek_call.r[4] = 0; seek_call.r[5] = 0; seek_call.r[6] = 0x5200;
        file_call("cellFsLseek")(seek_call);
        check(seek_call.r[3] == rr7::kOk && rr7::load64(0x5200) == 0, "seek of the other file");
        Cpu stat_call;
        stat_call.r[3] = second; stat_call.r[4] = 0x5300;
        file_call("cellFsFstat")(stat_call);
        check(stat_call.r[3] == rr7::kOk, "fstat of the other file");
        uint32_t third = 0;
        check(open_file("other.bin", 0, third) == rr7::kOk && third != second, "open a third descriptor");
        close_file(third);
        close_file(second);
    });
    const bool went_on = other.wait_for(3s) == std::future_status::ready;
    release();
    reader.join();
    block_read = false;
    block_only = 0;
    check(went_on, "a call on another file waited for a read under way");
    other.get();
    check(rr7::load64(0x5100) == 5 && std::memcmp(memory.data() + 0x5000, "world", 5) == 0, "the other file's bytes");
    check(rr7::load64(0x4000) == 5 && std::memcmp(memory.data() + 0x3000, "hello", 5) == 0, "the parked read's bytes");
    close_file(first);
}
void file_semantics() {
    const auto call = [](const char* name, std::initializer_list<uint64_t> args) {
        Cpu cpu{};
        std::copy(args.begin(), args.end(), cpu.r + 3);
        file_call(name)(cpu);
        return cpu.r[3];
    };
    const auto load_path = [](const char* path) { std::strcpy(reinterpret_cast<char*>(memory.data() + 0x1000), path); };
    constexpr uint32_t kResult = 0x4000, kBuffer = 0x3000;
    // A directory's first two entries: "." and "..", both directories (type 1).
    const auto skip_dots = [&](uint32_t dir) {
        for (const char* dot : {".", ".."}) {
            const bool read = call("cellFsReaddir", {dir, kBuffer, kResult}) == rr7::kOk && rr7::load64(kResult) == 258;
            check(read && memory[kBuffer] == 1 && memory[kBuffer + 1] == std::strlen(dot) &&
                      std::memcmp(memory.data() + kBuffer + 2, dot, std::strlen(dot) + 1) == 0,
                  "a directory lists . and .. first, as directories");
        }
    };
    uint32_t fd = 0;
    check(open_file("created.bin", 0100, fd) == rr7::kOk, "create a file with a read-only descriptor");
    watched_output = kResult;
    check(call("cellFsFstat", {fd, kResult}) == rr7::kOk && rr7::load64(kResult + 36) == 0,
          "the new file is empty");
    check(prepared_bytes == 52, "fstat synchronizes the guest's output record before writing it");
    watched_output = 0;
    check((rr7::load32(kResult) & 0777) == 0666, "file permissions follow the mount, independent of the descriptor's access");
    check(call("cellFsWrite", {fd, kBuffer, 1, kResult}) == 0x8001002Au, "read-only descriptor rejects a write");
    close_file(fd);
    load_path("/dev_hdd0");
    check(call("cellFsOpendir", {0x1000, kResult}) == rr7::kOk, "open the test directory");
    const uint32_t directory_fd = rr7::load32(kResult);
    watched_output = kBuffer;
    check(call("cellFsReaddir", {directory_fd, kBuffer, kResult}) == rr7::kOk && rr7::load64(kResult) == 258 &&
          prepared_bytes == 258, "readdir synchronizes the guest's directory entry before writing it");
    watched_output = 0;
    check(call("cellFsClosedir", {directory_fd}) == rr7::kOk, "close the test directory");
    check(call("cellFsOpendir", {0x1000, kResult}) == rr7::kOk, "open the test directory again");
    {
        const uint32_t listed = rr7::load32(kResult);
        skip_dots(listed);
        check(call("cellFsClosedir", {listed}) == rr7::kOk, "close it");
    }
    check(open_file("probe.bin", 1 | 0100 | 0200, fd) == 0x80010014u, "exclusive creation preserves the existing file");
    check(open_file("probe.bin", 1 | 02000, fd) == rr7::kOk, "open a write-only append descriptor");
    check(call("cellFsRead", {fd, kBuffer, 1, kResult}) == 0x8001002Au, "write-only descriptor rejects a read");
    check(call("cellFsLseek", {fd, 0, 0, kResult}) == rr7::kOk, "seek before appending");
    std::memcpy(memory.data() + kBuffer, "++", 2);
    check(call("cellFsWrite", {fd, kBuffer, 2, kResult}) == rr7::kOk && rr7::load64(kResult) == 2, "append writes at the end");
    check(call("cellFsFstat", {fd, kResult}) == rr7::kOk && rr7::load64(kResult + 36) == 7, "descriptor gives the updated size");
    // Its times: the file's last change, in seconds since 1970 (this century's), not 0.
    check(rr7::load64(kResult + 20) > 946684800u && rr7::load64(kResult + 12) == rr7::load64(kResult + 20), "fstat gives the file's times");
    check(call("cellFsFstat", {fd, 0}) == rr7::kEfault, "fstat checks its output pointer");
    check(call("cellFsFstat", {fd, 0xFFFFFFF0u}) == rr7::kEfault && call("cellFsLseek", {fd, 0, 0, 0xFFFFFFFCu}) == rr7::kEfault,
          "fstat and lseek refuse an output running off the end of memory");
    close_file(fd);
    std::ifstream input(info.hdd / "probe.bin", std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    input.close();
    check(bytes == "hello++", "access and append leave the original bytes intact");
    load_path("/dev_hdd0/probe.bin");
    check(call("cellFsOpendir", {0x1000, kResult}) == 0x8001002Eu, "opening a regular file as a directory reports ENOTDIR");
    load_path("/dev_hdd0/probe.bin/");
    const auto trailing_open = call("cellFsOpen", {0x1000, 0, kResult, 0, 0});
    check(trailing_open == 0x8001002Eu, "opening a regular file with a trailing slash reports ENOTDIR");
    if (trailing_open == rr7::kOk) close_file(rr7::load32(kResult));
    {
        const auto disposable = info.hdd / "trailing.bin";
        { std::ofstream file(disposable); file << "preserve this file"; }
        load_path("/dev_hdd0/trailing.bin/.");
        check(call("cellFsUnlink", {0x1000}) == 0x8001002Eu && std::filesystem::is_regular_file(disposable),
              "unlinking a path ending in slash-dot requires a directory and preserves the file");
        load_path("/dev_hdd0/missing.bin/");
        const auto trailing_create = call("cellFsOpen", {0x1000, 1 | 0100, kResult, 0, 0});
        check(trailing_create != rr7::kOk && !std::filesystem::exists(info.hdd / "missing.bin"),
              "creating a regular file with a trailing slash fails without creating anything");
        if (trailing_create == rr7::kOk) close_file(rr7::load32(kResult));
    }
    // A read-write descriptor read from and then written to with no seek between (C's streams need one: Windows' wrote
    // nothing): the write lands where the read ended.
    check(open_file("probe.bin", 2, fd) == rr7::kOk, "open a read-write descriptor");
    check(call("cellFsRead", {fd, kBuffer, 2, kResult}) == rr7::kOk && rr7::load64(kResult) == 2, "read the first two bytes");
    std::memcpy(memory.data() + kBuffer, "XY", 2);
    check(call("cellFsWrite", {fd, kBuffer, 2, kResult}) == rr7::kOk && rr7::load64(kResult) == 2, "a write straight after a read");
    check(call("cellFsRead", {fd, kBuffer, 3, kResult}) == rr7::kOk && rr7::load64(kResult) == 3 &&
              std::memcmp(memory.data() + kBuffer, "o++", 3) == 0,
          "a read straight after that write goes on after it");
    close_file(fd);
    {
        std::ifstream reread(info.hdd / "probe.bin", std::ios::binary);
        const std::string now((std::istreambuf_iterator<char>(reread)), {});
        check(now == "heXYo++", "the write after a read reaches the file at the read's end");
    }
    {
        constexpr uint32_t destination = 0x10000;
        std::vector<uint8_t> large(64 * 1024 + 19);
        for (size_t i = 0; i < large.size(); ++i) large[i] = static_cast<uint8_t>(i * 37 + 11);
        {
            std::ofstream file(info.hdd / "staged-read.bin", std::ios::binary);
            file.write(reinterpret_cast<const char*>(large.data()), static_cast<std::streamsize>(large.size()));
            check(file.good(), "write the multichunk file fixture");
        }
        memory[destination + large.size()] = 0x7e;
        check(open_file("staged-read.bin", 0, fd) == rr7::kOk, "open the multichunk file fixture");
        check(call("cellFsRead", {fd, destination, large.size() + 1, kResult}) == rr7::kOk &&
              rr7::load64(kResult) == large.size() &&
              std::memcmp(memory.data() + destination, large.data(), large.size()) == 0 &&
              memory[destination + large.size()] == 0x7e,
              "a multichunk read publishes only the bytes before EOF");
        close_file(fd);
    }
    const auto nested = "a/b/c/d/e/f/g/h/i/j/../../../../../../../../../../probe.bin";
    check(open_file(nested, 0, fd) == rr7::kOk, "a deep guest path can pop overflow and inline parent components");
    close_file(fd);
    {
        // The disc's files: short reads one after another, seeks back and forth and past the end, long reads among them,
        // each as the file has it.
        const auto folder = info.hdd.parent_path() / "disc" / "PS3_GAME" / "USRDIR";
        std::filesystem::create_directories(folder);
        const auto before = std::exchange(info.usrdir, folder);
        std::vector<uint8_t> whole(20000);
        for (size_t i = 0; i < whole.size(); ++i) whole[i] = static_cast<uint8_t>(i * 31 + (i >> 8));
        {
            std::ofstream file(folder / "direct.bin", std::ios::binary);
            file.write(reinterpret_cast<const char*>(whole.data()), static_cast<std::streamsize>(whole.size()));
        }
        load_path("/app_home/direct.bin");
        check(call("cellFsOpen", {0x1000, 0, kResult, 0, 0}) == rr7::kOk, "open a file of the disc's");
        fd = rr7::load32(kResult);
        uint64_t at = 0;
        const auto read = [&](uint64_t asked) {
            const uint64_t expected = at >= whole.size() ? 0 : std::min<uint64_t>(asked, whole.size() - at);
            check(call("cellFsRead", {fd, 0x10000, asked, kResult}) == rr7::kOk && rr7::load64(kResult) == expected &&
                      (!expected || std::memcmp(memory.data() + 0x10000, whole.data() + at, expected) == 0),
                  "a read of the disc's file gives its bytes at the descriptor's place");
            at += expected;
        };
        const auto seek = [&](int64_t offset, uint64_t whence, uint64_t to) {
            check(call("cellFsLseek", {fd, static_cast<uint64_t>(offset), whence, kResult}) == rr7::kOk && rr7::load64(kResult) == to, "a seek of the disc's file");
            at = to;
        };
        for (const uint64_t n : {3, 100, 4000, 1, 4095, 4096, 5000, 17, 0, 9000}) read(n);
        seek(-10, 2, 19990), read(4), read(100), read(1);
        seek(4090, 0, 4090), read(20), seek(-15, 1, 4095), read(2), read(4094);
        seek(30000, 0, 30000), read(8), seek(0, 0, 0), read(20001);
        check(call("cellFsLseek", {fd, static_cast<uint64_t>(-1), 0, kResult}) == rr7::kEinval && call("cellFsLseek", {fd, 0, 3, kResult}) == rr7::kEinval,
              "a place before the start is refused");
        at = 20000, read(5);
        close_file(fd);
        load_path("/app_home");
        check(call("cellFsOpen", {0x1000, 0, kResult, 0, 0}) == 0x80010012u, "a folder opened as a file is told so");
        load_path("/app_home/missing.bin");
        check(call("cellFsOpen", {0x1000, 0, kResult, 0, 0}) == rr7::kEnoent, "a file of the disc's that isn't there");
        info.usrdir = before;
    }
    check(call("cellFsOpen", {0x1000, 0, 0, 0, 0}) == rr7::kEfault, "open checks its output pointer");
    check(call("cellFsOpen", {0x1000, 0, 0xFFFFFFFEu, 0, 0}) == rr7::kEfault, "open refuses a descriptor output running off the end of memory");
    {
        const auto target = info.hdd / "link-target";
        const auto link = info.hdd / "link";
        std::filesystem::create_directory(target);
        load_path("/dev_hdd0/link-target");
        check(call("cellFsUnlink", {0x1000}) == 0x80010012u, "unlink refuses an actual directory");
        // Windows can require a privilege for symlink creation.
        std::error_code link_error;
        std::filesystem::create_directory_symlink(target, link, link_error);
        if (!link_error) {
            load_path("/dev_hdd0/link");
            check(call("cellFsUnlink", {0x1000}) == rr7::kOk && std::filesystem::is_directory(target),
                  "unlink removes a directory symlink without removing its target");
            std::filesystem::create_symlink(info.hdd / "missing-file", link, link_error);
            check(!link_error, "create a dangling symlink");
            check(call("cellFsUnlink", {0x1000}) == rr7::kOk, "unlink removes a dangling symlink");
        }
    }
#ifdef _WIN32  // (Windows alone: a host sharing failure, and a name too long for cellFs)
    check(open_file("bad-\xFF.bin", 0, fd) == rr7::kEinval, "unconvertible guest filenames return an error");
    {
        const auto folder = info.hdd / "mixed-names";
        std::filesystem::create_directory(folder);
        std::ofstream(folder / "visible.bin").put('x');
        const auto invalid = folder / std::wstring(1, static_cast<wchar_t>(0xd800));
        const HANDLE fixture = CreateFileW(invalid.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fixture != INVALID_HANDLE_VALUE) {
            CloseHandle(fixture);
            load_path("/dev_hdd0/mixed-names");
            check(call("cellFsOpendir", {0x1000, kResult}) == rr7::kOk, "one host filename without a UTF-8 spelling cannot abort directory open");
            const uint32_t dir = rr7::load32(kResult);
            skip_dots(dir);
            check(call("cellFsReaddir", {dir, kBuffer, kResult}) == rr7::kOk && rr7::load64(kResult) == 258 &&
                  std::memcmp(memory.data() + kBuffer + 2, "visible.bin", 12) == 0 &&
                  call("cellFsReaddir", {dir, kBuffer, kResult}) == rr7::kOk && rr7::load64(kResult) == 0,
                  "the guest can still list the directory's representable name");
            check(call("cellFsClosedir", {dir}) == rr7::kOk, "close the mixed-name directory");
        }
    }
    const HANDLE locked = CreateFileW((info.hdd / "probe.bin").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    check(locked != INVALID_HANDLE_VALUE, "lock the fixture");
    check(open_file("probe.bin", 0, fd) == 0x80010029u, "a host sharing failure returns an access error");
    load_path("/dev_hdd0/probe.bin");
    check(call("cellFsUnlink", {0x1000}) == 0x80010029u, "an unlink refused by the host returns immediately");
    CloseHandle(locked);
    // A name past cellFs's 255 bytes: only Windows holds one (90 UTF-16 units, 270 UTF-8 bytes); Linux and macOS
    // refuse a name over 255 bytes, so a game there never meets one.
    const auto directory = info.hdd / "large-name";
    std::filesystem::create_directory(directory);
    std::u8string name;
    for (int i = 0; i < 90; ++i) name += u8"\u4fdd";
    { std::ofstream output(directory / std::filesystem::path(name)); check(bool(output), "create a long UTF-8 name"); }
    load_path("/dev_hdd0/large-name");
    check(call("cellFsOpendir", {0x1000, 0x2000}) == rr7::kOk, "open the long-name directory");
    fd = rr7::load32(0x2000);
    check(call("cellFsReaddir", {fd, 0, kResult}) == rr7::kEfault, "directory reads check the result pointer");
    skip_dots(fd);
    check(call("cellFsReaddir", {fd, kBuffer, kResult}) == rr7::kOk && rr7::load64(kResult) == 0,
          "a name longer than a console's is left out (an error at its turn, and nothing after it was listed)");
    check(call("cellFsClosedir", {fd}) == rr7::kOk, "close the directory");
#endif
}
// Downloadable content as the game meets it (GitHub issue 9; docs/runtime.md, "Downloadable content"). Read off the game
// (0x1b3f8 to 0x1ba80): at start-up it lists /dev_hdd0/game/BLJS10001/USRDIR/ once and marks music track NN of DISC 2:
// Net DISC as there for each file (type 2) named BGM00000000000 and two digits; DISC 2's track list is built from those
// marks alone (0x1b1130), so the listing is what makes it selectable. sceNpDrmIsAvailable (0 to go on) and cellFsOpen
// with an EDAT's argument come only when a track is played. `qilin dlc` leaves RPCS3's decrypted X.edat.unedat (and an
// X.edat when it was already decrypted): each must be listed once, as X.edat, and read as the plain copy.
void content() {
    const auto call = [](std::span<const rr7::NativeImport> table, const char* name, std::initializer_list<uint64_t> args) {
        Cpu cpu{};
        std::copy(args.begin(), args.end(), cpu.r + 3);
        for (const auto& entry : table)
            if (std::strcmp(entry.name, name) == 0) {
                entry.handler(cpu);
                return cpu.r[3];
            }
        check(false, "missing content import");
        return uint64_t{0};
    };
    const auto put = [](uint32_t at, const std::string& text) { std::memcpy(memory.data() + at, text.c_str(), text.size() + 1); };
    const auto usrdir = info.hdd / "game" / "BLJS10001" / "USRDIR";
    std::filesystem::create_directories(usrdir);
    const auto write = [&](const char* name, const std::string& bytes) {
        std::ofstream output(usrdir / name, std::ios::binary);
        output << bytes;
        check(bool(output), "write a content fixture");
    };
    write("BGM0000000000000.nub.edat.unedat", "track 0");             // decrypted by `qilin dlc`, the EDAT removed
    write("BGM0000000000019.nub.edat", std::string("NPD\0", 4) + "x");  // the encrypted EDAT left beside its copy
    write("BGM0000000000019.nub.edat.unedat", "track 19");
    write("STICKER000000007.edat.unedat", "sticker 7");
    write("readme.txt", "not content");
    // What systems leave in a folder: with it, all the content there is no longer fitted in the 128 names the game's lister takes.
    for (const char* name : {"desktop.ini", "Thumbs.db", ".DS_Store", "._BGM0000000000019.nub.edat", "._STICKER000000007.edat.unedat"}) write(name, "litter");
    write("BGM0000000000007.nub.edat.unedat", "");  // (RPCS3 stopped as it made it)
    // Still encrypted, with no copy: left out, so that the game doesn't offer what could only stop it.
    write("BGM0000000000004.nub.edat", std::string("NPD\0", 4) + "x");
    write("BGM0000000000006.nub.edat.unedat", std::string("NPD\0", 4) + "x");
    constexpr uint32_t kPath = 0x1000, kFd = 0x2000, kEntry = 0x3000, kRead = 0x4000, kArgument = 0x4100, kKey = 0x4200, kBuffer = 0x4400;
    put(kPath, "/dev_hdd0/game/BLJS10001/USRDIR/");  // as the game's lister names it, with the slash
    check(call(rr7::fs_imports(), "cellFsOpendir", {kPath, kFd}) == rr7::kOk, "open the content folder");
    const uint32_t dir = rr7::load32(kFd);
    std::vector<std::string> listed;
    std::vector<int> tracks;
    for (;;) {
        check(call(rr7::fs_imports(), "cellFsReaddir", {dir, kEntry, kRead}) == rr7::kOk, "read the content folder");
        if (rr7::load64(kRead) == 0) break;
        const std::string name(reinterpret_cast<const char*>(memory.data() + kEntry + 2), memory[kEntry + 1]);
        if (name == "." || name == "..") {
            check(memory[kEntry] == 1 && listed.empty(), "the directory's dot entries come first, as directories");
            continue;
        }
        check(memory[kEntry] == 2, "content is listed as files (the game takes only type 2)");
        listed.push_back(name);
        // The game's own test: the prefix, then two digits giving the track (0 to 19).
        if (name.size() >= 16 && name.starts_with("BGM00000000000"))
            tracks.push_back((name[14] - '0') * 10 + (name[15] - '0'));
    }
    check(call(rr7::fs_imports(), "cellFsClosedir", {dir}) == rr7::kOk, "close the content folder");
    check(listed == std::vector<std::string>{"BGM0000000000000.nub.edat", "BGM0000000000019.nub.edat", "STICKER000000007.edat", "readme.txt"},
          "each piece of content is listed once, by its EDAT's name");
    check(tracks == std::vector<int>{0, 19}, "the music the listing marks for DISC 2");

    std::memset(memory.data() + kKey, 0x5a, 16);  // the music's key: the game passes one, which RPCS3's licence stands for here
    for (const char* name : {"BGM0000000000000.nub.edat", "BGM0000000000019.nub.edat"}) {
        put(kPath, std::string("/dev_hdd0/game/BLJS10001/USRDIR/") + name);
        check(call(rr7::np_imports(), "sceNpDrmIsAvailable", {kKey, kPath}) == rr7::kOk, "a decrypted track is available");
    }
    put(kPath, "/dev_hdd0/game/BLJS10001/USRDIR/BGM0000000000005.nub.edat");
    check(call(rr7::np_imports(), "sceNpDrmIsAvailable", {kKey, kPath}) != rr7::kOk, "a track that isn't installed is not available");

    rr7::store64(kArgument, 2);  // cellFsOpen's argument for an EDAT: 8 bytes holding 2
    put(kPath, "/dev_hdd0/game/BLJS10001/USRDIR/BGM0000000000019.nub.edat");
    check(call(rr7::fs_imports(), "cellFsOpen", {kPath, 0, kFd, kArgument, 8}) == rr7::kOk, "open a track as an EDAT");
    const uint32_t fd = rr7::load32(kFd);
    check(call(rr7::fs_imports(), "cellFsRead", {fd, kBuffer, 64, kRead}) == rr7::kOk && rr7::load64(kRead) == 8 &&
              std::memcmp(memory.data() + kBuffer, "track 19", 8) == 0,
          "an EDAT's open reads RPCS3's decrypted copy, not the encrypted file");
    close_file(fd);
    put(kPath, "/dev_hdd0/game/BLJS10001/USRDIR/BGM0000000000005.nub.edat");
    check(call(rr7::fs_imports(), "cellFsOpen", {kPath, 0, kFd, kArgument, 8}) == rr7::kEnoent, "a missing track can't be opened");
    // Tracks still encrypted (as they are, or as a copy RPCS3 couldn't make) are asked for all the same: not available, as
    // one without its licence is, and the game goes on. (`fatal` would end this case.)
    for (const char* name : {"BGM0000000000004.nub.edat", "BGM0000000000006.nub.edat"}) {
        put(kPath, std::string("/dev_hdd0/game/BLJS10001/USRDIR/") + name);
        check(call(rr7::np_imports(), "sceNpDrmIsAvailable", {kKey, kPath}) != rr7::kOk, "an encrypted track is not available");
        check(call(rr7::fs_imports(), "cellFsOpen", {kPath, 0, kFd, kArgument, 8}) == 0x80010029u, "an encrypted track can't be opened");
    }
    put(kPath, "/dev_hdd0/game/BLJS10001/USRDIR/BGM0000000000007.nub.edat");
    check(call(rr7::np_imports(), "sceNpDrmIsAvailable", {kKey, kPath}) != rr7::kOk, "a track with an empty copy is not available");
    {
        const auto report = qilin::check_content(info.hdd);
        check(report.music == 2 && report.stickers == 1 && report.problems.size() == 1, "the litter isn't called content with a wrong name");
    }
#ifdef _WIN32
    // A track another program holds for a moment is waited for.
    {
        const HANDLE held = CreateFileW((usrdir / "BGM0000000000019.nub.edat.unedat").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold a track");
        std::thread let_go([&] { std::this_thread::sleep_for(200ms); CloseHandle(held); });
        put(kPath, "/dev_hdd0/game/BLJS10001/USRDIR/BGM0000000000019.nub.edat");
        const bool opened = call(rr7::fs_imports(), "cellFsOpen", {kPath, 0, kFd, kArgument, 8}) == rr7::kOk;
        let_go.join();
        check(opened, "a track held for a moment");
        close_file(rr7::load32(kFd));
    }
#endif
    check(call(rr7::np_imports(), "sceNpDrmIsAvailable", {kKey, 0}) == rr7::kEinval, "no path is an error, not the end");
    put(kPath, "/dev_hdd0/game/BLJS10001/USRDIR/BGM0000000000019.nub.edat");
    check(call(rr7::fs_imports(), "cellFsOpen", {kPath, 0, kFd, kArgument, 16}) == rr7::kEinval && call(rr7::fs_imports(), "cellFsOpen", {kPath, 1, kFd, kArgument, 8}) == rr7::kEinval &&
              call(rr7::fs_imports(), "cellFsOpen", {kPath, 0, kFd, 0, 8}) == rr7::kEinval,
          "an argument that isn't an EDAT's is refused");
}

// The disc's files where the game's copy of them isn't as it was: in other letters, in parts, its drive away for a moment; and the archive
// once the game has installed it.
std::atomic<int> notes{0};
#ifdef _WIN32
// Bytes of a file locked, so that reading them fails (as a bad place on a disk, or a drive away for a moment).
HANDLE lock_bytes(const std::filesystem::path& path, DWORD from, DWORD bytes) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    check(file != INVALID_HANDLE_VALUE && LockFile(file, from, 0, bytes, 0), "lock a disc file's bytes");
    return file;
}
#endif
void disc_files() {
    const auto disc = info.hdd / "disc";
    info.usrdir = disc / "ps3_game" / "usrdir";
    std::filesystem::create_directories(info.usrdir);
    const auto write = [](const std::filesystem::path& file, std::string_view bytes) {
        std::filesystem::create_directories(file.parent_path());
        std::ofstream output(file, std::ios::binary);
        output << bytes;
        check(bool(output), "write a disc file");
    };
    const auto open = [](const std::string& path, uint32_t flags = 0) {
        std::memcpy(memory.data() + 0x1000, path.c_str(), path.size() + 1);
        Cpu cpu{};
        cpu.r[3] = 0x1000, cpu.r[4] = flags, cpu.r[5] = 0x2000;
        file_call("cellFsOpen")(cpu);
        return cpu.r[3];
    };
    const auto read = [](uint32_t fd, int64_t at, uint64_t bytes, uint64_t* error = nullptr) {
        Cpu seek{};
        seek.r[3] = fd, seek.r[4] = static_cast<uint64_t>(at);
        file_call("cellFsLseek")(seek);
        Cpu cpu{};
        cpu.r[3] = fd, cpu.r[4] = 0x10000, cpu.r[5] = bytes, cpu.r[6] = 0x4000;
        file_call("cellFsRead")(cpu);
        if (error) *error = cpu.r[3];
        return std::string(reinterpret_cast<const char*>(memory.data() + 0x10000), static_cast<size_t>(rr7::load64(0x4000)));
    };
    // A copy with its names in small letters.
    write(info.usrdir / "bgm.nub", "music");
    check(open("/dev_bdvd/PS3_GAME/USRDIR/BGM.nub") == rr7::kOk && read(rr7::load32(0x2000), 0, 9) == "music", "a file whose name is in small letters");
    close_file(rr7::load32(0x2000));
    check(open("/dev_bdvd/PS3_GAME/USRDIR/none.nub") == rr7::kEnoent, "one that isn't there in any");
    // In parts.
    std::string whole(50000, '\0');
    for (size_t i = 0; i < whole.size(); ++i) whole[i] = static_cast<char>(i * 31 + (i >> 8));
    write(info.usrdir / "RR7.DAT.66600", std::string_view(whole).substr(0, 20000));
    write(info.usrdir / "RR7.DAT.66601", std::string_view(whole).substr(20000, 100));
    write(info.usrdir / "RR7.DAT.66602", std::string_view(whole).substr(20100));
    check(open("/dev_bdvd/PS3_GAME/USRDIR/RR7.DAT") == rr7::kOk, "the archive in parts");
    uint32_t fd = rr7::load32(0x2000);
    check(read(fd, 0, 60000) == whole && read(fd, 19990, 20) == whole.substr(19990, 20) && read(fd, 19999, 30000) == whole.substr(19999, 30000) &&
              read(fd, 20050, 100) == whole.substr(20050, 100) && read(fd, 49999, 5) == whole.substr(49999) && read(fd, 50000, 5).empty(),
          "reads over the joins give the one file's bytes");
    {
        Cpu status{};
        status.r[3] = fd, status.r[4] = 0x5000;
        file_call("cellFsFstat")(status);
        check(status.r[3] == rr7::kOk && rr7::load64(0x5000 + 36) == whole.size(), "its size is the whole's");
        Cpu end{};
        end.r[3] = fd, end.r[4] = static_cast<uint64_t>(-3), end.r[5] = 2, end.r[6] = 0x4100;
        file_call("cellFsLseek")(end);
        check(end.r[3] == rr7::kOk && rr7::load64(0x4100) == whole.size() - 3, "and its end");
    }
    close_file(fd);
    // The drive away as a file is opened: waited for, the player told.
    const auto away = info.hdd / "away";
    std::filesystem::rename(disc, away);
    unsigned counted = 0;
    std::thread back([&] { std::this_thread::sleep_for(400ms); counted = rr7::fs_waits_for_disc; std::filesystem::rename(away, disc); });
    const bool opened = open("/dev_bdvd/PS3_GAME/USRDIR/BGM.nub") == rr7::kOk;
    back.join();
    check(opened && notes == 1 && read(rr7::load32(0x2000), 0, 9) == "music", "the drive away for a moment: the open waits for it");
    check(counted == 1 && rr7::fs_waits_for_disc == 0, "counted while it waits: no freeze for the watchdog");
#ifndef _WIN32
    // As one is read: the opening there was is dead with the drive (here only its folder is gone, and the file reads on).
    fd = rr7::load32(0x2000);
#else
    // A read that fails (here a part of the file is locked): made again with the file opened anew. Not for ever.
    fd = rr7::load32(0x2000);
    const auto lock = [&] { return lock_bytes(info.usrdir / "bgm.nub", 0, 64); };
    HANDLE locked = lock();
    std::thread unlock([&] { std::this_thread::sleep_for(300ms); CloseHandle(locked); });
    uint64_t error = 0;
    const bool got = read(fd, 1, 3, &error) == "usi" && error == rr7::kOk;
    unlock.join();
    check(got, "a read that failed for a moment");
    close_file(fd);
    check(open("/dev_bdvd/PS3_GAME/USRDIR/BGM.nub") == rr7::kOk, "open it again");
    fd = rr7::load32(0x2000);
    locked = lock();
    check(read(fd, 1, 3, &error).empty() && error != rr7::kOk, "one that goes on failing is an error");
    CloseHandle(locked);
    check(read(fd, 0, 9) == "music", "and reads again once it can");
    close_file(fd);
    // A read that fails past the 4 KB kept: the rest comes from there, or it is an error, never fewer bytes and all well.
    write(info.usrdir / "e3.pam", whole);
    check(open("/dev_bdvd/PS3_GAME/USRDIR/e3.pam") == rr7::kOk && read(rr7::load32(0x2000), 0, 3) == whole.substr(0, 3), "a film, its first 4 KB kept");
    fd = rr7::load32(0x2000);
    locked = lock_bytes(info.usrdir / "e3.pam", 4096, 64);
    std::thread unlock_rest([&] { std::this_thread::sleep_for(300ms); CloseHandle(locked); });
    const bool all = read(fd, 4090, 100, &error) == whole.substr(4090, 100) && error == rr7::kOk;
    unlock_rest.join();
    check(all, "a read over the end of what is kept, failed there for a moment");
    check(read(fd, 0, 3) == whole.substr(0, 3), "kept again");
    locked = lock_bytes(info.usrdir / "e3.pam", 4096, 64);
    (void)read(fd, 4090, 100, &error);
    check(error != rr7::kOk, "failed there for good: an error, not a file that ends there");
    CloseHandle(locked);
    check(read(fd, 4090, 100) == whole.substr(4090, 100), "and it is read once it can be");
    // Opened again, a file of that name that isn't the same one isn't read from: another drive with another copy.
    const int notes_before = notes;
    const auto time = std::filesystem::last_write_time(info.usrdir / "e3.pam");
    locked = lock_bytes(info.usrdir / "e3.pam", 16384, 8192);  // (none of it kept)
    { std::ofstream longer(info.usrdir / "e3.pam", std::ios::binary | std::ios::app); longer << "another"; }
    const auto from = std::chrono::steady_clock::now();
    std::thread same_again([&] {
        std::this_thread::sleep_for(300ms);
        CloseHandle(locked);
        std::this_thread::sleep_for(900ms);
        std::filesystem::resize_file(info.usrdir / "e3.pam", whole.size());
        std::filesystem::last_write_time(info.usrdir / "e3.pam", time);
    });
    const bool right = read(fd, 20000, 10) == whole.substr(20000, 10);
    const auto waited = std::chrono::steady_clock::now() - from;
    same_again.join();
    check(right && waited >= 1100ms && notes == notes_before + 1, "another file of the name is waited out, and the player told");
#endif
    close_file(fd);
    // The game's own install of the archive: on the disk itself once it is closed, and then read ahead as the disc's is.
    const uint64_t synced = rr7::fs_files_synced;
    std::filesystem::create_directories(info.hdd / "game");
    check(open("/dev_hdd0/game/RR7.DAT", 1 | 0100) == rr7::kOk, "the game's install");
    fd = rr7::load32(0x2000);
    const std::string large(900'000, 'x');
    for (size_t at = 0; at < large.size(); at += 100'000) {
        std::memcpy(memory.data() + 0x10000, large.data(), 100'000);
        Cpu cpu{};
        cpu.r[3] = fd, cpu.r[4] = 0x10000, cpu.r[5] = 100'000;
        file_call("cellFsWrite")(cpu);
        check(cpu.r[3] == rr7::kOk, "written");
    }
    close_file(fd);
    check(rr7::fs_files_synced == synced + 1, "a file written is on the disk itself at its close");
    for (const int answer : {ENOTSUP, EIO}) {
        check(open("/dev_hdd0/game/other", 1 | 0100) == rr7::kOk, "another file written");
        Cpu cpu{};
        cpu.r[3] = rr7::load32(0x2000), cpu.r[4] = 0x10000, cpu.r[5] = 10;
        file_call("cellFsWrite")(cpu);
        if (answer == EIO) qilin::host::cache_file::set_sync([](std::FILE*) { return EIO; });
        else qilin::host::cache_file::set_sync([](std::FILE*) { return ENOTSUP; });
        Cpu closing{};
        closing.r[3] = rr7::load32(0x2000);
        file_call("cellFsClose")(closing);
        qilin::host::cache_file::set_sync(nullptr);
        check((closing.r[3] == rr7::kOk) == (answer == ENOTSUP), "a file system without a sync is no failure, and a failed one is");
    }
    check(open("/dev_hdd0/game/RR7.DAT") == rr7::kOk, "read after");
    fd = rr7::load32(0x2000);
    read(fd, 0, 600'000);
    close_file(fd);
    check(rr7::fs_files_synced == synced + 3, "one only read isn't synced");
    check(rr7::fs_read_ahead_files == 1, "the installed archive is read ahead of the game");
}

// A disc file with a place that can't be read: waited for once, then an error at once, and after ten seconds of it the run stops, saying
// so, also where the game reads other places of the file between. (Windows, where a place can be made so.)
extern const char* expected_fatal;
void disc_unreadable() {
#ifdef _WIN32
    info.usrdir = info.hdd / "PS3_GAME" / "USRDIR";
    std::filesystem::create_directories(info.usrdir);
    { std::ofstream output(info.usrdir / "RR7.DAT", std::ios::binary); output << std::string(20000, 'x'); }
    const auto call = [](const char* name, uint64_t a, uint64_t b, uint64_t d, uint64_t e) {
        Cpu cpu{};
        cpu.r[3] = a, cpu.r[4] = b, cpu.r[5] = d, cpu.r[6] = e;
        file_call(name)(cpu);
        return cpu.r[3];
    };
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x1000), "/dev_bdvd/PS3_GAME/USRDIR/RR7.DAT");
    const auto read = [&](uint64_t at) {  // as the game does: opened anew each time
        check(call("cellFsOpen", 0x1000, 0, 0x2000, 0) == rr7::kOk, "open the disc file");
        const uint32_t fd = rr7::load32(0x2000);
        call("cellFsLseek", fd, at, 0, 0x4100);
        const uint64_t result = call("cellFsRead", fd, 0x3000, 16, 0x4000);
        close_file(fd);
        return result == rr7::kOk;
    };
    const auto took = [&](uint64_t at, bool good) {
        const auto from = std::chrono::steady_clock::now();
        check(read(at) == good, "the read's answer");
        return std::chrono::steady_clock::now() - from;
    };
    HANDLE locked = lock_bytes(info.usrdir / "RR7.DAT", 0, 64);
    check(took(0, false) >= 1400ms, "waited for once");
    check(took(0, false) < 500ms, "and then not again");
    CloseHandle(locked);
    check(took(0, true) < 500ms, "it is read once it can be");
    locked = lock_bytes(info.usrdir / "RR7.DAT", 0, 64);
    check(took(0, false) >= 1400ms, "then waited for anew");
    expected_fatal = "%s can't be read (";
    for (const auto end = std::chrono::steady_clock::now() + 14s; std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(200ms))
        check(took(0, false) < 500ms && took(8192, true) < 500ms, "the bad place at once, the others as ever");
    check(false, "ten seconds of reads that fail stop the run");
#endif
}

// The game asking for a disc file it won't take, again and again (GitHub issue 2): reads of it end the count, a look
// a picture is left alone however long it goes on, and nothing but opens of it as fast as they go stops the run, even
// with another file read all the while. The stop is `fatal`, below, which ends this case.
const char* expected_fatal = nullptr;
void disc_retries() {
    info.usrdir = info.hdd / "PS3_GAME" / "USRDIR";
    std::filesystem::create_directories(info.usrdir);
    { std::ofstream output(info.usrdir / "RR7.DAT", std::ios::binary); output << "short"; }
    { std::ofstream output(info.usrdir / "BGM.nub", std::ios::binary); output << "music"; }
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x1000), "/dev_bdvd/PS3_GAME/USRDIR/RR7.DAT");
    std::strcpy(reinterpret_cast<char*>(memory.data() + 0x1100), "/dev_bdvd/PS3_GAME/USRDIR/BGM.nub");
    const auto open_read = [](uint32_t path, bool reading) {
        for (const auto& entry : rr7::fs_imports())
            if (std::strcmp(entry.name, "cellFsOpen") == 0) {
                Cpu cpu{};
                cpu.r[3] = path, cpu.r[5] = 0x2000;
                entry.handler(cpu);
                check(cpu.r[3] == rr7::kOk, "open the disc file");
            }
        const uint32_t fd = rr7::load32(0x2000);
        if (reading)
            for (const auto& entry : rr7::fs_imports())
                if (std::strcmp(entry.name, "cellFsRead") == 0) {
                    Cpu cpu{};
                    cpu.r[3] = fd, cpu.r[4] = 0x3000, cpu.r[5] = 4, cpu.r[6] = 0x4000;
                    entry.handler(cpu);
                    check(cpu.r[3] == rr7::kOk && rr7::load64(0x4000) == 4, "read the disc file");
                }
        close_file(fd);
    };
    // (`other`: another disc file opened and read every eighth pass, as the game's film and music threads read theirs.)
    const auto run = [&](bool reading, bool other, std::chrono::milliseconds pause, std::chrono::seconds time) {
        unsigned pass = 0;
        for (const auto end = std::chrono::steady_clock::now() + time; std::chrono::steady_clock::now() < end;) {
            open_read(0x1000, reading);
            if (other && ++pass % 8 == 0) open_read(0x1100, true);
            if (pause.count()) std::this_thread::sleep_for(pause);
        }
    };
    run(true, false, 0ms, 11s);
    run(false, false, 5ms, 11s);
    expected_fatal = "the game won't take ";
    run(false, true, 0ms, 25s);
    check(false, "opening a file for ever and never reading it stops the run, whatever other files are read meanwhile");
}
uint64_t request_thread(bool joinable, uint64_t stack_size) {
    rr7::store32(0x5000, 0x1234);
    rr7::store32(0x5004, 0);
    Cpu cpu;
    cpu.r[3] = 0x5100; cpu.r[4] = 0x5000; cpu.r[6] = 1000; cpu.r[7] = stack_size; cpu.r[8] = joinable ? 1 : 0;
    std::strcpy(reinterpret_cast<char*>(memory.data()) + 0x5500, "GameThread, a name of more than 27 letters");
    cpu.r[1] = 0x6000, cpu.r[9] = 0x5500;
    for (const auto& entry : rr7::thread_imports())
        if (std::strcmp(entry.name, "sys_ppu_thread_create") == 0) entry.handler(cpu);
    return cpu.r[3];
}
uint32_t create_thread(bool joinable, uint64_t stack_size = 0x10000) {
    reset_gate();
    check(request_thread(joinable, stack_size) == rr7::kOk, "thread creation failed");
    wait_entered();
    return static_cast<uint32_t>(rr7::load64(0x5100));
}
void wait_removed(uint32_t id) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    for (;;) {
        Cpu cpu;
        cpu.r[3] = id; cpu.r[4] = 0x5200;
        thread_call(48)(cpu);
        if (cpu.r[3] == rr7::kEsrch) return;
        check(std::chrono::steady_clock::now() < deadline, "detached thread was not retired");
        std::this_thread::yield();
    }
}
// Uses `frames` times 64 KiB of the stack, as lifted calls nesting deeply do (each frame's address passed down, so none
// is folded into another).
size_t use_stack(size_t frames, volatile uint8_t* above) {
    volatile uint8_t block[64 * 1024];
    block[0] = static_cast<uint8_t>(frames);
    block[sizeof block - 1] = static_cast<uint8_t>(above ? above[0] : 0);
    const size_t below = frames ? use_stack(frames - 1, block) : 0;
    return below + sizeof block;
}
// A guest thread's host stack is kGuestStackBytes on every system (guest_thread.hpp), not the system's default (512 KB
// for a secondary thread on macOS, 1 MB with MSVC), and 6 MB of it can be used.
void stack() {
    rr7::store64(0x5100, 0x12345);
    check(request_thread(true, uint64_t{1} << 32) == rr7::kEnomem &&
          request_thread(true, UINT64_MAX) == rr7::kEnomem && rr7::load64(0x5100) == 0x12345,
          "oversized stack requests are refused without changing the output ID");
    measure_stack = true;
    const uint32_t id = create_thread(true);
    release();
    Cpu cpu;
    cpu.r[3] = id; cpu.r[4] = 0x5300;
    thread_call(44)(cpu);
    check(cpu.r[3] == rr7::kOk, "join the measuring thread");
    std::fprintf(stderr, "a guest thread's host stack: %zu bytes, %zu of them used\n", guest_stack.load(), stack_used.load());
    check(guest_stack >= rr7::kGuestStackBytes, "a guest thread's host stack is smaller than kGuestStackBytes");
    check(stack_used >= (size_t{6} << 20), "6 MB of a guest thread's host stack were not used");
    measure_stack = false;
    check(worker_called == "GameThread, a name of more ", "a guest thread has the name the game gives it");
    const uint32_t last = create_thread(true, 0xE0000000u - 0xD0220000u);
    check(request_thread(true, 0x20000) == rr7::kEnomem, "a stack cannot start above the stack area");
    release();
    cpu.r[3] = last; cpu.r[4] = 0x5300;
    thread_call(44)(cpu);
    check(cpu.r[3] == rr7::kOk, "join the thread that used the end of the stack area");
    const uint32_t reused = create_thread(true, 0x20000);
    release();
    cpu.r[3] = reused; cpu.r[4] = 0x5300;
    thread_call(44)(cpu);
    check(cpu.r[3] == rr7::kOk, "a smaller thread can use the free space in a larger stack slot");
    const uint32_t larger = create_thread(true, 0xE0000000u - 0xD0220000u);
    release();
    cpu.r[3] = larger; cpu.r[4] = 0x5300;
    thread_call(44)(cpu);
    check(cpu.r[3] == rr7::kOk, "the reused slot keeps its full capacity on return");
}

void tty() {
    const auto write = [](uint32_t channel, std::string_view input) {
        std::memcpy(memory.data() + 0x100, input.data(), input.size());
        Cpu c;
        c.r[3] = channel, c.r[4] = 0x100, c.r[5] = input.size(), c.r[6] = 0x200;
        for (const auto& call : rr7::tty_system_calls())
            if (call.number == 403) call.handler(c);
        check(c.r[3] == rr7::kOk && rr7::load32(0x200) == input.size(), "TTY accepts all bytes");
    };
    write(0, "partial");
    write(1, "error\n");
    write(16, "invalid channel\n");
    write(0, std::string_view("\0 end\n", 6));
    check(tty_messages == std::vector<std::string>{"error", "partial\\0 end"}, "TTY reports whole lines from each channel and keeps text after NUL");
    tty_messages.clear();
    const std::string full(4096, 'x');
    write(2, full);
    check(tty_messages == std::vector<std::string>{full}, "full chunks reach the log immediately");
    write(2, "\n");
    check(tty_messages == std::vector<std::string>{full}, "a newline at the chunk boundary does not produce a second empty log line");
    write(2, "\n");
    check(tty_messages == std::vector<std::string>{full, ""}, "an intentional empty line is still logged");

    const auto syscall = [](unsigned number, uint32_t buffer, uint32_t length, uint32_t count) {
        Cpu c;
        c.r[3] = 0, c.r[4] = buffer, c.r[5] = length, c.r[6] = count;
        for (const auto& call : rr7::tty_system_calls())
            if (call.number == number) call.handler(c);
        return c.r[3];
    };
    rr7::store32(0x200, 0xfeed);
    check(syscall(403, 0, 1, 0x200) == rr7::kEfault && rr7::load32(0x200) == 0xfeed,
          "TTY rejects a null nonempty input before recording bytes written");
    check(syscall(403, 0, 0, 0) == rr7::kEfault && syscall(402, 0x100, 1, 0) == rr7::kEfault,
          "TTY requires a result count pointer even for empty transfers");
    check(syscall(403, 0xfffffff0, 32, 0x200) == rr7::kEfault &&
          syscall(403, 0, 0, 0xffffffff) == rr7::kEfault && syscall(402, 0x100, 1, 0xffffffff) == rr7::kEfault,
          "TTY rejects guest ranges that wrap around the address space");
    check(syscall(402, 0x100, 1, 0x200) == rr7::kOk && rr7::load32(0x200) == 0 &&
          syscall(403, 0, 0, 0x200) == rr7::kOk && rr7::load32(0x200) == 0, "empty TTY transfers report zero bytes");
}
void threads() {
    Cpu callback;
    rr7::become_guest_thread(callback, 0x10000, 1000);
    check(active_cpu == &callback && thread_id != 0, "a callback registers its CPU and thread");
    rr7::leave_guest_thread();
    check(active_cpu == nullptr && thread_id == 0, "a callback clears its CPU and thread when it leaves");
    uint32_t id = create_thread(true);
    Cpu cpu;
    cpu.r[3] = id;
    thread_call(45)(cpu);
    check(cpu.r[3] == rr7::kOk, "detach running thread");
    release();
    wait_removed(id);  // previously the worker detached twice and terminated
    id = create_thread(false);
    release();
    wait_removed(id);
    id = create_thread(true);
    release();
    cpu.r[3] = id; cpu.r[4] = 0x5300;
    thread_call(44)(cpu);
    check(cpu.r[3] == rr7::kOk && rr7::load64(0x5300) == 42, "join preserves exit value");
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
const GameInfo& game() { return info; }
uint32_t load32(uint32_t address) { uint32_t value; std::memcpy(&value, memory.data() + address, 4); return std::byteswap(value); }
uint64_t load64(uint32_t address) { uint64_t value; std::memcpy(&value, memory.data() + address, 8); return std::byteswap(value); }
void store32(uint32_t address, uint32_t value) { value = std::byteswap(value); std::memcpy(memory.data() + address, &value, 4); }
void store64(uint32_t address, uint64_t value) { value = std::byteswap(value); std::memcpy(memory.data() + address, &value, 8); }
void renderer_guest_access(uint32_t, uint64_t) {}
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) {
    if (address == watched_output) prepared_bytes = bytes;
    if (block_read && (!block_only || address == block_only)) park();
}
RendererGuestWrite::~RendererGuestWrite() = default;
uint32_t current_thread() { return thread_id; }
void add_player_note(const std::string&) { ++notes; }
void set_current_thread(uint32_t id, const char* name) { thread_id = id, thread_called = name ? name : ""; }
void profile_guest_thread(uint32_t) {}
void profile_guest_thread_ends() {}
void set_current_cpu(const Cpu* cpu) { active_cpu = cpu; }
const qilin::rt::CpuHooks& guest_hooks() { static const qilin::rt::CpuHooks hooks{}; return hooks; }
TlsImage tls_image() { return {}; }
uint32_t allocate(uint32_t size, uint32_t alignment) {
    static uint32_t next = 0x8000;
    const uint32_t at = (next + alignment - 1) & ~(alignment - 1);
    next = at + size;
    check(next < memory.size(), "test guest allocations exhausted");
    return at;
}
uint64_t program_room(uint32_t address) { return address >= 0x5500 && address < 0x5600 ? 0x5600 - address : 0; }
uint64_t heap_room(uint32_t) { return UINT64_MAX; }
void commit(uint32_t, uint32_t) {}  // the synthetic worker never uses its stack
void call_guest(Cpu& cpu, uint32_t) {
    if (measure_stack) {
        worker_called = thread_called;
        guest_stack = current_stack_bytes();
        stack_used = use_stack(96, nullptr);
    }
    park();
    cpu.r[3] = 42;
}
}  // namespace rr7

namespace qilin::rt {
void log(const char* format, ...) {
    if (std::string_view(format) != "[the game] %s") return;
    std::va_list args;
    va_start(args, format);
    tty_messages.emplace_back(va_arg(args, const char*));
    va_end(args);
}
[[noreturn]] void fatal(const char* format, ...) {
    if (expected_fatal && std::string_view(format).starts_with(expected_fatal)) {
        std::puts("runtime I/O regression passed");
        std::exit(0);
    }
    std::fprintf(stderr, "unexpected fatal: %s\n", format);
    std::abort();
}
}  // namespace qilin::rt

// The archive read ahead of the game (read_ahead.hpp): the game's queue of packs found and followed, each read's bytes its
// own, and nothing asked for past what the queue says.
void read_ahead() {
    using rr7::FileRange;
    constexpr uint32_t kSector = 2048, kQueue = 0x20010, kProgram = 0x20000, kProgramSize = 0x10000, kTo = 0x40000;
    const auto put = [](uint32_t at, uint32_t value) { rr7::store32(at, value); };
    const auto request = [&](uint32_t at, uint32_t to, uint32_t sector, uint32_t sectors) {
        std::memset(memory.data() + at, 0, 52);
        put(at, 2), put(at + 8, to), put(at + 28, sector), put(at + 32, sectors);
    };
    const auto entry = [&](uint32_t i) { return kQueue + 52 + i * 52; };
    // Three packs asked for, the queue wrapped round its end: the first under way.
    request(kQueue, kTo, 100, 300);
    request(entry(511), kTo, 100, 300), request(entry(0), kTo + 0x1000, 1000, 10), request(entry(1), kTo + 0x2000, 7, 1);
    put(kQueue + 26676, 511), put(kQueue + 26680, 2);
    constexpr int64_t kSize = int64_t{1100} * kSector;
    const auto same = [](const std::vector<FileRange>& got, std::initializer_list<FileRange> wanted) {
        return std::equal(got.begin(), got.end(), wanted.begin(), wanted.end(), [](const FileRange& a, const FileRange& b) { return a.at == b.at && a.end == b.end; });
    };
    rr7::ArchiveQueue queue;
    queue.look_in({{0x1000, 64}, {kProgram, kProgramSize}});
    std::vector<FileRange> out;
    check(!queue.upcoming(memory.data(), kTo + 4, 100 * kSector, kSize, out) && !queue.found() && out.empty(), "a read the queue doesn't describe finds none");
    check(!queue.upcoming(memory.data(), kTo, 101 * kSector, kSize, out) && !queue.found() && out.empty(), "nor does another place in the archive");
    check(queue.upcoming(memory.data(), kTo, 100 * kSector, kSize, out) && queue.found(), "the queue is found by the read it describes");
    check(same(out, {{100 * kSector, 400 * kSector}, {1000 * kSector, 1010 * kSector}, {7 * kSector, 8 * kSector}}), "the pack under way, then those waiting");
    out.clear();
    check(queue.upcoming(memory.data(), 0, 400 * kSector, kSize, out) && same(out, {{1000 * kSector, 1010 * kSector}, {7 * kSector, 8 * kSector}}),
          "at the pack's end, those waiting only");
    out.clear();
    check(!queue.upcoming(memory.data(), 0, 401 * kSector, kSize, out) && out.empty(), "a read outside the pack under way isn't the queue's");
    check(queue.upcoming(memory.data(), kTo, 100 * kSector, int64_t{1005} * kSector, out) && same(out, {{100 * kSector, 400 * kSector}, {7 * kSector, 8 * kSector}}),
          "a pack past the file's end is left out");

    // The packs by name, and a course's packs after its textures: a made-up table (36 bytes a pack) and its names.
    {
        std::vector<uint8_t> program(0x1000);
        const std::pair<const char*, uint32_t> packs[] = {{"First", 3},     {"MainMenu4_Free", 5}, {"select_CAR_a_0_Free", 2}, {"Empty", 0},     {"A1N", 7},
                                                          {"A1N_Tex_Free", 20}, {"A1N_Tex_1_Free", 4}, {"A1N_Mdl_Free", 9},    {"A1R", 1},      {"A1R_Tex_Free", 6},
                                                          {"A1R_Mdl_Free", 2},  {"Result", 8}};
        uint32_t name_at = 0x800, record = 0x104, sector = 0;
        const auto big = [&](uint32_t at, uint32_t value) {
            for (unsigned i = 0; i < 4; ++i) program[at + i] = static_cast<uint8_t>(value >> (24 - 8 * i));
        };
        for (const auto& [name, sectors] : packs) {
            std::memcpy(program.data() + name_at, name, std::strlen(name) + 1);
            big(record, 0x10000000 + name_at), big(record + 4, sector), big(record + 8, sectors << 16);
            sector += sectors, record += 36, name_at += static_cast<uint32_t>(std::strlen(name)) + 1;
        }
        const rr7::PackOrder::Memory memories[] = {{0x10000000, program}};
        rr7::PackOrder order;
        check(!order.read(memories, int64_t{sector + 1} * kSector), "a table of another archive's size isn't this one's");
        check(order.read(memories, int64_t{sector} * kSector), "the table of packs is found");
        const auto packs_from = [&](int64_t place) {
            std::vector<FileRange> with;
            order.with(place, with);
            return with;
        };
        check(order.front().at == 0 && order.front().end == 8 * kSector && same(order.always(), {{8 * kSector, 10 * kSector}, {59 * kSector, 67 * kSector}}),
              "the start's packs, and what every race loads");
        check(same(packs_from(17 * kSector), {{37 * kSector, 41 * kSector}, {41 * kSector, 50 * kSector}, {10 * kSector, 17 * kSector}}), "a course's other packs, its own last");
        check(same(packs_from(50 * kSector - 1), {{10 * kSector, 17 * kSector}}), "after its model, its own only");
        check(same(packs_from(51 * kSector), {{57 * kSector, 59 * kSector}, {50 * kSector, 51 * kSector}}), "a course without second textures");
        check(packs_from(0).empty() && packs_from(10 * kSector).empty() && packs_from(60 * kSector).empty(), "nothing follows any other pack");
    }

    // The threads: every block of what is wanted once, none twice, nothing past the window or after the file is given up.
    const auto folder = info.hdd / "PS3_GAME" / "USRDIR";
    std::filesystem::create_directories(folder);
    std::vector<uint8_t> bytes(static_cast<size_t>(kSize));
    uint32_t seed = 1;
    for (uint8_t& b : bytes) seed = seed * 1664525u + 1013904223u, b = static_cast<uint8_t>(seed >> 24);
    {
        std::ofstream output(folder / "RR7.DAT", std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        check(output.good(), "write the made-up archive");
    }
    {
        rr7::ReadAhead ahead;
#ifdef _WIN32
        std::FILE* const file = _wfopen((folder / "RR7.DAT").c_str(), L"rb");
#else
        std::FILE* const file = std::fopen((folder / "RR7.DAT").c_str(), "rb");
#endif
        check(file != nullptr, "open the made-up archive");
        const auto again = rr7::ReadAhead::File::again(file);
        check(again != nullptr, "open it again");
        std::fclose(file);  // (what is read ahead has an opening of its own)
        const FileRange most[] = {{1000, 1'500'000}, {1'600'000, 1'700'000}};
        ahead.want(again, most, 1'549'000);
        ahead.settle();
        check(ahead.bytes() == 1'549'000, "as much as the window lets");
        ahead.want(again, most, 1'549'000);
        ahead.settle();
        check(ahead.bytes() == 1'549'000, "what was read isn't read again");
        const FileRange past[] = {{kSize - 1000, kSize + 1000}, {0, 1000}};
        ahead.want(again, past, 1 << 20);
        ahead.settle();
        const uint64_t before = ahead.bytes();
        check(before == 1'549'000 || before == 1'550'000, "a block past the end is a failed one, and counts for nothing");
    }

    // The game's own reads, with it on: the bytes of the file, whole and in pieces, and short at its end.
    info.usrdir = folder;
    rr7::prepare_read_ahead({}, {{kProgram, kProgramSize}}, nullptr, true);
    const char path[] = "/app_home/RR7.DAT";
    std::memcpy(memory.data() + 0x1000, path, sizeof path);
    Cpu open;
    open.r[3] = 0x1000, open.r[5] = 0x2000;
    file_call("cellFsOpen")(open);
    check(open.r[3] == rr7::kOk, "open the archive");
    const uint32_t fd = rr7::load32(0x2000);
    const auto read = [&](int64_t at, uint32_t size) {
        Cpu seek;
        seek.r[3] = fd, seek.r[4] = static_cast<uint64_t>(at);
        file_call("cellFsLseek")(seek);
        Cpu c;
        c.r[3] = fd, c.r[4] = kTo, c.r[5] = size, c.r[6] = 0x2010;
        file_call("cellFsRead")(c);
        check(seek.r[3] == rr7::kOk && c.r[3] == rr7::kOk, "read the archive");
        const uint64_t got = uint64_t{rr7::load32(0x2010)} << 32 | rr7::load32(0x2014);
        check(got == std::min<uint64_t>(size, static_cast<uint64_t>(kSize - at)), "as many bytes as there are");
        check(std::memcmp(memory.data() + kTo, bytes.data() + at, static_cast<size_t>(got)) == 0, "the file's own bytes");
    };
    read(100 * kSector, 300 * kSector);
    read(1000 * kSector, 10 * kSector);
    for (int64_t at = 0; at < kSize; at += 200'000) read(at, 200'000);
    read(kSize - 100, 65536);
    close_file(fd);
}
int main(int argc, char** argv) {
    check(argc == 2, "select open, read-close, files, content, disc, disc-unreadable, disc-retries, read-ahead, threads, stack or tty");
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    info.hdd = std::filesystem::temp_directory_path() / ("qilin-rr7-io-" + std::to_string(stamp));
    std::filesystem::create_directories(info.hdd);
    { std::ofstream output(info.hdd / "probe.bin", std::ios::binary); output << "hello"; }
    const std::string mode = argv[1];
    if (mode == "open") full_table();
    else if (mode == "read-close") read_close();
    else if (mode == "read-other") read_other();
    else if (mode == "files") file_semantics();
    else if (mode == "content") content();
    else if (mode == "disc") disc_files();
    else if (mode == "disc-unreadable") disc_unreadable();
    else if (mode == "disc-retries") disc_retries();
    else if (mode == "read-ahead") read_ahead();
    else if (mode == "threads") threads();
    else if (mode == "stack") stack();
    else if (mode == "tty") tty();
    else check(false, "unknown test case");
    // (A block being read ahead keeps the archive open for as long as that takes.)
    std::error_code busy;
    for (int tries = 0; tries < 500 && (std::filesystem::remove_all(info.hdd, busy), busy); ++tries) std::this_thread::sleep_for(10ms);
    check(!busy, "the test's folder goes: nothing holds a file of it");
    std::puts("runtime I/O regression passed");
}
