#include "exit_limit.hpp"

#include <atomic>
#include <cstdlib>
#include <thread>

#include "qilin/host/writes_under_way.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rr7 {

void end_within(std::chrono::milliseconds limit, int code, std::chrono::milliseconds for_files) {
    static std::atomic<bool> begun{false};
    if (begun.exchange(true)) return;
    qilin::rt::wanted_thread("the limit on the program's end", [&] {
        std::thread([=] {
            std::this_thread::sleep_for(limit);
            const bool files = qilin::host::settle_writes(for_files);
            // (A stop being reported, its box perhaps before the player: waited for as a second thread's stop is, which then ends
            // the process itself.)
            (void)qilin::rt::begin_stop();
            // (crash_line: it waits neither for the log's thread nor for a line being written.)
            qilin::rt::crash_line("the end took longer than %lld s (a graphics driver that no longer answers?): ended anyway%s", static_cast<long long>(limit.count() / 1000),
                                  files ? "" : "; a file was still being written");
            qilin::rt::crash_line("the process ended with code %d", code);
#if defined(_WIN32)
            // (_Exit has each library told that the program ends: the driver's would wait for its own threads once more.)
            TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
            std::_Exit(code);
        }).detach();
    });
}

}  // namespace rr7
