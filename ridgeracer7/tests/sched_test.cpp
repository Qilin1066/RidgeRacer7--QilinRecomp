// The scheduler's core tokens and the synchronisation objects' waking orders, with guest memory stood in. No game files,
// window or GPU are needed. Each case runs in its own process (the scheduler is set up once per process).
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "events.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "poll_loops.hpp"
#include "video.hpp"
#include "renderer.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread_name.hpp"
#if defined(__linux__)
#include <sys/resource.h>
#endif

namespace {
using namespace std::chrono_literals;

// An upper bound on a time, in microseconds: as given on a quiet machine, four times as much on a shared CI machine
// (GitHub's set CI), whose timers and scheduling are far coarser, and on macOS's CI machines, which coalesce timers (a
// 5 ms sleep took 27 to 33 ms there), at least 50 ms. Lower bounds are never loosened.
long long slack(long long us) {
    static const bool ci = [] {
        const char* const text = std::getenv("CI");
        return text && *text && *text != '0';
    }();
#if defined(__APPLE__)
    if (ci) return std::max(us * 4, 50000LL);
#endif
    return ci ? us * 4 : us;
}
using rr7::Cpu;

std::vector<uint8_t> memory(1u << 20);
thread_local uint32_t thread_id = rr7::kFirstThreadId;
std::pair<uint32_t, uint64_t> video_write{}, video_read{};
std::atomic<bool> refusal_said{false};  // (the scheduler's line on priorities the system refuses)

void check(bool ok, const char* what) {
    if (!ok) {
        std::fflush(stdout);  // (what was measured, printed before the check: _Exit would drop it)
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::_Exit(1);  // (threads may still be waiting)
    }
}

// Waits (polling) until `ready`, at most five seconds.
void until(const std::function<bool()>& ready, const char* what) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready()) {
        check(std::chrono::steady_clock::now() < deadline, what);
        std::this_thread::sleep_for(200us);
    }
}

// What the threads did, in order.
std::mutex g_record_mutex;
std::vector<uint32_t> g_record;
void record(uint32_t what) {
    const std::lock_guard lock(g_record_mutex);
    g_record.push_back(what);
}
size_t recorded() {
    const std::lock_guard lock(g_record_mutex);
    return g_record.size();
}
void expect(std::initializer_list<uint32_t> wanted, const char* what) {
    const std::lock_guard lock(g_record_mutex);
    if (!std::ranges::equal(g_record, wanted)) {
        std::string got;
        for (const uint32_t v : g_record) got += " " + std::to_string(v);
        std::fprintf(stderr, "FAIL: %s: the order was%s\n", what, got.c_str());
        std::_Exit(1);
    }
}

using Handler = void (*)(Cpu&);
Handler system_call(uint32_t number) {
    for (const auto& entry : rr7::sync_system_calls())
        if (entry.number == number) return entry.handler;
    for (const auto& entry : rr7::event_system_calls())
        if (entry.number == number) return entry.handler;
    check(false, "a system call the test needs is missing");
    return nullptr;
}
Handler import(const char* name) {
    for (const auto& entry : rr7::sync_imports())
        if (std::strcmp(entry.name, name) == 0) return entry.handler;
    check(false, "an import the test needs is missing");
    return nullptr;
}
// A call into the system as the game makes it, with arguments from r3 on; then the switch point kernel.cpp's
// thread_leaves would pass. Returns the registers.
Cpu call(Handler handler, std::initializer_list<uint64_t> arguments) {
    Cpu c;
    int r = 3;
    for (const uint64_t a : arguments) c.r[r++] = a;
    handler(c);
    rr7::switch_point();
    return c;
}
uint64_t sc(uint32_t number, std::initializer_list<uint64_t> arguments) { return call(system_call(number), arguments).r[3]; }
uint64_t lw(const char* name, std::initializer_list<uint64_t> arguments) { return call(import(name), arguments).r[3]; }

// A guest thread of the test's: a host thread the scheduler knows, holding a token (unless `take` is false) while `body` runs.
std::thread guest(uint32_t id, int32_t priority, std::function<void()> body, bool take = true) {
    rr7::SchedThread* const sched = rr7::new_sched_thread(id, priority);
    return std::thread([id, sched, body = std::move(body), take] {
        thread_id = id;
        rr7::bind_sched_thread(sched);
        if (take) rr7::take_core();
        body();
        rr7::end_sched_thread();
    });
}
// The test's own thread becomes a guest thread, holding a token.
void become_guest(int32_t priority) {
    thread_id = rr7::kFirstThreadId;
    rr7::bind_sched_thread(rr7::new_sched_thread(thread_id, priority));
    rr7::take_core();
}
void join(std::vector<std::thread>& threads) {
    for (std::thread& t : threads) t.join();
    threads.clear();
}
void spin_for(std::chrono::microseconds time) {
    const auto end = std::chrono::steady_clock::now() + time;
    while (std::chrono::steady_clock::now() < end) {
    }
}

int64_t micros(std::chrono::steady_clock::duration d) { return std::chrono::duration_cast<std::chrono::microseconds>(d).count(); }
// The value `percent` of the way up `v` (50: the median).
int64_t percentile(std::vector<int64_t> v, size_t percent) {
    std::ranges::sort(v);
    return v[v.size() * percent / 100];
}
int64_t median(const std::vector<int64_t>& v) { return percentile(v, 50); }
// The controls for an upper bound on a wait's time: how late the host runs this thread just now, by a wait of the same
// shape made of the host's primitives alone, beside the measured one. On a quiet machine microseconds (or the timer's
// own lateness); when every core is busy, as long as the host leaves a thread that gave up its core waiting for one
// again, which no wait of ours can beat (a 30 us sleep took 140 ms with the machine's busy threads half as many again as
// its cores, every 50 us of the timer's floor was measured at 90 ms, and a thread due at 250 us ran at 91 ms). An upper
// bound is the property's plus the control's: on a quiet machine the property's alone; on a busy one, what our code
// adds to the host's lateness (a wait on a coarse timer, or that misses its wake, is late beyond its control).
//
// A precise wait, as sleep_until_precisely and the scheduler's timed waits make one: parked on the host's timer until
// its floor before the end (if the wait is longer), the rest by yields of the core between looks at the clock.
int64_t precise_late_us(std::chrono::microseconds length) {
    using Clock = std::chrono::steady_clock;
    const auto end = Clock::now() + length;
    if (const auto floor = rr7::timer_floor(); length > floor) {
        rr7::Parker parker;
        parker.park_until(end - floor);
    }
    while (Clock::now() < end) rr7::yield_host();
    return micros(Clock::now() - end);
}
// A plain timed park, as a doorbell's waiter makes one between looks (and is woken from when rung).
int64_t park_late_us(std::chrono::microseconds length) {
    rr7::Parker parker;
    const auto end = std::chrono::steady_clock::now() + length;
    parker.park_until(end);
    return micros(std::chrono::steady_clock::now() - end);
}

// ---------------------------------------------------------------- the tokens

// Taking and giving back with tokens free: the word alone.
void fast() {
    rr7::configure_scheduler(2, false, false);
    become_guest(1000);
    check(rr7::holds_core() && rr7::free_core_tokens() == 1, "a token taken");
    rr7::give_up_core();
    check(!rr7::holds_core() && rr7::free_core_tokens() == 2, "a token given back");
    rr7::give_up_core();  // (nothing: none held)
    check(rr7::free_core_tokens() == 2, "giving up no token changes nothing");
    rr7::take_core();
    rr7::take_core();  // (nothing: one held)
    check(rr7::free_core_tokens() == 1, "taking a token twice takes one");
    std::vector<std::thread> threads;
    threads.push_back(guest(2, 500, [] { check(rr7::free_core_tokens() == 0 && rr7::threads_waiting_for_core() == 0, "the second token taken at once"); }));
    join(threads);
    check(rr7::free_core_tokens() == 1 && rr7::lent_tokens() == 0, "the second token given back as its thread ends");
}

// One token, four threads waiting for it: they get it by priority, the longest waiting first among equals.
void priority() {
    rr7::configure_scheduler(1, false, false);
    become_guest(0);
    std::vector<std::thread> threads;
    uint32_t waiting = 0;
    for (const auto& [id, priority] : {std::pair{11u, 3}, {12u, 1}, {13u, 2}, {14u, 1}}) {
        threads.push_back(guest(id, priority, [id] { record(id); }));
        ++waiting;
        until([waiting] { return rr7::threads_waiting_for_core() == waiting; }, "a thread waits for the token");
    }
    check(recorded() == 0, "nobody runs while the token is held");
    rr7::give_up_core();
    join(threads);
    expect({12, 14, 13, 11}, "the token goes by priority, then first come");
    check(rr7::free_core_tokens() == 1 && rr7::threads_waiting_for_core() == 0, "the token back at the end");
}

// Two tokens and eight threads taking and giving them: never more than two hold one.
void two_tokens() {
    rr7::configure_scheduler(2, false, false);
    std::atomic<int> running{0}, most{0};
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < 8; ++i)
        threads.push_back(guest(100 + i, static_cast<int32_t>(i % 3) * 10, [&] {
            for (int n = 0; n < 2000; ++n) {
                const int now = ++running;
                check(now <= 2, "more than two threads hold a token");
                int seen = most.load();
                while (now > seen && !most.compare_exchange_weak(seen, now)) {
                }
                spin_for(2us);
                --running;
                rr7::give_up_core();
                if (n % 16 == 0) std::this_thread::yield();
                rr7::take_core();
            }
        }));
    join(threads);
    check(most.load() == 2, "two threads ran at once");
    check(rr7::free_core_tokens() == 2 && rr7::threads_waiting_for_core() == 0 && rr7::lent_tokens() == 0, "both tokens back at the end");
}

// A thread of better priority waiting for the token gets it at the holder's next call into the system; one of worse
// priority doesn't.
void switch_point() {
    rr7::configure_scheduler(1, false, false);
    become_guest(1000);
    std::vector<std::thread> threads;
    threads.push_back(guest(2000, 2000, [] { record(2000); }));
    until([] { return rr7::threads_waiting_for_core() == 1; }, "the worse thread waits");
    rr7::switch_point();
    check(rr7::holds_core() && recorded() == 0, "no way given to a worse thread");
    threads.push_back(guest(10, 10, [] { record(10); }));
    until([] { return rr7::threads_waiting_for_core() == 2; }, "the better thread waits");
    rr7::switch_point();  // (to the better thread; back here when it ends, before the worse)
    check(rr7::holds_core(), "the token back after the better thread");
    record(1000);
    rr7::give_up_core();
    join(threads);
    expect({10, 1000, 2000}, "preempted at the switch point, and first again among the rest");
}

// A yield gives way to a thread as good, not to a worse one.
void yield() {
    rr7::configure_scheduler(1, false, false);
    become_guest(5);
    std::vector<std::thread> threads;
    threads.push_back(guest(6, 6, [] { record(6); }));
    until([] { return rr7::threads_waiting_for_core() == 1; }, "the worse thread waits");
    rr7::yield_core();
    check(rr7::holds_core() && recorded() == 0, "no yield to a worse thread");
    threads.push_back(guest(5, 5, [] { record(5); }));
    until([] { return rr7::threads_waiting_for_core() == 2; }, "the equal thread waits");
    rr7::yield_core();
    record(0);
    rr7::give_up_core();
    join(threads);
    expect({5, 0, 6}, "a yield to an equal thread, then back before the worse");
}

