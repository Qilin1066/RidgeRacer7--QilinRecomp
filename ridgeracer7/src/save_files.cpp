#include "save_files.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <system_error>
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
    std::unique_ptr<std::FILE, decltype(close_file)> f(qilin::open_file(path, "rb"), close_file);
    if (!f) return std::nullopt;
#ifdef _WIN32
    if (offset && _fseeki64(f.get(), offset, SEEK_SET) != 0) return std::nullopt;
#else
    if (offset && fseeko(f.get(), offset, SEEK_SET) != 0) return std::nullopt;
#endif
    std::string bytes;
    char block[65536];
    while (bytes.size() < size) {
        const auto request = std::min(sizeof block, size - bytes.size());
        const size_t n = std::fread(block, 1, request, f.get());
        bytes.append(block, n);
        if (n < request) break;
    }
    const bool ok = !std::ferror(f.get());
    if (std::fclose(f.release()) != 0 || !ok) return std::nullopt;
    return bytes;
}

}  // namespace

std::optional<std::string> read_whole_file(const stdfs::path& path) {
    return read_file(path, 0, std::numeric_limits<size_t>::max());
}

bool SaveChanges::temporary(const stdfs::path& name) {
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
            if (it->second) bytes = *it->second;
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

bool keep_save_history(const stdfs::path& folder, const stdfs::path& history, int copies, std::string* why) {
    if (copies <= 0) return refuse(why, "no copies of the save to keep");
    std::error_code error;
    std::vector<stdfs::path> files;
    for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
        if (stdfs::is_regular_file(it->symlink_status(error)) && !SaveChanges::temporary(it->path().filename())) files.push_back(it->path());
    if (error) return refuse(why, "can't list " + qilin::utf8_path(folder), error);
    if (files.empty()) return true;  // (nothing to keep)
    stdfs::create_directories(history, error);
    if (error) return refuse(why, "can't create " + qilin::utf8_path(history), error);
    const auto count = static_cast<size_t>(copies);
    std::vector<stdfs::path> slots(count);
    std::vector<bool> present(count), moved(count);
    for (size_t i = 0; i < count; ++i) {
        auto& slot = slots[i];
        slot = history / std::to_string(i + 1);
        const auto entry = stdfs::symlink_status(slot, error);
        if (error && error != std::errc::no_such_file_or_directory) return refuse(why, "can't look at " + qilin::utf8_path(slot), error);
        present[i] = stdfs::exists(entry);
        if (present[i] && !stdfs::is_directory(entry)) return refuse(why, qilin::utf8_path(slot) + " is not a folder (move it away)");
    }
    static std::atomic<uint64_t> sequence{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto stage = history / (".history-" + std::to_string(ticks) + "-" + std::to_string(sequence++));
    const auto made = stage / "incoming", oldest = stage / "oldest";
    if (!stdfs::create_directory(stage, error)) return refuse(why, "can't create " + qilin::utf8_path(stage), error);
    if (!stdfs::create_directory(made, error)) {
        const std::error_code made_error = error;
        stdfs::remove(stage, error);
        return refuse(why, "can't create " + qilin::utf8_path(made), made_error);
    }
    for (const stdfs::path& file : files) {
        const auto bytes = read_whole_file(file);
        if (!bytes || !qilin::host::cache_file::write(made / file.filename(), *bytes)) {
            stdfs::remove_all(stage, error);
            std::string filename;
            try {
                filename = qilin::utf8_path(file);
            } catch (const std::system_error&) {
                filename = "a save file with a name that cannot be displayed";
            }
            return refuse(why, bytes ? "can't copy " + filename + " into the history (a full disk?)" : "can't read " + filename);
        }
    }
    if (present.back()) stdfs::rename(slots.back(), oldest, error);
    const bool moved_oldest = present.back() && !error;
    for (size_t i = count - 1; i > 0 && !error; --i) {
        if (!present[i - 1]) continue;
        stdfs::rename(slots[i - 1], slots[i], error);
        moved[i - 1] = !error;
    }
    if (!error) stdfs::rename(made, slots.front(), error);
    if (!error) {
        stdfs::remove_all(stage, error);
        return true;
    }
    const std::error_code rotate = error;
    std::error_code restore;
    for (size_t i = 0; i + 1 < count && !restore; ++i)
        if (moved[i]) stdfs::rename(slots[i + 1], slots[i], restore);
    if (!restore && moved_oldest) stdfs::rename(oldest, slots.back(), restore);
    if (restore) {
        // (Said where it is seen: the log, through the caller, or here.)
        const std::string kept = "the copies couldn't be put back in order either: " + qilin::utf8_path(stage) + " holds them (" + restore.message() + ")";
        if (!why) std::fprintf(stderr, "save history: %s\n", kept.c_str());
        return refuse(why, "can't move the older copies in " + qilin::utf8_path(history) + " down (" + rotate.message() + "); " + kept);
    }
    stdfs::remove_all(stage, error);
    return refuse(why, "can't move the older copies in " + qilin::utf8_path(history) + " down (another program may have one open)", rotate);
}

bool SaveChanges::commit(const stdfs::path& history, std::string* why) const {
    if (empty()) return true;
    const auto description_path = folder_ / "PARAM.SFO";
    if (description_) {
        std::error_code error;
        const auto status = stdfs::symlink_status(description_path, error);
        if (error && error != std::errc::no_such_file_or_directory)
            return refuse(why, "can't look at " + qilin::utf8_path(description_path), error);
        if (stdfs::exists(status) && !stdfs::is_regular_file(status))
            return refuse(why, qilin::utf8_path(description_path) + " is not a file");
    }
    using Snapshot = std::pair<stdfs::path, std::optional<std::string>>;
    std::vector<Snapshot> originals;
    originals.reserve(changed_.size());
    for (const auto& [file, bytes] : changed_) {
        const auto path = folder_ / file;
        std::error_code error;
        const auto status = stdfs::symlink_status(path, error);
        if (error && error != std::errc::no_such_file_or_directory) return refuse(why, "can't look at " + qilin::utf8_path(path), error);
        std::optional<std::string> previous;
        if (stdfs::exists(status)) {
            if (!stdfs::is_regular_file(status)) return refuse(why, qilin::utf8_path(path) + " is not a file");
            previous = read_whole_file(path);
            if (!previous) return refuse(why, "can't read " + qilin::utf8_path(path));
        }
        originals.emplace_back(path, std::move(previous));
    }
    if (!keep_save_history(folder_, history, kHistory, why)) return false;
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
    std::string reason = "can't write " + qilin::utf8_path(written < originals.size() ? originals[written].first : description_path) +
                         " (a full disk, or another program has it open?)";
    while (written) {
        const auto& [path, contents] = originals[--written];
        if (!apply(path, contents)) {
            const std::string lost = "couldn't put " + qilin::utf8_path(path) + " back as it was: the save before is in " + qilin::utf8_path(history / "1");
            if (!why) std::fprintf(stderr, "save data: %s\n", lost.c_str());
            reason += "; " + lost;
        }
    }
    return refuse(why, reason);
}

}  // namespace rr7
