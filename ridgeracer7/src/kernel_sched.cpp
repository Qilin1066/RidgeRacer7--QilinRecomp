// The scheduler (kernel_sched.hpp says how it works).
#include "kernel_sched.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "disturb.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread_name.hpp"
#include "trace.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/thread_switch.h>
#include <pthread.h>
#elif defined(__linux__)
#include <cerrno>
#include <linux/futex.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace rr7 {

thread_local std::atomic<uint8_t>* t_wait_mark = nullptr;
std::atomic<WaitHook> g_wait_hook{nullptr};

uint32_t current_thread();  // (kernel.cpp's: the calling thread's guest id, 0 on the runtime's own threads)

void set_wait_hook(WaitHook hook) { g_wait_hook.store(hook, std::memory_order_release); }
int64_t wait_clock_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace {

// The parkers threads wait on, given back as the threads end and kept for others, never freed: one woken may go on, and
// end, before its waker has finished telling it. (What such a waker then tells is the parker's next owner, who looks
// whether what it waits for has come and parks again, as after any wake.)
class Parkers {
public:
    Parker* take() {
        {
            const std::lock_guard lock(mutex_);
            if (!spare_.empty()) {
                Parker* const parker = spare_.back();
                spare_.pop_back();
                return parker;
            }
        }
        return new Parker;
    }
    void give(Parker* parker) {
        const std::lock_guard lock(mutex_);
        spare_.push_back(parker);
    }

private:
    std::mutex mutex_;
    std::vector<Parker*> spare_;
};
Parkers& parkers() {
    static Parkers* const all = new Parkers;  // (never destroyed: detached threads may end after the program's statics)
    return *all;
}
struct LeasedParker {
    Parker* const parker = parkers().take();
    LeasedParker() = default;
    LeasedParker(const LeasedParker&) = delete;
    LeasedParker& operator=(const LeasedParker&) = delete;
    ~LeasedParker() { parkers().give(parker); }
};

}  // namespace

struct SchedThread {
    uint32_t id = 0;
    std::atomic<int32_t> priority{0};  // changed by any thread, under g_mutex; read by its own without it
    // Written by its own thread, and by the one that grants it a token (under g_mutex, while it waits for one); read by
    // the lender's scan, under g_mutex.
    std::atomic<bool> holding{false};
    std::atomic<bool> granted{false};  // set under g_mutex; read by its own thread without it: it then goes on at once
    bool queued = false;               // under g_mutex
    bool fresh = true;                 // it has held no token yet (changed by its own thread, never while it is queued; read under g_mutex while it is)
    int64_t seq = 0;                       // its place among equals while queued
    std::chrono::steady_clock::time_point since;  // queued since
    // When it wakes to look at lending again if not given a token before (under g_mutex): the earliest it may borrow.
    std::chrono::steady_clock::time_point wake_at = std::chrono::steady_clock::time_point::max();
    uint32_t granted_by = 0;  // who gave it its token, and when (under g_mutex; only while waits are recorded)
    int64_t granted_at = 0;
    LeasedParker lease;
    Parker& parker = *lease.parker;
};

