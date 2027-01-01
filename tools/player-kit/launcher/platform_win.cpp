// What the launcher needs from Windows (platform.hpp, and kit.hpp's own_path,
// show, claim_folder and cpu_identity).
#include "platform.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "bring_forward.hpp"
#include "desktop_text.hpp"
#include "download_tries.hpp"
#include "kit.hpp"
#include "process.hpp"
#include "hash.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

fs::path from_utf8(std::string_view utf8) { return fs::path(widen(utf8)); }

std::string show(const fs::path& path) { return narrow(path.wstring()); }

fs::path long_path(const fs::path& path) {
    // Some filesystem implementations normalize away the verbatim path prefix.
    if (path.native().starts_with(L"\\\\?\\")) return path;
    std::error_code ec;
    const auto absolute = fs::absolute(path, ec);
    if (ec) return path;
    const std::wstring text = absolute.lexically_normal().make_preferred().wstring();
    // Always prefixed, not only when long: a short folder can still hold a
    // file whose whole path passes the limit.
    if (text.starts_with(L"\\\\")) return fs::path(L"\\\\?\\UNC\\" + text.substr(2));  // \\server\share\...
    return fs::path(L"\\\\?\\" + text);
}

namespace {

// `at` and, unless it is a link, all in it; what the folder's list says of it is
// `entry`. 0, or the first error. (OneDrive's folders carry a mark as links do,
// but stand for no other place.)
DWORD remove_entry(const std::wstring& at, const WIN32_FIND_DATAW& entry) {
    const bool folder = entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    const bool link = (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(entry.dwReserved0);
    if (folder && !link) {
        WIN32_FIND_DATAW inner{};
        const HANDLE list = FindFirstFileW((at + L"\\*").c_str(), &inner);
        if (list == INVALID_HANDLE_VALUE) return GetLastError();
        DWORD failed = 0;
        do {
            const std::wstring_view name = inner.cFileName;
            if (name != L"." && name != L"..") failed = remove_entry(at + L"\\" + inner.cFileName, inner);
        } while (!failed && FindNextFileW(list, &inner));
        if (!failed && GetLastError() != ERROR_NO_MORE_FILES) failed = GetLastError();
        FindClose(list);
        if (failed) return failed;
    }
    if (folder ? RemoveDirectoryW(at.c_str()) : DeleteFileW(at.c_str())) return 0;
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 0 : error;  // (gone meanwhile)
}

}  // namespace

void remove_tree(const fs::path& path, std::error_code& ec) {
    ec.clear();
    std::wstring at = long_path(path).native();
    while (at.ends_with(L'\\')) at.pop_back();
    WIN32_FIND_DATAW entry{};
    const HANDLE found = FindFirstFileW(at.c_str(), &entry);
    DWORD failed = 0;
    if (found == INVALID_HANDLE_VALUE) {
        failed = GetLastError();
        if (failed == ERROR_FILE_NOT_FOUND || failed == ERROR_PATH_NOT_FOUND) return;
    } else {
        FindClose(found);
        failed = remove_entry(at, entry);
    }
    if (!failed) return;
    ec = std::make_error_code(failed == ERROR_ACCESS_DENIED || failed == ERROR_SHARING_VIOLATION || failed == ERROR_LOCK_VIOLATION ? std::errc::permission_denied
                              : failed == ERROR_DIR_NOT_EMPTY ? std::errc::directory_not_empty
                                                              : std::errc::io_error);
}

fs::path path_for_tools(const fs::path& path, std::size_t room) {
    constexpr std::size_t kMost = MAX_PATH - 1, kFolders = 100;  // (nothing in a game's folder is as far down as that)
    std::error_code ec;
    const std::size_t length = fs::absolute(path, ec).native().size();
    if (ec || length + std::max(room, kFolders) <= kMost) return path;
    const fs::path whole = long_path(path);
    if (length + room > kMost) return whole;
    const std::size_t prefix = whole.native().size() - length;
    for (fs::recursive_directory_iterator it(whole, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().native().size() - prefix > kMost) return whole;
    return path;
}

fs::path plain_path(const fs::path& path) {
    const std::wstring& text = path.native();
    if (text.starts_with(L"\\\\?\\UNC\\")) return fs::path(L"\\\\" + text.substr(8));
    // Only a drive's path: \\?\Volume{...}\ and the like have no plain form.
    if (text.starts_with(L"\\\\?\\") && text.size() >= 7 && text[5] == L':' && text[6] == L'\\' &&
        ((text[4] >= L'A' && text[4] <= L'Z') || (text[4] >= L'a' && text[4] <= L'z')))
        return fs::path(text.substr(4));
    return path;
}

fs::path spelled_out(const fs::path& path, std::error_code& ec) {
    const fs::path whole = plain_path(fs::absolute(path, ec));
    // (A place with no plain name, \\?\Volume{...}\: only what comes after the prefix.)
    if (const std::wstring& text = whole.native(); text.starts_with(L"\\\\?\\"))
        return fs::path(L"\\\\?\\" + fs::path(text.substr(4)).lexically_normal().native());
    return whole.lexically_normal();
}

std::string generic_name(const fs::path& path) {
    const std::wstring& text = path.native();
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::uint32_t c = text[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<std::uint32_t>(text[++i]) - 0xDC00);
        if (c == L'\\') c = '/';
        const auto add = [&](std::uint32_t byte) { out += static_cast<char>(static_cast<unsigned char>(byte)); };
        if (c < 0x80) add(c);
        else if (c < 0x800) add(0xC0 | c >> 6), add(0x80 | (c & 0x3F));
        else if (c < 0x10000) add(0xE0 | c >> 12), add(0x80 | (c >> 6 & 0x3F)), add(0x80 | (c & 0x3F));
        else add(0xF0 | c >> 18), add(0x80 | (c >> 12 & 0x3F)), add(0x80 | (c >> 6 & 0x3F)), add(0x80 | (c & 0x3F));
    }
    return out;
}

namespace {
// FAT, FAT32, exFAT: no change time, and a file number that can be another at the next look.
bool on_fat(HANDLE file) {
    wchar_t system[MAX_PATH + 1]{};
    if (!GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, nullptr, system, MAX_PATH + 1)) return false;
    return std::wstring_view(system).starts_with(L"FAT") || std::wstring_view(system) == L"exFAT";
}
}  // namespace

