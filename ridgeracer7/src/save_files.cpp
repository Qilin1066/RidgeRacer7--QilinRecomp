#include "save_files.hpp"
#include "file_time.hpp"
#include "held_save.hpp"
#include "sfo.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <ranges>
#include <limits>
#include <memory>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "qilin/host/cache_file.hpp"
#include "qilin/path.hpp"

namespace rr7 {

namespace stdfs = std::filesystem;

namespace {

// Why a save or its history failed, for the log (savedata.cpp): false, with `what` and the system's reason, if asked.
bool refuse(std::string* why, const std::string& what, const std::error_code& error = {}) {
    if (why) *why = error ? what + ": " + error.message() : what;
    return false;
}

std::optional<std::string> read_file(const stdfs::path& path, uint32_t offset, size_t size) {
    std::error_code error;
    if (!stdfs::is_regular_file(path, error)) return std::nullopt;
    const auto close_file = [](std::FILE* file) { std::fclose(file); };
    std::unique_ptr<std::FILE, decltype(close_file)> f(nullptr, close_file);
    bool held = false;  // (by another program: waited for, held_save.hpp)
    const bool opened = qilin::saves::open_waiting(path, false, &held, [&] {
        f.reset(qilin::open_file(path, "rb"));
        return f != nullptr;
    });
    if (!opened) return std::nullopt;
#ifdef _WIN32
    if (offset && _fseeki64(f.get(), offset, SEEK_SET) != 0) return std::nullopt;
#else
    if (offset && fseeko(f.get(), offset, SEEK_SET) != 0) return std::nullopt;
#endif
    // As long as the file says it is, read in one go; then on until its end, should it have grown.
    const uintmax_t length = stdfs::file_size(path, error);
    size_t request = error || length <= offset ? 0 : static_cast<size_t>(std::min<uintmax_t>(length - offset, 64u << 20));
    std::string bytes;
    while (bytes.size() < size) {
        request = std::min(std::max<size_t>(request, 1024), size - bytes.size());
        const size_t from = bytes.size();
        bytes.resize(from + request);
        const size_t n = std::fread(bytes.data() + from, 1, request, f.get());
        bytes.resize(from + n);
        if (n < request) break;
        request = 65536;
    }
    const bool ok = !std::ferror(f.get());
    if (std::fclose(f.release()) != 0 || !ok) return std::nullopt;
    return bytes;
}

// A folder renamed, tried again for half a second where Windows refuses: a virus scanner or an indexer holds one of the files
// just written or read.
bool rename_folder(const stdfs::path& from, const stdfs::path& to, std::error_code& error) {
    for (int k = 0;; ++k) {
        stdfs::rename(from, to, error);
        if (!error) return true;
        std::error_code gone;
        if (k == 10 || !stdfs::exists(from, gone)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

}  // namespace

std::optional<std::string> read_whole_file(const stdfs::path& path) {
    return read_file(path, 0, std::numeric_limits<size_t>::max());
}

namespace {
const char* const kDeleted = ".deleted";  // in a copy: the player deleted the save; before a save's name in savedata: what is left of it
}
bool SaveChanges::temporary(const stdfs::path& name) {
    if (name.filename() == kDeleted) return true;
    using Native = std::basic_string_view<stdfs::path::value_type>;
    const auto filename = name.filename();
    const Native text = filename.native();
    const auto digits = [](Native value) {
        return !value.empty() && std::ranges::all_of(value, [](auto ch) { return ch >= '0' && ch <= '9'; });
    };
    // "<process>.<serial>"
    const auto numbered = [&](Native suffix) {
        const auto dot = suffix.find('.');
        return dot != suffix.npos && digits(suffix.substr(0, dot)) && digits(suffix.substr(dot + 1));
    };
    // cache_file::write's own staging name, ".qilin.tmp.cache.<process>.<serial>" (what a save is written through now).
    static const stdfs::path staging = ".qilin.tmp.cache.";
    if (text.starts_with(staging.native())) return numbered(text.substr(staging.native().size()));
    // The name earlier versions staged under, "<name>.tmp.<process>.<serial>": one a crash left may still be there.
    static const stdfs::path legacy = ".tmp.";
    const auto marker = text.rfind(legacy.native());
    return marker != Native::npos && numbered(text.substr(marker + legacy.native().size()));
}

std::optional<std::string> SaveChanges::read(const std::string& file) const {
    if (const auto it = changed_.find(file); it != changed_.end()) return it->second;
    return read_whole_file(folder_ / file);
}

std::optional<std::string> SaveChanges::read(const std::string& file, uint32_t offset, uint32_t size) const {
    if (const auto it = changed_.find(file); it != changed_.end()) {
        if (!it->second) return std::nullopt;
        return it->second->substr(std::min<size_t>(offset, it->second->size()), size);
    }
    return read_file(folder_ / file, offset, size);
}

bool SaveChanges::write(const std::string& file, uint64_t offset, const uint8_t* data, size_t size, bool empty_first) {
    std::string bytes;
    if (size && (!data || size > bytes.max_size() || offset > bytes.max_size() - size)) return false;
    if (!empty_first) {
        if (const auto it = changed_.find(file); it != changed_.end()) {
            if (it->second) {
                // (Written in place: a file saved in pieces was copied whole for each.)
                std::string& kept = *it->second;
                if (size) {
                    if (kept.size() < offset + size) kept.resize(static_cast<size_t>(offset + size), '\0');
                    std::memcpy(kept.data() + offset, data, size);
                }
                return true;
            }
        } else {
            std::error_code error;
            const bool there = stdfs::exists(folder_ / file, error);
            if (error) return false;
            if (there) {
                auto old = read_whole_file(folder_ / file);
                if (!old) return false;
                bytes = std::move(*old);
            }
        }
    }
    if (size) {
        if (bytes.size() < offset + size) bytes.resize(static_cast<size_t>(offset + size), '\0');
        std::memcpy(bytes.data() + offset, data, size);
    }
    changed_[file] = std::move(bytes);
    return true;
}

namespace {
// The folder's own files, temporaries left out.
std::vector<stdfs::path> files_of(const stdfs::path& folder, std::error_code& error) {
    std::vector<stdfs::path> files;
    for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        std::error_code kind;
        if (stdfs::is_regular_file(it->symlink_status(kind)) && !SaveChanges::temporary(it->path().filename())) files.push_back(it->path());
    }
    return files;
}

// Beside the copies: a stage a new one is made in (".history-<ticks>-<n>"), with the copy in kMaking until every file of it is
// on the disk and then, by its name alone, in kWhole; the copy pushed out is in kOldest until the others have moved. Earlier
// versions made theirs in kIncoming, whole or not.
constexpr std::string_view kStage = ".history-", kDropped = ".dropped-";
const char* const kMaking = "making";
const char* const kWhole = "whole";
const char* const kOldest = "oldest";
const char* const kIncoming = "incoming";
// (Saves that Android's version 0.19 had set aside at a restore, whenever that was: SaveBackup.java.)
const char* const kEarlier = "earlier";
// The last copy of an earlier day, and of an earlier week.
const char* const kDated[] = {"day", "week"};
const char* const kFound = "found";

// A name for a folder of our own in `history`, which no other has.
stdfs::path own_folder(const stdfs::path& history, std::string_view prefix) {
    static std::atomic<uint64_t> sequence{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return history / (std::string(prefix) + std::to_string(ticks) + "-" + std::to_string(sequence++));
}
std::vector<stdfs::path> folders_named(const stdfs::path& history, std::string_view prefix) {
    const stdfs::path::string_type begins = stdfs::path(std::string(prefix)).native();
    std::vector<stdfs::path> found;
    std::error_code error;
    for (stdfs::directory_iterator it(history, error), end; !error && it != end; it.increment(error)) {
        std::error_code kind;
        if (stdfs::is_directory(it->symlink_status(kind)) && it->path().filename().native().starts_with(begins)) found.push_back(it->path());
    }
    std::ranges::sort(found);
    return found;
}
bool holds_files(const stdfs::path& folder) {
    std::error_code error;
    return stdfs::is_directory(folder, error) && !files_of(folder, error).empty() && !error;
}

// The days since 1970 of a file's time by the computer's own calendar (nothing if it can't be told).
std::optional<int64_t> calendar_day(stdfs::file_time_type time) {
    const auto at = static_cast<std::time_t>(std::chrono::floor<std::chrono::seconds>(qilin::unix_time(time)).count());
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &at) != 0) return std::nullopt;
#else
    if (!localtime_r(&at, &local)) return std::nullopt;
#endif
    const std::chrono::year_month_day date{std::chrono::year(local.tm_year + 1900), std::chrono::month(static_cast<unsigned>(local.tm_mon + 1)),
                                           std::chrono::day(static_cast<unsigned>(local.tm_mday))};
    return std::chrono::sys_days(date).time_since_epoch().count();
}
int64_t week_of(int64_t day) { return (day + 3) / 7; }  // (from Monday on; 1970 began on a Thursday)

// Five copies may be an hour's play: a player who sees a day later that something is gone had it in none of them. So the save about
// to be written over, `copy` of it, last written at `saved`, is kept as the last of its day if that isn't today, and of its week if
// that isn't this one. Made whole beside the one before it. One that can't be made is made the next time; the save doesn't wait for it.
void keep_dated(const stdfs::path& copy, const stdfs::path& history, stdfs::file_time_type saved) {
    const auto then = calendar_day(saved), today = calendar_day(stdfs::file_time_type::clock::now());
    if (!then || !today || saved == stdfs::file_time_type::min()) return;
    const bool earlier[] = {*then < *today, week_of(*then) < week_of(*today)};
    for (size_t k = 0; k < std::size(kDated); ++k) {
        if (!earlier[k]) continue;
        std::error_code error;
        const stdfs::path slot = history / kDated[k], made = history / (std::string(".") + kDated[k] + "-new"), old = history / (std::string(".") + kDated[k] + "-old");
        if (holds_files(slot) && same_files(copy, slot)) continue;
        stdfs::remove_all(made, error);
        if (error || !stdfs::create_directory(made, error)) continue;
        bool whole = true;
        for (const auto& file : files_of(copy, error)) {
            const auto bytes = read_whole_file(file);
            whole = whole && bytes && qilin::host::cache_file::write(made / file.filename(), *bytes);
            if (!whole) break;
            std::error_code unstamped;
            stdfs::last_write_time(made / file.filename(), saved, unstamped);
        }
        if (error || !whole) {
            stdfs::remove_all(made, error);
            continue;
        }
        stdfs::remove_all(old, error);
        if (stdfs::exists(slot, error) && !rename_folder(slot, old, error)) {
            stdfs::remove_all(made, error);
            continue;
        }
        if (rename_folder(made, slot, error)) stdfs::remove_all(old, error);
        else rename_folder(old, slot, error);
    }
}
// What keep_dated left as the program ended in the middle of it: the new one is whole once the one before has gone aside.
void settle_dated(const stdfs::path& history) {
    for (const char* const name : kDated) {
        std::error_code error;
        const stdfs::path slot = history / name, made = history / (std::string(".") + name + "-new"), old = history / (std::string(".") + name + "-old");
        if (!stdfs::exists(slot, error) && stdfs::exists(old, error) && !rename_folder(stdfs::exists(made, error) ? made : old, slot, error)) continue;
        stdfs::remove_all(made, error), stdfs::remove_all(old, error);
    }
}
}  // namespace

bool settle_save_history(const stdfs::path& history, int copies) {
    const auto slot = [&](size_t i) { return history / std::to_string(i + 1); };
    const auto count = static_cast<size_t>(std::max(copies, 0));
    std::error_code error;
    std::vector<stdfs::path> order;
    bool gap = false, gaps = false;
    for (size_t i = 0; i < count; ++i) {
        const auto there = stdfs::symlink_status(slot(i), error);
        if (!stdfs::exists(there)) {
            gap = true;
            continue;
        }
        if (!stdfs::is_directory(there)) return false;
        gaps = gaps || gap;
        order.push_back(slot(i));
    }
    const auto sweep = [&] { for (const auto& dropped : folders_named(history, kDropped)) stdfs::remove_all(dropped, error); };
    const auto stages = folders_named(history, kStage);
    if (stages.empty() && !gaps) return sweep(), true;
    std::vector<std::pair<stdfs::file_time_type, stdfs::path>> waiting, left, pushed_out;
    for (const auto& stage : stages) {
        const stdfs::path whole = stage / kWhole, oldest = stage / kOldest, incoming = stage / kIncoming;
        if (holds_files(whole)) waiting.emplace_back(copy_time(whole), whole);
        // (An earlier version's: whole if the copies had begun to move, and else of a save that wasn't written over.)
        if (holds_files(incoming) && (stdfs::exists(oldest, error) || !stdfs::exists(slot(0), error))) left.emplace_back(copy_time(incoming), incoming);
        if (holds_files(stage / kEarlier)) left.emplace_back(copy_time(stage / kEarlier), stage / kEarlier);
        if (holds_files(oldest)) pushed_out.emplace_back(copy_time(oldest), oldest);
    }
    // (What another version left, at any time since, goes among the others by its time.)
    std::ranges::stable_sort(left, [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [time, copy] : left)
        order.insert(std::ranges::find_if(order, [&](const stdfs::path& other) { return copy_time(other) <= time; }), copy);
    // (Each of this version's was made with the others in their places already: it is newer than all of them, whatever its time says. By the times
    // alone, the newest went after them, and was dropped, where the clock had been put back.)
    std::ranges::stable_sort(waiting, [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [time, copy] : waiting) order.insert(order.begin(), copy);
    std::ranges::stable_sort(pushed_out, [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [time, copy] : pushed_out) order.push_back(copy);
    // (By its name alone first: one half deleted would pass for a copy.)
    for (; order.size() > count; order.pop_back()) {
        const auto dropped = own_folder(history, kDropped);
        if (!rename_folder(order.back(), dropped, error)) return false;
    }
    // (Never past another: a move that fails, or the power, may end this anywhere, and what stands then is the order next time.)
    const auto keeps_order = [&](size_t i) {
        for (size_t at = 0; at < count; ++at) {
            const auto standing = std::ranges::find(order, slot(at));
            if (standing == order.end()) continue;
            const auto j = static_cast<size_t>(standing - order.begin());
            if ((j < i && at >= i) || (j > i && at <= i)) return false;
        }
        // (Nor one that waits before all after it have their places: what waits next time is newer than what has one.)
        const bool numbered = order[i].parent_path() == history;
        return numbered || std::ranges::all_of(std::views::iota(i + 1, order.size()), [&](size_t j) { return order[j] == slot(j); });
    };
    for (bool moved = true; moved;) {
        moved = false;
        for (size_t i = 0; i < order.size(); ++i) {
            if (order[i] == slot(i) || !keeps_order(i) || stdfs::exists(stdfs::symlink_status(slot(i), error))) continue;
            if (!rename_folder(order[i], slot(i), error)) return false;
            order[i] = slot(i);
            moved = true;
        }
    }
    for (const auto& stage : stages) stdfs::remove_all(stage, error);
    sweep();
    return true;
}

std::vector<stdfs::path> waiting_copies(const stdfs::path& history) {
    std::vector<std::pair<stdfs::file_time_type, stdfs::path>> waiting;
    for (const auto& stage : folders_named(history, kStage))
        if (holds_files(stage / kWhole)) waiting.emplace_back(copy_time(stage / kWhole), stage / kWhole);
    std::ranges::stable_sort(waiting, [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<stdfs::path> copies;
    for (auto& [time, copy] : waiting) copies.insert(copies.begin(), std::move(copy));
    return copies;
}

bool keep_save_history(const stdfs::path& folder, const stdfs::path& history, int copies, std::string* why, bool may_wait) {
    if (copies <= 0) return refuse(why, "no copies of the save to keep");
    std::error_code error;
    std::vector<stdfs::path> files;
    for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
        if (stdfs::is_regular_file(it->symlink_status(error)) && !SaveChanges::temporary(it->path().filename())) files.push_back(it->path());
    if (error) return refuse(why, "can't list " + qilin::shown_path(folder), error);
    if (files.empty()) return true;  // (nothing to keep)
    stdfs::create_directories(history, error);
    if (error) return refuse(why, "can't create " + qilin::shown_path(history), error);
    const auto count = static_cast<size_t>(copies);
    std::vector<stdfs::path> slots(count);
    std::vector<bool> present(count), moved(count);
    const auto look = [&] {
        for (size_t i = 0; i < count; ++i) {
            auto& slot = slots[i];
            slot = history / std::to_string(i + 1);
            const auto entry = stdfs::symlink_status(slot, error);
            if (error && error != std::errc::no_such_file_or_directory) return refuse(why, "can't look at " + qilin::shown_path(slot), error);
            present[i] = stdfs::exists(entry);
            if (present[i] && !stdfs::is_directory(entry)) return refuse(why, qilin::shown_path(slot) + " is not a folder (move it away)");
        }
        error.clear();
        return true;
    };
    if (!look()) return false;
    const bool settled = settle_save_history(history, copies);
    if (!look()) return false;
    const auto stage = own_folder(history, kStage);
    const auto making = stage / kMaking, made = stage / kWhole, oldest = stage / kOldest;
    if (!stdfs::create_directory(stage, error)) return refuse(why, "can't create " + qilin::shown_path(stage), error);
    if (!stdfs::create_directory(making, error)) {
        const std::error_code made_error = error;
        stdfs::remove(stage, error);
        return refuse(why, "can't create " + qilin::shown_path(making), made_error);
    }
    for (const stdfs::path& file : files) {
        const auto bytes = read_whole_file(file);
        if (!bytes || !qilin::host::cache_file::write(making / file.filename(), *bytes)) {
            stdfs::remove_all(stage, error);
            std::string filename;
            try {
                filename = qilin::shown_path(file);
            } catch (const std::system_error&) {
                filename = "a save file with a name that cannot be displayed";
            }
            return refuse(why, bytes ? "can't copy " + filename + " into the history (a full disk?)" : "can't read " + filename);
        }
    }
    if (!rename_folder(making, made, error)) {
        const std::error_code held = error;
        stdfs::remove_all(stage, error);
        return refuse(why, "can't finish the copy in " + qilin::shown_path(stage), held);
    }
    if (may_wait) keep_dated(made, history, copy_time(folder));
    // A copy that waits, for an older one another program holds: the next save or start puts it in its place. (No more of them than
    // there are copies, should that one be held for good.)
    const auto waits = [&] {
        std::vector<std::pair<stdfs::file_time_type, stdfs::path>> waiting;
        for (const auto& other : folders_named(history, kStage))
            if (holds_files(other / kWhole) && !stdfs::exists(other / kOldest, error)) waiting.emplace_back(copy_time(other / kWhole), other);
        std::ranges::stable_sort(waiting, [](const auto& a, const auto& b) { return a.first > b.first; });
        for (size_t i = count; i < waiting.size(); ++i)
            if (waiting[i].second != stage) stdfs::remove_all(waiting[i].second, error);
        return true;
    };
    if (!settled) {
        if (may_wait) return waits();
        stdfs::remove_all(stage, error);
        return refuse(why, "can't put the older copies in " + qilin::shown_path(history) + " in order (another program may have one open)");
    }
    // (Each tried again for a while: a save made as a scanner looked at the last one's copy was refused.)
    if (present.back()) rename_folder(slots.back(), oldest, error);
    const bool moved_oldest = present.back() && !error;
    for (size_t i = count - 1; i > 0 && !error; --i) {
        if (!present[i - 1]) continue;
        rename_folder(slots[i - 1], slots[i], error);
        moved[i - 1] = !error;
    }
    if (!error) rename_folder(made, slots.front(), error);
    if (!error) {
        stdfs::remove_all(stage, error);
        return true;
    }
    const std::error_code rotate = error;
    std::error_code restore;
    for (size_t i = 0; i + 1 < count && !restore; ++i)
        if (moved[i]) rename_folder(slots[i + 1], slots[i], restore);
    if (!restore && moved_oldest) rename_folder(oldest, slots.back(), restore);
    if (may_wait) return waits();
    if (restore) {
        // (Said where it is seen: the log, through the caller, or here.)
        const std::string kept = "the copies couldn't be put back in order either: " + qilin::shown_path(stage) + " holds them (" + restore.message() + ")";
        if (!why) std::fprintf(stderr, "save history: %s\n", kept.c_str());
        return refuse(why, "can't move the older copies in " + qilin::shown_path(history) + " down (" + rotate.message() + "); " + kept);
    }
    stdfs::remove_all(stage, error);
    return refuse(why, "can't move the older copies in " + qilin::shown_path(history) + " down (another program may have one open)", rotate);
}

namespace {
// Whether the save as it stands is the newest copy already, or (unless it must be `in_order`) one of those that wait.
bool kept_already(const stdfs::path& folder, const stdfs::path& history, bool in_order) {
    const auto same = [&](const stdfs::path& copy) { return holds_files(copy) && !copy_deleted(copy) && same_files(folder, copy); };
    if (same(history / "1")) return true;
    return !in_order && std::ranges::any_of(folders_named(history, kStage), [&](const stdfs::path& stage) { return same(stage / kWhole); });
}
}  // namespace

bool SaveChanges::commit(const stdfs::path& history, std::string* why, bool in_order) const {
    if (empty()) return true;
    const auto description_path = folder_ / "PARAM.SFO";
    if (description_) {
        std::error_code error;
        const auto status = stdfs::symlink_status(description_path, error);
        if (error && error != std::errc::no_such_file_or_directory)
            return refuse(why, "can't look at " + qilin::shown_path(description_path), error);
        if (stdfs::exists(status) && !stdfs::is_regular_file(status))
            return refuse(why, qilin::shown_path(description_path) + " is not a file");
    }
    using Snapshot = std::pair<stdfs::path, std::optional<std::string>>;
    std::vector<Snapshot> originals;
    originals.reserve(changed_.size());
    for (const auto& [file, bytes] : changed_) {
        const auto path = folder_ / file;
        std::error_code error;
        const auto status = stdfs::symlink_status(path, error);
        if (error && error != std::errc::no_such_file_or_directory) return refuse(why, "can't look at " + qilin::shown_path(path), error);
        std::optional<std::string> previous;
        if (stdfs::exists(status)) {
            if (!stdfs::is_regular_file(status)) return refuse(why, qilin::shown_path(path) + " is not a file");
            previous = read_whole_file(path);
            if (!previous) return refuse(why, "can't read " + qilin::shown_path(path));
        }
        originals.emplace_back(path, std::move(previous));
    }
    // (Kept already, where the last try got no further, or nothing has changed since: each try pushed an older copy out.)
    if (!kept_already(folder_, history, in_order)) {
        if (!keep_save_history(folder_, history, kHistory, why, !in_order)) return false;
        if (in_order) keep_dated(folder_, history, copy_time(folder_));  // (an older copy put back pushes this one out as any save does)
    } else {
        keep_dated(folder_, history, copy_time(folder_));
    }
    const auto apply = [](const stdfs::path& path, const std::optional<std::string>& bytes) {
        if (bytes) return qilin::host::cache_file::write(path, *bytes);
        std::error_code error;
        stdfs::remove(path, error);
        return !error;
    };
    size_t written = 0;
    for (const auto& entry : changed_) {
        if (!apply(originals[written].first, entry.second)) break;
        ++written;
    }
    if (written == originals.size() && (!description_ || apply(description_path, description_))) return true;
    std::string reason = "can't write " + qilin::shown_path(written < originals.size() ? originals[written].first : description_path) +
                         " (a full disk, or another program has it open?)";
    while (written) {
        const auto& [path, contents] = originals[--written];
        if (!apply(path, contents)) {
            const std::string lost = "couldn't put " + qilin::shown_path(path) + " back as it was: the save before is in " + qilin::shown_path(history / "1");
            if (!why) std::fprintf(stderr, "save data: %s\n", lost.c_str());
            reason += "; " + lost;
        }
    }
    return refuse(why, reason);
}

namespace {
const char* const kAsked = "restore";     // <name>/restore: the copy asked for
const char* const kTaken = ".restoring";  // it, while it is put in the save's place: always whole
const char* const kDone = ".restored";    // it, once that is over or it was cancelled (so that half of it deleted is never put back)

// The folders in save-history, one for each save.
std::vector<stdfs::path> histories_in(const stdfs::path& histories) {
    std::vector<stdfs::path> found;
    std::error_code error;
    for (stdfs::directory_iterator it(histories, error), end; !error && it != end; it.increment(error)) {
        std::error_code kind;
        // (Not one being made: offer_found_save.)
        if (it->is_directory(kind) && !it->path().filename().native().starts_with(stdfs::path(".").native())) found.push_back(it->path());
    }
    std::ranges::sort(found);
    return found;
}
// The copies of a save in its history, the newest first, the last of an earlier day and week, then the damaged ones.
std::vector<stdfs::path> copies_in(const stdfs::path& history) {
    std::vector<stdfs::path> copies;
    std::error_code error;
    for (int n = 1; n <= SaveChanges::kHistory; ++n)
        if (stdfs::path copy = history / std::to_string(n); stdfs::is_directory(copy, error)) copies.push_back(std::move(copy));
    for (const char* const dated : kDated)
        if (stdfs::path copy = history / dated; stdfs::is_directory(copy, error)) copies.push_back(std::move(copy));
    for (int n = 1; n <= 3; ++n)
        if (stdfs::path copy = history / "damaged" / std::to_string(n); stdfs::is_directory(copy, error)) copies.push_back(std::move(copy));
    return copies;
}
// Which deletion a copy is of (its mark's text, one for each): none if the player didn't delete that save.
std::optional<std::string> deletion_of(const stdfs::path& copy) {
    if (!copy_deleted(copy)) return std::nullopt;
    return read_whole_file(copy / kDeleted).value_or(std::string());
}
// The save of that deletion is there (again): its copies are any save's. Those of an earlier one stay deleted.
void forget_deletion(const stdfs::path& history, const std::optional<std::string>& which) {
    if (!which) return;
    std::error_code error;
    for (const auto& copy : copies_in(history))
        if (deletion_of(copy) == which) stdfs::remove(copy / kDeleted, error);
}
// What is left of the deleted saves in `saves`: their files go; a folder in one, which no save has, stays with it.
void sweep_deleted(const stdfs::path& saves) {
    std::vector<stdfs::path> left;
    std::error_code error;
    const stdfs::path::string_type mark = stdfs::path(std::string(kDeleted) + "-").native();
    for (stdfs::directory_iterator it(saves, error), end; !error && it != end; it.increment(error)) {
        std::error_code kind;
        if (it->is_directory(kind) && it->path().filename().native().starts_with(mark)) left.push_back(it->path());
    }
    for (const auto& folder : left) {
        // (A save the player keeps elsewhere, its folder here a link there: the link alone goes, nothing outside.)
        const auto kind_of = stdfs::symlink_status(folder, error);
        if (error || kind_of.type() != stdfs::file_type::directory) {
            if (!error) stdfs::remove(folder, error);
            continue;
        }
        std::vector<stdfs::path> files;
        for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
            std::error_code kind;
            if (!stdfs::is_directory(it->symlink_status(kind))) files.push_back(it->path());
        }
        for (const auto& file : files) stdfs::remove(file, error);
        stdfs::remove(folder, error);
    }
}
}  // namespace

std::string time_words(stdfs::file_time_type time) {
    if (time == stdfs::file_time_type::min()) return "at an unknown time";
    return clock_words(std::chrono::floor<std::chrono::seconds>(qilin::unix_time(time)).count());
}
std::string clock_words(int64_t seconds) {
    const auto at = static_cast<std::time_t>(seconds);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &at) != 0) return "at an unknown time";
#else
    if (!localtime_r(&at, &local)) return "at an unknown time";
#endif
    char text[32];
    return std::strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S", &local) ? text : "at an unknown time";
}

bool copy_deleted(const stdfs::path& copy) {
    std::error_code error;
    return stdfs::exists(copy / kDeleted, error);
}

bool delete_save(const stdfs::path& saves, const stdfs::path& histories, const std::string& name, std::string* why) {
    const stdfs::path folder = saves / qilin::native_path(name), history = histories / qilin::native_path(name);
    std::error_code error;
    if (!stdfs::is_directory(folder, error)) return refuse(why, "it isn't there", error);
    // (Kept already where the last try got no further: each try pushed an older copy out.)
    if (!same_files(folder, history / "1") && !keep_save_history(folder, history, SaveChanges::kHistory, why)) return false;
    // (Read back: it is all that will be left. A file that is a link isn't in it.)
    for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        std::error_code kind;
        const auto entry = it->symlink_status(kind);
        if (kind || (!stdfs::is_regular_file(entry) && !stdfs::is_directory(entry))) return refuse(why, "a file of it is a link to somewhere else");
    }
    if (error || !same_files(folder, history / "1")) return refuse(why, "its copy can't be read back", error);
    const std::string mark = "deleted " + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "\n";
    const auto failed = [&](const std::string& what) {
        const std::error_code reason = error;
        forget_deletion(history, mark);
        return refuse(why, what, reason);
    };
    for (const auto& copy : copies_in(history))
        if ((copy == history / "1" || !copy_deleted(copy)) && !qilin::host::cache_file::write(copy / kDeleted, mark)) return failed("can't write to " + qilin::shown_path(copy) + " (a full disk?)");
    // (Asked before the save was deleted: carried out at the next start, it would be back.)
    const bool asked = stdfs::exists(history / kAsked, error);
    stdfs::remove_all(history / kDone, error);
    if (asked && !rename_folder(history / kAsked, history / kDone, error)) return failed("the copy asked back for the next start can't be given up");
    stdfs::path aside;
    for (int n = 1;; ++n) {
        std::error_code look;
        aside = saves / qilin::native_path(std::string(kDeleted) + "-" + std::to_string(n) + "-" + name);
        if (!stdfs::exists(stdfs::symlink_status(aside, look))) break;
    }
    if (!rename_folder(folder, aside, error)) {
        std::error_code again;
        if (asked) rename_folder(history / kDone, history / kAsked, again);
        return failed("another program may have it open");
    }
    stdfs::remove_all(history / kDone, error);
    sweep_deleted(saves);
    return true;
}

bool same_files(const stdfs::path& a, const stdfs::path& b) {
    std::error_code error;
    const auto ours = files_of(a, error);
    if (error) return false;
    const auto theirs = files_of(b, error);
    return !error && ours.size() == theirs.size() && std::ranges::all_of(ours, [&](const stdfs::path& file) {
        const auto bytes = read_whole_file(file);
        return bytes && read_whole_file(b / file.filename()) == bytes;
    });
}

stdfs::file_time_type copy_time(const stdfs::path& copy) {
    std::error_code error;
    stdfs::file_time_type newest = stdfs::file_time_type::min();
    for (const auto& file : files_of(copy, error))
        if (const auto t = stdfs::last_write_time(file, error); !error) newest = std::max(newest, t);
    return newest;
}

bool replace_damaged_save(const stdfs::path& folder, const stdfs::path& copy, const stdfs::path& damaged, std::string* why) {
    std::error_code error;
    auto files = files_of(copy, error);
    if (error || files.empty()) return refuse(why, "the copy can't be read", error);
    // (All read before anything is written: a copy that fails half way changes nothing.)
    std::ranges::stable_partition(files, [](const stdfs::path& file) { return file.filename() != "PARAM.SFO"; });
    std::vector<std::string> contents;
    for (const auto& file : files) {
        auto bytes = read_whole_file(file);
        if (!bytes) return refuse(why, "can't read " + qilin::shown_path(file));
        contents.push_back(std::move(*bytes));
    }
    // (Kept already, where the write below failed at the last start, on a full disk say: kept again at each start, it pushed the
    // others out.)
    if (!same_files(folder, damaged / "1") && !keep_save_history(folder, damaged, 3, why)) return false;
    for (size_t i = 0; i < files.size(); ++i)
        if (!qilin::host::cache_file::write(folder / files[i].filename(), contents[i]))
            return refuse(why, "can't write " + qilin::shown_path(folder / files[i].filename()));
    return true;
}

std::string save_words(const stdfs::path& folder, const std::string& name) { return description_words(read_whole_file(folder / "PARAM.SFO").value_or(""), name); }
std::string description_words(const std::string& bytes, const std::string& name) {
    const auto sfo = qilin::Sfo::parse({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
    if (!sfo) return name;
    std::string words;
    for (const char* const key : {"SUB_TITLE", "DETAIL"}) {
        const std::string text = sfo->text(key).value_or("");
        // (The menu's letters are Latin: a name in Japanese would be question marks.)
        if (std::ranges::any_of(text, [](char ch) { return (static_cast<uint8_t>(ch) < 0x20 && ch != '\n' && ch != '\r') || static_cast<uint8_t>(ch) > 0xc5; })) continue;
        for (size_t at = 0; at < text.size();) {
            const size_t end = std::min(text.find_first_of("\r\n", at), text.size());
            if (end > at && words.size() < 160) words += (words.empty() ? "" : ", ") + text.substr(at, end - at);
            at = end + 1;
        }
    }
    return words.empty() ? name : words + " (" + name + ")";
}

std::vector<SaveCopy> save_copies(const stdfs::path& histories) {
    std::vector<SaveCopy> found;
    for (const stdfs::path& save : histories_in(histories)) {
        const std::string name = qilin::utf8_path(save.filename());
        const auto add = [&](const stdfs::path& folder, int number, const std::string& how, bool damaged) {
            if (holds_files(folder)) found.push_back({name, number, save_words(folder, name) + ", " + how + " " + time_words(copy_time(folder)), folder, damaged, copy_time(folder)});
        };
        for (const stdfs::path& folder : waiting_copies(save)) add(folder, 0, "replaced", false);
        for (int n = 1; n <= SaveChanges::kHistory; ++n) {
            const stdfs::path folder = save / std::to_string(n);
            // (A copy is written as the game saves over it: its files' time is when that was. Of a deleted save's, only the newest
            // is the one deleted.)
            const bool deleted = copy_deleted(folder) && (n == 1 || deletion_of(save / std::to_string(n - 1)) != deletion_of(folder));
            add(folder, n, deleted ? "deleted" : "replaced", false);
        }
        int number = SaveChanges::kHistory;
        for (const char* const dated : kDated) {
            ++number;
            // (Not twice: on the day's first saves it is among the five still, and the week's may be the day's.)
            const stdfs::path folder = save / dated;
            if (std::ranges::any_of(found, [&](const SaveCopy& other) { return other.save == name && same_files(folder, other.folder); })) continue;
            add(folder, number, std::string("the last of an earlier ") + dated + ", saved", false);
        }
        for (int n = 1; n <= 3; ++n) add(save / "damaged" / std::to_string(n), ++number, "damaged or another disc's, set aside", true);
        add(save / kFound, ++number, "found in RPCS3, saved", false);
    }
    return found;
}

bool offer_found_save(const stdfs::path& saves, const stdfs::path& histories, const stdfs::path& home, const std::string& name, const std::string& file, uint8_t first) {
    const stdfs::path history = histories / qilin::native_path(name);
    std::error_code error;
    if (stdfs::exists(saves / qilin::native_path(name), error) || error) return false;
    // (A history with no copy in it says nothing: a save asked for from a .zip, and then given up, leaves one.)
    const bool there = stdfs::exists(history, error);
    if (error) return false;
    if (there) {
        if (!copies_in(history).empty() || !waiting_copies(history).empty()) return false;
        for (const char* const other : {kFound, kAsked, kTaken})
            if (stdfs::exists(history / other, error) || error) return false;
    }
    stdfs::path best;
    stdfs::file_time_type when = stdfs::file_time_type::min();
    for (stdfs::directory_iterator it(home, error), end; !error && it != end; it.increment(error)) {
        const stdfs::path folder = it->path() / "savedata" / qilin::native_path(name);
        const auto game = read_file(folder / qilin::native_path(file), 0, 1);
        if (!game || game->empty() || static_cast<uint8_t>(game->front()) != first) continue;
        const auto described = read_whole_file(folder / "PARAM.SFO");
        if (!described || !qilin::Sfo::parse({reinterpret_cast<const uint8_t*>(described->data()), described->size()})) continue;
        if (const auto time = copy_time(folder); best.empty() || time > when) best = folder, when = time;
    }
    if (best.empty()) return false;
    // (Made under another name first, so that the program ending in the middle leaves no half of one to choose.)
    const stdfs::path made = histories / qilin::native_path(".found-" + name);
    stdfs::remove_all(made, error);
    stdfs::create_directories(made / kFound, error);
    bool whole = !error;
    for (const auto& from : files_of(best, error)) {
        const auto bytes = read_whole_file(from);
        whole = whole && bytes && qilin::host::cache_file::write(made / kFound / from.filename(), *bytes);
        std::error_code unstamped;
        if (whole) stdfs::last_write_time(made / kFound / from.filename(), when, unstamped);
    }
    if (whole && !error && there && rename_folder(made / kFound, history / kFound, error)) {
        stdfs::remove_all(made, error);
        return true;
    }
    if (whole && !error && !there && rename_folder(made, history, error)) return true;
    stdfs::remove_all(made, error);
    return false;
}

bool ask_save_restore(const stdfs::path& histories, const SaveCopy& copy, std::string* why) {
    std::error_code error;
    // (Where it is now, by its files' time: the copies may have moved since they were listed, and another stood in this one's place.)
    stdfs::path from = copy.folder;
    const auto listed = copy.time;
    const bool timed = listed != stdfs::file_time_type::min();
    if (timed && copy_time(from) != listed) {
        from.clear();
        for (const SaveCopy& other : save_copies(histories))
            if (other.save == copy.save && other.damaged == copy.damaged && other.time == listed) from = other.folder;
        if (from.empty()) return refuse(why, "the copies have changed since they were listed: look at the list again");
    }
    const auto files = files_of(from, error);
    if (error || files.empty()) return refuse(why, "the copy can't be read", error);
    std::map<std::string, std::string> contents;
    for (const auto& file : files) {
        auto bytes = read_whole_file(file);
        if (!bytes) return refuse(why, "can't read " + qilin::shown_path(file));
        contents.emplace(qilin::utf8_path(file.filename()), std::move(*bytes));
    }
    // (Moved meanwhile: what was read is the copy as it stands, every file of it, or another's in part.)
    const auto still = files_of(from, error);
    const bool same = !error && still.size() == contents.size() && std::ranges::all_of(still, [&](const stdfs::path& file) {
        const auto read = contents.find(qilin::utf8_path(file.filename()));
        return read != contents.end() && read_whole_file(file) == read->second;
    });
    if (timed && (copy_time(from) != listed || !same)) return refuse(why, "the copies have changed since they were listed: look at the list again");
    return ask_save_files(histories, copy.save, contents, why);
}

bool ask_save_files(const stdfs::path& histories, const std::string& name, const std::map<std::string, std::string>& files, std::string* why) {
    if (files.empty()) return refuse(why, "the copy can't be read");
    const stdfs::path save = histories / qilin::native_path(name), asked = save / kAsked, stage = save / ".restore-new";
    std::error_code error;
    stdfs::create_directories(save, error);  // (none yet where the game hasn't saved twice)
    if (error) return refuse(why, "can't create " + qilin::shown_path(save), error);
    stdfs::remove_all(stage, error);
    if (!stdfs::create_directory(stage, error)) return refuse(why, "can't create " + qilin::shown_path(stage), error);
    for (const auto& [file, bytes] : files) {
        if (qilin::host::cache_file::write(stage / qilin::native_path(file), bytes)) continue;
        stdfs::remove_all(stage, error);
        return refuse(why, "the copy can't be made (a full disk?)");
    }
    stdfs::remove_all(asked, error);
    if (!error) stdfs::rename(stage, asked, error);
    if (!error) return true;
    const std::error_code failed = error;
    stdfs::remove_all(stage, error);
    return refuse(why, "can't create " + qilin::shown_path(asked), failed);
}

std::vector<std::string> save_restores_asked(const stdfs::path& histories) {
    std::vector<std::string> names;
    for (const stdfs::path& save : histories_in(histories)) {
        std::error_code error;
        if (stdfs::is_directory(save / kAsked, error)) names.push_back(qilin::utf8_path(save.filename()));
    }
    return names;
}

bool cancel_save_restore(const stdfs::path& histories, const std::string& save) {
    const stdfs::path folder = histories / qilin::native_path(save);
    std::error_code error;
    stdfs::remove_all(folder / kDone, error);
    if (!rename_folder(folder / kAsked, folder / kDone, error)) return false;
    stdfs::remove_all(folder / kDone, error);
    return true;
}

namespace {
// Whether the program ended in the middle of putting `copy` in the place of `save`: some of the save's files are the copy's
// already, the rest still those it replaced (`replaced`, the newest of the history), and none is anything else, as it would be
// once the game had saved.
bool half_restored(const stdfs::path& save, const stdfs::path& copy, const stdfs::path& replaced) {
    std::error_code error;
    const auto theirs = files_of(copy, error);
    if (error || theirs.empty()) return false;
    const auto ours = files_of(save, error);
    if (error) return false;
    size_t put = 0;
    bool put_new = false;
    for (const auto& file : ours) {
        const auto now = read_whole_file(file), older = read_whole_file(copy / file.filename()), before = read_whole_file(replaced / file.filename());
        if (!now) return false;
        if (now == older) ++put, put_new = put_new || now != before;
        else if (now != before) return false;
    }
    return put_new && (put < theirs.size() || put < ours.size());
}
// The request over, whole or not at all: a claimed one is told by its name alone.
void restore_over(const stdfs::path& history) {
    std::error_code error;
    stdfs::remove_all(history / kDone, error);
    if (rename_folder(history / kTaken, history / kDone, error)) stdfs::remove_all(history / kDone, error);
}
}  // namespace

std::vector<std::string> apply_save_restores(const stdfs::path& saves, const stdfs::path& histories) {
    std::vector<std::string> said;
    sweep_deleted(saves);
    for (const stdfs::path& history : histories_in(histories))
        settle_save_history(history, SaveChanges::kHistory), settle_save_history(history / "damaged", 3), settle_dated(history);
    // (A deletion the program ended in the middle of: the save is still there, as its newest copy has it.)
    for (const stdfs::path& history : histories_in(histories))
        if (copy_deleted(history / "1") && same_files(saves / history.filename(), history / "1")) forget_deletion(history, deletion_of(history / "1"));
    // One the program ended in the middle of (the power gone, say) is asked again if it left the save half the one and half the
    // other; else the save is whole, and stays as it is.
    for (const stdfs::path& history : histories_in(histories)) {
        std::error_code error;
        if (!stdfs::is_directory(history / kTaken, error)) continue;
        if (!stdfs::exists(history / kAsked, error) && half_restored(saves / history.filename(), history / kTaken, history / "1"))
            rename_folder(history / kTaken, history / kAsked, error);
        else restore_over(history);
    }
    for (const std::string& name : save_restores_asked(histories)) {
        const stdfs::path history = histories / qilin::native_path(name), folder = saves / qilin::native_path(name);
        const auto failed = [&](const std::string& reason) {
            said.push_back("The older copy of the save " + name + " couldn't be put back (" + reason + "): the save is as it was. It is tried again at the next start.");
        };
        std::error_code error;
        // The request is taken away before the save is touched: put back first and the request then not removed, the older
        // copy replaced the save again at the next start, with all that was played since.
        stdfs::remove_all(history / kTaken, error);
        if (!rename_folder(history / kAsked, history / kTaken, error)) {
            failed(error.message());
            continue;
        }
        const auto ask_again = [&](const std::string& reason) {
            std::error_code again;
            if (rename_folder(history / kTaken, history / kAsked, again)) return failed(reason);
            said.push_back("The older copy of the save " + name + " couldn't be put back (" + reason + "): the save is as it was. Ask for it again in the settings.");
        };
        const auto files = files_of(history / kTaken, error);
        if (error || files.empty()) {
            restore_over(history);
            said.push_back("The older copy of the save " + name + " couldn't be read: the save is as it was.");
            continue;
        }
        const bool there = stdfs::exists(folder, error);  // (not one the player deleted)
        stdfs::create_directories(folder, error);
        if (error) {
            ask_again(error.message());
            continue;
        }
        SaveChanges changes(folder);
        bool read = true;
        std::vector<std::string> kept;
        for (const auto& file : files) {
            auto bytes = read_whole_file(file);
            const std::string filename = qilin::utf8_path(file.filename());
            kept.push_back(filename);
            if (!bytes) read = false;
            else if (filename == "PARAM.SFO") changes.describe(std::move(*bytes));
            else read = read && changes.write(filename, 0, reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size(), true);
        }
        for (const auto& file : files_of(folder, error))  // (what the older save didn't have)
            if (const std::string filename = qilin::utf8_path(file.filename()); std::ranges::find(kept, filename) == kept.end()) changes.remove(filename);
        std::vector<std::optional<std::string>> deletions;  // (the one it was deleted in: the player has that save back)
        for (const auto& copy : copies_in(history))
            if (copy_deleted(copy) && same_files(copy, history / kTaken)) deletions.push_back(deletion_of(copy));
        std::string why;
        if (!read) ask_again("a file of it can't be read");
        else if (!changes.commit(history, &why, true)) ask_again(why);
        else {
            restore_over(history);
            for (const auto& deletion : deletions) forget_deletion(history, deletion);
            said.push_back("The older copy of the save " + name + " was put back." + (there ? " The save it replaced is kept as the newest copy." : ""));
        }
    }
    return said;
}

}  // namespace rr7
