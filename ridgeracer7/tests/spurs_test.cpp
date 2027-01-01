// Exercise task allocation and the SPU atomic-put callback with a worker that holds tasks open.
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "events.hpp"
#include "kernel.hpp"
#include "qilin/rt/report.hpp"

namespace {

constexpr uint32_t kSpurs = 0x80, kTaskset = 0x100, kPriority = 0x1a00, kIdOut = 0x1a10, kElf = 0x1b00;
constexpr uint32_t kTaskCount = 128;
std::array<uint8_t, 0x40000> memory{};
std::mutex atomic_mutex;
std::condition_variable atomic_changed;
void (*atomic_watch)(uint32_t) = nullptr;
std::vector<rr7::SpuTaskSetup> launches;
bool load_task_image = true;
std::string log_text;
std::mutex join_mutex;
std::condition_variable join_changed;
bool join_waiting = false;

void check(bool ok, const char* message) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
}

uint64_t call(std::string_view name, const rr7::Cpu& args) {
    rr7::Cpu c = args;
    for (const auto& entry : rr7::spurs_imports()) {
        if (entry.name != name) continue;
        entry.handler(c);
        return c.r[3];
    }
    check(false, "missing SPURS import");
    return 0;
}

uint64_t create_task(uint32_t result = kIdOut, uint32_t argument = 0) {
    rr7::Cpu c{};
    c.r[3] = kTaskset;
    c.r[4] = result;
    c.r[5] = kElf;
    c.r[9] = argument;
    return call("cellSpursCreateTask", c);
}

uint64_t create_taskset(uint32_t address, uint32_t priority = kPriority) {
    rr7::Cpu c{};
    c.r[3] = kSpurs;
    c.r[4] = address;
    c.r[6] = priority;
    c.r[7] = 4;
    return call("cellSpursCreateTaskset", c);
}

uint64_t taskset_call(std::string_view name, uint32_t address) {
    rr7::Cpu c{};
    c.r[3] = address;
    return call(name, c);
}

void queue_from_spu(uint32_t id) {
    const uint32_t record = kTaskset + 0x80 + 48 * id;
    rr7::store32(record, id);
    rr7::store32(record + 20, kElf);
    const auto bit = static_cast<uint8_t>(0x80u >> (id % 8));
    memory[kTaskset + 0x30 + id / 8] |= bit;
    memory[kTaskset + 0x20 + id / 8] |= bit;
}

}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t address) {
    return (uint32_t{memory[address]} << 24) | (uint32_t{memory[address + 1]} << 16) | (uint32_t{memory[address + 2]} << 8) | memory[address + 3];
}
void store32(uint32_t address, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) memory[address + i] = static_cast<uint8_t>(value >> (24 - 8 * i));
}
std::mutex& spu_atomic_mutex() { return atomic_mutex; }
std::condition_variable& spu_atomic_changed() { return atomic_changed; }
void set_spu_atomic_watch(void (*watch)(uint32_t)) { atomic_watch = watch; }
bool start_spu_task(const SpuTaskSetup& setup, uint32_t id_out) {
    if (!load_task_image) return false;
    if (id_out) store32(id_out, setup.id);
    launches.push_back(setup);
    return true;
}
bool holds_core() {
    const std::lock_guard lock(join_mutex);
    join_waiting = true;
    join_changed.notify_one();
    return false;
}
void give_up_core() {}
void take_core() {}
// (The waits' marks and records, which the test doesn't look at.)
thread_local std::atomic<uint8_t>* t_wait_mark = nullptr;
std::atomic<WaitHook> g_wait_hook{nullptr};
int64_t wait_clock_ns() { return 0; }
bool event_queue_exists(uint32_t queue) { return queue == 1; }
uint32_t make_event_queue(size_t) { return 2; }
void destroy_event_queue(uint32_t) {}
uint64_t receive_event(uint32_t, Event&) { return kEinval; }
}  // namespace rr7

