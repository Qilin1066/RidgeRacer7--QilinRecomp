#include "save_files.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <system_error>
#include <vector>

#include "qilin/host/cache_file.hpp"
#include "qilin/path.hpp"

namespace rr7 {

namespace stdfs = std::filesystem;

std::optional<std::string> read_whole_file(const stdfs::path& path) {
    std::FILE* f = qilin::open_file(path, "rb");
    if (!f) return std::nullopt;
    std::string bytes;
    char block[65536];
    for (size_t n; (n = std::fread(block, 1, sizeof block, f)) > 0;) bytes.append(block, n);
    const bool ok = !std::ferror(f);
    std::fclose(f);
    if (!ok) return std::nullopt;
    return bytes;
}

bool SaveChanges::temporary(const stdfs::path& name) { return qilin::utf8_path(name).find(".tmp.") != std::string::npos; }

std::optional<std::string> SaveChanges::read(const std::string& file) const {
    if (const auto it = changed_.find(file); it != changed_.end()) return it->second;
    return read_whole_file(folder_ / file);
}

bool SaveChanges::write(const std::string& file, uint64_t offset, const uint8_t* data, size_t size, bool empty_first) {
    std::string bytes;
    if (!empty_first) {
        if (const auto it = changed_.find(file); it != changed_.end()) {
            if (it->second) bytes = *it->second;
        } else {
            std::error_code error;
            const bool there = stdfs::exists(folder_ / file, error);
            if (there) {
                auto old = read_whole_file(folder_ / file);
                if (!old) return false;
                bytes = std::move(*old);
            }
        }
    }
    if (bytes.size() < offset + size) bytes.resize(static_cast<size_t>(offset + size), '\0');
    if (size) std::memcpy(bytes.data() + offset, data, size);
    changed_[file] = std::move(bytes);
    return true;
}

bool keep_save_history(const stdfs::path& folder, const stdfs::path& history, int copies) {
    std::error_code error;
    std::vector<stdfs::path> files;
    for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
        if (it->is_regular_file(error) && !SaveChanges::temporary(it->path().filename())) files.push_back(it->path());
    if (error) return false;
    if (files.empty()) return true;  // (nothing to keep)
    // The copy made whole first, beside the others, so that a failure leaves them as they were.
    const stdfs::path made = history / "new";
    stdfs::remove_all(made, error);  // (one a crash left)
    error.clear();
    stdfs::create_directories(made, error);
    if (error) return false;
    for (const stdfs::path& file : files) {
        const auto bytes = read_whole_file(file);
        if (!bytes || !qilin::host::cache_file::write(made / file.filename(), *bytes)) {
            stdfs::remove_all(made, error);
            return false;
        }
    }
    const auto copy = [&](int n) { return history / std::to_string(n); };
    stdfs::remove_all(copy(copies), error);
    if (error) return false;
    for (int n = copies - 1; n >= 1; --n) {
        const bool there = stdfs::exists(copy(n), error);
        if (error) return false;
        if (there) stdfs::rename(copy(n), copy(n + 1), error);
        if (error) return false;
    }
    stdfs::rename(made, copy(1), error);
    return !error;
}

bool SaveChanges::commit(const stdfs::path& history) const {
    if (empty()) return true;
    if (!keep_save_history(folder_, history, kHistory)) return false;
    bool ok = true;
    for (const auto& [file, bytes] : changed_) {
        std::error_code error;
        if (bytes) ok = qilin::host::cache_file::write(folder_ / file, *bytes) && ok;
        else if (stdfs::remove(folder_ / file, error); error) ok = false;
    }
    // The description last: a save whose files couldn't all be written keeps the one it had.
    if (description_ && ok) ok = qilin::host::cache_file::write(folder_ / "PARAM.SFO", *description_);
    return ok;
}

}  // namespace rr7
