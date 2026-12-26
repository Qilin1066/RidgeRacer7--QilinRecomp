// The RSX in two threads (rsx.cpp): the commands' thread reads the game's commands and keeps the methods' state; the
// render thread does everything else, in the order of the commands: what a draw reads of guest memory and the draw itself,
// clears, inline transfers, flushes, the labels and the reference the game reads, flips, and get as the game sees it.
//
// Why it is safe is that there is so little shared:
// - Guest memory. The commands' thread reads the commands and nothing else there, and writes nothing (but a clear of some
//   colour channels, for which it first waits until the render thread has nothing left to do). All that the RSX's methods
//   read or write (indices, vertices, texels, fragment programs, inline transfers, labels) the render thread does,
//   one item after the other, so each finds memory as it would with one thread. The game may change what a draw reads once
//   it sees a label, the reference or get past it: those are items too, written when everything before them is done.
// - The renderer. Only the render thread calls it, for the game's own frames and those made between them (interpolation,
//   FSR 3), so its state stays one thread's, as before.
// - The hand-over: a ring of items, one thread writing and one reading. An item, the draw's slot and the words it names in
//   the payload are written before `given_` is moved past it (release) and read after `given_` is seen past it (acquire);
//   they are written again only after `done_` is seen past it. Each thread has a draw of its own, whole, and only what
//   changed since the draw before is handed over: the draw's own numbers, the state, texture units and formats that the
//   methods have written since (renderer.hpp: DrawState and the rest), and the words of the vertex constants. The render
//   thread takes every draw, in order, so its own is always what the commands' thread's was as it was handed on.
// - Waits. The commands' thread waits for room, for a flip it handed on (a console's RSX is never two ahead of the
//   display), and for the game; the render thread for items, and before a report (a label, the reference) until the
//   commands' thread has read on past it (`read_on`; gcm.hpp: rsx_hold_word). Every wait of the commands' thread first says
//   it has read on, so neither can wait for the other in a ring.
// - A semaphore the RSX acquires. The commands' thread reads that word itself, so it first waits until every report before is
//   written (`wait_reports`): the game's frames end with label 0x80 set to 1 and then acquired as 0, and with the 1 not yet
//   written the last frame's 0 let the RSX past the end, where nothing held it as the game wrote the jump there, let it go
//   and wrote another frame over it. (It read 0x1b02 of that frame, a polygon mode, as a call to 0x1b00.) Nothing is lost
//   by it: the game lets go only once it has seen the 1. The commands' thread can't have read on past such a report, so the
//   report counts as outstanding (gcm.hpp's Hold) from before it is written until the hold is begun.
// A jump to itself stops only the reading of commands: the word waited for is the command itself.
//
// Needs no game: tests/rsx_bench.cpp runs it against the same commands in one thread.
//
// Runtime code: no std::format.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

#include "kernel_sched.hpp"
#include "renderer.hpp"
#include "rsx_state.hpp"

namespace rr7 {

class RsxRenderThread {
public:
    // Draws handed on and not yet done, at most. The commands' thread, ahead by that many, sleeps until a quarter are done: the
    // others are what the render thread has while this one wakes. (Woken at half, on a full computer, it often came milliseconds
    // too late in a scene's first frame, the render thread idle meanwhile.) (With 1,536 draws, more than a race's frame has, the
    // bench's median frame took 5% longer: more memory gone round.)
    static constexpr uint32_t kDraws = 512;
    static constexpr uint32_t kItems = 2048;        // items likewise
    static constexpr uint32_t kPayload = 1u << 17;  // words that go with them (constants, inline transfers)
    static constexpr uint32_t kConstantWords = static_cast<uint32_t>(std::tuple_size_v<decltype(RsxState::constants)>);
    static constexpr uint32_t kInlineWords = 128;   // NV308A's COLOR methods
    using Args = std::array<uint32_t, 8>;
    // Something else for the render thread to do in its turn, with the arguments given; `seq` is the item's number.
    using Call = void (*)(RsxRenderThread& thread, const Args& args, uint64_t seq);

