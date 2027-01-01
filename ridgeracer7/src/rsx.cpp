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
#include <vector>
#include <chrono>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>

#include "gcm.hpp"
#include "rsx_render_thread.hpp"
#include "rsx_state.hpp"
#include "render_formats.hpp"
#include "renderer.hpp"
#include "video.hpp"
#include "disturb.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "load_hold.hpp"
#include "machine.hpp"
#include "qilin/host/frame_times.hpp"
#include "left_out.hpp"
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
// The vertical blank the last flip is shown at (modes 2 and 3), 0 for one shown at once: set by the thread that flips.
std::atomic<uint64_t> g_flip_shown_at{0};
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

// The address of the label at this offset among the labels, 0 past them: nothing is written or waited for there. (The game may
// point the RSX's semaphore object elsewhere, SET_CONTEXT_DMA_SEMAPHORE. Its library's objects are all the labels' here; any
// other is taken for them too, and said: the game would wait for ever for one not written.)
uint32_t label_address(uint32_t offset, uint32_t at) {
    constexpr uint32_t kLabelsObject = 0x66616661u, kLabelsSize = 256 * 16;
    if (const uint32_t object = r.s[0x01a4]; object != 0 && object != kLabelsObject)
        note_left_out("the RSX's semaphore object %08x, taken for the labels' (at offset %08x)", object, at);
    if (offset > kLabelsSize - 4 || (offset & 3)) {
        note_left_out("a label at offset %#x, outside the labels (at offset %08x)", offset, at);
        return 0;
    }
    return rsx_setup().labels + offset;
}

// Guest memory as the RSX reads it.
GuestView guest() { return {guest_memory(), rsx_io_address}; }
uint32_t guest_address(uint32_t location, uint32_t offset, const char* what) { return rr7::guest_address(guest(), location, offset, what); }

uint32_t state(uint32_t method) { return r.s[method]; }

