// The RSX: a thread that runs the commands the game has written, from
// `get` to `put`, as the console's graphics processor does.
//
// A command is a 32-bit header and its arguments: the header names a
// method (a register of the RSX, by its offset) and says how many
// arguments follow; each argument goes to the next method along, or all to
// the same one. Jumps, calls and returns move `get` about.
//
// Most methods only set state, which is kept here in a table by method;
// the few that do something (draw, clear, write a label) act on that
// state. **A method that isn't in the table of known ones stops the game
// with its number**: none is skipped.
#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>

#include "gcm.hpp"
#include "rsx_state.hpp"
#include "render_formats.hpp"
#include "renderer.hpp"
#include "video.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "machine.hpp"
#include "qilin/host/frame_times.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"
#include "trace.hpp"

namespace rr7 {

namespace {

using qilin::rt::fatal;

struct Rsx {
    uint32_t get = 0;
    uint32_t return_to = 0;  // where a call came from, or 0: calls don't nest
    bool in_call = false;
    uint32_t label = 0;  // NV406E_SEMAPHORE_OFFSET
    uint64_t commands = 0;
    RsxState s;  // the methods' state, the vertex programs and constants, the ranges of a draw (rsx_state.hpp)
};
Rsx r;

// A development aid, never a way to play: with RR7_RSX_SURVEY set in the environment, methods not yet
// provided are counted, not run, and at the first flip (or after ten seconds) the list is printed and
// the process stops. It shows the work ahead at once and not one stop at a time.
bool g_survey = false;
uint64_t g_flip_shown_at = 0;  // the vertical blank the last flip is shown at (modes 2 and 3): the RSX's thread only
struct Surveyed {
    uint64_t count = 0;
    uint32_t first = 0;
};
std::map<uint32_t, Surveyed> g_surveyed;
std::chrono::steady_clock::time_point g_survey_ends;

[[noreturn]] void end_survey() {
    for (const auto& [method, seen] : g_surveyed) qilin::rt::log("survey: method %04x, %llu times, first argument %08x", method, static_cast<unsigned long long>(seen.count), seen.first);
    fatal("the survey of RSX methods is over: %zu not provided", g_surveyed.size());
}

// The address of the label at this offset among the labels. (The game may point the RSX's semaphore
// object elsewhere, SET_CONTEXT_DMA_SEMAPHORE; anything but the labels stops the game.)
uint32_t label_address(uint32_t offset, uint32_t at) {
    constexpr uint32_t kLabelsObject = 0x66616661u, kLabelsSize = 256 * 16;
    if (const uint32_t object = r.s[0x01a4]; object != 0 && object != kLabelsObject)
        fatal("the RSX is to write a label through object %08x, which isn't the labels (at offset %08x)", object, at);
    if (offset > kLabelsSize - 4 || (offset & 3)) fatal("the RSX is to write a label at offset %#x, outside the labels (at offset %08x)", offset, at);
    return rsx_setup().labels + offset;
}

// Guest memory as the RSX reads it.
GuestView guest() { return {guest_memory(), rsx_io_address}; }
uint32_t guest_address(uint32_t location, uint32_t offset, const char* what) { return rr7::guest_address(guest(), location, offset, what); }

uint32_t state(uint32_t method) { return r.s[method]; }

// ---- The RSX in two threads ----
// The commands' thread (serve, below) reads the game's commands, keeps the methods' state and gathers each draw; the
// render thread does what touches the renderer, in the order it was handed: the draws and clears, the flushes, the
// labels and the reference the game reads, the flips, and get as the game sees it. So the two halves of a frame's work
// overlap: the commands of one draw are read while the one before is recorded. (In one thread the frame's draws were
// 1.8 ms of reading and 5.2 of recording, one after the other, on the frame's critical path.)
//
// What the game can see stays in order. A label, the reference and get are written by the render thread once everything
// before them is done (a label only once the commands' thread has read on past it, as a console's RSX would have:
// gcm.hpp's Hold). Where the RSX waits (a semaphore it acquires, a jump to itself) the commands' thread first waits for
// the render thread to finish. What the commands' thread writes itself (an inline transfer: the game patches its fragment
// programs' constants so, a draw or more at a time) it writes at once, in order with the draws it gathers, unless the bytes
// are a surface's or a queued draw still reads them (vertices, texels): then the render thread is finished first.
// RR7_RSX_SPLIT=1 turns it on (a development aid, off by default, never with RR7_DRAWLOG or RR7_RSX_SURVEY). It doesn't
// pay: the game waits on labels, which finish the render thread each time, so the two threads seldom overlap, and the
// hand-over costs more than it saves. Back to back on Lakeshore Drive (2026-12-02, one build): one thread held 59.9 to 60
// flips a second in every 300-flip window, the RSX's thread 27% of a core and the sound core's 49%; split, 47 to 57
// flips a second (30 in the slowest second), 0.75 to 5 ms a flip waiting on labels, 23% and 25% of a core for the two
// RSX threads and the sound core's 72%, crowded out.
class RenderThread {
public:
    static constexpr uint64_t kDraws = 64;  // draws handed on and not yet done, at most
    bool on = false;

    void start() {
        on = true;
        rsx_waits_mark(false);  // (the render thread marks the blank, in turn: mark)
        qilin::rt::needed_thread("drawing", [this] { return std::thread([this] { run(); }); }).detach();
    }
    // Where the next draw is gathered (waiting while every slot is a draw not yet done), and its vertex constants: a copy
    // of the state's, made again only when they have changed (the state goes on changing while the draw waits).
    Draw& next_draw() {
        if (draws_ - draws_done_.load(std::memory_order_acquire) >= kDraws)
            wait_for([this] { return draws_ - draws_done_.load(std::memory_order_acquire) < kDraws; });
        return slots_[draws_ % kDraws];
    }
    const float* constants(const RsxState& st) {
        if (!copies_ || st.constants_version != copied_version_) {
            copy_ = (copy_ + 1) % kCopies;  // (reused only kCopies copies later: kDraws + 2 draws on, the draw using it done)
            std::memcpy(copies_of_[copy_].data(), st.constants.data(), sizeof st.constants);
            copied_version_ = st.constants_version, ++copies_;
        }
        return copies_of_[copy_].data();
    }
    // The slot just gathered into, handed on; and the guest bytes its draw reads (until it is done).
    void push_draw() {
        const Draw& d = slots_[draws_ % kDraws];
        for (uint32_t a = 0; a < 16; ++a) {
            const uint32_t format = d.attribute_format[a];
            if (((format >> 4) & 0xf) == 0) continue;
            const uint32_t stride = (format >> 8) & 0xff;
            const uint64_t first = uint64_t{d.attribute_address[a]} + uint64_t{stride} * d.first;
            const uint64_t span = vertex_source_span(format, stride, d.count);
            if (span && first <= UINT32_MAX) note_read(static_cast<uint32_t>(first), span);
        }
        for (const TextureUnit& t : d.textures) {
            if (!t.enabled() || !t.address) continue;
            const auto extent = texture_extent(t);
            note_read(t.address, extent ? *extent : uint64_t{16} << 20);
        }
        note_surface(d.color);
        if (d.depth_surface) note_surface(d.depth);
        push(Item{Kind::draw, {}, {}, 0});
        ++draws_;
    }
    void push_clear(const Clear& c) {
        if (c.color) note_surface(c.color_surface);
        if (c.depth || c.stencil) note_surface(c.depth_surface);
        push(Item{Kind::clear, c, {}, 0});
    }
    void push(std::function<void()> call) { push(Item{Kind::call, {}, std::move(call), 0}); }
    // A mark of the blank the commands' thread last waited for (gcm.hpp's rsx_past_blank), handed on before it waits.
    void mark() {
        const uint64_t n = rsx_waited_blank();
        if (n && n != marked_) marked_ = n, push([n] { rsx_past_blank(n); });
    }
    // Waits until the render thread has done everything handed on.
    void drain() {
        read_on();
        if (done_.load(std::memory_order_acquire) != pushed_) wait_for([this] { return done_.load(std::memory_order_acquire) == pushed_; });
        clear_reads();
    }
    // The commands' thread has read on past everything handed on so far (the next command's header, or a wait).
    void read_on() { read_on_.store(pushed_, std::memory_order_release); }
    uint64_t pushed() const { return pushed_; }
    // The render thread, before it writes what the game may act on at once (a label): until the commands' thread has
    // read on past it.
    void wait_read_on(uint64_t seq) {
        for (unsigned i = 0; read_on_.load(std::memory_order_acquire) < seq; ++i) {
            if (i < 1000) cpu_relax();
            else std::this_thread::yield();
        }
    }
    // Whether the commands' thread may write these guest bytes now (an inline transfer): no surface is there, and no draw
    // not yet done reads them.
    bool may_write(uint32_t address, uint64_t bytes) {
        if (done_.load(std::memory_order_acquire) == pushed_) clear_reads();
        const uint64_t length = std::max<uint64_t>(bytes, 1);
        if (length > (uint64_t{1} << 32) - address) return false;
        const uint64_t end = uint64_t{address} + length;
        for (const auto& [from, to] : surfaces_)
            if (address < to && from < end) return false;
        return !visit_page_blocks(address, end, [&](uint32_t block, uint64_t mask) { return (read_[block] & mask) != 0; });
    }

private:
    enum class Kind : uint8_t { draw, clear, call };
    struct Item {
        Kind kind = Kind::call;
        Clear clear;
        std::function<void()> call;
        uint64_t seq = 0;
    };
    static constexpr unsigned kPageBits = 12;
    static constexpr uint64_t kCopies = kDraws + 2;

