// The host's copy standing in for the guest's memcpy (qilin/rt/native_calls.hpp) on pages the game's renderer guards:
// a page kept read-only (a watched texture) and a page made unreadable (a surface still to be written back). The
// lifted body's stores and loads fault there one at a time and the handler lets them through; the host's copy must
// fault the same way, be let through, and finish the copy, so that the renderer still sees every write and every
// read waits for the write-back. (ridgeracer7/src/fault.cpp's handlers do this by the faulting address alone, as the
// one here does.) Skipped (77) under AddressSanitizer, which takes the fault signal for itself.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "qilin/rt/native_calls.hpp"

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define QILIN_TEST_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define QILIN_TEST_ASAN 1
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <csignal>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

uint8_t* g_base = nullptr;
size_t g_page = 0, g_size = 0;
std::atomic<int> g_write_faults{0}, g_read_faults{0};
// Pages the "renderer" guards: index 1 read-only, index 3 unreadable.
std::atomic<bool> g_guard_write{false}, g_guard_read{false};

bool open_page(size_t index);

// A fault on a guarded page: counted, and the page opened (the access is then made again).
bool on_fault(uintptr_t address) {
    const auto base = reinterpret_cast<uintptr_t>(g_base);
    if (address < base || address >= base + g_size) return false;
    const size_t index = (address - base) / g_page;
    if (index == 1 && g_guard_write.exchange(false)) {
        g_write_faults.fetch_add(1);
        return open_page(1);
    }
    if (index == 3 && g_guard_read.exchange(false)) {
        g_read_faults.fetch_add(1);
        return open_page(3);
    }
    return false;
}

#if defined(_WIN32)
bool open_page(size_t index) {
    DWORD old = 0;
    return VirtualProtect(g_base + index * g_page, g_page, PAGE_READWRITE, &old) != 0;
}
bool guard(size_t index, bool read_too) {
    DWORD old = 0;
    return VirtualProtect(g_base + index * g_page, g_page, read_too ? PAGE_NOACCESS : PAGE_READONLY, &old) != 0;
}
LONG WINAPI handler(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& r = *info->ExceptionRecord;
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2 && on_fault(static_cast<uintptr_t>(r.ExceptionInformation[1])))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}
bool setup() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_page = si.dwPageSize;
    g_size = 6 * g_page;
    g_base = static_cast<uint8_t*>(VirtualAlloc(nullptr, g_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    return g_base && AddVectoredExceptionHandler(1, handler);
}
#else
bool open_page(size_t index) { return mprotect(g_base + index * g_page, g_page, PROT_READ | PROT_WRITE) == 0; }
bool guard(size_t index, bool read_too) { return mprotect(g_base + index * g_page, g_page, read_too ? PROT_NONE : PROT_READ) == 0; }
void handler(int number, siginfo_t* info, void*) {
    if (on_fault(reinterpret_cast<uintptr_t>(info->si_addr))) return;
    std::signal(number, SIG_DFL);  // (not ours: fault again, unhandled)
}
bool setup() {
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    g_size = 6 * g_page;
    void* p = mmap(nullptr, g_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    g_base = static_cast<uint8_t*>(p);
    struct sigaction action {};
    action.sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0;
}
#endif

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    ++failures;
}

}  // namespace

int main() {
#if defined(QILIN_TEST_ASAN)
    std::printf("skipped: AddressSanitizer handles the fault signal itself\n");
    return 77;
#else
    if (!setup()) {
        std::printf("FAILED: no pages or no handler\n");
        return 1;
    }
    for (size_t i = 0; i < g_size; ++i) g_base[i] = static_cast<uint8_t>(i * 29 + 7);
    const std::vector<uint8_t> before(g_base, g_base + g_size);
    qilin::rt::Cpu c;
    c.mem = g_base;  // (the guest's address is the offset in these pages)
    const auto call = [&](uint64_t to, uint64_t from, uint64_t n) {
        c.r[3] = to, c.r[4] = from, c.r[5] = n;
        return qilin::rt::native_copy(c);
    };

    // Into a read-only page, from below it across its start to above it: one fault, the page let through, every byte
    // copied (the ones before the fault and after it).
    const size_t to = g_page - 100, from = 4 * g_page + 8, n = g_page + 300;
    check(guard(1, false), "page 1 made read-only");
    g_guard_write = true;
    check(call(to, from, n) && c.r[3] == to, "copied into the read-only page");
    check(g_write_faults == 1, "one write fault on the read-only page");
    check(std::memcmp(g_base + to, before.data() + from, n) == 0, "every byte copied through the fault");
    check(g_base[to - 1] == before[to - 1] && g_base[to + n] == before[to + n], "nothing written outside the range");

    // From an unreadable page (a surface's, until written back): one read fault, then the bytes as they are once the
    // page is open.
    check(guard(3, true), "page 3 made unreadable");
    g_guard_read = true;
    const size_t at = 3 * g_page + 17, out = 5 * g_page + 1, count = 513;
    check(call(out, at, count) && c.r[3] == out, "copied from the unreadable page");
    check(g_read_faults == 1, "one read fault on the unreadable page");
    check(std::memcmp(g_base + out, before.data() + at, count) == 0, "the unreadable page's bytes copied");

    // Nothing guarded any more: no more faults.
    check(call(2 * g_page, 4 * g_page, 64) && g_write_faults == 1 && g_read_faults == 1, "no fault on open pages");
    if (failures) return 1;
    std::printf("native copy through guarded pages: ok\n");
    return 0;
#endif
}
