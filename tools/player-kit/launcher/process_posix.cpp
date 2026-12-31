// Running programs on Linux and macOS (process.hpp): fork and exec, output to
// files, each build tool the leader of its own process group so it and
// anything it starts end together.
#include "process.hpp"

#include "desktop_text.hpp"
#include "kit.hpp"
#include "platform.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>

extern char** environ;

namespace qilin::launcher {

std::string system_message(unsigned long code) { return std::strerror(static_cast<int>(code)); }

namespace {

// Quoted for a POSIX shell: as it is when it's plain, else in single quotes.
std::string shell_quote(std::string_view s) {
    if (!s.empty() && s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./=:+,@%") == std::string_view::npos)
        return std::string(s);
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

// The build tools still running (each its own process group).
std::mutex g_mutex;
std::set<int> g_tools;
// Counts stop_build_tools() calls: a tool forked while one ran (before it was in g_tools) is
// stopped as soon as it is added, as Windows' generation check does.
std::atomic<unsigned> g_stops{0};
bool g_no_more_tools = false;  // stop_build_tools(true) (g_mutex)
#if !defined(__linux__)
std::mutex g_fork_mutex;  // pipe + its flags + fork, one worker at a time (start())
#endif

// Whether new files can be made in `folder`, or it can be made itself.
bool can_write(std::filesystem::path folder) {
    std::error_code ec;
    while (!std::filesystem::exists(folder, ec)) {
        if (ec || !folder.has_relative_path()) return false;
        folder = folder.parent_path();
    }
    return access(folder.c_str(), W_OK | X_OK) == 0;
}

// Gives a program of the download its execute bit back, where it is this account's own plain
// file and lacks it: some programs that unpack a download drop every file's mode.
bool give_execute_bit(const char* program) {
    struct stat st{};
    if (lstat(program, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & S_IXUSR)) return false;
    // (For those who may read it.)
    const mode_t mode = (st.st_mode & 07777) | S_IXUSR | (st.st_mode & S_IRGRP ? S_IXGRP : 0) | (st.st_mode & S_IROTH ? S_IXOTH : 0);
    return chmod(program, mode) == 0 && access(program, X_OK) == 0;
}

// The highest descriptor a child may have inherited, found before fork (getrlimit after it is
// not async-signal-safe), capped so the loop in the child stays short.
int highest_descriptor() {
    struct rlimit limit {};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur > 65536) return 65536;
    return static_cast<int>(limit.rlim_cur);
}

// In the child, before exec: every descriptor from 3 up closes on exec. One the launcher (or a
// library of its: SDL, the GPU driver, a file dialog) opened without close-on-exec reached every
// compiler and the game, holding sockets, device nodes and files open for as long as they ran.
void close_inherited(int highest) {
#if defined(__linux__) && defined(SYS_close_range)
    // CLOSE_RANGE_CLOEXEC (Linux 5.11): one call. Older kernels refuse it; the loop does it then.
    if (syscall(SYS_close_range, 3u, ~0u, 1u << 2) == 0) return;
#endif
    for (int fd = 3; fd < highest; ++fd) {
        const int flags = fcntl(fd, F_GETFD);
        if (flags >= 0 && !(flags & FD_CLOEXEC)) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

// Waits for `pid` to end without reaping it (a zombie's id can't be reused), takes it off the
// build tools' list, then reaps it. Reaped first, as before, a stop_build_tools() in between
// sent SIGKILL to whatever process group had been given the freed id. 0: still running (only
// when not `block`).
pid_t wait_child(pid_t pid, int& status, bool block, rusage* used = nullptr) {
    pid_t reaped;
#if defined(__linux__)
    siginfo_t info{};
    int r;
    do r = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT | (block ? 0 : WNOHANG));
    while (r < 0 && errno == EINTR);
    if (r == 0 && info.si_pid == 0) return 0;
    {
        const std::lock_guard lock(g_mutex);
        g_tools.erase(pid);
    }
    do reaped = wait4(pid, &status, (r == 0 || block) ? 0 : WNOHANG, used);
    while (reaped < 0 && errno == EINTR);
#else
    // (macOS's waitid() is unreliable with WNOHANG: reaped, then taken off the list.)
    do reaped = wait4(pid, &status, block ? 0 : WNOHANG, used);
    while (reaped < 0 && errno == EINTR);
    if (reaped == 0) return 0;
    const std::lock_guard lock(g_mutex);
    g_tools.erase(pid);
#endif
    return reaped;
}

}  // namespace

Command for_build(Command c) {
    c.kit_program = true;
    if (c.exe.filename() == "zig") {
        // zig builds its C++ library into a cache in the home folder, and stops where there is none
        // (no HOME) or it can't write there: then one beside the build's own files.
        const std::filesystem::path usual = zig_cache_folder(environment("ZIG_GLOBAL_CACHE_DIR"), environment("XDG_CACHE_HOME"), environment("HOME"));
        bool usable = !usual.empty();
        for (const char* part : {"", "h", "o", "tmp", "z"})  // (root's, from a build with sudo)
            usable = usable && can_write(c.cwd / usual / part);
        if (!usable && !c.cwd.empty()) c.environment.emplace_back("ZIG_GLOBAL_CACHE_DIR", (c.cwd / "zig-cache").string());
    }
    return c;
}

void leave_appimage([[maybe_unused]] char** argv) {
#if defined(__linux__)
    const std::string folder = foreign_appimage_folder();
    // (Left already, and it is still named: never a second time for the same.)
    if (folder.empty() || environment(kLeftAppImage) == folder) return;
    const std::string self = own_path().string();
    if (self.empty()) return;
    std::vector<std::string> kept;
    for (char** e = environ; e && *e; ++e)
        if (std::string entry = without_appimage(*e, folder); !entry.empty() && !entry.starts_with(std::string(kLeftAppImage) + "=")) kept.push_back(std::move(entry));
    kept.push_back(std::string(kLeftAppImage) + "=" + folder);
    std::vector<char*> variables;
    for (std::string& entry : kept) variables.push_back(entry.data());
    variables.push_back(nullptr);
    execve(self.c_str(), argv, variables.data());  // (refused: it goes on as it is)
#endif
}

std::string describe_command(const Command& command) {
    std::string text = shell_quote(command.exe.filename().string());
    for (const std::string& a : command.args) text += " " + shell_quote(a);
    return text;
}

std::string describe_exit(unsigned long code) {
    if (code > 128 && code < 128 + 65) {
        const int sig = static_cast<int>(code - 128);
        const char* name = strsignal(sig);
        return "signal " + std::to_string(sig) + (name ? std::string(" (") + name + ")" : std::string());
    }
    return "exit code " + std::to_string(code);
}

std::expected<Process, std::string> Process::start(const Command& command) {
    if (command.exe.empty()) return std::unexpected("no program was specified");
    if (auto valid = detail::validate_command(command); !valid) return std::unexpected(valid.error());
    // Asked before the fork too: a tool that ends at once had run before the kill() below reached it.
    if (command.build_tool) {
        const std::lock_guard lock(g_mutex);
        if (g_no_more_tools) return std::unexpected("the build was stopped");
    }
    // Everything the child needs is made before the fork: after it, in a
    // program with threads, only async-signal-safe calls are allowed.
    const std::string exe = command.exe.string();
    std::vector<std::string> args_text;
    args_text.push_back(exe);
    for (const std::string& a : command.args) args_text.push_back(a);
    std::vector<char*> argv;
    for (std::string& a : args_text) argv.push_back(a.data());
    argv.push_back(nullptr);

    // A frontend that is an AppImage (Quiver's) gave this launcher its own name, programs and
    // libraries: none of that is for what the launcher starts, the game neither.
    const std::string appimage = foreign_appimage_folder();
    std::vector<std::string> env_text;
    for (char** e = environ; e && *e; ++e) {
        const std::string_view entry(*e);
        // (The compiler's own too: a developer's include and library folders aren't the kit's.)
        if (command.kit_program && (loader_variable(entry) || compiler_variable(entry))) continue;
        bool replaced = false;
        for (const auto& [name, value] : command.environment)
            if (entry.size() > name.size() && entry.starts_with(name) && entry[name.size()] == '=') replaced = true;
        if (replaced) continue;
        if (std::string kept = without_appimage(entry, appimage); !kept.empty()) env_text.push_back(std::move(kept));
    }
    // A variable given twice takes its last value, as on Windows (whose block keeps one entry a
    // name): both were passed here, and the C library's getenv() found the first.
    for (size_t i = 0; i < command.environment.size(); ++i) {
        const std::string& name = command.environment[i].first;
        bool later = false;
        for (size_t k = i + 1; k < command.environment.size(); ++k)
            if (command.environment[k].first == name) later = true;
        if (!later) env_text.push_back(name + "=" + command.environment[i].second);
    }
    std::vector<char*> envp;
    for (std::string& e : env_text) envp.push_back(e.data());
    envp.push_back(nullptr);

    // A program that can't be started leaves its logs as they were (the last run's errors are
    // what the player needs then), as on Windows, which empties them only once it has started.
    {
        std::filesystem::path program = command.exe;
        if (program.is_relative() && !command.cwd.empty()) program = command.cwd / program;
        if (access(program.c_str(), X_OK) != 0 && !(command.kit_program && errno == EACCES && give_execute_bit(program.c_str()))) {
            access(program.c_str(), X_OK);
            const int e = errno;
            if (command.kit_program && e == EACCES) {
                if (const std::string note = programs_off_note(program.parent_path()); !note.empty()) return std::unexpected(note);
                // Marked as a program all the same: refused by the system's security rules (SELinux,
                // AppArmor, an administrator's), which allow programs from some folders only.
                if (struct stat st{}; stat(program.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & S_IXUSR) && st.st_uid == geteuid())
                    return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(e) +
                                           "; it is marked as a program, but this system's security rules (SELinux, AppArmor) don't let it start from " +
                                           program.parent_path().string() + ": unpack the download into your home folder, as yourself, and start it from there");
                return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(e) +
                                       "; it isn't marked as a program, and that couldn't be changed: unpack the download again, as yourself, into your home folder");
            }
            return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(e));
        }
        // A working folder the child couldn't enter (its chdir fails after the logs are opened).
        if (!command.cwd.empty()) {
            struct stat folder{};
            int e = 0;
            if (stat(command.cwd.c_str(), &folder) != 0) e = errno;
            else if (!S_ISDIR(folder.st_mode)) e = ENOTDIR;
            else if (access(command.cwd.c_str(), X_OK) != 0) e = errno;
            if (e) return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(e));
        }
    }
    // A log to be replaced is written as a new file beside it, which takes the log's name only
    // once the program has started: emptied at open, the last run's logs were lost when exec
    // itself failed (a program for another processor, a missing interpreter), which access()
    // doesn't see.
    const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (command.append ? O_APPEND : O_EXCL);
    static std::atomic<unsigned> g_log_serial{0};
    const auto fresh = [&](const std::filesystem::path& log) {
        if (command.append) return log;
        std::filesystem::path name = log;
        name += ".starting-" + std::to_string(getpid()) + "-" + std::to_string(g_log_serial++);
        return name;
    };
    // stderr named as stdout by another spelling (a link, "./run.log") shares its file: two
    // descriptors with their own offsets wrote over each other.
    bool err_is_out = command.err.empty() || command.err == command.out;
    if (!err_is_out && !command.out.empty()) {
        std::error_code same_ec;
        err_is_out = std::filesystem::equivalent(command.out, command.err, same_ec) && !same_ec;
    }
    const std::filesystem::path out_file = command.out.empty() ? std::filesystem::path() : fresh(command.out);
    const std::filesystem::path err_file = err_is_out ? std::filesystem::path() : fresh(command.err);
    const auto discard_new_logs = [&] {
        if (command.append) return;
        if (!out_file.empty()) unlink(out_file.c_str());
        if (!err_file.empty()) unlink(err_file.c_str());
    };
    // Standard input is /dev/null, never the launcher's own (as on Windows).
    const int in = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (in < 0) return std::unexpected(std::string("can't open /dev/null: ") + std::strerror(errno));
    const int out = command.out.empty() ? open("/dev/null", O_WRONLY | O_CLOEXEC) : open(out_file.c_str(), flags, 0644);
    if (out < 0) {
        const int e = errno;
        close(in);
        return std::unexpected("can't write " + (command.out.empty() ? std::string("/dev/null") : command.out.string()) + ": " + std::strerror(e));
    }
    int err = out;
    if (!err_is_out) {
        err = open(err_file.c_str(), flags, 0644);
        if (err < 0) {
            const int e = errno;
            close(out);
            close(in);
            if (!command.append && !out_file.empty()) unlink(out_file.c_str());
            return std::unexpected("can't write " + command.err.string() + ": " + std::strerror(e));
        }
    }
    const std::string cwd = command.cwd.string();
    const int highest = highest_descriptor();
    // The child starts with no signal blocked and SIGPIPE and SIGCHLD at their defaults: a blocked
    // set and ignored signals survive exec. The forking thread may have signals blocked (SDL's
    // threads block the terminal's), so a stop's SIGTERM never reached the compiler; a launcher
    // started from a program that ignores SIGPIPE passed that on, so a tool writing into a closed
    // pipe went on instead of ending.
    sigset_t no_signals;
    sigemptyset(&no_signals);
    // A pipe that closes on exec: the child writes errno into it if exec fails.
    // It must be close-on-exec from the start: the build's workers start
    // compilers at once, and one forked between another's pipe() and its
    // fcntl() would keep that pipe's write end for its whole compile, so the
    // other's read below would wait for it. Linux makes it so in one call;
    // macOS has no pipe2, so pipe, flags and fork happen under one lock.
    int report[2];
