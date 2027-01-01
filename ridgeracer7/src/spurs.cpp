// cellSpurs: the system's manager of SPU work. A game makes a SPURS
// instance (a group of SPU threads running the library's own kernel), then
// tasksets and tasks for it to run.
//
// The kernel is the library's, an SPU program in the console's system
// software and not in the game; so SPURS is provided here natively, and
// what it runs is the game's own SPU programs, lifted.
#include <array>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <string>

#include "events.hpp"
#include "kernel.hpp"
#include "left_out.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

// The library's errors (the SDK's CELL_SPURS_CORE_ERROR_...).
constexpr uint64_t kInval = 0x80410702u, kNullPointer = 0x80410711u, kAlign = 0x80410710u, kStat = 0x8041070fu;
constexpr uint64_t kPortSearch = 0x80410705u, kPortBusy = 0x8041070au;
constexpr uint64_t kTaskAgain = 0x80410901u, kTaskBusy = 0x8041090au, kTaskStat = 0x8041090fu, kTaskShutdown = 0x80410920u;
constexpr uint64_t kTaskInval = 0x80410902u, kTaskAlign = 0x80410910u, kTaskNullPointer = 0x80410911u;
constexpr uint64_t kTaskNoSys = 0x80410903u, kTaskPerm = 0x80410909u;
constexpr uint64_t kTaskNoExec = 0x80410907u;
constexpr uint32_t kWorkloadCount = 16;
constexpr uint32_t kFirstDynamicPort = 16, kPortCount = 64;

struct PortConnection {
    uint32_t queue = 0;
    bool event_flag = false;
};
struct Instance {
    uint32_t spus = 0;
    int32_t spu_priority = 0, ppu_priority = 0;
    bool exit_if_no_work = false;
    std::array<PortConnection, kPortCount> ports{};
    uint16_t workloads = 0;              // occupied workload IDs, starting at the low bit
};
std::mutex g_mutex;
std::map<uint32_t, Instance> g_instances;  // by the address of the game's CellSpurs

uint32_t free_dynamic_port(const Instance& instance) {
    uint32_t port = kFirstDynamicPort;
    while (port < kPortCount && instance.ports[port].queue) ++port;
    return port;
}

struct Taskset {
    uint32_t spurs = 0;
    uint64_t argument = 0;
    uint8_t priority[8] = {};
    uint32_t max_contention = 0;
    uint32_t running = 0;      // tasks claimed for launch and not yet exited
    uint32_t workload = 0;
    bool shut_down = false;
    bool joining = false;
    uint32_t most_logged = 0;  // the most tasks at once already said in the log (note_crowd)
    uint64_t full_waits = 0;   // new tasks that waited for a free id (cellSpursCreateTask), for the log
};

// A taskset's first 128 bytes, as the SDK's code in the tasks reads and changes them (docs/runtime.md): masks of one bit a
// task (task 0 the top bit) at +0x00 running, +0x10 ready, +0x20 pending, +0x30 enabled, +0x40 signalled, +0x50 waiting;
// +0x60 the instance's address (as the kernel's 0x1C0); +0x74 the workload's number. Changed under the SPU's atomic lock.
constexpr uint32_t kTaskCount = 128;
constexpr uint32_t kRunning = 0x00, kReady = 0x10, kPending = 0x20, kEnabled = 0x30, kSignalled = 0x40, kWaiting = 0x50;
// A task's record, 48 bytes at +0x80 + 48 * id: its argument (16 bytes), its ELF's 64-bit address, its context save area,
// its local-store pattern (as the SDK's SPU-side cellSpursCreateTask writes one, at 0x3d40 in LightBlurFrameMove_r.elf;
// it then sets the task's bit at +0x20 and tells the kernel the workload has work).
constexpr uint32_t kTaskRecords = 0x80, kTaskRecord = 48, kTaskArgumentBytes = 16;
constexpr uint32_t kTasksetBytes = kTaskRecords + kTaskCount * kTaskRecord;
void watch_atomic_put(uint32_t line);

// RR7_SPURS=1: tasks started, ended, waiting and woken, and the PPU's waits on event flags, logged.
bool spurs_log() {
    static const bool on = std::getenv("RR7_SPURS") != nullptr;
    return on;
}

bool task_bit(uint32_t taskset, uint32_t mask, uint32_t id) { return (guest_memory()[taskset + mask + id / 8] >> (7 - id % 8)) & 1; }
void set_task_bit(uint32_t taskset, uint32_t mask, uint32_t id, bool on) {
    uint8_t& b = guest_memory()[taskset + mask + id / 8];
    const uint8_t bit = static_cast<uint8_t>(0x80u >> (id % 8));
    b = on ? static_cast<uint8_t>(b | bit) : static_cast<uint8_t>(b & ~bit);
}
std::condition_variable g_changed;  // a task exited (under g_mutex)
// How long a new task waits for a free id in a full taskset before it is refused (cellSpursCreateTask; tests shorten it).
std::chrono::milliseconds g_full_wait{5000};
// An SPU program's atomic put to a taskset's line (watch_atomic_put), with spu_atomic_mutex: what a task waiting to be
// signalled waits for, since only such a put sets its signalled bit. (Not spu_atomic_changed, which every atomic put to
// any line wakes: every waiting task would wake for each.)
std::condition_variable g_taskset_put;

