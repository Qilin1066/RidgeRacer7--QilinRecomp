// Work spread over the computer's processors: the lift's functions, one after another until now, on every one of them.
//
// for_each_index(count, f) calls f(i) once for each i below count, in no set order and on several threads at once, and
// returns when all are done. What f writes for one i must be that i's own; everything else it only reads. A result
// kept by index is the same however many threads there were, and so is a failure: when several calls throw, the one of
// the lowest index is thrown on (calls below it have all run).
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace qilin {

template <class F>
void for_each_index(size_t count, const F& f, size_t most_threads = std::thread::hardware_concurrency()) {
    std::atomic<size_t> next{0}, failed{count};
    std::mutex failure;
    std::exception_ptr thrown;
    const auto work = [&] {
        for (;;) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= failed.load(std::memory_order_relaxed)) return;  // (past the end, or past a call that threw)
            try {
                f(i);
            } catch (...) {
                const std::lock_guard lock(failure);
                if (i < failed.load(std::memory_order_relaxed)) {
                    failed.store(i, std::memory_order_relaxed);
                    thrown = std::current_exception();
                }
            }
        }
    };
    std::vector<std::thread> others;
    const size_t threads = std::min(std::max<size_t>(most_threads, 1), count);
    others.reserve(threads);
    try {
        for (size_t t = 1; t < threads; ++t) others.emplace_back(work);
    } catch (const std::system_error&) {
        // (No room for another thread: those there are do it all.)
    }
    work();
    for (std::thread& t : others) t.join();
    if (thrown) std::rethrow_exception(thrown);
}

}  // namespace qilin
