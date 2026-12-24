#pragma once
// Files written during play (the settings, F9's capture) on a thread of their own, so that the thread that polls the
// window and presents goes on while the disk syncs (10-150 ms each on a hard disk, more on a busy one).
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace qilin::host {

class FileWorker {
public:
    FileWorker() = default;
    FileWorker(const FileWorker&) = delete;
    FileWorker& operator=(const FileWorker&) = delete;
    ~FileWorker();  // runs what is left, then joins

    // Runs `job` after every job posted before it, on the worker's thread (started by the first). Without a thread to
    // be had, it runs here at once, as before there was one. A job reports its own failures; an exception leaving one
    // is dropped, not the program.
    void post(std::function<void()> job);
    // As post, but a job posted earlier with the same nonzero `key` and not begun yet is dropped: the same file asked
    // to be written again (F3 pressed twice) is written once, with the newest contents.
    void post_latest(uint32_t key, std::function<void()> job);
    // Until every job posted before has run. True if so; false if `limit` passed first, or if called on the worker's
    // own thread (it would wait for itself).
    bool wait_for(std::chrono::milliseconds limit);
    void wait() { (void)wait_for(std::chrono::milliseconds::max()); }
    bool idle();

private:
    struct Job {
        uint32_t key;
        std::function<void()> run;
    };
    void enqueue(uint32_t key, std::function<void()> job);
    void loop();
    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::deque<Job> jobs_;
    bool busy_ = false, stop_ = false;
    std::thread thread_;
};

// The program's one worker, never destroyed (exit paths wait for it: wait_for_files).
FileWorker& file_worker();
// Waits up to `limit` for the files asked to be written (the exits, the fatal handlers). False if some weren't.
bool wait_for_files(std::chrono::milliseconds limit = std::chrono::seconds(5));

}  // namespace qilin::host
