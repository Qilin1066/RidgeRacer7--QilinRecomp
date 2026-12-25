// What stopped an earlier run, from the log it left: the text of its last "stopped: " line (report.cpp's fatal, fault.cpp's
// crash report), or empty when it ended as asked. Where the system shows no message box (Linux, macOS), a game started from a
// desktop's icon just went away, and the next start is the first chance to say why.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

#include "qilin/path.hpp"

namespace rr7 {

inline std::string stop_in_log(const std::filesystem::path& log) {
    std::FILE* const f = qilin::open_file(log, "rb");
    if (!f) return {};
    // (The report is the log's end: its last 64 KB hold it.)
    constexpr long kTail = 64 * 1024;
    if (std::fseek(f, 0, SEEK_END) == 0) {
        const long size = std::ftell(f);
        std::fseek(f, size > kTail ? size - kTail : 0, SEEK_SET);
    }
    std::string text(static_cast<size_t>(kTail), '\0');
    text.resize(std::fread(text.data(), 1, text.size(), f));
    std::fclose(f);
    constexpr std::string_view kStopped = "stopped: ";
    std::string found;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        if (line.starts_with(kStopped)) found = line.substr(kStopped.size());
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

}  // namespace rr7