// A thread blocking in a native call gives its token up for it: the thread that has to run for the wait to end can.
void blocking() {
    rr7::configure_scheduler(1, false, false);
    become_guest(100);
    std::mutex mutex;
    std::condition_variable changed;
    bool ran = false;
    std::vector<std::thread> threads;
    threads.push_back(guest(200, 200, [&] {
        check(rr7::holds_core(), "the woken thread holds the token");
        const std::lock_guard lock(mutex);
        ran = true;
        changed.notify_all();
    }));
    until([] { return rr7::threads_waiting_for_core() == 1; }, "the other thread waits");
    {
        const rr7::ScopedBlocking outer;
        check(!rr7::holds_core(), "no token while blocked");
        {
            const rr7::ScopedBlocking inner;  // (nested: nothing more to give up, nothing to take back)
        }
        check(!rr7::holds_core(), "still none after a nested block");
        std::unique_lock lock(mutex);
        check(changed.wait_for(lock, 5s, [&] { return ran; }), "the other thread ran while this one blocked");
    }
    check(rr7::holds_core(), "the token taken back after the block");
    // A Blocking that is never released keeps the token.
    {
        rr7::Blocking unused;
        check(rr7::holds_core(), "an unreleased Blocking keeps the token");
    }
    check(rr7::holds_core(), "and has nothing to take back");
    join(threads);
    check(rr7::lent_tokens() == 0, "no token lent");
}

// sys_timer_usleep gives the token up while it sleeps.
void sleeping() {
    rr7::configure_scheduler(1, false, false);
    become_guest(100);
    std::vector<std::thread> threads;
    threads.push_back(guest(200, 200, [] { record(200); }));
    until([] { return rr7::threads_waiting_for_core() == 1; }, "the other thread waits");
    check(sc(141, {50000}) == rr7::kOk, "sys_timer_usleep");
    check(rr7::holds_core(), "the token back after the sleep");
    expect({200}, "the other thread ran during the sleep");
    join(threads);
}

// A thread's first token, taken and given back: it is lent within a millisecond, whatever the thread's priority (the game looks a
// frame later whether a thread it started runs); how long it had to wait for it, in microseconds.
int64_t run_once() {
    rr7::take_core();
    const int64_t patience = rr7::last_lend_patience().count();
    rr7::give_up_core();
    return patience;
}

// A thread of better priority waiting while the holder runs on without calling the system runs on a lent token at once;
// one of worse priority only after a long one; the lent tokens are repaid.
void lend() {
    rr7::configure_scheduler(1, false, true);
    become_guest(1000);
    std::vector<std::thread> threads;
    const uint64_t wakeups_before = rr7::core_wakeups();
    // (The thread takes its token itself, timed: the scheduler's part alone, not the host's starting of the thread.)
    static std::atomic<int64_t> took_us{-1};
    threads.push_back(guest(10, 10, [] {
        const auto asked = std::chrono::steady_clock::now();
        rr7::take_core();
        took_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - asked).count();
        record(10);
    }, false));
    const auto from = std::chrono::steady_clock::now();
    while (recorded() == 0 && std::chrono::steady_clock::now() - from < 5s) {
    }
    check(recorded() == 1 && rr7::lent_tokens() == 1, "the better thread ran on a lent token");
    // The scheduler lends without parking. Host preemption can delay the measured return.
    std::printf("the better thread had its token %lld us after asking\n", static_cast<long long>(took_us.load()));
    check(rr7::last_lend_patience() == 0us && rr7::core_wakeups() == wakeups_before,
          "the better thread borrows immediately without parking");
    join(threads);
    check(rr7::free_core_tokens() == 0, "the lent token repaid");
    // (Timed by the thread itself, as above: watched from here, a test thread the host is slow to run again on a busy
    // machine could miss the 50 ms in which it waits.)
    took_us = -1;
    threads.push_back(guest(2000, 2000, [] {
        run_once();
        const auto asked = std::chrono::steady_clock::now();
        rr7::take_core();
        took_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - asked).count();
        record(2000);
    }, false));
    const auto again = std::chrono::steady_clock::now();
    while (recorded() == 1 && std::chrono::steady_clock::now() - again < 5s) {
    }
    check(recorded() == 2 && rr7::lent_tokens() == 3, "the worse thread ran on a lent token in the end");
    std::printf("the worse thread had its token %lld us after asking\n", static_cast<long long>(took_us.load()));
    check(took_us.load() >= 50000, "no lent token for a worse thread before 50 ms");
    join(threads);
    check(rr7::free_core_tokens() == 0 && rr7::threads_waiting_for_core() == 0, "every lent token repaid");
    rr7::give_up_core();
    check(rr7::free_core_tokens() == 1, "the token back");
}

// A thread waiting for a lent token wakes when it may borrow, not every so often to look: a worse thread behind a holder
// that never calls the system and an equal one are let borrow after kLongPatience (50 ms) and kPatience (250 us) of
// waiting, the scheduler's decision (last_lend_patience), never before, having woken a few times at most; and on time,
// woken by a precise timer then. Each try holds all but the last; "on time" is a bound on how late after its time the
// thread ran, which on a busy machine is the host's to decide (see precise_late_us): the bound is the property's plus how
// late the host ran this thread just after, and a try late beyond that is made again (five times at most). A scheduler
// that polls is caught by the wake-ups, one that waits for the wrong time by the patience, one that loses the wake by the
// lent token never coming, and one on a coarse timer is late beyond the host's on every try.
void lend_wakes() {
    rr7::run_above_background();  // (as the game runs: above the machine's other programs, on Windows)
    rr7::configure_scheduler(1, false, true);
    become_guest(500);
    std::vector<std::thread> threads;
    static std::atomic<int64_t> took_us{-1}, host_us{-1}, first_us{-1};
    const auto timed = [] {
        first_us = run_once();
        const auto asked = std::chrono::steady_clock::now();
        rr7::take_core();
        took_us = micros(std::chrono::steady_clock::now() - asked);
        // (This thread's, just after, by a precise wait as long as its own: for the worse thread mostly on the timer, for
        // the equal one, shorter than the timer's floor, all yields.)
        host_us = precise_late_us(rr7::current_priority() == 1000 ? std::chrono::microseconds(50000) : std::chrono::microseconds(250));
    };
    constexpr uint32_t kTries = 5;
    for (const int32_t priority : {1000, 500}) {
        const bool worse = priority == 1000;
        const int64_t patience_us = worse ? 50000 : 250;
        const int64_t late_us = worse ? slack(30000) : slack(750);  // (the property: within this of its time)
        bool on_time = false;
        for (uint32_t attempt = 0; attempt < kTries && !on_time; ++attempt) {
            took_us = -1, host_us = -1;
            const uint64_t before = rr7::core_wakeups();
            threads.push_back(guest(static_cast<uint32_t>(priority) + 1 + attempt, priority, timed, false));
            const auto from = std::chrono::steady_clock::now();
            while (took_us.load() < 0 && std::chrono::steady_clock::now() - from < 5s) {
            }
            check(took_us.load() >= 0, "the waiting thread was lent a token");  // (else it would never end: not joined)
            join(threads);
            const uint64_t woke = rr7::core_wakeups() - before;
            std::printf("a thread of priority %d (the holder's 500) had a lent token after %lld us (let borrow after %lld us), having woken %llu "
                        "times; the host ran it %lld us late just after\n",
                        priority, static_cast<long long>(took_us.load()), static_cast<long long>(rr7::last_lend_patience().count()),
                        static_cast<unsigned long long>(woke), static_cast<long long>(host_us.load()));
            check(woke <= 6, "a thread waiting for a lent token wakes only when it may borrow");  // (three times at most for each of its two)
            check(first_us.load() == (worse ? 1000 : 250), "a thread that has never run is let borrow after 1 ms at most");
            check(rr7::last_lend_patience().count() == patience_us,
                  worse ? "a worse thread is let borrow after 50 ms of waiting" : "an equal thread is let borrow after 250 us of waiting");
            check(took_us.load() >= patience_us, worse ? "a worse thread is lent a token after 50 ms, not before" : "an equal thread is lent a token after 250 us, not before");
            on_time = took_us.load() - patience_us < late_us + host_us.load();
        }
        check(on_time, worse ? "a worse thread is lent a token soon after 50 ms" : "an equal thread is lent a token soon after 250 us");
    }
    check(rr7::free_core_tokens() == 0 && rr7::threads_waiting_for_core() == 0, "every lent token repaid");
    rr7::give_up_core();
}

// A waiting thread is woken when a change of priority lets it borrow sooner than it was waiting to: the holder made worse
// than it, it borrows at once, not when its 50 ms are up.
void lend_hurry() {
    rr7::run_above_background();  // (as lend_wakes: other programs held this thread off past the 50 ms, three tries in a row)
    rr7::configure_scheduler(1, false, true);
    become_guest(100);
    std::vector<std::thread> threads;
    using Clock = std::chrono::steady_clock;
    static std::atomic<int64_t> asked_at{-1}, took_at{-1};
    const auto origin = Clock::now();
    const auto since = [origin] { return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - origin).count(); };
    // Woken for the change, the thread borrows before its 50 ms are up (left to them, never: checked on every try). That
    // needs the priority changed well inside them and the thread run soon after; on a busy machine the host may not run a
    // thread in time, and such a try (seen from the times, not guessed) is made again, up to eight times.
    constexpr uint32_t kTries = 8;
    bool tried = false;
    for (uint32_t attempt = 0; attempt < kTries && !tried; ++attempt) {
        asked_at = -1, took_at = -1;
        threads.push_back(guest(600 + attempt, 500, [since] {
            run_once();
            asked_at = since();
            rr7::take_core();
            took_at = since();
        }, false));
        // (Spun, not slept: a sleep's wake-up alone can take much of the 50 ms on a busy host.)
        const auto started = Clock::now();
        while (!(asked_at.load() >= 0 && (rr7::threads_waiting_for_core() == 1 || took_at.load() >= 0)))
            check(Clock::now() - started < 5s, "the worse thread waits");
        spin_for(5ms);
        const uint64_t before = rr7::core_wakeups();
        const int64_t changed = since();
        if (took_at.load() >= 0 || changed - asked_at.load() > 30000) {
            // Too late to tell the change's wake from the patience's: never early, though.
            join(threads);
            std::printf("try %u: the priority would have changed %lld us after the thread asked; again\n", attempt,
                        static_cast<long long>(changed - asked_at.load()));
            check(took_at.load() - asked_at.load() >= 50000, "no lent token before 50 ms for a thread worse than the holder");
            continue;
        }
        rr7::set_sched_priority(rr7::kFirstThreadId, 1000);  // (the holder, now worse than the waiting thread)
        const auto from = Clock::now();
        while (took_at.load() < 0 && Clock::now() - from < 5s) {
        }
        join(threads);
        std::printf("lent a token %lld us after the holder became worse (woken %llu times)\n", static_cast<long long>(took_at.load() - changed),
                    static_cast<unsigned long long>(rr7::core_wakeups() - before));
        check(took_at.load() >= changed, "no lent token yet for a thread worse than the holder");
        // Before its 50 ms (so woken for the change) and soon after it (not found by some coarser look later); a host
        // slow to run the thread again makes the try again.
        tried = took_at.load() - asked_at.load() < 50000 && took_at.load() - changed < slack(20000);
        rr7::set_sched_priority(rr7::kFirstThreadId, 100);
    }
    check(tried, "a thread let borrow by a change of priority is woken for it, soon (eight tries)");
    rr7::give_up_core();
}

// What the scheduler costs (not in ctest: `ridgeracer7_sched_test bench`): a token taken and given back with one free,
// a switch point with nobody waiting, and a token handed between two threads of equal priority by yields.
void bench() {
    using Clock = std::chrono::steady_clock;
    rr7::configure_scheduler(1, false, false);  // (no lending: the two threads take turns only by yielding)
    become_guest(100);
    rr7::give_up_core();
    constexpr int kRounds = 1000000;
    auto from = Clock::now();
    for (int i = 0; i < kRounds; ++i) {
        rr7::take_core();
        rr7::give_up_core();
    }
    std::printf("take and give back, a token free: %.1f ns\n", std::chrono::duration<double, std::nano>(Clock::now() - from).count() / kRounds);
    rr7::take_core();
    from = Clock::now();
    for (int i = 0; i < kRounds; ++i) rr7::switch_point();
    std::printf("a switch point, nobody waiting: %.1f ns\n", std::chrono::duration<double, std::nano>(Clock::now() - from).count() / kRounds);
    from = Clock::now();
    for (int i = 0; i < kRounds; ++i) rr7::yield_core();
    std::printf("a yield, nobody waiting: %.1f ns\n", std::chrono::duration<double, std::nano>(Clock::now() - from).count() / kRounds);
    constexpr int kHandoffs = 20000;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    threads.push_back(guest(2, 100, [&] {
        while (!stop.load()) rr7::yield_core();
    }));
    until([] { return rr7::threads_waiting_for_core() == 1; }, "the other thread waits");
    const uint64_t wakeups = rr7::core_wakeups();
    from = Clock::now();
    for (int i = 0; i < kHandoffs; ++i) rr7::yield_core();
    const double each = std::chrono::duration<double, std::micro>(Clock::now() - from).count() / kHandoffs;
    stop = true;
    rr7::give_up_core();
    join(threads);
    std::printf("a token handed to an equal thread and back by yields: %.2f us a round, %.2f wake-ups a round\n", each,
                static_cast<double>(rr7::core_wakeups() - wakeups) / kHandoffs);
}

