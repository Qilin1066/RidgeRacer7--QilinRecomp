// Reading the disc's files ahead of the game (fs.cpp).
//
// The game reads its archive from one thread, one piece at a time, and stands still for each. What it reads next is
// known: its loader keeps a queue of the packs it was asked for (ArchiveQueue), and a pack is read whole. So a few
// threads of the host's read those bytes first, side by side, and let them go again: they are then in the system's file
// cache, where the game's own read finds them.
//
// Nothing of a file is kept here, so nothing can be stale, wrong or in the way: the game's bytes, its errors and its
// short reads come from its own read, as they always did, and a guess that was wrong costs the disk that much work and
// no more. The memory is the system's cache, which it takes back when it wants to, bounded by how far ahead is read
// (the window), and one block for each thread.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace rr7 {

struct FileRange {
    int64_t at = 0, end = 0;
};

class ReadAhead {
public:
    static constexpr int64_t kBlock = 256 * 1024;  // what one thread reads at a time
    static constexpr size_t kThreads = 3;

    // A file of the disc's, opened a second time: any number of threads read it at once, and the game may close its own
    // while they do.
    class File {
    public:
        // nullptr if the host won't (then nothing is read ahead of it).
        static std::shared_ptr<File> again(std::FILE* file) {
#ifdef _WIN32
            // (A descriptor of the C library's is one read at a time for the system; this one isn't.)
            const HANDLE own = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
            const HANDLE handle = ReOpenFile(own, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_FLAG_OVERLAPPED);
            if (handle == INVALID_HANDLE_VALUE) return nullptr;
#else
            const int handle = fcntl(fileno(file), F_DUPFD_CLOEXEC, 0);
            if (handle < 0) return nullptr;
#endif
            return std::shared_ptr<File>(new File(handle));
        }
        ~File() {
#ifdef _WIN32
            CloseHandle(handle_);
#else
            close(handle_);
#endif
        }
        File(const File&) = delete;
        File& operator=(const File&) = delete;

    private:
        friend class ReadAhead;
#ifdef _WIN32
        using Handle = HANDLE;
#else
        using Handle = int;
#endif
        explicit File(Handle handle) : handle_(handle) {}