namespace {

// How long a thread waits for a token before it runs on a lent one: when a thread holding one is worse than it, not at
// all (the console would have preempted that thread at once); when the worst holder is as good as it, kPatience (the
// console would have shared its time with them); when every holder is better, kLongPatience (something holds a token
// that should have given it up).
constexpr auto kPatience = std::chrono::microseconds(250);  // (the game's sound thread, priority 0, has 5.33 ms a block)
constexpr auto kLongPatience = std::chrono::milliseconds(50);
// A thread that has not run yet: on the console one of the two hardware threads is soon free for it, and the game counts on that.
// (Its install starts two threads of the worst priority and looks a frame later whether they run: if not, it takes them for
// finished and waits for their end, the picture standing still for the whole install.)
constexpr auto kFirstPatience = std::chrono::milliseconds(1);
constexpr uint64_t kLentLogged = 8;  // the first so many lent tokens are logged

// The tokens free (negative while some are lent) and the threads waiting for one, in one word, so that both are seen
// and changed together. Waiting threads > 0 means none is free: a token given back then goes straight to one.
// (What follows is on cache lines of its own by who touches it: the word at every token taken and given back; what the lock
// guards; what every thread reads at each return from the system; and the counts.)
alignas(64) std::atomic<uint64_t> g_state{0};
constexpr uint64_t pack(int32_t free, uint32_t waiting) { return uint64_t{waiting} << 32 | static_cast<uint32_t>(free); }
constexpr int32_t free_of(uint64_t s) { return static_cast<int32_t>(static_cast<uint32_t>(s)); }
constexpr uint32_t waiting_of(uint64_t s) { return static_cast<uint32_t>(s >> 32); }

alignas(64) std::mutex g_mutex;              // guards what follows, and every thread's granted, queued and seq
std::vector<SchedThread*> g_ready;           // waiting for a token
std::vector<SchedThread*> g_threads;        // every scheduled thread, sorted by id
int64_t g_back_seq = 0, g_front_seq = 0;     // places: a new waiter's (last among equals), a preempted one's (first)
SchedThread* g_best_ready = nullptr;  // the first waiter by priority and order, under g_mutex
alignas(64) std::atomic<int32_t> g_best_waiting{INT32_MAX};  // the best priority in g_ready (INT32_MAX: none), read without the lock
std::atomic<bool> g_free{false};
std::atomic<bool> g_configured{false};
bool g_lend = true;  // (under g_mutex)
alignas(64) std::atomic<uint64_t> g_lent{0}, g_waits{0}, g_wakeups{0};
std::atomic<int64_t> g_lend_patience_us{-1};  // (last_lend_patience)
thread_local SchedThread* t_self = nullptr;

auto thread_position(uint32_t id) {
    return std::ranges::lower_bound(g_threads, id, {}, &SchedThread::id);
}

void configure_locked(int tokens, bool free_threads, bool lend) {
    g_lend = lend;
    g_state.store(pack(tokens, 0));
    g_free.store(free_threads);
    g_configured.store(true, std::memory_order_release);
}

void configure_from_environment() {
    if (g_configured.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(g_mutex);
    if (g_configured.load()) return;
    const char* const text = std::getenv("RR7_FREE_THREADS");
    const bool free_threads = text && *text && *text != '0';
    configure_locked(kCoreTokens, free_threads, true);
    if (free_threads) qilin::rt::log("(scheduler) RR7_FREE_THREADS: every guest thread runs freely");
    else qilin::rt::log("(scheduler) %d core tokens, by priority", kCoreTokens);
}

bool before(const SchedThread* a, const SchedThread* b) {
    const int32_t pa = a->priority.load(std::memory_order_relaxed), pb = b->priority.load(std::memory_order_relaxed);
    return pa != pb ? pa < pb : a->seq < b->seq;
}

void note_best(SchedThread* thread) {
    g_best_ready = thread;
    g_best_waiting.store(thread ? thread->priority.load(std::memory_order_relaxed) : INT32_MAX, std::memory_order_relaxed);
}

void refresh_best() {
    const auto best = std::ranges::min_element(g_ready, before);
    note_best(best == g_ready.end() ? nullptr : *best);
}

void enqueue(SchedThread* t) {
    t->queued = true;
    t->since = std::chrono::steady_clock::now();
    g_ready.push_back(t);
    if (!g_best_ready || before(t, g_best_ready)) note_best(t);
}
void dequeue(SchedThread* t) {
    const auto entry = std::ranges::find(g_ready, t);
    if (entry == g_ready.end()) qilin::rt::fatal("scheduler thread %08x has no ready entry", t->id);
    g_ready.erase(entry);
    t->queued = false;
    if (t == g_best_ready) refresh_best();
}

// `t` has a token from here on: counted among the holders at once, and free to go on without the lock as soon as it sees
// so. Returns the parker the caller wakes once it has let go of the lock (a thread woken under it woke only to wait again,
// for the lock).
Parker* grant(SchedThread* t) {
    dequeue(t);
    t->holding.store(true, std::memory_order_relaxed);
    if (wait_hook()) t->granted_by = t_self ? t_self->id : 0, t->granted_at = wait_clock_ns();
    Parker* const parker = &t->parker;
    t->granted.store(true, std::memory_order_release);
    return parker;
}

// The worst priority among the threads holding a token (INT32_MIN if none holds one). Under g_mutex.
int32_t worst_holder() {
    int32_t worst = INT32_MIN;
    for (const SchedThread* other : g_threads)
        if (other->holding.load(std::memory_order_relaxed)) worst = std::max(worst, other->priority.load(std::memory_order_relaxed));
    return worst;
}

// When `t` may run on a lent token, given the worst holder's priority. Under g_mutex.
std::chrono::steady_clock::time_point borrow_time(const SchedThread* t, int32_t worst) {
    const int32_t mine = t->priority.load(std::memory_order_relaxed);
    if (worst > mine) return t->since;  // (at once: the console would have preempted that holder)
    if (worst == mine) return t->since + kPatience;
    return t->since + (t->fresh ? std::chrono::steady_clock::duration(kFirstPatience) : kLongPatience);
}

std::chrono::steady_clock::time_point borrow_time(const SchedThread* t) {
    return g_lend ? borrow_time(t, worst_holder()) : std::chrono::steady_clock::time_point::max();
}

// The holders or a priority have changed: a waiting thread that may now borrow sooner than it is waiting to is woken to
// look again. (Nothing else changes when a thread may borrow but time: the waiters wake for that by themselves, so none
// polls.) Under g_mutex.
void hurry_waiters() {
    if (!g_lend || g_ready.empty()) return;
    const int32_t worst = worst_holder();
    for (SchedThread* const other : g_ready)
        if (borrow_time(other, worst) < other->wake_at) other->parker.unpark();
}

// Waits, queued, until `t` is given a token (or lent one). Called with g_mutex held, returns without it; `tell` is woken as
// soon as the lock is let go. RR7_TRACE has the wait and how it ended.
void wait_for_grant(std::unique_lock<std::mutex>& lock, SchedThread* t, Parker* tell = nullptr) {
    trace::note(trace::Kind::TokenWait);
    const MarkWait mark(WaitMark::core);
    const WaitHook hook = wait_hook();
    const int64_t began = hook ? wait_clock_ns() : 0;
    bool parked = false;
    uint16_t lent_one = 0;
    const auto let_go = [&] {
        lock.unlock();
        if (tell) std::exchange(tell, nullptr)->unpark();
    };
    while (!t->granted.load(std::memory_order_acquire)) {
        if (!lock.owns_lock()) {
            lock.lock();
            if (t->granted.load(std::memory_order_relaxed)) break;
        }
        // (Asked before waiting at all, so that a thread outranking a holder runs at once, and again after each wait: it
        // wakes when given a token, when it may borrow one, and when hurry_waiters says that time has come sooner.)
        const auto now = std::chrono::steady_clock::now();
        const auto when = borrow_time(t);
        if (when > now) {
            t->wake_at = when;
            let_go();
            t->parker.park_until_precisely(when);  // (on time: the sound thread borrows at kPatience every 5.33 ms block)
            parked = true;
            g_wakeups.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const auto waited = now - t->since;
        g_lend_patience_us.store(std::chrono::duration_cast<std::chrono::microseconds>(when - t->since).count(), std::memory_order_relaxed);
        // Lent: one waiting fewer, one token fewer free (below zero). Nothing else changes the word while some wait.
        uint64_t s = g_state.load();
        while (!g_state.compare_exchange_weak(s, pack(free_of(s) - 1, waiting_of(s) - 1))) {
        }
        dequeue(t);
        const uint64_t lent = g_lent.fetch_add(1) + 1;
        if (lent <= kLentLogged) {
            std::string holders;
            for (const SchedThread* other : g_threads)
                if (other->holding.load(std::memory_order_relaxed)) {
                    char part[48];
                    std::snprintf(part, sizeof part, " %08x (priority %d)", other->id, other->priority.load(std::memory_order_relaxed));
                    holders += part;
                }
            qilin::rt::log("(scheduler) thread %08x (priority %d) runs on a lent token after %lld us waiting; the tokens are held by%s%s", t->id,
                           t->priority.load(std::memory_order_relaxed),
                           static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(waited).count()), holders.empty() ? " none" : holders.c_str(),
                           lent == kLentLogged ? " (no more of these are logged)" : "");
        }
        lent_one = 1;
        t->holding.store(true, std::memory_order_relaxed);
        hurry_waiters();  // (a holder more: one waiting may now outrank it, or equal it)
        break;
    }
    if (lock.owns_lock()) let_go();
    trace::note(trace::Kind::TokenGot, 0, 0, lent_one);
    // (Only a wait that parked: a token lent at once, or a lookup, is no wait.)
    if (hook && parked) hook({WaitKind::core, false, lent_one ? 0u : t->granted_by, began, lent_one ? 0 : t->granted_at, wait_clock_ns()});
    // (Its own again: out of the queue, no other thread looks at these.)
    t->granted.store(false, std::memory_order_relaxed);
    t->wake_at = std::chrono::steady_clock::time_point::max();
}

// A token given back: to the best waiting thread if one waits, else to the pool (or a lent one repaid).
void give_back() {
    uint64_t s = g_state.load(std::memory_order_relaxed);
    while (waiting_of(s) == 0)
        if (g_state.compare_exchange_weak(s, pack(free_of(s) + 1, 0), std::memory_order_release, std::memory_order_relaxed)) return;
    std::unique_lock lock(g_mutex);
    s = g_state.load();
    for (;;) {
        if (waiting_of(s) == 0 || free_of(s) < 0) {  // (a lent token repaid: the waiting go on waiting for a real one)
            if (g_state.compare_exchange_weak(s, pack(free_of(s) + 1, waiting_of(s)))) return;
            continue;
        }
        if (g_state.compare_exchange_weak(s, pack(free_of(s), waiting_of(s) - 1))) break;
    }
    Parker* const next = grant(g_best_ready);
    hurry_waiters();  // (a holder more: one waiting may now outrank it, or equal it)
    lock.unlock();
    next->unpark();
}

// `t` gives its token straight to the best waiting thread if that is better than it (or as good, with `equal`), and
// waits for one again: first among equals when preempted, last when yielding.
void give_way(SchedThread* t, bool equal) {
    std::unique_lock lock(g_mutex);
    SchedThread* const next = g_best_ready;
    if (!next) return;
    const int32_t theirs = next->priority.load(std::memory_order_relaxed), mine = t->priority.load(std::memory_order_relaxed);
    if (theirs > mine || (theirs == mine && !equal)) return;
    // (One waiting fewer, one more: the word doesn't change.)
    t->holding.store(false, std::memory_order_relaxed);
    trace::note(trace::Kind::TokenGive);
    t->seq = equal ? ++g_back_seq : --g_front_seq;
    Parker* const parker = grant(next);
    hurry_waiters();  // (the holders have changed)
    enqueue(t);
    wait_for_grant(lock, t, parker);
}

}  // namespace

void configure_scheduler(int tokens, bool free_threads, bool lend) {
    const std::lock_guard lock(g_mutex);
    if (!g_threads.empty()) qilin::rt::fatal("the scheduler was configured with threads in it");
    configure_locked(tokens, free_threads, lend);
}

bool threads_run_freely() { return g_free.load(std::memory_order_relaxed); }

SchedThread* new_sched_thread(uint32_t id, int32_t priority) {
    configure_from_environment();
    auto t = std::make_unique<SchedThread>();
    t->id = id;
    t->priority.store(priority);
    const std::lock_guard lock(g_mutex);
    const auto at = thread_position(id);
    if (at != g_threads.end() && (*at)->id == id) qilin::rt::fatal("the scheduler was given thread %08x twice", id);
    g_threads.insert(at, t.get());
    return t.release();
}

void bind_sched_thread(SchedThread* thread) {
    if (t_self) end_sched_thread();  // (a host thread that becomes another guest thread)
    t_self = thread;
    trace::note(trace::Kind::Thread, static_cast<uint32_t>(thread->priority.load(std::memory_order_relaxed)));
}

void end_sched_thread() {
    SchedThread* const t = t_self;
    if (!t) return;
    give_up_core();
    t_self = nullptr;
    const std::lock_guard lock(g_mutex);
    const auto at = thread_position(t->id);
    if (at != g_threads.end() && (*at)->id == t->id) g_threads.erase(at);
    delete t;
}

void take_core() {
    SchedThread* const t = t_self;
    if (!t || t->holding.load(std::memory_order_relaxed) || g_free.load(std::memory_order_relaxed)) return;
    // (Holding is marked before the token is taken, so that a thread queueing for one meanwhile counts this one among the
    // holders when it works out when it may borrow: it is woken again only if that time comes sooner.)
    t->holding.store(true, std::memory_order_seq_cst);
    uint64_t s = g_state.load(std::memory_order_relaxed);
    while (free_of(s) > 0 && waiting_of(s) == 0)
        if (g_state.compare_exchange_weak(s, pack(free_of(s) - 1, 0), std::memory_order_seq_cst, std::memory_order_relaxed)) {
            trace::note(trace::Kind::TokenTake);
            t->fresh = false;
            return;
        }
    std::unique_lock lock(g_mutex);
    t->holding.store(false, std::memory_order_relaxed);
    s = g_state.load();
    for (;;) {
        if (free_of(s) > 0 && waiting_of(s) == 0) {
            if (g_state.compare_exchange_weak(s, pack(free_of(s) - 1, 0))) {
                t->holding.store(true, std::memory_order_relaxed);
                trace::note(trace::Kind::TokenTake);
                t->fresh = false;
                return;
            }
            continue;
        }
        if (g_state.compare_exchange_weak(s, pack(free_of(s), waiting_of(s) + 1))) break;
    }
    t->seq = ++g_back_seq;
    enqueue(t);
    wait_for_grant(lock, t);
    t->fresh = false;
}

void give_up_core() {
    SchedThread* const t = t_self;
    if (!t || !t->holding.load(std::memory_order_relaxed)) return;
    t->holding.store(false, std::memory_order_relaxed);
    trace::note(trace::Kind::TokenGive);
    give_back();
}

bool holds_core() {
    const SchedThread* const t = t_self;
    return t && t->holding.load(std::memory_order_relaxed);
}

void switch_point() {
    SchedThread* const t = t_self;
    if (!t || !t->holding.load(std::memory_order_relaxed)) return;
    if (g_best_waiting.load(std::memory_order_relaxed) >= t->priority.load(std::memory_order_relaxed)) return;
    give_way(t, false);
}

void yield_core() {
    SchedThread* const t = t_self;
    if (!t || !t->holding.load(std::memory_order_relaxed)) {
        std::this_thread::yield();
        return;
    }
    if (g_best_waiting.load(std::memory_order_relaxed) > t->priority.load(std::memory_order_relaxed)) return;
    give_way(t, true);
}

void set_sched_priority(uint32_t id, int32_t priority) {
    const std::lock_guard lock(g_mutex);
    const auto at = thread_position(id);
    if (at == g_threads.end() || (*at)->id != id) return;  // (a thread the scheduler never runs)
    SchedThread* const thread = *at;
    thread->priority.store(priority, std::memory_order_relaxed);
    if (thread->queued) {
        if (thread == g_best_ready) {
            if (g_ready.size() > 1 && priority > g_best_waiting.load(std::memory_order_relaxed)) refresh_best();
            else note_best(thread);
        } else if (before(thread, g_best_ready)) {
            note_best(thread);
        }
    }
    hurry_waiters();
}

int32_t current_priority() {
    const SchedThread* const t = t_self;
    return t ? t->priority.load(std::memory_order_relaxed) : kHostPriority;
}

uint64_t lent_tokens() { return g_lent.load(); }
uint64_t core_wakeups() { return g_wakeups.load(); }
std::chrono::microseconds last_lend_patience() { return std::chrono::microseconds(g_lend_patience_us.load(std::memory_order_relaxed)); }
int32_t free_core_tokens() { return free_of(g_state.load()); }
uint32_t threads_waiting_for_core() {
    // The token counter reserves a wait before the thread and its priority are published to the queue.
    const std::lock_guard lock(g_mutex);
    return static_cast<uint32_t>(g_ready.size());
}
uint64_t waits_begun() { return g_waits.load(); }

// ---- waking orders ----

bool wake_order(uint32_t protocol, WakeOrder& order) {
    switch (protocol) {
    case kSyncFifo:
    case kSyncRetry: order = WakeOrder::Fifo; return true;
    case kSyncPriority:
    case kSyncPriorityInherit: order = WakeOrder::Priority; return true;
    default: return false;
    }
}

void Waiter::stamp_wake() {
    waker = current_thread();
    woken_at = wait_clock_ns();
}

void Waiter::wake(Wakes* wakes) {
    Parker* const parker = parker_;
    if (wait_hook()) stamp_wake();
    woken.store(true, std::memory_order_release);  // (from here on it may be gone)
    if (!parker) return;                           // (not waiting yet: it sees it as it begins to)
    if (wakes) wakes->add(parker);
    else parker->unpark();
}

void Wakes::tell() {
    for (size_t i = 0; i < count_; ++i) parkers_[i]->unpark();
    count_ = 0;
}

bool Waiter::wait(std::unique_lock<std::mutex>& lock, uint64_t timeout) {
    if (woken.load(std::memory_order_acquire)) return true;  // (handed over already: no wait, and none recorded)
    thread_local const LeasedParker mine;
    parker_ = mine.parker;
    const MarkWait mark(WaitMark::blocked);
    const WaitHook hook = wait_hook();
    const int64_t began = hook ? wait_clock_ns() : 0;
    waker = 0, woken_at = 0;
    // (A timeout of more than a year is for ever: the clock's arithmetic would overflow on the largest.)
    constexpr uint64_t kForever = uint64_t{366} * 24 * 3600 * 1000000;
    using Clock = std::chrono::steady_clock;
    const auto until = timeout == 0 || timeout > kForever ? Clock::time_point::max() : Clock::now() + std::chrono::microseconds(timeout);
    lock.unlock();
    bool came = true;
    while (!woken.load(std::memory_order_acquire)) {
        if (parker_->park_until(until) || Clock::now() < until) continue;
        lock.lock();  // (woken after all, or not to be from here on: whoever wakes it holds the lock)
        came = woken.load(std::memory_order_acquire);
        if (came) lock.unlock();
        break;
    }
    // (Woken, it holds no lock: with its time run out it holds the object's, and goes on at once.)
    if (came) disturb::at(disturb::Place::wake);
    if (hook) hook({WaitKind::object, !came, came ? waker : 0u, began, came ? woken_at : 0, wait_clock_ns()});
    return came;
}

void WaitQueue::push(Waiter& w) {
    g_waits.fetch_add(1, std::memory_order_relaxed);
    w.woken.store(false, std::memory_order_relaxed);
    if (last_) last_->next_ = &w;
    else first_ = &w;
    last_ = &w;
    ++size_;
}

void WaitQueue::unlink(Waiter* previous, Waiter& waiter) {
    if (previous) previous->next_ = waiter.next_;
    else first_ = waiter.next_;
    if (last_ == &waiter) last_ = previous;
    waiter.next_ = nullptr;
    --size_;
}

Waiter* WaitQueue::pop() {
    if (!first_) return nullptr;
    Waiter* selected = first_;
    Waiter* previous_selected = nullptr;
    if (order_ == WakeOrder::Priority) {
        for (Waiter* previous = first_; previous->next_; previous = previous->next_) {
            // In arrival order, so equal priorities keep the earlier waiter.
            if (previous->next_->priority >= selected->priority) continue;
            selected = previous->next_;
            previous_selected = previous;
        }
    }
    unlink(previous_selected, *selected);
    return selected;
}

bool WaitQueue::remove(Waiter& w) {
    Waiter* previous = nullptr;
    for (Waiter* at = first_; at; at = at->next_) {
        if (at == &w) {
            unlink(previous, w);
            return true;
        }
        previous = at;
    }
    return false;
}

// ---- waiting without spinning ----

namespace {

#if defined(_WIN32)
// The calling thread's high-resolution waitable timer (Windows 10 1803 on; an ordinary one before, whose resolution is
// the system timer's), made at its first timed wait and closed as the thread ends.
struct ThreadTimer {
    HANDLE handle = nullptr;
    ThreadTimer() {
        handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!handle) handle = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!handle) qilin::rt::fatal("the host refused a waitable timer (error %lu)", GetLastError());
    }
    ~ThreadTimer() { CloseHandle(handle); }
    ThreadTimer(const ThreadTimer&) = delete;
    ThreadTimer& operator=(const ThreadTimer&) = delete;
};
// A thread's wait on a word, and its wake (Windows 8 on; from the system's own library, so that nothing more is linked):
// quicker both ways than an event's, and it looks at the word for some microseconds before it sleeps, as a condition
// variable's wait does. It can't be had with a timer: a timed wait goes by the parker's event.
struct WaitOnWord {
    using Wait = BOOL(WINAPI*)(volatile void*, void*, SIZE_T, DWORD);
    using Wake = void(WINAPI*)(void*);
    Wait wait = nullptr;
    Wake wake = nullptr;
    WaitOnWord() {
        const HMODULE system = GetModuleHandleW(L"kernelbase.dll");
        if (!system) return;
        const auto w = reinterpret_cast<void*>(GetProcAddress(system, "WaitOnAddress")), k = reinterpret_cast<void*>(GetProcAddress(system, "WakeByAddressSingle"));
        if (w && k) wait = reinterpret_cast<Wait>(w), wake = reinterpret_cast<Wake>(k);
    }
};
const WaitOnWord& wait_on_word() {
    static const WaitOnWord functions;
    return functions;
}
// The timer, set to go off at `when` (which is in the future).
HANDLE timer_at(std::chrono::steady_clock::time_point when) {
    thread_local ThreadTimer timer;
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(when - std::chrono::steady_clock::now()).count();
    LARGE_INTEGER due;
    due.QuadPart = -std::max<long long>(left / 100, 1);  // (relative, in 100 ns)
    if (!SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE)) qilin::rt::fatal("the host refused to set a timer (error %lu)", GetLastError());
    return timer.handle;
}
#else
// Linux delays a thread's timed waits by up to its timer slack (50 us unless changed) to gather wake-ups: a thread that
// sleeps briefly to poll asks for 1 ns. (Other hosts have no such setting.)
void precise_timers() {
#if defined(__linux__)
    thread_local const bool set = prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL) == 0;
    static_cast<void>(set);
