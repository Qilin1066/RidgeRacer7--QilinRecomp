#include "machine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "camera_constants.hpp"
#include "camera_width.hpp"
#include "exit_limit.hpp"
#include "gcm.hpp"
#include "guest_clock.hpp"
#include "import_names.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "left_out.hpp"
#include "qilin/host/file_worker.hpp"
#include "qilin/host/quit_request.hpp"
#include "qilin/rt/dispatch.hpp"
#include "qilin/rt/memory.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"
#include "renderer.hpp"
#include "syscall_names.hpp"
#include "trace.hpp"

namespace rr7 {

using qilin::rt::fatal;
using qilin::rt::log;

namespace {

struct Import {
    std::string library;
    std::string name;  // empty if the id has no name
    uint32_t id = 0;
    void (*handler)(Cpu&) = nullptr;
};

struct Machine {
    qilin::rt::AddressSpace space;
    std::span<const qilin::rt::LiftedFunction> functions;
    std::span<const qilin::rt::LiftedSpuProgram> spu_programs;
    std::vector<Import> imports;
    std::chrono::steady_clock::time_point started;
    uint32_t next_allocation = kRuntimeArea;
    GameInfo info;
    TlsImage tls;
    std::array<std::atomic<void (*)(Cpu&)>, kNativeFunctions> natives{};
    std::mutex natives_mutex;
    uint32_t natives_count = 0;
    std::vector<std::pair<uint32_t, uint32_t>> segments;  // the program's: where, and how many bytes
};
Machine* g_machine = nullptr;
// What every call through a register needs, by itself: the functions by address, and of each import only what its calls use
// (its handler, null if it isn't provided, and its name, which lives as long as the machine).
qilin::rt::FunctionIndex g_functions;
struct ImportCall {
    void (*handler)(Cpu&) = nullptr;
    const char* name = nullptr;
};
std::vector<ImportCall> g_import_calls;
// A development aid: with RR7_ERRORS in the environment, every error code the system hands the game is logged (a game may ignore one).
bool g_log_errors = false;
// An error code from a library (CELL_..._ERROR: 0x80 then the library's facility, cellAtrac's 0x8061, cellSysutil's 0x8002,
// the kernel's 0x8001...), as the 32-bit value the game reads. Only the kernel's (0x8001) were logged, so a library's
// error (the music's decoder failing, a save's, a game data check's) never was.
bool library_error(uint64_t r3) { return (static_cast<uint32_t>(r3) >> 24) == 0x80u && ((r3 >> 32) == 0 || (r3 >> 32) == 0xffffffffu); }
std::atomic<float> g_aspect_patch{1.0f};
std::array<uint32_t, 2> g_aspect_addresses{};
std::atomic<bool> g_cameras_followed{false};
std::atomic<unsigned> g_draw_distance_patch{1};
std::atomic<bool> g_draw_distance_adjusted{false};
std::atomic<bool> g_draw_distance_live{false};
std::array<uint32_t, 2> g_draw_distance_addresses{};
// Another: with RR7_CALLS=<a thread's id in hex, or "all">, every call that thread makes to the system is logged with its first arguments and its result.
uint32_t g_trace_thread = 0;
bool g_trace_all = false;
// Whether any of these is asked for: all a call looks at when none is.
bool g_watch_calls = false;
bool traced() { return g_trace_all || (g_trace_thread && current_thread() == g_trace_thread); }

qilin::rt::GuestFn find_function(uint32_t address) { return g_functions.find(address); }

// ---- the hooks lifted code calls ----

[[noreturn]] void not_provided(const Cpu& c, const Import& import) {
    fatal("the game called %s (%s, id %08x), which this runtime doesn't provide yet; it would return to %08x", import.name.empty() ? "a function with no name" : import.name.c_str(),
          import.library.c_str(), import.id, static_cast<uint32_t>(c.lr));
}

void on_import(Cpu& c, uint32_t index) {
    const ImportCall import = g_import_calls[index];
    if (!import.handler) not_provided(c, g_machine->imports[index]);
    trace::note(trace::Kind::Enter, trace::kImport | index, static_cast<uint32_t>(c.r[3]));
    thread_enters(import.name, 0, static_cast<uint32_t>(c.lr), static_cast<uint32_t>(c.r[3]));
    if (!g_watch_calls) {
        import.handler(c);
        thread_leaves();
        trace::note(trace::Kind::Leave, trace::kImport | index);
        return;
    }
    const bool logged = traced();
    const uint64_t a0 = c.r[3], a1 = c.r[4], a2 = c.r[5], a3 = c.r[6];
    import.handler(c);
    thread_leaves();
    trace::note(trace::Kind::Leave, trace::kImport | index);
    if (logged)
        log("(calls) %08x %s(%llx, %llx, %llx, %llx) = %llx, to %08x", current_thread(), import.name, static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
            static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3), static_cast<unsigned long long>(c.r[3]), static_cast<uint32_t>(c.lr));
    if (g_log_errors && library_error(c.r[3])) log("(errors) %s returned %08x to %08x", import.name, static_cast<uint32_t>(c.r[3]), static_cast<uint32_t>(c.lr));
}

void on_call(Cpu& c, uint32_t target) {
    // (The game's own functions first: nearly every call through a register is a virtual function's or a callback's, and
    // the addresses below, the runtime's own, are none of the program's.)
    if (const qilin::rt::GuestFn fn = find_function(target)) {
        fn(c);
        return;
    }
    if (target >= kImportCode && target < kImportCode + 4 * g_import_calls.size() && target % 4 == 0) {
        on_import(c, (target - kImportCode) / 4);
        return;
    }
    if (target >= kNativeCode && target < kNativeCode + 4 * kNativeFunctions && target % 4 == 0) {
        const auto handler = g_machine->natives[(target - kNativeCode) / 4].load();
        if (!handler) fatal("a call to %08x, where the runtime has no function (it would return to %08x)", target, static_cast<uint32_t>(c.lr));
        handler(c);
        return;
    }
    if (target == kReturnToHost) fatal("a jump to the address a thread's first function returns to (LR %08x)", static_cast<uint32_t>(c.lr));
    fatal("a call through a register to %08x, which is not a function (it would return to %08x)", target, static_cast<uint32_t>(c.lr));
}

void on_system_call(Cpu& c, uint32_t pc) {
    const uint32_t number = static_cast<uint32_t>(c.r[11]);
    if (const auto handler = find_native_system_call(number)) {
        trace::note(trace::Kind::Enter, number, static_cast<uint32_t>(c.r[3]));
        thread_enters("a system call", number, pc, static_cast<uint32_t>(c.r[3]));
        if (!g_watch_calls) {
            handler(c);
            thread_leaves();
            trace::note(trace::Kind::Leave, number);
            return;
        }
        const bool logged = traced();
        const uint64_t a0 = c.r[3], a1 = c.r[4], a2 = c.r[5], a3 = c.r[6];
        handler(c);
        thread_leaves();
        trace::note(trace::Kind::Leave, number);
        if (logged) {
            const qilin::SystemCallName* called = qilin::system_call_name(number);
            log("(calls) %08x %s(%llx, %llx, %llx, %llx) = %llx, at %08x", current_thread(), called ? std::string(called->name).c_str() : "?", static_cast<unsigned long long>(a0),
                static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3), static_cast<unsigned long long>(c.r[3]), pc);
        }
        if (g_log_errors && (c.r[3] >> 16) == 0x8001u) log("(errors) system call %u at %08x returned %08x", number, pc, static_cast<uint32_t>(c.r[3]));
        return;
    }
    const qilin::SystemCallName* name = qilin::system_call_name(number);
    // (The one group the game's program holds and the runtime has not is sys_fs_*, 801 to 834, of the C library's own files,
    // which the game doesn't open: its files go through cellFs, and exit()'s are seldom.cpp's. ENOSYS is the system's own answer to a call it doesn't have.)
    note_left_out("system call %u (%s) at %08x, which this runtime doesn't provide: the game is told so", number, name ? std::string(name->name).c_str() : "no name", pc);
    c.r[3] = kEnosys;
}

