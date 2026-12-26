// RR7_TRACE (a development aid, never a way to play): a record of what every thread did, flip by flip, for finding why a
// frame was late. RR7_TRACE=<first flip>-<last flip> records between those flips: each guest thread's calls into the
// system (which, with its first argument: the object waited on or posted), its core token taken, waited for and given
// back (so who held the tokens while it waited), the RSX's waits and flips, SPURS tasks' runs by program, an SPU thread
// group's waits for the game, and a guest thread's waits for the RSX to go on from a hold. Written as `trace.bin` in the
// current folder when the run ends (RR7_SECONDS) or the last flip is reached; `tools/frame_trace.py` reads it and says
// per flip where each thread's time went.
//
// Recording adds a clock read and a 24-byte store. With RR7_TRACE unset it costs one relaxed load. The events go
// into one buffer made at the start (RR7_TRACE_EVENTS, 8 million if not given: 192 MB); once it is full the rest are
// counted, not kept.
//
// Header-only but for the start and the writing (trace.cpp, the machine's): the scheduler's tests compile it with no
// machine, and never turn it on.
//
// Runtime code: no std::format.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace rr7::trace {

enum class Kind : uint16_t {
    Enter = 1,     // a call into the system: key a system call's number, or kImport | the import's index; arg r3
    Leave,         // its return (key as its Enter's: a call left without returning, its Leave missing, is then plain)
    TokenTake,     // a core token taken at once
    TokenWait,     // waiting for one (queued)
    TokenGot,      // given one after waiting (arg 1: lent)
    TokenGive,     // one given back
    RsxWait,       // the RSX's thread begins to wait or act (key: what, below)
    RsxDone,       // and is done (key as RsxWait)
    Flip,          // the RSX's thread hands a flip on (key and arg: the high and low words of its number)
    TaskStart,     // a SPURS task begins (key: its program's name, kNames)
    TaskEnd,       // and ends
    SpuWait,       // an SPU thread of a group waits for the game (a mailbox, an event)
    SpuWake,       // and is woken
    CatchUp,       // a guest thread waited for the RSX to go on from a hold (arg: how long, in ns; ends at t)
    Thread,        // a scheduled guest thread begins (key: its priority)
    Part,          // the RSX's thread at a flip: a part of the frame just handed on (key: kPart..., arg: its amount)
    Label,         // the RSX writes a label (key: its guest address, arg: the value), or goes on from an acquire (flags 1: the value it waited for)
};

// Part's keys: the renderer's parts of the frame (ns, but kPartDraws a count and kPartArena KB).
enum : uint32_t {
    kPartDraws = 1, kPartDrawNs, kPartVertexNs, kPartTextureNs, kPartProgramNs, kPartConstantNs, kPartFlushNs, kPartPipelineNs, kPartArena,
    kPartGatherNs, kPartGpuNs, kPartDecodeNs,
    kPartStepNs = 13,  // 13 on: a draw's steps (renderer.hpp's DrawStep), in their order
    kPartImageNs = 41,  // new textures' images made (renderer.hpp's RendererTimes::image_ns)
    kPartEvictNs = 42,  // textures let go at flushes (RendererTimes::evict_ns)
    kPartFinishNs = 43, kPartWatchNs,  // at flushes: the converting threads' jobs finished (not in kPartFlushNs); what was read watched (in it)
    // With two threads, the render thread's: waiting for commands, waiting at labels, reading draws' indices and programs; and
    // the commands' thread's waits for it (in kPartGatherNs where for room for a draw).
    kPartIdleNs = 45, kPartReportNs, kPartReadNs, kPartBehindNs,
    kPartClearNs = 49, kPartBlockNs,  // the renderer's clears; blocks of the GPU's memory allocated in draws and clears
    kPartCpuNs = 40,   // the RSX's thread's own processor time (Windows counts it in 15.6 ms ticks: meaningful only over many flips)
};

// RsxWait's keys.
inline constexpr uint32_t kRsxPut = 1, kRsxLabel = 2, kRsxJump = 3, kRsxShown = 4, kRsxFlip = 5, kRsxClear = 6;
inline constexpr uint32_t kImport = 0x80000000u;
// The host threads that are no guest thread, by the ids they are recorded under.
inline constexpr uint32_t kRsxThread = 0xFFFF0001u;

struct Event {
    uint64_t t;  // ns since the trace's start
    uint32_t thread, key, arg;
    Kind kind;
    uint16_t flags;
};
static_assert(sizeof(Event) == 24);

enum class State { waiting, recording, stopped };

struct Buffer {
    std::atomic<State> state{State::waiting};
    std::atomic<uint64_t> writers{0};
    Event* events = nullptr;
    uint64_t capacity = 0;
    std::atomic<uint64_t> next{0};
    std::chrono::steady_clock::time_point start{};
};
inline Buffer g_buffer;
inline thread_local uint32_t t_thread = 0;  // the calling thread's id in the trace (set_current_thread's, or kRsxThread)

inline bool on() { return g_buffer.state.load(std::memory_order_relaxed) == State::recording; }

inline void stop_recording() {
    g_buffer.state.store(State::stopped);
    // (A writer holds the count for one store: yielding is enough, and std::atomic::wait isn't there before macOS 11,
    // the oldest the runtime runs on being 10.15.)
    while (g_buffer.writers.load()) std::this_thread::yield();
}

inline uint64_t now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_buffer.start).count());
}

// An event of the calling thread's, at `t` (now_ns()).
inline void note_at(uint64_t t, Kind kind, uint32_t key = 0, uint32_t arg = 0, uint16_t flags = 0) {
    if (!on()) return;
    ++g_buffer.writers;
    // Admission is ordered with stop_recording even when the initial fast check was stale.
    if (g_buffer.state.load() == State::recording) {
        const uint64_t i = g_buffer.next.fetch_add(1, std::memory_order_relaxed);
        if (i < g_buffer.capacity) g_buffer.events[i] = {t, t_thread, key, arg, kind, flags};
    }
    --g_buffer.writers;
}
inline void note(Kind kind, uint32_t key = 0, uint32_t arg = 0, uint16_t flags = 0) {
    if (on()) note_at(now_ns(), kind, key, arg, flags);
}

// The machine's (trace.cpp). start: reads RR7_TRACE (at the program's start). at_flip: the RSX's thread at each flip it
// hands on. finish_flip: stops at the last requested flip after its frame details have been recorded.
void start();
void at_flip(uint64_t flip);
void finish_flip(uint64_t flip);
void write();
// A name for the trace's table (a SPURS task's program), by its number: the same text, the same number.
uint32_t name(const char* text);
// The calling thread's processor time, in ns (on Windows in steps of the scheduler's tick, 15.6 ms).
uint64_t thread_cpu_ns();

}  // namespace rr7::trace