#endif
}
#endif

// The host's timer alone, until `when`.
void timer_sleep_until(std::chrono::steady_clock::time_point when) {
    if (when <= std::chrono::steady_clock::now()) return;
#if defined(_WIN32)
    WaitForSingleObject(timer_at(when), INFINITE);
#else
    precise_timers();
    std::this_thread::sleep_until(when);
#endif
}

std::atomic<uint64_t> g_host_yields{0};

// The shortest timed wait whose lateness is a measure of the timer's. (Not 1 us: on some hosts a request that short
// comes back at once, though a real sleep then wakes on the timer's grid, half a millisecond on Windows, so the floor
// came out tiny and every short sleep overslept.)
constexpr std::chrono::microseconds kTimerProbe{50};

// The most a working timer of the host's is late (TimerFloorEstimate's ceiling): a high-resolution waitable timer on
// Windows wakes on a half-millisecond grid, Linux's and macOS's within tens of microseconds; Windows before 10 1803 has
// only the system timer's resolution, 15.6 ms unless raised.
std::chrono::nanoseconds timer_floor_ceiling() {
#if defined(_WIN32)
    static const bool high_resolution = [] {
        const HANDLE probe = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (probe) CloseHandle(probe);
        return probe != nullptr;
    }();
    if (!high_resolution) return std::chrono::milliseconds(20);
#endif
    return std::chrono::milliseconds(4);
}

