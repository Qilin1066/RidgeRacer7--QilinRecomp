// A save that another program holds: on Windows a virus scanner, the search
// indexer, a cloud folder's upload or a backup can have a file open without
// sharing it, mostly for a fraction of a second. The file is there, only it
// can't be read now, and a game told so takes its save for damaged and makes
// a new one over it.
//
// So the open is tried again for up to held_wait_ms (open_waiting; never on
// the thread that draws the window). A save still held then is remembered
// (unread_saves): it isn't written, replaced or deleted until the game has
// read it, and the player is told on the screen (take_note).
//
// The same file in the Qilin recomps that keep a console's save files.
// Elsewhere than on Windows nothing holds a file this way. Runtime code: no
// std::format.
#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#if defined(_WIN32)
#include <share.h>
#endif

namespace qilin::saves {

inline unsigned held_wait_ms = 2000;  // (shorter in the tests)

// Whether another program keeps `path` from being opened (with `write`, for writing) at this moment.
inline bool held_by_another([[maybe_unused]] const std::filesystem::path& path, [[maybe_unused]] bool write = false) {
#if defined(_WIN32)
    if (std::FILE* const f = _wfsopen(path.c_str(), write ? L"r+b" : L"rb", _SH_DENYNO)) {
        std::fclose(f);
        return false;
    }
    const unsigned long why = _doserrno;
    return why == 32 || why == 33;  // ERROR_SHARING_VIOLATION, ERROR_LOCK_VIOLATION
#else
    return false;
#endif
}

// `open` (true: done) made again while another program holds `path`. False
// with *held set: held to the end; without: it failed for another reason.
// `waiting` is called once, before the first pause.
template <class Open, class Waiting>
bool open_waiting(const std::filesystem::path& path, bool write, bool* held, Open open, Waiting waiting) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(held_wait_ms);
    *held = false;
    for (bool waited = false;;) {
        if (open()) return true;
        if (!held_by_another(path, write)) {
#if defined(_WIN32)
            if (open()) return true;  // (let go between the two)
            if (!held_by_another(path, write)) return false;
#else
            return false;
#endif
        }
        if (std::chrono::steady_clock::now() >= until) {
            *held = true;
            return false;
        }
        if (!std::exchange(waited, true)) waiting();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
template <class Open>
bool open_waiting(const std::filesystem::path& path, bool write, bool* held, Open open) {
    return open_waiting(path, write, held, std::move(open), [] {});
}

// The saves the game asked for and couldn't be given, until it has read them.
class UnreadSaves {
public:
    // Held to the end of the wait when the game opened it to read.
    void add(const std::filesystem::path& path) {
        const std::lock_guard lock(mutex_);
        unread_.insert(key(path));
        note_ = name(path) + " is being used by another program (a virus scanner, a cloud folder or a backup, say) and can't be read.\n"
                             "Your save is kept as it is. Close that program and start the game again.";
    }
    // The game has read from it: it is the game's again.
    void read(const std::filesystem::path& path) {
        const std::lock_guard lock(mutex_);
        if (!unread_.empty()) unread_.erase(key(path));
    }
    // Whether `path`, or a file in the folder `path`, is one: it mustn't be written, replaced, moved or deleted.
    bool refuses(const std::filesystem::path& path) {
        const std::lock_guard lock(mutex_);
        if (unread_.empty()) return false;
        const std::string at = key(path);
        for (const std::string& save : unread_)
            if (save.starts_with(at) && (save.size() == at.size() || save[at.size()] == '/')) {
                note_ = name(path) + " wasn't saved: another program was using your save, so the game couldn't read it.\n"
                                     "The save from before is kept. Start the game again to go on with it.";
                return true;
            }
        return false;
    }
    // Another program holds a save the game writes: the save stays as it was.
    void not_written(const std::filesystem::path& path) {
        const std::lock_guard lock(mutex_);
        note_ = name(path) + " can't be saved: another program (a virus scanner, a cloud folder or a backup, say) is using it.\n"
                             "The save from before is kept. Close that program and save again.";
    }
    // What to tell the player, once each time ("": nothing).
    std::string take_note() {
        const std::lock_guard lock(mutex_);
        return std::exchange(note_, {});
    }

private:
    static std::string text(const std::filesystem::path& path) {
        const std::u8string s = path.generic_u8string();
        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    }
    static std::string name(const std::filesystem::path& path) { return text(path.filename()); }
    static std::string key(const std::filesystem::path& path) {
        std::string k = text(path.lexically_normal());
#if defined(_WIN32)  // (the same file in any case)
        for (char& c : k)
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
#endif
        while (k.ends_with('/')) k.pop_back();
        return k;
    }
    std::mutex mutex_;
    std::set<std::string> unread_;
    std::string note_;
};
// (Never destroyed: a read may still be under way as the program ends.)
inline UnreadSaves& unread_saves() {
    static auto* const saves = new UnreadSaves;
    return *saves;
}

}  // namespace qilin::saves