bool read_refused(const fs::path& path) {
    const HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_ACCESS_DENIED;
    CloseHandle(file);
    return false;
}

std::optional<FileStamp> file_stamp(const fs::path& path) {
    const HANDLE file = CreateFileW(long_path(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    FILE_BASIC_INFO basic{};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool read = GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof basic) && GetFileInformationByHandle(file, &info);
    const bool no_change_time = read && (basic.ChangeTime.QuadPart == 0 || on_fat(file) || environment("QILIN_NO_CHANGE_TIME") == "1");
    CloseHandle(file);
    if (!read || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || basic.LastWriteTime.QuadPart == 0)
        return std::nullopt;
    const auto number = [](DWORD high, DWORD low) { return std::to_string((static_cast<unsigned long long>(high) << 32) | low); };
    FileStamp out;
    // FILETIME counts 100 ns from 1601.
    const auto seconds = [](long long time) { return static_cast<std::int64_t>((time - 116444736000000000LL) / 10000000LL); };
    if (no_change_time) {
        out.key = number(info.nFileSizeHigh, info.nFileSizeLow) + ":" + std::to_string(basic.LastWriteTime.QuadPart);
        out.newest = seconds(basic.LastWriteTime.QuadPart) + 2;
        const auto samples = file_samples(path);
        if (!samples) return std::nullopt;
        out.key += ":" + *samples;
        return out;
    }
    out.key = std::to_string(info.dwVolumeSerialNumber) + ":" + number(info.nFileIndexHigh, info.nFileIndexLow) + ":" +
              number(info.nFileSizeHigh, info.nFileSizeLow) + ":" + std::to_string(basic.LastWriteTime.QuadPart) + ":" +
              std::to_string(basic.ChangeTime.QuadPart);
    out.newest = seconds(std::max(basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart));
    return out;
}

std::string environment(const char* name) {
    const std::wstring wide_name = widen(name);
    const DWORD n = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
    if (!n) return {};
    std::wstring value(n, L'\0');
    const DWORD got = GetEnvironmentVariableW(wide_name.c_str(), value.data(), n);
    value.resize(got < n ? got : 0);
    return narrow(value);
}

fs::path user_data_base() {
    const std::string base = environment("LOCALAPPDATA");
    return base.empty() ? fs::path() : from_utf8(base);
}

fs::path system_fonts_folder() {
    std::wstring buffer(MAX_PATH, L'\0');
    const UINT n = GetWindowsDirectoryW(buffer.data(), static_cast<UINT>(buffer.size()));
    if (n == 0 || n >= buffer.size()) return {};
    buffer.resize(n);
    return fs::path(buffer) / L"Fonts";
}

int system_text_percent() {
    // Settings, Accessibility, Text size (100 to 225): only the registry says it to a program without the Windows Runtime.
    DWORD percent = 0;
    DWORD size = sizeof percent;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Accessibility", L"TextScaleFactor", RRF_RT_REG_DWORD, nullptr, &percent, &size) !=
            ERROR_SUCCESS ||
        percent < 100 || percent > 225)
        return 100;
    return static_cast<int>(percent);
}

