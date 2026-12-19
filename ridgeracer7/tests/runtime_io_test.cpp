// Real file and thread syscalls, with guest memory and the renderer stood in.
// No game files, window, sound device or GPU are needed.
#include <atomic>
#include <chrono>
#include <condition_variable>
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
#include "renderer.hpp"
#include "qilin/rt/report.hpp"

namespace {
using namespace std::chrono_literals;
using rr7::Cpu;
std::vector<uint8_t> memory(1u << 20);
rr7::GameInfo info;
thread_local uint32_t thread_id = rr7::kFirstThreadId;
std::mutex gate_mutex;
std::condition_variable gate_changed;
bool entered = false, released = false;
std::atomic<bool> block_read{false};
std::atomic<bool> measure_stack{false};  // the "stack" case: the guest thread measures and uses its host stack
std::atomic<size_t> guest_stack{0}, stack_used{0};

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
void file_semantics() {
    const auto call = [](const char* name, std::initializer_list<uint64_t> args) {
        Cpu cpu{};
        std::copy(args.begin(), args.end(), cpu.r + 3);
        file_call(name)(cpu);
        return cpu.r[3];
    };
    constexpr uint32_t kResult = 0x4000, kBuffer = 0x3000;
    uint32_t fd = 0;
    check(open_file("created.bin", 0100, fd) == rr7::kOk, "create a file with a read-only descriptor");
    check(call("cellFsFstat", {fd, kResult}) == rr7::kOk && rr7::load64(kResult + 36) == 0,
          "the new file is empty");
    check((rr7::load32(kResult) & 0777) == 0666, "file permissions follow the mount, independent of the descriptor's access");
    check(call("cellFsWrite", {fd, kBuffer, 1, kResult}) == 0x8001002Au, "read-only descriptor rejects a write");
    close_file(fd);
    check(open_file("probe.bin", 1 | 0100 | 0200, fd) == 0x80010014u, "exclusive creation preserves the existing file");
    check(open_file("probe.bin", 1 | 02000, fd) == rr7::kOk, "open a write-only append descriptor");
    check(call("cellFsRead", {fd, kBuffer, 1, kResult}) == 0x8001002Au, "write-only descriptor rejects a read");
    check(call("cellFsLseek", {fd, 0, 0, kResult}) == rr7::kOk, "seek before appending");
    std::memcpy(memory.data() + kBuffer, "++", 2);
    check(call("cellFsWrite", {fd, kBuffer, 2, kResult}) == rr7::kOk && rr7::load64(kResult) == 2, "append writes at the end");
    check(call("cellFsFstat", {fd, kResult}) == rr7::kOk && rr7::load64(kResult + 36) == 7, "descriptor gives the updated size");
    check(call("cellFsFstat", {fd, 0}) == rr7::kEfault, "fstat checks its output pointer");
    check(call("cellFsFstat", {fd, 0xFFFFFFF0u}) == rr7::kEfault && call("cellFsLseek", {fd, 0, 0, 0xFFFFFFFCu}) == rr7::kEfault,
          "fstat and lseek refuse an output running off the end of memory");
    close_file(fd);
    std::ifstream input(info.hdd / "probe.bin", std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    input.close();
    check(bytes == "hello++", "access and append leave the original bytes intact");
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
    check(call("cellFsOpen", {0x1000, 0, 0, 0, 0}) == rr7::kEfault, "open checks its output pointer");
    check(call("cellFsOpen", {0x1000, 0, 0xFFFFFFFEu, 0, 0}) == rr7::kEfault, "open refuses a descriptor output running off the end of memory");
#ifdef _WIN32  // (Windows alone: a host sharing failure, and a name too long for cellFs)
    const auto load_path = [](const char* path) { std::strcpy(reinterpret_cast<char*>(memory.data() + 0x1000), path); };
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
    check(call("cellFsReaddir", {fd, kBuffer, kResult}) == 0x80010034u, "unrepresentable names return a normal error");
    check(call("cellFsReaddir", {fd, kBuffer, kResult}) == rr7::kOk && rr7::load64(kResult) == 0, "directory reads can continue");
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
}
uint32_t create_thread(bool joinable) {
    reset_gate();
    rr7::store32(0x5000, 0x1234);
    rr7::store32(0x5004, 0);
    Cpu cpu;
    cpu.r[3] = 0x5100; cpu.r[4] = 0x5000; cpu.r[6] = 1000; cpu.r[7] = 0x10000; cpu.r[8] = joinable ? 1 : 0;
    for (const auto& entry : rr7::thread_imports())
        if (std::strcmp(entry.name, "sys_ppu_thread_create") == 0) entry.handler(cpu);
    check(cpu.r[3] == rr7::kOk, "thread creation failed");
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
}
void threads() {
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
RendererGuestWrite::RendererGuestWrite(uint32_t, uint64_t) { if (block_read) park(); }
RendererGuestWrite::~RendererGuestWrite() = default;
uint32_t current_thread() { return thread_id; }
void set_current_thread(uint32_t id) { thread_id = id; }
void set_current_cpu(const Cpu*) {}
const qilin::rt::CpuHooks& guest_hooks() { static const qilin::rt::CpuHooks hooks{}; return hooks; }
TlsImage tls_image() { return {}; }
uint32_t allocate(uint32_t size, uint32_t alignment) {
    static uint32_t next = 0x8000;
    const uint32_t at = (next + alignment - 1) & ~(alignment - 1);
    next = at + size;
    check(next < memory.size(), "test guest allocations exhausted");
    return at;
}
void commit(uint32_t, uint32_t) {}  // the synthetic worker never uses its stack
void call_guest(Cpu& cpu, uint32_t) {
    if (measure_stack) {
        guest_stack = current_stack_bytes();
        stack_used = use_stack(96, nullptr);
    }
    park();
    cpu.r[3] = 42;
}
}  // namespace rr7

namespace qilin::rt {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char* format, ...) { std::fprintf(stderr, "unexpected fatal: %s\n", format); std::abort(); }
}  // namespace qilin::rt

int main(int argc, char** argv) {
    check(argc == 2, "select open, read-close, files, content, threads or stack");
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    info.hdd = std::filesystem::temp_directory_path() / ("qilin-rr7-io-" + std::to_string(stamp));
    std::filesystem::create_directories(info.hdd);
    { std::ofstream output(info.hdd / "probe.bin", std::ios::binary); output << "hello"; }
    const std::string mode = argv[1];
    if (mode == "open") full_table();
    else if (mode == "read-close") read_close();
    else if (mode == "files") file_semantics();
    else if (mode == "content") content();
    else if (mode == "threads") threads();
    else if (mode == "stack") stack();
    else check(false, "unknown test case");
    std::filesystem::remove_all(info.hdd);
    std::puts("runtime I/O regression passed");
}
