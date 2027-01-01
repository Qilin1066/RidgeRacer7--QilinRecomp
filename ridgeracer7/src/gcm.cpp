// cellGcmSys: how a game sets the RSX up and talks to its driver.
//
// The game writes the RSX's commands itself (that code is the game's own,
// and lifted): into a buffer in its own memory, which this library maps for
// the RSX, moving `put` in the control register when a run of commands is
// ready. What this library does is the set-up, the mapping, and the few
// things that reach the driver directly.
//
// The layout it hands out is the console's, by public descriptions: the
// RSX's memory at 0xC0000000, the game's mapped memory at offset 0, the
// first 4 KiB of that kept back, and the command buffer cut in 32 KiB
// pieces of which the context holds one at a time.
#include "vblank_times.hpp"
#include "gcm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "disturb.hpp"
#include "guest_thread.hpp"
#include "kernel.hpp"
#include "left_out.hpp"
#include "machine.hpp"
#include "pause.hpp"
#include "renderer.hpp"
#include "qilin/rt/report.hpp"
#include "trace.hpp"

namespace rr7 {

namespace {

// The library's errors (the SDK's CELL_GCM_ERROR_...).
constexpr uint64_t kFailure = 0x802100ffu, kInvalidValue = 0x80210002u, kInvalidAlignment = 0x80210004u;

constexpr uint32_t kPiece = 0x8000;      // the command buffer's pieces
constexpr uint32_t kKeptBack = 0x1000;   // the start of the mapped memory, which is not the game's to write
constexpr uint32_t kLabels = 256, kTiles = 15, kZculls = 8;

struct Tile {
    uint32_t location = 0, offset = 0, size = 0, pitch = 0, compression = 0, base = 0, bank = 0;
    bool bound = false;
};
struct Zcull {
    uint32_t offset = 0, width = 0, height = 0, start = 0, format = 0, antialias = 0, direction = 0, depth_format = 0, s_func = 0, s_ref = 0, s_mask = 0;
    bool bound = false;
};

struct Gcm {
    std::mutex mutex;
    bool initialised = false;
    RsxSetup setup;
    uint32_t context = 0;      // CellGcmContextData: begin, end, current, callback
    uint32_t command_size = 0;
    uint32_t flip_mode = 2;    // vsync (the SDK's default)
    uint32_t vblank_handler = 0;
    std::array<DisplayBuffer, kDisplayBuffers> displays;
    std::array<Tile, kTiles> tiles;
    std::array<Zcull, kZculls> zculls;
};
Gcm g;

// The RSX's waits (gcm.hpp's rsx_wait_word): the word it waits for, for rsx_poke to look at.
Doorbell g_rsx_bell;
std::atomic<uint32_t> g_rsx_address{0}, g_rsx_value{0};
std::atomic<bool> g_rsx_equal{false};
// The command buffer's callback's wait for the RSX to leave a piece, which the RSX rings for every time get jumps
// (rsx_get_moved): it parks for long. (Its timeout only bounds a ring missed, which the code below has no case of.)
Doorbell g_get_bell;
constexpr WaitPlan kRungEveryTime{.spin = std::chrono::microseconds(20), .yielding = std::chrono::microseconds(20), .park = std::chrono::milliseconds(100)};

// Room for `words` more commands in the context, as the game's own code makes it: through the context's callback.
// (Used by the functions here that put commands in the stream.)
bool reserve(Cpu& c, uint32_t context, uint32_t words) {
    if (load32(context + 8) + 4 * words <= load32(context + 4)) return true;
    const uint32_t callback = load32(context + 12);
    Cpu call = c;
    call.r[3] = context;
    call.r[4] = words;
    call.r[2] = load32(callback + 4);
    c.hooks->call(call, load32(callback));
    return call.r[3] == kOk;
}

void put_command(Cpu& c, uint32_t context, uint32_t method, uint32_t argument) {
    if (!reserve(c, context, 2)) qilin::rt::fatal("the command buffer's callback refused room for a command (method %04x)", method);
    const uint32_t at = load32(context + 8);
    store32(at, (1u << 18) | method);
    store32(at + 4, argument);
    store32(context + 8, at + 8);
}

// The context's callback, as the library sets it: called by the game's own code when the piece of
// the command buffer it is writing has no room for `count` more words.
//
// It ends the piece with a jump to the next one (the last is followed by the first), hands what was
// written to the RSX, waits until the RSX is not reading in the piece about to be reused, and points
// the context at it.
void command_buffer_callback(Cpu& c) {
    const uint32_t context = static_cast<uint32_t>(c.r[3]);
    const uint32_t io = g.setup.io_address, control = g.setup.control;
    const uint32_t current = load32(context + 8);
    // The next piece. The first begins after what is kept back.
    uint32_t next = ((current - io) / kPiece + 1) * kPiece;
    if (next + kPiece > g.command_size) next = 0;
    const uint32_t begin = next ? next : kKeptBack, end = next + kPiece - 4;
    if (uint64_t{static_cast<uint32_t>(c.r[4])} * 4 > end - begin) {  // (in 64 bits: a count of 2^30 or more wrapped to room)
        c.r[3] = kInvalidValue;
        return;
    }
    store32(current, 0x20000000u | begin);  // a jump
    std::atomic_thread_fence(std::memory_order_release);  // (on ARM put could be seen before the commands it hands over)
    store32(control, begin);                // put
    rsx_poke();                             // (the RSX may be waiting for put to move)
    // The RSX leaves the piece by a jump (the one just written, or one written when the piece was last filled), which
    // rings g_get_bell; or it has taken the jump and waits there (get == begin): the piece is free.
    const auto left = [&] {
        const uint32_t get = load32(control + 4);
        return get < next || get > end || get == begin;
    };
    if (!left()) {
        Blocking blocking;  // (the core token, if the RSX keeps it waiting: the RSX may be waiting on another guest thread)
        const auto since = std::chrono::steady_clock::now();
        if (!g_get_bell.wait(left, since, since + kRungEveryTime.spin, kRungEveryTime)) {
            blocking.release();
            g_get_bell.wait(left, since, std::chrono::steady_clock::time_point::max(), kRungEveryTime);
        }
    }
    std::atomic_thread_fence(std::memory_order_acquire);  // (the piece is written over only after get was seen to leave it)
    store32(context, io + begin);
    store32(context + 4, io + end);
    store32(context + 8, io + begin);
    c.r[3] = kOk;
}

// _cellGcmInitBody(CellGcmContextData** context, command buffer size, mapped size, mapped address)
// (cellGcmInit, as the game's own wrapper passes it on.)
void cellGcmInitBody(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), command_size = static_cast<uint32_t>(c.r[4]), io_size = static_cast<uint32_t>(c.r[5]),
                   io_address = static_cast<uint32_t>(c.r[6]);
    const std::lock_guard lock(g.mutex);
    if (g.initialised) {
        c.r[3] = kFailure;
        return;
    }
    if (io_size == 0 || (io_size & 0xfffff) || (io_address & 0xfffff)) {
        c.r[3] = kInvalidAlignment;
        return;
    }
    if (command_size < 2 * kPiece || (command_size & (kPiece - 1)) || command_size > io_size) {
        c.r[3] = kInvalidValue;
        return;
    }
    qilin::rt::log("the game sets the RSX up: %u KiB of commands in %u MiB of its memory at %08x", command_size >> 10, io_size >> 20, io_address);
    commit(kRsxLocal, kRsxLocalSize);
    // The RSX's own memory, faulted in a page at a time as the game first wrote each 4 KB of it: the course load's longest
    // flip gap had 8,380 and 8,939 host page faults (two runs), the main thread's copies into it among the gap's commonest
    // places. Made resident here, before the game knows where it is and before the RSX's thread starts, so nothing else
    // touches it meanwhile (measured: 25 ms here, and that gap's faults down to 728).
    prefault(kRsxLocal, kRsxLocalSize, "the RSX's memory");
    g.setup.io_address = io_address;
    g.setup.io_size = io_size;
    g.command_size = command_size;
    g.setup.control = allocate(12, 16);
    g.setup.labels = allocate(kLabels * 16, 16);
    g.context = allocate(16, 16);
    // The context holds the first piece, after what is kept back; put and get both start there.
    store32(g.context, io_address + kKeptBack);
    store32(g.context + 4, io_address + kPiece - 4);
    store32(g.context + 8, io_address + kKeptBack);
    store32(g.context + 12, native_function(command_buffer_callback));
    store32(g.setup.control, kKeptBack);
    store32(g.setup.control + 4, kKeptBack);
    store32(g.setup.control + 8, 0);
    store32(out, g.context);
    g.initialised = true;
    start_rsx();
    c.r[3] = kOk;
}

// cellGcmGetConfiguration(CellGcmConfig* config): where the RSX's memory and the mapped memory are, and the clocks.
void cellGcmGetConfiguration(Cpu& c) {
    const uint32_t config = static_cast<uint32_t>(c.r[3]);
    store32(config, kRsxLocal);
    store32(config + 4, g.setup.io_address);
    store32(config + 8, kRsxLocalSize);
    store32(config + 12, g.setup.io_size);
    store32(config + 16, 650000000);  // the memory's clock
    store32(config + 20, 500000000);  // the core's
}

// cellGcmAddressToOffset(address, uint32_t* offset): an address in the RSX's memory or in the mapped memory, as the RSX names it.
void cellGcmAddressToOffset(Cpu& c) {
    const uint32_t address = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[4]);
    if (address >= kRsxLocal && address - kRsxLocal < kRsxLocalSize) {
        store32(out, address - kRsxLocal);
    } else if (g.setup.io_size && address >= g.setup.io_address && address - g.setup.io_address < g.setup.io_size) {
        store32(out, address - g.setup.io_address);
    } else {
        c.r[3] = kFailure;
        return;
    }
    c.r[3] = kOk;
}

