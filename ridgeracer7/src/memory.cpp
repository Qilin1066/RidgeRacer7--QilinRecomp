// The process's memory, as the system hands it out: sys_memory_allocate,
// sys_memory_free and sys_memory_get_user_memory_size (system calls 348, 349
// and 352).
//
// A process asks for memory in whole pages of 1 MiB or 64 KiB and is given
// an address. Here the addresses come from one range of the guest's address
// space, first fit, and the pages behind them are committed when given and
// zeroed. How much there is in all is the console's: a PS3 has 256 MiB of
// main memory and a game is given what the system doesn't keep.
// *kUserMemory is that figure by public descriptions (213 MiB); the game
// asks how much there is (system call 352), so it matters, and is to be
// confirmed against RPCS3.*
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <thread>

#include "gcm.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"
#include "stop_state.hpp"

namespace rr7 {

namespace {

constexpr uint32_t kHeapStart = 0x20000000u, kHeapEnd = 0x40000000u;  // where the addresses come from
// (More than twice what the game may have in all: in the 256 MiB there were, gaps left between blocks freed out of order could
// refuse it a large one it had the memory for, and it ends itself when it is refused.)
constexpr uint32_t kUserMemory = 0x0D500000u;                         // what the game may have in all
constexpr uint64_t kPage1M = 0x400, kPage64K = 0x200;                 // the flags' page sizes
constexpr uint64_t kEalign = 0x80010010u;

std::mutex g_mutex;
struct Block {
    uint32_t size, container;
};
struct Container {
    uint32_t size, used = 0;
};
std::map<uint32_t, Block> g_blocks;
std::map<uint32_t, Container> g_containers;
uint32_t g_next_container = 0x3F000001u;

// The computer refused the memory: a moment may free some (another program's end, a page file that grows), and the game, told
// there is none, ends itself. So it is asked again for two seconds, or once more where it was refused so within the last ten: a
// game that goes on asking doesn't stand still for each. (A stop's report says it was this: stop_state.hpp.) The core token is
// given up meanwhile and no lock is held (`lock` is let go of, and taken again once the token is back): the game's other threads, and
// the RSX's asking what is given out, go on.
bool commit_again(uint32_t at, uint32_t bytes, std::unique_lock<std::mutex>& lock) {
    using Clock = std::chrono::steady_clock;
    static std::atomic<Clock::rep> refused{0};  // (when, 0: never)
    const Clock::rep last = refused.load(std::memory_order_relaxed);
    const bool lately = last && Clock::now() - Clock::time_point(Clock::duration(last)) < std::chrono::seconds(10);
    lock.unlock();
    bool given = false;
    {
        const ScopedBlocking blocking;
        for (int i = 0; i < (lately ? 1 : 40) && !given; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            given = try_commit(at, bytes);
        }
    }
    lock.lock();
    if (given) return true;
    refused.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    stop_state::computer_refused.store(true, std::memory_order_relaxed);
    return false;
}

bool output_span(uint32_t address, uint32_t size) {
    return address && uint64_t{address} + size <= (uint64_t{1} << 32);
}

// A development aid: a block given or freed over the memory the RSX reads its commands from is logged (its commands
// were once found zeroed).
void note_io_overlap(const char* what, uint32_t at, uint64_t size) {
    const RsxSetup& io = rsx_setup();
    if (io.io_size && at < uint64_t{io.io_address} + io.io_size && io.io_address < at + size)
        qilin::rt::log("(memory) thread %08x %s %llu bytes at %08x, over the RSX's memory at %08x (%u bytes)", current_thread(), what,
                       static_cast<unsigned long long>(size), at, io.io_address, io.io_size);
}
uint32_t g_used = 0;

// A request the console's own amount doesn't allow is an answer the game may well be written for; one that goes wrong
// afterwards is found only by knowing of it, so the first few are said. (g_mutex held.)
void refuse_memory(const char* what, uint64_t size, uint32_t total, uint32_t used) {
    const uint32_t before = stop_state::memory_refused.fetch_add(1, std::memory_order_relaxed);
    if (before < 8)
        qilin::rt::log("(memory) %s of %llu KB refused: %u of %u KB are given out%s", what, static_cast<unsigned long long>(size >> 10), used >> 10, total >> 10,
                       before == 7 ? " (no more of these are said)" : "");
}

void allocate_memory(Cpu& c, uint64_t size, uint64_t flags, uint32_t out, bool from_container, uint32_t cid) {
    if (flags != kPage1M && flags != kPage64K && flags != 0) {
        c.r[3] = kEinval;
        return;
    }
    const uint32_t page = flags == kPage64K ? 0x10000u : 0x100000u;
    if (size == 0 || size % page) {
        c.r[3] = kEalign;
        return;
    }
    if (!output_span(out, sizeof(uint32_t))) {
        c.r[3] = kEfault;
        return;
    }
    std::unique_lock lock(g_mutex);
    uint32_t* used = &g_used;
    uint32_t total = kUserMemory;
    if (from_container) {
        const auto container = g_containers.find(cid);
        if (container == g_containers.end()) {
            c.r[3] = kEsrch;
            return;
        }
        used = &container->second.used;
        total = container->second.size;
    }
    if (size > total - *used) {
        refuse_memory(from_container ? "a request from a container" : "a request", size, total, *used);
        c.r[3] = kEnomem;
        return;
    }
    // First fit among the gaps, at the page's alignment. (`at` can pass a block's start when it is rounded up to a
    // larger page than that block's: such a block is no gap's end, and is stepped over. Leaving that out once gave
    // two of the game's packs the same memory.)
    uint32_t at = kHeapStart;
    for (const auto& [address, block] : g_blocks) {
        if (address >= at && address - at >= size) break;
        at = std::max(at, (address + block.size + page - 1) & ~(page - 1));
    }
    if (at >= kHeapEnd || size > kHeapEnd - at) {
        refuse_memory("a request with no gap in the addresses", size, total, *used);
        c.r[3] = kEnomem;
        return;
    }
    const auto bytes = static_cast<uint32_t>(size);
    try {
        auto block = g_blocks.emplace(at, Block{bytes, from_container ? cid : 0}).first;
        // (Counted before the wait: a container with something of it given out isn't destroyed, so `used` stays.)
        *used += bytes;
        if (!try_commit(at, bytes) && !commit_again(at, bytes, lock)) {
            g_blocks.erase(block);
            *used -= bytes;
            refuse_memory("a request the computer has no memory for (close other programs, or let the system manage the size of its page file)", size, total, *used);
            c.r[3] = kEnomem;
            return;
        }
    } catch (const std::bad_alloc&) {
        g_blocks.erase(at);
        c.r[3] = kEnomem;
        return;
    }
    note_io_overlap("is given", at, bytes);
    {
        const RendererGuestWrite write(at, bytes);
        std::memset(guest_memory() + at, 0, bytes);  // (a block given again was used before)
    }
    stop_state::memory_now(g_used, kUserMemory);
    const RendererGuestWrite write(out, sizeof(uint32_t));
    store32(out, at);
    c.r[3] = kOk;
}

// sys_memory_allocate(size, flags, uint32_t* address)
void sys_memory_allocate(Cpu& c) {
    allocate_memory(c, c.r[3], c.r[4], static_cast<uint32_t>(c.r[5]), false, 0);
}

void sys_memory_allocate_from_container(Cpu& c) {
    allocate_memory(c, c.r[3], c.r[5], static_cast<uint32_t>(c.r[6]), true, static_cast<uint32_t>(c.r[4]));
}

uint64_t heap_room_locked(uint32_t address) {
    if (address < kHeapStart || address >= kHeapEnd) return UINT64_MAX;
    auto it = g_blocks.upper_bound(address);
    if (it == g_blocks.begin()) return 0;
    --it;
    if (address - it->first >= it->second.size) return 0;
    return it->first + it->second.size - address;
}

// sys_memory_free(address): of a block sys_memory_allocate gave.
void sys_memory_free(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_blocks.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_blocks.end()) {
        c.r[3] = kEinval;
        return;
    }
    const auto [size, container] = it->second;
    note_io_overlap("frees", it->first, size);
    if (container) g_containers.at(container).used -= size;
    else g_used -= size;
    stop_state::memory_now(g_used, kUserMemory);
    g_blocks.erase(it);
    c.r[3] = kOk;
}

// sys_memory_get_user_memory_size(sys_memory_info_t* info): the total, and what is left.
void sys_memory_get_user_memory_size(Cpu& c) {
    const uint32_t info = static_cast<uint32_t>(c.r[3]);
    if (!output_span(info, 8)) {
        c.r[3] = kEfault;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const RendererGuestWrite write(info, 8);
    store32(info, kUserMemory);
    store32(info + 4, kUserMemory - g_used);
    c.r[3] = kOk;
}

// Memory containers (system calls 341 and 342): a part of the process's memory set aside, which the
// game then lends to one of the system's utilities (a save dialog, say) to do its work in. Setting it
// aside takes it out of what sys_memory_allocate can give; nothing is committed for it until it is used.
// (The game makes one of 3 MiB and passes its id on: read off the code around the call.)
// sys_memory_container_create(sys_memory_container_t* id, size)
void sys_memory_container_create(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]);
    const uint64_t size = c.r[4] & ~uint64_t{0xfffff};  // whole megabytes
    if (!output_span(out, sizeof(uint32_t))) {
        c.r[3] = kEfault;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (size == 0 || size > kUserMemory - g_used) {
        if (size) refuse_memory("a container", size, kUserMemory, g_used);
        c.r[3] = kEnomem;
        return;
    }
    if (!g_next_container) {
        c.r[3] = kEagain;
        return;
    }
    const uint32_t id = g_next_container;
    try {
        g_containers.emplace(id, Container{static_cast<uint32_t>(size)});
    } catch (const std::bad_alloc&) {
        c.r[3] = kEagain;
        return;
    }
    ++g_next_container;
    g_used += static_cast<uint32_t>(size);
    stop_state::memory_now(g_used, kUserMemory);
    const RendererGuestWrite write(out, sizeof(uint32_t));
    store32(out, id);
    c.r[3] = kOk;
}

// sys_memory_container_destroy(id)
void sys_memory_container_destroy(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_containers.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_containers.end()) {
        c.r[3] = kEsrch;
        return;
    }
    if (it->second.used != 0) {
        c.r[3] = kEbusy;
        return;
    }
    g_used -= it->second.size;
    stop_state::memory_now(g_used, kUserMemory);
    g_containers.erase(it);
    c.r[3] = kOk;
}

void sys_memory_container_get_size(Cpu& c) {
    const auto out = static_cast<uint32_t>(c.r[3]), id = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    const auto container = g_containers.find(id);
    if (container == g_containers.end()) {
        c.r[3] = kEsrch;
        return;
    }
    if (!output_span(out, 8)) {
        c.r[3] = kEfault;
        return;
    }
    const RendererGuestWrite write(out, 8);
    store32(out, container->second.size);
    store32(out + 4, container->second.size - container->second.used);
    c.r[3] = kOk;
}

constexpr NativeSystemCall kCalls[] = {
    {324, sys_memory_container_create},
    {325, sys_memory_container_destroy},
    {341, sys_memory_container_create},
    {342, sys_memory_container_destroy},
    {343, sys_memory_container_get_size},
    {348, sys_memory_allocate},
    {349, sys_memory_free},
    {350, sys_memory_allocate_from_container},
    {352, sys_memory_get_user_memory_size},
};

}  // namespace

std::span<const NativeSystemCall> memory_system_calls() { return kCalls; }

uint64_t heap_room(uint32_t address) {
    const std::lock_guard lock(g_mutex);
    return heap_room_locked(address);
}

}  // namespace rr7
