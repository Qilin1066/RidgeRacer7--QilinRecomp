// SPU threads and SPURS tasks (spu.cpp) with no game: guest memory, the lifted programs and SPURS's side stood in.
//
// Two made-up SPU programs, written as lifted code is (a function the runtime calls, reaching the system through the
// hooks), check what a thread is started with: its program's segments in a local store that is otherwise all zeroes
// (also when the store was used before, and dirtied, by an earlier thread), its arguments, the SPURS kernel's data; and
// what it can do: memory transfers (single and by list), the atomic line pair, the mailboxes, ending. `spu_test tasks`
// starts tasks one after another, many at once and from tasks; `spu_test group` runs a thread group twice; `spu_test bench` reports
// what a task's start and end cost.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <signal.h>
#include <unistd.h>
#endif

#include "events.hpp"
#include "guest_thread.hpp"
#include "kernel.hpp"
#include "pause.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/spu.hpp"
#include "trace.hpp"

namespace {

using namespace std::chrono_literals;
using qilin::rt::Spu;
using rr7::Cpu;

std::vector<uint8_t> memory(1u << 20);
std::atomic<int> failures{0};
thread_local std::promise<void>* join_waiting = nullptr;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures.fetch_add(1);
    }
}
[[noreturn]] void finish() {
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(failures.load() == 0 ? 0 : 1);  // (the runtime's task threads are still waiting for work)
}

void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (24 - 8 * i));
}
void put16(std::vector<uint8_t>& b, size_t at, uint16_t v) { b[at] = static_cast<uint8_t>(v >> 8), b[at + 1] = static_cast<uint8_t>(v); }
uint32_t be32(const uint8_t* p) { return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3]; }
// The local store is in the host's word order (qilin/rt/spu.hpp): its bytes and words as the SPU sees them.
using qilin::rt::spu::ls_index;
uint32_t get32(const uint8_t* ls, uint32_t at) { return qilin::rt::spu::ls_word(ls, at); }
bool same(const uint8_t* ls, uint32_t at, const uint8_t* bytes, uint32_t n) {
    std::vector<uint8_t> seen(n);
    qilin::rt::spu::ls_read(ls, at, seen.data(), n);
    return std::memcmp(seen.data(), bytes, n) == 0;
}

// An SPU program: code at 0x3000 (the bytes 0..255, standing for code: only their place in the local store is looked at),
// data at 0x4000 (16 bytes in the file, 0x1000 in memory: the rest zeroes), a name note, the sections. Laid out as the
// SPU's linker does, section headers last.
constexpr uint32_t kCodeAt = 0x3000, kCodeBytes = 256, kDataAt = 0x4000, kDataFile = 16, kDataMemory = 0x1000;
std::vector<uint8_t> make_program(std::string_view name) {
    const uint32_t code = 0x100, data = code + kCodeBytes, note = data + kDataFile, names = note + 0x40, sections = names + 0x40;
    const std::string_view strings("\0.text\0.note.spu_name\0.shstrtab\0.data\0", 37);
    std::vector<uint8_t> b(sections + 5 * 40);
    const uint8_t ident[7] = {0x7f, 'E', 'L', 'F', 1, 2, 1};
    std::memcpy(b.data(), ident, 7);
    put16(b, 16, 2), put16(b, 18, 23), put32(b, 20, 1), put32(b, 24, kCodeAt), put32(b, 28, 52), put32(b, 32, sections);
    put16(b, 40, 52), put16(b, 42, 32), put16(b, 44, 3), put16(b, 46, 40), put16(b, 48, 5), put16(b, 50, 3);
    const auto segment = [&](size_t i, uint32_t type, uint32_t offset, uint32_t address, uint32_t file, uint32_t in_memory, uint32_t flags) {
        const size_t at = 52 + i * 32;
        put32(b, at, type), put32(b, at + 4, offset), put32(b, at + 8, address), put32(b, at + 16, file), put32(b, at + 20, in_memory), put32(b, at + 24, flags);
    };
    segment(0, 1, code, kCodeAt, kCodeBytes, kCodeBytes, 5);
    segment(1, 1, data, kDataAt, kDataFile, kDataMemory, 6);
    segment(2, 4, note, 0, 0x40, 0, 4);
    for (uint32_t i = 0; i < kCodeBytes; ++i) b[code + i] = static_cast<uint8_t>(i);
    for (uint32_t i = 0; i < kDataFile; ++i) b[data + i] = static_cast<uint8_t>(0xd0 + i);
    put32(b, note, 8), put32(b, note + 4, static_cast<uint32_t>(name.size() + 1)), put32(b, note + 8, 1);
    std::memcpy(b.data() + note + 12, "SPUNAME", 7);
    std::memcpy(b.data() + note + 20, name.data(), name.size());
    std::memcpy(b.data() + names, strings.data(), strings.size());
    const auto section = [&](size_t i, uint32_t name_at, uint32_t type, uint32_t flags, uint32_t address, uint32_t offset, uint32_t size) {
        const size_t at = sections + i * 40;
        put32(b, at, name_at), put32(b, at + 4, type), put32(b, at + 8, flags), put32(b, at + 12, address), put32(b, at + 16, offset), put32(b, at + 20, size);
    };
    section(1, 1, 1, 6, kCodeAt, code, kCodeBytes);
    section(2, 7, 7, 0, 0, note, 0x40);
    section(3, 22, 3, 0, 0, names, static_cast<uint32_t>(strings.size()));
    section(4, 32, 1, 3, kDataAt, data, kDataFile);
    return b;
}

