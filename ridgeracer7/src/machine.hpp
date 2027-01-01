// The machine the lifted game runs on: its memory, its first thread, and
// the boundary with the system.
//
// A PS3 game reaches the system in exactly two ways: imported functions
// (through its import table: 248 of them, each with a name) and system
// calls (the `sc` instruction, with a number). Both are replaced natively
// here, by name and by number, and **anything not provided stops the game
// with a message naming it and where it was called from**. Nothing is
// answered with a guess.
//
// Runtime code: no std::format.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "elf.hpp"
#include "qilin/rt/cpu.hpp"
#include "qilin/rt/lifted.hpp"

namespace qilin::host {
class AudioOut;  // qilin/host/audio.hpp
}

namespace rr7 {

using qilin::rt::Cpu;

// A system function the runtime provides, by the SDK's name for it. It
// reads its arguments from the registers (r3 on) and leaves its result in r3.
struct NativeImport {
    const char* library;
    const char* name;
    void (*handler)(Cpu&);
};
// The runtime's function for an import, or null (imports.cpp, which gathers each file's table).
void (*find_native_import(std::string_view library, std::string_view name))(Cpu&);
std::span<const NativeImport> sync_imports();     // sync.cpp
std::span<const NativeImport> sysutil_imports();  // sysutil.cpp
std::span<const NativeImport> pad_imports();      // pad.cpp
std::span<const NativeImport> usbd_imports();     // usbd.cpp
std::span<const NativeImport> mempool_imports();  // mempool.cpp
std::span<const NativeImport> gcm_imports();      // gcm.cpp
std::span<const NativeImport> savedata_imports();  // savedata.cpp
// The game's own controller configuration (its Options, Controller, Controller 1: A to E, as 1 to 5), as its save
// (BLJS10001GAME's GAME, the USA's and Japan's program both) held it when the game last read or wrote it; 0 while that
// isn't known (before the save is read, or another release's save). savedata.cpp. Changed in the game's options, it is
// known here once the game saves.
int game_controller_config();
// The configuration in a GAME file's first `size` bytes (its byte at 0x109, read off saves made with each), or 0.
int controller_config_in_save(const uint8_t* game, size_t size);
std::span<const NativeImport> film_imports();  // film.cpp
std::span<const NativeImport> atrac_imports();  // atrac.cpp
// FFmpeg's own warnings and errors (a film's or the music's frame it can't decode) written to the game's log, where they
// went only to the console no player sees. atrac.cpp; once, at the start.
void log_ffmpeg_messages();
std::span<const NativeImport> rtc_imports();  // rtc.cpp
std::span<const NativeImport> spu_imports();      // spu.cpp
std::span<const NativeImport> audio_imports();  // audio.cpp
std::span<const NativeImport> np_imports();  // np.cpp
std::span<const NativeImport> seldom_imports();  // seldom.cpp
std::span<const NativeImport> net_imports();  // net.cpp
std::span<const NativeImport> fs_imports();  // fs.cpp
void fs_report();  // the file calls' reads and waits for one another, at a timed run's end (fs.cpp)
// Downloadable content the game names by its EDAT file (title.hpp, "Downloadable content"): the host's file to read in
// its place (the copy RPCS3 decrypted), or the file system's error for the path. EACCES for
// content that is there but still encrypted, the log saying what to do. fs.cpp.
struct ContentFile {
    std::filesystem::path plain;
    uint64_t error = 0;
};
ContentFile find_content(const std::string& path);
std::span<const NativeImport> gamedata_imports();  // gamedata.cpp
std::span<const NativeImport> spurs_imports();  // spurs.cpp
std::span<const NativeImport> font_imports();  // font.cpp
std::span<const NativeImport> video_imports();  // video.cpp

// A system call the runtime provides, by number.
struct NativeSystemCall {
    uint32_t number;
    void (*handler)(Cpu&);
};
// The runtime's function for a system call, or null (syscalls.cpp, which gathers each file's table).
void (*find_native_system_call(uint32_t number))(Cpu&);
std::span<const NativeSystemCall> memory_system_calls();  // memory.cpp
std::span<const NativeSystemCall> thread_system_calls();  // threads.cpp
std::span<const NativeSystemCall> sync_system_calls();    // sync_calls.cpp
std::span<const NativeSystemCall> tty_system_calls();     // tty.cpp
void tty_text(uint32_t channel, uint32_t buffer, uint32_t length);  // (what the game prints, into the log a line at a time: tty.cpp)
std::span<const NativeSystemCall> seldom_system_calls();  // seldom.cpp
std::span<const NativeSystemCall> event_system_calls();   // events.cpp
std::span<const NativeSystemCall> timer_system_calls();   // timers.cpp
std::span<const NativeSystemCall> spu_system_calls();  // spu.cpp
// Makes the first thread known to the system, as the calling host thread, holding a core token (threads.cpp).
void add_thread(uint32_t id, int32_t priority);
std::span<const NativeImport> thread_imports();  // threads.cpp

// Where things are in the guest's address space, beside the program itself.
inline constexpr uint32_t kImportCode = 0x0E000000u;         // a code address for each import (nothing is there: a call to one is caught)
inline constexpr uint32_t kImportDescriptors = 0x0E100000u;  // the descriptors the import slots point at
inline constexpr uint32_t kStackTop = 0xD0100000u;           // the first thread's stack ends here
inline constexpr uint32_t kNativeCode = 0x0E080000u;         // likewise for the runtime's own functions the game calls back (native_function)
inline constexpr uint32_t kReturnToHost = 0x0E0FFFFCu;       // the first thread's LR: where "returning from the entry point" goes
inline constexpr uint32_t kFirstThreadId = 0x01000000u;      // *a guess at the shape of a thread id; nothing has compared it yet*
inline constexpr uint32_t kRuntimeArea = 0x0E200000u, kRuntimeAreaEnd = 0x0F000000u;  // the runtime's own small allocations in guest memory

// What the runtime knows of the player's copy, beside its program.
struct GameInfo {
    std::string title_id;          // from PARAM.SFO: "BLUS30001"
    uint32_t parental_level = 0;   // likewise
    std::filesystem::path usrdir;  // the game's own files
    std::filesystem::path flash;   // a PS3's system software (dev_flash), for the console's fonts; empty if there is none
    std::filesystem::path hdd;     // the console's hard disk (dev_hdd0): a folder of the port's own
};
const GameInfo& game();

// Loads the program into a new address space, sets up the first thread and
// runs the entry point. Returns the process's exit code. `functions` are the
// lifted functions, in address order.
int run(const qilin::Elf& elf, std::span<const qilin::rt::LiftedFunction> functions, std::span<const qilin::rt::LiftedSpuProgram> spu_programs, GameInfo info);
// The game's SPU programs, lifted (spu.cpp runs them).
std::span<const qilin::rt::LiftedSpuProgram> spu_programs();

// From now on a bad memory access is reported, with the guest's address and call stack, before the process stops (fault.cpp).
void report_faults(std::span<const qilin::rt::LiftedFunction> functions);
// From now on an exception nothing catches (std::terminate) is reported as a fault is (fault.cpp), to the console and
// the log, instead of ending the program without a word. For the start of main: before the game's code is known.
void report_uncaught();
// After a stop's first line (report.hpp's set_after_fatal): where this guest thread is in the game, then
// what stop_state.hpp holds.
void say_where_and_state();
// Before the game's own exit with an error (any code but 0): said as a stop is, with where in the game it was. Returns.
void report_game_ended(int code);
// RR7_PROFILE (a development aid, kernel.cpp): every millisecond, where each guest thread is (inside which system call,
// or in which of the game's functions) is counted; profile_report logs each thread's commonest places.
void start_profile();
void profile_report();
// Where each guest thread is (inside which system call, or out of which last), one log line a thread, as RR7_WATCH
// says it: for a start that has shown no picture for a while (main.cpp's watchdog).
void log_guest_threads();
// All there is to say of a game that stands still, in the log: log_guest_threads, spurs_report and the RSX's wait. On a thread of
// its own, waited for three seconds at most: a lock one of them takes may be held by what stands still.
void log_where_all_are();
// SPURS's side of it: each taskset's tasks, running and waiting for a signal, and the event flags the game waits on (spurs.cpp).
void spurs_report();
// The calling host thread's number for the system (0 where it isn't used), and, for one that is in the game's own code, the
// lifted functions it is in, " at 00012345, under 00023456, ..." (the innermost first; those it is under are read off its
// stack, where one that has returned since may still be): it is stopped for a moment. Windows; elsewhere empty (host_profile.cpp).
uint32_t host_thread_id();
std::string places_in_game(uint32_t host_thread);
// The lifted function a host address is in, or 0 (fault.cpp: from the table report_faults is given).
uint32_t lifted_function_of_host(uintptr_t address);
// And the host's threads that call profile_host_thread (host_profile.cpp: by their host call stacks, Windows on x64),
// between the flips RR7_PROFILE=<first>-<last> names when it does (profile_flip says which flip it is).
void profile_host_thread(const char* name);
// The calling thread, one of the game's: sampled so too with RR7_PROFILE_GUEST.
void profile_guest_thread(uint32_t id);
void profile_guest_thread_ends();  // (before the calling thread, sampled so, ends)
// The calling thread, which must never end, runs named work now and then (SPURS tasks): sampled while `work` names some,
// its samples counted for that name with those of every other thread that ran it. `work` and its names live for ever.
void profile_work_thread(const std::atomic<const char*>& work);
void profile_flip(uint64_t flip);
// RR7_PROFILE_HITCH=<ms> (kernel.cpp): each flip told (the RSX's thread, after profile_flip), and when it comes more than
// <ms> after the one before, the guest threads' samples in the gap summed and logged.
void profile_hitch_flip(uint64_t flip);
// Whether RR7_PROFILE asks for sampling (1 or a range; unset, empty and 0 don't), and whether the flip now is within
// its range (always, for 1): the guest threads' sampler (kernel.cpp) keeps to the same flips as the host's.
bool profile_asked();
bool profile_in_window();
void host_profile_report();
// A host address's function and source line, where the program has symbols (Windows on x64); else empty.
std::string host_place(uintptr_t pc);
// The process's page faults so far (the host's count: soft ones too, a first touch of committed memory among them), or 0.
uint64_t process_page_faults();
// SPURS tasks: how many started, the time spent starting them, and each program's time running (spu.cpp; logged with
// the profile).
void spu_report();
// The lifted function a guest address is in (its start), or 0 (fault.cpp: from the table report_faults is given).
uint32_t lifted_function_at(uint32_t address);
// The name of the program's import by its index in the import table (its stub's slot), for RR7_TRACE's file.
std::string import_name(uint32_t index);
// The program's bytes from a guest address to the end of its segment there, or 0: outside it (machine.cpp).
uint64_t program_room(uint32_t address);
// Whether report_faults has run: from then on a fault on a page made unreadable with guest_protect goes to renderer_fault.
bool faults_handled();
// The host's page size, and guest pages [from, to) (page-aligned) made unreadable, or readable and writable again.
uint32_t guest_page_size();
void guest_protect(uint64_t from, uint64_t to, bool access);
// Guest pages [from, to) (page-aligned) made read-only: a write there faults, and goes to renderer_fault as above.
void guest_protect_writes(uint64_t from, uint64_t to);

// The guest's memory, for native code: plain host memory at base + address.
uint8_t* guest_memory();
// Backs guest memory with zeroed pages; stops the game if the host refuses.
void commit(uint32_t address, uint32_t size);
bool try_commit(uint32_t address, uint32_t size);
// Committed guest memory nothing uses yet made resident at once (qilin::rt::AddressSpace::populate), so that the game's
// first writes there don't each fault; `what` names it in the log, with the time and the host's page faults it took.
// RR7_PREFAULT=0 in the environment leaves it to be faulted in page by page, as before. False if it wasn't done.
bool prefault(uint32_t address, uint32_t size, const char* what);
// The hooks every guest thread's Cpu is given.
const qilin::rt::CpuHooks& guest_hooks();
// Calls the lifted function at a code address; stops the game if there is none.
void call_guest(Cpu& c, uint32_t code);
// Makes a function of the runtime's callable by the game: the address of a descriptor for it, which the
// game may be handed as a callback. (At most kNativeFunctions of them, for the life of the process.)
inline constexpr uint32_t kNativeFunctions = 64;
uint32_t native_function(void (*handler)(Cpu&));
// For a host thread of the runtime's that must call the game's functions (a handler the game has
// registered): makes it a guest thread, with an id, a stack and thread-local storage of its own (threads.cpp).
void become_guest_thread(Cpu& c, uint32_t stack_size, int32_t priority);
// Its end, before the host thread's (no more calls of the game's functions): its stack is given back for another thread,
// and the scheduler and the threads' table forget it. (Without it, each film's three threads kept theirs: some 660 films
// filled the stacks' room, and the game stopped with "no room for another thread's stack".)
void leave_guest_thread();
// Calls the game's function behind a descriptor, with the arguments already in the registers.
void call_descriptor(Cpu& c, uint32_t descriptor);
// Tells the game of a system event at its next cellSysutilCheckCallback (sysutil.cpp): 0x0101 is "the player asks to quit".
void system_event(uint64_t status, uint64_t parameter);
// Where the game's sound goes (audio.cpp): `open` is called once, on the mixer's thread, when the game starts the sound
// library, and gives the host's output; nullptr for none (the ports are then taken by the host's clock alone). Set before
// run(). audio_report() logs the run's sound counters (exit_process calls it).
void set_audio_output(std::function<std::unique_ptr<qilin::host::AudioOut>()> open);
// The sound's loudness, 0 to 100%, or silent (the settings' volume, and mute_unfocused): any thread; the mixer takes it
// up before its next block.
void set_audio_volume(unsigned percent, bool muted);
bool audio_muted();
// Both sides to both ears, loud moments quieter and quiet ones louder, and the sides' balance, -100 (left) to 100.
void set_audio_shape(bool mono, bool night, int balance);
// Sound kept queued for the device beyond the usual, 0 to 100 ms (the settings' extra_latency): any thread, at any time.
void set_audio_extra_latency(unsigned ms);
// Widescreen (renderer_set_widescreen): the game's cameras given an aspect `wide` times its 16:9, so that its projection
// (and what it culls) sees that much wider, the height kept. Before run, or while the
// game runs once its cameras are seen to follow (lifted code older than that has no word of their updates).
void set_aspect_patch(float wide);
bool cameras_follow_the_width();
void set_draw_distance_patch(unsigned multiplier);
bool draw_distance_live();
// Whether this program's cameras' 16:9 is found (camera_constants.hpp). One whose isn't is played at 16:9 rather than stopped.
bool camera_aspect_known(const qilin::Elf& elf);
void audio_report();
// The console's time zone and summer time, in minutes (sysutil.cpp's settings).
int32_t console_time_zone_minutes();
int32_t console_summer_time_minutes();
// The system's message dialog, for the window's thread to show (sysutil.cpp): a dialog that asks the player something, if one
// is waiting to be shown (its text, and its buttons: 1 yes and no, 2 OK); and the player's answer (1 yes or OK, 2 no, 3 escaped).
uint64_t take_dialog(std::string& text, uint32_t& buttons);
void answer_dialog(uint64_t id, int32_t button);
// The same for a window that draws it over the game's picture, where a controller answers it too. system_dialog_drawn(true)
// once it can (take_dialog then has none to give; not with RR7_ANSWER, whose answers are take_dialog's caller's), false as
// it no longer can. system_dialog: whether one waits for the player, and which; false once it is answered or the game has
// taken it away. answer_dialog answers it.
struct SystemDialog {
    uint64_t id = 0;
    std::string text;
    bool yes_no = false;  // else OK alone
};
void system_dialog_drawn(bool can);
bool system_dialog(SystemDialog& shown);
// The screen for deleting saves (savedata.cpp: the game's Delete Data), for the window's thread to show: whether the game
// waits at one, and what is on it, `shown` changed only when that did (a save deleted: another id). Answered with the name of
// the save to delete, once the player has said yes to it, or "" to go back to the game.
struct DeletableSave {
    std::string name, label;  // "Play Data (BLJS10001GAME), saved 2026-12-22 18:04:05"
    bool games_own = false;   // what the player has reached, which the game has loaded (not a replay)
};
struct DeleteScreen {
    uint64_t id = 0;
    std::vector<DeletableSave> saves;
    std::string note;  // what became of the last one
};
bool delete_screen(DeleteScreen& shown);
void answer_delete_screen(uint64_t id, const std::string& save);
// The player's controller as the console's first (pad.cpp): the buttons as the console has them (digital1: select 1, L3 2,
// R3 4, start 8, up 0x10, right 0x20, down 0x40, left 0x80; digital2: L2 1, R2 2, L1 4, R1 8, triangle 0x10, circle 0x20,
// cross 0x40, square 0x80), the sticks (0 to 255, 128 the middle, y down) and the pressures (right, left, up, down, triangle,
// circle, cross, square, L1, R1, L2, R2: 0 to 255). Published by the window's thread when its state changes.
struct PadState {
    uint16_t digital1 = 0, digital2 = 0;
    uint16_t right_x = 128, right_y = 128, left_x = 128, left_y = 128;
    uint16_t pressure[12] = {};
    bool operator==(const PadState&) const = default;
};
void set_pad_state(const PadState& state);
// The second player's controller, or null while they have none (two_players.hpp).
void set_second_pad(const PadState* state);
// SPURS's tasks (spurs.cpp), run as SPU programs on host threads (spu.cpp), with a SPURS kernel of the runtime's in their
// memory (spu.cpp: what of it the tasks use). A task is started from:
struct SpuTaskSetup {
    uint32_t image = 0;                     // the program's ELF in guest memory
    uint32_t spurs = 0, taskset = 0, workload = 0, id = 0;
    std::array<uint32_t, 4> r3{}, r4{};     // as the task is given them
};
// A fault on a host address: whether it was a write to a part of an SPU's local store kept read-only until then (LocalStore),
// which can be written now, so that the access can be made again. For report_faults's handlers.
bool spu_store_fault(uintptr_t address);
bool start_spu_task(const SpuTaskSetup& setup, uint32_t id_out = 0);
// What SPURS (spurs.cpp) does for a task, called on the task's own host thread: the queue behind its instance's port, as
// it is when the task sends (0: none); the task has ended (stop 0x102, or the kernel's call 0); the kernel's call 2,
// which returns when the task has been signalled.
uint32_t spurs_port_queue(uint32_t spurs, uint32_t port);
void spurs_task_exited(const SpuTaskSetup& task, uint32_t status);
void spurs_task_wait_signal(const SpuTaskSetup& task);
// How long cellSpursCreateTask waits for a free id in a full taskset before it answers AGAIN (5 s; tests shorten it).
void spurs_set_full_wait(std::chrono::milliseconds wait);
// Woken whenever an SPU program's atomic put succeeds (with spu_atomic_mutex), for native code waiting on a line to change.
std::condition_variable& spu_atomic_changed();
// Called (without the lock) after each atomic put an SPU program makes, with the line's address: how SPURS sees what the
// SDK's code in its tasks does to a taskset (a task made by another, say).
void set_spu_atomic_watch(void (*watch)(uint32_t line));
// The lock SPU programs' atomic transfers take (spu.cpp): native code changing a line an SPU program reserves takes it too,
// so that the program's conditional put fails and it reads the line again.
std::mutex& spu_atomic_mutex();
// Guest memory no SPU transfer may touch (an object this runtime keeps natively, whose layout an SPU program would assume):
// one that does stops the game, naming it.
void forbid_spu_transfers(uint32_t address, uint32_t size, const char* what);
// The program's thread-local image: each thread gets a copy.
struct TlsImage {
    uint32_t address = 0, file_size = 0, memory_size = 0;
};
TlsImage tls_image();
// Microseconds since the machine started, less any time the computer slept (guest_clock.hpp): the system's own clock.
uint64_t system_time();
// Reads that clock, so that it knows the program runs: from the window's loop and the watchdog, at least once a second
// (a game that sits in a wait may not read it for longer than that).
void clock_beat();
// Ends the process with this code, at once, from any thread (it doesn't return).
// Held while a save is written to the disk (savedata.cpp): exit_process waits for it (two seconds at most), where
// quitting or closing the window in the middle of one left a save of new files with the old description.
std::recursive_timed_mutex& save_commit_lock();
// The folder of saves on the console's hard disk, `hdd` (dev_hdd0).
std::filesystem::path savedata_folder(const std::filesystem::path& hdd);
// What the player should know of a save the game couldn't be given or let write (another program holds it), once each
// time ("": nothing); from any thread. savedata.cpp.
std::string take_save_note();
[[noreturn]] void exit_process(int code);
// The program has begun to end (the window goes now): from here on it may take twenty seconds in all, or four and a half where
// the system ends it by itself soon (exit_limit.hpp). exit_process calls it too, for the ends with nothing before it.
void begin_end(int code = 0);
// The system ends the program itself in a few seconds (an app closed in the background): exit_process waits less.
void little_time_left();
// Zeroed guest memory for the runtime's own use (thread-local blocks, the arguments): never freed.
uint32_t allocate(uint32_t size, uint32_t alignment);
uint32_t try_allocate(uint32_t size, uint32_t alignment);
// The bytes from `address` to the end of the block sys_memory_allocate gave that holds it, or UINT64_MAX if no such block
// holds it (other memory: the runtime's, the stacks, the RSX's).
uint64_t heap_room(uint32_t address);

}  // namespace rr7
