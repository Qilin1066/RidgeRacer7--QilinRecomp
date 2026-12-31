// Running the kit's programs: the recompiler, the compiler, the unpacker and
// the game itself, with no console windows, their output to files. Windows:
// process_win.cpp (CreateProcessW, a job object for the build's tools);
// Linux and macOS: process_posix.cpp (fork and exec, a process group per
// build tool). Paths and arguments are UTF-8 here.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace qilin::launcher {

#if defined(_WIN32)
std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view wide);
// One argument quoted as CommandLineToArgvW and the C runtime read it back.
std::wstring quote_argument(std::wstring_view arg);
#endif
// What a system error code says, in the system's words (one line).
std::string system_message(unsigned long code);

struct Command {
    std::filesystem::path exe;
    std::vector<std::string> args;  // UTF-8, without the program's own name
    std::filesystem::path cwd;
    std::filesystem::path out;  // standard output (and errors, without `err`); empty: discarded
    std::filesystem::path err;  // standard error, if apart
    bool append = false;        // add to `out`/`err` rather than replace them
    bool build_tool = true;     // a build tool: killed with the launcher, or by stop_build_tools()
    bool low_priority = false;  // below normal, so the computer stays usable while it compiles
    std::vector<std::pair<std::string, std::string>> environment;  // set for it, on top of the launcher's own
    bool kit_program = false;   // the download's own (for_build)
};

namespace detail {

inline std::expected<void, std::string> validate_command(const Command& command) {
    for (const auto* path : {&command.exe, &command.cwd, &command.out, &command.err}) {
        if (path->native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos)
            return std::unexpected("NUL in a command path");
    }
    for (const auto& arg : command.args) {
        if (arg.find('\0') != std::string::npos) return std::unexpected("NUL in a command argument");
    }
    for (const auto& [name, value] : command.environment) {
        if (name.empty() || name.find('=') != std::string::npos || name.find('\0') != std::string::npos)
            return std::unexpected("invalid environment variable name");
        if (value.find('\0') != std::string::npos) return std::unexpected("NUL in an environment variable value");
    }
    return {};
}

}  // namespace detail

// A build tool: run in `cwd`, everything it prints to `out`.
inline Command tool(std::filesystem::path exe, std::vector<std::string> args, std::filesystem::path cwd, std::filesystem::path out) {
    Command c;
    c.exe = std::move(exe);
    c.args = std::move(args);
    c.cwd = std::move(cwd);
    c.out = std::move(out);
    return c;
}

// The command for a program of the system's own (curl, tar, Dolphin's tool), without
// the libraries and the overlay Steam gives what it starts. Unchanged but on Linux.
Command for_system(Command command);

// The command for a program of the download's own (the recompiler, the compiler; never the
// game). On Linux and macOS: without the libraries a frontend (a Flatpak, an AppImage, Steam)
// put in place for itself (LD_LIBRARY_PATH, LD_PRELOAD), which the game does keep, and without a
// developer's include and library folders for compilers (CPATH, LIBRARY_PATH, NIX_*); with its
// execute bit back where the program that unpacked the download dropped it; and zig with a
// folder for its own cache where it couldn't write its usual one. Unchanged on Windows.
Command for_build(Command command);

// (Every program started on Linux: without what a frontend that is an AppImage, Quiver's, put in
// place for its own programs: APPDIR and its kin, and its folders in any variable that lists some,
// PATH and LD_LIBRARY_PATH among them.)

// Linux, first thing in main(): the launcher started anew without that, in the same process (its
// number, open files and exit code are what the frontend waits for). The system reads LD_LIBRARY_PATH
// as a program starts, for the graphics driver too: one that got the AppImage's older libraries didn't
// load, and no game was built ("no Vulkan driver"). Returns where there is nothing to leave, and
// elsewhere. `kLeftAppImage` then names the folder left.
inline constexpr const char* kLeftAppImage = "QILIN_LEFT_APPIMAGE";
void leave_appimage(char** argv);

// The command as one line for build.log, quoted as this system's shell would.
std::string describe_command(const Command& command);

class Process {
public:
    static std::expected<Process, std::string> start(const Command& command);
    Process(Process&& other) noexcept;
    Process& operator=(Process&& other) noexcept;
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process();

    bool running();
    // Waits for the end; the exit code (on Linux and macOS a death by a
    // signal is 128 + the signal, as shells report it).
    unsigned long wait();
    // Waits up to a few hundredths of a second for it to end: Windows wakes at once when it does.
    void wait_a_little();
    // After wait(): the most memory it (and what it started) used at once, in
    // bytes; 0 where the system didn't say. Windows: build tools only.
    std::uint64_t peak_memory() const;
    // Ends it now (and, for a build tool, what it started).
    void terminate();
#if !defined(_WIN32)
    // Asks it to end by itself (SIGTERM): the game closes as from its window, its saves settled.
    void ask_to_end();
#endif

private:
#if defined(_WIN32)
    Process(void* handle, void* job) : handle_(handle), job_(job) {}
    void close();
    void* handle_ = nullptr;
    void* job_ = nullptr;
#else
    explicit Process(int pid) : pid_(pid) {}
    void release();  // lets the child go: a build tool is ended, anything else reaped when it ends
    int pid_ = -1;
    bool done_ = false;
    unsigned long code_ = 0;
    std::uint64_t peak_ = 0;
#endif
};

// Starts and waits: the exit code, or why it couldn't start. `peak`: its
// peak_memory(), if wanted.
std::expected<unsigned long, std::string> run(const Command& command, std::uint64_t* peak = nullptr);

// Starts and waits, ending it as soon as `stop()` says so (looked at before it
// starts, then many times a second): "stopped". The child is reaped before returning,
// so the caller can remove its staging files. A tool started just after a
// stop_build_tools() (its worker past its own check) is ended here too.
template <class Stop>
std::expected<unsigned long, std::string> run_until(const Command& command, Stop&& stop, std::uint64_t* peak = nullptr) {
    if (stop()) return std::unexpected("stopped");
    auto process = Process::start(command);
    if (!process) return std::unexpected(process.error());
    while (process->running()) {
        if (stop()) {
            process->terminate();
            break;
        }
        process->wait_a_little();
    }
    const auto code = process->wait();
    if (peak) *peak = process->peak_memory();
    if (stop()) return std::unexpected("stopped");
    return code;
}

inline std::expected<unsigned long, std::string> run(const Command& command, const std::atomic<bool>* cancel) {
    if (!cancel) return run(command, static_cast<std::uint64_t*>(nullptr));
    return run_until(command, [cancel] { return cancel->load(); });
}

// Ends every build tool still running (closing the launcher does the same).
// `for_good`: the launcher is closing, so none that is started after this runs either.
void stop_build_tools(bool for_good = false);

// "exit code 1"; a crash: "exit code 0xC0000005" (Windows), "signal 11"
// (Linux, macOS).
std::string describe_exit(unsigned long code);

}  // namespace qilin::launcher