// cellGcmGetControlRegister(): the address of put, get and ref.
void cellGcmGetControlRegister(Cpu& c) { c.r[3] = g.setup.control; }

// cellGcmGetLabelAddress(index): one of the 256 labels the RSX can write to.
void cellGcmGetLabelAddress(Cpu& c) {
    const uint32_t index = static_cast<uint32_t>(c.r[3]);
    c.r[3] = index < kLabels ? g.setup.labels + 16 * index : 0;
}

// cellGcmGetTiledPitchSize(size): the smallest pitch a tiled region may have that is at least `size`; 0 if none.
void cellGcmGetTiledPitchSize(Cpu& c) {
    static constexpr uint32_t kPitches[] = {0x200,  0x300,  0x400,  0x500,  0x600,  0x700,  0x800,  0xA00,  0xC00,  0xD00,  0xE00,
                                            0x1000, 0x1400, 0x1800, 0x1A00, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3400, 0x3800, 0x4000,
                                            0x5000, 0x6000, 0x6800, 0x7000, 0x8000, 0xA000, 0xC000, 0xD000, 0xE000, 0x10000};
    const uint32_t size = static_cast<uint32_t>(c.r[3]);
    c.r[3] = 0;
    for (const uint32_t pitch : kPitches)
        if (pitch >= size) {
            c.r[3] = pitch;
            return;
        }
}