// ---------------------------------------------------------------- waiting without spinning

// Short sleeps are short (the game polls the RSX with sys_timer_usleep(30)), and a doorbell's waiter wakes when rung, and
// otherwise seldom: the wake-ups are counted. The lower bounds and the counts hold however busy the machine is; each upper
// bound is the property's plus the host's own lateness just then (precise_late_us), measured alongside: on a quiet machine
// the property's alone, on a busy one what our waits add to the host's (a wait on a coarse timer, a lost ring, a park
// too long, or too short and woken too often, still fail). A one-off measure late beyond that is made again, three times
// at most.
void waking() {
    using Clock = std::chrono::steady_clock;
    rr7::run_above_background();  // (as the game runs: above the machine's other programs, on Windows)
    rr7::configure_scheduler(2, false, true);
    // sys_timer_usleep(30), as the game's wait for the RSX's reference makes it, a hundred times; then sys_timer_usleep(5000),
    // longer than the timer's floor and so mostly the timer's (few yields), eight times. Each sleep is beside a control of
    // the same length. The sleeps' median is held to the property's bound plus the controls' upper quartile, not their
    // median: when the host runs half the waits late (by a millisecond or two, in bursts), two medians of such waits, taken
    // side by side, differ by as much as that spread (seen: 1685 against 968 us; for eight 5 ms sleeps, 9550 against a
    // control's 6358, its upper quartile 7529); when it runs them on time it is about zero. A round late beyond that is
    // made again, three rounds at most: a sleep on a coarse timer (or one that misses its end) is late in every round on a
    // quiet machine. That a sleep is never short is checked on every one.
    become_guest(100);
    std::printf("the host's timer floor: %lld us\n", static_cast<long long>(micros(rr7::timer_floor())));
    const auto precise_sleeps = [](uint64_t length_us, int count, long long bound_us, const char* what) {
        for (int round = 0;; ++round) {
            std::vector<int64_t> slept, control;
            uint64_t yields = 0;
            for (int i = 0; i < count; ++i) {
                const uint64_t yields_before = rr7::host_yields();
                const auto from = Clock::now();
                check(sc(141, {length_us}) == rr7::kOk, "sys_timer_usleep");
                slept.push_back(micros(Clock::now() - from));
                yields += rr7::host_yields() - yields_before;
                check(slept.back() >= static_cast<int64_t>(length_us), "a sleep is never short");
                control.push_back(precise_late_us(std::chrono::microseconds(length_us)));
            }
            const int64_t bound = bound_us + percentile(control, 75);
            std::printf("sys_timer_usleep(%llu) slept %lld us (median), %lld us (90th percentile), yielding the host core %.1f times a sleep; "
                        "the host %lld us late (median), %lld us (upper quartile)\n",
                        static_cast<unsigned long long>(length_us), static_cast<long long>(median(slept)), static_cast<long long>(percentile(slept, 90)),
                        static_cast<double>(yields) / count, static_cast<long long>(median(control)), static_cast<long long>(percentile(control, 75)));
            if (median(slept) < bound) return;
            check(round < 2, what);
        }
    };
    precise_sleeps(30, 100, slack(200), "a 30 us sleep is about 30 us");
    precise_sleeps(5000, 8, slack(6000), "a 5 ms sleep is 5 ms");
    rr7::give_up_core();

    // A doorbell rung by every change: its waiter parks for long, and wakes once a ring.
    rr7::Doorbell bell;
    std::atomic<int> value{0};
    constexpr rr7::WaitPlan kRung{.spin = std::chrono::microseconds(20), .yielding = std::chrono::microseconds(20), .park = 100ms};
    std::array<std::atomic<int64_t>, 21> rung_at{};  // (when ring i was made: stored before the value, published by it)
    std::vector<int64_t> latency;
    Clock::duration waited{};
    std::atomic<int> done{0};
    std::thread ringer([&] {
        for (int i = 1; i <= 20; ++i) {
            until([&] { return done.load() == i - 1 && bell.waited_on(); }, "the doorbell's waiter parks");
            std::this_thread::sleep_for(2ms);
            rung_at[static_cast<size_t>(i)].store(micros(Clock::now().time_since_epoch()), std::memory_order_relaxed);
            value.store(i, std::memory_order_release);
            bell.ring();
        }
    });
    for (int i = 1; i <= 20; ++i) {
        const auto since = Clock::now();
        check(bell.wait([&] { return value.load(std::memory_order_acquire) >= i; }, since, Clock::time_point::max(), kRung), "the doorbell's wait came");
        waited += Clock::now() - since;
        latency.push_back(micros(Clock::now().time_since_epoch()) - rung_at[static_cast<size_t>(i)].load(std::memory_order_relaxed));
        done = i;
    }
    ringer.join();
    const int64_t rung_host = park_late_us(std::chrono::microseconds(1000));  // (its waiter parks, and is run again when rung)
    std::printf("a rung doorbell: 20 waits, %llu wake-ups, %llu rings, %lld us from ring to waking (median), %lld us (most); the host %lld us late\n",
                static_cast<unsigned long long>(bell.wakeups()), static_cast<unsigned long long>(bell.rings()), static_cast<long long>(median(latency)),
                static_cast<long long>(std::ranges::max(latency)), static_cast<long long>(rung_host));
    // (Once a ring, and a few more; and once a park, 100 ms, that runs out: none unless a busy host runs the ringer late.)
    check(bell.wakeups() <= 25 + static_cast<uint64_t>(waited / kRung.park), "a waiter wakes about once a ring");
    check(median(latency) < 2000 + rung_host, "a rung waiter wakes soon");

    // A change nobody rings for (the game's own store, as of put): seen within microseconds while the waiter yields (its
    // first 2 ms), within a park (1 ms) after; the yields and wake-ups it costs are counted. Which of the two the store
    // fell in is the store's own time: a busy host can run the writer of the 1 ms one after the yields are over.
    for (const auto after : {std::chrono::microseconds(1000), std::chrono::microseconds(10000)}) {
        for (int attempt = 0;; ++attempt) {
            rr7::Doorbell quiet;
            std::atomic<int> word{0};
            std::atomic<int64_t> stored_at{0};
            const auto from = Clock::now();
            const uint64_t yields_before = rr7::host_yields();
            std::thread writer([&] {
                rr7::sleep_until_precisely(from + after);
                stored_at.store(micros(Clock::now().time_since_epoch()), std::memory_order_relaxed);
                word.store(1, std::memory_order_release);  // (publishes stored_at)
            });
            check(quiet.wait([&] { return word.load(std::memory_order_acquire) == 1; }, from), "the unrung wait came");
            const auto seen_at = Clock::now();
            const int64_t seen = micros(seen_at.time_since_epoch()) - stored_at.load(std::memory_order_relaxed);
            const uint64_t yielded = rr7::host_yields() - yields_before;
            writer.join();
            // (Stored within the yields, less the time of a look the waiter may just have made before it parked.)
            const int64_t stored_after = stored_at.load(std::memory_order_relaxed) - micros(from.time_since_epoch());
            const bool yielding = stored_after < 1800;
            const int64_t host = yielding ? precise_late_us(std::chrono::microseconds(100)) : park_late_us(std::chrono::microseconds(1000));
            const double ms = static_cast<double>(after.count()) / 1000;
            std::printf("an unrung store after %.0f ms (made at %lld us): seen %lld us after it; %.0f yields and %.1f wake-ups a millisecond of "
                        "waiting; the host %lld us late\n",
                        ms, static_cast<long long>(stored_after), static_cast<long long>(seen), static_cast<double>(yielded) / ms,
                        static_cast<double>(quiet.wakeups()) / ms, static_cast<long long>(host));
            // (Parked a millisecond at a time once its 2 ms of yields are past, never woken sooner by itself: a busy host
            // that runs the writer late only makes the wait, and the parks, longer.)
            const int64_t parks = std::max<int64_t>(0, micros(seen_at - from) - 2000) / 1000;
            check(quiet.wakeups() <= static_cast<uint64_t>(parks) + 3, "an unrung wait parks after its yields");
            if (seen < slack(yielding ? 200 : 3000) + host) break;
            check(attempt < 2, "an unrung change is seen soon");
        }
    }

    // A wait that runs out.
    for (int attempt = 0;; ++attempt) {
        rr7::Doorbell late;
        const auto from = Clock::now();
        check(!late.wait([] { return false; }, from, from + 5ms), "a wait that never comes runs out");
        const auto took = Clock::now() - from;
        check(took >= 5ms, "a wait that runs out is never short");
        const int64_t host = park_late_us(std::chrono::microseconds(3000));  // (yields for 2 ms, then parks)
        if (micros(took) < 50000 + host) break;
        std::printf("a wait of 5 ms ran out after %lld us; the host %lld us late\n", static_cast<long long>(micros(took)), static_cast<long long>(host));
        check(attempt < 2, "a wait that runs out does so on time");
    }
}

// The vertical blank's thread asleep behind the RSX's (gcm.cpp), and the plan of a hold's wait. Orders and counts only,
// which hold however busy the machine is.
void behind() {
    using Clock = std::chrono::steady_clock;
    for (int i = 0; i < 20; ++i) {
        const auto when = Clock::now() + std::chrono::microseconds(1500 + 130 * i);
        rr7::sleep_until_on_time(when);
        check(Clock::now() >= when, "a sleep on time is never short");
    }
    rr7::Doorbell bell;
    std::atomic<int> waits{0}, past{0}, asked{0};
    // Followed: it goes on after the other's work, never before the time, without a yield of its own.
    constexpr int kRounds = 30;
    std::array<Clock::time_point, kRounds + 1> due;
    const auto start = Clock::now() + 10ms;
    for (int n = 1; n <= kRounds; ++n) due[static_cast<size_t>(n)] = start + n * 5ms;
    std::thread other([&] {
        for (int n = 1; n <= kRounds; ++n) {
            waits = n;
            rr7::sleep_until_on_time(due[static_cast<size_t>(n)]);
            // (One round in three it isn't done until it is waited for in that round: on a full computer the waiter could
            // come after it was done in every round, and nothing was followed. Ten seconds at most, should it never wait.)
            if (n % 3 == 0) {
                const auto most = Clock::now() + 10s;
                while (!(asked.load() == n && bell.waited_on()) && Clock::now() < most) std::this_thread::sleep_for(std::chrono::microseconds(100));
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(n % 3 * 100));
            }
            past = n;
            bell.ring();
        }
    });
    int followed = 0;
    for (int n = 1; n <= kRounds; ++n) {
        const auto when = due[static_cast<size_t>(n)];
        while (waits.load() < n) std::this_thread::sleep_for(std::chrono::microseconds(100));  // (the other may start late)
        asked = n;
        const auto got = bell.sleep_behind([&] { return waits.load() == n && past.load() < n; }, [&] { return past.load() >= n; }, when, Clock::time_point::max());
        check(Clock::now() >= when, "never before the time");
        check(!got.followed || (got.came && past.load() >= n), "behind the other's work");
        followed += got.followed;
    }
    other.join();
    std::printf("%d of %d followed, %llu wake-ups\n", followed, kRounds, static_cast<unsigned long long>(bell.wakeups()));
    check(followed >= kRounds / 3, "the other is seen to wait");
    check(bell.wakeups() <= static_cast<uint64_t>(2 * followed), "asleep until the ring");
    // Not followed: a plain sleep. Followed, and the other never done: until the limit, and says so.
    auto when = Clock::now() + 3ms;
    auto got = bell.sleep_behind([] { return false; }, [] { return true; }, when, when + 5ms);
    check(!got.followed && !got.came && Clock::now() >= when, "nobody to follow");
    when = Clock::now() + 3ms;
    got = bell.sleep_behind([] { return true; }, [] { return false; }, when, when + 5ms);
    check(got.followed && !got.came && Clock::now() >= when + 5ms, "the other not done in time");
    // Done before the time (as no RSX is): the time is waited for all the same.
    when = Clock::now() + 20ms;
    got = bell.sleep_behind([] { return true; }, [] { return true; }, when, when + 5ms);
    check(got.came && Clock::now() >= when, "the time is never cut short");

    // Brief parks: no yields; a store nobody rings for is still seen, and the parks are no more than fit.
    std::atomic<int> word{0};
    std::thread writer([&] {
        std::this_thread::sleep_for(8ms);
        word = 1;
    });
    const uint64_t yields = rr7::host_yields(), wakeups = bell.wakeups();
    const auto from = Clock::now();
    check(bell.wait([&] { return word.load() == 1; }, from, Clock::time_point::max(), {.brief = std::chrono::microseconds(250)}), "an unrung store is seen");
    const auto took = micros(Clock::now() - from);
    writer.join();
    check(rr7::host_yields() == yields, "no yields");
    check(bell.wakeups() - wakeups <= 8 + static_cast<uint64_t>(took) / 1000 + 1, "2 ms of brief parks, then long ones");
}

