// Threads: sysPrxForUser's sys_ppu_thread_create and sys_ppu_thread_exit,
// and the system calls on a thread by its id (yield 43, join 44, detach 45,
// priorities 47 and 48).
//
// A guest thread is a host thread with a Cpu of its own, a stack of its
// own in guest memory, and its own copy of the thread-local image. It runs
// guest code only while it holds one of the two core tokens, handed out by
// priority (kernel_sched.hpp): it takes one as it starts, gives it up while
// it waits (a join, a yield to a thread as good as it) and gives it back as
// it ends.
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "guest_thread.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "machine.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread_name.hpp"

namespace rr7 {

namespace {

constexpr int32_t kLowestPriority = 3071;
constexpr uint64_t kJoinable = 1;  // sys_ppu_thread_create's flag
constexpr uint32_t kStacks = 0xD0200000u, kStacksEnd = 0xE0000000u;  // other threads' stacks, each followed by a gap that is not memory
// A stack is whole 64 KiB pages, however little is asked for: the console maps stacks in pages of that size (*a stated
// reading*), and the game relies on it. One of its threads asks for 16 KiB and uses some 50 KB (formatting a log line),
// which a stack of the 16 KiB asked for ran out of.
constexpr uint32_t kStackPage = 0x10000;

struct Thread {
    int32_t priority = 0;
    bool joinable = false, finished = false, joined = false;
    uint64_t exit_value = 0;
    GuestThread host;  // (kGuestStackBytes of stack, not the system's default)
};
std::mutex g_mutex;
std::condition_variable g_finished;
std::map<uint32_t, Thread> g_threads;
uint32_t g_next_id = kFirstThreadId + 1;
uint32_t g_next_stack = kStacks;
// Committed stack slots returned by threads that have ended.
struct StackSlot {
    uint32_t base = 0, size = 0;
};
std::vector<StackSlot> g_free_stacks;  // (under g_mutex)
thread_local StackSlot t_callback_stack;  // a callback thread's (become_guest_thread), for leave_guest_thread
thread_local uint32_t t_callback_id = 0, t_callback_tls = 0;
// Thread-local blocks of threads that have ended, for the next thread (all the image's size). Each thread's was new guest
// memory, never given back: a film's decoder threads and the callbacks' took more at every film.
std::vector<uint32_t> g_free_tls;  // (under g_mutex)

uint32_t stack_bytes(uint64_t requested) {
    if (requested > kStacksEnd - kStacks) return 0;
    const auto rounded = (static_cast<uint32_t>(requested) + kStackPage - 1) & ~(kStackPage - 1);
    return std::max(rounded, kStackPage);
}

// A thread's thread-local block: the image, then zeroes; one given back, else new. Under g_mutex.
uint32_t take_tls() {
    const TlsImage image = tls_image();
    const uint32_t size = image.memory_size ? image.memory_size : 16;
    uint32_t tls = 0;
    if (!g_free_tls.empty()) {
        tls = g_free_tls.back();
        g_free_tls.pop_back();
        std::memset(guest_memory() + tls, 0, size);
    } else {
        tls = allocate(size, 16);
    }
    std::memcpy(guest_memory() + tls, guest_memory() + image.address, image.file_size);
    return tls;
}

// Take the smallest available slot that fits, or commit a new one. Under g_mutex.
StackSlot take_stack(uint32_t size) {
    if (!size) return {};
    auto fit = g_free_stacks.end();
    for (auto it = g_free_stacks.begin(); it != g_free_stacks.end(); ++it) {
        if (it->size >= size && (fit == g_free_stacks.end() || it->size < fit->size)) fit = it;
        if (it->size == size) break;
    }
    if (fit != g_free_stacks.end()) {
        const StackSlot slot = *fit;
        g_free_stacks.erase(fit);
        return slot;
    }
    if (g_next_stack >= kStacksEnd || size > kStacksEnd - g_next_stack) return {};
    const uint32_t base = g_next_stack;
    commit(base, size);
    g_next_stack += size + 0x10000;
    return {base, size};
}

// The name the game gives a thread as it makes it (27 letters at most, as the console keeps), where the pointer leads to memory
// the game has: its program's, its heap's or the calling thread's stack.
std::array<char, 28> thread_name(const Cpu& c, uint32_t at) {
    std::array<char, 28> name{};
    const uint32_t stack = static_cast<uint32_t>(c.r[1]);
    uint64_t room = program_room(at);
    if (!room && at >= stack && at - stack < 0x1000) room = 0x1000 - (at - stack);
    if (!room) room = heap_room(at) == UINT64_MAX ? 0 : heap_room(at);
    for (size_t i = 0; i + 1 < name.size() && i < room; ++i) {
        const char letter = static_cast<char>(guest_memory()[at + i]);
        if (!letter) break;
        name[i] = letter >= 0x20 && letter < 0x7f ? letter : '?';
    }
    return name;
}

struct ThreadExit {
    uint64_t value;
};

// What a new thread starts with, worked out by its creator.
struct Start {
    uint32_t id, code, toc, stack_top, tls;
    StackSlot stack_slot;
    uint64_t argument;
    SchedThread* sched;
    std::array<char, 28> name;  // the game's own for it
};

void run_thread(Start start) {
    set_current_thread(start.id, start.name.data());
    if (start.name[0]) qilin::rt::name_this_thread(start.name.data());  // (for the system's own reports)
    profile_guest_thread(start.id);
    bind_sched_thread(start.sched);
    take_core();
    Cpu cpu;
    cpu.mem = guest_memory();
    cpu.hooks = &guest_hooks();
    cpu.r[1] = start.stack_top - 0x80;
    cpu.r[2] = start.toc;
    cpu.r[3] = start.argument;
    cpu.r[13] = start.tls + 0x7000u;
    cpu.lr = kReturnToHost;
    set_current_cpu(&cpu);
    uint64_t value = 0;
    try {
        call_guest(cpu, start.code);
        value = cpu.r[3];
    } catch (const ThreadExit& exit) {
        value = exit.value;
    }
    profile_guest_thread_ends();
    set_current_cpu(nullptr);  // (its registers go with this function)
    end_sched_thread();        // (its token goes back before a joiner can see it finished)
    {
        const std::lock_guard lock(g_mutex);
        Thread& self = g_threads[start.id];
        self.finished = true;
        self.exit_value = value;
        g_free_stacks.push_back(start.stack_slot);
        g_free_tls.push_back(start.tls);
        if (!self.joinable) {
            // A detach syscall may already have detached the running host.
            if (self.host.joinable()) self.host.detach();
            g_threads.erase(start.id);
        }
    }
    g_finished.notify_all();
}

// sys_ppu_thread_create(sys_ppu_thread_t* id, entry (a function descriptor), argument, priority, stack size, flags, name)
void sys_ppu_thread_create(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), entry = static_cast<uint32_t>(c.r[4]);
    const int32_t priority = static_cast<int32_t>(c.r[6]);
    const uint64_t stack_size = c.r[7], flags = c.r[8];
    if (!out || out > UINT32_MAX - 7 || !entry || entry > UINT32_MAX - 7) {
        c.r[3] = kEfault;
        return;
    }
    if (priority < 0 || priority > kLowestPriority) {
        c.r[3] = kEinval;
        return;
    }
    Start start{};
    start.code = load32(entry);
    start.toc = load32(entry + 4);
    start.argument = c.r[5];
    start.name = thread_name(c, static_cast<uint32_t>(c.r[9]));
    const std::lock_guard lock(g_mutex);
    // Its stack: whole pages, at least one.
    const uint32_t size = stack_bytes(stack_size);
    start.stack_slot = take_stack(size);
    if (!start.stack_slot.base) {
        c.r[3] = kEnomem;
        return;
    }
    start.stack_top = start.stack_slot.base + size;
    start.tls = take_tls();  // (after the stack: one taken for a thread refused for want of a stack was lost)
    start.id = g_next_id++;
    // (A development aid, as cheap as the threads are few: where each thread's stack is, for reading a fault in one.)
    qilin::rt::log("(thread) %08x%s%s%s starts at %08x: a stack of %llu bytes asked, %08x to %08x", start.id, start.name[0] ? " (" : "", start.name.data(),
                   start.name[0] ? ")" : "", start.code, static_cast<unsigned long long>(stack_size),
                   start.stack_top - size, start.stack_top);
    Thread& thread = g_threads[start.id];
    thread.priority = priority;
    thread.joinable = (flags & kJoinable) != 0;
    store64(out, start.id);
    start.sched = new_sched_thread(start.id, priority);
    thread.host = GuestThread([start] { run_thread(start); });
    c.r[3] = kOk;
}

// sys_ppu_thread_exit(value): the calling thread ends.
void sys_ppu_thread_exit(Cpu& c) {
    if (current_thread() == kFirstThreadId) qilin::rt::fatal("the first thread called sys_ppu_thread_exit, which this runtime doesn't provide for it yet");
    throw ThreadExit{c.r[3]};
}

// sys_ppu_thread_join(thread, uint64_t* value): waits for it to end.
void sys_ppu_thread_join(Cpu& c) {
    const uint32_t id = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[4]);
    if (out > UINT32_MAX - 7) {
        c.r[3] = kEfault;
        return;
    }
    if (id == current_thread()) {
        c.r[3] = kEdeadlk;
        return;
    }
    GuestThread host;
    uint64_t value = 0;
    {
        Blocking blocking;  // (declared first: the token is taken back after the lock is let go)
        std::unique_lock lock(g_mutex);
        const auto it = g_threads.find(id);
        if (it == g_threads.end()) {
            c.r[3] = kEsrch;
            return;
        }
        if (!it->second.joinable || it->second.joined) {
            c.r[3] = kEinval;
            return;
        }
        it->second.joined = true;
        if (!it->second.finished) blocking.release();
        wait_marked(g_finished, lock, [&] { return g_threads[id].finished; });
        value = g_threads[id].exit_value;
        host = std::move(g_threads[id].host);
        g_threads.erase(id);
    }
    if (host.joinable()) host.join();
    if (out) store64(out, value);
    c.r[3] = kOk;
}

