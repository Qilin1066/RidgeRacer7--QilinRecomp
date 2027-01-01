#pragma once
// UTF-8/native filesystem conversion, with no platform API headers (Toy Commander's
// recomp/runtime/path.hpp, as the sister projects have it). Every path named by an
// argument goes through native_path: on Windows a std::filesystem::path made from a
// plain std::string reads it in the ANSI code page, and path::string() throws for a
// name that code page can't hold, so text out of a path goes through utf8_path.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace qilin {
// On Windows with '\' between the folders: in a \\?\C:\... path, as the launcher names a folder very deep in others,
// '/' separates nothing and the file isn't found. (Text joined to a path with a '/' in it goes through here too.)
inline std::filesystem::path native_path(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end())).make_preferred();
}
// The path without "." and "..", also in Windows' form without the length limit (\\?\C:\...), as the launcher names a
// folder very deep in others. (libc++, which the downloads are built with, takes that beginning off, and "C:folder" is
// another place.)
inline std::filesystem::path normal_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    if (path.native().starts_with(L"\\\\?\\"))
        return std::filesystem::path(L"\\\\?\\" +
                                     std::filesystem::path(path.native().substr(4)).lexically_normal().make_preferred().native());
#endif
    return path.lexically_normal();
}
// A folder the program keeps its files in, as it is used from then on: on Windows, one deep enough in others that a name below it
// could pass 259 characters (a save's copy is some 130 below the data folder) in the form without that limit, \\?\C:\... Else, and
// elsewhere, as it is.
inline std::filesystem::path deep_folder(const std::filesystem::path& path) {
#if defined(_WIN32)
    if (path.native().size() < 120 || path.native().starts_with(L"\\\\?\\")) return path;
    std::error_code error;
    const std::filesystem::path whole = std::filesystem::absolute(path, error);
    if (error) return path;
    const std::wstring name = whole.lexically_normal().make_preferred().native();
    if (name.starts_with(L"\\\\.\\")) return path;
    return name.starts_with(L"\\\\") ? L"\\\\?\\UNC" + name.substr(1) : L"\\\\?\\" + name;
#else
    return path;
#endif
}
inline std::string utf8_path(const std::filesystem::path& path) {
    // By hand on Windows, which takes any 16-bit words for a name: u8string() throws at half a UTF-16
    // pair, and one file so named in a folder of the player's ended the program. It has U+FFFD in its
    // place here, and no file is found by that. (Ghoulies' form.)
#if defined(_WIN32)
    std::string text;
    const std::wstring& name = path.native();
    text.reserve(name.size());
    for (size_t i = 0; i < name.size(); ++i) {
        char32_t c = char32_t(name[i]) & 0xFFFF;
        const bool pair = c >= 0xD800 && c < 0xDC00 && i + 1 < name.size() && (name[i + 1] & 0xFC00) == 0xDC00;
        if (pair) c = 0x10000 + ((c & 0x3FF) << 10) + (char32_t(name[++i]) & 0x3FF);
        else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        if (c < 0x80) {
            text += char(c);
            continue;
        }
        const int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
        text += char((0xFF00u >> (more + 1) & 0xFFu) | c >> (6 * more));
        for (int k = more - 1; k >= 0; --k) text += char(0x80u | (c >> (6 * k) & 0x3Fu));
    }
    return text;
#else
    const auto text = path.u8string();
    return {text.begin(), text.end()};
#endif
}
// A path of deep_folder's for the player or another program: without the beginning that only the system's calls take (a file://
// address can't have it, and nobody types it). shown_path: its text.
inline std::filesystem::path plain_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const std::wstring& name = path.native();
    if (name.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + name.substr(8);
    if (name.starts_with(L"\\\\?\\")) return name.substr(4);
#endif
    return path;
}
inline std::string shown_path(const std::filesystem::path& path) { return utf8_path(plain_path(path)); }

// An environment variable as a path (on Windows read as UTF-16, so a name with any
// letters survives); empty if unset or empty.
inline std::filesystem::path env_path(const char* name) {
#if defined(_WIN32)
    const std::wstring wide(name, name + std::strlen(name));
    const wchar_t* value = _wgetenv(wide.c_str());
#else
    const char* value = std::getenv(name);
#endif
    return value && *value ? std::filesystem::path(value) : std::filesystem::path();
}

// std::fopen by a path's native name (_wfopen on Windows). `mode` is ASCII.
inline std::FILE* open_file(const std::filesystem::path& path, const char* mode) {
#if defined(_WIN32)
    wchar_t wide[8] = {};
    for (size_t i = 0; mode[i] && i < 7; ++i) wide[i] = static_cast<wchar_t>(mode[i]);
    return _wfopen(path.c_str(), wide);
#else
    return std::fopen(path.c_str(), mode);
#endif
}

}  // namespace qilin