    void push(Item&& item) {
        bool wake;
        {
            const std::lock_guard lock(mutex_);
            item.seq = ++pushed_;
            items_.push_back(std::move(item));
            queued_.fetch_add(1, std::memory_order_relaxed);
            wake = sleeping_;
        }
        if (wake) ready_.notify_one();
    }
    // The commands' thread waits (spinning a moment, then asleep until the render thread has done an item).
    template <class Done>
    void wait_for(Done done) {
        for (unsigned i = 0; i < 2000; ++i) {
            if (done()) return;
            cpu_relax();
        }
        std::unique_lock lock(mutex_);
        waiting_.store(true);
        done_cv_.wait(lock, done);
        waiting_.store(false);
    }
    void run() {
        profile_host_thread("RSX render");
        raise_frame_thread("RSX render");
        renderer_on_rsx_thread();
        for (;;) {
            Item item;
            {
                std::unique_lock lock(mutex_);
                if (items_.empty()) {
                    // (A moment spinning first: the commands' thread hands on a draw every few microseconds while the game
                    // writes its frame, and each sleep would be a wake through the system.)
                    lock.unlock();
                    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(200);
                    for (unsigned i = 1; queued_.load(std::memory_order_relaxed) == 0; ++i) {
                        cpu_relax();
                        if (i % 64 == 0 && std::chrono::steady_clock::now() >= until) break;
                    }
                    lock.lock();
                    sleeping_ = true;
                    ready_.wait(lock, [this] { return !items_.empty(); });
                    sleeping_ = false;
                }
                item = std::move(items_.front());
                items_.pop_front();
                queued_.fetch_sub(1, std::memory_order_relaxed);
            }
            switch (item.kind) {
            case Kind::draw:
                renderer_draw(slots_[draws_done_.load(std::memory_order_relaxed) % kDraws]);
                draws_done_.fetch_add(1, std::memory_order_release);
                break;
            case Kind::clear: renderer_clear(item.clear); break;
            case Kind::call: item.call(); break;
            }
            done_.store(item.seq);
            if (waiting_.load()) {
                const std::lock_guard lock(mutex_);
                done_cv_.notify_all();
            }
        }
    }
    template <class Visit>
    static bool visit_page_blocks(uint32_t address, uint64_t end, Visit visit) {
        const uint32_t first = address >> kPageBits, last = static_cast<uint32_t>((end - 1) >> kPageBits);
        const uint32_t first_block = first >> 6, last_block = last >> 6;
        const uint64_t head = UINT64_MAX << (first & 63), tail = UINT64_MAX >> (63 - (last & 63));
        if (first_block == last_block) return visit(first_block, head & tail);
        if (visit(first_block, head)) return true;
        for (uint32_t block = first_block + 1; block < last_block; ++block)
            if (visit(block, UINT64_MAX)) return true;
        return visit(last_block, tail);
    }
    void note_read(uint32_t address, uint64_t bytes) {
        const uint64_t end = std::min<uint64_t>(uint64_t{address} + std::max<uint64_t>(bytes, 1), uint64_t{1} << 32);
        visit_page_blocks(address, end, [&](uint32_t block, uint64_t mask) {
            uint64_t& word = read_[block];
            if (!word) read_words_.push_back(block);
            word |= mask;
            return false;
        });
    }
    void clear_reads() {
        for (const uint32_t block : read_words_) read_[block] = 0;
        read_words_.clear();
    }
    void note_surface(const Surface& sf) {
        const uint64_t from = sf.address, to = from + uint64_t{sf.pitch ? sf.pitch : sf.width * 4} * sf.height;
        for (auto& [f, t] : surfaces_)
            if (f == from) {
                t = std::max(t, to);
                return;
            }
        surfaces_.emplace_back(from, to);  // (every surface ever drawn: a few dozen)
    }

    std::array<Draw, kDraws> slots_;
    std::array<std::array<float, 468 * 4>, kCopies> copies_of_{};
    uint64_t copy_ = 0, copies_ = 0, copied_version_ = 0;
    uint64_t draws_ = 0, pushed_ = 0, marked_ = 0;  // (the commands' thread's)
    std::atomic<uint64_t> draws_done_{0}, done_{0}, read_on_{0};
    std::atomic<int> queued_{0};
    std::atomic<bool> waiting_{false};
    std::mutex mutex_;
    std::condition_variable ready_, done_cv_;
    std::deque<Item> items_;
    bool sleeping_ = false;
    std::vector<uint64_t> read_ = std::vector<uint64_t>((uint64_t{1} << (32 - kPageBits)) / 64);  // pages a draw not yet done reads
    std::vector<uint32_t> read_words_;
    std::vector<std::pair<uint64_t, uint64_t>> surfaces_;
};
RenderThread g_render;

// A development aid: RR7_DRAWLOG=<n> logs every draw, clear and flip of the frame after the nth flip, in one line each;
// RR7_DRAWLOG=busy, the frame after the first with more than 300 draws, some to a surface in main memory (a race's scene).
uint64_t g_flips = 0, g_frame_draws = 0, g_busy_frame = 0;
bool g_frame_main_memory = false;
std::map<uint32_t, Surface> g_logged_surfaces;  // the surfaces drawn in the logged frame, written out at its flip
struct DrawLog {
    bool enabled = false, busy = false;
    uint64_t flip = 0;
};
const DrawLog& draw_log() {
    static const DrawLog config = [] {
        const char* asked = std::getenv("RR7_DRAWLOG");
        if (!asked || !*asked) return DrawLog{};
        const std::string_view text(asked);
        if (text == "busy") return DrawLog{.enabled = true, .busy = true};
        uint64_t flip = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, flip);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            qilin::rt::fatal("RR7_DRAWLOG is a flip number or busy, not \"%s\"", asked);
        return DrawLog{.enabled = true, .flip = flip};
    }();
    return config;
}
bool draw_logged() {
    const auto& log = draw_log();
    return log.enabled && (log.busy ? g_busy_frame && g_flips == g_busy_frame : g_flips == log.flip);
}

// A development aid, never a way to play: RR7_FRAME_TIMES=<n> (300 if no number) logs, every n flips, how fast flips came
// and where the RSX's thread's time went between them: the renderer's parts (renderer_times), its waits (for the game's
// commands, for a label, for a flip to be shown), how many vertical blanks lay between flips, and how late the vertical
// blank's thread finished calling the game's handler. Cheap enough to leave on in a timed run: a clock read a wait.
struct FrameTimes {
    using Clock = std::chrono::steady_clock;
    uint64_t every = 0;  // 0: off
    Clock::time_point start{};
    uint64_t first_flip = 0;
    uint64_t wait_put_ns = 0, wait_label_ns = 0, wait_jump_ns = 0, wait_shown_ns = 0, flip_ns = 0, draw_ns = 0, clear_ns = 0;
    uint64_t gaps[4] = {};  // vertical blanks between one flip and the next shown: 1, 2, 3, more
    qilin::host::SlowestSecond slowest_second;
    RendererTimes renderer{};
    // The longest time from one flip to the next in the window (a hitch: new scenery's textures, a pipeline), and the flip it ended at.
    Clock::time_point last_flip{};
    uint64_t longest_gap_ns = 0, longest_gap_flip = 0;
    void begin(uint64_t flips) {
        start = Clock::now(), first_flip = flips;
        longest_gap_ns = 0, longest_gap_flip = flips;
        wait_put_ns = wait_label_ns = wait_jump_ns = wait_shown_ns = flip_ns = draw_ns = clear_ns = 0;
        for (uint64_t& g : gaps) g = 0;
        renderer = renderer_times();
        take_vblank_times();
    }
    void report(uint64_t flips);
    void flipped(uint64_t flips) {
        const Clock::time_point now = Clock::now();
        slowest_second.add(now);
        if (last_flip != Clock::time_point{}) {
            const auto gap = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_flip).count());
            if (gap > longest_gap_ns) longest_gap_ns = gap, longest_gap_flip = flips;
        }
        last_flip = now;
    }
};
FrameTimes g_times;
uint64_t ns_since(std::chrono::steady_clock::time_point t) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count());
}
// Runs f, its time added to `ns` when frame times are asked for, and its start and end in RR7_TRACE's record as `what`
// (trace.hpp's kRsx..., 0 for none).
template <class F>
auto timed(uint64_t& ns, uint32_t what, F&& f) {
    if (!g_times.every && !trace::on()) return f();
    struct Add {
        uint64_t& ns;
        uint32_t what;
        std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();
        Add(uint64_t& n, uint32_t w) : ns(n), what(w) {
            if (what) trace::note(trace::Kind::RsxWait, what);
        }
        Add(const Add&) = delete;
        Add& operator=(const Add&) = delete;
        ~Add() {
            ns += ns_since(t);
            if (what) trace::note(trace::Kind::RsxDone, what);
        }
    } add{ns, what};
    return f();
}