// The timer's floor from made-up measures (no clock: what a busy host does to them is given, not waited for). A start-up
// measured on a busy machine (all nine sleeps 82 to 178 ms late) is held to the ceiling and gives way to the waits that
// follow within a window of them; a few late waits among good ones move it not at all; a timer that really is later
// raises it; and the live floor stays within the bounds.
void timer_floor_estimate() {
    using std::chrono::nanoseconds;
    constexpr nanoseconds ceiling = 4ms, good = 500us, expected = good + good / 8;
    constexpr size_t window = rr7::TimerFloorEstimate::kWindow;

    rr7::TimerFloorEstimate busy(ceiling);
    check(busy.floor() == ceiling, "no measures: the ceiling");
    for (int i = 0; i < 9; ++i) busy.add(i % 2 ? 82ms : 178ms);
    check(busy.floor() == ceiling, "a start-up measured on a busy machine is held to the ceiling");
    nanoseconds before = busy.floor();
    size_t taken = 0;
    for (; taken < window && busy.floor() != expected; ++taken) {
        busy.add(good);
        check(busy.floor() <= before, "good measures never raise the floor");
        before = busy.floor();
    }
    std::printf("a busy start-up gave way after %zu good waits\n", taken);
    check(busy.floor() == expected, "a busy start-up gives way to the waits that follow, within a window of them");

    rr7::TimerFloorEstimate mixed(ceiling);
    for (int i = 0; i < 9; ++i) mixed.add(i < 7 ? good : 150ms);
    check(mixed.floor() == expected, "two late sleeps of nine at start-up don't move the floor");

    rr7::TimerFloorEstimate steady(ceiling);
    for (size_t i = 0; i < window; ++i) steady.add(good);
    for (int i = 0; i < 4; ++i) steady.add(30ms);
    check(steady.floor() == expected, "a burst of four late waits in a window doesn't move the floor");
    for (size_t i = 0; i < window; ++i) steady.add(good);
    check(steady.floor() == expected, "and is forgotten");

    rr7::TimerFloorEstimate later(ceiling);
    for (size_t i = 0; i < window; ++i) later.add(good);
    for (size_t i = 0; i < window; ++i) later.add(1ms);
    check(later.floor() == nanoseconds(1ms) + nanoseconds(1ms) / 8, "a timer that is later raises the floor");
    for (size_t i = 0; i < window; ++i) later.add(-5us);
    check(later.floor() == rr7::TimerFloorEstimate::kLeast, "never below the least floor (early wakes count as on time)");

    const nanoseconds live = rr7::timer_floor();
    std::printf("the host's timer floor: %lld us\n", static_cast<long long>(micros(live)));
    check(live >= rr7::TimerFloorEstimate::kLeast && live <= 20ms, "the live floor within its bounds");
    // (The live floor follows the precise waits: some of them, each longer than it, still end on time and never short.)
    for (int i = 0; i < 10; ++i) {
        const auto from = std::chrono::steady_clock::now();
        rr7::sleep_until_precisely(from + 5ms);
        check(std::chrono::steady_clock::now() - from >= 5ms, "a precise sleep is never short");
    }
    const nanoseconds after = rr7::timer_floor();
    std::printf("after ten 5 ms sleeps: %lld us\n", static_cast<long long>(micros(after)));
    check(after >= rr7::TimerFloorEstimate::kLeast && after <= 20ms, "the live floor stays within its bounds");
}

// RR7_FREE_THREADS: no tokens; every thread runs at once.
void free_threads() {
    rr7::configure_scheduler(2, true);
    std::atomic<int> running{0};
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < 5; ++i)
        threads.push_back(guest(300 + i, 100, [&] {
            check(!rr7::holds_core(), "no tokens with free threads");
            ++running;
            until([&] { return running.load() == 5; }, "every thread runs at once with free threads");
        }));
    join(threads);
    check(rr7::threads_run_freely(), "free threads reported");
}

// ---------------------------------------------------------------- waking orders

constexpr uint32_t kAttribute = 0x100, kOut = 0x200, kLwMutex = 0x300, kLwAttribute = 0x340;

// Three waiters, of priorities 3, 1 and 2, start waiting in that order; `wait` is what each calls (it records itself
// once it has what it waited for), `wake` what wakes the next. Woken by priority, the order is 22, 23, 21; first come,
// 21, 22, 23.
void three_waiters(const std::function<void(uint32_t)>& wait, const std::function<void()>& wake, bool by_priority, const char* what) {
    std::vector<std::thread> threads;
    uint64_t waits = rr7::waits_begun();
    for (const auto& [id, priority] : {std::pair{21u, 3}, {22u, 1}, {23u, 2}}) {
        threads.push_back(guest(id, priority, [id, &wait] { wait(id); }));
        ++waits;
        until([waits] { return rr7::waits_begun() == waits; }, "a waiter waits");
    }
    for (size_t n = 1; n <= 3; ++n) {
        wake();
        until([n] { return recorded() >= n; }, "a waiter is woken");  // (a mutex's waiter hands it on to the next by itself)
    }
    join(threads);
    if (by_priority) expect({22, 23, 21}, what);
    else expect({21, 22, 23}, what);
}

void sync_set_up() {
    rr7::configure_scheduler(64, false, false);  // (tokens enough for all: only the objects' order is tested)
    become_guest(500);
}

void mutex_order(uint32_t protocol) {
    sync_set_up();
    rr7::store32(kAttribute, protocol);
    rr7::store32(kAttribute + 4, 0x20);
    check(sc(100, {kOut, kAttribute}) == rr7::kOk, "sys_mutex_create");
    const uint32_t mutex = rr7::load32(kOut);
    check(sc(102, {mutex, 0}) == rr7::kOk, "the first lock");
    three_waiters(
        [mutex](uint32_t id) {
            check(sc(102, {mutex, 0}) == rr7::kOk, "a waiter's lock");
            record(id);
            check(sc(104, {mutex}) == rr7::kOk, "a waiter's unlock");
        },
        [mutex, first = true]() mutable {
            if (first) check(sc(104, {mutex}) == rr7::kOk, "the first unlock");  // (each waiter then hands it on)
            first = false;
        },
        protocol == rr7::kSyncPriority, "a mutex's waiters");
    check(sc(103, {mutex}) == rr7::kOk && sc(104, {mutex}) == rr7::kOk, "the mutex free at the end");
    check(sc(102, {mutex, 1000}) == rr7::kOk, "a lock with a timeout, free");
    std::vector<std::thread> threads;
    threads.push_back(guest(30, 30, [mutex] { check(sc(102, {mutex, 20000}) == rr7::kEtimedout, "a lock that times out"); }));
    join(threads);
    check(sc(104, {mutex}) == rr7::kOk, "still the owner after another's timeout");
}

// What the synchronisation calls cost (not in ctest: `ridgeracer7_sched_test bench-sync`), as the game's code makes them: a
// call with nobody else at the object, one of several objects in turn, and a thread woken by another's post and back.
void bench_sync() {
    using Clock = std::chrono::steady_clock;
    sync_set_up();
    constexpr int kRounds = 1000000;
    const auto each = [](const char* what, int rounds, const std::function<void(int)>& body) {
        // (In short pieces, the quickest told, and the middle one: a busy machine disturbs most of them, not all.)
        constexpr int kPieces = 200;
        std::vector<double> pieces;
        for (int piece = 0; piece < kPieces; ++piece) {
            const auto from = Clock::now();
            body(rounds / kPieces);
            pieces.push_back(std::chrono::duration<double, std::nano>(Clock::now() - from).count() / (rounds / kPieces));
        }
        std::ranges::sort(pieces);
        std::printf("%s: %.1f ns (median %.1f)\n", what, pieces.front(), pieces[kPieces / 2]);
    };
    rr7::store32(kAttribute, rr7::kSyncPriority);
    rr7::store32(kAttribute + 4, 0x20);
    std::array<uint32_t, 40> mutexes{};
    for (uint32_t& m : mutexes) {
        check(sc(100, {kOut, kAttribute}) == rr7::kOk, "sys_mutex_create");
        m = rr7::load32(kOut);
    }
    const Handler lock = system_call(102), unlock = system_call(104), post = system_call(94), wait = system_call(92);
    Cpu c;
    each("a mutex locked and let go, one of forty in turn", kRounds, [&](int n) {
        for (int i = 0; i < n; ++i) {
            const uint32_t m = mutexes[static_cast<size_t>(i) % mutexes.size()];
            c.r[3] = m, c.r[4] = 0;
            lock(c);
            c.r[3] = m;
            unlock(c);
        }
    });
    rr7::store32(kLwAttribute, rr7::kSyncPriority);
    rr7::store32(kLwAttribute + 4, 0x10);
    check(lw("sys_lwmutex_create", {kLwMutex, kLwAttribute}) == rr7::kOk, "sys_lwmutex_create");
    const Handler lw_lock = import("sys_lwmutex_lock"), lw_unlock = import("sys_lwmutex_unlock");
    each("a lightweight mutex locked and let go", kRounds, [&](int n) {
        for (int i = 0; i < n; ++i) {
            c.r[3] = kLwMutex, c.r[4] = 0;
            lw_lock(c);
            c.r[3] = kLwMutex;
            lw_unlock(c);
        }
    });
    check(sc(90, {kOut, kAttribute, 0, 10}) == rr7::kOk, "sys_semaphore_create");
    const uint32_t there = rr7::load32(kOut);
    check(sc(90, {kOut, kAttribute, 0, 10}) == rr7::kOk, "sys_semaphore_create");
    const uint32_t back = rr7::load32(kOut);
    each("a semaphore posted and waited for, nobody else there", kRounds, [&](int n) {
        for (int i = 0; i < n; ++i) {
            c.r[3] = there, c.r[4] = 1;
            post(c);
            c.r[3] = there, c.r[4] = 0;
            wait(c);
        }
    });
    constexpr int kTurns = 20000;
    std::vector<std::thread> threads;
    threads.push_back(guest(2, 400, [&] {
        for (int i = 0; i < kTurns; ++i) {
            sc(92, {there, 0});
            sc(94, {back, 1});
        }
    }));
    each("another thread woken by a post, and its post waited for", kTurns, [&](int n) {
        for (int i = 0; i < n; ++i) {
            sc(94, {there, 1});
            sc(92, {back, 0});
        }
    });
    join(threads);
}

