#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#include "events.hpp"
#include "kernel.hpp"

namespace {
std::array<uint8_t, 256> memory{};
std::atomic<uint64_t> now{10000};
constexpr uint32_t id_out = 8, info = 16;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

uint64_t integer(uint32_t at, uint32_t width) {
    uint64_t result = 0;
    for (uint32_t i = 0; i < width; ++i) result = (result << 8) | memory.at(at + i);
    return result;
}

rr7::Cpu call(uint32_t number, std::initializer_list<uint64_t> args) {
    rr7::Cpu cpu;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    for (const auto table : {rr7::timer_system_calls(), rr7::event_system_calls()}) {
        for (const auto& entry : table) if (number == entry.number) {
            entry.handler(cpu);
            return cpu;
        }
    }
    check(false, "missing system call");
    return cpu;
}
}

namespace rr7 {
uint32_t current_thread() { return 1; }
uint64_t system_time() { return now; }
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t address) { return static_cast<uint32_t>(integer(address, 4)); }
uint64_t load64(uint32_t address) { return integer(address, 8); }
void store32(uint32_t address, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) memory.at(address + i) = static_cast<uint8_t>(value >> (24 - 8 * i));
}
void store64(uint32_t address, uint64_t value) {
    store32(address, static_cast<uint32_t>(value >> 32));
    store32(address + 4, static_cast<uint32_t>(value));
}
}

int main() {
    check(call(70, {UINT32_MAX}).r[3] == rr7::kEfault && call(70, {id_out}).r[3] == 0, "create validates destination");
    const uint32_t timer = rr7::load32(id_out), queue = rr7::make_event_queue(2);
    memory.fill(0xcc);
    check(call(72, {timer, info}).r[3] == 0 && integer(info, 8) == 0 && integer(info + 8, 8) == 0 &&
          integer(info + 16, 8) == 0 && memory[info + 24] == 0xcc, "stopped information layout");
    check(call(72, {timer, 0}).r[3] == rr7::kEfault && call(75, {timer, 0, 0, 1, 2}).r[3] == rr7::kEsrch &&
          call(73, {timer, 10001, 0}).r[3] == rr7::kEnotconn, "require a live queue and output");
    check(call(75, {timer, queue, 0x1234, 1, 2}).r[3] == 0 && call(71, {timer}).r[3] == rr7::kEisconn,
          "connected timer lifecycle");
    check(call(73, {timer, 10000, 0}).r[3] == rr7::kEtimedout && call(73, {timer, 0, 99}).r[3] == rr7::kEinval,
          "reject expired one-shot and too-short period");
    check(call(73, {timer, 0, 400}).r[3] == 0 && call(72, {timer, info}).r[3] == 0 &&
          integer(info, 8) == 10400 && integer(info + 8, 8) == 400 && integer(info + 16, 4) == 1, "relative periodic start");
    check(call(74, {timer}).r[3] == 0 && call(73, {timer, 10550, 400}).r[3] == 0 && call(72, {timer, info}).r[3] == 0 &&
          integer(info, 8) == 10950, "explicit periodic base");
    check(call(74, {timer}).r[3] == 0 && call(73, {timer, 9010, 400}).r[3] == 0 && call(72, {timer, info}).r[3] == 0 &&
          integer(info, 8) == 10210, "past periodic base aligns to the next phase");
    now = 10211;
    check(call(72, {timer, info}).r[3] == 0 && integer(info, 8) == 10610, "period advances after expiry");
    auto received = call(130, {queue, 0, 10000});
    check(received.r[3] == 0 && received.r[4] == 0x1234 && received.r[5] == 1 && received.r[6] == 2 &&
          received.r[7] == 10210, "timer delivery includes the planned expiry time");
    check(call(74, {timer}).r[3] == 0 && call(73, {timer, 10300, 0}).r[3] == 0, "arm a one-shot");
    now = 10300;
    check(call(73, {timer, 10400, 0}).r[3] == 0, "a completed one-shot can be restarted");
    check(call(130, {queue, 0, 10000}).r[7] == 10300, "restart preserves the completed expiration");
    check(call(74, {timer}).r[3] == 0 && call(73, {timer, UINT64_MAX - 20, 400}).r[3] == 0 &&
          call(72, {timer, info}).r[3] == 0 && integer(info, 8) == UINT64_MAX, "deadline addition saturates");
    now = UINT64_MAX;
    check(call(72, {timer, info}).r[3] == 0 && integer(info, 8) == 0 && call(130, {queue, 0, 10000}).r[7] == UINT64_MAX,
          "saturated timer terminates rather than wrap");
    rr7::destroy_event_queue(queue);
    check(!rr7::event_queue_exists(queue) && call(76, {timer}).r[3] == rr7::kEnotconn && call(71, {timer}).r[3] == 0,
          "destroying an event queue unblocks timer cleanup");
}