void FrameTimes::report(uint64_t flips) {
    const uint64_t n = flips - first_flip;
    const double wall = static_cast<double>(ns_since(start)) / 1e6, count = static_cast<double>(n);
    const RendererTimes now = renderer_times();
    const VblankTimes vb = take_vblank_times();
    const auto per = [&](uint64_t ns) { return static_cast<double>(ns) / 1e6 / count; };
    const auto each = [&](uint64_t k) { return static_cast<double>(k) / count; };
    const RendererTimes& was = renderer;
    const uint64_t waits = wait_put_ns + wait_label_ns + wait_jump_ns + wait_shown_ns;
    using ull = unsigned long long;
    qilin::rt::log("frames %llu-%llu: %.1f flips a second (%.2f ms each), %llu in the slowest second, the longest from one flip to the next %.1f ms (to flip %llu); "
                   "vertical blanks between flips 1: %llu, 2: %llu, 3: %llu, more: %llu",
                   static_cast<ull>(first_flip), static_cast<ull>(flips), count * 1000.0 / wall, wall / count,
                   static_cast<ull>(slowest_second.take()), static_cast<double>(longest_gap_ns) / 1e6, static_cast<ull>(longest_gap_flip),
                   static_cast<ull>(gaps[0]), static_cast<ull>(gaps[1]), static_cast<ull>(gaps[2]), static_cast<ull>(gaps[3]));
    qilin::rt::log("frames:   the RSX's thread a flip: busy %.2f ms, waiting %.2f ms (for commands %.2f, a label %.2f, a jump %.2f, the last flip shown %.2f); the flip itself %.2f ms, "
                   "draws gathered %.2f ms, clears %.2f ms",
                   wall / count - per(waits), per(waits), per(wait_put_ns), per(wait_label_ns), per(wait_jump_ns), per(wait_shown_ns), per(flip_ns),
                   per(draw_ns) - per(now.draw_ns - renderer.draw_ns), per(clear_ns));
    qilin::rt::log("frames:   renderer a flip: %.0f draws %.2f ms, of which textures %.2f (hashing %.2f ms for %.1f MB, decoding %.2f ms for %.1f MB, %.1f copied from surfaces, %.1f images made in %.2f ms), surfaces in %.2f",
                   each(now.draws - was.draws), per(now.draw_ns - was.draw_ns), per(now.texture_ns - was.texture_ns), per(now.hash_ns - was.hash_ns),
                   static_cast<double>(now.hash_bytes - was.hash_bytes) / 1e6 / count, per(now.decode_ns - was.decode_ns),
                   static_cast<double>(now.decode_bytes - was.decode_bytes) / 1e6 / count, each(now.surface_textures - was.surface_textures), each(now.images - was.images),
                   per(now.image_ns - was.image_ns), per(now.upload_ns - was.upload_ns));
    qilin::rt::log("frames:   of the draws (one in eight timed step by step, for all), programs found %.2f ms, vertices %.2f ms (%.1f MB drawn from runs kept, not converted; %.1f MB written to the arenas: vertices %.1f, indices %.1f, constants %.1f, texels %.1f), constants %.2f ms; textures not hashed (read-only pages) %.1f MB, writes to those pages %.1f",
                   per(now.program_ns - was.program_ns), per(now.vertex_ns - was.vertex_ns), static_cast<double>(now.kept_vertex_bytes - was.kept_vertex_bytes) / 1e6 / count,
                   static_cast<double>(now.arena_bytes - was.arena_bytes) / 1e6 / count,
                   static_cast<double>(now.arena_kinds[0] - was.arena_kinds[0]) / 1e6 / count, static_cast<double>(now.arena_kinds[1] - was.arena_kinds[1]) / 1e6 / count,
                   static_cast<double>(now.arena_kinds[2] - was.arena_kinds[2]) / 1e6 / count, static_cast<double>(now.arena_kinds[3] - was.arena_kinds[3]) / 1e6 / count,
                   per(now.constant_ns - was.constant_ns), static_cast<double>(now.watched_bytes - was.watched_bytes) / 1e6 / count, each(now.watch_faults - was.watch_faults));
    qilin::rt::log("frames:   surfaces' images made %.2f (%.2f ms), staging buffers made %.2f (%.2f ms), grown %.2f (%.2f ms), flushed for an overlap %.2f (%.2f ms); "
                   "read in from guest memory %.2f (%.2f ms, into new images %.2f in %.2f ms; of one colour, cleared, %.2f), first uses replacing every pixel %.2f",
                   each(now.surface_images - was.surface_images), per(now.surface_image_ns - was.surface_image_ns), each(now.surface_stagings - was.surface_stagings),
                   per(now.surface_staging_ns - was.surface_staging_ns), each(now.surface_grows - was.surface_grows), per(now.surface_grow_ns - was.surface_grow_ns),
                   each(now.overlap_flushes - was.overlap_flushes), per(now.overlap_flush_ns - was.overlap_flush_ns), each(now.surface_reads - was.surface_reads),
                   per(now.surface_read_ns - was.surface_read_ns), each(now.fresh_reads - was.fresh_reads), per(now.fresh_read_ns - was.fresh_read_ns),
                   each(now.one_colour_reads - was.one_colour_reads), each(now.surface_discards - was.surface_discards));
    qilin::rt::log("frames:   Vulkan calls a flip: %s", renderer_vulkan_calls(count).c_str());
    qilin::rt::log("frames:   %.1f flushes %.2f ms (waiting for the GPU %.2f; %.1f textures let go, %.2f ms); written back when touched, by the RSX %.1f (%.2f ms), by others %.1f (%.2f ms); GPU %.2f ms",
                   each(now.flushes - was.flushes), per(now.flush_ns - was.flush_ns), per(now.gpu_wait_ns - was.gpu_wait_ns), each(now.evicted - was.evicted),
                   per(now.evict_ns - was.evict_ns), each(now.writebacks_rsx - was.writebacks_rsx),
                   per(now.writeback_rsx_ns - was.writeback_rsx_ns), each(now.writebacks_other - was.writebacks_other), per(now.writeback_other_ns - was.writeback_other_ns),
                   per(now.gpu_draw_ns - was.gpu_draw_ns));
    qilin::rt::log("frames:   the vertical blank's handler done %.3f ms after the blank on average, at worst %.3f ms; %llu of %llu over 1 ms; "
                   "%llu waited for the RSX's flip first (%.3f ms on average, %llu not done in time)",
                   vb.blanks ? static_cast<double>(vb.late_ns) / 1e6 / static_cast<double>(vb.blanks) : 0.0, static_cast<double>(vb.late_max_ns) / 1e6,
                   static_cast<ull>(vb.late_over_1ms), static_cast<ull>(vb.blanks), static_cast<ull>(vb.rsx_waits),
                   vb.rsx_waits ? static_cast<double>(vb.rsx_wait_ns) / 1e6 / static_cast<double>(vb.rsx_waits) : 0.0, static_cast<ull>(vb.rsx_timeouts));
    begin(flips);
}

