// Pausing the game under the settings menu (pause.hpp). Runtime code: no std::format.
#include "pause.hpp"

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

std::mutex g_flip_mutex;
std::condition_variable g_flip;
unsigned g_flips = 0, g_flips_seen = 0;  // handed over; as of the last wait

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
    std::unique_lock lock(g_flip_mutex);
    g_flip.wait_for(lock, most, [] { return g_flips != g_flips_seen; });
    g_flips_seen = g_flips;
}

bool hold_while_paused(HoldPoint where) {
    if (where == HoldPoint::flip) {
        {
            const std::lock_guard lock(g_flip_mutex);
            ++g_flips;
        }
        g_flip.notify_one();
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

}  // namespace rr7