        // Reads the block into `scratch`, for the system's cache only. False at an error or the file's end.
        bool warm(uint8_t* scratch, FileRange block) const {
            const size_t bytes = static_cast<size_t>(block.end - block.at);
#ifdef _WIN32
            thread_local const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!done) return false;
            OVERLAPPED from{};
            from.Offset = static_cast<DWORD>(block.at), from.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(block.at) >> 32), from.hEvent = done;
            DWORD got = 0;
            if (!ReadFile(handle_, scratch, static_cast<DWORD>(bytes), nullptr, &from) && GetLastError() != ERROR_IO_PENDING) return false;
            return GetOverlappedResult(handle_, &from, &got, TRUE) && got == bytes;
#else
            ssize_t got = 0;
            do got = pread(handle_, scratch, bytes, static_cast<off_t>(block.at));
            while (got < 0 && errno == EINTR);
            return got == static_cast<ssize_t>(bytes);
#endif
        }

        const Handle handle_;
        // Under the ReadAhead's lock:
        std::deque<FileRange> wanted_;      // blocks, the soonest wanted first
        std::array<FileRange, 128> read_{};  // the last ones given to a thread: in the cache, not read again
        size_t next_read_ = 0;
        bool background_ = false;
        bool listed_ = false;
    };

    // What will be read of `file` next, the soonest first, in place of what was said before; no more than `window` bytes of
    // it. What was read lately isn't read again. `background`: one block at a time, and only while nothing else is wanted.
    void want(const std::shared_ptr<File>& file, std::span<const FileRange> ranges, int64_t window, bool background = false) {
        if (!file) return;
        size_t blocks = 0;
        {
            const std::lock_guard hold(mutex_);
            file->wanted_.clear();
            file->background_ = background;
            for (FileRange r : ranges) {
                if (window <= 0) break;
                r.end = std::min(r.end, r.at + window);
                window -= std::max<int64_t>(r.end - r.at, 0);
                while (r.at < r.end) {
                    const FileRange block{r.at, std::min(r.end, (r.at / kBlock + 1) * kBlock)};
                    r.at = block.end;
                    if (!was_read(*file, block)) file->wanted_.push_back(block);
                }
            }
            blocks = file->wanted_.size();
            if (blocks && !file->listed_) files_.push_back(file), file->listed_ = true;
            if (blocks) start();
        }
        if (blocks == 1 || background) wake_.notify_one();
        else if (blocks) wake_.notify_all();
    }

    // Nothing more of it is wanted (its descriptor is being closed). A block being read is left to finish by itself.
    void forget(const std::shared_ptr<File>& file) {
        if (!file) return;
        const std::lock_guard hold(mutex_);
        file->wanted_.clear();
    }

    uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }  // read ahead in all

    // Waits until nothing is wanted or being read (the tests).
    void settle() {
        std::unique_lock hold(mutex_);
        idle_.wait(hold, [this] { return !busy_ && std::ranges::all_of(files_, [](const std::shared_ptr<File>& f) { return f->wanted_.empty(); }); });
    }

    ReadAhead() = default;
    ReadAhead(const ReadAhead&) = delete;
    ReadAhead& operator=(const ReadAhead&) = delete;
    ~ReadAhead() {
        {
            const std::lock_guard hold(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        for (std::thread& t : threads_) t.join();
    }

private:
    static bool was_read(const File& file, FileRange block) {
        return std::ranges::any_of(file.read_, [&](const FileRange& r) { return r.at <= block.at && r.end >= block.end; });
    }

    void start() {
        if (!threads_.empty() || stop_) return;
        try {
            while (threads_.size() < kThreads) threads_.emplace_back([this] { loop(); });
        } catch (const std::system_error&) {  // (as many as the system gives; with none, nothing is read ahead)
        }
    }

    // The next block to read, its file with it; files take turns (a film isn't held up by the archive). mutex_ held.
    std::shared_ptr<File> next(FileRange& block) {
        std::erase_if(files_, [](const std::shared_ptr<File>& f) {
            if (f->wanted_.empty()) f->listed_ = false;
            return f->wanted_.empty();
        });
        auto chosen = std::ranges::find_if(files_, [](const std::shared_ptr<File>& f) { return !f->background_; });
        if (chosen == files_.end() && !busy_) chosen = files_.begin();
        if (chosen == files_.end()) return nullptr;
        std::shared_ptr<File> file = *chosen;
        std::rotate(chosen, chosen + 1, files_.end());
        block = file->wanted_.front();
        file->wanted_.pop_front();
        file->read_[file->next_read_++ % file->read_.size()] = block;
        return file;
    }

    void loop() {
        std::unique_ptr<uint8_t[]> scratch;
        std::unique_lock hold(mutex_);
        for (;;) {
            FileRange block;
            std::shared_ptr<File> file;
            while (!stop_ && !(file = next(block))) {
                if (!busy_ && files_.empty()) idle_.notify_all();
                wake_.wait(hold);
            }
            if (stop_) return;
            ++busy_;
            hold.unlock();
            if (!scratch) scratch = std::make_unique_for_overwrite<uint8_t[]>(static_cast<size_t>(kBlock));
            const bool ok = file->warm(scratch.get(), block);
            if (ok) bytes_.fetch_add(static_cast<uint64_t>(block.end - block.at), std::memory_order_relaxed);
            hold.lock();
            --busy_;
            // A disk that fails is left to the game's own read, which says so.
            if (!ok) file->wanted_.clear();
            file.reset();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::vector<std::shared_ptr<File>> files_;  // those with something wanted
    std::vector<std::thread> threads_;
    size_t busy_ = 0;
    bool stop_ = false;
    std::atomic<uint64_t> bytes_{0};
};

// The game's own queue of packs to load from its archive, in its memory: what it reads after this, exactly.
//
// As its loader keeps it (fn_000171E0 and fn_000177E4 in the USA program), big-endian:
//   +0        the request under way, a copy of the queue's first
//   +52       512 requests of 52 bytes, round: +8 where in memory it goes, +28 its first sector, +32 its sectors
//   +26676    the first's number, +26680 the number after the last's
// The first stays in the queue until its pack is read. Found by its shape, at a read it must describe, so that no address
// of any one build is needed; where it isn't found, nothing is taken from it.
class ArchiveQueue {
public:
    // The program's writable memory, where the queue is.
    void look_in(std::vector<std::pair<uint32_t, uint32_t>> memory) { memory_ = std::move(memory), at_ = 0, looks_ = 0; }

    bool found() const { return at_ != 0; }

    // Adds what is still to be read after `from` (a read's place in the archive, or where one ended): the rest of the pack
    // under way, then the packs waiting. `to` is where the read at `from` goes (0: not a read). False if the queue doesn't
    // say this pack is under way.
    bool upcoming(const uint8_t* guest, uint32_t to, int64_t from, int64_t file_size, std::vector<FileRange>& out) {
        if (!at_ && !(to && find(guest, to, from))) return false;
        const uint32_t first = word(guest, at_ + kFirst), last = word(guest, at_ + kLast);
        if (first >= kRequests || last >= kRequests) return false;
        const auto range = [&](uint32_t request) {
            const int64_t at = int64_t{word(guest, request + kSector)} * kSectorBytes;
            return FileRange{at, at + int64_t{word(guest, request + kSectors)} * kSectorBytes};
        };
        const FileRange now = range(request_at(first));
        if (from < now.at || from > now.end || now.end > file_size) return false;
        if (from < now.end) out.push_back({from, now.end});
        if (first == last) return true;
        // (The game's other thread may be adding one: its number is counted before it is written. Then an old one is seen
        // in its place, a pack read lately: harmless.)
        for (uint32_t i = (first + 1) % kRequests; i != last && out.size() < kMost; i = (i + 1) % kRequests)
            if (const FileRange r = range(request_at(i)); r.at < r.end && r.end <= file_size) out.push_back(r);
        return true;
    }

private:
    static constexpr uint32_t kRequest = 52, kRequests = 512, kFirst = 26676, kLast = 26680, kSize = 26688;
    static constexpr uint32_t kTo = 8, kSector = 28, kSectors = 32;
    static constexpr int64_t kSectorBytes = 2048;
    static constexpr size_t kMost = 64;
    static constexpr unsigned kLooks = 16;  // (a look goes through 7 MB of memory: about a millisecond)

    static uint32_t word(const uint8_t* guest, uint32_t address) {
        const uint8_t* const p = guest + address;
        return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
    }
    uint32_t request_at(uint32_t number) const { return at_ + kRequest + number * kRequest; }

    bool find(const uint8_t* guest, uint32_t to, int64_t from) {
        if (from % kSectorBytes || looks_ >= kLooks) return false;
        ++looks_;
        const uint32_t sector = static_cast<uint32_t>(from / kSectorBytes);
        const std::array<uint8_t, 4> wanted{static_cast<uint8_t>(to >> 24), static_cast<uint8_t>(to >> 16), static_cast<uint8_t>(to >> 8), static_cast<uint8_t>(to)};
        uint32_t wanted_word = 0;
        std::memcpy(&wanted_word, wanted.data(), 4);
        for (const auto& [start, size] : memory_) {
            if (size < kSize) continue;
            for (uint32_t offset = 0; offset <= size - kSize; offset += 4) {
                const uint32_t at = start + offset;
                uint32_t here = 0;
                std::memcpy(&here, guest + at + kTo, 4);
                if (here != wanted_word || word(guest, at + kSector) != sector) continue;
                const uint32_t first = word(guest, at + kFirst), last = word(guest, at + kLast);
                if (first >= kRequests || last >= kRequests || first == last) continue;
                if (std::memcmp(guest + at, guest + at + kRequest + first * kRequest, kRequest) != 0) continue;
                at_ = at;
                return true;
            }
        }
        return false;
    }

    std::vector<std::pair<uint32_t, uint32_t>> memory_;  // address, bytes
    uint32_t at_ = 0;
    unsigned looks_ = 0;
};

// Before the game runs (main.cpp): the program's writable memory, how far ahead its archive may be read, and the archive
// itself, whose front is what the start and the menus load, pack after pack: read from now on, while the rest of the
// start is made ready.
void prepare_read_ahead(std::vector<std::pair<uint32_t, uint32_t>> program_memory, int64_t window, std::FILE* archive, int64_t front);

}  // namespace rr7
