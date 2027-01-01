// A test program run once more with its stderr in a pipe.
#pragma once

#include <chrono>
#include <string>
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

// This program once more, `mode` and `log` its arguments, its stderr a pipe: read (into `heard`) or never; `pause_ms`: 256 bytes
// at a time, with that pause after each. Its exit code, or -1 if it is still there after 30 s (it is ended then).
inline int run_piped(const char* self, const char* mode, const std::string& log, std::string* heard, int pause_ms = 0) {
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
        for (DWORD n = 0; heard && ReadFile(in, part, pause_ms ? 256 : sizeof part, &n, nullptr) && n;) {
            heard->append(part, n);
            if (pause_ms) std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms));
        }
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
        for (ssize_t n = 0; heard && (n = read(ends[0], part, pause_ms ? 256 : sizeof part)) > 0;) {
            heard->append(part, static_cast<size_t>(n));
            if (pause_ms) std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms));
        }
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
