// Running programs on Linux and macOS (process.hpp): fork and exec, output to
// files, each build tool the leader of its own process group so it and
// anything it starts end together.
#include "process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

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
#if !defined(__linux__)
std::mutex g_fork_mutex;  // pipe + its flags + fork, one worker at a time (start())
#endif

[[noreturn]] void report_start_error(int report, int error) {
    ssize_t written;
    do written = write(report, &error, sizeof error);
    while (written < 0 && errno == EINTR);
    _exit(127);
}

bool clear_regular_output(int fd) {
    struct stat status{};
    return fstat(fd, &status) == 0 && (!S_ISREG(status.st_mode) || ftruncate(fd, 0) == 0);
}

}  // namespace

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
    // Everything the child needs is made before the fork: after it, in a
    // program with threads, only async-signal-safe calls are allowed.
    const std::string exe = command.exe.string();
    std::vector<std::string> args_text;
    args_text.push_back(exe);
    for (const std::string& a : command.args) args_text.push_back(a);
    std::vector<char*> argv;
    for (std::string& a : args_text) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::map<std::string_view, std::string_view, std::less<>> overrides;
    for (const auto& [name, value] : command.environment) overrides.insert_or_assign(name, value);
    std::vector<std::string> env_text;
    for (char** e = environ; e && *e; ++e) {
        const std::string_view entry(*e);
        if (!overrides.contains(entry.substr(0, entry.find('=')))) env_text.emplace_back(entry);
    }
    for (const auto& [name, value] : overrides) {
        std::string entry(name);
        entry.push_back('=');
        entry.append(value);
        env_text.push_back(std::move(entry));
    }
    std::vector<char*> envp;
    for (std::string& e : env_text) envp.push_back(e.data());
    envp.push_back(nullptr);

    // Check the program before opening the logs. Existing logs are cleared only after the child has
    // configured both outputs and entered the requested working directory.
    {
        std::filesystem::path program = command.exe;
        if (program.is_relative() && !command.cwd.empty()) program = command.cwd / program;
        struct stat status{};
        int error = 0;
        if (stat(program.c_str(), &status) != 0) error = errno;
        else if (!S_ISREG(status.st_mode)) error = EACCES;
        else if (access(program.c_str(), X_OK) != 0) error = errno;
        if (error) return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(error));
    }
    const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (command.append ? O_APPEND : 0);
    const auto input = command.in.empty() ? std::filesystem::path("/dev/null") : command.in;
    if (!command.in.empty()) {
        for (const auto* output : {&command.out, &command.err}) {
            std::error_code ec;
            if (!output->empty() && std::filesystem::equivalent(input, *output, ec))
                return std::unexpected("command output refers to its input file");
        }
    }
    const int in = open(input.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        const int error = errno;
        return std::unexpected("can't open " + input.string() + ": " + std::strerror(error));
    }
    const int out = command.out.empty() ? open("/dev/null", O_WRONLY | O_CLOEXEC) : open(command.out.c_str(), flags, 0644);
    if (out < 0) {
        const int e = errno;
        close(in);
        return std::unexpected("can't write " + (command.out.empty() ? std::string("/dev/null") : command.out.string()) + ": " + std::strerror(e));
    }
    int err = out;
    std::error_code alias_error;
    if (!command.err.empty() && command.err != command.out &&
        (command.out.empty() || !std::filesystem::equivalent(command.err, command.out, alias_error))) {
        err = open(command.err.c_str(), flags, 0644);
        if (err < 0) {
            const int e = errno;
            close(out);
            close(in);
            return std::unexpected("can't write " + command.err.string() + ": " + std::strerror(e));
        }
    }
    const std::string cwd = command.cwd.string();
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
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
#else
    std::unique_lock fork_lock(g_fork_mutex);
    if (pipe(report) != 0) {
        const int e = errno;
        close(in);
        close(out);
        if (err != out) close(err);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
    if (fcntl(report[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(report[1], F_SETFD, FD_CLOEXEC) < 0) {
        const int e = errno;
        close(report[0]);
        close(report[1]);
        close(in);
        close(out);
        if (err != out) close(err);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
#endif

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
        if (dup2(in, 0) < 0 || dup2(out, 1) < 0 || dup2(err, 2) < 0)
            report_start_error(report[1], errno);
        // dup2 onto itself (a launcher started with 0, 1 or 2 closed, so open() gave it out)
        // keeps close-on-exec: the program would start without it.
        for (int fd = 0; fd <= 2; ++fd)
            if (fcntl(fd, F_SETFD, 0) < 0) report_start_error(report[1], errno);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) report_start_error(report[1], errno);
        if (!command.append && (!clear_regular_output(1) || (err != out && !clear_regular_output(2))))
            report_start_error(report[1], errno);
        execve(exe.c_str(), argv.data(), envp.data());
        report_start_error(report[1], errno);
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
        return std::unexpected(std::string("can't start a program: ") + std::strerror(fork_errno));
    }
    if (command.build_tool) {
        setpgid(pid, pid);  // as the child does: whichever runs first
        const std::lock_guard lock(g_mutex);
        g_tools.insert(pid);
        if (g_stops.load() != stops) kill(-pid, SIGKILL);  // stopped while it was being started
    }
    int child_errno = 0;
    ssize_t got;
    do got = read(report[0], &child_errno, sizeof child_errno);
    while (got < 0 && errno == EINTR);
    const int read_error = errno;
    close(report[0]);
    Process p(pid);
    if (got != 0 && got != static_cast<ssize_t>(sizeof child_errno)) {
        p.terminate();
        p.wait();
        return std::unexpected("can't read the startup result for " + command.exe.filename().string() + ": " +
                               std::strerror(got < 0 ? read_error : EIO));
    }
    if (got == static_cast<ssize_t>(sizeof child_errno)) {
        p.wait();
        return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(child_errno));
    }
    return p;
}