bool smart_app_control_on() {
    DWORD state = 0;  // 0 off, 1 on, 2 evaluating
    DWORD size = sizeof state;
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\CI\\Policy", L"VerifiedAndReputablePolicyState", RRF_RT_REG_DWORD,
                        nullptr, &state, &size) == ERROR_SUCCESS &&
           state == 1;
}

bool system_high_contrast() {
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof contrast;
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof contrast, &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
}

fs::path own_path() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (n < buffer.size()) {
            buffer.resize(n);
            return plain_path(buffer);
        }
        buffer.resize(buffer.size() * 2);
    }
}

namespace {
// MoveFileExW, tried again for half a second while an antivirus or the search
// indexer has one of the two open: the file was only just written. 0, or the error.
DWORD move_file(const fs::path& from, const fs::path& to, DWORD flags) {
    for (const DWORD wait_ms : {20ul, 40ul, 80ul, 160ul, 200ul, 0ul}) {
        if (MoveFileExW(from.c_str(), to.c_str(), flags)) return 0;
        const DWORD error = GetLastError();
        // (A folder in the file's place answers "access denied" too, and always will.)
        const DWORD there = GetFileAttributesW(to.c_str());
        const bool held = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION ||
                          (error == ERROR_ACCESS_DENIED && !(there != INVALID_FILE_ATTRIBUTES && (there & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY))));
        if (!held || !wait_ms) return error;
        Sleep(wait_ms);
    }
    return ERROR_ACCESS_DENIED;
}
}  // namespace

std::expected<void, std::string> rename_over(const fs::path& from, const fs::path& to) {
    const DWORD error = move_file(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!error) return {};
    return std::unexpected(system_message(error));
}

std::expected<void, std::string> rename_over_running(const fs::path& from, const fs::path& to) {
    // FileRenameInfoEx (Windows 10 1607): the name changes hands in one step, while the file that had it runs on.
    constexpr auto rename_info_ex = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
    constexpr DWORD replace_if_exists = 0x1, posix_semantics = 0x2, ignore_readonly = 0x40;
    const std::wstring name = long_path(to).native();
    // (Not FILE_RENAME_INFO's own size alone: it has room for one letter of the name.)
    std::vector<std::max_align_t> room((sizeof(FILE_RENAME_INFO) + (name.size() + 1) * sizeof(wchar_t)) / sizeof(std::max_align_t) + 1);
    const DWORD size = static_cast<DWORD>(room.size() * sizeof(std::max_align_t));
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(room.data());
    const DWORD flags = replace_if_exists | posix_semantics | ignore_readonly;
    std::memcpy(room.data(), &flags, sizeof flags);  // (the union's Flags, which older headers don't name)
    info->FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    std::memcpy(info->FileName, name.c_str(), info->FileNameLength);
    DWORD error = 0;
    for (const DWORD wait_ms : {50ul, 100ul, 200ul, 400ul, 0ul}) {
        const HANDLE file = CreateFileW(long_path(from).c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            const bool renamed = SetFileInformationByHandle(file, rename_info_ex, info, size);
            error = renamed ? 0 : GetLastError();
            CloseHandle(file);
            if (renamed) return {};
        } else {
            error = GetLastError();
        }
        // (A virus scanner or the search indexer has one of the two open. Anything else stays as it is.)
        if ((error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && error != ERROR_ACCESS_DENIED) || !wait_ms) break;
        Sleep(wait_ms);
    }
    return std::unexpected(system_message(error));
}