void on_trap(Cpu& c, uint32_t pc, const char* why) { fatal("at %08x: %s (LR %08x)", pc, why, static_cast<uint32_t>(c.lr)); }

// The game's clock: nanoseconds since the machine started, less the time the computer slept (guest_clock.hpp).
GuestClock g_clock;
uint64_t game_nanoseconds() {
    return static_cast<uint64_t>(g_clock.read([] {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_machine->started).count());
    }));
}

// The time base counts 79,800,000 to the second on a PS3.
uint64_t on_time_base(Cpu&) {
    const uint64_t nanoseconds = game_nanoseconds();
    return nanoseconds / 1000 * 798 / 10 + nanoseconds % 1000 * 798 / 10000;
}

// The game asked the FPSCR for a rounding mode other than to nearest, non-IEEE mode or an exception enabled: lifted
// floating point rounds to nearest and raises nothing, and goes on so. (Its program has one such place, the C library's, which
// gives back the mode it read.)
void on_fpscr_mode(Cpu& c, uint32_t pc) {
    note_left_out("at %08x: the FPSCR set to %08x (rounding mode %u, non-IEEE %u, enables %02x), which this runtime doesn't provide", pc, c.fpscr, c.fpscr & 3,
                  (c.fpscr >> 2) & 1, (c.fpscr >> 3) & 0x1f);
}

