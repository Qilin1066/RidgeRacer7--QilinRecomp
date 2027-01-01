#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <initializer_list>
#include <thread>
#include <vector>

#include "computer.hpp"
#include "gcm.hpp"
#include "kernel.hpp"
#include "qilin/rt/memory.hpp"
#include "renderer.hpp"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#endif

namespace {
qilin::rt::AddressSpace memory;
std::atomic<bool> refuse_commit{false};
std::atomic<int> commits_asked{0};
uint32_t zeroed_under_guard = 0;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

template <typename Name>
uint64_t call(Name name, std::initializer_list<uint64_t> args = {}) {
    rr7::Cpu cpu;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    if constexpr (std::is_integral_v<Name>) {
        for (const auto& entry : rr7::memory_system_calls()) if (static_cast<uint32_t>(name) == entry.number) {
            entry.handler(cpu);
            return cpu.r[3];
        }
    } else {
        for (const auto& import : rr7::mempool_imports()) if (std::string_view(name) == import.name) {
            import.handler(cpu);
            return cpu.r[3];
        }
    }
    check(false, "missing memory import");
    return 0;
}
}

namespace rr7 {
const RsxSetup& rsx_setup() {
    static const RsxSetup setup{};
    return setup;
}
uint32_t current_thread() { return 1; }
uint8_t* guest_memory() { return memory.base(); }
bool try_commit(uint32_t address, uint32_t size) {
    ++commits_asked;
    return !refuse_commit && memory.commit(address, size);
}
void store32(uint32_t address, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) guest_memory()[address + i] = static_cast<uint8_t>(value >> (24 - i * 8));
}
uint32_t load32(uint32_t address) {
    uint32_t value = 0;
    for (uint32_t i = 0; i < 4; ++i) value = (value << 8) | guest_memory()[address + i];
    return value;
}
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) {
    if (address == 0x20000000 && bytes == 65536) {
        ++zeroed_under_guard;
        // Simulate pending GPU writes being resolved before the allocator clears this range.
        guest_memory()[address] = 0xab;
    }
}
RendererGuestWrite::~RendererGuestWrite() = default;
}