// cellGcmSetDisplayBuffer(id, offset, pitch, width, height): a picture in the RSX's memory that can be shown.
void cellGcmSetDisplayBuffer(Cpu& c) {
    const uint32_t id = static_cast<uint32_t>(c.r[3]);
    if (id >= kDisplayBuffers) {
        c.r[3] = kFailure;
        return;
    }
    // A picture that isn't in local memory, or whose rows don't hold its width, is refused: the flip read it from there
    // unchecked (past local memory's end into uncommitted pages), and a 0 by 0 one set a 0 by 0 display.
    const uint32_t offset = static_cast<uint32_t>(c.r[4]), pitch = static_cast<uint32_t>(c.r[5]);
    const uint32_t width = static_cast<uint32_t>(c.r[6]), height = static_cast<uint32_t>(c.r[7]);
    if (!width || !height || uint64_t{pitch} < uint64_t{width} * 4 ||
        uint64_t{offset} + uint64_t{pitch} * (height - 1) + uint64_t{width} * 4 > kRsxLocalSize) {
        c.r[3] = kInvalidValue;
        return;
    }
    const std::lock_guard lock(g.mutex);
    g.displays[id] = {static_cast<uint32_t>(c.r[4]), static_cast<uint32_t>(c.r[5]), static_cast<uint32_t>(c.r[6]), static_cast<uint32_t>(c.r[7]), true};
    renderer_set_display_size(static_cast<uint32_t>(c.r[6]), static_cast<uint32_t>(c.r[7]));
    c.r[3] = kOk;
}

// cellGcmSetFlipMode(mode): 1 shows a flip at once, 2 at the next vertical blank, 3 likewise (hsync, on a console).
void cellGcmSetFlipMode(Cpu& c) {
    const uint32_t mode = static_cast<uint32_t>(c.r[3]);
    if (mode < 1 || mode > 3) return void(note_left_out("cellGcmSetFlipMode: mode %u, which isn't one of the three", mode));
    const std::lock_guard lock(g.mutex);
    g.flip_mode = mode;
}