const qilin::rt::CpuHooks kHooks{on_call, on_system_call, on_trap, on_time_base, on_fpscr_mode};

}  // namespace

uint8_t* guest_memory() { return g_machine->space.base(); }

const GameInfo& game() { return g_machine->info; }

uint64_t system_time() { return game_nanoseconds() / 1000; }
std::atomic<bool> g_clock_runs{false};
void clock_beat() {
    if (g_clock_runs.load(std::memory_order_acquire)) (void)game_nanoseconds();
}

#if defined(QILIN_PGO_GENERATE) && defined(__clang__)
extern "C" int __llvm_profile_write_file(void);
#elif defined(QILIN_PGO_GENERATE) && defined(__GNUC__)
extern "C" void __gcov_dump(void);
#endif

void set_aspect_patch(float wide) {
    g_aspect_patch.store(wide, std::memory_order_relaxed);
    // (The program is loaded: what its cameras are made with from now on. Those there are follow at their next update.)
    if (g_aspect_addresses[0])
        for (const uint32_t at : g_aspect_addresses) store32(at, std::bit_cast<uint32_t>(16.0f / 9.0f * wide));
}
bool cameras_follow_the_width() { return g_cameras_followed.load(std::memory_order_relaxed); }
void set_draw_distance_patch(unsigned multiplier) {
    if (multiplier != 1) g_draw_distance_adjusted.store(true, std::memory_order_relaxed);
    g_draw_distance_patch.store(multiplier, std::memory_order_release);
}

bool draw_distance_live() { return g_draw_distance_live.load(std::memory_order_relaxed); }

namespace {
// The 16:9 the game's cameras are made with (a float), and where each known build keeps it: the race's views' and a view's
// defaults' (the USA's 01.02 below; Japan's 01.02 has the same functions 0xa4 bytes on, reading it from 004b17b0 and
// 004b18dc: 000cbe4c, 000cc1b8, 000cff9c).
// The distances: the scene depth limit (the race setup and its scene allocator), 004b1788 in the USA's, and the far clip
// value read at camera construction, 004b18e4: both 10,000.
// Found in whatever program it is (camera_constants.hpp), Europe's among them: a table of the two builds' addresses held
// that disc to 16:9 (#53).
CameraConstants camera_constants(const qilin::Elf& elf) {
    std::vector<ProgramPart> parts;
    for (const qilin::ElfSegment& s : elf.segments())
        if (s.type == qilin::kPtLoad && s.file_size)
            if (const auto bytes = elf.bytes_at(s.address, s.file_size); !bytes.empty()) parts.push_back({static_cast<uint32_t>(s.address), bytes});
    return find_camera_constants(parts);
}
}  // namespace