    bool on = false;      // (set before the thread starts, never after)
    bool timing = false;  // the waits below are timed (likewise)
    // Nanoseconds waited, so far: the commands' thread for the render thread; the render thread for items, and for the
    // commands' thread to read on past a report.
    std::atomic<uint64_t> behind_ns{0}, idle_ns{0}, report_ns{0};
    std::atomic<uint64_t> read_ns{0};  // and what the render thread read for its draws before the renderer had them (read_draw)

    // ---- The commands' thread ----

    // The draw to gather the methods' state into (gather_state), always the same one, then push_draw.
    Draw& next_draw() { return gathered_; }
    void push_draw() {
        finish_inline();
        wait_done(slot_seq_[draws_ % kDraws]);
        const Draw& d = gathered_;
        Slot& slot = slots_[draws_ % kDraws];
        slot.own.copy_from(d);
        for (uint32_t i = 0; i < d.constants_runs; ++i) {
            const auto [first, end] = d.constants_changed[i];
            const uint32_t at = take(end - first);
            std::memcpy(payload_.data() + at, d.vertex_constants + first, size_t{end - first} * 4);
            if (i == 0) slot.constants_at = at;
            else slot.more_at[i - 1] = at;
        }
        slot.given = 0;
        if (d.state_version != given_state_) slot.given |= kState, slot.state = d, given_state_ = d.state_version;
        if (d.formats_version != given_formats_) slot.given |= kFormats, slot.formats = d, given_formats_ = d.formats_version;
        slot.units = 0;
        if (d.textures_version != given_textures_) {
            slot.units = d.textures_changed, slot.textures_version = given_textures_ = d.textures_version;
            uint32_t n = 0;
            for (uint32_t units = slot.units; units; units &= units - 1) slot.textures[n++] = d.textures[static_cast<size_t>(std::countr_zero(units))];
        }
        push({Kind::draw, {static_cast<uint32_t>(draws_ % kDraws)}, nullptr, 0});
        slot_seq_[draws_++ % kDraws] = pushed_;
    }
    void push_clear(const Clear& c) {
        static_assert(std::is_trivially_copyable_v<Clear> && sizeof(Clear) % 4 == 0);
        finish_inline();
        const uint32_t at = take(sizeof(Clear) / 4);
        std::memcpy(payload_.data() + at, &c, sizeof c);
        push({Kind::clear, {at}, nullptr, 0});
    }
    uint64_t push_call(Call call, const Args& args = {}) {
        finish_inline();
        push({Kind::call, args, call, 0});
        return pushed_;
    }
    // One that writes a word the game may act on (wait_read_on).
    void push_report(Call call, const Args& args) { last_report_ = push_call(call, args); }
    // Before a semaphore is acquired, nothing said to be read on past since its header: every report before is written.
    void wait_reports() {
        at_hold_ = true;
        wait_done(last_report_);
        at_hold_ = false;
    }
    // A word of an inline transfer: the `index`th of a rectangle `width` words wide whose first word goes to `from`, its
    // rows `pitch` bytes apart and `bytes` from its first byte to its last. (Handed on a command's words at a time.)
    void inline_word(uint32_t from, uint32_t bytes, uint32_t pitch, uint32_t width, uint32_t index, uint32_t word) {
        if (index == 0 || index != inline_[4] + inline_[5] || inline_[5] == kInlineWords) {
            finish_inline();
            inline_ = {from, bytes, pitch, width, index, 0};
        }
        inline_words_[inline_[5]++] = word;
    }
    // How many items have been handed on: the last one's number.
    uint64_t pushed() const { return pushed_; }
    // Waits until item `seq` is done. (Asleep, until a quarter of what is waiting is: not woken for each.)
    void wait_done(uint64_t seq) {
        if (known_done_ >= seq) return;
        known_done_ = done_.load(std::memory_order_acquire);
        if (known_done_ >= seq) return;
        kick();
        if (at_hold_) held_at_.store(pushed_, std::memory_order_release);
        else read_on();
        const auto from = std::chrono::steady_clock::now();
        do {
            for (unsigned i = 0; i < 16; ++i) {
                if ((known_done_ = done_.load(std::memory_order_acquire)) >= seq) {
                    if (timing) add(behind_ns, from);
                    return;
                }
                cpu_relax();
            }
        } while (std::chrono::steady_clock::now() - from < kSpin);
        const uint64_t enough = std::max(seq, known_done_ + (pushed_ - known_done_) / 4);
        {
            std::unique_lock lock(mutex_);
            // (Asked for before done_ is looked at, both in the one order of sequentially consistent accesses; the render
            // thread moves done_, then looks at what is asked: one of the two sees the other's.)
            wanted_.store(enough);
            done_cv_.wait(lock, [&] { return done_.load() >= enough; });
            wanted_.store(UINT64_MAX);
        }
        known_done_ = done_.load(std::memory_order_acquire);
        if (timing) add(behind_ns, from);
    }
    // Waits until everything handed on is done.
    void drain() {
        finish_inline();
        wait_done(pushed_);
    }
    // Before the commands' thread waits for anything: what it has handed on is seen to be there.
    void kick() {
        finish_inline();
        std::atomic_thread_fence(std::memory_order_seq_cst);  // (given_ before, sleeping_ after)
        if (sleeping_.load(std::memory_order_relaxed)) wake();
    }
    // The commands' thread has read on past everything handed on so far (the next command's header, or a wait).
    void read_on() { read_on_.store(pushed_, std::memory_order_release); }

