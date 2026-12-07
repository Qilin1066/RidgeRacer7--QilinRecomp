// Exercise the actual picture-output handler with a protected guest buffer.
// Synthetic pictures stand in for decoded MPEG frames; no game or GPU is needed.
#include <cstdio>
#include <cstdlib>
#include <limits>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "../src/film.cpp"

namespace {
uint8_t* memory = nullptr;
size_t page = 0, memory_size = 0;
uint32_t destination = 0;
uint64_t capacity = UINT64_MAX, expected_bytes = 0;
unsigned prepared = 0;

void check(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}
void protect_output(bool writable) {
    const size_t from = destination / page * page;
    const size_t end = (destination + expected_bytes + page - 1) / page * page;
#if defined(_WIN32)
    DWORD old = 0;
    check(VirtualProtect(memory + from, end - from, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0, "protect guest output");
#else
    check(mprotect(memory + from, end - from, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0, "protect guest output");
#endif
}

void picture(uint32_t format, uint64_t room = UINT64_MAX) {
    using namespace rr7;
    capacity = room;
    prepared = 0;
    expected_bytes = format == 3 ? 6144 : 16384;
    if (room < expected_bytes) expected_bytes = format == 3 ? std::min<uint64_t>(room, 4096) : room / 256 * 256;
    std::memset(memory, 0xcc, memory_size);
    store32(0x1000, format); store32(0x1004, 1); memory[0x1008] = 0xff;
    auto d = std::make_shared<Decoder>();
    d->pictures.push_back(Picture{64, 64, std::vector<uint8_t>(4096, 16), std::vector<uint8_t>(1024, 128), std::vector<uint8_t>(1024, 128)});
    g_decoders[1] = d;
    protect_output(false);
    Cpu c; c.r[3] = 1; c.r[4] = 0x1000; c.r[5] = destination;
    cellVdecGetPicture(c);
    check(c.r[3] == kOk && d->pictures.empty(), "picture consumed successfully");
    check(prepared == 1, "native writer must prepare the destination before touching it");
    check(memory[destination - 1] == 0xcc && memory[destination + expected_bytes] == 0xcc, "output stays within its bounds");
    for (uint64_t i = 0; i < expected_bytes; ++i) {
        const uint8_t expected = format == 3 ? (i < 4096 ? 16 : 128) : (i % 4 == 0 ? 255 : 0);
        check(memory[destination + i] == expected, "picture bytes unchanged");
    }
    g_decoders.clear();
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory; }
uint32_t load32(uint32_t at) { return static_cast<uint32_t>(qilin::rt::read32(memory, at)); }
void store32(uint32_t at, uint32_t value) { qilin::rt::write32(memory, at, value); }
uint32_t allocate(uint32_t, uint32_t) { std::abort(); }
uint64_t heap_room(uint32_t address) { check(address == destination, "output address"); return capacity; }
void renderer_guest_access(uint32_t address, uint64_t bytes) {
    check(address == destination && bytes == expected_bytes, "prepare the exact output range");
    check(g_mutex.try_lock(), "renderer preparation must run outside the decoder lock");
    g_mutex.unlock();
    ++prepared;
    protect_output(true);
}
void become_guest_thread(Cpu&, uint32_t, int32_t) { std::abort(); }
void call_descriptor(Cpu&, uint32_t) { std::abort(); }
bool holds_core() { return false; }
void give_up_core() {}
void take_core() {}
}  // namespace rr7

namespace qilin::rt {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char* format, ...) { std::fprintf(stderr, "unexpected fatal: %s\n", format); std::abort(); }
}  // namespace qilin::rt

int main() {
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SYSTEM_INFO system{}; GetSystemInfo(&system); page = system.dwPageSize;
    memory_size = page * 64;
    memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, memory_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    page = static_cast<size_t>(sysconf(_SC_PAGESIZE)); memory_size = page * 64;
    void* mapped = mmap(nullptr, memory_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memory = mapped == MAP_FAILED ? nullptr : static_cast<uint8_t*>(mapped);
#endif
    check(memory != nullptr, "allocate guest memory");
    destination = static_cast<uint32_t>(page * 8 + 0x480);  // unaligned, like issue #5's 225ff480
    picture(3);  // all three YUV planes, across page boundaries
    picture(0);  // ARGB conversion
    picture(3, 1000);  // the existing short-buffer path
    picture(0, 600);   // whole ARGB rows only
    // A dropped picture or an empty queue must not prepare or write a buffer.
    auto d = std::make_shared<rr7::Decoder>(); rr7::g_decoders[1] = d;
    d->pictures.emplace_back(); prepared = 0;
    rr7::Cpu c; c.r[3] = 1; c.r[4] = 0x1000; c.r[5] = 0;
    rr7::cellVdecGetPicture(c);
    check(c.r[3] == rr7::kOk && prepared == 0 && d->pictures.empty(), "drop without accessing output");
    c.r[3] = 1; c.r[5] = destination; rr7::cellVdecGetPicture(c);
    check(c.r[3] == rr7::kVdecEmpty && prepared == 0, "empty queue leaves output untouched");
    rr7::g_decoders.clear();
#if defined(_WIN32)
    VirtualFree(memory, 0, MEM_RELEASE);
#else
    munmap(memory, memory_size);
#endif
    std::puts("film output regression passed");
}
