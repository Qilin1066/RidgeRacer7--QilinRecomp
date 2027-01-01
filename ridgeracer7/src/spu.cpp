// SPU threads: the system's own way of running an SPU program (system
// calls 169 to 194, and sysPrxForUser's sys_spu_image_import).
//
// A game hands the system an SPU program (an ELF file in its own memory),
// makes a group of threads, gives each thread a program and four
// arguments, and starts the group. Each thread then runs its program in an
// SPU's 256 KiB of memory until it exits, and the game joins the group.
//
// Here a thread is a host thread running the program's lifted code
// (`qilin lift` lifts each of the game's 42 programs; the one to run is
// found by where its ELF file lies in the game's memory, and a program that
// was not lifted stops the game). What an SPU program can do beyond its own
// memory, it does through channels and the stop instruction, which arrive
// here as hooks:
//
//   - memory transfers (channels 16 to 24): get and put between the SPU's
//     memory and the game's, done at once when commanded, so every tag is
//     always complete; and the atomic pair (get a 128-byte line with a
//     reservation, put it back only if nobody changed it), which is done by
//     comparing: *a put succeeds if the line still holds what was read*,
//     which is how a lost reservation shows in everything but a change back
//     to the same bytes;
//   - mailboxes (28 to 30): a word in from the game (channel 29), a word
//     out (28), and the "interrupt" word (30) by which a thread sends the
//     game's event queues an event;
//   - stops: 0x101 ends the group, 0x102 ends the thread, 0x110 waits for an
//     event from a queue bound to the thread.
//
// **Not as a console does it, and to be kept in mind:** SPU threads run
// freely, each on a host thread, with no priorities (the scheduler is to
// come).
//
// What a start costs is kept small, since a SPURS frame starts many tasks:
// each ELF file is parsed once (and checked against its headers at every
// use), local stores are kept zeroed between threads, a task's host thread
// is kept for the next task when it ends, and a task that starts another
// as it ends hands it its own (TaskHosts).
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstring>
#include <deque>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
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
#include <sys/mman.h>
#endif

#include "disturb.hpp"
#include "events.hpp"
#include "guest_thread.hpp"
#include "kernel.hpp"
#include "machine.hpp"
#include "pause.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"
#include "qilin/rt/thread_name.hpp"
#include "qilin/rt/spu.hpp"
#include "qilin/rt/spu_fp.hpp"
#include "spu_image.hpp"
#include "trace.hpp"