namespace qilin::rt {
int logged = 0;
void log(const char* format, ...) {
    char line[1024];
    std::va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    ++logged, log_text += line, log_text += '\n';
}
[[noreturn]] void fatal(const char* message, ...) {
    std::va_list arguments;
    va_start(arguments, message);
    std::vfprintf(stderr, message, arguments);
    va_end(arguments);
    std::fputc('\n', stderr);
    std::exit(2);
}
}  // namespace qilin::rt

// Marks an SPU leaves in a taskset that no task stands behind (each ended the game): one never made is not started, one whose
// program isn't there ends with SPURS's error, and both leave the taskset as it was.
void marks_without_tasks() {
    check(create_taskset(kTaskset) == rr7::kOk, "create a taskset");
    check(atomic_watch != nullptr, "the runtime watches the SPUs' puts");
    memory[kTaskset + 0x20] |= 0x40;  // task 1 marked to run, and not enabled
    const int before = qilin::rt::logged;
    atomic_watch(kTaskset);
    check(launches.empty() && rr7::load32(kTaskset + 0x20) == 0 && rr7::load32(kTaskset) == 0, "a task that isn't there isn't started, and its mark goes");
    check(qilin::rt::logged > before, "the log says so");
    load_task_image = false;
    queue_from_spu(2);
    atomic_watch(kTaskset);
    check(launches.empty() && rr7::load32(kTaskset) == 0 && rr7::load32(kTaskset + 0x20) == 0, "a task without a program ends at once");
    load_task_image = true;
    queue_from_spu(3);
    atomic_watch(kTaskset);
    check(launches.size() == 1 && launches.back().id == 3, "the next task is started as ever");
    std::puts("marks without tasks: ok");
}