// timer_floor()'s measures, and the floor they give (read without the lock).
struct TimerFloorState {
    std::mutex mutex;
    TimerFloorEstimate estimate{timer_floor_ceiling()};
    std::atomic<int64_t> floor_ns{0};
};

TimerFloorState& timer_floor_state() {
    // (Made at the first use, by nine timed sleeps of kTimerProbe; never destroyed, as detached threads may still wait.)
    static TimerFloorState* const state = [] {
        auto* s = new TimerFloorState;
        std::chrono::nanoseconds worst{0};
        for (int i = 0; i < 9; ++i) {
            const auto from = std::chrono::steady_clock::now();
            timer_sleep_until(from + kTimerProbe);
            const auto late = std::chrono::steady_clock::now() - from - kTimerProbe;
            s->estimate.add(late);
            worst = std::max(worst, std::chrono::duration_cast<std::chrono::nanoseconds>(late));
        }
        const auto floor = s->estimate.floor();
        s->floor_ns.store(floor.count(), std::memory_order_relaxed);
        if (floor >= s->estimate.ceiling())
            qilin::rt::log("(scheduler) the host's timer woke up to %lld us late at start-up (a busy machine?): its floor is held to %lld us "
                           "until the waits show better",
                           static_cast<long long>(worst.count() / 1000), static_cast<long long>(floor.count() / 1000));
        return s;
    }();
    return *state;
}

