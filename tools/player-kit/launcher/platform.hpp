// What the launcher needs from the operating system, apart from running
// programs (process.hpp): one implementation for Windows (platform_win.cpp)
// and one for Linux and macOS (platform_posix.cpp). Everything above this is
// the same on every system. Text is UTF-8 throughout.
#pragma once

#include <cstddef>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace qilin::launcher {

// A UTF-8 path as the system's path, and back (kit.hpp's show()).
std::filesystem::path from_utf8(std::string_view utf8);

// A portable name with slash separators, without substituting characters.
inline std::optional<std::string> generic_path_text(const std::filesystem::path& path) {
    try {
        const auto name = path.generic_u8string();
        return std::string(name.begin(), name.end());
    } catch (const std::system_error&) {
        return std::nullopt;
    }
}

// `path`, usable past Windows' 260-character limit even where long paths
// aren't switched on: absolute, with Windows' \\?\ prefix when it's long.
// Unchanged on Linux and macOS. Only for the launcher's own file operations,
// never for paths handed to other programs.
std::filesystem::path long_path(const std::filesystem::path& path);
// `path` without Windows' \\?\ prefix (\\?\C:\x as C:\x, \\?\UNC\server\share
// as \\server\share); unchanged otherwise, and on Linux and macOS. A program
// started by such a path (a frontend may start the launcher that way) gets
// its own path in that form, and paths built on it go into the commands the
// launcher runs, where '/' is no separator in a \\?\ path (RidgeRacer7 #13).
std::filesystem::path plain_path(const std::filesystem::path& path);

#if defined(_WIN32)
struct WindowsFilenameLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const;
};
#endif

// libc++ can represent file-clock ticks with a 128-bit integer. Preserve
// the full seconds and fractional ticks for the fingerprint on those builds.
template<class Duration>
std::string file_timestamp(Duration elapsed) {
    if constexpr (sizeof(typename Duration::rep) > sizeof(long long)) {
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed);
        return std::to_string(seconds.count()) + ":" +
               std::to_string(static_cast<long long>((elapsed - seconds).count()));
    } else {
        return std::to_string(static_cast<long long>(elapsed.count()));
    }
}

// What changes whenever a regular file's contents do: its identity (device
// and file number), size, write time and change time (POSIX's ctime, NTFS's
// ChangeTime). A program can set the write time back, never the change time.
// `newest` is the later of the two times, in seconds since 1970. Empty for
// anything else, or where the system keeps no change time (FAT on Windows).
struct FileStamp {
    std::string key;
    std::int64_t newest = 0;
};
std::optional<FileStamp> file_stamp(const std::filesystem::path& path);

// An environment variable ("" if unset).
std::string environment(const char* name);

// Where per-user data lives, before "qilin\<game>": %LOCALAPPDATA% on
// Windows (or AppData\Local under USERPROFILE), ~/Library/Application Support on macOS, an absolute $XDG_DATA_HOME or
// ~/.local/share on Linux (as host/src/paths.cpp has it). Empty if unknown.
std::filesystem::path user_data_base();

// Windows: the system's own font folder (GetWindowsDirectoryW's Fonts, which
// needs no environment: a launcher started from Git Bash or MSYS has
// SYSTEMROOT and WINDIR in capitals). Empty elsewhere.
std::filesystem::path system_fonts_folder();

// Replaces `to` with `from` in one step (a rename over it).
std::expected<void, std::string> rename_over(const std::filesystem::path& from, const std::filesystem::path& to);
// Publishes a complete staged file only if the destination is free.
std::expected<bool, std::string> publish_new_file(const std::filesystem::path& from, const std::filesystem::path& to);
// Puts `staged` in `target`'s place, keeping the old one as `previous`; a
// failure leaves `target` as it was. (`target` may not exist yet.)
std::expected<void, std::string> swap_in(const std::filesystem::path& target, const std::filesystem::path& staged,
                                         const std::filesystem::path& previous);

// The release download for this system and processor: "windows-x64.zip",
// "linux-x86_64.tar.gz", "linux-arm64.tar.gz" or "macos.dmg".
std::string release_asset_suffix();
// What executables end with here (".exe" or "").
std::string_view executable_suffix();
// The computer's processor architecture as build-flags.txt names it, "arm64"
// or "x86_64": a universal kit (macOS's) has flags for each. A Mac with Apple
// silicon is "arm64" even while this program runs under Rosetta.
std::string host_architecture();

// HTTPS, sending only a generic program name: a short answer as text...
inline constexpr std::size_t kMaxFetchedTextBytes = 64u << 20;
std::expected<std::string, std::string> fetch_text(const std::string& url, const std::vector<std::string>& headers);
// ...or a download to a file. `received` counts as it goes; `cancel` stops it.
std::expected<void, std::string> download(const std::string& url, const std::filesystem::path& to, std::atomic<std::uint64_t>& received,
                                          const std::atomic<bool>& cancel);
// A release download unpacked into `into` (a .zip, .tar.gz or .dmg).
std::expected<void, std::string> unpack(const std::filesystem::path& archive, const std::filesystem::path& into,
                                        const std::filesystem::path& log, const std::atomic<bool>* cancel = nullptr);
// Packages the contents of a launcher-owned staging directory as a .tar.gz.
std::expected<void, std::string> pack_staged(const std::filesystem::path& archive, const std::filesystem::path& from);

// Memory free for new programs now, in bytes (0 if the system won't say):
// how many compilers can run at once without running out (a Raspberry Pi
// with 2 GB has room for one).
std::uint64_t available_memory();

// Opens a file or folder with what the system opens it with; or why it
// can't (no such file, nothing to open it with), for the window to say.
std::expected<void, std::string> open_with_system(const std::filesystem::path& path);

}  // namespace qilin::launcher