// RR7_TRACE: the renderer's parts of the frame just handed on.
void trace_parts() {
    static RendererTimes was = renderer_times();
    static uint64_t gathered = 0;
    static uint64_t report_start = g_times.first_flip;
    const RendererTimes now = renderer_times();
    const auto part = [](uint32_t key, uint64_t amount) { trace::note(trace::Kind::Part, key, static_cast<uint32_t>(std::min<uint64_t>(amount, UINT32_MAX))); };
    part(trace::kPartDraws, now.draws - was.draws);
    part(trace::kPartDrawNs, now.draw_ns - was.draw_ns);
    part(trace::kPartVertexNs, now.vertex_ns - was.vertex_ns);
    part(trace::kPartTextureNs, now.texture_ns - was.texture_ns);
    part(trace::kPartProgramNs, now.program_ns - was.program_ns);
    part(trace::kPartConstantNs, now.constant_ns - was.constant_ns);
    part(trace::kPartFlushNs, now.flush_ns - was.flush_ns);
    part(trace::kPartPipelineNs, now.pipeline_ns - was.pipeline_ns);
    part(trace::kPartArena, (now.arena_bytes - was.arena_bytes) >> 10);
    part(trace::kPartGpuNs, now.gpu_draw_ns - was.gpu_draw_ns);
    part(trace::kPartDecodeNs, now.decode_ns - was.decode_ns);
    part(trace::kPartImageNs, now.image_ns - was.image_ns);
    part(trace::kPartEvictNs, now.evict_ns - was.evict_ns);
    for (size_t i = 0; i < kDrawSteps; ++i) part(trace::kPartStepNs + static_cast<uint32_t>(i), now.step_ns[i] - was.step_ns[i]);
    static uint64_t cpu_was = trace::thread_cpu_ns();
    const uint64_t cpu = trace::thread_cpu_ns();
    part(trace::kPartCpuNs, cpu - cpu_was);
    cpu_was = cpu;
    // (draws gathered: the RSX's own part of its draws, the renderer's taken out)
    // The reporting window resets the counter. Its first frame can still take longer than the previous one.
    const uint64_t all = g_times.draw_ns - (report_start == g_times.first_flip ? gathered : 0);
    const uint64_t renderer = now.draw_ns - was.draw_ns;
    part(trace::kPartGatherNs, all > renderer ? all - renderer : 0);
    gathered = g_times.draw_ns;
    report_start = g_times.first_flip;
    was = now;
}

// One draw of vertices [first, first + count), with the state the methods have left.
void draw(uint32_t first, uint32_t count, bool indexed, uint32_t at) {
    static Draw one;  // (one, reused, when the RSX is one thread; else the render thread's next slot)
    Draw& d = g_render.on ? g_render.next_draw() : one;
    GuestView view = guest();
    if (!g_render.on && !draw_logged()) view.kept_indices = renderer_kept_indices;
    if (!gather_draw(r.s, view, first, count, indexed, at, d)) return;
    // A development aid, never a way to play: RR7_SCENE_TEST=1 draws to main-memory surfaces (a race's scene) with no depth
    // test, culling or alpha test, to tell a fragment test's fault from the geometry's.
    // (RR7_SCENE_TEST=depth: only the depth test.)
    static const char* const scene_test = std::getenv("RR7_SCENE_TEST");
    if (scene_test && d.color.address < kRsxLocal) {
        d.depth_test = false;
        if (std::strcmp(scene_test, "depth") != 0) d.cull = false, d.alpha_test = {0, 0, 0, 0, 1, 1, 1, 0};
    }
    ++g_frame_draws;
    if (d.color.address < kRsxLocal) g_frame_main_memory = true;
    if (draw_logged()) {
        d.logged = true;
        uint32_t textures = 0;
        for (uint32_t u = 0; u < 16; ++u) textures |= d.textures[u].enabled() && d.textures[u].format ? 1u << u : 0;
        qilin::rt::log("(draw) surface %08x %ux%u format %u mask %08x | depth %s func %#x write %d at %08x | blend %d %08x %08x eq %08x | alpha test %d | prim %u, %u vertices%s | cull %d | textures %#x | vp %08x fp %08x",
                       d.color.address, d.color.width, d.color.height, d.color.format, d.color_mask, d.depth_test ? "on" : "off", d.depth_func, d.depth_write,
                       d.depth.address, d.blend, d.blend_src, d.blend_dst, d.blend_equation, state(0x0304) != 0, d.primitive, d.count, d.indexed ? " indexed" : "", d.cull,
                       textures, state(0x1ea0), state(0x08e4));
        qilin::rt::log("(draw)   viewport scale %g %g offset %g %g | clip %u,%u %ux%u | scissor %u,%u %ux%u | window height %u%s", d.viewport_scale[0],
                       d.viewport_scale[1], d.viewport_offset[0], d.viewport_offset[1], d.clip_x, d.clip_y, d.clip_width, d.clip_height, d.scissor_x,
                       d.scissor_y, d.scissor_width, d.scissor_height, d.window_height, d.origin_bottom ? " bottom" : "");
        for (uint32_t u = 0; u < 16; ++u)
            if (textures & (1u << u))
            {
                const TextureUnit& t = d.textures[u];
                qilin::rt::log("(draw)   texture %u at %08x format %08x size %ux%u remap %08x", u, t.address, t.format, t.rect >> 16, t.rect & 0xffff, t.remap);
                // Each texture once, decoded as the renderer decodes it (its first level), to texture-<address>.bmp.
                static std::map<uint32_t, bool> written;
                std::expected<Texels, std::string> decoded = std::unexpected(std::string("written already"));
                if (!written[t.address]) decoded = decode_texture(t, guest_memory());
                if (decoded) {
                    const Texels& tx = *decoded;
                    written[t.address] = true;
                    char name[64];
                    std::snprintf(name, sizeof name, "texture-%08x.bmp", t.address);
                    if (std::FILE* f = std::fopen(name, "wb")) {
                        const uint32_t bytes = tx.width * tx.height * 4;
                        uint8_t header[54] = {'B', 'M'};
                        const auto put = [&](size_t at2, uint32_t v) { for (unsigned i = 0; i < 4; ++i) header[at2 + i] = static_cast<uint8_t>(v >> (8 * i)); };
                        put(2, 54 + bytes), put(10, 54), put(14, 40), put(18, tx.width), put(22, static_cast<uint32_t>(-static_cast<int32_t>(tx.height)));
                        header[26] = 1, header[28] = 32;
                        std::fwrite(header, 1, 54, f);
                        for (uint32_t i = 0; i < tx.width * tx.height; ++i) {
                            const uint8_t* q = tx.rgba.data() + 4 * i;
                            const uint8_t bgra[4] = {q[2], q[1], q[0], q[3]};
                            std::fwrite(bgra, 1, 4, f);
                        }
                        std::fclose(f);
                    }
                }
            }
        g_logged_surfaces[d.color.address] = d.color;
        if (state(0x0a74)) g_logged_surfaces[d.depth.address != 0 ? d.depth.address : 0] = Surface{guest_address(surface_location(state(0x0198)), state(0x0214), "a depth surface"),
                                                                                                     state(0x022c), 0x100, state(0x0200) >> 16, state(0x0204) >> 16};
    }
    if (!g_render.on) {
        renderer_draw(d);
        return;
    }
    d.vertex_constants = g_render.constants(r.s);  // (the state's own go on changing while the draw waits)
    g_render.push_draw();
}

void clear_in_memory(uint32_t mask, uint32_t x0, uint32_t y0, uint32_t right, uint32_t bottom, uint32_t color_address, uint32_t color_pitch, uint32_t color_value,
                     uint32_t depth_address, uint32_t depth_pitch, uint32_t depth_value);