// The lifted loads run on the PPU threads. Select the current value at each load without writing shared guest data.
uint64_t read_draw_distance(const uint8_t* memory, uint32_t address) {
    if (address && (address == g_draw_distance_addresses[0] || address == g_draw_distance_addresses[1])) {
        if (!draw_distance_live()) g_draw_distance_live.store(true, std::memory_order_relaxed);
        return std::bit_cast<uint32_t>(10000.0f * static_cast<float>(g_draw_distance_patch.load(std::memory_order_acquire)));
    }
    return qilin::rt::read32(memory, address);
}

// A camera of the whole screen, or of a player's part of it, is made as wide as the picture is drawn now (camera_width.hpp): its
// aspect is at +0x194, its part of the screen at +0x1a4 and +0x1a6.
static void update_camera_width(uint8_t* memory, uint32_t camera) {
    if (!g_aspect_addresses[0]) return;
    if (!g_cameras_followed.load(std::memory_order_relaxed)) g_cameras_followed.store(true, std::memory_order_relaxed);
    static std::atomic<bool> ever{false};  // (a game always at 16:9 keeps each of its bits)
    const float wide = g_aspect_patch.load(std::memory_order_relaxed);
    if (!ever.load(std::memory_order_relaxed)) {
        if (wide == 1.0f) return;
        ever.store(true, std::memory_order_relaxed);
    }
    const float had = std::bit_cast<float>(static_cast<uint32_t>(qilin::rt::read32(memory, camera + 0x194)));
    const float wanted = camera_aspect(had, static_cast<uint32_t>(qilin::rt::read16(memory, camera + 0x1A4)), static_cast<uint32_t>(qilin::rt::read16(memory, camera + 0x1A6)), wide);
    if (wanted == had) return;
    qilin::rt::write32(memory, camera + 0x194, std::bit_cast<uint32_t>(wanted));
    qilin::rt::write8(memory, camera + 0x101, 1);
}

void update_camera_draw_distance(uint8_t* memory, uint32_t camera) {
    update_camera_width(memory, camera);
    if (!g_draw_distance_addresses[0]) return;
    if (!draw_distance_live()) g_draw_distance_live.store(true, std::memory_order_relaxed);
    const auto multiplier = g_draw_distance_patch.load(std::memory_order_acquire);
    if (multiplier == 1 && !g_draw_distance_adjusted.load(std::memory_order_relaxed)) return;

    // r3 is the camera receiving the projection update. Its far plane is at +0x19c and the projection dirty byte at +0x101.
    const auto current = qilin::rt::read32(memory, camera + 0x19C);
    const auto wanted = std::bit_cast<uint32_t>(10000.0f * static_cast<float>(multiplier));
    if (current == wanted) return;
    // A stock far plane and the four values produced by this setting all have the same mantissa.
    // Keep the game's other far planes (for example, special-purpose cameras).
    if (current < kStockDistance || current > std::bit_cast<uint32_t>(160000.0f) ||
        ((current - kStockDistance) & 0x007FFFFFu)) return;
    qilin::rt::write32(memory, camera + 0x19C, wanted);
    qilin::rt::write8(memory, camera + 0x101, 1);
}

bool camera_aspect_known(const qilin::Elf& elf) {
    const CameraConstants found = camera_constants(elf);
    if (!found.known) {
        std::string places;
        for (const uint32_t at : found.candidates) {
            char word[16];
            std::snprintf(word, sizeof word, " %08x", at);
            places += word;
        }
        qilin::rt::log("widescreen: none of the places where this program holds 16:9 is known to be its cameras':%s", places.empty() ? " it holds none" : places.c_str());
    }
    return found.known;
}

