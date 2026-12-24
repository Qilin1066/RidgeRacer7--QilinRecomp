// The file worker (qilin/host/file_worker.hpp): jobs in order, off the caller's thread; a job asked again before it
// began runs once, with the newest; wait_for waits, times out, and doesn't wait for itself; a throwing job is dropped;
// the destructor runs what is left.
#include "qilin/host/file_worker.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}
}  // namespace

int main() {
    using namespace std::chrono_literals;
    {
        qilin::host::FileWorker worker;
        std::mutex m;
        std::vector<int> order;
        std::atomic<bool> other_thread{false};
        const auto caller = std::this_thread::get_id();
        for (int n = 0; n < 50; ++n)
            worker.post([&, n] {
                if (std::this_thread::get_id() != caller) other_thread = true;
                const std::lock_guard hold(m);
                order.push_back(n);
            });
        check(worker.wait_for(10s), "fifty jobs run within ten seconds");
        bool in_order = order.size() == 50;
        for (int n = 0; in_order && n < 50; ++n) in_order = order[static_cast<size_t>(n)] == n;
        check(in_order, "jobs run in the order posted");
        check(other_thread, "jobs run on a thread of their own");
        check(worker.idle(), "idle once waited for");
    }
    {
        // Newest wins: while a job holds the worker, three writes of the same key leave only the last.
        qilin::host::FileWorker worker;
        std::promise<void> release;
        std::shared_future<void> gate = release.get_future().share();
        std::atomic<int> started{0};
        worker.post([gate, &started] {
            ++started;
            gate.wait();
        });
        while (started.load() == 0) std::this_thread::sleep_for(1ms);
        std::vector<int> written;
        std::mutex m;
        int other = 0;
        for (int v = 1; v <= 3; ++v)
            worker.post_latest(7, [&, v] {
                const std::lock_guard hold(m);
                written.push_back(v);
            });
        worker.post_latest(8, [&] { ++other; });
        check(!worker.wait_for(20ms), "wait_for gives up while a job is held");
        release.set_value();
        worker.wait();
        check(written.size() == 1 && written[0] == 3, "a key asked three times before it began is written once, the newest");
        check(other == 1, "another key is kept");
    }
    {
        // A throwing job is dropped; the next still runs. A job waiting for its own worker doesn't hang.
        qilin::host::FileWorker worker;
        std::atomic<int> ran{0};
        std::atomic<bool> self_wait{true};
        worker.post([] { throw 1; });
        worker.post([&] {
            self_wait = worker.wait_for(5s);
            ++ran;
        });
        check(worker.wait_for(10s), "the worker goes on after a throwing job");
        check(ran == 1 && !self_wait, "a job's own wait_for returns at once, false");
    }
    {
        // The destructor runs what is left.
        std::atomic<int> ran{0};
        {
            qilin::host::FileWorker worker;
            for (int n = 0; n < 10; ++n)
                worker.post([&ran] {
                    std::this_thread::sleep_for(1ms);
                    ++ran;
                });
        }
        check(ran == 10, "the destructor runs the jobs left");
    }
    {
        std::atomic<int> ran{0};
        qilin::host::file_worker().post([&ran] { ++ran; });
        check(qilin::host::wait_for_files(10s) && ran == 1, "the program's worker and wait_for_files");
    }
    if (failures) return 1;
    std::puts("file worker: all checks passed");
    return 0;
}