// CLEAR_SURFACE: the colour surface and the depth-stencil surface filled with their clear values: on the GPU, in the
// renderer's batch, or (a clear of only some colour channels) in guest memory after a flush. The argument's bits: depth 1,
// stencil 2, red 0x10, green 0x20, blue 0x40, alpha 0x80. *The clear rectangle is taken in the surface's own coordinates, from its top-left corner, and
// the colour write mask is not applied to a clear: stated choices, to be compared with the console. Whether the scissor limits
// a clear isn't known here: the game's clears seen so far are under a scissor covering their surface.*
void clear(uint32_t mask, uint32_t at) {
    if (draw_logged())
        qilin::rt::log("(draw) clear %#x of surface offset %08x %ux%u, colour %08x, depth-stencil %08x at offset %08x | scissor %u,%u %ux%u", mask, state(0x0210),
                       state(0x0200) >> 16, state(0x0204) >> 16, state(0x1d90), state(0x1d8c), state(0x0214), state(0x08c0) & 0xffff, state(0x08c4) & 0xffff,
                       state(0x08c0) >> 16, state(0x08c4) >> 16);
    if (mask & ~0xf3u) fatal("CLEAR_SURFACE with bits %#x, which this runtime doesn't know (at offset %08x)", mask, at);
    const uint32_t format = state(0x0208);
    if (((format >> 8) & 0xf) != 1) fatal("a clear of a surface of type %u (not linear) (at offset %08x)", (format >> 8) & 0xf, at);
    const uint32_t x0 = state(0x1d98) & 0xffff, x1 = x0 + (state(0x1d98) >> 16), y0 = state(0x1d9c) & 0xffff, y1 = y0 + (state(0x1d9c) >> 16);
    const uint32_t width = state(0x0200) >> 16, height = state(0x0204) >> 16;
    const uint32_t right = std::min(x1, width), bottom = std::min(y1, height);
    if ((mask & 0xf0) && state(0x0220) != 1) fatal("a clear of colour targets %#x (only surface A is taken yet) (at offset %08x)", state(0x0220), at);
    if ((mask & 0xf0) && (format & 0x1f) != 8) fatal("a clear of a colour surface of format %u, which this runtime doesn't clear yet (at offset %08x)", format & 0x1f, at);
    if ((mask & 3) && ((format >> 5) & 7) != 2) fatal("a clear of a depth surface of format %u, which this runtime doesn't clear yet (at offset %08x)", (format >> 5) & 7, at);
    // All four colour channels or none: the renderer's.
    if ((mask & 0xf0) == 0xf0 || (mask & 0xf0) == 0) {
        Clear c;
        c.x0 = std::min(x0, width), c.y0 = std::min(y0, height), c.x1 = right, c.y1 = bottom;
        if (mask & 0xf0) {
            c.color = true, c.color_value = state(0x1d90);
            c.color_surface = {guest_address(surface_location(state(0x0194)), state(0x0210), "a colour surface"), state(0x020c), format & 0x1f, width, height};
        }
        if (mask & 3) {
            c.depth = (mask & 1) != 0, c.stencil = (mask & 2) != 0, c.depth_value = state(0x1d8c);
            c.depth_surface = {guest_address(surface_location(state(0x0198)), state(0x0214), "a depth surface"), state(0x022c), 2, width, height};
        }
        if (g_render.on) g_render.push_clear(c);
        else renderer_clear(c);
        return;
    }
    // Some colour channels: in guest memory, after a flush (on the render thread, in turn, when there is one).
    const uint32_t color_address = mask & 0xf0 ? guest_address(surface_location(state(0x0194)), state(0x0210), "a colour surface") : 0, color_pitch = state(0x020c);
    const uint32_t color_value = state(0x1d90), depth_value = state(0x1d8c), depth_pitch = state(0x022c);
    const uint32_t depth_address = mask & 3 ? guest_address(surface_location(state(0x0198)), state(0x0214), "a depth surface") : 0;
    // (The rows written past the guest's 4 GiB wrapped round to its start, over whatever the game keeps there.)
    for (const auto& [address, pitch, used] : {std::tuple{color_address, color_pitch, (mask & 0xf0) != 0}, std::tuple{depth_address, depth_pitch, (mask & 3) != 0}})
        if (used && bottom > y0 && right > x0 && uint64_t{address} + uint64_t{bottom - 1} * pitch + uint64_t{right} * 4 > (uint64_t{1} << 32))
            fatal("a clear of %ux%u pixels at %08x (pitch %u), which runs off the end of memory (at offset %08x)", right, bottom, address, pitch, at);
    const auto fill = [=] {
        renderer_flush("a clear");
        clear_in_memory(mask, x0, y0, right, bottom, color_address, color_pitch, color_value, depth_address, depth_pitch, depth_value);
    };
    if (g_render.on) g_render.push(fill);
    else fill();
}

