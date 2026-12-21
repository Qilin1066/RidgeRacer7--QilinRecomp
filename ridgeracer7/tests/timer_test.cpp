#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#include "events.hpp"
#include "kernel.hpp"
#include "renderer.hpp"

namespace {
std::array<uint8_t, 256> memory{};
std::atomic<uint64_t> now{10000};
constexpr uint32_t id_out = 8, info = 16;
uint32_t output_start = 0;
uint64_t output_size = 0;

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
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) {
    output_start = address;
    output_size = bytes;
}
RendererGuestWrite::~RendererGuestWrite() = default;
}

int main() {
    check(call(128, {UINT32_MAX, 32, 10, 2}).r[3] == rr7::kEfault &&
          call(128, {id_out, UINT32_MAX - 5, 10, 2}).r[3] == rr7::kEfault &&
          call(134, {UINT32_MAX - 1, 1, 0}).r[3] == rr7::kEfault,
          "event constructors reject guest spans crossing the address limit");
    check(call(70, {UINT32_MAX}).r[3] == rr7::kEfault && call(70, {id_out}).r[3] == 0, "create validates destination");
    check(output_start == id_out && output_size == 4, "the timer ID is written under the renderer guard");
    const uint32_t timer = rr7::load32(id_out), queue = rr7::make_event_queue(2);
    memory.fill(0xcc);
    check(call(72, {timer, info}).r[3] == 0 && integer(info, 8) == 0 && integer(info + 8, 8) == 0 &&
          integer(info + 16, 8) == 0 && memory[info + 24] == 0xcc, "stopped information layout");
    check(output_start == info && output_size == 24, "the complete timer status is written under the renderer guard");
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
    now = 20000;
    check(call(73, {timer, 0, 100}).r[3] == 0, "start the catch-up timer");
    now = 20202;
    check(call(72, {timer, info}).r[3] == 0 && call(72, {timer, info}).r[3] == 0 && integer(info, 8) == 20300,
          "two polls advance through both due periods");
    check(call(130, {queue, 0, 10000}).r[7] == 20100 && call(130, {queue, 0, 10000}).r[7] == 20200,
          "catch-up delivers both due periods in order when they fit");

    check(rr7::send_event(queue, {1, 0, 0, 9}) == 0 && rr7::send_event(queue, {1, 0, 0, 10}) == 0,
          "fill the timer queue");
    now = 1'000'000'000'220ull;
    check(call(72, {timer, info}).r[3] == 0 && integer(info, 8) == 1'000'000'000'300ull,
          "a full queue skips overdue periods while preserving the timer phase");
    check(call(130, {queue, 0, 10000}).r[7] == 9 && call(130, {queue, 0, 10000}).r[7] == 10,
          "full-queue catch-up preserves events already buffered");
    now = 1'000'000'000'300ull;
    check(call(72, {timer, info}).r[3] == 0 && call(130, {queue, 0, 10000}).r[7] == now,
          "the next scheduled event arrives after the queue drains");

    check(call(134, {id_out, 1, 0x4521}).r[3] == 0, "create an event port");
    const uint32_t port = rr7::load32(id_out);
    check(call(136, {port, queue}).r[3] == 0 && call(135, {port}).r[3] == rr7::kEisconn,
          "a live queue keeps its port connected");
    rr7::destroy_event_queue(queue);
    check(call(137, {port}).r[3] == rr7::kEnotconn && call(138, {port, 1, 2, 3}).r[3] == rr7::kEnotconn,
          "a destroyed queue no longer counts as a connected port");
    const uint32_t new_queue = rr7::make_event_queue(1);
    check(call(136, {port, new_queue}).r[3] == 0 && call(138, {port, 1, 2, 3}).r[3] == 0 &&
          call(130, {new_queue, 0, 10000}).r[4] == 0x4521, "a port can reconnect and send after queue destruction");
    rr7::destroy_event_queue(new_queue);
    check(call(135, {port}).r[3] == 0, "destroying the queue permits port destruction");
    check(!rr7::event_queue_exists(queue) && call(76, {timer}).r[3] == rr7::kEnotconn && call(71, {timer}).r[3] == 0,
          "destroying an event queue unblocks timer cleanup");
}