// cellGcmSetTile(index, location, offset, size, pitch, compression, base, bank)
// cellGcmSetInvalidateTile(index)
// A tiled region is how the RSX lays a render target out in its memory for speed; what is read and written
// there is the same either way. The parameters are checked and kept, and change nothing.
void cellGcmSetTile(Cpu& c) {
    const uint32_t index = static_cast<uint32_t>(c.r[3]);
    const Tile tile{static_cast<uint32_t>(c.r[4]), static_cast<uint32_t>(c.r[5]), static_cast<uint32_t>(c.r[6]), static_cast<uint32_t>(c.r[7]),
                    static_cast<uint32_t>(c.r[8]),  static_cast<uint32_t>(c.r[9]), static_cast<uint32_t>(c.r[10]), true};
    // What the library refuses is not all known here, so anything out of the ordinary is let through and logged (a tile changes nothing here);
    // but an index past the tiles is its value error (as cellGcmSetInvalidateTile answers), and an offset, size or pitch off its
    // alignment its alignment error.
    if (index >= kTiles) {
        c.r[3] = kInvalidValue;
        return;
    }
    if ((tile.offset & 0xffff) || (tile.size & 0xffff) || (tile.pitch & 0xff)) {
        c.r[3] = kInvalidAlignment;
        return;
    }
    if (tile.base >= 800 || tile.bank >= 4 || tile.location > 1 || tile.compression > 12)
        note_left_out("cellGcmSetTile(%u, location %u, offset %#x, size %#x, pitch %#x, compression %u, base %u, bank %u): parameters out of the ordinary, taken as they are",
                         index, tile.location, tile.offset, tile.size, tile.pitch, tile.compression, tile.base, tile.bank);
    const std::lock_guard lock(g.mutex);
    g.tiles[index] = tile;
    c.r[3] = kOk;
}
void cellGcmSetInvalidateTile(Cpu& c) {
    const uint32_t index = static_cast<uint32_t>(c.r[3]);
    if (index >= kTiles) {
        c.r[3] = kInvalidValue;
        return;
    }
    const std::lock_guard lock(g.mutex);
    g.tiles[index].bound = false;
    c.r[3] = kOk;
}

// cellGcmSetZcull(index, offset, width, height, cull start, z format, antialias, direction, depth format, s func, s ref, s mask)
// A zcull region lets the RSX reject hidden pixels early: again speed, not results (its only visible
// effect is in the zcull reports, which stop the game if it asks for one). Kept, and changes nothing.
void cellGcmSetZcull(Cpu& c) {
    const uint32_t index = static_cast<uint32_t>(c.r[3]);
    if (index >= kZculls) {
        c.r[3] = kInvalidValue;
        return;
    }
    // The last four arguments are on the caller's stack, after the eight in registers.
    const uint32_t stack = static_cast<uint32_t>(c.r[1]) + 0x70;
    Zcull z{static_cast<uint32_t>(c.r[4]), static_cast<uint32_t>(c.r[5]), static_cast<uint32_t>(c.r[6]), static_cast<uint32_t>(c.r[7]),
            static_cast<uint32_t>(c.r[8]), static_cast<uint32_t>(c.r[9]), static_cast<uint32_t>(c.r[10]), 0, 0, 0, 0, true};
    z.depth_format = static_cast<uint32_t>(load64(stack));
    z.s_func = static_cast<uint32_t>(load64(stack + 8));
    z.s_ref = static_cast<uint32_t>(load64(stack + 16));
    z.s_mask = static_cast<uint32_t>(load64(stack + 24));
    const std::lock_guard lock(g.mutex);
    g.zculls[index] = z;
    c.r[3] = kOk;
}

// cellGcmSetFlip(context, id): puts "show display buffer id" in the stream, after everything already there.
void cellGcmSetFlip(Cpu& c) {
    const uint32_t context = static_cast<uint32_t>(c.r[3]), id = static_cast<uint32_t>(c.r[4]);
    if (id >= kDisplayBuffers) {
        c.r[3] = kFailure;
        return;
    }
    put_command(c, context, kMethodFlip, id);
    c.r[3] = kOk;
}

// cellGcmSetWaitFlip(context): puts "wait until the last flip is shown" in the stream.
void cellGcmSetWaitFlip(Cpu& c) { put_command(c, static_cast<uint32_t>(c.r[3]), kMethodWaitFlip, 0); }

// The vertical blank: 59.94 times a second, as the display this runtime describes refreshes (video.cpp).
// One thread keeps the count and, if the game has registered a handler, calls it each time, with the
// display's head (1) as its argument: on a console that is done by one of the system's own threads.
std::atomic<uint32_t> g_vblank_handler{0};
std::atomic<uint64_t> g_vblanks{0};
std::once_flag g_vblank_started;
// The vertical blanks' clock: the nth at origin + n * 1001/60000 s.
const std::chrono::steady_clock::time_point g_vblank_origin = std::chrono::steady_clock::now();