// sys_ppu_thread_detach(thread): it will not be joined.
void sys_ppu_thread_detach(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_threads.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_threads.end()) {
        c.r[3] = kEsrch;
        return;
    }
    if (!it->second.joinable || it->second.joined) {
        c.r[3] = kEinval;
        return;
    }
    it->second.joinable = false;
    if (it->second.host.joinable()) it->second.host.detach();
    if (it->second.finished) g_threads.erase(it);
    c.r[3] = kOk;
}

// sys_ppu_thread_get_priority(thread, int* priority)
void sys_ppu_thread_get_priority(Cpu& c) {
    const auto out = static_cast<uint32_t>(c.r[4]);
    if (!out || out > UINT32_MAX - 3) {
        c.r[3] = kEfault;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const auto it = g_threads.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_threads.end()) {
        c.r[3] = kEsrch;
        return;
    }
    store32(out, static_cast<uint32_t>(it->second.priority));
    c.r[3] = kOk;
}

// sys_ppu_thread_set_priority(thread, priority): the scheduler's order changes at once; a thread of better priority
// waiting for a token gets it when this call returns (kernel.cpp's switch point).
void sys_ppu_thread_set_priority(Cpu& c) {
    const int32_t priority = static_cast<int32_t>(c.r[4]);
    if (priority < 0 || priority > kLowestPriority) {
        c.r[3] = kEinval;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const auto it = g_threads.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_threads.end()) {
        c.r[3] = kEsrch;
        return;
    }
    it->second.priority = priority;
    set_sched_priority(it->first, priority);
    c.r[3] = kOk;
}

