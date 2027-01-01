// Pausing the game under the settings menu (pause.hpp). Runtime code: no std::format.
#include "pause.hpp"

#include "kernel_sched.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace rr7 {

namespace {

std::mutex g_mutex;
std::condition_variable g_changed;
std::atomic<bool> g_requested{false};  // read without the lock on every flip, blank and block of sound
std::array<bool, static_cast<size_t>(HoldPoint::count)> g_held{};

std::array<bool, static_cast<size_t>(HoldPoint::count)> g_woken{};  // wake_held: taken by the thread held there

std::atomic<unsigned> g_flips{0};  // handed over
unsigned g_flips_seen = 0;         // as of the last wait (the window's thread's own)
// Where the window's thread waits for one. (A Parker, not a condition variable: libc++'s, in the players' Windows builds,
// cuts a timed wait to whole milliseconds, so one of a millisecond came back at once and the loop round it kept a processor
// core busy. Never destroyed: the RSX's thread may hand one over as the process ends.)
Parker& window_waits() {
    static Parker* const parker = new Parker;
    return *parker;
}

}  // namespace

void request_pause(bool on, PauseFor who) {
    {
        const std::lock_guard lock(g_mutex);
        static unsigned asking = 0;
        if (on) asking |= static_cast<unsigned>(who);
        else asking &= ~static_cast<unsigned>(who);
        g_requested.store(asking != 0, std::memory_order_release);
    }
    g_changed.notify_all();
}

bool pause_requested() { return g_requested.load(std::memory_order_acquire); }

bool held_at(HoldPoint where) {
    const std::lock_guard lock(g_mutex);
    return g_held[static_cast<size_t>(where)];
}

void wait_for_flip(std::chrono::nanoseconds most) {
    const auto until = std::chrono::steady_clock::now() + most;
    // (A wake may be of a flip seen already: looked at again.)
    while (g_flips.load(std::memory_order_acquire) == g_flips_seen && window_waits().park_until(until)) {}
    g_flips_seen = g_flips.load(std::memory_order_acquire);
}

bool hold_while_paused(HoldPoint where) {
    if (where == HoldPoint::flip) {
        g_flips.fetch_add(1, std::memory_order_release);
        window_waits().unpark();
    }
    if (!g_requested.load(std::memory_order_acquire)) return false;
    std::unique_lock lock(g_mutex);
    if (!g_requested.load(std::memory_order_relaxed)) return false;
    bool& held = g_held[static_cast<size_t>(where)];
    held = true;
    g_changed.wait(lock, [] { return !g_requested.load(std::memory_order_relaxed); });
    held = false;
    return true;
}

bool held_for(HoldPoint where, std::chrono::milliseconds most) {
    std::unique_lock lock(g_mutex);
    const auto at = static_cast<size_t>(where);
    const auto released = [] { return !g_requested.load(std::memory_order_relaxed); };
    g_held[at] = !released();
    g_changed.wait_for(lock, most, [&] { return released() || g_woken[at]; });
    g_woken[at] = false;
    if (released()) g_held[at] = false;
    return !released();
}

void wake_held(HoldPoint where) {
    {
        const std::lock_guard lock(g_mutex);
        g_woken[static_cast<size_t>(where)] = true;
    }
    g_changed.notify_all();
}

}  // namespace rr7