// An event flag. It lives in the game's memory in the SDK's layout, since the game's SPU tasks change it themselves, with the
// SDK's code linked into them (seen in LightBlurFrameMove_r.elf at 0x46d8: an atomic update of the 128-byte line, then an
// event thrown to the PPU). What that code reads and writes, so what this runtime keeps there:
//   +0 the sixteen event bits; +4 the bits the PPU waits for and +6 how (0 any of them, 1 all); +7 set when the PPU is
//   woken, with the bits it got at +0x30; +12 the SPU port to wake it through; +14 the direction (0 SPU to SPU, 1 SPU to
//   PPU, 2 PPU to SPU: an SPU setting that is refused); +15 the clearing (0: the bits a waiter gets are cleared).
// *The port is 0xff until a queue is attached: a stated choice (the task's code sends to no port above 63).*
constexpr uint32_t kFlagEvents = 0, kFlagPpuMask = 4, kFlagPpuMode = 6, kFlagPpuWoken = 7, kFlagPort = 12, kFlagDirection = 14, kFlagClear = 15,
                   kFlagPpuGot = 0x30;
constexpr uint32_t kFlagSpuToPpu = 1, kFlagAnyToAny = 3;
struct EventFlag {
    uint32_t spurs = 0, taskset = 0, queue = 0, port = 0;
    uint32_t direction = 0;
};
std::map<uint32_t, EventFlag> g_flags;  // by the address of the game's CellSpursEventFlag
std::map<uint32_t, Taskset> g_tasksets;  // by the address of the game's CellSpursTaskset