std::expected<bool, std::string> publish_new_file(const fs::path& from, const fs::path& to) {
    const DWORD error = move_file(from, to, MOVEFILE_WRITE_THROUGH);
    if (!error) return true;
    if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ||
        GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    return std::unexpected(system_message(error));
}

std::expected<void, std::string> swap_in(const fs::path& target, const fs::path& staged, const fs::path& previous) {
    const auto destination = long_path(target), incoming = long_path(staged), backup = long_path(previous);
    std::error_code ec;
    const bool had = fs::exists(destination, ec);
    if (ec) return std::unexpected(ec.message());
    const bool ok = had
                        ? ReplaceFileW(destination.c_str(), incoming.c_str(), backup.c_str(), REPLACEFILE_IGNORE_MERGE_ERRORS,
                                       nullptr, nullptr) != 0
                        : MoveFileExW(incoming.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
    if (ok) return {};
    const DWORD error = GetLastError();
    // ReplaceFileW can fail halfway: ERROR_UNABLE_TO_MOVE_REPLACEMENT_2, the old file already
    // moved to the backup and the new one left where it was (an antivirus holding it). Put the
    // old one back, so a failure leaves `target` as it was.
    if (had && error == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 && !fs::exists(destination, ec) &&
        !MoveFileExW(backup.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return std::unexpected(system_message(error) + "; the previous version couldn't be put back and is at " + show(previous));
    return std::unexpected(system_message(error));
}

std::string release_asset_suffix() { return "windows-x64.zip"; }
std::string_view executable_suffix() { return ".exe"; }
std::string host_architecture() { return "x86_64"; }  // the Windows download is x64 only

bool claim_folder(const Kit& kit) {
    std::error_code ec;
    std::wstring folder = fs::canonical(long_path(kit.top), ec).wstring();
    if (ec) folder = long_path(kit.top.lexically_normal()).wstring();  // (a drive that can't say its final path, as some RAM disks)
    for (wchar_t& c : folder) c = static_cast<wchar_t>(towlower(c));
    const std::string key = narrow(folder);
    const std::string name = "Local\\QilinRecomp-launcher-" + sha256_hex(std::span(reinterpret_cast<const uint8_t*>(key.data()), key.size()));
    // Kept until the launcher ends.
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, widen(name).c_str());
    if (!mutex) return GetLastError() != ERROR_ACCESS_DENIED;  // (denied: another has it, started as administrator)
    if (GetLastError() != ERROR_ALREADY_EXISTS) return true;
    CloseHandle(mutex);
    return false;
}

bool on_network(const fs::path& path) {
    const std::wstring text = plain_path(path).wstring();
    if (text.starts_with(L"\\\\") && !text.starts_with(L"\\\\?\\") && !text.starts_with(L"\\\\.\\")) return true;  // \\server\share
    std::error_code ec;
    const fs::path root = fs::absolute(path, ec).root_path();
    return !ec && GetDriveTypeW(plain_path(root).c_str()) == DRIVE_REMOTE;
}

std::string programs_off_note(const fs::path&) { return {}; }
std::string foreign_appimage_folder() { return {}; }

bool same_drive(const fs::path& a, const fs::path& b) {
    // (Not by the letter: a folder can be another drive's mount point.)
    const auto volume = [](const fs::path& path) {
        std::wstring out(32768, L'\0');
        if (!GetVolumePathNameW(long_path(path).c_str(), out.data(), static_cast<DWORD>(out.size()))) return std::wstring();
        out.resize(std::wcslen(out.c_str()));
        for (wchar_t& c : out) c = static_cast<wchar_t>(towlower(c));
        return out;
    };
    const std::wstring first = volume(a);
    return !first.empty() && first == volume(b);
}

std::int64_t awake_ms() {
    ULONGLONG ticks = 0;  // of 100 ns, without the time asleep
    QueryUnbiasedInterruptTime(&ticks);
    return static_cast<std::int64_t>(ticks / 10000);
}

StayAwake::StayAwake() { before_ = SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED); }
StayAwake::~StayAwake() { SetThreadExecutionState(before_ ? static_cast<EXECUTION_STATE>(before_) : ES_CONTINUOUS); }

bool bring_window_forward(const fs::path& exe) { return bring_forward(exe); }

std::optional<FileLock> FileLock::try_hold(const fs::path& path) {
    // Unshared: a second opening fails (ERROR_SHARING_VIOLATION) while this one is open, and so
    // does deleting the file, which keeps its folder too.
    const HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    return FileLock(reinterpret_cast<std::intptr_t>(file));
}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
    if (this != &other) {
        if (handle_ != -1) CloseHandle(reinterpret_cast<HANDLE>(handle_));
        handle_ = std::exchange(other.handle_, -1);
    }
    return *this;
}