int main() {
    using namespace std::chrono_literals;
    constexpr uint32_t out = 0x10000, heap = 0x20000000, page = 65536, mib = 1u << 20;
    check(memory.base() && memory.commit(out, 4096), "guest test output page");
    // The last page of the 4 GiB can be committed; past it, the space's own guard (reserved, never memory): an access off
    // the end faults rather than reaching the host's memory beyond.
    check(memory.commit(0xFFFFF000u, 4096) && !memory.commit(0xFFFFF000u, 8192), "the last guest page, and no further");
#if defined(_WIN32)
    {
        MEMORY_BASIC_INFORMATION past{};
        check(VirtualQuery(memory.base() + (uint64_t{1} << 32), &past, sizeof past) == sizeof past && past.State == MEM_RESERVE &&
                  past.AllocationBase == memory.base() - 0x10000,
              "the page past the guest's 4 GiB is the space's own guard");
        MEMORY_BASIC_INFORMATION below{};
        check(VirtualQuery(memory.base() - 4096, &below, sizeof below) == sizeof below && below.State == MEM_RESERVE &&
                  below.AllocationBase == memory.base() - 0x10000,
              "the page before the guest's memory is the space's own guard");
    }
#endif
    // Made resident at once (as the RSX's memory is at its setup): every page, its bytes kept; nothing touched where a
    // page isn't committed.
    {
        constexpr uint32_t at = 0x31000000, bytes = 1u << 20;
        check(memory.commit(at, bytes), "memory to make resident");
        memory.base()[at + 5000] = 0x5a;
        const bool made = memory.populate(at, bytes);
#if defined(_WIN32)
        check(made, "committed memory made resident");
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> pages(bytes / 4096);
        for (size_t i = 0; i < pages.size(); ++i) pages[i].VirtualAddress = memory.base() + at + i * 4096;
        check(QueryWorkingSetEx(GetCurrentProcess(), pages.data(), static_cast<DWORD>(pages.size() * sizeof pages[0])) != 0, "QueryWorkingSetEx");
        check(std::ranges::all_of(pages, [](const PSAPI_WORKING_SET_EX_INFORMATION& p) { return p.VirtualAttributes.Valid != 0; }),
              "every page resident after populate");
#endif
        if (made) {
            check(memory.base()[at + 5000] == 0x5a && memory.base()[at] == 0 && memory.base()[at + bytes - 1] == 0, "populate keeps the bytes");
            // (Its first page committed, the next not: refused as a whole.)
            check(memory.commit(at + bytes, 4096) && !memory.populate(at + bytes, 8192), "populate refuses memory not committed");
        }
        check(!memory.populate(at, 0), "populate of nothing");
    }
    {
        // (A program as small as this one may have less than a megabyte on a Mac. Volatile: Clang leaves the block out otherwise.)
        std::vector<uint8_t> block(mib * 16);
        volatile uint8_t* const written = block.data();
        for (uint32_t i = 0; i < mib * 16; i += 4096) written[i] = 1;
        const uint64_t has = rr7::program_memory();
        check(written[mib * 9] == 1 && has > mib * 15, "the system says what memory the program has");
    }
    check(call(352, {out}) == 0, "memory info");
    const uint32_t total = rr7::load32(out);
    check(total && rr7::load32(out + 4) == total, "initial budget");
    check(call(348, {mib, 0x400, 0}) == rr7::kEfault && call(352, {UINT32_MAX}) == rr7::kEfault &&
          call(341, {UINT32_MAX, mib}) == rr7::kEfault, "invalid memory outputs");
    // The computer refuses it: it is asked again for a while, with neither the core nor the lock held, so that the game's other
    // threads and the RSX's (heap_room) go on.
    rr7::configure_scheduler(1, false);
    commits_asked = 0, refuse_commit = true;
    std::atomic<uint64_t> refused{0};
    std::thread asking([&] {
        rr7::bind_sched_thread(rr7::new_sched_thread(3, 1000));
        rr7::take_core();
        refused = call(348, {page, 0x200, out});
        rr7::end_sched_thread();
    });
    while (!commits_asked) std::this_thread::yield();
    while (!rr7::free_core_tokens() && !refused) std::this_thread::yield();
    check(rr7::heap_room(heap) == page && !refused, "the core and the lock are let go of while the computer is asked again");
    asking.join();
    check(refused == rr7::kEnomem && rr7::heap_room(heap) == 0, "host commit failure rolls back");
    check(call(352, {out}) == 0 && rr7::load32(out + 4) == total, "commit failure keeps budget");
    const auto again = std::chrono::steady_clock::now();
    check(call(348, {page, 0x200, out}) == rr7::kEnomem && std::chrono::steady_clock::now() - again < 1s, "refused again at once, it isn't waited for as long");
    refuse_commit = false;
    check(call(324, {out, mib + 20}) == 0, "create via alternate known syscall");
    const uint32_t container = rr7::load32(out);
    check(call(343, {out, container}) == 0 && rr7::load32(out) == mib && rr7::load32(out + 4) == mib, "read reserved size");
    check(call(350, {page, 0, 0x200, out}) == rr7::kEsrch && call(350, {mib * 2, container, 0x400, out}) == rr7::kEnomem,
          "missing and exhausted container");
    check(call(350, {page, container, 0x200, out}) == 0 && rr7::load32(out) == heap, "allocate from container");
    check(zeroed_under_guard == 1 && memory.base()[heap] == 0, "finish renderer access before the allocator zeroes the page");
    check(rr7::heap_room(heap + 12) == page - 12 && rr7::heap_room(heap + page) == 0 &&
          rr7::heap_room(out) == UINT64_MAX, "live heap ranges, gaps and non-heap addresses");
    check(call(343, {out, container}) == 0 && rr7::load32(out + 4) == mib - page, "container allocation accounting");
    check(call(352, {out}) == 0 && rr7::load32(out + 4) == total - mib, "physical budget charged only once");
    check(call(342, {container}) == rr7::kEbusy && call(349, {heap}) == 0 &&
          call(343, {out, container}) == 0 && rr7::load32(out + 4) == mib, "free returns to its own container");
    {
        // Blocks freed out of order leave gaps, none as large as the next block: the addresses go on past 256 MiB. (The game ends
        // itself when it is refused memory it has.)
        std::vector<uint32_t> blocks;
        for (uint32_t i = 0; i < 100; ++i) check(call(348, {mib * 2, 0x400, out}) == 0, "two megabytes"), blocks.push_back(rr7::load32(out));
        for (uint32_t i = 0; i < 100; i += 2) check(call(349, {blocks[i]}) == 0, "every other one freed");
        check(call(348, {mib * 90, 0x400, out}) == 0 && rr7::load32(out) >= blocks.back() + mib * 2, "and ninety together are still to be had");
        check(call(349, {rr7::load32(out)}) == 0, "freed");
        for (uint32_t i = 1; i < 100; i += 2) check(call(349, {blocks[i]}) == 0, "the others freed");
    }
    check(rr7::heap_room(heap) == 0 && call(325, {container}) == 0 && call(352, {out}) == 0 &&
          rr7::load32(out + 4) == total, "freed address rejected and container reservation returned");
    check(call(348, {page, 0x200, out}) == 0 && rr7::load32(out) == heap &&
              zeroed_under_guard == 2 && memory.base()[heap] == 0 && call(349, {heap}) == 0,
          "a reissued guest page is cleared after any pending writes");

    constexpr auto create = "sys_mempool_create", release = "sys_mempool_free_block", destroy = "sys_mempool_destroy";
    constexpr auto allocate = "sys_mempool_allocate_block", attempt = "sys_mempool_try_allocate_block";
    check(call(create, {out, 0xfffffff0, 16, 4, 32}) == rr7::kEinval &&
          call(create, {out, 0xfffffff0, 32, 4, 1}) == rr7::kEinval, "invalid aligned and wrapping ranges");
    check(call(create, {out, 1, UINT32_MAX, 1, 1}) == 0, "large pool starts with bounded metadata");
    const uint32_t huge_pool = rr7::load32(out);
    check(call(attempt, {huge_pool}) == 1 && call(destroy, {huge_pool}) == 0, "large pool lazy first allocation");
    check(call(create, {out, 0x20001, 46, 15, 16}) == 0, "aligned pool fits two payloads without last trailing padding");
    const uint32_t pool = rr7::load32(out);
    check(call(release, {pool, 0x20020}) == rr7::kEinval, "unissued block cannot be freed");
    check(call(attempt, {pool}) == 0x20010 && call(attempt, {pool}) == 0x20020 && call(attempt, {pool}) == 0,
          "aligned addresses and pool exhaustion");
    check(call(release, {pool, 0x20010}) == 0 && call(release, {pool, 0x20010}) == rr7::kEinval &&
          call(attempt, {pool}) == 0x20010 && call(attempt, {pool}) == 0, "double free cannot issue an address twice");
    rr7::configure_scheduler(1, false);
    std::promise<void> holding;
    auto ready = holding.get_future();
    std::promise<uint64_t> allocated;
    auto result = allocated.get_future();
    std::thread waiter([&] {
        rr7::bind_sched_thread(rr7::new_sched_thread(2, 1000));
        rr7::take_core();
        holding.set_value();
        allocated.set_value(call(allocate, {pool}));
        rr7::end_sched_thread();
    });
    check(ready.wait_for(2s) == std::future_status::ready, "blocking allocator starts");
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (!rr7::free_core_tokens() && std::chrono::steady_clock::now() < until) std::this_thread::yield();
    check(rr7::free_core_tokens() == 1 && result.wait_for(0s) != std::future_status::ready,
          "exhausted pool waits and releases the core");
    check(call(destroy, {pool}) == 0 && result.wait_for(2s) == std::future_status::ready && result.get() == 0,
          "destroy wakes blocked allocation without returning a stale block");
    waiter.join();
}
