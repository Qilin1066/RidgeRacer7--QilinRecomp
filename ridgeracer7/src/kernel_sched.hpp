// The scheduler: which guest PPU threads may run guest code, and the order
// threads waiting on the system's objects are woken in.
//
// The PS3's PPU runs two hardware threads at once. Here every guest thread
// is a host thread, and the two hardware threads are two **core tokens**: a
// PPU thread runs guest code only while it holds one. A thread gives its
// token up whenever it blocks (a wait on a mutex, condition, semaphore,
// lightweight mutex or event queue, a sleep, a join, and the native calls
// that block: file reads and writes, a join of SPU work, ...), and takes one
// back as it wakes. Tokens are handed out by priority (lower numbers first,
// as on the console), the longest ready first among equals.
//
// A thread of better priority waiting for a token takes one from a running
// thread at that thread's next return from a call into the system (as the
// console would preempt it at once; not inside a handler that has called the
// game back, which may hold a lock of its own). One that outranks a thread holding a token runs at
// once, on a token lent until the next one is given back (one as good as the
// worst holder after kPatience, 250 us; one worse than every holder after 50 ms, or
// after 1 ms if it has never run): guest code between system calls can't be
// interrupted here, and a thread polling memory in a loop would otherwise
// hold its token for ever. That stands in for the console's preemption; it is
// counted and the first few are logged. A waiting thread doesn't poll to
// find out when it may borrow: it parks until that time (precisely, see
// Parker below), and is woken sooner only if the holders or a priority change
// make the time come sooner.
//
// The common case costs a compare-and-swap on one word: taking a token when
// one is free and nobody waits, giving one back when nobody waits. Only a
// thread that must wait, or that hands its token to a waiter, takes the
// scheduler's lock. The lock is never held while anything else is waited for,
// and no other lock is ever taken under it.
//
// RR7_FREE_THREADS=1 in the environment turns the tokens off: every guest
// thread then runs whenever the host lets it, as before the scheduler.
// The objects' waking orders stay as they are.
//
// Runtime code: no std::format.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#elif defined(_M_ARM64)
#include <intrin.h>
#endif