void clear_in_memory(uint32_t mask, uint32_t x0, uint32_t y0, uint32_t right, uint32_t bottom, uint32_t color_address, uint32_t color_pitch, uint32_t color_value,
                     uint32_t depth_address, uint32_t depth_pitch, uint32_t depth_value) {
    if (mask & 0xf0) {
        const uint32_t address = color_address, pitch = color_pitch;
        const uint32_t value = color_value;  // A8R8G8B8
        // The channels kept: a pixel is A, R, G, B in memory.
        const bool keep[4] = {!(mask & 0x80), !(mask & 0x10), !(mask & 0x20), !(mask & 0x40)};
        const uint8_t bytes[4] = {static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
        for (uint32_t y = y0; y < bottom; ++y)
            for (uint32_t x = x0; x < right; ++x) {
                uint8_t* q = guest_memory() + address + y * pitch + 4 * x;
                for (unsigned c = 0; c < 4; ++c)
                    if (!keep[c]) q[c] = bytes[c];
            }
    }
    if (mask & 3) {
        const uint32_t address = depth_address, pitch = depth_pitch;
        const uint32_t value = depth_value;  // depth in the top 24 bits, stencil in the bottom 8
        for (uint32_t y = y0; y < bottom; ++y)
            for (uint32_t x = x0; x < right; ++x) {
                const uint32_t at_pixel = address + y * pitch + 4 * x;
                uint32_t word = load32(at_pixel);
                if (mask & 1) word = (word & 0xffu) | (value & 0xffffff00u);
                if (mask & 2) word = (word & 0xffffff00u) | (value & 0xffu);
                store32(at_pixel, word);
            }
    }
}

// A flip: the display buffer, from guest memory, to the window.
void flip(uint32_t id, uint32_t at) {
    if (draw_logged()) {
        qilin::rt::log("(draw) flip of display buffer %u", id);
        renderer_flush("a logged flip");
        // Each surface drawn in the frame, as guest memory holds it, to surface-<address>.bmp (A8R8G8B8 ones).
        for (const auto& [address, sf] : g_logged_surfaces) {
            if (sf.format != 8 && sf.format != 0x100) continue;  // (0x100: a Z24S8 surface, its depth as grey)
            char name[64];
            std::snprintf(name, sizeof name, "surface-%08x.bmp", address);
            std::FILE* f = std::fopen(name, "wb");
            if (!f) continue;
            const uint32_t bytes = sf.width * sf.height * 4;
            uint8_t header[54] = {'B', 'M'};
            const auto put = [&](size_t pos, uint32_t v) { for (unsigned i = 0; i < 4; ++i) header[pos + i] = static_cast<uint8_t>(v >> (8 * i)); };
            put(2, 54 + bytes), put(10, 54), put(14, 40), put(18, sf.width), put(22, static_cast<uint32_t>(-static_cast<int32_t>(sf.height)));
            header[26] = 1, header[28] = 32;
            std::fwrite(header, 1, 54, f);
            std::vector<uint8_t> row(sf.width * 4);
            for (uint32_t y = 0; y < sf.height; ++y) {
                const uint8_t* p = guest_memory() + address + y * sf.pitch;
                for (uint32_t x = 0; x < sf.width; ++x) {
                    if (sf.format == 0x100) row[4 * x] = row[4 * x + 1] = row[4 * x + 2] = p[4 * x], row[4 * x + 3] = 255;  // depth's top byte
                    else row[4 * x] = p[4 * x + 3], row[4 * x + 1] = p[4 * x + 2], row[4 * x + 2] = p[4 * x + 1], row[4 * x + 3] = p[4 * x];
                }
                std::fwrite(row.data(), 1, row.size(), f);
            }
            std::fclose(f);
        }
    }
    ++g_flips;
    profile_flip(g_flips);
    profile_hitch_flip(g_flips);
    if (!g_busy_frame && g_frame_draws > 300 && g_frame_main_memory) g_busy_frame = g_flips;
    g_frame_draws = 0, g_frame_main_memory = false;
    const DisplayBuffer b = display_buffer(id);
    if (!b.set) fatal("the RSX is to show display buffer %u, which the game never set (at offset %08x)", id, at);
    const VideoMode mode = video_mode();
    if (!mode.configured || mode.format != 0) fatal("a flip with the video output in format %u, which this runtime doesn't show yet", mode.format);
    const auto show = [b] {
        renderer_flush("a flip");
        // Drawn by the renderer and still on the GPU: shown from there.
        if (renderer_flip(kRsxLocal + b.offset, b.pitch, b.width, b.height)) return;
        std::vector<uint8_t> rgba(size_t{b.width} * b.height * 4);
        const uint8_t* from = guest_memory() + kRsxLocal + b.offset;
        for (uint32_t y = 0; y < b.height; ++y)
            for (uint32_t x = 0; x < b.width; ++x) {
                const uint8_t* p = from + size_t{y} * b.pitch + 4 * x;  // X8R8G8B8: X, R, G, B in memory
                uint8_t* q = rgba.data() + (size_t{y} * b.width + x) * 4;
                q[0] = p[1], q[1] = p[2], q[2] = p[3], q[3] = 255;
            }
        present_frame(Frame{rgba.data(), -1, b.width, b.height});
    };
    if (g_render.on) g_render.push(show);
    else show();
}

// NV308A's image from the CPU: words given in the command stream (COLOR, 0xa400 on) written into the 2D surface from POINT,
// a row of SIZE_IN's width at a time. At its first word the renderer is told which bytes it covers: its batch is written
// back first if it drew there, so the words land in guest memory after everything drawn before (renderer_guest_written). Fields as PSL1GHT's headers name them (it puts
// the object on subchannel 5 too, and calls the set-up rsxSetTransferImage's inline form). Only 32-bit surface formats
// (Y32, A8R8G8B8) are taken: one word a pixel.
void inline_word(uint32_t index, uint32_t word, uint32_t at) {
    const uint32_t format = state(0x6300);
    if (format != 0xb && format != 0xa) fatal("an inline transfer to a surface of format %u, which this runtime doesn't take yet (at offset %08x)", format, at);
    const uint32_t point = state(0xa304), in_size = state(0xa30c), out_size = state(0xa308);
    if (in_size != out_size) fatal("an inline transfer that scales (%08x to %08x) (at offset %08x)", in_size, out_size, at);
    const uint32_t width = in_size & 0xffff, height = in_size >> 16;
    // The words come padded to an even count (PSL1GHT's padSizeInWords): the padding is no pixel.
    if (width && index >= width * height && index < ((width * height + 1) & ~1u)) return;
    if (!width || index >= width * height) fatal("an inline transfer's word %u, past its %u by %u (at offset %08x)", index, width, height, at);
    const uint32_t x = (point & 0xffff) + index % width, y = (point >> 16) + index / width;
    const uint32_t dest = guest_address(surface_location(state(0x6188)), state(0x630c), "an inline transfer's surface"), pitch = state(0x6304) >> 16;
    if (index == 0) {
        const uint64_t start = uint64_t{dest} + uint64_t{point >> 16} * pitch + uint64_t{point & 0xffff} * 4;
        const uint64_t bytes = uint64_t{height - 1} * pitch + uint64_t{width} * 4;
        // (Each word's address wrapped round past the 4 GiB, written over the start of the game's memory.)
        if (start + bytes > (uint64_t{1} << 32))
            fatal("an inline transfer of %ux%u pixels at %08llx (pitch %u), which runs off the end of memory (at offset %08x)", width, height,
                  static_cast<unsigned long long>(start), pitch, at);
        const uint32_t from = static_cast<uint32_t>(start);
        if (!g_render.on) {
            renderer_guest_written(from, bytes, "an inline transfer");
        } else {
            // (Written here at once, in order with the draws gathered, unless a surface or a draw not yet done is there:
            // then after the render thread has done everything before, its batch flushed if it drew there.)
            const bool now = g_render.may_write(from, bytes);
            g_render.push([from, bytes] { renderer_guest_written(from, bytes, "an inline transfer"); });
            if (!now) g_render.drain();
        }
    }
    store32(dest + y * pitch + x * 4, word);
}

// The RSX's last jumps, calls and returns (from, to), for the report of a stop.
std::array<std::pair<uint32_t, uint32_t>, 8> g_transfers{};
std::array<uint32_t, 8> g_transfer_puts{};
uint32_t g_transfer_count = 0;
uint32_t g_put = 0;  // put, as last read
void note_transfer(uint32_t from, uint32_t to) {
    g_transfer_puts[g_transfer_count % g_transfers.size()] = g_put;
    g_transfers[g_transfer_count++ % g_transfers.size()] = {from, to};
}
std::string recent_transfers() {
    std::string out;
    for (uint32_t i = 0; i < g_transfers.size() && i < g_transfer_count; ++i) {
        const auto& [from, to] = g_transfers[(g_transfer_count - 1 - i) % g_transfers.size()];
        char item[64];
        std::snprintf(item, sizeof item, "%s%08x->%08x (put %08x)", out.empty() ? "" : ", ", from, to, g_transfer_puts[(g_transfer_count - 1 - i) % g_transfers.size()]);
        out += item;
    }
    return out;
}
// The words at a command offset, as they are now (for a stop's message): the newest jump's target, where the bad header is.
std::string words_at(uint32_t offset, unsigned count) {
    std::string out;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t address = rsx_io_address(offset + 4 * i);
        char item[16];
        std::snprintf(item, sizeof item, "%s%08x", i ? " " : "", address ? load32(address) : 0u);
        out += address ? item : " (unmapped)";
        if (!address) break;
    }
    return out;
}

// A development aid, never a way to play: RR7_RSX_LATE=<us> has the RSX's thread, let go from a hold (a semaphore it
// acquires, a jump to itself written over), sleep that long before it reads on: the host taking its core at the worst
// moment, to show that the game can't write over what follows the hold first (gcm.hpp's rsx_hold_word).
void late_after_hold() {
    static const long long late = [] {
        const char* text = std::getenv("RR7_RSX_LATE");
        return text ? std::strtoll(text, nullptr, 10) : 0;
    }();
    if (late > 0) std::this_thread::sleep_for(std::chrono::microseconds(late));
}

// Whether a command may hold the RSX (gcm.hpp's rsx_hold_word): a jump to itself, or a header whose methods reach
// NV406E_SEMAPHORE_ACQUIRE.
bool may_hold(uint32_t header, uint32_t at) {
    if ((header & 0xe0000003u) == 0x20000000u) return (header & 0x1ffffffcu) == at;
    if (header & 0xa0030003u) return false;  // (another jump, a call or return, or no command)
    const uint32_t method = header & 0x1ffc, count = (header >> 18) & 0x7ff;
    return (header & 0x40000000u) ? method == 0x0068 : method <= 0x0068 && 0x0068 < method + 4 * count;
}

// A word the game may act on as soon as it is written (a label, the reference): after everything before it is drawn
// and flushed (renderer.hpp), and (gcm.hpp's Hold) only once the RSX has read on past it.
void report(const char* why, uint32_t address, uint32_t value, bool label) {
    if (!g_render.on) {
        renderer_flush(why);
        rsx_reported();  // (before the word: the game may act on it at once)
        store32(address, value);
        if (label) trace::note(trace::Kind::Label, address, value);
        return;
    }
    const uint64_t seq = g_render.pushed() + 1;  // (this one's)
    g_render.push([why, address, value, label, seq] {
        renderer_flush(why);
        g_render.wait_read_on(seq);  // (gone on past it, as the Hold has it: no report outstanding)
        store32(address, value);
        if (label) trace::note(trace::Kind::Label, address, value);
    });
}