void log_where_all_are() {
    const auto done = std::make_shared<std::atomic<bool>>(false);
    if (!qilin::rt::wanted_thread("saying where the game's threads are", [&] {
            std::thread([done] {
                log_guest_threads();
                rsx_report();
                spurs_report();
                done->store(true);
            }).detach();
        }))
        return;
    for (int i = 0; i < 300 && !done->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!done->load()) log("(where the game's threads are couldn't be said whole: one of them holds a lock that takes)");
}

static std::atomic<bool> g_little_time{false};
void little_time_left() { g_little_time = true; }

void begin_end(int code) {
    bool soon = false;
    (void)qilin::host::quit_requested(&soon);
    (void)code, (void)soon;
    set_audio_volume(0, true);  // (the game's music went on with no window to it, for as long as the last files took)
#if !defined(QILIN_PGO_GENERATE)  // (a profiling build's counts, and a trace, take what they take)
    if (!trace::on()) end_within(std::chrono::milliseconds(soon || g_little_time ? 4500 : 20000), code);
#endif
}

void exit_process(int code) {
    begin_end(code);
    // The settings and an F9 capture asked of the file worker (menu.cpp), written before the end. (Signing out or the console
    // closed: the system ends the game itself after some five seconds, so the waits are shorter and the rest still done.)
    bool soon = false;
    (void)qilin::host::quit_requested(&soon);
    soon = soon || g_little_time;
    if (!qilin::host::wait_for_files(std::chrono::seconds(soon ? 2 : 5))) log("files were still being written after %d seconds: ending anyway", soon ? 2 : 5);
    // (Not released: the process ends holding it, so no save starts after.)
    if (!save_commit_lock().try_lock_for(std::chrono::seconds(soon ? 1 : 2))) log("a save was still being written: ending anyway");
    // The pipelines made since the cache was last written (it is written once the game has made none for three seconds:
    // a race quit soon after its first corners kept none of them, and they were compiled again, stuttering, next time).
    renderer_pipelines_save();
    trace::write();
    audio_report();
    log("the process ended with code %d", code);
    // A build counting for profile-guided optimisation (cmake/toolchain.cmake) writes its counts now: _Exit runs no
    // atexit handler, which is where Clang's and GCC's runtimes would. (MSVC's writes as the process ends.)
#if defined(QILIN_PGO_GENERATE) && defined(__clang__)
    if (__llvm_profile_write_file() != 0) log("the profile's counts couldn't be written");
#elif defined(QILIN_PGO_GENERATE) && defined(__GNUC__)
    __gcov_dump();
#endif
    qilin::rt::flush_log();  // (the log's own thread writes its lines: all of them, before the end)
    qilin::host::quit_done();  // (signing out of Windows waits for this)
    // At once: other threads may be running, and the objects they use must not be torn down under them.
    std::_Exit(code);
}

const qilin::rt::CpuHooks& guest_hooks() { return kHooks; }

std::string import_name(uint32_t index) {
    if (!g_machine || index >= g_machine->imports.size()) return "an import";
    const Import& import = g_machine->imports[index];
    return import.name.empty() ? "an import of " + import.library : import.name;
}

// Runs lifted code for the runtime. A C++ exception of the game's that no lifted function on the way took (its
// landing pad's frame isn't on this stack, cpu.hpp) stops the game here, by name.
static void run_lifted(Cpu& c, qilin::rt::GuestFn fn, uint32_t code) {
    qilin::rt::fp::enter_thread_mode();  // (relaxed floating point: denormals flushed, once per thread)
    try {
        fn(c);
    } catch (const qilin::rt::GuestUnwind& e) {
        fatal("the game's unwinder sent an exception to the landing pad %08x in the frame at %08x, and no lifted function under %08x took it (that frame isn't on this stack)", e.pad, e.sp, code);
    }
}

