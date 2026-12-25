// The files being written, counted for a crash's wait (writes_under_way.hpp).
#include "qilin/host/writes_under_way.hpp"

#include <atomic>
#include <cstdint>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <poll.h>
#include <pthread.h>
#endif

namespace qilin::host {

namespace {
constexpr int kSlots = 16;  // (threads writing at one moment; one more is counted, but not known as its own)
std::atomic<int> g_left{0};
// The threads writing now. Not a thread_local: its first use on a thread may allocate (Android,
// macOS), which a signal handler must not.
std::atomic<uintptr_t> g_writing[kSlots]{};
static_assert(std::atomic<int>::is_always_lock_free && std::atomic<uintptr_t>::is_always_lock_free);

uintptr_t this_thread() noexcept {
#if defined(_WIN32)
    return GetCurrentThreadId();
#else
    return (uintptr_t)pthread_self();  // (a number on Linux, a pointer on macOS)
#endif
}

void pause_a_moment() noexcept {
#if defined(_WIN32)
    Sleep(5);
#else
    (void)poll(nullptr, 0, 5);
#endif
}
}  // namespace

void write_posted() noexcept { g_left.fetch_add(1); }

WriteRunning::WriteRunning() noexcept : slot_(-1) {
    for (int k = 0; k < kSlots && slot_ < 0; ++k) {
        uintptr_t none = 0;
        if (g_writing[k].compare_exchange_strong(none, this_thread())) slot_ = k;
    }
}

WriteRunning::~WriteRunning() {
    if (slot_ >= 0) g_writing[slot_].store(0);
    g_left.fetch_sub(1);
}

bool settle_writes(std::chrono::milliseconds limit) noexcept {
    int own = 0;
    for (const auto& writing : g_writing) own += writing.load() == this_thread() ? 1 : 0;
    const auto until = std::chrono::steady_clock::now() + limit;
    for (;;) {
        const int left = g_left.load();
        if (left <= 0) return true;
        if (left <= own || std::chrono::steady_clock::now() >= until) return false;
        pause_a_moment();
    }
}

}  // namespace qilin::host
