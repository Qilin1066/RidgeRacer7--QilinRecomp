#include "qilin/host/file_worker.hpp"
#include "qilin/host/writes_under_way.hpp"

#include <system_error>
#include <utility>

namespace qilin::host {

namespace {
void run_guarded(const std::function<void()>& job) {
    try {
        job();
    } catch (...) {
    }
}
}  // namespace

void FileWorker::post(std::function<void()> job) { enqueue(0, std::move(job)); }

void FileWorker::post_latest(uint32_t key, std::function<void()> job) { enqueue(key, std::move(job)); }

void FileWorker::enqueue(uint32_t key, std::function<void()> job) {
    if (!job) return;
    {
        const std::lock_guard hold(mutex_);
        if (!thread_.joinable() && !stop_) {
            try {
                thread_ = std::thread([this] { loop(); });
            } catch (const std::system_error&) {
                thread_ = std::thread();  // (none to be had: run below, on the caller's thread)
            }
        }
        if (thread_.joinable()) {
            bool counted = false;  // (one of the same key not begun was: this one takes its place, counted once)
            if (key != 0) {
                for (auto it = jobs_.begin(); it != jobs_.end();) {
                    if (it->key == key) it = jobs_.erase(it), counted = true;
                    else ++it;
                }
            }
            if (!counted) write_posted();  // (a crash waits for it: settle_writes)
            jobs_.push_back(Job{key, std::move(job)});
            job = nullptr;
        }
    }
    if (!job) {
        wake_.notify_one();
        return;
    }
    write_posted();
    const WriteRunning running;
    run_guarded(job);
}

void FileWorker::loop() {
    std::unique_lock hold(mutex_);
    for (;;) {
        wake_.wait(hold, [this] { return !jobs_.empty() || stop_; });
        if (jobs_.empty()) return;  // stopping, with nothing left
        std::function<void()> job = std::move(jobs_.front().run);
        jobs_.pop_front();
        busy_ = true;
        hold.unlock();
        {
            const WriteRunning running;
            run_guarded(job);
        }
        job = nullptr;  // (what it holds let go of off the lock too)
        hold.lock();
        busy_ = false;
        if (jobs_.empty()) idle_.notify_all();
    }
}

bool FileWorker::wait_for(std::chrono::milliseconds limit) {
    std::unique_lock hold(mutex_);
    if (thread_.joinable() && std::this_thread::get_id() == thread_.get_id()) return jobs_.empty() && !busy_;
    const auto done = [this] { return jobs_.empty() && !busy_; };
    if (limit == std::chrono::milliseconds::max()) {
        idle_.wait(hold, done);
        return true;
    }
    return idle_.wait_for(hold, limit, done);
}

bool FileWorker::idle() {
    const std::lock_guard hold(mutex_);
    return jobs_.empty() && !busy_;
}

FileWorker::~FileWorker() {
    {
        const std::lock_guard hold(mutex_);
        stop_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
}

FileWorker& file_worker() {
    static FileWorker* const worker = new FileWorker;  // (never destroyed: the process ends with _Exit, threads running)
    return *worker;
}

bool wait_for_files(std::chrono::milliseconds limit) { return file_worker().wait_for(limit); }

}  // namespace qilin::host