// get as the game sees it, where the RSX is now, once the render thread has read everything before
// (renderer_vertices_read). Handed on at every wait as well as at jumps: the game looks at get to know the RSX has
// stopped (in one thread it was written after every command).
uint32_t g_published = UINT32_MAX;  // (the last handed on)
void publish_get(bool moved = false) {
    if (!g_render.on || (r.get == g_published && !moved)) return;
    g_published = r.get;
    g_render.push([control = rsx_setup().control, get = r.get] {
        renderer_vertices_read();
        store32(control + 4, get);
        rsx_get_moved();
    });
}
// Before the RSX waits for what the game writes (a semaphore it acquires, a jump to itself): get where it is, everything
// handed to the render thread done, and the blank it last waited for marked past (gcm.hpp).
void settle() {
    if (!g_render.on) return;
    publish_get();
    g_render.drain();
    rsx_past_blank(rsx_waited_blank());
}
// Before it waits for anything else (put, a blank): get where it is, and the blank marked past once the render thread
// has done what came before.
void before_wait() {
    if (!g_render.on) return;
    publish_get();
    g_render.read_on();
    g_render.mark();
}

// A method that acts, or one not provided (rsx_state.hpp's run_method has the state methods, the vertex programs and
// constants, and SET_BEGIN_END's ranges).
void act(uint32_t method, uint32_t argument, uint32_t at) {
    switch (method) {
    // (Before every label, reference or wait, everything drawn so far is written back to guest memory: renderer.hpp.)
    case 0x0050:  // NV406E_SET_REFERENCE: the game's own mark of how far the RSX has got, readable beside put and get
        report("a reference", rsx_setup().control + 8, argument, false);
        return;
    case 0x0100:  // NO_OPERATION
        return;
    // Labels: words the RSX writes when it reaches the command, by which the game knows how far it has got.
    // (Everything before the command is done by then here: commands are run one after another.)
    case 0x0064:  // NV406E_SEMAPHORE_OFFSET: which label the next two act on
        r.label = argument;
        return;
    case 0x006c:  // NV406E_SEMAPHORE_RELEASE: write it
        report("a semaphore release", label_address(r.label, at), argument, true);
        return;
    case 0x0068:  // NV406E_SEMAPHORE_ACQUIRE: wait until the game has made it this value
        if (g_render.on) g_render.push([] { renderer_flush("a semaphore wait"); });
        else renderer_flush("a semaphore wait");
        settle();
        timed(g_times.wait_label_ns, trace::kRsxLabel, [&] { return rsx_hold_word(label_address(r.label, at), argument, true, std::chrono::steady_clock::now()); });
        trace::note(trace::Kind::Label, label_address(r.label, at), argument, 1);
        late_after_hold();
        return;
    case 0x1d70:  // BACK_END_WRITE_SEMAPHORE_RELEASE: write the label at SET_SEMAPHORE_OFFSET once everything drawn so far is in the surface.
        // The chip writes the argument's red and blue bytes exchanged (the game's library exchanges them first, so the label reads as meant).
        report("a back-end semaphore", label_address(state(0x1d6c), at), (argument & 0xff00ff00u) | ((argument & 0xff) << 16) | ((argument >> 16) & 0xff), true);
        return;
    case 0x1d74:  // TEXTURE_READ_SEMAPHORE_RELEASE: the same label, as given, once every texture read so far is done
        report("a texture-read semaphore", label_address(state(0x1d6c), at), argument, true);
        return;
    case kMethodWaitFlip:  // (the runtime's own) wait until the last flip has been shown
        if (g_flip_shown_at) before_wait();
        if (g_flip_shown_at) timed(g_times.wait_shown_ns, trace::kRsxShown, [] { wait_for_vertical_blank(g_flip_shown_at); });
        return;
    case 0x1d94:  // CLEAR_SURFACE
        timed(g_times.clear_ns, trace::kRsxClear, [&] { clear(argument, at); });
        return;
    case kMethodFlip:  // (the runtime's own) show a display buffer
        // In flip modes 2 and 3 a flip is shown at the next vertical blank. One may be waiting to be shown: the RSX goes
        // on past a flip, and waits at the next one until the last has been shown, so it is never more than a frame
        // ahead of the display. (Flips shown at once let the RSX's thread run ahead of the game: it reached the jump the
        // game ends each frame's commands with before the game had written where it leads, and ran on through zeroes.)
        if (flip_mode() != 1) {
            if (g_flip_shown_at) before_wait();
            if (g_flip_shown_at) timed(g_times.wait_shown_ns, trace::kRsxShown, [] { wait_for_vertical_blank(g_flip_shown_at); });
            const uint64_t shown_at = next_vertical_blank();
            // (The same vertical blank read twice, in one tick of the clock: a gap of 0 counted at index -1.)
            if (g_times.every && g_flip_shown_at && shown_at > g_flip_shown_at) ++g_times.gaps[std::min<uint64_t>(shown_at - g_flip_shown_at, 4) - 1];
            g_flip_shown_at = shown_at;
        } else {
            // WaitFlip applies to this immediate flip, so it must not wait on an earlier one.
            g_flip_shown_at = 0;
        }
        timed(g_times.flip_ns, trace::kRsxFlip, [&] { flip(argument, at); });
        trace::at_flip(g_flips);
        if (trace::on()) trace_parts();
        trace::finish_flip(g_flips);
        if (g_times.every) g_times.flipped(g_flips);
        if (g_times.every && g_flips - g_times.first_flip >= g_times.every) g_times.report(g_flips);
        return;
    case 0x1710:  // INVALIDATE_VERTEX_CACHE_FILE
    case 0x1714:  // INVALIDATE_VERTEX_FILE: the RSX's caches of vertices; this one reads guest memory at each draw
        return;
    case 0x1fd8:  // the texture cache's control (PSL1GHT's TEX_CACHE_CTL): 1 invalidates the fragment programs' textures, 2 the
                  // vertex programs'. Here textures are checked against guest memory once a batch (renderer.cpp: why that is enough).
        if (argument != 1 && argument != 2) qilin::rt::fatal("the RSX's texture cache is given %08x", argument);
        return;
    default:
        if (g_survey) {
            auto& seen = g_surveyed[method];
            if (seen.count++ == 0) seen.first = argument;
            if (method == kMethodFlip || std::chrono::steady_clock::now() > g_survey_ends) end_survey();
            return;
        }
        const uint32_t target = g_transfer_count ? g_transfers[(g_transfer_count - 1) % g_transfers.size()].second : 0;
        fatal("the RSX is given method %04x (argument %08x, at offset %08x), which this runtime doesn't provide yet; its last jumps, newest first: %s; "
              "now at the newest jump's target: %s; before the header: %s",
              method, argument, at, recent_transfers().c_str(), words_at(target, 8).c_str(), words_at(at >= 32 ? at - 32 : 0, 8).c_str());
    }
}

// What run_command hands back to this thread.
struct Acts {
    bool trace = false;  // RR7_RSX_TRACE
    void draw(uint32_t first, uint32_t count, bool indexed, uint32_t at) {
        timed(g_times.draw_ns, 0, [&] { rr7::draw(first, count, indexed, at); });
    }
    void inline_word(uint32_t index, uint32_t word, uint32_t at) { rr7::inline_word(index, word, at); }
    void method(uint32_t method, uint32_t argument, uint32_t at) { act(method, argument, at); }
};