FileLock::~FileLock() {
    if (handle_ != -1) CloseHandle(reinterpret_cast<HANDLE>(handle_));
}

std::string cpu_identity() { return environment("PROCESSOR_IDENTIFIER"); }

std::uint64_t available_memory() {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? usable_memory(m.ullAvailPhys, m.ullAvailPageFile) : 0;
}

unsigned usable_processors() {
    // Every processor group's (a computer with more than 64 logical processors has several,
    // and the compilers, each a process of its own, are spread over them), where the C++
    // library may count only the group this process started in.
    unsigned count = static_cast<unsigned>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    if (count == 0) count = std::max(1u, std::thread::hardware_concurrency());
    // Started with fewer (start /affinity, a tool that limits it): the compilers inherit that.
    DWORD_PTR process = 0, system = 0;
    if (GetActiveProcessorGroupCount() == 1 && GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process != 0) {
        unsigned allowed = 0;
        for (DWORD_PTR bits = process; bits; bits &= bits - 1) ++allowed;
        count = std::min(count, allowed);
    }
    return std::max(1u, count);
}

std::string system_description() {
    // RtlGetVersion: GetVersionEx says 6.2 to a program whose manifest doesn't list Windows 10.
    using GetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof info;
    std::string out = "Windows";
    if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
        if (const auto get = reinterpret_cast<GetVersion>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))); get && get(&info) == 0)
            out += " " + std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion) + "." + std::to_string(info.dwBuildNumber);
    // The processor Windows runs on: an x64 launcher on an ARM PC runs emulated.
    USHORT process_machine = 0, native_machine = 0;
    using IsWow64Process2 = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    const auto wow = kernel ? reinterpret_cast<IsWow64Process2>(reinterpret_cast<void*>(GetProcAddress(kernel, "IsWow64Process2"))) : nullptr;
    if (wow && wow(GetCurrentProcess(), &process_machine, &native_machine) && native_machine == IMAGE_FILE_MACHINE_ARM64) out += " ARM64 (x64 emulated)";
    else out += " x64";
    return out;
}

std::expected<void, std::string> open_with_system(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) return std::unexpected("there is no " + show(path) + " yet");
    // ShellExecute's own result: above 32 is success, anything else an error code of its own,
    // most of which mean something else as a Windows code.
    const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (result > 32) return {};
    unsigned long code = static_cast<unsigned long>(result);
    switch (result) {
        case SE_ERR_NOASSOC: case SE_ERR_ASSOCINCOMPLETE: code = ERROR_NO_ASSOCIATION; break;
        case SE_ERR_SHARE: code = ERROR_SHARING_VIOLATION; break;
        case SE_ERR_DDETIMEOUT: case SE_ERR_DDEFAIL: case SE_ERR_DDEBUSY: code = ERROR_DDE_FAIL; break;
        case SE_ERR_DLLNOTFOUND: code = ERROR_DLL_NOT_FOUND; break;
        case SE_ERR_OOM: case 0: code = ERROR_NOT_ENOUGH_MEMORY; break;
        default: break;  // 2, 3, 5, 8, 11: the same as the Windows codes
    }
    return std::unexpected("Windows can't open " + show(path) + ": " + system_message(code));
}

