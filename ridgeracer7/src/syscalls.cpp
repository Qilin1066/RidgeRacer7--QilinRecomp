// The system calls this runtime provides, by number (the names are
// syscall_names.cpp's). As with the imports: one for each the game makes,
// added as the game reaches it; any other stops the game and names itself.
#include <array>

#include "machine.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

// (The console's numbers end below 1024. Every call the game made was looked for in the seven files' tables, one entry
// after another.)
using ByNumber = std::array<void (*)(Cpu&), 1024>;
ByNumber gather() {
    ByNumber calls{};
    for (const std::span<const NativeSystemCall> table : {memory_system_calls(), thread_system_calls(), sync_system_calls(), tty_system_calls(), event_system_calls(), timer_system_calls(), spu_system_calls(), seldom_system_calls()})
        for (const NativeSystemCall& call : table) {
            if (call.number >= calls.size() || calls[call.number]) qilin::rt::fatal("system call %u is provided twice, or is no system call's number", call.number);
            calls[call.number] = call.handler;
        }
    return calls;
}

}  // namespace

void (*find_native_system_call(uint32_t number))(Cpu&) {
    static const ByNumber calls = gather();
    return number < calls.size() ? calls[number] : nullptr;
}

}  // namespace rr7
