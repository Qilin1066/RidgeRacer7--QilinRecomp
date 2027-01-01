// Running programs without console windows, on Windows (process.hpp).
#include "process.hpp"
#include "desktop_text.hpp"
#include "kit_text.hpp"
#include "platform.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <type_traits>

namespace qilin::launcher {

std::wstring widen(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string system_message(unsigned long code) {
    wchar_t* text = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                   code, 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    std::string out = n && text ? narrow(std::wstring_view(text, n)) : "Windows error " + std::to_string(code);
    if (text) LocalFree(text);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out;
}

std::wstring quote_argument(std::wstring_view arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) return std::wstring(arg);
    std::wstring out = L"\"";
    for (std::size_t i = 0;; ++i) {
        std::size_t slashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++i;
            ++slashes;
        }
        if (i == arg.size()) {
            out.append(slashes * 2, L'\\');  // doubled before the closing quote
            break;
        }
        if (arg[i] == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out += L'"';
        } else {
            out.append(slashes, L'\\');
            out += arg[i];
        }
    }
    out += L'"';
    return out;
}

Command for_system(Command command) { return command; }
Command for_build(Command command) {
    command.kit_program = true;
    return command;
}
void leave_appimage(char**) {}

std::string describe_command(const Command& command) {
    std::string text = narrow(quote_argument(command.exe.filename().wstring()));
    for (const std::string& a : command.args) text += " " + narrow(quote_argument(widen(a)));
    return text;
}

std::string describe_exit(unsigned long code) {
    if (code <= 0xFFFF) return "exit code " + std::to_string(code);
    char text[32];
    std::snprintf(text, sizeof text, "exit code 0x%08lX", code);
    // What Windows ended it for, in words: the bare NTSTATUS told the player nothing.
    const char* why = nullptr;
    switch (code) {
        case 0xC0000005ul: why = "it read or wrote memory it doesn't own (an access violation)"; break;
        case 0xC000001Dul: why = "an instruction this processor doesn't have (an illegal instruction)"; break;
        case 0xC0000096ul: why = "a privileged instruction"; break;
        case 0xC00000FDul: why = "its stack overflowed"; break;
        case 0xC0000374ul: why = "its memory heap was corrupted"; break;
        case 0xC0000409ul: why = "it stopped itself on a failed check (a stack buffer overrun or fail-fast)"; break;
        case 0xC0000135ul: why = "a DLL it needs is missing"; break;
        case 0xC0000139ul: why = "a DLL it needs is a different version"; break;
        case 0xC0000142ul: why = "a DLL it needs failed to start"; break;
        case 0xCFFFFFFFul: why = "it had stopped responding and Windows closed it"; break;
        case 0xC000013Aul: why = "it was closed with Ctrl+C or Ctrl+Break"; break;
        case 0xC0000017ul:
        case 0xC000012Dul: why = "the computer ran out of memory"; break;
        case 0xC0000094ul: why = "an integer division by zero"; break;
        case 0x40010004ul: why = "it was ended because Windows was shutting down or the user signed out"; break;
        case 0xC000007Bul: why = "it or a DLL it needs is for another processor, or damaged"; break;
        case 0xC0000006ul: why = "its files couldn't be read from the drive"; break;
        default: break;
    }
    return why ? std::string(text) + ": " + why : std::string(text);
}

namespace {

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v == INVALID_HANDLE_VALUE ? nullptr : v) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE release() { return std::exchange(h, nullptr); }
    ~Handle() {
        if (h) CloseHandle(h);
    }
};

std::mutex job_mutex;
std::atomic<uint64_t> job_generation{0};
bool no_more_tools = false;  // stop_build_tools(true) (job_mutex)
std::set<HANDLE> build_jobs;