// Where things are in the stand-in guest memory.
constexpr uint32_t kWaitProgram = 0xB0000;
constexpr uint32_t kTaskProgram = 0x40000, kGroupProgram = 0x80000, kChainProgram = 0x90000, kSparseProgram = 0xA0000;
constexpr uint32_t kSource = 0x8000, kTarget = 0x9000, kLine = 0xA000, kListTarget = 0xB000, kSpurs = 0xC000, kTaskset = 0xC100;

uint32_t rdch(Spu& s, uint32_t channel) { return s.hooks->read_channel(s, channel, 0x3000); }
// (As lifted code does it: a transfer's parts are fields.)
void wrch(Spu& s, uint32_t channel, uint32_t value) {
    if (qilin::rt::spu::transfer_part(channel)) s.transfer[channel - 16] = value;
    else s.hooks->write_channel(s, channel, value, 0x3000);
}
void dma(Spu& s, uint32_t ls, uint32_t ea, uint32_t size, uint32_t command) {
    wrch(s, 16, ls), wrch(s, 17, 0), wrch(s, 18, ea), wrch(s, 19, size), wrch(s, 20, 1), wrch(s, 21, command);
}

// What a new thread's local store must be: the segments, zeroes everywhere else.
bool fresh(const Spu& s) {
    for (uint32_t i = 0; i < kCodeBytes; ++i)
        if (s.ls[ls_index(kCodeAt + i)] != i) return false;
    for (uint32_t i = 0; i < kDataFile; ++i)
        if (s.ls[ls_index(kDataAt + i)] != 0xd0 + i) return false;
    const auto zero = [&](uint32_t from, uint32_t to) { return std::all_of(s.ls + from, s.ls + to, [](uint8_t b) { return b == 0; }); };
    // (Below 0x3000 a task's kernel data is: checked apart.)
    return zero(0x3000 + kCodeBytes, kDataAt) && zero(kDataAt + kDataFile, qilin::rt::kSpuLocalStore) && zero(0, 0x1c0);
}

std::mutex seen_mutex;
std::set<std::thread::id> hosts;  // the host threads tasks have run on