// A timed wait asked at `from` to end at `due` woke at `woke`: a measure for the floor, if it was long enough to be one.
// (Skipped when another thread is adding one: a measure lost costs nothing.)
void note_timer_wake(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point due, std::chrono::steady_clock::time_point woke) {
    if (due - from < kTimerProbe) return;
    TimerFloorState& s = timer_floor_state();
    const std::unique_lock lock(s.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    s.estimate.add(woke - due);
    s.floor_ns.store(s.estimate.floor().count(), std::memory_order_relaxed);
}

}  // namespace

void TimerFloorEstimate::add(std::chrono::nanoseconds late) {
    late_[next_] = std::max(late, std::chrono::nanoseconds(0));
    next_ = (next_ + 1) % kWindow;
    count_ = std::min(count_ + 1, kWindow);
}

std::chrono::nanoseconds TimerFloorEstimate::floor() const {
    if (count_ == 0) return ceiling_;
    std::array<std::chrono::nanoseconds, kWindow> sorted = late_;
    const auto end = sorted.begin() + static_cast<std::ptrdiff_t>(count_);
    std::sort(sorted.begin(), end);
    const auto quartile = sorted[(count_ - 1) * 3 / 4];
    return std::clamp(quartile + quartile / 8, kLeast, std::max(ceiling_, kLeast));
}