// ---- The RSX in two threads ----
// The commands' thread (serve, below) reads the game's commands and keeps the methods' state; the render thread does the
// rest in their order (rsx_render_thread.hpp, with why that is safe), so that the commands of one draw are read while the one
// before is recorded. A race's frame was 8 ms of one thread, some 3 of them reading commands and gathering draws.
//
// Two threads where the computer has four logical processors or more, but on phones and tablets, whose processors aren't
// alike and share their heat. (Rave City Riverfront's flyover, countdown and start, 2026-12-25, other programs busy, a Ryzen 7
// 5800X, ms a flip in one thread and in two: 9.03 and 7.77, 9.00 and 6.84; the process held to four logical processors of
// two cores, 7.95 and 6.72, 8.19 and 7.43; held to two, one pair of runs, 15.80 and 20.75, and the sound woke late more
// often. No computer that has only so many was tried.) RR7_RSX_SPLIT=0 or 1 says which (a development aid). Always one with RR7_DRAWLOG or RR7_RSX_SURVEY, which look at each draw as its commands are read.
//
// (Before, the render thread was handed whole constants and copies of what a draw reads, the commands' thread wrote inline
// transfers itself, and waited at each label for the render thread to finish: that lost, 47 to 57 flips a second where one
// thread held 60, on 2026-12-02.)
RsxRenderThread g_render;
bool two_threads_wanted() {
    if (g_survey || std::getenv("RR7_DRAWLOG")) return false;
    if (const char* const split = std::getenv("RR7_RSX_SPLIT"); split && *split) return std::strcmp(split, "0") != 0;
#if defined(__ANDROID__) || defined(QILIN_IOS)
    return false;
#else
    return std::thread::hardware_concurrency() >= 4;  // (0 where the system doesn't say: one thread)
#endif
}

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
    // (Added to by the commands' thread or the render thread, taken by the one that flips.)
    std::atomic<uint64_t> wait_put_ns{0}, wait_label_ns{0}, wait_jump_ns{0}, wait_shown_ns{0}, flip_ns{0}, draw_ns{0}, clear_ns{0};
    uint64_t gaps[4] = {};  // vertical blanks between one flip and the next shown: 1, 2, 3, more
    qilin::host::SlowestSecond slowest_second;
    RendererTimes renderer{};
    // The longest time from one flip to the next in the window (a hitch: new scenery's textures, a pipeline), and the flip it ended at.
    Clock::time_point last_flip{};
    uint64_t longest_gap_ns = 0, longest_gap_flip = 0;
    void begin(uint64_t flips) {
        start = Clock::now(), first_flip = flips;
        longest_gap_ns = 0, longest_gap_flip = flips;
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
auto timed(std::atomic<uint64_t>& ns, uint32_t what, F&& f) {
    if (!g_times.every && !trace::on()) return f();
    struct Add {
        std::atomic<uint64_t>& ns;
        uint32_t what;
        std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();
        Add(std::atomic<uint64_t>& n, uint32_t w) : ns(n), what(w) {
            if (what) trace::note(trace::Kind::RsxWait, what);
        }
        Add(const Add&) = delete;
        Add& operator=(const Add&) = delete;
        ~Add() {
            ns.fetch_add(ns_since(t), std::memory_order_relaxed);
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
    const auto take = [](std::atomic<uint64_t>& ns) { return ns.exchange(0, std::memory_order_relaxed); };
    const uint64_t put = take(wait_put_ns), label = take(wait_label_ns), jump = take(wait_jump_ns), shown = take(wait_shown_ns);
    const uint64_t flipping = take(flip_ns), drawing = take(draw_ns), clearing = take(clear_ns);
    const uint64_t behind = take(g_render.behind_ns), idle = take(g_render.idle_ns), reports = take(g_render.report_ns);
    const uint64_t waits = put + label + jump + shown + behind, recording = now.draw_ns - renderer.draw_ns;
    using ull = unsigned long long;
    qilin::rt::log("frames %llu-%llu: %.1f flips a second (%.2f ms each), %llu in the slowest second, the longest from one flip to the next %.1f ms (to flip %llu); "
                   "vertical blanks between flips 1: %llu, 2: %llu, 3: %llu, more: %llu",
                   static_cast<ull>(first_flip), static_cast<ull>(flips), count * 1000.0 / wall, wall / count,
                   static_cast<ull>(slowest_second.take()), static_cast<double>(longest_gap_ns) / 1e6, static_cast<ull>(longest_gap_flip),
                   static_cast<ull>(gaps[0]), static_cast<ull>(gaps[1]), static_cast<ull>(gaps[2]), static_cast<ull>(gaps[3]));
    qilin::rt::log("frames:   the RSX's thread a flip: busy %.2f ms, waiting %.2f ms (for commands %.2f, a label %.2f, a jump %.2f, the last flip shown %.2f); the flip itself %.2f ms, "
                   "draws gathered %.2f ms, clears %.2f ms",
                   wall / count - per(waits), per(waits), per(put), per(label), per(jump), per(shown), per(flipping),
                   per(g_render.on ? drawing : drawing - std::min(drawing, recording)), per(clearing));
    if (g_render.on)
        qilin::rt::log("frames:   the RSX in two threads: the one above reads the commands, and waited %.2f ms a flip for the other, its render thread: busy %.2f ms, waiting %.2f ms "
                       "(for commands %.2f, at labels %.2f)",
                       per(behind), wall / count - per(idle + reports), per(idle + reports), per(idle), per(reports));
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
    {
        const auto again = [&](size_t i) { return static_cast<ull>(now.read_again[i] - was.read_again[i]); };
        qilin::rt::log("frames:   read again in one batch, in all these flips (get shown %.1f times a flip): not watched / of them changed / a watch lost / of them changed: "
                       "runs of vertices %llu/%llu/%llu/%llu, index lists %llu/%llu/%llu/%llu, textures %llu/%llu/%llu/%llu; %.1f KB hashed a flip for it",
                       each(now.reads_told - was.reads_told), again(0), again(1), again(2), again(3), again(4), again(5), again(6), again(7), again(8), again(9), again(10), again(11),
                       static_cast<double>(now.read_again_bytes - was.read_again_bytes) / 1024 / count);
    }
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
    const uint64_t drawing = g_times.draw_ns.load(std::memory_order_relaxed);
    const uint64_t before = report_start == g_times.first_flip ? gathered : 0, all = drawing - std::min(drawing, before);
    const uint64_t renderer = g_render.on ? 0 : now.draw_ns - was.draw_ns;  // (in two threads they are apart already)
    part(trace::kPartGatherNs, all > renderer ? all - renderer : 0);
    gathered = drawing;
    report_start = g_times.first_flip;
    was = now;
}

// One draw of vertices [first, first + count), with the state the methods have left.
void draw(uint32_t first, uint32_t count, bool indexed, uint32_t at) {
    static Draw one;  // (one, reused, when the RSX is one thread; else the one the render thread is handed)
    Draw& d = g_render.on ? g_render.next_draw() : one;
    GuestView view = guest();
    if (g_render.on) {
        if (!gather_state(r.s, view, first, count, indexed, at, d)) return;  // (what it reads of guest memory: the render thread, in turn)
    } else {
        if (!draw_logged()) view.kept_indices = renderer_kept_indices, view.fragment_in_place = true;
        if (!gather_draw(r.s, view, first, count, indexed, at, d)) return;
    }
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
    g_render.push_draw();
}

void clear_in_memory(uint32_t mask, uint32_t x0, uint32_t y0, uint32_t right, uint32_t bottom, uint32_t color_address, uint32_t color_pitch, uint32_t color_value,
                     uint32_t depth_address, uint32_t depth_pitch, uint32_t depth_value);

// CLEAR_SURFACE: the colour surface and the depth-stencil surface filled with their clear values: on the GPU, in the
// renderer's batch, or (a clear of only some colour channels) in guest memory after a flush. The argument's bits: depth 1,
// stencil 2, red 0x10, green 0x20, blue 0x40, alpha 0x80. *The clear rectangle is taken in the surface's own coordinates, from its top-left corner, and
// the colour write mask is not applied to a clear: stated choices, to be compared with the console. Whether the scissor limits
// a clear isn't known here: the game's clears seen so far are under a scissor covering their surface.*
void clear_surface(uint32_t mask, uint32_t at) {
    if (draw_logged())
        qilin::rt::log("(draw) clear %#x of surface offset %08x %ux%u, colour %08x, depth-stencil %08x at offset %08x | scissor %u,%u %ux%u", mask, state(0x0210),
                       state(0x0200) >> 16, state(0x0204) >> 16, state(0x1d90), state(0x1d8c), state(0x0214), state(0x08c0) & 0xffff, state(0x08c4) & 0xffff,
                       state(0x08c0) >> 16, state(0x08c4) >> 16);
    if (mask & ~0xf3u) note_left_out("CLEAR_SURFACE's bits %#x, which this runtime doesn't know (at offset %08x)", mask & ~0xf3u, at);
    mask &= 0xf3u;
    const uint32_t format = state(0x0208);
    if (((format >> 8) & 0xf) != 1) leave_out("a clear of a surface of type %u (not linear) (at offset %08x)", (format >> 8) & 0xf, at);
    const uint32_t x0 = state(0x1d98) & 0xffff, x1 = x0 + (state(0x1d98) >> 16), y0 = state(0x1d9c) & 0xffff, y1 = y0 + (state(0x1d9c) >> 16);
    const uint32_t width = state(0x0200) >> 16, height = state(0x0204) >> 16;
    const uint32_t right = std::min(x1, width), bottom = std::min(y1, height);
    // (One of the two that can't be cleared leaves the other to be.)
    if ((mask & 0xf0) && !(state(0x0220) & 1)) {
        note_left_out("the colour of a clear of colour targets %#x (only surface A is taken yet) (at offset %08x)", state(0x0220), at);
        mask &= 3u;
    }
    if ((mask & 0xf0) && (format & 0x1f) != 8) {
        note_left_out("the colour of a clear of a surface of format %u, which this runtime doesn't clear yet (at offset %08x)", format & 0x1f, at);
        mask &= 3u;
    }
    if ((mask & 3) && ((format >> 5) & 7) != 2) {
        note_left_out("the depth of a clear of a depth surface of format %u, which this runtime doesn't clear yet (at offset %08x)", (format >> 5) & 7, at);
        mask &= 0xf0u;
    }
    if (!mask) return;
    const auto rows = [&](uint32_t object, uint32_t offset, uint32_t pitch) { return surface_rows(surface_location(object), offset, pitch, height); };
    // All four colour channels or none: the renderer's.
    if ((mask & 0xf0) == 0xf0 || (mask & 0xf0) == 0) {
        Clear c;
        c.x0 = std::min(x0, width), c.y0 = std::min(y0, height), c.x1 = right, c.y1 = bottom;
        if (mask & 0xf0) {
            c.color = true, c.color_value = state(0x1d90);
            c.color_surface = {guest_address(surface_location(state(0x0194)), state(0x0210), "a colour surface"), state(0x020c), format & 0x1f, width,
                               rows(state(0x0194), state(0x0210), state(0x020c))};
        }
        if (mask & 3) {
            c.depth = (mask & 1) != 0, c.stencil = (mask & 2) != 0, c.depth_value = state(0x1d8c);
            c.depth_surface = {guest_address(surface_location(state(0x0198)), state(0x0214), "a depth surface"), state(0x022c), 2, width,
                               rows(state(0x0198), state(0x0214), state(0x022c))};
        }
        if (g_render.on) g_render.push_clear(c);
        else renderer_clear(c);
        return;
    }
    // Some colour channels: in guest memory, after a flush.
    const uint32_t color_address = mask & 0xf0 ? guest_address(surface_location(state(0x0194)), state(0x0210), "a colour surface") : 0, color_pitch = state(0x020c);
    const uint32_t color_value = state(0x1d90), depth_value = state(0x1d8c), depth_pitch = state(0x022c);
    const uint32_t depth_address = mask & 3 ? guest_address(surface_location(state(0x0198)), state(0x0214), "a depth surface") : 0;
    // (Rows past the end of the memory they begin in went where there is none, or over the start of the game's.)
    for (const auto& [address, pitch, used] : {std::tuple{color_address, color_pitch, (mask & 0xf0) != 0}, std::tuple{depth_address, depth_pitch, (mask & 3) != 0}})
        if (used && bottom > y0 && right > x0 && !rsx_has(address, uint64_t{bottom - 1} * pitch + uint64_t{right} * 4))
            leave_out("a clear of %ux%u pixels at %08x (pitch %u), which runs off the end of memory (at offset %08x)", right, bottom, address, pitch, at);
    if (g_render.on) {
        // (Rare enough to wait for: the renderer's batch flushed in its turn, nothing left for the render thread to do while
        // this one writes, and what it writes seen by the render thread with the next item.)
        g_render.push_call([](RsxRenderThread&, const RsxRenderThread::Args&, uint64_t) { renderer_flush("a clear"); });
        g_render.drain();
    } else {
        renderer_flush("a clear");
    }
    clear_in_memory(mask, x0, y0, right, bottom, color_address, color_pitch, color_value, depth_address, depth_pitch, depth_value);
}

void clear(uint32_t mask, uint32_t at) {
    try {
        clear_surface(mask, at);
    } catch (const LeftOut&) {
    }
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

// What a flip does once everything before it is done: the picture handed to the window, and the flip counted. (On the render
// thread when there is one: the blank it is shown at, then, is the next after what it shows is drawn, as with one thread.)
void show(const DisplayBuffer& b, bool at_blank) {
    if (at_blank) {
        const uint64_t shown_at = next_vertical_blank(), last = g_flip_shown_at.load(std::memory_order_relaxed);
        // (The same vertical blank read twice, in one tick of the clock: a gap of 0 counted at index -1.)
        if (g_times.every && last && shown_at > last) ++g_times.gaps[std::min<uint64_t>(shown_at - last, 4) - 1];
        g_flip_shown_at.store(shown_at, std::memory_order_relaxed);
    } else {
        // WaitFlip applies to this immediate flip, so it must not wait on an earlier one.
        g_flip_shown_at.store(0, std::memory_order_relaxed);
    }
    timed(g_times.flip_ns, trace::kRsxFlip, [&] {
        ++g_flips;
        load_hold::flipped();
        profile_flip(g_flips);
        profile_hitch_flip(g_flips);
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
    });
    trace::at_flip(g_flips);
    if (trace::on()) trace_parts();
    trace::finish_flip(g_flips);
    if (g_times.every) g_times.flipped(g_flips);
    if (g_times.every && g_flips - g_times.first_flip >= g_times.every) g_times.report(g_flips);
}
uint64_t g_flip_item = 0;  // the last flip as handed to the render thread (its item), if it is shown at a blank; else 0
// The vertical blank the last flip is shown at, or 0: known once it has been done.
uint64_t last_flip_shown_at() {
    if (g_render.on) g_render.wait_done(g_flip_item);
    return g_flip_shown_at.load(std::memory_order_relaxed);  // (seen by way of the item done)
}

// A flip: the display buffer, from guest memory, to the window; at the next vertical blank, or at once.
void flip(uint32_t id, bool at_blank, uint32_t at) {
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
    if (draw_log().enabled && !g_busy_frame && g_frame_draws > 300 && g_frame_main_memory) g_busy_frame = g_flips + 1;  // (the frame after this flip)
    g_frame_draws = 0, g_frame_main_memory = false;
    const DisplayBuffer b = display_buffer(id);
    if (!b.set) {  // (what was shown stays)
        note_left_out("a flip to display buffer %u, which the game never set (at offset %08x)", id, at);
        g_flip_item = 0;
        return;
    }
    const VideoMode mode = video_mode();
    if (!mode.configured || mode.format != 0) note_left_out("the video output's format %u: the picture is shown as X8R8G8B8", mode.format);
    if (!g_render.on) {
        show(b, at_blank);
        return;
    }
    const uint64_t item = g_render.push_call(
        [](RsxRenderThread&, const RsxRenderThread::Args& a, uint64_t) { show({.offset = a[0], .pitch = a[1], .width = a[2], .height = a[3], .set = true}, a[4] != 0); },
        {b.offset, b.pitch, b.width, b.height, at_blank});
    g_flip_item = at_blank ? item : 0;
}

// NV308A's image from the CPU: words given in the command stream (COLOR, 0xa400 on) written into the 2D surface from POINT,
// a row of SIZE_IN's width at a time. At its first word the renderer is told which bytes it covers: its batch is written
// back first if it drew there, so the words land in guest memory after everything drawn before (renderer_guest_written). Fields as PSL1GHT's headers name them (it puts
// the object on subchannel 5 too, and calls the set-up rsxSetTransferImage's inline form). Only 32-bit surface formats
// (Y32, A8R8G8B8) are taken: one word a pixel.
void inline_word(uint32_t index, uint32_t word, uint32_t at) {
    const uint32_t format = state(0x6300);
    if (format != 0xb && format != 0xa) return void(note_left_out("an inline transfer to a surface of format %u, which this runtime doesn't take yet", format));
    const uint32_t point = state(0xa304), in_size = state(0xa30c), out_size = state(0xa308);
    if (in_size != out_size) return void(note_left_out("an inline transfer that scales (%08x to %08x)", in_size, out_size));
    const uint32_t width = in_size & 0xffff, height = in_size >> 16;
    // The words come padded to an even count (PSL1GHT's padSizeInWords): the padding is no pixel.
    if (width && index >= width * height && index < ((width * height + 1) & ~1u)) return;
    if (!width || index >= width * height) return void(note_left_out("an inline transfer's words past its %u by %u (at offset %08x)", width, height, at));
    const uint32_t x = (point & 0xffff) + index % width, y = (point >> 16) + index / width;
    uint32_t dest;
    try {
        dest = guest_address(surface_location(state(0x6188)), state(0x630c), "an inline transfer's surface");
    } catch (const LeftOut&) {
        return;
    }
    const uint32_t pitch = state(0x6304) >> 16;
    const uint64_t start = uint64_t{dest} + uint64_t{point >> 16} * pitch + uint64_t{point & 0xffff} * 4;
    const uint64_t bytes = uint64_t{height - 1} * pitch + uint64_t{width} * 4;
    // (Every word of it, not its first alone: written past the memory the RSX has, they went where there is none, or over
    // the start of the game's memory.)
    if (start > UINT32_MAX || !rsx_has(static_cast<uint32_t>(start), bytes))
        return void(note_left_out("an inline transfer of %ux%u pixels at %08llx (pitch %u), which runs off the end of memory", width, height, static_cast<unsigned long long>(start), pitch));
    if (g_render.on) {
        // (Written by the render thread in its turn: after the draws before have read what is there, and before those after.)
        g_render.inline_word(static_cast<uint32_t>(start), static_cast<uint32_t>(bytes), pitch, width, index, word);
        return;
    }
    if (index == 0) renderer_guest_written(static_cast<uint32_t>(start), bytes, "an inline transfer");
    store32(dest + y * pitch + x * 4, word);
}

// A picture copied from one place in memory to another (the game's cellGcmSetTransferImage: what is on the screen, into a texture).
// Rare: done in guest memory, after what is drawn is there. (But a split screen's, two strips every frame, by the renderer: each
// waited for the GPU twice, and above 1x the half copied came back softer than the one drawn, each half in turn.)
void copy_rows(const ImageCopy& c) {
    if (renderer_copy_screen(c.from, c.from_pitch, c.to, c.to_pitch, c.bytes, c.rows)) return;
    renderer_flush("an image copied");
    renderer_guest_written(c.to, uint64_t{c.rows - 1} * c.to_pitch + c.bytes, "an image copied");
    renderer_guest_access(c.from, uint64_t{c.rows - 1} * c.from_pitch + c.bytes);
    renderer_guest_access(c.to, uint64_t{c.rows - 1} * c.to_pitch + c.bytes);
    for (uint32_t y = 0; y < c.rows; ++y)
        std::memmove(guest_memory() + c.to + y * c.to_pitch, guest_memory() + c.from + y * c.from_pitch, c.bytes);
    renderer_screen_copied(c.from, c.from_pitch, c.to, c.to_pitch, c.bytes, c.rows);
}
void copy_image(uint32_t place) {
    try {
        const ImageCopy c = image_copy(r.s, guest(), place);
        if (!c.bytes || !c.rows) return;
        if (!g_render.on) return copy_rows(c);
        g_render.push_call([](RsxRenderThread&, const RsxRenderThread::Args& a, uint64_t) { copy_rows({a[0], a[1], a[2], a[3], a[4], a[5]}); },
                           {c.from, c.from_pitch, c.to, c.to_pitch, c.bytes, c.rows});
    } catch (const LeftOut&) {
    }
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

void show_get();
// A word the game takes to mean that what came before it is done (a label, the reference, get), stored after all of that: the
// memory written for it, the vertices and commands read, the Hold's count. A plain store may be seen before them on ARM.
void tell_game(uint32_t address, uint32_t value) {
    std::atomic_thread_fence(std::memory_order_release);
    store32(address, value);
}
// A word the game may act on as soon as it is written (a label, the reference): after everything before it is drawn
// and flushed (renderer.hpp), and (gcm.hpp's Hold) only once the RSX has read on past it.
enum class Report : uint32_t { reference, release, back_end, texture_read };
constexpr std::array<const char*, 4> kReports{"a reference", "a semaphore release", "a back-end semaphore", "a texture-read semaphore"};
void report(Report what, uint32_t address, uint32_t value) {
    if (!address) return;  // (label_address: outside the labels)
    const bool label = what != Report::reference;
    if (!g_render.on) {
        disturb::at(disturb::Place::rsx);
        renderer_flush(kReports[static_cast<size_t>(what)]);
        show_get();
        rsx_reported();  // (before the word: the game may act on it at once)
        tell_game(address, value);
        if (label) trace::note(trace::Kind::Label, address, value);
        return;
    }
    g_render.push_report(
        [](RsxRenderThread& thread, const RsxRenderThread::Args& a, uint64_t seq) {
            disturb::at(disturb::Place::rsx);
            renderer_flush(kReports[a[0]]);
            // (Read on past it: no report outstanding, as the Hold has it. Else the commands' thread is asleep at a hold until
            // this is done, and the report is outstanding until it begins that.)
            const bool past = thread.wait_read_on(seq);
            if (!past) rsx_reported();
            tell_game(a[1], a[2]);
            if (past) rsx_report_seen();
            if (a[0] != static_cast<uint32_t>(Report::reference)) trace::note(trace::Kind::Label, a[1], a[2]);
        },
        {static_cast<uint32_t>(what), address, value});
}

// get as the game sees it, where the RSX is now, once the render thread has read everything before
// (renderer_vertices_read). Handed on at every wait as well as at jumps: the game looks at get to know the RSX has
// stopped (in one thread it is written after every command).
uint32_t g_published = UINT32_MAX;  // (the last handed on)
void publish_get(bool moved = false) {
    if (!g_render.on || (r.get == g_published && !moved)) return;
    g_published = r.get;
    g_render.push_call(
        [](RsxRenderThread&, const RsxRenderThread::Args& a, uint64_t) {
            renderer_vertices_read();
            tell_game(a[0], a[1]);
            rsx_get_moved();
        },
        {rsx_setup().control + 4, r.get});
}
// In one thread get is written after every command, but not past draws whose vertices the game could still write over unseen
// (renderer_reads_unwatched: a scene's first frames): then it is held back until the next jump, or until this, before the RSX
// waits, says anything or stops, as get is in two threads.
bool g_get_held_back = false;
void show_get() {
    if (!g_get_held_back) return;
    g_get_held_back = false;
    renderer_vertices_read();
    tell_game(rsx_setup().control + 4, r.get);
}
// Before the RSX waits: get where it is, and the blank it last waited for marked past once the render thread has done what
// came before (gcm.hpp's rsx_past_blank); then the commands' thread has read on past it all. The render thread needn't have
// finished: it goes on while this one waits, as a console's back end does.
void before_wait() {
    if (!g_render.on) return show_get();
    publish_get();
    static uint64_t marked = 0;
    if (const uint64_t n = rsx_waited_blank(); n && n != marked) {
        marked = n;
        g_render.push_call([](RsxRenderThread&, const RsxRenderThread::Args& a, uint64_t) { rsx_past_blank(uint64_t{a[0]} << 32 | a[1]); },
                           {static_cast<uint32_t>(n >> 32), static_cast<uint32_t>(n)});
    }
    g_render.kick();
    g_render.read_on();
}
// A hold (a semaphore the RSX acquires, a jump to itself): everything drawn is flushed first. In two threads that is handed
// on only once the hold is begun (gcm.hpp: rsx_hold_word), as is that the commands' thread has read on: neither may be said
// before, and a wait for room in the ring says the latter.
void flush_before_hold() {
    if (!g_render.on) renderer_flush("a hold"), show_get();
}
void hold_begun() {
    if (!g_render.on) return;
    g_render.push_call([](RsxRenderThread&, const RsxRenderThread::Args&, uint64_t) { renderer_flush("a hold"); });
    before_wait();
}

// Until the last flip has been shown, if it is shown at a vertical blank.
void wait_until_shown() {
    if (g_render.on ? !g_flip_item : !g_flip_shown_at.load(std::memory_order_relaxed)) return;
    before_wait();
    const uint64_t shown_at = last_flip_shown_at();
    timed(g_times.wait_shown_ns, trace::kRsxShown, [&] { wait_for_vertical_blank(shown_at); });
}

// A method that acts, or one not provided (rsx_state.hpp's run_method has the state methods, the vertex programs and
// constants, and SET_BEGIN_END's ranges).
void act(uint32_t method, uint32_t argument, uint32_t at) {
    switch (method) {
    // (Before every label, reference or wait, everything drawn so far is written back to guest memory: renderer.hpp.)
    case 0x0050:  // NV406E_SET_REFERENCE: the game's own mark of how far the RSX has got, readable beside put and get
        report(Report::reference, rsx_setup().control + 8, argument);
        return;
    case 0x0100:  // NO_OPERATION
        return;
    // Labels: words the RSX writes when it reaches the command, by which the game knows how far it has got.
    // (Everything before the command is done by then here: commands are run one after another.)
    case 0x0064:  // NV406E_SEMAPHORE_OFFSET: which label the next two act on
        r.label = argument;
        return;
    case 0x006c:  // NV406E_SEMAPHORE_RELEASE: write it
        report(Report::release, label_address(r.label, at), argument);
        return;
    case 0x0068:  // NV406E_SEMAPHORE_ACQUIRE: wait until the game has made it this value
        if (!label_address(r.label, at)) return;
        flush_before_hold();
        if (g_render.on) g_render.wait_reports();  // (the word may be one of them, and not yet written: rsx_render_thread.hpp)
        timed(g_times.wait_label_ns, trace::kRsxLabel, [&] {
            return rsx_hold_word(label_address(r.label, at), argument, true, std::chrono::steady_clock::now(), std::chrono::steady_clock::time_point::max(), hold_begun);
        });
        trace::note(trace::Kind::Label, label_address(r.label, at), argument, 1);
        late_after_hold();
        return;
    case 0x1d70:  // BACK_END_WRITE_SEMAPHORE_RELEASE: write the label at SET_SEMAPHORE_OFFSET once everything drawn so far is in the surface.
        // The chip writes the argument's red and blue bytes exchanged (the game's library exchanges them first, so the label reads as meant).
        report(Report::back_end, label_address(state(0x1d6c), at), (argument & 0xff00ff00u) | ((argument & 0xff) << 16) | ((argument >> 16) & 0xff));
        return;
    case 0x1d74:  // TEXTURE_READ_SEMAPHORE_RELEASE: the same label, as given, once every texture read so far is done
        report(Report::texture_read, label_address(state(0x1d6c), at), argument);
        return;
    case kMethodWaitFlip:  // (the runtime's own) wait until the last flip has been shown
        wait_until_shown();
        return;
    case 0x1d94:  // CLEAR_SURFACE
        timed(g_times.clear_ns, trace::kRsxClear, [&] { clear(argument, at); });
        return;
    case kMethodFlip:  // (the runtime's own) show a display buffer
        // In flip modes 2 and 3 a flip is shown at the next vertical blank. One may be waiting to be shown: the RSX goes
        // on past a flip, and waits at the next one until the last has been shown, so it is never more than a frame
        // ahead of the display. (Flips shown at once let the RSX's thread run ahead of the game: it reached the jump the
        // game ends each frame's commands with before the game had written where it leads, and ran on through zeroes.)
        {
            const bool at_blank = flip_mode() != 1;
            if (at_blank) wait_until_shown();
            flip(argument, at_blank, at);
        }
        return;
    case 0x1710:  // INVALIDATE_VERTEX_CACHE_FILE
    case 0x1714:  // INVALIDATE_VERTEX_FILE: the RSX's caches of vertices; this one reads guest memory at each draw
        return;
    case 0xc40c:  // NV3089 IMAGE_IN: the copy its state describes
        copy_image(argument);
        return;
    case 0x1fd8:  // the texture cache's control (PSL1GHT's TEX_CACHE_CTL): 1 invalidates the fragment programs' textures, 2 the
                  // vertex programs'. Here textures are checked against guest memory once a batch (renderer.cpp: why that is enough).
        if (argument != 1 && argument != 2) note_left_out("the RSX's texture cache is given %08x", argument);
        return;
    default:
        if (g_survey) {
            auto& seen = g_surveyed[method];
            if (seen.count++ == 0) seen.first = argument;
            if (method == kMethodFlip || std::chrono::steady_clock::now() > g_survey_ends) end_survey();
            return;
        }
        // (The chip skips a method it doesn't have. Commands read from the wrong place, which such a method may be the first
        // sign of, soon come to a word that is no command: serve.)
        static std::set<uint32_t> said;  // (only this thread reads commands)
        if (said.size() < 100 && said.insert(method).second) {
            const uint32_t target = g_transfer_count ? g_transfers[(g_transfer_count - 1) % g_transfers.size()].second : 0;
            qilin::rt::log("left out: the RSX's method %04x (argument %08x, at offset %08x), which this runtime doesn't provide yet; its last jumps, newest first: %s; "
                           "now at the newest jump's target: %s; before the header: %s",
                           method, argument, at, recent_transfers().c_str(), words_at(target, 8).c_str(), words_at(at >= 32 ? at - 32 : 0, 8).c_str());
        }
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

// The commands' thread in RR7_TRACE's record, when the render thread is the RSX's there.
constexpr uint32_t kCommandsThread = 0xFFFF0002u;

// (A macro, as a format's beginning. Going on is no use: what else the commands said is lost, and with it the labels the game
// waits for.)
#define RR7_LOST "The game's list of what to draw was damaged, and it can't go on. Your saves are safe: start the game again, and send its log. (The RSX: "

void serve() {
    profile_host_thread("RSX");
    raise_frame_thread("RSX");
    const RsxSetup setup = rsx_setup();
    const uint32_t control = setup.control;
    // (Kept here: guest memory's place is asked for by a call, and a race's frame has thousands of commands.)
    uint8_t* const memory = guest_memory();
    uint8_t* const get_word = memory + control + 4;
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
    static_cast<void>(draw_log());  // (a wrong RR7_DRAWLOG said at the start)
    const bool split = two_threads_wanted();
    qilin::rt::log("the RSX runs in %s (%u processors)", split ? "two threads" : "one thread", std::thread::hardware_concurrency());
    trace::t_thread = split ? kCommandsThread : trace::kRsxThread;
    if (!split) renderer_on_rsx_thread();
    if (const char* every = std::getenv("RR7_FRAME_TIMES")) {
        if (*every) {
            const auto end = every + std::strlen(every);
            const auto parsed = std::from_chars(every, end, g_times.every);
            if (parsed.ec != std::errc{} || parsed.ptr != end) fatal("RR7_FRAME_TIMES is a flip interval, not \"%s\"", every);
        }
        if (!g_times.every) g_times.every = 300;
        g_times.begin(g_flips);
    }
    if (split) {
        g_render.timing = g_times.every != 0;
        g_render.on = true;
        rsx_waits_mark(false);  // (the render thread marks the blank, in turn: before_wait)
        qilin::rt::needed_thread("drawing", [] {
            return std::thread([] {
                profile_host_thread("RSX render");
                raise_frame_thread("RSX render");
                renderer_on_rsx_thread();
                trace::t_thread = trace::kRsxThread;  // (the frames' parts and flips are its)
                g_render.run(guest_memory());
            });
        }).detach();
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
                if (g_render.on) g_render.push_call([](RsxRenderThread&, const RsxRenderThread::Args&, uint64_t) { renderer_flush("the RSX idle"); });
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
                if (idle == 0) renderer_vertices_read(), show_get();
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
            fatal(RR7_LOST "get is at offset %08x, where nothing is mapped (put %08x)", r.get, put);
        const uint32_t header = load_be32(memory + address);
        if (!may_hold(header, r.get)) {
            rsx_reads_on();  // (past a hold or report: the game may write over what came before, gcm.hpp)
            if (g_render.on) g_render.read_on();  // (a hold says so itself, once it is begun: hold_begun)
        }
        // A zero word where a jump lands: no command the game makes. The jump was none either: the RSX ran past the end of a
        // frame and read words of another being written there (0x1b02, a polygon mode, is a call to 0x1b00). Seen when nothing
        // held it at the end (Hold, and rsx_render_thread.hpp). Its zeroes would run on as no-ops through whatever follows: it
        // is waited for, a while, in case it is a jump's target not yet written; what it becomes, and after how long, are
        // logged (the first 20), and if it stays zero it is run as it is.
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
        // What the RSX can't go on from: a word that is no command, a call or return out of place, arguments past the mapping. The
        // game may be writing there this moment, as with a zero word: it is given the same while to become something else.
        const auto becomes_another = [&] {
            before_wait();
            const auto from = std::chrono::steady_clock::now();
            const uint32_t now = rsx_wait_word(address, header, false, from, from + std::chrono::milliseconds(250));
            qilin::rt::log("(rsx) %08x at offset %08x (put %08x), which the RSX can't go on from: %08x after %lld us", header, r.get, put, now,
                           static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count()));
            return now != header;
        };
        bool transferred = true;  // a jump, call or return: cleared for a command
        uint32_t next;
        if ((header & 0xe0000003u) == 0x20000000u) {  // a jump, as first made
            next = header & 0x1ffffffcu;
            if (next != r.get) note_transfer(r.get, next);
            if (next == r.get) {  // to itself: the game's way of holding the RSX here until it writes over it
                flush_before_hold();
                if (g_survey && std::chrono::steady_clock::now() > g_survey_ends) end_survey();
                timed(g_times.wait_jump_ns, trace::kRsxJump, [&] {
                    return rsx_hold_word(address, header, false, std::chrono::steady_clock::now(), g_survey ? g_survey_ends : std::chrono::steady_clock::time_point::max(), hold_begun);
                });
                late_after_hold();
                continue;
            }
        } else if ((header & 3) == 1) {  // a jump, as made later
            next = header & 0xfffffffcu;
            note_transfer(r.get, next);
        } else if ((header & 3) == 2) {  // a call
            if (r.in_call && becomes_another()) continue;
            if (r.in_call) fatal(RR7_LOST "a call inside a call, at offset %08x", r.get);
            r.in_call = true;
            r.return_to = r.get + 4;
            next = header & 0xfffffffcu;
            note_transfer(r.get, next);
        } else if (header == 0x00020000u) {  // a return
            if (!r.in_call && becomes_another()) continue;
            if (!r.in_call) fatal(RR7_LOST "a return with no call, at offset %08x", r.get);
            r.in_call = false;
            next = r.return_to;
            note_transfer(r.get, next);
        } else {
            if (header & 0xa0030003u) {
                if (becomes_another()) continue;
                const uint32_t target = g_transfer_count ? g_transfers[(g_transfer_count - 1) % g_transfers.size()].second : 0;
                fatal(RR7_LOST "a command that can't be read: %08x at offset %08x (put %08x); its last jumps, newest first: %s; now at the newest jump's target: %s; "
                      "before the header: %s",
                      header, r.get, put, recent_transfers().c_str(), words_at(target, 8).c_str(), words_at(r.get >= 32 ? r.get - 32 : 0, 8).c_str());
            }
            transferred = false;
            const uint32_t count = (header >> 18) & 0x7ff, method = header & 0xfffc;
            const bool same = (header & 0x40000000u) != 0;  // every argument to the one method
            // (Its arguments inside the mapping, as its header is: a command at the mapping's end was read on past it.)
            const bool past = count >= (io_bytes - r.get) / 4;
            if (past && becomes_another()) continue;
            if (past)
                fatal(RR7_LOST "a command of %u arguments at offset %08x that runs past the mapped memory (put %08x)", count, r.get, put);
            run_command(r.s, method, count, same, memory + address + 4, r.get, acts);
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
        g_get_held_back = renderer_reads_unwatched();
        if (g_get_held_back) continue;
        const uint32_t get_big = std::byteswap(next);
        std::atomic_thread_fence(std::memory_order_release);  // (tell_game)
        std::memcpy(get_word, &get_big, 4);
        if (transferred) rsx_get_moved();  // (the command buffer's callback may wait for get to leave a piece)
    }
}

}  // namespace

void start_rsx() { qilin::rt::needed_thread("the graphics chip", [] { return std::thread(serve); }).detach(); }

}  // namespace rr7
