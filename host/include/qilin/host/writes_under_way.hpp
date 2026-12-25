// How many of the player's files (saves, settings, captures) are waiting to be written or being
// written, counted without a lock, so that a crash can wait for them: the program ends with the crash's
// report, and a save another thread was writing was lost with it.
//
// Whoever writes files on a thread of its own counts them here: write_posted() as a file is handed to
// that thread, WriteRunning around the writing there (host/src/file_worker.cpp does for its jobs).
#pragma once

#include <chrono>

namespace qilin::host {

// A file will be written: before the thread that writes it can see it. Exactly one WriteRunning
// follows for each (a file replaced by a newer one before its turn is not counted again).
void write_posted() noexcept;

// While it lives this thread writes a file posted before; its end takes the file off the count,
// written or failed.
class WriteRunning {
public:
    WriteRunning() noexcept;
    ~WriteRunning();
    WriteRunning(const WriteRunning&) = delete;
    WriteRunning& operator=(const WriteRunning&) = delete;

private:
    int slot_;
};

// The crash's wait, after its report and before the program ends: until nothing is left to write, at most
// `limit`. Whether nothing is left. It doesn't wait for a write of the calling thread's own (the one that
// crashed). No lock and no allocation, and only calls a signal handler may make.
bool settle_writes(std::chrono::milliseconds limit = std::chrono::seconds(2)) noexcept;

}  // namespace qilin::host
