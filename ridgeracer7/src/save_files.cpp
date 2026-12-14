#include "save_files.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <system_error>
#include <vector>

#include "qilin/host/cache_file.hpp"
#include "qilin/path.hpp"

namespace rr7 {

namespace stdfs = std::filesystem;

std::optional<std::string> read_whole_file(const stdfs::path& path) {
    std::error_code error;
    if (!stdfs::is_regular_file(path, error)) return std::nullopt;
    std::FILE* f = qilin::open_file(path, "rb");
    if (!f) return std::nullopt;
    std::string bytes;
    char block[65536];
    for (size_t n; (n = std::fread(block, 1, sizeof block, f)) > 0;) bytes.append(block, n);
    const bool ok = !std::ferror(f);
    if (std::fclose(f) != 0 || !ok) return std::nullopt;
    return bytes;
}

bool SaveChanges::temporary(const stdfs::path& name) {
    const auto text = qilin::utf8_path(name.filename());
    const auto marker = text.rfind(".tmp.");
    if (marker == std::string::npos) return false;
    const std::string_view suffix = std::string_view(text).substr(marker + 5);
    const auto dot = suffix.find('.');
    if (dot == suffix.npos) return false;
    const auto digits = [](std::string_view value) {
        return !value.empty() && value.find_first_not_of("0123456789") == value.npos;
    };
    return digits(suffix.substr(0, dot)) && digits(suffix.substr(dot + 1));
}

std::optional<std::string> SaveChanges::read(const std::string& file) const {
    if (const auto it = changed_.find(file); it != changed_.end()) return it->second;
    return read_whole_file(folder_ / file);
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

bool keep_save_history(const stdfs::path& folder, const stdfs::path& history, int copies) {
    if (copies <= 0) return false;
    std::error_code error;
    std::vector<stdfs::path> files;
    for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
        if (stdfs::is_regular_file(it->symlink_status(error)) && !SaveChanges::temporary(it->path().filename())) files.push_back(it->path());
    if (error) return false;
    if (files.empty()) return true;  // (nothing to keep)
    stdfs::create_directories(history, error);
    if (error) return false;
    const auto count = static_cast<size_t>(copies);
    std::vector<stdfs::path> slots(count);
    std::vector<bool> present(count), moved(count);
    for (size_t i = 0; i < count; ++i) {
        auto& slot = slots[i];
        slot = history / std::to_string(i + 1);
        const auto entry = stdfs::symlink_status(slot, error);
        if (error && error != std::errc::no_such_file_or_directory) return false;
        present[i] = stdfs::exists(entry);
        if (present[i] && !stdfs::is_directory(entry)) return false;
    }
    static std::atomic<uint64_t> sequence{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto stage = history / (".history-" + std::to_string(ticks) + "-" + std::to_string(sequence++));
    const auto made = stage / "incoming", oldest = stage / "oldest";
    if (!stdfs::create_directory(stage, error)) return false;
    if (!stdfs::create_directory(made, error)) {
        stdfs::remove(stage, error);
        return false;
    }
    for (const stdfs::path& file : files) {
        const auto bytes = read_whole_file(file);
        if (!bytes || !qilin::host::cache_file::write(made / file.filename(), *bytes)) {
            stdfs::remove_all(stage, error);
            return false;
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
    std::error_code restore;
    for (size_t i = 0; i + 1 < count && !restore; ++i)
        if (moved[i]) stdfs::rename(slots[i + 1], slots[i], restore);
    if (!restore && moved_oldest) stdfs::rename(oldest, slots.back(), restore);
    if (restore) {
        std::fprintf(stderr, "save history: kept %s for recovery (%s)\n", qilin::utf8_path(stage).c_str(), restore.message().c_str());
    } else {
        stdfs::remove_all(stage, error);
    }
    return false;
}

bool SaveChanges::commit(const stdfs::path& history) const {
    if (empty()) return true;
    using Snapshot = std::pair<stdfs::path, std::optional<std::string>>;
    std::vector<Snapshot> originals;
    originals.reserve(changed_.size());
    for (const auto& [file, bytes] : changed_) {
        const auto path = folder_ / file;
        std::error_code error;
        const auto status = stdfs::symlink_status(path, error);
        if (error && error != std::errc::no_such_file_or_directory) return false;
        std::optional<std::string> previous;
        if (stdfs::exists(status)) {
            if (!stdfs::is_regular_file(status)) return false;
            previous = read_whole_file(path);
            if (!previous) return false;
        }
        originals.emplace_back(path, std::move(previous));
    }
    if (!keep_save_history(folder_, history, kHistory)) return false;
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
    if (written == originals.size() && (!description_ || apply(folder_ / "PARAM.SFO", description_))) return true;
    while (written) {
        const auto& [path, contents] = originals[--written];
        if (!apply(path, contents))
            std::fprintf(stderr, "save data: could not restore %s; previous version is in the history\n", qilin::utf8_path(path).c_str());
    }
    return false;
}

}  // namespace rr7