namespace rr7 {

namespace {

// SPURS tasks' times (spu_report): starting them; running them is counted by program (Program).
using Clock = std::chrono::steady_clock;
uint64_t since_ns(Clock::time_point t) { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }
std::atomic<uint64_t> g_tasks_started{0}, g_task_setup_ns{0}, g_task_load_ns{0};
// How long the host thread a task was handed to had been waiting, in microseconds below each of these (and the rest): what
// a thread that watched for its next task a little, before sleeping, would save the starter (TaskHosts).
constexpr std::array<uint32_t, 4> kIdleBelow{5, 20, 50, 200};
std::array<std::atomic<uint64_t>, kIdleBelow.size() + 1> g_task_idle{};
std::atomic<uint64_t> g_task_hosts{0};  // the host threads made for tasks
// The tasks no thread was woken for: run after the task that started them, and taken by a thread whose task had ended.
std::atomic<uint64_t> g_task_followed{0}, g_task_taken{0};
std::atomic<uint64_t> g_blocks_found{0};  // the blocks of local stores opened by a write to them (LocalStore)

using qilin::rt::fatal;
using qilin::rt::kSpuLocalStore;
using qilin::rt::Spu;
using qilin::rt::SpuReg;

// Big-endian numbers in the SPU's memory or the game's.
uint32_t be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return std::endian::native == std::endian::little ? std::byteswap(v) : v;
}
uint32_t be16(const uint8_t* p) { return (uint32_t{p[0]} << 8) | p[1]; }

// ---------------------------------------------------------------- programs and local stores

// An SPU program as the game's memory holds it, parsed once: the system is handed the same few dozen ELF files again and
// again (a SPURS task is started from its ELF every time). Kept by the file's address and checked at every use against
// the headers there now (the ELF header, the program headers and the section headers, which hold everything loading
// uses), so a different program put at the same address is parsed afresh. (Only the name, from a note's contents, could
// change unseen: it is used for messages and spu_report.)
struct Program {
    uint32_t address = 0;
    qilin::SpuImage image;
    const qilin::rt::LiftedSpuProgram* lifted = nullptr;  // null: not among the lifted (a thread of it stops the game)
    std::array<uint8_t, 52> header{};                     // the ELF header as parsed: where the two tables are
    std::vector<uint8_t> segments, sections;              // the program and section headers as parsed
    std::vector<std::pair<uint32_t, uint32_t>> constants;  // its constant sections, from and to: the lifted code has them in it
    std::atomic<uint64_t> runs{0}, ns{0};                 // as SPURS tasks, for spu_report
    std::atomic<uint32_t> blocks{0};                      // of its local store, those a task of it has written (LocalStore)
    std::atomic<uint64_t> redone{0};                      // float lanes the host's unit couldn't stand in for (spu_fp.hpp's exact_lanes)
    std::atomic<uint32_t> trace_name{0};                  // its name's number in RR7_TRACE's table (0: not yet asked)
    std::atomic<const char*> profile_name{nullptr};       // its name for RR7_PROFILE, which outlives it (null: not yet asked)
};

// The program's name as RR7_PROFILE's sampler has it: kept for ever, since a sample may name a program just gone.
const char* profile_name(Program& p) {
    if (const char* const name = p.profile_name.load(std::memory_order_acquire)) return name;
    static std::mutex& mutex = *new std::mutex;
    static std::set<std::string>& names = *new std::set<std::string>;
    const std::lock_guard lock(mutex);
    const char* const name = names.insert(p.image.name.empty() ? std::string("(no name)") : p.image.name).first->c_str();
    p.profile_name.store(name, std::memory_order_release);
    return name;
}

// The program's name's number in RR7_TRACE's table.
uint32_t trace_name(Program& p) {
    uint32_t n = p.trace_name.load(std::memory_order_relaxed);
    if (!n) p.trace_name.store(n = trace::name(p.image.name.c_str()), std::memory_order_relaxed);
    return n;
}
std::mutex g_programs_mutex;
std::map<uint32_t, std::shared_ptr<Program>> g_programs;  // by address

// A table of headers: where in the file the ELF header puts it, and its length.
struct Table {
    uint32_t offset, bytes;
};
Table program_headers(const uint8_t* file) { return {be32(file + 28), be16(file + 42) * be16(file + 44)}; }
Table section_headers(const uint8_t* file) { return {be32(file + 32), be16(file + 46) * be16(file + 48)}; }

bool unchanged(const Program& p, const uint8_t* file) {
    // (The same ELF header puts the two tables in the same places.)
    return std::memcmp(file, p.header.data(), p.header.size()) == 0 &&
           std::memcmp(file + program_headers(file).offset, p.segments.data(), p.segments.size()) == 0 &&
           std::memcmp(file + section_headers(file).offset, p.sections.data(), p.sections.size()) == 0;
}

// The program whose ELF file is at `address` in the game's memory, or why there is none.
std::expected<std::shared_ptr<Program>, std::string> program_at(uint32_t address) {
    const uint8_t* const file = guest_memory() + address;
    {
        const std::lock_guard lock(g_programs_mutex);
        if (const auto it = g_programs.find(address); it != g_programs.end() && unchanged(*it->second, file)) return it->second;
    }
    const auto available = static_cast<size_t>(std::min<uint64_t>(0x40000, (uint64_t{1} << 32) - address));
    auto parsed = qilin::parse_spu_image({file, available}, address);
    if (!parsed) return std::unexpected(std::move(parsed.error()));
    auto program = std::make_shared<Program>();
    program->address = address;
    program->image = std::move(*parsed);
    for (const qilin::rt::LiftedSpuProgram& lifted : spu_programs())
        if (lifted.address == address) program->lifted = &lifted;
    std::memcpy(program->header.data(), file, program->header.size());
    for (const qilin::SpuSection& section : program->image.sections)
        if (section.size && qilin::spu_constant_section(program->image, section)) program->constants.emplace_back(section.address, section.address + section.size);
    const Table segments = program_headers(file), sections = section_headers(file);  // (within the file: parsing checked)
    program->segments.assign(file + segments.offset, file + segments.offset + segments.bytes);
    program->sections.assign(file + sections.offset, file + sections.offset + sections.bytes);
    const std::lock_guard lock(g_programs_mutex);
    g_programs.insert_or_assign(address, program);
    return program;
}

// An SPU's 256 KiB of memory, all zeroes when had. Kept for the next thread when one is done with it, and zeroed then by
// the thread giving it back: a SPURS task is given a fresh local store each time it starts and gives it back on its own
// host thread as it ends, so its starter only copies the program in.
//
// Zeroing all of it took more time than most of the effects' programs, which use the first 32 KiB and the top of it. So
// it is held in blocks, those no program has written read-only: they are zeroes still, and needn't be zeroed. A write to
// one faults, once (spu_store_fault, from the runtime's own handler), and opens it for good. Each program's blocks are
// remembered with it (Program::blocks), and it is given a store that has them open: no more faults, and little to zero.
constexpr uint32_t kBlockBytes = 0x4000, kBlocks = kSpuLocalStore / kBlockBytes;  // (a multiple of the host's page: 16 KiB on Apple's)
constexpr uint32_t kAllBlocks = (1u << kBlocks) - 1, kUsedBlocks = 1u | 2u | 1u << (kBlocks - 1);  // the program and its stack
struct Store {
    uint8_t* bytes = nullptr;
    std::atomic<uint32_t> open{kAllBlocks};  // the blocks that can be written, by bits
    std::atomic<uint32_t> found{0};          // those opened by a fault since it was had
};
constexpr size_t kMostStores = 256, kSpareStores = 32;  // (past the second, one is only made when none is free)
std::array<Store, kMostStores> g_stores;
std::atomic<size_t> g_store_count{0};  // (never destroyed: a host thread may give one back as the process ends)
std::mutex g_stores_mutex;             // which are had
std::vector<Store*>& free_stores() {
    static std::vector<Store*>& free = *new std::vector<Store*>;
    return free;
}

bool set_writable(uint8_t* at, size_t bytes, bool writable) {
#if defined(_WIN32)
    DWORD old = 0;
    return VirtualProtect(at, bytes, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
#else
    return mprotect(at, bytes, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
#endif
}
// Calls f(from, bytes) for each run of blocks in `blocks`.
template <class F>
void each_run(uint32_t blocks, F f) {
    for (uint32_t i = 0; i < kBlocks;) {
        const uint32_t from = i;
        while (i < kBlocks && (blocks >> i & 1u)) ++i;
        if (i > from) f(size_t{from} * kBlockBytes, size_t{i - from} * kBlockBytes);
        else ++i;
    }
}
void open_blocks(Store& store, uint32_t blocks) {
    each_run(blocks & ~store.open.load(std::memory_order_relaxed), [&](size_t from, size_t bytes) {
        if (!set_writable(store.bytes + from, bytes, true)) fatal("the host refused to make an SPU's memory writable");
    });
    store.open.fetch_or(blocks, std::memory_order_relaxed);
}

class LocalStore {
public:
    LocalStore() = default;
    LocalStore(const LocalStore&) = delete;
    LocalStore& operator=(const LocalStore&) = delete;
    ~LocalStore() {
        if (!store_) return;
        zero();
        const std::lock_guard lock(g_stores_mutex);
        free_stores().push_back(store_);
    }

    uint8_t* data() const { return store_ ? store_->bytes : nullptr; }
    bool empty() const { return !store_; }
    // All zeroes again: the one held, zeroed (so it stays where it was, as a thread group started again has it), or one
    // had, with `blocks` open.
    void renew(uint32_t blocks) {
        if (store_) zero(), store_->found.store(0, std::memory_order_relaxed);
        else store_ = take(blocks | kUsedBlocks);
    }
    // The blocks written that weren't open, since it was had.
    uint32_t found() const { return store_->found.load(std::memory_order_relaxed); }

private:
    void zero() {
        each_run(store_->open.load(std::memory_order_relaxed), [&](size_t from, size_t bytes) { std::memset(store_->bytes + from, 0, bytes); });
    }
    static Store* take(uint32_t blocks) {
        // (Without the handler, in a test, or with pages larger than a block, all are open.)
        if (!faults_handled() || guest_page_size() > kBlockBytes) blocks = kAllBlocks;
        const std::lock_guard lock(g_stores_mutex);
        std::vector<Store*>& free = free_stores();
        // Of those free, the one with the fewest open among them these. If it has many more, or there is none, a new one;
        // when there are as many as there may be, the nearest has the rest opened.
        const auto extra = [&](const Store* s) { return std::popcount(s->open.load(std::memory_order_relaxed) | blocks) - std::popcount(blocks); };
        const auto fits = [&](const Store* s) { return (blocks & ~s->open.load(std::memory_order_relaxed)) == 0; };
        const auto best = std::ranges::min_element(free, {}, [&](const Store* s) { return extra(s) + (fits(s) ? 0 : 100); });
        const size_t count = g_store_count.load(std::memory_order_relaxed);
        if (best == free.end() || ((extra(*best) > 2 || !fits(*best)) && count < kSpareStores)) {
            if (count == kMostStores) fatal("more than %zu SPU programs at once", kMostStores);
            Store& made = g_stores[count];
            made.bytes = reserve();
            each_run(kAllBlocks & ~blocks, [&](size_t from, size_t bytes) {
                if (!set_writable(made.bytes + from, bytes, false)) fatal("the host refused to make an SPU's memory read-only");
            });
            made.open.store(blocks, std::memory_order_relaxed);
            g_store_count.store(count + 1, std::memory_order_release);
            return &made;
        }
        Store* const store = *best;
        free.erase(best);
        open_blocks(*store, blocks);
        store->found.store(0, std::memory_order_relaxed);
        return store;
    }
    // (Zeroes, from the system.)
    static uint8_t* reserve() {
#if defined(_WIN32)
        void* const p = VirtualAlloc(nullptr, kSpuLocalStore, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) fatal("no memory for an SPU's local store (error %lu)", GetLastError());
#else
        void* const p = mmap(nullptr, kSpuLocalStore, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) fatal("no memory for an SPU's local store");
#endif
        return static_cast<uint8_t*>(p);
    }

    Store* store_ = nullptr;
};

constexpr uint64_t kSpuUserEvent = 0xFFFFFFFF53505501ull;  // where a thread's own events say they come from
constexpr uint32_t kJoinGroupExit = 1, kJoinAllThreadsExit = 2;

// A program ends inside a hook, under its lifted functions' frames. Those hold nothing to be destroyed (registers, and
// what an operation keeps for itself), so leaving them is a jump back to run_program, not an exception: an exception
// walks every frame's unwinding data twice, some microseconds for every SPURS task of a frame. The hooks that end one
// must hold nothing to be destroyed either by the time they do.
#if defined(_WIN32)
#define RR7_SET_ENDING(buffer) setjmp(buffer)
#define RR7_JUMP_ENDING(buffer) longjmp(buffer, 1)
#else
// (Without the signal mask, which some systems' setjmp saves by a system call.)
#define RR7_SET_ENDING(buffer) _setjmp(buffer)
#define RR7_JUMP_ENDING(buffer) _longjmp(buffer, 1)
#endif
struct Ending {
    std::jmp_buf back;
    bool group = false;  // the program ends its thread's group, not only its thread
    uint32_t status = 0;
};

struct Group;

struct Thread {
    uint32_t id = 0;
    uint32_t number = 0;
    Group* group = nullptr;
    std::string name;
    std::shared_ptr<Program> program;  // its ELF file in the game's memory, and its lifted code
    uint64_t arguments[4] = {};
    LocalStore ls;
    Spu spu;
    GuestThread host;  // (kGuestStackBytes of stack, not the system's default)

    std::mutex mutex;  // the mailboxes, the ports
    std::condition_variable arrived;
    std::array<uint32_t, 4> in_mailbox{};
    size_t inbox_count = 0;
    uint32_t out_mailbox = 0;
    std::map<uint32_t, uint32_t> ports;   // SPU port -> event queue (to send to)
    std::map<uint32_t, uint32_t> queues;  // SPU queue number -> event queue (to receive from)

    // The atomic line last read. (The memory-transfer command being built is in the Spu, where lifted code writes it.)
    uint32_t lsa() const { return spu.transfer[0]; }
    uint32_t eah() const { return spu.transfer[1]; }
    uint32_t eal() const { return spu.transfer[2]; }
    uint32_t size() const { return spu.transfer[3]; }
    uint32_t atomic_status = 0;
    bool atomic_pending = false;  // an atomic command's status not read yet (channel 27's count)
    bool reserved = false;
    uint32_t reserved_at = 0;
    std::array<uint8_t, 128> reserved_data{};

    Ending ending;  // where its program ends, and how it did

    // A SPURS task (no group): how it was started.
    bool task = false;
    SpuTaskSetup setup;
    // A task this one started, to run on this one's host thread when it ends: the effects' programs each start the next as
    // the last thing they do, and waking another thread for it cost more than the rest of this one. Not kept back for
    // long, nor from a task that may be waiting for it (let_go).
    std::shared_ptr<Thread> successor;
    uint32_t successor_transfers = 0;  // the memory transfers since it was started

    // A group's thread's time between its waits for the game (spu_report): for the sound core, what each sound period
    // costs it. Written by its own host thread only.
    Clock::time_point busy_since{};
    std::atomic<uint64_t> busy_ns{0}, waits{0}, worst_busy_ns{0};

    // With mutex held. Further writes to a full mailbox replace the newest word.
    void push_incoming(uint32_t word) {
        in_mailbox[std::min(inbox_count, in_mailbox.size() - 1)] = word;
        if (inbox_count < in_mailbox.size()) ++inbox_count;
    }

    uint32_t pop_incoming() {
        const auto word = in_mailbox.front();
        std::move(in_mailbox.begin() + 1, in_mailbox.begin() + inbox_count, in_mailbox.begin());
        --inbox_count;
        return word;
    }
};

// A task's successor goes to another host thread after all: wherever the task could be waiting for what it does. Its own
// memory changes only by its own hand, so that takes a hook: a wait, a mailbox's count, or transfers over and over.
void release_successor(Thread& t);
void let_go(Thread& t) {
    if (t.successor) release_successor(t);
}
// (Ending takes the programs seen a few transfers.)
constexpr uint32_t kSuccessorTransfers = 8;
thread_local Thread* g_running_task = nullptr;  // the task this host thread runs

// The float lanes the thread's host float unit couldn't stand in for (spu_fp.hpp's count, kept by the host thread), added
// to its program's: as a task ends, and as a group's thread waits.
void gather_redone(const Thread& t) {
    if (const uint64_t lanes = std::exchange(qilin::rt::spu::g_lanes_redone, 0)) t.program->redone.fetch_add(lanes, std::memory_order_relaxed);
}

// The thread is about to wait for the game, or has been woken.
void waiting(Thread& t) {
    if (t.task) return;
    trace::note(trace::Kind::SpuWait);
    gather_redone(t);
    const uint64_t ns = since_ns(t.busy_since);
    t.busy_ns.fetch_add(ns, std::memory_order_relaxed);
    t.waits.fetch_add(1, std::memory_order_relaxed);
    if (ns > t.worst_busy_ns.load(std::memory_order_relaxed)) t.worst_busy_ns.store(ns, std::memory_order_relaxed);
}
void woken(Thread& t) {
    if (t.task) return;
    t.busy_since = Clock::now();
    trace::note(trace::Kind::SpuWake);
}

struct GroupRun {
    uint32_t alive = 0, cause = 0, status = 0;
    std::condition_variable changed;
};

struct Group {
    uint32_t id = 0;
    std::string name;
    uint32_t size = 0;
    int32_t priority = 0;
    std::vector<std::shared_ptr<Thread>> threads;
    std::shared_ptr<GroupRun> run;

    bool running() const { return run && run->alive != 0; }
};

std::mutex g_mutex;  // the groups and threads, and each group's state
std::map<uint32_t, std::shared_ptr<Group>> g_groups;
std::map<uint32_t, std::shared_ptr<Thread>> g_threads;
uint32_t g_next_group = 0x04000100u, g_next_thread = 0x02000000u;
bool g_initialised = false;
std::mutex g_atomic;  // the atomic line transfers, one at a time
std::condition_variable g_atomic_changed;  // an atomic put has changed a line
// Plain puts hold this shared (any number at once), a conditional atomic put's compare and copy hold it alone: a put
// can't land between the two, and puts don't wait for each other.
std::shared_mutex g_put_gate;
std::atomic<void (*)(uint32_t)> g_atomic_watch{nullptr};
// Where a task's SPURS kernel is, in its local store below the program (spu.cpp's prepare): its context and its entry.
constexpr uint32_t kTaskContext = 0x2d00, kKernelEntry = 0x2e00;

// forbid_spu_transfers' ranges: few, only ever added, and read by every transfer without a lock (an entry is written
// before the count that takes it in).
struct Forbidden {
    uint32_t address = 0, size = 0;
    const char* what = nullptr;
};
constexpr size_t kMostForbidden = 32;
std::mutex g_forbidden_mutex;  // (those adding)
std::array<Forbidden, kMostForbidden> g_forbidden{};
std::atomic<size_t> g_forbidden_count{0};

[[noreturn]] void end_program(Thread& t, bool group, uint32_t status) {
    t.ending.group = group, t.ending.status = status;
    RR7_JUMP_ENDING(t.ending.back);
}

Thread& self(Spu& s) { return *static_cast<Thread*>(s.owner); }

std::string guest_string(uint32_t address, size_t most) {
    if (!address) return {};
    const char* const p = reinterpret_cast<const char*>(guest_memory() + address);
    return std::string(p, strnlen(p, most));
}

// ---------------------------------------------------------------- memory transfers

// The local store is in the host's word order (spu.hpp): bytes go to and from it through ls_write and ls_read.
uint32_t local(Thread& t, uint32_t address, uint32_t size, uint32_t pc) {
    if (address > kSpuLocalStore || size > kSpuLocalStore - address)
        fatal("SPU thread %s: a transfer of %u bytes at %05x of its memory, which runs off the end (at %05x)", t.name.c_str(), size, address, pc);
    return address;
}
void to_local(Thread& t, uint32_t address, const uint8_t* from, uint32_t size, uint32_t pc) {
    // (The lifted code was made with the program's constants in it: spu_lift.cpp.)
    for (const auto& [low, high] : t.program->constants)
        if (size && address < high && low < uint64_t{address} + size)
            fatal("SPU thread %s: a transfer of %u bytes to %05x of its memory, over its program's constants at %05x (at %05x)", t.name.c_str(), size, address, low, pc);
    qilin::rt::spu::ls_write(t.ls.data(), local(t, address, size, pc), from, size);
}
void from_local(Thread& t, uint32_t address, uint8_t* to, uint32_t size, uint32_t pc) { qilin::rt::spu::ls_read(t.ls.data(), local(t, address, size, pc), to, size); }
uint8_t* shared(Thread& t, uint32_t address, uint32_t size, uint32_t pc) {
    if (t.eah() != 0) fatal("SPU thread %s: a transfer to an address above 4 GiB (at %05x)", t.name.c_str(), pc);
    const uint64_t end = uint64_t{address} + size;
    if (end > (uint64_t{1} << 32))
        fatal("SPU thread %s: a transfer of %u bytes at %08x, which runs off the end of memory (at %05x)", t.name.c_str(), size, address, pc);
    if (size) {
        const auto count = g_forbidden_count.load(std::memory_order_acquire);
        for (const Forbidden& f : std::span(g_forbidden.data(), count)) {
            if (f.size && address < uint64_t{f.address} + f.size && f.address < end)
                fatal("SPU program %s transfers %u bytes at %08x inside %s, which this runtime keeps natively (at %05x)",
                      t.name.c_str(), size, address, f.what, pc);
        }
    }
    return guest_memory() + address;
}

void transfer_command_in_order(Thread& t, uint32_t command, uint32_t pc);

void transfer_command(Thread& t, uint32_t command, uint32_t pc) {
    // The word is the transfer class (bits 24-31), the replacement class (16-23), both scheduling hints that change
    // nothing of what is moved, and the command (0-15). The fence and barrier forms (bits 0 and 1) wait for others of
    // their tag: commands are done at once and in order here, but on a host that orders stores weakly (ARM64) that
    // order is only seen by the game's other threads through a fence on each side.
    const uint32_t op = command & 0xffffu;
    switch (op) {
    case 0x20: case 0x21: case 0x22: case 0x24: case 0x25: case 0x26:
    case 0x40: case 0x41: case 0x42: case 0x44: case 0x45: case 0x46:
    case 0xB0: case 0xB4: case 0xB8: case 0xD0: break;
    default: fatal("SPU thread %s: memory-transfer command %#x, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), command, pc);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    transfer_command_in_order(t, op, pc);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (t.successor && ++t.successor_transfers > kSuccessorTransfers) let_go(t);
}

void transfer_command_in_order(Thread& t, uint32_t command, uint32_t pc) {
    switch (command & ~3u) {
    case 0x40:  // get: the game's memory to the SPU's
        to_local(t, t.lsa(), shared(t, t.eal(), t.size(), pc), t.size(), pc);
        return;
    case 0x20: {  // put: the SPU's to the game's
        // Under the atomic commands' lock: a put landing between another SPU's putllc compare and its copy was
        // overwritten, and that putllc still succeeded, where the console's put loses the reservation.
        const std::shared_lock lock(g_put_gate);
        from_local(t, t.lsa(), shared(t, t.eal(), t.size(), pc), t.size(), pc);
        return;
    }
    case 0x44: case 0x24: {  // get and put by a list: pairs of (size, address), in the SPU's memory at `eal`, `size` bytes of them
        const bool get = (command & ~3u) == 0x44;
        std::shared_lock lock(g_put_gate, std::defer_lock);
        if (!get) lock.lock();
        uint32_t at = t.lsa();
        const uint32_t list = local(t, t.eal() & 0x3fff8u, t.size(), pc);
        for (uint32_t i = 0; i + 8 <= t.size(); i += 8) {
            const uint32_t first = qilin::rt::spu::ls_word(t.ls.data(), list + i), address = qilin::rt::spu::ls_word(t.ls.data(), list + i + 4);
            const uint32_t bytes = first & 0x7fffu;
            if (first & 0x80000000u) fatal("SPU thread %s: a transfer list that asks to stall and notify, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), pc);
            // Each piece lies in the SPU's memory where its address's low four bits put it within a quadword.
            at = (at & ~15u) | (address & 15u);
            if (get) to_local(t, at, shared(t, address, bytes, pc), bytes, pc);
            else from_local(t, at, shared(t, address, bytes, pc), bytes, pc);
            at = (at + bytes + 15u) & ~15u;
        }
        return;
    }
    case 0xD0: {  // get a line and reserve it
        const std::lock_guard lock(g_atomic);
        t.reserved_at = t.eal() & ~127u;
        std::memcpy(t.reserved_data.data(), shared(t, t.reserved_at, 128, pc), 128);
        to_local(t, t.lsa() & 0x3ff80u, t.reserved_data.data(), 128, pc);
        t.reserved = true;
        t.atomic_status = 4;
        t.atomic_pending = true;
        return;
    }
    case 0xB4: {  // put the line back, if nobody changed it
        std::unique_lock lock(g_atomic);
        const uint32_t line = t.eal() & ~127u;
        uint8_t* const there = shared(t, line, 128, pc);
        {
            const std::unique_lock no_puts(g_put_gate);
            const bool kept = t.reserved && t.reserved_at == line && std::memcmp(there, t.reserved_data.data(), 128) == 0;
            if (kept) from_local(t, t.lsa() & 0x3ff80u, there, 128, pc);
            t.atomic_status = kept ? 0 : 1;
        }
        if (t.atomic_status == 0) g_atomic_changed.notify_all();
        t.reserved = false;
        t.atomic_pending = true;
        if (t.atomic_status == 0) {
            lock.unlock();
            if (const auto watch = g_atomic_watch.load()) watch(line);
        }
        return;
    }
    case 0xB0: case 0xB8: {  // put the line whatever happened (the second form reports nothing)
        {
            const std::lock_guard lock(g_atomic);
            from_local(t, t.lsa() & 0x3ff80u, shared(t, t.eal() & ~127u, 128, pc), 128, pc);
            if ((command & ~3u) == 0xB0) t.atomic_status = 2, t.atomic_pending = true;
            t.reserved = false;
            g_atomic_changed.notify_all();
        }
        if (const auto watch = g_atomic_watch.load()) watch(t.eal() & ~127u);
        return;
    }
    default: fatal("SPU thread %s: memory-transfer command %#x, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), command, pc);
    }
}

// ---------------------------------------------------------------- the hooks

// A thread's "interrupt" mailbox: the top byte says what is wanted.
void interrupt_word(Thread& t, uint32_t value, uint32_t pc) {
    const uint32_t code = value >> 24;
    if (code >= 0x80) fatal("SPU thread %s: system request %#x through its interrupt mailbox, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), code, pc);
    // An event to a queue of the game's: sys_spu_thread_send_event (the thread then reads the answer from its
    // mailbox), or with 0x40 sys_spu_thread_throw_event (it doesn't).
    const uint32_t port = code & 0x3fu, data0 = value & 0x00ffffffu;
    const bool acknowledge = !(code & 0x40u);
    uint32_t queue = 0, data1;
    {
        const std::lock_guard lock(t.mutex);
        if (acknowledge && t.inbox_count) {
            t.in_mailbox[0] = static_cast<uint32_t>(kEbusy);
            t.inbox_count = 1;
            return;
        }
        if (acknowledge) t.push_incoming(0);  // reserve the first word for the result
        if (t.task) queue = spurs_port_queue(t.setup.spurs, port);
        else if (const auto it = t.ports.find(port); it != t.ports.end()) queue = it->second;
        data1 = t.out_mailbox;
    }
    // *The event's layout is from public descriptions of the system: to be checked against the game's reading of it.*
    const uint64_t result = queue ? send_event(queue, {kSpuUserEvent, t.id, (uint64_t{port} << 32) | data0, data1}) : kEnotconn;
    if (acknowledge) {
        const std::lock_guard lock(t.mutex);
        t.in_mailbox[0] = static_cast<uint32_t>(result);
        t.arrived.notify_all();
    }
}

uint32_t read_channel(Spu& s, uint32_t channel, uint32_t pc) {
    Thread& t = self(s);
    switch (channel) {
    case 24: return s.transfer[6];  // which of the tags asked about are complete: all, always
    case 27: t.atomic_pending = false; return t.atomic_status;  // (read once: the count goes back to 0)
    case 29: {  // the mailbox in: waits for a word
        std::unique_lock lock(t.mutex);
        if (!t.inbox_count) {
            let_go(t);
            waiting(t);
            thread_waits_in("its mailbox, which the game writes");
            wait_marked(t.arrived, lock, [&] { return t.inbox_count != 0; });
            thread_waits_in(nullptr);
            woken(t);
        }
        return t.pop_incoming();
    }
    default: fatal("SPU thread %s reads channel %u, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), channel, pc);
    }
}

void write_channel(Spu& s, uint32_t channel, uint32_t value, uint32_t pc) {
    // Older generated code sends the transfer fields through the hook.
    if (qilin::rt::spu::transfer_part(channel)) {
        s.transfer[channel - 16] = value;
        return;
    }
    Thread& t = self(s);
    switch (channel) {
    case 21: transfer_command(t, value, pc); return;
    case 23: return;  // when to report the tags' status: they are complete already
    case 28: {
        const std::lock_guard lock(t.mutex);
        t.out_mailbox = value;
        return;
    }
    case 30: interrupt_word(t, value, pc); return;
    default: fatal("SPU thread %s writes %08x to channel %u, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), value, channel, pc);
    }
}

uint32_t channel_count(Spu& s, uint32_t channel, uint32_t pc) {
    Thread& t = self(s);
    switch (channel) {
    case 29: {
        const std::lock_guard lock(t.mutex);
        if (!t.inbox_count) let_go(t);
        return static_cast<uint32_t>(t.inbox_count);
    }
    case 27: return t.atomic_pending ? 1 : 0;  // an atomic command's status, until it is read
    case 24: case 28: case 30: return 1;  // a status to read, or room to write: always
    default: fatal("SPU thread %s asks the count of channel %u, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), channel, pc);
    }
}

void stop(Spu& s, uint32_t code, uint32_t pc) {
    Thread& t = self(s);
    uint32_t word;
    {
        const std::lock_guard lock(t.mutex);
        word = t.out_mailbox;
    }
    switch (code) {
    case 0x101: end_program(t, true, word);
    case 0x102: end_program(t, false, word);
    case 0x110: {  // sys_spu_thread_receive_event: the queue's number is in the mailbox out; the answer comes in the mailbox in
        uint32_t queue = 0;
        {
            const std::lock_guard lock(t.mutex);
            if (t.inbox_count) {
                t.in_mailbox[0] = static_cast<uint32_t>(kEbusy);
                t.inbox_count = 1;
                return;
            }
            if (const auto it = t.queues.find(word); it != t.queues.end()) queue = it->second;
        }
        Event event;
        let_go(t);
        waiting(t);
        thread_waits_in("an event queue");
        const uint64_t result = queue ? receive_event(queue, event) : kEinval;
        thread_waits_in(nullptr);
        woken(t);
        const std::lock_guard lock(t.mutex);
        t.inbox_count = 0;
        t.push_incoming(static_cast<uint32_t>(result));
        if (result == kOk) {
            t.push_incoming(static_cast<uint32_t>(event.data1));
            t.push_incoming(static_cast<uint32_t>(event.data2));
            t.push_incoming(static_cast<uint32_t>(event.data3));
        }
        return;
    }
    default: fatal("SPU thread %s stops with code %#x, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), code, pc);
    }
}

[[noreturn]] void halt(Spu& s, uint32_t pc, const char* why) { fatal("SPU thread %s at %05x: %s", self(s).name.c_str(), pc, why); }

// A task's calls to the SPURS kernel's entry, by the number in $3: 0 the task ends; 2 it waits to be signalled.
void native_call(Spu& s, uint32_t target, uint32_t pc) {
    Thread& t = self(s);
    if (!t.task || target != kKernelEntry) halt(s, pc, "a branch through a register to an address that is not a function");
    const uint32_t call = s.r[3].w[0];
    switch (call) {
    case 0: end_program(t, false, 0);
    case 2:
        let_go(t);
        thread_waits_in("its SPURS signal");
        spurs_task_wait_signal(t.setup);
        thread_waits_in(nullptr);
        s.r[3] = SpuReg{};
        return;
    default: fatal("SPURS task %s calls the kernel with %u, which this runtime doesn't provide yet (at %05x)", t.name.c_str(), call, pc);
    }
}

const qilin::rt::SpuHooks kHooks{read_channel, write_channel, channel_count, stop, [](Spu& s, uint32_t pc, const char* why) { halt(s, pc, why); }, native_call};

// ---------------------------------------------------------------- running

void finish(Thread& t, uint32_t cause, uint32_t status) {
    if (t.task) {
        disturb::at(disturb::Place::end);
        spurs_task_exited(t.setup, status);
        // Its record goes with it: the game starts tasks every frame, each with its own local store.
        const std::lock_guard lock(g_mutex);
        g_threads.erase(t.id);
        return;
    }
    const std::lock_guard lock(g_mutex);
    GroupRun& run = *t.group->run;
    if (cause == kJoinGroupExit) {
        run.cause = kJoinGroupExit;
        run.status = status;
    }
    if (--run.alive == 0) {
        if (!run.cause) run.cause = kJoinAllThreadsExit;
        run.changed.notify_all();
    }
}

void prepare(Thread& t);

// Runs the thread's program until it ends (end_program). By itself, with no locals: nothing here is changed between the
// two returns of setjmp.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4611)  // (setjmp and C++ objects: there are none in the frames it leaves; Ending)
#endif
void run_program(Thread& t) {
    if (RR7_SET_ENDING(t.ending.back) != 0) return;
#if defined(_WIN32)
    // (Without a frame to unwind to, the system's longjmp only puts the registers back.)
    reinterpret_cast<_JUMP_BUFFER*>(&t.ending.back)->Frame = 0;
#endif
    t.program->lifted->call(t.spu, t.program->image.entry, t.program->image.entry);
    fatal("SPU thread %s: its program returned from its entry point", t.name.c_str());
}
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

void run_thread(Thread& t) {
    set_current_thread(t.id, t.name.c_str());
    if (t.task) {
        // A task's program is loaded here, on the thread that runs it, as an SPU loads its own after the game has gone on:
        // the game's thread that started it needn't copy it, and the copy is in this processor's caches.
        const Clock::time_point loading = Clock::now();
        disturb::at(disturb::Place::start);
        prepare(t);
        g_task_load_ns.fetch_add(since_ns(loading), std::memory_order_relaxed);
    }
    // The sound core runs every sound period (5.33 ms), on the sound's critical path: above the other threads.
    if (t.program->image.name == "bnusCoreSpu.elf") {
        qilin::host::set_audio_thread_priority(qilin::host::AudioThread::worker);
        profile_host_thread("SPU sound core");  // (RR7_PROFILE: the one SPU thread that lives the whole game; tasks come and go)
    }
    qilin::rt::spu::enter_single_mode();  // (the host's float unit for its single precision: spu_fp.hpp)
    qilin::rt::spu::g_lanes_redone = 0;  // (counted again for this program: gather_redone)
    const Clock::time_point started = Clock::now();
    t.busy_since = started;
    if (t.task && trace::on()) trace::note(trace::Kind::TaskStart, trace_name(*t.program), t.setup.id);
    g_running_task = t.task ? &t : nullptr;
    run_program(t);
    g_running_task = nullptr;
    if (t.task) {
        if (const uint32_t found = t.ls.found()) {
            t.program->blocks.fetch_or(found, std::memory_order_relaxed);
            g_blocks_found.fetch_add(static_cast<uint64_t>(std::popcount(found)), std::memory_order_relaxed);
        }
        if (trace::on()) trace::note(trace::Kind::TaskEnd, trace_name(*t.program));
        gather_redone(t);
        t.program->ns.fetch_add(since_ns(started), std::memory_order_relaxed);
        t.program->runs.fetch_add(1, std::memory_order_relaxed);
    }
    const uint32_t status = t.ending.status;
    if (!t.ending.group) {
        finish(t, 0, status);
        return;
    }
    // (The group's other threads go on until they exit themselves: a console ends them at once. The game's groups seen so far have one thread.)
    if (t.task) fatal("SPURS task %s ends with the SPU thread group's exit (stop 0x101)", t.name.c_str());
    if (t.group->size > 1) fatal("SPU thread %s ends its group of %u threads, which this runtime doesn't provide yet", t.name.c_str(), t.group->size);
    finish(t, kJoinGroupExit, status);
}

// The host threads SPURS tasks run on. A task goes to one waiting for work, or to a new one if none is, so every task
// starts at once, as when each had a thread of its own. A thread whose task has ended takes the next that no thread has
// yet, or waits for one. Making a host thread costs more than many a task's whole run. Of those waiting, the one that
// waited least is woken: its processor's caches still hold what a task uses, and the processor has slept least.
// Only one thread is being woken at a time: before it runs a task it wakes another for the next, if there is one. So a
// burst of tasks started on a busy computer doesn't cost its starter a wake each, and a thread about to have no work
// takes one of them without any.
class TaskHosts {
public:
    void run(std::shared_ptr<Thread> task) {
        Wake wake;
        {
            const std::lock_guard lock(mutex_);
            tasks_.push_back(std::move(task));
            wake = next_to_wake();
        }
        rouse(wake);
    }

private:
    struct Host {
        std::condition_variable work;
        bool woken = false;  // (with the mutex)
        Clock::time_point idle_since{};  // (written before it is among those waiting)
        std::atomic<const char*> program{nullptr};  // the one it runs, for RR7_PROFILE
    };
    // What there is to do once the mutex is let go: nothing, a thread to wake, or one to make.
    struct Wake {
        Host* host = nullptr;
        bool make = false;
    };
    // With the mutex: if a task has no thread and none is on its way (waking_), one that is to have it.
    Wake next_to_wake() {
        if (tasks_.empty() || waking_) return {};
        waking_ = true;
        if (idle_.empty()) return {.make = true};
        Host* const h = idle_.back();
        idle_.pop_back();
        h->woken = true;
        return {.host = h};
    }
    void rouse(const Wake& wake) {
        if (wake.host) {
            const uint64_t idle_us = since_ns(wake.host->idle_since) / 1000;
            g_task_idle[static_cast<size_t>(std::ranges::upper_bound(kIdleBelow, idle_us) - kIdleBelow.begin())].fetch_add(1, std::memory_order_relaxed);
            // (Without the lock, which it takes as it wakes. It is there still: its thread never ends.)
            wake.host->work.notify_one();
        } else if (wake.make) {
            make_host();
        }
    }
    // One more thread. The system refuses it where it is short of memory or threads for a while: then those there are take the
    // task as they end theirs, and the keeper asks again. (The first, and the keeper's: without them the game stops.)
    void make_host() {
        const bool first = made_.load(std::memory_order_relaxed) == 0;
        if (first) qilin::rt::needed_thread("the SPU's tasks", [this] { return std::thread([this] { keep(); }); }).detach();
        int error = 0;
        GuestThread thread = first ? GuestThread([this] { host(); }) : GuestThread::if_given([this] { host(); }, 1, &error);
        if (thread.joinable()) {
            thread.detach();
            made_.fetch_add(1, std::memory_order_relaxed);
            g_task_hosts.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        refusal_.store(error, std::memory_order_relaxed);
        if (!refused_.exchange(true, std::memory_order_relaxed))
            qilin::rt::log("the system gives no more threads for the SPU's tasks (%s): they go on with the %u there are, and it is asked again (close other programs)",
                           std::strerror(error), made_.load(std::memory_order_relaxed));
        Wake wake;
        {
            const std::lock_guard lock(mutex_);
            waking_ = false;
            short_ = true;
            if (!idle_.empty()) wake = next_to_wake();  // (one that had no task while this one was asked for)
        }
        keeper_.notify_one();
        rouse(wake);
    }
    // After a refusal, for as long as a task has no thread: asks ten times a second. The threads there are may all wait for
    // what that very task is to send: nobody would have asked again, and the game stood still without a word. So with none of
    // them taking a task for eighteen seconds either, nor another thread given, it stops and says why. (Not while the game is
    // paused. A PC that pages heavily may stand for some seconds and then goes on.)
    void keep() {
        qilin::rt::name_this_thread("SPU tasks' keeper");
        std::unique_lock lock(mutex_);
        for (;;) {
            keeper_.wait(lock, [&] { return short_; });
            uint64_t taken = taken_;
            unsigned made = made_.load(std::memory_order_relaxed);
            for (int in_vain = 0; !tasks_.empty();) {
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                const bool paused = pause_requested();
                lock.lock();
                if (tasks_.empty()) break;
                const unsigned there = made_.load(std::memory_order_relaxed);
                if (taken_ != taken || there != made || paused) in_vain = 0, taken = taken_, made = there;
                else if (++in_vain >= 180)
                    fatal("the host won't start a thread with a %zu-byte stack: %s (%zu SPU tasks wait for one)", kGuestStackBytes,
                          std::strerror(refusal_.load(std::memory_order_relaxed)), tasks_.size());
                const Wake wake = next_to_wake();
                lock.unlock();
                rouse(wake);
                lock.lock();
            }
            short_ = false;
        }
    }
    // The next task, waited for if there is none; `woken`: this thread was woken (or made) for one.
    std::shared_ptr<Thread> next(Host& self, bool woken) {
        std::shared_ptr<Thread> task;
        Wake wake;
        {
            std::unique_lock lock(mutex_);
            for (;;) {
                if (woken) waking_ = false;
                else if (!tasks_.empty()) g_task_taken.fetch_add(1, std::memory_order_relaxed);
                if (!tasks_.empty()) break;
                // (A task there was may have gone to a thread that had just ended its own.)
                self.idle_since = Clock::now();
                idle_.push_back(&self);
                self.work.wait(lock, [&] { return self.woken; });
                self.woken = false;
                woken = true;
            }
            task = std::move(tasks_.front());
            tasks_.pop_front();
            ++taken_;
            wake = next_to_wake();
        }
        rouse(wake);
        return task;
    }
    void host() {
        Host& self = *new Host;  // (its thread never ends)
        qilin::rt::name_this_thread("SPU tasks");
        const bool profiled = profile_asked();
        if (profiled) profile_work_thread(self.program);
        for (bool woken = true;; woken = false) {
            std::shared_ptr<Thread> task = next(self, woken);
            while (task) {
                if (profiled) self.program.store(profile_name(*task->program), std::memory_order_relaxed);
                Thread& t = *task;
                run_thread(t);
                std::shared_ptr<Thread> after = std::move(t.successor);
                if (after) g_task_followed.fetch_add(1, std::memory_order_relaxed);
                task = std::move(after);  // (the ended one's memory is given back, and the next has it)
            }
            if (profiled) self.program.store(nullptr, std::memory_order_relaxed);
        }
    }

    std::atomic<unsigned> made_{0};    // the threads there are
    std::atomic<bool> refused_{false};  // one wasn't had: said once
    std::atomic<int> refusal_{0};       // why
    std::mutex mutex_;
    std::deque<std::shared_ptr<Thread>> tasks_;  // started, and no thread's yet
    uint64_t taken_ = 0;                         // tasks a thread has had
    std::condition_variable keeper_;
    bool short_ = false;                         // the keeper is to ask
    std::vector<Host*> idle_;                    // the threads waiting, the last to wait last
    bool waking_ = false;                        // a thread is on its way for a task: true whenever there is one in tasks_
};
// (Never destroyed: its threads wait on it as the process ends.)
TaskHosts& task_hosts() {
    static TaskHosts& hosts = *new TaskHosts;
    return hosts;
}
void release_successor(Thread& t) {
    t.successor_transfers = 0;
    task_hosts().run(std::move(t.successor));
}

// The program's memory as the system leaves it for a new thread: its segments, zeroes elsewhere, the arguments in $3 to $6.
void prepare(Thread& t) {
    // (The SPU helpers' shuffles need SSSE3 when built to assume it: spu.hpp.)
    static const bool host_fits = qilin::rt::spu::host_has_ssse3() || !QILIN_SPU_SSSE3;
    if (!host_fits) fatal("this computer's processor lacks SSSE3, which the SPU programs' translation is built to use");
    t.ls.renew(t.task ? t.program->blocks.load(std::memory_order_relaxed) : kAllBlocks);
    uint8_t* const ls = t.ls.data();
    const uint8_t* const file = guest_memory() + t.program->address;
    for (const qilin::SpuSegment& segment : t.program->image.segments) {
        if (segment.type != 1 || segment.memory_size == 0) continue;  // (1: a segment to load)
        if (segment.address > kSpuLocalStore || segment.memory_size > kSpuLocalStore - segment.address)
            fatal("SPU program %s has a segment outside an SPU's memory", t.name.c_str());
        qilin::rt::spu::ls_write(ls, segment.address, file + segment.offset, segment.file_size);
    }
    t.spu = Spu{};
    t.spu.ls = ls;
    t.spu.hooks = &kHooks;
    t.spu.owner = &t;
    for (unsigned i = 0; i < 4; ++i) t.spu.r[3 + i] = SpuReg{{static_cast<uint32_t>(t.arguments[i] >> 32), static_cast<uint32_t>(t.arguments[i]), 0, 0}};
    if (t.task) {
        const auto& a = t.setup.r3;
        const auto& b = t.setup.r4;
        t.spu.r[3] = SpuReg{{a[0], a[1], a[2], a[3]}}, t.spu.r[4] = SpuReg{{b[0], b[1], b[2], b[3]}}, t.spu.r[5] = t.spu.r[6] = SpuReg{};
        // The kernel's data, where the SDK's code linked into the task reads it (docs/runtime.md): the instance's address at
        // 0x1C0, the taskset's workload number in 0x1D0's last word, and at 0x2FB8 the address of a context: +152 non-zero
        // in a task, +184 the taskset's 64-bit address, +196 the kernel's entry, +208 the DMA tag the kernel lends the library, +212 the task.
        // *The tag (31) and +152's value (1) are stated choices.*
        const auto put = [ls](uint32_t at, uint32_t v) { qilin::rt::spu::set_ls_word(ls, at, v); };
        put(0x1c4, t.setup.spurs);
        put(0x1dc, t.setup.workload);
        put(0x2fb8, kTaskContext);
        put(kTaskContext + 152, 1);
        put(kTaskContext + 188, t.setup.taskset);  // (+184: a 64-bit address, its high word 0)
        put(kTaskContext + 196, kKernelEntry);
        put(kTaskContext + 208, 31);
        put(kTaskContext + 212, t.setup.id);
    }
    t.spu.r[1] = SpuReg{{0x3fff0u, 0, 0, 0}};  // the stack starts at the top
    {
        // (Under the thread's lock, as sys_spu_thread_write_spu_mb pushes to it: a PPU thread writing the mailbox while
        // another starts the group changed the queue from two threads at once.)
        const std::lock_guard mailbox(t.mutex);
        t.inbox_count = 0;
    }
    t.out_mailbox = 0;
    t.reserved = false;
    std::ranges::fill(t.spu.transfer, 0u);
    t.atomic_status = 0;
    t.atomic_pending = false;
}

std::shared_ptr<Thread> thread_of(uint64_t id) {
    const auto it = g_threads.find(static_cast<uint32_t>(id));
    return it == g_threads.end() ? nullptr : it->second;
}

// ---------------------------------------------------------------- the calls

bool guest_span(uint32_t address, uint32_t bytes) {
    return address && uint64_t{address} + bytes <= (uint64_t{1} << 32);
}

// sys_spu_initialize(the most SPUs the process will use, how many of them raw). A PS3 gives a process up to six.
void sys_spu_initialize(Cpu& c) {
    const uint32_t max_usable = static_cast<uint32_t>(c.r[3]), max_raw = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (g_initialised) {
        c.r[3] = kEbusy;
        return;
    }
    if (max_usable > 6 || max_raw > 5 || max_raw > max_usable) {
        c.r[3] = kEinval;
        return;
    }
    qilin::rt::log("the game will use %u SPUs (%u raw)", max_usable, max_raw);
    g_initialised = true;
    c.r[3] = kOk;
}

// sys_spu_image_import(sys_spu_image_t* image, const void* the program's ELF file, type)
// On a console this lays the program out for loading. Here the program is lifted already: the image is made to
// name it (its type 0, its entry point, its file's address where a console keeps its segment list, its segments' count).
void sys_spu_image_import(Cpu& c) {
    const uint32_t image = static_cast<uint32_t>(c.r[3]), file = static_cast<uint32_t>(c.r[4]);
    if (!image || !file) {
        c.r[3] = kEinval;
        return;
    }
    if (!guest_span(image, 16)) {
        c.r[3] = kEfault;
        return;
    }
    const auto program = program_at(file);
    if (!program) {
        qilin::rt::log("sys_spu_image_import: invalid SPU program at %08x: %s", file, program.error().c_str());
        c.r[3] = 0x80010007u;  // CELL_ENOEXEC
        return;
    }
    store32(image, 0);
    store32(image + 4, (*program)->image.entry);
    store32(image + 8, file);
    store32(image + 12, static_cast<uint32_t>((*program)->image.segments.size()));
    c.r[3] = kOk;
}

// sys_spu_image_close(image)
void sys_spu_image_close(Cpu& c) { c.r[3] = kOk; }

// sys_spu_thread_group_create(uint32_t* id, threads, priority, sys_spu_thread_group_attribute* {name's length, name, type, ...})
void sys_spu_thread_group_create(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), size = static_cast<uint32_t>(c.r[4]), attribute = static_cast<uint32_t>(c.r[6]);
    const int32_t priority = static_cast<int32_t>(c.r[5]);
    if (!guest_span(out, 4) || !guest_span(attribute, 12)) {
        c.r[3] = kEfault;
        return;
    }
    if (size == 0 || size > 6 || priority < 16 || priority > 255) {
        c.r[3] = kEinval;
        return;
    }
    if (const uint32_t type = load32(attribute + 8); type != 0) fatal("sys_spu_thread_group_create: a group of type %#x, which this runtime doesn't provide yet", type);
    auto group = std::make_shared<Group>();
    group->size = size;
    group->priority = priority;
    group->name = guest_string(load32(attribute + 4), load32(attribute));
    const std::lock_guard lock(g_mutex);
    group->id = g_next_group++;
    g_groups.emplace(group->id, group);
    store32(out, group->id);
    c.r[3] = kOk;
}

// sys_spu_thread_group_destroy(id)
void sys_spu_thread_group_destroy(Cpu& c) {
    std::shared_ptr<Group> group;
    {
        const std::lock_guard lock(g_mutex);
        const auto it = g_groups.find(static_cast<uint32_t>(c.r[3]));
        if (it == g_groups.end()) {
            c.r[3] = kEsrch;
            return;
        }
        if (it->second->running()) {
            c.r[3] = kEbusy;
            return;
        }
        group = it->second;
        g_groups.erase(it);
        for (const auto& thread : group->threads) g_threads.erase(thread->id);
    }
    for (const auto& thread : group->threads)
        if (thread->host.joinable()) thread->host.join();
    c.r[3] = kOk;
}

// sys_spu_thread_initialize(uint32_t* id, group, the thread's number in it, sys_spu_image_t* image,
//                           sys_spu_thread_attribute* {name, its length, option}, sys_spu_thread_argument* {four 64-bit arguments})
void sys_spu_thread_initialize(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), number = static_cast<uint32_t>(c.r[5]), image = static_cast<uint32_t>(c.r[6]),
                   attribute = static_cast<uint32_t>(c.r[7]), arguments = static_cast<uint32_t>(c.r[8]);
    if (!guest_span(out, 4) || !guest_span(image, 16) || (attribute && !guest_span(attribute, 8)) ||
        (arguments && !guest_span(arguments, 32))) {
        c.r[3] = kEfault;
        return;
    }
    const uint32_t file = load32(image + 8);
    auto program = program_at(file);
    if (!program) {
        qilin::rt::log("sys_spu_thread_initialize: invalid SPU program at %08x: %s", file, program.error().c_str());
        c.r[3] = kEinval;
        return;
    }
    if (!(*program)->lifted) {
        qilin::rt::log("sys_spu_thread_initialize: the game build has no lifted code for %s at %08x",
                       (*program)->image.name.c_str(), file);
        c.r[3] = kEnosys;
        return;
    }
    auto thread = std::make_shared<Thread>();
    thread->program = std::move(*program);
    const std::string& program_name = thread->program->image.name;
    thread->name = attribute ? guest_string(load32(attribute), load32(attribute + 4)) : std::string();
    if (thread->name.empty()) thread->name = program_name.empty() ? "(no name)" : program_name;
    if (arguments)
        for (unsigned i = 0; i < 4; ++i) thread->arguments[i] = load64(arguments + 8 * i);
    const std::lock_guard lock(g_mutex);
    const auto it = g_groups.find(static_cast<uint32_t>(c.r[4]));
    if (it == g_groups.end()) {
        c.r[3] = kEsrch;
        return;
    }
    Group& group = *it->second;
    if (number > 255) {
        c.r[3] = kEinval;
        return;
    }
    // The thread's number is its own (the game numbers the one thread of a group of one "1"), not a place below the group's size.
    if (group.threads.size() >= group.size ||
        std::ranges::any_of(group.threads, [number](const auto& member) { return member->number == number; })) {
        c.r[3] = kEbusy;
        return;
    }
    thread->group = &group;
    thread->number = number;
    thread->id = g_next_thread++;
    group.threads.push_back(thread);
    g_threads.emplace(thread->id, thread);
    store32(out, thread->id);
    qilin::rt::log("the game makes SPU thread %s in group %s: the program at %08x, arguments %llx %llx %llx %llx", thread->name.c_str(), group.name.c_str(),
                   file, static_cast<unsigned long long>(thread->arguments[0]), static_cast<unsigned long long>(thread->arguments[1]),
                   static_cast<unsigned long long>(thread->arguments[2]), static_cast<unsigned long long>(thread->arguments[3]));
    c.r[3] = kOk;
}

// sys_spu_thread_group_start(id): every thread of it starts its program from the beginning.
void sys_spu_thread_group_start(Cpu& c) {
    std::shared_ptr<Group> group;
    {
        const std::lock_guard lock(g_mutex);
        const auto it = g_groups.find(static_cast<uint32_t>(c.r[3]));
        if (it == g_groups.end()) {
            c.r[3] = kEsrch;
            return;
        }
        group = it->second;
        if (group->running() || group->threads.size() != group->size) {
            c.r[3] = group->running() ? kEbusy : kEstat;
            return;
        }
        group->run = std::make_shared<GroupRun>();
        group->run->alive = static_cast<uint32_t>(group->threads.size());
    }
    for (const auto& thread : group->threads)
        if (thread->host.joinable()) thread->host.join();  // (its last run, long over)
    // Workers can exit immediately. Publish all host handles before finish() can mark this run complete.
    const std::lock_guard lock(g_mutex);
    for (const auto& thread : group->threads) {
        prepare(*thread);
        thread->host = GuestThread([thread] { run_thread(*thread); });
    }
    c.r[3] = kOk;
}

// sys_spu_thread_group_join(id, int* cause, int* status): waits for the group to end; why it did (1: a thread ended the
// group; 2: every thread exited), and the status given.
void sys_spu_thread_group_join(Cpu& c) {
    const uint32_t cause = static_cast<uint32_t>(c.r[4]), status = static_cast<uint32_t>(c.r[5]);
    if ((cause && !guest_span(cause, 4)) || (status && !guest_span(status, 4))) {
        c.r[3] = kEfault;
        return;
    }
    Blocking blocking;  // (the core token while it waits: its SPU threads may wait on another guest thread)
    std::unique_lock lock(g_mutex);
    const auto it = g_groups.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_groups.end()) {
        c.r[3] = kEsrch;
        return;
    }
    const std::shared_ptr<GroupRun> run = it->second->run;
    // (A group never started has nothing to end: the wait below never ended, and the thread joining hung for ever.)
    if (!run) {
        c.r[3] = kEstat;
        return;
    }
    if (run->alive) blocking.release();
    wait_marked(run->changed, lock, [&] { return run->alive == 0; });
    if (cause) store32(cause, run->cause);
    if (status) store32(status, run->status);
    c.r[3] = kOk;
}

// sys_spu_thread_write_ls(thread, address, value, bytes: 1, 2, 4 or 8), sys_spu_thread_read_ls(thread, address, uint64_t* value, bytes)
void local_store_word(Cpu& c, bool write) {
    const uint32_t address = static_cast<uint32_t>(c.r[4]), bytes = static_cast<uint32_t>(c.r[6]);
    const uint32_t output = static_cast<uint32_t>(c.r[5]);
    if (!write && !guest_span(output, 8)) {
        c.r[3] = kEfault;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const auto thread = thread_of(c.r[3]);
    if (!thread) {
        c.r[3] = kEsrch;
        return;
    }
    if ((bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) || address > kSpuLocalStore - bytes || address % bytes || thread->ls.empty()) {
        c.r[3] = kEinval;
        return;
    }
    uint8_t* const p = thread->ls.data();
    if (write) {
        for (uint32_t i = 0; i < bytes; ++i) p[qilin::rt::spu::ls_index(address + i)] = static_cast<uint8_t>(c.r[5] >> (8 * (bytes - 1 - i)));
    } else {
        uint64_t value = 0;
        for (uint32_t i = 0; i < bytes; ++i) value = (value << 8) | p[qilin::rt::spu::ls_index(address + i)];
        store64(output, value);
    }
    c.r[3] = kOk;
}
void sys_spu_thread_write_ls(Cpu& c) { local_store_word(c, true); }
void sys_spu_thread_read_ls(Cpu& c) { local_store_word(c, false); }

// sys_spu_thread_write_spu_mb(thread, value): a word into the thread's mailbox.
void sys_spu_thread_write_spu_mb(Cpu& c) {
    std::shared_ptr<Thread> thread;
    {
        const std::lock_guard lock(g_mutex);
        thread = thread_of(c.r[3]);
    }
    if (!thread) {
        c.r[3] = kEsrch;
        return;
    }
    const std::lock_guard lock(thread->mutex);
    thread->push_incoming(static_cast<uint32_t>(c.r[4]));
    thread->arrived.notify_all();
    c.r[3] = kOk;
}

// sys_spu_thread_connect_event(thread, queue, type (1: the thread's own events), port 0 to 63), sys_spu_thread_disconnect_event(thread, type, port)
void sys_spu_thread_connect_event(Cpu& c) {
    const uint32_t queue = static_cast<uint32_t>(c.r[4]), type = static_cast<uint32_t>(c.r[5]), port = static_cast<uint32_t>(c.r[6]);
    std::shared_ptr<Thread> thread;
    {
        const std::lock_guard lock(g_mutex);
        thread = thread_of(c.r[3]);
    }
    if (!thread) {
        c.r[3] = kEsrch;
        return;
    }
    if (type != 1 || port > 63) {
        c.r[3] = kEinval;
        return;
    }
    // (A queue that isn't there is refused here, not found only when the SPU first sends, as an error in its mailbox.)
    if (!event_queue_exists(queue)) {
        c.r[3] = kEsrch;
        return;
    }
    const std::lock_guard lock(thread->mutex);
    if (thread->ports.contains(port)) {
        c.r[3] = kEisconn;
        return;
    }
    thread->ports[port] = queue;
    c.r[3] = kOk;
}
void sys_spu_thread_disconnect_event(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[4]), port = static_cast<uint32_t>(c.r[5]);
    std::shared_ptr<Thread> thread;
    {
        const std::lock_guard lock(g_mutex);
        thread = thread_of(c.r[3]);
    }
    if (!thread) {
        c.r[3] = kEsrch;
        return;
    }
    if (type != 1 || port > 63) {
        c.r[3] = kEinval;
        return;
    }
    const std::lock_guard lock(thread->mutex);
    c.r[3] = thread->ports.erase(port) ? kOk : kEnotconn;
}

// sys_spu_thread_bind_queue(thread, queue, the number the thread will know it by), sys_spu_thread_unbind_queue(thread, number)
void sys_spu_thread_bind_queue(Cpu& c) {
    const uint32_t queue = static_cast<uint32_t>(c.r[4]), number = static_cast<uint32_t>(c.r[5]);
    std::shared_ptr<Thread> thread;
    {
        const std::lock_guard lock(g_mutex);
        thread = thread_of(c.r[3]);
    }
    const uint32_t type = event_queue_type(queue);
    if (!thread || !type) {
        c.r[3] = kEsrch;
        return;
    }
    if (type != kEventQueueSpu) {
        c.r[3] = kEinval;
        return;
    }
    const std::lock_guard lock(thread->mutex);
    if (thread->queues.contains(number) || std::ranges::any_of(thread->queues, [queue](const auto& binding) { return binding.second == queue; })) {
        c.r[3] = kEbusy;
        return;
    }
    constexpr size_t kQueueSlots = 32;
    if (thread->queues.size() == kQueueSlots) {
        c.r[3] = kEagain;
        return;
    }
    thread->queues[number] = queue;
    c.r[3] = kOk;
}
void sys_spu_thread_unbind_queue(Cpu& c) {
    std::shared_ptr<Thread> thread;
    {
        const std::lock_guard lock(g_mutex);
        thread = thread_of(c.r[3]);
    }
    if (!thread) {
        c.r[3] = kEsrch;
        return;
    }
    const std::lock_guard lock(thread->mutex);
    c.r[3] = thread->queues.erase(static_cast<uint32_t>(c.r[4])) ? kOk : kEsrch;
}

constexpr NativeSystemCall kCalls[] = {
    {169, sys_spu_initialize},          {170, sys_spu_thread_group_create},   {171, sys_spu_thread_group_destroy},    {172, sys_spu_thread_initialize},
    {173, sys_spu_thread_group_start},  {178, sys_spu_thread_group_join},     {181, sys_spu_thread_write_ls},         {182, sys_spu_thread_read_ls},
    {190, sys_spu_thread_write_spu_mb}, {191, sys_spu_thread_connect_event},  {192, sys_spu_thread_disconnect_event}, {193, sys_spu_thread_bind_queue},
    {194, sys_spu_thread_unbind_queue},
};

constexpr NativeImport kImports[] = {
    {"sysPrxForUser", "sys_spu_image_import", sys_spu_image_import},
    {"sysPrxForUser", "sys_spu_image_close", sys_spu_image_close},
};

}  // namespace

std::span<const NativeSystemCall> spu_system_calls() { return kCalls; }
std::span<const NativeImport> spu_imports() { return kImports; }

// A SPURS task: a thread of no group, on a host thread kept for tasks (TaskHosts): at once, or after the task that started
// it, if one did. (spurs.cpp: what SPURS makes of it.)
bool start_spu_task(const SpuTaskSetup& setup, uint32_t id_out) {
    const Clock::time_point setup_start = Clock::now();
    auto program = program_at(setup.image);
    if (!program) {
        qilin::rt::log("SPURS taskset %08x task %u can't load the SPU program at %08x: %s",
                       setup.taskset, setup.id, setup.image, program.error().c_str());
        return false;
    }
    if (!(*program)->lifted) {
        qilin::rt::log("SPURS taskset %08x task %u can't run %s at %08x: the game build has no lifted code for it",
                       setup.taskset, setup.id, (*program)->image.name.c_str(), setup.image);
        return false;
    }
    auto thread = std::make_shared<Thread>();
    thread->program = std::move(*program);
    thread->name = thread->program->image.name;
    thread->task = true;
    thread->setup = setup;
    {
        const std::lock_guard lock(g_mutex);
        thread->id = g_next_thread++;
        g_threads.emplace(thread->id, thread);
    }
    if (id_out) store32(id_out, setup.id);
    // (The task's record is dropped when it ends: finish.)
    if (Thread* const starter = g_running_task) {
        let_go(*starter);  // (an earlier one)
        starter->successor = std::move(thread);
    } else {
        task_hosts().run(std::move(thread));
    }
    ++g_tasks_started;
    g_task_setup_ns += since_ns(setup_start);
    return true;
}

void spu_report() {
    qilin::rt::log("spu: %llu SPURS tasks started (%.0f ms starting them, %.0f ms loading them on their own threads)", static_cast<unsigned long long>(g_tasks_started.load()),
                   static_cast<double>(g_task_setup_ns.load()) / 1e6, static_cast<double>(g_task_load_ns.load()) / 1e6);
    using ull = unsigned long long;
    const auto idle = [](size_t i) { return ull{g_task_idle[i].load(std::memory_order_relaxed)}; };
    qilin::rt::log("spu: %llu host threads for them; starts on one that had waited under %u us: %llu, under %u: %llu, under %u: %llu, under %u: %llu, longer: %llu; %llu followed the task that started them, %llu were taken by a thread done with its own",
                   ull{g_task_hosts.load(std::memory_order_relaxed)}, kIdleBelow[0], idle(0), kIdleBelow[1], idle(1), kIdleBelow[2], idle(2), kIdleBelow[3], idle(3), idle(4),
                   ull{g_task_followed.load(std::memory_order_relaxed)}, ull{g_task_taken.load(std::memory_order_relaxed)});
    qilin::rt::log("spu: %zu local stores, %llu of their blocks opened by a write", g_store_count.load(std::memory_order_relaxed), ull{g_blocks_found.load(std::memory_order_relaxed)});
    struct Times {
        std::string name;
        uint64_t runs, ns, redone;
    };
    std::vector<Times> top;
    std::vector<Times> redone;  // (programs run as threads of a group, with lanes redone)
    {
        const std::lock_guard lock(g_programs_mutex);
        for (const auto& [address, program] : g_programs) {
            const uint64_t lanes = program->redone.load(std::memory_order_relaxed);
            if (const uint64_t runs = program->runs.load(std::memory_order_relaxed))
                top.push_back({program->image.name, runs, program->ns.load(std::memory_order_relaxed), lanes});
            else if (lanes)
                redone.push_back({program->image.name, 0, 0, lanes});
        }
    }
    std::ranges::sort(top, std::ranges::greater{}, &Times::ns);
    for (size_t i = 0; i < top.size(); ++i)
        qilin::rt::log("spu: task %s: %llu runs, %.0f ms in all, %.3f ms each; %llu float lanes done again the exact way", top[i].name.c_str(), ull{top[i].runs},
                       static_cast<double>(top[i].ns) / 1e6, static_cast<double>(top[i].ns) / 1e6 / static_cast<double>(top[i].runs), ull{top[i].redone});
    for (const Times& t : redone) qilin::rt::log("spu: program %s: %llu float lanes done again the exact way", t.name.c_str(), ull{t.redone});
    // A group's threads: how long each ran between its waits for the game (the sound core: once a sound period, 5.33 ms).
    const std::lock_guard lock(g_mutex);
    for (const auto& [id, thread] : g_threads) {
        if (thread->task) continue;
        if (const uint64_t waits = thread->waits.load(std::memory_order_relaxed)) {
            const double busy = static_cast<double>(thread->busy_ns.load(std::memory_order_relaxed)) / 1e6;
            qilin::rt::log("spu: thread %s: waited %llu times for the game, busy %.0f ms in all, %.3f ms between waits on average, %.2f ms at most", thread->name.c_str(),
                           ull{waits}, busy, busy / static_cast<double>(waits), static_cast<double>(thread->worst_busy_ns.load(std::memory_order_relaxed)) / 1e6);
        }
    }
}

bool spu_store_fault(uintptr_t address) {
    const size_t count = g_store_count.load(std::memory_order_acquire);
    for (Store& store : std::span(g_stores.data(), count)) {
        const uintptr_t at = address - reinterpret_cast<uintptr_t>(store.bytes);
        if (at >= kSpuLocalStore) continue;
        const uint32_t block = 1u << (at / kBlockBytes);
        if (store.open.load(std::memory_order_relaxed) & block) return false;
        if (!set_writable(store.bytes + at / kBlockBytes * kBlockBytes, kBlockBytes, true)) return false;
        store.open.fetch_or(block, std::memory_order_relaxed), store.found.fetch_or(block, std::memory_order_relaxed);
        return true;
    }
    return false;
}

std::mutex& spu_atomic_mutex() { return g_atomic; }
std::condition_variable& spu_atomic_changed() { return g_atomic_changed; }
void set_spu_atomic_watch(void (*watch)(uint32_t line)) { g_atomic_watch.store(watch); }

void forbid_spu_transfers(uint32_t address, uint32_t size, const char* what) {
    const std::lock_guard lock(g_forbidden_mutex);
    const size_t n = g_forbidden_count.load(std::memory_order_relaxed);
    if (n == kMostForbidden) fatal("more than %zu ranges of memory forbidden to SPU transfers (%s at %08x)", kMostForbidden, what, address);
    g_forbidden[n] = {address, size, what};
    g_forbidden_count.store(n + 1, std::memory_order_release);
}

}  // namespace rr7