Process::Process(Process&& other) noexcept : pid_(other.pid_), done_(other.done_), code_(other.code_) { other.pid_ = -1; }

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        pid_ = other.pid_;
        done_ = other.done_;
        code_ = other.code_;
        other.pid_ = -1;
    }
    return *this;
}

Process::~Process() = default;  // a process still running is left to run (the game, after a relaunch)

namespace {

unsigned long exit_code(int status) {
    if (WIFEXITED(status)) return static_cast<unsigned long>(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return 128ul + static_cast<unsigned long>(WTERMSIG(status));
    return 255;
}

void forget_tool(int pid) {
    const std::lock_guard lock(g_mutex);
    g_tools.erase(pid);
}

}  // namespace

bool Process::running() {
    if (pid_ < 0 || done_) return false;
    int status = 0;
    pid_t r;
    do r = waitpid(pid_, &status, WNOHANG);
    while (r < 0 && errno == EINTR);  // a signal isn't its end (as wait() has it)
    if (r == 0) return true;
    done_ = true;
    code_ = r == pid_ ? exit_code(status) : 255;
    forget_tool(pid_);
    return false;
}

unsigned long Process::wait() {
    if (pid_ < 0) return 255;
    if (!done_) {
        int status = 0;
        pid_t r;
        do r = waitpid(pid_, &status, 0);
        while (r < 0 && errno == EINTR);
        done_ = true;
        code_ = r == pid_ ? exit_code(status) : 255;
        forget_tool(pid_);
    }
    return code_;
}

void Process::terminate() {
    if (pid_ < 0 || done_) return;
    bool tool = false;
    {
        const std::lock_guard lock(g_mutex);
        tool = g_tools.contains(pid_);
    }
    kill(tool ? -pid_ : pid_, SIGKILL);
}

std::expected<unsigned long, std::string> run(const Command& command) {
    auto p = Process::start(command);
    if (!p) return std::unexpected(p.error());
    return p->wait();
}

void stop_build_tools() {
    const std::lock_guard lock(g_mutex);
    ++g_stops;
    for (const int pid : g_tools) kill(-pid, SIGKILL);
}

}  // namespace qilin::launcher