// The task: checks what it was started with, moves memory about, dirties its whole local store, and ends.
void task_program(Spu& s, uint32_t target, uint32_t) {
    {
        const std::lock_guard lock(seen_mutex);
        hosts.insert(std::this_thread::get_id());
    }
    check(target == kCodeAt, "a task starts at its entry");
    check(fresh(s), "a task's local store holds its program and zeroes");
    check(s.r[3].w[0] == 0x11111111u && s.r[3].w[3] == 0x44444444u && s.r[4].w[0] == 0 && s.r[4].w[1] == 0x5555u, "a task's $3 and $4");
    check(get32(s.ls, 0x1c4) == kSpurs && get32(s.ls, 0x2fb8) == 0x2d00 && get32(s.ls, 0x2d00 + 196) == 0x2e00 && get32(s.ls, 0x2d00 + 188) == kTaskset,
          "the SPURS kernel's data in a task's local store");
    // A get and a put.
    // Older generated builds pass the DMA fields through write_channel.
    s.hooks->write_channel(s, 16, 0x5000, 0x3000);
    s.hooks->write_channel(s, 17, 0, 0x3000);
    s.hooks->write_channel(s, 18, kSource, 0x3000);
    s.hooks->write_channel(s, 19, 32, 0x3000);
    s.hooks->write_channel(s, 20, 1, 0x3000);
    s.hooks->write_channel(s, 21, 0x40, 0x3000);
    check(same(s.ls, 0x5000, memory.data() + kSource, 32), "a get");
    for (uint32_t i = 0; i < 32; ++i) s.ls[ls_index(0x6000 + i)] = static_cast<uint8_t>(0x80 + i);
    dma(s, 0x6000, kTarget, 32, 0x20);
    check(memory[kTarget] == 0x80 && memory[kTarget + 31] == 0x80 + 31, "a put");
    // A list: 8 bytes from kSource + 4, then 20 from kSource + 0x23, each to where its address's low four bits put it.
    const uint32_t list = 0x7000;
    const uint32_t elements[4] = {8, kSource + 4, 20, kSource + 0x23};
    for (uint32_t i = 0; i < 4; ++i)
        for (uint32_t k = 0; k < 4; ++k) s.ls[ls_index(list + 4 * i + k)] = static_cast<uint8_t>(elements[i] >> (24 - 8 * k));
    dma(s, 0x8000, list, 16, 0x44);
    check(same(s.ls, 0x8004, memory.data() + kSource + 4, 8) && same(s.ls, 0x8013, memory.data() + kSource + 0x23, 20), "a get by a list");
    // And back by a list, elsewhere.
    const uint32_t back[4] = {8, kListTarget + 4, 20, kListTarget + 0x23};
    for (uint32_t i = 0; i < 4; ++i)
        for (uint32_t k = 0; k < 4; ++k) s.ls[ls_index(list + 4 * i + k)] = static_cast<uint8_t>(back[i] >> (24 - 8 * k));
    dma(s, 0x8000, list, 16, 0x24);
    check(std::memcmp(memory.data() + kListTarget + 4, memory.data() + kSource + 4, 8) == 0 &&
              std::memcmp(memory.data() + kListTarget + 0x23, memory.data() + kSource + 0x23, 20) == 0,
          "a put by a list");
    // The atomic pair: a counter in the line's first word, raised by one; a put with no reservation fails.
    for (;;) {
        dma(s, 0x9000, kLine, 128, 0xD0);
        check(rdch(s, 27) == 4, "the line is reserved");
        const uint32_t count = get32(s.ls, 0x9000) + 1;
        for (int k = 0; k < 4; ++k) s.ls[ls_index(0x9000 + k)] = static_cast<uint8_t>(count >> (24 - 8 * k));
        dma(s, 0x9000, kLine, 128, 0xB4);
        if (rdch(s, 27) == 0) break;
    }
    dma(s, 0x9000, kLine, 128, 0xB4);
    check(rdch(s, 27) == 1, "a conditional put with no reservation fails");
    // Dirty everything, for the next task given this local store.
    std::memset(s.ls, 0xAA, qilin::rt::kSpuLocalStore);
    // The kernel's call 0: the task ends.
    s.r[3] = {{0, 0, 0, 0}};
    s.hooks->native_call(s, 0x2e00, 0x3100);
    check(false, "a task goes on after the kernel's call to end it");
}

// A task that writes one place, by $3's first word, and a transfer's worth of another: its memory is all zeroes but for its
// program, whatever those before it wrote (LocalStore, in spu.cpp, has blocks that are read-only until written).
void sparse_program(Spu& s, uint32_t, uint32_t) {
    check(fresh(s), "a task's local store holds its program and zeroes, whichever parts the last wrote");
    const uint32_t at = s.r[3].w[0];
    s.ls[ls_index(at)] = 0x77;
    dma(s, at ^ 0x20000, kSource, 128, 0x40);
    check(s.ls[ls_index(at)] == 0x77 && same(s.ls, at ^ 0x20000, memory.data() + kSource, 128), "a write to a part of a local store no task had written");
    s.r[3] = {{0, 0, 0, 0}};
    s.hooks->native_call(s, 0x2e00, 0x3100);
}