namespace rr7 {

inline constexpr int kCoreTokens = 2;

// Sets the scheduler up: how many tokens, whether they are used at all, and whether a token may be lent (tests; the
// machine leaves it to the first use, which reads RR7_FREE_THREADS). Only while no thread is scheduled.
void configure_scheduler(int tokens, bool free_threads, bool lend = true);
bool threads_run_freely();

// A guest thread the scheduler knows. Made by its creator (so that its priority can be changed before it starts), then
// bound to the host thread that runs it.
struct SchedThread;
SchedThread* new_sched_thread(uint32_t id, int32_t priority);
// The calling host thread is that guest thread from now on. It holds no token yet.
void bind_sched_thread(SchedThread* thread);
// The calling host thread's guest thread ends: its token (if it holds one) is given back and it is forgotten.
void end_sched_thread();

// Takes a token for the calling thread, waiting for one: no host lock may be held. Nothing for a thread that holds one
// already, or that is not a scheduled guest thread (the runtime's own host threads), or with free threads.
void take_core();
// Gives the calling thread's token back, if it holds one. Never waits: it may be called with a lock held.
void give_up_core();
bool holds_core();

// A call into the system returns: if a thread of better priority waits for a token, this one gives its own up to it
// and waits for another (cheap when none does: two loads).
void switch_point();
// sys_ppu_thread_yield: the token goes to a waiting thread of the same or better priority, if any, and this one waits
// for one again behind it.
void yield_core();

// A thread's priority (by guest id: it may be another thread), and the calling thread's (kHostPriority for a host
// thread of the runtime's).
void set_sched_priority(uint32_t id, int32_t priority);
inline constexpr int32_t kHostPriority = 0;
int32_t current_priority();

// How many times a thread ran on a lent token (see the top); the tokens free now (below 0 while some are lent), the
// threads waiting for one, and how many waits on objects have begun (for tests).
uint64_t lent_tokens();
// How many times a thread waiting for a token has woken (granted, lent, or only to look again), for tests.
uint64_t core_wakeups();
// How long the latest thread lent a token had to wait before it might borrow, by the holders when it was lent: zero (a
// holder was worse than it), the patience for equals (250 us) or the long one (50 ms); not what the host took to run it
// then (for tests: the scheduler's decision, which a busy host's timing can't blur).
std::chrono::microseconds last_lend_patience();
int32_t free_core_tokens();
uint32_t threads_waiting_for_core();
uint64_t waits_begun();

// What a guest thread inside a call is waiting for, for RR7_PROFILE's samples (kernel.cpp points t_wait_mark at the
// thread's record; null on other threads, where nothing is marked): so that a call's time blocked, or waiting for a
// core token, is told apart from the call's own work. The mark in place is put back as the wait ends.
enum class WaitMark : uint8_t { none, blocked, core };
extern thread_local std::atomic<uint8_t>* t_wait_mark;
class MarkWait {
public:
    explicit MarkWait(WaitMark mark) : at_(t_wait_mark) {
        if (!at_) return;
        was_ = at_->load(std::memory_order_relaxed);  // (only its own thread writes it)
        at_->store(static_cast<uint8_t>(mark), std::memory_order_relaxed);
    }
    MarkWait(const MarkWait&) = delete;
    MarkWait& operator=(const MarkWait&) = delete;
    ~MarkWait() {
        if (at_) at_->store(was_, std::memory_order_relaxed);
    }

private:
    std::atomic<uint8_t>* at_;
    uint8_t was_ = 0;
};

// RR7_PROFILE_HITCH's record of each wait that blocked, so that a hitch's waits can be told apart: guest ordering (a
// thread waiting while the one it waits for works) from the host's (a wake that comes late, a token not to be had). What
// was waited for (an object, a core token, a hold), whether its time ran out, who ended it (the guest thread that woke or
// granted it; 0: a thread of the runtime's, a lent token, or the time), and when it began, was woken and went on (the
// steady clock, ns; woken 0 when not known). The hook is null unless hitches are profiled: a wait then costs nothing more.
enum class WaitKind : uint8_t { object, core, hold };
struct WaitSpan {
    WaitKind kind = WaitKind::object;
    bool timed_out = false;
    uint32_t waker = 0;
    int64_t begun = 0, woken = 0, ended = 0;
};
using WaitHook = void (*)(const WaitSpan&);
void set_wait_hook(WaitHook hook);
extern std::atomic<WaitHook> g_wait_hook;
inline WaitHook wait_hook() { return g_wait_hook.load(std::memory_order_acquire); }
int64_t wait_clock_ns();

// A wait on a condition variable of the runtime's own (a join, a task's wait for its signal, a mailbox): marked for
// RR7_PROFILE's samples and recorded for RR7_PROFILE_HITCH as a wait on an object, as Waiter's are.
template <class Lock, class Ready>
void wait_marked(std::condition_variable& cv, Lock& lock, Ready&& ready) {
    if (ready()) return;
    const MarkWait mark(WaitMark::blocked);
    const WaitHook hook = wait_hook();
    const int64_t began = hook ? wait_clock_ns() : 0;
    cv.wait(lock, ready);
    if (hook) hook({WaitKind::object, false, 0, began, 0, wait_clock_ns()});
}

// A wait that may block: declared before the lock the wait is under, released (release()) just before waiting, so
// that a call that doesn't wait keeps its token; the token is taken back by the destructor, after the lock is gone.
class Blocking {
public:
    Blocking() = default;
    Blocking(const Blocking&) = delete;
    Blocking& operator=(const Blocking&) = delete;
    ~Blocking() {
        if (released_) take_core();
    }
    void release() {
        if (!released_ && holds_core()) {
            give_up_core();
            released_ = true;
        }
    }

private:
    bool released_ = false;
};

// For a native call that blocks from start to end (a file read, a join): the token is given up for its whole life.
// Declare it before any lock the call takes, so that the token is taken back after the lock is released.
class ScopedBlocking : public Blocking {
public:
    ScopedBlocking() { release(); }
};

// ---- the order the system wakes waiters in ----

// SYS_SYNC_FIFO (1), SYS_SYNC_PRIORITY (2), SYS_SYNC_PRIORITY_INHERIT (3: woken by priority; *the inheritance itself is
// not modelled*), SYS_SYNC_RETRY (4, a lightweight mutex's: woken first come first, *a stated reading*).
enum class WakeOrder : uint8_t { Fifo, Priority };
inline constexpr uint32_t kSyncFifo = 1, kSyncPriority = 2, kSyncPriorityInherit = 3, kSyncRetry = 4;
// The order for a protocol, or false if it is none of those.
bool wake_order(uint32_t protocol, WakeOrder& order);

class Parker;

// Those a call has woken, told so once the call has let go of the object's lock: declared before that lock, so that it is
// destroyed after it. (Telling one is a call of the host's, a microsecond or more, and the one told may take the host's
// core from the teller at once: with the lock held, every other thread at the object then waited for both.) Not for a call
// that goes on to wait itself.
class Wakes {
public:
    Wakes() = default;
    Wakes(const Wakes&) = delete;
    Wakes& operator=(const Wakes&) = delete;
    ~Wakes() { tell(); }
    void add(Parker* parker) {
        if (count_ == parkers_.size()) tell();
        parkers_[count_++] = parker;
    }

private:
    void tell();  // (in the order they were woken)
    std::array<Parker*, 8> parkers_{};
    std::size_t count_ = 0;
};

// A thread waiting on an object, on its own stack. It joins the object's queue and begins to wait under the object's lock,
// and whoever wakes it does so under that lock; but it goes on without the lock, everything it is given being in it
// already. (It parks on a Parker of its thread's, which is never freed: the waker may still be telling it when the waiter
// has gone on, and its stack with it.)
struct Waiter {
    uint32_t thread = 0;                     // the guest thread waiting (the caller sets it)
    int32_t priority = current_priority();  // the waiting thread's, as it began to wait
    std::atomic<bool> woken{false};         // set last: what follows is the waiter's from then on
    uint64_t status = 0;    // what the waker says (0, or the system's code for "cancelled")
    uint64_t data[4] = {};  // what it hands over (an event; a recursion count)
    uint32_t waker = 0;     // who woke it, and when (only while RR7_PROFILE_HITCH records waits: WaitSpan)
    int64_t woken_at = 0;