// sys_ppu_thread_yield()
void sys_ppu_thread_yield(Cpu& c) {
    yield_core();
    c.r[3] = kOk;
}

constexpr NativeSystemCall kCalls[] = {
    {43, sys_ppu_thread_yield}, {44, sys_ppu_thread_join}, {45, sys_ppu_thread_detach}, {47, sys_ppu_thread_set_priority}, {48, sys_ppu_thread_get_priority},
};

constexpr NativeImport kImports[] = {
    {"sysPrxForUser", "sys_ppu_thread_create", sys_ppu_thread_create},
    {"sysPrxForUser", "sys_ppu_thread_exit", sys_ppu_thread_exit},
};

}  // namespace

void become_guest_thread(Cpu& c, uint32_t stack_size, int32_t priority) {
    uint32_t id, stack_top, tls;
    {
        const std::lock_guard lock(g_mutex);
        const uint32_t size = stack_bytes(stack_size);
        const StackSlot slot = take_stack(size);
        if (!slot.base) qilin::rt::fatal("no room for another thread's stack (%u bytes requested)", stack_size);
        tls = take_tls();
        stack_top = slot.base + size;
        id = g_next_id++;
        g_threads[id].priority = priority;
        t_callback_stack = slot, t_callback_id = id, t_callback_tls = tls;
    }
    set_current_thread(id);
    bind_sched_thread(new_sched_thread(id, priority));  // (it holds a token only while it runs the game's code: call_descriptor)
    c.mem = guest_memory();
    c.hooks = &guest_hooks();
    c.r[1] = stack_top - 0x80;
    c.r[13] = tls + 0x7000u;
    set_current_cpu(&c);
}

void leave_guest_thread() {
    if (!t_callback_id) return;
    set_current_cpu(nullptr);
    end_sched_thread();
    set_current_thread(0);
    const std::lock_guard lock(g_mutex);
    g_free_stacks.push_back(t_callback_stack);
    g_free_tls.push_back(t_callback_tls);
    g_threads.erase(t_callback_id);
    t_callback_stack = {}, t_callback_id = 0, t_callback_tls = 0;
}

void call_descriptor(Cpu& c, uint32_t descriptor) {
    // The game's code runs on a token; a host thread of the runtime's (a handler's) takes one for the call and gives it back after.
    struct TokenForCall {  // (not Hold: that is kernel_sched's, and GCC's -Wshadow refuses the local name)
        bool taken = !holds_core();
        TokenForCall() { take_core(); }
        ~TokenForCall() {
            if (taken) give_up_core();
        }
    } token;
    c.r[2] = load32(descriptor + 4);
    c.lr = kReturnToHost;
    call_guest(c, load32(descriptor));
}

void add_thread(uint32_t id, int32_t priority) {
    {
        const std::lock_guard lock(g_mutex);
        g_threads[id].priority = priority;
    }
    // The calling host thread is that thread (the first: machine.cpp), and runs the game's code from here on.
    bind_sched_thread(new_sched_thread(id, priority));
    take_core();
}

std::span<const NativeSystemCall> thread_system_calls() { return kCalls; }
std::span<const NativeImport> thread_imports() { return kImports; }

}  // namespace rr7