    // ---- The render thread ----

    // Does the items handed on until told to stop (the caller has named the thread and told the renderer it is the RSX's).
    void run(const uint8_t* memory) {
        view_ = {const_cast<const uint8_t*>(memory), nullptr, renderer_kept_indices, true};
        drawn_.vertex_constants = constants_.data();
        uint64_t given = 0;
        for (uint64_t n = 0;; ++n) {
            if (n == given) given = wait_given(n);
            ask_ahead(n, given);
            const Item& item = items_[n % kItems];
            switch (item.kind) {
            case Kind::draw: draw(slots_[item.args[0]]); break;
            case Kind::clear: {
                Clear c;
                std::memcpy(&c, payload_.data() + item.args[0], sizeof c);
                renderer_clear(c);
                break;
            }
            case Kind::inline_words: write_inline(item.args); break;
            case Kind::call: item.call(*this, item.args, n + 1); break;
            case Kind::stop: break;
            }
            const bool stop = item.kind == Kind::stop;
            done_.store(n + 1);
            if (n + 1 >= wanted_.load()) {
                { const std::lock_guard lock(mutex_); }  // (the waiter between its look and its sleep, or asleep)
                done_cv_.notify_one();
            }
            if (stop) return;
        }
    }
    // Before a report the game may act on at once (item `seq`): until the commands' thread has read on past it, so that the
    // game can't write over a command it has still to read. False if it waits for this report instead, at a hold after it
    // (wait_reports): it hasn't read on, and touches nothing until the report is done.
    [[nodiscard]] bool wait_read_on(uint64_t seq) {
        if (read_on_.load(std::memory_order_acquire) >= seq) return true;
        const auto from = std::chrono::steady_clock::now();
        bool past = false;
        for (unsigned i = 0; !(past = read_on_.load(std::memory_order_acquire) >= seq) && held_at_.load(std::memory_order_acquire) < seq; ++i) {
            if (i < 2000) cpu_relax();  // (tens of microseconds: a yield may give the core away for milliseconds)
            else std::this_thread::yield();
        }
        if (timing) add(report_ns, from);
        return past;
    }
    // For the tests: run() returns once everything before is done.
    void stop() {
        finish_inline();
        push({Kind::stop, {}, nullptr, 0});
        kick(), read_on();
    }

private:
    enum class Kind : uint8_t { draw, clear, inline_words, call, stop };
    struct Item {
        Kind kind = Kind::call;
        Args args{};
        Call call = nullptr;
        uint64_t payload_end = 0;  // what of the payload is free once it is done
    };
    // A draw as it is handed over: first what every draw has (its own numbers, a few lines of the cache), then what most
    // don't, each only where `given` or `units` says so.
    static constexpr uint32_t kState = 1, kFormats = 2;
    struct Slot {
        DrawOwn own;
        uint32_t given = 0, units = 0;  // (`units`: the texture units in `textures`, a bit each, in order)
        uint32_t constants_at = 0;      // the first changed run of the constants, its words' place in the payload
        std::array<uint32_t, std::tuple_size_v<decltype(DrawOwn::constants_changed)> - 1> more_at{};  // and the others'
        uint64_t textures_version = 0;
        DrawState state;
        DrawFormats formats;
        std::array<TextureUnit, 16> textures{};
    };
    // How long either thread looks again and again before it sleeps: about what a sleep and a wake cost.
    static constexpr std::chrono::microseconds kSpin{20};
    // Items waiting before a sleeping render thread is woken while the commands' thread goes on (each wake is a call into
    // the system); kick() wakes it for fewer.
    static constexpr uint64_t kWakeFor = 8;

