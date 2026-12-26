#pragma once

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace rr7 {

// The calling thread behind the game's own from now on (Linux doesn't let it back up): for files read or written in the time
// the frame leaves.
inline void lower_thread() {
#if defined(_WIN32)
    // (Only where the game itself runs above other programs (run_above_background): it is then still ahead of theirs. In a
    // process at normal priority a thread below it can wait seconds for a computer that is busy.)
    if (GetPriorityClass(GetCurrentProcess()) == ABOVE_NORMAL_PRIORITY_CLASS)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#else
    // (Linux keeps a niceness for each thread, by its number.)
    if (const long thread = syscall(SYS_gettid); thread > 0) (void)setpriority(PRIO_PROCESS, static_cast<id_t>(thread), 5);
#endif
}

}  // namespace rr7