std::chrono::nanoseconds timer_floor() {
    return std::chrono::nanoseconds(timer_floor_state().floor_ns.load(std::memory_order_relaxed));
}

void yield_host() {
    g_host_yields.fetch_add(1, std::memory_order_relaxed);
#if defined(__APPLE__)
    // sched_yield (used by libc++'s yield) can depress priority for far longer
    // than our polling interval. Bound the requested depression to 1 ms, as
    // Chromium's PlatformThread::YieldCurrentThread does on Apple hosts.
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);
#else
    std::this_thread::yield();
#endif
}
uint64_t host_yields() { return g_host_yields.load(std::memory_order_relaxed); }

namespace {
bool priority_stays_normal() {
    static const bool normal = [] {
        const char* e = std::getenv("RR7_PRIORITY");
        return e && std::strcmp(e, "normal") == 0;
    }();
    return normal;
}
}  // namespace

void run_above_background() {
#if defined(_WIN32)
    if (priority_stays_normal()) {
        qilin::rt::log("(scheduler) RR7_PRIORITY=normal: the process's priority stays normal");
        return;
    }
    if (!SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS))
        qilin::rt::log("(scheduler) the process's priority stays normal (SetPriorityClass: error %lu)", static_cast<unsigned long>(GetLastError()));
    // Windows 11 runs a program slower (efficient cores, a low clock) and its timers coarser once its window is covered or
    // another has the focus: the game on a second screen beside a browser. Neither, for a game that is running. (Windows
    // before 11 doesn't know the timers' flag and refuses the call with it.)
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    constexpr ULONG kIgnoreTimerResolution = 0x4;  // PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION (not in every SDK's header)
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | kIgnoreTimerResolution;
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling)) {
        throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling);
    }
