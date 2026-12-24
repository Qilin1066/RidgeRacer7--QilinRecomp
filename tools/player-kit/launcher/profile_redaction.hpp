#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace qilin {

// The player's own folder (Windows' USERPROFILE, elsewhere HOME) taken out of
// text that leaves the computer (crash reports, F9 captures): it holds their
// account name. Windows paths compare without case or separator kind; Linux
// and macOS paths exactly, and only where a path can start (not "/data/home/x"
// for a HOME of /home/x).
class ProfileRedaction {
public:
    ProfileRedaction() {
#ifdef _WIN32
        const DWORD size = GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0);
        if (!size) return;
        std::wstring value(size, L'\0');
        const DWORD length = GetEnvironmentVariableW(L"USERPROFILE", value.data(), size);
        if (!length || length >= size) return;
        value.resize(length);
        const std::filesystem::path path(value);
        if (!path.is_absolute()) return;
        const auto utf8 = path.lexically_normal().u8string();
        profile_.assign(utf8.begin(), utf8.end());
        std::ranges::transform(profile_, profile_.begin(), normalized);
        while (profile_.ends_with('/')) profile_.pop_back();
        if (profile_.size() <= 2) profile_.clear();
#else
        const char* home = std::getenv("HOME");
        if (!home || home[0] != '/') return;
        profile_ = std::filesystem::path(home).lexically_normal().string();
        while (profile_.ends_with('/')) profile_.pop_back();
        // A home of "/" (or one letter) would match nearly every path.
        if (profile_.size() < 3) profile_.clear();
#endif
    }

    bool active() const { return !profile_.empty(); }

    // Include enough bytes before a truncated log tail to catch a path that
    // starts just before the cutoff, including a Windows long-path prefix.
    std::size_t lookbehind() const { return active() ? profile_.size() + 4 : 0; }

    void redact(std::string& text) const {
        if (!active()) return;
#ifdef _WIN32
        constexpr std::string_view marker = "%USERPROFILE%";
#else
        constexpr std::string_view marker = "~";
#endif
        std::string redacted;
        std::size_t copied = 0;
        for (std::size_t at = 0; at + profile_.size() <= text.size();) {
            const std::size_t end = at + profile_.size();
            if (normalized(text[at]) == profile_.front() && starts_path(text, at) &&
                (end == text.size() || std::string_view("/\\\"' \t\r\n:;,)]}>").contains(text[end])) &&
                std::ranges::equal(std::string_view(text).substr(at, profile_.size()), profile_, {}, normalized)) {
                const std::size_t start = at - copied >= 4 && text.compare(at - 4, 4, "\\\\?\\") == 0 ? at - 4 : at;
                if (copied == 0) redacted.reserve(text.size());
                redacted.append(text, copied, start - copied);
                redacted.append(marker);
                copied = at = end;
            } else {
                ++at;
            }
        }
        if (copied != 0) {
            redacted.append(text, copied);
            text = std::move(redacted);
        }
    }

private:
    static char normalized(char c) {
#ifdef _WIN32
        if (c == '\\') return '/';
        if (c >= 'A' && c <= 'Z') return static_cast<char>(c + ('a' - 'A'));
#endif
        return c;
    }

    // Whether a path can begin at `at` (Windows: a drive letter anywhere, as before).
    static bool starts_path(const std::string& text, std::size_t at) {
#ifdef _WIN32
        (void)text;
        (void)at;
        return true;
#else
        return at == 0 || std::string_view("/\"' \t\r\n=:;,([{<").contains(text[at - 1]);
#endif
    }

    std::string profile_;
};

}  // namespace qilin