// A development aid, never a way to play: in a timed run (RR7_SECONDS), RR7_VBLANK_SCALE=<1 to 8>[@<seconds>[/<1 to 8>]] makes the
// vertical blanks come that many times as often, so a game that runs a frame a blank gets through its menus, countdowns and
// races that much sooner (a scripted route to a race inside a short test run). Nothing else's clock changes: films, sound and
// loads keep their own time. With @<seconds>, only for the run's first so many seconds: what a load does within so many frames
// must be looked at with frames of the game's own length (issues 49 and 54 don't happen with short ones). With /<n> after
// that, frames last n times as long from then on: to the game, a computer that loads n times as fast. The scale is logged.
//
// A driven run (test_driver.hpp) changes it as it goes. Each stretch of blanks of one length, in the order they came: written
// once by the thread that adds it, before the count that shows it to the others.
struct BlankScale {
    int64_t cycle = kVblankCycleNs;
    int64_t first = 0;   // the blank it begins after, and
    int64_t begins = 0;  // when that was
};
struct BlankScales {
    std::array<BlankScale, 256> all{};
    std::atomic<size_t> count{1};
};
BlankScales& blank_scales() {
    static BlankScales scales;
    [[maybe_unused]] static const bool read = [] {
        const char* text = std::getenv("RR7_VBLANK_SCALE");
        if (!text || !*text || !std::getenv("RR7_SECONDS")) return false;
        char* end = nullptr;
        const long times = std::strtol(text, &end, 10);
        long seconds = 0, slower = 1;
        if (*end == '@') {
            seconds = std::strtol(end + 1, &end, 10);
            if (*end == '/') slower = std::strtol(end + 1, &end, 10);
        }
        if (*end || times < 1 || times > kBlankScaleMost || seconds < 0 || seconds > 86'400 || slower < 1 || slower > kBlankScaleMost)
            qilin::rt::fatal("RR7_VBLANK_SCALE: \"%s\" is not a whole number from 1 to %d, with or without @<seconds>, or that and /<1 to %d>", text, kBlankScaleMost, kBlankScaleMost);
        scales.all[0].cycle = kVblankCycleNs / times;
        if (seconds) {
            const int64_t cycles = int64_t{seconds} * 1'000'000'000 / scales.all[0].cycle;
            scales.all[1] = {kVblankCycleNs * slower, cycles * kBlanksPerCycle, cycles * scales.all[0].cycle};
            scales.count = 2;
            qilin::rt::log("RR7_VBLANK_SCALE: vertical blanks %ld times as often for %ld seconds (a test run's speed-up), then %ld times as far apart", times, seconds, slower);
        } else {
            qilin::rt::log("RR7_VBLANK_SCALE: vertical blanks %ld times as often (a test run's speed-up)", times);
        }
        return true;
    }();
    return scales;
}

int64_t since_vblank_origin() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_vblank_origin).count();
}
uint64_t blank_after(int64_t since) {
    const BlankScales& s = blank_scales();
    size_t i = s.count.load(std::memory_order_acquire) - 1;
    while (i && s.all[i].begins > since) --i;
    return static_cast<uint64_t>(s.all[i].first) + blank_after_ns(since - s.all[i].begins, s.all[i].cycle);
}

std::chrono::steady_clock::time_point vblank_time(uint64_t blank) {
    const BlankScales& s = blank_scales();
    const auto n = static_cast<int64_t>(blank);
    size_t i = s.count.load(std::memory_order_acquire) - 1;
    while (i && s.all[i].first >= n) --i;
    return g_vblank_origin + std::chrono::nanoseconds(s.all[i].begins + vblank_offset_ns(n - s.all[i].first, s.all[i].cycle));
}

// How late the vertical blank's calls of the handler ended (taken by take_vblank_times).
std::atomic<uint64_t> g_vblank_count{0}, g_vblank_late_ns{0}, g_vblank_late_max_ns{0}, g_vblank_late_1ms{0};
std::atomic<uint64_t> g_vblank_rsx_waits{0}, g_vblank_rsx_wait_ns{0}, g_vblank_rsx_timeouts{0};

// The order at a vertical blank. On a console the flip happens at the blank, and the RSX, held until then by a wait for
// the flip, goes straight on (here: the game's back-end label written after it) while the PPU is still being told of the
// blank; the game's handler, and the thread it wakes, find that done. Here both threads wake at the same instant, and
// the game's thread, finding the label not yet written, slept 5 ms (its own loop at 0xbd920): a frame lost. So the
// vertical blank's thread, at a blank the RSX was waiting for, first waits until the RSX has reached its next wait
// (rsx_wait_word, or the next blank's), at most rsx_after_blank: three eighths of a blank, 6 ms. (It was 1 ms, and a
// frame lost cost more than itself: the game then showed its next 15 at 30 a second (late_frame.hpp has what became of
// that). On a busy computer the RSX's thread
// woke 1.1 to 2.4 ms after one blank in a hundred, and seven of eight such stretches in 1,000 frames of a race began there.
// What the RSX does between a blank and its next wait is a flip handed on, far below a millisecond.)
// So the vertical blank's thread needn't wake at such a blank at all until the RSX's has come past it: it sleeps on until
// g_blank_bell (Doorbell::sleep_behind). Both woke early and waited out the last of the time awake, and the one then
// watched the other work.
std::atomic<uint64_t> g_rsx_blank{0};       // the last blank the RSX's thread waited for (wait_for_vertical_blank)
std::atomic<uint64_t> g_rsx_past_blank{0};  // the last such blank after which it has reached a wait again
Doorbell g_blank_bell;                      // rung when g_rsx_past_blank moves
std::chrono::nanoseconds rsx_after_blank(uint64_t n) { return (vblank_time(n + 1) - vblank_time(n)) * 3 / 8; }

