// How the runtime stops and what it asks for again (qilin/rt/report.hpp, thread.hpp): one report at a time, memory and
// threads the system refuses for a moment.
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <string>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"
#include "qilin/rt/thread_name.hpp"

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "report_test: %s\n", what);
    ++failures;
}

constexpr int kLines = 12000;

// This program once more, `mode` and `log` its arguments, its stderr a pipe: read (into `heard`) or never. Its exit code, or -1
// if it is still there after 30 s (it is ended then).
int run_piped(const char* self, const char* mode, const std::string& log, std::string* heard) {
#if defined(_WIN32)
    (void)self;
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE in = nullptr, out = nullptr;
    if (!CreatePipe(&in, &out, &inherit, 0)) return -2;
    SetHandleInformation(in, HANDLE_FLAG_INHERIT, 0);
    char name[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, name, MAX_PATH);
    std::string line = std::string("\"") + name + "\" " + mode + " \"" + log + "\"";
    STARTUPINFOA start{};
    start.cb = sizeof start, start.dwFlags = STARTF_USESTDHANDLES, start.hStdError = out;
    PROCESS_INFORMATION child{};
    const BOOL made = CreateProcessA(name, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &child);
    CloseHandle(out);
    if (!made) return CloseHandle(in), -2;
    std::thread reader([&] {
        char part[4096];
        for (DWORD n = 0; heard && ReadFile(in, part, sizeof part, &n, nullptr) && n;) heard->append(part, n);
    });
    DWORD code = static_cast<DWORD>(-1);
    if (WaitForSingleObject(child.hProcess, 30000) == WAIT_OBJECT_0) GetExitCodeProcess(child.hProcess, &code);
    else TerminateProcess(child.hProcess, 1), WaitForSingleObject(child.hProcess, 5000);
    reader.join();
    CloseHandle(child.hProcess), CloseHandle(child.hThread), CloseHandle(in);
    return static_cast<int>(code);
#else
    int ends[2];
    if (pipe(ends) != 0) return -2;
    const pid_t child = fork();
    if (child == 0) {
        dup2(ends[1], STDERR_FILENO), close(ends[0]), close(ends[1]);
        execl(self, self, mode, log.c_str(), static_cast<char*>(nullptr));
        _exit(99);
    }
    close(ends[1]);
    std::thread reader([&] {
        char part[4096];
        for (ssize_t n = 0; heard && (n = read(ends[0], part, sizeof part)) > 0;) heard->append(part, static_cast<size_t>(n));
    });
    int status = 0, code = -1;
    for (int i = 0; i < 3000; ++i) {
        if (waitpid(child, &status, WNOHANG) == child) {
            code = WIFEXITED(status) ? WEXITSTATUS(status) : -3;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (code == -1) kill(child, SIGKILL), waitpid(child, &status, 0);
    reader.join(), close(ends[0]);
    return code;
#endif
}
// The numbered lines of a log in their order, from the first to the last, and the reason of the stop (if it stopped) after them.
bool whole(const std::string& text, bool stopped) {
    size_t at = 0;
    for (int i = 0; i < kLines; ++i) {
        const size_t found = text.find("] line " + std::to_string(i) + " of the flood", at);
        if (found == std::string::npos) return std::fprintf(stderr, "report_test: line %d isn't there\n", i), false;
        at = found + 1;
    }
    if (!stopped) return true;
    const size_t why = text.find("stopped: the reason", at);
    return why != std::string::npos && text.find("  what is known", why) != std::string::npos;
}
// A stderr nobody reads (a console in which text is selected, a program that waits): the log file has everything, and the
// program ends. One that is read has every line too.
void pipes(const char* self) {
    const auto log = std::filesystem::temp_directory_path() /
                     ("qilin_report_test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".log");
    for (const char* mode : {"flood", "flood-stop"})
        for (const bool read : {false, true}) {
            const bool stops = std::strcmp(mode, "flood-stop") == 0;
            std::string heard;
            const int code = run_piped(self, mode, log.string(), read ? &heard : nullptr);
            std::ifstream file(log, std::ios::binary);
            const std::string text{std::istreambuf_iterator<char>(file), {}};
            file.close();
            std::printf("%s, stderr %s: exit code %d, %zu bytes of log\n", mode, read ? "read" : "not read", code, text.size());
            check(code == (stops ? 70 : 0), read ? "the program ends" : "the program ends though nobody reads its stderr");
            check(whole(text, stops), read ? "the log file has every line" : "the log file has every line though nobody reads stderr");
            if (read) check(whole(heard, stops), "a stderr that is read has every line");
            std::error_code gone;
            std::filesystem::remove(log, gone);
        }
}
}  // namespace

int main(int argc, char** argv) {
    using namespace qilin::rt;
    // "fatal": a stop, whose reason is followed by what the program knows of itself (the test's own expression looks for both).
    if (argc > 1 && std::strcmp(argv[1], "fatal") == 0) {
        set_after_fatal([] { crash_line("  what is known"); });
        fatal("the reason %d", 7);
    }
    // "times": a line has the time since the start before it, but for those looked for as they are and those under another.
    if (argc > 1 && std::strcmp(argv[1], "times") == 0) {
        set_build("The test", "1.0");
        log("a %s", "line"), log("  under it"), log("stopped: as it is"), log("the process ended with code 0");
        flush_log();
        name_this_thread("the test");
        std::fprintf(stderr, "named: %s\n", this_thread_name());
        return 0;
    }
    if (argc > 2) {
        set_build("The test", "1.0");
        set_log_file(std::fopen(argv[2], "w"), argv[2]);
        for (int i = 0; i < kLines; ++i) log("line %d of the flood, as long as many a line of the game's log is", i);
        if (std::strcmp(argv[1], "flood") == 0) return 0;
        set_after_fatal([] { crash_line("  what is known"); });
        fatal("the reason");
    }
    if (argc > 1 && std::strcmp(argv[1], "pipes") == 0) return pipes(argv[0]), failures ? 1 : 0;
    using Clock = std::chrono::steady_clock;
    // A thread refused twice is had the third time; one that isn't needed is done without.
    {
        int tries = 0;
        bool ran = false;
        needed_thread("the test", [&] {
            if (++tries < 3) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            return std::thread([&] { ran = true; });
        }).join();
        check(tries == 3 && ran, "a needed thread is asked for again");
        check(!wanted_thread("the test", [] { throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again)); }),
              "one done without says so");
        check(wanted_thread("the test", [] { std::thread([] {}).join(); }), "one the system gives");
    }
    // Memory: more than any system has is still refused, after two seconds at most, and then at once.
    {
        ask_again_for_memory();
        const auto refused = [] {
            const auto from = Clock::now();
            volatile size_t size = std::numeric_limits<size_t>::max() / 4;
            bool threw = false;
            try {
                ::operator delete(::operator new(size));
            } catch (const std::bad_alloc&) {
                threw = true;
            }
            return threw ? std::chrono::duration<double>(Clock::now() - from).count() : -1.0;
        };
        const double first = refused(), second = refused();
        check(first >= 0 && first < 10, "the first refusal comes in the end");
        check(second >= 0 && second < 1, "the next one doesn't wait");
        char text[256] = "";
        describe_memory(text, sizeof text);
        check(text[0] != 0, "a report says how much memory there is");
    }
    // The first stop has it to itself; the same thread again is told that it is inside its own.
    check(!begin_stop(), "the first stop goes on");
    check(begin_stop(), "a stop inside a stop is told so");
    if (failures) return 1;
    std::puts("report_test: ok");
    return 0;
}