namespace {

struct Internet {
    HINTERNET h = nullptr;
    explicit Internet(HINTERNET v) : h(v) {}
    Internet(const Internet&) = delete;
    Internet& operator=(const Internet&) = delete;
    ~Internet() {
        if (h) WinHttpCloseHandle(h);
    }
};

std::string network_error(DWORD code) {
    switch (code) {
        case ERROR_WINHTTP_TIMEOUT: return "the connection timed out";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED: return "can't find the server (is this PC online?)";
        case ERROR_WINHTTP_CANNOT_CONNECT: return "can't connect to the server (is this PC online?)";
        case ERROR_WINHTTP_CONNECTION_ERROR: return "the connection was broken";
        case ERROR_WINHTTP_SECURE_FAILURE: return kSecureFailure;
        default: break;
    }
    wchar_t* text = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS,
                                   GetModuleHandleW(L"winhttp.dll"), code, 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    std::string out = n && text ? narrow(std::wstring_view(text, n)) : system_message(code);
    if (text) LocalFree(text);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out;
}

// Why a request failed, and whether the connection did (`lost`: another try may get
// further) rather than the server saying no.
struct Failure {
    std::string why;
    bool lost = false;
};

// An HTTPS GET; the body goes to `sink` piece by piece (false from it stops).
// Redirects (GitHub's downloads go to its file servers) are followed.
// `resumed`: for a request with a Range header, whether the answer is that
// range (206) rather than the whole file again (200).
std::expected<void, Failure> http_get(const std::string& url, const std::vector<std::string>& headers,
                                      const std::function<bool(const char*, std::size_t)>& sink,
                                      const std::function<bool(bool resumed)>& begin = {}) {
    const auto broken = [] { return std::unexpected(Failure{network_error(GetLastError()), true}); };
    const auto refused = [](std::string why) { return std::unexpected(Failure{std::move(why), false}); };
    const std::wstring wide = widen(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS)
        return refused("not an https address: " + url);
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.lpszExtraInfo) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);

    // Nothing about the player: a generic name, the system's proxy settings.
    Internet session(WinHttpOpen(L"QilinRecomp-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h)  // before Windows 8.1
        session.h = WinHttpOpen(L"QilinRecomp-launcher", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) return broken();
    WinHttpSetTimeouts(session.h, 15000, 15000, 30000, 60000);
    const Internet connection(WinHttpConnect(session.h, host.c_str(), parts.nPort, 0));
    if (!connection.h) return broken();
    const Internet request(WinHttpOpenRequest(connection.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                              WINHTTP_FLAG_SECURE));
    if (!request.h) return broken();
    std::wstring header_text;
    for (const std::string& h : headers) header_text += widen(h) + L"\r\n";
    if (!WinHttpSendRequest(request.h, header_text.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : header_text.c_str(),
                            header_text.empty() ? 0 : static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr))
        return broken();

    DWORD status = 0;
    DWORD size = sizeof status;
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX))
        return broken();
    if (status == 403 || status == 429) {
        // GitHub's limit for addresses that ask too often; another server (Dolphin's) refusing is its own.
        const bool github = host == L"github.com" || host.ends_with(L".github.com") || host.ends_with(L".githubusercontent.com");
        if (github) return refused("GitHub is turning away too many requests just now: try again in an hour");
        return refused("the server turned the request away (" + std::to_string(status) + "): try again later");
    }
    if (status == 404) return refused("the server has no such page or file (404)");
    if (status >= 500 && status < 600)
        return std::unexpected(Failure{"the server is having trouble (" + std::to_string(status) + "): try again later", true});
    if (status != 200 && !(begin && status == 206)) return refused("the server answered " + std::to_string(status));
    if (begin && !begin(status == 206)) return refused("stopped");

    // How long the answer is (of a range: that range), where the server says so. As text: a number would end at 4 GB.
    std::optional<std::uint64_t> length;
    wchar_t text[32] = {};
    DWORD text_size = sizeof text;
    if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, text, &text_size, WINHTTP_NO_HEADER_INDEX)) {
        wchar_t* end = nullptr;
        const unsigned long long value = std::wcstoull(text, &end, 10);
        if (end != text && *end == L'\0') length = value;
    }
    const auto end = read_body(length, [&](char* to, std::size_t room) -> std::optional<std::size_t> {
        DWORD got = 0;
        if (!WinHttpReadData(request.h, to, static_cast<DWORD>(room), &got)) return std::nullopt;
        return got;
    }, sink);
    switch (end) {
        case BodyEnd::Lost: return broken();
        case BodyEnd::CutShort: return std::unexpected(Failure{network_error(ERROR_WINHTTP_CONNECTION_ERROR), true});
        case BodyEnd::Stopped: return refused("stopped");
        case BodyEnd::Whole: break;
    }
    return {};
}