// Tasks that start tasks, as the effects' do: $3 holds how many more there are to start, one by the other, and what this
// one does once it has started its own. Each notes the host thread it ran on, by the number left.
enum class Then : uint32_t { end, transfer, count };  // (all but the first until the one it started is under way)
constexpr uint32_t kLongestChain = 16;
std::array<std::atomic<std::thread::id>, kLongestChain + 1> chain_hosts{};
void chain_program(Spu& s, uint32_t, uint32_t) {
    const uint32_t left = s.r[3].w[0];
    const Then then{s.r[3].w[1]};
    chain_hosts[left] = std::this_thread::get_id();
    if (left) {
        rr7::start_spu_task({.image = kChainProgram, .spurs = kSpurs, .taskset = kTaskset, .workload = 2, .id = left - 1, .r3 = {left - 1, s.r[3].w[1], 0, 0}});
        const auto started = [&] { return chain_hosts[left - 1].load() != std::thread::id{}; };
        while (then == Then::transfer && !started()) dma(s, 0x9000, kLine, 128, 0xD0);
        while (then == Then::count && !started()) s.hooks->channel_count(s, 29, 0x3100);
        if (then == Then::end) check(!started(), "a task's successor waits for it to end");
    }
    s.r[3] = {{0, 0, 0, 0}};
    s.hooks->native_call(s, 0x2e00, 0x3100);
}

// Tasks that wait for a signal of SPURS's, all sent at once by one of them ($3's first word not 0).
std::mutex signal_mutex;
std::condition_variable signal_changed;
bool signalled = false;
uint32_t waiting_for_signal = 0;
std::atomic<const char*> waits_in{nullptr};  // (thread_waits_in's last)
std::string waited_in;                       // (the signal's waits: with signal_mutex)
void wait_program(Spu& s, uint32_t, uint32_t) {
    if (s.r[3].w[0]) {
        const std::lock_guard lock(signal_mutex);
        signalled = true;
        signal_changed.notify_all();
    } else {
        s.r[3] = {{2, 0, 0, 0}};
        s.hooks->native_call(s, 0x2e00, 0x3100);
    }
    s.r[3] = {{0, 0, 0, 0}};
    s.hooks->native_call(s, 0x2e00, 0x3100);
}

// The group's thread: takes a word from its mailbox and ends with it plus one, after dirtying its memory: the first time
// as the thread's exit, the second as the group's.
struct MailboxTest {
    unsigned operation;
    std::promise<void> ready{};
};
std::atomic<MailboxTest*> mailbox_test{nullptr};

void group_program(Spu& s, uint32_t, uint32_t) {
    check(fresh(s), "a group thread's local store holds its program and zeroes");
    check(s.r[3].w[0] == 0 && s.r[3].w[1] == 7 && s.r[6].w[1] == 10, "a group thread's arguments");
    if (const auto test = mailbox_test.exchange(nullptr)) {
        test->ready.get_future().wait();
        if (test->operation == 0) {
            check(s.hooks->channel_count(s, 29, 0x3100) == 4, "the incoming mailbox holds at most four words");
            check(rdch(s, 29) == 1 && rdch(s, 29) == 2 && rdch(s, 29) == 3, "a full mailbox keeps the three oldest words");
        } else {
            if (test->operation == 1) wrch(s, 30, 0);
            else s.hooks->stop(s, 0x110, 0x3100);
            check(s.hooks->channel_count(s, 29, 0x3100) == 1, "a busy event operation leaves only its status in the mailbox");
        }
    }
    const uint32_t word = rdch(s, 29);
    std::memset(s.ls + 0x10000, 0x55, 0x30000);
    wrch(s, 28, word + 1);
    s.hooks->stop(s, word == 41 ? 0x102 : 0x101, 0x3104);  // (the thread's end, then the group's)
    check(false, "a thread goes on after stop 0x101 or 0x102");
}

const qilin::rt::LiftedSpuProgram programs[] = {
    {kTaskProgram, 0, kCodeAt, task_program},
    {kChainProgram, 0, kCodeAt, chain_program},
    {kGroupProgram, 0, kCodeAt, group_program},
    {kSparseProgram, 0, kCodeAt, sparse_program},
    {kWaitProgram, 0, kCodeAt, wait_program},
};

// SPURS's side: tasks' ends counted.
std::mutex exits_mutex;
std::condition_variable exits_changed;
uint32_t exits = 0;
void wait_exits(uint32_t n) {
    std::unique_lock lock(exits_mutex);
    if (!exits_changed.wait_for(lock, 10s, [&] { return exits >= n; })) {
        check(false, "tasks didn't end");
        finish();
    }
}

rr7::SpuTaskSetup setup(uint32_t id) {
    return {.image = kTaskProgram, .spurs = kSpurs, .taskset = kTaskset, .workload = 2, .id = id, .r3 = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u},
            .r4 = {0, 0x5555u, 0, 0}};
}