    // Waits, letting go of `lock`, until woken, or for `timeout` microseconds if that isn't 0. True if woken: `lock` is then
    // not held (unless it was woken before it began to wait). False if the time ran out first: `lock` is held again, and
    // it is still in whatever queue it was in.
    bool wait(std::unique_lock<std::mutex>& lock, uint64_t timeout);
    // Under the object's lock. It is told at once, or by `wakes` later.
    void wake(Wakes* wakes = nullptr);

private:
    friend class WaitQueue;
    void stamp_wake();
    Parker* parker_ = nullptr;  // where it waits, once it does
    // Waiters already live on the guest thread's host stack, so linking one does not allocate.
    Waiter* next_ = nullptr;
};

class WaitQueue {
public:
    explicit WaitQueue(WakeOrder order = WakeOrder::Fifo) : order_(order) {}
    WaitQueue(const WaitQueue&) = delete;
    WaitQueue& operator=(const WaitQueue&) = delete;
    WakeOrder order() const { return order_; }
    void set_order(WakeOrder order) { order_ = order; }
    // `w` joins the queue, last of those waiting (not yet woken).
    void push(Waiter& w);
    // The next to wake (by the queue's order), taken off the queue; null if none waits.
    Waiter* pop();
    // Takes `w` off the queue (a wait that timed out); false if it isn't on it.
    bool remove(Waiter& w);
    bool empty() const { return first_ == nullptr; }
    size_t size() const { return size_; }

private:
    void unlink(Waiter* previous, Waiter& waiter);
    Waiter* first_ = nullptr;
    Waiter* last_ = nullptr;
    size_t size_ = 0;
    WakeOrder order_;
};

// ---- waiting without spinning ----
//
// A busy wait takes a core the game needs (a Raspberry Pi has four, against the console's two PPU threads, six SPUs and
// the RSX), and the host's plain timed waits are coarse: on Windows a sleep or a condition variable's timeout is whole
// milliseconds (15.6 ms unless the timer's resolution is raised, as SDL raises it to 1 ms). What follows waits precisely
// and is woken by whoever changes what is waited for.

// What a core does while spinning: tells the core so, freeing its other hardware thread and its power. On ARM an
// instruction barrier: its yield hint does nothing on the cores there are (Cortex-A, Apple's), so a spin ran, and drew
// power, at full speed; the barrier holds the core for some tens of cycles, as x86's pause does. (Rust's spin_loop and
// others' came to the same.)
inline void cpu_relax() {
#if defined(_M_X64) || defined(__x86_64__)
    _mm_pause();
#elif defined(_M_ARM64)
    __isb(_ARM64_BARRIER_SY);
#elif defined(__aarch64__)
    __asm__ __volatile__("isb");
#endif
}

// How late past its due time a timed wait of the host's wakes, and so how long before the end of a precise wait the timer
// is left for yields: about half a millisecond on Windows (a high-resolution waitable timer: plain sleeps there are 1 to
// 15.6 ms), tens of microseconds on Linux (the calling thread's timer slack is made 1 ns) and macOS. Measured at the first
// use by nine short sleeps, then kept up to date by the precise waits' own timed waits (TimerFloorEstimate), so that a
// start-up on a busy host (whose sleeps were measured at 82 to 178 ms) costs a few frames of extra yields, not a session of
// waits that only yield.
std::chrono::nanoseconds timer_floor();

// How timer_floor() is reckoned, apart from the clock (the tests give it made-up measures). Each measure is how late a
// timed wait woke past its due time. The floor is the upper quartile of the latest kWindow measures, an eighth more for
// the timer's jitter: a few waits run late by a busy host move it not at all, and when many are it rises only for as long
// as they keep coming. It is never below kLeast nor above `ceiling` (the most a working timer of the host's can be late:
// a floor above a frame's wait would make every frame's wait yields, and the waits that would correct it never come).
class TimerFloorEstimate {
public:
    static constexpr std::size_t kWindow = 16;
    static constexpr std::chrono::nanoseconds kLeast{20'000};
    explicit TimerFloorEstimate(std::chrono::nanoseconds ceiling) : ceiling_(ceiling) {}
    void add(std::chrono::nanoseconds late);
    std::chrono::nanoseconds floor() const;  // (the ceiling until a measure is added)
    std::chrono::nanoseconds ceiling() const { return ceiling_; }

private:
    std::array<std::chrono::nanoseconds, kWindow> late_{};
    std::size_t count_ = 0, next_ = 0;
    std::chrono::nanoseconds ceiling_;
};

// Sleeps until `when`, to within a few microseconds: the host's timer for the part of the wait above timer_floor(), then
// a few microseconds' spin and the host core yielded in a loop to the end (so a 30 us sleep is 30 us, not the timer's half
// millisecond; the yields give the core to any other thread that wants it). Long sleeps cost a wake-up or two.
void sleep_until_precisely(std::chrono::steady_clock::time_point when);
// The first part of that: the host's timer alone, until less than timer_floor() is left (never past `when`, but for a
// timer later than its floor).
void sleep_until_nearly(std::chrono::steady_clock::time_point when);
// As sleep_until_precisely, for the few threads that keep the game's clock (the vertical blank's and the RSX's, a raised
// thread each: raise_frame_thread): the last stretch, 0.6 ms at most, is waited out without yielding. A yield
// on Windows hands the core to any thread that is ready, however low, for as long as that one's turn lasts: with every
// core taken one such wait in twenty ended 1.1 to 4.3 ms late or more, and 0.2 ms without yields. (On a computer with a core
// to spare a yield comes back at once, and the two cost the same.)
void sleep_until_on_time(std::chrono::steady_clock::time_point when);
// How many times precise sleeps and doorbells have yielded the host core (tests: what the short waits cost).
uint64_t host_yields();
// Yields the host core once (counted).
void yield_host();
// One turn of a wait that looks again and again: the host core yielded, then up to about two microseconds in which it
// rests (cpu_relax), looking at the clock and at `ready` each time round. Yielding without a rest called the system some
// 4,000 times a millisecond, the core never idle; a thread that wants the core now waits two microseconds longer for it at
// most, and a change is seen as soon as before.
template <class Ready>
void yield_and_rest(std::chrono::steady_clock::time_point until, Ready&& ready) {
    yield_host();
    const auto now = std::chrono::steady_clock::now();
    const auto end = until - now < std::chrono::microseconds(2) ? until : now + std::chrono::microseconds(2);
    do {
        if (ready()) return;
        for (int i = 0; i < 4; ++i) cpu_relax();
    } while (std::chrono::steady_clock::now() < end);
}
// At start-up: the process above the machine's other programs (Windows: ABOVE_NORMAL_PRIORITY_CLASS), so that a busy
// machine doesn't leave the game's threads waiting for a core (a yielded thread, as the precise waits' last stretch
// yields, could wait its turn for seconds behind other programs; Grabbed by the Ghoulies' worst frame under background
// load went from 1.6 s to 0.15 s so). RR7_PRIORITY=normal leaves it normal. Elsewhere nothing: raising it needs privileges.
void run_above_background();
// On the thread that calls it: that thread above the game's own (Windows: THREAD_PRIORITY_ABOVE_NORMAL), for the threads
// each frame waits on, which mostly wait themselves (the RSX's, its vertex workers', the vertical blank's): when their
// wait ends they take a core from the game's busy threads and the machine's other programs at once, as the sister recomps'
// render threads do. Linux and Android: a nice value of -8, or as near it as the limits allow; macOS and iOS: user-interactive.
// RR7_PRIORITY=normal leaves them as they are. `name` is for the log.
void raise_frame_thread(const char* name);
// Before the stop over a thread that hasn't gone on from a hold (Hold::stuck): what says in the log where the others are.
void set_stuck_report(void (*say)());

// One thread's wait that others can end early, timed as precisely as sleep_until_precisely. A wake given while nobody
// waits ends the next wait at once (it is not lost). One thread parks on it at a time. The wake is a word: waking one that
// isn't parked, and looking whether a wake has come, are an atomic exchange and a load with no call into the host, which is
// only for a thread that sleeps (a futex on Linux; on Windows a wait on the word, or an event and a timer if it is timed).
class Parker {
public:
    Parker();
    ~Parker();
    Parker(const Parker&) = delete;
    Parker& operator=(const Parker&) = delete;
    // Waits until unpark() or `when` (time_point::max(): for ever). False if the time ran out first.
    bool park_until(std::chrono::steady_clock::time_point when);
    // The same, ending on time to within microseconds as sleep_until_precisely does: parked until timer_floor() before
    // `when`, then looking for a wake between a short spin and yields of the host core.
    bool park_until_precisely(std::chrono::steady_clock::time_point when);
    void unpark();

private:
    bool take_wake();  // (a wake that has come, taken)
    static constexpr int32_t kNone = 0, kWoken = 1, kParked = 2, kParkedOnWord = 3;
    std::atomic<int32_t> state_{kNone};
#if defined(_WIN32)
    void* event_;
#elif !defined(__linux__)
    std::mutex mutex_;
    std::condition_variable cv_;
#endif
};

// How a Doorbell's waiter waits: it spins for `spin` from the start of the wait, then yields the host core in a loop
// until `yielding` from the start (looking each time: what it waits for is seen within microseconds, and the core goes
// to any thread that wants it), then parks `park` at a time; a ring ends a park at once. (The yields and timeouts are for
// what changes without ringing, the game's own stores: a doorbell every change rings yields not at all and parks long.)
// With `brief`, the waiter parks that long at a time instead of yielding, until `yielding`: for a change that is nearly
// always rung for soon after it is made. (A yield may give the core away for milliseconds, and a ring can't end it.)
struct WaitPlan {
    std::chrono::microseconds spin{20}, yielding{2000}, park{1000}, brief{0};
};

// What one thread waits for, which others change and ring for. Ringing costs a fence and a load when nobody waits.
class Doorbell {
public:
    using Clock = std::chrono::steady_clock;
    // Waits until ready() (asked after every wake: it reads what the ringers change), or `until`; true if ready. `since`
    // is when the wait began (a wait taken up again for the same thing passes the same). One waiter at a time.
    template <class Ready>
    bool wait(Ready&& ready, Clock::time_point since, Clock::time_point until = Clock::time_point::max(), const WaitPlan& plan = {}) {
        for (auto now = Clock::now(); now - since < plan.spin; now = Clock::now()) {
            if (ready()) return true;
            if (now >= until) return false;
            cpu_relax();
        }
        const bool yields = plan.brief == plan.brief.zero();
        for (auto now = Clock::now(); yields && now - since < plan.yielding; now = Clock::now()) {
            if (ready()) return true;
            if (now >= until) return false;
            yield_and_rest(until, ready);
        }
        begin();
        bool came = ready();
        while (!came) {
            const auto now = Clock::now();
            if (now >= until) break;
            const auto most = !yields && now - since < plan.yielding ? plan.brief : plan.park;
            park(until - now < most ? until : now + most);
            came = ready();
        }
        waiting_.store(false, std::memory_order_release);
        return came;
    }
    // Sleeps until `when`, on time, for a thread whose work then waits for another's, which rings here as it is done.
    // If that one waits for the same time (`followed`, asked just before it), this one stays asleep until its ring: the two
    // no longer both yield their way to `when`, and this one no longer yields through the other's work. Until ready(), or
    // `until`; `when` is never cut short. What it returns: whether it followed, and whether ready() came.
    struct Behind {
        bool followed = false, came = false;
    };
    template <class Followed, class Ready>
    Behind sleep_behind(Followed&& followed, Ready&& ready, Clock::time_point when, Clock::time_point until) {
        sleep_until_nearly(when);
        Behind result{.followed = followed(), .came = false};
        if (result.followed) {
            constexpr WaitPlan kAsleep{.spin = std::chrono::microseconds(0), .yielding = std::chrono::microseconds(0), .park = std::chrono::hours(1)};
            result.came = wait(ready, Clock::now(), until, kAsleep);
        }
        sleep_until_on_time(when);  // (followed: past already)
        return result;
    }
    // What the waiter waits for may have come: it looks again.
    void ring() {
        std::atomic_thread_fence(std::memory_order_seq_cst);  // (the change before, the look at waiting_ after)
        if (waiting_.load(std::memory_order_relaxed)) {
            rings_.fetch_add(1, std::memory_order_relaxed);
            parker_.unpark();
        }
    }
    bool waited_on() const { return waiting_.load(std::memory_order_relaxed); }
    // How many times its waiters have woken (rung or timed out), and been rung while waiting (for tests).
    uint64_t wakeups() const { return wakeups_.load(std::memory_order_relaxed); }
    uint64_t rings() const { return rings_.load(std::memory_order_relaxed); }

private:
    void begin();  // a waiter parks from now on (a second at once stops the game)
    void park(Clock::time_point when);