    static void add(std::atomic<uint64_t>& ns, std::chrono::steady_clock::time_point from, uint64_t times = 1) {
        ns.fetch_add(times * static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
    }
    void wake() {
        { const std::lock_guard lock(mutex_); }
        given_cv_.notify_one();
    }
    void push(const Item& item) {
        // (One item is kept beyond the last known done, for take(), which reads the payload's end there.)
        if (pushed_ + 1 >= kItems) wait_done(pushed_ + 2 - kItems);
        Item& into = items_[pushed_ % kItems];
        into = item, into.payload_end = payload_put_;
        given_.store(++pushed_, std::memory_order_release);
        // (Missed here, a sleeper just gone to sleep is seen at the next item, or by the kick() before any wait.)
        if (sleeping_.load(std::memory_order_relaxed) && pushed_ - done_.load(std::memory_order_relaxed) >= kWakeFor) wake();
    }
    // `count` words of the payload, one after another, for the item about to be pushed. (A few thousand at most an item.)
    uint32_t take(uint32_t count) {
        const uint32_t offset = static_cast<uint32_t>(payload_put_ % kPayload);
        if (offset + count > kPayload) payload_put_ += kPayload - offset;
        const uint32_t at = static_cast<uint32_t>(payload_put_ % kPayload);
        payload_put_ += count;
        while (payload_put_ - payload_free_ > kPayload) {
            // (Free up to the end of an item done: the first after which there is room.)
            uint64_t seq = std::max<uint64_t>(known_done_, 1);
            while (seq < pushed_ && payload_put_ - items_[(seq - 1) % kItems].payload_end > kPayload) ++seq;
            wait_done(seq);
            payload_free_ = items_[(known_done_ - 1) % kItems].payload_end;
        }
        return at;
    }
    void finish_inline() {
        if (!inline_[5]) return;
        Args args = inline_;
        inline_[5] = 0, inline_[4] = UINT32_MAX;  // (before push, which comes here again)
        args[6] = take(args[5]);
        std::memcpy(payload_.data() + args[6], inline_words_.data(), size_t{args[5]} * 4);
        push({Kind::inline_words, args, nullptr, 0});
    }

    uint64_t wait_given(uint64_t n) {
        uint64_t given = given_.load(std::memory_order_acquire);
        if (given > n) return given;
        const auto from = std::chrono::steady_clock::now();
        do {
            for (unsigned i = 0; i < 16; ++i) {
                if ((given = given_.load(std::memory_order_acquire)) > n) {
                    if (timing) add(idle_ns, from);
                    return given;
                }
                cpu_relax();
            }
        } while (std::chrono::steady_clock::now() - from < kSpin);
        {
            std::unique_lock lock(mutex_);
            sleeping_.store(true);
            std::atomic_thread_fence(std::memory_order_seq_cst);  // (as kick's: sleeping_ before, given_ after)
            given_cv_.wait(lock, [&] { return (given = given_.load(std::memory_order_acquire)) > n; });
            sleeping_.store(false);
        }
        if (timing) add(idle_ns, from);
        return given;
    }
    // What the next items will read is asked for from memory while this one is done: the slot of one a few items on, written
    // by the other thread's core, and then what that draw's numbers name.
    void ask_ahead(uint64_t n, uint64_t given) const {
        constexpr uint64_t kFar = 5, kNear = 3;
        if (n + kFar < given) {
            const Item& item = items_[(n + kFar) % kItems];
            if (item.kind == Kind::draw) prefetch(&slots_[item.args[0]], 256);
        }
        if (n + kNear < given) {
            const Item& item = items_[(n + kNear) % kItems];
            if (item.kind == Kind::draw) {
                const Slot& slot = slots_[item.args[0]];
                prefetch(view_.memory + slot.own.fragment_address, 256);
                if (slot.own.constants_runs) prefetch(payload_.data() + slot.constants_at, 128);
            } else if (item.kind == Kind::inline_words) {
                prefetch(payload_.data() + item.args[6], 64);
            }
        }
    }
    static void prefetch(const void* from, size_t bytes) {
        const char* const at = static_cast<const char*>(from);
        for (size_t i = 0; i < bytes; i += 64) {
#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_X64)
            _mm_prefetch(at + i, _MM_HINT_T0);
#else
            __prefetch(at + i);
#endif
#else
            __builtin_prefetch(at + i);
#endif
        }
    }
    void draw(const Slot& slot) {
        Draw& d = drawn_;
        const float* const constants = d.vertex_constants;
        d.copy_from(slot.own);
        d.vertex_constants = constants;
        for (uint32_t i = 0; i < d.constants_runs; ++i) {
            const auto [first, end] = d.constants_changed[i];
            std::memcpy(constants_.data() + first, payload_.data() + (i == 0 ? slot.constants_at : slot.more_at[i - 1]), size_t{end - first} * 4);
        }
        if (slot.given & kState) static_cast<DrawState&>(d) = slot.state;
        if (slot.given & kFormats) static_cast<DrawFormats&>(d) = slot.formats;
        if (slot.units) {
            d.textures_version = slot.textures_version;
            uint32_t n = 0;
            for (uint32_t units = slot.units; units; units &= units - 1) d.textures[static_cast<size_t>(std::countr_zero(units))] = slot.textures[n++];
        }
        d.index_array = {}, d.kept_indices = nullptr;
        const bool timed = timing && ++drawn_count_ % kTimedDraws == 0;
        const auto from = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const bool drawn = read_draw(view_, d);
        if (timed) add(read_ns, from, kTimedDraws);
        if (drawn) renderer_draw(d);
    }
    void write_inline(const Args& args) {
        const auto [from, bytes, pitch, width, first, count, at, unused] = args;
        static_cast<void>(unused);
        if (first == 0) renderer_guest_written(from, bytes, "an inline transfer");
        uint8_t* const memory = const_cast<uint8_t*>(view_.memory) + from;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t big = std::byteswap(payload_[at + i]), index = first + i;
            std::memcpy(memory + size_t{index / width} * pitch + size_t{index % width} * 4, &big, 4);
        }
    }

