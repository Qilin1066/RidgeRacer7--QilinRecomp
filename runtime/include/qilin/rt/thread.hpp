// Threads the system refuses. std::thread throws then (too many of them, or no memory for a stack: for a moment, while
// another program takes it all), and nothing caught it: the game ended with "an exception nobody caught".
#pragma once

#include <chrono>
#include <system_error>
#include <thread>
#include <utility>

#include "qilin/rt/report.hpp"

namespace qilin::rt {

// A thread the game can't go on without: asked for again for two seconds, then the stop says which and why.
template <class Make>
auto needed_thread(const char* what, Make make) {
    for (int tries = 0;; ++tries) {
        try {
            return make();
        } catch (const std::system_error& e) {
            if (tries == 20)
                fatal("the system gives the game no thread for %s (%s): close other programs and start the game again", what, e.what());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
// One it can do without: false, and said in the log, if the system gives none.
template <class Start>
bool wanted_thread(const char* what, Start start) {
    try {
        start();
        return true;
    } catch (const std::system_error& e) {
        log("the system gives the game no thread for %s (%s): it goes on without", what, e.what());
        return false;
    }
}

}  // namespace qilin::rt