void call_guest(Cpu& c, uint32_t code) {
    const qilin::rt::GuestFn fn = find_function(code);
    if (!fn) fatal("%08x is to be run, and is not among the lifted functions", code);
    run_lifted(c, fn, code);
}

TlsImage tls_image() { return g_machine->tls; }

std::span<const qilin::rt::LiftedSpuProgram> spu_programs() { return g_machine->spu_programs; }

uint64_t program_room(uint32_t address) {
    for (const auto& [at, bytes] : g_machine->segments)
        if (address >= at && address - at < bytes) return bytes - (address - at);
    return 0;
}

uint32_t native_function(void (*handler)(Cpu&)) {
    uint32_t index;
    {
        const std::lock_guard lock(g_machine->natives_mutex);
        if (g_machine->natives_count == kNativeFunctions) fatal("the runtime has made more of its functions callable than it has room for");
        index = g_machine->natives_count++;
    }
    g_machine->natives[index].store(handler);
    const uint32_t descriptor = allocate(8, 8);
    store32(descriptor, kNativeCode + 4 * index);
    store32(descriptor + 4, 0);
    return descriptor;
}

bool try_commit(uint32_t address, uint32_t size) {
    // (Committing pages makes them readable again: a surface still to be written back there is written back first, or
    // its pages would be readable while the renderer takes them for unreadable, and a later fault would write the old
    // picture over what the game put there since.)
    renderer_guest_access(address, size);
    return g_machine->space.commit(address, size);
}

void commit(uint32_t address, uint32_t size) {
    if (!try_commit(address, size)) fatal("the computer has no memory left to give the game: %u bytes refused, at %08x. Close other programs, or let the system manage the size of its page file.", size, address);
}

bool prefault(uint32_t address, uint32_t size, const char* what) {
    if (const char* v = std::getenv("RR7_PREFAULT"); v && std::string_view(v) == "0") return false;
    const auto start = std::chrono::steady_clock::now();
    const uint64_t faults = process_page_faults();
    if (!g_machine->space.populate(address, size)) {
        log("%s (%u MiB at %08x) is left to be faulted in as it is first used: the host couldn't make it resident at once", what, size >> 20, address);
        return false;
    }
    log("%s made resident: %u MiB at %08x in %.1f ms, %llu page faults (paid now, not at its first writes)", what, size >> 20, address,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), static_cast<unsigned long long>(process_page_faults() - faults));
    return true;
}

uint32_t try_allocate(uint32_t size, uint32_t alignment) {
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    if (!alignment || (alignment & (alignment - 1))) return 0;
    const uint64_t aligned = (uint64_t{g_machine->next_allocation} + alignment - 1) & ~(uint64_t{alignment} - 1);
    const uint32_t commit_size = size ? size : 1;
    if (aligned >= kRuntimeAreaEnd || commit_size > kRuntimeAreaEnd - aligned) return 0;
    const auto at = static_cast<uint32_t>(aligned);
    if (!try_commit(at, commit_size)) return 0;
    g_machine->next_allocation = at + size;
    return at;
}