// cellSpursInitialize(CellSpurs* spurs, SPUs, the SPU threads' priority, the handler thread's priority, exit when there is no work)
void cellSpursInitialize(Cpu& c) {
    const uint32_t spurs = static_cast<uint32_t>(c.r[3]), spus = static_cast<uint32_t>(c.r[4]);
    if (!spurs) {
        c.r[3] = kNullPointer;
        return;
    }
    if (spurs & 127) {
        c.r[3] = kAlign;
        return;
    }
    if (spus == 0 || spus > 6) {
        c.r[3] = kInval;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (g_instances.contains(spurs)) {
        c.r[3] = kStat;
        return;
    }
    const Instance instance{spus, static_cast<int32_t>(c.r[5]), static_cast<int32_t>(c.r[6]), c.r[7] != 0, {}};
    qilin::rt::log("the game starts SPURS at %08x: %u SPUs, SPU priority %d, PPU priority %d%s", spurs, spus, instance.spu_priority, instance.ppu_priority,
                   instance.exit_if_no_work ? ", exiting when there is no work" : "");
    g_instances.emplace(spurs, instance);
    set_spu_atomic_watch(watch_atomic_put);
    c.r[3] = kOk;
}

// cellSpursAttachLv2EventQueue(spurs, queue, uint8_t* port, dynamic)
// Lets the SPURS instance's SPU programs send events to a queue, through one of 64 ports. With
// `dynamic` the library picks a free port from 16 up and writes it to *port; otherwise *port is the one wanted.
void cellSpursAttachLv2EventQueue(Cpu& c) {
    const uint32_t spurs = static_cast<uint32_t>(c.r[3]), queue = static_cast<uint32_t>(c.r[4]), port_at = static_cast<uint32_t>(c.r[5]);
    const bool dynamic = c.r[6] != 0;
    if (!spurs || !port_at) {
        c.r[3] = kNullPointer;
        return;
    }
    if (spurs & 127) {
        c.r[3] = kAlign;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const auto it = g_instances.find(spurs);
    if (it == g_instances.end()) {
        c.r[3] = kStat;
        return;
    }
    Instance& instance = it->second;
    const uint32_t port = dynamic ? free_dynamic_port(instance) : guest_memory()[port_at];
    // (A queue that isn't one: the SPU threads' connection to it fails, as the kernel's would, rather than the port being
    // taken for events sent to nothing. A port past the 64: the library's argument error, not the end of the game.)
    if (!event_queue_exists(queue)) {
        c.r[3] = kEsrch;
        return;
    }
    if (port >= kPortCount) {
        c.r[3] = dynamic ? kPortBusy : kInval;
        return;
    }
    auto& connection = instance.ports[port];
    if (connection.queue) {
        c.r[3] = kPortBusy;
        return;
    }
    connection = {queue, false};
    guest_memory()[port_at] = static_cast<uint8_t>(port);
    c.r[3] = kOk;
}

// cellSpursCreateTaskset(spurs, CellSpursTaskset* taskset, argument, const uint8_t priority[8], the most SPUs to run it at once)
// The instance's SPUs take up the taskset by the priority given for each SPU (0: never).
void cellSpursCreateTaskset(Cpu& c) {
    const uint32_t spurs = static_cast<uint32_t>(c.r[3]), taskset = static_cast<uint32_t>(c.r[4]), priority = static_cast<uint32_t>(c.r[6]);
    if (!spurs || !taskset || !priority) {
        c.r[3] = kNullPointer;
        return;
    }
    if ((spurs & 127) || (taskset & 127)) {
        c.r[3] = kAlign;
        return;
    }
    if (taskset > UINT32_MAX - (kTasksetBytes - 1) || priority > UINT32_MAX - 7) {
        c.r[3] = kTaskInval;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (!g_instances.contains(spurs) || g_tasksets.contains(taskset)) {
        c.r[3] = kStat;
        return;
    }
    Taskset t;
    t.spurs = spurs;
    t.argument = c.r[5];
    for (uint32_t i = 0; i < 8; ++i) t.priority[i] = guest_memory()[priority + i];
    t.max_contention = static_cast<uint32_t>(c.r[7]);
    Instance& instance = g_instances.at(spurs);
    t.workload = static_cast<uint32_t>(std::countr_one(instance.workloads));
    if (t.workload == kWorkloadCount) {
        c.r[3] = kTaskAgain;
        return;
    }
    try {
        g_tasksets.emplace(taskset, t);
    } catch (const std::bad_alloc&) {
        c.r[3] = kTaskAgain;
        return;
    }
    instance.workloads |= static_cast<uint16_t>(1u << t.workload);
    {
        const std::lock_guard atomic(spu_atomic_mutex());
        std::memset(guest_memory() + taskset, 0, 128);
        store32(taskset + 0x64, spurs);
        store32(taskset + 0x74, t.workload);
    }
    qilin::rt::log("the game makes a SPURS taskset at %08x: priorities %u %u %u %u %u %u %u %u, on %u SPUs at most", taskset, t.priority[0], t.priority[1], t.priority[2],
                   t.priority[3], t.priority[4], t.priority[5], t.priority[6], t.priority[7], t.max_contention);
    c.r[3] = kOk;
}

// With both locks held, claim the task before dropping the locks to launch it. Another atomic put must not launch
// it again, and a join must count it even if its host thread has not started.
void claim_task(Taskset& t, uint32_t taskset, uint32_t id) {
    set_task_bit(taskset, kPending, id, false);
    set_task_bit(taskset, kRunning, id, true);
    ++t.running;
}

// Starts a claimed task from its record, on a host thread (spu.cpp), with the kernel's calls answered here.
bool start_task(uint32_t taskset, uint32_t id, uint32_t id_out = 0) {
    uint32_t spurs, workload, elf;
    std::array<uint32_t, 4> r3{}, r4{};
    {
        const std::lock_guard lock(g_mutex);
        const Taskset& t = g_tasksets.at(taskset);
        spurs = t.spurs, workload = t.workload;
        r4[0] = static_cast<uint32_t>(t.argument >> 32), r4[1] = static_cast<uint32_t>(t.argument);
        const std::lock_guard atomic(spu_atomic_mutex());
        const uint32_t record = taskset + kTaskRecords + kTaskRecord * id;
        for (unsigned i = 0; i < 4; ++i) r3[i] = load32(record + 4 * i);
        if (load32(record + 16) != 0) qilin::rt::fatal("taskset %08x task %u: an ELF above 4 GiB", taskset, id);
        elf = load32(record + 20);
    }
    if (spurs_log()) qilin::rt::log("(spurs) taskset %08x starts task %u: the program at %08x, argument %08x %08x %08x %08x", taskset, id, elf, r3[0], r3[1], r3[2], r3[3]);
    const SpuTaskSetup setup{.image = elf, .spurs = spurs, .taskset = taskset, .workload = workload, .id = id, .r3 = r3, .r4 = r4};
    if (start_spu_task(setup, id_out)) return true;
    spurs_task_exited(setup, static_cast<uint32_t>(kTaskNoExec));
    return false;
}

// After an SPU program's atomic put, launch the tasks it marked pending (the SDK's SPU-side cellSpursCreateTask).
void watch_atomic_put(uint32_t line) {
    std::array<uint32_t, kTaskCount> fresh;
    size_t count = 0;
    {
        const std::lock_guard lock(g_mutex);
        const auto it = g_tasksets.find(line);
        if (it == g_tasksets.end()) return;
        g_taskset_put.notify_all();  // (the put is done: a waiter has seen it, or waits and is woken)
        const std::lock_guard atomic(spu_atomic_mutex());
        for (uint32_t base = 0; base < kTaskCount; base += 32) {
            uint32_t pending = load32(line + kPending + base / 8);
            while (pending) {
                const auto bit = static_cast<uint32_t>(std::countl_zero(pending));
                const uint32_t id = base + bit;
                pending &= ~(0x80000000u >> bit);
                if (!task_bit(line, kEnabled, id)) {  // (no such task: SPURS runs those that are both)
                    note_left_out("taskset %08x: task %u marked to run, and not enabled", line, id);
                    set_task_bit(line, kPending, id, false);
                    continue;
                }
                claim_task(it->second, line, id);
                fresh[count++] = id;
            }
        }
    }
    for (size_t i = 0; i < count; ++i)
        if (!start_task(line, fresh[i])) note_left_out("taskset %08x: the SPU submitted task %u without executable code: ended with SPURS's error for it", line, fresh[i]);
}

// With both locks held: a taskset with 32 tasks at once, 64, 96, or full (GitHub issue 42: a phone reached 33, and the log
// didn't say what they were). A task's bits all go when it ends, so these are tasks still running, or waiting for a signal:
// how many of each, and the programs, tell a slow machine's pile from a task that never ends.
void note_crowd(Taskset& t, uint32_t taskset, uint32_t at_once) {
    if (at_once < 32 || at_once < t.most_logged + 32) return;
    t.most_logged = at_once / 32 * 32;
    uint32_t waiting = 0;
    std::map<uint32_t, uint32_t> programs;
    for (uint32_t id = 0; id < kTaskCount; ++id) {
        if (!task_bit(taskset, kEnabled, id)) continue;
        waiting += task_bit(taskset, kWaiting, id);
        ++programs[load32(taskset + kTaskRecords + kTaskRecord * id + 20)];
    }
    std::string list;
    for (const auto& [address, count] : programs) {
        char text[40];
        std::snprintf(text, sizeof text, "%s%u of %08x", list.empty() ? "" : ", ", count, address);
        list += text;
    }
    qilin::rt::log("(spurs) taskset %08x has %u tasks at once, of %u it can hold; %u wait for a signal; their programs: %s", taskset, at_once, kTaskCount,
                   waiting, list.c_str());
}

// cellSpursCreateTask(taskset, uint32_t* task id, the task's SPU program (an ELF), context save area, its size, CellSpursTaskLsPattern*, CellSpursTaskArgument*)
// The task is run at once, on a host thread of its own, as an SPU program (spu.cpp): $3 its argument (16 bytes), $4 the
// taskset's (in the first doubleword), as the SDK's task entry main(qword, uint64) takes them. *Not as SPURS does it: no
// SPU is shared between tasks and none waits for one (but a task another started, for that one to end or wait: spu.cpp); a context save area is never used, since no task is ever
// swapped out. The game's tasks seen so far call nothing of a SPURS kernel and end as SPU threads do (stop 0x102).*
void cellSpursCreateTask(Cpu& c) {
    const uint32_t taskset = static_cast<uint32_t>(c.r[3]), id_out = static_cast<uint32_t>(c.r[4]), elf = static_cast<uint32_t>(c.r[5]),
                   argument = static_cast<uint32_t>(c.r[9]);
    if (!taskset || !id_out || !elf) {
        c.r[3] = kTaskNullPointer;
        return;
    }
    if (taskset & 127) {
        c.r[3] = kTaskAlign;
        return;
    }
    if (id_out > UINT32_MAX - 3 || argument > UINT32_MAX - (kTaskArgumentBytes - 1)) {
        c.r[3] = kTaskInval;
        return;
    }
    uint32_t id = 0;
    {
        Blocking blocking;  // (the core token while it waits for a free id: the tasks that end may need it)
        std::unique_lock lock(g_mutex);
        const auto deadline = std::chrono::steady_clock::now() + g_full_wait;
        bool waited = false;
        std::unique_lock<std::mutex> atomic;
        for (;;) {
            const auto it = g_tasksets.find(taskset);
            if (it == g_tasksets.end()) {
                c.r[3] = kTaskStat;
                return;
            }
            if (it->second.shut_down) {
                c.r[3] = kTaskShutdown;
                return;
            }
            atomic = std::unique_lock(spu_atomic_mutex());
            // The first id free, as the SDK's code in the tasks picks one (the first not enabled).
            id = 0;
            while (id < kTaskCount && task_bit(taskset, kEnabled, id)) ++id;
            note_crowd(it->second, taskset, id);  // (every id below this one is in use)
            if (id < kTaskCount) break;
            atomic.unlock();
            // Full. A console's SPUs (four for this taskset) keep up with the game, so it never meets this; here each task
            // runs on a host thread of its own, and a slow or hot phone can fall behind the game making them (GitHub issue
            // 42: a stop at 33 tasks, in v0.17.6, when there were 32). So the game's new task waits for one to end, as
            // its thread would wait behind busy SPUs, rather than being refused: the game may not expect the refusal.
            // Refused (AGAIN, the library's answer) only if none ends in that time.
            if (std::chrono::steady_clock::now() >= deadline) {
                qilin::rt::log("(spurs) taskset %08x: none of its %u tasks ended in %lld ms, so the game's new one is refused (AGAIN)", taskset, kTaskCount,
                               static_cast<long long>(g_full_wait.count()));
                c.r[3] = kTaskAgain;
                return;
            }
            if (!waited && it->second.full_waits++ == 0)
                qilin::rt::log("(spurs) taskset %08x has all %u of its tasks at work: the game's new task waits for one to end (said once)", taskset, kTaskCount);
            waited = true;
            blocking.release();
            g_changed.wait_until(lock, deadline);
        }
        const auto it = g_tasksets.find(taskset);
        const uint32_t record = taskset + kTaskRecords + kTaskRecord * id;
        uint8_t* const entry = guest_memory() + record;
        if (argument) std::memmove(entry, guest_memory() + argument, kTaskArgumentBytes);
        else std::memset(entry, 0, kTaskArgumentBytes);
        std::memset(entry + kTaskArgumentBytes, 0, kTaskRecord - kTaskArgumentBytes);
        store32(record + 20, elf);
        set_task_bit(taskset, kEnabled, id, true);
        claim_task(it->second, taskset, id);
    }
    c.r[3] = start_task(taskset, id, id_out) ? kOk : kTaskNoExec;
}

// cellSpursShutdownTaskset(taskset): no more tasks; it ends when those running have exited.
void cellSpursShutdownTaskset(Cpu& c) {
    const uint32_t taskset = static_cast<uint32_t>(c.r[3]);
    if (!taskset || (taskset & 127)) {
        c.r[3] = taskset ? kTaskAlign : kTaskNullPointer;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const auto it = g_tasksets.find(taskset);
    if (it == g_tasksets.end()) {
        c.r[3] = kTaskStat;
        return;
    }
    it->second.shut_down = true;
    c.r[3] = kOk;
}

// cellSpursJoinTaskset(taskset): waits for every task to have exited, and forgets the taskset.
void cellSpursJoinTaskset(Cpu& c) {
    const uint32_t taskset = static_cast<uint32_t>(c.r[3]);
    Blocking blocking;  // (the core token while it waits: its tasks may wait on another guest thread)
    std::unique_lock lock(g_mutex);
    const auto it = g_tasksets.find(taskset);
    if (it == g_tasksets.end() || it->second.joining) {
        c.r[3] = kTaskStat;
        return;
    }
    // Give one caller ownership of the join so a second waiter cannot remove a new taskset at the same address.
    Taskset& t = it->second;
    t.joining = true;
    if (t.running != 0) blocking.release();
    wait_marked(g_changed, lock, [&] { return t.running == 0; });
    g_instances.at(t.spurs).workloads &= static_cast<uint16_t>(~(1u << t.workload));
    g_tasksets.erase(it);
    c.r[3] = kOk;
}

// cellSpursFinalize(spurs): the instance ends; its tasksets must be over.
void cellSpursFinalize(Cpu& c) {
    const uint32_t spurs = static_cast<uint32_t>(c.r[3]);
    if (!spurs || (spurs & 127)) {
        c.r[3] = spurs ? kAlign : kNullPointer;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const auto instance = g_instances.find(spurs);
    if (instance == g_instances.end() || instance->second.workloads) {
        c.r[3] = kStat;
        return;
    }
    for (const auto& connection : instance->second.ports) {
        if (connection.event_flag) {
            c.r[3] = kPortBusy;
            return;
        }
    }
    std::erase_if(g_flags, [spurs](const auto& item) { return item.second.spurs == spurs; });
    g_instances.erase(instance);
    c.r[3] = kOk;
}

// cellSpursDetachLv2EventQueue(spurs, port)
void cellSpursDetachLv2EventQueue(Cpu& c) {
    const auto spurs = static_cast<uint32_t>(c.r[3]), port = static_cast<uint32_t>(c.r[4]);
    if (!spurs || (spurs & 127) || port >= kPortCount) {
        c.r[3] = !spurs ? kNullPointer : (spurs & 127) ? kAlign : kInval;
        return;
    }
    const std::lock_guard lock(g_mutex);
    const auto it = g_instances.find(spurs);
    if (it == g_instances.end()) {
        c.r[3] = kStat;
        return;
    }
    auto& connection = it->second.ports[port];
    if (!connection.queue || connection.event_flag) {
        c.r[3] = kPortSearch;
        return;
    }
    connection = {};
    c.r[3] = kOk;
}

// ---- event flags (above: their layout)

uint16_t half(uint32_t at) { return static_cast<uint16_t>((guest_memory()[at] << 8) | guest_memory()[at + 1]); }
void set_half(uint32_t at, uint16_t v) { guest_memory()[at] = static_cast<uint8_t>(v >> 8), guest_memory()[at + 1] = static_cast<uint8_t>(v); }

// The SPU clears the mask before waking the PPU. The wake remains pending until the waiter consumes it.
bool flag_wait_pending(uint32_t flag) { return half(flag + kFlagPpuMask) || guest_memory()[flag + kFlagPpuWoken]; }

EventFlag* flag_at(uint32_t address) {
    const auto it = g_flags.find(address);
    return it == g_flags.end() ? nullptr : &it->second;
}

// _cellSpursEventFlagInitialize(spurs, taskset, CellSpursEventFlag* flag, clear mode (0 automatic, 1 manual), direction)
void cellSpursEventFlagInitialize(Cpu& c) {
    const uint32_t spurs = static_cast<uint32_t>(c.r[3]), taskset = static_cast<uint32_t>(c.r[4]), flag = static_cast<uint32_t>(c.r[5]);
    const uint32_t clear_mode = static_cast<uint32_t>(c.r[6]), direction = static_cast<uint32_t>(c.r[7]);
    if (!flag || (!spurs && !taskset)) {
        c.r[3] = kTaskNullPointer;
        return;
    }
    if ((spurs | taskset | flag) & 127) {
        c.r[3] = kTaskAlign;
        return;
    }
    if (clear_mode > 1 || direction > kFlagAnyToAny) {
        c.r[3] = kTaskInval;
        return;
    }
    const std::lock_guard lock(g_mutex);
    uint32_t instance = spurs;
    if (taskset) {
        const auto it = g_tasksets.find(taskset);
        if (it == g_tasksets.end()) {
            c.r[3] = kTaskStat;
            return;
        }
        instance = it->second.spurs;
    }
    if (!g_instances.contains(instance)) {
        c.r[3] = kTaskStat;
        return;
    }
    if (const auto old = g_flags.find(flag); old != g_flags.end() && old->second.queue) {
        c.r[3] = kTaskStat;
        return;
    }
    g_flags[flag] = EventFlag{.spurs = instance, .taskset = taskset, .direction = direction};
    const std::lock_guard atomic(spu_atomic_mutex());
    std::memset(guest_memory() + flag, 0, 128);
    guest_memory()[flag + kFlagPort] = 0xff;
    guest_memory()[flag + kFlagDirection] = static_cast<uint8_t>(direction);
    guest_memory()[flag + kFlagClear] = static_cast<uint8_t>(clear_mode);
    c.r[3] = kOk;
}

// cellSpursEventFlagAttachLv2EventQueue(flag): a queue of the runtime's, attached to the SPURS instance on a free port
// from 16 (*as cellSpursAttachLv2EventQueue's dynamic ports: a stated choice*), the port written where the tasks read it.
void cellSpursEventFlagAttachLv2EventQueue(Cpu& c) {
    const uint32_t flag = static_cast<uint32_t>(c.r[3]);
    if (!flag || (flag & 127)) {
        c.r[3] = flag ? kTaskAgain : kTaskNullPointer;
        return;
    }
    const std::lock_guard lock(g_mutex);
    EventFlag* f = flag_at(flag);
    if (!f || f->queue) {
        c.r[3] = kTaskStat;
        return;
    }
    if (f->direction != kFlagSpuToPpu && f->direction != kFlagAnyToAny) {
        c.r[3] = kTaskPerm;
        return;
    }
    Instance& instance = g_instances.at(f->spurs);
    const uint32_t port = free_dynamic_port(instance);
    if (port == kPortCount) {
        c.r[3] = kTaskBusy;
        return;
    }
    f->queue = make_event_queue(127);
    if (!f->queue) {
        c.r[3] = kTaskAgain;
        return;
    }
    f->port = port;
    instance.ports[port] = {f->queue, true};
    const std::lock_guard atomic(spu_atomic_mutex());
    guest_memory()[flag + kFlagPort] = static_cast<uint8_t>(port);
    c.r[3] = kOk;
}
// cellSpursEventFlagDetachLv2EventQueue(flag)
void cellSpursEventFlagDetachLv2EventQueue(Cpu& c) {
    const uint32_t flag = static_cast<uint32_t>(c.r[3]);
    if (!flag || (flag & 127)) {
        c.r[3] = flag ? kTaskAgain : kTaskNullPointer;
        return;
    }
    const std::lock_guard lock(g_mutex);
    EventFlag* f = flag_at(flag);
    if (f && f->direction != kFlagSpuToPpu && f->direction != kFlagAnyToAny) {
        c.r[3] = kTaskPerm;
        return;
    }
    if (!f || !f->queue) {
        c.r[3] = kTaskStat;
        return;
    }
    const std::lock_guard atomic(spu_atomic_mutex());
    if (flag_wait_pending(flag)) {
        c.r[3] = kTaskBusy;
        return;
    }
    if (const auto it = g_instances.find(f->spurs); it != g_instances.end()) it->second.ports[f->port] = {};
    destroy_event_queue(f->queue);  // (the game attaches and detaches each flag every frame)
    f->queue = 0;
    guest_memory()[flag + kFlagPort] = 0xff;
    c.r[3] = kOk;
}

// cellSpursEventFlagSet(flag, bits) from the PPU: waking SPU tasks would need SPURS's signals, which aren't provided.
void cellSpursEventFlagSet(Cpu& c) {
    const uint32_t flag = static_cast<uint32_t>(c.r[3]);
    if (!flag || (flag & 127)) {
        c.r[3] = flag ? kTaskAlign : kTaskNullPointer;
        return;
    }
    {
        const std::lock_guard lock(g_mutex);
        const EventFlag* f = flag_at(flag);
        if (!f) {
            c.r[3] = kTaskStat;
            return;
        }
        if (f->direction != kFlagSpuToPpu && f->direction != kFlagAnyToAny) {
            c.r[3] = kTaskPerm;
            return;
        }
    }
    qilin::rt::fatal("cellSpursEventFlagSet from the PPU on flag %08x (waking SPU tasks isn't provided yet)", flag);
}

// cellSpursEventFlagWait(flag, uint16_t* bits, mode (0 any, 1 all)): as the tasks' own code treats a waiting PPU (above).
// The bits it gets, it gives back in *bits.
void cellSpursEventFlagWait(Cpu& c) {
    const uint32_t flag = static_cast<uint32_t>(c.r[3]), bits_at = static_cast<uint32_t>(c.r[4]), mode = static_cast<uint32_t>(c.r[5]);
    if (!flag || !bits_at) {
        c.r[3] = kTaskNullPointer;
        return;
    }
    if (flag & 127) {
        c.r[3] = kTaskAlign;
        return;
    }
    if (mode > 1 || bits_at == UINT32_MAX) {
        c.r[3] = kTaskInval;
        return;
    }
    uint16_t wanted;
    uint32_t queue;
    uint16_t got = 0;
    {
        const std::lock_guard lock(g_mutex);
        const EventFlag* f = flag_at(flag);
        if (f && f->direction != kFlagSpuToPpu) {
            c.r[3] = f->direction == kFlagAnyToAny ? kTaskNoSys : kTaskPerm;
            return;
        }
        if (!f || !f->queue) {
            c.r[3] = kTaskStat;
            return;
        }
        queue = f->queue;
        const std::lock_guard atomic(spu_atomic_mutex());
        wanted = half(bits_at);
        if (flag_wait_pending(flag)) {
            c.r[3] = kTaskBusy;
            return;
        }
        const uint16_t events = half(flag + kFlagEvents);
        const uint16_t matched = events & wanted;
        if (spurs_log())
            qilin::rt::log("(spurs) the PPU waits on flag %08x for %04x (mode %u): events %04x, line %08x %08x %08x %08x", flag, wanted, mode, events, load32(flag), load32(flag + 4),
                           load32(flag + 8), load32(flag + 12));
        if (mode == 1 ? matched == wanted : matched != 0) {
            got = matched;
            if (guest_memory()[flag + kFlagClear] == 0) set_half(flag + kFlagEvents, static_cast<uint16_t>(events & ~matched));
        } else if (wanted) {
            set_half(flag + kFlagPpuMask, wanted);
            guest_memory()[flag + kFlagPpuMode] = static_cast<uint8_t>(mode);
            guest_memory()[flag + kFlagPpuWoken] = 0;
        }
    }
    // Woken by a task: it has cleared the mask, set +7 and left the bits at +0x30, and thrown an event to the queue.
    while (wanted && !got) {
        Event event;
        const auto received = receive_event(queue, event);
        const std::lock_guard atomic(spu_atomic_mutex());
        if (received != kOk) {
            set_half(flag + kFlagPpuMask, 0);
            guest_memory()[flag + kFlagPpuWoken] = 0;
            set_half(flag + kFlagPpuGot, 0);
            c.r[3] = kTaskStat;
            return;
        }
        if (guest_memory()[flag + kFlagPpuWoken]) {
            got = half(flag + kFlagPpuGot);
            guest_memory()[flag + kFlagPpuWoken] = 0;
            set_half(flag + kFlagPpuGot, 0);
        }
    }
    if (spurs_log()) qilin::rt::log("(spurs) the PPU's wait on flag %08x gets %04x", flag, got);
    set_half(bits_at, got);
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"cellSpurs", "cellSpursShutdownTaskset", cellSpursShutdownTaskset},
    {"cellSpurs", "cellSpursJoinTaskset", cellSpursJoinTaskset},
    {"cellSpurs", "cellSpursFinalize", cellSpursFinalize},
    {"cellSpurs", "cellSpursDetachLv2EventQueue", cellSpursDetachLv2EventQueue},
    {"cellSpurs", "_cellSpursEventFlagInitialize", cellSpursEventFlagInitialize},
    {"cellSpurs", "cellSpursEventFlagAttachLv2EventQueue", cellSpursEventFlagAttachLv2EventQueue},
    {"cellSpurs", "cellSpursEventFlagDetachLv2EventQueue", cellSpursEventFlagDetachLv2EventQueue},
    {"cellSpurs", "cellSpursEventFlagSet", cellSpursEventFlagSet},
    {"cellSpurs", "cellSpursEventFlagWait", cellSpursEventFlagWait},
    {"cellSpurs", "cellSpursCreateTaskset", cellSpursCreateTaskset},
    {"cellSpurs", "cellSpursCreateTask", cellSpursCreateTask},
    {"cellSpurs", "cellSpursAttachLv2EventQueue", cellSpursAttachLv2EventQueue},
    {"cellSpurs", "cellSpursInitialize", cellSpursInitialize},
};

}  // namespace

std::span<const NativeImport> spurs_imports() { return kImports; }

// For the watchdog, when the game stands still: a game's thread waiting for a taskset's end or for an event flag says
// nothing of the task that should answer it.
void spurs_report() {
    const std::lock_guard lock(g_mutex);
    const std::lock_guard atomic(spu_atomic_mutex());
    for (const auto& [address, t] : g_tasksets) {
        std::string tasks;
        uint32_t waiting = 0, listed = 0;
        for (uint32_t id = 0; id < kTaskCount; ++id) {
            if (!task_bit(address, kEnabled, id)) continue;
            const bool waits = task_bit(address, kWaiting, id);
            waiting += waits;
            if (++listed > 8) continue;
            char text[64];
            std::snprintf(text, sizeof text, "%s%u (program at %08x%s)", tasks.empty() ? ": " : ", ", id, load32(address + kTaskRecords + kTaskRecord * id + 20),
                          waits ? ", waits for a signal" : "");
            tasks += text;
        }
        if (listed > 8) tasks += ", ...";
        qilin::rt::log("watch: SPURS taskset %08x: %u tasks begun and not ended, %u of them waiting for a signal%s%s", address, t.running, waiting,
                       t.joining ? "; the game waits for them all to end" : "", tasks.c_str());
    }
    for (const auto& [address, f] : g_flags)
        if (const uint16_t wanted = half(address + kFlagPpuMask))
            qilin::rt::log("watch: the game waits on SPURS event flag %08x for %s of the bits %04x; it has %04x", address,
                           guest_memory()[address + kFlagPpuMode] == 1 ? "all" : "any", wanted, half(address + kFlagEvents));
}

// ---- the kernel's part in a task (machine.hpp), on the task's host thread

void spurs_set_full_wait(std::chrono::milliseconds wait) {
    const std::lock_guard lock(g_mutex);
    g_full_wait = wait;
}

uint32_t spurs_port_queue(uint32_t spurs, uint32_t port) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_instances.find(spurs);
    if (it == g_instances.end() || port >= kPortCount) return 0;
    return it->second.ports[port].queue;
}

void spurs_task_exited(const SpuTaskSetup& task, uint32_t) {
    const uint32_t taskset = task.taskset, id = task.id;
    if (spurs_log()) qilin::rt::log("(spurs) taskset %08x task %u ends", taskset, id);
    // The task's bits and this runtime's record of it change together (under both locks, as watch_atomic_put takes
    // them): otherwise a task made again with the same id in between would be missed, or taken for this one.
    const std::lock_guard lock(g_mutex);
    Taskset& t = g_tasksets.at(taskset);
    {
        const std::lock_guard atomic(spu_atomic_mutex());
        for (const uint32_t mask : {kRunning, kReady, kPending, kEnabled, kSignalled, kWaiting}) set_task_bit(taskset, mask, id, false);
        --t.running;
        spu_atomic_changed().notify_all();
    }
    g_changed.notify_all();
}

// The kernel's wait: a task not yet signalled is waiting, not running, until it is (cellSpursSendSignal in the tasks sets
// the signalled bit); the signal is used up.
void spurs_task_wait_signal(const SpuTaskSetup& task) {
    const uint32_t taskset = task.taskset, id = task.id;
    std::unique_lock atomic(spu_atomic_mutex());
    if (spurs_log()) qilin::rt::log("(spurs) taskset %08x task %u waits%s", taskset, id, task_bit(taskset, kSignalled, id) ? " (signalled already)" : "");
    if (!task_bit(taskset, kSignalled, id)) {
        set_task_bit(taskset, kRunning, id, false);
        set_task_bit(taskset, kWaiting, id, true);
        spu_atomic_changed().notify_all();
        wait_marked(g_taskset_put, atomic, [&] { return task_bit(taskset, kSignalled, id); });
        set_task_bit(taskset, kWaiting, id, false);
        set_task_bit(taskset, kRunning, id, true);
        if (spurs_log()) qilin::rt::log("(spurs) taskset %08x task %u is signalled", taskset, id);
    }
    set_task_bit(taskset, kSignalled, id, false);
}

}  // namespace rr7
