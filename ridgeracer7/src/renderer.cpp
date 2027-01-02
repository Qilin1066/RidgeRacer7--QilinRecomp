#include "renderer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>  // (_mm_prefetch, or ARM64's __prefetch)
#endif

#include "blit_down.hpp"
#include "computer.hpp"
#include "fault_retry.hpp"
#include "texture_forms.hpp"
#include "camera_motion.hpp"
#include "hud_groups.hpp"
#include "picture_memory.hpp"
#include "image_pool.hpp"
#include "interpolation_cadence.hpp"
#include "gcm.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "left_out.hpp"
#include "render_formats.hpp"
#include "render_state.hpp"
#include "renderer_pipelines.hpp"
#include "rsx_state.hpp"
#include "spare_memory.hpp"
#include "texture_packs.hpp"
#include "turns.hpp"
#include "fsr3/fsr3_fg.hpp"
#include "fsr3/fsr3_inputs.hpp"
#include "fsr3/fsr3_upscale.hpp"
#include "machine.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"
#include "qilin/rt/shaders.hpp"

namespace rr7 {

static_assert(sizeof(void*) == 8, "renderer.hpp declares Vulkan's handles as a 64-bit host's");

namespace {

using qilin::rt::fatal;
namespace host = qilin::host;

constexpr unsigned kVertexConstants = 468;

// Six surfaces that are a cube map's faces, in one image's six layers (group_cube): sampled as a cube through its view, with
// nothing copied, and drawn to a layer each.
struct SurfaceCube {
    host::Image image;     // (its view: the cube)
    uint32_t members = 0;  // the surfaces still in it: with none left it is let go
};

// A colour surface kept on the GPU: its image, and a buffer it comes from and goes back to guest memory through.
struct SurfaceEntry {
    Surface desc;           // as the game has it: its size the game's (the image is Renderer::scale times it)
    host::Image image;
    // Where that image is a cube's (`image`'s view then this layer's alone), and the layer; every other image has only layer 0.
    SurfaceCube* cube = nullptr;
    uint32_t layer = 0;
    // At a render resolution above the game's (Renderer::scale): an image of the game's size, through which guest memory
    // is loaded (blitted up into `image`) and written back (blitted down from it).
    host::Image native;
    // Its image's pixels across to the game's (Renderer::scale; more when made wide: renderer_set_widescreen).
    float xk = 1.0f;
    bool wide = false;
    // A picture the game keeps of one half of the screen (renderer_copy_screen), as wide as the screen's; and the flip it was last
    // copied at, by which it is let go of once no split screen is played.
    bool screen_copy = false;
    uint64_t copied_at = 0;
    // And its bytes on its last page, which stays readable and writable (protected_end), as guest memory had them when the copy came
    // to be newer: written since by anything else, they are that's, and no write-back goes over them.
    uint64_t tail_hash = 0;
    // A larger or wider depth surface where the GPU can't blit its format (AMD's drivers write none): no `native`, its staging
    // buffer the size of its image instead, and the pixels between the two sizes chosen on the CPU, the nearest as a blit does.
    bool by_buffer = false;
    uint32_t staged_width() const { return by_buffer ? image.width : desc.width; }
    uint32_t staged_rows() const { return by_buffer ? image.height / desc.height : 1; }  // of the buffer, to each of the game's
    uint32_t hx(uint32_t x) const { return static_cast<uint32_t>(std::lround(static_cast<double>(x) * xk)); }
    VkImageView attachment_view = VK_NULL_HANDLE;  // a depth surface's view of both its aspects, to attach for depth and stencil
    // A surface of a frame drawn between two of the game's (renderer_set_interpolation): never from or to guest memory, but
    // begun from `real`'s image (the game's own surface, as the game's frame left it) once in each such frame (the count
    // of them, Renderer::replays, it was last begun in: shadow_replay).
    bool shadow = false;
    SurfaceEntry* real = nullptr;
    uint64_t shadow_replay = 0;
    // Colour: RGBA rows; depth: the depth aspect's words, then the stencil aspect's bytes. Made at its first use
    // (ensure_staging): a surface only ever cleared and drawn on the GPU (an interpolated frame's, or one whose first
    // command replaces every pixel and that the game never reads) has none.
    host::Buffer staging;
    VkDeviceSize staging_bytes = 0;
    // The image is new (made since the surface was last brought from guest memory or replaced): RR7_FRAME_TIMES counts
    // the new images read in from guest memory apart from the rest.
    bool fresh = false;
    bool depth = false;
    bool coherent = true;  // whether its memory needs invalidating before the CPU reads what the GPU wrote
    // After a write-back the image holds what guest memory does, until something else writes there: the hash of the
    // guest bytes as written back tells (surface_hash).
    bool resident = false;
    uint64_t written_hash = 0;
    // Or, where it was read in as one colour (one_colour_surface), that word: nothing hashed, as few such are looked at again
    // before a write-back.
    bool one_colour = false;
    uint32_t colour_word = 0;
    bool touched = false;  // drawn in the batch being recorded
    bool written = false;  // and written by a draw in it (a depth surface only tested isn't): only then copied back
    // Its image holds what guest memory should (as the last flush left it: a batch being recorded hasn't run), and its
    // guest pages [page_from, page_to) are unreadable until it is copied out and written back there (renderer_fault).
    // Changed only with g_pending_mutex held, and false again only once guest memory holds the picture: the RSX's thread
    // reads it without the lock (held_surface), which another thread's write-back holds for milliseconds.
    std::atomic<bool> pending{false};
    uint64_t page_from = 0, page_to = 0;
    uint64_t staging_batch = UINT64_MAX;  // the batch (a count of flushes) whose upload last read its staging buffer
    // The layout its image is in: after all that is recorded (`layout`, the RSX's thread's alone), and after all that is
    // submitted (`submitted`, with g_pending_mutex held: work submitted beside a batch being recorded, a write-back or a
    // flip's copy, finds the image so and leaves it so). A surface stays as its last use left it until another needs it
    // otherwise. (A new image's is undefined: nothing uses one before all of it is replaced, and this is then only what
    // the first barrier waits for.)
    VkImageLayout layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, submitted = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    bool relaid = false;  // in Renderer::relaid: `submitted` is to follow `layout` at the flush
    // Counts the changes to what its image holds (a draw or clear recorded to it, an upload, the image made again): a
    // texture copied from it is copied again only once this has moved on (renderer_draw).
    uint64_t version = 0;
    // The pixels drawn or cleared since it was last written back: [x0, x1) by [y0, y1) (empty: x0 >= x1). Only these
    // go back to guest memory, as only these would the RSX have written: the rest of the image is a copy of guest
    // memory from when a batch began, which the game may have written since (its command buffers have lain under the
    // far side of a surface declared larger than what is drawn on it).
    // (Changed with g_pending_mutex held. The batch being recorded gathers its own, `drawn`, on the RSX's thread alone,
    // added at its flush.)
    uint32_t dirty_x0 = UINT32_MAX, dirty_y0 = UINT32_MAX, dirty_x1 = 0, dirty_y1 = 0;
    uint32_t drawn_x0 = UINT32_MAX, drawn_y0 = UINT32_MAX, drawn_x1 = 0, drawn_y1 = 0;
    bool dirty() const { return dirty_x0 < dirty_x1 && dirty_y0 < dirty_y1; }
    void add_drawn(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
        x1 = std::min(x1, desc.width), y1 = std::min(y1, desc.height);
        if (x0 >= x1 || y0 >= y1) return;
        drawn_x0 = std::min(drawn_x0, x0), drawn_y0 = std::min(drawn_y0, y0);
        drawn_x1 = std::max(drawn_x1, x1), drawn_y1 = std::max(drawn_y1, y1);
    }
    // The batch's rectangle into the dirty one, at its flush.
    void take_drawn() {
        if (drawn_x0 < drawn_x1 && drawn_y0 < drawn_y1) {
            dirty_x0 = std::min(dirty_x0, drawn_x0), dirty_y0 = std::min(dirty_y0, drawn_y0);
            dirty_x1 = std::max(dirty_x1, drawn_x1), dirty_y1 = std::max(dirty_y1, drawn_y1);
        }
        drawn_x0 = drawn_y0 = UINT32_MAX, drawn_x1 = drawn_y1 = 0;
    }
    void clean() { dirty_x0 = dirty_y0 = UINT32_MAX, dirty_x1 = dirty_y1 = 0; }
};

// The textures kept past which those long unused are let go, at most kEvictedPerFlush at a flush.
// (Chosen kEvictedPerLook at a time, kLookFlushes flushes apart, as choosing goes through every texture and set kept.)
inline constexpr size_t kMostTextures = 1024, kEvictedPerFlush = 4, kEvictedPerLook = 32;
inline constexpr size_t kFewestTextures = 128;  // (kept at the least, however often the system runs out of memory)
inline constexpr uint64_t kLookFlushes = 8;
static_assert(kEvictedPerLook <= kEvictedPerFlush * kLookFlushes);  // (one look's are destroyed by the next)
// The runs of vertices known (kept or not) past which those long unused are forgotten, at most kForgottenPerFlush at a flush.
inline constexpr size_t kMostKnownRuns = 16384, kForgottenPerFlush = 256;
// Of the maps of runs, the buckets looked at in a flush: always, for those whose bytes were written over and that no draw has
// had for long (the course before's), and past that many runs or without room for another, for all long unused.
inline constexpr size_t kBucketsPerFlush = 32, kBucketsWhenFull = 512;
// Batches after which a texture, a set or a run no draw has had is long unused (and in no batch in flight).
inline constexpr uint64_t kLongUnused = 300;
// Flips a screen is taken to be split for since one of its halves was last copied (one is every frame), and those after which the
// copies' images are let go (renderer_copy_screen).
inline constexpr uint32_t kSplitFlips = 8;
inline constexpr uint64_t kScreenCopyUnused = 600;
// Flushes until a cache is gone through again for what is long unused, where the last look found all there was.
inline constexpr uint64_t kScanFlushes = 32;
// Times a cube map's six surfaces are made the layers of one image, at most (group_cube).
inline constexpr uint32_t kMostCubesMade = 4;
// What a texture or a run of vertices kept between draws has of the watch on its guest pages (write_watch, below): while
// `watched`, its pages are read-only and nothing has written them since its bytes hashed as it holds them, so it isn't
// hashed again. Cleared by renderer_fault, on whichever thread writes there.
struct Watch {
    std::atomic<bool> watched{false};
    bool registered = false;                // its pages are in g_watched_pages (the RSX's thread, with g_watch_mutex)
    uint64_t watch_from = 0, watch_to = 0;  // those pages, by number (address / page size)
    uint64_t watch_batch = 0;               // the batch it was last watched from (changed with g_watch_mutex)
    uint32_t unchanged = 0;                 // uses in a row its bytes hashed as before
    std::atomic<uint32_t> short_watches{0};  // those in turn that came within kWrittenSoon batches of its being watched
    std::atomic<uint64_t> last_fault{0};     // the batch of the last
    uint32_t address = 0;                   // its guest bytes [address, address + bytes) (0: not looked at yet)
    uint64_t bytes = 0;
    uint64_t checked = UINT64_MAX;          // the batch its bytes were last found as it holds them in (read, hashed or watched)
    uint64_t looked = 0;                    // Renderer::reads then: in that batch too, they are only sure while watched or while that is the same
};

// A texture kept on the GPU between draws, by its fields; its texels are decoded again only when the guest bytes it
// covers hash differently.
struct CachedTexture : Watch {
    host::Image image;
    TexturePool::Slot slot;  // where its image's memory is (image.memory is null when in a block)
    uint64_t hash = 0;
    uint64_t used = UINT64_MAX;  // the batch it was last used in (none yet)
    // The surfaces its image was last copied from on the GPU (a face each), and their versions then; none if its texels
    // were last decoded from guest memory.
    std::array<const SurfaceEntry*, 6> copied{};
    std::array<uint64_t, 6> copied_version{};
    uint64_t copied_batch = UINT64_MAX;  // the batch it was last copied in (counted with RR7_FRAME_TIMES only)
    uint64_t sampled_batch = UINT64_MAX;  // the last batch that sampled its own image (not its surface's)
    uint64_t written_batch = UINT64_MAX;  // the last batch whose own commands wrote its image (not those ahead of them)
    // Texture packs: the last generation checked, whether a replacement is pending and whether the image holds one.
    uint64_t pack_generation = 0;
    bool pack_waiting = false, pack_replaced = false;
    // Dumping: how many of its dumps in a row came soon after the one before (a texture the game rewrites as it plays, a
    // film's frames or a reflection, was a new PNG at every change: thousands), and when the last was.
    uint32_t quick_dumps = 0;
    std::chrono::steady_clock::time_point last_dump{};
    // Linear A8R8G8B8 the game rewrites (the loading minigame's two 256x512 pictures, about every other flip): once its bytes
    // have changed kChangesToShadow times, a copy of them as its image holds them, so that a change uploads only the rows
    // from the first that differs to the last, copied from here (the image is then exactly this copy, whatever the game
    // writes meanwhile).
    std::vector<uint8_t> shadow;
    uint32_t changes = 0;
    uint64_t film_seen = 0;  // the last of the film decoder's pictures (renderer_film_picture_written) it was decoded for
};
inline constexpr uint32_t kChangesToShadow = 2;
// Past this many dumps of one texture each within a second of the last, it is dumped no more (said once).
inline constexpr uint32_t kMostQuickDumps = 8;

// ---- textures' pages kept read-only ----
// Hashing every texture a frame draws with, once a batch, read 30-37 MB a race frame (2.7 ms of the RSX's thread at
// 12 GB/s; at 6 GB/s when the cube map's faces were written back and read again). Most of it never changes. So a texture
// whose bytes hashed the same at kUnchangedToWatch uses in a row has its guest pages made read-only (guest_protect_writes),
// and isn't hashed while they stay so. A write there, by any thread, faults: renderer_fault marks every texture on the page
// changed (hashed again at its next use) and makes the page writable. A texture written kMostWatchFaults times in
// turn within kWrittenSoon batches of being watched (the game rewrites it, or something else shares its pages) is not watched
// for kWrittenLately batches. (A watch that held longer has saved far more than its fault cost, and begins the count again;
// nor is it ever for good: each loading, of a race or a menu, writes over the last one's data, and after four of them all that
// was drawn from there was hashed at every frame for the rest of the session.) Pages of a surface still to be
// written back are never watched (they are unreadable; and the GPU's picture will be written there): a surface becoming
// pending unwatches its pages first, as does host code about to write guest memory (renderer_guest_access).
//
// And what is seen for the first time is watched from there on, not hashed: a scene's first frame hashed all it drew with,
// 16 MB of vertices, and the two after it hashed the same again, converted them again into the places they were kept in and
// made their pages read-only a run at a time, so that three frames were late, not one. Only where the pages haven't been
// written lately while watched (lately_written): what the game writes anew each frame is found by its first fault, and is
// hashed as before from then on.
constexpr uint32_t kUnchangedToWatch = 2, kMostWatchFaults = 4;
// A write so few batches after its page was watched tells of memory the game keeps writing; that is believed for so many.
constexpr uint64_t kWrittenSoon = 64, kWrittenLately = 4096;
// Whether a texture or run may be watched (again) in batch `now`.
bool worth_watching(const Watch& w, uint64_t now) {
    return w.short_watches.load(std::memory_order_relaxed) < kMostWatchFaults || now - w.last_fault.load(std::memory_order_relaxed) > kWrittenLately;
}
std::mutex g_watch_mutex;  // (taken after g_pending_mutex, never before)
// The read-only pages, by number, and what watches each: a list a page, its nodes in one array. (A map of vectors before: two
// allocations a page, four thousand pages in a scene's first frames.) With g_watch_mutex, but for lately_written.
class WatchedPages {
public:
    bool any() const { return pages_ != 0; }
    bool watched(uint64_t page) const { return heads_ && heads_[page] != 0; }
    template <typename F>
    void each(uint64_t page, F&& f) const {
        for (uint32_t n = heads_ ? heads_[page] : 0; n; n = nodes_[n].next) f(*nodes_[n].watch);
    }
    // Whether nothing watched the page before.
    bool add(uint64_t page, Watch& w) {
        if (!heads_) make();
        uint32_t n = free_;
        if (n) free_ = nodes_[n].next;
        else n = static_cast<uint32_t>(nodes_.size()), nodes_.emplace_back();
        nodes_[n] = {&w, heads_[page]};
        const bool first = heads_[page] == 0;
        heads_[page] = n, pages_ += first;
        return first;
    }
    // Whether nothing watches the page now, and `w` did.
    bool remove(uint64_t page, const Watch& w) {
        if (!heads_) return false;
        bool found = false;
        for (uint32_t* at = &heads_[page]; *at;) {
            Node& node = nodes_[*at];
            if (node.watch != &w) {
                at = &node.next;
                continue;
            }
            const uint32_t n = *at;
            *at = node.next, node.next = free_, free_ = n, found = true;
        }
        if (!found || heads_[page]) return false;
        --pages_;
        return true;
    }
    void clear(uint64_t page) {
        if (!watched(page)) return;
        uint32_t last = heads_[page];
        while (nodes_[last].next) last = nodes_[last].next;
        nodes_[last].next = free_, free_ = heads_[page], heads_[page] = 0;
        --pages_;
    }
    // The page written soon after it was watched, in batch `now`; and whether one of [from, to) was in the last kWrittenLately.
    void note_written(uint64_t page, uint64_t now) {
        if (heads_) written_[page].store(static_cast<uint32_t>(now) | 1, std::memory_order_relaxed), any_written_.store(true, std::memory_order_release);
    }
    // (The RSX's thread, which makes the arrays: without the lock.)
    bool lately_written(uint64_t from, uint64_t to, uint64_t now) const {
        if (!any_written_.load(std::memory_order_acquire)) return false;
        for (uint64_t page = from; page < to; ++page)
            if (const uint32_t at = written_[page].load(std::memory_order_relaxed); at && static_cast<uint32_t>(now) + 1 - at <= kWrittenLately) return true;
        return false;
    }

private:
    struct Node {
        Watch* watch = nullptr;
        uint32_t next = 0;
    };
    // (Four bytes for each page of the 4 GiB, twice, which the system gives as they are first touched.)
    void make() {
        const size_t pages = static_cast<size_t>((uint64_t{1} << 32) / guest_page_size());
        heads_ = static_cast<uint32_t*>(std::calloc(pages, sizeof *heads_));
        written_ = static_cast<std::atomic<uint32_t>*>(std::calloc(pages, sizeof *written_));
        if (!heads_ || !written_) fatal("no memory for the list of watched pages");
    }
    static_assert(sizeof(std::atomic<uint32_t>) == 4 && std::atomic<uint32_t>::is_always_lock_free);
    uint32_t* heads_ = nullptr;  // by page: its first node's number, 0 none
    std::atomic<uint32_t>* written_ = nullptr;
    std::atomic<bool> any_written_{false};
    std::vector<Node> nodes_ = std::vector<Node>(1);  // (number 0 is none)
    uint32_t free_ = 0;
    size_t pages_ = 0;
};
WatchedPages& g_watched_pages = *new WatchedPages;  // (never destroyed: a fault can come as the process ends)
std::atomic<uint64_t> g_batch{0};  // Renderer::flushes, for a fault on another thread
std::atomic<uint64_t> g_watch_faults{0};
// How often anything watched has ceased to be: counted after its `watched` is cleared and before its pages can be written. What
// was found watched at one count is so still while the count is the same, with no look at it (RunSeen).
alignas(64) std::atomic<uint64_t> g_unwatched{0};
bool write_watch() {
    static const bool on = faults_handled() && !std::getenv("RR7_HASH_TEXTURES");
    return on;
}

// Calls protect(from, to) with each run of pages one after another among those it is told of, in order.
template <typename F>
class PageRuns {
public:
    explicit PageRuns(F protect) : protect_(std::move(protect)) {}
    void add(uint64_t page) {
        if (page != to_) give(), from_ = page;
        to_ = page + 1;
    }
    void give() {
        if (from_ != to_) protect_(from_ * guest_page_size(), to_ * guest_page_size());
        from_ = to_ = 0;
    }

private:
    F protect_;
    uint64_t from_ = 0, to_ = 0;
};

// Pages [from, to) (numbers) made writable again, and nothing watching them: g_watch_mutex held.
void release_pages(uint64_t from, uint64_t to) {
    bool any = false;
    for (uint64_t page = from; page < to; ++page) g_watched_pages.each(page, [&](Watch& t) { t.watched.store(false, std::memory_order_release), any = true; });
    if (!any) return;
    g_unwatched.fetch_add(1, std::memory_order_acq_rel);
    PageRuns writable([](uint64_t a, uint64_t b) { guest_protect(a, b, true); });
    for (uint64_t page = from; page < to; ++page)
        if (g_watched_pages.watched(page)) g_watched_pages.clear(page), writable.add(page);
    writable.give();
}

// Everything watching a page of guest bytes [from, to) is changed, and those pages writable. Any thread.
void unwatch_bytes(uint64_t from, uint64_t to) {
    const uint64_t page = guest_page_size();
    const std::lock_guard lock(g_watch_mutex);
    if (g_watched_pages.any()) release_pages(from / page, std::min((to + page - 1) / page, (uint64_t{1} << 32) / page));
}

// A texture or run no longer watched: off its pages (each writable again once nothing watches it). The RSX's thread.
// (`seen`: a RunSeen may name it. One long unused is in none, and what they name is still watched.)
void unwatch(Watch& t, bool seen = true) {
    if (!t.registered) return;
    const std::lock_guard lock(g_watch_mutex);
    if (t.watched.exchange(false, std::memory_order_acq_rel) && seen) g_unwatched.fetch_add(1, std::memory_order_acq_rel);
    t.registered = false;
    // (Runs of consecutive pages made writable at once: a call into the system a page, a 1 MB texture let go was 256.)
    PageRuns writable([](uint64_t a, uint64_t b) { guest_protect(a, b, true); });
    for (uint64_t page = t.watch_from; page < t.watch_to; ++page)
        if (g_watched_pages.remove(page, t)) writable.add(page);
    writable.give();
}

// The surfaces drawn and not yet written back (SurfaceEntry::pending), and their lock (more below, by the write-backs).
std::vector<SurfaceEntry*> g_pending;
std::mutex g_pending_mutex;

// Watches textures or runs whose guest bytes [address, address + bytes) they hold as they are now, in the order of their
// addresses. The RSX's thread.
void watch_pages(std::span<Watch* const> watches) {
    const uint64_t page = guest_page_size(), now = g_batch.load(std::memory_order_relaxed);
    const std::lock_guard pending_lock(g_pending_mutex);
    const std::lock_guard lock(g_watch_mutex);
    // (Pages nothing watched yet are made read-only a run at a time, across all that is given. Those between two that something
    // watches are read-only already: one call goes on over them.)
    uint64_t run_from = 0, run_to = 0;
    const auto protect = [&] {
        if (run_from != run_to) guest_protect_writes(run_from * page, run_to * page);
    };
    for (Watch* const t : watches) {
        const uint64_t from = t->address / page, to = (t->address + t->bytes + page - 1) / page;
        if (std::ranges::any_of(g_pending, [&](const SurfaceEntry* s) { return s->page_from < to * page && from * page < s->page_to; }))
            continue;  // (a surface still to be written back there)
        for (uint64_t p = from; p < to; ++p) {
            if (!g_watched_pages.add(p, *t)) {
                if (p == run_to && run_from != run_to) ++run_to;
                continue;
            }
            if (p != run_to) protect(), run_from = p;
            run_to = p + 1;
        }
        t->registered = true, t->watch_from = from, t->watch_to = to, t->watch_batch = now;
    }
    protect();
    for (Watch* const t : watches)
        if (t->registered) t->watched.store(true, std::memory_order_release);
}
void watch_pages(Watch& t, uint32_t address, uint64_t bytes) {
    t.address = address, t.bytes = bytes;
    Watch* const one = &t;
    watch_pages(std::span<Watch* const>(&one, 1));
}

// A write fault at this page (number): everything watching it changed, the page writable. Any thread.
bool watch_fault(uint64_t page_number) {
    const std::lock_guard lock(g_watch_mutex);
    if (!g_watched_pages.watched(page_number)) return false;
    // Every page of each texture watching this one made writable with it, not this page alone: the texture has changed
    // either way (hashed again at its next use), and the game writes a texture's memory from one end to the other, so a
    // page at a time faulted once a page (1,355 faults in the 33 ms of the course's load, the copies of its data over
    // the menus' textures). (Their ranges each hold this page: together one run.)
    uint64_t from = page_number, to = page_number + 1;
    const uint64_t now = g_batch.load(std::memory_order_relaxed);
    bool soon = false;
    g_watched_pages.each(page_number, [&](Watch& t) {
        const bool at_once = now - t.watch_batch <= kWrittenSoon;
        if (at_once) t.short_watches.fetch_add(1, std::memory_order_relaxed);
        else t.short_watches.store(0, std::memory_order_relaxed);
        t.last_fault.store(now, std::memory_order_relaxed);
        from = std::min(from, t.watch_from), to = std::max(to, t.watch_to);
        soon = soon || at_once;
    });
    if (soon) g_watched_pages.note_written(page_number, now);
    release_pages(from, to);
    g_watch_faults.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// The film decoder's pictures as written (renderer_film_picture_written): the last few, numbered. A film's planes are
// textures in them: each new picture's were hashed whole (1.4 MB at 720p) only to find they had changed, and again at
// their next uses until they were watched; now they are decoded and watched at once.
struct FilmPicture {
    uint64_t number = 0;
    uint32_t address = 0;
    uint64_t end = 0;
};
std::mutex g_film_mutex;
std::array<FilmPicture, 16> g_film_pictures{};
std::atomic<uint64_t> g_film_number{0};

// The newest picture written since `seen` that holds all of [address, address + bytes), or 0.
uint64_t film_picture_over(uint32_t address, uint64_t bytes, uint64_t seen) {
    if (g_film_number.load(std::memory_order_acquire) <= seen) return 0;
    const std::lock_guard lock(g_film_mutex);
    uint64_t newest = 0;
    for (const FilmPicture& p : g_film_pictures)
        if (p.number > seen && p.address <= address && uint64_t{address} + bytes <= p.end) newest = std::max(newest, p.number);
    return newest;
}

// A hash of guest bytes (not for security: to see that a texture or surface has changed), in eight lanes of eight bytes
// the CPU runs side by side, each a multiply and a shift (eight lanes, against four, took it from 12 to 21 GB/s on bytes in
// the cache; from memory it goes as fast as memory is read either way).
uint64_t hash_bytes(const uint8_t* p, size_t n) {
    constexpr uint64_t kMul = 0xff51afd7ed558ccdull;
    uint64_t h[8] = {0x9e3779b97f4a7c15ull ^ n, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull,
                     0x85ebca77c2b2ae63ull, 0x94d049bb133111ebull, 0xbf58476d1ce4e5b9ull, 0x2545f4914f6cdd1dull};
    size_t i = 0;
    for (; i + 64 <= n; i += 64)
        for (unsigned k = 0; k < 8; ++k) {
            uint64_t w;
            std::memcpy(&w, p + i + 8 * k, 8);
            h[k] = (h[k] ^ w) * kMul;
            h[k] ^= h[k] >> 29;
        }
    uint64_t out = 0;
    for (const uint64_t lane : h) out = (out ^ lane) * kMul, out ^= out >> 29;
    for (; i < n; ++i) out = (out ^ p[i]) * 0x100000001b3ull;
    return out;
}

constexpr uint32_t kMostSets = 1024;                   // descriptor sets in a batch
constexpr uint32_t kLastingSets = 4096;                // texture sets kept between batches (Renderer::lasting_sets)
using Clock = std::chrono::steady_clock;

// A texture set's contents: each texture's unit, view and sampler, in the order of the units.
struct TextureSetKey {
    uint32_t count = 0;
    std::array<uint32_t, 16> units{};
    std::array<VkImageView, 16> views{};
    std::array<VkSampler, 16> samplers{};
    bool operator==(const TextureSetKey& o) const {
        if (count != o.count) return false;
        for (uint32_t i = 0; i < count; ++i)
            if (units[i] != o.units[i] || views[i] != o.views[i] || samplers[i] != o.samplers[i]) return false;
        return true;
    }
};
struct TextureSetHash {
    size_t operator()(const TextureSetKey& k) const noexcept {
        uint64_t h = 0x9e3779b97f4a7c15ull ^ k.count;
        for (uint32_t i = 0; i < k.count; ++i) {
            h = (h ^ k.units[i]) * 0xff51afd7ed558ccdull;
            h = (h ^ reinterpret_cast<uintptr_t>(k.views[i])) * 0xff51afd7ed558ccdull;
            h = (h ^ reinterpret_cast<uintptr_t>(k.samplers[i])) * 0xff51afd7ed558ccdull;
        }
        return static_cast<size_t>(h ^ (h >> 32));
    }
};
constexpr uint32_t kBatchesInFlight = 3;               // submitted and not waited for, at most (renderer_flush)
// A batch's arena: vertices, indices and constants the GPU reads where the CPU writes them, and texels it copies from. In
// memory both the GPU's own and the CPU's to write, where there is enough of it (shared memory, as a Raspberry Pi's or an
// integrated GPU's, or a discrete GPU's whole memory open to the CPU); else in the CPU's, which the GPU reads across the bus.
// Never read by the CPU (it may be write-combined). Either way written in place: nothing is staged and copied.
bool g_arenas_shared = false;  // (the arenas are in memory the GPU and the CPU share: arena_buffer)
// (`or_not`: none, its `buffer` null, where there is no memory for it: for what can be done without.)
host::Buffer arena_buffer(const host::Gpu& gpu, VkDeviceSize size, bool or_not = false) {
    constexpr VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT;  // (Renderer::Replay)
    constexpr VkMemoryPropertyFlags shared = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    // (A discrete GPU's window of 256 MB open to the CPU without resizable BAR is too small to give three arenas.)
    const bool integrated = gpu.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || gpu.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    uint32_t chosen = UINT32_MAX;
    for (uint32_t i = 0; i < gpu.memory.memoryTypeCount && chosen == UINT32_MAX; ++i)
        if ((gpu.memory.memoryTypes[i].propertyFlags & shared) == shared &&
            (integrated || gpu.memory.memoryHeaps[gpu.memory.memoryTypes[i].heapIndex].size >= (VkDeviceSize{1} << 30)))
            chosen = i;
    // (Said once, the first time.)
    static bool told = false;
    const auto tell = [](bool shared_memory) {
        g_arenas_shared = shared_memory;
        if (!told) qilin::rt::log("the renderer's arenas are in %s, written in place", shared_memory ? "memory the GPU and the CPU share" : "the CPU's memory (the GPU reads them across the bus)");
        told = true;
    };
    const auto in_cpu_memory = [&](VkBuffer made) {
        if (made) vkDestroyBuffer(gpu.device, made, nullptr);
        if (or_not) {
            const host::Buffer b = spare_buffer(gpu, size, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (b.buffer) tell(false);
            return b;
        }
        tell(false);
        return host::Buffer::host_visible(gpu, size, usage);
    };
    if (chosen == UINT32_MAX) return in_cpu_memory(VK_NULL_HANDLE);
    host::Buffer b;
    b.size = size;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size, bci.usage = usage;
    host::check(vkCreateBuffer(gpu.device, &bci, nullptr, &b.buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(gpu.device, b.buffer, &req);
    if (!(req.memoryTypeBits & (1u << chosen))) return in_cpu_memory(b.buffer);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size, mai.memoryTypeIndex = chosen;
    if (vkAllocateMemory(gpu.device, &mai, nullptr, &b.memory) != VK_SUCCESS) return in_cpu_memory(b.buffer);  // (that heap full)
    host::check(vkBindBufferMemory(gpu.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
    host::check(vkMapMemory(gpu.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
    tell(true);
    return b;
}
constexpr VkDeviceSize kArenaBytes = 64u << 20;        // vertices, indices, constants and texels of a batch
constexpr VkDeviceSize kArenaTouched = 24u << 20;      // of it, what is touched as it is made (give_arena): a scene's first frame's 16 MB and more
constexpr uint32_t kSmallBatchesToShrink = 3000;       // (a minute or so of a race's batches)

// ---- vertices kept between draws ----
// A race frame's draws read about 38 MB of vertices, and nearly all of it (99%, surveyed on Lakeshore Drive) is a run of
// bytes drawn before and unchanged since: converted again every frame, it kept three worker threads at a sixth of a core
// each. So a run (an attribute's vertices from an address, in a format, so many of them) is converted into a place of its own,
// kept, and drawn from there while its bytes stay as they are: its guest pages watched as a texture's are (read-only, a
// write by any thread found by renderer_fault), else hashed again once a batch and whenever the game may have written there since. It is kept and watched the first time it is
// drawn, without being hashed (a scene's first three frames each hashed all its vertices, and two of them converted them),
// unless its pages were written soon after they were last watched: then once it hashes as it did when last drawn. A run whose bytes have changed is converted into the arena as before, and its place let go once no batch
// in flight can read it. RR7_KEEP_VERTICES=0 keeps none (a development aid).
struct KeptRun : Watch {
    uint64_t hash = 0;
    uint64_t used = UINT64_MAX;     // the batch it was last drawn in (none yet)
    bool hashed = false;  // `hash` is its bytes': not where it was kept as it was first seen (keep_run)
    int32_t block = -1;  // its vertices' place, once kept (VertexKeep; -1: not kept)
    VkDeviceSize at = 0, size = 0;
};
}  // namespace
// An index list kept the same way: the list the GPU is given for an index array (of 16 or 32 bits, a strip's or fan's made
// into the triangles Vulkan draws), in a place of the runs'. A race frame's half a million indices were read from guest
// memory, put in the host's order, rebased and written into the arena again every frame. The draw's gathering asks for it
// (renderer_kept_indices), so that a list kept is not read at all.
struct KeptIndices : KeptRun {
    // Whether the list was found changed while gathering the draw now being drawn (it isn't hashed twice); how often it has
    // been found so in a row, and the batch before which such a list isn't looked at again.
    bool changed = false;
    uint32_t changes = 0;
    uint64_t retry = 0;
    uint32_t lowest = 0, vertices = 0;
    bool restarts = false;
    Assembly assembly;
    uint32_t count = 0;  // the indices given to the GPU
};
// What a draw is given of one (Draw::kept_indices): the list's place and what it draws.
struct KeptList {
    uint32_t lowest = 0, vertices = 0;
    bool restarts = false;
    Assembly assembly;
    uint32_t count = 0;
    int32_t block = -1;
    VkDeviceSize at = 0;
};
namespace {
// Shorter lists are read as before: looking one up costs about as much.
constexpr uint32_t kFewestKeptIndices = 64;
constexpr uint32_t kMostListChanges = 4;     // changed so many times in a row, an index list is left alone
constexpr uint64_t kListRetryBatches = 256;  // ...for this many batches
// Where a draw finds a kept run's vertices, and the guest bytes they are of.
struct KeptPlace {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize at = 0;
    uint64_t bytes = 0;
};
// A run or list known by its RunSeen has its own `used` written once in this many batches (it is forgotten after 300).
constexpr uint64_t kUsedNotedBatches = 64;
struct IndexArrayHash {
    size_t operator()(const IndexArray& a) const {
        uint64_t h = ((uint64_t{a.address} << 32) | a.count) ^ ((uint64_t{a.restart_index} << 32 | a.primitive << 8 | a.restart << 4 | a.size) * 0x9e3779b97f4a7c15ull);
        h = (h ^ (h >> 33)) * 0xff51afd7ed558ccdull;
        h = (h ^ (h >> 33)) * 0xc4ceb9fe1a85ec53ull;
        return static_cast<size_t>(h ^ (h >> 33));
    }
};
struct RunKey {
    uint32_t address, format, count;
    uint8_t f;
    bool operator==(const RunKey&) const = default;
};
struct RunKeyHash {
    size_t operator()(const RunKey& k) const {
        // (Every bit of the key into the low bits, where the map takes its bucket: a product's low bits are only its
        // factors': the mix before, which left most of the address out of them, put runs up to 43 to a bucket.)
        uint64_t h = ((uint64_t{k.address} << 32) | k.count) ^ (((uint64_t{k.format} << 8) | k.f) * 0x9e3779b97f4a7c15ull);
        h = (h ^ (h >> 33)) * 0xff51afd7ed558ccdull;
        h = (h ^ (h >> 33)) * 0xc4ceb9fe1a85ec53ull;
        return static_cast<size_t>(h ^ (h >> 33));
    }
};
// Their places, in blocks (at most kMostBlocks): where the arenas are in memory the GPU and the CPU share, of that memory,
// a run converted straight into its place; else in the GPU's own memory, a run converted into the arena as before and
// copied from there into its place ahead of the batch's draws, once. (In the CPU's memory, which a discrete GPU without a
// window onto its whole memory reads across the bus, the kept runs doubled the GPU's time a frame: 2.1 ms to 4.6 on
// Lakeshore Drive, read from many places where the arena had each draw's together.)
class VertexKeep {
public:
    // A block made while the arenas were in shared memory is written in place (mapped), the others copied into, each by
    // how it was made: the flag was the arenas' last, which a later arena (grown, or in another heap) changed for blocks
    // made before it (a run then written through a block's null mapping, or copied into one that can't be copied to).
    bool in_place(int32_t block) const { return blocks_[static_cast<size_t>(block)].memory.mapped != nullptr; }
    static constexpr VkDeviceSize kBlockBytes = VkDeviceSize{32} << 20;
    static constexpr size_t kMostBlocks = 8;
    static constexpr VkDeviceSize kAlign = 16;
    // (Whole steps of the alignment: the rest of one was a free piece no run fits in.)
    static constexpr VkDeviceSize whole(VkDeviceSize size) { return (size + kAlign - 1) & ~(kAlign - 1); }
    struct Place {
        int32_t block;
        VkDeviceSize at;
    };
    std::optional<Place> take(const host::Gpu& gpu, VkDeviceSize size) {
        if (size > kBlockBytes / 4) return std::nullopt;  // (a run that large is left to the arena)
        size_t without = blocks_.size();  // (the first with no memory: one let go of, or not to be had before)
        for (size_t i = 0; i < blocks_.size(); ++i) {
            if (!blocks_[i].memory.buffer) without = std::min(without, i);
            else if (const auto at = blocks_[i].space.take(whole(size), kAlign)) return Place{static_cast<int32_t>(i), *at};
        }
        if (without == kMostBlocks) return std::nullopt;
        if (without == blocks_.size()) blocks_.emplace_back();
        if (!make(gpu, blocks_[without])) return std::nullopt;
        const auto at = blocks_[without].space.take(whole(size), kAlign);
        return at ? std::optional<Place>(Place{static_cast<int32_t>(without), *at}) : std::nullopt;
    }
    void give(int32_t block, VkDeviceSize at, VkDeviceSize size) { blocks_[static_cast<size_t>(block)].space.give(at, whole(size)); }
    // The blocks nothing is in, back to the system (a place is given back only once no batch in flight reads it).
    void let_go(const host::Gpu& gpu) {
        for (Block& b : blocks_)
            if (b.memory.buffer && b.space.empty()) b.memory.destroy(gpu), b.memory = {};
    }
    VkBuffer buffer(int32_t block) const { return blocks_[static_cast<size_t>(block)].memory.buffer; }
    uint8_t* at(int32_t block, VkDeviceSize offset) const { return static_cast<uint8_t*>(blocks_[static_cast<size_t>(block)].memory.mapped) + offset; }

private:
    struct Block {
        host::Buffer memory;
        BlockSpace space{kBlockBytes};
    };
    // (What is kept here is only kept so as not to be converted again: where there is no memory for it, the game ended, for want of
    // what it does without when all the blocks are full. And it isn't asked for again at every draw.)
    bool make(const host::Gpu& gpu, Block& b) {
        if (wait_) return --wait_, false;
        b.memory = g_arenas_shared ? arena_buffer(gpu, kBlockBytes, true)
                                   : spare_buffer(gpu, kBlockBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (b.memory.buffer) return true;
        wait_ = kWaitTakes;
        static bool said = false;
        if (!std::exchange(said, true)) qilin::rt::log("the graphics memory is full: some vertices aren't kept there between frames, and are converted for each (slower, drawn the same)");
        return false;
    }
    static constexpr uint32_t kWaitTakes = 20000;  // the runs that find no room before memory for a block is asked for again
    uint32_t wait_ = 0;
    std::vector<Block> blocks_;  // (the runs come and go within them; let go only where memory is short)
};

// The guest pages (4 KiB, by number) that the textures and kept runs found unchanged in a batch cover, a bit each: a
// write the RSX makes itself (renderer_guest_written, an inline transfer or more a draw) that lands on none of them need
// not go through those lists, thousands long in a race. Cleared when the batch it is of changes.
class CheckedPages {
public:
    void mark(uint64_t batch, uint32_t address, uint64_t bytes) {
        if (batch != batch_) {
            if (any_) std::fill(bits_.data() + dirty_first_, bits_.data() + dirty_end_, 0);
            batch_ = batch, any_ = false;
        }
        if (bytes == 0) return;
        const uint64_t first = address >> kShift;
        const uint64_t last = std::min<uint64_t>(uint64_t{address} + bytes - 1, UINT32_MAX) >> kShift;
        const size_t first_word = static_cast<size_t>(first >> 6), last_word = static_cast<size_t>(last >> 6);
        dirty_first_ = any_ ? std::min(dirty_first_, first_word) : first_word;
        dirty_end_ = any_ ? std::max(dirty_end_, last_word + 1) : last_word + 1;
        any_ = true;
        if (first == last) {
            bits_[first_word] |= uint64_t{1} << (first & 63);
            return;
        }
        const uint64_t from_first = UINT64_MAX << (first & 63), through_last = UINT64_MAX >> (63 - (last & 63));
        if (first_word == last_word) {
            bits_[first_word] |= from_first & through_last;
        } else {
            bits_[first_word] |= from_first;
            std::fill(bits_.data() + first_word + 1, bits_.data() + last_word, UINT64_MAX);
            bits_[last_word] |= through_last;
        }
    }
    // Whether [address, address + bytes) may overlap something marked in `batch`.
    bool may_overlap(uint64_t batch, uint32_t address, uint64_t bytes) const {
        if (batch != batch_ || !any_ || bytes == 0) return false;
        const uint64_t first = address >> kShift;
        const uint64_t last = std::min<uint64_t>(uint64_t{address} + bytes - 1, UINT32_MAX) >> kShift;
        const size_t first_word = static_cast<size_t>(first >> 6);
        if (first == last) return (bits_[first_word] & (uint64_t{1} << (first & 63))) != 0;

        const size_t last_word = static_cast<size_t>(last >> 6);
        const uint64_t from_first = UINT64_MAX << (first & 63);
        const uint64_t through_last = UINT64_MAX >> (63 - (last & 63));
        if (first_word == last_word) return (bits_[first_word] & from_first & through_last) != 0;
        if (bits_[first_word] & from_first) return true;
        for (size_t word = first_word + 1; word < last_word; ++word)
            if (bits_[word]) return true;
        return (bits_[last_word] & through_last) != 0;
    }

private:
    static constexpr unsigned kShift = 12;
    std::vector<uint64_t> bits_ = std::vector<uint64_t>((uint64_t{1} << (32 - kShift)) / 64);
    uint64_t batch_ = UINT64_MAX;
    size_t dirty_first_ = 0, dirty_end_ = 0;
    bool any_ = false;
};

// AMD FSR 3 (renderer_set_fsr3, docs/runtime.md "FSR 3"): which surface the race's 3D scene is drawn on, this frame's part
// in it, and what FSR 3 keeps from frame to frame. The RSX's thread's alone.
struct Fsr3State {
    using Key = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>;  // a surface's (Renderer::surfaces)
    int ready = -1;     // the upscaler and its inputs: -1 not tried yet, 0 not on this GPU, 1 made
    int fg_ready = -1;  // frame generation, likewise
    // A scene it failed on (the graphics memory short for a moment, as the picture's size changed): its memory given back at the
    // next flip and, once, tried again some flips later (fsr3_turn); failing again it is off for the run.
    uint32_t failures = 0, retry_in = 0, good_since = 0;
    fsr3::Inputs inputs;
    // The settings, taken at each flip.
    float ratio = 0.0f, sharpness = 0.8f;
    bool fg = false;
    // The scene: the colour surface most of the last frame's 3D draws went to with a depth surface, and that depth surface.
    // This frame's such draws are counted by their pair of surfaces, to choose the next frame's.
    bool known = false;
    Key colour{}, depth{};
    using SceneCounts = std::map<std::pair<Key, Key>, uint32_t>;
    SceneCounts counts;
    SceneCounts::value_type* last_counted_scene = nullptr;
    void count_scene_draw(const Key& colour_key, const Key& depth_key) {
        if (!last_counted_scene || last_counted_scene->first.first != colour_key || last_counted_scene->first.second != depth_key)
            last_counted_scene = &*counts.try_emplace({colour_key, depth_key}, 0).first;
        ++last_counted_scene->second;
    }
    // This frame's scene: drawn for FSR 3 (jittered, and smaller when upscaling) from the flip before (`active`), drawn on
    // (`drawn`), and FSR 3 run on it (`ended`: what is drawn on its surface after is drawn as it is).
    bool active = false, drawn = false, ended = false, ran = false;
    float jitter_x = 0.0f, jitter_y = 0.0f;  // in render pixels
    uint32_t index = 0;                      // into AMD's jitter sequence
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;  // the scene's size in its image, and the image's
    float viewport_scale_x = 1.0f, viewport_scale_y = 1.0f;
    double rect_scale_x = 1.0, rect_scale_y = 1.0;
    bool reset = true;  // the history means nothing (a new scene, a new size)
    Clock::time_point last{};
    // Per-object motion: each 3D draw of the scene keyed (draw_key, and how many of that key came before it in the frame)
    // with the vertex constants it read; one whose constants differ from last frame's at the same key moved, and is drawn
    // again into the motion image with its program's motion form (rsx_spirv.hpp) on both frames' constants.
    struct Kept {
        uint32_t at, first, end;  // in the values: [first, end) of the 468
    };
    std::unordered_map<uint64_t, Kept> before, now;
    std::vector<float> before_values, now_values;
    std::unordered_map<uint64_t, uint32_t> seen;
    struct Moved {
        const qilin::rt::TranslatedShader* vs;
        std::array<uint8_t, 16> formats;  // the attributes' vertex formats (the pipeline's)
        DynamicState dynamic;
        uint32_t first_binding, bindings;
        std::array<VkBuffer, 16> buffers;
        std::array<VkDeviceSize, 16> offsets;
        bool indexed;
        VkBuffer index_buffer;
        VkIndexType index_type;
        uint32_t count, first_index;
        VkViewport viewport;
        VkRect2D scissor;
        std::array<float, 8> push;
        std::array<uint32_t, 2> constants;  // this frame's and the last's, in the arena
    };
    std::vector<Moved> moved;
    // Still things' matrices, this frame's and the last's (their places in now_values and before_values), and how each goes to
    // the picture: the camera's own movement comes of them (camera_motion.hpp), for every pixel no moved draw covers.
    struct Still {
        size_t before, now;
        ClipToPicture to;
    };
    static constexpr size_t kMostStill = 16;
    std::vector<Still> still;
    uint32_t kept = 0, unmatched = 0;            // this frame's draws of the scene, and those the last frame didn't have
    uint64_t all_unmatched = 0, all_kept = 0, cameras = 0, cuts = 0;
    uint64_t moved_batch = UINT64_MAX;  // the batch they were drawn in (a flush in the scene's middle drops them)
    VkDescriptorSetLayout motion_set_layout = VK_NULL_HANDLE;
    VkPipelineLayout motion_layout = VK_NULL_HANDLE;
    VkShaderModule motion_fs = VK_NULL_HANDLE;
    VkDescriptorPool motion_pool = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kBatchesInFlight> motion_sets{};
    std::array<VkBuffer, kBatchesInFlight> motion_set_arena{};  // the arena each was written for
    std::map<std::tuple<const qilin::rt::TranslatedShader*, uint64_t, uint64_t, uint32_t>, VkPipeline> motion_pipelines;
    std::unordered_map<const qilin::rt::TranslatedShader*, VkShaderModule> motion_modules;
    bool motion_off = false;  // its pipeline layout couldn't be made
    // Frame generation: the scene as FSR 3 left it (before the 2D), the whole picture at the flip, the frame made, and the
    // scene's depth, kept from the scene's end to the flip.
    host::Image hudless, with_hud, made, depth_copy;
    bool have_hudless = false;  // this frame's scene ended with its copy kept
    bool fg_no_memory = false;  // the graphics memory for them was refused (until it is turned off for a while: fsr3_release)
    uint32_t fg_render_w = 0, fg_render_h = 0;
    float fg_jitter_x = 0.0f, fg_jitter_y = 0.0f, fg_dt = 16.7f;
    bool fg_reset = true;
    uint64_t fg_frame = 0;
    // Flips in a row with FSR 3 (or its frame generation) turned off, up to kFsr3OffFlips: then its images are given back.
    uint32_t off_flips = 0, fg_off_flips = 0;
    // Counted for the report.
    uint64_t scenes = 0, resets = 0, moved_draws = 0, dropped = 0, frames_made = 0;
};

// The vertex constants a vertex program reads, of the 468: a few runs of them, in order. (The game's compiler puts a
// program's matrices at the start and its literals at the end: given everything between, a draw's constants were 6.8 KB
// on average, 3.8 MB a race flip, for a few hundred bytes read.)
struct ConstantsRead {
    struct Run {
        uint32_t first, end;
    };
    std::array<Run, 16> runs{};
    uint32_t count = 0;
    std::array<uint64_t, 8> mask{};  // a bit a constant
    uint32_t first() const { return count ? runs[0].first : 0; }
    uint32_t end() const { return count ? runs[count - 1].end : 0; }
    uint32_t constants() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < count; ++i) n += runs[i].end - runs[i].first;
        return n;
    }
    bool within(const ConstantsRead& other) const {
        for (size_t i = 0; i < mask.size(); ++i)
            if (mask[i] & ~other.mask[i]) return false;
        return true;
    }
    // The runs of a mask, those a few constants apart as one (a copy each costs more than the constants between), and the
    // last taking what is left once there are as many as fit.
    static ConstantsRead of(const std::array<uint64_t, 8>& wanted) {
        constexpr uint32_t kApart = 4;
        ConstantsRead read;
        for (uint32_t c = 0; c < kVertexConstants; ++c) {
            if (!(wanted[c / 64] >> (c % 64) & 1)) continue;
            if (read.count && (c - read.runs[read.count - 1].end < kApart || read.count == read.runs.size())) read.runs[read.count - 1].end = c + 1;
            else read.runs[read.count++] = {c, c + 1};
        }
        for (uint32_t i = 0; i < read.count; ++i)
            for (uint32_t c = read.runs[i].first; c < read.runs[i].end; ++c) read.mask[c / 64] |= uint64_t{1} << (c % 64);
        return read;
    }
};
// What `microcode` (a vertex program's, big-endian) reads: each instruction's one constant, where one of its three sources is
// a constant (rsx_program.cpp's decode_vp has the fields); all of the translation's range where an instruction indexes
// them by an address register, or where what is found here isn't what the translation found.
ConstantsRead constants_read_by(const std::vector<uint8_t>& microcode, const qilin::rt::TranslatedShader& vs) {
    const uint32_t first = vs.constants_end ? std::min<uint32_t>(vs.constants_first, kVertexConstants) : 0;
    const uint32_t end = vs.constants_end ? std::min<uint32_t>(vs.constants_end, kVertexConstants) : kVertexConstants;
    std::array<uint64_t, 8> all{}, mask{};
    for (uint32_t c = first; c < end; ++c) all[c / 64] |= uint64_t{1} << (c % 64);
    uint32_t low = kVertexConstants, high = 0;
    for (size_t i = 0; i + 16 <= microcode.size(); i += 16) {
        std::array<uint32_t, 4> w;
        std::memcpy(w.data(), microcode.data() + i, 16);
        for (uint32_t& word : w) word = std::byteswap(word);
        constexpr uint32_t kConstant = 3;  // (a source's register type, its low two bits: 1 a temporary, 2 an input)
        const bool reads = ((w[2] >> 23) & 3) == kConstant || ((w[2] >> 6) & 3) == kConstant || ((w[3] >> 21) & 3) == kConstant;
        if (!reads) continue;
        const uint32_t constant = (w[1] >> 12) & 0x3ff;
        if ((w[3] >> 1 & 1) != 0 || constant >= kVertexConstants) return ConstantsRead::of(all);  // (indexed)
        mask[constant / 64] |= uint64_t{1} << (constant % 64);
        low = std::min(low, constant), high = std::max(high, constant);
    }
    if (low == kVertexConstants && !vs.constants_end) return {};  // (it reads none)
    return ConstantsRead::of(low == first && high + 1 == end ? mask : all);
}
constexpr size_t kPlacedPrograms = 1024;
// What a draw or clear writes, a bit each; how many rendering instances that began alike must have left an attachment unwritten
// for the next not to store it, and how many more after one that then had to be begun again.
constexpr uint32_t kWritesColour = 1, kWritesDepth = 2;
constexpr int kPassesUnwritten = 8, kPassesAfterWrong = 120;

struct Renderer {
    host::Gpu* gpu = nullptr;
    std::mutex* queue = nullptr;
    bool copy_sampled_surfaces = false;
    bool copy_reflection_cubes = false;
    // How carefully it draws (host::Gpu::care): 1 after a lost device, 2 after another soon after.
    unsigned care = 0;
    // With care, which rendering instance the GPU is in: before each begins and after it ends the GPU writes its number into
    // `marks`, read once the device is lost (renderer_note_loss), with what the last few hundred drew.
    struct Pass {
        uint64_t batch = 0;
        uint32_t colour = 0, depth = 0, width = 0, height = 0, draws = 0;
        uint64_t vertex_first = 0, fragment_first = 0, vertex_last = 0, fragment_last = 0;
    };
    host::Buffer marks;
    std::array<Pass, 512> passes{};
    uint32_t passes_begun = 0;
    bool pass_marked = false;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // For the copies a write-back when touched makes (write_back_pages), on whichever thread touched: used only with
    // g_pending_mutex held.
    VkCommandPool demand_pool = VK_NULL_HANDLE;
    VkCommandBuffer demand_cmd = VK_NULL_HANDLE;
    VkFence demand_fence = VK_NULL_HANDLE;
    // The flips' pictures, on the GPU (renderer_flip), in turn; and the command buffers their copies are made with (and
    // reads of them back), used only with g_pending_mutex held: each in turn with a fence of its own, as many as two flips of
    // the most pictures take, so that none waits for the GPU to finish the one before.
    struct FrameImage {
        host::Image image;
        VkImageView opaque = VK_NULL_HANDLE;  // alpha 1: a display buffer's X8R8G8B8 has no alpha
        float aspect = 16.0f / 9.0f;
        uint32_t lines = 0;  // raster height at the console's resolution
        uint64_t flip = 0;   // the last it was one of (Renderer::flips)
    };
    std::array<FrameImage, InterpolationCadence::kMostPictures> frames;
    InterpolationCadence::Kept frames_kept;
    InterpolationCadence interpolation;
    uint64_t flips = 1;  // (0 in a frame's image: none made yet)
    uint32_t split_screen = 0;  // the flips for which the screen is still taken to be split (kSplitFlips since a half was copied)
    bool split_told = false;
    std::vector<SurfaceEntry*> screen_copies;  // (those with images)
    bool no_between = false;      // no memory for the pictures between the game's (no_pictures_between): none until they may be tried again
    bool between_back = false;    // ...and what they had given back since (between_turn)
    uint64_t frames_back = 0;     // the flip at which the window's pictures past the game's own are looked at once more (0: not)
    OffFor between_off;           // those turned off: what they have is given back after a while (between_turn)
    VkCommandPool flip_pool = VK_NULL_HANDLE;
    struct FlipCommands {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false;  // the fence will be signalled
    };
    std::array<FlipCommands, 2 * (InterpolationCadence::kMaxExtraFrames + 1)> flip_ring;
    size_t flip_at = 0;                         // the one last begun
    VkCommandBuffer flip_cmd = VK_NULL_HANDLE;  // ...its command buffer
    host::Buffer frame_readback;
    bool frame_readback_coherent = true;
    VkDescriptorSetLayout sets[2] = {};
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, const qilin::rt::TranslatedShader*> shaders;  // by key
    // The programs last drawn with, newest first, by their microcode as the game gave it (find_shader).
    struct ShaderMemo {
        std::vector<uint8_t> microcode;
        const qilin::rt::TranslatedShader* shader = nullptr;
    };
    // The vertex programs drawn with, by where the draws have their bytes: one place for the same bytes, for good
    // (Draw::vertex_program), so that the same address is the same program, with nothing compared. And the last one.
    struct VertexProgram {
        const qilin::rt::TranslatedShader* shader = nullptr;
        const ConstantsRead* read = nullptr;
    };
    std::unordered_map<const std::vector<uint8_t>*, VertexProgram> vertex_programs;
    const std::vector<uint8_t>* last_vertex_program = nullptr;
    const qilin::rt::TranslatedShader* last_vertex_shader = nullptr;
    std::array<ShaderMemo, 8> recent_shaders[2];  // [0] fragment, [1] vertex
    // The vertex constants each vertex program reads (vertex_shader), and the last one's.
    std::unordered_map<const qilin::rt::TranslatedShader*, ConstantsRead> constants_read;
    const ConstantsRead* last_constants_read = nullptr;
    // The fragment programs by where they were last found in guest memory (fragment_shader).
    struct PlacedProgram {
        uint32_t address = 0;
        ShaderMemo program;
    };
    std::vector<PlacedProgram> placed_programs = std::vector<PlacedProgram>(kPlacedPrograms);
    // By address, format (a depth surface's with 0x100) and pitch, the last 0: one image for a piece of memory drawn as
    // surfaces of several sizes (a small pass drawn in the corner of a large buffer: the game sets a smaller clip), as
    // large as the largest drawn.
    std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, SurfaceEntry> surfaces;
    struct RecentEntry {
        std::tuple<uint32_t, uint32_t, uint32_t, uint32_t> key;
        bool replaying = false;
        SurfaceEntry* entry = nullptr;
    };
    std::array<RecentEntry, 4> recent_entries;
    size_t next_recent_entry = 0;
    // What each batch in flight has of its own; batch n (a count of flushes) uses batches[n % kBatchesInFlight], and is
    // waited for only when that comes round again (begin_batch).
    struct Batch {
        // Its command buffers' own pool, reset whole as the batch begins (the driver keeps its memory, and takes no lock or
        // list of each buffer's).
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        // Texture uploads that can run before the batch's draws (their images not used earlier in it): submitted first, so
        // that an upload doesn't end the rendering instance it comes in the middle of.
        VkCommandBuffer uploads = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        // Its own texture sets' pool: made only when the lasting pool is out of sets, which a race never comes near (three
        // pools of 16,384 textures each were made at every start), and reset only after a batch that took some.
        VkDescriptorPool descriptors = VK_NULL_HANDLE;
        uint32_t sets_used = 0;
        VkDescriptorSet constants = VK_NULL_HANDLE;  // set 0 on its arena: written when the arena is made, not every batch
        host::Buffer arena;
        VkQueryPool timestamps = VK_NULL_HANDLE;
        bool submitted = false;  // its fence will be signalled
        uint64_t number = 0;     // the batch last submitted with these
        // An arena grown past kArenaBytes for a large draw: the batches since that used no more than kArenaBytes of it (at
        // kSmallBatchesToShrink it is made that size again: it had kept the memory of the largest draw ever all session).
        uint32_t small_batches = 0;
        // Its commands submitted again for a flip's further pictures in between (replay_again), each time after a few that put
        // other constants in the arena, and with a fence of its own.
        struct Again {
            VkCommandBuffer before = VK_NULL_HANDLE;
            VkFence fence = VK_NULL_HANDLE;
            bool submitted = false;
        };
        std::array<Again, InterpolationCadence::kMaxExtraFrames - 1> again;
    };
    std::array<Batch, kBatchesInFlight> batches;
    // A flip's first picture in between, as it was recorded, where more are to follow: they differ from it in the vertex
    // constants alone. Those lie apart in the arena, a few pieces of it, and the others are that batch's commands once more with
    // their own constants copied there (replay_again).
    struct Replay {
        bool noting = false;  // being recorded, and noted
        bool whole = false;   // recorded: one batch, all of which can be done again
        uint64_t batch = 0, images_gone = 0;
        // The constants, each pair (a draw's in this frame, its counterpart's in the last) blended once, for the draws that have it.
        struct Pair {
            uint32_t ours;
            int64_t theirs;
            const Draw* draw;
            int8_t within = -1;  // origin_within(*draw): not looked yet
        };
        std::vector<Pair> pairs;
        struct Block {
            uint32_t pair, piece;
            VkDeviceSize at;  // constant 0's place in the arena (before its piece, where the first read lie far on)
            ConstantsRead read;
        };
        std::vector<Block> blocks;
        struct Piece {
            VkDeviceSize at, used;
        };
        std::vector<Piece> pieces;
        // The surfaces it uses, and the layouts it finds and leaves them in.
        struct Surface {
            SurfaceEntry* entry;
            VkImageLayout begun, ended;
        };
        std::vector<Surface> surfaces;
    } replay;
    uint64_t images_gone = 0;  // surfaces' images destroyed
    // The batch being recorded (renderer.hpp), and the current batch's own (copied from batches[] by begin_batch).
    bool recording = false;
    uint64_t flip_batch = UINT64_MAX;  // the last one submitted by the end of the last flip (flip_now)
    VkCommandBuffer uploads = VK_NULL_HANDLE;
    // What the batch uploads ahead of its draws, recorded together at its flush (record_uploads): one barrier for all the
    // images before the copies and one after, where each upload had two of its own; and the kept runs' copies, a command a
    // block of theirs.
    struct AheadUpload {
        VkImage image;
        VkImageLayout from;  // as its last upload left it where the rest of it is kept, else undefined
        size_t first_region, regions;
    };
    std::vector<AheadUpload> ahead;
    std::vector<VkBufferImageCopy> ahead_regions;
    struct KeptCopy {
        int32_t block;
        VkBufferCopy region;
    };
    std::vector<KeptCopy> kept_copies;
    PipelineCache cache;  // the shader modules, pipelines and samplers drawn with (renderer_pipelines.hpp)
    struct SamplerDecode {
        std::array<uint32_t, 4> registers{};
        SamplerFields fields;
        bool valid = false;
        // The sampler made of them, for the settings' anisotropy and whether the texture has mipmaps and is a float one.
        std::array<uint32_t, 2> beside{};
        VkSampler sampler = VK_NULL_HANDLE;
    };
    std::array<SamplerDecode, 16> sampler_decodes;
    host::Buffer arena;
    VkDeviceSize arena_used = 0, align = 256;
    // The vertex constants' copy in the arena, in batch `constants_batch` (a count of flushes); the constants it holds; and
    // those the game has changed since it was made (a bit each, those it doesn't hold too), up to `constants_version`.
    VkDeviceSize constants_at = 0;
    uint64_t constants_batch = UINT64_MAX, constants_version = UINT64_MAX;
    ConstantsRead constants_block;
    std::array<uint64_t, 8> constants_changed{};
    // The batch's texture sets by what they hold: a draw with the textures an earlier draw in the batch had binds that
    // draw's set again (a set is never written after it is first bound), rather than take and write another.
    std::unordered_map<TextureSetKey, VkDescriptorSet, TextureSetHash> texture_sets;
    // Texture sets kept between batches, by what they hold, from a pool of their own: a race frame's 190 sets were made
    // and written again every batch, though they held the same images frame after frame. A set holds the views of cached
    // textures (and samplers, which the pipeline cache keeps for good): it is freed when one of its textures is let go
    // (after 300 batches unused, so no batch in flight binds the set), or when it has gone 300 batches unused itself and
    // the pool runs low. With the pool out of sets, a set is the batch's, as before.
    VkDescriptorPool lasting_pool = VK_NULL_HANDLE;
    struct LastingSet {
        VkDescriptorSet set;
        uint64_t used;  // the batch it was last bound in
    };
    std::unordered_map<TextureSetKey, LastingSet, TextureSetHash> lasting_sets;
    // Set 0, the constant blocks: one a batch in flight, on its arena, each draw's blocks found by dynamic offsets.
    VkDescriptorPool constants_pool = VK_NULL_HANDLE;
    VkDescriptorSet constants_set = VK_NULL_HANDLE;
    VkDeviceSize fragment_range = 16;  // binding 1's range: the most inline constants any translated program has
    // What the batch's command buffer has bound (begin_batch forgets it), so that a draw like the one before sets nothing
    // again: the pipeline, set 0's offsets, set 1 and the textures it holds, the viewport, the scissor, the push constants.
    struct Bound {
        VkPipeline pipeline = VK_NULL_HANDLE;
        std::array<uint32_t, 2> constant_offsets{UINT32_MAX, UINT32_MAX};
        VkDescriptorSet textures = VK_NULL_HANDLE;
        TextureSetKey textures_held;  // what it holds
        bool have_viewport = false;
        VkViewport viewport{};
        VkRect2D scissor{};
        bool have_push = false;
        std::array<float, 8> vertex_push{}, fragment_push{};
        bool have_dynamic = false;
        DynamicState dynamic;  // the state set per draw (renderer_pipelines.hpp)
        // The draws' states (DrawState::state_version, 0: none) these came from, with what else they follow from: `dynamic`;
        // `pipeline`; and the viewport, scissor and push constants, where they follow from the state alone.
        uint64_t dynamic_of = 0, pipeline_of = 0, window_of = 0;
        uint64_t pipeline_formats = 0;
        const qilin::rt::TranslatedShader *pipeline_vs = nullptr, *pipeline_fs = nullptr;
        VkPrimitiveTopology pipeline_topology{};
        VkBuffer index_buffer = VK_NULL_HANDLE;  // bound at offset 0: a draw's indices found by their first's number
        VkIndexType index_type = VK_INDEX_TYPE_UINT32;
        std::array<VkBuffer, 16> vertex_buffers{};  // by binding
        std::array<VkDeviceSize, 16> vertex_offsets{};
    } bound;
    std::unordered_map<std::array<uint32_t, 6>, CachedTexture, WordsHash> textures;  // by address, format, size, pitch, remap and cube
    // Each unit's texture last looked up there (forgotten when any is let go).
    struct LastTexture {
        std::array<uint32_t, 6> key{};
        CachedTexture* cached = nullptr;
    };
    std::array<LastTexture, 16> last_textures;
    // The fragment constants the batch's arena holds already, by a hash of them: a draw with the same (a material drawn in
    // several pieces) uses that block again, and where its vertex constants are the last draw's too, binds nothing.
    struct FragmentBlock {
        uint64_t batch = UINT64_MAX;
        uint32_t at = 0, count = 0;  // the block's place, and its words (in fragment_words, at this entry's number times the range)
    };
    std::array<FragmentBlock, 64> fragment_blocks;
    std::vector<uint32_t> fragment_words;
    PackRoom pack_room;  // the replacements gone up in this flip's frame
    TexturePacks packs;  // replacements and dumps (texture_packs.hpp)
    // Texture images let go (a replacement of another size, or the original again), with the descriptor sets that held
    // them: freed once the batch that let them go is no longer in flight.
    struct RetiredTexture {
        host::Image image;
        TexturePool::Slot slot;
        std::vector<VkDescriptorSet> sets;
        uint64_t batch;
    };
    std::vector<RetiredTexture> retired_textures;
    BlitDown stretch_aside;  // the picture a scene FSR 3 couldn't finish is stretched through (its own: without memory for it the blits by halves go on)
    BlitDown blit_down;  // the pictures between a surface's and a texture much smaller (blit_down.hpp)
    // Textures' images let go as long unused (in no batch in flight, nor any set), destroyed a few at a flush.
    struct EvictedImage {
        host::Image image;
        TexturePool::Slot slot;
    };
    std::vector<EvictedImage> evicted_images;
    // Textures decoded in the batch being recorded to dump (texture_packs.hpp), at their places in its arena.
    struct PendingDump {
        VkDeviceSize at;
        uint32_t width, height;
        PackName name;
    };
    std::vector<PendingDump> pending_dumps;
    TexturePool texture_pool;  // their images' memory
    // Surfaces' images' memory (surface_image): their own if they are drawn into (image_pool.hpp's bind_own says why; each
    // took 0.9 to 2.2 ms to make, and a course's first frame made nine). Those only copied to and from are in blocks, as
    // the textures' are; by the image, where each is.
    TexturePool surface_pool;
    std::unordered_map<VkImage, TexturePool::Slot> surface_slots;
    // The cube maps whose faces are layers of one image; the six surfaces to be made so at the flush (group_cube); and how
    // often each cube map has been, by its first face (surfaces that keep growing apart are left to be copied).
    std::vector<std::unique_ptr<SurfaceCube>> cubes;
    std::array<SurfaceEntry*, 6> cube_wanted{};
    std::map<uint32_t, uint32_t> cubes_made;
    // The textures hashed (or found watched) in the batch checked_batch: those a write to guest memory may make hash again
    // (renderer_guest_written), without going through them all.
    std::vector<CachedTexture*> checked_now;
    uint64_t checked_batch = UINT64_MAX;
    uint64_t textures_written = 0;  // how often one has been made to hash again so
    // The textures the batch's draws have sampled from guest memory, by their units' whole state: one met again in the batch,
    // with no surface newly drawn to and none written, is as it was found, its image and sampler with it.
    struct UnitSeen {
        uint64_t batch = UINT64_MAX, written = 0;
        size_t surfaces = 0;
        uint32_t cube = 0, anisotropy = 0, unit = 0;
        CachedTexture* cached = nullptr;
        VkSampler sampler = VK_NULL_HANDLE;
        TextureUnit state{};
    };
    std::array<UnitSeen, 256> units_seen;
    // Runs of vertices kept between draws (KeptRun, above), their places, those found unchanged in the batch kept_batch
    // (renderer_guest_written), and places let go to be freed once the batch that let them go is no longer in flight.
    std::unordered_map<RunKey, KeptRun, RunKeyHash> kept_runs;
    // The runs looked up in the batch before, in order, and in this one so far (the game draws much the same each frame:
    // the nth lookup is first tried against the last batch's nth, or one a little after it, before the map).
    // (Each with what a draw is given of the run, as long as nothing watched has been written since `unwatched`
    // (g_unwatched): a watched run drawn again isn't itself looked at, thousands of them each in a place of its own.)
    struct RunSeen {
        RunKey key;
        KeptRun* run;
        uint64_t unwatched = UINT64_MAX;  // (UINT64_MAX: it wasn't watched)
        uint64_t used = 0;                // KeptRun::used, as last written there
        KeptPlace place{};
    };
    std::vector<RunSeen> runs_before, runs_now;
    size_t runs_cursor = 0;
    // Index lists kept between draws, likewise; and the one last looked up for a draw's gathering (its renderer_draw's).
    std::unordered_map<IndexArray, KeptIndices, IndexArrayHash> kept_lists;
    struct ListSeen {
        IndexArray array;
        KeptIndices* record;
        uint64_t unwatched = UINT64_MAX, used = 0;
        KeptList list{};
    };
    std::vector<ListSeen> lists_before, lists_now;
    size_t lists_cursor = 0;
    IndexArray list_asked;
    KeptIndices* list_found = nullptr;
    KeptList list_given;  // the kept list the draw is given
    VertexKeep vertex_keep;
    std::vector<KeptRun*> kept_now;
    uint64_t kept_batch = UINT64_MAX;
    CheckedPages checked_pages;  // the pages of checked_now's and kept_now's bytes
    // What the batch has read and is to be watched from here on, its pages not read-only yet (watch_waiting).
    struct ToWatch {
        uint32_t address;
        Watch* watch;
        bool operator==(const ToWatch& o) const { return watch == o.watch; }
    };
    std::vector<ToWatch> to_watch;
    // How often the game may have been told that what was read so far may be written over (renderer_vertices_read: get, which
    // ends no batch). What isn't watched is hashed again when a batch uses it after such a time (still_as_read).
    uint64_t reads = 0;
    bool read_unwatched = false;     // since then something was read that nothing watches (renderer_reads_unwatched)
    bool textures_looked = false;    // since then a texture was that wasn't watched yet: those found again without a look have one
    uint64_t textures_unwatched = 0;  // g_unwatched when they were last let be found so
    std::vector<Watch*> watched_now;  // (kept between: watch_waiting's)
    struct Freed {
        int32_t block;
        VkDeviceSize at, size;
        uint64_t batch;
        uint64_t flip;  // the frame's pictures in between may draw from a list let go in it
    };
    std::vector<Freed> kept_freed;
    uint64_t most_texture_bytes = UINT64_MAX;     // what their images may take, past which those long unused go (most_texture_bytes)
    size_t most_textures = kMostTextures;         // less once the system has run out of memory (renderer_low_memory)
    unsigned giving_back = 0;                     // and until they are that few, and a look more, the memory they leave goes back to the system
    uint64_t next_evict = 0, next_set_scan = 0;  // the flush each cache may be gone through again at
    size_t runs_hand = 0, lists_hand = 0;        // the bucket of kept_runs and of kept_lists looked at next (forget_runs)
    uint32_t runs_back = 0;  // flushes for which the runs long unused are still let go of, the system having run out of memory
    bool kept_full = false;  // a run found no room in the batch being recorded
    std::vector<SurfaceEntry*> touched;     // the surfaces it draws to
    std::vector<SurfaceEntry*> relaid;      // the surfaces whose layout it changes (SurfaceEntry::layout)
    uint64_t touched_first = uint64_t{1} << 32, touched_end = 0;
    SurfaceEntry* rendering = nullptr;      // the surface a rendering instance is open on
    SurfaceEntry* rendering_depth = nullptr;  // and its depth surface, if any
    uint32_t area_width = 0, area_height = 0;  // and its area
    // Of that instance: how it began (0: not by a draw), which of its attachments aren't stored, and which have been written
    // (kWritesColour, kWritesDepth). And, by how they began, for how many in turn each attachment went unwritten.
    uint64_t pass_key = 0;
    uint32_t pass_unstored = 0, pass_written = 0;
    struct PassSeen {
        uint64_t key = 0;
        std::array<int, 2> unwritten{};
    };
    std::array<PassSeen, 256> passes_seen;
    VkFormat depth_format = VK_FORMAT_UNDEFINED;  // for Z24S8: D32_SFLOAT_S8_UINT, or D24_UNORM_S8_UINT where the GPU lacks it
    bool depth_sampled = false;                   // and the GPU samples it (FSR 3 reads the scene's depth)
    bool depth_blits = false;                     // and blits it both ways (else SurfaceEntry::by_buffer)
    bool reported_missing_depth_bounds = false;
    uint32_t bounds_logged = 0;  // the depth bounds the game asks for, the first few said in the log
    std::array<float, 2> logged_bounds{-1.0f, -1.0f};
    // The depth ranges (SET_CLIP_MIN, MAX) and SET_ZMIN_MAX_CONTROL words logged as they changed from [0, 1] and 1: the first 8.
    unsigned depth_ranges_logged = 0;
    std::array<uint32_t, 3> logged_depth_range{0, 0x3f800000u, 1};
    bool reported_missing_logic_op = false;
    bool reported_blend_constants = false;  // (the first draw that blends with SET_BLEND_COLOR's colour: logged)
    // A census of the less common RSX state the game's draws use, for the timed run's report (renderer_report): which of
    // the states the renderer takes a scene exercises, in draws.
    // (Counted on the RSX's thread alone, read by the report's: relaxed atomics, a plain load and store each.)
    struct StateCensus {
        using Count = std::atomic<uint64_t>;
        Count draws{0}, blended{0};
        std::array<Count, 8> equations{};  // ADD, MIN, MAX, SUBTRACT, REVERSE_SUBTRACT, the three signed (colour or alpha)
        Count constant_colour{0}, constant_colour2{0};  // blending with the constants; of those, with SET_BLEND_COLOR2 set
        Count mrt_blend{0}, mrt_mask{0};               // SET_BLEND_ENABLE_MRT, SET_COLOR_MASK_MRT not 0
        Count clip{0}, clamp{0}, ignore_w{0};          // SET_ZMIN_MAX_CONTROL's three fields
        Count depth_range{0};                          // a depth range other than [0, 1]
        Count logic{0}, partial_mask{0}, bias{0}, bounds{0}, stencil{0}, two_sided{0}, clip_planes{0}, flat{0};
    } census;
    // Why textures were decoded from guest memory, for the timed run's report: a key (cache entry) seen for the first
    // time, seen before but let go since, its bytes changed to something new, its bytes back to what they were at one of
    // its last four decodes (a picture the game alternates), or the texture packs; and the keys that took the most bytes.
    // (Written by the RSX's thread at each decode, read by the report's: under its lock.)
    struct DecodeCensus {
        enum Why : uint8_t { kFirst, kAgain, kChanged, kReturned, kPacks, kReasons };
        struct Key {
            uint64_t decodes = 0, bytes = 0;
            std::array<uint64_t, 4> hashes{};
            uint32_t next = 0;
            std::array<uint64_t, kReasons> why{};
        };
        std::mutex mutex;
        std::unordered_map<std::array<uint32_t, 6>, Key, WordsHash> keys;
        std::array<uint64_t, kReasons> count{}, bytes{};
        // Of the linear A8R8G8B8 changes uploaded from their shadows: those uploaded in part, their rows and the rows of
        // the textures they were in, and changes past every row's texels (nothing uploaded).
        struct {
            uint64_t uploads = 0, rows = 0, of_rows = 0, unchanged = 0;
        } partial;
    } decode_census;
    bool reported_ignore_w = false;
    uint32_t native_texels = 0;  // the native forms textures are uploaded in (textures.hpp: kNativeR8, kNativeBc)
    // The polygon offsets (factor, units) draws used, logged as they changed: the first 4.
    unsigned biases_logged = 0;
    std::array<float, 2> logged_bias{0.0f, 0.0f};
    uint32_t scale = 1;  // the render resolution: surfaces' images this many times the game's size each way (renderer_set_render_scale)
    uint32_t scale_asked = 1;  // the setting it comes of (take_size)
    float wide_asked = 1.0f;   // (renderer_set_widescreen)
    PictureExtras extras;      // what else took of the graphics memory as scale_most was reckoned
    uint32_t scale_most = 4;   // the most the GPU's memory holds, as reckoned or found, since the settings were last changed
    float wide_found = 4.0f;   // (and the widest picture)
    uint32_t scale_found = 4;  // ...as found while drawing: only the player's own choice asks for more again
    uint32_t memory_turn = 0, memory_over = 0;  // flips since the memory was last looked at, and how often it was too much in a row
    bool scale_short = false;  // an image at `scale` found no memory: one step less from the next flip
    uint32_t image_most = 0;   // the GPU's largest image side
    float wide = 1.0f;   // widescreen: display-sized surfaces' images this many times wider again (renderer_set_widescreen)
    float area_xk = 1.0f;  // the rendering instance's image pixels across to the game's
    // Interpolated frames (renderer_set_interpolation): the surfaces a frame between two of the game's is drawn on, by the
    // same keys as `surfaces`; whether one is being drawn now, and how many have been.
    std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, SurfaceEntry> shadows;
    bool replaying = false;
    std::vector<int32_t> replay_matches;
    bool replay_matched = false;  // the last frame that was to have pictures before it was like enough the one before
    uint64_t replay_pairs = 0;
    uint64_t replays = 0;
    uint64_t not_replayed = 0;  // flips too unlike the last for one
    uint64_t replayed_again = 0;  // pictures in between drawn by the commands of the one before (replay_again)
    uint64_t turned = 0;       // matrices rotated in them (turns.hpp), and the least size any of those models would
    double turned_least = 1;   // smallest scale if a turn had been blended linearly at its midpoint
    uint64_t flushes = 0;
    VkQueryPool timestamps = VK_NULL_HANDLE;  // three a batch: its start, before its copies back, its end
    // The pipelines made for draws when last looked at (renderer_flush), and when that count last grew: the cache is
    // written to disk once the game has made none for a while.
    Fsr3State fsr3;  // renderer_set_fsr3
};
Renderer* g_renderer = nullptr;

// The renderer's time, by part (nanoseconds), for renderer_report.
struct Stats {
    std::atomic<uint64_t> draws{0}, flushes{0}, textures{0}, texture_bytes{0}, uploads{0};
    std::atomic<uint64_t> draw_ns{0}, texture_ns{0}, upload_ns{0}, flush_ns{0}, wait_ns{0}, writeback_ns{0};
    std::atomic<uint64_t> gpu_draw_ns{0}, gpu_copy_ns{0};  // the GPU's own time: the batch's commands, and its copies back
    std::atomic<uint64_t> on_demand{0}, on_demand_ns{0};  // surfaces written back when touched
    std::atomic<uint64_t> on_demand_rsx{0}, on_demand_rsx_ns{0};  // ...of which by the RSX's thread
    std::atomic<uint64_t> hash_ns{0}, hash_bytes{0}, decode_ns{0};  // textures' guest bytes hashed, and decoded
    std::atomic<uint64_t> film_planes{0}, film_plane_bytes{0};  // textures decoded for a film's picture without a hash
    std::atomic<uint64_t> surface_images{0}, surface_image_ns{0}, surface_staging_ns{0}, surface_grows{0}, surface_grow_ns{0};  // RendererTimes
    std::atomic<uint64_t> surface_stagings{0}, surface_reads{0}, surface_read_ns{0}, fresh_reads{0}, fresh_read_ns{0}, surface_discards{0}, one_colour_reads{0};
    std::atomic<uint64_t> overlap_flushes{0}, overlap_flush_ns{0};
    std::atomic<uint64_t> kept_lists{0};  // draws whose index list was kept from an earlier one
    std::atomic<uint64_t> program_ns{0}, vertex_ns{0}, constant_ns{0};  // a draw's programs found, vertices and indices, constants (parts_timed)
    std::array<std::atomic<uint64_t>, kDrawSteps> step_ns{};               // a draw's other steps (parts_timed: RendererTimes::step_ns)
    std::atomic<uint64_t> watched_bytes{0};  // textures' bytes not hashed, their pages read-only and unwritten
    std::atomic<uint64_t> kept_bytes{0};     // vertices' bytes drawn from a kept run, not converted
    std::array<std::atomic<uint64_t>, 12> read_again{};  // RendererTimes::read_again
    std::atomic<uint64_t> read_again_bytes{0}, reads_told{0};
    std::atomic<uint64_t> surface_textures{0};            // textures copied from a surface on the GPU
    std::atomic<uint64_t> surfaces_sampled{0};            // a draw's textures that were a surface's own image, not copied
    std::atomic<uint64_t> arena_bytes{0};                 // written by the CPU into the arenas (vertices, indices, constants, texels)
    std::array<std::atomic<uint64_t>, 4> arena_kinds{};  // ...of which vertices, indices, constants, texels (ArenaKind)
    std::atomic<uint64_t> images{0}, image_ns{0};         // new textures' images made, and the time
    std::atomic<uint64_t> evicted{0}, evict_ns{0};        // textures let go at flushes, and the time
    std::atomic<uint64_t> copied_bytes{0};                // copied by the GPU between buffers and images (texels, surfaces up and back)
};
Stats g_stats;
// For a run with RR7_FRAME_TIMES, since last asked (renderer_vulkan_calls): draws whose vertex constants the game had
// changed since the last block was made; of those, the ones whose program reads none that changed (it was used again), and the
// blocks made with the values an earlier one of the batch held; draws whose state, and whose textures, were all the draw
// before's; surfaces sampled and copied.
enum CopyReason : uint8_t { kCopyOwnTarget, kCopyBetween, kCopyScaled, kCopyPart, kCopyFaces, kCopyAsked, kCopyReasons };
constexpr std::array<const char*, kCopyReasons> kCopyReasonNames{"the draw's own surface", "the surface an interpolated frame's starts from", "a larger render resolution or widescreen",
                                                                 "part of a larger surface", "a cube map's six faces in images of their own", "RR7_COPY_SURFACES"};
struct FrameCounts {
    std::atomic<uint64_t> state_same{0}, textures_same{0}, constants_written{0}, constants_same{0}, constants_earlier{0}, sampled{0}, copied{0}, unstored{0}, passes_again{0};
    // The surfaces copied to be sampled: how many textures and bytes for which reason, and how many of them had been copied in the
    // same batch already (drawn on since).
    std::array<std::atomic<uint64_t>, kCopyReasons> copied_why{}, copied_bytes{};
    std::atomic<uint64_t> copied_again{0};
    // Rendering instances ended for a draw to the same surfaces, by what it needed done first: a surface copied, a texture
    // uploaded, a surface made ready to be sampled.
    std::array<std::atomic<uint64_t>, 3> split{};
};
FrameCounts g_frame_counts;

// These counters are updated only by the thread recording draws. Other threads take snapshots.
void add_draw_stat(std::atomic<uint64_t>& counter, uint64_t amount) {
    counter.store(counter.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
}
// Something read before in the batch hashed again, as the game may have written over it since (RendererTimes::read_again).
enum class ReadAgain : uint8_t { run, list, texture };
void count_read_again(ReadAgain what, bool was_watched, bool known, bool same, uint64_t bytes) {
    const size_t at = static_cast<size_t>(what) * 4 + (was_watched ? 2 : 0);
    add_draw_stat(g_stats.read_again[at], 1), add_draw_stat(g_stats.read_again_bytes, bytes);
    if (known && !same) add_draw_stat(g_stats.read_again[at + 1], 1);
}

// ---- vertices converted off the RSX's thread ----
// Before runs were kept between frames, a race frame's draws converted 20 to 60 MB of vertices from guest memory into the
// arena, 2 to 6 ms of the RSX's thread; runs that aren't kept still are. (That thread
// must finish a frame within a vertical blank: the game drops to 30 frames a second for a second whenever it
// doesn't). An attribute's run of more than kVertexJobBytes is converted by one of a few worker threads instead, into the
// place in the arena the draw has taken for it, while the RSX's thread goes on. Every run is converted before the batch is
// submitted (renderer_flush) and before anything the game could take to mean that the RSX has read those vertices: a label
// or a report, a wait, a flip (each a flush), the RSX running out of commands or reaching a jump, call or return (which
// moves get, and the command buffer's callback reuses what get has left: renderer_vertices_read). A console's RSX reads a
// draw's vertices as it draws; the game can't change them before one of those, so the bytes converted are the same.
// (RR7_VERTEX_JOB_BYTES, a development aid, sets the size: 0 sends every run to the workers, as the bench's test does.)
// A texture's texels are decoded the same way, into the place its upload takes in the arena (texture_layout, on the RSX's
// thread, checks it and places its levels; decode_texels, which can't fail, is the job): when new scenery comes into view
// a frame decodes 15 MB of them, which on the RSX's thread alone made two frames late.
template <typename Number>
Number worker_option(const char* variable, Number fallback) {
    const char* const asked = std::getenv(variable);
    if (!asked) return fallback;
    Number value = 0;
    const auto end = asked + std::strlen(asked);
    const auto parsed = std::from_chars(asked, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) fatal("%s is a nonnegative integer, not \"%s\"", variable, asked);
    return value;
}

uint64_t vertex_job_bytes() {
    static const auto bytes = worker_option("RR7_VERTEX_JOB_BYTES", uint64_t{4096});
    return bytes;
}
struct OneColourScan;
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4324)  // (padded by its alignas: meant)
#endif
class VertexJobs {
public:
    struct Job {
        uint8_t f;  // as the GPU is given it (render_formats.hpp)
        uint32_t format_word, stride, count;
        const uint8_t* from;  // (for a texture: guest memory)
        uint8_t* out;
        const TextureLayout* texture = nullptr;  // a texture's texels instead (held by add_texture until finish)
        uint64_t* hash = nullptr;  // ...and its guest bytes' hash put here after (a film's plane: not hashed before)
        size_t copied = 0;  // or so many bytes copied as they are (a texture pack's picture)
        OneColourScan* scan = nullptr;  // or rows [stride, count) of a surface looked through (one_colour_surface)
    };
    // Workers made at the first use, by the host's cores (none with two or fewer: then every run is converted at once).
    bool on() {
        std::call_once(started_, [this] {
            const unsigned cores = std::thread::hardware_concurrency();
            const unsigned n = worker_option("RR7_VERTEX_JOBS", cores <= 2 ? 0u : std::clamp(cores / 4, 1u, 3u));
            for (unsigned i = 0; i < n; ++i) {
                // (Fewer, or none, where the system gives no more: each run is then converted at once.)
                const bool started = qilin::rt::wanted_thread("converting vertices", [this] {
                    std::thread([this] {
                        profile_host_thread("vertex jobs");
                        raise_frame_thread("vertex jobs");
                        work();
                    }).detach();
                });
                if (!started) break;
                ++workers_;
            }
        });
        return workers_ != 0;
    }
    // `reads` bytes from `job.from` on are read by it (finish_if_reads). The RSX's thread alone gives jobs.
    // (Handed over in a ring without a lock: a scene's first frame gives three thousand, and three workers taking as many small
    // ones under the lock the giver needed made it wait for them more than the conversions took off it.)
    void add(const Job& job, size_t reads) {
        const uint64_t n = put_.load(std::memory_order_relaxed);
        Slot& slot = ring_[n % kRing];
        while (slot.full.load(std::memory_order_acquire))  // (as many jobs outstanding as the ring holds)
            if (!run_one()) cpu_relax();
        slot.job = job;
        slot.full.store(true, std::memory_order_relaxed);
        if (reads) {
            const auto from = reinterpret_cast<uintptr_t>(job.from), to = from + reads;
            if (from < reads_from_.load(std::memory_order_relaxed)) reads_from_.store(from, std::memory_order_relaxed);
            if (to > reads_to_.load(std::memory_order_relaxed)) reads_to_.store(to, std::memory_order_relaxed);
        }
        put_.store(n + 1);
        // (Only a worker asleep is woken, once: one still spinning takes the job. A wake is a call into the system, which a job
        // a draw made cost more than the jobs saved. This looks at `idle_` after `put_` is moved, a worker going to sleep the
        // other way round, all in the one order of sequentially consistent accesses: one of the two sees the other's.)
        if (take_idle()) {
            {
                const std::lock_guard lock(mutex_);
                ++wakes_;
            }
            ready_.notify_one();
        }
    }
    void add_texture(const TextureLayout& layout, const uint8_t* memory, uint8_t* out, uint64_t* hash = nullptr) {
        const TextureLayout& held = layouts_.emplace_back(layout);  // (a deque's elements stay where they are)
        const uint8_t* const from = memory + layout.address;
        const auto start = reinterpret_cast<uintptr_t>(from);
        if (start < reads_from_.load(std::memory_order_relaxed)) reads_from_.store(start, std::memory_order_relaxed);
        if (start + layout.guest_bytes > reads_to_.load(std::memory_order_relaxed)) reads_to_.store(start + layout.guest_bytes, std::memory_order_relaxed);
        add(Job{0, 0, 0, 0, memory, out, &held, hash}, 0);
    }
    // Bytes copied as they are, from memory that isn't the guest's and stays until finish.
    void add_copy(const uint8_t* from, uint8_t* out, size_t bytes) { add(Job{0, 0, 0, 0, from, out, nullptr, nullptr, bytes}, 0); }
    // Rows [y0, y1) of a surface looked through (until finish, which the caller is to wait for).
    void add_scan(OneColourScan& scan, uint32_t y0, uint32_t y1) {
        Job job{0, 0, y0, y1, nullptr, nullptr};
        job.scan = &scan;
        add(job, 0);
    }
    static void scan_rows(OneColourScan& scan, uint32_t from, uint32_t to);
    // finish, if a run given (not yet finished) reads any of [from, from + bytes): guest memory about to be written. Any thread.
    void finish_if_reads(const uint8_t* from, size_t bytes) {
        // (Nothing given since the last finish: said by two reads, once for each of the game's inline transfers, one a draw or
        // more. A job given before the caller's write is seen: given by this thread, or before what told the writer's it may
        // write; and what it reads with it, set before `put_`.)
        if (finished()) return;
        const auto start = reinterpret_cast<uintptr_t>(from);
        if (start >= reads_to_.load(std::memory_order_relaxed) || start + bytes <= reads_from_.load(std::memory_order_relaxed)) return;
        drain();
    }
    // Every run given is converted: those not yet taken by a worker on this thread, then those being converted waited for. The
    // RSX's thread, or one that it waits for.
    void finish() {
        drain();
        if (!layouts_.empty()) layouts_.clear();
        reads_from_.store(UINTPTR_MAX, std::memory_order_relaxed), reads_to_.store(0, std::memory_order_relaxed);
    }
    static void run(const Job& j) {
        if (j.scan) {
            scan_rows(*j.scan, j.stride, j.count);
        } else if (j.copied) {
            std::memcpy(j.out, j.from, j.copied);
        } else if (j.texture) {
            const auto start = std::chrono::steady_clock::now();
            decode_texels(*j.texture, j.from, j.out);
            if (j.hash) *j.hash = hash_bytes(j.from + j.texture->address, j.texture->guest_bytes);
            g_stats.decode_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        }
        else if (j.f != kVertexFloats) encode_attributes(j.f, j.from, j.stride, j.count, j.out);
        else decode_attributes(j.format_word, j.from, j.stride, j.count, reinterpret_cast<float*>(j.out));  // (its type checked when given)
    }

private:
    static constexpr size_t kRing = 4096;
    static constexpr int kSpinUs = 200, kFinishSpinUs = 20;
    struct Slot {
        Job job{};
        std::atomic<bool> full{false};  // given, and not yet copied out by whoever took it
    };
    void work() {
        for (;;) {
            if (run_one()) continue;
            // A while spinning first (the RSX's thread gives a job a draw or so while it draws: asleep, each would be a wake),
            // then asleep until woken.
            const auto spin_until = std::chrono::steady_clock::now() + std::chrono::microseconds(kSpinUs);
            for (unsigned i = 1; !waiting_jobs(); ++i) {
                cpu_relax();
                if (i % 64 == 0 && std::chrono::steady_clock::now() >= spin_until) break;
            }
            if (waiting_jobs()) continue;
            idle_.fetch_add(1);
            if (waiting_jobs() && take_idle()) continue;  // (else asleep, or a wake is on its way to it)
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return wakes_ != 0; });
            --wakes_;
        }
    }
    // One of the workers said to be asleep taken off their number: by who wakes it, or by itself as it finds a job after all.
    bool take_idle() {
        int n = idle_.load();
        while (n > 0)
            if (idle_.compare_exchange_weak(n, n - 1)) return true;
        return false;
    }
    bool waiting_jobs() const { return take_.load() != put_.load(); }
    bool finished() const {
        const uint64_t done = done_.load(std::memory_order_acquire);  // (before `put_`: it never passes it)
        return done == put_.load(std::memory_order_acquire);
    }
    // The oldest job not yet taken, done here; false if there is none.
    bool run_one() {
        uint64_t n = take_.load(std::memory_order_relaxed);
        do {
            if (n >= put_.load(std::memory_order_acquire)) return false;
        } while (!take_.compare_exchange_weak(n, n + 1, std::memory_order_seq_cst, std::memory_order_relaxed));
        Slot& slot = ring_[n % kRing];
        const Job job = slot.job;
        slot.full.store(false, std::memory_order_release);
        run(job);
        done_.fetch_add(1);
        if (waiting_.load() != 0 && finished()) {
            { const std::lock_guard lock(mutex_); }  // (the waiter between its look and its sleep, or asleep)
            done_cv_.notify_all();
        }
        return true;
    }
    void drain() {
        if (finished()) return;
        while (run_one()) {}
        const auto spin_until = std::chrono::steady_clock::now() + std::chrono::microseconds(kFinishSpinUs);
        for (unsigned i = 1; !finished(); ++i) {
            cpu_relax();
            if (i % 64 == 0 && std::chrono::steady_clock::now() >= spin_until) break;
        }
        if (finished()) return;
        std::unique_lock lock(mutex_);
        waiting_.fetch_add(1);
        done_cv_.wait(lock, [this] { return done_.load() == put_.load(); });
        waiting_.fetch_sub(1);
    }
    std::once_flag started_;
    unsigned workers_ = 0;
    std::vector<Slot> ring_ = std::vector<Slot>(kRing);
    std::deque<TextureLayout> layouts_;  // the textures' jobs', until finish
    // Jobs given, taken and done, all so far. (Each on a line of its own, and what the workers sleep by on another.)
    alignas(64) std::atomic<uint64_t> put_{0};
    // What the runs given since finish read, all within (none: from past to).
    std::atomic<uintptr_t> reads_from_{UINTPTR_MAX}, reads_to_{0};
    alignas(64) std::atomic<uint64_t> take_{0};
    alignas(64) std::atomic<uint64_t> done_{0};
    alignas(64) std::atomic<int> idle_{0}, waiting_{0};  // workers asleep or about to be, and not yet to be woken; threads in drain
    std::mutex mutex_;
    std::condition_variable ready_, done_cv_;
    unsigned wakes_ = 0;  // (with the lock)
};
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif
// (Never destroyed: its threads wait on it as the process ends.)
VertexJobs& vertex_jobs() {
    static VertexJobs& jobs = *new VertexJobs;
    return jobs;
}
bool keep_vertices() {
    static const bool on = [] {
        const char* const v = std::getenv("RR7_KEEP_VERTICES");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}
// Whether a draw's parts are timed too (RR7_FRAME_TIMES, rsx.cpp: three more clock reads a draw).
// ---- Vulkan's recording calls counted (RR7_FRAME_TIMES: renderer_vulkan_calls) ----
// Each function the renderer records with, wrapped once at the start (volk's pointers are the renderer's to change) in a
// shim that counts it and calls on: which calls a frame makes, and how many, where the driver's time goes. Unset, the
// pointers are left alone.
constexpr size_t kCountedCalls = 35;
std::array<std::atomic<uint64_t>, kCountedCalls> g_vk_calls{};
std::array<const char*, kCountedCalls> g_vk_call_names{};
template <size_t I, typename F>
struct Counted;
template <size_t I, typename R, typename... A>
struct Counted<I, R(VKAPI_PTR*)(A...)> {
    static inline R(VKAPI_PTR* original)(A...) = nullptr;
    static R VKAPI_PTR call(A... a) {
        g_vk_calls[I].fetch_add(1, std::memory_order_relaxed);
        return original(a...);
    }
};
template <size_t I, typename F>
void count_calls(const char* name, F& fn) {
    if (!fn) return;
    Counted<I, F>::original = fn;
    fn = &Counted<I, F>::call;
    g_vk_call_names[I] = name;
}
constexpr const char* vkCount0_name = "CmdDraw";
constexpr const char* vkCount1_name = "CmdDrawIndexed";
constexpr const char* vkCount2_name = "CmdBindPipeline";
constexpr const char* vkCount3_name = "CmdBindDescriptorSets";
constexpr const char* vkCount4_name = "CmdBindVertexBuffers";
constexpr const char* vkCount5_name = "CmdBindIndexBuffer";
constexpr const char* vkCount6_name = "CmdPushConstants";
constexpr const char* vkCount7_name = "CmdSetViewport";
constexpr const char* vkCount8_name = "CmdSetScissor";
constexpr const char* vkCount9_name = "CmdSetPrimitiveTopology";
constexpr const char* vkCount10_name = "CmdSetPrimitiveRestartEnable";
constexpr const char* vkCount11_name = "CmdSetCullMode";
constexpr const char* vkCount12_name = "CmdSetFrontFace";
constexpr const char* vkCount13_name = "CmdSetDepthTestEnable";
constexpr const char* vkCount14_name = "CmdSetDepthWriteEnable";
constexpr const char* vkCount15_name = "CmdSetDepthCompareOp";
constexpr const char* vkCount16_name = "CmdSetDepthBoundsTestEnable";
constexpr const char* vkCount17_name = "CmdSetDepthBounds";
constexpr const char* vkCount18_name = "CmdSetDepthBiasEnable";
constexpr const char* vkCount19_name = "CmdSetDepthBias";
constexpr const char* vkCount20_name = "CmdSetStencilTestEnable";
constexpr const char* vkCount21_name = "CmdSetStencilOp";
constexpr const char* vkCount22_name = "CmdSetStencilCompareMask";
constexpr const char* vkCount23_name = "CmdSetStencilWriteMask";
constexpr const char* vkCount24_name = "CmdSetStencilReference";
constexpr const char* vkCount25_name = "CmdBeginRendering";
constexpr const char* vkCount26_name = "CmdEndRendering";
constexpr const char* vkCount27_name = "CmdPipelineBarrier2";
constexpr const char* vkCount28_name = "CmdCopyBuffer";
constexpr const char* vkCount29_name = "CmdCopyBufferToImage";
constexpr const char* vkCount30_name = "CmdCopyImage";
constexpr const char* vkCount31_name = "CmdCopyImageToBuffer";
constexpr const char* vkCount32_name = "CmdClearAttachments";
constexpr const char* vkCount33_name = "UpdateDescriptorSets";
constexpr const char* vkCount34_name = "AllocateDescriptorSets";
void count_vulkan_calls() {
    count_calls<0>(vkCount0_name, vkCmdDraw);
    count_calls<1>(vkCount1_name, vkCmdDrawIndexed);
    count_calls<2>(vkCount2_name, vkCmdBindPipeline);
    count_calls<3>(vkCount3_name, vkCmdBindDescriptorSets);
    count_calls<4>(vkCount4_name, vkCmdBindVertexBuffers);
    count_calls<5>(vkCount5_name, vkCmdBindIndexBuffer);
    count_calls<6>(vkCount6_name, vkCmdPushConstants);
    count_calls<7>(vkCount7_name, vkCmdSetViewport);
    count_calls<8>(vkCount8_name, vkCmdSetScissor);
    count_calls<9>(vkCount9_name, vkCmdSetPrimitiveTopology);
    count_calls<10>(vkCount10_name, vkCmdSetPrimitiveRestartEnable);
    count_calls<11>(vkCount11_name, vkCmdSetCullMode);
    count_calls<12>(vkCount12_name, vkCmdSetFrontFace);
    count_calls<13>(vkCount13_name, vkCmdSetDepthTestEnable);
    count_calls<14>(vkCount14_name, vkCmdSetDepthWriteEnable);
    count_calls<15>(vkCount15_name, vkCmdSetDepthCompareOp);
    count_calls<16>(vkCount16_name, vkCmdSetDepthBoundsTestEnable);
    count_calls<17>(vkCount17_name, vkCmdSetDepthBounds);
    count_calls<18>(vkCount18_name, vkCmdSetDepthBiasEnable);
    count_calls<19>(vkCount19_name, vkCmdSetDepthBias);
    count_calls<20>(vkCount20_name, vkCmdSetStencilTestEnable);
    count_calls<21>(vkCount21_name, vkCmdSetStencilOp);
    count_calls<22>(vkCount22_name, vkCmdSetStencilCompareMask);
    count_calls<23>(vkCount23_name, vkCmdSetStencilWriteMask);
    count_calls<24>(vkCount24_name, vkCmdSetStencilReference);
    count_calls<25>(vkCount25_name, vkCmdBeginRendering);
    count_calls<26>(vkCount26_name, vkCmdEndRendering);
    count_calls<27>(vkCount27_name, vkCmdPipelineBarrier2);
    count_calls<28>(vkCount28_name, vkCmdCopyBuffer);
    count_calls<29>(vkCount29_name, vkCmdCopyBufferToImage);
    count_calls<30>(vkCount30_name, vkCmdCopyImage);
    count_calls<31>(vkCount31_name, vkCmdCopyImageToBuffer);
    count_calls<32>(vkCount32_name, vkCmdClearAttachments);
    count_calls<33>(vkCount33_name, vkUpdateDescriptorSets);
    count_calls<34>(vkCount34_name, vkAllocateDescriptorSets);
}

bool parts_timed() {
    static const bool timed = std::getenv("RR7_FRAME_TIMES") != nullptr;
    return timed;
}
// Whether anything will read the draws' own times and counts (a development aid's report): a timed run (RR7_SECONDS), frame
// times or a trace. A player's game reads the clock for none of its draws, four times each before, and gives the GPU no
// timestamps to write (each waited for everything before it).
bool draws_timed() {
    static const bool timed = parts_timed() || std::getenv("RR7_SECONDS") || std::getenv("RR7_TRACE");
    return timed;
}
// What the times of the draw now begun, step by step, count for: 0, they aren't taken; 1, a trace's, of every draw; 8, of a draw
// in eight picked at random (a fixed eighth would be the same few draws of every frame), for the seven left alone. Every step
// of every draw read the clock some twenty times a draw, and a race's report of 2.7 ms a flip held a fifth of a
// millisecond and more of that. (A draw's time as a whole is taken for each.)
constexpr uint32_t kTimedDraws = 8;
uint32_t step_weight() {
    if (!draws_timed()) return 0;
    static const bool every = std::getenv("RR7_TRACE") != nullptr;
    if (every) return 1;
    static uint32_t random = 1;  // (the RSX's thread's alone)
    random ^= random << 13, random ^= random >> 17, random ^= random << 5;
    return random % kTimedDraws ? 0 : kTimedDraws;
}
Clock::time_point timed_now() { return draws_timed() ? Clock::now() : Clock::time_point{}; }
thread_local bool t_rsx_thread = false;  // (renderer_on_rsx_thread)
// What the RSX's command now is, for the log line of a new surface read in from guest memory (RR7_FRAME_TIMES).
const char* g_first_use = "a draw";
char g_first_use_text[160];
std::mutex g_flush_reasons_mutex;
std::map<std::string, uint64_t, std::less<>> g_flush_reasons;  // flushes with work in them, by what asked for them (found without a string made)
uint64_t since(Clock::time_point t) { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }
uint64_t timed_since(Clock::time_point t) { return draws_timed() ? since(t) : 0; }  // (since a timed_now)

// g_pending_mutex (above, with the textures' watch) is held while the GPU may write the pending surfaces' staging buffers
// (a flush's submission to its fence) and while one is written back, on whichever thread touched it.
thread_local bool t_holding_pending = false;  // (a fault on a pending page with the lock held would never be resolved)
// Whether write-back waits to be touched: decided at the first flush, by when the game runs and faults reach
// renderer_fault.
bool lazy_writeback() {
    static const bool lazy = faults_handled() && !std::getenv("RR7_EAGER_WRITEBACK");
    return lazy;
}
// ---- The graphics device lost ----
//
// What draws (the RSX's thread, or its two) goes in by on_card and comes out as it is done: while the device is lost it waits
// at the door, wherever in a frame it is, until the window's thread has let go of the Renderer whole (renderer_let_go, with
// nobody inside) and made another (renderer_start). The call that found the loss is given up, and so is what was drawn
// and not yet in guest memory. Threads that only touch guest memory wait for nothing: write_back_pages.
std::atomic<int> g_inside{0};
std::atomic<bool> g_low_memory{false};  // (renderer_low_memory)
constexpr uint32_t kRunsBackFlushes = 1024;  // (Renderer::runs_back)
thread_local bool t_inside = false;
std::atomic<uint32_t> g_let_go{0};  // Renderers let go of
uint32_t g_kept_of = 0;             // ...when renderer_kept_indices last gave a draw a list, which is one's own
struct Carried {
    uint64_t flushes = 0, reads = 0, textures_written = 0;  // (what outlives a Renderer is compared with these: they go on)
} g_carried;
bool g_ever_started = false;
void reset_records();  // (the frames kept for interpolation)
void go_in() {
    for (;;) {
        g_inside.fetch_add(1);
        if (!host::device_lost()) break;
        g_inside.fetch_sub(1);
        while (host::device_lost()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    t_inside = true;
}
// Log which work discovered the lost device. Earlier submissions may still be the cause.
void renderer_submit(Renderer& r, const VkSubmitInfo& submit, VkFence fence, const char* work,
                     const std::function<void()>& give_back = {}) {
    try {
        host::queue_submit(*r.gpu, submit, fence, give_back);
    } catch (const host::DeviceLost&) {
        qilin::rt::log("renderer: device loss reported submitting %s (batch %llu, command buffers %u, "
                       "copied render targets %s, copied reflection faces %s)",
                       work, static_cast<unsigned long long>(g_stats.flushes.load(std::memory_order_relaxed)), submit.commandBufferCount,
                       r.copy_sampled_surfaces ? "on" : "off", r.copy_reflection_cubes ? "on" : "off");
        throw;
    }
}
void go_out() {
    t_inside = false;
    g_inside.fetch_sub(1);
}
template <typename F>
void on_card(F&& use) {
    if (t_inside) return use();
    struct In {
        In() { go_in(); }
        ~In() { go_out(); }
    } in;
    try {
        use();
    } catch (const host::DeviceLost&) {
        t_holding_pending = false;
    }
}
// The pipeline cache's counts, from any thread: none while there is no Renderer (nobody waits for them).
PipelineCache::Counts pipeline_counts();

std::mutex g_present_mutex;
std::mutex g_frames_mutex;  // (renderer_frames_mutex)
std::function<void(const Frame&)> g_present;

// The Vulkan format a colour surface of the RSX's is drawn in, and how many bytes a pixel has in guest memory.
VkFormat surface_format(uint32_t format, uint32_t& bytes) {
    switch (format) {
    case 8: bytes = 4; return VK_FORMAT_R8G8B8A8_UNORM;   // A8R8G8B8
    case 13: bytes = 4; return VK_FORMAT_R32_SFLOAT;      // F_X32
    default: leave_out("a colour surface of format %u, which the renderer doesn't draw yet", format);
    }
}

// Whether two programs' microcode is the same but for the inline constants (whose places `s` lists, in order).
bool same_program(std::span<const uint8_t> a, std::span<const uint8_t> b, const qilin::rt::TranslatedShader& s) {
    if (a.size() != b.size()) return false;
    size_t from = 0;
    for (size_t i = 0; i < s.constant_slot_count; ++i) {
        const size_t slot = s.constant_slots[i];
        if (slot < from || slot + 16 > a.size()) return false;  // (not in order: taken as different, and keyed afresh)
        if (std::memcmp(a.data() + from, b.data() + from, slot - from) != 0) return false;
        from = slot + 16;
    }
    return std::memcmp(a.data() + from, b.data() + from, a.size() - from) == 0;
}

const qilin::rt::TranslatedShader& find_shader_keyed(const std::vector<uint8_t>& microcode, bool vertex);

// A draw's program. The game draws thousands of times a frame with a few programs, changing only a fragment program's
// constants between draws: the last eight are compared first, constants left out, before the key is worked out.
const qilin::rt::TranslatedShader& find_shader(const std::vector<uint8_t>& microcode, bool vertex) {
    auto& recent = g_renderer->recent_shaders[vertex];
    const auto promote = [&](auto at) {
        auto entry = std::move(*at);
        std::move_backward(recent.begin(), at, at + 1);
        recent.front() = std::move(entry);
    };
    if (const auto* const first = recent.front().shader) {
        if (same_program(microcode, recent.front().microcode, *first)) return *first;
        for (auto at = recent.begin() + 1; at != recent.end() && at->shader; ++at)
            if (same_program(microcode, at->microcode, *at->shader)) {
                promote(at);
                return *recent.front().shader;
            }
    }
    const qilin::rt::TranslatedShader& found = find_shader_keyed(microcode, vertex);
    recent.back().microcode.assign(microcode.begin(), microcode.end());
    recent.back().shader = &found;
    promote(recent.end() - 1);
    return found;
}

const qilin::rt::TranslatedShader& vertex_shader(const Draw& d) {
    Renderer& r = *g_renderer;
    if (d.vertex_program != r.last_vertex_program) {
        Renderer::VertexProgram& program = r.vertex_programs[d.vertex_program];
        if (!program.shader) {
            program.shader = &find_shader(*d.vertex_program, true);
            const auto [read, added] = r.constants_read.try_emplace(program.shader);
            if (added) read->second = constants_read_by(*d.vertex_program, *program.shader);
            program.read = &read->second;  // (a map's entries stay where they are)
        }
        r.last_vertex_shader = program.shader, r.last_constants_read = program.read;
        r.last_vertex_program = d.vertex_program;
    }
    return *r.last_vertex_shader;
}

// The program whose key (shaders.hpp: its microcode's hash, the inline constants left out) the microcode's is.
const qilin::rt::TranslatedShader& find_shader_keyed(const std::vector<uint8_t>& microcode, bool vertex) {
    const uint64_t key = shader_program_key(microcode, vertex);
    const auto it = g_renderer->shaders.find(key);
    static bool any_known = false;
    if (it == g_renderer->shaders.end() || it->second->vertex != vertex) {
        constexpr const char* kUnknown = "the game draws with a %s program (key %016llx, %zu bytes) that is not among the %zu translated: every program must be known when the game is built";
        // (Not even the first: the game was built with another one's programs, and every draw left out would be a black picture.)
        if (!any_known) fatal(kUnknown, vertex ? "vertex" : "fragment", static_cast<unsigned long long>(key), microcode.size(), qilin::rt::kTranslatedShaderCount);
        leave_out(kUnknown, vertex ? "vertex" : "fragment", static_cast<unsigned long long>(key), microcode.size(), qilin::rt::kTranslatedShaderCount);
    }
    any_known = true;
    return *it->second;
}

// A draw's fragment program where it lies in guest memory (Draw::fragment_address), and `bytes` set to where its bytes are.
// The game keeps a program where it is and changes only its constants, so the program found at an address before is
// compared with what is there now, the constants left out: neither its length worked out nor its bytes copied again. (The
// comparison takes in the bit that marks the end, so a program that is the same is as long.)
const qilin::rt::TranslatedShader& placed_fragment_shader(const Draw& d, const uint8_t*& bytes) {
    const uint8_t* const memory = guest_memory();
    bytes = memory + d.fragment_address;
    Renderer::PlacedProgram& placed = g_renderer->placed_programs[(d.fragment_address >> 4) * 0x9e3779b1u >> 22];
    static_assert(kPlacedPrograms == size_t{1} << 10);
    if (placed.program.shader && placed.address == d.fragment_address &&
        same_program({bytes, placed.program.microcode.size()}, placed.program.microcode, *placed.program.shader))
        return *placed.program.shader;
    placed.program.shader = nullptr;
    placed.program.microcode.assign(bytes, bytes + fragment_program_length(memory, d.fragment_address, d.at));
    const auto& shader = find_shader(placed.program.microcode, false);
    placed.address = d.fragment_address, placed.program.shader = &shader;
    return shader;
}

// `textures`: the draw's units as the program samples them (texture_forms.hpp): its own, or `flat` with some changed to 2D.
const qilin::rt::TranslatedShader& fragment_shader(const Draw& d, const uint8_t*& bytes, const TextureUnits*& textures, TextureUnits& flat) {
    bytes = d.fragment_program.data();
    const auto& shader = d.fragment_program.empty() ? placed_fragment_shader(d, bytes) : find_shader(d.fragment_program, false);
    textures = &d.textures;
    uint32_t cubes = 0;
    for (uint32_t units = shader.textures; units; units &= units - 1) {
        const auto unit = static_cast<unsigned>(std::countr_zero(units));
        const TextureUnit& texture = d.textures[unit];
        if (!texture.enabled()) leave_out("the fragment program at %08x samples texture %u, which is not enabled", shader.address, unit);
        cubes |= uint32_t{texture.cube()} << unit;
    }
    if (cubes == shader.cube_textures) return shader;
    const auto& shaders = g_renderer->shaders;
    const auto form = [&](uint32_t wanted) -> const qilin::rt::TranslatedShader* {
        const auto it = shaders.find(qilin::rt::fragment_texture_key(shader.key, wanted));
        return it != shaders.end() && it->second->texture_source_key == shader.key && it->second->cube_textures == wanted ? it->second : nullptr;
    };
    const auto taken = texture_form(shader.textures, shader.cube_textures, cubes, [&](uint32_t wanted) { return form(wanted) != nullptr; });
    if (!taken) leave_out("the fragment program at %08x has no form for bound cube texture mask %#x (Cg mask %#x)", shader.address, cubes, shader.cube_textures);
    if (const uint32_t changed = cubes & ~*taken) {
        static std::set<std::pair<uint32_t, uint32_t>> said;
        if (said.size() < 100 && said.emplace(shader.address, cubes).second)
            qilin::rt::log("renderer: the fragment program at %08x has no form for cube maps in units %#x (compiled for %#x): it samples one face in units %#x",
                           shader.address, cubes, shader.cube_textures, changed);
        flat = d.textures;
        for (uint32_t units = changed; units; units &= units - 1) flat[static_cast<size_t>(std::countr_zero(units))].format &= ~4u;
        textures = &flat;
    }
    return *taken == shader.cube_textures ? shader : *form(*taken);
}

// The textures a draw samples are such as the renderer takes, looked at before anything of the draw is done: their fields, and
// not again for fields seen before.
void check_textures(const TextureUnits& textures, uint32_t units) {
    static std::array<TextureUnit, 1024> checked{};  // (all zero: a unit that isn't enabled)
    static_assert(std::has_unique_object_representations_v<TextureUnit>);
    for (; units; units &= units - 1) {
        const auto u = static_cast<unsigned>(std::countr_zero(units));
        const TextureUnit& t = textures[u];
        TextureUnit& seen = checked[((t.address >> 7) ^ t.format * 0x9e3779b1u ^ t.rect ^ u) * 0x9e3779b1u >> 22];
        if (std::memcmp(&seen, &t, sizeof t) == 0) continue;
        if (const auto extent = texture_extent(t); !extent)
            leave_out("texture %u (at %08x, format %08x): %s, which the renderer doesn't take yet", u, t.address, t.format, extent.error().c_str());
        else if (!rsx_can_read(t.address, *extent))
            leave_out("texture %u (at %08x, format %08x, %ux%u) runs off the end of the memory the RSX has", u, t.address, t.format, t.rect >> 16, t.rect & 0xffff);
        if (const auto layout = texture_layout(t); !layout)
            leave_out("texture %u (at %08x, format %08x): %s, which the renderer doesn't take yet", u, t.address, t.format, layout.error().c_str());
        if (const auto fields = decode_sampler(t); !fields) leave_out("texture %u: %s, which the renderer doesn't take yet", u, fields.error().c_str());
        seen = t;
    }
}

// The vertices a draw reads are such as the renderer takes and lie in the RSX's memory, likewise looked at first. (An index
// out of its place names millions of vertices, or some past the end of memory: the RSX fetches that one from nowhere, and
// here it ended the game, or asked the computer for gigabytes.)
void check_vertices(const Draw& d, uint32_t attributes) {
    constexpr uint64_t kMostBytes = uint64_t{512} << 20;  // (the most of a race's draws take is a few megabytes)
    if (d.count > kMostBytes / 256 && uint64_t{d.count} * 16 * static_cast<uint32_t>(std::popcount(attributes)) > kMostBytes)
        leave_out("a draw of %u vertices from %u", d.count, d.first);
    if (!d.count) return;
    // (All at once first, as this runs for every draw: from the lowest array's start to past the highest's last vertex, each as
    // far apart as the widest. Nearly every draw's are well inside.)
    static struct {
        uint64_t version = 0;  // (of the formats looked at last: DrawFormats)
        uint32_t attributes = 0, stride = 0;
        bool taken = false;
    } formats;
    if (!d.formats_version || formats.version != d.formats_version || formats.attributes != attributes) {
        formats = {d.formats_version, attributes, 0, true};
        for (uint32_t left = attributes; left; left &= left - 1) {
            const uint32_t format = d.attribute_format[static_cast<size_t>(std::countr_zero(left))];
            formats.taken &= decodable_attribute(format), formats.stride = std::max(formats.stride, (format >> 8) & 0xff);
        }
    }
    if (formats.taken && d.vertices_lowest <= d.vertices_highest && (d.vertices_lowest >= kRsxLocal || d.vertices_highest < kRsxLocal) &&
        rsx_has(d.vertices_lowest, d.vertices_highest - d.vertices_lowest + (uint64_t{d.first} + d.count) * formats.stride + 16))
        return;
    for (; attributes; attributes &= attributes - 1) {
        const auto a = static_cast<size_t>(std::countr_zero(attributes));
        const uint32_t format = d.attribute_format[a], stride = (format >> 8) & 0xff;
        if (!((format >> 4) & 0xf)) continue;  // (no array)
        if (!decodable_attribute(format)) leave_out("a vertex attribute of type %u and size %u, which the renderer doesn't take", format & 0xf, (format >> 4) & 0xf);
        const uint64_t from = uint64_t{d.attribute_address[a]} + uint64_t{d.first} * stride, bytes = vertex_source_span(format, stride, d.count);
        if (from + bytes > (uint64_t{1} << 32) || !rsx_can_read(static_cast<uint32_t>(from), bytes))
            leave_out("vertex attribute %u: %u vertices from %u at %08x, %u bytes apart, run off the end of the memory the RSX has", static_cast<unsigned>(a), d.count, d.first,
                      d.attribute_address[a], stride);
    }
}

// A texture's image: 2D, or a cube map's six layers with a cube view (which the host layer doesn't make); its memory from
// the pool (`slot` says where).
// The image format a texture's texels are uploaded in (textures.hpp: TexelForm). (UNORM throughout: the RSX's texture gamma,
// the wrap word's bits 20 to 23, stops the game in decode_sampler, so no texture is sampled as sRGB.)
VkFormat texel_format(const TextureLayout& t) {
    switch (t.form) {
    case TexelForm::float32: return VK_FORMAT_R32_SFLOAT;
    case TexelForm::r8: return VK_FORMAT_R8_UNORM;
    case TexelForm::bc1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  // (DXT1's 1-bit alpha: its fourth colour transparent black)
    case TexelForm::bc2: return VK_FORMAT_BC2_UNORM_BLOCK;
    case TexelForm::bc3: return VK_FORMAT_BC3_UNORM_BLOCK;
    // (A8R8G8B8's bytes as they are: B8G8R8A8 rather than R8G8B8A8, so that an image of the one form is never taken for the
    // other's, as a texture copied from a surface is RGBA8.)
    case TexelForm::argb8: return VK_FORMAT_B8G8R8A8_UNORM;
    case TexelForm::rgba8: break;
    }
    return VK_FORMAT_R8G8B8A8_UNORM;
}

// The textures no batch has had for long (none in flight has), the longest unused first, let go of until the cache is down by
// `over_number` of them and by `over_bytes`, at most `most`: their images to be destroyed (evicted_images), and the kept sets that
// held them freed. How many.
size_t let_go_of_unused_textures(Renderer& r, size_t over_number, uint64_t over_bytes, size_t most) {
    using Entry = std::pair<uint64_t, decltype(r.textures)::iterator>;  // (batches unused, the texture)
    static std::vector<Entry> unused;  // (kept between: the RSX's thread)
    unused.clear();
    for (auto it = r.textures.begin(); it != r.textures.end(); ++it)
        if (r.flushes - it->second.used > kLongUnused) unused.emplace_back(r.flushes - it->second.used, it);  // (unsigned: never used counts as long unused)
    const size_t looked = std::min(unused.size(), most);
    std::ranges::partial_sort(unused, unused.begin() + static_cast<std::ptrdiff_t>(looked), std::ranges::greater{}, &Entry::first);
    static std::vector<UnusedTexture> longest;
    longest.clear();
    for (size_t i = 0; i < looked; ++i) longest.push_back({unused[i].first, unused[i].second->second.slot.bytes});
    const size_t n = textures_to_let_go(longest, over_number, over_bytes);
    static std::vector<VkImageView> gone;
    gone.clear();
    for (size_t i = 0; i < n; ++i) {
        CachedTexture& t = unused[i].second->second;
        unwatch(t, false);
        if (t.image.view) gone.push_back(t.image.view);
        r.evicted_images.push_back({std::move(t.image), t.slot});
        r.textures.erase(unused[i].second);  // (the others' iterators stay good)
    }
    if (!n) return 0;
    r.last_textures = {};
    // (The kept texture sets that held them go too: unbound as long, so in no batch in flight.)
    std::ranges::sort(gone);
    if (!gone.empty())
        std::erase_if(r.lasting_sets, [&](const auto& entry) {
            const TextureSetKey& k = entry.first;
            for (uint32_t i = 0; i < k.count; ++i)
                if (std::ranges::binary_search(gone, k.views[i])) {
                    vkFreeDescriptorSets(r.gpu->device, r.lasting_pool, 1, &entry.second.set);
                    return true;
                }
            return false;
        });
    g_stats.evicted += n;
    return n;
}

// The images of textures let go, at most `most` of them, destroyed and their places free again.
void destroy_evicted(Renderer& r, size_t most) {
    for (; most && !r.evicted_images.empty(); --most) {
        Renderer::EvictedImage& e = r.evicted_images.back();
        e.image.destroy(*r.gpu);  // (its memory, if a block's, isn't the image's to free)
        r.texture_pool.release(e.slot);
        r.evicted_images.pop_back();
    }
}

// Whether a texture pack's picture, read by now, goes up in this frame.
bool pack_room(Renderer& r, const PackName& name) { return r.pack_room.holds(r.flips, r.packs.ready_bytes(name)); }
static_assert(PackRoom::kMost <= TexturePacks::kLeastHeld);  // (a draw's pictures are all still held as they are copied)
bool pack_ready(Renderer& r, const PackName& name) { return r.packs.ready(name) && pack_room(r, name); }

// The pictures for a blit in these steps, there or made now (those too small let go of once no batch in flight uses them).
bool blit_by_halves(Renderer& r, const HalfSteps& steps, BlitDown& through) {
    return through.ready(*r.gpu, steps, [&](const host::Image& small) { r.retired_textures.push_back({small, {}, {}, r.flushes}); });
}

// The pools' blocks nothing is in, let go where memory is short (the RSX's thread only).
// (`textures`: those long unused too, all of them: something else needs the memory now.)
void let_go_of_empty_blocks(Renderer& r) {
    r.vertex_keep.let_go(*r.gpu);
    r.texture_pool.let_go(*r.gpu);
    r.surface_pool.let_go(*r.gpu);
}
void let_go_of_spares(Renderer& r, bool textures = false) {
    if (textures) let_go_of_unused_textures(r, SIZE_MAX, UINT64_MAX, SIZE_MAX);
    destroy_evicted(r, SIZE_MAX);
    let_go_of_empty_blocks(r);
}

host::Image texture_image(Renderer& r, const TextureLayout& t, TexturePool::Slot& slot) {
    const host::Gpu& gpu = *r.gpu;
    host::Image im;
    im.format = texel_format(t);
    im.width = t.width, im.height = t.height, im.levels = t.levels;
    const bool cube = t.faces == 6;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.flags = cube ? VkImageCreateFlags{VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT} : VkImageCreateFlags{0};
    ici.imageType = VK_IMAGE_TYPE_2D, ici.format = im.format, ici.extent = {t.width, t.height, 1};
    ici.mipLevels = t.levels, ici.arrayLayers = cube ? 6u : 1u, ici.samples = VK_SAMPLE_COUNT_1_BIT, ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    host::check(vkCreateImage(gpu.device, &ici, nullptr, &im.image), "vkCreateImage");
    slot = r.texture_pool.bind(gpu, im.image, im.memory, [&r] { let_go_of_spares(r, true); });
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = im.image, vci.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, vci.format = im.format;
    if (t.float32) {
        // X32_FLOAT supplies the same scalar to every RSX input channel; zero/one selectors still apply.
        const auto channel = [](uint8_t pick) { return pick < 4 ? VK_COMPONENT_SWIZZLE_R : pick == 4 ? VK_COMPONENT_SWIZZLE_ZERO : VK_COMPONENT_SWIZZLE_ONE; };
        vci.components = {channel(t.pick[0]), channel(t.pick[1]), channel(t.pick[2]), channel(t.pick[3])};
    } else if (t.native()) {
        // The channel remap, which the RGBA8 decode applies to the texels, is the view's.
        static constexpr VkComponentSwizzle kSwizzles[6] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                                                            VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
        const std::array<uint8_t, 4> c = texture_components(t);
        vci.components = {kSwizzles[c[0]], kSwizzles[c[1]], kSwizzles[c[2]], kSwizzles[c[3]]};
    }
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, t.levels, 0, cube ? 6u : 1u};
    host::check(vkCreateImageView(gpu.device, &vci, nullptr, &im.view), "vkCreateImageView");
    return im;
}

// ---- barriers ----
// The renderer's images are used in few ways, each in a layout of its own: drawn to, copied from or to, or sampled by a
// fragment program (nothing samples in a vertex program: the set layout's stages). So a barrier names the stages of the use
// before and the use after, not all of the GPU's (host::transition's, which held every later draw's vertices back until every
// earlier pixel was done: on a tiler, whose vertices of one rendering instance otherwise run beside the pixels of the one
// before, and between a flush's batch and the next). FSR 3's passes, compute, keep host::transition: it covers these.
struct Use {
    VkPipelineStageFlags2 stages;
    VkAccessFlags2 reads, writes;
};
constexpr VkPipelineStageFlags2 kDepthStages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr Use use_of(VkImageLayout layout) {
    switch (layout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return {kDepthStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0};
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, 0};
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_ACCESS_2_TRANSFER_WRITE_BIT};
    default: return {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT};
    }
}
// From `from` to `to`, every level and layer. `was`: the layout the image was last used in, where its contents aren't wanted
// (`from` VK_IMAGE_LAYOUT_UNDEFINED): what the barrier waits for all the same.
// (Or of one layer, `layer`.)
constexpr uint32_t kEveryLayer = UINT32_MAX;
VkImageMemoryBarrier2 image_barrier(VkImage image, VkImageLayout from, VkImageLayout to, VkImageLayout was, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                                    uint32_t layer = kEveryLayer) {
    const Use before = use_of(was), after = use_of(to);
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = before.stages, b.srcAccessMask = before.writes;
    b.dstStageMask = after.stages, b.dstAccessMask = after.reads | after.writes;
    b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (layer != kEveryLayer) b.subresourceRange.baseArrayLayer = layer, b.subresourceRange.layerCount = 1;
    return b;
}
void image_barriers(VkCommandBuffer cmd, std::span<const VkImageMemoryBarrier2> barriers) {
    if (barriers.empty()) return;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size()), dep.pImageMemoryBarriers = barriers.data();
    vkCmdPipelineBarrier2(cmd, &dep);
}
// Barriers gathered to be given in one call. (Those of one call are in no order among themselves: one of an image, or a layer,
// that already has one here is given after it, in a call of its own.)
class Barriers {
public:
    explicit Barriers(VkCommandBuffer cmd) : cmd_(cmd) {}
    void add(VkImage image, VkImageLayout from, VkImageLayout to, VkImageLayout was, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
             uint32_t layer = kEveryLayer) {
        const auto same = [&](const VkImageMemoryBarrier2& b) {
            return b.image == image && (layer == kEveryLayer || b.subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS || b.subresourceRange.baseArrayLayer == layer);
        };
        if (count_ == list_.size() || std::any_of(list_.begin(), list_.begin() + static_cast<ptrdiff_t>(count_), same)) give();
        list_[count_++] = image_barrier(image, from, to, was, aspect, layer);
    }
    void add(VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) { add(image, from, to, from, aspect); }
    void give() {
        image_barriers(cmd_, std::span<const VkImageMemoryBarrier2>(list_.data(), count_));
        count_ = 0;
    }

private:
    VkCommandBuffer cmd_;
    size_t count_ = 0;
    std::array<VkImageMemoryBarrier2, 16> list_;
};

}  // namespace

std::string renderer_vulkan_calls(double flips) {
    std::vector<std::pair<uint64_t, const char*>> seen;
    for (size_t i = 0; i < kCountedCalls; ++i)
        if (const uint64_t n = g_vk_calls[i].exchange(0, std::memory_order_relaxed)) seen.push_back({n, g_vk_call_names[i]});
    std::ranges::sort(seen, std::greater{});
    std::string out;
    for (const auto& [n, name] : seen) {
        char item[96];
        std::snprintf(item, sizeof item, "%s%s %.0f", out.empty() ? "" : ", ", name, static_cast<double>(n) / flips);
        out += item;
    }
    if (out.empty()) return "none counted (RR7_FRAME_TIMES counts them)";
    const auto each = [&](std::atomic<uint64_t>& n) { return static_cast<double>(n.exchange(0, std::memory_order_relaxed)) / flips; };
    char more[640];
    const double unstored = each(g_frame_counts.unstored), again = each(g_frame_counts.passes_again);
    const double states = each(g_frame_counts.state_same), textures = each(g_frame_counts.textures_same);
    const double written = each(g_frame_counts.constants_written), same = each(g_frame_counts.constants_same), earlier = each(g_frame_counts.constants_earlier);
    const double sampled = each(g_frame_counts.sampled), copied = each(g_frame_counts.copied);
    std::snprintf(more, sizeof more, "; the state of %.1f draws and the textures of %.1f were the draw before's; vertex constants changed before %.1f draws, %.1f of them reading none that did, and %.1f blocks made again; "
                  "textures that are a surface: %.1f sampled as they are, %.1f copied; attachments not stored, as nothing wrote them: %.1f (%.2f rendering instances begun again as something did)", states, textures, written, same, earlier, sampled, copied, unstored, again);
    out += more;
    // (Why the copied ones were, only the reasons there were.)
    std::string why;
    for (size_t i = 0; i < kCopyReasons; ++i) {
        const double n = each(g_frame_counts.copied_why[i]), bytes = each(g_frame_counts.copied_bytes[i]);
        if (n <= 0) continue;
        std::snprintf(more, sizeof more, "%s%s %.1f (%.2f MB)", why.empty() ? "" : ", ", kCopyReasonNames[i], n, bytes / 1048576.0);
        why += more;
    }
    if (const double repeated = each(g_frame_counts.copied_again); !why.empty()) {
        std::snprintf(more, sizeof more, "; %.1f of them copied before in the same batch", repeated);
        out += "; copied because of: " + why + more;
    }
    const double copy = each(g_frame_counts.split[0]), upload = each(g_frame_counts.split[1]), ready = each(g_frame_counts.split[2]);
    std::snprintf(more, sizeof more, "; rendering instances ended and begun again on the same surfaces: %.1f to copy a surface, %.1f to upload a texture, %.1f to make a surface ready to be sampled",
                  copy, upload, ready);
    return out + more;
}

std::atomic<uint32_t> g_anisotropy{1};  // renderer_set_anisotropy
std::atomic<double> g_interpolation_hz{0.0};  // renderer_set_interpolation
// The graphics driver stopped again and again (host::Gpu::care 2): what is drawn is the least there is, whatever the settings say. The
// render resolution alone went down, and the pictures between, FSR 3's compute work, the wide picture and the sharper filtering went on,
// each a load of its own on a driver at its end.
std::atomic<bool> g_careful{false};
static double interpolation_hz() { return g_careful.load(std::memory_order_relaxed) ? 0.0 : g_interpolation_hz.load(std::memory_order_relaxed); }
// The same for what is drawn: none where there is no memory for them, so no draw is recorded for them either, and the index lists are kept.
static double between_hz(const Renderer& r) { return r.no_between ? 0.0 : interpolation_hz(); }
std::atomic<uint32_t> g_render_scale{1};  // renderer_set_render_scale
std::atomic<uint32_t> g_scale_now{1};     // ...and as it is drawn (Renderer::scale, for any thread)
std::atomic<float> g_wide_now{1.0f};       // the width as it is drawn (Renderer::wide, for any thread)
std::atomic<uint32_t> g_scale_lowered{0};  // renderer_take_lowered_scale
std::atomic<bool> g_width_lowered{false};  // renderer_take_lowered_width
std::atomic<bool> g_fsr3_given_up{false};  // renderer_take_fsr3_given_up
std::atomic<bool> g_original_display{false};
void renderer_set_copy_surfaces(bool copy) {
    if (g_renderer) g_renderer->copy_sampled_surfaces = copy;
}
void renderer_set_texture_packs(const std::filesystem::path& load, const std::filesystem::path& dump) {
    if (g_renderer) g_renderer->packs.configure(load, dump);
}
void renderer_reload_texture_packs() {
    if (g_renderer) g_renderer->packs.reload();
}
void renderer_set_render_scale(uint32_t scale) { g_render_scale.store(std::clamp<uint32_t>(scale, 1, 4), std::memory_order_relaxed); }
uint32_t renderer_render_scale() { return g_scale_now.load(std::memory_order_relaxed); }
float renderer_widescreen() { return g_wide_now.load(std::memory_order_relaxed); }
constexpr uint64_t kFsr3FrameGeneration = uint64_t{1} << 63;
constexpr uint64_t kFsr3RatioMask = 0x7fffffff00000000ull;
constexpr uint64_t fsr3_options(float ratio, float sharpness, bool frame_generation) {
    // The clamped ratio is nonnegative. Its sign bit has room for frame generation, keeping all three settings atomic.
    ratio = ratio > 0.0f ? std::clamp(ratio, 1.0f, 2.0f) : 0.0f;
    sharpness = std::clamp(sharpness, 0.0f, 1.0f);
    return (uint64_t{std::bit_cast<uint32_t>(ratio)} << 32) | std::bit_cast<uint32_t>(sharpness) |
           (frame_generation ? kFsr3FrameGeneration : 0);
}
std::atomic<uint32_t> g_scale_refused{0};  // renderer_take_refused_scale
std::atomic<uint32_t> g_scale_answered{0};  // the render resolution asked for that g_scale_now is the answer to
std::atomic<bool> g_scale_again{false};     // renderer_try_scale_again
void renderer_try_scale_again() { g_scale_again.store(true, std::memory_order_relaxed); }
std::atomic<uint8_t> g_between_expected{0};
void renderer_expect_interpolation(double hz) { g_between_expected.store(hz > 60.5 ? static_cast<uint8_t>(InterpolationCadence::pictures(hz)) : uint8_t{0}, std::memory_order_relaxed); }
std::atomic<bool> g_in_front{true};
void renderer_set_in_front(bool in_front) { g_in_front.store(in_front, std::memory_order_relaxed); }
std::atomic<uint64_t> g_fsr3_options{fsr3_options(0.0f, 0.8f, false)};
static uint64_t fsr3_options_now() { return g_careful.load(std::memory_order_relaxed) ? fsr3_options(0.0f, 0.8f, false) : g_fsr3_options.load(std::memory_order_relaxed); }
static PictureExtras picture_extras() {
    const uint64_t options = fsr3_options_now();
    const bool generated = (options & kFsr3RatioMask) && (options & kFsr3FrameGeneration);
    return {(options & kFsr3RatioMask) != 0, generated, generated ? uint8_t{0} : g_between_expected.load(std::memory_order_relaxed)};
}
// What this program holds of the graphics card's memory, and what it may (graphics_memory_of). RR7_GRAPHICS_MEMORY=<MB>: as a
// card with that much for the picture (a development aid).
static GraphicsMemory graphics_memory(const host::Gpu& gpu) {
    if (const char* asked = std::getenv("RR7_GRAPHICS_MEMORY"); asked && *asked) {
        const uint64_t may = std::strtoull(asked, nullptr, 10) << 20;
        return {may, g_renderer ? picture_bytes(g_scale_now.load(std::memory_order_relaxed), g_wide_now.load(std::memory_order_relaxed), g_renderer->extras) : 0, true};
    }
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 all{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    // (A query of the physical device: Vulkan allows it wherever the device lists the extension, enabled or not.)
    static const bool known = [&] {
        std::vector<VkExtensionProperties> have;
        uint32_t count = 0;
        if (!vkEnumerateDeviceExtensionProperties || vkEnumerateDeviceExtensionProperties(gpu.physical, nullptr, &count, nullptr) != VK_SUCCESS) return false;
        have.resize(count);
        if (vkEnumerateDeviceExtensionProperties(gpu.physical, nullptr, &count, have.data()) < VK_SUCCESS) return false;
        return std::any_of(have.begin(), have.end(), [](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0; });
    }();
    if (known) all.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(gpu.physical, &all);
    const VkPhysicalDeviceMemoryProperties& m = all.memoryProperties;
    std::array<MemoryHeap, VK_MAX_MEMORY_HEAPS> heaps{};
    for (uint32_t i = 0; i < m.memoryHeapCount; ++i)
        heaps[i] = {m.memoryHeaps[i].size, known ? budget.heapBudget[i] : 0, known ? budget.heapUsage[i] : 0, (m.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0};
    return graphics_memory_of(std::span<const MemoryHeap>(heaps.data(), m.memoryHeapCount), gpu.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
}
// The most times the game's resolution, up to `asked`, that the graphics memory holds with these. `now`: what is drawn now,
// whose memory is given back for it; a scale of 0, nothing yet.
static uint32_t scale_in_memory(const host::Gpu& gpu, uint32_t asked, float wide, const PictureExtras& extras, const PictureSize& now, const PictureExtras& extras_now) {
    return asked <= 1 ? asked : scale_that_fits(asked, wide, extras, now.scale ? picture_bytes(now.scale, now.wide, extras_now) : 0, graphics_memory(gpu), now.scale == 0);
}
uint32_t renderer_scale_for(uint32_t scale) {
    const Renderer* const r = g_renderer;
    if (!r) return scale;
    if (r->care > 1) return 1;
    // (The one asked for is drawn as it could be: no reckoning says it better.)
    if (scale == g_scale_answered.load(std::memory_order_relaxed)) return std::min(scale, renderer_render_scale());
    const PictureSize now{renderer_render_scale(), renderer_widescreen()};
    const uint32_t taken = fitting_picture(scale, now.wide, r->image_most).scale;
    if (taken <= now.scale) return taken;  // (it holds more than that already)
    // (The settings' menu asks for each step at every picture it draws.)
    static std::array<std::pair<Clock::time_point, uint32_t>, 5> known;
    auto& [at, most] = known[std::min<uint32_t>(taken, 4)];
    if (at == Clock::time_point{} || Clock::now() - at > std::chrono::seconds(1))
        at = Clock::now(), most = scale_in_memory(*r->gpu, taken, now.wide, picture_extras(), now, picture_extras());
    return std::min(taken, most);
}
static void say_scale_refused(const host::Gpu& gpu, uint32_t asked, uint32_t drawn) {
    const GraphicsMemory m = graphics_memory(gpu);
    qilin::rt::log("renderer: %ux the game's resolution isn't drawn: of the %llu MB of graphics memory this program may have, %llu are in use%s; %ux instead", asked,
                   static_cast<unsigned long long>(m.may >> 20), static_cast<unsigned long long>(m.used >> 20), m.told ? "" : " (not told by this driver)", drawn);
    g_scale_refused.store(drawn, std::memory_order_relaxed);
}
uint32_t renderer_take_refused_scale() { return g_scale_refused.exchange(0, std::memory_order_relaxed); }
bool renderer_take_fsr3_given_up() { return g_fsr3_given_up.exchange(false, std::memory_order_relaxed); }
bool renderer_take_lowered_width() { return g_width_lowered.exchange(false, std::memory_order_relaxed); }
uint32_t renderer_take_lowered_scale() { return g_scale_lowered.exchange(0, std::memory_order_relaxed); }
std::atomic<bool> g_motion_blur{true};
void renderer_set_motion_blur(bool on) { g_motion_blur.store(on, std::memory_order_relaxed); }
void renderer_set_original_display(bool original) { g_original_display.store(original, std::memory_order_relaxed); }
std::atomic<float> g_widescreen{1.0f};
std::atomic<uint64_t> g_display_size{0};
constexpr uint64_t display_size(uint32_t width, uint32_t height) { return (uint64_t{width} << 32) | height; }
bool is_display_size(const Surface& surface) {
    return g_display_size.load(std::memory_order_relaxed) == display_size(surface.width, surface.height);
}
bool fsr3_may_be_scene(const Surface& surface) {
    const uint64_t display = g_display_size.load(std::memory_order_relaxed);
    return may_be_scene(surface.width, surface.height, static_cast<uint32_t>(display >> 32), static_cast<uint32_t>(display));
}
void renderer_set_widescreen(float wide) { g_widescreen.store(std::clamp(wide, 1.0f, 4.0f), std::memory_order_relaxed); }
float renderer_widescreen_for(float wide) {
    const Renderer* const r = g_renderer;
    return r ? fitting_picture(1, std::clamp(wide, 1.0f, 4.0f), r->image_most).wide : wide;
}
void renderer_set_display_size(uint32_t width, uint32_t height) {
    g_display_size.store(display_size(width, height), std::memory_order_relaxed);
}
void renderer_set_interpolation(bool on, double refresh_hz) {
    g_interpolation_hz.store(on && std::isfinite(refresh_hz) ? std::clamp(refresh_hz, 0.0, 240.0) : 0.0, std::memory_order_relaxed);
}
void renderer_set_fsr3(float ratio, float sharpness, bool frame_generation) {
    const uint64_t options = fsr3_options(ratio, sharpness, frame_generation);
    if (g_fsr3_options.load(std::memory_order_relaxed) != options)
        g_fsr3_options.store(options, std::memory_order_relaxed);
}
// Insets in [0, 0.25] leave the two top bits free for the placement mode.
constexpr unsigned kHudModeShift = 62;
constexpr uint32_t kHudInsetMask = 0x3fffffffu;
std::atomic<uint64_t> g_hud_options{0};
void renderer_set_hud(unsigned mode, float inset_x, float inset_y) {
    const auto inset_bits = [](float value) { return std::bit_cast<uint32_t>(std::min(0.25f, std::max(0.0f, value))); };
    const uint64_t options = (uint64_t{std::min(mode, 2u)} << kHudModeShift) | (uint64_t{inset_bits(inset_x)} << 32) | inset_bits(inset_y);
    if (g_hud_options.load(std::memory_order_relaxed) != options)
        g_hud_options.store(options, std::memory_order_relaxed);
}

namespace {
// The HUD's groups (renderer_set_hud). A 2D draw's place on a display-sized surface, from its positions: the rectangle
// they span in the viewport's coordinates (-1 to 1 each way, y down); false where they can't be read (not floats, not the
// clip space `push` maps: the draw is left where it is).
bool hud_rect(const Draw& d, const std::array<float, 8>& push, HudRect& out, float furthest = 1.5f) {
    const uint32_t format = d.attribute_format[0], type = format & 0xf, size = (format >> 4) & 0xf, stride = (format >> 8) & 0xff;
    if (type != 2 || size < 2 || stride < 4 * size || d.count == 0 || d.count > 4096) return false;  // (2: 32-bit floats)
    const auto at = [](const uint8_t* p) {
        return std::bit_cast<float>(uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]});
    };
    out = {2.0f, -2.0f, 2.0f, -2.0f};
    const uint8_t* from = guest_memory() + d.attribute_address[0] + size_t{d.first} * stride;
    for (uint32_t i = 0; i < d.count; ++i, from += stride) {
        const float w = size == 4 ? at(from + 12) : 1.0f;
        if (!(std::fabs(w - 1.0f) < 1e-3f)) return false;
        const float x = at(from) * push[0] + push[2], y = at(from + 4) * push[1] + push[3];
        if (!(std::fabs(x) <= furthest && std::fabs(y) <= furthest)) return false;
        out.x0 = std::min(out.x0, x), out.x1 = std::max(out.x1, x), out.y0 = std::min(out.y0, y), out.y1 = std::max(out.y1, y);
    }
    return true;
}
// What a draw of three or four vertices spans as they stand in memory, for split_pass: how many there are, or 0 where that
// can't be one (more of them, drawn by indices, or no 32-bit floats with a w of 1).
uint32_t pass_box(const Draw& d, HudRect& out) {
    const uint32_t format = d.attribute_format[0], size = (format >> 4) & 0xf, stride = (format >> 8) & 0xff;
    if (d.indexed || (d.count != 3 && d.count != 4) || (format & 0xf) != 2 || size < 2 || stride < 4 * size) return 0;
    const std::array<float, 8> as_it_stands{1.0f, 1.0f, 0.0f, 0.0f};
    return hud_rect(d, as_it_stands, out, 3.01f) ? d.count : 0;
}
// What a flat draw's vertices span across and down, by their first two numbers, as they stand in memory: the other two can be anything
// (the nitrous' streaks have the noise's place there).
bool mesh_box(const Draw& d, HudRect& out) {
    const uint32_t format = d.attribute_format[0], stride = (format >> 8) & 0xff;
    if ((format & 0xf) != 2 || ((format >> 4) & 0xf) < 2 || stride < 8 || d.count < 3 || d.count > 4096) return false;  // (2: 32-bit floats)
    out = {2.0f, -2.0f, 2.0f, -2.0f};
    const uint8_t* from = guest_memory() + d.attribute_address[0] + size_t{d.first} * stride;
    for (uint32_t i = 0; i < d.count; ++i, from += stride) {
        const float x = std::bit_cast<float>(load_be32(from)), y = std::bit_cast<float>(load_be32(from + 4));
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        out.x0 = std::min(out.x0, x), out.x1 = std::max(out.x1, x), out.y0 = std::min(out.y0, y), out.y1 = std::max(out.y1, y);
    }
    return true;
}
// Whether a quad's texture can be made wider (smooth_along_rows), read from guest memory: asked of quads from
// side to side of a wider picture alone, one or two a frame, and looked at again every kShadeBatches batches.
bool plain_across(const Draw& d, const TextureUnit& t, uint64_t batch) {
    constexpr uint64_t kShadeBatches = 30;
    constexpr uint32_t kMostTexels = 1 << 16;
    const uint32_t format = d.attribute_format[8], stride = (format >> 8) & 0xff;
    if (d.indexed || d.count != 4 || (format & 0xff) != 0x22 || stride < 8 || t.cube() || (t.rect >> 16) * (t.rect & 0xffff) > kMostTexels) return false;
    const auto at = [](const uint8_t* p) {
        return std::bit_cast<float>(uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]});
    };
    std::array<float, 4> span{at(guest_memory() + d.attribute_address[8] + size_t{d.first} * stride), 0, at(guest_memory() + d.attribute_address[8] + size_t{d.first} * stride + 4), 0};
    span[1] = span[0], span[3] = span[2];
    for (uint32_t i = 1; i < 4; ++i) {
        const uint8_t* const p = guest_memory() + d.attribute_address[8] + size_t{d.first + i} * stride;
        const float u = at(p), v = at(p + 4);
        span[0] = std::min(span[0], u), span[1] = std::max(span[1], u), span[2] = std::min(span[2], v), span[3] = std::max(span[3], v);
    }
    struct Known {
        uint32_t address = 0, format = 0, rect = 0;
        std::array<float, 4> span{};
        uint64_t batch = 0;
        bool plain = false;
    };
    static std::array<Known, 8> known;  // (the RSX's thread's alone)
    static size_t next = 0;
    static std::vector<uint8_t> texels;
    Known* place = nullptr;
    for (Known& k : known)
        if (k.address == t.address && k.format == t.format && k.rect == t.rect && k.span == span) {
            if (batch - k.batch < kShadeBatches) return k.plain;
            place = &k;
        }
    if (!place) place = &known[next++ % known.size()];
    auto layout = texture_layout(t);
    bool plain = false;
    if (layout && layout->form == TexelForm::rgba8 && layout->faces == 1) {
        layout->levels = 1;
        texels.resize(layout->bytes);
        decode_texels(*layout, guest_memory(), texels.data());
        plain = smooth_along_rows(texels.data(), layout->width, layout->height, span[0], span[1], span[2], span[3]);
    }
    *place = {t.address, t.format, t.rect, span, batch, plain};
    return plain;
}
HudGroups g_hud;               // (the RSX's thread's alone)
ScreenCopies g_screen_copies;  // (and these)
}  // namespace
void renderer_set_anisotropy(uint32_t at_least) { g_anisotropy.store(std::clamp<uint32_t>(at_least, 1, 16), std::memory_order_relaxed); }

namespace {
// A batch's arena made (again), `bytes` large, and its set 0 written on it: the arena's vertex constants (468 vec4) and a
// fragment program's inline constants, each block at the draw's dynamic offset (the arena keeps room past each for the range:
// renderer_draw). No batch in flight may be using it.
// (`or_not`: false where there is no memory for it, and the batch keeps the one it has.)
bool give_arena(Renderer& r, Renderer::Batch& b, VkDeviceSize bytes, bool or_not = false) {
    host::Buffer more;
    if (or_not && !(more = arena_buffer(*r.gpu, bytes, true)).buffer) return false;
    const host::Gpu& gpu = *r.gpu;
    if (b.arena.buffer) b.arena.destroy(gpu);
    b.arena = or_not ? more : arena_buffer(gpu, bytes);
    b.small_batches = 0;
    // (Its first part touched now, a byte a page: the system gives such memory as it is first written, and a scene's first three
    // frames, each the first to fill an arena of its own, took 4,000 page faults a frame for it.)
    for (VkDeviceSize at = 0; at < std::min(bytes, kArenaTouched); at += 4096) static_cast<volatile uint8_t*>(b.arena.mapped)[at] = 0;
    // (FSR 3's motion set too: a driver can give the new buffer the old one's handle, and the set then kept the freed one.)
    r.fsr3.motion_set_arena[static_cast<size_t>(&b - r.batches.data())] = VK_NULL_HANDLE;
    const VkDescriptorBufferInfo infos[2] = {{b.arena.buffer, 0, kVertexConstants * 16}, {b.arena.buffer, 0, r.fragment_range}};
    VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].dstSet = b.constants, writes[i].dstBinding = i, writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(gpu.device, 2, writes, 0, nullptr);
    return true;
}
// The pool of texture sets of the batch being recorded, made at its first.
VkDescriptorPool batch_sets_pool(Renderer& r) {
    Renderer::Batch& b = r.batches[r.flushes % kBatchesInFlight];
    if (!b.descriptors) {
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16 * kMostSets};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kMostSets, dp.poolSizeCount = 1, dp.pPoolSizes = &size;
        host::check(vkCreateDescriptorPool(r.gpu->device, &dp, nullptr, &b.descriptors), "vkCreateDescriptorPool");
    }
    return b.descriptors;
}
}  // namespace

void renderer_start(host::Gpu& gpu, std::mutex& queue, const std::filesystem::path& pipeline_folder, bool recovering) {
    if (parts_timed()) count_vulkan_calls();
    auto r = std::make_unique<Renderer>();
    r->flushes = g_carried.flushes, r->reads = g_carried.reads, r->textures_written = g_carried.textures_written;
    r->gpu = &gpu;
    r->queue = &queue;
    // After a lost device, and from the first picture with a card and driver that lost it again and again (graphics_care.hpp):
    // surfaces are copied before they are sampled, reflections' faces kept apart, and where the GPU is, is marked; the
    // device checks each read of a buffer against its end (host::Gpu::care), and all that is drawn is stored. A step further:
    // a batch at a time too, at the game's own resolution.
    r->care = std::max(gpu.care, recovering ? 1u : 0u);
    if (r->care) {
        r->marks = host::Buffer::host_visible(gpu, 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        std::memset(r->marks.mapped, 0, 8);
        qilin::rt::log("renderer: drawing carefully, step %u of 2, as this graphics driver stopped before%s", r->care,
                       r->care > 1 ? ": at the game's own resolution and 16:9, with no pictures in between, no FSR 3 and no extra texture filtering, whatever the settings say" : "");
    }
    const char* copy_surfaces = std::getenv("RR7_COPY_SURFACES");
    r->copy_sampled_surfaces = r->care || (copy_surfaces && *copy_surfaces && *copy_surfaces != '0');
    if (r->care)
        qilin::rt::log("renderer: sampling copied render targets after Vulkan device loss");
    else if (r->copy_sampled_surfaces)
        qilin::rt::log("renderer: sampling copied render targets (RR7_COPY_SURFACES)");
    // The Adreno 830 report shows repeated device resets during races that use
    // the combined render-to-cube image. Keep the separate face images on
    // Qualcomm's driver and use the existing GPU copy path for reflections.
    if (const char* copy = std::getenv("RR7_COPY_REFLECTION_CUBES"); copy && (*copy == '0' || *copy == '1') && !copy[1]) {
        r->copy_reflection_cubes = *copy == '1';
    } else if (r->care) {
        r->copy_reflection_cubes = true;
    }
#if defined(__ANDROID__)
    else if (std::string_view(gpu.properties.deviceName).starts_with("Adreno (TM) 830")) {
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        vkGetPhysicalDeviceProperties2(gpu.physical, &properties);
        r->copy_reflection_cubes = driver.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
    }
#endif
    if (r->copy_reflection_cubes)
        qilin::rt::log("renderer: reflection cube faces use separate render images and GPU copies");
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = gpu.family;
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, alloc.commandBufferCount = 1;
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandPoolCreateInfo batch_pool = pool;
    batch_pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    for (Renderer::Batch& b : r->batches) {
        host::check(vkCreateCommandPool(gpu.device, &batch_pool, nullptr, &b.pool), "vkCreateCommandPool");
        alloc.commandPool = b.pool;
        host::check(vkAllocateCommandBuffers(gpu.device, &alloc, &b.cmd), "vkAllocateCommandBuffers");
        host::check(vkAllocateCommandBuffers(gpu.device, &alloc, &b.uploads), "vkAllocateCommandBuffers");
        host::check(vkCreateFence(gpu.device, &fence, nullptr, &b.fence), "vkCreateFence");
        for (Renderer::Batch::Again& a : b.again) {
            host::check(vkAllocateCommandBuffers(gpu.device, &alloc, &a.before), "vkAllocateCommandBuffers");
            host::check(vkCreateFence(gpu.device, &fence, nullptr, &a.fence), "vkCreateFence");
        }
    }
    host::check(vkCreateCommandPool(gpu.device, &pool, nullptr, &r->demand_pool), "vkCreateCommandPool");
    alloc.commandPool = r->demand_pool;
    host::check(vkAllocateCommandBuffers(gpu.device, &alloc, &r->demand_cmd), "vkAllocateCommandBuffers");
    host::check(vkCreateFence(gpu.device, &fence, nullptr, &r->demand_fence), "vkCreateFence");
    host::check(vkCreateCommandPool(gpu.device, &pool, nullptr, &r->flip_pool), "vkCreateCommandPool");
    alloc.commandPool = r->flip_pool;
    for (Renderer::FlipCommands& f : r->flip_ring) {
        host::check(vkAllocateCommandBuffers(gpu.device, &alloc, &f.cmd), "vkAllocateCommandBuffers");
        host::check(vkCreateFence(gpu.device, &fence, nullptr, &f.fence), "vkCreateFence");
    }
    // The layout every translated program fits (rsx_spirv.hpp): set 0 the constant blocks, set 1 sixteen textures, 32 bytes of push constants.
    VkDescriptorSetLayoutBinding constants[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        constants[i].binding = i, constants[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, constants[i].descriptorCount = 1;
        constants[i].stageFlags = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutBinding textures[16] = {};
    for (uint32_t i = 0; i < 16; ++i) {
        textures[i].binding = i, textures[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, textures[i].descriptorCount = 1;
        textures[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.bindingCount = 2, set.pBindings = constants;
    host::check(vkCreateDescriptorSetLayout(gpu.device, &set, nullptr, &r->sets[0]), "vkCreateDescriptorSetLayout");
    set.bindingCount = 16, set.pBindings = textures;
    host::check(vkCreateDescriptorSetLayout(gpu.device, &set, nullptr, &r->sets[1]), "vkCreateDescriptorSetLayout");
    const VkPushConstantRange push[] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 32}, {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 32}};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 2, layout.pSetLayouts = r->sets, layout.pushConstantRangeCount = 2, layout.pPushConstantRanges = push;
    host::check(vkCreatePipelineLayout(gpu.device, &layout, nullptr, &r->layout), "vkCreatePipelineLayout");
    // (Set 0 of each batch in flight. Their texture sets' pools: batch_sets_pool.)
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * kBatchesInFlight}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = kBatchesInFlight, dp.poolSizeCount = 1, dp.pPoolSizes = sizes;
    host::check(vkCreateDescriptorPool(gpu.device, &dp, nullptr, &r->constants_pool), "vkCreateDescriptorPool");
    // (The texture sets kept between batches: their own pool, each set freed on its own.)
    const VkDescriptorPoolSize lasting_sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16 * kLastingSets}};
    VkDescriptorPoolCreateInfo lasting{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    lasting.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    lasting.maxSets = kLastingSets, lasting.poolSizeCount = 1, lasting.pPoolSizes = lasting_sizes;
    host::check(vkCreateDescriptorPool(gpu.device, &lasting, nullptr, &r->lasting_pool), "vkCreateDescriptorPool");
    r->shaders.reserve(qilin::rt::kTranslatedShaderCount);
    for (size_t i = 0; i < qilin::rt::kTranslatedShaderCount; ++i) r->shaders[qilin::rt::kTranslatedShaders[i].key] = &qilin::rt::kTranslatedShaders[i];
    // Set 0's binding 1 is as large as the most inline constants any program has (each draw's are taken that large).
    for (size_t i = 0; i < qilin::rt::kTranslatedShaderCount; ++i)
        r->fragment_range = std::max<VkDeviceSize>(r->fragment_range, qilin::rt::kTranslatedShaders[i].constant_slot_count * 16);
    if (r->fragment_range > gpu.properties.limits.maxUniformBufferRange)
        fatal("a fragment program has %llu bytes of inline constants, more than this GPU's uniform blocks take", static_cast<unsigned long long>(r->fragment_range));
    for (Renderer::Batch& b : r->batches) {
        VkDescriptorSetAllocateInfo ds{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ds.descriptorPool = r->constants_pool, ds.descriptorSetCount = 1, ds.pSetLayouts = &r->sets[0];
        host::check(vkAllocateDescriptorSets(gpu.device, &ds, &b.constants), "vkAllocateDescriptorSets");
        give_arena(*r, b, kArenaBytes);
    }
    uint32_t asked = r->scale_asked = g_render_scale.load(std::memory_order_relaxed);
    g_careful.store(gpu.care > 1, std::memory_order_relaxed);
    r->wide_asked = g_widescreen.load(std::memory_order_relaxed);
    const float wide = gpu.care > 1 ? 1.0f : r->wide_asked;
    const uint32_t max_image_side = std::min(gpu.properties.limits.maxImageDimension2D, gpu.properties.limits.maxFramebufferWidth);
    const auto features = [&](VkFormat format) {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(gpu.physical, format, &p);
        return p.optimalTilingFeatures;
    };
    // (Every Vulkan device blits the two colour formats, R8G8B8A8_UNORM and R32_SFLOAT, and filters the first. A depth format
    // needn't be blitted: AMD's drivers don't blit to one, and the render resolution and widescreen were refused there, #53.)
    // (A card that lost the device twice within two minutes draws the game's own size: the least work at a time.)
    if (gpu.care > 1) {
        qilin::rt::log("the picture is the game's own for now, as this graphics driver stopped again and again: 1x, 16:9, no pictures between the game's, no FSR 3, the game's own filtering");
        asked = 1;
    }
    PictureSize fits = asked > 1 || wide > 1.0f ? fitting_picture(asked, wide, max_image_side) : PictureSize{};
    r->extras = picture_extras();
    if (fits.scale > 1) {
        r->scale_most = scale_in_memory(gpu, fits.scale, fits.wide, r->extras, {0, 1.0f}, {});
        if (r->scale_most < fits.scale) say_scale_refused(gpu, fits.scale, r->scale_most), fits.scale = r->scale_most;
        else r->scale_most = 4;
    }
    const bool wants_resize = fits.scale > 1 || fits.wide > 1.0f;
    // Native transfers prefer D32S8. With larger images, try the other format if only it supports blitting.
    const auto d32 = features(VK_FORMAT_D32_SFLOAT_S8_UINT);
    const auto d24 = features(VK_FORMAT_D24_UNORM_S8_UINT);
    r->depth_format = choose_depth_surface(d32, d24, wants_resize);
    if (r->depth_format == VK_FORMAT_UNDEFINED) fatal("the GPU has no depth-stencil format the renderer can use (D24S8 or D32S8)");
    const auto depth_features = r->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? d32 : d24;
    r->depth_sampled = (depth_features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    // RR7_DEPTH_BY_BUFFER=1: as where the GPU doesn't blit it (a development aid, to compare).
    const char* by_buffer = std::getenv("RR7_DEPTH_BY_BUFFER");
    r->depth_blits = (depth_features & kSurfaceBlitFeatures) == kSurfaceBlitFeatures && !(by_buffer && *by_buffer && *by_buffer != '0');
    r->scale = fits.scale, r->wide = fits.wide, r->image_most = max_image_side;
    g_scale_now.store(r->scale, std::memory_order_relaxed), g_wide_now.store(r->wide, std::memory_order_relaxed);
    g_scale_answered.store(r->scale_asked, std::memory_order_relaxed);
    if (asked > 1 || wide > 1.0f)
        qilin::rt::log("the renderer draws at %ux the game's resolution and %.3f times as wide (asked: %ux, %.3f; the GPU's images go to %u across; depth %s, blits 0x%x)",
                       r->scale, static_cast<double>(r->wide), asked, static_cast<double>(wide), max_image_side,
                       r->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? "D32S8" : "D24S8", static_cast<unsigned>(depth_features & kSurfaceBlitFeatures));
    // (The batches' times on the GPU, only where a report will give them.)
    VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    query.queryType = VK_QUERY_TYPE_TIMESTAMP, query.queryCount = 3;
    if (draws_timed()) for (Renderer::Batch& b : r->batches) host::check(vkCreateQueryPool(gpu.device, &query, nullptr, &b.timestamps), "vkCreateQueryPool");
    r->align = std::max<VkDeviceSize>({256, gpu.properties.limits.minUniformBufferOffsetAlignment, gpu.properties.limits.optimalBufferCopyOffsetAlignment});
    r->kept_runs.reserve(kMostKnownRuns + kMostKnownRuns / 8), r->kept_lists.reserve(kMostKnownRuns / 4);
    r->packs.set_most_side(gpu.properties.limits.maxImageDimension2D);
    // Textures uploaded as the guest holds them where the GPU samples that: B8 as R8 (a film's planes: a quarter of the
    // bytes RGBA8 took), DXT1/3/5 as BC1/2/3, each where it has that one (an eighth or a quarter, and no decode): with
    // textureCompressionBC, or by the format's own properties, which Vulkan says to ask where the feature isn't there.
    // RR7_DECODE_TEXTURES=1 decodes them all to RGBA8 on the CPU, as before (a development aid, to compare).
    {
        const char* decode = std::getenv("RR7_DECODE_TEXTURES");
        const bool cpu = decode && *decode && *decode != '0';
        r->native_texels = cpu ? 0 : kNativeR8 | kNativeArgb | (gpu.texture_bc1 ? kNativeBc1 : 0) | (gpu.texture_bc2 ? kNativeBc2 : 0) | (gpu.texture_bc3 ? kNativeBc3 : 0);
        const uint32_t blocks = r->native_texels & kNativeBc;
        r->most_texture_bytes = most_texture_bytes(graphics_memory(gpu), !blocks);
        qilin::rt::log("renderer: textures uploaded %s", cpu ? "decoded to RGBA8 (RR7_DECODE_TEXTURES)"
                       : blocks == kNativeBc ? "B8 as R8, linear A8R8G8B8 as stored, DXT1/3/5 as BC1/2/3 blocks, the rest decoded to RGBA8"
                       : blocks ? "B8 as R8, linear A8R8G8B8 as stored, those of DXT1/3/5 the GPU samples as BC1/2/3 blocks, the rest decoded to RGBA8"
                                : "B8 as R8, linear A8R8G8B8 as stored, the rest decoded to RGBA8 (no BC textures: the GPU lacks them, or QILIN_NO_BC)");
    }
    // (Last: its worker thread runs from here. After a lost device the driver's own cache isn't given back to it; the pipelines
    // are made ahead and recorded all the same, or each would hold up the draw that first needs it, for the rest of the run.)
    r->cache.start(gpu, r->layout, r->depth_format, r->scale, pipeline_folder, recovering);
    g_renderer = r.release(), g_ever_started = true;
    qilin::rt::log("the renderer draws on %s, with %zu translated shaders", gpu.name.c_str(), qilin::rt::kTranslatedShaderCount);
    if (g_renderer->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT && !gpu.depth_bias_unorm)
        qilin::rt::log("renderer: this GPU has no VK_EXT_depth_bias_control, so polygon offset on the float depth buffer is smaller than the console's for near geometry");
    if (!gpu.depth_clamp)
        qilin::rt::log("renderer: this GPU has no depth clamp, so draws the game asks not to be clipped at the near and far planes are clipped there");
}

bool renderer_started() { return g_renderer != nullptr; }
void renderer_low_memory() { g_low_memory.store(true); }

void renderer_note_loss() {
    for (unsigned waited = 0; g_inside.load() != 0 && waited < 1000; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!g_renderer) return;
    const Renderer& r = *g_renderer;
    if (const std::string fault = host::device_fault(*r.gpu); !fault.empty()) qilin::rt::log("the graphics driver's own report of its fault: %s", fault.c_str());
    if (g_inside.load() != 0) {  // (what it was drawing is still being written down)
        qilin::rt::log("what was being drawn as the graphics device was lost can't be said: the game's drawing hasn't come back from the driver in a second");
        return;
    }
    const auto tell = [&](uint32_t number, const char* what) {
        if (!number || number > r.passes_begun || r.passes_begun - number >= r.passes.size()) return;
        const Renderer::Pass& p = r.passes[number % r.passes.size()];
        qilin::rt::log("%s: pass %u of batch %llu, on colour %08x and depth %08x, %ux%u, %u draws, the first with programs %016llx and %016llx, the last with %016llx and %016llx",
                       what, number, static_cast<unsigned long long>(p.batch), p.colour, p.depth, p.width, p.height, p.draws,
                       static_cast<unsigned long long>(p.vertex_first), static_cast<unsigned long long>(p.fragment_first),
                       static_cast<unsigned long long>(p.vertex_last), static_cast<unsigned long long>(p.fragment_last));
    };
    if (!r.marks.mapped) {
        // (Which of them the GPU was at isn't known: that is asked of it only after a first loss.)
        for (uint32_t back = std::min<uint32_t>(r.passes_begun, 6); back--;) tell(r.passes_begun - back, "among the last given to the GPU");
        return;
    }
    uint32_t begun = 0, ended = 0;
    std::memcpy(&begun, r.marks.mapped, 4), std::memcpy(&ended, static_cast<const uint8_t*>(r.marks.mapped) + 4, 4);
    if (begun != ended) tell(begun, "the GPU stopped inside");
    else tell(ended, "the GPU stopped outside any pass, after");
    qilin::rt::log("(%u passes were recorded in all; the GPU began %u and ended %u)", r.passes_begun, begun, ended);
}

void renderer_let_go() {
    // (Nobody comes in while the device is lost; who is inside finds it lost, or is done.)
    for (unsigned waited = 0; g_inside.load() != 0; ++waited) {
        if (waited == 10'000) fatal("the renderer didn't stop within ten seconds of the graphics device's loss");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_renderer) return;
    Renderer& r = *g_renderer;
    vertex_jobs().finish();  // (they write into the arenas; one may touch a surface's pages: before the lock)
    {
        const std::lock_guard lock(*r.queue);
        (void)vkDeviceWaitIdle(r.gpu->device);
    }
    {
        const std::lock_guard lock(g_pending_mutex);
        for (SurfaceEntry* s : g_pending) guest_protect(s->page_from, s->page_to, true), s->pending.store(false, std::memory_order_release);
        g_pending.clear();
        // (Every page watched is writable again, and names nothing of the Renderer's.)
        if (write_watch()) unwatch_bytes(0, uint64_t{1} << 32);
        g_renderer = nullptr;
    }
    r.cache.stop();
    fsr3_fg_shutdown(), fsr3_upscale_shutdown();
    r.fsr3.inputs.destroy();
    reset_records();
    g_carried = {r.flushes + 1, r.reads + 1, r.textures_written + 1};
    // (Its buffers and images are the device's, let go of with it: host::Gpu::destroy.)
    delete &r;
    ++g_let_go;
}

void renderer_while_away(const std::function<void()>& wait) {
    if (!t_inside) return wait();
    go_out();
    wait();
    go_in();
}
bool renderer_fsr3_available() { return g_renderer && g_renderer->gpu->storage_without_format; }

namespace {

// What the CPU writes into the arenas, by kind (the frame report's).
enum ArenaKind : size_t { kArenaVertices, kArenaIndices, kArenaConstants, kArenaTexels };
void arena_wrote(ArenaKind kind, VkDeviceSize bytes) { add_draw_stat(g_stats.arena_kinds[kind], bytes); }

// Room in the batch's arena: an offset, aligned for any use (uniform buffers' alignment the strictest). `written`: how much of
// it the CPU writes (counted: renderer_counters).
VkDeviceSize arena_take(Renderer& r, VkDeviceSize size, VkDeviceSize written) {
    // Both Vulkan alignment limits used for r.align are powers of two.
    const VkDeviceSize alignment_mask = r.align - 1;
    const VkDeviceSize at = (r.arena_used + alignment_mask) & ~alignment_mask;
    if (at + size > r.arena.size) fatal("the renderer's arena is full mid-draw (a draw's needs are checked before it starts)");
    r.arena_used = at + size;
    add_draw_stat(g_stats.arena_bytes, written);
    return at;
}
VkDeviceSize arena_take(Renderer& r, VkDeviceSize size) { return arena_take(r, size, size); }
// A constant block's place: the offset a descriptor of `range` bytes is bound at, of which the program reads only bytes
// [from, to), and only those are taken: what is taken next lies in the rest of the range, before them or after, unread. (A
// whole block of 468 constants was taken each time the game changed a matrix: 7.5 KB of the arena for 64 bytes written.)
// `written`: how much of them the CPU writes.
VkDeviceSize arena_take_block(Renderer& r, VkDeviceSize range, VkDeviceSize from, VkDeviceSize to, VkDeviceSize written) {
    const VkDeviceSize mask = r.align - 1, at = (r.arena_used + mask) & ~mask, before = std::min(at, from & ~mask);
    const VkDeviceSize block = at - before;
    if (block + range > r.arena.size) fatal("the renderer's arena is full mid-draw (a draw's needs are checked before it starts)");
    r.arena_used = block + to;
    add_draw_stat(g_stats.arena_bytes, written);
    arena_wrote(kArenaConstants, written);
    return block;
}
// The like for the vertex constants of a picture in between that others follow: in one of its pieces (Renderer::Replay).
constexpr VkDeviceSize kReplayPiece = 64u << 10;
VkDeviceSize arena_take_replay_block(Renderer& r, const ConstantsRead& read) {
    Renderer::Replay& p = r.replay;
    const VkDeviceSize mask = r.align - 1, from = VkDeviceSize{read.first()} * 16, to = VkDeviceSize{read.end()} * 16;
    const auto place = [&](const Renderer::Replay::Piece& piece) { return (piece.at + piece.used + mask) & ~mask; };
    if (p.pieces.empty() || place(p.pieces.back()) + to - std::min(place(p.pieces.back()), from & ~mask) > p.pieces.back().at + kReplayPiece)
        p.pieces.push_back({arena_take(r, kReplayPiece, 0), 0});
    Renderer::Replay::Piece& piece = p.pieces.back();
    const VkDeviceSize at = place(piece), block = at - std::min(at, from & ~mask), written = VkDeviceSize{read.constants()} * 16;
    if (block + kVertexConstants * 16 > r.arena.size) fatal("the renderer's arena is full mid-draw (a draw's needs are checked before it starts)");
    piece.used = block + to - piece.at;
    p.blocks.push_back({static_cast<uint32_t>(p.pairs.size() - 1), static_cast<uint32_t>(p.pieces.size() - 1), block, read});
    add_draw_stat(g_stats.arena_bytes, written), arena_wrote(kArenaConstants, written);
    return block;
}
VkDeviceSize arena_take_block(Renderer& r, VkDeviceSize range, VkDeviceSize from, VkDeviceSize to) { return arena_take_block(r, range, from, to, to - from); }
// The index list's place, on four bytes (either index size's alignment, and the copies').
VkDeviceSize arena_take_indices(Renderer& r, VkDeviceSize size) {
    const VkDeviceSize at = (r.arena_used + 3) & ~VkDeviceSize{3};
    if (at + size > r.arena.size) fatal("the renderer's arena is full mid-draw (a draw's needs are checked before it starts)");
    r.arena_used = at + size;
    add_draw_stat(g_stats.arena_bytes, size);
    arena_wrote(kArenaIndices, size);
    return at;
}
uint8_t* arena_at(Renderer& r, VkDeviceSize offset) { return static_cast<uint8_t*>(r.arena.mapped) + offset; }

// What a rendering instance has written, seen for the next that begins as it did (Renderer::PassSeen).
void note_pass(Renderer& r) {
    Renderer::PassSeen& seen = r.passes_seen[r.pass_key >> 56];
    if (seen.key != r.pass_key) seen = {r.pass_key, {}};
    for (uint32_t i = 0; i < 2; ++i) {
        if (r.pass_unstored & r.pass_written & (1u << i)) seen.unwritten[i] = -kPassesAfterWrong;
        else if (r.pass_written & (1u << i)) seen.unwritten[i] = std::min(seen.unwritten[i], 0);
        else seen.unwritten[i] = std::min(seen.unwritten[i] + 1, kPassesUnwritten);
    }
}
// A number written by the GPU once all recorded before it is done, and before anything recorded after begins.
void mark(Renderer& r, uint32_t word, uint32_t number) {
    const auto wait = [&](VkPipelineStageFlags2 from, VkPipelineStageFlags2 to) {
        VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = from, b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstStageMask = to, b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1, d.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(r.cmd, &d);
    };
    wait(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
    vkCmdFillBuffer(r.cmd, r.marks.buffer, VkDeviceSize{word} * 4, 4, number);
    wait(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT);
}
void end_rendering(Renderer& r) {
    if (!r.rendering && !r.rendering_depth) return;
    vkCmdEndRendering(r.cmd), r.rendering = nullptr, r.rendering_depth = nullptr;
    if (std::exchange(r.pass_marked, false) && r.marks.buffer) mark(r, 1, r.passes_begun);
    if (r.pass_key) note_pass(r);
    r.pass_key = 0, r.pass_unstored = r.pass_written = 0;
}

bool overlaps(uint32_t a, uint64_t a_bytes, uint32_t b, uint64_t b_bytes) { return a < b + b_bytes && b < a + a_bytes; }
uint64_t surface_bytes(const Surface& s) { return uint64_t{s.pitch} * s.height; }

// A surface's guest bytes as its image holds them: each row's pixels (four bytes each), not the pitch's padding past them,
// hashed a row at a time, so that a write-back can hash each row while it is still in the cache.
uint64_t add_row(uint64_t h, const uint8_t* row, uint32_t width) { return (h ^ hash_bytes(row, size_t{width} * 4)) * 0xff51afd7ed558ccdull; }
constexpr uint64_t kSurfaceHashStart = 0x9e3779b97f4a7c15ull;
// Whether a colour surface's guest memory holds one pixel value throughout, and if so that word and the value as a clear of the
// image gives it: A8R8G8B8 as its four 8-bit fractions (n / 255 comes back as n), F_X32 only at 0.
// (A large one is looked through by the workers too, a piece each: a scene's first frame looked through 8 MB on this thread.)
struct OneColourScan {
    const uint8_t* from;
    uint32_t pitch, width, word;
    std::atomic<bool> differs{false};
    void rows(uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1 && !differs.load(std::memory_order_relaxed); ++y) {
            const uint8_t* const row = from + size_t{y} * pitch;
            uint32_t differ = 0;
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t w;
                std::memcpy(&w, row + size_t{x} * 4, 4);
                differ |= w ^ word;
            }
            if (differ) differs.store(true, std::memory_order_relaxed);
        }
    }
};
void VertexJobs::scan_rows(OneColourScan& scan, uint32_t from, uint32_t to) { scan.rows(from, to); }
bool all_of_word(const Surface& d, uint32_t word) {
    constexpr uint32_t kRowsAtOnce = 64;
    OneColourScan scan{guest_memory() + d.address, d.pitch, d.width, word};
    scan.rows(0, std::min(d.height, 1u));
    if (scan.differs) return false;
    if (uint64_t{d.width} * d.height < 512 * 512 || !vertex_jobs().on()) {
        scan.rows(1, d.height);
    } else {
        for (uint32_t y = 1; y < d.height; y += kRowsAtOnce) vertex_jobs().add_scan(scan, y, std::min(d.height, y + kRowsAtOnce));
        vertex_jobs().finish();
    }
    return !scan.differs;
}
bool one_colour_surface(const Surface& d, uint32_t& word, VkClearColorValue& value) {
    if (d.format != 8 && d.format != 13) return false;
    const uint8_t* const base = guest_memory() + d.address;
    std::memcpy(&word, base, 4);
    if ((d.format == 13 && word != 0) || !all_of_word(d, word)) return false;
    uint8_t pixel[4];
    pixels_to_host(d.format, base, pixel, 1);
    for (size_t i = 0; i < 4; ++i) value.float32[i] = d.format == 8 ? static_cast<float>(pixel[i]) / 255.0f : 0.0f;
    return true;
}

uint64_t surface_hash(const Surface& d) {
    uint64_t h = kSurfaceHashStart;
    for (uint32_t y = 0; y < d.height; ++y) h = add_row(h, guest_memory() + d.address + size_t{y} * d.pitch, d.width);
    return h;
}

// Whether guest memory [address, address + bytes) overlaps a surface drawn in this batch (other than those `except` lists).
bool touched_overlap(const Renderer& r, uint32_t address, uint64_t bytes, std::span<SurfaceEntry* const> except) {
    if (address >= r.touched_end || uint64_t{address} + bytes <= r.touched_first) return false;
    for (const SurfaceEntry* s : r.touched)
        if (overlaps(address, bytes, s->desc.address, surface_bytes(s->desc)) && std::ranges::find(except, s) == except.end()) return true;
    return false;
}
bool touched_overlap(const Renderer& r, uint32_t address, uint64_t bytes, SurfaceEntry* except) {
    return touched_overlap(r, address, bytes, std::span<SurfaceEntry* const>(&except, except ? 1 : 0));
}

// The colour surface at `address` that a plain A8R8G8B8 texture (or a cube map's face) of these fields is the pixels of,
// if the renderer holds it on the GPU drawn in the batch or newer than guest memory (not yet written back); else null.
SurfaceEntry* held_surface(Renderer& r, const TextureUnit& t, uint32_t address);

// A development aid: the first 40 times a draw's surface or texture overlaps a surface drawn in the batch (each one a
// flush), what each is, so that the cases worth keeping on the GPU are known.
void log_conflict(const Renderer& r, const char* what, uint32_t address, uint32_t format, uint32_t width, uint32_t height, uint32_t pitch) {
    static int logged[2] = {};  // (surfaces, textures: 40 each)
    int& count = logged[what[0] == 't' ? 1 : 0];
    if (count >= 40) return;
    ++count;
    for (const SurfaceEntry* s : r.touched)
        if (overlaps(address, uint64_t{pitch ? pitch : width * 4} * height, s->desc.address, surface_bytes(s->desc)))
            qilin::rt::log("(conflict) %s at %08x format %08x %ux%u pitch %u overlaps the %s surface at %08x format %u %ux%u pitch %u", what, address, format, width,
                           height, pitch, s->depth ? "depth" : "colour", s->desc.address, s->desc.format, s->desc.width, s->desc.height, s->desc.pitch);
}

VkImageAspectFlags aspects(const SurfaceEntry& s) {
    return s.depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT);
}

// A surface's image from the use it is in to the next, in the batch being recorded (a use that writes after another is
// ordered too: the same layout twice is a barrier all the same). `keep` false: all of it is about to be replaced.
void move_surface(Renderer& r, Barriers& barriers, SurfaceEntry& s, VkImageLayout to, bool keep = true) {
    barriers.add(s.image.image, keep ? s.layout : VK_IMAGE_LAYOUT_UNDEFINED, to, s.layout, aspects(s), s.layer);
    if (s.layout == to) return;
    s.layout = to;
    if (!s.relaid) s.relaid = true, r.relaid.push_back(&s);
}

// A surface's picture between its image and its image of the game's size (Renderer::scale above 1): `up`, from the
// game's size to the image's, else back. Nearest for depth, stencil and float surfaces; filtered for colour going down.
// (Both images in their TRANSFER layouts.)
void blit_surface(VkCommandBuffer cmd, const SurfaceEntry& s, VkImage from, VkImage to, bool up) {
    const uint32_t k = g_renderer->scale;
    const auto corner = [](uint32_t w, uint32_t h) { return VkOffset3D{static_cast<int32_t>(w), static_cast<int32_t>(h), 1}; };
    const VkOffset3D small = corner(s.desc.width, s.desc.height), large = corner(s.hx(s.desc.width), s.desc.height * k);
    VkImageBlit regions[2]{};
    uint32_t n = 0;
    const VkImageAspectFlags aspects_of[2] = {s.depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT},
                                              VK_IMAGE_ASPECT_STENCIL_BIT};
    for (uint32_t i = 0; i < (s.depth ? 2u : 1u); ++i) {
        const VkImageAspectFlags aspect = aspects_of[i];
        VkImageBlit& b = regions[n++];
        b.srcSubresource = b.dstSubresource = {aspect, 0, 0, 1};
        b.srcOffsets[1] = up ? small : large, b.dstOffsets[1] = up ? large : small;
    }
    const bool filtered = !up && !s.depth && s.desc.format == 8;
    vkCmdBlitImage(cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, regions, filtered ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

void surface_to_staging(VkCommandBuffer cmd, SurfaceEntry& s, uint32_t y0, uint32_t y1);

// A surface's staging buffer, made the first time it is needed (counted for RR7_FRAME_TIMES with the surfaces' images).
void ensure_staging(SurfaceEntry& s) {
    if (s.staging.buffer) return;
    const Clock::time_point start = Clock::now();
    s.staging = host::Buffer::readback(*g_renderer->gpu, s.staging_bytes, s.coherent, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    ++g_stats.surface_stagings, g_stats.surface_staging_ns += since(start);
}

// The copies between a surface's image and its staging buffer: one for a colour surface; a depth surface's two aspects,
// depth words first, then stencil bytes.
// (Rows [y0, y1) of it, at their places in the buffer: y0 a multiple of four, so that the stencil's offset is.)
uint32_t surface_copies(const SurfaceEntry& s, VkBufferImageCopy (&copies)[2], uint32_t y0, uint32_t y1) {
    copies[0] = {}, copies[1] = {};
    const uint32_t width = s.staged_width(), rows = s.staged_rows();
    y0 *= rows, y1 *= rows;
    copies[0].imageExtent = copies[1].imageExtent = {width, y1 - y0, 1};
    copies[0].imageOffset = copies[1].imageOffset = {0, static_cast<int32_t>(y0), 0};
    copies[0].bufferOffset = VkDeviceSize{width} * y0 * 4;
    if (!s.depth) {
        copies[0].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, s.layer, 1};  // (never a cube's where it goes through `native`)
        return 1;
    }
    copies[0].imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    copies[1].imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
    copies[1].bufferOffset = VkDeviceSize{width} * s.desc.height * rows * 4 + VkDeviceSize{width} * y0;
    return 2;
}

// A Z24S8 surface's words to the staging buffer's two aspects (render_formats.hpp: depth_to_host), and back.
// (Returns the surface's surface_hash, each row hashed as it is read.)
uint64_t depth_from_guest(const SurfaceEntry& s) {
    const bool unorm = g_renderer->depth_format == VK_FORMAT_D24_UNORM_S8_UINT;
    const uint32_t width = s.staged_width(), rows = s.staged_rows();
    const size_t texels = size_t{width} * s.desc.height * rows;
    uint32_t* depth = static_cast<uint32_t*>(s.staging.mapped);
    uint8_t* stencil = static_cast<uint8_t*>(s.staging.mapped) + texels * 4;
    uint64_t h = kSurfaceHashStart;
    if (s.by_buffer) {
        std::vector<uint32_t> words(s.desc.width);
        std::vector<uint8_t> bytes(s.desc.width);
        for (uint32_t y = 0; y < s.desc.height; ++y) {
            const uint8_t* row = guest_memory() + s.desc.address + size_t{y} * s.desc.pitch;
            h = add_row(h, row, s.desc.width);
            depth_row_to_host(row, words.data(), bytes.data(), s.desc.width, unorm);
            uint32_t* const large = depth + size_t{y} * rows * width;
            uint8_t* const large_stencil = stencil + size_t{y} * rows * width;
            resample_row(words.data(), s.desc.width, large, width), resample_row(bytes.data(), s.desc.width, large_stencil, width);
            for (uint32_t k = 1; k < rows; ++k)
                std::memcpy(large + size_t{k} * width, large, size_t{width} * 4), std::memcpy(large_stencil + size_t{k} * width, large_stencil, width);
        }
        return h;
    }
    for (uint32_t y = 0; y < s.desc.height; ++y) {
        const uint8_t* row = guest_memory() + s.desc.address + size_t{y} * s.desc.pitch;
        h = add_row(h, row, s.desc.width);
        const size_t i = size_t{y} * s.desc.width;
        depth_row_to_host(row, depth + i, stencil + i, s.desc.width, unorm);
    }
    return h;
}
// The staging buffer's pixels drawn since the last write-back (the dirty rectangle) to guest memory, which is then
// clean; returns the surface's surface_hash, each row hashed as it is written (while it is in the cache).
// (Nothing from guest address `limit` on is written.)
uint64_t surface_to_guest(SurfaceEntry& s, uint64_t limit = UINT64_MAX) {
    if (!s.dirty()) return surface_hash(s.desc);
    const uint32_t x0 = s.dirty_x0, x1 = s.dirty_x1, y0 = s.dirty_y0, y1 = s.dirty_y1;
    s.clean();
    const bool unorm = g_renderer->depth_format == VK_FORMAT_D24_UNORM_S8_UINT;
    const uint32_t width = s.staged_width(), rows = s.staged_rows();
    const size_t texels = size_t{width} * s.desc.height * rows;
    std::vector<uint32_t> words(s.by_buffer ? s.desc.width : 0);
    std::vector<uint8_t> bytes(s.by_buffer ? s.desc.width : 0);
    const uint8_t* staging = static_cast<const uint8_t*>(s.staging.mapped);
    const uint32_t* depth = static_cast<const uint32_t*>(s.staging.mapped);
    const uint8_t* stencil = staging + texels * 4;
    uint64_t h = kSurfaceHashStart;
    for (uint32_t y = 0; y < s.desc.height; ++y) {
        uint8_t* row = guest_memory() + s.desc.address + size_t{y} * s.desc.pitch;
        if (y >= y0 && y < y1) {
            if (!s.depth) {
                const uint64_t at = s.desc.address + uint64_t{y} * s.desc.pitch + uint64_t{x0} * 4;
                const uint64_t n = at < limit ? std::min<uint64_t>(x1 - x0, (limit - at) / 4) : 0;
                pixels_to_guest(s.desc.format, staging + (size_t{y} * s.desc.width + x0) * 4, row + size_t{x0} * 4, static_cast<uint32_t>(n));
            } else if (s.by_buffer) {
                const size_t from = (size_t{y} * rows + rows / 2) * width;
                resample_row(depth + from, width, words.data(), s.desc.width, x0, x1), resample_row(stencil + from, width, bytes.data(), s.desc.width, x0, x1);
                depth_row_to_guest(words.data() + x0, bytes.data() + x0, row + size_t{x0} * 4, x1 - x0, unorm);
            } else {
                const size_t i = size_t{y} * s.desc.width + x0;
                depth_row_to_guest(depth + i, stencil + i, row + size_t{x0} * 4, x1 - x0, unorm);
            }
        }
        h = add_row(h, row, s.desc.width);
    }
    return h;
}

void copy_back(const std::vector<SurfaceEntry*>& due);
// The end of the pages made unreadable for what was drawn up to `end`. A split screen's copy's last page isn't where only a few
// of its bytes are on it: what the game has behind them, a texture drawn every frame, had the whole copy written back every
// frame. (Those bytes, the lower right corner's, are given guest memory with the rest, when any other of it is touched, unless
// something else was written there meanwhile: tail_hash.)
uint64_t last_page(const SurfaceEntry& s, uint64_t page) { return (s.desc.address + surface_bytes(s.desc)) / page * page; }
uint64_t protected_end(const SurfaceEntry& s, uint64_t end, uint64_t page) {
    const uint64_t whole = last_page(s, page);
    return s.screen_copy && whole > s.page_from ? whole : (end + page - 1) / page * page;
}
// And the end of those a write-back writes to.
uint64_t written_end(const SurfaceEntry& s) { return s.screen_copy ? s.page_to + guest_page_size() : s.page_to; }
uint64_t tail_now(const SurfaceEntry& s) {
    const uint64_t from = std::max<uint64_t>(last_page(s, guest_page_size()), s.desc.address), end = s.desc.address + surface_bytes(s.desc);
    return hash_bytes(guest_memory() + from, static_cast<size_t>(end - from));
}

// Writes back the pending surfaces on guest pages [from, to), and every pending surface sharing a page with one of those
// (making a page readable makes it readable for all of them). g_pending_mutex held.
void write_back_pages(uint64_t from, uint64_t to) {
    static std::vector<SurfaceEntry*> due;  // (used only with the lock held)
    due.clear();
    for (bool grew = true; grew;) {
        grew = false;
        for (auto it = g_pending.begin(); it != g_pending.end();) {
            SurfaceEntry* s = *it;
            if (s->page_from < to && from < s->page_to) {
                from = std::min(from, s->page_from), to = std::max(to, written_end(*s));
                due.push_back(s);
                it = g_pending.erase(it);
                grew = true;
            } else {
                ++it;
            }
        }
    }
    if (due.empty()) return;
    try {
        if (!host::device_lost()) return copy_back(due);
    } catch (const host::DeviceLost&) {
    }
    // (The device is lost, and the pictures with it: guest memory stays as it was, and can be touched again.)
    for (SurfaceEntry* s : due) guest_protect(s->page_from, s->page_to, true), s->pending.store(false, std::memory_order_release);
}

void copy_back(const std::vector<SurfaceEntry*>& due) {
    const Clock::time_point start = Clock::now();
    // Their images to their staging buffers. (Each is in the layout the last batch submitted left it in, and is given back
    // in it: a batch being recorded meanwhile goes on from there. The lock is held at each submission, so none comes
    // between; the barriers order the copy after what the batches before did, and what comes after it after the copy.)
    Renderer& r = *g_renderer;
    const host::Gpu& gpu = *r.gpu;
    host::check(vkResetCommandBuffer(r.demand_cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    host::check(vkBeginCommandBuffer(r.demand_cmd, &begin), "vkBeginCommandBuffer");
    Barriers around(r.demand_cmd);
    for (const SurfaceEntry* s : due)
        if (s->submitted != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) around.add(s->image.image, s->submitted, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->submitted, aspects(*s), s->layer);
    around.give();
    for (SurfaceEntry* s : due) surface_to_staging(r.demand_cmd, *s, s->dirty_y0, s->dirty_y1);
    for (const SurfaceEntry* s : due)
        if (s->submitted != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) around.add(s->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->submitted, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects(*s), s->layer);
    around.give();
    VkMemoryBarrier2 to_host_barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    to_host_barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, to_host_barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    to_host_barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, to_host_barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1, dependency.pMemoryBarriers = &to_host_barrier;
    vkCmdPipelineBarrier2(r.demand_cmd, &dependency);
    host::check(vkEndCommandBuffer(r.demand_cmd), "vkEndCommandBuffer");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1, submit.pCommandBuffers = &r.demand_cmd;
    {
        const std::lock_guard lock(*r.queue);
        renderer_submit(r, submit, r.demand_fence, "surface readback");  // (any thread: the pools aren't this one's to touch)
    }
    host::wait_fence(gpu.device, r.demand_fence, "the renderer's work a read of a surface waits for");
    host::check(vkResetFences(gpu.device, 1, &r.demand_fence), "vkResetFences");
    for (SurfaceEntry* s : due) {
        if (!s->coherent) {
            const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, s->staging.memory, 0, VK_WHOLE_SIZE};
            host::check(vkInvalidateMappedMemoryRanges(gpu.device, 1, &range), "vkInvalidateMappedMemoryRanges");
        }
        guest_protect(s->page_from, s->page_to, true);
    }
    // (Pending until its bytes are there: the RSX's thread, which looks without the lock, takes the picture from the image
    // while they are being written.)
    for (const SurfaceEntry* s : due)
        if (s->screen_copy) unwatch_bytes(s->page_to, written_end(*s));
    for (SurfaceEntry* s : due) {
        const bool written_over = s->screen_copy && tail_now(*s) != s->tail_hash;
        s->written_hash = surface_to_guest(*s, written_over ? s->page_to : UINT64_MAX), s->one_colour = false;
        if (written_over) s->written_hash = 0;  // (guest memory holds something else than the image: read from there next)
        else if (s->screen_copy) s->tail_hash = tail_now(*s);
        s->pending.store(false, std::memory_order_release);
    }
    const uint64_t took = since(start);
    g_stats.on_demand += due.size();
    g_stats.on_demand_ns += took;
    if (t_rsx_thread) g_stats.on_demand_rsx += due.size(), g_stats.on_demand_rsx_ns += took;
}

void finish_batch_numbered(Renderer& r, uint64_t number);

// The surface from guest memory into its image, as a batch first draws to it, ready to draw to. `discard`: the batch
// begins by replacing every pixel (a clear of the whole surface), so what is there now isn't wanted.
// Its last barrier is left in `ready_to_draw`, for the caller to give with the other surface's before it draws.
void surface_from_guest(VkCommandBuffer cmd, SurfaceEntry& s, bool discard, Barriers& ready_to_draw) {
    Barriers now(cmd);
    Renderer& r = *g_renderer;
    // (Not copied when the image already holds what guest memory does.)
    const VkImageLayout ready = s.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (s.shadow) {
        // An interpolated frame's surface: as a flush in the frame left it, or at the frame's first use of it the game's
        // own surface's picture, unless every pixel is to be replaced.
        if (s.shadow_replay == g_renderer->replays) {
            move_surface(r, ready_to_draw, s, ready);
            return;
        }
        s.shadow_replay = g_renderer->replays;
        ++s.version;
        SurfaceEntry* const real = s.real;
        if (discard || !real || !real->image.image || real->touched) {
            move_surface(r, ready_to_draw, s, ready, false);
            return;
        }
        if (real->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) move_surface(r, now, *real, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        move_surface(r, now, s, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false), now.give();
        VkImageCopy copy{};
        copy.srcSubresource = {aspects(s), 0, real->layer, 1}, copy.dstSubresource = {aspects(s), 0, s.layer, 1};
        copy.extent = {std::min(s.image.width, real->image.width), std::min(s.image.height, real->image.height), 1};
        vkCmdCopyImage(cmd, real->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        move_surface(r, ready_to_draw, s, ready);
        return;
    }
    const bool fresh = s.fresh;
    s.fresh = false;
    // (A barrier here waits for the image's last use, its contents wanted or not: what came before that, that use waited for.)
    if (discard) {
        move_surface(r, ready_to_draw, s, ready, false);
        ++s.version;
        ++g_stats.surface_discards;
        return;
    }
    // (Still to be written back, it can't have changed in guest memory: nothing can write there unseen.)
    if (s.pending.load(std::memory_order_acquire) || (s.resident && (s.one_colour ? all_of_word(s.desc, s.colour_word) : surface_hash(s.desc) == s.written_hash))) {
        move_surface(r, ready_to_draw, s, ready);
        return;
    }
    ++g_stats.uploads;
    ++s.version;
    const Clock::time_point read_start = Clock::now();
    // Guest memory of one colour throughout (memory the game cleared, or a new surface's that nothing wrote yet): the
    // image cleared to it on the GPU, with no staging buffer, conversion or copy.
    VkClearColorValue one_colour{};
    s.one_colour = !s.depth && one_colour_surface(s.desc, s.colour_word, one_colour);
    // (A depth surface's likewise, where it is all at the nearest or the farthest, which a clear gives exactly. New ones are: through
    // the staging buffer one took 80 MB at 4x, five bytes a pixel written by this thread, where depth isn't blitted.)
    if (s.depth) {
        std::memcpy(&s.colour_word, guest_memory() + s.desc.address, 4);
        uint32_t host_word = 0;
        uint8_t stencil = 0;
        depth_row_to_host(guest_memory() + s.desc.address, &host_word, &stencil, 1, true);
        host_word &= 0xffffffu;
        if ((host_word == 0 || host_word == 0xffffffu) && all_of_word(s.desc, s.colour_word)) {
            s.one_colour = true;
            const VkClearDepthStencilValue value{host_word ? 1.0f : 0.0f, stencil};
            const VkImageSubresourceRange whole{aspects(s), 0, 1, 0, 1};
            move_surface(r, now, s, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false), now.give();
            vkCmdClearDepthStencilImage(cmd, s.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &whole);
            move_surface(r, ready_to_draw, s, ready);
            const uint64_t read_ns = since(read_start);
            ++g_stats.surface_reads, g_stats.surface_read_ns += read_ns, ++g_stats.one_colour_reads;
            if (fresh) ++g_stats.fresh_reads, g_stats.fresh_read_ns += read_ns;
            return;
        }
    }
    if (s.one_colour) {
        const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, s.layer, 1};
        move_surface(r, now, s, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false), now.give();
        vkCmdClearColorImage(cmd, s.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &one_colour, 1, &whole);
        move_surface(r, ready_to_draw, s, ready);
        const uint64_t read_ns = since(read_start);
        ++g_stats.surface_reads, g_stats.surface_read_ns += read_ns, ++g_stats.one_colour_reads;
        if (fresh) ++g_stats.fresh_reads, g_stats.fresh_read_ns += read_ns;
        return;
    }
    ensure_staging(s);
    // (Its staging buffer is written here: a batch still in flight that read it is waited for.)
    finish_batch_numbered(r, s.staging_batch);
    s.staging_batch = r.flushes;
    // (The image now holds guest memory as it is hashed here: the hash it is known by until a draw writes it.)
    if (s.depth) {
        s.written_hash = depth_from_guest(s);
    } else {
        uint64_t h = kSurfaceHashStart;
        for (uint32_t y = 0; y < s.desc.height; ++y) {
            const uint8_t* row = guest_memory() + s.desc.address + size_t{y} * s.desc.pitch;
            pixels_to_host(s.desc.format, row, static_cast<uint8_t*>(s.staging.mapped) + size_t{y} * s.desc.width * 4, s.desc.width);
            h = add_row(h, row, s.desc.width);
        }
        s.written_hash = h;
    }
    if (!s.coherent) {
        const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, s.staging.memory, 0, VK_WHOLE_SIZE};
        host::check(vkFlushMappedMemoryRanges(g_renderer->gpu->device, 1, &range), "vkFlushMappedMemoryRanges");
    }
    VkBufferImageCopy copies[2];
    const uint32_t n = surface_copies(s, copies, 0, s.desc.height);
    if (s.native.image) {
        // (At a larger render resolution: into the image of the game's size, then blitted up into the surface's.)
        now.add(s.native.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects(s));
        move_surface(r, now, s, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false), now.give();
        vkCmdCopyBufferToImage(cmd, s.staging.buffer, s.native.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, copies);
        now.add(s.native.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects(s)), now.give();
        blit_surface(cmd, s, s.native.image, s.image.image, true);
    } else {
        move_surface(r, now, s, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false), now.give();
        vkCmdCopyBufferToImage(cmd, s.staging.buffer, s.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, copies);
    }
    g_stats.copied_bytes += s.staging.size;
    move_surface(r, ready_to_draw, s, ready);
    const uint64_t read_ns = since(read_start);
    ++g_stats.surface_reads, g_stats.surface_read_ns += read_ns;
    if (fresh) {
        ++g_stats.fresh_reads, g_stats.fresh_read_ns += read_ns;
        // (A development aid: what a new surface was first used by, where that read it in from guest memory.)
        static unsigned told = 0;
        if (told < 16 && std::getenv("RR7_FRAME_TIMES")) {
            ++told;
            qilin::rt::log("renderer: a new %s surface at %08x (%ux%u) read in from guest memory in %.2f ms, first used by %s", s.depth ? "depth" : "colour", s.desc.address,
                           s.desc.width, s.desc.height, static_cast<double>(read_ns) / 1e6, g_first_use);
        }
    }
}

void finish_batch(Renderer& r, Renderer::Batch& b);

// A surface's image to its staging buffer, at the game's size (blitted down first at a larger render resolution). The
// image is in TRANSFER_SRC_OPTIMAL.
void surface_to_staging(VkCommandBuffer cmd, SurfaceEntry& s, uint32_t y0, uint32_t y1) {
    // (Only rows [y0, y1), those drawn since the last write-back, which are all surface_to_guest takes from the buffer: a
    // small pass in the corner of a large buffer brought back all of it.)
    y1 = std::min(y1, s.desc.height), y0 = std::min(y0, y1) & ~3u;
    if (y0 >= y1) return;
    ensure_staging(s);
    VkBufferImageCopy copies[2];
    const uint32_t n = surface_copies(s, copies, y0, y1);
    VkImage from = s.image.image;
    if (s.native.image) {
        Barriers b(cmd);
        b.add(s.native.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects(s)), b.give();
        blit_surface(cmd, s, s.image.image, s.native.image, false);
        b.add(s.native.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects(s)), b.give();
        from = s.native.image;
    }
    vkCmdCopyImageToBuffer(cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.staging.buffer, n, copies);
    g_stats.copied_bytes += s.staging_bytes / s.desc.height * (y1 - y0);
}

void destroy_surface_image(Renderer& r, host::Image& im);
// No memory for the pictures between the game's: none are drawn until the setting has been off (between_turn, which gives what they
// have back at this very flip).
void no_pictures_between(Renderer& r) {
    if (std::exchange(r.no_between, true)) return;
    r.between_back = false;
    qilin::rt::log("renderer: no pictures between the game's from here on: no graphics memory for them");
}
// A surface's second image (its native one), and where there is no memory for it its first let go of too: without the other,
// what is drawn there would go to guest memory at the wrong size.
template <typename Make>
void make_native(Renderer& r, SurfaceEntry& e, Make&& make) {
    try {
        e.native = make();
    } catch (const LeftOut&) {
        destroy_surface_image(r, e.image);
        throw;
    }
}

// A surface's image, as host::Image::create makes one but its memory from the surfaces' pool (Renderer::surface_pool):
// its own if it is drawn into, else in a block (or its own, larger than a block's quarter). `cube`: six layers, its view
// the cube.
host::Image surface_image(Renderer& r, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, bool cube = false) {
    const host::Gpu& gpu = *r.gpu;
    host::Image im;
    im.format = format, im.width = width, im.height = height, im.levels = 1;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D, ici.format = format, ici.extent = {width, height, 1};
    ici.flags = cube ? VkImageCreateFlags{VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT} : VkImageCreateFlags{0};
    ici.mipLevels = 1, ici.arrayLayers = cube ? 6u : 1u, ici.samples = VK_SAMPLE_COUNT_1_BIT, ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage, ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    host::check(vkCreateImage(gpu.device, &ici, nullptr, &im.image), "vkCreateImage");
    if (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        // (At a larger render resolution than the game's there is always a smaller one: the draw is left out, and the next frame
        // drawn a step smaller. The game ended here, and only its next start asked for less.)
        // (Nor does the game need the pictures between its own, nor the reflections' six faces in one image.)
        // (At the game's own resolution those go before the wide picture does.)
        const bool can_shrink = r.scale > 1 || (r.wide > 1.0f && !r.replaying);
        if ((can_shrink && r.scale_short) || !r.surface_pool.bind_own(gpu, im.image, im.memory, [&r] { let_go_of_spares(r, true); }, can_shrink || r.replaying || cube)) {
            im.destroy(gpu);
            if (cube) return {};
            if (!can_shrink) no_pictures_between(r), leave_out("no graphics memory for the pictures between the game's");
            r.scale_short = true;
            leave_out("no graphics memory for a %ux%u picture at %ux the game's resolution", width, height, r.scale);
        }
    } else {
        // (The smaller picture beside a larger one, for guest memory: without it the larger is of no use either.)
        const auto slot = r.surface_pool.try_bind(gpu, im.image, im.memory, [&r] { let_go_of_spares(r, true); });
        if (!slot) {
            im.destroy(gpu);
            if (r.scale == 1 && r.replaying) no_pictures_between(r);
            else r.scale_short = true;
            leave_out("no graphics memory for a %ux%u picture beside the one %ux the game's resolution", width, height, r.scale);
        }
        r.surface_slots[im.image] = *slot;
    }
    // (One only copied to and from, SurfaceEntry::native, has no view: Vulkan allows none.)
    if (!(usage & ~VkImageUsageFlags{VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT})) return im;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = im.image, vci.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, vci.format = format;
    vci.subresourceRange = {host::is_depth(format) ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, 1, 0, cube ? 6u : 1u};
    host::check(vkCreateImageView(gpu.device, &vci, nullptr, &im.view), "vkCreateImageView");
    return im;
}

// The texture sets kept that hold a surface's view, sampled as it was, let go with it: another image's view may have its
// handle next.
void drop_sets_with(Renderer& r, VkImageView view) {
    if (!view) return;
    std::erase_if(r.lasting_sets, [&](const auto& entry) {
        const TextureSetKey& k = entry.first;
        if (std::find(k.views.begin(), k.views.begin() + k.count, view) == k.views.begin() + k.count) return false;
        vkFreeDescriptorSets(r.gpu->device, r.lasting_pool, 1, &entry.second.set);
        return true;
    });
}

// And let go (no batch in flight using it): its place in the pool given back.
void destroy_surface_image(Renderer& r, host::Image& im) {
    ++r.images_gone;
    drop_sets_with(r, im.view);
    if (const auto it = r.surface_slots.find(im.image); it != r.surface_slots.end()) {
        const TexturePool::Slot slot = it->second;
        r.surface_slots.erase(it);
        im.destroy(*r.gpu);  // (its memory, if a block's, isn't the image's to free)
        r.surface_pool.release(slot);
    } else {
        im.destroy(*r.gpu);
    }
    im = {};
}

// A surface's own image let go, or its layer of a cube's (the image itself once no surface is left in it). No batch in
// flight using either.
void let_go_of_image(Renderer& r, SurfaceEntry& e) {
    if (!e.cube) return destroy_surface_image(r, e.image);
    drop_sets_with(r, e.image.view);
    vkDestroyImageView(r.gpu->device, e.image.view, nullptr);
    e.image = {};
    SurfaceCube* const cube = std::exchange(e.cube, nullptr);
    e.layer = 0;
    if (--cube->members) return;
    destroy_surface_image(r, cube->image);
    std::erase_if(r.cubes, [&](const auto& held) { return held.get() == cube; });
}

// Whether six surfaces are the layers of one cube, in order.
bool is_cube(std::span<SurfaceEntry* const> faces) {
    for (uint32_t k = 0; k < faces.size(); ++k)
        if (!faces[k]->cube || faces[k]->cube != faces[0]->cube || faces[k]->layer != k) return false;
    return faces.size() == 6;
}

// Six surfaces a draw of the batch just flushed sampled as a cube map (copied into one, a face at a time, every time any of
// them had been drawn) made the layers of one image: from now on they are drawn there and sampled there. Between batches,
// so that each image is as the last one submitted leaves it, which is what a write-back from another thread takes it for.
// (Once for a cube map: the GPU is waited for, as when a surface is grown, and the images they had are let go.)
void group_cube(Renderer& r) {
    const std::array<SurfaceEntry*, 6> faces = std::exchange(r.cube_wanted, {});
    if (!faces[0]) return;
    const host::Gpu& gpu = *r.gpu;
    const uint32_t side = faces[0]->image.width;
    const VkFormat format = faces[0]->image.format;
    for (const SurfaceEntry* s : faces)
        if (!s->image.image || s->native.image || s->shadow || s->image.width != side || s->image.height != side || s->image.format != format) return;
    const Clock::time_point start = Clock::now();
    auto cube = std::make_unique<SurfaceCube>();
    cube->image = surface_image(r, side, side, format,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, true);
    if (!cube->image.image) return;  // (no memory for it: its faces go on being copied)
    std::array<host::Image, 6> layers;
    for (uint32_t k = 0; k < 6; ++k) {
        layers[k] = cube->image, layers[k].memory = VK_NULL_HANDLE;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = cube->image.image, vci.viewType = VK_IMAGE_VIEW_TYPE_2D, vci.format = format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, k, 1};
        host::check(vkCreateImageView(gpu.device, &vci, nullptr, &layers[k].view), "vkCreateImageView");
    }
    {
        // (The write-backs' command buffer, and their lock: none of them takes a surface's image while it changes.)
        const std::lock_guard pending_lock(g_pending_mutex);
        host::check(vkResetCommandBuffer(r.demand_cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        host::check(vkBeginCommandBuffer(r.demand_cmd, &begin), "vkBeginCommandBuffer");
        Barriers around(r.demand_cmd);
        for (const SurfaceEntry* s : faces)
            if (s->submitted != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
                around.add(s->image.image, s->submitted, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->submitted, aspects(*s), s->layer);
        around.add(cube->image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        around.give();
        for (uint32_t k = 0; k < 6; ++k) {
            VkImageCopy copy{};
            copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, faces[k]->layer, 1}, copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, k, 1};
            copy.extent = {side, side, 1};
            vkCmdCopyImage(r.demand_cmd, faces[k]->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cube->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
        around.add(cube->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL), around.give();
        host::check(vkEndCommandBuffer(r.demand_cmd), "vkEndCommandBuffer");
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1, submit.pCommandBuffers = &r.demand_cmd;
        {
            const std::lock_guard lock(*r.queue);
            renderer_submit(r, submit, VK_NULL_HANDLE, "new render-surface initialization");
            host::check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");  // (the images they had may be in use by a batch)
        }
        for (uint32_t k = 0; k < 6; ++k) {
            SurfaceEntry& s = *faces[k];
            let_go_of_image(r, s);
            s.image = layers[k], s.cube = cube.get(), s.layer = k, ++cube->members;
            s.layout = s.submitted = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        r.cubes.push_back(std::move(cube));
    }
    qilin::rt::log("renderer: the cube map at %08x (%ux%u) is drawn and sampled in one image, its faces no longer copied (made in %.2f ms)", faces[0]->desc.address, side,
                   side, static_cast<double>(since(start)) / 1e6);
}

// All that a surface has on the GPU let go of, as if it had never been drawn: made again at its next use, from guest memory (where
// what it held is written back already). Nothing on the GPU using it.
void drop_images(Renderer& r, SurfaceEntry& e) {
    const host::Gpu& gpu = *r.gpu;
    if (e.attachment_view) vkDestroyImageView(gpu.device, e.attachment_view, nullptr), e.attachment_view = VK_NULL_HANDLE;
    if (e.image.image) let_go_of_image(r, e);
    if (e.native.image) destroy_surface_image(r, e.native);
    if (e.staging.buffer) e.staging.destroy(gpu);
    e.staging = {};
    e.by_buffer = false;
    e.resident = false, e.written_hash = 0, e.one_colour = false, e.staging_batch = UINT64_MAX;
    e.layout = e.submitted = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;  // (a new image's: SurfaceEntry::layout)
    ++e.version;
    e.clean();
    e.drawn_x0 = e.drawn_y0 = UINT32_MAX, e.drawn_x1 = e.drawn_y1 = 0;
}

// Between frames: the render resolution and the picture's width as the settings have them now, or a step less where the GPU's
// memory doesn't hold it, by what the card says is left, or because it was found so. What the surfaces hold goes to guest
// memory, and their images are made again at the new size as each is next used; so the picture goes on, and what the game drew
// once and keeps is a little softer until it draws it again.
void take_size(Renderer& r) {
    const uint32_t asked = g_render_scale.load(std::memory_order_relaxed);
    const float asked_wide = g_widescreen.load(std::memory_order_relaxed);
    const PictureExtras extras = picture_extras();
    const bool again = g_scale_again.exchange(false, std::memory_order_relaxed);
    const bool players = again || asked != r.scale_asked || asked_wide != r.wide_asked;
    if (players || extras != r.extras) {
        // (More is asked for: does the memory hold it? Where it doesn't, less from the start, and not after the game crawled.
        // What was found not to fit while it was drawn stays so until the player asks: what else takes memory comes and goes by itself,
        // on a phone that is hot for one, and the picture would go up and down with it.)
        if (players) r.scale_found = 4, r.wide_found = 4.0f;
        r.scale_asked = asked, r.wide_asked = asked_wide, r.scale_most = r.scale_found;
        const PictureSize wish = fitting_picture(std::min(asked, r.scale_most), asked_wide, r.image_most);
        if (wish.scale > 1 && r.care < 2 && picture_bytes(wish.scale, wish.wide, extras) > picture_bytes(r.scale, r.wide, r.extras)) {
            r.scale_most = scale_in_memory(*r.gpu, wish.scale, wish.wide, extras, {r.scale, r.wide}, r.extras);
            if (r.scale_most < wish.scale) say_scale_refused(*r.gpu, wish.scale, r.scale_most);
        }
        r.extras = extras, r.memory_turn = r.memory_over = 0;
    }
    // Every two seconds or so: more in use than the card has for this program (another took it meanwhile), and the driver moves
    // the pictures to and fro between its memory and the computer's. Textures long unused are let go of first; a step less where
    // it goes on for ten (memory_step). (Not while
    // another program is in front: the system then gives this one less, for as long.)
    if (constexpr uint32_t kTurn = 120; ++r.memory_turn % kTurn == 0) {
        const GraphicsMemory m = graphics_memory(*r.gpu);
        if (r.memory_turn == kTurn && (r.scale > 1 || r.wide > 1.0f))
            qilin::rt::log("renderer: %llu MB of graphics memory in use at %ux, of the %llu this program may have", static_cast<unsigned long long>(m.used >> 20), r.scale,
                           static_cast<unsigned long long>(m.may >> 20));
        r.memory_over = m.told && m.used > m.may && g_in_front.load(std::memory_order_relaxed) ? r.memory_over + 1 : 0;
        r.most_texture_bytes = most_texture_bytes(m, !(r.native_texels & kNativeBc));
        const auto in_use = [&](const char* then) {
            qilin::rt::log("renderer: %llu MB of graphics memory in use, and this program may have %llu%s", static_cast<unsigned long long>(m.used >> 20),
                           static_cast<unsigned long long>(m.may >> 20), then);
        };
        // (A few textures a look, their images destroyed a few a flush and the blocks they leave at the next look: nothing has failed for
        // want of memory, and hundreds at once were a flush of 232 ms.)
        if (r.memory_over) let_go_of_empty_blocks(r);
        switch (memory_step(r.memory_over, r.scale > 1)) {
        case MemoryStep::none: break;
        case MemoryStep::textures: let_go_of_unused_textures(r, SIZE_MAX, UINT64_MAX, kEvictedPerLook); break;
        case MemoryStep::smaller: in_use(""), r.scale_short = true, r.memory_over = 0; break;
        case MemoryStep::say: in_use(": the driver keeps the rest in the computer's, which is slower (another program closed needs less)"); break;
        }
    }
    // (At the game's own resolution, a wide picture is what can still be smaller.)
    const bool narrower = r.scale_short && r.scale == 1;
    if (narrower) r.wide_found = 1.0f;
    if (r.scale_short) r.scale_most = r.scale_found = std::max(r.scale - 1, 1u);
    g_scale_answered.store(asked, std::memory_order_relaxed);
    // (A driver that stopped again and again is drawn for as carefully as can be: renderer_start.)
    const PictureSize fits = fitting_picture(r.care > 1 ? 1 : std::min(asked, r.scale_most), r.care > 1 ? 1.0f : std::min(asked_wide, r.wide_found), r.image_most);
    const uint32_t wanted = fits.scale;
    if (wanted == r.scale && fits.wide == r.wide) {
        r.scale_short = false;
        return;
    }
    const Clock::time_point start = Clock::now();
    renderer_flush("another render resolution");
    for (Renderer::Batch& b : r.batches) finish_batch(r, b);
    {
        const std::lock_guard lock(g_pending_mutex);
        write_back_pages(0, uint64_t{1} << 32);
        {
            const std::lock_guard queue_lock(*r.queue);
            host::check(vkQueueWaitIdle(r.gpu->queue), "vkQueueWaitIdle");
        }
        for (auto& [key, e] : r.surfaces) drop_images(r, e);
        for (auto& [key, e] : r.shadows) drop_images(r, e), e.shadow_replay = 0;
        r.cube_wanted = {}, r.cubes_made.clear();
        r.surface_pool.let_go(*r.gpu);
        r.blit_down.let_go(*r.gpu), r.stretch_aside.let_go(*r.gpu);
        if ((fits.wide > 1.0f) != (r.wide > 1.0f)) {  // (each made for a wide picture, or for one never wide)
            for (const auto& [key, pipeline] : r.fsr3.motion_pipelines) vkDestroyPipeline(r.gpu->device, pipeline, nullptr);
            r.fsr3.motion_pipelines.clear();
        }
    }
    r.replay_matched = false;
    if (narrower) g_width_lowered.store(true, std::memory_order_relaxed);
    else if (r.scale_short) g_scale_lowered.store(wanted, std::memory_order_relaxed);
    if (fits.wide != r.wide) qilin::rt::log("renderer: the picture %.4g times as wide as the game's 16:9 from here on, %.4g before", static_cast<double>(fits.wide), static_cast<double>(r.wide));
    qilin::rt::log("renderer: %ux the game's resolution from here on, %ux before (asked: %ux%s; %.1f ms)", wanted, r.scale, asked,
                   r.scale_short ? ", which the graphics memory doesn't hold" : "", static_cast<double>(since(start)) / 1e6);
    r.scale = wanted, r.wide = fits.wide, r.scale_short = false, r.memory_turn = 0;
    g_scale_now.store(wanted, std::memory_order_relaxed), g_wide_now.store(fits.wide, std::memory_order_relaxed);
}

// A surface drawn larger than its image so far: the batch flushed, everything on the GPU finished (the image may be in
// use), what the image holds written back, and the image dropped, to be made again at the larger size (from guest
// memory, at its next use).
void grow_surface(Renderer& r, SurfaceEntry& e, uint32_t width, uint32_t height) {
    const host::Gpu& gpu = *r.gpu;
    const Clock::time_point grow_start = Clock::now();
    ++g_stats.surface_grows;
    renderer_flush("a surface grown");
    for (Renderer::Batch& b : r.batches) finish_batch(r, b);
    if (lazy_writeback()) {
        const std::lock_guard lock(g_pending_mutex);
        if (e.pending) write_back_pages(e.page_from, e.page_to);
    }
    {
        const std::lock_guard lock(*r.queue);
        host::check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");
    }
    drop_images(r, e);
    e.desc.width = std::max(e.desc.width, width), e.desc.height = std::max(e.desc.height, height);
    g_stats.surface_grow_ns += since(grow_start);
}

// A surface's image's pixels across to the game's: the render scale, and wider still where it is the display buffers'
// size and the picture is wide (renderer_set_widescreen).
void set_xk(const Renderer& r, SurfaceEntry& e) {
    e.wide = r.wide > 1.0f && (is_display_size(e.desc) || e.screen_copy);
    e.xk = static_cast<float>(r.scale) * (e.wide ? r.wide : 1.0f);
}

// The entry by its key: the game's surfaces', or while an interpolated frame is drawn its own (begun the size of the
// game's surface).
// (The last few asked for are found without the maps: every draw asks for its colour and its depth surface, and most are the
// draw's before. The entries stay where they are for the renderer's life.)
SurfaceEntry& find_entry(Renderer& r, const std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>& key);
SurfaceEntry& entry_for(Renderer& r, const std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>& key) {
    for (const Renderer::RecentEntry& e : r.recent_entries)
        if (e.entry && e.key == key && e.replaying == r.replaying) return *e.entry;
    SurfaceEntry& found = find_entry(r, key);
    r.recent_entries[r.next_recent_entry++ % r.recent_entries.size()] = {key, r.replaying, &found};
    return found;
}
SurfaceEntry& find_entry(Renderer& r, const std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>& key) {
    if (!r.replaying) return r.surfaces[key];
    SurfaceEntry& e = r.shadows[key];
    if (!e.shadow) {
        e.shadow = true;
        if (const auto real = r.surfaces.find(key); real != r.surfaces.end()) e.real = &real->second, e.desc = real->second.desc;
    }
    return e;
}

Fsr3State::Key colour_key(const Surface& c) { return {c.address, c.format, c.pitch, 0}; }

// A surface's image made, begun at `start`: counted for RR7_FRAME_TIMES, and in the log when it took a millisecond or more
// (the first 24), to tell what holds a scene's first frame. (Its staging buffer is made when first needed: ensure_staging.)
void note_surface_made(const SurfaceEntry& e, const char* what, Clock::time_point start) {
    const uint64_t ns = since(start);
    ++g_stats.surface_images, g_stats.surface_image_ns += ns;
    static unsigned told = 0;
    if (ns >= 1000000 && told < 24) {
        ++told;
        qilin::rt::log("renderer: a %s surface at %08x (%ux%u) made in %.2f ms", what, e.desc.address, e.desc.width, e.desc.height, static_cast<double>(ns) / 1e6);
    }
}

// The surface entry kept for a colour surface (its memory, whatever part of it is drawn now), its image made the first
// time, or again larger.
SurfaceEntry& colour_entry(Renderer& r, const Surface& c) {
    uint32_t pixel_bytes = 0;
    const VkFormat format = surface_format(c.format, pixel_bytes);
    SurfaceEntry& e = entry_for(r, colour_key(c));
    if (e.image.image && (c.width > e.desc.width || c.height > e.desc.height)) grow_surface(r, e, c.width, c.height);
    if (!e.image.image) {
        const uint32_t width = std::max(e.desc.width, c.width), height = std::max(e.desc.height, c.height);
        e.desc = c, e.desc.width = width, e.desc.height = height;
        // (A development aid: surfaces in main memory, where the game's commands also are, as each is first drawn.)
        if (c.address < 0xC0000000u && !e.shadow)
            qilin::rt::log("(surface) colour at %08x %ux%u pitch %u format %u, in main memory", c.address, width, height, c.pitch, c.format);
        set_xk(r, e);
        // (Sampled too: FSR 3 reads its scene's colour and depth.)
        const Clock::time_point made_start = Clock::now();
        e.image = surface_image(r, e.hx(width), height * r.scale, format,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        if (r.scale > 1 || e.wide) make_native(r, e, [&] { return surface_image(r, width, height, format, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT); });
        e.staging_bytes = VkDeviceSize{width} * height * 4, e.fresh = true;
        note_surface_made(e, "colour", made_start);
    }
    return e;
}

// And for a depth-stencil surface (Z24S8), with its view of both aspects.
SurfaceEntry& depth_entry(Renderer& r, const Surface& z) {
    SurfaceEntry& e = entry_for(r, {z.address, 0x100 | z.format, z.pitch, 0});
    if (e.image.image && (z.width > e.desc.width || z.height > e.desc.height)) grow_surface(r, e, z.width, z.height);
    if (!e.image.image) {
        const host::Gpu& gpu = *r.gpu;
        const uint32_t width = std::max(e.desc.width, z.width), height = std::max(e.desc.height, z.height);
        e.desc = z, e.desc.width = width, e.desc.height = height, e.depth = true;
        if (z.address < 0xC0000000u && !e.shadow) qilin::rt::log("(surface) depth at %08x %ux%u pitch %u, in main memory", z.address, width, height, z.pitch);
        set_xk(r, e);
        const bool sampled = r.depth_sampled;
        const Clock::time_point made_start = Clock::now();
        e.image = surface_image(r, e.hx(width), height * r.scale, r.depth_format,
                                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                    (sampled ? VkImageUsageFlags{VK_IMAGE_USAGE_SAMPLED_BIT} : VkImageUsageFlags{0}));
        e.by_buffer = (r.scale > 1 || e.wide) && !r.depth_blits;
        if ((r.scale > 1 || e.wide) && r.depth_blits)
            make_native(r, e, [&] { return surface_image(r, width, height, r.depth_format, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT); });
        e.staging_bytes = VkDeviceSize{e.staged_width()} * height * e.staged_rows() * 5, e.fresh = true;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = e.image.image, vci.viewType = VK_IMAGE_VIEW_TYPE_2D, vci.format = r.depth_format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
        host::check(vkCreateImageView(gpu.device, &vci, nullptr, &e.attachment_view), "vkCreateImageView");
        note_surface_made(e, "depth", made_start);
    }
    return e;
}

// A clear a rendering instance may begin with: made its attachments' load operations if the instance is begun for it and
// the rectangle covers its area (on a tiler, what is cleared as it begins is never read from memory); what is left (`*_done`
// false) is the caller's to clear with vkCmdClearAttachments.
struct LoadClear {
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool color = false, depth = false, stencil = false;
    VkClearValue color_value{}, depth_value{};
    bool color_done = false, depth_done = false, stencil_done = false;
};

void mark_surface_touched(Renderer& r, SurfaceEntry& surface) {
    surface.touched = true;
    r.touched.push_back(&surface);
    const uint64_t address = surface.desc.address;
    r.touched_first = std::min(r.touched_first, address);
    r.touched_end = std::max(r.touched_end, address + surface_bytes(surface.desc));
}

// A rendering instance open on these surfaces (either may be absent, not both), each brought from guest memory as the
// batch first draws to it (`discard_*`: unless the batch begins by replacing every pixel of it).
// `writes`: what is written next (kWritesColour, kWritesDepth). `key`: how it begins, for a draw (Renderer::PassSeen; 0: all is
// stored). An attachment that nothing writes needn't be stored as the instance ends: its image holds what it did (a phone's GPU
// wrote its tiles out for nothing, 8 MB for a 1920x1080 depth surface). Whether anything will is known only at its end, and must be
// told as it begins: guessed by what the last ones that began so did, and where the guess is wrong the instance is ended before the
// write and another begun, that stores it.
// `before`: barriers the caller has left to give (of what the draw samples), given with the surfaces' own in one call. (They may
// wait behind what surface_from_guest records: it touches the surfaces drawn to, which the draw doesn't sample as they are.)
void open_rendering(Renderer& r, SurfaceEntry* target, SurfaceEntry* depth, bool discard_target, bool discard_depth, uint32_t writes, LoadClear* clear = nullptr,
                    uint64_t key = 0, Barriers* before = nullptr) {
    const VkCommandBuffer cmd = r.cmd;
    const bool first_touch = target && !target->touched, depth_first_touch = depth && !depth->touched;
    if ((r.pass_unstored & writes) && r.rendering == target && r.rendering_depth == depth) {
        r.pass_written |= writes;  // (all it needs know: that its guess was wrong)
        end_rendering(r);
        if (parts_timed()) ++g_frame_counts.passes_again;
    }
    if (first_touch || depth_first_touch || r.rendering != target || r.rendering_depth != depth) end_rendering(r);
    Barriers own(cmd);
    Barriers& barriers = before ? *before : own;
    if (first_touch || depth_first_touch) {
        const Clock::time_point upload_start = Clock::now();
        if (first_touch) {
            surface_from_guest(cmd, *target, discard_target, barriers);
            mark_surface_touched(r, *target);
        }
        if (depth_first_touch) {
            surface_from_guest(cmd, *depth, discard_depth, barriers);
            mark_surface_touched(r, *depth);
        }
        g_stats.upload_ns += since(upload_start);
    }
    if (r.rendering == target && r.rendering_depth == depth && (target || depth)) {
        r.pass_written |= writes;
        return;
    }
    uint32_t unstored = 0;
    if (key && !r.care)  // (drawn carefully, all is stored)
        if (const Renderer::PassSeen& seen = r.passes_seen[key >> 56]; seen.key == key)
            for (uint32_t i = 0; i < 2; ++i)
                if (!(writes & (1u << i)) && seen.unwritten[i] == kPassesUnwritten && (i == 0 ? target : depth)) unstored |= 1u << i;
    const auto store = [&](uint32_t what) { return unstored & what ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE; };
    // (Between rendering instances on a surface, its earlier draws are made visible to the next.)
    if (target && !first_touch) move_surface(r, barriers, *target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (depth && !depth_first_touch) move_surface(r, barriers, *depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    barriers.give();
    // (Every attachment written is stored: its image is the surface's only copy until it is written back, and the next batch may
    // draw on it again.)
    VkRenderingAttachmentInfo depth_attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (depth) {
        depth_attachment.imageView = depth->attachment_view, depth_attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, depth_attachment.storeOp = store(kWritesDepth);
    }
    VkRenderingAttachmentInfo stencil_attachment = depth_attachment;
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    // (Both images hold at least the clip drawn; either may be larger, from a larger clip drawn before: the area is what
    // both have.)
    uint32_t area_width = UINT32_MAX, area_height = UINT32_MAX;
    for (const SurfaceEntry* e : {target, depth})
        if (e) area_width = std::min(area_width, e->desc.width), area_height = std::min(area_height, e->desc.height);
    uint32_t host_width = UINT32_MAX;
    for (const SurfaceEntry* e : {target, depth})
        if (e) host_width = std::min(host_width, e->hx(area_width));
    r.area_xk = (target ? target : depth)->xk;
    rendering.renderArea = {{0, 0}, {host_width, area_height * r.scale}};
    rendering.layerCount = 1;
    r.area_width = area_width, r.area_height = area_height;
    if (target) {
        attachment.imageView = target->image.view, attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, attachment.storeOp = store(kWritesColour);
        rendering.colorAttachmentCount = 1, rendering.pColorAttachments = &attachment;
    }
    if (clear && clear->x0 == 0 && clear->y0 == 0 && clear->x1 >= area_width && clear->y1 >= area_height) {
        if (target && clear->color) attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, attachment.clearValue = clear->color_value, clear->color_done = true;
        if (depth && clear->depth) depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, clear->depth_done = true;
        if (depth && clear->stencil) stencil_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, clear->stencil_done = true;
        depth_attachment.clearValue = stencil_attachment.clearValue = clear->depth_value;
    }
    if (depth) rendering.pDepthAttachment = &depth_attachment, rendering.pStencilAttachment = &stencil_attachment;
    {
        // (Noted whether or not the GPU marks them: the first loss of the device is the one most players report, and its log said
        // nothing of what was drawn.)
        Renderer::Pass& pass = r.passes[++r.passes_begun % r.passes.size()];
        pass = {};
        pass.batch = r.flushes, pass.width = host_width, pass.height = area_height * r.scale;
        pass.colour = target ? target->desc.address : 0, pass.depth = depth ? depth->desc.address : 0;
        if (r.marks.buffer) mark(r, 0, r.passes_begun);
        r.pass_marked = true;
    }
    vkCmdBeginRendering(cmd, &rendering);
    r.rendering = target;
    r.rendering_depth = depth;
    r.pass_key = key, r.pass_unstored = unstored, r.pass_written = writes;
    if (unstored && parts_timed()) g_frame_counts.unstored += static_cast<uint64_t>(std::popcount(unstored));
}

// A development aid (RR7_FRAME_TIMES): a texture about to be copied from the surfaces it is (`from` the first), counted by why;
// and each kind of it told once, the first 24.
void note_surface_copy(const Renderer& r, CachedTexture& t, CopyReason why, const SurfaceEntry& from, uint32_t width, uint32_t height, uint32_t faces, const SurfaceEntry& target) {
    ++g_frame_counts.copied, ++g_frame_counts.copied_why[why], g_frame_counts.copied_bytes[why] += uint64_t{width} * height * 4 * faces;
    if (std::exchange(t.copied_batch, r.flushes) == r.flushes) ++g_frame_counts.copied_again;
    static std::array<std::array<uint32_t, 5>, 24> told;
    static size_t count = 0;
    const std::array<uint32_t, 5> kind{why, from.desc.address, target.desc.address, width, height};
    if (count == told.size() || std::find(told.begin(), told.begin() + static_cast<ptrdiff_t>(count), kind) != told.begin() + static_cast<ptrdiff_t>(count)) return;
    told[count++] = kind;
    qilin::rt::log("renderer: a %ux%u texture%s copied from the %ux%u surface at %08x (its image %ux%u) for a draw to the %ux%u one at %08x: %s", width, height, faces == 6 ? " (a cube map)" : "",
                   from.desc.width, from.desc.height, from.desc.address, from.image.width, from.image.height, target.desc.width, target.desc.height, target.desc.address, kCopyReasonNames[why]);
}

// A texture's hash taken (or its watch found unbroken) in the batch being recorded. (Those in the list are all used in this
// batch, so none is let go while it is this batch's: eviction takes only those long unused.)
void mark_checked(Renderer& r, CachedTexture& t) {
    if (r.checked_batch != r.flushes) r.checked_now.clear(), r.checked_batch = r.flushes;
    if (t.checked != r.flushes) r.checked_now.push_back(&t);
    t.checked = r.flushes, t.looked = r.reads;
    r.checked_pages.mark(r.flushes, t.address, t.bytes);
}

// A texture decoded from guest memory (`hash` its bytes' now), counted by why (Renderer::DecodeCensus).
void note_decode(Renderer::DecodeCensus& c, const std::array<uint32_t, 6>& key, uint64_t hash, size_t bytes, bool packs, bool changed) {
    if (!draws_timed()) return;  // (for a timed run's report: its keys were kept for every texture ever decoded)
    using Census = Renderer::DecodeCensus;
    const std::lock_guard lock(c.mutex);
    const auto [it, first] = c.keys.try_emplace(key);
    Census::Key& k = it->second;
    Census::Why why = Census::kFirst;
    if (packs) why = Census::kPacks;
    // (A film's plane decoded unhashed has hash 0: changed, never "back".)
    else if (!first && changed) why = hash && std::ranges::find(k.hashes, hash) != k.hashes.end() ? Census::kReturned : Census::kChanged;
    else if (!first) why = Census::kAgain;
    ++c.count[why], c.bytes[why] += bytes;
    ++k.decodes, k.bytes += bytes, ++k.why[why];
    k.hashes[k.next++ % k.hashes.size()] = hash;
}

// The batch's uploads ahead of its draws into its command buffer for them, as the batch is flushed: whether there are any.
// (Its arena is written by then, and an image or a kept run's place is uploaded to once at most this way in a batch.)
bool record_uploads(Renderer& r) {
    if (r.ahead.empty() && r.kept_copies.empty()) return false;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    host::check(vkBeginCommandBuffer(r.uploads, &begin), "vkBeginCommandBuffer");
    if (!r.ahead.empty()) {
        static std::vector<VkImageMemoryBarrier2> barriers;  // (kept between flushes: the RSX's thread)
        barriers.clear();
        // (What it waits for: the draws of batches before that sampled the images.)
        for (const Renderer::AheadUpload& u : r.ahead)
            barriers.push_back(image_barrier(u.image, u.from, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
        image_barriers(r.uploads, barriers);
        for (const Renderer::AheadUpload& u : r.ahead)
            vkCmdCopyBufferToImage(r.uploads, r.arena.buffer, u.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(u.regions), r.ahead_regions.data() + u.first_region);
        barriers.clear();
        for (const Renderer::AheadUpload& u : r.ahead)
            barriers.push_back(image_barrier(u.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        image_barriers(r.uploads, barriers);
        r.ahead.clear(), r.ahead_regions.clear();
    }
    if (!r.kept_copies.empty()) {
        std::ranges::stable_sort(r.kept_copies, {}, &Renderer::KeptCopy::block);
        static std::vector<VkBufferCopy> regions;
        for (size_t i = 0; i < r.kept_copies.size();) {
            const int32_t block = r.kept_copies[i].block;
            regions.clear();
            for (; i < r.kept_copies.size() && r.kept_copies[i].block == block; ++i) regions.push_back(r.kept_copies[i].region);
            vkCmdCopyBuffer(r.uploads, r.arena.buffer, r.vertex_keep.buffer(block), static_cast<uint32_t>(regions.size()), regions.data());
        }
        r.kept_copies.clear();
        // (Before any draw reads them.)
        VkMemoryBarrier2 copied{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        copied.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, copied.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        copied.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
        copied.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.memoryBarrierCount = 1, dependency.pMemoryBarriers = &copied;
        vkCmdPipelineBarrier2(r.uploads, &dependency);
    }
    host::check(vkEndCommandBuffer(r.uploads), "vkEndCommandBuffer");
    return true;
}
// A kept run's place let go: freed once the batch being recorded (which may have drawn from it) is no longer in flight.
void drop_kept(Renderer& r, KeptRun& k) {
    if (k.block < 0) return;
    r.kept_freed.push_back({k.block, k.at, k.size, r.flushes, r.flips});
    k.block = -1;
}
// The run's bytes found as it holds them, in the batch being recorded (renderer_guest_written may undo that). `waiting`: it is to
// be watched with the batch's (watch_waiting), and else is hashed again once the game may have written there.
void mark_kept(Renderer& r, KeptRun& k, bool waiting) {
    if (r.kept_batch != r.flushes) r.kept_now.clear(), r.kept_batch = r.flushes;
    if (k.checked != r.flushes) r.kept_now.push_back(&k);
    k.checked = r.flushes, k.looked = r.reads;
    r.read_unwatched = r.read_unwatched || !waiting;
    r.checked_pages.mark(r.flushes, k.address, k.bytes);
}
// Whether what the batch read before is still so with no look at it: watched, or the game not told since that it may write there.
bool still_as_read(const Renderer& r, const Watch& w, bool watched) { return w.checked == r.flushes && (watched || w.looked == r.reads); }
// The game may write over what the RSX has read once it is told so: by get, a label or the reference, each of which comes
// after the draws' vertices are read (renderer_vertices_read) or the batch is submitted. So what is read in a batch is watched
// from before the first of those, all of it together: its pages, much of them side by side, in a few calls into the system, where a
// call or more for each run took longer than converting it. (What the RSX itself writes there before that undoes `checked`:
// renderer_guest_written.)
void watch_waiting(Renderer& r) {
    if (r.to_watch.empty()) return;
    const auto before = [](const Renderer::ToWatch& a, const Renderer::ToWatch& b) { return a.address != b.address ? a.address < b.address : std::less<>()(a.watch, b.watch); };
    if (!std::ranges::is_sorted(r.to_watch, before)) std::ranges::sort(r.to_watch, before);
    r.watched_now.clear();
    const Watch* last = nullptr;
    for (const Renderer::ToWatch& t : r.to_watch) {
        if (t.watch != last && t.watch->checked == r.flushes && !t.watch->registered && t.watch->bytes) r.watched_now.push_back(t.watch);
        last = t.watch;
    }
    r.to_watch.clear();
    if (!r.watched_now.empty()) watch_pages(r.watched_now);
}
// Whether what is read from these guest bytes for the first time, or anew, is to be watched from now on without being hashed.
bool watch_at_sight(const Renderer& r, const Watch& w, uint32_t address, uint64_t bytes) {
    if (!write_watch() || !worth_watching(w, r.flushes)) return false;
    const uint64_t page = guest_page_size();
    return !g_watched_pages.lately_written(address / page, (address + bytes + page - 1) / page, r.flushes);
}
// How a run is watched from here on: not at all, from now (its pages read-only already), or with the batch's (watch_waiting).
enum class Watching : uint8_t { no, now, waiting };
void stop_watching(Renderer& r, KeptRun& k, Watching& how) {
    if (how == Watching::now) unwatch(k);
    else if (how == Watching::waiting && !r.to_watch.empty() && r.to_watch.back().watch == &k) r.to_watch.pop_back();  // (given just now)
    how = Watching::no;
}
// Whether a run's guest bytes hash as they did when it was last looked at. Watched if this finds it unchanged once more: with
// the batch's or, where none has begun, its pages made read-only before it is hashed (a write between the two faults rather than
// going unseen; the watch dropped if the bytes have changed). Its place is let go if they have changed.
bool run_unchanged(Renderer& r, KeptRun& k, ReadAgain what, uint32_t address, uint64_t bytes, Watching& how) {
    const bool was_watched = k.registered;
    unwatch(k);
    const bool seen = k.hashed && k.bytes == bytes && k.address == address;
    if (write_watch() && seen && k.unchanged + 1 >= kUnchangedToWatch && worth_watching(k, r.flushes)) {
        how = r.recording ? Watching::waiting : Watching::now;
        if (r.recording) r.to_watch.push_back({address, &k});
        else watch_pages(k, address, bytes);
    }
    const Clock::time_point hash_start = timed_now();
    const uint64_t hash = hash_bytes(guest_memory() + address, static_cast<size_t>(bytes));
    add_draw_stat(g_stats.hash_ns, timed_since(hash_start)), add_draw_stat(g_stats.hash_bytes, bytes);
    const bool same = seen && k.hash == hash;
    // (One watched as the batch first drew from it wasn't looked at then: it is among the batch's, before this draw's own.)
    const auto drawn_before = [&] {
        if (what == ReadAgain::run) return std::ranges::count(r.runs_now, &k, &Renderer::RunSeen::run) > 1;
        return std::ranges::count(r.lists_now, &k, &Renderer::ListSeen::record) > 1;
    };
    if (r.recording && (k.checked == r.flushes || (was_watched && drawn_before()))) count_read_again(what, was_watched, seen, same, bytes);
    k.unchanged = same ? k.unchanged + 1 : 0;
    k.hash = hash, k.hashed = true, k.address = address, k.bytes = bytes;
    if (same) return true;
    stop_watching(r, k, how);
    drop_kept(r, k);
    return false;
}
// A run or list known from before, its bytes written over since and in no draw for long (the last race's, where this one's data
// was loaded): as if never seen, so that it is watched and kept at sight. (Hashed, found changed, converted into the arena, and
// all that again a frame later before it was kept, every race on a course after the first began with three such frames.)
void begin_anew(Renderer& r, KeptRun& k) {
    if (!k.bytes || k.watched.load(std::memory_order_acquire) || r.flushes - k.used <= kLongUnused) return;
    unwatch(k, false);
    drop_kept(r, k);
    k.bytes = 0, k.hashed = false, k.unchanged = 0;
}
// A frame's runs come in the order of the frame before, thousands of them each in a place of its own: the one drawn a few
// runs on is asked for from memory ahead, or every one was waited for.
constexpr size_t kRunsAhead = 6;
void ask_ahead(const void* p) {
    const char* const at = static_cast<const char*>(p);
#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_X64)
    _mm_prefetch(at, _MM_HINT_T0), _mm_prefetch(at + 64, _MM_HINT_T0);
#else
    __prefetch(at), __prefetch(at + 64);
#endif
#else
    __builtin_prefetch(at), __builtin_prefetch(at + 64);
#endif
}
// The kept run a draw's attribute is drawn from (converted now into its place, if it is kept from this draw on), or none:
// converted into the arena as before. `bytes` from `from` (guest `address`) are what the attribute's run reads, and
// `size` what it converts to. `arena_used`: it is copied into its place from the arena, at `arena_offset`.
const KeptPlace* keep_run(Renderer& r, const VertexJobs::Job& job, uint32_t address, uint64_t bytes, VkDeviceSize size, VkDeviceSize arena_offset, bool& arena_used) {
    const RunKey key{address, job.format_word, job.count, job.f};
    // (Read before the run's own `watched`: one that ceases to be watched after is counted after.)
    const uint64_t unwatched = g_unwatched.load(std::memory_order_acquire);
    KeptRun* found = nullptr;
    for (size_t i = r.runs_cursor; i < r.runs_before.size() && i < r.runs_cursor + 4; ++i)
        if (const Renderer::RunSeen& seen = r.runs_before[i]; seen.key == key) {
            r.runs_cursor = i + 1;
            if (seen.unwatched == unwatched && r.flushes - seen.used < kUsedNotedBatches) {
                add_draw_stat(g_stats.kept_bytes, bytes);
                return &r.runs_now.emplace_back(seen).place;
            }
            found = seen.run;
            break;
        }
    if (!found) found = &r.kept_runs[key];
    if (const size_t ahead = r.runs_cursor + kRunsAhead; ahead < r.runs_before.size() && r.runs_before[ahead].unwatched != unwatched) ask_ahead(r.runs_before[ahead].run);
    Renderer::RunSeen& now = r.runs_now.emplace_back(Renderer::RunSeen{.key = key, .run = found});
    KeptRun& k = *found;
    begin_anew(r, k);
    now.used = k.used = r.flushes;
    const bool watched = k.watched.load(std::memory_order_acquire);
    // (Looked at in this batch counts for one not watched only until the game is told it may write there again: get past the
    // draws before, which ends no batch.)
    if (k.block >= 0 && (watched || still_as_read(r, k, false))) {
        // (Not among those renderer_guest_written goes through, if watched: a write there by the RSX itself faults as any.)
        now.place = {r.vertex_keep.buffer(k.block), k.at, bytes};
        if (watched) now.unwatched = unwatched;
        add_draw_stat(g_stats.kept_bytes, bytes);
        return &now.place;
    }
    // (Never looked at: kept and watched from now on, unread but for its conversion, unless the game keeps writing there.)
    Watching how = Watching::no;
    if (!k.bytes && watch_at_sight(r, k, address, bytes)) {
        k.address = address, k.bytes = bytes;
        how = Watching::waiting, r.to_watch.push_back({k.address, &k});
    } else if (!run_unchanged(r, k, ReadAgain::run, address, bytes, how)) {
        return nullptr;
    }
    mark_kept(r, k, how == Watching::waiting);
    if (k.block >= 0) {
        add_draw_stat(g_stats.kept_bytes, bytes);
        now.place = {r.vertex_keep.buffer(k.block), k.at, bytes};
        return &now.place;
    }
    // New, or unchanged since it was last drawn: kept from now on.
    const auto place = r.vertex_keep.take(*r.gpu, size);
    if (!place) {
        r.kept_full = true;
        stop_watching(r, k, how);
        return nullptr;
    }
    k.block = place->block, k.at = place->at, k.size = size;
    VertexJobs::Job into = job;
    const bool in_place = r.vertex_keep.in_place(k.block);
    if (in_place) into.out = r.vertex_keep.at(k.block, k.at);  // (else into the arena, `job.out`, and copied)
    else add_draw_stat(g_stats.arena_bytes, size), arena_wrote(kArenaVertices, size);
    if (bytes >= vertex_job_bytes() && vertex_jobs().on()) vertex_jobs().add(into, static_cast<size_t>(bytes)), r.read_unwatched = true;
    else VertexJobs::run(into);
    if (!in_place) {
        arena_used = true;
        r.kept_copies.push_back({k.block, {arena_offset, k.at, size}});
        g_stats.copied_bytes += size;
    }
    now.place = {r.vertex_keep.buffer(k.block), k.at, bytes};
    return &now.place;
}

// The record of an index array's list, looked up (or begun) for the draw being gathered or drawn.
KeptIndices& list_record(Renderer& r, const IndexArray& array) {
    if (r.list_found && r.list_asked == array) return *r.list_found;
    KeptIndices* found = nullptr;
    for (size_t i = r.lists_cursor; i < r.lists_before.size() && i < r.lists_cursor + 4; ++i)
        if (r.lists_before[i].array == array) {
            found = r.lists_before[i].record, r.lists_cursor = i + 1;
            break;
        }
    if (!found) found = &r.kept_lists[array];
    r.lists_now.emplace_back(Renderer::ListSeen{.array = array, .record = found});
    r.list_asked = array, r.list_found = found;
    return *found;
}
// What the draw is given of a kept list.
const KeptList* give_list(Renderer& r, const KeptIndices& k) {
    r.list_given = {k.lowest, k.vertices, k.restarts, k.assembly, k.count, k.block, k.at};
    return &r.list_given;
}
// The list just made for a draw's index array (`list`, of `type`'s size), kept from now on if the array is new or its bytes are
// what they were at the draw before with it: written into its place, or into the arena to be copied there. Null: not kept.
// (`list` was read from guest memory before the hash taken here, and after the one it equals: it is of the bytes hashed.)
const KeptList* keep_list(Renderer& r, const Draw& d, const Assembly& assembly, std::span<const uint32_t> list, VkIndexType type) {
    KeptIndices& k = list_record(r, d.index_array);
    begin_anew(r, k);
    k.used = r.flushes;
    if (std::exchange(k.changed, false) || k.block >= 0 || r.flushes < k.retry) return nullptr;
    const uint32_t bytes_each = type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
    Watching how = Watching::no;
    if (const uint64_t bytes = uint64_t{d.index_array.count} * d.index_array.size; !k.bytes && watch_at_sight(r, k, d.index_array.address, bytes)) {
        k.address = d.index_array.address, k.bytes = bytes;
        how = Watching::waiting, r.to_watch.push_back({k.address, &k});
    } else if (!run_unchanged(r, k, ReadAgain::list, d.index_array.address, bytes, how)) {
        if (++k.changes >= kMostListChanges) k.changes = 0, k.retry = r.flushes + kListRetryBatches;
        return nullptr;
    }
    const VkDeviceSize size = list.size() * bytes_each;
    const auto place = r.vertex_keep.take(*r.gpu, size);
    if (!place) {
        r.kept_full = true;
        stop_watching(r, k, how);
        return nullptr;
    }
    mark_kept(r, k, how == Watching::waiting);
    k.block = place->block, k.at = place->at, k.size = size;
    k.lowest = d.first, k.vertices = d.count, k.restarts = d.restarts, k.assembly = assembly, k.count = static_cast<uint32_t>(list.size());
    const auto write = [&](uint8_t* out) {
        if (type == VK_INDEX_TYPE_UINT16) narrow_indices(out, list);
        else std::memcpy(out, list.data(), size);
    };
    if (r.vertex_keep.in_place(k.block)) {
        write(r.vertex_keep.at(k.block, k.at));
    } else {
        const VkDeviceSize at = arena_take_indices(r, size);
        write(arena_at(r, at));
        r.kept_copies.push_back({k.block, {at, k.at, size}});
        g_stats.copied_bytes += size;
    }
    return give_list(r, k);
}

// The runs or lists long unused in the next few buckets of their map, forgotten: those nothing watches any more (their bytes
// were written over: what was kept of them can't be drawn again), and when `full` the others too. (runs_before and lists_before
// name none of them: a run's `used` is at most kUsedNotedBatches behind its last draw. When the runs were many, the whole map
// was gone through for them, at every flush while there were more to forget, and both those lists were given up each time.)
template <typename Map>
void forget_runs(Renderer& r, Map& kept, size_t& hand, bool full) {
    static_assert(kLongUnused > 2 * kUsedNotedBatches);
    if (kept.empty()) return;
    static std::vector<typename Map::key_type> gone;  // (kept between flushes: the RSX's thread)
    gone.clear();
    const size_t buckets = kept.bucket_count();
    for (size_t n = std::min(buckets, full ? kBucketsWhenFull : kBucketsPerFlush); n && gone.size() < kForgottenPerFlush; --n) {
        if (hand >= buckets) hand = 0;  // (or the map has grown: the hand goes on somewhere else in it)
        for (auto it = kept.begin(hand); it != kept.end(hand); ++it)
            if (r.flushes - it->second.used > kLongUnused && (full || !it->second.watched.load(std::memory_order_acquire))) gone.push_back(it->first);
        ++hand;
    }
    for (const auto& key : gone) {
        const auto it = kept.find(key);
        unwatch(it->second, false);
        drop_kept(r, it->second);
        kept.erase(it);
    }
}

// Waits for a batch in flight: its fence, and its GPU times (renderer_report).
void finish_batch(Renderer& r, Renderer::Batch& b) {
    if (!b.submitted && std::ranges::none_of(b.again, &Renderer::Batch::Again::submitted)) return;
    const host::Gpu& gpu = *r.gpu;
    const Clock::time_point wait_start = Clock::now();
    double times = 0;
    if (b.submitted) {
        host::wait_fence(gpu.device, b.fence, "a batch of the game's drawing");
        host::check(vkResetFences(gpu.device, 1, &b.fence), "vkResetFences");
        ++times;
    }
    for (Renderer::Batch::Again& a : b.again) {
        if (!a.submitted) continue;
        host::wait_fence(gpu.device, a.fence, "a batch of the game's drawing");
        host::check(vkResetFences(gpu.device, 1, &a.fence), "vkResetFences");
        a.submitted = false, ++times;
    }
    g_stats.wait_ns += since(wait_start);
    b.submitted = false;
    if (!b.timestamps) return;
    uint64_t t[3];
    host::check(vkGetQueryPoolResults(gpu.device, b.timestamps, 0, 3, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
    const double period = gpu.properties.limits.timestampPeriod;
    g_stats.gpu_draw_ns += static_cast<uint64_t>(static_cast<double>(t[1] - t[0]) * period * times);
    g_stats.gpu_copy_ns += static_cast<uint64_t>(static_cast<double>(t[2] - t[1]) * period);
}

// Waits for batch `number` (a count of flushes) if it is still in flight.
void finish_batch_numbered(Renderer& r, uint64_t number) {
    if (number == UINT64_MAX || number >= r.flushes) return;  // (none, or the batch being recorded: not submitted)
    Renderer::Batch& b = r.batches[number % kBatchesInFlight];
    if (b.number == number) finish_batch(r, b);
}

// The batch's command buffer, begun if this is its first command, with this batch's own arena, descriptor pool and
// timestamps (waited for, if the batch that last had them is still in flight).
// (A draw updates the packs itself, before it takes its replacements: update() frees them on a reload or a change of the
// packs, and a draw that began its batch after taking one copied freed memory.)
void begin_batch(Renderer& r, bool update_packs = true) {
    if (r.recording) return;
    if (r.flushes != r.replay.batch) r.replay.noting = false;  // (a picture in between of two batches)
    if (update_packs) r.packs.update();  // (texture packs: the settings' changes, and the replacements read since)
    Renderer::Batch& b = r.batches[r.flushes % kBatchesInFlight];
    finish_batch(r, b);
    if (b.arena.size > kArenaBytes && b.small_batches >= kSmallBatchesToShrink) {
        // (Its last use waited for above.)
        const auto had = static_cast<unsigned long long>(b.arena.size >> 20);
        give_arena(r, b, kArenaBytes);
        qilin::rt::log("the renderer's arena shrinks from %llu MB to %llu MB (no draw has needed more for a while)", had,
                       static_cast<unsigned long long>(kArenaBytes >> 20));
    }
    if (b.sets_used) host::check(vkResetDescriptorPool(r.gpu->device, b.descriptors, 0), "vkResetDescriptorPool"), b.sets_used = 0;
    r.cmd = b.cmd, r.fence = b.fence, r.arena = b.arena, r.timestamps = b.timestamps;
    r.uploads = b.uploads, r.constants_set = b.constants;
    r.arena_used = 0;
    if (!r.texture_sets.empty()) r.texture_sets.clear();
    r.bound = {};
    host::check(vkResetCommandPool(r.gpu->device, b.pool, 0), "vkResetCommandPool");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = r.replay.noting ? VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    host::check(vkBeginCommandBuffer(r.cmd, &begin), "vkBeginCommandBuffer");
    if (r.timestamps) {
        vkCmdResetQueryPool(r.cmd, r.timestamps, 0, 3);
        vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r.timestamps, 0);
    }
    r.recording = true;
}

}  // namespace

// The batch: everything drawn since the last flush is submitted, and its surfaces written back to guest memory (when
// touched: then nothing waits for it here).
void renderer_vertices_converted() {
    on_card([] { vertex_jobs().finish(); });
}
bool renderer_reads_unwatched() {
    bool unwatched = false;
    on_card([&] { unwatched = g_renderer && (g_renderer->read_unwatched || !g_renderer->to_watch.empty()); });
    return unwatched;
}
static void vertices_read_now() {
    vertex_jobs().finish();
    if (!g_renderer) return;
    Renderer& r = *g_renderer;
    watch_waiting(r);
    ++r.reads, r.read_unwatched = false;
    if (std::exchange(r.textures_looked, false)) ++r.textures_written;
    add_draw_stat(g_stats.reads_told, 1);
}

void renderer_vertices_read() { on_card(vertices_read_now); }

static bool kept_indices_now(const IndexArray& array, KeptIndicesFound& found) {
    if (!g_renderer || array.count < kFewestKeptIndices || !keep_vertices()) return false;
    Renderer& r = *g_renderer;
    r.list_found = nullptr;  // (a draw's own look: the last one's may be of a batch before)
    if (r.replaying) return false;  // (a recorded draw has its own: FrameRecord::Item)
    // (As the last batch had it, in turn, nothing watched written since: its record isn't looked at.)
    const uint64_t unwatched = g_unwatched.load(std::memory_order_acquire);
    if (r.lists_cursor < r.lists_before.size())
        if (const Renderer::ListSeen& seen = r.lists_before[r.lists_cursor]; seen.unwatched == unwatched && r.flushes - seen.used < kUsedNotedBatches && seen.array == array) {
            ++r.lists_cursor;
            r.list_given = r.lists_now.emplace_back(seen).list;
            found = {&r.list_given, r.list_given.lowest, r.list_given.vertices, r.list_given.restarts};
            return true;
        }
    KeptIndices& k = list_record(r, array);
    begin_anew(r, k);
    k.used = r.flushes, k.changed = false;
    if (k.block < 0) return false;
    // Good while its pages are watched, or where this batch has hashed it with the game told nothing since. (Before a batch has
    // begun, nothing says the game is done writing for it: a list not watched is hashed for each draw until one has.)
    const bool watched = k.watched.load(std::memory_order_acquire);
    if (!watched && !(r.recording && still_as_read(r, k, false))) {
        Watching how = Watching::no;
        if (!run_unchanged(r, k, ReadAgain::list, array.address, uint64_t{array.count} * array.size, how)) {
            k.changed = true;
            if (++k.changes >= kMostListChanges) k.changes = 0, k.retry = r.flushes + kListRetryBatches;
            return false;
        }
        k.changes = 0;
        if (r.recording) mark_kept(r, k, how == Watching::waiting);
    }
    const KeptList* const list = give_list(r, k);
    if (watched) {
        Renderer::ListSeen& now = r.lists_now.back();  // (list_record's, just now)
        now.unwatched = unwatched, now.used = r.flushes, now.list = *list;
    }
    found = {list, k.lowest, k.vertices, k.restarts};
    return true;
}

bool renderer_kept_indices(const IndexArray& array, KeptIndicesFound& found) {
    bool kept = false;
    on_card([&] { g_kept_of = g_let_go.load(), kept = kept_indices_now(array, found); });
    return kept;
}

// What is kept from frame to frame, and the whole program's memory: a line every ten minutes, so that the log of a game that
// ends after hours says whether something had been growing until then.
static void say_what_is_kept(const Renderer& r) {
    qilin::rt::log("kept after %llu batches: %zu textures (%zu sets), %zu surfaces, %zu runs of vertices, %zu lists, %zu programs; the program has %llu MB of memory",
                   static_cast<unsigned long long>(r.flushes), r.textures.size(), r.lasting_sets.size(), r.surfaces.size(), r.kept_runs.size(), r.kept_lists.size(),
                   r.vertex_programs.size(), static_cast<unsigned long long>(program_memory() >> 20));
    const GraphicsMemory m = graphics_memory(*r.gpu);
    qilin::rt::log("graphics memory: %llu MB in use of the %llu this program may have%s, %llu MB of it the textures', %llu MB the surfaces' smaller pictures'; %zu MB of texture packs' pictures read",
                   static_cast<unsigned long long>(m.used >> 20), static_cast<unsigned long long>(m.may >> 20), m.told ? "" : " (a guess: this driver doesn't say)",
                   static_cast<unsigned long long>(r.texture_pool.bytes() >> 20), static_cast<unsigned long long>(r.surface_pool.bytes() >> 20), r.packs.held_bytes() >> 20);
    for (const auto& [times, what] : left_out_counts(6)) qilin::rt::log("left out %llu times since the start: %s", static_cast<unsigned long long>(times), what.c_str());
}

static void flush_now(const char* why) {
    if (!g_renderer || !g_renderer->recording) return;
    vertex_jobs().finish();  // (the batch's vertices in the arena before it is submitted)
    const Clock::time_point flush_start = Clock::now();
    watch_waiting(*g_renderer);
    {
        const std::lock_guard lock(g_flush_reasons_mutex);
        if (const auto it = g_flush_reasons.find(std::string_view(why)); it != g_flush_reasons.end()) ++it->second;
        else g_flush_reasons.emplace(why, 1);
    }
    Renderer& r = *g_renderer;
    const host::Gpu& gpu = *r.gpu;
    // Texture packs: the batch's textures to dump, out of its arena (decoded there by now), to the packs' worker.
    for (const Renderer::PendingDump& p : r.pending_dumps) {
        std::vector<uint32_t> rgba(size_t{p.width} * p.height);
        std::memcpy(rgba.data(), arena_at(r, p.at), rgba.size() * 4);
        r.packs.dump(p.name, p.width, p.height, std::move(rgba));
    }
    r.pending_dumps.clear();
    std::erase_if(r.retired_textures, [&](Renderer::RetiredTexture& t) {
        if (r.flushes < t.batch + kBatchesInFlight + 1) return false;
        if (!t.sets.empty()) vkFreeDescriptorSets(gpu.device, r.lasting_pool, static_cast<uint32_t>(t.sets.size()), t.sets.data());
        t.image.destroy(gpu);
        r.texture_pool.release(t.slot);
        return true;
    });
    end_rendering(r);
    if (r.timestamps) vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r.timestamps, 1);
    // (Written back when touched, a surface is copied off the GPU only then: write_back_pages.)
    const bool lazy = lazy_writeback();
    // (Copied here, they are made ready for it, one barrier call for all of them. Else each stays as its last use left it:
    // most are next drawn to or sampled, and what copies one, a write-back or the flip, has a barrier of its own.)
    if (!lazy || r.copy_sampled_surfaces) {
        Barriers drawn(r.cmd);
        for (SurfaceEntry* s : r.touched)
            if (s->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) move_surface(r, drawn, *s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        drawn.give();
    }
    if (!lazy) {
        for (SurfaceEntry* s : r.touched)
            if (s->written && !s->shadow) surface_to_staging(r.cmd, *s, std::min(s->dirty_y0, s->drawn_y0), std::max(s->dirty_y1, s->drawn_y1));
        // Everything copied back is visible to the host once the fence is signalled. (Nothing is, written back when touched:
        // the write-back's own copy has its own.)
        VkMemoryBarrier2 to_host_barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        to_host_barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, to_host_barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        to_host_barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, to_host_barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.memoryBarrierCount = 1, dependency.pMemoryBarriers = &to_host_barrier;
        vkCmdPipelineBarrier2(r.cmd, &dependency);
    }
    if (r.timestamps) vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r.timestamps, 2);
    host::check(vkEndCommandBuffer(r.cmd), "vkEndCommandBuffer");
    // (The uploads ahead of the draws first, in the same submission: the queue orders their barriers before the batch's.)
    const bool uploading = record_uploads(r);
    const VkCommandBuffer buffers[2] = {r.uploads, r.cmd};
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = uploading ? 2 : 1, submit.pCommandBuffers = uploading ? buffers : buffers + 1;
    // Submitted, and (written back when touched) not waited for: whatever touches a surface it draws to copies it out by
    // a submission of its own, which the queue runs after this. (The lock: a fault mid-submission finds the surface as
    // it was before, or pending after.)
    Renderer::Batch& batch = r.batches[r.flushes % kBatchesInFlight];
    std::unique_lock pending_lock(g_pending_mutex, std::defer_lock);
    // Native writers hold this lock for their whole copy, in either write-back
    // mode. An eager surface copy must not overwrite them either.
    pending_lock.lock();
    t_holding_pending = true;
    {
        const std::lock_guard lock(*r.queue);
        renderer_submit(r, submit, r.fence, uploading ? "draw batch with texture uploads" : "draw batch", [&r] { let_go_of_spares(r); });
    }
    batch.submitted = true, batch.number = r.flushes;
    for (SurfaceEntry* s : r.relaid) s->submitted = s->layout, s->relaid = false;
    r.relaid.clear();
    if (batch.arena.size > kArenaBytes) batch.small_batches = r.arena_used <= kArenaBytes ? batch.small_batches + 1 : 0;
    if (!lazy || r.care > 1) finish_batch(r, batch);  // (drawn as carefully as can be: a batch at a time)
    const Clock::time_point writeback_start = Clock::now();
    // The surfaces drawn: back to guest memory, as the game expects to find them; or pending, their pages unreadable until
    // something touches them.
    const uint64_t page = guest_page_size();
    for (SurfaceEntry* s : r.touched) {
        if (s->shadow) {
            s->written = false, s->touched = false;  // (an interpolated frame's: never guest memory's)
            continue;
        }
        if (!s->written) continue;
        s->written = false, s->touched = false, s->resident = true;
        s->take_drawn();
        if (!lazy) {
            if (!s->coherent) {
                const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, s->staging.memory, 0, VK_WHOLE_SIZE};
                host::check(vkInvalidateMappedMemoryRanges(gpu.device, 1, &range), "vkInvalidateMappedMemoryRanges");
            }
            s->written_hash = surface_to_guest(*s), s->one_colour = false;
        } else if (!s->pending && s->dirty()) {
            s->pending = true;
            // (The pages under the dirty rectangle: what a write-back writes.)
            const uint64_t first = s->desc.address + uint64_t{s->dirty_y0} * s->desc.pitch + uint64_t{s->dirty_x0} * 4;
            const uint64_t end = s->desc.address + uint64_t{s->dirty_y1 - 1} * s->desc.pitch + uint64_t{s->dirty_x1} * 4;
            s->page_from = first / page * page;
            s->page_to = protected_end(*s, end, page);
            unwatch_bytes(s->page_from, s->page_to);  // (textures there change with the picture written back)
            guest_protect(s->page_from, s->page_to, false);
            g_pending.push_back(s);
        } else if (s->pending) {
            // (Drawn again while waiting: its rectangle may have grown past the pages made unreadable.)
            const uint64_t first = s->desc.address + uint64_t{s->dirty_y0} * s->desc.pitch + uint64_t{s->dirty_x0} * 4;
            const uint64_t end = s->desc.address + uint64_t{s->dirty_y1 - 1} * s->desc.pitch + uint64_t{s->dirty_x1} * 4;
            const uint64_t from = first / page * page, to = protected_end(*s, end, page);
            if (from < s->page_from || to > s->page_to) {
                s->page_from = std::min(s->page_from, from), s->page_to = std::max(s->page_to, to);
                unwatch_bytes(s->page_from, s->page_to);
                guest_protect(s->page_from, s->page_to, false);
            }
        }
    }
    t_holding_pending = false;
    pending_lock.unlock();
    for (SurfaceEntry* s : r.touched) {
        if (!s->touched) continue;
        // Unchanged by the batch: the image holds what guest memory did when the batch first used it, which written_hash
        // is the hash of (surface_from_guest), or what it will once written back (pending). Not hashed again: guest memory
        // changed since then is uploaded again at the next use, as it should be.
        s->resident = true;
        s->touched = false;
    }
    r.touched.clear();
    r.touched_first = uint64_t{1} << 32;
    r.touched_end = 0;
    g_stats.writeback_ns += since(writeback_start);
    // Textures unused for a while can go (unused in the last 300 batches: those that used them are no longer in flight),
    // the longest unused first, a few a flush. (All of them at once, when new scenery took the cache past its size, was
    // a 232 ms flush: hundreds of images' memory freed and their pages' watches undone, a system call a page.)
    // (Where a look finds fewer to let go than it could, the next is kScanFlushes flushes later: past its size with nothing
    // unused, the cache was gone through whole, a thousand entries and more, at every flush. And a look chooses for the
    // flushes until the next: a second race's thousand new textures had every flush of its first seconds go through all
    // textures and all sets for eight.)
    if (!r.evicted_images.empty()) {
        const Clock::time_point evict_start = Clock::now();
        destroy_evicted(r, kEvictedPerFlush);
        g_stats.evict_ns += since(evict_start);
    }
    if (g_low_memory.exchange(false)) {
        r.most_textures = std::max(kFewestTextures, std::min(r.most_textures, r.textures.size()) / 2), r.next_evict = 0, r.giving_back = 2;
        r.runs_back = kRunsBackFlushes;  // (the runs of vertices long unused too, a few a flush, and then the blocks they leave empty)
        r.packs.give_back();
        qilin::rt::log("the system runs out of memory: %zu textures are kept, at most %zu from now on", r.textures.size(), r.most_textures);
    }
    // (And by their bytes: a texture pack's pictures are few and large, and filled any card before there were too many.)
    const uint64_t texture_bytes = r.texture_pool.bytes();
    if ((r.textures.size() > r.most_textures || texture_bytes > r.most_texture_bytes) && r.flushes >= r.next_evict) {
        const Clock::time_point evict_start = Clock::now();
        const size_t n = let_go_of_unused_textures(r, r.textures.size() > r.most_textures ? r.textures.size() - r.most_textures : 0,
                                                   texture_bytes > r.most_texture_bytes ? texture_bytes - r.most_texture_bytes : 0, kEvictedPerLook);
        r.next_evict = r.flushes + (n < kEvictedPerLook ? kScanFlushes : kLookFlushes);
        g_stats.evict_ns += since(evict_start);
    }
    // (The textures let go leave room in the pools' blocks, which are kept: the system has none of it back until a block nothing
    // is in is let go too.)
    if (r.giving_back && r.flushes % 32 == 0) {
        let_go_of_spares(r);
        if (r.textures.size() <= r.most_textures) --r.giving_back;  // (twice: the last ones go once no batch in flight uses them)
    }
    // And when the kept texture sets near the pool's size, those unbound for 300 batches, a few at a flush.
    if (r.lasting_sets.size() > kLastingSets - kLastingSets / 8 && r.flushes >= r.next_set_scan) {
        size_t n = 0;
        std::erase_if(r.lasting_sets, [&](const auto& entry) {
            if (n >= 256 || r.flushes - entry.second.used <= kLongUnused) return false;
            vkFreeDescriptorSets(gpu.device, r.lasting_pool, 1, &entry.second.set);
            ++n;
            return true;
        });
        if (n < 256) r.next_set_scan = r.flushes + kScanFlushes;
    }
    // Kept runs' places let go, freed once the batches that may read them are no longer in flight (begin_batch waits for
    // the batch kBatchesInFlight before the one it begins). And when a run found no room, or the runs known grow many, those
    // long unused (in none of the last 300 batches) go, a few at a flush.
    // (A list let go while its frame's draws are kept for the pictures in between: those are drawn at the flip.)
    const bool kept_for_flip = between_hz(r) > 60.5;
    std::erase_if(r.kept_freed, [&](Renderer::Freed& f) {
        if (kept_for_flip && f.flip == r.flips) return f.batch = r.flushes, false;
        if (r.flushes < f.batch + kBatchesInFlight + 1) return false;
        r.vertex_keep.give(f.block, f.at, f.size);
        return true;
    });
    // (This batch's lookups, in order, for the next to try first.)
    std::swap(r.runs_before, r.runs_now);
    r.runs_now.clear(), r.runs_cursor = 0;
    std::swap(r.lists_before, r.lists_now);
    r.lists_now.clear(), r.lists_cursor = 0, r.list_found = nullptr;
    if (r.runs_back && --r.runs_back % 128 == 0) let_go_of_spares(r);
    const bool full = r.kept_full || r.runs_back || r.kept_runs.size() + r.kept_lists.size() > kMostKnownRuns;
    forget_runs(r, r.kept_runs, r.runs_hand, full), forget_runs(r, r.kept_lists, r.lists_hand, full);
    r.kept_full = false;
    r.recording = false;
    ++r.flushes;
    g_batch.store(r.flushes, std::memory_order_relaxed);
    group_cube(r);
    ++g_stats.flushes;
    static Clock::time_point kept_said = flush_start;
    if (flush_start - kept_said >= std::chrono::minutes(10)) kept_said = flush_start, say_what_is_kept(r);
    g_stats.flush_ns += since(flush_start);
}


void renderer_flush(const char* why) {
    on_card([&] { flush_now(why); });
}

static void guest_written_now(uint32_t address, uint64_t bytes, const char* why) {
    // (The RSX writes guest memory itself here: draws before it read their vertices first, as a console's would. Only
    // those still being read there are waited for: the game's inline transfers, one a draw or more, rarely are.)
    vertex_jobs().finish_if_reads(guest_memory() + address, static_cast<size_t>(bytes));
    if (!g_renderer || !g_renderer->recording) return;
    Renderer& r = *g_renderer;
    if (touched_overlap(r, address, bytes, nullptr)) {
        renderer_flush(why);
        return;
    }
    // Textures already hashed in this batch are hashed again at their next use, if these bytes are theirs. (The game sends
    // an inline transfer or more a draw: going through every texture kept, a thousand, was an eighth of the RSX's time; and
    // the kept runs, thousands, were a sixth of it again until a write on none of their pages went by them.)
    if (!r.checked_pages.may_overlap(r.flushes, address, bytes)) return;
    if (r.checked_batch == r.flushes)
        for (CachedTexture* cached : r.checked_now)
            if (cached->checked == r.flushes && overlaps(address, bytes, cached->address, cached->bytes)) cached->checked = UINT64_MAX, ++r.textures_written;
    // So are kept runs of vertices (draws before this one have read theirs as they were).
    if (r.kept_batch == r.flushes)
        for (KeptRun* k : r.kept_now)
            if (k->checked == r.flushes && overlaps(address, bytes, k->address, k->bytes)) k->checked = UINT64_MAX;
}

void renderer_guest_written(uint32_t address, uint64_t bytes, const char* why) {
    on_card([&] { guest_written_now(address, bytes, why); });
}

void renderer_screen_copied(uint32_t from, uint32_t from_pitch, uint32_t to, uint32_t to_pitch, uint32_t bytes, uint32_t rows) {
    on_card([&] {
        if (!g_renderer || !bytes || !rows) return;
        const ScreenCopies::Picture picture{to, to_pitch, bytes, rows};
        for (const auto& [key, s] : g_renderer->surfaces)
            if (s.desc.format == 8 && is_display_size(s.desc))
                if (const auto strip = strip_of_screen(from, from_pitch, bytes, rows, s.desc.address, s.desc.pitch, s.desc.width * 4, s.desc.height))
                    return g_screen_copies.copied(guest_memory(), picture, *strip, s.wide ? g_renderer->wide : 1.0f);
        g_screen_copies.forget(picture);
    });
}

// On the split screen the game draws one player's half anew each frame and puts the other's there as the frame before left it,
// out of a copy it has the RSX make of the screen. Made in guest memory it has the game's own size, and the GPU is waited for:
// above 1x each half was sharp and soft in turn, 30 times a second. So the copy is a surface like any other, its image as large
// as the screen's and copied there by the GPU, guest memory given it when something touches it; the draw samples it as it samples
// any surface. Only this: every other copy is made in guest memory as ever.
static bool copy_screen_now(const ScreenCopies::Picture& strip_to, uint32_t from, uint32_t from_pitch) {
    if (!g_renderer || !strip_to.rows || !strip_to.bytes) return false;
    Renderer& r = *g_renderer;
    SurfaceEntry* screen = nullptr;
    ScreenCopies::Strip strip;
    for (auto& [key, s] : r.surfaces)
        if (s.desc.format == 8 && is_display_size(s.desc))
            if (const auto of = strip_of_screen(from, from_pitch, strip_to.bytes, strip_to.rows, s.desc.address, s.desc.pitch, s.desc.width * 4, s.desc.height)) {
                screen = &s, strip = *of;
                break;
            }
    if (!screen || !strip_of_half(strip, strip_to.rows, screen->desc.address, screen->desc.pitch, screen->desc.height)) return false;
    if (!std::exchange(r.split_screen, kSplitFlips) && !r.split_told) {
        r.split_told = true;
        qilin::rt::log("renderer: a split screen, one half drawn a frame: no pictures between the game's, and FSR 3 stands back, until it is left");
    }
    // (Its picture on the GPU, and newer than guest memory: else guest memory's is copied.)
    if (!lazy_writeback() || r.replaying || !screen->image.image || screen->cube || !(screen->touched || screen->pending.load(std::memory_order_acquire))) return false;
    if (strip.across % 4 || strip_to.bytes % 4 || strip_to.pitch < strip.width || strip_to.address < strip.across) return false;
    const Surface kept{strip_to.address - strip.across, strip_to.pitch, 8, strip.width / 4, strip_to.rows};
    if (!rsx_has(kept.address, surface_bytes(kept)) || overlaps(kept.address, surface_bytes(kept), screen->desc.address, surface_bytes(screen->desc))) return false;
    SurfaceEntry& known = entry_for(r, colour_key(kept));
    if (known.image.image && !known.screen_copy) return false;  // (a surface the game draws to: its image may be of another width)
    if (!std::exchange(known.screen_copy, true)) r.screen_copies.push_back(&known);
    known.copied_at = r.flips;
    SurfaceEntry& e = colour_entry(r, kept);
    if (e.xk != screen->xk) return false;
    if (touched_overlap(r, kept.address, surface_bytes(kept), &e)) flush_now("a surface overlapping one drawn");
    begin_batch(r);
    end_rendering(r);
    Barriers around(r.cmd);
    if (!e.touched) {
        surface_from_guest(r.cmd, e, false, around);
        if (!e.pending.load(std::memory_order_acquire)) e.tail_hash = tail_now(e);
        mark_surface_touched(r, e);
        around.give();
    }
    if (screen->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) move_surface(r, around, *screen, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    move_surface(r, around, e, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL), around.give();
    const uint32_t x0 = strip.across / 4, x1 = x0 + strip_to.bytes / 4, y0 = (strip.row - screen->desc.address) / screen->desc.pitch;
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, screen->layer, 1}, copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, e.layer, 1};
    copy.srcOffset = {static_cast<int32_t>(screen->hx(x0)), static_cast<int32_t>(y0 * r.scale), 0}, copy.dstOffset = {static_cast<int32_t>(e.hx(x0)), 0, 0};
    copy.extent = {e.hx(x1) - e.hx(x0), strip_to.rows * r.scale, 1};
    vkCmdCopyImage(r.cmd, screen->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, e.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    e.written = true, ++e.version, e.add_drawn(x0, 0, x1, strip_to.rows);
    ++r.textures_written;  // (a texture found again without a look may have been of these bytes)
    g_screen_copies.forget(strip_to);
    return true;
}

bool renderer_copy_screen(uint32_t from, uint32_t from_pitch, uint32_t to, uint32_t to_pitch, uint32_t bytes, uint32_t rows) {
    bool done = false;
    on_card([&] {
        try {
            done = copy_screen_now({to, to_pitch, bytes, rows}, from, from_pitch);
        } catch (const LeftOut&) {  // (no memory for it at this render resolution: lowered at the next flip)
        }
    });
    return done;
}

// The split screen left for a while: the memory of its copies given back. What they hold goes to guest memory first.
static void let_go_of_screen_copies(Renderer& r) {
    if (r.screen_copies.empty()) return;
    const auto unused = [&](const SurfaceEntry* e) { return r.flips - e->copied_at > kScreenCopyUnused; };
    if (std::ranges::none_of(r.screen_copies, unused)) return;
    flush_now("a split screen's copies let go of");
    for (Renderer::Batch& b : r.batches) finish_batch(r, b);
    const std::lock_guard lock(g_pending_mutex);
    for (SurfaceEntry* e : r.screen_copies)
        if (unused(e) && e->pending) write_back_pages(e->page_from, e->page_to);
    {
        const std::lock_guard queue_lock(*r.queue);
        host::check(vkQueueWaitIdle(r.gpu->queue), "vkQueueWaitIdle");
    }
    std::erase_if(r.screen_copies, [&](SurfaceEntry* e) {
        if (!unused(e)) return false;
        drop_images(r, *e);
        e->screen_copy = false;
        return true;
    });
}

static std::atomic<uint64_t> g_film_pictures_written{0};
uint64_t renderer_film_pictures() { return g_film_pictures_written.load(std::memory_order_relaxed); }

void renderer_film_picture_written(uint32_t address, uint64_t bytes) {
    g_film_pictures_written.fetch_add(1, std::memory_order_relaxed);
    if (bytes == 0 || !renderer_started() || !write_watch()) return;
    const std::lock_guard lock(g_film_mutex);
    const uint64_t number = g_film_number.load(std::memory_order_relaxed) + 1;
    g_film_pictures[number % g_film_pictures.size()] = {number, address, uint64_t{address} + bytes};
    g_film_number.store(number, std::memory_order_release);
}

void renderer_guest_access(uint32_t address, uint64_t bytes) {
    if (bytes == 0 || !renderer_started()) return;
    if (write_watch()) unwatch_bytes(address, uint64_t{address} + bytes);
    if (!lazy_writeback()) return;
    const uint64_t page = guest_page_size();
    const std::lock_guard lock(g_pending_mutex);
    write_back_pages(address / page * page, (address + bytes + page - 1) / page * page);
}

RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes)
    : lock_(g_pending_mutex, std::defer_lock) {
    if (bytes == 0 || !renderer_started()) return;
    if (t_holding_pending) fatal("a native guest write was requested while holding the renderer's pending lock");
    // Finish reads queued by earlier draws before overwriting their guest bytes. A worker may need the pending lock
    // to read from a deferred surface, so wait before taking it here.
    vertex_jobs().finish_if_reads(guest_memory() + address, static_cast<size_t>(bytes));
    // watch_pages and both kinds of surface write-back take this same lock.
    // Take it before unwatching, and keep it until the native write is complete.
    lock_.lock();
    t_holding_pending = true;  // an unexpected guest fault must report, not try to take our lock again
    if (write_watch()) unwatch_bytes(address, uint64_t{address} + bytes);
    if (lazy_writeback()) {
        const uint64_t page = guest_page_size();
        write_back_pages(address / page * page, (uint64_t{address} + bytes + page - 1) / page * page);
    }
}

RendererGuestWrite::~RendererGuestWrite() {
    if (lock_.owns_lock()) t_holding_pending = false;
}

bool renderer_fault(uint32_t address) {
    if (!g_ever_started) return false;  // (while a lost device's renderer is being made again too: a page let go of just now)
    if (write_watch() && watch_fault(address / guest_page_size())) return true;  // (a write to a watched texture's page)
    if (!lazy_writeback()) return false;
    if (t_holding_pending) fatal("the renderer touched guest memory at %08x, on a page of a surface not yet written back, while writing surfaces back", address);
    const uint64_t page = guest_page_size(), from = address / page * page;
    {
        const std::lock_guard lock(g_pending_mutex);
        t_holding_pending = true;
        const auto hit = std::ranges::find_if(g_pending, [&](const SurfaceEntry* s) { return s->page_from <= from && from < s->page_to; });
        const bool ours = hit != g_pending.end();
        if (ours) {
            // (A development aid: the first 40, and who touched them.)
            static int logged = 0;
            if (logged < 40) {
                ++logged;
                const Surface& sd = (*hit)->desc;
                qilin::rt::log("(touched) guest %08x by thread %08x: the %s surface at %08x %ux%u", address, current_thread(), (*hit)->depth ? "depth" : "colour", sd.address,
                               sd.width, sd.height);
            }
            write_back_pages(from, from + page);
        }
        t_holding_pending = false;
        if (ours) return true;
    }
    // Not a pending surface's page now. Another thread may have written it back, or let a watched page go, between this fault
    // and the lock: the access is made again, unless it faults over and over (fault_retry.hpp), which is never the renderer's.
    thread_local FaultRetry retry;
    return retry.again(address, static_cast<uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count()));
}

void renderer_report() {
    const auto ms = [](const std::atomic<uint64_t>& ns) { return static_cast<double>(ns.load()) / 1e6; };
    qilin::rt::log("renderer: %llu draws (%.0f ms, of which textures %.0f ms: %llu decoded, %llu MB; surfaces from guest memory %.0f ms, %llu times), "
                   "%llu flushes (%.0f ms, of which waiting for the GPU %.0f ms, writing back %.0f ms); on the GPU, batches %.0f ms and copies back %.0f ms",
                   static_cast<unsigned long long>(g_stats.draws.load()), ms(g_stats.draw_ns), ms(g_stats.texture_ns), static_cast<unsigned long long>(g_stats.textures.load()),
                   static_cast<unsigned long long>(g_stats.texture_bytes.load() >> 20), ms(g_stats.upload_ns), static_cast<unsigned long long>(g_stats.uploads.load()),
                   static_cast<unsigned long long>(g_stats.flushes.load()), ms(g_stats.flush_ns), ms(g_stats.wait_ns), ms(g_stats.writeback_ns),
                   ms(g_stats.gpu_draw_ns), ms(g_stats.gpu_copy_ns));
    qilin::rt::log("renderer: %llu textures copied from surfaces on the GPU, %llu surfaces sampled as they are", static_cast<unsigned long long>(g_stats.surface_textures.load()),
                   static_cast<unsigned long long>(g_stats.surfaces_sampled.load()));
    on_card([] {
        if (g_renderer) say_what_is_kept(*g_renderer);
    });
    const PipelineCache::Counts pipelines = pipeline_counts();
    qilin::rt::log("renderer: %llu pipelines made ahead, %llu when a draw needed them (%.0f ms making them; %llu draws waited for one being made ahead); %llu MB written to the arenas, %llu MB copied on the GPU",
                   static_cast<unsigned long long>(pipelines.ahead), static_cast<unsigned long long>(pipelines.drawing),
                   static_cast<double>(pipelines.drawing_ns) / 1e6, static_cast<unsigned long long>(pipelines.waited),
                   static_cast<unsigned long long>(g_stats.arena_bytes.load() >> 20), static_cast<unsigned long long>(g_stats.copied_bytes.load() >> 20));
    qilin::rt::log("renderer: %llu surfaces written back when touched (%.0f ms)%s", static_cast<unsigned long long>(g_stats.on_demand.load()), ms(g_stats.on_demand_ns),
                   lazy_writeback() ? "" : " (RR7_EAGER_WRITEBACK, or faults not handled: written back at every flush)");
    if (g_renderer && g_renderer->fsr3.ready == 1) {
        const Fsr3State& f = g_renderer->fsr3;
        qilin::rt::log("renderer: FSR 3 ran on %llu scenes (%llu with its history started afresh), %ux%u to %ux%u; %llu draws moved on their own drawn again "
                       "into its motion (%llu left out, drawn in a batch before the scene's end); %llu of its %llu draws the frame before didn't have, "
                       "the camera's movement known in %llu scenes, %llu cuts; frame generation made %llu frames",
                       static_cast<unsigned long long>(f.scenes), static_cast<unsigned long long>(f.resets), f.render_w, f.render_h, f.out_w, f.out_h,
                       static_cast<unsigned long long>(f.moved_draws), static_cast<unsigned long long>(f.dropped), static_cast<unsigned long long>(f.all_unmatched),
                       static_cast<unsigned long long>(f.all_kept), static_cast<unsigned long long>(f.cameras), static_cast<unsigned long long>(f.cuts), static_cast<unsigned long long>(f.frames_made));
    }
    if (g_renderer && g_renderer->replays)
        qilin::rt::log("renderer: %llu interpolated frames recorded and %llu drawn again by the commands of the one before, from %llu matched frame pairs (%llu flips too unlike the last for one); "
                       "%llu matrices rotated (linear blending at the midpoint would shrink a model to %.2f of its size)",
                       static_cast<unsigned long long>(g_renderer->replays), static_cast<unsigned long long>(g_renderer->replayed_again), static_cast<unsigned long long>(g_renderer->replay_pairs),
                       static_cast<unsigned long long>(g_renderer->not_replayed), static_cast<unsigned long long>(g_renderer->turned), g_renderer->turned_least);
    if (g_renderer) {
        const auto& c = g_renderer->census;
        const auto n = [](const std::atomic<uint64_t>& v) { return static_cast<unsigned long long>(v.load(std::memory_order_relaxed)); };
        qilin::rt::log("renderer: state census of %llu draws: blended %llu (equations: add %llu, min %llu, max %llu, subtract %llu, reverse subtract %llu, "
                       "signed reverse subtract %llu, signed add %llu, signed reverse add %llu); constant colour %llu (with SET_BLEND_COLOR2 %llu); "
                       "MRT blend %llu, MRT masks %llu; zmin/max clip %llu, clamp %llu, ignore w %llu; depth range not [0, 1] %llu; logic op %llu; "
                       "partial colour mask %llu; polygon offset %llu; depth bounds %llu; stencil %llu; two-sided colour %llu; user clip planes %llu; flat %llu",
                       n(c.draws), n(c.blended), n(c.equations[0]), n(c.equations[1]), n(c.equations[2]), n(c.equations[3]), n(c.equations[4]), n(c.equations[5]),
                       n(c.equations[6]), n(c.equations[7]), n(c.constant_colour), n(c.constant_colour2), n(c.mrt_blend), n(c.mrt_mask), n(c.clip), n(c.clamp),
                       n(c.ignore_w), n(c.depth_range), n(c.logic), n(c.partial_mask), n(c.bias), n(c.bounds), n(c.stencil), n(c.two_sided), n(c.clip_planes),
                       n(c.flat));
        auto& dc = g_renderer->decode_census;
        const std::lock_guard census_lock(dc.mutex);
        const auto mb = [](uint64_t bytes) { return static_cast<double>(bytes) / (1 << 20); };
        qilin::rt::log("renderer: textures decoded by why: new %llu (%.0f MB), let go and back %llu (%.0f MB), bytes changed %llu (%.0f MB), "
                       "bytes back to an earlier decode's %llu (%.0f MB), texture packs %llu (%.0f MB); %zu keys; decoding took %.0f ms on every thread, %.0f MB uploaded",
                       static_cast<unsigned long long>(dc.count[0]), mb(dc.bytes[0]), static_cast<unsigned long long>(dc.count[1]), mb(dc.bytes[1]),
                       static_cast<unsigned long long>(dc.count[2]), mb(dc.bytes[2]), static_cast<unsigned long long>(dc.count[3]), mb(dc.bytes[3]),
                       static_cast<unsigned long long>(dc.count[4]), mb(dc.bytes[4]), dc.keys.size(), ms(g_stats.decode_ns),
                       mb(g_stats.arena_kinds[3].load()));
        if (const auto& p = dc.partial; p.uploads || p.unchanged)
            qilin::rt::log("renderer: rewritten linear A8R8G8B8 uploaded in part %llu times, %llu of their %llu rows (%.0f%%); %llu changes past the "
                           "rows' texels uploaded nothing", static_cast<unsigned long long>(p.uploads), static_cast<unsigned long long>(p.rows),
                           static_cast<unsigned long long>(p.of_rows), p.of_rows ? 100.0 * static_cast<double>(p.rows) / static_cast<double>(p.of_rows) : 0.0,
                           static_cast<unsigned long long>(p.unchanged));
        if (const uint64_t film = g_stats.film_planes.load())
            qilin::rt::log("renderer: %llu film planes (%.0f MB) decoded for the film decoder's new pictures without hashing them first on the RSX's thread; "
                           "%.0f MB hashed there in all, in %.0f ms", static_cast<unsigned long long>(film), mb(g_stats.film_plane_bytes.load()), mb(g_stats.hash_bytes.load()),
                           ms(g_stats.hash_ns));
        std::vector<std::pair<uint64_t, const std::array<uint32_t, 6>*>> heaviest;
        for (const auto& [key, k] : dc.keys) heaviest.emplace_back(k.bytes, &key);
        const size_t shown = std::min<size_t>(heaviest.size(), 12);
        std::ranges::partial_sort(heaviest, heaviest.begin() + static_cast<std::ptrdiff_t>(shown), std::ranges::greater{}, &decltype(heaviest)::value_type::first);
        for (size_t i = 0; i < shown; ++i) {
            const auto& key = *heaviest[i].second;
            const auto& k = dc.keys.at(key);
            qilin::rt::log("renderer:   texture at %08x format %08x %ux%u pitch %u remap %08x%s: %llu decodes, %.0f MB (new %llu, back %llu, changed %llu, "
                           "returned %llu, packs %llu)", key[0], key[1], key[2] >> 16, key[2] & 0xffff, key[3] & 0xfffff, key[4], key[5] ? " cube" : "",
                           static_cast<unsigned long long>(k.decodes), mb(k.bytes), static_cast<unsigned long long>(k.why[0]),
                           static_cast<unsigned long long>(k.why[1]), static_cast<unsigned long long>(k.why[2]), static_cast<unsigned long long>(k.why[3]),
                           static_cast<unsigned long long>(k.why[4]));
        }
    }
    const std::lock_guard lock(g_flush_reasons_mutex);
    for (const auto& [why, count] : g_flush_reasons) qilin::rt::log("renderer: %llu flushes for %s", static_cast<unsigned long long>(count), why.c_str());
}

namespace {
PipelineCache::Counts pipeline_counts() {
    PipelineCache::Counts counts;
    g_inside.fetch_add(1);
    if (!host::device_lost() && g_renderer) counts = g_renderer->cache.counts();
    g_inside.fetch_sub(1);
    return counts;
}
}  // namespace

RendererCounters renderer_counters() {
    const PipelineCache::Counts pipelines = pipeline_counts();
    return {g_stats.draws.load(), pipelines.ahead, pipelines.drawing, pipelines.waited, g_stats.arena_bytes.load(), g_stats.copied_bytes.load(), g_stats.kept_lists.load()};
}

RendererFaults renderer_faults() {
    return {g_watch_faults.load(std::memory_order_relaxed), g_stats.on_demand.load(std::memory_order_relaxed), g_stats.on_demand_ns.load(std::memory_order_relaxed)};
}

RendererTimes renderer_times() {
    RendererTimes t;
    t.draws = g_stats.draws, t.draw_ns = g_stats.draw_ns, t.texture_ns = g_stats.texture_ns;
    t.hash_ns = g_stats.hash_ns, t.hash_bytes = g_stats.hash_bytes, t.decode_ns = g_stats.decode_ns, t.decode_bytes = g_stats.texture_bytes;
    t.surface_textures = g_stats.surface_textures, t.upload_ns = g_stats.upload_ns;
    t.flushes = g_stats.flushes, t.flush_ns = g_stats.flush_ns, t.gpu_wait_ns = g_stats.wait_ns;
    t.writebacks_rsx = g_stats.on_demand_rsx, t.writeback_rsx_ns = g_stats.on_demand_rsx_ns;
    t.writebacks_other = g_stats.on_demand - t.writebacks_rsx, t.writeback_other_ns = g_stats.on_demand_ns - t.writeback_rsx_ns;
    t.gpu_draw_ns = g_stats.gpu_draw_ns;
    t.program_ns = g_stats.program_ns, t.vertex_ns = g_stats.vertex_ns, t.constant_ns = g_stats.constant_ns;
    t.watched_bytes = g_stats.watched_bytes, t.watch_faults = g_watch_faults;
    t.kept_vertex_bytes = g_stats.kept_bytes;
    for (size_t i = 0; i < t.read_again.size(); ++i) t.read_again[i] = g_stats.read_again[i];
    t.read_again_bytes = g_stats.read_again_bytes, t.reads_told = g_stats.reads_told;
    t.arena_bytes = g_stats.arena_bytes;
    for (size_t i = 0; i < t.arena_kinds.size(); ++i) t.arena_kinds[i] = g_stats.arena_kinds[i];
    t.images = g_stats.images, t.image_ns = g_stats.image_ns;
    t.surface_images = g_stats.surface_images, t.surface_image_ns = g_stats.surface_image_ns, t.surface_staging_ns = g_stats.surface_staging_ns;
    t.surface_stagings = g_stats.surface_stagings, t.surface_reads = g_stats.surface_reads, t.surface_read_ns = g_stats.surface_read_ns;
    t.fresh_reads = g_stats.fresh_reads, t.fresh_read_ns = g_stats.fresh_read_ns, t.surface_discards = g_stats.surface_discards, t.one_colour_reads = g_stats.one_colour_reads;
    t.surface_grows = g_stats.surface_grows, t.surface_grow_ns = g_stats.surface_grow_ns;
    t.overlap_flushes = g_stats.overlap_flushes, t.overlap_flush_ns = g_stats.overlap_flush_ns;
    t.evicted = g_stats.evicted, t.evict_ns = g_stats.evict_ns;
    for (size_t i = 0; i < kDrawSteps; ++i) t.step_ns[i] = g_stats.step_ns[i];
    t.pipeline_ns = pipeline_counts().drawing_ns;
    return t;
}

void renderer_on_rsx_thread() { t_rsx_thread = true; }

void renderer_pipelines_wait() {
    if (g_renderer) g_renderer->cache.wait_ahead();
}

void renderer_pipelines_save() {
    if (!g_renderer) return;
    g_renderer->cache.made_elsewhere();  // (the window's own: its filters, the menu)
    g_renderer->cache.save(true);
}

void renderer_pipelines_keep(bool begun) {
    if (!g_renderer) return;
    if (begun) g_renderer->cache.made_elsewhere();
    g_renderer->cache.save(false);
}

VkPipelineCache renderer_pipeline_cache() { return g_renderer ? g_renderer->cache.driver_cache() : VK_NULL_HANDLE; }
uint64_t renderer_gpu_wait_ns() { return g_stats.wait_ns; }

namespace {
// Interpolated frames (renderer_set_interpolation). Each of the game's frames, its draws and clears as they came, is kept
// (two: the last and this one), and at its flip a frame between the two is drawn first: this frame's draws again, on
// surfaces of its own (Renderer::shadows), each with the vertex constants blended between its own and its counterpart's in
// the last frame (the nth draw of a kind, by its programs, vertices, surface and first texture, to the last frame's nth of
// that kind). The game moves things by the matrices there, so a draw can be placed at the chosen phase; a draw with no counterpart is
// drawn as it is. (The RSX's thread's alone.)
constexpr size_t kMostRecorded = 8192;  // draws and clears a frame: past that, the frame isn't interpolated
struct FrameRecord {
    struct Constants {
        std::array<float, kVertexConstants * 4> values;
        uint32_t first = 0, end = 0;  // those copied: what the draws given them read
        std::array<uint64_t, 8> read{};  // ...and which of them they read, a bit each (ConstantsRead::mask)
    };
    struct Item {
        bool clear = false;
        Draw draw;
        Clear cleared;
        uint32_t constants = 0;  // (a draw's) in `constants`
        uint64_t key = 0;        // (a draw's) its kind: draw_key
        KeptList list;           // (a draw's) the kept list it is drawn by (Draw::kept_indices), if any: its place stays as it is until the flip
    };
    std::vector<Item> items;  // (kept between frames, `count` of them this one's: the draws' vectors keep their storage)
    size_t count = 0;
    std::vector<Constants> constants;
    size_t constant_count = 0;
    uint64_t version = 0;  // the game's constants_version for the last of them
    bool whole = true;     // none left out
    uint32_t shown = 0;    // the surface its flip showed
    std::vector<std::pair<uint64_t, uint32_t>> ordered_draws;
    bool ordered = false;
    void reset() { count = 0, constant_count = 0, whole = true, ordered = false; }

    const auto& draw_kinds() {
        if (ordered) return ordered_draws;
        ordered_draws.clear();
        for (uint32_t i = 0; i < count; ++i) {
            if (items[i].clear) continue;
            // The game alternates display surfaces. A draw into the displayed surface has the same kind on both.
            const uint32_t surface = items[i].draw.color.address;
            ordered_draws.emplace_back((items[i].key ^ (surface == shown ? 1u : surface)) * 1099511628211ull, i);
        }
        std::ranges::sort(ordered_draws);
        ordered = true;
        return ordered_draws;
    }
    Item* add() {
        if (count >= kMostRecorded) return whole = false, nullptr;
        if (count == items.size()) items.emplace_back();
        return &items[count++];
    }
};
FrameRecord g_records[2];
unsigned g_record_now = 0;  // this frame's
void reset_records() { g_records[0].reset(), g_records[1].reset(); }

uint64_t draw_key(const Draw& d, const qilin::rt::TranslatedShader& vs, const qilin::rt::TranslatedShader& fs, uint32_t surface) {
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(vs.address), mix(fs.address), mix(surface), mix(d.primitive), mix(d.first), mix(d.count), mix(d.index_count());
    // Keep ascending input order and mix only the first active texture.
    for (uint32_t inputs = vs.inputs & 0xffffu; inputs; inputs &= inputs - 1)
        mix(d.attribute_address[std::countr_zero(inputs)]);
    const uint32_t textures = fs.textures & 0xffffu;
    if (textures) mix(d.textures[std::countr_zero(textures)].address);
    return h;
}

void record_draw(const Draw& d, const qilin::rt::TranslatedShader& vs, const qilin::rt::TranslatedShader& fs) {
    FrameRecord& f = g_records[g_record_now];
    FrameRecord::Item* item = f.add();
    if (!item) return;
    item->clear = false;
    item->draw = d;
    item->draw.vertex_constants = nullptr;  // (given at its replay)
    if (d.kept_indices) item->list = *d.kept_indices;
    if (d.fragment_program.empty()) {
        // (Its own copy, for the replay: the game may change it by then.)
        const uint8_t* const program = guest_memory() + d.fragment_address;
        item->draw.fragment_program.assign(program, program + fragment_program_length(guest_memory(), d.fragment_address, d.at));
    }
    item->key = draw_key(d, vs, fs, 0);  // (and its surface: replay_frame's kinds)
    // The constants the program reads, copied once for each of the game's versions of them.
    const uint32_t first = vs.constants_end ? std::min<uint32_t>(vs.constants_first, kVertexConstants) : 0;
    const uint32_t end = vs.constants_end ? std::min<uint32_t>(vs.constants_end, kVertexConstants) : kVertexConstants;
    const auto copy = [&](FrameRecord::Constants& c, uint32_t from, uint32_t to) {
        if (from < to) std::memcpy(c.values.data() + 4 * from, d.vertex_constants + 4 * from, size_t{to - from} * 16);
    };
    const std::array<uint64_t, 8>& read = g_renderer->last_constants_read->mask;  // (the program's, just found: vertex_shader)
    if (f.constant_count == 0 || f.version != d.constants_version) {
        if (f.constant_count == f.constants.size()) f.constants.emplace_back();
        FrameRecord::Constants& c = f.constants[f.constant_count++];
        c.first = first, c.end = std::max(first, end);
        copy(c, first, end);
        c.read = read;
        f.version = d.constants_version;
    } else if (FrameRecord::Constants& c = f.constants[f.constant_count - 1]; first < end) {
        if (c.first >= c.end) c.first = first, c.end = end, copy(c, first, end);
        if (first < c.first) copy(c, first, c.first), c.first = first;
        if (end > c.end) copy(c, c.end, end), c.end = end;
        for (size_t i = 0; i < read.size(); ++i) c.read[i] |= read[i];
    }
    item->constants = static_cast<uint32_t>(f.constant_count - 1);
}

void record_clear(const Clear& c) {
    if (FrameRecord::Item* item = g_records[g_record_now].add()) item->clear = true, item->cleared = c;
}

// The constants that are whole matrices by the programs' own names, four columns each: mWV, mWVP, mWorld, mWIT, mShadow,
// mLight (turns.hpp).
constexpr uint32_t kMatricesEnd = 24;

// Whether a draw's model has its own origin in it, or no further out than its size: what is turned about that origin (a
// wheel, a car). What lies far from it (the track, in the world's own coordinates) is seen turning because the camera does,
// and is nearest its place halfway number by number.
bool origin_within(const Draw& d) {
    const uint32_t format = d.attribute_format[0], stride = (format >> 8) & 0xff, step = d.count / 64 + 1, count = (d.count + step - 1) / step;
    std::array<float, 4 * 64> at;  // (some of its vertices, up to 64 of them; the cars' are halves)
    if (((format >> 4) & 15) < 3 || d.count == 0 ||
        !decode_attributes(format, guest_memory() + d.attribute_address[0] + size_t{d.first} * stride, size_t{stride} * step, count, at.data()))
        return false;
    std::array<float, 3> low, high;
    low.fill(std::numeric_limits<float>::max()), high.fill(std::numeric_limits<float>::lowest());
    for (size_t v = 0; v < count; ++v)
        for (size_t k = 0; k < 3; ++k) low[k] = std::min(low[k], at[4 * v + k]), high[k] = std::max(high[k], at[4 * v + k]);
    float size = 0;
    for (size_t k = 0; k < 3; ++k) size = std::max(size, high[k] - low[k]);
    for (size_t k = 0; k < 3; ++k)
        if (!(low[k] <= size && high[k] >= -size)) return false;
    return true;
}

// All phases between two frames use the same draw counterparts. Match once before replaying any of them.
bool match_replay_draws(Renderer& r) {
    FrameRecord& now = g_records[g_record_now];
    FrameRecord& before = g_records[g_record_now ^ 1];
    if (!now.whole || !before.whole) return false;
    if (now.count == 0 || before.count == 0) return false;
    // The next pair reuses this frame's sorted draw kinds.
    const auto& ours = now.draw_kinds();
    const auto& theirs = before.draw_kinds();
    auto& match = r.replay_matches;
    match.assign(now.count, -1);
    size_t matched = 0;
    for (size_t i = 0, j = 0; i < ours.size() && j < theirs.size();) {
        if (ours[i].first < theirs[j].first) ++i;
        else if (theirs[j].first < ours[i].first) ++j;
        else match[ours[i].second] = static_cast<int32_t>(theirs[j].second), ++matched, ++i, ++j;
    }
    if (matched * 2 < ours.size()) return ++r.not_replayed, false;
    ++r.replay_pairs;
    return true;
}

// `count` numbers, each that differs this far from its last frame's value to this one's. (What stands still stays exactly, an
// infinity too; std::lerp's checks can't be made vectors of.)
void blend_numbers(float* out, const float* was, const float* is, size_t count, float phase) {
    for (size_t i = 0; i < count; ++i) {
        const float between = was[i] + (is[i] - was[i]) * phase;
        out[i] = is[i] != was[i] ? between : is[i];
    }
}

// A pair's constants at a phase (those its draws read), and where they are: in `halfway`, or this frame's own where nothing is their counterpart.
const float* blend_constants(Renderer& r, Renderer::Replay::Pair& p, float phase, std::array<float, kVertexConstants * 4>& halfway) {
    const FrameRecord::Constants& a = g_records[g_record_now].constants[p.ours];
    if (p.theirs < 0) return a.values.data();
    const FrameRecord::Constants& b = g_records[g_record_now ^ 1].constants[static_cast<size_t>(p.theirs)];
    for (uint32_t word = 0; word < a.read.size(); ++word)
        for (uint64_t left = a.read[word]; left;) {
            const auto from = static_cast<uint32_t>(std::countr_zero(left)), run = static_cast<uint32_t>(std::countr_one(left >> from));
            left = from + run < 64 ? left & (~uint64_t{0} << (from + run)) : 0;
            const uint32_t first = word * 64 + from, end = first + run;
            const uint32_t both = std::clamp(b.first, first, end), alone = std::clamp(b.end, both, end);  // (with a counterpart)
            std::copy(a.values.begin() + 4 * first, a.values.begin() + 4 * both, halfway.begin() + 4 * first);
            blend_numbers(halfway.data() + 4 * both, b.values.data() + 4 * both, a.values.data() + 4 * both, size_t{alone - both} * 4, phase);
            std::copy(a.values.begin() + 4 * alone, a.values.begin() + 4 * end, halfway.begin() + 4 * alone);
        }
    // What turns, as a turn (turns.hpp): the programs' matrices, whole in both frames.
    for (uint32_t c = 0; c < kMatricesEnd; c += 4) {
        if (c < a.first || c + 4 > a.end || c < b.first || c + 4 > b.end || !(a.read[0] >> c & 15)) continue;
        const float *was = b.values.data() + 4 * c, *is = a.values.data() + 4 * c;
        Turn turn;
        if (std::memcmp(was, is, 48) == 0 || !turn_between(was, is, turn)) continue;
        if (p.within < 0) p.within = origin_within(*p.draw) ? 1 : 0;
        if (!p.within) break;
        turn_at(was, is, turn, phase, halfway.data() + 4 * c);
        ++r.turned, r.turned_least = std::min(r.turned_least, std::sqrt((1 + turn.cosine) / 2));
    }
    return halfway.data();
}

// `others_follow`: the flip has more pictures in between after this one (Renderer::Replay).
void replay_frame(Renderer& r, float phase, bool others_follow) {
    FrameRecord& now = g_records[g_record_now];
    const auto& match = r.replay_matches;
    r.replaying = true;
    g_hud.begin();
    ++r.replays;
    Renderer::Replay& noted = r.replay;
    // (A development aid for comparing pictures and times: RR7_REPLAY_AGAIN=0 records each picture in between.)
    const char* const again = std::getenv("RR7_REPLAY_AGAIN");
    noted.noting = others_follow && !r.recording && !r.care && !(again && *again == '0'), noted.whole = false;
    noted.pairs.clear(), noted.blocks.clear(), noted.pieces.clear(), noted.surfaces.clear();
    noted.batch = r.flushes, noted.images_gone = r.images_gone;
    // The constants a draw is given: blended at this phase when the source versions differ from the draw before's (each
    // pair its own version, past any the game's can reach, so the renderer copies them again only then).
    static std::array<float, kVertexConstants * 4> halfway;
    const float* blended = nullptr;
    static uint64_t versions = 0;
    int64_t last_ours = -1, last_theirs = -2;
    for (uint32_t i = 0; i < now.count && !r.no_between; ++i) {
        FrameRecord::Item& item = now.items[i];
        if (item.clear) {
            renderer_clear(item.cleared);
            continue;
        }
        Draw& d = item.draw;
        const int64_t theirs_at = match[i] < 0 ? int64_t{-1} : int64_t{g_records[g_record_now ^ 1].items[static_cast<size_t>(match[i])].constants};
        if (static_cast<int64_t>(item.constants) != last_ours || theirs_at != last_theirs) {
            last_ours = item.constants, last_theirs = theirs_at, ++versions;
            noted.pairs.push_back({item.constants, theirs_at, &d});
            blended = blend_constants(r, noted.pairs.back(), phase, halfway);
        }
        d.vertex_constants = blended;
        d.constants_version = (uint64_t{1} << 63) | versions;
        if (d.kept_indices) d.kept_indices = &item.list;
        renderer_draw(d);
    }
    if (noted.noting && r.recording && r.flushes == noted.batch && r.images_gone == noted.images_gone) {
        noted.whole = true;
        for (SurfaceEntry* s : r.relaid) noted.surfaces.push_back({s, s->submitted, {}});
        for (SurfaceEntry* s : r.touched)
            if (!s->relaid) noted.surfaces.push_back({s, s->layout, {}});
    }
    renderer_flush("an interpolated frame");
    for (Renderer::Replay::Surface& s : noted.surfaces) s.ended = s.entry->layout;  // (the flush may move them once more)
    noted.noting = false;
    r.replaying = false;
}

// A flip's next picture in between, at `phase`, by the first one's commands done again with this phase's constants (Renderer::
// Replay): false where they can't be, and it is drawn as the first was. `n`: the how manieth such picture of this flip.
bool replay_again(Renderer& r, float phase, size_t n) {
    Renderer::Replay& p = r.replay;
    Renderer::Batch& b = r.batches[p.batch % kBatchesInFlight];
    if (!p.whole || r.no_between || r.recording || r.flushes != p.batch + 1 || r.images_gone != p.images_gone || b.number != p.batch || n >= b.again.size()) return false;
    Renderer::Batch::Again& again = b.again[n];
    VkDeviceSize bytes = 0;
    for (const Renderer::Replay::Piece& piece : p.pieces) bytes += (piece.used + 15) & ~VkDeviceSize{15};
    const VkDeviceSize from = (r.arena_used + 15) & ~VkDeviceSize{15};
    if (again.submitted || from + bytes > b.arena.size) return false;
    r.arena_used = from + bytes;
    static std::vector<VkBufferCopy> copies;  // (kept between pictures: only the RSX's thread draws)
    copies.clear();
    VkDeviceSize next = from;
    for (const Renderer::Replay::Piece& piece : p.pieces) copies.push_back({next, piece.at, piece.used}), next += (piece.used + 15) & ~VkDeviceSize{15};
    static std::array<float, kVertexConstants * 4> halfway;
    const float* blended = nullptr;
    uint32_t last = UINT32_MAX;
    for (const Renderer::Replay::Block& block : p.blocks) {
        if (block.pair != last) blended = blend_constants(r, p.pairs[block.pair], phase, halfway), last = block.pair;
        for (uint32_t i = 0; i < block.read.count; ++i) {
            const auto [first, end] = block.read.runs[i];
            const VkDeviceSize place = block.at + VkDeviceSize{first} * 16 - copies[block.piece].dstOffset;
            std::memcpy(static_cast<uint8_t*>(b.arena.mapped) + copies[block.piece].srcOffset + place, blended + 4 * first, size_t{end - first} * 16);
        }
    }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    host::check(vkBeginCommandBuffer(again.before, &begin), "vkBeginCommandBuffer");
    const auto wait = [&](VkPipelineStageFlags2 src, VkAccessFlags2 wrote, VkPipelineStageFlags2 dst, VkAccessFlags2 then) {
        VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        barrier.srcStageMask = src, barrier.srcAccessMask = wrote, barrier.dstStageMask = dst, barrier.dstAccessMask = then;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.memoryBarrierCount = 1, dependency.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(again.before, &dependency);
    };
    constexpr VkPipelineStageFlags2 kVertices = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, kCopies = VK_PIPELINE_STAGE_2_COPY_BIT;
    if (!copies.empty()) {
        // (The picture before read them there, or a copy put them there that nothing read.)
        wait(kVertices | kCopies, VK_ACCESS_2_TRANSFER_WRITE_BIT, kCopies, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdCopyBuffer(again.before, b.arena.buffer, b.arena.buffer, static_cast<uint32_t>(copies.size()), copies.data());
        wait(kCopies, VK_ACCESS_2_TRANSFER_WRITE_BIT, kVertices, VK_ACCESS_2_UNIFORM_READ_BIT);
    }
    // (A write-back on another thread leaves a surface in the layout it says, under this lock.)
    const std::lock_guard pending_lock(g_pending_mutex);
    Barriers back(again.before);
    for (const Renderer::Replay::Surface& s : p.surfaces)
        if (s.entry->submitted != s.begun) back.add(s.entry->image.image, s.entry->submitted, s.begun, s.entry->submitted, aspects(*s.entry), s.entry->layer);
    back.give();
    host::check(vkEndCommandBuffer(again.before), "vkEndCommandBuffer");
    const VkCommandBuffer buffers[2] = {again.before, b.cmd};
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 2, submit.pCommandBuffers = buffers;
    {
        const std::lock_guard lock(*r.queue);
        renderer_submit(r, submit, again.fence, "a picture in between drawn again");
    }
    again.submitted = true;
    for (const Renderer::Replay::Surface& s : p.surfaces) {
        s.entry->layout = s.entry->submitted = s.ended;
        if (s.entry->shadow) ++s.entry->version;
    }
    ++r.replayed_again;
    return true;
}

SurfaceEntry* held_surface(Renderer& r, const TextureUnit& t, uint32_t address) {
    // (An interpolated frame's surface drawn in it, first.)
    if (r.replaying)
        if (const auto shadow = r.shadows.find({address, 8u, t.control3 & 0xfffff, 0u}); shadow != r.shadows.end() && shadow->second.image.image &&
                                                                                          shadow->second.shadow_replay == r.replays &&
                                                                                          (t.rect >> 16) <= shadow->second.desc.width &&
                                                                                          (t.rect & 0xffff) <= shadow->second.desc.height)
            return &shadow->second;
    const auto found = r.surfaces.find({address, 8u, t.control3 & 0xfffff, 0u});
    if (found == r.surfaces.end() || !found->second.image.image || (t.rect >> 16) > found->second.desc.width || (t.rect & 0xffff) > found->second.desc.height)
        return nullptr;
    SurfaceEntry& s = found->second;
    if (s.touched || s.pending.load(std::memory_order_acquire)) return &s;
    // (A half of the screen that something looked at in guest memory: the picture still, for as long as its bytes are there.)
    return s.screen_copy && s.resident && !s.one_colour && surface_hash(s.desc) == s.written_hash ? &s : nullptr;
}

// Likewise the surface whose pixels from (x, y) on the texture is, where it begins at none: a split screen's glow, which the game
// lays down in small pictures one under another on the screen itself. (Each ended the batch and had the whole screen written back,
// twice a frame.)
// (Only within what was drawn on it since guest memory last had it, as a write-back writes only that: the rest of a surface
// declared larger than its picture can be a texture of the game's, newer in guest memory. And only where no other surface still
// to be written back is over the same bytes.)
SurfaceEntry* held_around(Renderer& r, const TextureUnit& t, uint32_t& x, uint32_t& y) {
    const uint32_t width = t.rect >> 16, height = t.rect & 0xffff, pitch = t.control3 & 0xfffff;
    if (!pitch || !width || !height) return nullptr;
    const uint64_t bytes = uint64_t{pitch} * (height - 1) + uint64_t{width} * 4;
    SurfaceEntry* found = nullptr;
    for (auto& [key, s] : r.surfaces) {
        const Surface& d = s.desc;
        if (!s.image.image || !(s.touched || s.pending.load(std::memory_order_acquire)) || !overlaps(t.address, bytes, d.address, surface_bytes(d))) continue;
        if (found || d.format != 8 || s.depth || d.pitch != pitch || t.address <= d.address || (t.address - d.address) % 4) return nullptr;
        x = (t.address - d.address) % pitch / 4, y = (t.address - d.address) / pitch;
        if (uint64_t{x} + width > d.width || uint64_t{y} + height > d.height) return nullptr;
        found = &s;
    }
    if (!found) return nullptr;
    const auto within = [&](uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) { return x0 <= x && y0 <= y && x + width <= x1 && y + height <= y1; };
    if (within(found->drawn_x0, found->drawn_y0, found->drawn_x1, found->drawn_y1)) return found;
    const std::lock_guard lock(g_pending_mutex);  // (a write-back on another thread cleans the dirty rectangle)
    return found->pending && within(std::min(found->dirty_x0, found->drawn_x0), std::min(found->dirty_y0, found->drawn_y0), std::max(found->dirty_x1, found->drawn_x1),
                                    std::max(found->dirty_y1, found->drawn_y1))
               ? found
               : nullptr;
}

// ---- AMD FSR 3 (renderer_set_fsr3; fsr3/; docs/runtime.md, "FSR 3")

// The upscaler, its inputs and the motion pass's layout, made the first time they are wanted. False where this GPU can't.
bool fsr3_ready(Renderer& r) {
    Fsr3State& f = r.fsr3;
    if (f.ready >= 0) return f.ready == 1;
    const host::Gpu& gpu = *r.gpu;
    std::string why;
    if (!gpu.storage_without_format) why = "this GPU has no storage images without a format (shaderStorageImageReadWithoutFormat and ...WriteWithoutFormat)";
    else if (!r.depth_sampled) why = "this GPU has no sampling of its depth format";
    if (why.empty()) {
        fsr3_upscale_init({gpu.physical, gpu.device, r.cache.driver_cache(), gpu.storage_without_format});
        if (!fsr3_upscale_available()) why = "this GPU has no FSR 3 upscaler (its formats or features)";
    }
    if (why.empty() && !f.inputs.init(gpu.physical, gpu.device, r.cache.driver_cache(), kBatchesInFlight, &why)) {
        f.inputs.destroy();
        why = "its inputs couldn't be made (" + why + " failed)";  // (it said "this GPU has vkCreateSampler")
    }
    r.cache.made_elsewhere();  // (some twenty compute pipelines, compiled anew at every start before)
    f.ready = why.empty() ? 1 : 0;
    if (f.ready) qilin::rt::log("FSR 3 is on: the race's scene %s", f.ratio > 1.0f ? "upscaled" : "anti-aliased at the render resolution");
    else qilin::rt::log("FSR 3 is off: %s", why.c_str());
    return f.ready == 1;
}

// FSR 3 turned off in the menu kept its images for the rest of the run: the upscaler's history and work images, its
// inputs' motion and output, and frame generation's (three display-sized pictures and its own), hundreds of MB of GPU
// memory at 4K. Given back once it has stayed off this many flips (not at once: a player trying it on and off doesn't wait
// for them made again each time); made again when it is turned on, as the first time.
inline constexpr uint32_t kFsr3OffFlips = 300;
inline constexpr uint32_t kFsr3RetryFlips = 120;  // (fsr3_failed)

void fsr3_release(Renderer& r, bool upscaler) {
    Fsr3State& f = r.fsr3;
    const host::Gpu& gpu = *r.gpu;
    {
        const std::lock_guard lock(*r.queue);
        host::check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");  // (the last frames to use them)
    }
    if (f.fg_ready == 1) fsr3_fg_release();
    f.hudless.destroy(gpu), f.with_hud.destroy(gpu), f.made.destroy(gpu);
    f.fg_reset = true;
    f.fg_no_memory = false;
    if (upscaler) {
        fsr3_upscale_release();
        f.inputs.release_images();
        r.stretch_aside.let_go(gpu);
        f.reset = true;
    }
    qilin::rt::log("FSR 3%s is off: its GPU memory is given back", upscaler ? "" : "'s frame generation");
}

// At a flip: the next frame's scene. FSR 3 on, the scene's surface is the one the most of this frame's 3D draws went to;
// the next frame draws it jittered (and smaller, upscaling) until it ends. The constants kept for per-object motion turn.
void fsr3_turn(Renderer& r) {
    Fsr3State& f = r.fsr3;
    const bool was = f.active && f.ran;
    if (!was) f.fg_reset = true;
    const uint64_t options = fsr3_options_now();
    f.ratio = std::bit_cast<float>(static_cast<uint32_t>((options & kFsr3RatioMask) >> 32));
    f.sharpness = std::bit_cast<float>(static_cast<uint32_t>(options));
    f.fg = (options & kFsr3FrameGeneration) != 0;
    f.active = f.drawn = f.ended = f.ran = false;
    f.have_hudless = false;
    f.moved.clear();
    std::swap(f.before, f.now), std::swap(f.before_values, f.now_values);
    f.now.clear(), f.now_values.clear(), f.seen.clear();
    f.still.clear(), f.kept = f.unmatched = 0;
    uint32_t most = 0;
    for (const auto& [pair, n] : f.counts)
        if (n > most) most = n, f.colour = pair.first, f.depth = pair.second;
    f.known = most > 0;
    f.last_counted_scene = nullptr;
    f.counts.clear();
    if (f.retry_in && f.ready == 0) {
        if (f.retry_in == kFsr3RetryFlips) fsr3_release(r, true);
        if (!--f.retry_in && f.failures < 2) f.ready = 1;  // (made again as it is next used)
    }
    if (f.ready == 1) {  // (turned off long enough: its images given back, once)
        const bool off = f.ratio <= 0.0f;
        f.off_flips = off ? std::min(f.off_flips + 1, kFsr3OffFlips + 1) : 0;
        f.fg_off_flips = off || !f.fg ? std::min(f.fg_off_flips + 1, kFsr3OffFlips + 1) : 0;
        if (f.off_flips == kFsr3OffFlips) fsr3_release(r, true);
        else if (f.fg_off_flips == kFsr3OffFlips && (f.hudless.image || f.fg_ready == 1 || f.fg_no_memory)) fsr3_release(r, false);
    }
    // (On a split screen each frame is the other player's view: what FSR 3 keeps of the last ones is of something else, every time.)
    if (f.ratio <= 0.0f || !f.known || r.replaying || r.split_screen || !fsr3_ready(r)) {
        f.reset = true;
        return;
    }
    const auto colour = r.surfaces.find(f.colour);
    if (colour == r.surfaces.end() || !colour->second.image.image) return;
    const uint32_t out_w = colour->second.image.width, out_h = colour->second.image.height;
    // (Its depth must be there and as large, or the scene, drawn smaller, would find nothing to make it larger at its end.)
    const auto depth = r.surfaces.find(f.depth);
    if (depth == r.surfaces.end() || depth->second.image.width < out_w || depth->second.image.height < out_h) return;
    const float ratio = std::clamp(f.ratio, 1.0f, 2.0f);
    const uint32_t w = std::max(1u, static_cast<uint32_t>(static_cast<float>(out_w) / ratio)), h = std::max(1u, static_cast<uint32_t>(static_cast<float>(out_h) / ratio));
    if (!was || w != f.render_w || h != f.render_h || out_w != f.out_w || out_h != f.out_h) {
        f.reset = true;
        f.viewport_scale_x = static_cast<float>(w) / static_cast<float>(out_w);
        f.viewport_scale_y = static_cast<float>(h) / static_cast<float>(out_h);
        f.rect_scale_x = static_cast<double>(w) / out_w;
        f.rect_scale_y = static_cast<double>(h) / out_h;
    }
    f.render_w = w, f.render_h = h, f.out_w = out_w, f.out_h = out_h;
    fsr3_upscale_jitter(static_cast<int32_t>(f.index++), std::max(fsr3_upscale_phase_count(w, out_w), 1), &f.jitter_x, &f.jitter_y);
    f.active = true;
}

// Whether a draw or clear on this surface is the scene's, drawn for FSR 3.
bool fsr3_scene(const Renderer& r, const Surface& colour) {
    const Fsr3State& f = r.fsr3;
    // Draw and clear callers have already obtained the colour entry for this surface.
    return f.active && !f.ended && !r.replaying && colour_key(colour) == f.colour;
}

// A pixel rectangle of the scene's surface, as the scene is drawn in its image (its top left, smaller when upscaling).
VkRect2D fsr3_rect(const Fsr3State& f, VkRect2D rect) {
    if (f.render_w == f.out_w && f.render_h == f.out_h) return rect;
    const double sx = f.rect_scale_x, sy = f.rect_scale_y;
    const auto x0 = static_cast<int32_t>(std::floor(rect.offset.x * sx)), y0 = static_cast<int32_t>(std::floor(rect.offset.y * sy));
    const auto x1 = static_cast<int32_t>(std::ceil((rect.offset.x + static_cast<double>(rect.extent.width)) * sx));
    const auto y1 = static_cast<int32_t>(std::ceil((rect.offset.y + static_cast<double>(rect.extent.height)) * sy));
    return {{x0, y0}, {static_cast<uint32_t>(std::max(0, x1 - x0)), static_cast<uint32_t>(std::max(0, y1 - y0))}};
}

// The motion pass's descriptor set layout (this frame's vertex constants at binding 0, the last frame's at 1, both the
// batch's arena), its pipeline layout (the programs' 32 bytes of push constants, then half the viewport for the fragment
// shader) and the fragment shader (fsr3_object_motion.frag).
bool fsr3_motion_layout(Renderer& r) {
    Fsr3State& f = r.fsr3;
    if (f.motion_layout) return true;
    if (f.motion_off) return false;
    const VkDevice device = r.gpu->device;
    VkDescriptorSetLayoutBinding b[2] = {};
    for (uint32_t i = 0; i < 2; ++i)
        b[i].binding = i, b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, b[i].descriptorCount = 1, b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 2, sl.pBindings = b;
    const VkPushConstantRange push[] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 32}, {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 8}};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * kBatchesInFlight};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = kBatchesInFlight, dp.poolSizeCount = 1, dp.pPoolSizes = &size;
    size_t bytes = 0;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.pCode = fsr3::object_motion_shader(&bytes), mi.codeSize = bytes;
    bool ok = vkCreateDescriptorSetLayout(device, &sl, nullptr, &f.motion_set_layout) == VK_SUCCESS;
    pl.setLayoutCount = 1, pl.pSetLayouts = &f.motion_set_layout, pl.pushConstantRangeCount = 2, pl.pPushConstantRanges = push;
    ok = ok && vkCreatePipelineLayout(device, &pl, nullptr, &f.motion_layout) == VK_SUCCESS;
    ok = ok && vkCreateDescriptorPool(device, &dp, nullptr, &f.motion_pool) == VK_SUCCESS;
    for (VkDescriptorSet& set : f.motion_sets) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = f.motion_pool, ai.descriptorSetCount = 1, ai.pSetLayouts = &f.motion_set_layout;
        ok = ok && vkAllocateDescriptorSets(device, &ai, &set) == VK_SUCCESS;
    }
    ok = ok && vkCreateShaderModule(device, &mi, nullptr, &f.motion_fs) == VK_SUCCESS;
    if (!ok) {
        qilin::rt::log("FSR 3: no per-object motion (its pipeline layout couldn't be made)");
        f.motion_off = true;
        if (f.motion_layout) vkDestroyPipelineLayout(device, f.motion_layout, nullptr), f.motion_layout = VK_NULL_HANDLE;
        // (The rest made before the failure as well: they were left.)
        if (f.motion_fs) vkDestroyShaderModule(device, f.motion_fs, nullptr), f.motion_fs = VK_NULL_HANDLE;
        if (f.motion_pool) vkDestroyDescriptorPool(device, f.motion_pool, nullptr), f.motion_pool = VK_NULL_HANDLE;
        if (f.motion_set_layout) vkDestroyDescriptorSetLayout(device, f.motion_set_layout, nullptr), f.motion_set_layout = VK_NULL_HANDLE;
    }
    return ok;
}

// A moved draw's motion pipeline: its program's motion form with the motion fragment shader, its vertex formats, its
// topology's class; depth tested less-or-equal against the scene's depth, nothing written but the motion (RG16F).
VkPipeline fsr3_motion_pipeline(Renderer& r, const Fsr3State::Moved& m) {
    Fsr3State& f = r.fsr3;
    uint64_t formats[2] = {};
    std::memcpy(formats, m.formats.data(), 16);
    const uint32_t topology_class = m.dynamic.topology <= VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 0u : m.dynamic.topology <= VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ? 1u : 2u;
    const auto key = std::make_tuple(m.vs, formats[0], formats[1], topology_class);
    if (const auto it = f.motion_pipelines.find(key); it != f.motion_pipelines.end()) return it->second;
    const VkDevice device = r.gpu->device;
    VkShaderModule& vs = f.motion_modules[m.vs];
    if (!vs) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.pCode = m.vs->variant_spirv[2], mi.codeSize = m.vs->variant_words[2] * 4;
        if (vkCreateShaderModule(device, &mi, nullptr, &vs) != VK_SUCCESS) vs = VK_NULL_HANDLE;
    }
    VkPipeline p = VK_NULL_HANDLE;
    if (vs) {
        VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT, stages[0].module = vs, stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, stages[1].module = f.motion_fs, stages[1].pName = "main";
        // (The picture the game's own width: the widescreen arithmetic left out, as in the draws' own pipelines
        // (recomp/src/rsx_spirv.hpp: kWideSpecialisation, 6).)
        constexpr VkSpecializationMapEntry wide_entry{6, 0, sizeof(VkBool32)};
        constexpr VkBool32 never_wide = VK_FALSE;
        const VkSpecializationInfo narrow{1, &wide_entry, sizeof never_wide, &never_wide};
        if (!(r.wide > 1.0f)) stages[0].pSpecializationInfo = &narrow;
        std::array<VkVertexInputBindingDescription, 16> bindings{};
        std::array<VkVertexInputAttributeDescription, 16> attributes{};
        uint32_t inputs = 0;
        for (uint32_t a = 0; a < 16; ++a)
            if (const uint8_t fmt = m.formats[a]) {
                const VertexInput in = vertex_input(fmt);
                bindings[inputs] = {a, in.stride, in.per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
                attributes[inputs] = {a, a, in.format, 0};
                ++inputs;
            }
        VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vertex.vertexBindingDescriptionCount = inputs, vertex.pVertexBindingDescriptions = bindings.data();
        vertex.vertexAttributeDescriptionCount = inputs, vertex.pVertexAttributeDescriptions = attributes.data();
        VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        assembly.topology = topology_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : topology_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport.viewportCount = 1, viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.lineWidth = 1.0f, raster.polygonMode = VK_POLYGON_MODE_FILL;
        VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        depth.depthTestEnable = VK_TRUE, depth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;
        VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blending.attachmentCount = 1, blending.pAttachments = &blend;
        const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT,  VK_DYNAMIC_STATE_SCISSOR,           VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
                                                 VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                                 VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS};
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic.dynamicStateCount = static_cast<uint32_t>(std::size(dynamic_states)), dynamic.pDynamicStates = dynamic_states;
        const VkFormat motion_format = VK_FORMAT_R16G16_SFLOAT;
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.colorAttachmentCount = 1, rendering.pColorAttachmentFormats = &motion_format;
        rendering.depthAttachmentFormat = rendering.stencilAttachmentFormat = r.depth_format;
        VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        info.pNext = &rendering;
        info.stageCount = 2, info.pStages = stages;
        info.pVertexInputState = &vertex, info.pInputAssemblyState = &assembly, info.pViewportState = &viewport;
        info.pRasterizationState = &raster, info.pMultisampleState = &multisample, info.pDepthStencilState = &depth;
        info.pColorBlendState = &blending, info.pDynamicState = &dynamic;
        info.layout = f.motion_layout;
        if (vkCreateGraphicsPipelines(device, r.cache.driver_cache(), 1, &info, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
        r.cache.made_elsewhere();
    }
    if (!p) qilin::rt::log("FSR 3: no per-object motion for the vertex program at %08x", m.vs->address);
    f.motion_pipelines[key] = p;  // (none: not tried again)
    return p;
}

// A 3D draw of the scene (its constants in the arena at `constants_at`): kept, and if its constants differ from last frame's
// at the same draw, a moved draw to draw again into the motion image (Fsr3State). `needed`: the arena held room for it.
void fsr3_keep(Renderer& r, const Draw& d, const qilin::rt::TranslatedShader& vs, const qilin::rt::TranslatedShader& fs, Fsr3State::Moved&& m) {
    Fsr3State& f = r.fsr3;
    const uint32_t first = vs.constants_end ? std::min<uint32_t>(vs.constants_first, kVertexConstants) : 0;
    const uint32_t end = vs.constants_end ? std::min<uint32_t>(vs.constants_end, kVertexConstants) : kVertexConstants;
    uint64_t key = draw_key(d, vs, fs, d.color.address);
    key = (key ^ f.seen[key]++) * 1099511628211ull;
    const auto at = static_cast<uint32_t>(f.now_values.size());
    const float* values = d.vertex_constants + 4 * first;
    f.now_values.insert(f.now_values.end(), values, values + 4 * size_t{end - first});
    f.now[key] = {at, first, end};
    const auto was = f.before.find(key);
    ++f.kept;
    if (was == f.before.end() || was->second.first != first || was->second.end != end) {
        ++f.unmatched;
        return;
    }
    const float* before = f.before_values.data() + was->second.at;
    // (A thing that has its place in the world of its own, mWorld, constants 8 to 11, and stands where it did.)
    if (constexpr uint32_t kPlaced = 4, kWorld = 8, kWorldEnd = 12; f.still.size() < Fsr3State::kMostStill && first <= kPlaced && end >= kWorldEnd) {
        const ConstantsRead& read = *r.last_constants_read;
        constexpr uint64_t kBoth = 0xff0;
        uint32_t reads = 0;
        for (const uint64_t word : read.mask) reads += static_cast<uint32_t>(std::popcount(word));
        if ((read.mask[0] & kBoth) == kBoth && reads < end - first &&
            std::memcmp(before + 4 * (kWorld - first), values + 4 * (kWorld - first), 16 * sizeof(float)) == 0)
            f.still.push_back({was->second.at + 4 * size_t{kPlaced - first}, at + 4 * size_t{kPlaced - first},
                               {double{m.push[0]}, double{m.push[1]}, double{m.push[2]}, double{m.push[3]}, double{m.push[4]}, double{m.push[5]},
                                double{m.viewport.width}, double{m.viewport.height}, double{m.viewport.minDepth}, double{m.viewport.maxDepth}}});
    }
    if (std::memcmp(before, values, 4 * sizeof(float) * (end - first)) == 0) return;
    // Moved: the last frame's constants beside this frame's in the arena, at their places in a block of 468.
    if (!vs.variant_spirv[2] || (d.blend && !d.depth_write) || f.motion_off) return;
    const VkDeviceSize before_at = arena_take_block(r, kVertexConstants * 16, VkDeviceSize{first} * 16, VkDeviceSize{end} * 16);
    std::memcpy(arena_at(r, before_at + VkDeviceSize{first} * 16), before, size_t{end - first} * 16);
    if (f.moved_batch != r.flushes) f.dropped += f.moved.size(), f.moved.clear(), f.moved_batch = r.flushes;
    m.constants[1] = static_cast<uint32_t>(before_at);
    f.moved.push_back(std::move(m));
}

// The moved draws drawn again into the motion image (zero motion written there already: what stayed put), against the
// scene's depth (`depth_view` both aspects, in GENERAL).
void fsr3_draw_moved(Renderer& r, VkImageView depth_view) {
    Fsr3State& f = r.fsr3;
    if (f.moved_batch != r.flushes) f.dropped += f.moved.size(), f.moved.clear();
    // (A development aid: RR7_FSR3_REJECT=<n> has every one of them rejected, as by a driver that gives another depth, for n
    // scenes of every 2 n.)
    static const uint64_t reject = [] { const char* n = std::getenv("RR7_FSR3_REJECT"); return n ? std::strtoull(n, nullptr, 10) : 0; }();
    if (reject && f.scenes / reject % 2) f.moved.clear();
    if (f.moved.empty() || !fsr3_motion_layout(r)) return;
    const VkCommandBuffer cmd = r.cmd;
    const size_t slot = r.flushes % kBatchesInFlight;
    if (f.motion_set_arena[slot] != r.arena.buffer) {
        const VkDescriptorBufferInfo info{r.arena.buffer, 0, kVertexConstants * 16};
        VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (uint32_t i = 0; i < 2; ++i)
            w[i].dstSet = f.motion_sets[slot], w[i].dstBinding = i, w[i].descriptorCount = 1, w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
            w[i].pBufferInfo = &info;
        vkUpdateDescriptorSets(r.gpu->device, 2, w, 0, nullptr);
        f.motion_set_arena[slot] = r.arena.buffer;
    }
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, mb.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &dep);
    VkRenderingAttachmentInfo colour{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    colour.imageView = f.inputs.motion_view(), colour.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    colour.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth.imageView = depth_view, depth.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    // (Tested, never written: nothing to store, which a tiler would write out whole.)
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, depth.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = {{0, 0}, {f.render_w, f.render_h}};
    info.layerCount = 1, info.colorAttachmentCount = 1, info.pColorAttachments = &colour;
    info.pDepthAttachment = info.pStencilAttachment = &depth;
    vkCmdBeginRendering(cmd, &info);
    VkPipeline bound = VK_NULL_HANDLE;
    VkBuffer index_buffer = VK_NULL_HANDLE;  // (none bound yet)
    VkIndexType index_type = VK_INDEX_TYPE_MAX_ENUM;
    std::array<float, 2> bias_set{};
    const Fsr3State::Moved* last = nullptr;           // (the draw before: only what differs from it is set)
    for (const Fsr3State::Moved& m : f.moved) {
        const VkPipeline p = fsr3_motion_pipeline(r, m);
        if (!p) continue;
        if (p != bound) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p), bound = p;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, f.motion_layout, 0, 1, &f.motion_sets[slot], 2, m.constants.data());
        const float half[2] = {m.viewport.width * 0.5f, m.viewport.height * 0.5f};
        const bool same_viewport = last && std::memcmp(&last->viewport, &m.viewport, sizeof m.viewport) == 0;
        if (!last || last->push != m.push) vkCmdPushConstants(cmd, f.motion_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof m.push, m.push.data());
        if (!same_viewport) vkCmdPushConstants(cmd, f.motion_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, sizeof half, half);
        if (m.bindings) vkCmdBindVertexBuffers(cmd, m.first_binding, m.bindings, m.buffers.data(), m.offsets.data());
        const DynamicState* const had = last ? &last->dynamic : nullptr;
        if (!same_viewport) vkCmdSetViewport(cmd, 0, 1, &m.viewport);
        if (!last || std::memcmp(&last->scissor, &m.scissor, sizeof m.scissor) != 0) vkCmdSetScissor(cmd, 0, 1, &m.scissor);
        if (!had || had->topology != m.dynamic.topology) vkCmdSetPrimitiveTopology(cmd, m.dynamic.topology);
        if (!had || had->restart != m.dynamic.restart) vkCmdSetPrimitiveRestartEnable(cmd, m.dynamic.restart);
        if (!had || had->cull != m.dynamic.cull) vkCmdSetCullMode(cmd, m.dynamic.cull);
        if (!had || had->front != m.dynamic.front) vkCmdSetFrontFace(cmd, m.dynamic.front);
        // (A little nearer than it was drawn: another program of the same arithmetic, which a driver may round otherwise, and
        // a depth a hair behind the scene's own left the thing without its motion, in stripes and specks.)
        if (!had) vkCmdSetDepthBiasEnable(cmd, VK_TRUE);
        const float constant = (m.dynamic.bias ? m.dynamic.bias_constant : 0.0f) - 32.0f, slope = (m.dynamic.bias ? m.dynamic.bias_slope : 0.0f) - 0.5f;
        if (!had || constant != bias_set[0] || slope != bias_set[1])
            set_depth_bias(cmd, constant, slope, DepthBiasForm{r.gpu->depth_bias_unorm, r.gpu->depth_bias_exact}), bias_set = {constant, slope};
        last = &m;
        if (m.indexed) {
            if (m.index_buffer != index_buffer || m.index_type != index_type)
                vkCmdBindIndexBuffer(cmd, m.index_buffer, 0, m.index_type), index_buffer = m.index_buffer, index_type = m.index_type;
            vkCmdDrawIndexed(cmd, m.count, 1, m.first_index, 0, 0);
        } else {
            vkCmdDraw(cmd, m.count, 1, 0, 0);
        }
        ++f.moved_draws;
    }
    vkCmdEndRendering(cmd);
    f.moved.clear();
    r.bound = {};  // (its pipeline, sets, buffers and state are the motion pass's now)
}

// The camera's movement since the last frame, as the most of the still things have it (one whose place is given another way, a
// sky's, can differ). False where none tells it.
bool fsr3_camera(const Fsr3State& f, std::array<float, 16>& rows) {
    std::array<std::array<float, 16>, Fsr3State::kMostStill> all;
    size_t n = 0;
    for (const Fsr3State::Still& s : f.still)
        if (camera_rows(f.before_values.data() + s.before, f.now_values.data() + s.now, s.to, all[n])) ++n;
    const double w = f.render_w, h = f.render_h;
    const auto alike = [&](const std::array<float, 16>& a, const std::array<float, 16>& b) {
        for (const auto& [x, y, z] : {std::array{0.2, 0.3, 1.0}, std::array{0.8, 0.4, 0.999}, std::array{0.5, 0.8, 0.99}}) {
            const auto p = moved_to(a, x * w, y * h, z), q = moved_to(b, x * w, y * h, z);
            if (!(std::hypot(p[0] - q[0], p[1] - q[1]) < 1.0)) return false;
        }
        return true;
    };
    size_t best = 0, most = 0;
    for (size_t i = 0; i < n; ++i) {
        size_t agree = 0;
        for (size_t j = 0; j < n; ++j) agree += alike(all[i], all[j]) ? 1 : 0;
        if (agree > most) most = agree, best = i;
    }
    if (most) rows = all[best];
    return most != 0;
}

// The scene's end: FSR 3 run on it (its colour, depth and motion) into the image of its surface's size, which replaces
// the surface's picture; what is drawn on it after (the 2D) is drawn as it is, whole.
// The scene, drawn smaller in its surface's corner and not to be made larger by FSR 3 after all, stretched over it (its image in
// this layout, and left ready to draw to): the frame was shown with the race small in a corner of it.
void fsr3_stretch_scene(Renderer& r, SurfaceEntry& colour, VkImageLayout is) {
    const Fsr3State& f = r.fsr3;
    VkImageLayout now = is;
    const HalfSteps aside{1, {{{f.render_w, f.render_h}}}};
    if ((f.render_w != f.out_w || f.render_h != f.out_h) && blit_by_halves(r, aside, r.stretch_aside)) {
        host::transition(r.cmd, colour.image.image, now, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        r.stretch_aside.stretch(r.cmd, colour.image.image, f.render_w, f.render_h, f.out_w, f.out_h);
        now = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        colour.written = true, ++colour.version;
        colour.add_drawn(0, 0, colour.desc.width, colour.desc.height);
    }
    if (now != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) host::transition(r.cmd, colour.image.image, now, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    r.bound = {};
}

void fsr3_failed(Fsr3State& f, const char* why) {
    f.ready = 0, f.retry_in = kFsr3RetryFlips, f.good_since = 0;
    const bool again = ++f.failures < 2;
    qilin::rt::log("FSR 3 is off%s: %s", again ? " for two seconds" : "", why);
    if (!again) g_fsr3_given_up = true;
}

void fsr3_end_scene(Renderer& r) {
    Fsr3State& f = r.fsr3;
    if (!f.active || f.ended) return;
    f.ended = true;
    const auto colour_it = r.surfaces.find(f.colour), depth_it = r.surfaces.find(f.depth);
    if (!f.drawn || colour_it == r.surfaces.end()) return;
    SurfaceEntry& colour = colour_it->second;
    if (colour.cube) return;  // (a cube map's face: no picture for the screen)
    if (!colour.image.image || colour.image.width != f.out_w || colour.image.height != f.out_h) return;
    const host::Gpu& gpu = *r.gpu;
    begin_batch(r);
    if (depth_it == r.surfaces.end() || !depth_it->second.image.image || depth_it->second.image.width < f.render_w || depth_it->second.image.height < f.render_h) {
        open_rendering(r, &colour, nullptr, false, false, 0);
        end_rendering(r);
        return fsr3_stretch_scene(r, colour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    SurfaceEntry& depth = depth_it->second;
    open_rendering(r, &colour, &depth, false, false, 0);  // (both as the batch has them: brought from guest memory or a batch before)
    end_rendering(r);
    if (f.inputs.needs_images(f.render_w, f.render_h, f.out_w, f.out_h)) {
        {
            const std::lock_guard lock(*r.queue);
            host::check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");  // (the old images may be in use)
        }
        if (!f.inputs.make_images(r.cmd, f.render_w, f.render_h, f.out_w, f.out_h)) {
            fsr3_failed(f, "its images couldn't be made");
            return fsr3_stretch_scene(r, colour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
        f.reset = true;
    }
    const VkCommandBuffer cmd = r.cmd;
    host::transition(cmd, colour.image.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    host::transition(cmd, depth.image.image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, aspects(depth));
    // The motion: each moved draw's own (the game's matrices place everything, the camera's view among them: what stayed put
    // on the screen kept its constants).
    // Under them the camera's own movement, for what the last frame didn't have at the same draw: the road, the walls and the
    // trees come into sight as other draws all the time at speed, and with no motion they were smeared over each other.
    std::array<float, 16> rows{};
    const bool camera = fsr3_camera(f, rows);
    f.all_kept += f.kept, f.all_unmatched += f.unmatched, f.cameras += camera ? 1 : 0;
    // (Another view from one frame to the next, or hardly a draw in common and no camera to tell: the history is of something else.)
    if (camera ? camera_cut(rows, f.render_w, f.render_h) : f.unmatched * 2 > f.kept) f.reset = true, ++f.cuts;
    f.inputs.motion(cmd, static_cast<uint32_t>(r.flushes % kBatchesInFlight), depth.image.view, VK_IMAGE_LAYOUT_GENERAL, camera ? rows.data() : nullptr, f.jitter_x, f.jitter_y);
    fsr3_draw_moved(r, depth.attachment_view);
    {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, mb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &dep);
    }
    Fsr3UpscaleInput in{};
    in.color = colour.image.view, in.depth = depth.image.view, in.motion = f.inputs.motion_view(), in.output = f.inputs.output_view();
    in.render_w = f.render_w, in.render_h = f.render_h, in.out_w = f.out_w, in.out_h = f.out_h;
    in.jitter_x = f.jitter_x, in.jitter_y = f.jitter_y;
    const Clock::time_point now = Clock::now();
    in.dt_ms = f.last != Clock::time_point{} ? std::clamp(static_cast<float>(std::chrono::duration<double, std::milli>(now - f.last).count()), 1.0f, 100.0f) : 16.7f;
    f.last = now;
    // (The game's matrices hold the lens with the rest: FSR 3 is given a typical one, for its depth heuristics.)
    in.near_z = 0.5f, in.far_z = 5000.0f, in.fov_y = 1.0f;
    in.reset = f.reset, in.hdr = false;
    f.fg_reset = f.fg_reset || f.reset, f.fg_dt = in.dt_ms;
    in.sharpness = f.sharpness;
    if (f.reset) ++f.resets;
    const bool ran = fsr3_upscale_record(cmd, in);
    if (ran) {
        f.reset = false, f.ran = true, ++f.scenes;
        if (f.failures && ++f.good_since > 3600) f.failures = 0;  // (a minute's scenes right since: the next is a first one again)
        // The output (RGBA8, GENERAL) into the surface, one to one.
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT, b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = f.inputs.output_image(), b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1, dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &dep);
        host::transition(cmd, colour.image.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {f.out_w, f.out_h, 1};
        vkCmdCopyImage(cmd, f.inputs.output_image(), VK_IMAGE_LAYOUT_GENERAL, colour.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        host::transition(cmd, colour.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        colour.written = true, ++colour.version;
        colour.add_drawn(0, 0, colour.desc.width, colour.desc.height);
    } else {
        // Off from the next frame (this one's scene as it was drawn, as large as its surface).
        fsr3_failed(f, "the upscaler failed");
        fsr3_stretch_scene(r, colour, VK_IMAGE_LAYOUT_GENERAL);
    }
    host::transition(cmd, depth.image.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, aspects(depth));
    r.bound = {};
}

// Frame generation's images (the picture without the 2D, with it, and the frame made: RGBA8, in GENERAL), `width` by
// `height`: made (again) where they aren't that size, their layouts set in `cmd`.
// False without the graphics memory for them: frame generation then does nothing until it has been turned off a while.
bool fsr3_fg_images(Renderer& r, VkCommandBuffer cmd, uint32_t width, uint32_t height) {
    Fsr3State& f = r.fsr3;
    const host::Gpu& gpu = *r.gpu;
    if (f.fg_no_memory) return false;
    if (f.hudless.image && (f.hudless.width != width || f.hudless.height != height)) {
        {
            const std::lock_guard lock(*r.queue);
            host::check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");  // (a flip's frame generation may be reading them)
        }
        f.hudless.destroy(gpu), f.with_hud.destroy(gpu), f.made.destroy(gpu);
        f.fg_reset = true;
    }
    if (f.hudless.image) return true;
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    for (host::Image* im : {&f.hudless, &f.with_hud, &f.made}) {
        if (host::Image::try_create(*im, gpu, width, height, VK_FORMAT_R8G8B8A8_UNORM, use)) continue;
        f.hudless.destroy(gpu), f.with_hud.destroy(gpu), f.made.destroy(gpu);  // (nothing recorded uses them yet)
        f.fg_no_memory = true;
        qilin::rt::log("FSR 3 frame generation is off: no graphics memory for its pictures at %ux%u", width, height);
        return false;
    }
    for (host::Image* im : {&f.hudless, &f.with_hud, &f.made}) host::transition(cmd, im->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    f.fg_reset = true;
    return true;
}

// Frame generation's picture without the 2D (the HUD): the display surface as it is now, before the first 2D draw on it
// from the game's textures after the scene's end, kept in `hudless` (made the size of its image).
void fsr3_keep_hudless(Renderer& r, SurfaceEntry& display) {
    Fsr3State& f = r.fsr3;
    const VkCommandBuffer cmd = r.cmd;
    end_rendering(r);  // (before new images' layouts are set, too: a barrier can't be inside a rendering instance)
    if (!fsr3_fg_images(r, cmd, display.image.width, display.image.height)) return;
    f.have_hudless = true;  // (only with the copy made: without memory for it, fg_no_memory keeps the draws after from asking)
    host::transition(cmd, display.image.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {display.image.width, display.image.height, 1};
    vkCmdCopyImage(cmd, display.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.hudless.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    host::transition(cmd, display.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    f.fg_render_w = f.render_w, f.fg_render_h = f.render_h, f.fg_jitter_x = f.jitter_x, f.fg_jitter_y = f.jitter_y;
}

// At the flip of `display` (its picture `width` by `height` of its image; in TRANSFER_SRC_OPTIMAL): FSR 3's frame
// between the last flip's picture and this one, made in the flip's command buffer (begun) from
// the picture without the 2D (fsr3_keep_hudless; or the whole picture, where the 2D wasn't told apart), the scene's depth
// and its motion. Into `made`: true if a frame was made (not after a cut, a reset or a new size).
bool fsr3_make_between(Renderer& r, const SurfaceEntry& display, uint32_t width, uint32_t height) {
    Fsr3State& f = r.fsr3;
    if (!f.fg || !f.ran || f.ready != 1 || f.fg_no_memory) return false;
    const auto depth_it = r.surfaces.find(f.depth);
    if (depth_it == r.surfaces.end() || !depth_it->second.image.image) return false;
    const host::Gpu& gpu = *r.gpu;
    if (f.fg_ready < 0) {
        std::string why;
        f.fg_ready = fsr3_fg_init(gpu.physical, gpu.device, r.cache.driver_cache(), 1, &why) ? 1 : 0;
        r.cache.made_elsewhere();
        qilin::rt::log(f.fg_ready ? "FSR 3 frame generation is on" : "FSR 3 frame generation is off: %s", why.c_str());
    }
    if (f.fg_ready != 1) return false;
    const VkCommandBuffer cmd = r.flip_cmd;
    if (!f.have_hudless) {
        // (No 2D told apart: the whole picture serves for both.)
        f.fg_render_w = f.render_w, f.fg_render_h = f.render_h, f.fg_jitter_x = f.jitter_x, f.fg_jitter_y = f.jitter_y;
        if (!fsr3_fg_images(r, cmd, display.image.width, display.image.height)) return false;
    }
    if (width != f.hudless.width || height != f.hudless.height) return false;
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {width, height, 1};
    vkCmdCopyImage(cmd, display.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.with_hud.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    if (!f.have_hudless) vkCmdCopyImage(cmd, display.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.hudless.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    const SurfaceEntry& depth = depth_it->second;
    host::transition(cmd, depth.image.image, depth.submitted, VK_IMAGE_LAYOUT_GENERAL, aspects(depth));
    Fsr3FgInput in{};
    in.hudless = f.hudless.image, in.with_hud = f.with_hud.image, in.out = f.made.image;
    in.hudless_v = f.hudless.view, in.with_hud_v = f.with_hud.view, in.out_v = f.made.view;
    in.fmt = VK_FORMAT_R8G8B8A8_UNORM;
    in.w = width, in.h = height;
    in.depth = depth.image.view, in.motion = f.inputs.motion_view();
    in.render_w = f.fg_render_w, in.render_h = f.fg_render_h;
    in.jitter_x = f.fg_jitter_x, in.jitter_y = f.fg_jitter_y;
    in.near_z = 0.5f, in.far_z = 5000.0f, in.fov_y = 1.0f;
    in.dt_ms = f.fg_dt;
    in.reset = f.fg_reset;
    in.frame_id = ++f.fg_frame;
    in.slot = 0;
    bool made = false;
    if (fsr3_fg_needs_images(in)) {
        const std::lock_guard lock(*r.queue);
        host::check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");
    }
    if (fsr3_fg_record(cmd, in)) {
        made = !in.reset;
    } else {
        qilin::rt::log("FSR 3 frame generation is off: it failed");
        f.fg_ready = 0;
    }
    host::transition(cmd, depth.image.image, VK_IMAGE_LAYOUT_GENERAL, depth.submitted, aspects(depth));  // (as the batches have it)
    f.fg_reset = false;
    if (made) ++f.frames_made;
    return made;
}
}  // namespace

// The game's programs that make its motion blur (renderer_set_motion_blur), by their keys (shaders.hpp).
constexpr uint64_t kLightTrails = 0x6433cfb568fd74d1ull, kBlurredPicture = 0x4303f7e33239f15bull, kBlurredPictureToo = 0x7f6d0491ccad0971ull;
constexpr uint32_t kBlendOne = 1;
// ...and the one of its nitrous (its CFilterCompornentNitro), that draws the whole picture again, each of its pixels fetched from nearer the middle by a texture of noise, as
// streaks: drawn all the same, or the picture would be lost, with a strength of nothing. (The constant after its eighth word of
// four, whose w is the strength.)
constexpr std::array<uint64_t, 3> kStreakedPicture{0x50e85d4a7a3c9686ull, 0x6c86ae3884a86eacull, 0x8a4e306607e3e2b9ull};
constexpr uint32_t kStreakStrengthAt = 128;
static void draw_now(const Draw& d) {
    if (!g_renderer) fatal("the game draws, and there is no renderer (no window)");
    const Clock::time_point draw_start = timed_now();
    Renderer& r = *g_renderer;
    const host::Gpu& gpu = *r.gpu;
    // (A surface of no width or height draws nothing, as a clear of one does: it made a Vulkan image of 0 texels and
    // divided by its size for the window's mapping.)
    if (!d.color.width || !d.color.height) return;
    if (!d.vertex_program) leave_out("a draw with no vertex program");
    const qilin::rt::TranslatedShader& vs = vertex_shader(d);
    const uint8_t* fragment_bytes = nullptr;  // the fragment program's, in the draw or in guest memory
    const TextureUnits* textures = nullptr;  // the units as the program samples them (fragment_shader)
    static TextureUnits flat_textures;
    const qilin::rt::TranslatedShader& fs = fragment_shader(d, fragment_bytes, textures, flat_textures);
    check_textures(*textures, fs.textures & 0xffffu);
    // The settings' motion blur off: the trails of the cars' lights (view-space strips added to the scene, which the game makes
    // at night), and a blurred picture blended over the scene. Known by their programs' own bytes, the same on every disc.
    if (!g_motion_blur.load(std::memory_order_relaxed) && d.blend &&
        ((vs.key == kLightTrails && (d.blend_dst & 0xffff) == kBlendOne) || fs.key == kBlurredPicture || fs.key == kBlurredPictureToo))
        return;
    check_vertices(d, vs.inputs & 0xffffu);
    if (!r.replaying && between_hz(r) > 60.5 && !d.logged) record_draw(d, vs, fs);
    // FSR 3: a 3D draw (a matrix to place things by: four constants or more) with a depth surface counts towards the next
    // frame's scene; the scene ends (FSR 3 runs on it) at the first draw after it that isn't on its surface, or reads it.
    const bool three_d = vs.constants_end >= vs.constants_first + 4;
    if (!r.replaying && (fsr3_options_now() & kFsr3RatioMask)) {
        Fsr3State& f = r.fsr3;
        const Fsr3State::Key draw_colour = colour_key(d.color);
        // (Only a picture the size of the screen: the shadows are drawn with the scene's depth surface too, in a corner of the
        // display buffer, and wherever a frame had more of those than of the scene, FSR 3 took the display buffer for the scene.)
        if (three_d && d.depth_surface && fsr3_may_be_scene(d.color)) f.count_scene_draw(draw_colour, {d.depth.address, 0x100u | d.depth.format, d.depth.pitch, 0u});
        if (f.active && f.drawn && !f.ended) {
            bool ends = draw_colour != f.colour;
            const uint32_t scene_address = std::get<0>(f.colour);
            for (uint32_t units = fs.textures & 0xffffu; units && !ends; units &= units - 1) {
                const auto unit = static_cast<size_t>(std::countr_zero(units));
                if (d.textures[unit].address == scene_address) ends = true;
            }
            if (ends) fsr3_end_scene(r);
        }
    }
    const uint32_t weight = step_weight();
    const bool timing = weight && parts_timed();
    if (timing) g_stats.program_ns += since(draw_start) * weight;
    // (The other steps' times, each from the end of the one before: `lap` adds one and starts the next; `restart` starts the
    // next after a step timed on its own.)
    Clock::time_point mark = draw_start;
    const auto lap = [&](DrawStep step) {
        if (!timing) return;
        const Clock::time_point now = Clock::now();
        g_stats.step_ns[static_cast<size_t>(step)] += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count()) * weight;
        mark = now;
    };
    const auto restart = [&] {
        if (timing) mark = Clock::now();
    };
    if (d.logged) {
        // Which compiled programs (their addresses in the program, as `qilin shaders` lists them), and the vertex
        // constants the game sets that aren't zero, past the matrices.
        qilin::rt::log("(draw)   vertex program at %08x, fragment program at %08x", vs.address, fs.address);
        for (unsigned c = 24; c < kVertexConstants; ++c) {
            const float* v = d.vertex_constants + 4 * c;
            if (v[0] != 0 || v[1] != 0 || v[2] != 0 || v[3] != 0) qilin::rt::log("(draw)   vertex constant %u: %g %g %g %g", c, v[0], v[1], v[2], v[3]);
        }
    }
    // Match the fragment's COL0/COL1 (bits 1/2), fog (bit 3), and texture coordinates (bits 4–13).
    constexpr uint32_t colors = 0x0006, fog = 0x0008, texcoords = 0x3ff0;
    const uint32_t written = (vs.outputs & colors) | ((vs.outputs >> 2) & fog) | ((vs.outputs >> 3) & texcoords);
    const uint32_t missing = fs.inputs & (colors | fog | texcoords) & ~written;
    if (missing)
        leave_out("the fragment program at %08x reads input %u, which the vertex program at %08x doesn't write", fs.address,
              static_cast<unsigned>(std::countr_zero(missing)), vs.address);
    // The primitive as Vulkan draws it (render_state.hpp), over the order the vertices are drawn in: the game's indices, or
    // the vertices one after another. (Neither copied: the game's list as the draw holds it, or a list of 0, 1, 2... kept
    // for that, grown as needed.)
    static std::vector<uint32_t> sequence;
    if (!d.indexed && sequence.size() < d.count) {
        const size_t had = sequence.size();
        sequence.resize(d.count);
        std::iota(sequence.begin() + static_cast<std::ptrdiff_t>(had), sequence.end(), static_cast<uint32_t>(had));
    }
    const std::span<const uint32_t> order = d.indexed ? std::span<const uint32_t>(d.indices) : std::span<const uint32_t>(sequence.data(), d.count);
    // Flat shading: a fragment program that reads a colour in its flat form, every primitive made into a list with the RSX's
    // provoking vertex first (Vulkan's is the first).
    Forms forms;
    Provoking provoking = Provoking::any;
    if (d.flat && (fs.inputs & 6)) {
        forms.fragment |= 1, provoking = d.flat_first ? Provoking::first : Provoking::last;
        if (!fs.variant_spirv[forms.fragment])
            leave_out("a draw with flat shading, and the fragment program at %08x has no flat form: translate the shaders again (qilin shaders)", fs.address);
    }
    // Two-sided colours: a fragment program that reads a colour in its two-sided form, which reads the back colours (BFC0,
    // BFC1) on back faces; the vertex program must write those it reads. (Which faces are front: as culling has it.)
    if (d.two_sided && (fs.inputs & 6)) {
        forms.fragment |= 2;
        for (unsigned c = 0; c < 2; ++c)
            if ((fs.inputs & (2u << c)) && !(vs.outputs & (8u << c)))
                leave_out("a draw with two-sided colours, and the vertex program at %08x writes no back colour BFC%u for the fragment program's COL%u", vs.address, c, c);
        if (!fs.variant_spirv[forms.fragment])
            leave_out("a draw with two-sided colours, and the fragment program at %08x has no two-sided form: translate the shaders again (qilin shaders)", fs.address);
    }
    // User clip planes: the vertex program in its clip form, which writes each plane's distance as its test has it. A plane
    // whose distance the program doesn't write is refused (what the RSX clips by then isn't known here).
    if (d.clip_planes) {
        for (unsigned n = 0; n < 6; ++n) {
            forms.clip[n] = static_cast<int32_t>((d.clip_planes >> (4 * n)) & 0xf);
            if (forms.clip[n] && !(vs.clip_planes & (1u << n)))
                leave_out("a draw with user clip plane %u, whose distance the vertex program at %08x doesn't write", n, vs.address);
        }
        if (!gpu.clip_distance) {
            // (A GPU without shaderClipDistance draws the whole primitive, unclipped, said once: the game went on drawing
            // where it ended here.)
            static bool said = false;
            if (!said) qilin::rt::log("renderer: a draw with user clip planes, which this GPU can't (shaderClipDistance): drawn unclipped");
            said = true;
            forms.clip = {};
        } else {
            forms.vertex = 1;
            if (!vs.variant_spirv[1]) leave_out("a draw with user clip planes, and the vertex program at %08x has no clip form: translate the shaders again (qilin shaders)", vs.address);
        }
    }
    // Texture coordinates round a cylinder: both programs in that form. Where that can't be, drawn as without the state, and
    // said once for each fragment program.
    if (d.cylindrical_wrap && !choose_wrap(d.cylindrical_wrap, vs, fs, forms)) {
        static std::vector<uint32_t> said;
        if (std::ranges::find(said, fs.address) == said.end()) {
            said.push_back(fs.address);
            qilin::rt::log("renderer: a draw with texture coordinates that wrap round a cylinder (%#x), and the programs at %08x and %08x have no form for it: a texture may show a seam",
                           d.cylindrical_wrap, vs.address, fs.address);
        }
    }
    // Points: their size, at the render resolution. Where that can't be, drawn as they are, and said once for each program.
    if (d.primitive == 1 && !choose_points(d.point_size, g_renderer->scale, gpu.max_point_size, vs, forms)) {
        static std::vector<uint32_t> said;
        if (std::ranges::find(said, vs.address) == said.end()) {
            said.push_back(vs.address);
            qilin::rt::log("renderer: a draw of points of size %g at %ux the game's resolution, and the vertex program at %08x or this GPU (points up to %g) can't give them it: they may be missing or too small",
                           static_cast<double>(d.point_size), g_renderer->scale, vs.address, static_cast<double>(gpu.max_point_size));
        }
    }
    static std::vector<uint32_t> made;  // the lists assemble() makes (kept: only the RSX's thread draws)
    const KeptList* list = d.kept_indices;  // the list the GPU is given, if it is a kept one (else null, unless this draw's is kept below)
    const auto assembly = list ? std::expected<Assembly, std::string>(list->assembly) : assemble(d.primitive, order, d.indexed, provoking, made, d.restarts);
    if (!assembly) leave_out("%s", assembly.error().c_str());
    const bool indexed = assembly->indexed;
    // What the GPU is given: the lists made here, or the game's own indices as they are.
    const std::span<const uint32_t> index_list = list ? std::span<const uint32_t>() : assembly->made ? std::span<const uint32_t>(made) : indexed ? order : std::span<const uint32_t>();
    // What follows from the draw's state alone, worked out once for the draws one after another with the same (DrawState).
    struct Settled {
        uint64_t version = 0;  // (0: of none, or of a draw whose state has none)
        uint32_t primitive = 0;
        Rasterisation raster;
        VkFormat format = VK_FORMAT_UNDEFINED;
        WindowMapping window;
        uint32_t writes = 0;  // kWritesColour, kWritesDepth
        // Its surfaces, found and seen to overlap no other drawn in the batch, with so many drawn to.
        uint64_t batch = UINT64_MAX;
        size_t surfaces = 0;
        bool replaying = false;
        SurfaceEntry *target = nullptr, *depth = nullptr;
    };
    static Settled settled;
    // A development aid for comparing pictures: RR7_NO_DEPTH_RANGE=1 maps window z over [0, 1] whatever the game's depth
    // range, as before the range was taken.
    static const bool no_depth_range = std::getenv("RR7_NO_DEPTH_RANGE") != nullptr;
    if (!d.state_version || settled.version != d.state_version || settled.primitive != d.primitive) {
        settled.version = 0, settled.batch = UINT64_MAX;
        static BlendTaken blend_taken;
        if (const auto refused = refused_state(d, blend_taken)) leave_out("a draw with %s", refused->c_str());
        const auto found = rasterisation(d.primitive, {d.front_polygon_mode, d.back_polygon_mode, d.cull, d.cull_face, d.offset_point, d.offset_line, d.offset_fill, d.edge_flag});
        if (!found) leave_out("a draw of %s, which the renderer doesn't take yet", found.error().c_str());
        settled.raster = *found;
        uint32_t pixel_bytes = 0;
        settled.format = surface_format(d.color.format, pixel_bytes);
        settled.window = window_mapping(d);
        if (no_depth_range)
            settled.window.push[4] = d.viewport_scale[2], settled.window.push[5] = d.viewport_offset[2], settled.window.depth_min = 0.0f, settled.window.depth_max = 1.0f;
        // (A depth-stencil surface is written by depth writes, and by a stencil test that may change it.)
        const auto changes = [](const Draw::Stencil& st) { return st.write_mask && (st.fail != 0x1e00 || st.zfail != 0x1e00 || st.zpass != 0x1e00); };
        settled.writes = (d.color_mask & 0x01010101u ? kWritesColour : 0u) |
                         (d.depth_write || (d.stencil_test && (changes(d.stencil_front) || changes(d.stencil_back))) ? kWritesDepth : 0u);
        settled.version = d.state_version, settled.primitive = d.primitive;
    }
    else if (parts_timed()) ++g_frame_counts.state_same;
    const Rasterisation* const raster = &settled.raster;
    const VkFormat format = settled.format;
    const WindowMapping& window = settled.window;
    if (raster->mode != PolygonMode::fill && !gpu.fill_non_solid) {
        // (Filled, they would cover what the outline shows through: left out, said once, where the game ended.)
        static bool said = false;
        if (!said) qilin::rt::log("renderer: a draw of polygons as lines or points, which this GPU can't (fillModeNonSolid): left out");
        said = true;
        return;
    }
    if (d.line_stipple && (assembly->topology == Topology::lines || assembly->topology == Topology::line_strip || raster->mode == PolygonMode::line)) {
        // (Drawn solid, said once: Vulkan 1.3 has no stipple, and the game ended here.)
        static bool said = false;
        if (!said) qilin::rt::log("renderer: a draw of lines with line stipple, which Vulkan 1.3 doesn't have: drawn solid");
        said = true;
    }

    lap(DrawStep::setup);
    // The surface: kept on the GPU for the batch. One that overlaps another drawn in this batch (the same memory seen as
    // another surface) first has the batch written back.
    // (The draw before's, while a rendering instance is open on them: nothing to look up or check again.)
    const bool same_surfaces = d.state_version && r.recording && settled.batch == r.flushes && settled.replaying == r.replaying && settled.surfaces == r.touched.size() &&
                               settled.target == r.rendering && settled.depth == r.rendering_depth;
    SurfaceEntry& target = same_surfaces ? *settled.target : colour_entry(r, d.color);
    const bool scene = fsr3_scene(r, d.color);  // (drawn for FSR 3: jittered, and smaller when upscaling)
    if (scene) r.fsr3.drawn = true;
    SurfaceEntry* depth = nullptr;
    if (same_surfaces) {
        depth = settled.depth;
    } else if (d.depth_surface) {
        depth = &depth_entry(r, d.depth);
        if (overlaps(d.depth.address, surface_bytes(d.depth), d.color.address, surface_bytes(d.color))) leave_out("a draw's depth surface overlaps its colour surface");
    }
    if (!same_surfaces &&
        (touched_overlap(r, d.color.address, surface_bytes(d.color), &target) || (depth && touched_overlap(r, d.depth.address, surface_bytes(d.depth), depth)))) {
        log_conflict(r, "surface", d.color.address, d.color.format, d.color.width, d.color.height, d.color.pitch);
        const Clock::time_point flush_start = Clock::now();
        renderer_flush("a surface overlapping one drawn");
        ++g_stats.overlap_flushes, g_stats.overlap_flush_ns += since(flush_start);
    }

    // The textures the fragment program samples, read from guest memory: after the batch is written back, if they
    // overlap a surface drawn in it (a picture drawn and then sampled).
    struct Upload {
        uint32_t unit = 0;
        CachedTexture* cached = nullptr;
        bool decode = false;  // its texels changed (or are new): decoded, and uploaded in this draw
        bool fresh = false;   // ...its own image not sampled earlier in the batch
        bool ahead = false;   // ...and its image not used earlier in the batch: uploaded ahead of the batch's draws
        // The colour surfaces the renderer holds whose pixels the texture is (texture_surface_faces: one, or a cube map's
        // six faces): copied from their images on the GPU, not read from guest memory (where they may not be yet); `copy`
        // unless the texture's image holds them as they are already.
        bool copy = false;
        // Or the surface's own image (or the one image six of them are the layers of: SurfaceCube) sampled as it is through
        // its view, nothing copied: where the texture is all of the surface, at the game's size, and the draw isn't to it.
        // (The view asked for as it is bound: a flush on the way there can put the surface in a cube's image.)
        bool direct = false;
        VkImageView view() const { return faces == 1 ? surfaces[0]->image.view : surfaces[0]->cube->image.view; }
        uint32_t faces = 0;
        VkSampler sampler = VK_NULL_HANDLE;
        std::array<SurfaceEntry*, 6> surfaces{};
        const PackImage* replacement = nullptr;  // texture packs: drawn in the texture's place (`texels` its layout)
        CopyReason why = kCopyAsked;             // with copy: what kept its surfaces from being sampled as they are
        bool dump = false;                       // ...or the texture, as decoded, to dump under this name
        PackName dump_name;  // (the replacement's too)
        bool changed = false;  // decoded because its bytes hashed differently (else new, or the packs': decode_census)
        bool packs = false;
        std::array<uint32_t, 6> key{};
        // From its shadow (CachedTexture::shadow): `part` the rows first_row on that are uploaded (all of them, when
        // first_row is 0 and part's height the texture's), read from the shadow rather than guest memory.
        bool from_shadow = false;
        uint32_t first_row = 0;
        bool film = false;  // a film's plane, decoded unhashed: hashed as it is decoded, on a worker (Job::hash)
        bool unhashed = false;  // likewise a new texture, watched from here on
        bool large = false;     // of a surface: as large as it was drawn, not the game's size
        uint32_t from_x = 0, from_y = 0;  // of a surface, one: where in it the texture begins (held_around), in the game's pixels
        // The next two are the last draw's to need them otherwise (0.8 KB each, cleared for every texture of every draw before).
        TextureLayout texels;  // when decoded: its layout (decoded into the arena below); copied from surfaces: its sides and faces
        TextureLayout part;    // with from_shadow
    };
    static std::array<Upload, 16> upload_room;  // (kept between draws: only the RSX's thread draws)
    // The draw before's textures, where every one was read from guest memory: a draw with the same units set the same way, in
    // the same batch (a texture's bytes are looked at once in one) with no surface newly drawn to, has the same images and
    // samplers, with nothing to look up, check or upload. (Most draws: a car's or a stretch of track's pieces share them.)
    struct SameTextures {
        uint64_t batch = UINT64_MAX;
        size_t surfaces = 0;
        uint32_t units = 0, cubes = 0, anisotropy = 0, count = 0;
        uint64_t version = 0, written = 0;  // DrawTextures::textures_version; Renderer::textures_written
        bool bound = false;  // the set last bound holds them
        std::array<TextureUnit, 16> state{};
    };
    static SameTextures before;
    // FSR 3's scene drawn smaller than it is shown: its textures as sharp as at the size shown, or they stayed blurred after the
    // upscaling (in 64ths of a mipmap level; beside the anisotropy in what is remembered of a texture unit).
    const uint32_t sharper = fsr3_scene(r, d.color) && r.fsr3.render_w < r.fsr3.out_w
                                 ? static_cast<uint32_t>(std::lround(64.0f * std::log2(static_cast<float>(r.fsr3.out_w) / static_cast<float>(r.fsr3.render_w))))
                                 : 0;
    const uint32_t least_anisotropy = r.care > 1 ? 1u : g_anisotropy.load(std::memory_order_relaxed);
    const uint32_t texture_units = fs.textures & 0xffffu, anisotropy = least_anisotropy | sharper << 8;
    const auto same_as_before = [&] {
        if (!r.recording || before.batch != r.flushes || before.units != texture_units || before.cubes != fs.cube_textures || before.anisotropy != anisotropy ||
            before.surfaces != r.touched.size() || before.written != r.textures_written)
            return false;
        if (d.textures_version && before.version == d.textures_version) return true;
        for (uint32_t n = 0; n < before.count; ++n) {
            static_assert(std::has_unique_object_representations_v<TextureUnit>);
            if (std::memcmp(&before.state[n], &(*textures)[upload_room[n].unit], sizeof(TextureUnit)) != 0) return false;
        }
        before.version = d.textures_version;
        return true;
    };
    // (A write found on watched pages may have been to one of the textures found again without a look: they have one.)
    if (const uint64_t unwatched = g_unwatched.load(std::memory_order_acquire); unwatched != r.textures_unwatched) r.textures_unwatched = unwatched, ++r.textures_written;
    lap(DrawStep::surfaces);
    if (!r.recording) r.packs.update();  // (as begin_batch would: before any replacement is taken)
    const Clock::time_point texture_start = weight ? Clock::now() : Clock::time_point{};
    const bool reused = texture_units && same_as_before();
    uint32_t upload_count = reused ? before.count : 0;
    if (reused && parts_timed()) ++g_frame_counts.textures_same;
    if (reused)
        for (uint32_t n = 0; n < upload_count; ++n) upload_room[n].decode = upload_room[n].copy = upload_room[n].direct = false;
    // (A unit's texture from guest memory, and no pack's: found again without all this by the batch's draws to come.)
    const auto seen_at = [&](const TextureUnit& t, uint32_t u) -> Renderer::UnitSeen& {
        return r.units_seen[((t.address >> 7) * 0x9e3779b1u ^ u * 0x85ebca6bu ^ t.filter * 0xc2b2ae35u) >> 24];
    };
    static_assert(std::tuple_size_v<decltype(r.units_seen)> == size_t{1} << 8);
    const auto note_unit = [&](const Upload& up, const TextureUnit& t) {
        if (up.faces || r.packs.dumping()) return;
        seen_at(t, up.unit) = {r.flushes, r.textures_written, r.touched.size(), (fs.cube_textures >> up.unit) & 1, anisotropy, up.unit, up.cached, up.sampler, t};
    };
    for (int pass = 0; pass < 2 && !reused; ++pass) {
        upload_count = 0;
        bool overlap = false;
        for (uint32_t remaining = texture_units; remaining; remaining &= remaining - 1) {
            const auto u = static_cast<uint32_t>(std::countr_zero(remaining));
            const TextureUnit& t = (*textures)[u];
            if (const Renderer::UnitSeen& seen = seen_at(t, u); r.recording && !r.packs.dumping() && seen.batch == r.flushes && seen.surfaces == r.touched.size() && seen.written == r.textures_written && seen.unit == u &&
                seen.cube == ((fs.cube_textures >> u) & 1) && seen.anisotropy == anisotropy && std::memcmp(&seen.state, &t, sizeof t) == 0) {
                Upload& up = upload_room[upload_count++];
                up.unit = u, up.cached = seen.cached, up.sampler = seen.sampler, up.faces = 0, up.replacement = nullptr;
                up.decode = up.ahead = up.copy = up.direct = up.dump = up.changed = up.packs = up.from_shadow = up.film = up.unhashed = up.large = false, up.first_row = 0;
                continue;
            }
            const std::array<uint32_t, 6> texture_key{t.address, t.format, t.rect, t.control3, t.remap, (fs.cube_textures >> u) & 1};
            Renderer::LastTexture& last = r.last_textures[u];
            if (!last.cached || last.key != texture_key) last = {texture_key, &r.textures[texture_key]};
            CachedTexture& cached = *last.cached;
            if (!cached.bytes) {
                const auto extent = texture_extent(t);
                if (!extent) fatal("texture %u (at %08x, format %08x): %s, which the renderer doesn't take yet", u, t.address, t.format, extent.error().c_str());
                cached.address = t.address, cached.bytes = *extent;
            }
            const size_t bytes = static_cast<size_t>(cached.bytes);
            // A picture the renderer drew and holds (in this batch, or not yet written back): copied on the GPU. Likewise a
            // cube map whose six faces are such pictures (the game draws its reflections' six faces as surfaces, one after
            // another, and samples them as a cube): read from guest memory, it ended the batch and wrote all six back.
            std::array<SurfaceEntry*, 6> surfaces{};
            size_t face_bytes = 0;
            const uint32_t faces = texture_surface_faces_validated(t, &face_bytes);
            uint32_t held = 0;
            while (held < faces && (surfaces[held] = held_surface(r, t, static_cast<uint32_t>(t.address + held * face_bytes)))) ++held;
            if (held != faces) surfaces = {}, held = 0;  // (all or none: a face guest memory holds is read with the rest from there)
            uint32_t from_x = 0, from_y = 0;
            if (!held && faces == 1 && r.split_screen && (surfaces[0] = held_around(r, t, from_x, from_y))) held = 1;
            if (touched_overlap(r, t.address, bytes, std::span<SurfaceEntry* const>(surfaces.data(), held))) {
                overlap = true;
                log_conflict(r, "texture", t.address, t.format, t.rect >> 16, t.rect & 0xffff, t.control3 & 0xfffff);
            }
            Upload& up = upload_room[upload_count++];
            up.replacement = nullptr, up.dump = up.direct = up.large = false;
            up.changed = up.packs = up.from_shadow = up.film = up.unhashed = false, up.first_row = 0;
            up.unit = u;
            up.key = texture_key;
            up.faces = held, up.surfaces = surfaces, up.copy = false, up.from_x = from_x, up.from_y = from_y;
            up.cached = &cached;
            // Its bytes are hashed once a batch, if they aren't watched, and again if the batch uses them after the game was told
            // that it may write over what was read: a label, a wait and a flip end the batch, but get doesn't
            // (renderer_vertices_read). (The texture cache's invalidation says nothing: the game sends one before nearly every draw.)
            const bool texture_watched = up.cached->watched.load(std::memory_order_acquire), as_read = still_as_read(r, *up.cached, texture_watched);
            if (held) {
                // (Its texels are the surfaces' from now: read from guest memory again only when next they are no surfaces'.)
                unwatch(*up.cached);
                up.cached->unchanged = 0;
                up.decode = false;
                up.cached->hash = 0, up.cached->checked = UINT64_MAX;
                up.texels = {};
                up.texels.width = t.rect >> 16, up.texels.height = t.rect & 0xffff, up.texels.levels = 1, up.texels.faces = held;
                // (Its own image is what a copy of it would hold, texel for texel; what draws on it after this draw waits
                // for this draw's samples, move_surface. An interpolated frame's surface takes its picture from the game's
                // own as it is first drawn on: a draw on the one can't sample the other as it is either.)
                const std::span<SurfaceEntry* const> all(surfaces.data(), held);
                // (At a larger render resolution, or wide, its picture as large as it was drawn: the race's scene, which the
                // game draws apart and then lays on the screen with its glow, was made the game's 1920 by 1080 again on the way.)
                // (Not for a pass that makes it much smaller, the glow's first: its few samples a pixel would miss most of it, and
                // the glow would flicker.)
                const bool larger = r.scale > 1 || surfaces[0]->wide;
                up.large = larger && held == 1 && d.color.width * 2 > (t.rect >> 16);
                if (up.large) up.texels.width = surfaces[0]->hx(from_x + up.texels.width) - surfaces[0]->hx(from_x), up.texels.height *= r.scale;
                const bool as_they_are = !r.copy_sampled_surfaces && !from_x && !from_y && std::ranges::all_of(all, [&](const SurfaceEntry* s) {
                    return s != &target && s != target.real && s->image.width == up.texels.width && s->image.height == up.texels.height;
                });
                if (as_they_are && !larger && held == 6 && !r.copy_reflection_cubes && !r.replaying && !r.cube_wanted[0] && !is_cube(all) && r.cubes_made[surfaces[0]->desc.address]++ < kMostCubesMade)
                    r.cube_wanted = surfaces;
                if (as_they_are && (held == 1 || (!r.copy_reflection_cubes && is_cube(all)))) {
                    up.direct = true;
                    ++g_stats.surfaces_sampled;
                    if (parts_timed()) ++g_frame_counts.sampled;
                }
                // (Copied again only if a face has changed since its image was copied from it: a texture sampled by many
                // draws, the surface unchanged between them, is copied once; at another size, for the glow or the screen, again.)
                for (uint32_t k = 0; k < held && !up.direct; ++k)
                    up.copy = up.copy || !up.cached->image.image || up.cached->image.width != up.texels.width || up.cached->image.height != up.texels.height || up.cached->copied[k] != surfaces[k] || up.cached->copied_version[k] != surfaces[k]->version;
                if (up.copy) ++g_stats.surface_textures;
                if (up.copy && parts_timed())
                    up.why = r.copy_sampled_surfaces                                                                  ? kCopyAsked
                             : std::ranges::find(all, &target) != all.end()                                           ? kCopyOwnTarget
                             : target.real && std::ranges::find(all, target.real) != all.end()                        ? kCopyBetween
                             : larger && !up.large                                                                    ? kCopyScaled
                             : !as_they_are                                                                           ? kCopyPart
                                                                                                                      : kCopyFaces;
            } else if (up.cached->image.image && up.cached->checked != r.flushes && texture_watched) {
                // (Its pages read-only, and unwritten since its bytes hashed as its image holds them.)
                up.decode = false;
                mark_checked(r, *up.cached);
                add_draw_stat(g_stats.watched_bytes, bytes);
            } else if (const uint64_t film = up.cached->image.image && !as_read &&
                                                 worth_watching(*up.cached, r.flushes)
                                             ? film_picture_over(t.address, bytes, up.cached->film_seen)
                                             : 0) {
                // A film's plane the decoder has written since: changed, without hashing it. Watched at once (before it is
                // read), so that a write of the game's own to it is seen as a fault; its hash unknown (0) until one.
                unwatch(*up.cached);
                up.cached->film_seen = film;
                watch_pages(*up.cached, t.address, bytes);
                up.decode = true, up.changed = true, up.film = true;
                up.cached->copied = {};
                up.cached->unchanged = 0, up.cached->hash = 0;
                mark_checked(r, *up.cached);
                if (!up.cached->watched.load(std::memory_order_acquire)) r.read_unwatched = r.textures_looked = true;
                ++g_stats.film_planes, g_stats.film_plane_bytes += bytes;
            } else if (!up.cached->image.image || !as_read) {
                const bool was_watched = up.cached->registered, again = r.recording && up.cached->checked == r.flushes;
                unwatch(*up.cached);  // (if it was: written since)
                up.cached->film_seen = g_film_number.load(std::memory_order_acquire);  // (pictures before are in the bytes hashed)
                // (New: watched with the batch's too, and hashed by the worker that decodes it, for when something is written there.)
                // (Likewise one in no draw for long and written over since: another race's, loaded where the last one's was.)
                const bool anew = up.cached->image.image ? r.flushes - up.cached->used > kLongUnused && !up.cached->pack_replaced && up.cached->shadow.empty() : !up.cached->hash;
                up.unhashed = anew && !r.packs.active() && watch_at_sight(r, *up.cached, t.address, bytes);
                // Watched if this hash finds it unchanged once more (watch_waiting).
                const bool may_watch = write_watch() && up.cached->image.image && up.cached->unchanged + 1 >= kUnchangedToWatch &&
                                       worth_watching(*up.cached, r.flushes);
                const Clock::time_point hash_start = timed_now();
                const uint64_t hash = up.unhashed ? 0 : hash_bytes(guest_memory() + t.address, bytes);
                if (!up.unhashed) add_draw_stat(g_stats.hash_ns, timed_since(hash_start)), add_draw_stat(g_stats.hash_bytes, bytes);
                up.decode = up.unhashed || !up.cached->image.image || up.cached->hash != hash;
                if (again) count_read_again(ReadAgain::texture, was_watched, up.cached->hash != 0, !up.decode, bytes);
                up.changed = up.cached->image.image && up.decode;
                if (up.decode) up.cached->copied = {};
                up.cached->unchanged = up.decode ? 0 : up.cached->unchanged + 1;
                if (up.unhashed || (may_watch && !up.decode)) r.to_watch.push_back({up.cached->address, up.cached});
                else r.read_unwatched = true;
                r.textures_looked = true;
                up.cached->hash = hash;
                mark_checked(r, *up.cached);
            } else {
                up.decode = false;
            }
            // Texture packs: a 2D texture from guest memory is decoded again when the packs have changed since it was last
            // looked at, or its replacement has been read since (texture_packs.hpp).
            const bool decoding_before_packs = up.decode;
            if (!held && (r.packs.active() || up.cached->pack_replaced) && ((t.format >> 8) & 0x1f) != kTextureX32Float &&
                !((fs.cube_textures >> u) & 1) && up.cached->hash) {
                if (up.cached->pack_generation != r.packs.generation())
                    up.cached->pack_generation = r.packs.generation(), up.decode = true;
                else if (up.cached->pack_waiting &&
                         pack_ready(r, pack_name(t.rect >> 16, t.rect & 0xffff, pack_key(up.cached->hash, t.format, t.remap))))
                    up.decode = true;
                else if (r.packs.dumps_dropped() &&
                         r.packs.retry_dump(pack_name(t.rect >> 16, t.rect & 0xffff, pack_key(up.cached->hash, t.format, t.remap))))
                    up.decode = true;  // (its dump was dropped while the writer was behind: decoded again, it is dumped)
            }
            up.packs = up.decode && !decoding_before_packs;
            up.ahead = up.cached->used != r.flushes;
            up.cached->used = r.flushes;
            const std::array sampler_registers{t.wrap, t.filter, t.control0, t.border};
            auto& decoded = r.sampler_decodes[u];
            const uint32_t levels = (t.format >> 16) & 0xffff;
            const std::array<uint32_t, 2> beside{anisotropy, uint32_t{levels > 1} | uint32_t{((t.format >> 8) & 0x1f) == kTextureX32Float} << 1};
            if (decoded.sampler && decoded.registers == sampler_registers && decoded.beside == beside) {
                up.sampler = decoded.sampler;  // (the unit's last, as most are)
                note_unit(up, t);
                continue;
            }
            if (!decoded.valid || decoded.registers != sampler_registers) {
                const auto fields = decode_sampler(t);
                if (!fields) fatal("texture %u: %s, which the renderer doesn't take yet", u, fields.error().c_str());
                decoded = {sampler_registers, *fields, true, {}, VK_NULL_HANDLE};
            }
            // (The settings' anisotropic filtering, at least, for a filtered texture with mipmaps, where the GPU has it:
            // the HUD's and other unmipped pictures are drawn as the game has them.)
            SamplerFields sampled = decoded.fields;
            if (((t.format >> 8) & 0x1f) == kTextureX32Float && !r.cache.float_linear()) {
                // (A float texture where the GPU can't filter R32_SFLOAT: sampled nearest, which a linear sampler on it was
                // invalid for.)
                sampled.mag = sampled.min = 0, sampled.anisotropy = 1;
                if (sampled.mip == 2) sampled.mip = 1;
            }
            if (least_anisotropy > sampled.anisotropy && gpu.max_anisotropy >= 1.0f && levels > 1 && sampled.min && sampled.mip) sampled.anisotropy = least_anisotropy;
            if (levels > 1 && sampled.mip) sampled.bias -= static_cast<float>(sharper) / 64.0f;
            up.sampler = decoded.sampler = r.cache.sampler(u, sampled);
            decoded.beside = beside;
            note_unit(up, t);
        }
        if (!overlap) break;
        // (Those found changed in this pass are to be found so in the next: their new hash noted and their images not yet
        // given the new texels, the next pass took them as they were, and the old picture was drawn until they changed again.)
        for (uint32_t n = 0; n < upload_count; ++n)
            if (Upload& up = upload_room[n]; up.decode && up.cached->image.image) {
                if (r.packs.active() || up.cached->pack_replaced) up.cached->pack_generation = UINT64_MAX;
                if (up.packs) continue;
                unwatch(*up.cached);
                up.cached->hash = 0, up.cached->unchanged = 0, up.cached->checked = UINT64_MAX;
            }
        renderer_flush("a texture drawn in the batch");
    }
    const std::span<Upload> uploads(upload_room.data(), upload_count);
    if (texture_units && !reused) {
        const bool all_from_memory = std::ranges::all_of(uploads, [](const Upload& up) { return up.faces == 0; });
        // (What a texture pack has read is taken only as a batch begins, packs.update: in one, a texture looked at stays as it is.)
        before.batch = all_from_memory && !r.packs.dumping() ? r.flushes : UINT64_MAX;
        before.surfaces = r.touched.size(), before.units = texture_units, before.cubes = fs.cube_textures, before.anisotropy = anisotropy, before.count = upload_count;
        before.bound = false, before.version = d.textures_version, before.written = r.textures_written;
        for (uint32_t n = 0; n < upload_count; ++n) before.state[n] = (*textures)[uploads[n].unit];
    }
    for (Upload& up : uploads) {
        if (!up.decode) continue;
        const TextureUnit& t = (*textures)[up.unit];
        // (In a native form where the GPU takes it. With a texture pack on, all were decoded to RGBA8, four to eight times the
        // memory, for the few that are replaced or dumped: RGBA8 only for those.)
        const auto lay_out = [&](uint32_t native) {
            const auto layout = texture_layout_validated(t, static_cast<size_t>(up.cached->bytes), native);
            if (!layout) fatal("texture %u (at %08x, format %08x): %s, which the renderer doesn't take yet", up.unit, t.address, t.format, layout.error().c_str());
            up.texels = *layout;
        };
        lay_out(r.native_texels);
        up.replacement = nullptr, up.dump = false;
        up.cached->pack_waiting = false;
        if (r.packs.active() && !up.texels.float32 && up.texels.faces == 1 && up.cached->hash) {
            const PackName name = pack_name(up.texels.width, up.texels.height, pack_key(up.cached->hash, t.format, t.remap));
            up.cached->pack_waiting = r.packs.has(name);
            if (const PackImage* p = up.cached->pack_waiting && pack_room(r, name) ? r.packs.replacement(name, up.texels.levels > 1) : nullptr) {
                // (Its replacement, ready: every level, one after the other, as decode_texels lays them out.)
                up.replacement = p, up.cached->pack_waiting = false;
                TextureLayout l;
                l.width = p->width, l.height = p->height, l.levels = std::min(p->levels, kMostTextureLevels), l.faces = 1;
                size_t offset = 0;
                for (uint32_t level = 0; level < l.levels; ++level)
                    l.level_offset[level] = offset, offset += size_t{std::max(1u, l.width >> level)} * std::max(1u, l.height >> level) * 4;
                l.bytes = offset, l.guest_bytes = up.texels.guest_bytes;
                up.texels = l;
                r.pack_room.add(offset), up.dump_name = name;
            } else if (up.cached->quick_dumps < kMostQuickDumps && r.packs.want_dump(name)) {
                lay_out(0);
                up.dump = true, up.dump_name = name;
                const auto now = std::chrono::steady_clock::now();
                const bool quick = up.cached->last_dump != std::chrono::steady_clock::time_point{} && now - up.cached->last_dump < std::chrono::seconds(1);
                up.cached->quick_dumps = quick ? up.cached->quick_dumps + 1 : 0, up.cached->last_dump = now;
                if (up.cached->quick_dumps == kMostQuickDumps)
                    qilin::rt::log("texture packs: the texture at %08x (%ux%u) changes as the game plays: no more of it is dumped", t.address,
                                   up.texels.width, up.texels.height);
            }
        }
        // Linear A8R8G8B8 the game keeps rewriting: only the rows that changed, from the shadow (CachedTexture::shadow).
        up.from_shadow = false, up.first_row = 0;
        size_t uploaded = up.texels.bytes;
        if (up.texels.form == TexelForm::argb8 && !up.replacement && !up.dump) {
            CachedTexture& c = *up.cached;
            const uint32_t h = up.texels.height;
            const size_t pitch = up.texels.pitch, row = size_t{up.texels.width} * 4, shadow_bytes = pitch * h;
            const uint8_t* const now = guest_memory() + t.address;
            const bool same_image = c.image.image && c.image.format == texel_format(up.texels) && c.image.width == up.texels.width &&
                                    c.image.height == h && c.image.levels == 1;
            if (up.changed) ++c.changes;
            uint32_t first = 0, end = h;
            if (up.changed && same_image && c.shadow.size() == shadow_bytes) {
                while (first < h && std::memcmp(now + first * pitch, c.shadow.data() + first * pitch, row) == 0) ++first;
                while (end > first && std::memcmp(now + (end - 1) * pitch, c.shadow.data() + (end - 1) * pitch, row) == 0) --end;
                std::unique_lock census_lock(r.decode_census.mutex, std::defer_lock);
                if (draws_timed()) census_lock.lock();
                auto& p = r.decode_census.partial;  // (read by a timed run's report alone)
                if (first == h) {
                    // (Only bytes past each row's texels changed: the image already holds what is sampled.)
                    up.decode = false;
                    ++p.unchanged;
                    continue;
                }
                std::memcpy(c.shadow.data() + first * pitch, now + first * pitch, size_t{end - first} * pitch);
                up.from_shadow = true;
                ++p.uploads, p.rows += end - first, p.of_rows += h;
            } else if (c.changes >= kChangesToShadow || !c.shadow.empty()) {
                // (The whole of it, from a shadow taken now: the image and the shadow then hold the same.)
                c.shadow.assign(now, now + shadow_bytes);
                up.from_shadow = true;
            }
            if (up.from_shadow) {
                // (Read from the shadow at its rows: decode_texels takes the layout's address from the memory it is given.)
                up.first_row = first;
                up.part = up.texels;
                up.part.height = end - first, up.part.address = static_cast<uint32_t>(first * pitch);
                up.part.guest_bytes = size_t{end - first} * pitch, up.part.bytes = size_t{end - first} * row;
                uploaded = up.part.bytes;
            }
        }
        ++g_stats.textures, g_stats.texture_bytes += uploaded;  // (decoded below, into the arena: VertexJobs::run times it)
        note_decode(r.decode_census, up.key, up.cached->hash, uploaded, up.packs, up.changed);
    }
    if (weight) add_draw_stat(g_stats.texture_ns, since(texture_start) * weight);
    restart();
    bool any_decoded = false;  // (or copied from a surface: either is done outside a rendering instance, but uploads ahead)
    for (const Upload& up : uploads) any_decoded = any_decoded || (up.decode && !up.ahead) || up.copy;
    // (A surface sampled as it is, not yet in the layout for it: a barrier, outside a rendering instance too.)
    const auto to_be_readied = [](const Upload& up) {
        return up.direct && std::any_of(up.surfaces.begin(), up.surfaces.begin() + up.faces,
                                        [](const SurfaceEntry* s) { return s->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; });
    };

    // What the draw takes from the arena (a fragment program's inline constants as much as set 0's range), and a descriptor
    // set: if the batch hasn't room, it is flushed first.
    // Each attribute read as the GPU is given it (renderer_pipelines.hpp: vertex_format), and the room its vertices take
    // (each attribute's run beginning on 16 bytes).
    std::array<uint8_t, 16> vertex_formats{};
    struct Read {
        uint32_t attribute;
        VertexInput in;
        VkDeviceSize bytes;  // its run's room
    };
    static std::array<Read, 16> reads;  // the attributes read, in order (kept, so as not to be cleared for each draw)
    VkDeviceSize vertex_bytes = 0;
    uint32_t attributes = 0;
    for (uint32_t left = vs.inputs & 0xffffu; left; left &= left - 1) {
        const auto a = static_cast<uint32_t>(std::countr_zero(left));
        vertex_formats[a] = r.cache.vertex_format(d.attribute_format[a]);
        const VertexInput in = vertex_input(vertex_formats[a]);
        reads[attributes] = {a, in, in.per_instance ? 16 : (VkDeviceSize{in.stride} * d.count + 15) / 16 * 16};
        vertex_bytes += reads[attributes++].bytes;
    }
    VkDeviceSize needed = r.align * 8 + vertex_bytes + index_list.size() * 4 + kVertexConstants * 16 + r.fragment_range;
    if (r.replay.noting) needed += kReplayPiece + r.align;
    if (scene && three_d) needed += kVertexConstants * 16 + r.align;  // (FSR 3: the last frame's constants, if it moved)
    for (const Upload& up : uploads) needed += up.decode ? (up.from_shadow ? up.part.bytes : up.texels.bytes) + r.align : 0;
    begin_batch(r, false);  // (the packs updated above, before the replacements were taken)
    if (needed > r.arena.size) {
        // A draw larger than the arena: the batch is flushed and the next one's arena made big enough (a power of two;
        // begin_batch waited for its last use).
        renderer_flush("a draw larger than the arena");
        begin_batch(r, false);  // (the packs updated above, before the replacements were taken)
        VkDeviceSize size = r.arena.size;
        while (size < needed) size *= 2;
        if (size > UINT32_MAX) fatal("a draw of %llu MB, past what set 0's dynamic offsets reach", static_cast<unsigned long long>(needed >> 20));
        Renderer::Batch& b = r.batches[r.flushes % kBatchesInFlight];
        if (!give_arena(r, b, size, true)) {  // (nothing in the batch has used it yet)
            // (Its textures, taken as read above, are to be read at the next draw with them: nothing was uploaded.)
            for (Upload& up : uploads)
                if (up.decode) {
                    unwatch(*up.cached);
                    up.cached->hash = 0, up.cached->unchanged = 0, up.cached->checked = UINT64_MAX, up.cached->pack_generation = UINT64_MAX;
                    up.cached->shadow.clear();
                    if (up.replacement) r.packs.refuse(up.dump_name);  // (the texture as the game has it is drawn from the next on)
                }
            before.batch = UINT64_MAX;
            leave_out("a draw that needs %llu MB at once, which there is no memory for", static_cast<unsigned long long>(needed >> 20));
        }
        r.arena = b.arena;
        size_t texels = 0;
        for (const Upload& up : uploads) texels += up.decode ? (up.from_shadow ? up.part.bytes : up.texels.bytes) : 0;
        qilin::rt::log("the renderer's arena grows to %llu MB for a draw of %llu MB: %u vertices from %u (%s, %zu indices), %u attributes, %zu MB of texels",
                       static_cast<unsigned long long>(size >> 20), static_cast<unsigned long long>(needed >> 20), d.count, d.first, d.indexed ? "indexed" : "arrays",
                       d.index_count(), attributes, texels >> 20);
    }
    if (r.arena_used + needed > r.arena.size || r.batches[r.flushes % kBatchesInFlight].sets_used + 1 > kMostSets) {
        renderer_flush("a full batch");
        begin_batch(r, false);  // (the packs updated above, before the replacements were taken)
    }
    // (Used in the batch this draw is in, if one of those flushes began another: so that a later draw in it decoding one
    // again doesn't upload it ahead of this one.)
    for (Upload& up : uploads) {
        up.cached->used = r.flushes;
        if (up.direct) continue;  // (its surface's image, not its own)
        up.fresh = up.cached->sampled_batch != r.flushes;
        up.cached->sampled_batch = r.flushes;
    }
    VkCommandBuffer cmd = r.cmd;
    lap(DrawStep::room);

    // The vertices: every attribute the program reads, in its own format where the GPU reads that (its components' bytes
    // put in the host's order, no more), else as four floats.
    const Clock::time_point vertex_start = timing ? Clock::now() : Clock::time_point{};
    std::array<VkDeviceSize, 16> offsets;  // each attribute read's place, by slot: in the arena, or a kept run's
    std::array<VkBuffer, 16> slot_buffers;   // and the buffer it is in
    // (The runs converted here lie one after another. A run drawn from its kept place gives its room to the next, and the
    // draw's end back to the arena: with nearly all of a race's vertices kept, their 38 MB a frame were stepped over all
    // the same, which filled the arena and flushed the batch for it.)
    const VkDeviceSize vertex_at = arena_take(r, std::max<VkDeviceSize>(16, vertex_bytes), 0);  // (counted as written below, by attribute)
    VkDeviceSize run = 0;  // (the next attribute's run, from vertex_at)
    for (uint32_t slot = 0; slot < attributes; ++slot) {
        const auto& [a, in, room] = reads[slot];
        const uint32_t format_word = d.attribute_format[a], stride = (format_word >> 8) & 0xff;
        const uint8_t f = vertex_formats[a];
        uint8_t* out = arena_at(r, vertex_at + run);
        offsets[slot] = vertex_at + run, slot_buffers[slot] = r.arena.buffer;
        if (f == kVertexConstant) {
            // No array: every vertex reads the attribute's current value, which the RSX's immediate methods set
            // (SET_VERTEX_DATA*: none of them is sent by the game, and one would stop it as a method not provided), so
            // the value it starts with: 0, 0, 0, 1 (*a stated choice, to be checked against the console*). One value,
            // read for every vertex (a binding read per instance, and one instance drawn).
            constexpr float kStart[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::memcpy(out, kStart, sizeof kStart);
            run += room;
            continue;
        }
        // (Bytes the RSX has, of a format the renderer takes: check_vertices.)
        const uint64_t first_address = uint64_t{d.attribute_address[a]} + uint64_t{d.first} * stride;
        const uint64_t source_span = vertex_source_span(format_word, stride, d.count);
        const uint32_t address = static_cast<uint32_t>(first_address);
        const uint8_t* from = guest_memory() + address;
        const VertexJobs::Job job{f, format_word, stride, d.count, from, out};
        if (!in.per_instance && d.count && !d.logged && keep_vertices()) {
            bool arena_used = false;  // (converted there, to be copied from)
            if (const KeptPlace* k = keep_run(r, job, address, source_span, room, offsets[slot], arena_used)) {
                slot_buffers[slot] = k->buffer, offsets[slot] = k->at;
                if (arena_used) run += room;
                continue;
            }
        }
        run += room;
        if (!d.logged && VkDeviceSize{in.stride} * d.count >= vertex_job_bytes() && vertex_jobs().on())
            vertex_jobs().add(job, static_cast<size_t>(source_span)), r.read_unwatched = true;
        else VertexJobs::run(job);
        add_draw_stat(g_stats.arena_bytes, VkDeviceSize{in.stride} * d.count), arena_wrote(kArenaVertices, VkDeviceSize{in.stride} * d.count);
        if (d.logged && d.count)
            qilin::rt::log("(draw)   attribute %u format %08x, given as %02x: first vertex's bytes %02x %02x %02x %02x, as given %02x %02x %02x %02x", a, format_word, f, from[0],
                           from[1], from[2], from[3], out[0], out[1], out[2], out[3]);
    }
    r.arena_used = vertex_at + run;
    // (Of 16 bits where every index fits, the last value left for the restart: half the bytes written here and read by the
    // GPU, half a million indices a race frame. A draw of 65,535 vertices or fewer, as nearly all are.)
    const VkIndexType index_type = d.count <= UINT16_MAX ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    const uint32_t index_bytes = index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
    VkDeviceSize index_at = 0;
    VkBuffer index_buffer = r.arena.buffer;
    const uint32_t index_count = list ? list->count : static_cast<uint32_t>(index_list.size());
    if (list) {
        add_draw_stat(g_stats.kept_lists, 1);
    } else if (!index_list.empty()) {
        if (d.index_array.count >= kFewestKeptIndices && provoking == Provoking::any && !d.logged && !r.replaying && keep_vertices())
            list = keep_list(r, d, *assembly, index_list, index_type);
        if (!list) {
            index_at = arena_take_indices(r, index_list.size() * index_bytes);
            if (index_type == VK_INDEX_TYPE_UINT16) narrow_indices(arena_at(r, index_at), index_list);
            else std::memcpy(arena_at(r, index_at), index_list.data(), index_list.size() * 4);
        }
    }
    if (list) index_buffer = r.vertex_keep.buffer(list->block), index_at = list->at;
    const Clock::time_point constant_start = timing ? Clock::now() : Clock::time_point{};
    if (timing) g_stats.vertex_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(constant_start - vertex_start).count()) * weight;
    // The constants.
    // (The vertex constants the program reads, at their places in a block of all 468 whose start is the descriptor's offset:
    // copied again only when the game has changed one of them since the batch's last copy, or the program reads some it hasn't.
    // Which have changed comes with the draw, from the draw gathered before it; where that isn't the one drawn before, all.)
    const ConstantsRead& read = *r.last_constants_read;
    if (r.constants_version != d.constants_version || d.constants_runs) {
        if (r.replaying || d.constants_before != r.constants_version) r.constants_changed.fill(~uint64_t{0});
        else
            for (uint32_t i = 0; i < d.constants_runs; ++i)
                for (uint32_t c = d.constants_changed[i].first / 4; c < (d.constants_changed[i].end + 3) / 4; ++c) r.constants_changed[c / 64] |= uint64_t{1} << (c % 64);
        r.constants_version = d.constants_version;
    }
    uint64_t any_changed = 0, read_changed = 0;
    for (size_t i = 0; i < read.mask.size(); ++i) any_changed |= r.constants_changed[i], read_changed |= r.constants_changed[i] & read.mask[i];
    const bool held_all = r.constants_batch == r.flushes && !read_changed && read.within(r.constants_block);
    if (parts_timed() && any_changed) {
        ++g_frame_counts.constants_written;
        if (held_all) ++g_frame_counts.constants_same;
    }
    if (!held_all) {
        if (r.constants_batch == r.flushes && !any_changed) {
            // (The same constants for a program that reads others: those the last block had with them, for the draws to come.)
            std::array<uint64_t, 8> both = read.mask;
            for (size_t i = 0; i < both.size(); ++i) both[i] |= r.constants_block.mask[i];
            r.constants_block = ConstantsRead::of(both);
        } else {
            r.constants_block = read;
        }
        const ConstantsRead& block = r.constants_block;
        // (Looked for in one batch of kTimedDraws, for them all: hashing every draw's 7 KB was itself most of the time
        // reported for the constants.)
        if (parts_timed() && (r.flushes * 0x9e3779b97f4a7c15ull >> 32) % kTimedDraws == 0) {
            static std::unordered_set<uint64_t> blocks;  // (those of the batch, by a hash of their values and places)
            static uint64_t blocks_batch = UINT64_MAX;
            if (blocks_batch != r.flushes) blocks.clear(), blocks_batch = r.flushes;
            uint64_t h = 0;
            for (uint32_t i = 0; i < block.count; ++i) {
                const auto [from, to] = block.runs[i];
                h = (h ^ hash_bytes(reinterpret_cast<const uint8_t*>(d.vertex_constants + 4 * from), size_t{to - from} * 16) ^ from) * 0x9e3779b97f4a7c15ull;
            }
            if (!blocks.insert(h).second) g_frame_counts.constants_earlier += kTimedDraws;
        }
        r.constants_at = r.replay.noting ? arena_take_replay_block(r, block) : arena_take_block(r, kVertexConstants * 16, VkDeviceSize{block.first()} * 16, VkDeviceSize{block.end()} * 16, VkDeviceSize{block.constants()} * 16);
        for (uint32_t i = 0; i < block.count; ++i) {
            const auto [from, to] = block.runs[i];
            std::memcpy(arena_at(r, r.constants_at + VkDeviceSize{from} * 16), d.vertex_constants + 4 * from, size_t{to - from} * 16);
        }
        r.constants_batch = r.flushes, r.constants_changed = {};
    }
    const VkDeviceSize vertex_constants_at = r.constants_at;
    VkDeviceSize fragment_constants_at = 0;
    if (fs.constant_slot_count) {
        // (Put in the host's order in the CPU's memory, a word at a time and its bytes in pairs exchanged, then looked for
        // among those the batch's arena holds: Renderer::fragment_blocks.)
        const size_t range_words = r.fragment_range / 4, words = fs.constant_slot_count * 4;
        static std::vector<uint32_t> values;
        if (values.size() < range_words) values.resize(range_words);
        uint64_t h = words;
        const bool no_streaks = !g_motion_blur.load(std::memory_order_relaxed) && std::find(kStreakedPicture.begin(), kStreakedPicture.end(), fs.key) != kStreakedPicture.end();
        for (size_t i = 0; i < fs.constant_slot_count; ++i) {
            uint32_t w[4];
            std::memcpy(w, fragment_bytes + fs.constant_slots[i], 16);
            for (uint32_t& v : w) v = ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
            if (no_streaks && fs.constant_slots[i] == kStreakStrengthAt) w[3] = 0;
            std::memcpy(values.data() + 4 * i, w, 16);
            for (unsigned c = 0; c < 4; c += 2) h = (h ^ (uint64_t{w[c]} << 32 | w[c + 1])) * 0xff51afd7ed558ccdull, h ^= h >> 32;
        }
        const size_t entry = h % r.fragment_blocks.size();
        if (r.fragment_words.empty()) r.fragment_words.resize(range_words * r.fragment_blocks.size());
        uint32_t* const held = r.fragment_words.data() + entry * range_words;
        Renderer::FragmentBlock& block = r.fragment_blocks[entry];
        if (block.batch != r.flushes || block.count != words || std::memcmp(held, values.data(), words * 4) != 0) {
            const VkDeviceSize at = arena_take_block(r, r.fragment_range, 0, words * 4);
            std::memcpy(arena_at(r, at), values.data(), words * 4), std::memcpy(held, values.data(), words * 4);
            block = {r.flushes, static_cast<uint32_t>(at), static_cast<uint32_t>(words)};
        }
        fragment_constants_at = block.at;
        if (d.logged)
            for (size_t i = 0; i < fs.constant_slot_count; ++i) {
                const float* v = reinterpret_cast<const float*>(values.data()) + 4 * i;
                qilin::rt::log("(draw)   fragment constant %zu (at byte %u): %g %g %g %g", i, static_cast<unsigned>(fs.constant_slots[i]), v[0], v[1], v[2], v[3]);
            }
    }
    if (timing) g_stats.constant_ns += since(constant_start) * weight;
    restart();
    // Set 0's offsets: the batch's set, at the draw's blocks.
    const std::array<uint32_t, 2> constant_offsets{static_cast<uint32_t>(vertex_constants_at), static_cast<uint32_t>(fragment_constants_at)};

    // The textures' uploads, and the surface's own when it is first drawn in this batch: outside a rendering instance.
    const bool first_touch = !target.touched, depth_first_touch = depth && !depth->touched;
    const bool any_to_ready = std::ranges::any_of(uploads, to_be_readied);
    if (parts_timed() && (any_decoded || any_to_ready) && r.rendering == &target && r.rendering_depth == depth && !first_touch && !depth_first_touch) {
        const bool copied = std::ranges::any_of(uploads, &Upload::copy);
        ++g_frame_counts.split[copied ? 0 : any_decoded ? 1 : 2];
    }
    if (any_decoded || any_to_ready || first_touch || depth_first_touch || r.rendering != &target || r.rendering_depth != depth) end_rendering(r);
    // (At most 16 textures: one for each unit.)
    std::array<VkDescriptorImageInfo, 16> images;
    // (What the draw samples made ready for it: given with the barriers of the surfaces it draws to, by open_rendering, which
    // always follows where there are any, the rendering instance ended above. A tiler is stopped once a rendering instance.)
    Barriers ready(cmd);
    const bool set_bound = reused && before.bound && r.bound.textures;  // (the very set the draw before was given)
    if (!set_bound) {
        for (size_t i = 0; i < uploads.size(); ++i) {
            Upload& up = uploads[i];
            if (up.direct) {
                images[i] = {up.sampler, up.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                continue;
            }
            host::Image& image = up.cached->image;
            // (Or in another form: the packs turned on or off, which decode it as RGBA8, or the original in a native form.)
            if (image.image && (up.decode || up.copy) &&
                (image.width != up.texels.width || image.height != up.texels.height || image.levels != up.texels.levels || image.format != texel_format(up.texels))) {
                // (A replacement of another size, or the original again: the image let go once no batch in flight uses it,
                // with the kept descriptor sets that hold it.)
                Renderer::RetiredTexture gone{image, up.cached->slot, {}, r.flushes};
                std::erase_if(r.lasting_sets, [&](const auto& entry) {
                    for (uint32_t k = 0; k < entry.first.count; ++k)
                        if (entry.first.views[k] == image.view) return gone.sets.push_back(entry.second.set), true;
                    return false;
                });
                r.retired_textures.push_back(std::move(gone));
                image = {}, up.cached->slot = {};  // (the next set bound holds the new image's view: a set of its own)
            }
            if (!image.image) {
                const Clock::time_point image_start = Clock::now();
                image = texture_image(r, up.texels, up.cached->slot);
                ++g_stats.images, g_stats.image_ns += since(image_start);
            }
            images[i] = {up.sampler, image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            if (up.faces) {
                // The surfaces' images into the texture's, a face (a layer) each.
                if (!up.copy) continue;
                // (Sampled before in this batch as another wrote it: done again, those draws would find this copy.)
                if (!up.fresh && up.cached->written_batch != r.flushes) r.replay.noting = false;
                up.cached->written_batch = r.flushes;
                if (parts_timed()) note_surface_copy(r, *up.cached, up.why, *up.surfaces[0], up.texels.width, up.texels.height, up.faces, target);
                // (One barrier before the faces' copies and one after.)
                ready.add(image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                for (uint32_t k = 0; k < up.faces; ++k)
                    if (SurfaceEntry& from = *up.surfaces[k]; from.layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
                        move_surface(r, ready, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                ready.give();
                for (uint32_t k = 0; k < up.faces; ++k) {
                    SurfaceEntry& from = *up.surfaces[k];
                    if (!up.large && (r.scale > 1 || from.wide)) {
                        // (The texture the game's size, the surfaces' pictures filtered down. A cube map's faces always: it is
                        // looked up without mipmaps, and larger ones would only shimmer on the cars.)
                        VkImageBlit blit{};
                        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, from.layer, 1};
                        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, k, 1};
                        blit.srcOffsets[0] = {static_cast<int32_t>(from.hx(up.from_x)), static_cast<int32_t>(up.from_y * r.scale), 0};
                        blit.srcOffsets[1] = {static_cast<int32_t>(from.hx(up.from_x + up.texels.width)), static_cast<int32_t>((up.from_y + up.texels.height) * r.scale), 1};
                        blit.dstOffsets[1] = {static_cast<int32_t>(up.texels.width), static_cast<int32_t>(up.texels.height), 1};
                        const HalfSteps steps = half_steps(static_cast<uint32_t>(blit.srcOffsets[1].x - blit.srcOffsets[0].x),
                                                           static_cast<uint32_t>(blit.srcOffsets[1].y - blit.srcOffsets[0].y), up.texels.width, up.texels.height);
                        if (steps.count && blit_by_halves(r, steps, r.blit_down)) r.blit_down.record(cmd, from.image.image, image.image, blit, steps);
                        else
                            vkCmdBlitImage(cmd, from.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                                           VK_FILTER_LINEAR);
                    } else {
                        VkImageCopy copy{};
                        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, from.layer, 1};
                        copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, k, 1};
                        copy.srcOffset = {static_cast<int32_t>(from.hx(up.from_x)), static_cast<int32_t>(up.from_y * r.scale), 0};
                        copy.extent = {up.texels.width, up.texels.height, 1};
                        vkCmdCopyImage(cmd, from.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                    }
                    if (r.copy_sampled_surfaces && from.touched) move_surface(r, ready, from, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    up.cached->copied[k] = &from, up.cached->copied_version[k] = from.version;
                }
                ready.add(image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                up.cached->pack_replaced = false;
                continue;
            }
            if (!up.decode) continue;
            // (Draws earlier in the batch that sampled it are ordered before this copy by the transition's barrier. With none,
            // the copy goes ahead of the batch's draws, where it ends no rendering instance; earlier batches' are ordered
            // before it all the same, by the queue.)
            // (Decoded straight into the arena: by a worker when large, before the batch is submitted, like the vertices.)
            // (From its shadow: its rows that changed, copied on this thread, as the shadow may change at its next use.)
            const TextureLayout& texels = up.from_shadow ? up.part : up.texels;
            const VkDeviceSize at = arena_take(r, texels.bytes);
            arena_wrote(kArenaTexels, texels.bytes);
            // (A pack's picture stays until packs.update, which only begins a batch: after the flush's finish.)
            const auto* const pack_pixels = up.replacement ? reinterpret_cast<const uint8_t*>(up.replacement->pixels.data()) : nullptr;
            if (pack_pixels && up.texels.bytes >= vertex_job_bytes() && vertex_jobs().on()) vertex_jobs().add_copy(pack_pixels, arena_at(r, at), up.texels.bytes);
            else if (pack_pixels) std::memcpy(arena_at(r, at), pack_pixels, up.texels.bytes);
            else if (up.from_shadow) VertexJobs::run(VertexJobs::Job{0, 0, 0, 0, up.cached->shadow.data(), arena_at(r, at), &up.part, nullptr});
            else if (!d.logged && up.texels.bytes >= vertex_job_bytes() && vertex_jobs().on())
                vertex_jobs().add_texture(up.texels, guest_memory(), arena_at(r, at), up.film || up.unhashed ? &up.cached->hash : nullptr), r.read_unwatched = true;
            else VertexJobs::run(VertexJobs::Job{0, 0, 0, 0, guest_memory(), arena_at(r, at), &up.texels, up.film || up.unhashed ? &up.cached->hash : nullptr});
            if (up.dump) r.pending_dumps.push_back({at + up.texels.level_offset[0], up.texels.width, up.texels.height, up.dump_name});
            // (In part: the rest of the image kept, so from the layout its last upload left it in.)
            const bool in_part = up.from_shadow && texels.height != up.texels.height;
            const VkImageLayout was = in_part ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            // (Ahead of the draws: recorded with the batch's others at its flush, record_uploads.)
            static std::vector<VkBufferImageCopy> here;  // (kept between draws: only the RSX's thread draws)
            std::vector<VkBufferImageCopy>& regions = up.ahead ? r.ahead_regions : here;
            if (!up.ahead) here.clear();
            const size_t first_region = regions.size(), region_count = size_t{texels.levels} * texels.faces;
            regions.resize(first_region + region_count);
            VkBufferImageCopy* const levels = regions.data() + first_region;
            for (uint32_t face = 0; face < texels.faces; ++face)
                for (uint32_t l = 0; l < texels.levels; ++l) {
                    VkBufferImageCopy& c = levels[size_t{face} * texels.levels + l];
                    c.bufferOffset = at + texels.level_offset[size_t{face} * texels.levels + l];
                    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, face, 1};
                    c.imageOffset = {0, static_cast<int32_t>(up.first_row), 0};
                    c.imageExtent = {std::max(1u, texels.width >> l), std::max(1u, texels.height >> l), 1};
                }
            if (up.ahead) {
                r.ahead.push_back({image.image, was, first_region, region_count});
            } else {
                r.replay.noting = false;  // (likewise)
                ready.add(image.image, was, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL), ready.give();
                vkCmdCopyBufferToImage(cmd, r.arena.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(region_count), levels);
                ready.add(image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
            up.cached->pack_replaced = up.replacement != nullptr;
            g_stats.copied_bytes += texels.bytes;
        }
        // (After the copies: a surface may be sampled as it is by one unit and copied for another's cube map.)
        if (any_to_ready || any_decoded) {
            for (Upload& up : uploads)
                for (uint32_t face = 0; face < up.faces && up.direct; ++face)
                    if (SurfaceEntry& s = *up.surfaces[face]; s.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                        move_surface(r, ready, s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    lap(DrawStep::uploads);
    // Set 1, the textures: the set bound already if it holds the same images and samplers at the same units (new texels
    // in the same image are ordered by its upload's barriers), else the batch's set that holds them, else a new one.
    static TextureSetKey wanted;  // (kept between draws, its first `count` of each written)
    if (!set_bound) {
        wanted.count = static_cast<uint32_t>(uploads.size());
        for (size_t i = 0; i < uploads.size(); ++i) wanted.units[i] = uploads[i].unit, wanted.views[i] = images[i].imageView, wanted.samplers[i] = images[i].sampler;
    }
    const bool same_textures = set_bound || (!uploads.empty() && r.bound.textures && r.bound.textures_held == wanted);
    VkDescriptorSet set1 = VK_NULL_HANDLE;
    if (same_textures) before.bound = true;
    if (!uploads.empty() && !same_textures) {
        VkDescriptorSet texture_set = VK_NULL_HANDLE;
        if (const auto kept = r.lasting_sets.find(wanted); kept != r.lasting_sets.end()) {
            kept->second.used = r.flushes;
            texture_set = kept->second.set;
        } else if (const auto batch = r.texture_sets.find(wanted); batch != r.texture_sets.end()) {
            texture_set = batch->second;
        } else {
            // A new set: kept between batches if the lasting pool has room, else the batch's.
            VkDescriptorSetAllocateInfo ds{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ds.descriptorPool = r.lasting_pool, ds.descriptorSetCount = 1, ds.pSetLayouts = &r.sets[1];
            if (r.lasting_sets.size() < kLastingSets && vkAllocateDescriptorSets(gpu.device, &ds, &texture_set) == VK_SUCCESS) {
                r.lasting_sets.emplace(wanted, Renderer::LastingSet{texture_set, r.flushes});
            } else {
                texture_set = VK_NULL_HANDLE;
                ds.descriptorPool = batch_sets_pool(r);
                host::check(vkAllocateDescriptorSets(gpu.device, &ds, &texture_set), "vkAllocateDescriptorSets");
                ++r.batches[r.flushes % kBatchesInFlight].sets_used;
                r.texture_sets.emplace(wanted, texture_set);
            }
            const VkDescriptorSet held = texture_set;
            std::array<VkWriteDescriptorSet, 16> texture_writes{};
            for (size_t i = 0; i < uploads.size(); ++i) {
                texture_writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                texture_writes[i].dstSet = held, texture_writes[i].dstBinding = uploads[i].unit, texture_writes[i].descriptorCount = 1;
                texture_writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_writes[i].pImageInfo = &images[i];
            }
            vkUpdateDescriptorSets(gpu.device, static_cast<uint32_t>(uploads.size()), texture_writes.data(), 0, nullptr);
        }
        set1 = texture_set;
    }
    lap(DrawStep::texture_sets);
    // The surfaces from guest memory, as the batch begins with them, and a rendering instance on them.
    g_first_use = "a draw";
    // (Its programs and its depth surface: a frame shows one of two colour surfaces in turn. The surface by its address in the
    // game's memory, not by where its entry lies: that differs each time the program runs, and so did which two share a place.)
    const auto pass_key = [&] {
        return ((vs.key ^ std::rotl(fs.key, 23) ^ (depth ? depth->desc.address + uint64_t{1} : 0)) * 0x9e3779b97f4a7c15ull) | 1;
    };
    if (r.rendering != &target || r.rendering_depth != depth || !target.touched || (depth && !depth->touched) || (r.pass_unstored & settled.writes))
        open_rendering(r, &target, depth, false, false, settled.writes, nullptr, pass_key(), &ready);
    else r.pass_written |= settled.writes;
    // FSR 3's frame generation: the picture without the 2D, taken from the display surface before the first 2D draw on it
    // from the game's textures (the HUD) after the scene's end.
    if (r.fsr3.ran && r.fsr3.fg && !r.fsr3.have_hudless && !r.fsr3.fg_no_memory && !r.replaying && !three_d && is_display_size(target.desc) &&
        std::ranges::any_of(uploads, [](const Upload& up) { return up.faces == 0; })) {
        fsr3_keep_hudless(r, target);
        open_rendering(r, &target, depth, false, false, settled.writes, nullptr, pass_key());
    }

    settled.target = &target, settled.depth = depth, settled.batch = r.flushes, settled.surfaces = r.touched.size(), settled.replaying = r.replaying;

    // The viewport (as the translated programs take it) and the scissor, in the surface's pixels (render_state.hpp), unless
    // what is bound came of the same state and of nothing else.
    const uint32_t k = r.scale;  // (the render resolution: the surface's pixels are k by k of the image's)
    const bool flat = vs.constants_end - vs.constants_first < 4;  // (reading fewer than four constants, a vertex program has no matrix to project with: its draw is 2D, whatever w)
    Renderer::Bound& bound = r.bound;
    const bool state_alone = !target.wide && !scene && d.state_version && !(flat && (vs.inputs & 1u) && is_display_size(target.desc));
    const bool same_window = state_alone && bound.window_of == d.state_version;
    VkRect2D scissor{};
    std::array<float, 8> vertex_push{};
    float shift_x = 0.0f, shift_y = 0.0f;  // (the HUD's, in the viewport's pixels)
    EdgeFit fit;                           // (a whole picture's, to the screen's edges)
    const auto across = [&](uint32_t x) { return static_cast<uint32_t>(std::lround(static_cast<double>(x) * r.area_xk)); };
    if (!same_window) {
        if (const std::array<uint32_t, 3> range{std::bit_cast<uint32_t>(d.clip_min), std::bit_cast<uint32_t>(d.clip_max), d.zmin_max_control};
            r.depth_ranges_logged < 8 && range != r.logged_depth_range) {
            ++r.depth_ranges_logged, r.logged_depth_range = range;
            qilin::rt::log("renderer: a draw's depth range %g to %g, zmin/max control %#x, viewport z scale %g offset %g", static_cast<double>(d.clip_min),
                           static_cast<double>(d.clip_max), d.zmin_max_control, static_cast<double>(d.viewport_scale[2]), static_cast<double>(d.viewport_offset[2]));
        }
        // (Across, r.area_xk: k, or more when the surface is made wide.)
        scissor = VkRect2D{{static_cast<int32_t>(across(window.x0)), static_cast<int32_t>(window.y0 * k)},
                         {across(window.x1) - across(window.x0), (window.y1 - window.y0) * k}};
        // (Widescreen: the 2D narrowed back into the middle; a quad over the whole picture from surfaces, or untextured,
        // stretched. rsx_spirv.hpp.)
        vertex_push = window.push;
        const uint64_t hud_options = g_hud_options.load(std::memory_order_relaxed);
        const unsigned hud = static_cast<unsigned>(hud_options >> kHudModeShift);
        const bool from_memory = std::ranges::any_of(uploads, [](const Upload& up) { return up.faces == 0; });
        const float inset_x = std::bit_cast<float>(static_cast<uint32_t>(hud_options >> 32) & kHudInsetMask);
        const float inset_y = std::bit_cast<float>(static_cast<uint32_t>(hud_options));
        HudRect box;
        const uint32_t corners = target.wide || inset_x > 0.0f || inset_y > 0.0f ? pass_box(d, box) : 0;
        // (Of the game's files: but a picture it copied off the screen is as a surface is. The copies are looked at for a quad alone.)
        const bool from_files = from_memory && (corners != 4 || std::ranges::any_of(uploads, [&](const Upload& up) {
            const TextureUnit& t = (*textures)[up.unit];
            return up.faces == 0 && !g_screen_copies.holds(guest_memory(), {t.address, t.control3 & 0xfffff, (t.rect >> 16) * 4, t.rect & 0xffff}, r.wide);
        }));
        const bool half = corners && split_pass({window.x0, window.y0, window.x1, window.y1}, d.color.width, d.color.height, box, corners, from_files);
        // (The screen drawn again by a mesh, the nitrous' streaks: as wide as the scene. A pass of three or four vertices from surfaces
        // alone is stretched by its corners, below.)
        HudRect mesh;
        const bool again = target.wide && flat && !half && (!corners || from_files) &&
                           std::ranges::any_of(uploads, [](const Upload& up) { return up.faces == 1 && up.surfaces[0]->wide; }) && mesh_box(d, mesh) && screen_again(true, mesh);
        // (A shade or a band of the game's from side to side, of one colour or a smooth passage: to the wider picture's edges. The race's pause
        // darkened the middle alone, and the bands over a course's introduction ended short of both sides.)
        HudRect shade;
        const bool placed = target.wide || inset_x > 0.0f || inset_y > 0.0f;
        const bool is_shade = placed && !half && flat && from_files && uploads.size() == 1 && is_display_size(target.desc) &&
                              hud_rect(d, window.push, shade) && side_to_side(shade, d.indexed ? 0 : d.count, d.color.width) &&
                              plain_across(d, (*textures)[uploads[0].unit], r.flushes);
        const bool shaded = is_shade && target.wide && hud != 2;
        if (is_shade && top_to_bottom(shade, d.color.height)) g_hud.shade();
        if ((half || shaded || again) && target.wide) {
            vertex_push[6] = vertex_push[7] = 0.0f;  // (and a pass over one player's half of a split screen: from edge to edge)
        } else if (target.wide) {
            vertex_push[6] = hud == 2 ? 0.0f : 1.0f - 1.0f / r.wide;
            vertex_push[7] = (from_files ? 0.0f : 1.0f) + (flat ? 2.0f : 0.0f);
            if (flat && from_files && hud != 2 && is_display_size(target.desc) && hud_rect(d, window.push, shade) && side_to_side(shade, d.indexed ? 0 : d.count, d.color.width) &&
                top_to_bottom(shade, d.color.height))
                g_hud.backdrop(target.desc.address);
            if (hud != 2 && (flat ? from_files : g_hud.on_backdrop(target.desc.address))) {
                // (And kept to the middle, the game's picture: what it puts just past its edges, to be out of sight, stays so.)
                const int64_t whole = across(d.color.width), middle = std::llround(static_cast<double>(whole) / r.wide);
                const int64_t x0 = std::max<int64_t>(scissor.offset.x, (whole - middle) / 2);
                const int64_t x1 = std::min<int64_t>(int64_t{scissor.offset.x} + scissor.extent.width, (whole + middle) / 2);
                scissor.offset.x = static_cast<int32_t>(x0), scissor.extent.width = static_cast<uint32_t>(std::max<int64_t>(0, x1 - x0));
            }
        }
        // The HUD (renderer_set_hud): a 2D draw at a side of a display-sized surface moved, viewport and scissor alike, to the
        // edge of a wider picture and in by the insets.
        HudRect place;
        if (flat && !half && !again && (vs.inputs & 1u) && is_display_size(target.desc) && hud_rect(d, window.push, place)) {
            // (Grouped with the rest of the frame's 2D but a quad over the whole picture from a surface or untextured: an
            // effect or a fade, not part of what it is drawn over. A whole-picture backdrop from memory, a menu's, keeps the
            // menu on it together in the middle.)
            if (from_memory || place.x1 - place.x0 < 1.9f || place.y1 - place.y0 < 1.9f) {
                g_hud.drew();
                if (!r.replaying && !g_hud.over() && g_hud.now.size() < 4096) g_hud.now.push_back(place);
            }
            if (!d.indexed) fit = whole_picture_fit(place, d.count, d.color.width, d.color.height);
            if (target.wide) fit.scale_x = 1.0f, fit.move_x = 0.0f;  // (in the middle there, if not stretched)
            // (Above the game's own resolution: pieces of one frame or panel that don't quite meet, made to. Not the whole picture's.)
            if (k > 1 && !d.indexed && d.count == 4 && !fit.any())
                fit = HudSeams::fit(place, g_hud.seams.met(place, d.color.width, d.color.height), target.wide && vertex_push[6] < 1.0f ? 1.0f / (1.0f - vertex_push[6]) : 1.0f);
            int side = 0, end = 0;
            if (!g_hud.over() && (inset_x > 0.0f || inset_y > 0.0f || (target.wide && hud == 0))) g_hud.side(place, side, end);
            if (side != 0 && !is_shade) {
                const float width = static_cast<float>(across(d.color.width)), height = static_cast<float>(d.color.height * k);
                const float out = target.wide && hud == 0 ? (1.0f - 1.0f / r.wide) * width / 2.0f : 0.0f;
                shift_x = static_cast<float>(side) * (out - inset_x * width);
                if (end != 0) shift_y = static_cast<float>(-end) * inset_y * height;
                const int64_t x0 = std::clamp<int64_t>(scissor.offset.x + std::llround(shift_x), 0, static_cast<int64_t>(width));
                const int64_t x1 = std::clamp<int64_t>(int64_t{scissor.offset.x} + scissor.extent.width + std::llround(shift_x), 0, static_cast<int64_t>(width));
                const int64_t y0 = std::clamp<int64_t>(scissor.offset.y + std::llround(shift_y), 0, static_cast<int64_t>(height));
                const int64_t y1 = std::clamp<int64_t>(int64_t{scissor.offset.y} + scissor.extent.height + std::llround(shift_y), 0, static_cast<int64_t>(height));
                scissor.offset = {static_cast<int32_t>(x0), static_cast<int32_t>(y0)};
                scissor.extent = {static_cast<uint32_t>(std::max<int64_t>(0, x1 - x0)), static_cast<uint32_t>(std::max<int64_t>(0, y1 - y0))};
            }
        }
    }

    lap(DrawStep::rendering);
    // What the draw binds and sets, where it differs from what the command buffer has.
    const VkPrimitiveTopology topology = vulkan_topology(assembly->topology);
    if (d.logic && !gpu.logic_op && !r.reported_missing_logic_op) {
        r.reported_missing_logic_op = true;
        qilin::rt::log("renderer: this GPU uses a colour write fallback for logic operations");
    }
    // (The one bound, for a draw of the same state, programs and formats, but where that is a stand-in for one being made.)
    const bool same_pipeline = d.state_version && d.formats_version && bound.pipeline && bound.pipeline_of == d.state_version && bound.pipeline_formats == d.formats_version &&
                               bound.pipeline_vs == &vs && bound.pipeline_fs == &fs && bound.pipeline_topology == topology && !r.cache.standing_in();
    const VkPipeline pipeline = same_pipeline ? bound.pipeline : r.cache.pipeline(r.cache.key(d, vs, fs, forms, format, topology, *raster, vertex_formats));
    if (!pipeline) {
        // The graphics driver refused to make this draw's pipeline (said in the log, once for each: renderer_pipelines.cpp).
        // The draw is left out and the game goes on: nothing is bound or drawn, and its surfaces aren't marked as written.
        add_draw_stat(g_stats.draw_ns, timed_since(draw_start));
        return;
    }
    if (pipeline != bound.pipeline) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline), bound.pipeline = pipeline;
    bound.pipeline_of = d.state_version, bound.pipeline_formats = d.formats_version, bound.pipeline_vs = &vs, bound.pipeline_fs = &fs, bound.pipeline_topology = topology;
    lap(DrawStep::pipeline);
    const bool bounds_dynamic = r.cache.bounds_dynamic();
    if (d.depth_bounds && !bounds_dynamic && !r.reported_missing_depth_bounds) {
        r.reported_missing_depth_bounds = true;
        qilin::rt::log("renderer: draws continue with depth bounds disabled because this GPU doesn't support the test");
    }
    const VkBool32 list_restarts = assembly->restart ? VK_TRUE : VK_FALSE;
    const bool same_dynamic = d.state_version && bound.have_dynamic && bound.dynamic_of == d.state_version && bound.dynamic.topology == topology && bound.dynamic.restart == list_restarts &&
                              bound.dynamic.bias == (raster->depth_bias ? VK_TRUE : VK_FALSE);
    if (!same_dynamic && d.depth_bounds && r.bounds_logged < 4 && std::array{d.bounds_min, d.bounds_max} != r.logged_bounds) {
        ++r.bounds_logged, r.logged_bounds = {d.bounds_min, d.bounds_max};
        qilin::rt::log("renderer: a draw with the depth bounds test: %g to %g (surface %08x, depth at %08x)", static_cast<double>(d.bounds_min), static_cast<double>(d.bounds_max),
                       d.color.address, d.depth.address);
    }
    if (!same_dynamic || draws_timed()) {
        DynamicState dynamic = same_dynamic ? bound.dynamic : dynamic_state(d, topology, *raster, bounds_dynamic);
        if (dynamic.bias && r.biases_logged < 4 && (dynamic.bias_slope != r.logged_bias[0] || dynamic.bias_constant != r.logged_bias[1])) {
            ++r.biases_logged, r.logged_bias = {dynamic.bias_slope, dynamic.bias_constant};
            qilin::rt::log("renderer: a draw with polygon offset: factor %g, units %g (surface %08x, depth at %08x)", static_cast<double>(dynamic.bias_slope),
                           static_cast<double>(dynamic.bias_constant), d.color.address, d.depth.address);
        }
        // (A constant colour of 0 counts: it was left out when the constants' values were looked at.)
        const bool constant_colour = blends_with_constant(d);
        if (constant_colour && !r.reported_blend_constants) {
            r.reported_blend_constants = true;
            qilin::rt::log("renderer: the first draw blending with a constant colour: factors %08x %08x, colour %08x %08x, surface format %u", d.blend_src, d.blend_dst,
                           d.blend_color, d.blend_color2, d.color.format);
        }
        if ((d.zmin_max_control & 0xf00) && (d.zmin_max_control & 0xf) && !r.reported_ignore_w) {
            r.reported_ignore_w = true;
            qilin::rt::log("renderer: a draw clipped at the near and far planes with SET_ZMIN_MAX_CONTROL's ignore-w on (%#x): clipped as with w", d.zmin_max_control);
        }
        if (draws_timed()) {  // (for a timed run's report)
            auto& c = r.census;
            const auto count = [](std::atomic<uint64_t>& v, bool yes = true) {
                if (yes) v.store(v.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            };
            count(c.draws);
            if (d.blend) {
                count(c.blended);
                const auto equation = [&](uint32_t e) {
                    static constexpr std::array<uint32_t, 8> kEquations{0x8006, 0x8007, 0x8008, 0x800a, 0x800b, 0xf005, 0xf006, 0xf007};
                    for (size_t i = 0; i < kEquations.size(); ++i)
                        if (kEquations[i] == e) count(c.equations[i]);
                };
                equation(d.blend_equation & 0xffff);
                if ((d.blend_equation >> 16) != (d.blend_equation & 0xffff)) equation(d.blend_equation >> 16);
            }
            count(c.constant_colour, constant_colour), count(c.constant_colour2, constant_colour && d.blend_color2 != 0);
            count(c.mrt_blend, (d.blend_enable_mrt & 0xe) != 0), count(c.mrt_mask, (d.color_mask_mrt & 0xfff0) != 0);
            count(c.clip, (d.zmin_max_control & 0xf) != 0), count(c.clamp, (d.zmin_max_control & 0xf0) != 0), count(c.ignore_w, (d.zmin_max_control & 0xf00) != 0);
            count(c.depth_range, window.depth_min != 0.0f || window.depth_max != 1.0f);
            const uint32_t mask = d.color_mask & 0x01010101u;
            count(c.logic, d.logic), count(c.partial_mask, mask != 0x01010101u && mask != 0);
            count(c.bias, dynamic.bias == VK_TRUE), count(c.bounds, d.depth_bounds), count(c.stencil, d.stencil_test), count(c.two_sided, d.two_sided);
            count(c.clip_planes, d.clip_planes != 0), count(c.flat, d.flat);
        }
        dynamic.restart = list_restarts;
        if (!same_dynamic) set_dynamic_state(cmd, dynamic, bound.have_dynamic ? &bound.dynamic : nullptr, bounds_dynamic, DepthBiasForm{gpu.depth_bias_unorm, gpu.depth_bias_exact});
        bound.dynamic = dynamic, bound.have_dynamic = true, bound.dynamic_of = d.state_version;
    }
    if (!same_window) {
        VkViewport viewport{shift_x, shift_y, static_cast<float>(across(d.color.width)), static_cast<float>(d.color.height * k), window.depth_min, window.depth_max};
        if (fit.any()) {
            viewport.x += fit.move_x * viewport.width, viewport.y += fit.move_y * viewport.height;
            viewport.width *= fit.scale_x, viewport.height *= fit.scale_y;
        }
        if (scene) {
            // FSR 3's scene: moved by this frame's jitter, and in the image's top left at the render size when upscaling.
            const Fsr3State& f = r.fsr3;
            viewport.x += f.jitter_x, viewport.y += f.jitter_y;
            viewport.width *= f.viewport_scale_x;
            viewport.height *= f.viewport_scale_y;
            scissor = fsr3_rect(f, scissor);
        }
        if (!bound.have_viewport || bound.viewport.x != viewport.x || bound.viewport.y != viewport.y || bound.viewport.width != viewport.width ||
            bound.viewport.height != viewport.height || bound.viewport.minDepth != viewport.minDepth || bound.viewport.maxDepth != viewport.maxDepth) {
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            bound.viewport = viewport;
        }
        if (!bound.have_viewport || bound.scissor.offset.x != scissor.offset.x || bound.scissor.offset.y != scissor.offset.y ||
            bound.scissor.extent.width != scissor.extent.width || bound.scissor.extent.height != scissor.extent.height) {
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            bound.scissor = scissor;
        }
        bound.have_viewport = true;
        if (!bound.have_push || bound.vertex_push != vertex_push) vkCmdPushConstants(cmd, r.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof vertex_push, vertex_push.data());
        if (!bound.have_push || bound.fragment_push != d.alpha_test)
            vkCmdPushConstants(cmd, r.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, sizeof d.alpha_test, d.alpha_test.data());
        bound.have_push = true, bound.vertex_push = vertex_push, bound.fragment_push = d.alpha_test;
        bound.window_of = state_alone ? d.state_version : 0;
    }
    if (constant_offsets != bound.constant_offsets) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r.layout, 0, 1, &r.constants_set, 2, constant_offsets.data());
        bound.constant_offsets = constant_offsets;
    }
    // (What the set holds noted only as it is bound: noted before, a draw left out because the driver refused its pipeline
    // had the next with its textures drawn with the set bound before it.)
    if (set1) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r.layout, 1, 1, &set1, 0, nullptr);
        bound.textures = set1, bound.textures_held = wanted, before.bound = true;
    }
    // The attributes read, each at its own binding number (the pipeline's bindings are the attributes' numbers), in one call
    // over the run from the first that differs from what is bound there to the last (a binding between them the pipeline doesn't
    // read keeps its buffer, or is given the first's). Kept runs stay where they are, so a mesh drawn again binds nothing.
    static std::array<VkBuffer, 16> buffers;  // (kept between draws, the first `bindings` of each written)
    static std::array<VkDeviceSize, 16> at;
    uint32_t first_binding = 0, bindings = 0;
    if (attributes) {
        const uint32_t first = reads[0].attribute, last = reads[attributes - 1].attribute;
        uint32_t from = UINT32_MAX, to = 0;
        for (uint32_t a = first, slot = 0; a <= last; ++a) {
            if (reads[slot].attribute == a) {
                buffers[a - first] = slot_buffers[slot], at[a - first] = offsets[slot];
                ++slot;
                if (bound.vertex_buffers[a] != buffers[a - first] || bound.vertex_offsets[a] != at[a - first]) from = std::min(from, a), to = a;
            } else if (bound.vertex_buffers[a]) {
                buffers[a - first] = bound.vertex_buffers[a], at[a - first] = bound.vertex_offsets[a];
            } else {
                buffers[a - first] = slot_buffers[0], at[a - first] = offsets[0];
            }
        }
        first_binding = first, bindings = last - first + 1;
        if (from <= to) {
            vkCmdBindVertexBuffers(cmd, from, to - from + 1, buffers.data() + (from - first), at.data() + (from - first));
            for (uint32_t a = from; a <= to; ++a) bound.vertex_buffers[a] = buffers[a - first], bound.vertex_offsets[a] = at[a - first];
        }
    }
    if (indexed) {
        if (index_count) {
            // (The arena or the kept lists' block bound whole, each draw's indices from their place in it: a call a draw fewer.)
            if (bound.index_buffer != index_buffer || bound.index_type != index_type)
                vkCmdBindIndexBuffer(cmd, index_buffer, 0, index_type), bound.index_buffer = index_buffer, bound.index_type = index_type;
            vkCmdDrawIndexed(cmd, index_count, 1, static_cast<uint32_t>(index_at / index_bytes), 0, 0);
        }
    } else {
        vkCmdDraw(cmd, d.count, 1, 0, 0);
    }
    if (r.pass_marked) {
        Renderer::Pass& pass = r.passes[r.passes_begun % r.passes.size()];
        if (!pass.draws++) pass.vertex_first = vs.key, pass.fragment_first = fs.key;
        pass.vertex_last = vs.key, pass.fragment_last = fs.key;
    }
    if (scene && three_d)
        fsr3_keep(r, d, vs, fs,
                  Fsr3State::Moved{&vs, vertex_formats, bound.dynamic, first_binding, bindings, buffers, at, indexed && index_count, index_buffer, index_type,
                                   indexed ? index_count : d.count, static_cast<uint32_t>(index_at / index_bytes), bound.viewport, bound.scissor,
                                   bound.vertex_push, {constant_offsets[0], 0u}});
    target.written = true, ++target.version;
    target.add_drawn(window.x0, window.y0, window.x1, window.y1);
    if (depth && (settled.writes & kWritesDepth)) {
        depth->written = true, ++depth->version;
        depth->add_drawn(window.x0, window.y0, window.x1, window.y1);
    }
    lap(DrawStep::commands);
    add_draw_stat(g_stats.draws, 1);
    add_draw_stat(g_stats.draw_ns, timed_since(draw_start));
}

void renderer_draw(const Draw& d) {
    on_card([&] {
        // (Given its indices as a list of a Renderer let go of since: left out.)
        if (d.kept_indices && g_kept_of != g_let_go.load()) return;
        try {
            draw_now(d);
        } catch (const LeftOut&) {  // (found before anything of it is done)
        }
    });
}

static void clear_now(const Clear& c) {
    if (!g_renderer) fatal("the game clears, and there is no renderer (no window)");
    if (c.x0 >= c.x1 || c.y0 >= c.y1 || (!c.color && !c.depth && !c.stencil)) return;
    if (c.color && (c.depth || c.stencil) && overlaps(c.depth_surface.address, surface_bytes(c.depth_surface), c.color_surface.address, surface_bytes(c.color_surface))) {
        // (Two pictures in one place: the RSX leaves some mix of both there. The colour's is the one shown.)
        note_left_out("a clear's depth surface at %08x, which overlaps its colour surface at %08x: only the colour is cleared", c.depth_surface.address, c.color_surface.address);
        Clear colour = c;
        colour.depth = colour.stencil = false;
        return clear_now(colour);
    }
    Renderer& r = *g_renderer;
    if (!r.replaying && between_hz(r) > 60.5) record_clear(c);
    SurfaceEntry* target = c.color ? &colour_entry(r, c.color_surface) : nullptr;
    SurfaceEntry* depth = c.depth || c.stencil ? &depth_entry(r, c.depth_surface) : nullptr;
    if ((target && touched_overlap(r, c.color_surface.address, surface_bytes(c.color_surface), target)) ||
        (depth && touched_overlap(r, c.depth_surface.address, surface_bytes(c.depth_surface), depth)))
        renderer_flush("a surface overlapping one drawn");
    begin_batch(r);
    // A clear of every pixel of a surface (and, for a depth surface, of both depth and stencil) needn't read it first.
    // (Judged by the image's size: a clear of a small clip in the corner of a larger image keeps the rest.)
    const auto whole = [&](const SurfaceEntry& e) { return c.x0 == 0 && c.y0 == 0 && c.x1 >= e.desc.width && c.y1 >= e.desc.height; };
    LoadClear load;
    load.x0 = c.x0, load.y0 = c.y0, load.x1 = c.x1, load.y1 = c.y1;
    load.color = target != nullptr, load.depth = depth && c.depth, load.stencil = depth && c.stencil;
    // The image's channels are R, G, B, A, each an 8-bit fraction: n / 255 comes back as n.
    const uint32_t v = c.color_value;
    load.color_value.color.float32[0] = static_cast<float>((v >> 16) & 0xff) / 255.0f;
    load.color_value.color.float32[1] = static_cast<float>((v >> 8) & 0xff) / 255.0f;
    load.color_value.color.float32[2] = static_cast<float>(v & 0xff) / 255.0f;
    load.color_value.color.float32[3] = static_cast<float>(v >> 24) / 255.0f;
    // Depth as depth_to_host makes it (render_formats.hpp): d / (2^24 - 1).
    load.depth_value.depthStencil = {static_cast<float>(c.depth_value >> 8) / 16777215.0f, c.depth_value & 0xffu};
    // A clear of only one of the surfaces of the rendering instance open (both drawn before, both first touched) keeps it,
    // the other attached and not cleared, where its area holds the whole clear: a rendering instance fewer.
    SurfaceEntry* pass_target = target;
    SurfaceEntry* pass_depth = depth;
    const bool open_on_both = r.rendering && r.rendering_depth && r.rendering->touched && r.rendering_depth->touched && c.x1 <= r.area_width && c.y1 <= r.area_height;
    if (open_on_both && !depth && target == r.rendering) pass_depth = r.rendering_depth;
    if (open_on_both && !target && depth == r.rendering_depth) pass_target = r.rendering;
    static const bool frame_times = std::getenv("RR7_FRAME_TIMES") != nullptr;
    if (frame_times) {
        std::snprintf(g_first_use_text, sizeof g_first_use_text, "a clear of (%u,%u)-(%u,%u)%s%s%s", c.x0, c.y0, c.x1, c.y1, c.color ? " colour" : "",
                      c.depth ? " depth" : "", c.stencil ? " stencil" : "");
        g_first_use = g_first_use_text;
    }
    open_rendering(r, pass_target, pass_depth, target && whole(*target), depth && c.depth && c.stencil && whole(*depth), (target ? kWritesColour : 0u) | (depth ? kWritesDepth : 0u), &load);
    VkClearAttachment clears[2] = {};
    uint32_t n = 0;
    if (target && !load.color_done) clears[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, clears[n].colorAttachment = 0, clears[n].clearValue = load.color_value, ++n;
    if (depth && ((c.depth && !load.depth_done) || (c.stencil && !load.stencil_done))) {
        clears[n].aspectMask = (c.depth && !load.depth_done ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{0}) |
                               (c.stencil && !load.stencil_done ? VkImageAspectFlags{VK_IMAGE_ASPECT_STENCIL_BIT} : VkImageAspectFlags{0});
        clears[n].clearValue = load.depth_value;
        ++n;
    }
    // (Within the rendering's area: there are no pixels past it.)
    const uint32_t x1 = std::min(c.x1, r.area_width), y1 = std::min(c.y1, r.area_height);
    const uint32_t k = r.scale;
    const auto across = [&](uint32_t x) { return static_cast<uint32_t>(std::lround(static_cast<double>(x) * r.area_xk)); };
    VkClearRect rect{{{static_cast<int32_t>(across(c.x0)), static_cast<int32_t>(c.y0 * k)},
                      {x1 > c.x0 ? across(x1) - across(c.x0) : 0u, y1 > c.y0 ? (y1 - c.y0) * k : 0u}}, 0, 1};
    // (FSR 3's scene, upscaling: a clear of part of it where the scene is drawn, in the image's top left.)
    if (target && fsr3_scene(r, c.color_surface) && !whole(*target)) rect.rect = fsr3_rect(r.fsr3, rect.rect);
    if (n && rect.rect.extent.width && rect.rect.extent.height) vkCmdClearAttachments(r.cmd, n, clears, 1, &rect);
    if (target) target->written = true, ++target->version, target->add_drawn(c.x0, c.y0, c.x1, c.y1);
    if (depth) depth->written = true, ++depth->version, depth->add_drawn(c.x0, c.y0, c.x1, c.y1);
}

// Waits for one of the flip command buffers, if it is in flight. g_pending_mutex held.
void finish_flip_commands(Renderer& r, Renderer::FlipCommands& f) {
    if (!f.submitted) return;
    host::wait_fence(r.gpu->device, f.fence, "the game's last frame");
    host::check(vkResetFences(r.gpu->device, 1, &f.fence), "vkResetFences");
    f.submitted = false;
}
// The next flip command buffer, ready to record: what it last did finished. `alone`: and what the others did (FSR 3's frame
// generation has one set of constants and descriptors). g_pending_mutex held.
void begin_flip_commands(Renderer& r, bool alone = false) {
    if (alone) finish_flip_commands(r, r.flip_ring[r.flip_at]);  // (the last submitted: the queue finishes them in order)
    r.flip_at = (r.flip_at + 1) % r.flip_ring.size();
    Renderer::FlipCommands& f = r.flip_ring[r.flip_at];
    finish_flip_commands(r, f);
    r.flip_cmd = f.cmd;
    host::check(vkResetCommandBuffer(r.flip_cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    host::check(vkBeginCommandBuffer(r.flip_cmd, &begin), "vkBeginCommandBuffer");
}
void submit_flip_commands(Renderer& r) {
    host::check(vkEndCommandBuffer(r.flip_cmd), "vkEndCommandBuffer");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1, submit.pCommandBuffers = &r.flip_cmd;
    const std::lock_guard lock(*r.queue);
    Renderer::FlipCommands& f = r.flip_ring[r.flip_at];
    renderer_submit(r, submit, f.fence, "frame copy and post-processing");
    f.submitted = true;
}

namespace {
// A surface's image made ready to be copied from in the flip's command buffer (begun). g_pending_mutex held, and no batch
// being recorded that has it otherwise.
void ready_for_flip(Renderer& r, SurfaceEntry& s) {
    if (s.submitted == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) return;
    if (r.recording) fatal("a flip in the middle of a batch");
    Barriers b(r.flip_cmd);
    b.add(s.image.image, s.submitted, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.submitted, aspects(s), s.layer), b.give();
    s.layout = s.submitted = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
}
// A flip's picture: an image (a surface's in TRANSFER_SRC_OPTIMAL: ready_for_flip; or FSR 3's frame made, in GENERAL)
// copied into the next of the frames' images, in the flip's command buffer (begun). Its number; -1 where there is no memory for it
// at this render resolution, which is then lowered. g_pending_mutex held.
int frame_from(Renderer& r, std::unique_lock<std::mutex>& frames_lock, VkImage from, VkImageLayout layout,
               uint32_t width, uint32_t height, float aspect, uint32_t lines, uint32_t decimate = 1, uint32_t layer = 0) {
    const uint32_t source_width = width, source_height = height;
    width = std::max(1u, width / decimate);
    height = std::max(1u, height / decimate);
    const host::Gpu& gpu = *r.gpu;
    // (Where there is no memory for more, the oldest there is.)
    std::array<uint64_t, std::tuple_size_v<decltype(r.frames)>> made;
    size_t there = 0;
    for (size_t i = 0; i < made.size(); ++i) {
        made[i] = r.frames[i].flip;
        if (r.frames[i].image.image && there == i) ++there;
    }
    const size_t kept = r.no_between ? std::max<size_t>(there, InterpolationCadence::kFlipsKept) : made.size();
    const int index = static_cast<int>(InterpolationCadence::next_picture(std::span<const uint64_t>(made.data(), kept), r.flips, r.frames_kept.at(between_hz(r), r.flips)));
    Renderer::FrameImage& f = r.frames[static_cast<size_t>(index)];
    const bool resize = f.image.image && (f.image.width != width || f.image.height != height);
    // Publish the aspect and raster height with the image, even when its dimensions are unchanged.
    const bool geometry_changed = f.aspect != aspect || f.lines != lines;
    if ((!f.image.image || resize || geometry_changed) && !frames_lock.owns_lock()) frames_lock.lock();
    if (resize) {
        {
            const std::lock_guard queue_lock(*r.queue);
            host::check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");
        }
        vkDestroyImageView(gpu.device, f.opaque, nullptr);
        f.image.destroy(gpu);
        f = {};
    }
    if (!f.image.image) {
        constexpr VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (r.scale == 1 && index < 3) {
            f.image = host::Image::create(gpu, width, height, VK_FORMAT_R8G8B8A8_UNORM, use);
        } else if (index >= 3) {
            // (Those past the three the game's own pictures take turns in are for the pictures between: done without, at any
            // render resolution. Above 1x the resolution went down for them.)
            if (!host::Image::try_create(f.image, gpu, width, height, VK_FORMAT_R8G8B8A8_UNORM, use)) {
                no_pictures_between(r), r.fsr3.fg_no_memory = true;
                return -1;
            }
        } else if (!host::Image::try_create(f.image, gpu, width, height, VK_FORMAT_R8G8B8A8_UNORM, use)) {
            r.scale_short = true;
            return -1;
        }
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = f.image.image, vci.viewType = VK_IMAGE_VIEW_TYPE_2D, vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE};
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        host::check(vkCreateImageView(gpu.device, &vci, nullptr, &f.opaque), "vkCreateImageView");
    }
    if (resize || geometry_changed) f.aspect = aspect, f.lines = lines;
    f.flip = r.flips;
    // (Every pixel replaced, so what it held isn't kept. The window samples it in a fragment or a compute shader, or it is
    // copied from: those before it is written over, and after. No vertex waits for it: the game's next frame is drawn
    // beside this copy.)
    constexpr VkPipelineStageFlags2 shown = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    VkImageMemoryBarrier2 replaced = image_barrier(f.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    replaced.srcStageMask = shown;
    image_barriers(r.flip_cmd, std::span<const VkImageMemoryBarrier2>(&replaced, 1));
    const VkImageSubresourceLayers colour{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, source{VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    if (decimate == 1) {
        VkImageCopy copy{};
        copy.srcSubresource = source, copy.dstSubresource = colour;
        copy.extent = {width, height, 1};
        vkCmdCopyImage(r.flip_cmd, from, layout, f.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = source, blit.dstSubresource = colour;
        blit.srcOffsets[1] = {int32_t(source_width), int32_t(source_height), 1};
        blit.dstOffsets[1] = {int32_t(width), int32_t(height), 1};
        vkCmdBlitImage(r.flip_cmd, from, layout, f.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    }
    VkImageMemoryBarrier2 ready = image_barrier(f.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    ready.dstStageMask = shown, ready.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
    image_barriers(r.flip_cmd, std::span<const VkImageMemoryBarrier2>(&ready, 1));
    return index;
}
}  // namespace

void renderer_clear(const Clear& c) {
    on_card([&] {
        try {
            clear_now(c);
        } catch (const LeftOut&) {  // (no memory for the surface at this render resolution)
        }
    });
}

// What the pictures between the game's had given back, as FSR 3's is: surfaces as large as the game's own, up to nine pictures for
// the window, and two frames' draws and constants stayed for the rest of the run, though the render resolution was reckoned without.
// Where there was no memory for them, at that flip; the player's setting off, five seconds later; and where only this computer is late with
// them or hot, after minutes: they come and go then, and were all made again each time.
static void between_turn(Renderer& r) {
    const bool off = !(interpolation_hz() > 60.5), players = g_between_expected.load(std::memory_order_relaxed) == 0;
    const bool let_go = r.between_off.turn(off, players ? OffFor::kFlips : OffFor::kFlipsEased) || (r.no_between && !std::exchange(r.between_back, true));
    // (Tried again when they are next turned on, now that there may be memory.)
    if (off && (players || let_go)) r.no_between = false;
    // (The window shows one of the last few flips', so those pictures go a second later.)
    constexpr uint64_t kShownNoMore = 60;
    // (And those a display of a higher rate had, once not used for five seconds. Those this rate takes stay, also while there are
    // none between for a while, as on a split screen.)
    const size_t taken = InterpolationCadence::pictures(interpolation_hz());
    bool idle = false;
    if (!off && r.flips % 64 == 0)
        for (size_t i = taken; i < r.frames.size(); ++i) idle = idle || (r.frames[i].image.image && r.flips - r.frames[i].flip > OffFor::kFlips);
    if (!let_go && !idle && (!r.frames_back || r.flips < r.frames_back)) return;
    renderer_flush("the pictures between the game's let go of");
    for (Renderer::Batch& b : r.batches) finish_batch(r, b);
    bool waiting = false;
    {
        const std::lock_guard pending_lock(g_pending_mutex);
        const std::lock_guard frames_lock(g_frames_mutex);
        const std::lock_guard queue_lock(*r.queue);
        host::check(vkQueueWaitIdle(r.gpu->queue), "vkQueueWaitIdle");
        if (let_go)
            for (auto& [key, e] : r.shadows) drop_images(r, e), e.shadow_replay = 0;
        for (size_t i = off || let_go ? 0 : taken; i < r.frames.size(); ++i) {
            Renderer::FrameImage& f = r.frames[i];
            if (!f.image.image) continue;
            if (r.flips - f.flip < kShownNoMore) {
                waiting = waiting || i >= 3;
                continue;
            }
            vkDestroyImageView(r.gpu->device, f.opaque, nullptr);
            f.image.destroy(*r.gpu);
            f = {};
        }
    }
    r.frames_back = let_go && waiting ? r.flips + kShownNoMore + 1 : 0;
    if (!let_go) return;
    r.replay_matched = false;
    g_records[0] = {}, g_records[1] = {};
    qilin::rt::log("the pictures between the game's are off: their memory is given back");
}

static bool flip_now(uint32_t address, uint32_t pitch, uint32_t width, uint32_t height) {
    if (!g_renderer) return false;
    g_hud.turn();  // (the HUD's groups: this frame's 2D places the next frame's)
    Renderer& r = *g_renderer;
    // (However it is shown, this frame's draws are kept for the next frame's interpolated frame, and the next recorded;
    // and FSR 3's next scene chosen.)
    struct Next {
        Renderer& r;
        uint32_t let_go = g_let_go.load();
        ~Next() {
            if (g_let_go.load() != let_go) return;  // (the game was held at this flip, and the Renderer let go of meanwhile)
            g_record_now ^= 1, g_records[g_record_now].reset();
            ++r.flips;
            if (r.split_screen) --r.split_screen;
            r.flip_batch = r.flushes - 1;
            try {
                let_go_of_screen_copies(r);
                take_size(r);
                fsr3_turn(r);
                between_turn(r);
                r.cache.keep_keys(kKeysQuiet);
            } catch (const host::DeviceLost&) {  // (noted: the next call waits for the device made again)
            }
        }
    } next{r};
    // The card works on one flip while the next is recorded, and no more: what the flip before this one drew is finished now.
    // On a card at its limit as many batches waited as may be in flight, each a whole frame, and a press on the controller was seen
    // three frames later. (Once a flip: a wait at each of its pictures, for the one before, held up this thread within the flip.)
    finish_batch_numbered(r, r.flip_batch);
    g_records[g_record_now].shown = address;
    // (FSR 3's scene not ended by a draw after it: ended now.)
    if (r.fsr3.active && r.fsr3.drawn && !r.fsr3.ended) {
        fsr3_end_scene(r);
        renderer_flush("FSR 3's scene at the flip");
    }
    const auto found = r.surfaces.find({address, 8u, pitch, 0u});
    if (found == r.surfaces.end() || !found->second.image.image || width > found->second.desc.width || height > found->second.desc.height) return false;
    SurfaceEntry& surface = found->second;
    // Its image is the picture while it is still to be written back (newer than guest memory, and nothing has written there), and
    // after that for as long as guest memory holds what was written back. (Then the picture was taken from guest memory, which
    // holds it at the game's own size alone: any thread that looked at a byte of it had the frame shown at 1x and 16:9 whatever
    // the settings, a wide one squeezed.)
    const auto still_the_picture = [&] {
        return surface.pending.load(std::memory_order_acquire) || (surface.resident && !surface.one_colour && surface_hash(surface.desc) == surface.written_hash);
    };
    if (!still_the_picture()) return false;
    // (Shown as drawn: at a larger render resolution, the picture that many times larger; wider when made wide.)
    const float aspect = (16.0f / 9.0f) * (surface.wide ? r.wide : 1.0f);
    const uint32_t lines = height;
    width = surface.hx(width), height *= r.scale;
    // FSR 3 still produces one midpoint. Geometry interpolation samples the requested display cadence.
    const bool original = g_original_display.load(std::memory_order_relaxed);
    const uint32_t decimate = original ? r.scale : 1;
    const bool generating = !original && r.fsr3.fg && r.fsr3.ran;
    const double cadence_hz = original || generating ? 0.0 : between_hz(r);
    const auto samples = r.interpolation.next(cadence_hz);
    const float lead = InterpolationCadence::lead(cadence_hz);
    std::array<Frame, InterpolationCadence::kMaxExtraFrames> extra{};
    size_t extra_count = 0;
    // (On a split screen this frame drew one player's view and the last one the other's: nothing lies between the two.)
    const bool matched = samples.count != 0 && !r.split_screen && match_replay_draws(r);
    if (samples.count != 0 || !(cadence_hz > 60.5)) r.replay_matched = matched;
    for (size_t i = 0; matched && i < samples.count; ++i) {
        const float phase = samples.phases[i];
        if (i == 0 || !replay_again(r, phase, i - 1)) replay_frame(r, phase, i == 0 && samples.count > 1);
        if (r.no_between || r.scale_short) {  // (a part of it found no memory: never shown)
            r.replay_matched = false;
            break;
        }
        const auto shadow = r.shadows.find({address, 8u, pitch, 0u});
        if (shadow == r.shadows.end() || shadow->second.shadow_replay != r.replays ||
            shadow->second.image.width < width || shadow->second.image.height < height) break;
        const std::lock_guard lock(g_pending_mutex);
        std::unique_lock frames_lock(g_frames_mutex, std::defer_lock);
        SurfaceEntry& between = shadow->second;
        begin_flip_commands(r);
        ready_for_flip(r, between);
        const int next_index = frame_from(r, frames_lock, between.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, width, height, aspect, lines);
        submit_flip_commands(r);
        if (next_index < 0) break;
        extra[extra_count++] = Frame{nullptr, next_index, width, height, true, phase, lead};
    }
    int index = -1;
    {
        const std::lock_guard lock(g_pending_mutex);
        if (!surface.pending && !surface.resident) return false;
        std::unique_lock frames_lock(g_frames_mutex, std::defer_lock);
        begin_flip_commands(r, generating);
        ready_for_flip(r, surface);
        if (generating && fsr3_make_between(r, surface, width, height)) {
            const int next_index = frame_from(r, frames_lock, r.fsr3.made.image, VK_IMAGE_LAYOUT_GENERAL, width, height, aspect, lines);
            if (next_index >= 0) extra[extra_count++] = Frame{nullptr, next_index, width, height, true};
        }
        index = frame_from(r, frames_lock, surface.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, width, height, aspect, lines, decimate, surface.layer);
        submit_flip_commands(r);
    }
    const bool unshown = !generating && r.replay_matched && extra_count != 0 && extra_count == samples.count && !samples.native;
    if (index >= 0) r.frames[static_cast<size_t>(index)].flip = InterpolationCadence::kept_from(r.flips, !unshown, r.frames_kept.at(cadence_hz, r.flips));
    if (index < 0) return false;  // (from guest memory this once, and the next at a size there is memory for)
    for (size_t i = 0; i < extra_count; ++i) present_frame(extra[i]);
    if (g_let_go.load() != next.let_go) return true;  // (held there, and the Renderer let go of with both pictures)
    Frame native{nullptr, index, std::max(1u, width / decimate), std::max(1u, height / decimate)};
    if (generating) native.paced = extra_count != 0;
    else native.paced = r.replay_matched, native.lead = lead, native.between_samples = unshown;
    present_frame(native);
    return true;
}

bool renderer_flip(uint32_t address, uint32_t pitch, uint32_t width, uint32_t height) {
    bool shown = true;  // (a flip the device was lost in: nothing to show)
    on_card([&] { shown = flip_now(address, pitch, width, height); });
    return shown;
}

void renderer_frame_image(int gpu_frame, VkImage& image, VkImageView& view, uint32_t& width, uint32_t& height, float& aspect, uint32_t& lines) {
    const Renderer::FrameImage& f = g_renderer->frames.at(static_cast<size_t>(gpu_frame));
    image = f.image.image;
    view = f.opaque;
    width = f.image.width;
    height = f.image.height;
    aspect = f.aspect;
    lines = f.lines;
}

std::mutex& renderer_frames_mutex() { return g_frames_mutex; }

void renderer_frame_pixels(int gpu_frame, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) {
    Renderer& r = *g_renderer;
    const host::Gpu& gpu = *r.gpu;
    const std::lock_guard lock(g_pending_mutex);
    const Renderer::FrameImage& f = r.frames.at(static_cast<size_t>(gpu_frame));
    width = f.image.width;
    height = f.image.height;
    const VkDeviceSize bytes = VkDeviceSize{width} * height * 4;
    if (r.frame_readback.size < bytes) {
        if (r.frame_readback.buffer) r.frame_readback.destroy(gpu);
        r.frame_readback = host::Buffer::try_readback(gpu, bytes, r.frame_readback_coherent, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        if (!r.frame_readback.buffer) {  // (no memory for a screenshot just now: none is taken, and the game goes on)
            rgba.clear();
            return;
        }
    }
    begin_flip_commands(r);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    host::transition(r.flip_cmd, f.image.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(r.flip_cmd, f.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.frame_readback.buffer, 1, &region);
    host::transition(r.flip_cmd, f.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    host::transfer_to_host(r.flip_cmd);
    submit_flip_commands(r);
    finish_flip_commands(r, r.flip_ring[r.flip_at]);
    if (!r.frame_readback_coherent) {
        const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, r.frame_readback.memory, 0, VK_WHOLE_SIZE};
        host::check(vkInvalidateMappedMemoryRanges(gpu.device, 1, &range), "vkInvalidateMappedMemoryRanges");
    }
    // (Copied out with the alpha the surface had: a display buffer's X byte. Shown opaque.)
    const uint8_t* from = static_cast<const uint8_t*>(r.frame_readback.mapped);
    rgba.resize(static_cast<size_t>(bytes));
    constexpr uint64_t opaque = std::endian::native == std::endian::little ? 0xff000000ff000000ull : 0x000000ff000000ffull;
    size_t at = 0;
    // Copy four RGBA pixels at a time, forcing their alpha without another pass over the frame.
    for (; rgba.size() - at >= 16; at += 16) {
        std::array<uint64_t, 2> pixels;
        std::memcpy(pixels.data(), from + at, sizeof pixels);
        pixels[0] |= opaque;
        pixels[1] |= opaque;
        std::memcpy(rgba.data() + at, pixels.data(), sizeof pixels);
    }
    for (; at < rgba.size(); at += 4) {
        std::memcpy(rgba.data() + at, from + at, 3);
        rgba[at + 3] = 255;
    }
}

void set_present_sink(std::function<void(const Frame&)> sink) {
    const std::lock_guard lock(g_present_mutex);
    g_present = std::move(sink);
}
void present_frame(const Frame& frame) {
    const std::lock_guard lock(g_present_mutex);
    if (!g_present) fatal("the game flips, and there is no window to show it in");
    g_present(frame);
}

}  // namespace rr7
