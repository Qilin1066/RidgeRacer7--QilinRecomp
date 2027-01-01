// A stop's report where the log itself is in trouble: stderr's thread gone, a slow reader, a fault in the thread that holds one of
// the log's own locks, no memory. (With report.cpp's own insides: nothing outside it can bring these about.)
#include "../../runtime/src/report.cpp"

#include "piped.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>

namespace {
std::atomic<bool> g_no_memory{false};
}
void* operator new(std::size_t size) {
    if (!g_no_memory)
        if (void* const p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {
using Clock = std::chrono::steady_clock;
int failures = 0;
void check(bool ok, const char* mode, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s: %s\n", mode, what);
    ++failures;
}
constexpr int kLines = 12;

[[noreturn]] void child(const std::string& mode, const char* log_name) {
    using namespace qilin::rt;
    if (mode == "gone") echo().started = true, echo().thread = true;  // (said to be there, and never at it)
    set_build("The test", "1.0");
    set_log_file(std::fopen(log_name, "w"), log_name);
    for (int i = 0; i < (mode == "slow" ? 2000 : 3); ++i) log("before %d: as long as a line of the game's log often is, or a little longer than that", i);
    const auto from = Clock::now();
    if (mode == "held-queue" || mode == "held-echo") {
        flush_queue();
        std::mutex& mutex = mode == "held-echo" ? echo().mutex : queue().mutex;
        mutex.lock();  // (and the same thread "faults")
        for (int i = 0; i < kLines; ++i) crash_line("crash line %d.", i);
    } else if (mode == "no-memory") {
        flush_log();
        g_no_memory = true;
        fatal("the reason %d", 7);
    } else {
        for (int i = 0; i < kLines; ++i) crash_line("crash line %d.", i);
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - from).count();
    std::printf("%s: %d lines in %.2f s\n", mode.c_str(), kLines, seconds);
    std::fflush(stdout);
    std::_Exit(seconds < (mode == "slow" ? 4.5 : mode == "gone" ? 1.5 : 4.0) ? 0 : 5);
}
bool in_order(const std::string& text) {
    size_t at = 0;
    for (int i = 0; i < kLines; ++i) {
        at = text.find("crash line " + std::to_string(i) + ".", at);
        if (at == std::string::npos) return false;
    }
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 2) child(argv[1], argv[2]);
    const auto log = std::filesystem::temp_directory_path() / ("qilin_report_stop_test-" + std::to_string(Clock::now().time_since_epoch().count()) + ".log");
    for (const char* mode : {"gone", "slow", "held-queue", "held-echo", "no-memory"}) {
        const std::string is = mode;
        std::string heard;
        const int code = run_piped(argv[0], mode, log.string(), &heard, is == "slow" ? 40 : 0);
        std::ifstream file(log, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(file), {}};
        file.close();
        std::error_code gone;
        std::filesystem::remove(log, gone);
        std::printf("%s: exit code %d, %zu bytes of log, %zu heard\n", mode, code, text.size(), heard.size());
        if (is == "no-memory") {
            check(code == 70, mode, "the stop ends the program");
            check(text.find("stopped: the reason 7") != text.npos && heard.find("stopped: the reason 7") != heard.npos, mode, "the reason, with what goes into it");
            continue;
        }
        check(code == 0, mode, code == 5 ? "the report takes too long" : "the report comes to its end");
        check(in_order(text), mode, "every line is in the log file");
        check(text.find("before 2:") < text.find("crash line 0."), mode, "after what was said before");
        if (is != "slow") check(in_order(heard), mode, "and on stderr");
    }
    if (failures) return 1;
    std::puts("report_stop_test: ok");
    return 0;
}
