#include "trace.hpp"

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <thread>

namespace rr7 {
std::string import_name(uint32_t index) { return "import " + std::to_string(index); }
}

namespace trace = rr7::trace;
namespace fs = std::filesystem;

int main(int argc, char**) {
    trace::start();
    if (argc > 1) return 0;  // With an invalid environment, start exits with a diagnostic.

    const auto previous = fs::current_path();
    const auto scratch = fs::temp_directory_path() / ("rr7_trace_" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(scratch)) return 1;
    fs::current_path(scratch);
    fs::create_directory("trace.bin");  // First publication must fail without consuming the trace.

    constexpr uint64_t first = (uint64_t{1} << 32) | 1;
    constexpr uint64_t last = first + 1;
    trace::at_flip(first);
    const bool started = trace::on();
    if (started) {
        trace::at_flip(last);
        trace::note(trace::Kind::Part, trace::kPartDraws, 42);
        // (std::thread, not std::jthread: macOS's libc++ has no jthread for the 10.15 target.)
        std::array<std::thread, 4> producers;
        for (auto& producer : producers) {
            producer = std::thread([] {
                while (trace::on()) trace::note(trace::Kind::Label, 0x12345678, 0xabcdef);
            });
        }
        while (trace::g_buffer.next.load() <= trace::g_buffer.capacity) std::this_thread::yield();
        trace::finish_flip(last);
        for (auto& producer : producers) producer.join();
    }
    const bool first_failed_safely = fs::is_directory("trace.bin");
    fs::remove("trace.bin");
    std::thread second([] { trace::write(); });
    trace::write();  // One caller waits until the successful publication is complete.
    second.join();

    bool complete = false;
    {
        std::ifstream in("trace.bin", std::ios::binary);
        std::array<char, 8> magic{};
        uint32_t version = 0, names = 0;
        uint64_t count = 0, lost = 0;
        const auto read = [&in](auto& value) {
            return static_cast<bool>(in.read(reinterpret_cast<char*>(&value), sizeof value));
        };
        if (in.read(magic.data(), magic.size()) && std::string_view(magic.data(), magic.size()) == "RR7TRACE" &&
            read(version) && read(names) && read(count) && read(lost) &&
            version == 1 && names == 0 && count == trace::g_buffer.capacity && count != 0 && lost > 0) {
            trace::Event event{};
            complete = read(event) && event.kind == trace::Kind::Flip && event.key == 1 && event.arg == 1 &&
                       read(event) && event.kind == trace::Kind::Flip && event.key == 1 && event.arg == 2 &&
                       read(event) && event.kind == trace::Kind::Part && event.key == trace::kPartDraws && event.arg == 42;
            for (uint64_t i = 3; complete && i < count; ++i)
                complete = read(event) && event.kind == trace::Kind::Label && event.key == 0x12345678 && event.arg == 0xabcdef;
            complete = complete && in.peek() == std::char_traits<char>::eof();
        }
    }
    const bool stopped = !trace::on();
    fs::current_path(previous);
    fs::remove_all(scratch);
    if (started && stopped && first_failed_safely && complete) return 0;
    std::fprintf(stderr, "trace: started %d, stopped %d, first failure preserved %d, complete %d\n",
                 started, stopped, first_failed_safely, complete);
    return 1;
}
