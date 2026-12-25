// Timers (system calls 70 to 76): a timer, once connected to an
// event queue and started, sends that queue an event when its time comes,
// once or every period.
//
// One host thread serves every timer: it sleeps until the earliest is due, precisely (a condition variable's timeout on
// Windows is whole milliseconds), and is woken early when that deadline changes.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <new>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "events.hpp"
#include "kernel.hpp"
#include "renderer.hpp"

namespace rr7 {

namespace {

struct Timer {
    uint32_t id = 0;
    bool running = false;
    uint64_t due = 0, period = 0;  // in microseconds of the system's time
    uint32_t queue = 0;            // connected to this queue, or 0
    uint64_t source = 0, data1 = 0, data2 = 0;
};

std::mutex g_mutex;  // guards every timer, and the table
Parker g_changed;    // the service thread's: woken when its earliest deadline changes
std::optional<uint64_t> g_parked_due;  // deadline used by the worker's current park, under g_mutex
std::vector<Timer> g_timers;  // IDs increase, so the service scans in the same order as lookups.
uint32_t g_next_id = 0x11000001u;

struct Service {
    std::atomic<bool> stopping{false};
    std::thread worker;
    ~Service() {
        if (!worker.joinable()) return;
        stopping = true;
        g_changed.unpark();
        worker.join();
    }
};
Service g_service;

uint64_t saturated_add(uint64_t base, uint64_t delta) {
    return base + std::min(delta, UINT64_MAX - base);
}

void check_connection(Timer& timer) {
    if (timer.queue && !event_queue_exists(timer.queue)) {
        timer.queue = 0;
        timer.running = false;
    }
}

void expire(Timer& timer, uint64_t now) {
    if (!timer.running || now < timer.due) return;
    const uint64_t result = send_event(timer.queue, {timer.source, timer.data1, timer.data2, timer.due});
    if (result == kEsrch) {
        timer.queue = 0;
        timer.running = false;
    } else if (timer.period && timer.due < UINT64_MAX) {
        if (result == kEbusy) {
            // Past occurrences cannot fit in the queue. Resume at the first future time on the same phase.
            const uint64_t delay = timer.period - (now - timer.due) % timer.period;
            timer.due = saturated_add(now, delay);
            if (timer.due == now) timer.running = false;
        } else {
            timer.due = saturated_add(timer.due, timer.period);
        }
    } else {
        timer.running = false;
    }
}

// A stopped timer has no event to settle and cannot change the worker's next deadline.
void stop(Timer& timer) {
    if (!timer.running) return;
    const bool affects_wake = g_parked_due && timer.due <= *g_parked_due;
    expire(timer, system_time());
    timer.running = false;
    if (affects_wake) g_changed.unpark();
}

void serve() {
    raise_frame_thread("timers");  // (it mostly waits, and what it sends is late if it is left behind the game's busy threads)
    std::unique_lock lock(g_mutex);
    while (!g_service.stopping) {
        // The earliest timer due, if any is running.
        Timer* next = nullptr;
        for (auto& timer : g_timers)
            if (timer.running && (!next || timer.due < next->due)) next = &timer;
        const uint64_t now = system_time();
        if (!next || next->due > now) {
            constexpr uint64_t kYear = uint64_t{366} * 24 * 3600 * 1000000;  // (as good as for ever, and can't overflow)
            const auto when = next ? std::chrono::steady_clock::now() + std::chrono::microseconds(std::min(next->due - now, kYear))
                                   : std::chrono::steady_clock::time_point::max();
            g_parked_due = next ? std::optional{next->due} : std::nullopt;
            lock.unlock();
            g_changed.park_until(when);
            lock.lock();
            g_parked_due.reset();
            continue;  // (the table may have changed: look again)
        }
        expire(*next, now);
    }
}

auto timer_position(uint32_t id) { return std::ranges::lower_bound(g_timers, id, {}, &Timer::id); }

Timer* find(uint64_t id) {
    const auto key = static_cast<uint32_t>(id);
    const auto it = timer_position(key);
    return it != g_timers.end() && it->id == key ? &*it : nullptr;
}

// sys_timer_create(sys_timer_t* id)
void sys_timer_create(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]);
    if (!out || uint64_t{out} + 4 > (uint64_t{1} << 32)) {
        c.r[3] = kEfault;
        return;
    }
    uint32_t id;
    {
        const std::lock_guard lock(g_mutex);
        id = g_next_id;
        if (!id) {
            c.r[3] = kEagain;
            return;
        }
        try {
            g_timers.push_back(Timer{.id = id});
            if (!g_service.worker.joinable()) g_service.worker = std::thread(serve);
        } catch (const std::bad_alloc&) {
            if (!g_timers.empty() && g_timers.back().id == id) g_timers.pop_back();
            c.r[3] = kEagain;
            return;
        } catch (const std::system_error&) {
            if (!g_timers.empty() && g_timers.back().id == id) g_timers.pop_back();
            c.r[3] = kEagain;
            return;
        }
        ++g_next_id;
    }
    const RendererGuestWrite write(out, sizeof(uint32_t));
    store32(out, id);
    c.r[3] = kOk;
}