    Parker parker_;
    std::atomic<bool> waiting_{false};
    std::atomic<uint64_t> wakeups_{0}, rings_{0};
};

// Sleeps until `until` as a poll of the game's does between two looks at a word the RSX writes (its back-end label, its
// reference), but no longer than until ready(): a sleep of 5 ms begun just before the label was written cost the frame two
// or three blanks. Woken by each Hold's thread as it has gone on from a report, never before that: the game may act on the
// word at once. One poll at a time is woken (the game has one); another just sleeps.
class ReportPoll {
public:
    static void done();  // (a Hold's: a report made and gone on from)
    template <class Ready>
    static void sleep(Ready&& ready, std::chrono::steady_clock::time_point until) {
        if (taken_.exchange(true, std::memory_order_acquire)) return sleep_until_precisely(until);
        // (Every change rings: no spinning or yielding, one park to the end.)
        constexpr WaitPlan kPlan{.spin = std::chrono::microseconds(0), .yielding = std::chrono::microseconds(0), .park = std::chrono::hours(1)};
        bell_.wait(ready, std::chrono::steady_clock::now(), until, kPlan);
        taken_.store(false, std::memory_order_release);
    }

private:
    static Doorbell bell_;
    static std::atomic<bool> taken_;
};

// A hold: one thread (the RSX's) waits at a point in a stream until another (the game's) lets it go by a plain store to a
// word, and the other may then write over what the held thread has still to read (the game reuses a command buffer once
// the RSX is let go from the semaphore at its end). Likewise a report: the held thread writes a word (a label) the other
// acts on at once, perhaps by writing over the commands just after it. A console's RSX goes on within microseconds; a
// host thread may not run for milliseconds, and then reads words already written over. So the order is made: a thread
// that calls into the system while a hold is let go (or a report made) and the held thread hasn't gone on from it waits
// until it has. Going on: the held thread has read the next step (a command's header) and it is no hold, or waits for
// something else, or blocks in a later hold not let go. One held thread (begin, report, gone_on, blocked); any number of
// others (catch_up).
class Hold {
public:
    // The held thread: a hold begins, let go once the word at `address` is `value` (with `equal`) or isn't (without).
    void begin(uint32_t address, uint32_t value, bool equal) { start(address, value, equal, false); }
    // The held thread has written a word the others may act on at once.
    void report() { start(0, 0, false, true); }
    // The held thread has read a step that is no hold, or waits for something other than a hold: it has gone on from
    // every one before. Two loads when none is outstanding.
    void gone_on() { set_gone(begun_.load(std::memory_order_relaxed)); }
    // The held thread blocks in its newest hold, not yet let go: it has gone on from every one before that.
    void blocked() { set_gone(begun_.load(std::memory_order_relaxed) - 1); }
    // Any other thread: while a hold is outstanding and let go now (`word(address)` as wanted), or a report is outstanding,
    // `wake()` and wait until the held thread has gone on from it. True if it waited. Two loads when none is outstanding.
    template <class Word, class Wake>
    bool catch_up(Word&& word, Wake&& wake) {
        if (gone_.load(std::memory_order_acquire) >= begun_.load(std::memory_order_acquire)) return false;
        bool waited = false;
        std::unique_lock lock(mutex_);  // (the hold's word, as the held thread began it)
        for (;;) {
            const uint64_t hold = begun_.load(std::memory_order_relaxed);
            if (gone_.load(std::memory_order_acquire) >= hold) return waited;
            if (!report_ && (word(address_) == value_) != equal_) return waited;
            wake();
            const auto since = std::chrono::steady_clock::now();
            const WaitHook hook = wait_hook();
            const int64_t began = hook ? wait_clock_ns() : 0;
            {
                const MarkWait mark(WaitMark::blocked);
                while (gone_.load(std::memory_order_acquire) < hold && begun_.load(std::memory_order_relaxed) == hold) {
                    cv_.wait_for(lock, std::chrono::milliseconds(100));
                    if (std::chrono::steady_clock::now() - since > stuck_after) stuck();
                }
            }
            if (hook) hook({WaitKind::hold, false, 0, began, 0, wait_clock_ns()});
            if (!waited) caught_up_.fetch_add(1, std::memory_order_relaxed);
            waited = true;  // (and a later hold, begun meanwhile, looked at in turn)
        }
    }
    // (Tests shorten it.)
    static inline std::chrono::milliseconds stuck_after{30'000};
    // How many times catch_up has waited (for tests and reports).
    uint64_t caught_up() const { return caught_up_.load(std::memory_order_relaxed); }

private:
    void start(uint32_t address, uint32_t value, bool equal, bool report) {
        {
            const std::lock_guard lock(mutex_);
            address_ = address, value_ = value, equal_ = equal, report_ = report;
            begun_.store(begun_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        }
        cv_.notify_all();  // (a catch_up waiting for the last one: this one is now the one to look at)
    }
    void set_gone(uint64_t done) {
        if (gone_.load(std::memory_order_relaxed) >= done) return;
        gone_.store(done, std::memory_order_release);
        notify();
        ReportPoll::done();
    }
    void notify() {
        { const std::lock_guard lock(mutex_); }  // (a catch_up between its look and its wait sees the store, or is woken)
        cv_.notify_all();
    }
    [[noreturn]] void stuck() const;  // stops the game: a hold let go (or a report made) and not gone on from in 30 s

    std::atomic<uint64_t> begun_{0}, gone_{0}, caught_up_{0};
    uint32_t address_ = 0, value_ = 0;  // the newest hold's word (with mutex_)
    bool equal_ = false, report_ = false;
    std::mutex mutex_;
    std::condition_variable cv_;
};

}  // namespace rr7