int main(int argc, char**) {
    rr7::Cpu c{};
    c.r[3] = kSpurs;
    c.r[4] = 4;
    check(call("cellSpursInitialize", c) == rr7::kOk, "initialize SPURS");
    if (argc > 1) return marks_without_tasks(), 0;
    check(create_taskset(0xffffff80u) == 0x80410902u && create_taskset(kTaskset, UINT32_MAX - 3) == 0x80410902u,
          "the entire taskset and priority list must fit in guest memory");
    check(create_taskset(kTaskset) == rr7::kOk, "create a taskset");
    check(rr7::load32(kTaskset + 0x74) == 0, "address validation leaves the first workload available");
    check(create_task(0) == 0x80410911u && create_task(UINT32_MAX) == 0x80410902u &&
          create_task(kIdOut, UINT32_MAX - 7) == 0x80410902u && launches.empty(),
          "a task with an invalid output or argument does not reserve a slot or launch");
    check(taskset_call("cellSpursShutdownTaskset", 0) == 0x80410911u &&
          taskset_call("cellSpursShutdownTaskset", kTaskset + 1) == 0x80410910u, "shutdown validates its taskset address");
    rr7::store32(kIdOut, 0xfeedu);
    load_task_image = false;
    check(create_task() == 0x80410907u && rr7::load32(kIdOut) == 0xfeedu && launches.empty(),
          "an unrecognized SPU image reports NOEXEC and leaves the task ID unpublished");
    load_task_image = true;
    check(create_task() == rr7::kOk, "a task to report on");
    memory[kTaskset + 0x50] |= 0x80;  // (it waits for a signal)
    log_text.clear();
    rr7::spurs_report();
    check(log_text.find("taskset 00000100: 1 tasks begun and not ended, 1 of them waiting for a signal: 0 (program at 00001b00, waits for a signal)") != std::string::npos,
          "the watchdog's list has the taskset's tasks");
    rr7::spurs_task_exited(launches.back(), 0);
    launches.clear();
    const uint32_t overlapping_argument = kTaskset + 0x80 + 4;
    rr7::store32(overlapping_argument, 0x10203040u);
    for (uint32_t id = 0; id < kTaskCount; ++id) {
        check(create_task(kIdOut, id == 0 ? overlapping_argument : 0) == rr7::kOk && rr7::load32(kIdOut) == id, "allocate each PPU task ID");
        check(launches.size() == id + 1 && launches.back().id == id && launches.back().image == kElf, "launch each PPU task once");
    }
    check(launches.front().r3[0] == 0x10203040u, "an argument overlapping its task record survives initialization");
    // Full (GitHub issue 42): a new task waits for one to end, and takes its id; refused (AGAIN) only if none ends in time.
    rr7::spurs_set_full_wait(std::chrono::seconds(30));
    {
        std::thread ender([ending = launches[5]] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            rr7::spurs_task_exited(ending, 0);
        });
        check(create_task() == rr7::kOk && rr7::load32(kIdOut) == 5 && launches.size() == kTaskCount + 1 && launches.back().id == 5,
              "a full taskset's new task waits for one to end and takes its id");
        ender.join();
    }
    launches[5] = launches.back();
    launches.pop_back();
    rr7::spurs_set_full_wait(std::chrono::milliseconds(20));
    rr7::store32(kIdOut, 0xfeedu);
    check(create_task() == 0x80410901u && rr7::load32(kIdOut) == 0xfeedu && launches.size() == kTaskCount,
          "a full taskset none of whose tasks ends returns AGAIN without writing an ID or launching work");
    {
        const std::lock_guard lock(join_mutex);
        join_waiting = false;  // (the waits above gave the core up: the join below is told apart by this)
    }

    constexpr std::array high_ids{32u, 64u, 127u};
    for (const uint32_t id : high_ids) {
        rr7::spurs_task_exited(launches[id], 0);
        queue_from_spu(id);
    }
    check(atomic_watch != nullptr, "install the taskset atomic-put callback");
    atomic_watch(kTaskset);
    atomic_watch(kTaskset);
    check(launches.size() == kTaskCount + high_ids.size(), "launch high-ID SPU tasks once across repeated puts");
    for (size_t i = 0; i < high_ids.size(); ++i) {
        const uint32_t id = high_ids[i];
        const auto& task = launches[kTaskCount + i];
        check(task.id == id && task.r3[0] == id && task.image == kElf, "read the high-ID SPU task record");
        rr7::spurs_task_exited(task, 0);
        check(create_task() == rr7::kOk && rr7::load32(kIdOut) == id, "reuse the completed SPU task's ID");
    }
    for (uint32_t id = 0; id < kTaskCount; ++id)
        if (id != 32 && id != 64 && id != 127) rr7::spurs_task_exited(launches[id], 0);
    for (size_t i = 0; i < high_ids.size(); ++i) rr7::spurs_task_exited(launches[kTaskCount + high_ids.size() + i], 0);

    c.r[3] = kTaskset;
    check(call("cellSpursShutdownTaskset", c) == rr7::kOk, "shut down the taskset");
    check(create_task() == 0x80410920u, "task creation during shutdown returns SHUTDOWN");
    check(call("cellSpursJoinTaskset", c) == rr7::kOk, "join once every task has exited");
    check(create_task() == 0x8041090fu, "task creation after join returns STAT");
    check(call("cellSpursShutdownTaskset", c) == 0x8041090fu, "a second shutdown after join returns STAT");

    constexpr uint32_t kTasksetBase = 0x2000, kTasksetStride = 0x1900;
    for (uint32_t id = 0; id < 16; ++id) {
        const uint32_t address = kTasksetBase + id * kTasksetStride;
        check(create_taskset(address) == rr7::kOk && rr7::load32(address + 0x74) == id, "allocate all 16 workload IDs");
    }
    check(create_taskset(kTaskset) == 0x80410901u, "a full workload table returns AGAIN");
    constexpr uint32_t kReleasedId = 9;
    constexpr uint32_t kReleasedTaskset = kTasksetBase + kReleasedId * kTasksetStride;
    check(taskset_call("cellSpursShutdownTaskset", kReleasedTaskset) == rr7::kOk, "shut down a workload");
    check(create_taskset(kTaskset) == 0x80410901u, "workload stays reserved until join");
    check(taskset_call("cellSpursJoinTaskset", kReleasedTaskset) == rr7::kOk, "join the workload");
    check(create_taskset(kTaskset) == rr7::kOk && rr7::load32(kTaskset + 0x74) == kReleasedId, "reuse the joined workload ID");

    check(create_task() == rr7::kOk, "create a task to hold a join open");
    check(taskset_call("cellSpursShutdownTaskset", kTaskset) == rr7::kOk, "shut down with a task still running");
    std::thread joiner([] {
        check(taskset_call("cellSpursJoinTaskset", kTaskset) == rr7::kOk, "the first joiner releases the workload");
    });
    {
        std::unique_lock lock(join_mutex);
        join_changed.wait(lock, [] { return join_waiting; });
    }
    check(taskset_call("cellSpursJoinTaskset", kTaskset) == 0x8041090fu, "only one caller can join a taskset");
    rr7::spurs_task_exited(launches.back(), 0);
    joiner.join();
    check(create_taskset(kTaskset) == rr7::kOk, "recreate the taskset after the original join completes");

    constexpr uint32_t kFlag = 0x1c00;
    const auto attach = [&](bool dynamic) {
        c.r[3] = kSpurs;
        c.r[4] = 1;
        c.r[5] = kIdOut;
        c.r[6] = dynamic;
        return call("cellSpursAttachLv2EventQueue", c);
    };
    const auto detach = [&](uint32_t port) {
        c.r[3] = kSpurs;
        c.r[4] = port;
        return call("cellSpursDetachLv2EventQueue", c);
    };
    memory[kIdOut] = 1;
    check(attach(false) == rr7::kOk && attach(false) == 0x8041070au, "an occupied fixed port returns BUSY");
    for (uint32_t port = 16; port < 64; ++port)
        check(attach(true) == rr7::kOk && memory[kIdOut] == port, "allocate each dynamic event port");
    memory[kIdOut] = 0xff;
    check(attach(true) == 0x8041070au && memory[kIdOut] == 0xff, "dynamic port exhaustion leaves the output alone");

    rr7::Cpu flag_args{};
    flag_args.r[3] = kSpurs;
    flag_args.r[5] = kFlag;
    flag_args.r[6] = 2;
    flag_args.r[7] = 1;
    check(call("_cellSpursEventFlagInitialize", flag_args) == 0x80410902u, "invalid event-flag creation parameters return INVAL");
    flag_args.r[3] = 0, flag_args.r[4] = kFlag, flag_args.r[6] = 0;
    check(call("_cellSpursEventFlagInitialize", flag_args) == 0x8041090fu, "an unknown event flag taskset returns STAT");
    flag_args.r[3] = kSpurs, flag_args.r[4] = 0, flag_args.r[7] = 2;
    check(taskset_call("cellSpursEventFlagSet", 0) == 0x80410911u &&
              taskset_call("cellSpursEventFlagSet", kFlag + 1) == 0x80410910u &&
              taskset_call("cellSpursEventFlagSet", kFlag) == 0x8041090fu,
          "setting an invalid event flag returns the corresponding error");
    check(call("_cellSpursEventFlagInitialize", flag_args) == rr7::kOk &&
              taskset_call("cellSpursEventFlagAttachLv2EventQueue", kFlag) == 0x80410909u &&
              taskset_call("cellSpursEventFlagDetachLv2EventQueue", kFlag) == 0x80410909u &&
              taskset_call("cellSpursEventFlagSet", kFlag) == 0x80410909u && memory[kFlag + 12] == 0xff,
          "a flag directed to SPUs cannot reserve a PPU event queue");
    flag_args.r[7] = 1;
    check(call("_cellSpursEventFlagInitialize", flag_args) == rr7::kOk, "initialize a flag");
    check(taskset_call("cellSpursEventFlagAttachLv2EventQueue", kFlag) == 0x8041090au, "a flag also handles port exhaustion");
    check(detach(32) == rr7::kOk && detach(32) == 0x80410705u, "a second detach reports a missing port");
    check(taskset_call("cellSpursEventFlagAttachLv2EventQueue", kFlag) == rr7::kOk && memory[kFlag + 12] == 32,
          "a flag takes the freed dynamic port");
    check(call("_cellSpursEventFlagInitialize", flag_args) == 0x8041090fu && memory[kFlag + 12] == 32,
          "reinitializing an attached flag preserves the queue");
    check(taskset_call("cellSpursEventFlagAttachLv2EventQueue", kFlag) == 0x8041090fu, "a second flag attach returns STAT");
    check(detach(32) == 0x80410705u && rr7::spurs_port_queue(kSpurs, 32) == 2, "generic detach preserves a flag-owned queue");
    const auto wait_flag = [&](uint32_t mode) {
        c.r[3] = kFlag, c.r[4] = kIdOut, c.r[5] = mode;
        return call("cellSpursEventFlagWait", c);
    };
    check(wait_flag(2) == 0x80410902u, "invalid wait mode returns INVAL");
    memory[kFlag + 5] = 1;  // the PPU registered its wait
    check(wait_flag(0) == 0x8041090au && taskset_call("cellSpursEventFlagDetachLv2EventQueue", kFlag) == 0x8041090au,
          "the queue remains attached while its PPU waiter is asleep");
    memory[kFlag + 5] = 0;
    memory[kFlag + 7] = 1;  // the SPU sent a wake the PPU has yet to consume
    check(wait_flag(0) == 0x8041090au && taskset_call("cellSpursEventFlagDetachLv2EventQueue", kFlag) == 0x8041090au,
          "a pending wake also keeps the queue and waiter reserved");
    memory[kFlag + 7] = 0;
    memory[kFlag + 1] = 8;
    memory[kIdOut] = 0, memory[kIdOut + 1] = 12;
    check(wait_flag(0) == rr7::kOk && memory[kIdOut + 1] == 8 && !memory[kFlag + 1],
          "an immediate wait reports and clears only the matched bits");
    memory[kIdOut + 1] = 8;
    check(wait_flag(0) == 0x8041090fu && memory[kIdOut + 1] == 8 && !memory[kFlag + 5],
          "if the queue fails during a wait, release the wait slot without modifying the caller's mask");
    check(taskset_call("cellSpursEventFlagDetachLv2EventQueue", kFlag) == rr7::kOk &&
          taskset_call("cellSpursEventFlagDetachLv2EventQueue", kFlag) == 0x8041090fu, "only the flag detaches its own port");
    check(wait_flag(0) == 0x8041090fu, "a wait on a detached flag returns STAT");
    check(attach(true) == rr7::kOk && memory[kIdOut] == 32, "a detached flag returns its port to the pool");

    check(taskset_call("cellSpursFinalize", 0) == 0x80410711u &&
          taskset_call("cellSpursFinalize", kSpurs + 1) == 0x80410710u, "finalization validates the instance address");
    check(taskset_call("cellSpursFinalize", kSpurs) == 0x8041070fu, "finalization preserves an instance with live tasksets");
    constexpr uint32_t kOtherSpurs = 0x1d00, kOtherFlag = 0x1e00;
    c.r[3] = kOtherSpurs, c.r[4] = 4, c.r[5] = 0, c.r[6] = 0, c.r[7] = 0;
    check(call("cellSpursInitialize", c) == rr7::kOk, "initialize a second SPURS instance");
    flag_args.r[3] = kOtherSpurs, flag_args.r[5] = kOtherFlag;
    check(call("_cellSpursEventFlagInitialize", flag_args) == rr7::kOk &&
          taskset_call("cellSpursEventFlagAttachLv2EventQueue", kOtherFlag) == rr7::kOk, "bind a flag to the second instance");
    check(taskset_call("cellSpursFinalize", kOtherSpurs) == 0x8041070au, "an attached flag keeps its instance alive");
    check(taskset_call("cellSpursEventFlagDetachLv2EventQueue", kOtherFlag) == rr7::kOk &&
          taskset_call("cellSpursFinalize", kOtherSpurs) == rr7::kOk, "finalize after detaching the flag");
    check(taskset_call("cellSpursEventFlagAttachLv2EventQueue", kOtherFlag) == 0x8041090fu &&
          taskset_call("cellSpursFinalize", kOtherSpurs) == 0x8041070fu, "finalized state is reported without dereferencing the old flag");
}
