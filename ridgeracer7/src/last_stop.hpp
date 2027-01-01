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

// A log's line without the time before it (report.cpp's "[  12.345] ").
inline std::string_view without_time(std::string_view line) {
    if (!line.starts_with('[')) return line;
    const size_t end = line.find("] ");
    return end == line.npos || end > 16 || line.find_first_not_of(" .0123456789", 1) != end ? line : line.substr(end + 2);
}

// How the last run in a log ended: as asked; with a stop it gave the reason of; while its last files were being written
// (kEnding, main.cpp: it may still be at it); or without a word, as where the system was out of memory, the computer went
// off, or a player ended one that stood still. none: there is no such log, or nothing in it.
enum class LogEnd { none, asked, stopped, ending, cut };
inline constexpr std::string_view kEnding = "(ending) the window is gone; the last files are written";
inline LogEnd log_end(const std::filesystem::path& log) {
    const std::string text = log_tail(log);
    LogEnd end_of_it = LogEnd::none;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty()) continue;
        if (line.starts_with("Ridge Racer 7 QilinRecomp ")) end_of_it = LogEnd::cut;  // (a run's first line)
        if (end_of_it == LogEnd::none) end_of_it = LogEnd::cut;
        line = without_time(line);
        if (is_stop(line)) end_of_it = LogEnd::stopped;
        else if (line.starts_with("the process ended with code ")) end_of_it = end_of_it == LogEnd::stopped ? end_of_it : LogEnd::asked;
        else if (line == kEnding && end_of_it == LogEnd::cut) end_of_it = LogEnd::ending;
    }
    return end_of_it;
}

// A start that finds the data folder taken: the last run may be at its last files still (LogEnd::ending). `lock` tries for
// about a second; `show` is called each second from the third on, and says false where the player gave up.
enum class Restart {
    had,           // the folder is ours
    running,       // another copy has it, and isn't ending
    leave,         // given up, or another start was waiting too and had it first: the game is coming, nothing to say
    still_ending,  // it takes longer than any end may
};
template <class Lock, class End, class Show>
Restart take_over(Lock lock, End end, Show show, int most = 33) {
    bool was_ending = false;
    for (int second = 1;; ++second) {
        if (lock()) return Restart::had;
        const LogEnd now = end();
        if (now == LogEnd::ending) was_ending = true;
        else if (was_ending && now == LogEnd::cut) return Restart::leave;  // (a new run's log: it has begun and not ended)
        if (second >= 3 && !was_ending) return Restart::running;
        if (second >= most) return Restart::still_ending;
        if (second >= 3 && !show()) return Restart::leave;
    }
}

// Whether a stop was shown to the player as it came (report.cpp says so under it, where the system shows it only for some).
inline bool stop_was_shown(const std::filesystem::path& log) {
    const auto lines = stop_report(log);
    return std::ranges::any_of(lines, [](const std::string& line) { return line == "  (said on the screen)"; });
}

// Windows shows a box for each stop but one, which its report says: the next start tells of that.
inline bool stop_was_unseen(const std::filesystem::path& log) {
    const auto lines = stop_report(log);
    return std::ranges::any_of(lines, [](const std::string& line) { return line.starts_with("  (no message could be shown"); });
}

// The last lines of a run that ended without a word: what there is to go by; twelve at most, 300 bytes each.
inline std::vector<std::string> last_lines(const std::filesystem::path& log) {
    const std::string text = log_tail(log);
    std::vector<std::string> lines;
    for (size_t end = text.find_last_not_of("\r\n"); end != text.npos && lines.size() < 12;) {
        const size_t before = text.rfind('\n', end);
        const size_t from = before == text.npos ? 0 : before + 1;
        size_t most = std::min<size_t>(end + 1 - from, 300);
        while (most < end + 1 - from && most && (static_cast<unsigned char>(text[from + most]) & 0xC0) == 0x80) --most;
        lines.insert(lines.begin(), text.substr(from, most));
        end = before == text.npos || before == 0 ? text.npos : text.find_last_not_of("\r\n", before);
    }
    return lines;
}

// `old` copied to `kept` where it ended with a stop, or (`cut_too`) without a word; the copy is made whole beside it first. Its
// time is the stop's. (One without a word says less than a stop's report: it takes the place of none of the last week's.)
inline void keep_stop_log(const std::filesystem::path& old, const std::filesystem::path& kept, bool cut_too = false) {
    if (stop_in_log(old).empty()) {
        if (!cut_too || log_end(old) != LogEnd::cut) return;
        std::error_code none;
        const auto was = std::filesystem::last_write_time(kept, none);
        if (!none && !stop_in_log(kept).empty() && std::filesystem::file_time_type::clock::now() - was < std::chrono::hours(24 * 7)) return;
    }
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