void serve() {
    profile_host_thread("RSX");
    raise_frame_thread("RSX");
    const RsxSetup setup = rsx_setup();
    const uint32_t control = setup.control;
    // GCM installs one contiguous mapping when it starts the RSX.
    const auto io_bytes = static_cast<uint32_t>(std::min<uint64_t>(setup.io_size, (uint64_t{1} << 32) - setup.io_address));
    r.get = load32(control + 4);
    // The state the system's start-up leaves, which the game relies on without setting: the depth surface in the RSX's own
    // memory. *A stated choice: the game sets its other surfaces' context objects (colour B to D in the RSX's memory) but
    // never the depth surface's, whose offset fits the RSX's memory.*
    r.s.state[0x0198 / 4] = 0xFEED0000u;
    // Likewise the 2D surface's (subchannel 3) source and destination: the game sets neither and its offsets fit the RSX's
    // memory (*a stated choice, as the depth surface's*).
    r.s.state[0x6184 / 4] = r.s.state[0x6188 / 4] = 0xFEED0000u;
    // And the clear's rectangle (SET_CLEAR_RECT_HORIZONTAL, VERTICAL: origin and size) covering everything: the game never
    // sets it and clears with it, so the system's start-up must (*a stated choice*: 0 to 4095 each way, clipped to the surface).
    r.s.state[0x1d98 / 4] = r.s.state[0x1d9c / 4] = 0x0fff0000u;
    // And the edge flag (SET_EDGE_FLAG) on, as OpenGL starts it (*a stated choice*: what the system leaves isn't known here).
    r.s.state[0x1454 / 4] = 1;
    g_survey = std::getenv("RR7_RSX_SURVEY") != nullptr;
    const char* const split = std::getenv("RR7_RSX_SPLIT");
    if (split && std::strcmp(split, "1") == 0 && !g_survey && !draw_log().enabled) g_render.start();
    else renderer_on_rsx_thread();
    trace::t_thread = trace::kRsxThread;
    if (const char* every = std::getenv("RR7_FRAME_TIMES")) {
        if (*every) {
            const auto end = every + std::strlen(every);
            const auto parsed = std::from_chars(every, end, g_times.every);
            if (parsed.ec != std::errc{} || parsed.ptr != end) fatal("RR7_FRAME_TIMES is a flip interval, not \"%s\"", every);
        }
        if (!g_times.every) g_times.every = 300;
        g_times.begin(g_flips);
    }
    Acts acts;
    acts.trace = std::getenv("RR7_RSX_TRACE") != nullptr;
    g_survey_ends = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    uint32_t idle = 0;
    bool after_transfer = false;  // the last command was a jump, call or return
    std::chrono::steady_clock::time_point idle_since{};
    bool idle_flushed = false;
    uint32_t put = r.get;  // as last read: read again only once get has reached it
    for (;;) {
        if (r.get == put) {
            put = load32(control);
            // (The commands before put were written before it moved: the game's own fence orders that, and this one keeps
            // this thread's reads of them after its read of put.)
            std::atomic_thread_fence(std::memory_order_acquire);
            g_put = put;
        }
        if (r.get == put) {
            // Out of commands for 2 ms: what was drawn goes to guest memory. (Not at once: the game often runs the RSX dry
            // mid-frame while it writes the rest, and a flush writes every surface drawn back. A game can only rely on drawn
            // results through a label, a wait or a flip, which flush at once; this is for one that watches get.)
            if (idle == 0) idle_since = std::chrono::steady_clock::now(), idle_flushed = false;
            if (!idle_flushed && std::chrono::steady_clock::now() - idle_since > std::chrono::milliseconds(2)) {
                if (g_render.on) g_render.push([] { renderer_flush("the RSX idle"); });
                else renderer_flush("the RSX idle");
                idle_flushed = true;
            }
            if (g_survey && std::chrono::steady_clock::now() > g_survey_ends) end_survey();
            // Nothing to do. (The console's RSX is told when put moves; here the game's own code moves it in memory, so it is
            // waited for as rsx_wait_word does it, gcm.hpp: woken when it moves, or soon after; until the idle flush is due.)
            if (g_render.on) {
                ++idle;
                before_wait();  // (get as the game sees it: publish_get)
            } else {
                if (idle == 0) renderer_vertices_read();
                if (idle++ == 0) rsx_get_moved();  // (the command buffer's callback may wait for the RSX to have stopped)
            }
            timed(g_times.wait_put_ns, trace::kRsxPut, [&] {
                return rsx_wait_word(control, put, false, idle_since,
                                     !idle_flushed ? idle_since + std::chrono::milliseconds(2) : g_survey ? g_survey_ends : std::chrono::steady_clock::time_point::max());
            });
            continue;
        }
        idle = 0;
        const uint32_t address = setup.io_address + r.get;
        if (r.get > io_bytes - 4 || !address)
            fatal("the RSX's get is at offset %08x, where nothing is mapped (put %08x)", r.get, put);
        const uint32_t header = load32(address);
        if (!may_hold(header, r.get)) rsx_reads_on();  // (past a hold or report: the game may write over what came before, gcm.hpp)
        if (g_render.on) g_render.read_on();
        // A zero word where a jump lands: the game's trampoline (it ends each frame's commands with a jump to 0x1b00,
        // and writes there a jump on to the next frame's) not yet visible to this thread, though put has moved past it.
        // Executed, its zeroes run on as no-ops through whatever memory follows. It is waited for, a while: what it
        // becomes, and after how long, are logged (the first 20), and if it stays zero it is run as it is.
        if (header == 0 && after_transfer) {
            before_wait();
            const auto from = std::chrono::steady_clock::now();
            uint32_t now = 0;
            now = timed(g_times.wait_jump_ns, trace::kRsxJump, [&] { return rsx_wait_word(address, 0, false, from, from + std::chrono::milliseconds(250)); });
            static int logged = 0;
            if (logged < 20) {
                ++logged;
                qilin::rt::log("(rsx) a zero word where a jump landed, at offset %08x (put %08x): %08x after %lld us", r.get, put, now,
                               static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count()));
            }
            if (now != 0) continue;
        }
        bool transferred = true;  // a jump, call or return: cleared for a command
        uint32_t next;
        if ((header & 0xe0000003u) == 0x20000000u) {  // a jump, as first made
            next = header & 0x1ffffffcu;
            if (next != r.get) note_transfer(r.get, next);
            if (next == r.get) {  // to itself: the game's way of holding the RSX here until it writes over it
                if (g_render.on) {
                    g_render.push([] { renderer_flush("a jump to itself"); });
                    settle();
                } else {
                    renderer_flush("a jump to itself");
                }
                if (g_survey && std::chrono::steady_clock::now() > g_survey_ends) end_survey();
                timed(g_times.wait_jump_ns, trace::kRsxJump, [&] {
                    return rsx_hold_word(address, header, false, std::chrono::steady_clock::now(), g_survey ? g_survey_ends : std::chrono::steady_clock::time_point::max());
                });
                late_after_hold();
                continue;
            }
        } else if ((header & 3) == 1) {  // a jump, as made later
            next = header & 0xfffffffcu;
            note_transfer(r.get, next);
        } else if ((header & 3) == 2) {  // a call
            if (r.in_call) fatal("the RSX is given a call inside a call, at offset %08x", r.get);
            r.in_call = true;
            r.return_to = r.get + 4;
            next = header & 0xfffffffcu;
            note_transfer(r.get, next);
        } else if (header == 0x00020000u) {  // a return
            if (!r.in_call) fatal("the RSX is given a return with no call, at offset %08x", r.get);
            r.in_call = false;
            next = r.return_to;
            note_transfer(r.get, next);
        } else {
            if (header & 0xa0030003u) {
                const uint32_t target = g_transfer_count ? g_transfers[(g_transfer_count - 1) % g_transfers.size()].second : 0;
                fatal("the RSX is given a command it can't read: %08x at offset %08x (put %08x); its last jumps, newest first: %s; now at the newest jump's target: %s; "
                      "before the header: %s",
                      header, r.get, put, recent_transfers().c_str(), words_at(target, 8).c_str(), words_at(r.get >= 32 ? r.get - 32 : 0, 8).c_str());
            }
            transferred = false;
            const uint32_t count = (header >> 18) & 0x7ff, method = header & 0xfffc;
            const bool same = (header & 0x40000000u) != 0;  // every argument to the one method
            // (Its arguments inside the mapping, as its header is: a command at the mapping's end was read on past it.)
            if (count >= (io_bytes - r.get) / 4)
                fatal("the RSX is given a command of %u arguments at offset %08x that runs past the mapped memory (put %08x)", count, r.get, put);
            run_command(r.s, method, count, same, guest_memory() + address + 4, r.get, acts);
            next = r.get + 4 + 4 * count;
            ++r.commands;
        }
        after_transfer = transferred;
        r.get = next;
        if (g_render.on) {
            // (get moves for the game once the render thread has read everything before: renderer_vertices_read. Between
            // jumps the game sees it only when the RSX runs out of commands or waits.)
            if (transferred) publish_get(true);
            continue;
        }
        if (transferred) renderer_vertices_read();  // (before get leaves a piece of the buffer: the game may reuse it)
        store32(control + 4, next);
        if (transferred) rsx_get_moved();  // (the command buffer's callback may wait for get to leave a piece)
    }
}

}  // namespace

void start_rsx() { qilin::rt::needed_thread("the graphics chip", [] { return std::thread(serve); }).detach(); }

}  // namespace rr7