#endif
}

void raise_frame_thread(const char* name) {
    qilin::rt::name_this_thread(name);
    if (priority_stays_normal()) return;
#if defined(_WIN32)
    // (Two steps above the process's others, not one: with every core taken a thread one step up still woke up to 5 ms late,
    // as Windows lifts other programs' threads to about there for a while, and the game waits for these. Time-critical was no better.)
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST))
        qilin::rt::log("(scheduler) the %s thread's priority stays normal (SetThreadPriority: error %lu)", name, static_cast<unsigned long>(GetLastError()));
#elif defined(__APPLE__)
    // (The class of what the picture waits for. A thread that asks for none is of the default class: behind the window
    // server's and the apps' own, and its timed waits are put off by milliseconds to be gathered with others.)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
    // (Android lets every app do this, and gives its own drawing threads as much; elsewhere it is for those whose limits
    // allow it, as the `audio` and `games` groups' often do. Refused, the thread stays as it is.)
    constexpr int kNice = -8;
    if (setpriority(PRIO_PROCESS, 0, kNice) == 0) return;  // (0: the calling thread, on Linux)
    rlimit limit{};
    if (getrlimit(RLIMIT_NICE, &limit) == 0 && limit.rlim_cur > 20 && limit.rlim_cur <= 40 &&
        setpriority(PRIO_PROCESS, 0, std::max(kNice, 20 - static_cast<int>(limit.rlim_cur))) == 0)
        return;
    // (Nothing said so, and a stutter under load was looked for elsewhere. Windows' refusal is said, above.)
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        qilin::rt::log("(scheduler) the system lets the game raise no thread above other programs' (the limit RLIMIT_NICE, \"nice\" in limits.conf): the %s thread and "
                       "the others the picture and the sound wait for stay as they are", name);
#endif
}

void sleep_until_nearly(std::chrono::steady_clock::time_point when) {
    using Clock = std::chrono::steady_clock;
    // The timer for what lies above its floor (it then wakes at about `when - floor` or, for a part shorter than the
    // floor, after the floor: never past `when`). Each timed wait's lateness keeps the floor up to date.
    for (;;) {
        const auto now = Clock::now();
        if (when <= now) return;
        const auto floor = timer_floor();
        if (when - now <= floor) return;
        timer_sleep_until(when - floor);
        note_timer_wake(now, when - floor, Clock::now());
    }
}

void sleep_until_precisely(std::chrono::steady_clock::time_point when) {
    using Clock = std::chrono::steady_clock;
    sleep_until_nearly(when);
    // The rest by a short spin, then yields.
    const auto spin_until = Clock::now() + std::chrono::microseconds(5);
    for (auto t = Clock::now(); t < when; t = Clock::now()) {
        if (t < spin_until) cpu_relax();
        else yield_and_rest(when, [] { return false; });
    }
}

void sleep_until_on_time(std::chrono::steady_clock::time_point when) {
    using Clock = std::chrono::steady_clock;
    // (More than this is left only where the timer is coarse or its floor was measured on a busy host: yields until then.)
    constexpr auto kUnyielding = std::chrono::microseconds(600);
    sleep_until_nearly(when);
    for (auto t = Clock::now(); t < when; t = Clock::now()) {
        if (when - t > kUnyielding) yield_and_rest(when - kUnyielding, [] { return false; });
        else for (int i = 0; i < 4; ++i) cpu_relax();
    }
}

// (The one parked is the only one that takes a wake; one that comes meanwhile stands, for the next look.)
bool Parker::take_wake() {
    return state_.load(std::memory_order_relaxed) == kWoken && state_.exchange(kNone, std::memory_order_acquire) == kWoken;
}