void semaphore_order(uint32_t protocol) {
    sync_set_up();
    rr7::store32(kAttribute, protocol);
    check(sc(90, {kOut, kAttribute, 0, 10}) == rr7::kOk, "sys_semaphore_create");
    const uint32_t semaphore = rr7::load32(kOut);
    three_waiters(
        [semaphore](uint32_t id) {
            check(sc(92, {semaphore, 0}) == rr7::kOk, "a waiter's wait");
            record(id);
        },
        [semaphore] { check(sc(94, {semaphore, 1}) == rr7::kOk, "a post"); }, protocol == rr7::kSyncPriority, "a semaphore's waiters");
    check(sc(93, {semaphore}) == rr7::kEbusy, "every post taken by a waiter");
}

void lwmutex_order(uint32_t protocol) {
    sync_set_up();
    rr7::store32(kLwAttribute, protocol);
    rr7::store32(kLwAttribute + 4, 0x20);
    check(lw("sys_lwmutex_create", {kLwMutex, kLwAttribute}) == rr7::kOk, "sys_lwmutex_create");
    check(lw("sys_lwmutex_lock", {kLwMutex, 0}) == rr7::kOk, "the first lock");
    three_waiters(
        [](uint32_t id) {
            check(lw("sys_lwmutex_lock", {kLwMutex, 0}) == rr7::kOk, "a waiter's lock");
            check(rr7::load32(kLwMutex) == id && rr7::load32(kLwMutex + 12) == 1, "the structure names the owner handed the mutex");
            record(id);
            check(lw("sys_lwmutex_unlock", {kLwMutex}) == rr7::kOk, "a waiter's unlock");
        },
        [first = true]() mutable {
            if (first) {
                check(lw("sys_lwmutex_destroy", {kLwMutex}) == rr7::kEbusy && rr7::load32(kLwMutex + 4) == 3,
                      "the structure counts all queued waiters");
                check(lw("sys_lwmutex_unlock", {kLwMutex}) == rr7::kOk, "the first unlock");
            }
            first = false;
        },
        protocol == rr7::kSyncPriority, "a lightweight mutex's waiters");
    check(rr7::load32(kLwMutex) == 0xFFFFFFFFu && rr7::load32(kLwMutex + 4) == 0, "free with no waiters at the end");
}

// A condition's waiters are woken in its mutex's order, each returning with the mutex.
void cond_priority() {
    sync_set_up();
    rr7::store32(kAttribute, rr7::kSyncPriority);
    rr7::store32(kAttribute + 4, 0x10);  // (recursive: each waiter holds it twice)
    check(sc(100, {kOut, kAttribute}) == rr7::kOk, "sys_mutex_create");
    const uint32_t mutex = rr7::load32(kOut);
    check(sc(105, {kOut + 4, mutex, kAttribute + 0x40}) == rr7::kOk, "sys_cond_create");
    const uint32_t cond = rr7::load32(kOut + 4);
    three_waiters(
        [mutex, cond](uint32_t id) {
            check(sc(102, {mutex, 0}) == rr7::kOk && sc(102, {mutex, 0}) == rr7::kOk, "a waiter locks twice");
            check(sc(107, {cond, 0}) == rr7::kOk, "a waiter's wait");
            record(id);
            check(sc(104, {mutex}) == rr7::kOk && sc(104, {mutex}) == rr7::kOk, "held twice again after the wait");
            check(sc(104, {mutex}) == rr7::kEperm, "and no more");
        },
        [mutex, cond] {
            check(sc(102, {mutex, 0}) == rr7::kOk, "the signaller locks");
            check(sc(108, {cond}) == rr7::kOk, "a signal");
            check(sc(104, {mutex}) == rr7::kOk, "the signaller unlocks");
        },
        true, "a condition's waiters");
    check(sc(106, {cond}) == rr7::kOk, "sys_cond_destroy with nobody waiting");
}

// A wait that times out returns with the mutex all the same, once it is free.
void cond_timeout() {
    sync_set_up();
    rr7::store32(kAttribute, rr7::kSyncFifo);
    rr7::store32(kAttribute + 4, 0x20);
    check(sc(100, {kOut, kAttribute}) == rr7::kOk, "sys_mutex_create");
    const uint32_t mutex = rr7::load32(kOut);
    check(sc(105, {kOut + 4, mutex, kAttribute + 0x40}) == rr7::kOk, "sys_cond_create");
    const uint32_t cond = rr7::load32(kOut + 4);
    std::vector<std::thread> threads;
    const uint64_t waits = rr7::waits_begun();
    threads.push_back(guest(40, 40, [mutex, cond] {
        check(sc(102, {mutex, 0}) == rr7::kOk, "the waiter locks");
        check(sc(107, {cond, 200000}) == rr7::kEtimedout, "a wait that times out");
        record(40);
        check(sc(104, {mutex}) == rr7::kOk, "the waiter owns the mutex after its timeout");
    }));
    until([waits] { return rr7::waits_begun() == waits + 1; }, "the waiter waits");
    check(sc(102, {mutex, 0}) == rr7::kOk, "taken while it waits");
    // (The wait is long enough that a busy machine still takes the mutex before it runs out: at 20 ms, one in ten runs
    // under a full test suite let the waiter time out and take it first.)
    std::this_thread::sleep_for(300ms);  // (its time runs out: it waits for the mutex now)
    check(recorded() == 0, "no return without the mutex");
    check(sc(104, {mutex}) == rr7::kOk, "let go");
    join(threads);
    expect({40}, "the timed-out waiter returned");
}

void sync_edges() {
    rr7::ObjectTable<int> exhausted(UINT32_MAX - 1);
    check(exhausted.add(std::make_shared<int>(1)) == UINT32_MAX - 1 && exhausted.remove(UINT32_MAX - 1),
          "an object can use and release the penultimate ID");
    check(exhausted.add(std::make_shared<int>(2)) == UINT32_MAX && !exhausted.add(std::make_shared<int>(3)) &&
          !exhausted.add(std::make_shared<int>(4)) && !exhausted.find(UINT32_MAX - 1),
          "object IDs remain exhausted after the last ID and a stale ID stays invalid");
    sync_set_up();
    rr7::store32(kAttribute, 0);
    rr7::store32(kAttribute + 4, 0x20);
    check(sc(100, {kOut, kAttribute}) == rr7::kEinval, "unsupported mutex protocol");
    check(sc(90, {kOut, kAttribute, 0, 1}) == rr7::kEinval, "unsupported semaphore protocol");
    rr7::store32(kAttribute, rr7::kSyncFifo);
    check(sc(100, {UINT32_MAX, kAttribute}) == rr7::kEfault && sc(100, {kOut, UINT32_MAX - 3}) == rr7::kEfault,
          "the mutex ID and both attribute fields must fit in the guest address space");
    check(sc(90, {UINT32_MAX, kAttribute, 0, 1}) == rr7::kEfault && sc(90, {kOut, UINT32_MAX, 0, 1}) == rr7::kEfault,
          "the semaphore ID and protocol must fit in the guest address space");
    check(sc(90, {kOut, kAttribute, 0, INT32_MAX}) == rr7::kOk, "create a maximum-size semaphore");
    const uint32_t semaphore = rr7::load32(kOut);
    check(sc(94, {semaphore, 0}) == rr7::kEinval, "posting zero tokens is invalid");
    check(sc(114, {semaphore, 0}) == rr7::kEfault && sc(114, {semaphore, UINT32_MAX}) == rr7::kEfault,
          "get_value checks its output pointer");
    rr7::store64(kOut + 8, 77);
    check(sc(145, {kOut + 8, UINT32_MAX - 3}) == rr7::kEfault && rr7::load64(kOut + 8) == 77,
          "the clock validates both output fields before writing either");
    check(sc(145, {kOut + 8, kOut + 16}) == rr7::kOk && rr7::load64(kOut + 16) < 1'000'000'000,
          "the clock reports a normalized nanosecond field");
    const auto waiting_count = rr7::waits_begun();
    auto sleeper = guest(60, 50, [semaphore] {
        check(sc(92, {semaphore, 0}) == rr7::kOk, "the large semaphore wakes a waiter");
    });
    until([&] { return rr7::waits_begun() == waiting_count + 1; }, "semaphore waiter in queue");
    check(sc(94, {semaphore, 1}) == rr7::kOk, "a waiting thread does not overflow maximum capacity");
    sleeper.join();

    check(sc(100, {kOut, kAttribute}) == rr7::kOk, "create a condition's mutex");
    const uint32_t mutex = rr7::load32(kOut);
    check(sc(105, {0, mutex, kAttribute + 0x40}) == rr7::kEfault &&
          sc(105, {UINT32_MAX, mutex, kAttribute + 0x40}) == rr7::kEfault, "condition creation checks its output");
    check(sc(105, {kOut, mutex, kAttribute + 0x40}) == rr7::kOk, "create a condition");
    const uint32_t cond = rr7::load32(kOut);
    std::vector<std::thread> waiters;
    const auto first_wait = rr7::waits_begun();
    for (uint32_t i = 0; i < 3; ++i) {
        waiters.push_back(guest(61 + i, 50, [i, mutex, cond] {
            check(sc(102, {mutex, 0}) == rr7::kOk, "a waiter takes the mutex");
            check(sc(107, {cond, 0}) == rr7::kOk, "the broadcast wakes every waiter");
            record(i);
            check(sc(104, {mutex}) == rr7::kOk, "the waiter owns the mutex again");
        }));
        until([&] { return rr7::waits_begun() == first_wait + i + 1; }, "condition waiter in queue");
    }
    check(sc(102, {mutex, 0}) == rr7::kOk && sc(109, {cond}) == rr7::kOk, "broadcast while the mutex is held");
    check(recorded() == 0 && sc(104, {mutex}) == rr7::kOk, "all signalled threads wait to regain the mutex");
    join(waiters);
    expect({0, 1, 2}, "the broadcast preserves FIFO order");
    check(sc(106, {cond}) == rr7::kOk && sc(106, {cond}) == rr7::kEsrch && sc(101, {mutex}) == rr7::kOk,
          "the condition releases its parent mutex exactly once");

    for (uint32_t i = 0; i < 32; ++i) {
        check(sc(90, {kOut, kAttribute, 0, 1}) == rr7::kOk, "create a semaphore for the close race");
        const uint32_t raced = rr7::load32(kOut);
        std::atomic<bool> start{false};
        uint64_t waited = 0;
        auto guest_thread = guest(100 + i, 50, [&] {
            while (!start.load()) std::this_thread::yield();
            waited = sc(92, {raced, 0});
        });
        start = true;
        const auto destroyed = sc(91, {raced});
        if (destroyed == rr7::kEbusy) check(sc(94, {raced, 1}) == rr7::kOk, "wake a guest that won the race");
        guest_thread.join();
        check((destroyed == rr7::kOk && waited == rr7::kEsrch) ||
              (destroyed == rr7::kEbusy && waited == rr7::kOk), "a waiter can never enter a closed semaphore");
        if (destroyed == rr7::kEbusy) check(sc(91, {raced}) == rr7::kOk, "destroy after the waiter completes");
    }
}