void tasks() {
    // First of all, each a block further on, and across two at the end.
    for (uint32_t i = 0; i < 12; ++i) {
        const uint32_t at = i < 10 ? 0x8000 + i * 0x4000 : 0x13fc0;
        rr7::start_spu_task({.image = kSparseProgram, .spurs = kSpurs, .taskset = kTaskset, .workload = 2, .id = i, .r3 = {at, 0, 0, 0}});
        wait_exits(i + 1);
    }
    for (uint32_t i = 0; i < 12; ++i) rr7::start_spu_task({.image = kSparseProgram, .spurs = kSpurs, .taskset = kTaskset, .workload = 2, .id = i, .r3 = {0x8000 + i * 0x4000, 0, 0, 0}});
    wait_exits(24);
    {
        const std::lock_guard lock(exits_mutex);
        exits = 0;
    }
    rr7::forbid_spu_transfers(kSource + 0x40, 0x10, "fixture state");
    auto invalid = setup(0);
    invalid.image = 0x30000;
    check(!rr7::start_spu_task(invalid), "a task whose executable is missing cannot start");
    const auto unlifted = make_program("unlifted");
    std::memcpy(memory.data() + invalid.image, unlifted.data(), unlifted.size());
    check(!rr7::start_spu_task(invalid), "a task without lifted code cannot start");
    // One after another: each must find its local store fresh, though the last dirtied it.
    for (uint32_t i = 0; i < 40; ++i) {
        rr7::start_spu_task(setup(i % 32));
        wait_exits(i + 1);
        std::this_thread::sleep_for(1ms);  // (for its host thread to be waiting for work again)
    }
    {
        const std::lock_guard lock(seen_mutex);
        check(hosts.size() <= 20, "host threads are kept for the next task");
    }
    // Many at once, with the system giving no more threads: those there are take them all.
    rr7::refuse_guest_threads(1000);
    for (uint32_t i = 0; i < 24; ++i) rr7::start_spu_task(setup(i));
    wait_exits(64);
    rr7::refuse_guest_threads(0);
    check(be32(memory.data() + kLine) == 64, "every task's atomic increment counted once");
    // Each started by the one before: on its host thread, if that one ends; on another, if it could be waiting for it.
    uint32_t ended = 64;
    for (const Then then : {Then::end, Then::transfer, Then::count}) {
        for (auto& host : chain_hosts) host = std::thread::id{};
        rr7::start_spu_task({.image = kChainProgram, .spurs = kSpurs, .taskset = kTaskset, .workload = 2, .id = 0, .r3 = {kLongestChain, static_cast<uint32_t>(then), 0, 0}});
        wait_exits(ended += kLongestChain + 1);
        for (uint32_t i = 0; i < kLongestChain; ++i)
            check((chain_hosts[i].load() == chain_hosts[i + 1].load()) == (then == Then::end), "a task's successor has its host thread if it ends, another if it waits");
    }
}

// Every thread there is waits for what a task without one is to send, and the system refuses more: for a while (the keeper
// asks again), or for good (the game stops, saying why). Nobody asked again, and it stood still without a word.
void refused(bool for_good) {
    const auto wait_task = [](uint32_t id, uint32_t sends) {
        rr7::start_spu_task({.image = kWaitProgram, .spurs = kSpurs, .taskset = kTaskset, .workload = 2, .id = id, .r3 = {sends, 0, 0, 0}});
    };
    for (uint32_t i = 0; i < 8; ++i) wait_task(i, 0);
    {
        std::unique_lock lock(signal_mutex);
        check(signal_changed.wait_for(lock, 10s, [] { return waiting_for_signal == 8; }), "eight tasks wait, each on its thread");
        check(waited_in == "its SPURS signal", "the list says what a task waits for");
    }
    rr7::refuse_guest_threads(for_good ? 1'000'000 : 5);
    wait_task(8, 1);
    if (for_good) std::this_thread::sleep_for(50s);  // (the stop ends the process, after 18 s, or 30 where a Mac sleeps longer than asked)
    wait_exits(9);
}

void syscall(uint32_t number, Cpu& c) {
    for (const auto& call : rr7::spu_system_calls())
        if (call.number == number) return call.handler(c);
    check(false, "an SPU system call is missing");
}

