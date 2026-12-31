// What stopped an earlier run, from the log it left: the text of its last "stopped: " line (report.cpp's fatal, fault.cpp's
// crash report), or empty when it ended as asked. Where the system shows no message box (Linux, macOS), a game started from a
// desktop's icon just went away, and the next start is the first chance to say why.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "file_time.hpp"
#include "qilin/path.hpp"

namespace rr7 {

// The log's last 64 KB: a report is its end.
inline std::string log_tail(const std::filesystem::path& log) {
    std::FILE* const f = qilin::open_file(log, "rb");
    if (!f) return {};
    constexpr long kTail = 64 * 1024;
    if (std::fseek(f, 0, SEEK_END) == 0) {
        const long size = std::ftell(f);
        std::fseek(f, size > kTail ? size - kTail : 0, SEEK_SET);
    }
    std::string text(static_cast<size_t>(kTail), '\0');
    text.resize(std::fread(text.data(), 1, text.size(), f));
    std::fclose(f);
    return text;
}

// (A timed run's end, RR7_SECONDS, is no stop of the game's.)
inline bool is_stop(std::string_view line) { return line.starts_with("stopped: ") && !line.starts_with("stopped: RR7_SECONDS"); }

inline std::string stop_in_log(const std::filesystem::path& log) {
    const std::string text = log_tail(log);
    constexpr std::string_view kStopped = "stopped: ";
    std::string found;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        if (is_stop(line)) found = line.substr(kStopped.size());
        at = end + 1;
    }
    while (!found.empty() && found.back() == '\r') found.pop_back();
    if (found.size() > 200) {
        found.resize(200);
        while (!found.empty() && (static_cast<unsigned char>(found.back()) & 0xC0) == 0x80) found.pop_back();  // (not half a letter)
        if (!found.empty() && static_cast<unsigned char>(found.back()) >= 0xC0) found.pop_back();
        found += "...";
    }
    return found;
}

// The whole of that report: the "stopped: " line and those under it, which begin with a space; at most 60, 300 bytes each.
inline std::vector<std::string> stop_report(const std::filesystem::path& log) {
    const std::string text = log_tail(log);
    std::vector<std::string> lines;
    bool inside = false;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (is_stop(line)) lines.clear(), inside = true;
        else if (!line.starts_with(' ')) inside = false;
        if (!inside || lines.size() >= 60) continue;
        size_t most = std::min<size_t>(line.size(), 300);
        while (most < line.size() && most && (static_cast<unsigned char>(line[most]) & 0xC0) == 0x80) --most;
        lines.emplace_back(line.substr(0, most));
    }
    return lines;
}

// `old` copied to `kept` where it ended with a stop; the copy is made whole beside it first. Its time is the stop's.
inline void keep_stop_log(const std::filesystem::path& old, const std::filesystem::path& kept) {
    if (stop_in_log(old).empty()) return;
    std::error_code error, ignored;
    std::filesystem::path made = kept;
    made += ".new";
    const auto when = std::filesystem::last_write_time(old, ignored);
    std::filesystem::copy_file(old, made, std::filesystem::copy_options::overwrite_existing, error);
    if (!error) std::filesystem::last_write_time(made, when, ignored);
    if (!error) std::filesystem::rename(made, kept, error);
    if (error) std::filesystem::remove(made, ignored);
}

// When a log was last written, for a line about it.
inline std::string log_time(const std::filesystem::path& log) {
    std::error_code error;
    const auto time = std::filesystem::last_write_time(log, error);
    if (error) return "at an unknown time";
    const auto at = static_cast<std::time_t>(std::chrono::floor<std::chrono::seconds>(qilin::unix_time(time)).count());
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &at) != 0) return "at an unknown time";
#else
    if (!localtime_r(&at, &local)) return "at an unknown time";
#endif
    char text[32];
    return std::strftime(text, sizeof text, "%Y-%m-%d %H:%M", &local) ? text : "at an unknown time";
}

}  // namespace rr7