// The RSX's holds (a semaphore it acquires, a jump to itself) and reports (a label or reference it writes). The game lets
// it go from a hold by a store, or acts on a report at once, and may then write over the commands after it
// (kernel_sched.hpp's Hold): at its next call into the system it waits until the RSX has gone on.
Hold g_hold;

// Whatever the RSX did after blank n is done.
void past_blank(uint64_t n) {
    if (n && g_rsx_past_blank.load(std::memory_order_relaxed) < n) {
        g_rsx_past_blank.store(n, std::memory_order_release);
        g_blank_bell.ring();
    }
}
std::atomic<bool> g_waits_mark{true};  // (false: the RSX split in two, rsx_waits_mark)
// The RSX's thread reaches a wait: whatever it did after the blank it last waited for is done.
void rsx_reaches_wait() {
    if (g_waits_mark.load(std::memory_order_relaxed)) past_blank(g_rsx_blank.load(std::memory_order_relaxed));
}

void vblank_thread() {
    profile_host_thread("vertical blank");
    raise_frame_thread("vertical blank");
    Cpu cpu;
    become_guest_thread(cpu, 0x10000, 0);
    // (From the next blank on the shared clock.)
    for (uint64_t n = next_vertical_blank();; ++n) {
        // Held while the settings menu pauses the game (pause.hpp), then on from the next blank, not catching up.
        if (hold_while_paused(HoldPoint::vertical_blank)) n = next_vertical_blank();
        // (Nor after the computer slept: every blank of those hours came at once, the game running at full speed through them.)
        if (std::chrono::steady_clock::now() - vblank_time(n) > std::chrono::seconds(1)) n = next_vertical_blank();
        const auto blank = vblank_time(n);
        const auto rsx_due = [n] { return g_rsx_blank.load(std::memory_order_acquire) == n && g_rsx_past_blank.load(std::memory_order_acquire) < n; };
        const auto rsx_past = [n] { return g_rsx_past_blank.load(std::memory_order_acquire) >= n; };
        Doorbell::Behind rsx = g_blank_bell.sleep_behind(rsx_due, rsx_past, blank, blank + rsx_after_blank(n));
        rsx_poke();  // (a RSX parked waiting for put, which the game moves by its own stores, looks at least once a blank)
        g_vblanks.store(n, std::memory_order_relaxed);
        // (The RSX's flip at this blank, and what follows it, first: see g_rsx_blank.)
        if (!rsx.followed && rsx_due()) {  // (it began to wait for this blank only just before it)
            rsx.followed = true;
            rsx.came = g_blank_bell.wait(rsx_past, std::chrono::steady_clock::now(), blank + rsx_after_blank(n), kRungEveryTime);
        }
        if (rsx.followed) {
            if (!rsx.came) g_vblank_rsx_timeouts.fetch_add(1, std::memory_order_relaxed);
            g_vblank_rsx_waits.fetch_add(1, std::memory_order_relaxed);
            g_vblank_rsx_wait_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - blank).count()),
                                           std::memory_order_relaxed);
        }
        if (const uint32_t handler = g_vblank_handler.load()) {
            disturb::at(disturb::Place::blank);
            cpu.r[3] = 1;
            call_descriptor(cpu, handler);
        }
        // (How late the handler's call ended, after the blank it was for: for RR7_FRAME_TIMES, rsx.cpp.)
        const uint64_t late = static_cast<uint64_t>(std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - vblank_time(n)).count()));
        g_vblank_count.fetch_add(1, std::memory_order_relaxed);
        g_vblank_late_ns.fetch_add(late, std::memory_order_relaxed);
        if (late > g_vblank_late_max_ns.load(std::memory_order_relaxed)) g_vblank_late_max_ns.store(late, std::memory_order_relaxed);
        if (late > 1000000) g_vblank_late_1ms.fetch_add(1, std::memory_order_relaxed);
    }
}

// cellGcmSetVBlankHandler(handler): a function of the game's to call at every vertical blank; null for none.
void cellGcmSetVBlankHandler(Cpu& c) {
    g_vblank_handler.store(static_cast<uint32_t>(c.r[3]));
    std::call_once(g_vblank_started, [] { GuestThread(vblank_thread).detach(); });  // (it calls the game's handler)
}