// sys_timer_destroy(id): not while it is connected to a queue.
void sys_timer_destroy(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto id = static_cast<uint32_t>(c.r[3]);
    const auto it = timer_position(id);
    if (it == g_timers.end() || it->id != id) {
        c.r[3] = kEsrch;
        return;
    }
    const bool affects_wake = it->running && g_parked_due && it->due <= *g_parked_due;
    check_connection(*it);
    if (it->queue) {
        c.r[3] = kEisconn;
        return;
    }
    g_timers.erase(it);
    if (affects_wake) g_changed.unpark();
    c.r[3] = kOk;
}

void sys_timer_get_information(Cpu& c) {
    const auto out = static_cast<uint32_t>(c.r[4]);
    Timer current;
    {
        const std::lock_guard lock(g_mutex);
        Timer* timer = find(c.r[3]);
        if (!timer) {
            c.r[3] = kEsrch;
            return;
        }
        if (!out || uint64_t{out} + 24 > (uint64_t{1} << 32)) {
            c.r[3] = kEfault;
            return;
        }
        check_connection(*timer);
        if (timer->running) expire(*timer, system_time());
        current = *timer;
    }
    const RendererGuestWrite write(out, 24);
    store64(out, current.running ? current.due : 0);
    store64(out + 8, current.running ? current.period : 0);
    store32(out + 16, current.running ? 1 : 0);
    store32(out + 20, 0);
    c.r[3] = kOk;
}

// _sys_timer_start(id, when, period): at the system time `when`, then every `period` microseconds if that isn't 0.
void sys_timer_start(Cpu& c) {
    const uint64_t base = c.r[4], period = c.r[5];
    if (period && period < 100) {
        c.r[3] = kEinval;
        return;
    }
    const std::lock_guard lock(g_mutex);
    Timer* timer = find(c.r[3]);
    if (!timer) {
        c.r[3] = kEsrch;
        return;
    }
    check_connection(*timer);
    if (!timer->queue) {
        c.r[3] = kEnotconn;
        return;
    }
    const uint64_t now = system_time();
    expire(*timer, now);
    if (timer->running) {
        c.r[3] = kEbusy;
        return;
    }
    if (!timer->queue) {
        c.r[3] = kEnotconn;
        return;
    }
    if (!period && now >= base) {
        c.r[3] = kEtimedout;
        return;
    }
    uint64_t first = base;
    if (period) {
        first = saturated_add(base ? base : now, period);
        if (first < now) {
            const uint64_t remainder = (now - first) % period;
            first = saturated_add(now, remainder ? period - remainder : 0);
        }
    }
    timer->due = first;
    timer->period = period;
    timer->running = true;
    if (!g_parked_due || first < *g_parked_due) g_changed.unpark();
    c.r[3] = kOk;
}

// sys_timer_stop(id)
void sys_timer_stop(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Timer* timer = find(c.r[3]);
    if (!timer) {
        c.r[3] = kEsrch;
        return;
    }
    stop(*timer);
    c.r[3] = kOk;
}

// sys_timer_connect_event_queue(id, queue, name, data1, data2): the event it will send.
void sys_timer_connect_event_queue(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Timer* timer = find(c.r[3]);
    if (!timer) {
        c.r[3] = kEsrch;
        return;
    }
    const auto queue = static_cast<uint32_t>(c.r[4]);
    if (!event_queue_exists(queue)) {
        c.r[3] = kEsrch;
        return;
    }
    check_connection(*timer);
    if (timer->queue) {
        c.r[3] = kEisconn;
        return;
    }
    timer->queue = queue;
    // With no name given, the event says it came from the process and the timer.
    timer->source = c.r[5] ? c.r[5] : (uint64_t{1} << 32) | static_cast<uint32_t>(c.r[3]);
    timer->data1 = c.r[6];
    timer->data2 = c.r[7];
    c.r[3] = kOk;
}

// sys_timer_disconnect_event_queue(id): it stops, too.
void sys_timer_disconnect_event_queue(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Timer* timer = find(c.r[3]);
    if (!timer) {
        c.r[3] = kEsrch;
        return;
    }
    check_connection(*timer);
    if (!timer->queue) {
        c.r[3] = kEnotconn;
        return;
    }
    stop(*timer);
    timer->queue = 0;
    c.r[3] = kOk;
}

constexpr NativeSystemCall kCalls[] = {
    {70, sys_timer_create}, {71, sys_timer_destroy}, {72, sys_timer_get_information},
    {73, sys_timer_start}, {74, sys_timer_stop}, {75, sys_timer_connect_event_queue},
    {76, sys_timer_disconnect_event_queue},
};

}  // namespace

std::span<const NativeSystemCall> timer_system_calls() { return kCalls; }

}  // namespace rr7