std::expected<HANDLE, std::string> make_build_job() {
    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job.h) return std::unexpected("can't make the build's job object: " + system_message(GetLastError()));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    // DIE_ON_UNHANDLED_EXCEPTION: a tool that crashes (a compiler out of memory, a damaged
    // download's recompiler) ends with its exception code at once. Without it, Windows Error
    // Reporting could hold the crashed process open behind a "stopped working" dialog that
    // nobody sees (the tools have no window), and the build waited on it for good.
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (!SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof limits))
        return std::unexpected("can't configure the build's job object: " + system_message(GetLastError()));
    return job.release();
}

std::expected<std::wstring, std::string> command_text(std::string_view text) {
    if (text.empty()) return std::wstring{};
    if (text.size() > std::numeric_limits<int>::max()) return std::unexpected("command text is too long");
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!size) return std::unexpected("invalid UTF-8 in a child command");
    std::wstring converted(static_cast<size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), converted.data(), size) != size)
        return std::unexpected("invalid UTF-8 in a child command");
    return converted;
}

struct EnvironmentNameLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

std::expected<std::wstring, std::string> environment_block(const Command& command) {
    // (A developer's header and library folders for compilers aren't the kit's: process.hpp.)
    const auto for_compilers = [&](std::wstring_view name) {
        if (!command.kit_program) return false;
        std::string text = narrow(name);
        for (char& c : text)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return compiler_variable(text);
    };
    if (command.environment.empty() && !command.kit_program) return std::wstring{};
    const std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> own(GetEnvironmentStringsW(), FreeEnvironmentStringsW);
    if (!own) return std::unexpected("can't read the parent environment: " + system_message(GetLastError()));
    std::map<std::wstring, std::wstring, EnvironmentNameLess> entries;
    for (const wchar_t* p = own.get(); *p; p += std::wcslen(p) + 1) {
        const std::wstring_view entry(p);
        // Drive working-directory entries begin with '=' and are inherited too.
        const auto equal = entry.find(L'=', entry.front() == L'=' ? 1 : 0);
        if (equal != std::wstring_view::npos && !for_compilers(entry.substr(0, equal))) entries.emplace(entry.substr(0, equal), entry.substr(equal + 1));
    }
    for (const auto& [name, value] : command.environment) {
        auto key = command_text(name);
        auto data = command_text(value);
        if (!key) return std::unexpected(key.error());
        if (!data) return std::unexpected(data.error());
        entries.insert_or_assign(std::move(*key), std::move(*data));
    }
    std::wstring block;
    for (const auto& [name, value] : entries) {
        block.append(name).push_back(L'=');
        block.append(value).push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

// Whether a file is only in another program's hands (a virus scanner reading a program just made or
// unpacked, the search indexer a log): tried again for up to two seconds since `since`, after a pause.
bool held_for_a_moment(DWORD error, std::chrono::steady_clock::time_point since) {
    if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) return false;
    if (std::chrono::steady_clock::now() - since >= std::chrono::seconds(2)) return false;
    Sleep(50);
    return true;
}

HANDLE open_output(const std::filesystem::path& path, bool append, SECURITY_ATTRIBUTES* sa) {
    if (path.empty())
        return CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    for (const auto since = std::chrono::steady_clock::now();;) {
        const HANDLE file = CreateFileW(path.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, sa,
                                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) return file;
        const DWORD error = GetLastError();
        if (held_for_a_moment(error, since)) continue;
        SetLastError(error);  // (the caller's to say)
        return file;
    }
}

}  // namespace

