#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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
// for a HOME of /home/x). Its other spellings too: Windows' short one
// (C:\Users\ALICES~1, as TEMP and the tools started from it have it) and,
// where the home folder is reached by a link, the folder itself (/home/x is
// /var/home/x on Bazzite, SteamOS's relatives and Fedora's image systems).
// And on Linux the account's folder that memory cards and USB drives are
// mounted in (/run/media/<account>/<drive>, /media/<account>/<drive>).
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
        const std::wstring normal = path.lexically_normal().wstring();
        add_spelt(normal);
        // (In another case: Windows takes JOS\u00c9 for Jos\u00e9, and normalized() folds only A to Z.)
        for (const DWORD way : {LCMAP_LOWERCASE, LCMAP_UPPERCASE}) {
            std::wstring other(normal.size(), L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, way, normal.c_str(), int(normal.size()), other.data(), int(other.size()), nullptr, nullptr, 0) == int(normal.size()))
                add_spelt(other);
        }
        for (const auto other : {&GetShortPathNameW, &GetLongPathNameW}) {
            const DWORD room = other(normal.c_str(), nullptr, 0);  // (0: there is no such folder)
            std::wstring spelt(room, L'\0');
            const DWORD written = room ? other(normal.c_str(), spelt.data(), room) : 0;
            if (!written || written >= room) continue;
            spelt.resize(written);
            add(spelt);
        }
        // (A profile moved to another drive, a junction left in its place.)
        std::error_code ec;
        if (const auto real = std::filesystem::canonical(path, ec); !ec) add(real);
#else
        const char* home = std::getenv("HOME");
        if (!home || home[0] != '/') return;
        const std::filesystem::path path = std::filesystem::path(home).lexically_normal();
        add(path);
        std::error_code ec;
        if (const auto real = std::filesystem::canonical(path, ec); !ec) add(real);
        // (And back: a home named by its real place, a path by the link's.)
        if (const std::string text = path.string(); text.starts_with("/var/home/")) add(std::filesystem::path(text.substr(4)));
        if (const std::string account = (path.has_filename() ? path : path.parent_path()).filename().string(); !account.empty() && account != "/")
            for (const char* drives : {"/run/media/", "/media/"}) mounts_.push_back(drives + account);
#endif
    }

    // Another folder whose place is the player's own affair (a game's data folder: "D:/Their Name/Games"), shown as
    // `marker`. What lies in it is said by this name before the home folder is looked for.
    void also(std::filesystem::path folder, const std::string& marker) {
#ifdef _WIN32
        // (Without Windows' long-path prefix, which a path in the text may have or not.)
        std::wstring plain = folder.wstring();
        if (plain.starts_with(L"\\\\?\\UNC\\")) plain.replace(0, 8, L"\\\\");
        else if (plain.starts_with(L"\\\\?\\")) plain.erase(0, 4);
        folder = plain;
#endif
        if (!folder.is_absolute()) return;
        const std::vector<std::string> home = std::exchange(profiles_, {});
        folder = folder.lexically_normal();
        add(folder);
#ifdef _WIN32
        if (const std::wstring share = folder.wstring(); share.starts_with(L"\\\\")) add(std::filesystem::path(L"\\\\?\\UNC\\" + share.substr(2)));
#endif
        std::error_code ec;
        if (const auto real = std::filesystem::canonical(folder, ec); !ec) add(real);
        for (std::string& each : std::exchange(profiles_, home)) others_.push_back({std::move(each), marker});
    }

    bool active() const { return !profiles_.empty() || !others_.empty(); }

    // Include enough bytes before a truncated log tail to catch a path that
    // starts just before the cutoff, including a Windows long-path prefix.
    std::size_t lookbehind() const {
        std::size_t longest = 0;
        for (const std::string& profile : profiles_) longest = std::max(longest, profile.size() + 4);
        for (const std::string& mount : mounts_) longest = std::max(longest, mount.size() + 4);
        for (const Other& other : others_) longest = std::max(longest, other.folder.size() + 4);
        return longest;
    }

    void redact(std::string& text) const {
        for (const Other& other : others_) redact(text, other.folder, other.marker);
        for (const std::string& profile : profiles_) redact(text, profile, kHome);
        for (const std::string& mount : mounts_) redact(text, mount, mount.substr(0, mount.rfind('/') + 1) + "<account>");
    }

private:
#ifdef _WIN32
    static constexpr std::string_view kHome = "%USERPROFILE%";
#else
    static constexpr std::string_view kHome = "~";
#endif
    struct Other {
        std::string folder, marker;
    };

    static void redact(std::string& text, const std::string& profile, std::string_view marker) {
        std::string redacted;
        std::size_t copied = 0;
        for (std::size_t at = 0; at + profile.size() <= text.size();) {
            const std::size_t end = at + profile.size();
            if (normalized(text[at]) == profile.front() && starts_path(text, at) &&
                ends_name(text, end) &&
                std::ranges::equal(std::string_view(text).substr(at, profile.size()), profile, {}, normalized)) {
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

#ifdef _WIN32
    // And as a program that prints in Windows' own code page writes it: Jos\xE9, no UTF-8.
    void add_spelt(const std::wstring& normal) {
        add(std::filesystem::path(normal));
        for (const LCTYPE page : {LOCALE_IDEFAULTANSICODEPAGE, LOCALE_IDEFAULTCODEPAGE}) {
            DWORD code = 0;
            if (!GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, page | LOCALE_RETURN_NUMBER, reinterpret_cast<LPWSTR>(&code), sizeof code / sizeof(wchar_t)) || !code)
                continue;
            const int room = WideCharToMultiByte(code, 0, normal.c_str(), int(normal.size()), nullptr, 0, nullptr, nullptr);
            std::string spelt(std::size_t(std::max(room, 0)), '\0');
            if (room > 0 && WideCharToMultiByte(code, 0, normal.c_str(), int(normal.size()), spelt.data(), room, nullptr, nullptr) == room) add(std::move(spelt));
        }
    }
#endif

    // One spelling of the folder (each once).
    void add(const std::filesystem::path& folder) {
        const auto utf8 = folder.u8string();
        add(std::string(utf8.begin(), utf8.end()));
    }
    void add(std::string profile) {
        std::ranges::transform(profile, profile.begin(), normalized);
        while (profile.ends_with('/')) profile.pop_back();
        // A home of "/" or "C:" (or one letter) would match nearly every path.
        if (profile.size() < 3 || std::ranges::find(profiles_, profile) != profiles_.end()) return;
#ifdef _WIN32
        // (And as a string in quotes has it, each separator twice.)
        std::string twice;
        for (const char c : profile) twice.append(c == '/' ? 2 : 1, c);
        profiles_.push_back(std::move(twice));
#endif
        profiles_.push_back(std::move(profile));
    }

    static char normalized(char c) {
#ifdef _WIN32
        if (c == '\\') return '/';
        if (c >= 'A' && c <= 'Z') return static_cast<char>(c + ('a' - 'A'));
#endif
        return c;
    }

    // Whether the folder's name is over at `end`, not the start of a longer one (a full stop may be the sentence's).
    static bool ends_name(const std::string& text, std::size_t end) {
        constexpr std::string_view after = "/\\\"' \t\r\n:;,)]}>|<*?";
        if (end < text.size() && text[end] == '.') ++end;
        return end >= text.size() || after.contains(text[end]);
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

    std::vector<std::string> profiles_;
    std::vector<std::string> mounts_;  // "/run/media/<account>", "/media/<account>"
    std::vector<Other> others_;
};

}  // namespace qilin