void events_order(uint32_t protocol) {
    sync_set_up();
    rr7::store32(kAttribute, protocol);
    rr7::store32(kAttribute + 4, 1);
    check(sc(134, {kOut, 3, 0}) == rr7::kEinval && sc(134, {kOut, 2, 0}) == rr7::kEinval, "ports to other processes are refused, and don't end the game");
    check(sc(128, {kOut, kAttribute, 0, 16}) == rr7::kOk, "sys_event_queue_create");
    const uint32_t queue = rr7::load32(kOut);
    std::mutex mutex;
    std::vector<uint64_t> data;
    uint64_t sent = 0;
    three_waiters(
        [&, queue](uint32_t id) {
            const Cpu c = call(system_call(130), {queue, 0, 0});
            check(c.r[3] == rr7::kOk && c.r[4] == 0x55, "a receive");
            {
                const std::lock_guard lock(mutex);
                data.push_back(c.r[5]);
            }
            record(id);
        },
        [&, queue] { check(rr7::send_event(queue, {0x55, ++sent, 0, 0}) == rr7::kOk, "a send"); }, protocol == rr7::kSyncPriority, "an event queue's receivers");
    check(data == std::vector<uint64_t>{1, 2, 3}, "each woken receiver got the next event");
    // With nobody waiting, events are queued, up to the size.
    for (uint64_t i = 0; i < 16; ++i) check(rr7::send_event(queue, {1, i, 0, 0}) == rr7::kOk, "queued");
    check(rr7::send_event(queue, {1, 16, 0, 0}) == rr7::kEbusy, "full");
    for (uint64_t i = 0; i < 16; ++i) check(call(system_call(130), {queue, 0, 0}).r[5] == i, "received in order");
    check(sc(130, {queue, 0, 1000}) == rr7::kEtimedout, "a receive that times out");
}

void events_cancel() {
    sync_set_up();
    rr7::store32(kAttribute, rr7::kSyncFifo);
    rr7::store32(kAttribute + 4, 1);
    check(sc(128, {kOut, kAttribute, 0, 4}) == rr7::kOk, "sys_event_queue_create");
    const uint32_t queue = rr7::load32(kOut);
    std::vector<std::thread> threads;
    const uint64_t waits = rr7::waits_begun();
    for (uint32_t i = 0; i < 2; ++i)
        threads.push_back(guest(50 + i, 50, [queue] {
            check(sc(130, {queue, 0, 0}) == rr7::kEcanceled, "woken as cancelled");
            record(1);
        }));
    until([waits] { return rr7::waits_begun() == waits + 2; }, "the receivers wait");
    check(sc(129, {queue, 2}) == rr7::kEinval, "unrecognized event queue destroy mode");
    check(sc(129, {queue, 0}) == rr7::kEbusy, "normal destruction refuses to cancel waiters");
    check(sc(129, {queue, 1}) == rr7::kOk, "forced destruction cancels both receivers");
    join(threads);
    check(recorded() == 2, "both receivers woken");
    check(sc(130, {queue, 0, 0}) == rr7::kEsrch, "the queue is gone");
}

void events_attributes() {
    sync_set_up();
    constexpr uint64_t key = 0x1243;
    rr7::store32(kAttribute, 0);
    rr7::store32(kAttribute + 4, 1);
    check(sc(128, {kOut, kAttribute, key, 4}) == rr7::kEinval, "bad protocol is reported to the caller");
    rr7::store32(kAttribute, rr7::kSyncFifo);
    rr7::store32(kAttribute + 4, 3);
    check(sc(128, {kOut, kAttribute, key, 4}) == rr7::kEinval, "bad queue type is rejected");
    rr7::store32(kAttribute + 4, 1);
    check(sc(128, {kOut, kAttribute, key, 4}) == rr7::kOk, "create a keyed queue");
    const uint32_t id = rr7::load32(kOut);
    check(rr7::event_queue_type(id) == rr7::kEventQueuePpu, "a PPU queue retains its type");
    rr7::store32(kOut + 4, 0x11223344);
    check(sc(128, {kOut + 4, kAttribute, key, 4}) == rr7::kEexist &&
          rr7::event_queue_by_key(key) == id && rr7::load32(kOut + 4) == 0x11223344,
          "a duplicate leaves the original queue and the caller's output unchanged");
    rr7::destroy_event_queue(id);
    check(rr7::event_queue_by_key(key) == 0 && !rr7::event_queue_type(id), "destroying via the runtime releases the key and queue ID");
    check(sc(128, {kOut, kAttribute, key, 4}) == rr7::kOk && rr7::load32(kOut) != id, "a released key can be reused");
    const uint32_t replacement = rr7::load32(kOut);
    check(sc(134, {kOut + 4, 0, 0}) == rr7::kEinval, "invalid port type");
    check(sc(134, {kOut + 4, 1, 0x77}) == rr7::kOk, "create a local port");
    const uint32_t port = rr7::load32(kOut + 4);
    check(sc(136, {port, replacement}) == rr7::kOk && sc(135, {port}) == rr7::kEisconn, "a connected port cannot be destroyed");
    check(sc(138, {port, 3, 4, 5}) == rr7::kOk, "send a local event from the port");
    const auto event = call(system_call(130), {replacement, 0, 1000});
    check(event.r[3] == rr7::kOk && event.r[4] == 0x77 && event.r[7] == 5, "local event data is preserved");
    check(sc(137, {port}) == rr7::kOk && sc(135, {port}) == rr7::kOk && sc(138, {port, 0, 0, 0}) == rr7::kEsrch,
          "destroyed ports cannot send");
    rr7::store32(kAttribute + 4, rr7::kEventQueueSpu);
    check(sc(128, {kOut, kAttribute, 0, 4}) == rr7::kOk && rr7::event_queue_type(rr7::load32(kOut)) == rr7::kEventQueueSpu,
          "an SPU queue retains its type");
    const uint32_t spu_queue = rr7::load32(kOut);
    check(rr7::send_event(spu_queue, {0x89, 3, 4, 5}) == rr7::kOk, "queue an event for an SPU");
    const auto result = sc(130, {spu_queue, 0, 1000});
    check(result == rr7::kEinval, "a PPU cannot receive from an SPU queue");
    if (result == rr7::kEinval) {
        rr7::Event queued{};
        check(rr7::receive_event(spu_queue, queued) == rr7::kOk && queued.source == 0x89 && queued.data3 == 5,
              "the SPU event remains queued after the rejected receive");
    }
}

// ---------------------------------------------------------------- no deadlock

// A mutex's quick ways (owner_word.hpp: taken and let go without its lock while nobody waits) mixed with everything that
// goes under the lock: eight threads at one mutex and one lightweight mutex, all running at once, by locks that wait, time
// out within microseconds or only try, recursion, and a condition variable's waits, timeouts and signals. Two owners at
// once, a waiter never woken (a hang) or a mark left behind (the mutex not free at the end) fail.
void owner_races() {
    rr7::configure_scheduler(64, false, false);
    become_guest(500);
    rr7::store32(kAttribute, rr7::kSyncPriority);
    rr7::store32(kAttribute + 4, 0x10);
    check(sc(100, {kOut, kAttribute}) == rr7::kOk, "sys_mutex_create");
    const uint32_t mutex = rr7::load32(kOut);
    check(sc(105, {kOut, mutex, kAttribute + 0x40}) == rr7::kOk, "sys_cond_create");
    const uint32_t cond = rr7::load32(kOut);
    rr7::store32(kLwAttribute, rr7::kSyncFifo);
    rr7::store32(kLwAttribute + 4, 0x10);
    check(lw("sys_lwmutex_create", {kLwMutex, kLwAttribute}) == rr7::kOk, "sys_lwmutex_create");
    std::atomic<uint32_t> owner{0}, lw_owner{0};
    std::atomic<uint64_t> timed_out{0}, waited{0};
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < 8; ++i)
        threads.push_back(guest(600 + i, static_cast<int32_t>(i % 3), [&, i] {
            const auto owned = [&](std::atomic<uint32_t>& who, int spins) {
                check(who.exchange(600 + i) == 0, "a mutex had two owners at once");
                for (int n = 0; n < spins; ++n) rr7::cpu_relax();
                check(who.exchange(0) == 600 + i, "a mutex had two owners at once");
            };
            for (uint32_t n = 0; n < 6000; ++n) {
                const uint32_t kind = (n * 7 + i) % 11;
                const uint64_t got = kind == 0 ? sc(103, {mutex}) : sc(102, {mutex, kind < 4 ? 20u * kind : 0u});
                if (got == rr7::kOk) {
                    owned(owner, static_cast<int>(kind) * 4);
                    if (kind == 5) {
                        check(sc(102, {mutex, 0}) == rr7::kOk && sc(104, {mutex}) == rr7::kOk, "locked again by its owner");
                        owned(owner, 1);
                    } else if (kind == 6) {
                        const uint64_t signalled = sc(107, {cond, 50});
                        check(signalled == rr7::kOk || signalled == rr7::kEtimedout, "a condition variable's wait");
                        waited += signalled == rr7::kOk;
                        owned(owner, 1);
                    } else if (kind >= 9) {
                        check(sc(kind == 9 ? 108 : 109, {cond}) == rr7::kOk, "a signal with the mutex held");
                    }
                    check(sc(104, {mutex}) == rr7::kOk, "let go by its owner");
                } else {
                    check(got == (kind == 0 ? rr7::kEbusy : rr7::kEtimedout), "a lock not had was busy or timed out");
                    timed_out += kind != 0;
                    check(sc(104, {mutex}) == rr7::kEperm, "not let go by another");
                }
                if (kind == 8) check(sc(108, {cond}) == rr7::kOk, "a signal without the mutex");
                const uint64_t lw_got = lw("sys_lwmutex_lock", {kLwMutex, kind == 1 ? 15u : 0u});
                if (lw_got == rr7::kOk) {
                    check(rr7::load32(kLwMutex) == 600 + i && rr7::load32(kLwMutex + 12) == 1, "the structure names its owner");
                    owned(lw_owner, static_cast<int>(kind));
                    check(lw("sys_lwmutex_unlock", {kLwMutex}) == rr7::kOk, "let go by its owner");
                } else {
                    check(lw_got == rr7::kEtimedout, "a lightweight mutex's lock timed out");
                }
            }
        }));
    join(threads);
    std::printf("mutexes: %llu locks timed out, %llu waits signalled\n", static_cast<unsigned long long>(timed_out.load()), static_cast<unsigned long long>(waited.load()));
    check(rr7::load32(kLwMutex) == 0xFFFFFFFFu && rr7::load32(kLwMutex + 4) == 0 && rr7::load32(kLwMutex + 12) == 0, "the structure says nobody has it");
    check(lw("sys_lwmutex_destroy", {kLwMutex}) == rr7::kOk && lw("sys_lwmutex_lock", {kLwMutex, 0}) == rr7::kEsrch, "destroyed, and gone for a thread that used it");
    check(sc(103, {mutex}) == rr7::kOk && sc(101, {mutex}) == rr7::kEbusy && sc(104, {mutex}) == rr7::kOk, "free at the end; not destroyed while held");
    check(sc(101, {mutex}) == rr7::kEperm && sc(106, {cond}) == rr7::kOk && sc(101, {mutex}) == rr7::kOk, "destroyed once no condition variable is on it");
    check(sc(102, {mutex, 0}) == rr7::kEsrch && sc(103, {mutex}) == rr7::kEsrch && sc(104, {mutex}) == rr7::kEsrch, "gone for a thread that used it");
    rr7::end_sched_thread();
}

// A parker's wake is never lost, whether it comes before the park, during it or as its time runs out, and one that was
// taken leaves none behind: two threads hand a number to and fro, parking with and without a time.
void parker_races() {
    rr7::Parker parkers[2];
    std::atomic<int> turn{0};
    constexpr int kTurns = 8000;
    const auto play = [&](int me) {
        for (int n = me; n < kTurns; n += 2) {
            while (turn.load(std::memory_order_acquire) != n) {
                const auto until = n % 3 ? std::chrono::steady_clock::time_point::max() : std::chrono::steady_clock::now() + std::chrono::microseconds(n % 40);
                parkers[me].park_until(until);
            }
            turn.store(n + 1, std::memory_order_release);
            parkers[1 - me].unpark();
        }
    };
    std::thread other(play, 1);
    play(0);
    other.join();
    rr7::Parker quiet;
    check(!quiet.park_until(std::chrono::steady_clock::now() + 200us), "a park nobody wakes runs out");
    quiet.unpark();
    quiet.unpark();
    check(quiet.park_until(std::chrono::steady_clock::time_point::max()), "a wake given before the park ends it");
    check(!quiet.park_until(std::chrono::steady_clock::now() + 200us), "and only one");
}

