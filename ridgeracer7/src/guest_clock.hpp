// The guest's clock (machine.cpp's time base and system time), in nanoseconds from the host's:
// the host's steady clock less the time the game didn't run.
//
// What is left out is a stretch no thread of ours saw: the PC asleep (Windows'
// steady clock counts on through sleep), the process stopped in a debugger or
// starved by the system. The runtime reads the clock at least once a second
// (clock_beat), so when one read follows the last by more than kGap, nothing
// ran in between: the clock carries on from the last read instead, as if the
// host had paused it. Without that the game's own clock leapt by hours, and a
// race timing itself by it saw one enormous frame. Shorter stalls (a long disc
// read, a hitch) stay in the clock as they would on the console. (freeze and
// thaw stop it altogether: this game's menu doesn't, see pause.hpp.)
//
// Most reads stay lock-free. The clock publishes a sample at most once a
// millisecond during normal running. Publication shares a lock with pause
// and gap transitions so a reader cannot publish against an obsolete offset.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace rr7 {

class GuestClock {
public:
    static constexpr int64_t kNote = 1'000'000;      // 1 ms: how stale seen_ may be
    static constexpr int64_t kGap = 2'000'000'000;   // 2 s with no read: the host stopped

    // Called (outside any lock of ours) with each gap left out, in ns.
    void (*on_gap)(int64_t gap_ns) = nullptr;

    template <class Now>
    int64_t read(Now now) {
        if (const int64_t f = frozen_.load(std::memory_order_acquire); f >= 0) return f;
        const int64_t offset = offset_.load(std::memory_order_acquire);
        const int64_t host_ns = now();
        const int64_t guest_ns = host_ns - offset;
        const int64_t seen = seen_.load(std::memory_order_relaxed);
        if (guest_ns - seen < kNote) {
            if (const int64_t f = frozen_.load(std::memory_order_acquire); f >= 0) return f;
            if (offset == offset_.load(std::memory_order_acquire)) return std::max(guest_ns, seen);
        }
        return refresh(host_ns);
    }
    int64_t read_at(int64_t host_ns) { return read([host_ns] { return host_ns; }); }  // (tests)

    // The menu's pause: the clock stands at its reading until thaw. Only the
    // caller that froze it thaws it (freeze returns whether it did).
    bool freeze(int64_t host_ns) {
        int64_t gap = 0;
        {
            const std::lock_guard l(lock_);
            if (frozen_.load(std::memory_order_relaxed) >= 0) return false;
            frozen_.store(advance_locked(host_ns, gap), std::memory_order_release);
        }
        if (gap && on_gap) on_gap(gap);
        return true;
    }
    void thaw(int64_t host_ns) {
        const std::lock_guard l(lock_);
        const int64_t f = frozen_.load(std::memory_order_relaxed);
        if (f < 0) return;
        offset_.store(host_ns - f, std::memory_order_release);  // on from where it stood
        frozen_.store(-1, std::memory_order_release);           // (after the offset: a reader that sees -1 sees it)
    }

    // A guest reading as the host's clock (for waits on the host's side).
    int64_t host_at(int64_t guest_ns) const { return guest_ns + offset_.load(std::memory_order_acquire); }
    int64_t left_out_ns() const { return left_out_.load(std::memory_order_relaxed); }

private:
    int64_t refresh(int64_t host_ns) {
        int64_t gap = 0, guest_ns;
        {
            const std::lock_guard l(lock_);
            if (const int64_t f = frozen_.load(std::memory_order_relaxed); f >= 0) return f;
            guest_ns = advance_locked(host_ns, gap);
        }
        if (gap && on_gap) on_gap(gap);
        return guest_ns;
    }

    int64_t advance_locked(int64_t host_ns, int64_t& gap) {
        const int64_t seen = seen_.load(std::memory_order_relaxed);
        int64_t guest_ns = std::max(host_ns - offset_.load(std::memory_order_relaxed), seen);
        // The first reading has no reading before it to have a gap after: a start-up of more than
        // kGap before the game first looked at its clock (a slow disc, shaders compiling) was
        // announced as the PC asleep, and left out of the clock.
        const bool first = !started_;
        started_ = true;
        if (!first && guest_ns - seen >= kGap) {
            const int64_t restart = seen + 2 * kNote;
            gap = guest_ns - restart;
            offset_.store(host_ns - restart, std::memory_order_release);
            left_out_.fetch_add(gap, std::memory_order_relaxed);
            guest_ns = restart;
        }
        if (guest_ns > seen) seen_.store(guest_ns, std::memory_order_relaxed);
        return guest_ns;
    }

    std::atomic<int64_t> offset_{0};    // the host's reading less the guest's
    std::atomic<int64_t> frozen_{-1};   // the guest's reading while paused, else -1
    std::atomic<int64_t> seen_{0};      // the newest reading handed out, to within kNote
    std::atomic<int64_t> left_out_{0};  // the gaps left out so far
    bool started_ = false;              // read at least once (under lock_)
    std::mutex lock_;                   // publishing samples and clock transitions
};

}  // namespace rr7
