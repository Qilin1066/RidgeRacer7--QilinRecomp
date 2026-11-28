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

namespace qilin {
inline std::filesystem::path native_path(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}
inline std::string utf8_path(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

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