// Twelve threads of four priorities on two tokens, with no lending (a token kept by a blocked thread would hang this):
// semaphores, a mutex, an event queue, sleeps and yields, every call followed by its switch point.
void stress() {
    rr7::configure_scheduler(2, false, false);
    rr7::store32(kAttribute, rr7::kSyncPriority);
    rr7::store32(kAttribute + 4, 0x20);
    check(sc(100, {kOut, kAttribute}) == rr7::kOk, "sys_mutex_create");
    const uint32_t mutex = rr7::load32(kOut);
    rr7::store32(kAttribute + 0x10, rr7::kSyncFifo);
    check(sc(90, {kOut + 4, kAttribute + 0x10, 3, 3}) == rr7::kOk, "sys_semaphore_create");
    const uint32_t semaphore = rr7::load32(kOut + 4);
    rr7::store32(kAttribute + 0x20, rr7::kSyncPriority);
    rr7::store32(kAttribute + 0x24, 1);
    check(sc(128, {kOut + 8, kAttribute + 0x20, 0, 127}) == rr7::kOk, "sys_event_queue_create");
    const uint32_t queue = rr7::load32(kOut + 8);
    std::atomic<int> running{0};
    uint64_t counter = 0;  // (under the guest mutex)
    constexpr int kThreads = 12, kRounds = 400;
    const auto guest_code = [&] {
        check(rr7::holds_core(), "back in guest code without a token");
        check(++running <= 2, "more than two threads in guest code");
        spin_for(1us);
        --running;
    };
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < kThreads; ++i)
        threads.push_back(guest(400 + i, static_cast<int32_t>(i % 4) * 100, [&, i] {
            for (int n = 0; n < kRounds; ++n) {
                guest_code();
                check(sc(92, {semaphore, 0}) == rr7::kOk, "semaphore wait");
                guest_code();
                check(sc(102, {mutex, 0}) == rr7::kOk, "mutex lock");
                guest_code();
                ++counter;
                check(sc(104, {mutex}) == rr7::kOk, "mutex unlock");
                guest_code();
                check(sc(94, {semaphore, 1}) == rr7::kOk, "semaphore post");
                guest_code();
                if ((n + static_cast<int>(i)) % 5 == 0) {
                    // (Sent before received: there is always an event to come for every receive.)
                    check(rr7::send_event(queue, {i, static_cast<uint64_t>(n), 0, 0}) == rr7::kOk, "send");
                    guest_code();
                    check(sc(130, {queue, 0, 0}) == rr7::kOk, "receive");
                    guest_code();
                }
                if (n % 7 == 0) check(sc(141, {50}) == rr7::kOk, "usleep");
                guest_code();
                rr7::yield_core();
                guest_code();
            }
        }));
    join(threads);
    check(counter == uint64_t{kThreads} * kRounds, "every round counted");
    // A relay: each thread waits for the one before it to post its semaphore, so that at every moment the one thread that
    // can go on is one that waits for a token (none would get one if a waiting thread kept its token).
    std::vector<uint32_t> relay;
    for (uint32_t i = 0; i < kThreads; ++i) {
        check(sc(90, {kOut + 0x20 + 4 * i, kAttribute + 0x10, 0, 1}) == rr7::kOk, "a relay semaphore");
        relay.push_back(rr7::load32(kOut + 0x20 + 4 * i));
    }
    std::atomic<int> passes{0};
    for (uint32_t i = 0; i < kThreads; ++i)
        threads.push_back(guest(500 + i, static_cast<int32_t>(i % 3) * 7, [&, i] {
            for (int n = 0; n < 100; ++n) {
                if (i != 0 || n != 0) check(sc(92, {relay[i], 0}) == rr7::kOk, "the relay's wait");
                guest_code();
                ++passes;
                check(sc(94, {relay[(i + 1) % kThreads], 1}) == rr7::kOk, "the relay's post");
                guest_code();
            }
        }));
    join(threads);
    check(passes.load() == kThreads * 100, "the relay went round");
    check(rr7::free_core_tokens() == 2 && rr7::threads_waiting_for_core() == 0 && rr7::lent_tokens() == 0, "both tokens back, none lent");
    owner_races();
    parker_races();
}

// ---------------------------------------------------------------- the RSX's holds

// kernel_sched.hpp's Hold, as the game and the RSX use it at the end of each frame: the RSX writes a label (a report),
// then waits at a semaphore (a hold) for the game to set it to 0. The game, seeing the label, writes the jump to the next
// frame into the word after the hold, lets the RSX go, calls into the system (where the runtime catches it up) and then
// writes over that word (the next frame's commands, in the buffer just let go). Here the RSX is late at the two worst
// moments, as a host thread the host has taken the core from: between the report and reading the hold, and after being
// let go. Each frame it must still read that frame's jump, never what the game wrote over it.
void hold() {
    rr7::Hold h;
    std::array<std::atomic<uint32_t>, 2> words{};  // the label; the word after the hold
    const auto word = [&](uint32_t address) { return words[address].load(); };
    constexpr uint32_t kFrames = 40, kOverwritten = 0xdeadbeefu;
    std::atomic<uint32_t> wrong{0}, blocked{0};
    std::thread rsx([&] {
        for (uint32_t frame = 1; frame <= kFrames; ++frame) {
            h.report();  // (before the label: the game may act on it at once)
            words[0].store(1);
            if (frame % 2) std::this_thread::sleep_for(2ms);  // (late before reading the hold)
            h.begin(0, 0, true);
            if (words[0].load() != 0) {
                h.blocked();
                ++blocked;
                while (words[0].load() != 0) std::this_thread::yield();
            }
            std::this_thread::sleep_for(frame % 3 ? 1ms : 3ms);  // (late after being let go)
            const uint32_t next = words[1].load();  // the next command's header: no hold
            h.gone_on();
            if (next != frame) ++wrong;
        }
    });
    for (uint32_t frame = 1; frame <= kFrames; ++frame) {
        until([&] { return words[0].load() == 1; }, "the RSX's label");
        if (frame % 4 == 0) std::this_thread::sleep_for(4ms);  // (sometimes after the RSX has blocked in the hold)
        words[1].store(frame);  // the jump on to the next frame
        words[0].store(0);      // the RSX let go
        h.catch_up(word, [] {});
        words[1].store(kOverwritten);  // the next frame's commands over the buffer
    }
    rsx.join();
    std::printf("hold: %u frames, the game caught up %llu times, the RSX blocked %u times\n", kFrames, static_cast<unsigned long long>(h.caught_up()), blocked.load());
    check(wrong.load() == 0, "the RSX read what the game wrote over the word after its hold");
    check(h.caught_up() > 0 && blocked.load() > 0, "both orders seen: the game catching up, and the RSX blocked before being let go");
    // A hold not let go, or none outstanding: no wait.
    h.begin(0, 5, true);
    check(!h.catch_up(word, [] {}), "a hold not let go keeps nobody waiting");
    h.gone_on();
    check(!h.catch_up(word, [] {}), "no hold outstanding, no wait");
    // The game's 5 ms poll of the label (sys_timer_usleep's kLabelPoll): ended by the report, once the RSX has gone on.
    words[0].store(0);
    std::atomic<bool> gone{false};
    using Clock = std::chrono::steady_clock;
    const auto from = Clock::now();
    std::thread reporter([&] {
        std::this_thread::sleep_for(2ms);
        h.report();
        words[0].store(1);
        gone.store(true);
        h.gone_on();
    });
    rr7::ReportPoll::sleep([&] { return words[0].load() != 0; }, from + 2s);
    check(gone.load() && Clock::now() - from < 1s, "the poll ended by the report");
    reporter.join();
    words[0].store(0);
    const auto again = Clock::now();
    rr7::ReportPoll::sleep([&] { return words[0].load() != 0; }, again + 3ms);
    check(Clock::now() - again >= 3ms, "with no report the poll sleeps its time");
}

// RR7_PROFILE_HITCH's records of waits (WaitSpan): each wait that blocked is told once, as it ends, with who ended it and
// when; one handed over before it began, or made with no hook set, is not.
std::mutex g_spans_mutex;
std::vector<rr7::WaitSpan> g_spans;
void note_span(const rr7::WaitSpan& span) {
    const std::lock_guard lock(g_spans_mutex);
    g_spans.push_back(span);
}
std::vector<rr7::WaitSpan> take_spans() {
    const std::lock_guard lock(g_spans_mutex);
    return std::exchange(g_spans, {});
}

