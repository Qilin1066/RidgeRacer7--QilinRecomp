// Host threads that run the game's code, with a stack of a set size on every system (guest_thread.cpp).
//
// Runtime code: no std::format.
#pragma once

#include <cstddef>
#include <functional>
#if !defined(_WIN32)
#include <pthread.h>
#endif

namespace rr7 {

// The host stack of every thread that runs the game's code (its PPU threads, the first among them, its SPU threads and
// SPURS tasks, the runtime's threads that call its handlers): lifted calls nest as deeply as the guest's, and a guest
// exception's unwinding (GuestUnwind) runs on it too, so the systems' defaults (512 KB for a secondary thread on macOS,
// 1 MB with MSVC, 8 MB on most Linux systems) aren't left to decide it. 8 MB: what the Windows player kit links for
// its main thread (-Wl,--stack), and Linux's usual default. Reserved, not committed: a page costs memory only once used.
inline constexpr size_t kGuestStackBytes = size_t{8} << 20;

// POSIX: gives the calling thread a stack of its own for signal handlers (sigaltstack), kept until the thread ends,
// so that a fault report can still run once the thread's stack is used up (fault.cpp's handler asks for it with
// SA_ONSTACK). Windows has SetThreadStackGuarantee for that, and this does nothing there. Idempotent per thread.
void use_signal_stack();

// A host thread with kGuestStackBytes of stack, used as std::thread is (which can't be given one): joinable, join,
// detach, move only, std::terminate if destroyed while joinable. Its set-up is the only cost: nothing per call.
// Stops the game (rt::fatal) if the system refuses the thread.
class GuestThread {
public:
    GuestThread() noexcept = default;
    explicit GuestThread(std::function<void()> fn);
    // The same, where the game can do without: one that isn't joinable if the system refuses the thread `tries` times, a
    // tenth of a second apart (`why`: errno's number for it).
    static GuestThread if_given(std::function<void()> fn, int tries, int* why = nullptr);
    GuestThread(GuestThread&& other) noexcept;
    GuestThread& operator=(GuestThread&& other) noexcept;
    GuestThread(const GuestThread&) = delete;
    GuestThread& operator=(const GuestThread&) = delete;
    ~GuestThread();
    [[nodiscard]] bool joinable() const noexcept { return joinable_; }
    void join();
    void detach();

private:
    bool start(std::function<void()> fn, int tries, int& error);
#if defined(_WIN32)
    void* handle_ = nullptr;  // (a HANDLE)
#else
    pthread_t handle_{};
#endif
    bool joinable_ = false;
};

// Tests: the next `starts` threads asked for are refused, as the system refuses them.
void refuse_guest_threads(int starts);

// The calling thread's stack as the system reserved it, in bytes; 0 where the system can't say.
size_t current_stack_bytes();

}  // namespace rr7
