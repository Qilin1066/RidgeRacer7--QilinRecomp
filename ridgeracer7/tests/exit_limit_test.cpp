// The limit over the program's end (exit_limit.hpp).
//   hang   a last step that never ends: the process ends in time, with its code, and says so
//   stop   the same while a stop is being reported: its report (its box) is left to end the process
//   files  the same while a file of the player's is being written: that one is finished first
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

#include "exit_limit.hpp"
#include "qilin/host/writes_under_way.hpp"
#include "qilin/rt/report.hpp"

int main(int argc, char** argv) {
    using namespace std::chrono_literals;
    const std::string_view name = argc > 1 ? argv[1] : "";
    if (name == "files") {
        qilin::host::write_posted();
        std::thread([] {
            const qilin::host::WriteRunning running;
            std::this_thread::sleep_for(1500ms);
            std::fputs("the save is whole\n", stderr);
            std::fflush(stderr);
        }).detach();
    } else if (name == "stop") {
        std::thread([] {
            (void)qilin::rt::begin_stop();
            std::this_thread::sleep_for(3s);
            std::fputs("the stop was told whole\n", stderr);
            std::fflush(stderr);
            std::_Exit(70);
        }).detach();
    } else if (name != "hang") {
        return 2;
    }
    rr7::end_within(1000ms, 0);
    rr7::end_within(1ms, 3);  // (the first counts)
    std::this_thread::sleep_for(60s);
    std::fputs("exit_limit_test: the process didn't end\n", stderr);
    return 1;
}
