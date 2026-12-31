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

// `path`, usable past Windows' 260-character limit even where long paths
// aren't switched on: absolute, with Windows' \\?\ prefix when it's long.
// Unchanged on Linux and macOS. Only for the launcher's own file operations:
// what other programs are given is path_for_tools'.
std::filesystem::path long_path(const std::filesystem::path& path);
// A file or folder as another program is told it: as it is, or as long_path
// where Windows would otherwise not find it, or something in the folder
// (`room`: how much longer what will be written in it may be).
std::filesystem::path path_for_tools(const std::filesystem::path& path, std::size_t room = 0);
// `path` without Windows' \\?\ prefix (\\?\C:\x as C:\x, \\?\UNC\server\share
// as \\server\share); unchanged otherwise, and on Linux and macOS. A program
// started by such a path (a frontend may start the launcher that way) gets
// its own path in that form, and paths built on it go into the commands the
// launcher runs, where '/' is no separator in a \\?\ path (RidgeRacer7 #13).
std::filesystem::path plain_path(const std::filesystem::path& path);
// `path` in full, without "." and "..", to compare it with others or to take it apart. Never
// lexically_normal() on a path as it was given: the library the downloads are built with makes
// "C:a" of \\?\C:\a, another folder. The prefix goes first here (plain_path).
std::filesystem::path spelled_out(const std::filesystem::path& path, std::error_code& ec);
// `path` as text to compare or to sort by, UTF-8 with '/' between its parts. u8string() throws for a
// name that Windows allows but that is no text (half of a letter that takes two units); here the
// half is written out, so that two such names stay two.
std::string generic_name(const std::filesystem::path& path);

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

// What changes whenever a regular file's contents do, for one path: its size,
// write time and change time (POSIX's ctime, NTFS's ChangeTime), and on Windows
// its volume and file number. A program can set the write time back, never the
// change time. (Not POSIX's device and file number: they are given anew at each
// mount of a USB drive or of exFAT, and the disc on it was read whole again.)
// Where the drive keeps no change time (FAT and exFAT), its size, write time and
// file_samples: the write time alone is no proof, as the archives of the disc
// collections give every file in them the same one, and two discs of a system
// often have the same size.
// `newest` is the later of the times, in seconds since 1970, and there two more
// (FAT counts in twos). Empty for anything that isn't a regular file.
// ($QILIN_NO_CHANGE_TIME=1: as on a drive without change times, for the tests.)
struct FileStamp {
    std::string key;
    std::int64_t newest = 0;
};
std::optional<FileStamp> file_stamp(const std::filesystem::path& path);
// A digest of a few kilobytes from across a file: tells two discs apart without reading either whole.
// Nothing where the file can't be read. (kit.cpp)
std::optional<std::string> file_samples(const std::filesystem::path& path);
// Whether this account may not read a file that is there (no other program holds it: waiting is no help).
bool read_refused(const std::filesystem::path& path);

// An environment variable ("" if unset).
std::string environment(const char* name);

// Where per-user data lives, before "qilin\<game>": %LOCALAPPDATA% on
// Windows, ~/Library/Application Support on macOS, an absolute $XDG_DATA_HOME or
// ~/.local/share on Linux (as host/src/paths.cpp has it). Empty if unknown.
std::filesystem::path user_data_base();

// Windows: the system's own font folder (GetWindowsDirectoryW's Fonts, which
// needs no environment: a launcher started from Git Bash or MSYS has
// SYSTEMROOT and WINDIR in capitals). Empty elsewhere.
std::filesystem::path system_fonts_folder();

// The system's own settings for people who read with difficulty: how large
// it draws text (percent; 100 where it has no such setting) and whether its
// high contrast mode is on. Windows, and the contrast of GNOME and its
// relatives; elsewhere the launcher's own do it.
int system_text_percent();
bool system_high_contrast();

// Whether Windows 11's Smart App Control is on (not only evaluating), which
// refuses programs nobody signed, as a game built here is.
bool smart_app_control_on();

// Whether `path` is on another computer (a network share, a mounted one).
bool on_network(const std::filesystem::path& path);
// Whether two folders that are there are on the same drive.
bool same_drive(const std::filesystem::path& a, const std::filesystem::path& b);

// Why no program can be started from `folder` (or the nearest one above it that is there): its
// drive is mounted with that turned off (noexec). "" where it can; Linux and macOS only.
std::string programs_off_note(const std::filesystem::path& folder);

// Linux: the folder of the AppImage that started this launcher ($APPDIR, a frontend's such as
// Quiver's; or its mount in LD_LIBRARY_PATH where APPDIR isn't passed on), which passes on its own programs (PATH) and libraries (LD_LIBRARY_PATH) to what it
// starts; "" when there is none, or this launcher is itself in it. "" elsewhere.
std::string foreign_appimage_folder();

