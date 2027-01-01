// Host threads that run the game's code (guest_thread.hpp): _beginthreadex with the size as the reservation on
// Windows (as the linker's /STACK and --stack set the main thread's), pthread attributes elsewhere.
#include "guest_thread.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <utility>

#include "qilin/rt/report.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#endif

namespace rr7 {

void use_signal_stack() {
#if !defined(_WIN32)
    // (Freed with the thread: the thread_local's destructor first takes the stack out of use.)
    struct SignalStack {
        void* memory = nullptr;
        ~SignalStack() {
            if (!memory) return;
            stack_t off{};
            off.ss_flags = SS_DISABLE;
            sigaltstack(&off, nullptr);
            std::free(memory);
        }
    };
    thread_local SignalStack mine;
    if (mine.memory) return;
    constexpr size_t kBytes = size_t{64} << 10;
    const size_t bytes = kBytes > static_cast<size_t>(SIGSTKSZ) ? kBytes : static_cast<size_t>(SIGSTKSZ);
    void* const memory = std::malloc(bytes);
    if (!memory) return;  // (the report of a used-up stack is then lost, as before)
    stack_t on{};
    on.ss_sp = memory;
    on.ss_size = bytes;
    if (sigaltstack(&on, nullptr) != 0) {
        std::free(memory);
        return;
    }
    mine.memory = memory;
#endif
}

namespace {

#if defined(_WIN32)
unsigned __stdcall entry(void* arg) {
#else
void* entry(void* arg) {
#endif
    const std::unique_ptr<std::function<void()>> fn(static_cast<std::function<void()>*>(arg));
#if defined(_WIN32)
    // Room left for the fault handler once this stack is used up (lifted calls nest as deeply as the game's): without
    // it the report of the overflow would overflow again and the program end without a word. Each thread's own.
    ULONG guarantee = 0x10000;
    SetThreadStackGuarantee(&guarantee);
#endif
    use_signal_stack();
    (*fn)();
    return {};
}

std::atomic<int> g_refused{0};  // (refuse_guest_threads)

}  // namespace

void refuse_guest_threads(int starts) { g_refused = starts; }

GuestThread::GuestThread(std::function<void()> fn) {
    // (Asked for again for two seconds: a computer short of memory for a moment ended the game.)
    int error = 0;
    if (!start(std::move(fn), 21, error)) qilin::rt::fatal("the host won't start a thread with a %zu-byte stack: %s", kGuestStackBytes, std::strerror(error));
}

GuestThread GuestThread::if_given(std::function<void()> fn, int tries, int* why) {
    GuestThread thread;
    int error = 0;
    if (!thread.start(std::move(fn), tries, error) && why) *why = error;
    return thread;
}

bool GuestThread::start(std::function<void()> fn, int most, int& error) {
    if (g_refused.load(std::memory_order_relaxed) > 0 && g_refused.fetch_sub(1) > 0) {
        error = EAGAIN;
        return false;
    }
    // Microsoft's runtime keeps the terminate handler per thread, so the new thread takes its maker's: an exception
    // nothing catches is then reported from a guest thread as from the first one.
    auto arg = std::make_unique<std::function<void()>>([handler = std::get_terminate(), run = std::move(fn)] {
        std::set_terminate(handler);
        run();
    });
#if defined(_WIN32)
    uintptr_t h = 0;
    for (int tries = 0; tries < most && !h; ++tries) {
        if (tries) Sleep(100);
        h = _beginthreadex(nullptr, static_cast<unsigned>(kGuestStackBytes), entry, arg.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    }
    if (!h) {
        error = errno;
        return false;
    }
    handle_ = reinterpret_cast<void*>(h);
#else
    pthread_attr_t attr;
    if (const int e = pthread_attr_init(&attr)) qilin::rt::fatal("pthread_attr_init: %s", std::strerror(e));
    int e = pthread_attr_setstacksize(&attr, kGuestStackBytes);
#if defined(__APPLE__)
    // (The class of work somebody waits for. A thread that asks for none is of the default class: behind other programs'
    // threads, on the slow cores before those, and its timed waits put off by milliseconds to be gathered with others.
    // RR7_PRIORITY=normal leaves it so, as it leaves the priorities of raise_frame_thread's.)
    const char* const priority = std::getenv("RR7_PRIORITY");
    if (!e && !(priority && std::strcmp(priority, "normal") == 0)) pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INITIATED, 0);
#endif
    if (!e)
        for (int tries = 0; tries < most; ++tries) {
            if (tries) usleep(100'000);
            e = pthread_create(&handle_, &attr, entry, arg.get());
            if (e != EAGAIN && e != ENOMEM) break;
        }
    pthread_attr_destroy(&attr);
    if (e) {
        error = e;
        return false;
    }
#endif
    arg.release();  // the thread owns it now
    joinable_ = true;
    return true;
}

GuestThread::GuestThread(GuestThread&& other) noexcept : handle_(std::exchange(other.handle_, {})), joinable_(std::exchange(other.joinable_, false)) {}

GuestThread& GuestThread::operator=(GuestThread&& other) noexcept {
    if (joinable_) std::terminate();  // as std::thread's
    handle_ = std::exchange(other.handle_, {});
    joinable_ = std::exchange(other.joinable_, false);
    return *this;
}

GuestThread::~GuestThread() {
    if (joinable_) std::terminate();  // as std::thread's
}

void GuestThread::join() {
    if (!joinable_) qilin::rt::fatal("a host thread is joined that can't be");
#if defined(_WIN32)
    WaitForSingleObject(handle_, INFINITE);
    CloseHandle(handle_);
#else
    if (const int e = pthread_join(handle_, nullptr)) qilin::rt::fatal("pthread_join: %s", std::strerror(e));
#endif
    handle_ = {};
    joinable_ = false;
}

void GuestThread::detach() {
    if (!joinable_) qilin::rt::fatal("a host thread is detached that can't be");
#if defined(_WIN32)
    CloseHandle(handle_);
#else
    if (const int e = pthread_detach(handle_)) qilin::rt::fatal("pthread_detach: %s", std::strerror(e));
#endif
    handle_ = {};
    joinable_ = false;
}

size_t current_stack_bytes() {
#if defined(_WIN32)
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return static_cast<size_t>(high - low);
#elif defined(__APPLE__)
    return pthread_get_stacksize_np(pthread_self());
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr)) return 0;
    void* low = nullptr;
    size_t size = 0;
    if (pthread_attr_getstack(&attr, &low, &size)) size = 0;
    pthread_attr_destroy(&attr);
    return size;
#else
    return 0;
#endif
}

}  // namespace rr7
