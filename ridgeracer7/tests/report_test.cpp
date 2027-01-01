// How the runtime stops and what it asks for again (qilin/rt/report.hpp, thread.hpp): one report at a time, memory and
// threads the system refuses for a moment.
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <system_error>
#include <thread>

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