void group() {
    Cpu c;
    const auto import_image = [&](uint32_t image, uint32_t file) {
        c.r[3] = image, c.r[4] = file;
        for (const auto& entry : rr7::spu_imports()) {
            if (std::string_view(entry.name) != "sys_spu_image_import") continue;
            entry.handler(c);
            return c.r[3];
        }
        check(false, "missing SPU image import");
        return uint64_t{0};
    };
    rr7::store32(0x2200, 0xfeedu);
    check(import_image(0x2200, 0x30000) == 0x80010007u && rr7::load32(0x2200) == 0xfeedu,
          "an invalid imported SPU executable leaves the descriptor untouched");
    check(import_image(UINT32_MAX - 7, kGroupProgram) == rr7::kEfault,
          "an imported image needs a complete output descriptor");
    // The group: one thread, priority 100, its attribute's name "g".
    rr7::store32(0x2000, 2), rr7::store32(0x2004, 0x2100), rr7::store32(0x2008, 0);
    std::memcpy(memory.data() + 0x2100, "g", 2);
    c.r[3] = 0x2010, c.r[4] = 1, c.r[5] = 100, c.r[6] = 0x2000;
    syscall(170, c);
    check(c.r[3] == rr7::kOk, "a group is made");
    const uint32_t group_id = rr7::load32(0x2010);
    for (uint32_t i = 0; i < 4; ++i) rr7::store64(0x2300 + 8 * i, 7 + i);
    rr7::store32(0x2208, 0x30000);
    c.r[3] = 0x2014, c.r[4] = group_id, c.r[5] = 1, c.r[6] = 0x2200, c.r[7] = 0, c.r[8] = 0x2300;
    syscall(172, c);
    check(c.r[3] == rr7::kEinval, "an invalid image cannot reserve a thread in the group");
    check(import_image(0x2200, kGroupProgram) == rr7::kOk, "import the group's SPU executable");
    c.r[3] = 0x2014, c.r[4] = group_id, c.r[5] = 1, c.r[6] = 0x2200, c.r[7] = 0, c.r[8] = 0x2300;
    syscall(172, c);
    check(c.r[3] == rr7::kOk, "a thread is made");
    const uint32_t thread_id = rr7::load32(0x2014);
    const auto bind = [&](uint32_t queue, uint32_t number) {
        c.r[3] = thread_id, c.r[4] = queue, c.r[5] = number;
        syscall(193, c);
        return c.r[3];
    };
    const auto unbind = [&](uint32_t number) {
        c.r[3] = thread_id, c.r[4] = number;
        syscall(194, c);
        return c.r[3];
    };
    check(bind(0, 7) == rr7::kEsrch, "binding a missing queue fails");
    check(bind(1, 7) == rr7::kEinval, "a PPU queue cannot be bound to an SPU thread");
    check(bind(2, 7) == rr7::kOk && bind(2, 8) == rr7::kEbusy && bind(3, 7) == rr7::kEbusy, "queue IDs and numbers are unique within a thread");
    check(unbind(8) == rr7::kEsrch && unbind(7) == rr7::kOk, "unbind only removes an existing slot");
    for (uint32_t i = 0; i < 32; ++i) check(bind(i + 2, i) == rr7::kOk, "a queue slot is available");
    check(bind(34, 32) == rr7::kEagain && unbind(3) == rr7::kOk && bind(34, 32) == rr7::kOk, "a released slot can be used after capacity is reached");
    for (uint32_t run = 0; run < 2; ++run) {
        c.r[3] = group_id;
        syscall(173, c);
        check(c.r[3] == rr7::kOk, "the group starts");
        c.r[3] = thread_id, c.r[4] = 0, c.r[5] = UINT32_MAX - 3, c.r[6] = 4;
        syscall(182, c);
        check(c.r[3] == rr7::kEfault, "a local-store read requires room for the full result");
        c.r[3] = group_id, c.r[4] = UINT32_MAX - 1, c.r[5] = 0;
        syscall(178, c);
        check(c.r[3] == rr7::kEfault, "a group join rejects an incomplete output without blocking");
        for (const auto until = std::chrono::steady_clock::now() + 5s; !waits_in.load() && std::chrono::steady_clock::now() < until;) std::this_thread::sleep_for(1ms);
        check(waits_in.load() && std::string_view(waits_in.load()) == "its mailbox, which the game writes", "the list says what a thread waits for");
        c.r[3] = thread_id, c.r[4] = 41 + run;
        syscall(190, c);
        check(c.r[3] == rr7::kOk, "a word to the thread's mailbox");
        c.r[3] = group_id, c.r[4] = 0x2400, c.r[5] = 0x2404;
        syscall(178, c);
        // Its one thread's exit (2: every thread exited), then the group's (1) with the status the thread gave.
        check(c.r[3] == rr7::kOk && rr7::load32(0x2400) == 2 - run && rr7::load32(0x2404) == (run ? 43u : 0u), "the group ends as its thread ended it");
    }
    const auto start = [&] {
        c.r[3] = group_id;
        syscall(173, c);
        check(c.r[3] == rr7::kOk, "the joined group can restart");
    };
    const auto send_word = [&](uint32_t word) {
        c.r[3] = thread_id, c.r[4] = word;
        syscall(190, c);
        check(c.r[3] == rr7::kOk, "a mailbox word is accepted");
    };
    const auto join = [&] {
        c.r[3] = group_id, c.r[4] = 0, c.r[5] = 0;
        syscall(178, c);
        check(c.r[3] == rr7::kOk, "the group ends");
    };
    for (unsigned operation = 0; operation < 3; ++operation) {
        MailboxTest mailbox{operation};
        mailbox_test = &mailbox;
        start();
        const unsigned writes = operation == 0 ? 5 : 2;
        for (unsigned word = 1; word <= writes; ++word) send_word(word);
        mailbox.ready.set_value();
        c.r[3] = group_id, c.r[4] = 0x2400, c.r[5] = 0x2404;
        syscall(178, c);
        if (operation == 0) {
            check(c.r[3] == rr7::kOk && rr7::load32(0x2404) == 6, "a write to a full mailbox replaces its newest word");
        } else {
            check(c.r[3] == rr7::kOk && rr7::load32(0x2404) == rr7::kEbusy + 1,
                  "event send and receive report BUSY when their answer would collide with pending mail");
        }
    }
    for (int i = 0; i < 32; ++i) {
        start();
        std::promise<void> waiting;
        std::thread observer([&] {
            join_waiting = &waiting;
            Cpu caller;
            caller.r[3] = group_id, caller.r[4] = 0x2400, caller.r[5] = 0x2404;
            syscall(178, caller);
            check(caller.r[3] == rr7::kOk && rr7::load32(0x2400) == 1 && rr7::load32(0x2404) == 43,
                  "a waiter observes the run it joined even when the group restarts");
        });
        waiting.get_future().wait();
        send_word(42);
        join();
        start();
        send_word(41);
        join();
        observer.join();
    }
    c.r[3] = group_id;
    syscall(171, c);
    check(c.r[3] == rr7::kOk, "the group is destroyed");

    c.r[3] = 0x2010, c.r[4] = 2, c.r[5] = 100, c.r[6] = 0x2000;
    syscall(170, c);
    check(c.r[3] == rr7::kOk, "a two-thread group is made");
    const uint32_t partial = rr7::load32(0x2010);
    for (const auto expected : {rr7::kOk, rr7::kEbusy}) {
        c.r[3] = 0x2014, c.r[4] = partial, c.r[5] = 1, c.r[6] = 0x2200, c.r[7] = 0, c.r[8] = 0x2300;
        syscall(172, c);
        check(c.r[3] == expected, "a thread number can only be initialized once per group");
    }
    c.r[3] = partial;
    syscall(173, c);
    check(c.r[3] == rr7::kEstat, "a group cannot start with missing threads");
    c.r[3] = partial;
    syscall(171, c);
    check(c.r[3] == rr7::kOk, "an incomplete group can be destroyed");
}