// http_get on a thread of its own, so that `cancel` is answered at once: WinHTTP's calls
// return only after up to a minute on a connection that has gone quiet (a lost network, a
// sleep). What arrives is handed over piece by piece, and `sink` and `begin` run here; left
// behind, the thread touches nothing but what it shares, and ends by itself.
std::expected<void, Failure> http_get_until(const std::atomic<bool>* cancel, const std::string& url, const std::vector<std::string>& headers,
                                            const std::function<bool(const char*, std::size_t)>& sink,
                                            const std::function<bool(bool resumed)>& begin = {}) {
    enum class Handed { Nothing, Begin, Piece };
    struct Shared {
        std::mutex mutex;
        std::condition_variable changed;
        Handed handed = Handed::Nothing;
        const char* piece = nullptr;  // (the thread's own buffer: it waits until the piece is taken)
        std::size_t size = 0;
        bool resumed = false, accepted = false, left = false, done = false;
        std::expected<void, Failure> result;

        bool hand_over(Handed what, const char* p, std::size_t n, bool range) {
            std::unique_lock lock(mutex);
            if (left) return false;
            handed = what, piece = p, size = n, resumed = range;
            changed.notify_all();
            changed.wait(lock, [&] { return left || handed == Handed::Nothing; });
            return !left && accepted;
        }
    };
    const auto shared = std::make_shared<Shared>();
    std::thread([shared, url, headers, begins = static_cast<bool>(begin)] {
        std::function<bool(bool)> first;
        if (begins) first = [&](bool range) { return shared->hand_over(Handed::Begin, nullptr, 0, range); };
        auto got = http_get(url, headers, [&](const char* p, std::size_t n) { return shared->hand_over(Handed::Piece, p, n, false); }, first);
        const std::lock_guard lock(shared->mutex);
        shared->result = std::move(got);
        shared->done = true;
        shared->changed.notify_all();
    }).detach();
    std::unique_lock lock(shared->mutex);
    for (;;) {
        shared->changed.wait_for(lock, std::chrono::milliseconds(100), [&] { return shared->done || shared->handed != Handed::Nothing; });
        if (cancel && *cancel) {
            shared->left = true;
            shared->changed.notify_all();
            return std::unexpected(Failure{"stopped", false});
        }
        if (shared->handed != Handed::Nothing) {
            shared->accepted = shared->handed == Handed::Begin ? begin(shared->resumed) : sink(shared->piece, shared->size);
            shared->handed = Handed::Nothing;
            shared->changed.notify_all();
        } else if (shared->done) {
            return shared->result;
        }
    }
}

fs::path system_tool(const wchar_t* name) {
    wchar_t dir[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    // (No system folder: nothing, rather than a bare name the current folder could answer for.)
    if (n == 0 || n >= MAX_PATH) return {};
    return fs::path(std::wstring(dir, n)) / name;
}

}  // namespace

bool has_companion(const Kit& kit) {
    std::error_code ec;
    return !kit.companion.empty() && fs::is_regular_file(long_path(kit.kit / from_utf8(kit.companion)), ec);
}

std::expected<void, std::string> open_companion(const Kit& kit) {
    if (!has_companion(kit)) return std::unexpected("its files are missing. Extract the full download and try again");
    const fs::path powershell = system_tool(L"WindowsPowerShell\\v1.0\\powershell.exe");
    std::error_code ec;
    if (!fs::is_regular_file(powershell, ec)) return std::unexpected("Windows PowerShell wasn't found");
    // A console of its own for its menu. PowerShell directly, so a percent sign in the
    // download's path is never expanded by cmd.exe. -PauseOnError: the console stays until
    // the player has read why it stopped.
    const std::wstring args = L"-NoProfile -ExecutionPolicy Bypass -File " +
                              quote_argument((kit.kit / from_utf8(kit.companion)).make_preferred().wstring()) + L" -PauseOnError";
    // ShellExecuteEx, for the Win32 error itself (ShellExecute's SE_ERR_ codes read as other errors).
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = powershell.c_str();
    info.lpParameters = args.c_str();
    info.lpDirectory = kit.top.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&info)) return {};
    return std::unexpected(system_message(GetLastError()));
}

