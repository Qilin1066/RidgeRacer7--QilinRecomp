#pragma once

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::settings_io {

// Settings are small text files. Refuse oversized files before parsing, and
// enforce the same limit while reading in case the file is still growing.
inline constexpr size_t max_settings_bytes = 1024 * 1024;

inline bool read_text(const std::filesystem::path& file, std::string& bytes, bool& missing) {
    namespace fs = std::filesystem;
    missing = false;
    if (file.empty() || file.native().find(fs::path::value_type{}) != fs::path::string_type::npos) return false;
    std::error_code ec;
    const auto entry = fs::symlink_status(file, ec);
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory ||
        (!ec && entry.type() == fs::file_type::not_found)) {
        missing = true;
        return false;
    }
    if (ec || !fs::is_regular_file(file, ec) || ec || fs::file_size(file, ec) > max_settings_bytes || ec)
        return false;
    std::ifstream input(file, std::ios::binary);
    if (!input) return false;
    std::string candidate;
    char chunk[4096];
    while (input.read(chunk, sizeof chunk) || input.gcount() != 0) {
        const auto count = static_cast<size_t>(input.gcount());
        if (count > max_settings_bytes - candidate.size()) return false;
        candidate.append(chunk, count);
    }
    if (input.bad() || !input.eof()) return false;
    input.clear();
    input.close();
    if (input.fail()) return false;
    bytes.swap(candidate);
    return true;
}

inline std::FILE* open_new_file(const std::filesystem::path& path) {
#if defined(_WIN32)
    return _wfopen(path.c_str(), L"wbx");
#else
    return std::fopen(path.c_str(), "wbx");
#endif
}

// This takes ownership of the stream and closes it on success or failure.
inline bool write_synced(std::FILE* out, std::string_view bytes) {
    bool ok = (bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size()) &&
              std::fflush(out) == 0;
    if (ok) {
#if defined(_WIN32)
        ok = _commit(_fileno(out)) == 0;
#else
        const int fd = fileno(out);
#if defined(__APPLE__) && defined(F_FULLFSYNC)
        ok = fcntl(fd, F_FULLFSYNC) == 0 || fsync(fd) == 0;
#else
        ok = fsync(fd) == 0;
#endif
#endif
    }
    return std::fclose(out) == 0 && ok;
}

// The first recovery uses the familiar .bad name. Later recoveries reserve
// a new sibling exclusively so previous files, links and directories survive.
inline std::filesystem::path keep_bad_copy(const std::filesystem::path& file, std::string_view bytes) {
    namespace fs = std::filesystem;
    auto base = file;
    base += ".bad";
    for (unsigned version = 0; version < 10000; ++version) {
        auto backup = base;
        if (version) backup += "." + std::to_string(version);
        std::FILE* out = open_new_file(backup);
        if (!out) {
            if (errno == EEXIST) continue;
            std::error_code ec;
            const auto entry = fs::symlink_status(backup, ec);
            if (!ec && fs::exists(entry)) continue;
            return {};
        }
        if (write_synced(out, bytes)) return backup;
        std::error_code ec;
        fs::remove(backup, ec);
        return {};
    }
    return {};
}

}  // namespace qilin::settings_io