// _cellGcmFunc15(context): linked in by the game's copy of the library, whose wrapper for it nothing calls. Left out.
void cellGcmFunc15(Cpu& c) {
    note_left_out("_cellGcmFunc15 (to %08x)", static_cast<uint32_t>(c.lr));
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"cellGcmSys", "_cellGcmFunc15", cellGcmFunc15},
    {"cellGcmSys", "cellGcmSetVBlankHandler", cellGcmSetVBlankHandler},
    {"cellGcmSys", "_cellGcmInitBody", cellGcmInitBody},
    {"cellGcmSys", "cellGcmGetConfiguration", cellGcmGetConfiguration},
    {"cellGcmSys", "cellGcmAddressToOffset", cellGcmAddressToOffset},
    {"cellGcmSys", "cellGcmGetControlRegister", cellGcmGetControlRegister},
    {"cellGcmSys", "cellGcmGetLabelAddress", cellGcmGetLabelAddress},
    {"cellGcmSys", "cellGcmGetTiledPitchSize", cellGcmGetTiledPitchSize},
    {"cellGcmSys", "cellGcmSetDisplayBuffer", cellGcmSetDisplayBuffer},
    {"cellGcmSys", "cellGcmSetFlipMode", cellGcmSetFlipMode},
    {"cellGcmSys", "cellGcmSetTile", cellGcmSetTile},
    {"cellGcmSys", "cellGcmSetInvalidateTile", cellGcmSetInvalidateTile},
    {"cellGcmSys", "cellGcmSetZcull", cellGcmSetZcull},
    {"cellGcmSys", "cellGcmSetFlip", cellGcmSetFlip},
    {"cellGcmSys", "cellGcmSetWaitFlip", cellGcmSetWaitFlip},
};

}  // namespace

const RsxSetup& rsx_setup() { return g.setup; }

uint32_t flip_mode() {
    const std::lock_guard lock(g.mutex);
    return g.flip_mode;
}

uint64_t next_vertical_blank() { return blank_after(since_vblank_origin()); }
std::chrono::steady_clock::time_point next_look_at_controllers() {
    constexpr auto kBefore = std::chrono::microseconds(700);  // (a pass of the window's loop, and how late it may wake)
    const auto now = std::chrono::steady_clock::now();
    return look_before_blank(now, next_vertical_blank(), kBefore, vblank_time);
}

// From the blank after the next on (those before it may be slept for already).
bool set_vblank_scale(int times) {
    BlankScales& s = blank_scales();
    const size_t count = s.count.load(std::memory_order_relaxed);
    if (!std::getenv("RR7_SECONDS") || !times || times < -kBlankScaleMost || times > kBlankScaleMost || count == s.all.size()) return false;
    const uint64_t last = next_vertical_blank() + 1;
    s.all[count] = {times < 0 ? kVblankCycleNs * -times : kVblankCycleNs / times, static_cast<int64_t>(last),
                    std::chrono::duration_cast<std::chrono::nanoseconds>(vblank_time(last) - g_vblank_origin).count()};
    s.count.store(count + 1, std::memory_order_release);
    return true;
}

void wait_for_vertical_blank(uint64_t n) {
    g_hold.gone_on();
    rsx_reaches_wait();
    g_rsx_blank.store(n, std::memory_order_release);
    sleep_until_on_time(vblank_time(n));
}

VblankTimes take_vblank_times() {
    VblankTimes t;
    t.blanks = g_vblank_count.exchange(0, std::memory_order_relaxed);
    t.late_ns = g_vblank_late_ns.exchange(0, std::memory_order_relaxed);
    t.late_max_ns = g_vblank_late_max_ns.exchange(0, std::memory_order_relaxed);
    t.late_over_1ms = g_vblank_late_1ms.exchange(0, std::memory_order_relaxed);
    t.rsx_waits = g_vblank_rsx_waits.exchange(0, std::memory_order_relaxed);
    t.rsx_wait_ns = g_vblank_rsx_wait_ns.exchange(0, std::memory_order_relaxed);
    t.rsx_timeouts = g_vblank_rsx_timeouts.exchange(0, std::memory_order_relaxed);
    return t;
}