    // The commands' thread's.
    Draw gathered_;                                                          // the draw as the methods left it
    uint64_t given_state_ = 0, given_formats_ = 0, given_textures_ = 0;  // the versions of it last handed on
    std::array<uint64_t, kDraws> slot_seq_{};  // the item each slot was last used for
    uint64_t draws_ = 0;
    uint64_t pushed_ = 0, known_done_ = 0;       // items handed on; done, as last looked at
    uint64_t last_report_ = 0;                   // the last report's item
    bool at_hold_ = false;                       // in wait_reports
    uint64_t payload_put_ = 0, payload_free_ = 0;  // words of the payload taken; free again
    Args inline_{0, 0, 0, 0, UINT32_MAX, 0};       // the transfer being gathered: inline_word's arguments, its first word's index, its words so far
    std::array<uint32_t, kInlineWords> inline_words_{};
    // The render thread's.
    GuestView view_;
    Draw drawn_;  // the draw as it was handed on, whole
    static constexpr uint32_t kTimedDraws = 8;  // (one draw in so many is timed as it is read, for all: read_ns)
    uint32_t drawn_count_ = 0;
    std::array<float, kConstantWords> constants_{};
    // Handed over.
    std::vector<Slot> slots_ = std::vector<Slot>(kDraws);
    std::vector<Item> items_ = std::vector<Item>(kItems);
    std::vector<uint32_t> payload_ = std::vector<uint32_t>(kPayload);
    // (Each on a line of its own: written by one thread as the other reads another.)
    [[maybe_unused]] std::array<char, 64> apart0_{};
    std::atomic<uint64_t> given_{0}, read_on_{0}, held_at_{0};
    [[maybe_unused]] std::array<char, 64> apart1_{};
    std::atomic<uint64_t> done_{0};
    [[maybe_unused]] std::array<char, 64> apart2_{};
    std::atomic<uint64_t> wanted_{UINT64_MAX};
    std::atomic<bool> sleeping_{false};
    std::mutex mutex_;
    std::condition_variable given_cv_, done_cv_;
};

}  // namespace rr7