#if defined(__linux__)
    std::unique_lock<std::mutex> fork_lock;
    if (pipe2(report, O_CLOEXEC) != 0) {
        const int e = errno;
        close(in);
        close(out);
        if (err != out) close(err);
        discard_new_logs();
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
#else
    std::unique_lock fork_lock(g_fork_mutex);
    if (pipe(report) != 0) {
        const int e = errno;
        close(in);
        close(out);
        if (err != out) close(err);
        discard_new_logs();
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
    fcntl(report[0], F_SETFD, FD_CLOEXEC);
    fcntl(report[1], F_SETFD, FD_CLOEXEC);
#endif

    // A launcher started by a program that ignores SIGCHLD does so too, and the system then drops
    // each child's exit code: every tool that ran well would look failed (255).
    struct sigaction child_ends {};
    if (sigaction(SIGCHLD, nullptr, &child_ends) == 0 && child_ends.sa_handler == SIG_IGN) signal(SIGCHLD, SIG_DFL);

    const pid_t parent = getpid();
    const unsigned stops = g_stops.load();
    const pid_t pid = fork();
    if (pid == 0) {
        if (command.build_tool) {
            setpgid(0, 0);
#if defined(__linux__)
            prctl(PR_SET_PDEATHSIG, SIGKILL);  // ends with the launcher
            if (getppid() != parent) _exit(127);
#endif
        }
        if (command.low_priority) setpriority(PRIO_PROCESS, 0, 10);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        pthread_sigmask(SIG_SETMASK, &no_signals, nullptr);
        close_inherited(highest);
        dup2(in, 0);
        dup2(out, 1);
        dup2(err, 2);
        // dup2 onto itself (a launcher started with 0, 1 or 2 closed, so open() gave it out)
        // keeps close-on-exec: the program would start without it.
        for (int fd = 0; fd <= 2; ++fd) fcntl(fd, F_SETFD, 0);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) {
            const int e = errno;
            (void)!write(report[1], &e, sizeof e);
            _exit(127);
        }
        execve(exe.c_str(), argv.data(), envp.data());
        const int e = errno;
        (void)!write(report[1], &e, sizeof e);
        _exit(127);
    }
    (void)parent;
    const int fork_errno = errno;
    if (fork_lock.owns_lock()) fork_lock.unlock();
    close(report[1]);
    close(in);
    close(out);
    if (err != out) close(err);
    if (pid < 0) {
        close(report[0]);
        discard_new_logs();
        return std::unexpected(std::string("can't start a program: ") + std::strerror(fork_errno));
    }
    if (command.build_tool) {
        setpgid(pid, pid);  // as the child does: whichever runs first
        const std::lock_guard lock(g_mutex);
        g_tools.insert(pid);
        if (g_no_more_tools || g_stops.load() != stops) kill(-pid, SIGKILL);  // stopped while it was being started
    }
    int child_errno = 0;
    ssize_t got;
    do got = read(report[0], &child_errno, sizeof child_errno);
    while (got < 0 && errno == EINTR);
    close(report[0]);
    Process p(pid);
    if (got == static_cast<ssize_t>(sizeof child_errno)) {
        p.wait();
        discard_new_logs();  // the last run's logs stay as they were
        return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(child_errno));
    }
    // Started: its new logs take the old ones' names (it goes on writing to them under the new name).
    if (!command.append) {
        // (A rename refused leaves the new log under its own name rather than lose what it gets.)
        if (!out_file.empty()) (void)std::rename(out_file.c_str(), command.out.c_str());
        if (!err_file.empty()) (void)std::rename(err_file.c_str(), command.err.c_str());
    }
    return p;
}