std::expected<Process, std::string> Process::start(const Command& command) {
    if (command.exe.empty()) return std::unexpected("no program was specified");
    const auto generation = job_generation.load();
    if (auto valid = detail::validate_command(command); !valid) return std::unexpected(valid.error());
    std::wstring line = quote_argument(command.exe.wstring());
    for (const std::string& arg : command.args) {
        const auto wide = command_text(arg);
        if (!wide) return std::unexpected(wide.error());
        line += L' ';
        line += quote_argument(*wide);
    }
    // The CreateProcessW limit includes the terminating NUL.
    if (line.size() > 32766) return std::unexpected("command line is too long");
    auto block = environment_block(command);
    if (!block) return std::unexpected(block.error());
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    const Handle in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!in.h) return std::unexpected("can't open NUL: " + system_message(GetLastError()));
    const auto out_path = command.out.empty() ? std::filesystem::path{} : long_path(command.out);
    const Handle out(open_output(out_path, command.append, &sa));
    if (!out.h) {
        const DWORD error = GetLastError();
        return std::unexpected("can't write " + narrow(command.out.wstring()) + ": " + system_message(error));
    }
    Handle err_own;
    std::error_code alias_error;
    const auto err_path = command.err.empty() ? std::filesystem::path{} : long_path(command.err);
    if (!err_path.empty() && err_path != out_path && (out_path.empty() || !std::filesystem::equivalent(err_path, out_path, alias_error))) {
        err_own.h = open_output(err_path, command.append, &sa);
        if (err_own.h == INVALID_HANDLE_VALUE) err_own.h = nullptr;
        if (!err_own.h) {
            const DWORD error = GetLastError();
            return std::unexpected("can't write " + narrow(command.err.wstring()) + ": " + system_message(error));
        }
    }
    const HANDLE err = err_own.h ? err_own.h : out.h;

    // Only these three handles are inherited, so tools started at the same
    // time from other threads never hold each other's files open.
    HANDLE inherit[3] = {in.h, out.h, err};
    const DWORD inherit_count = err == out.h ? 2 : 3;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    auto storage = std::make_unique<unsigned char[]>(size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size))
        return std::unexpected("can't start a program: " + system_message(GetLastError()));
    const auto release = [](LPPROC_THREAD_ATTRIBUTE_LIST list) { DeleteProcThreadAttributeList(list); };
    const std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, decltype(release)> list_guard(attributes, release);
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, inherit_count * sizeof(HANDLE), nullptr,
                                   nullptr))
        return std::unexpected("can't start a program: " + system_message(GetLastError()));

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in.h;
    si.StartupInfo.hStdOutput = out.h;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attributes;

    // Keeping the first thread suspended lets startup failures preserve the old logs.
    DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
    if (command.low_priority) flags |= BELOW_NORMAL_PRIORITY_CLASS;
    Handle job;
    if (command.build_tool) {
        const auto made = make_build_job();
        if (!made) return std::unexpected(made.error());
        job.h = *made;
    }
    PROCESS_INFORMATION pi{};
    const auto exe = command.exe.native().size() >= MAX_PATH ? long_path(command.exe) : command.exe;
    auto cwd = command.cwd.native();
    // A working directory holds MAX_PATH - 2 characters (Windows adds its own backslash): one of
    // 259 passed here, then failed with only "The directory name is invalid".
    if (cwd.size() >= MAX_PATH - 1) {
        // The process's working directory must fit the legacy limit. Use the
        // filesystem's existing short spelling where one is available.
        wchar_t buffer[MAX_PATH + 8];
        const DWORD short_length = GetShortPathNameW(long_path(command.cwd).c_str(), buffer, MAX_PATH + 8);
        if (short_length && short_length < MAX_PATH + 8) {
            std::wstring short_cwd(buffer, short_length);
            if (short_cwd.starts_with(L"\\\\?\\UNC\\")) short_cwd.replace(0, 8, L"\\\\");
            else if (short_cwd.starts_with(L"\\\\?\\") && short_cwd.size() >= 7 && short_cwd[5] == L':')
                short_cwd.erase(0, 4);
            if (short_cwd.size() < MAX_PATH - 1) cwd = std::move(short_cwd);
        }
        // No short spelling (8.3 names are off on many drives): Windows would say only
        // "The directory name is invalid".
        if (cwd.size() >= MAX_PATH - 1)
            return std::unexpected("can't start " + narrow(command.exe.filename().wstring()) + ": its folder's path is longer than Windows allows (" +
                                   std::to_string(cwd.size()) + " characters): move the download to a folder with a shorter path, such as C:\\Games");
    }
    const std::wstring whole_line = line;  // (CreateProcessW may write in the one it is given)
    for (const auto since = std::chrono::steady_clock::now();;) {
        if (CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, flags, block->empty() ? nullptr : block->data(),
                           cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi))
            break;
        const DWORD error = GetLastError();
        if (held_for_a_moment(error, since)) {
            line = whole_line;
            continue;
        }
        const std::string_view refused = start_refusal(error);
        return std::unexpected("can't start " + narrow(command.exe.filename().wstring()) + ": " + (refused.empty() ? system_message(error) : std::string(refused)));
    }
    Handle child(pi.hProcess), thread(pi.hThread);
    const auto failed = [&](std::string reason) -> std::expected<Process, std::string> {
        TerminateProcess(child.h, 1);
        WaitForSingleObject(child.h, INFINITE);
        return std::unexpected("can't start " + narrow(command.exe.filename().wstring()) + ": " + reason);
    };

    std::unique_lock lock(job_mutex, std::defer_lock);
    if (job.h) {
        lock.lock();
        if (no_more_tools || generation != job_generation.load()) return failed("the build was stopped");
        if (!AssignProcessToJobObject(job.h, child.h))
            return failed("can't put it in the build's job object: " + system_message(GetLastError()));
    }
    if (!command.append) {
        if (!out_path.empty() && GetFileType(out.h) == FILE_TYPE_DISK && !SetEndOfFile(out.h)) {
            const DWORD error = GetLastError();
            return failed("can't clear " + narrow(command.out.wstring()) + ": " + system_message(error));
        }
        if (err_own.h && GetFileType(err_own.h) == FILE_TYPE_DISK && !SetEndOfFile(err_own.h)) {
            const DWORD error = GetLastError();
            return failed("can't clear " + narrow(command.err.wstring()) + ": " + system_message(error));
        }
    }
    if (job.h) build_jobs.insert(job.h);
    if (ResumeThread(thread.h) == static_cast<DWORD>(-1)) {
        const DWORD error = GetLastError();
        if (job.h) build_jobs.erase(job.h);
        return failed("can't resume it: " + system_message(error));
    }
    return Process(child.release(), job.release());
}