namespace {
// A hold is let go by a store of the game's, whose next call into the system (any thread's: rsx_poke) rings, and waits for
// the RSX to go on: asleep until then, a quarter of a millisecond at a time. (It yielded: on a full computer each yield
// gave the core away for up to milliseconds, the game's thread waiting for it at its call; on an idle one it kept a core
// awake for as long as the hold.) put's waits still yield: the game may move it many times without a call.
constexpr WaitPlan kHoldPlan{.brief = std::chrono::microseconds(250)};

// (The commands after it are read after the word that lets the RSX go: the game writes them first, and ARM may read them first.)
uint32_t wait_word(uint32_t address, uint32_t value, bool equal, std::chrono::steady_clock::time_point since, std::chrono::steady_clock::time_point until,
                   bool hold) {
    uint32_t word = load32(address);
    std::atomic_thread_fence(std::memory_order_acquire);
    if ((word == value) == equal) return word;
    if (hold) g_hold.blocked();  // (held, and not let go yet: gone on from everything before)
    // (Set before the doorbell is marked waited on, which rsx_poke looks at first.)
    g_rsx_address.store(address, std::memory_order_relaxed);
    g_rsx_value.store(value, std::memory_order_relaxed);
    g_rsx_equal.store(equal, std::memory_order_relaxed);
    g_rsx_bell.wait([&] { return ((word = load32(address)) == value) == equal; }, since, until, hold ? kHoldPlan : WaitPlan{});
    std::atomic_thread_fence(std::memory_order_acquire);
    return word;
}
}  // namespace

uint32_t rsx_wait_word(uint32_t address, uint32_t value, bool equal, std::chrono::steady_clock::time_point since,
                       std::chrono::steady_clock::time_point until) {
    g_hold.gone_on();
    rsx_reaches_wait();
    return wait_word(address, value, equal, since, until, false);
}

uint32_t rsx_hold_word(uint32_t address, uint32_t value, bool equal, std::chrono::steady_clock::time_point since,
                       std::chrono::steady_clock::time_point until, void (*begun)()) {
    g_hold.begin(address, value, equal);  // (before anything before it is marked gone on from: see Hold)
    if (begun) begun();
    rsx_reaches_wait();
    return wait_word(address, value, equal, since, until, true);
}

void rsx_reported() { g_hold.report(); }
void rsx_reads_on() { g_hold.gone_on(); }
void rsx_report_seen() { ReportPoll::done(); }
void rsx_waits_mark(bool mark) { g_waits_mark.store(mark, std::memory_order_relaxed); }
uint64_t rsx_waited_blank() { return g_rsx_blank.load(std::memory_order_relaxed); }
void rsx_past_blank(uint64_t n) { past_blank(n); }

void rsx_poke() {
    // (A label the game's own code has seen by a plain load: the report it was written for is seen here too.)
    std::atomic_thread_fence(std::memory_order_acquire);
    if (g_rsx_bell.waited_on() &&
        (load32(g_rsx_address.load(std::memory_order_relaxed)) == g_rsx_value.load(std::memory_order_relaxed)) == g_rsx_equal.load(std::memory_order_relaxed))
        g_rsx_bell.ring();
    const uint64_t since = trace::on() ? trace::now_ns() : 0;
    if (g_hold.catch_up([](uint32_t address) { return load32(address); }, [] { g_rsx_bell.ring(); }) && since) {
        const uint64_t t = trace::now_ns();
        trace::note_at(t, trace::Kind::CatchUp, 0, static_cast<uint32_t>(std::min<uint64_t>(t - since, UINT32_MAX)));
    }
}

void rsx_report() {
    const uint32_t control = g.setup.control;
    if (!control) return;
    const uint32_t address = g_rsx_address.load(std::memory_order_relaxed);
    char wait[160] = "none";
    if (address)
        std::snprintf(wait, sizeof wait, "for the word at %08x to be %s%08x (it is %08x)%s", address, g_rsx_equal.load(std::memory_order_relaxed) ? "" : "other than ",
                      g_rsx_value.load(std::memory_order_relaxed), load32(address), g_rsx_bell.waited_on() ? ", parked there now" : "");
    qilin::rt::log("the RSX: get %08x, put %08x; its last wait that didn't end at once %s; guest threads waited %llu times for it to go on from a hold", load32(control + 4),
                   load32(control), wait, static_cast<unsigned long long>(g_hold.caught_up()));
}

void rsx_get_moved() { g_get_bell.ring(); }

bool rsx_has(uint32_t address, uint64_t bytes) {
    if (address >= kRsxLocal) return address - kRsxLocal + bytes <= kRsxLocalSize;
    return address >= g.setup.io_address && address - g.setup.io_address + bytes <= g.setup.io_size;
}
bool rsx_can_read(uint32_t address, uint64_t bytes) {
    if (rsx_has(address, bytes)) return true;
    // (Past the mapping, but in memory the game was given: nothing is lost by reading it.)
    const uint64_t room = heap_room(address);
    return room != UINT64_MAX && bytes <= room;
}
uint32_t rsx_io_address(uint32_t offset) { return offset < g.setup.io_size ? g.setup.io_address + offset : 0; }

DisplayBuffer display_buffer(uint32_t id) {
    const std::lock_guard lock(g.mutex);
    return id < kDisplayBuffers ? g.displays[id] : DisplayBuffer{};
}

std::span<const NativeImport> gcm_imports() { return kImports; }

}  // namespace rr7