Process::Process(Process&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)), done_(std::exchange(other.done_, false)), code_(std::exchange(other.code_, 0)), peak_(std::exchange(other.peak_, 0)) {}

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        // The child this held is let go as the destructor lets it go. Overwritten, as before, it
        // was forgotten without being reaped (a zombie until the launcher ended), and a build tool
        // went on running with nothing left to wait for it or stop it.
        release();
        pid_ = std::exchange(other.pid_, -1);
        done_ = std::exchange(other.done_, false);
        code_ = std::exchange(other.code_, 0);
        peak_ = std::exchange(other.peak_, 0);
    }
    return *this;
}

Process::~Process() { release(); }

namespace {

unsigned long exit_code(int status) {
    if (WIFEXITED(status)) return static_cast<unsigned long>(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return 128ul + static_cast<unsigned long>(WTERMSIG(status));
    return 255;
}

// The largest of its own and its finished children's resident sizes (Linux: KiB, macOS: bytes).
std::uint64_t peak_of(const rusage& used) {
    const auto most = static_cast<std::uint64_t>(used.ru_maxrss > 0 ? used.ru_maxrss : 0);
#if defined(__APPLE__)
    return most;
#else
    return most * 1024;
#endif
}

}  // namespace

// A build tool still running ends with its handle, as on Windows, where closing its job object
// ends it. Anything else (the game, after a relaunch; a program the system opens a file with)
// is left to run, and reaped by a thread of its own when it ends instead of staying a zombie.
void Process::release() {
    const pid_t pid = std::exchange(pid_, -1);
    if (pid < 0 || done_) return;
    bool tool = false;
    {
        const std::lock_guard lock(g_mutex);
        tool = g_tools.contains(pid);
    }
    if (tool) {
        kill(-pid, SIGKILL);
        int status = 0;
        (void)wait_child(pid, status, true);
        return;
    }
    std::thread([pid] {
        int status = 0;
        pid_t r;
        do r = waitpid(pid, &status, 0);
        while (r < 0 && errno == EINTR);
    }).detach();
}

void Process::wait_a_little() { std::this_thread::sleep_for(std::chrono::milliseconds(15)); }

bool Process::running() {
    if (pid_ < 0 || done_) return false;
    int status = 0;
    rusage used{};
    const pid_t r = wait_child(pid_, status, false, &used);  // a signal isn't its end (as wait() has it)
    if (r == 0) return true;
    done_ = true;
    code_ = r == pid_ ? exit_code(status) : 255;
    if (r == pid_) peak_ = peak_of(used);
    return false;
}

unsigned long Process::wait() {
    if (pid_ < 0) return 255;
    if (!done_) {
        int status = 0;
        rusage used{};
        const pid_t r = wait_child(pid_, status, true, &used);
        done_ = true;
        code_ = r == pid_ ? exit_code(status) : 255;
        if (r == pid_) peak_ = peak_of(used);
    }
    return code_;
}

std::uint64_t Process::peak_memory() const { return peak_; }

void Process::terminate() {
    if (pid_ < 0 || done_) return;
    bool tool = false;
    {
        const std::lock_guard lock(g_mutex);
        tool = g_tools.contains(pid_);
    }
    kill(tool ? -pid_ : pid_, SIGKILL);
}

void Process::ask_to_end() {
    if (pid_ >= 0 && !done_) kill(pid_, SIGTERM);
}

std::expected<unsigned long, std::string> run(const Command& command, std::uint64_t* peak) {
    auto p = Process::start(command);
    if (!p) return std::unexpected(p.error());
    const unsigned long code = p->wait();
    if (peak) *peak = p->peak_memory();
    return code;
}

void stop_build_tools(bool for_good) {
    const std::lock_guard lock(g_mutex);
    g_no_more_tools = g_no_more_tools || for_good;
    ++g_stops;
    for (const int pid : g_tools) kill(-pid, SIGKILL);
}

}  // namespace qilin::launcher