void bench() {
    using Clock = std::chrono::steady_clock;
    constexpr uint32_t kRuns = 2000;
    Clock::duration starting{};
    const Clock::time_point start = Clock::now();
    for (uint32_t i = 0; i < kRuns; ++i) {
        const auto task = setup(i % 32);
        const Clock::time_point before = Clock::now();
        rr7::start_spu_task(task);
        starting += Clock::now() - before;
        wait_exits(i + 1);
    }
    const double us = std::chrono::duration<double, std::micro>(Clock::now() - start).count() / kRuns;
    const double start_us = std::chrono::duration<double, std::micro>(starting).count() / kRuns;
    std::printf("a task started and ended: %.1f us each (%.1f us of it in start_spu_task), on %zu host threads\n", us, start_us, hosts.size());
}

}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t address) { return be32(memory.data() + address); }
uint64_t load64(uint32_t address) { return (uint64_t{load32(address)} << 32) | load32(address + 4); }
void store32(uint32_t address, uint32_t value) {
    for (int i = 0; i < 4; ++i) memory[address + static_cast<uint32_t>(i)] = static_cast<uint8_t>(value >> (24 - 8 * i));
}
void store64(uint32_t address, uint64_t value) { store32(address, static_cast<uint32_t>(value >> 32)), store32(address + 4, static_cast<uint32_t>(value)); }
void set_current_thread(uint32_t, const char*) {}
void thread_waits_in(const char* what) { waits_in = what; }
bool pause_requested() { return false; }
std::span<const qilin::rt::LiftedSpuProgram> spu_programs() { return programs; }
uint64_t send_event(uint32_t, const Event&) { return kOk; }
uint64_t receive_event(uint32_t, Event&) { return kEinval; }
bool event_queue_exists(uint32_t) { return true; }
uint32_t event_queue_type(uint32_t queue) {
    if (!queue) return 0;
    return queue == 1 ? kEventQueuePpu : kEventQueueSpu;
}
uint32_t spurs_port_queue(uint32_t, uint32_t) { return 0; }
void spurs_task_exited(const SpuTaskSetup&, uint32_t status) {
    check(status == 0, "a task ends with status 0");
    const std::lock_guard lock(exits_mutex);
    ++exits;
    exits_changed.notify_all();
}
void spurs_task_wait_signal(const SpuTaskSetup&) {
    std::unique_lock lock(signal_mutex);
    const char* const what = waits_in;
    waited_in = what ? what : "";
    ++waiting_for_signal;
    signal_changed.notify_all();
    signal_changed.wait(lock, [] { return signalled; });
}
// The scheduler (kernel_sched.cpp): the test's threads hold no core token.
bool holds_core() {
    if (join_waiting) std::exchange(join_waiting, nullptr)->set_value();
    return false;
}
void give_up_core() {}
void take_core() {}
// (The waits' marks and records, which the test doesn't look at.)
thread_local std::atomic<uint8_t>* t_wait_mark = nullptr;
std::atomic<WaitHook> g_wait_hook{nullptr};
int64_t wait_clock_ns() { return 0; }
uint32_t trace::name(const char*) { return 1; }
}  // namespace rr7

