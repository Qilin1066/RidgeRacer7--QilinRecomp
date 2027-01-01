// The RSX as the game is given it (gcm.cpp) and as it runs (rsx.cpp).
//
// Runtime code: no std::format.
#pragma once

#include <chrono>
#include <cstdint>

namespace rr7 {

// The RSX's own memory, as a game sees it: 249 MiB at a fixed address.
inline constexpr uint32_t kRsxLocal = 0xC0000000u, kRsxLocalSize = 0x0F900000u;

// The control register's three words, where the game and the RSX meet:
// the game moves `put`, the RSX follows with `get`.
struct RsxSetup {
    uint32_t control = 0;  // the address of put, get, ref
    uint32_t io_address = 0, io_size = 0;  // the game's memory the RSX can read, mapped at offset 0
    uint32_t labels = 0;                   // 256 of 16 bytes
};
const RsxSetup& rsx_setup();

// The address of an offset in the memory the RSX reads commands and data
// from (the game's mapped memory); 0 if nothing is mapped there.
uint32_t rsx_io_address(uint32_t offset);
// Whether `bytes` from guest address `address` on are all in the RSX's memory or all in its mapping of the game's; and whether
// a draw can read them: also where they run past the mapping into other memory the game was given.
bool rsx_has(uint32_t address, uint64_t bytes);
bool rsx_can_read(uint32_t address, uint64_t bytes);

// Starts the RSX (rsx.cpp): from now on commands between get and put are run.
void start_rsx();

// The runtime's own commands in the stream, put there by cellGcmSys's
// functions (which on a console reach the RSX's driver another way). Their
// numbers are outside what the RSX's own methods use.
inline constexpr uint32_t kMethodFlip = 0xE940;      // argument: the display buffer to show
inline constexpr uint32_t kMethodWaitFlip = 0xE944;  // wait until the last flip has been shown

// What cellGcmSys's functions have told the RSX, for rsx.cpp.
struct DisplayBuffer {
    uint32_t offset = 0, pitch = 0, width = 0, height = 0;
    bool set = false;
};
inline constexpr uint32_t kDisplayBuffers = 8;
DisplayBuffer display_buffer(uint32_t id);
// The flip mode the game set (cellGcmSetFlipMode): 1 shows a flip at once, 2 and 3 at the next vertical blank.
uint32_t flip_mode();
// The vertical blanks (59.94 a second, on the clock the vertical blank handler's thread keeps): the number of the next
// one to come, and the RSX's wait until the nth has come (to show a flip: the vertical blank's thread then calls the
// game's handler only once the RSX has gone on from it to its next wait, or a millisecond has passed, as a console's
// RSX goes on from a flip before the PPU hears of the blank).
uint64_t next_vertical_blank();
// When the window's thread is to look at the controllers next: just before the next blank, as the game reads them a tenth of
// a millisecond after it.
std::chrono::steady_clock::time_point next_look_at_controllers();
void wait_for_vertical_blank(uint64_t n);
// How late the vertical blank's thread finished calling the game's handler, after each blank, since last taken (a
// development aid: RR7_FRAME_TIMES, rsx.cpp).
struct VblankTimes {
    uint64_t blanks = 0, late_ns = 0, late_max_ns = 0, late_over_1ms = 0;
    uint64_t rsx_waits = 0, rsx_wait_ns = 0, rsx_timeouts = 0;  // blanks at which it first waited for the RSX's flip to be done (gcm.cpp)
};
VblankTimes take_vblank_times();

// The RSX's thread waits without spinning (gcm.cpp). What it waits for is a word in guest memory the game's own code
// writes (put, a label, a jump being written over), so it can't be told of each store: it spins 20 us,
// then yields the host core in a loop, looking each time, for 2 ms (a store is seen within microseconds, and the core goes to
// any thread that wants it), then parks a millisecond at a time; and is woken at once by any guest thread's call into the
// system (rsx_poke) that finds the word as wanted, by each vertical blank, and by the runtime's own writes of put.
//
// Waits until the word at `address` is `value` (with `equal`) or isn't (without), or `until` passes; `since` is when the
// RSX began waiting for it. Returns the word.
uint32_t rsx_wait_word(uint32_t address, uint32_t value, bool equal, std::chrono::steady_clock::time_point since,
                       std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max());
// The same for a hold (a semaphore the RSX acquires, a jump to itself): the game lets the RSX go by a store and may then
// write over the commands after it, as a console's RSX, going on within microseconds, has read them. Likewise a report
// (rsx_reported: a label or the reference written), which the game may act on at once. So until the RSX has gone on (it
// has read the next command's header and it is no hold, rsx_reads_on; or waits for something else; or blocks in a later
// hold), a guest thread's call into the system that finds a hold let go, or a report made, waits for it (rsx_poke;
// kernel_sched.hpp's Hold). `begun` is called once the hold is begun and before it is waited for: with the RSX in two
// threads the commands' thread there says it has read on, which lets the render thread write the reports before the hold.
// (Said before the hold was begun, the game could see such a label, let the hold go by a store and write over the commands
// after it, all while nothing held it back.) rsx_report_seen: a report made with the RSX already gone on from it (so never
// marked rsx_reported): a thread of the game's asleep until it sees one (ReportPoll) looks now.
uint32_t rsx_hold_word(uint32_t address, uint32_t value, bool equal, std::chrono::steady_clock::time_point since,
                       std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max(), void (*begun)() = nullptr);
void rsx_reported();
void rsx_reads_on();
void rsx_report_seen();
// The RSX split in two threads (rsx.cpp): the commands' thread waits, and the render thread does what it was handed in
// order. Whatever the RSX does after a blank it waited for is done only once the render thread has done it, so the
// waits leave marking that (for the vertical blank's thread: g_rsx_past_blank, gcm.cpp) to the caller, which hands the
// render thread a mark of the blank waited for at the time (rsx_waited_blank) to make in turn (rsx_past_blank).
void rsx_waits_mark(bool mark);
uint64_t rsx_waited_blank();
void rsx_past_blank(uint64_t n);
// A guest thread calls into the system (kernel.cpp): if the RSX waits for a word that has come, it is woken; if the RSX is
// let go from a hold, the thread waits until it has gone on. A few loads when the RSX isn't waiting.
void rsx_poke();
// Logs where the RSX is (get, put) and what it last waited for: the end of a timed run (RR7_SECONDS, main.cpp).
void rsx_report();
// The RSX has moved `get` by a jump, call or return, or run out of commands: the command buffer's callback, if it waits
// for the RSX to leave a piece of the buffer, looks again.
void rsx_get_moved();

// A test run's vertical blanks (RR7_VBLANK_SCALE) come `times` as often from now on, or for a negative one
// so many times as seldom (a load then ends within fewer frames, as on a quicker computer); false outside a timed run. One thread's.
inline constexpr int kBlankScaleMost = 8;
bool set_vblank_scale(int times);

}  // namespace rr7