void wait_spans() {
    rr7::configure_scheduler(1, false, false);
    rr7::set_wait_hook(note_span);
    constexpr uint32_t kWaker = 0x01000077u;
    // An object's wait, ended by another guest thread's wake.
    {
        std::mutex m;
        rr7::Waiter self;
        std::atomic<bool> queued{false};
        std::thread waker([&] {
            thread_id = kWaker;
            until([&] { return queued.load(); }, "the waiter queued");
            std::this_thread::sleep_for(3ms);
            const std::lock_guard lock(m);
            self.wake();
        });
        std::unique_lock lock(m);
        queued = true;
        check(self.wait(lock, 0) && !lock.owns_lock(), "the wait was woken, and goes on without the lock");
        waker.join();
        const auto spans = take_spans();
        check(spans.size() == 1, "one wait, one record");
        const rr7::WaitSpan& w = spans[0];
        std::printf("wait-spans: blocked %lld us, from the wake to going on %lld us\n", static_cast<long long>((w.ended - w.begun) / 1000),
                    static_cast<long long>((w.ended - w.woken) / 1000));
        check(w.kind == rr7::WaitKind::object && !w.timed_out && w.waker == kWaker, "the record names the object's wait and its waker");
        check(w.begun < w.woken && w.woken <= w.ended, "woken between its start and its end");
        check(w.ended - w.begun >= 3'000'000, "blocked for the waker's 3 ms at least");
        check(w.ended - w.woken < slack(50'000) * 1000, "going on soon after the wake");
    }
    // A wait whose time runs out: no waker, no wake.
    {
        std::mutex m;
        rr7::Waiter self;
        std::unique_lock lock(m);
        check(!self.wait(lock, 2000), "the time ran out");
        const auto spans = take_spans();
        check(spans.size() == 1 && spans[0].timed_out && spans[0].waker == 0 && spans[0].woken == 0, "a wait that timed out is told so, with nobody's wake");
        check(spans[0].ended - spans[0].begun >= 2'000'000, "it waited its 2 ms");
        // Handed over before it began (sys_cond_wait's second wait): no wait, no record.
        self.woken = true;
        check(self.wait(lock, 0), "a wait handed over already");
        check(take_spans().empty(), "a wait that never blocked is not recorded");
    }
    // The runtime's own waits (a join, a task's signal): recorded as an object's, woken by nobody named.
    {
        std::mutex m;
        std::condition_variable cv;
        bool ready = false;
        std::thread setter([&] {
            std::this_thread::sleep_for(2ms);
            {
                const std::lock_guard lock(m);
                ready = true;
            }
            cv.notify_all();
        });
        std::unique_lock lock(m);
        rr7::wait_marked(cv, lock, [&] { return ready; });
        lock.unlock();
        setter.join();
        const auto spans = take_spans();
        check(spans.size() == 1 && spans[0].kind == rr7::WaitKind::object && spans[0].waker == 0 && spans[0].ended - spans[0].begun >= 2'000'000,
              "a marked wait of the runtime's is recorded");
        std::unique_lock again(m);
        rr7::wait_marked(cv, again, [&] { return ready; });
        check(take_spans().empty(), "a marked wait whose condition holds already is not recorded");
    }
    // A core token's wait, given by the thread that held it.
    {
        become_guest(1000);
        std::atomic<bool> waiting{false};
        std::thread second = guest(kWaker, 1000, [&] {
            waiting = true;
            rr7::take_core();
        }, false);
        until([&] { return waiting.load() && rr7::threads_waiting_for_core() == 1; }, "the second thread waits for the token");
        std::this_thread::sleep_for(2ms);
        rr7::give_up_core();
        second.join();
        const auto spans = take_spans();
        check(spans.size() == 1 && spans[0].kind == rr7::WaitKind::core && spans[0].waker == rr7::kFirstThreadId, "the token's wait names the thread that gave it");
        check(spans[0].woken > spans[0].begun && spans[0].woken <= spans[0].ended && spans[0].ended - spans[0].begun >= 2'000'000, "given after its 2 ms");
        rr7::end_sched_thread();
    }
    // A hold: a wait for the RSX to go on.
    {
        rr7::Hold h;
        std::atomic<uint32_t> word{0};
        h.begin(0, 0, true);
        std::thread rsx([&] {
            std::this_thread::sleep_for(2ms);
            h.gone_on();
        });
        check(h.catch_up([&](uint32_t) { return word.load(); }, [] {}), "the game waited at the hold");
        rsx.join();
        const auto spans = take_spans();
        check(spans.size() == 1 && spans[0].kind == rr7::WaitKind::hold && spans[0].ended > spans[0].begun, "the hold's wait is recorded");
    }
    // No hook: nothing recorded, and a wake stamps nothing.
    rr7::set_wait_hook(nullptr);
    {
        std::mutex m;
        rr7::Waiter self;
        std::unique_lock lock(m);
        check(!self.wait(lock, 1000), "the time ran out");
        self.wake();
        check(take_spans().empty() && self.waker == 0 && self.woken_at == 0, "with no hook, no record and no stamp");
    }
}

void video_modes() {
    const auto query = [](const char* name, std::initializer_list<uint64_t> args) {
        for (const auto& entry : rr7::video_imports()) {
            if (std::strcmp(entry.name, name) != 0) continue;
            Cpu c{};
            std::copy(args.begin(), args.end(), c.r + 3);
            entry.handler(c);
            return c.r[3];
        }
        check(false, "missing video import");
        return uint64_t{0};
    };
    constexpr uint32_t state = 256, config = 512, info = 768;
    const auto supported = [&](uint64_t output, uint64_t mode, uint64_t aspect) {
        return query("cellVideoOutGetResolutionAvailability", {output, mode, aspect, 0});
    };
    check(supported(0, 10, 0) == 1 && supported(0, 10, 2) == 1, "anamorphic modes are available on the primary output");
    check(supported(1, 1, 2) == 0 && supported(0, 255, 2) == 0 && supported(0, 2, 1) == 0,
          "unsupported modes and aspects can be probed without terminating the game");
    check(query("cellVideoOutGetDeviceInfo", {0, 0, info}) == rr7::kOk, "read device modes");
    check(video_write == std::pair<uint32_t, uint64_t>{info, 288}, "device information is written under the renderer guard");
    bool conversion_found = false;
    for (unsigned i = 0; i < memory[info + 4]; ++i) {
        const auto at = info + 32 + i * 8;
        if (memory[at] == 10 && memory[at + 2] == 5) conversion_found = true;
    }
    check(conversion_found, "the list advertises 1600-wide 1080 with its conversion");
    memory[config] = 10;
    memory[config + 2] = 2;
    check(query("cellVideoOutConfigure", {0, config, 0, 0}) == 0x8002B223 && !rr7::video_mode().configured,
          "reject zero pitch without changing the display");
    rr7::store32(config + 12, 6400);
    check(query("cellVideoOutConfigure", {0, config, 0, 0}) == rr7::kOk, "configure 1600-wide output");
    check(video_read == std::pair<uint32_t, uint64_t>{config, 16}, "video configuration waits for pending guest memory writes");
    check(query("cellVideoOutGetState", {0, 0, state}) == rr7::kOk &&
          memory[state + 8] == 10 && memory[state + 10] == 5 && memory[state + 11] == 2,
          "the queried state reflects the configured mode and conversion");
    check(query("cellVideoOutGetState", {0, 0, 0}) == 0x8002B222, "a null destination returns an error");

    check(query("cellAudioOutGetSoundAvailability", {0, 0, 4, 0}) == 2 &&
          query("cellAudioOutGetSoundAvailability", {1, 0, 4, 0}) == 0 &&
          query("cellAudioOutGetSoundAvailability", {3, 0, 4, 0}) == 0,
          "probing an unavailable audio output returns zero channels");
    memory[config] = 2, memory[config + 1] = 0;
    rr7::store32(config + 12, 0);
    check(query("cellAudioOutConfigure", {0, config, 0, 0}) == rr7::kOk, "configure stereo PCM");
    check(query("cellAudioOutConfigure", {1, config, 0, 0}) == 0x8002B245u &&
          query("cellAudioOutConfigure", {3, config, 0, 0}) == 0x8002B242u,
          "configuring a secondary or unknown audio output returns its error");
    memory[config] = 6;
    check(query("cellAudioOutConfigure", {0, config, 0, 0}) == 0x8002B246u,
          "an unavailable audio format can be rejected without terminating the game");
}

// A thread let go that never goes on: before the stop, the log is told where the others are.
void stuck() {
    std::atomic<uint32_t> word{1};
    static rr7::Hold h;
    h.stuck_after = 300ms;
    rr7::set_stuck_report([] { std::fprintf(stderr, "where the others are\n"); });
    h.begin(0, 1, true);
    h.catch_up([&](uint32_t) { return word.load(); }, [] {});
    check(false, "a hold nobody goes on from stops the game");
}

// The game's two loops known by their code, at the USA's addresses, Japan's, and anywhere; the game's own words.
void poll_loops() {
    constexpr uint32_t kLabel[] = {0xE8410028, 0x817E801C, 0x812B0000, 0x80090000, 0x2FA00000, 0x409E0024, 0x7D7F5B78, 0x38601388,
                                   0x3960008D, 0x44000002, 0x83BF0000, 0x801D0000, 0x2FA00000, 0x419EFFE8};
    constexpr uint32_t kReference[] = {0xE8410028, 0x80030008, 0x7C7F1B78, 0x7F9E0040, 0x419E001C, 0x3860001E, 0x3960008D, 0x44000002, 0x83BF0008, 0x7F9EE840, 0x409EFFEC};
    std::map<uint32_t, uint32_t> program;
    const auto word = [&](uint32_t at) { return program.contains(at) ? program[at] : 0u; };
    const auto put = [&](uint32_t at, std::span<const uint32_t> code) { for (const uint32_t w : code) program[at] = w, at += 4; };
    for (const auto& [label, reference] : {std::pair{0xBD904u, 0x3A710Cu}, std::pair{0xBD9A8u, 0x3A757Cu}, std::pair{0x123450u, 0x345678u}}) {
        program.clear(), put(label, kLabel), put(reference, kReference);
        program[label + 4] = 0x817E8A04;  // (another place in the table of contents)
        check(rr7::poll_loop(label, word) == rr7::PollLoop::label && rr7::poll_loop(reference, word) == rr7::PollLoop::reference, "both loops, wherever they are");
        check(rr7::poll_loop(label + 4, word) == rr7::PollLoop::none && rr7::poll_loop(0x200000, word) == rr7::PollLoop::none, "and nothing else");
        program[label + 28] = 0x38601389;
        check(rr7::poll_loop(label, word) == rr7::PollLoop::none, "nor a loop like it with another sleep");
    }
    // And the sleep itself, in the loop at another address than the USA's: the word there already, it ends at once.
    constexpr uint32_t kAt = 0x12000, kPointer = 0x13000, kWord = 0x13010;
    uint32_t at = kAt;
    for (const uint32_t w : kLabel) rr7::store32(at, w), at += 4;
    rr7::store32(kPointer, kWord), rr7::store32(kWord, 1);
    Cpu c;
    c.lr = kAt, c.r[31] = kPointer, c.r[3] = 2'000'000, c.r[11] = 141;
    const auto from = std::chrono::steady_clock::now();
    system_call(141)(c);
    check(std::chrono::steady_clock::now() - from < 1s, "the label's sleep ends with the label in any program");
}

// A system that lets no thread be raised is said to, once.
void raised() {
#if defined(__linux__)
    std::thread([] {
        rr7::raise_frame_thread("the test");
        check(getpriority(PRIO_PROCESS, 0) < 0 || refusal_said.load(), "raised, or said that it isn't");
        check(std::string_view(qilin::rt::this_thread_name()) == "the test", "named");
    }).join();
#else
    std::thread([] {
        rr7::raise_frame_thread("the test");
        check(std::string_view(qilin::rt::this_thread_name()) == "the test", "named");
    }).join();
#endif
}

}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t address) {
    uint32_t value;
    std::memcpy(&value, memory.data() + address, 4);
    return std::byteswap(value);
}
uint64_t load64(uint32_t address) {
    uint64_t value;
    std::memcpy(&value, memory.data() + address, 8);
    return std::byteswap(value);
}
void store32(uint32_t address, uint32_t value) {
    value = std::byteswap(value);
    std::memcpy(memory.data() + address, &value, 4);
}
void store64(uint32_t address, uint64_t value) {
    value = std::byteswap(value);
    std::memcpy(memory.data() + address, &value, 8);
}
uint32_t current_thread() { return thread_id; }
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) { video_write = {address, bytes}; }
RendererGuestWrite::~RendererGuestWrite() = default;
void renderer_guest_access(uint32_t address, uint64_t bytes) { video_read = {address, bytes}; }
}  // namespace rr7

namespace qilin::rt {
void log(const char* format, ...) {
    if (std::string_view(format).starts_with("(scheduler) the system lets")) refusal_said = true;
}
[[noreturn]] void fatal(const char* format, ...) {
    std::fprintf(stderr, "unexpected fatal: %s\n", format);
    std::_Exit(1);
}
}  // namespace qilin::rt

int main(int argc, char** argv) {
    check(argc == 2, "name a case");
    // (A hang fails the case, rather than waiting for ctest's timeout.)
    std::thread([] {
        std::this_thread::sleep_for(25s);
        std::fprintf(stderr, "FAIL: a deadlock (the case did not end in 25 seconds)\n");
        std::_Exit(1);
    }).detach();
    const std::string name = argv[1];
    if (name == "fast") fast();
    else if (name == "priority") priority();
    else if (name == "two-tokens") two_tokens();
    else if (name == "switch-point") switch_point();
    else if (name == "yield") yield();
    else if (name == "blocking") blocking();
    else if (name == "sleep") sleeping();
    else if (name == "lend") lend();
    else if (name == "lend-wakes") lend_wakes();
    else if (name == "lend-hurry") lend_hurry();
    else if (name == "waking") waking();
    else if (name == "behind") behind();
    else if (name == "timer-floor") timer_floor_estimate();
    else if (name == "bench") bench();
    else if (name == "bench-sync") bench_sync();
    else if (name == "free") free_threads();
    else if (name == "mutex-fifo") mutex_order(rr7::kSyncFifo);
    else if (name == "mutex-priority") mutex_order(rr7::kSyncPriority);
    else if (name == "semaphore-fifo") semaphore_order(rr7::kSyncFifo);
    else if (name == "semaphore-priority") semaphore_order(rr7::kSyncPriority);
    else if (name == "lwmutex-fifo") lwmutex_order(rr7::kSyncFifo);
    else if (name == "lwmutex-priority") lwmutex_order(rr7::kSyncPriority);
    else if (name == "cond-priority") cond_priority();
    else if (name == "cond-timeout") cond_timeout();
    else if (name == "sync-edges") sync_edges();
    else if (name == "events-fifo") events_order(rr7::kSyncFifo);
    else if (name == "events-priority") events_order(rr7::kSyncPriority);
    else if (name == "events-cancel") events_cancel();
    else if (name == "events-attributes") events_attributes();
    else if (name == "stress") stress();
    else if (name == "hold") hold();
    else if (name == "stuck") stuck();
    else if (name == "poll-loops") poll_loops();
    else if (name == "raised") raised();
    else if (name == "wait-spans") wait_spans();
    else if (name == "video") video_modes();
    else check(false, "no such case");
    std::printf("scheduler case %s passed\n", name.c_str());
    return 0;
}