uint32_t allocate(uint32_t size, uint32_t alignment) {
    if (const uint32_t at = try_allocate(size, alignment)) return at;
    fatal("the runtime could not allocate %u bytes of guest memory with alignment %u", size, alignment);
}
int run(const qilin::Elf& elf, std::span<const qilin::rt::LiftedFunction> functions, std::span<const qilin::rt::LiftedSpuProgram> spu_programs, GameInfo info) {
    Machine machine;
    g_machine = &machine;
    machine.spu_programs = spu_programs;
    machine.info = std::move(info);
    machine.functions = functions;
    g_functions = qilin::rt::FunctionIndex(functions);
    set_stuck_report(log_where_all_are);
    machine.started = std::chrono::steady_clock::now();
    g_clock.on_gap = [](int64_t ns) {
        qilin::rt::log("the game didn't run for %.0f s (the computer slept?): that time is left out of its clock", static_cast<double>(ns) / 1e9);
    };
    g_clock_runs.store(true, std::memory_order_release);
    if (!machine.space.base()) fatal("the host refused the 4 GiB of address space the guest's memory needs");
    uint8_t* const memory = machine.space.base();
    report_faults(functions);

    // The program, at the addresses it was linked for.
    for (const qilin::ElfSegment& s : elf.segments()) {
        if (s.type != qilin::kPtLoad || s.memory_size == 0) continue;
        commit(static_cast<uint32_t>(s.address), static_cast<uint32_t>(s.memory_size));
        machine.segments.emplace_back(static_cast<uint32_t>(s.address), static_cast<uint32_t>(s.memory_size));
        const auto bytes = elf.bytes_at(s.address, s.file_size);
        if (s.file_size && bytes.empty()) fatal("the program's segment at %08x isn't in the file", static_cast<uint32_t>(s.address));
        std::memcpy(memory + s.address, bytes.data(), bytes.size());
    }
    g_draw_distance_live.store(false, std::memory_order_relaxed);
    g_draw_distance_addresses = {}, g_aspect_addresses = {};
    const CameraConstants cameras = camera_constants(elf);
    if (cameras.known) g_draw_distance_addresses = cameras.distances;
    const auto draw_distance = g_draw_distance_patch.load(std::memory_order_acquire);
    if (draw_distance > 1) {
        if (g_draw_distance_addresses[0]) {
            // Keep the startup setting for executables using code generated by an older lifter.
            const float depth = 10000.0f * static_cast<float>(draw_distance);
            for (const uint32_t address : g_draw_distance_addresses) store32(address, std::bit_cast<uint32_t>(depth));
            log("draw distance: %ux (depth limit %.0f)", draw_distance, static_cast<double>(depth));
        } else
            log("draw distance: using the original setting for this build");
    }
    // Widescreen: the 16:9 the game's cameras are made with: the race's views (fn_000CBD08, fn_000CC078) and a view's
    // defaults (fn_000CFEB8: its vertical field of view, aspect, near and far). fn_000D038C makes the projection from them,
    // x as cot(fov / 2) / aspect: a wider aspect sees wider, the height kept. Checked to be the game's own first.
    // (main.cpp keeps a program whose cameras aren't found at 16:9: camera_aspect_known.)
    if (cameras.known) g_aspect_addresses = cameras.aspects;
    if (const float wide = g_aspect_patch.load(std::memory_order_relaxed); wide > 1.0f) {
        const float aspect = 16.0f / 9.0f * wide;
        uint32_t bits = 0;
        std::memcpy(&bits, &aspect, 4);
        if (!cameras.known) fatal("the game's camera aspect isn't where widescreen looks for it: widescreen can't be had");
        for (const uint32_t at : cameras.aspects) store32(at, bits);
        qilin::rt::log("widescreen: the game's cameras made with an aspect of %.4f (at %08x and %08x)", static_cast<double>(aspect), cameras.aspects[0], cameras.aspects[1]);
    }

    // The imports: each slot is given a descriptor whose code address is the import's own, in a
    // range where nothing is, so that the call through it arrives at on_call.
    for (const qilin::ImportLibrary& library : elf.imports())
        for (const qilin::ImportFunction& f : library.functions) {
            Import import;
            import.library = library.name;
            import.id = f.id;
            import.name = std::string(qilin::import_name(library.name, f.id));
            if (!import.name.empty()) import.handler = find_native_import(import.library, import.name);
            machine.imports.push_back(std::move(import));
        }
    g_import_calls.clear();
    for (const Import& import : machine.imports) g_import_calls.push_back({import.handler, import.name.c_str()});
    if (find_function(kImportCode)) fatal("the program has a function at %08x, where the runtime puts its own", kImportCode);
    commit(kImportDescriptors, static_cast<uint32_t>(8 * machine.imports.size()));
    Cpu cpu;
    cpu.mem = memory;
    cpu.hooks = &kHooks;
    {
        uint32_t index = 0;
        for (const qilin::ImportLibrary& library : elf.imports())
            for (const qilin::ImportFunction& f : library.functions) {
                const uint32_t descriptor = kImportDescriptors + 8 * index;
                qilin::rt::write32(cpu, descriptor, kImportCode + 4 * index);
                qilin::rt::write32(cpu, descriptor + 4, 0);
                qilin::rt::write32(cpu, f.slot, descriptor);
                ++index;
            }
    }
    size_t provided = 0;
    for (const Import& import : machine.imports) provided += import.handler != nullptr;
    log("the program is loaded: %zu functions, %zu imports (%zu provided natively)", functions.size(), machine.imports.size(), provided);

    // The first thread: its stack, the table of contents, and a return address that ends the process.
    const uint32_t stack_size = elf.process_param() ? elf.process_param()->primary_stack_size : 0x10000u;
    commit(kStackTop - stack_size, stack_size);
    set_current_thread(kFirstThreadId, "the first");
    profile_guest_thread(kFirstThreadId);
    add_thread(kFirstThreadId, elf.process_param() ? elf.process_param()->primary_priority : 1001);
    cpu.r[1] = kStackTop - 0x80;
    cpu.r[2] = elf.entry_toc();
    cpu.lr = kReturnToHost;
    // What the system hands a process's first thread. From the start-up code's own use of them (it passes r7 to r10
    // straight on to sys_initialize_tls, and keeps r12) and public descriptions: the arguments, the thread's id,
    // the thread-local image's address and its two sizes, and the heap's page size.
    {
        static constexpr char kPath[] = "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN";
        const uint32_t path = allocate(sizeof kPath, 1), arguments = allocate(16, 8);
        std::memcpy(memory + path, kPath, sizeof kPath);
        qilin::rt::write32(cpu, arguments, path);  // argv[0]; argv[1] and the environment's only entry are null
        cpu.r[3] = 1;
        cpu.r[4] = arguments;
        cpu.r[5] = arguments + 8;
        cpu.r[7] = kFirstThreadId;
        if (const auto& tls = elf.tls()) {
            machine.tls = {tls->address, tls->file_size, tls->memory_size};
            cpu.r[8] = tls->address;
            cpu.r[9] = tls->file_size;
            cpu.r[10] = tls->memory_size;
        }
        cpu.r[12] = elf.process_param() ? elf.process_param()->malloc_page_size : 0x100000u;
    }
    start_watch();
    start_profile();
    trace::start();
    g_log_errors = std::getenv("RR7_ERRORS") != nullptr;
    log_ffmpeg_messages();
    if (const char* const who = std::getenv("RR7_CALLS")) {
        std::string_view thread(who);
        g_trace_all = thread == "all";
        if (!thread.empty() && !g_trace_all) {
            if (thread.starts_with("0x") || thread.starts_with("0X")) thread.remove_prefix(2);
            const auto end = thread.data() + thread.size();
            const auto parsed = std::from_chars(thread.data(), end, g_trace_thread, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != end)
                fatal("RR7_CALLS requires \"all\" or a 32-bit hexadecimal thread ID. Received \"%s\".", who);
        }
    }
    g_watch_calls = g_log_errors || g_trace_all || g_trace_thread != 0;
    set_current_cpu(&cpu);
    const qilin::rt::GuestFn entry = find_function(elf.entry_code());
    if (!entry) fatal("the program's entry point %08x is not among the lifted functions", elf.entry_code());
    run_lifted(cpu, entry, elf.entry_code());
    log("the entry point returned");
    exit_process(static_cast<int>(cpu.r[3]));
}

}  // namespace rr7