Process::Process(Process&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)), job_(std::exchange(other.job_, nullptr)) {}

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        close();
        handle_ = std::exchange(other.handle_, nullptr);
        job_ = std::exchange(other.job_, nullptr);
    }
    return *this;
}

Process::~Process() { close(); }

void Process::close() {
    if (job_) {
        const std::lock_guard lock(job_mutex);
        build_jobs.erase(job_);
        CloseHandle(std::exchange(job_, nullptr));
    }
    if (handle_) CloseHandle(std::exchange(handle_, nullptr));
}

void Process::wait_a_little() {
    if (handle_) WaitForSingleObject(handle_, 50);
}

bool Process::running() { return handle_ && WaitForSingleObject(handle_, 0) == WAIT_TIMEOUT; }

unsigned long Process::wait() {
    if (!handle_ || WaitForSingleObject(handle_, INFINITE) != WAIT_OBJECT_0) return 0xFFFFFFFFul;
    DWORD code = 0;
    if (!GetExitCodeProcess(handle_, &code)) code = 0xFFFFFFFFul;
    return code;
}

std::uint64_t Process::peak_memory() const {
    // The build tool's job: zig runs Clang as a child of its own, whose memory is the build's.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    if (!job_ || !QueryInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof limits, nullptr)) return 0;
    return limits.PeakJobMemoryUsed;
}

void Process::terminate() {
    if (job_) TerminateJobObject(job_, 1);
    else if (handle_) TerminateProcess(handle_, 1);
}

std::expected<unsigned long, std::string> run(const Command& command, std::uint64_t* peak) {
    auto p = Process::start(command);
    if (!p) return std::unexpected(p.error());
    const unsigned long code = p->wait();
    if (peak) *peak = p->peak_memory();
    return code;
}

void stop_build_tools(bool for_good) {
    const std::lock_guard lock(job_mutex);
    no_more_tools = no_more_tools || for_good;
    ++job_generation;
    for (const auto job : build_jobs) TerminateJobObject(job, 1);
}

}  // namespace qilin::launcher