std::expected<std::string, std::string> fetch_text(const std::string& url, const std::vector<std::string>& headers, const std::atomic<bool>* cancel) {
    std::string body;
    bool oversized = false;
    const auto got = http_get_until(cancel, url, headers, [&](const char* p, std::size_t n) {
        oversized = n > kMaxFetchedTextBytes - body.size();
        if (oversized) return false;
        body.append(p, n);
        return true;
    });
    if (cancel && cancel->load()) return std::unexpected(std::string("stopped"));
    if (oversized) return std::unexpected("the server's response exceeds the size limit");
    if (!got) return std::unexpected(got.error().why);
    return body;
}

std::expected<void, std::string> download(const std::string& url, const fs::path& to, std::atomic<std::uint64_t>& received,
                                          const std::atomic<bool>& cancel, std::atomic<bool>* waiting) {
    if (cancel.load()) return std::unexpected("stopped");
    std::ofstream out(long_path(to), std::ios::binary | std::ios::trunc);
    if (!out) return std::unexpected("can't write " + show(to));
    std::uint64_t written = 0;
    std::expected<void, Failure> got;
    DownloadTries tries;
    // A connection broken on the way: the rest is asked for (a Range).
    for (;;) {
        std::vector<std::string> headers;
        if (written) headers.push_back("Range: bytes=" + std::to_string(written) + "-");
        got = http_get_until(&cancel, url, headers, [&](const char* p, std::size_t n) {
            if (waiting) *waiting = false;
            out.write(p, static_cast<std::streamsize>(n));
            if (!out) return false;
            written += n;
            received = written;
            return true;
        }, [&](bool resumed) {
            if (!resumed && written) {  // the whole file again
                out.close();
                out.open(long_path(to), std::ios::binary | std::ios::trunc);
                written = 0;
                received = 0;
            }
            return static_cast<bool>(out);
        });
        if (got || cancel || !out || !got.error().lost) break;
        const auto wait = tries.again(written, awake_ms());
        if (!wait) break;
        if (waiting) *waiting = true;
        for (std::int64_t passed = 0; passed < *wait && !cancel; passed += 100) Sleep(100);
    }
    out.close();
    if (cancel) return std::unexpected(std::string("stopped"));
    if (!out) return std::unexpected(std::string("can't write the download (is the drive full?)"));
    if (!got) return std::unexpected(got.error().why);
    return {};
}

std::expected<void, std::string> unpack(const fs::path& archive, const fs::path& into, const fs::path& log,
                                        const std::atomic<bool>* cancel) {
    if (cancel && cancel->load()) return std::unexpected("stopped");
    // Windows' own tar.exe (Windows 10 1803 and later) reads zips.
    const fs::path tar = system_tool(L"tar.exe");
    std::error_code ec;
    if (!fs::is_regular_file(tar, ec)) return std::unexpected(std::string("this Windows has no tar.exe to unpack it (Windows 10 1803 or later has it)"));
    // tar.exe takes its arguments in the ANSI code page: a path with other
    // characters (a Cyrillic or Japanese user name) can't be opened. So it
    // runs in `into` (its working folder is given as UTF-16) with the archive
    // relative to it, which beside it is only its own (ASCII) name.
    const fs::path relative = archive.lexically_relative(into);
    const auto code = run(tool(tar, {"-xf", show(relative.empty() ? archive : relative), "-C", "."}, into, log), cancel);
    if (!code) return std::unexpected(code.error());
    if (*code != 0) return std::unexpected(describe_exit(*code));
    return {};
}

std::expected<void, std::string> pack_staged(const fs::path& archive, const fs::path& from) {
    const fs::path tar = system_tool(L"tar.exe");
    std::error_code ec;
    if (!fs::is_regular_file(tar, ec)) return std::unexpected(std::string("This Windows has no tar.exe."));
    const auto code = run(tool(tar, {archive.extension() == ".tar" ? "-cf" : "-czf",
                                     show(archive.lexically_relative(from)), "."}, from, {}));
    if (!code) return std::unexpected(code.error());
    if (*code != 0) return std::unexpected(describe_exit(*code));
    return {};
}

}  // namespace qilin::launcher