#if defined(_WIN32)
Parker::Parker() : event_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
    if (!event_) qilin::rt::fatal("the host refused an event (error %lu)", GetLastError());
}
Parker::~Parker() { CloseHandle(event_); }
void Parker::unpark() {
    const int32_t was = state_.exchange(kWoken, std::memory_order_acq_rel);
    if (was == kParked) SetEvent(event_);
    else if (was == kParkedOnWord) wait_on_word().wake(&state_);
}
bool Parker::park_until(std::chrono::steady_clock::time_point when) {
    if (take_wake()) return true;
    const bool timed = when != std::chrono::steady_clock::time_point::max();
    if (timed && when <= std::chrono::steady_clock::now()) return false;
    int32_t none = kNone;
    if (!timed && wait_on_word().wait) {
        if (!state_.compare_exchange_strong(none, kParkedOnWord, std::memory_order_acq_rel, std::memory_order_acquire)) return take_wake();
        int32_t parked = kParkedOnWord;
        while (state_.load(std::memory_order_acquire) == kParkedOnWord) wait_on_word().wait(&state_, &parked, sizeof parked, INFINITE);
        return state_.exchange(kNone, std::memory_order_acq_rel) == kWoken;
    }
    if (!state_.compare_exchange_strong(none, kParked, std::memory_order_acq_rel, std::memory_order_acquire)) return take_wake();
    for (;;) {
        bool rang;
        if (timed) {
            const HANDLE handles[2] = {event_, timer_at(when)};
            rang = WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0;  // (the event first, if both)
        } else {
            rang = WaitForSingleObject(event_, INFINITE) == WAIT_OBJECT_0;
        }
        // (The event may be one rung for a wake that was taken as the time ran out: nobody has woken it since.)
        if (rang && state_.load(std::memory_order_relaxed) == kParked) continue;
        return state_.exchange(kNone, std::memory_order_acq_rel) == kWoken;
    }
}
#elif defined(__linux__)
namespace {
// The wait goes on while the word is `value`, at most until `until` (the steady clock's time, CLOCK_MONOTONIC's here).
int futex_wait(std::atomic<int32_t>& word, int32_t value, const timespec* until) {
    static_assert(sizeof(std::atomic<int32_t>) == 4 && std::atomic<int32_t>::is_always_lock_free);
    return syscall(SYS_futex, &word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, value, until, nullptr, FUTEX_BITSET_MATCH_ANY) == 0 ? 0 : errno;
}
}  // namespace
Parker::Parker() = default;
Parker::~Parker() = default;
void Parker::unpark() {
    if (state_.exchange(kWoken, std::memory_order_acq_rel) == kParked) syscall(SYS_futex, &state_, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, nullptr, nullptr, 0);
}
bool Parker::park_until(std::chrono::steady_clock::time_point when) {
    if (take_wake()) return true;
    const bool timed = when != std::chrono::steady_clock::time_point::max();
    timespec until{};
    if (timed) {
        if (when <= std::chrono::steady_clock::now()) return false;
        precise_timers();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count();
        until.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
        until.tv_nsec = static_cast<long>(ns % 1'000'000'000);
    }
    int32_t none = kNone;
    if (!state_.compare_exchange_strong(none, kParked, std::memory_order_acq_rel, std::memory_order_acquire)) return take_wake();
    for (;;) {
        const int error = futex_wait(state_, kParked, timed ? &until : nullptr);
        if (error && error != ETIMEDOUT && error != EINTR && error != EAGAIN) qilin::rt::fatal("the host refused a thread's wait (futex: %s)", std::strerror(error));
        // (Woken by a signal, or by a wake meant for this word's last use: nobody has woken it.)
        if (error != ETIMEDOUT && state_.load(std::memory_order_relaxed) == kParked) continue;
        return state_.exchange(kNone, std::memory_order_acq_rel) == kWoken;
    }
}
#else
Parker::Parker() = default;
Parker::~Parker() = default;
void Parker::unpark() {
    if (state_.exchange(kWoken, std::memory_order_acq_rel) != kParked) return;
    { const std::lock_guard lock(mutex_); }  // (one between its look at the word and its wait is waiting by now)
    cv_.notify_one();
}
bool Parker::park_until(std::chrono::steady_clock::time_point when) {
    if (take_wake()) return true;
    const bool timed = when != std::chrono::steady_clock::time_point::max();
    if (timed && when <= std::chrono::steady_clock::now()) return false;
    std::unique_lock lock(mutex_);
    int32_t none = kNone;
    if (!state_.compare_exchange_strong(none, kParked, std::memory_order_acq_rel, std::memory_order_acquire)) return take_wake();
    const auto woken = [this] { return state_.load(std::memory_order_relaxed) == kWoken; };
    if (timed) cv_.wait_until(lock, when, woken);
    else cv_.wait(lock, woken);
    return state_.exchange(kNone, std::memory_order_acq_rel) == kWoken;
}
#endif

bool Parker::park_until_precisely(std::chrono::steady_clock::time_point when) {
    using Clock = std::chrono::steady_clock;
    if (when == Clock::time_point::max()) return park_until(when);
    for (;;) {
        const auto floor = timer_floor();
        const auto now = Clock::now();
        if (when - now <= floor) break;
        if (park_until(when - floor)) return true;
        note_timer_wake(now, when - floor, Clock::now());  // (only a wait that ran its time is a measure)
    }
    const auto spin_until = Clock::now() + std::chrono::microseconds(5);
    for (auto t = Clock::now(); t < when; t = Clock::now()) {
        if (take_wake()) return true;
        if (t < spin_until) cpu_relax();
        else yield_and_rest(when, [this] { return state_.load(std::memory_order_relaxed) == kWoken; });
    }
    return take_wake();
}

void Doorbell::begin() {
    if (waiting_.exchange(true, std::memory_order_seq_cst)) qilin::rt::fatal("two threads waited on one doorbell at once");
    std::atomic_thread_fence(std::memory_order_seq_cst);  // (marked waiting before looking: ring() looks the other way)
}

void Doorbell::park(Clock::time_point when) {
    parker_.park_until(when);
    wakeups_.fetch_add(1, std::memory_order_relaxed);
}

Doorbell ReportPoll::bell_;
std::atomic<bool> ReportPoll::taken_{false};
void ReportPoll::done() { bell_.ring(); }

namespace {
std::atomic<void (*)()> g_stuck_report{nullptr};
}
void set_stuck_report(void (*say)()) { g_stuck_report.store(say, std::memory_order_release); }

void Hold::stuck() const {
    // (Where the one that waited is, the stop says itself; why the other doesn't go on is what the log needs.)
    if (const auto say = g_stuck_report.load(std::memory_order_acquire)) say();
    // (mutex_ held, by catch_up)
    if (report_) qilin::rt::fatal("a thread made a report 30 seconds ago and hasn't gone on from it");
    qilin::rt::fatal("a thread was let go from its hold on the word at %08x (to be %s%08x) 30 seconds ago and hasn't gone on", address_, equal_ ? "" : "other than ", value_);
}

}  // namespace rr7