namespace qilin::rt {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    std::fputs("unexpected fatal: ", stderr);
    std::vfprintf(stderr, format, arguments);
    std::fputs("\n", stderr);
    va_end(arguments);
    std::_Exit(2);
}
}  // namespace qilin::rt

namespace rr7 {
bool faults_handled() { return true; }
uint32_t guest_page_size() {
#if defined(_WIN32)
    return 0x1000;
#else
    return static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
#endif
}
}  // namespace rr7

// As fault.cpp's handlers do: a write to a read-only part of a local store is made again once the part is opened.
static void handle_faults() {
#if defined(_WIN32)
    AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* info) -> LONG {
        const EXCEPTION_RECORD& record = *info->ExceptionRecord;
        const bool write = record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2 && record.ExceptionInformation[0] == 1;
        return write && rr7::spu_store_fault(static_cast<uintptr_t>(record.ExceptionInformation[1])) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    });
#else
    struct sigaction action {};
    action.sa_sigaction = [](int signal, siginfo_t* info, void*) {
        if (!rr7::spu_store_fault(reinterpret_cast<uintptr_t>(info->si_addr))) std::signal(signal, SIG_DFL);
    };
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, nullptr), sigaction(SIGBUS, &action, nullptr);
#endif
}

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fputs("spu_test tasks | group | bench\n", stderr);
        return 2;
    }
    const auto place = [](uint32_t at, const std::vector<uint8_t>& program) { std::memcpy(memory.data() + at, program.data(), program.size()); };
    place(kTaskProgram, make_program("Task_r.elf"));
    place(kGroupProgram, make_program("Group_r.elf"));
    place(kChainProgram, make_program("Chain_r.elf"));
    place(kSparseProgram, make_program("Sparse_r.elf"));
    place(kWaitProgram, make_program("Wait_r.elf"));
    handle_faults();
    for (uint32_t i = 0; i < 0x100; ++i) memory[kSource + i] = static_cast<uint8_t>(i * 7 + 3);
    const std::string mode = argv[1];
    if (mode == "tasks") tasks();
    else if (mode == "group") group();
    else if (mode == "refused") refused(false);
    else if (mode == "no-threads") refused(true);
    else if (mode == "bench") bench();
    else check(false, "an unknown test");
    if (failures.load() == 0) std::puts("SPU threads and tasks: passed");
    finish();
}