// Milliseconds the computer was awake: a build that slept half the night in
// the middle took no longer for it (Windows' and macOS's steady_clock count the sleep).
std::int64_t awake_ms();

// The computer kept from falling asleep by itself while this lives, on the
// thread that made it: a build or an unpacking takes minutes with nobody at
// the keyboard. The screen may still go dark. Windows and macOS; on Linux the
// desktop is asked by the launcher's window (SDL).
class StayAwake {
public:
    StayAwake();
    ~StayAwake();
    StayAwake(const StayAwake&) = delete;
    StayAwake& operator=(const StayAwake&) = delete;

private:
    [[maybe_unused]] std::uint64_t before_ = 0;
};

// Brings forward the window of the running program at `exe` (bring_forward.hpp).
bool bring_window_forward(const std::filesystem::path& exe);

// Removes a file, or a folder with all in it, as std::filesystem's remove_all,
// but on Windows never what a link in it leads to: libc++'s, which the
// downloads are built with, goes into a junction (a folder the player keeps
// on another drive, say) and empties it. The link itself goes.
void remove_tree(const std::filesystem::path& path, std::error_code& ec);

// Replaces `to` with `from` in one step (a rename over it).
std::expected<void, std::string> rename_over(const std::filesystem::path& from, const std::filesystem::path& to);
// The same where `to` may be a program that runs: Windows allows that only while the file has a
// second name (a hard link), and only on drives that have those (NTFS, not exFAT).
std::expected<void, std::string> rename_over_running(const std::filesystem::path& from, const std::filesystem::path& to);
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
// (`cancel` ends it at once.)
std::expected<std::string, std::string> fetch_text(const std::string& url, const std::vector<std::string>& headers,
                                                   const std::atomic<bool>* cancel = nullptr);
// ...or a download to a file. `received` counts as it goes; `cancel` stops it.
// A connection that breaks on the way is taken up again where it stopped, for
// some minutes (download_tries.hpp), so a large download needn't start over
// after a sleep or a lost network. `waiting`: set from the break until more arrives.
std::expected<void, std::string> download(const std::string& url, const std::filesystem::path& to, std::atomic<std::uint64_t>& received,
                                          const std::atomic<bool>& cancel, std::atomic<bool>* waiting = nullptr);
// A release download unpacked into `into` (a .zip, .tar.gz or .dmg).
std::expected<void, std::string> unpack(const std::filesystem::path& archive, const std::filesystem::path& into,
                                        const std::filesystem::path& log, const std::atomic<bool>* cancel = nullptr);
// Packages the contents of a launcher-owned staging directory as a .tar.gz.
std::expected<void, std::string> pack_staged(const std::filesystem::path& archive, const std::filesystem::path& from);

// Memory free for new programs now, in bytes (0 if the system won't say):
// how many compilers can run at once without running out (a Raspberry Pi
// with 2 GB has room for one).
std::uint64_t available_memory();
// How many processors this launcher's programs may run on at once (at least
// 1): the CPUs it is allowed (Linux: its affinity mask and its cgroup's CPU
// quota, as a container or a systemd slice sets them; Windows: every
// processor group, or the affinity it was started with), not only how many
// the computer has.
unsigned usable_processors();
// The system and its version for a problem report ("Windows 10.0.26100 x64",
// "Linux 6.8.0 x86_64", "macOS 15.1 arm64").
std::string system_description();

// A lock on the file `path` (made if it isn't there) held by this object for its life, and by one
// process at a time: another's try_hold fails while it is held (flock on Linux and macOS; on
// Windows the file is opened unshared, which also keeps it, and so its folder, from being removed).
// Empty if it is held elsewhere or can't be made.
class FileLock {
public:
    static std::optional<FileLock> try_hold(const std::filesystem::path& path);
    FileLock(FileLock&& other) noexcept : handle_(other.handle_) { other.handle_ = -1; }
    FileLock& operator=(FileLock&& other) noexcept;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock();

private:
    explicit FileLock(std::intptr_t handle) : handle_(handle) {}
    std::intptr_t handle_ = -1;  // a file descriptor, or a Windows HANDLE
};

// Opens a file or folder with what the system opens it with; or why it
// can't (no such file, nothing to open it with), for the window to say.
std::expected<void, std::string> open_with_system(const std::filesystem::path& path);

#if defined(__linux__)
// The interface font fontconfig names (fc-match), for a system that keeps it
// in none of the places the launcher knows. Empty if there is none it can read.
std::filesystem::path system_interface_font();
// SteamOS and the systems made like it: their own way to put a program in
// Steam's library, given its desktop entry (shortcut.hpp).
bool steam_adds_games();
std::expected<void, std::string> add_to_steam(const std::filesystem::path& entry);
#endif

}  // namespace qilin::launcher
