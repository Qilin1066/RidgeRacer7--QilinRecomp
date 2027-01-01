#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#include "kernel.hpp"
#include "renderer.hpp"
#include "usb_wheel.hpp"

namespace {
std::array<uint8_t, 2048> memory{};
uint64_t now = 0;
uint32_t write_start = 0;
uint64_t write_bytes = 0;
constexpr uint32_t packet = 32, info = 200, capability = 1000;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

uint64_t call(std::string_view name, std::initializer_list<uint64_t> args = {}) {
    rr7::Cpu cpu;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    for (const auto& import : rr7::pad_imports()) if (name == import.name) {
        import.handler(cpu);
        return cpu.r[3];
    }
    check(false, "missing pad import");
    return 0;
}

uint32_t get32(uint32_t address) {
    uint32_t value = 0;
    for (uint32_t i = 0; i < 4; ++i) value = (value << 8) | memory.at(address + i);
    return value;
}

uint16_t button(uint32_t index) {
    const uint32_t address = packet + 4 + index * 2;
    return static_cast<uint16_t>((uint16_t{memory.at(address)} << 8) | memory.at(address + 1));
}
}

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint64_t system_time() { return now; }
void store32(uint32_t address, uint32_t value) {
    check(write_bytes && address >= write_start && uint64_t{address} + 4 <= write_start + write_bytes,
          "controller results must be written under the renderer's guest write guard");
    for (uint32_t i = 0; i < 4; ++i) memory.at(address + i) = static_cast<uint8_t>(value >> (24 - i * 8));
}
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) {
    check(!write_bytes, "controller writes must not overlap guards");
    write_start = address;
    write_bytes = bytes;
}
RendererGuestWrite::~RendererGuestWrite() { write_bytes = 0; }
}

int main() {
    constexpr auto init = "cellPadInit", end = "cellPadEnd", data = "cellPadGetData", info2 = "cellPadGetInfo2";
    constexpr auto set = "cellPadSetPortSetting", press = "cellPadSetPressMode", sensor = "cellPadSetSensorMode";
    check(call(data, {0, packet}) == 0x80121104 && call(init, {127}) == 0, "initialization");
    check(call(info2, {info}) == 0 && get32(info) == 7 && get32(info + 4) == 1 && get32(info + 12) == 3 &&
          get32(info + 68) == 7, "new-format max, assignment and capabilities");
    check(call(info2, {info}) == 0 && get32(info + 12) == 1, "assignment change consumed");
    memory.fill(0xcc);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info) == 127 && get32(info + 4) == 1 &&
          memory[info + 12] == 5 && memory[info + 647] == 0 && memory[info + 648] == 0xcc, "legacy info bounds and vendor ID");
    check(call("cellPadGetCapabilityInfo", {0, capability}) == 0 && get32(capability) == 7 &&
          get32(capability + 124) == 0 && memory[capability + 128] == 0xcc, "capability information bounds");
    check(call(data, {127, packet}) == 0x80121102 && call(data, {125, packet}) == 0x80121107 &&
          call(data, {0, UINT32_MAX}) == 0x80121102, "bad address, invalid port and absent device");
    rr7::PadState state;
    state.digital2 = 0x40;
    state.left_x = 199;
    state.pressure[6] = 65;
    rr7::set_pad_state(state);
    check(call(data, {0, packet}) == 0 && get32(packet) == 8 && button(1) == 0x74 && button(3) == 0x40 &&
          button(6) == 199 && button(14) == 0 && button(24) == 0xcccc, "default packet header, data and reserved tail");
    check(call(data, {0, packet}) == 0 && get32(packet) == 0 && button(6) == 199, "unchanged level writes only the length");
    check(call("cellPadClearBuf", {0}) == 0 && call(data, {0, packet}) == 0 && get32(packet) == 8, "clear forces a fresh state");
    check(call(press, {0, 2}) == 0x80121102 && call(sensor, {0, 2}) == 0x80121102 &&
          call(press, {1, 1}) == 0x80121108 && call(sensor, {7, 1}) == 0, "legacy mode errors");
    check(call(press, {0, 1}) == 0 && call(data, {0, packet}) == 0 &&
          get32(packet) == 20 && button(1) == 0x7a && button(14) == 65, "pressure mode");
    state.pressure[6] = 255;
    rr7::set_pad_state(state);
    check(call(data, {0, packet}) == 0 && get32(packet) == 20 && button(14) == 255, "pressure-only input change");
    check(call(set, {1, 2}) == 0 && call(set, {0, 4}) == 0 && call(info2, {info}) == 0 &&
          get32(info + 40) == 4 && get32(info + 44) == 2, "port settings reflected in info");
    check(call(data, {0, packet}) == 0 && get32(packet) == 24 && button(1) == 0x7c &&
          button(14) == 0 && button(20) == 512, "sensor mode independent of pressure");
    now = 9999;
    check(call(data, {0, packet}) == 0 && get32(packet) == 0, "sensor polling interval");
    now = 10000;
    check(call("cellPadGetDataExtra", {0, capability, packet}) == 0 && get32(capability) == 0 &&
          get32(packet) == 24 && button(24) == 0 && button(25) == 0, "sensor refresh and standard extra fields");
    // A button pressed and let go between two reads: reported once, then let go.
    state.digital1 = 0x0010;
    rr7::set_pad_state(state);
    state.digital1 = 0;
    rr7::set_pad_state(state);
    check(call(data, {0, packet}) == 0 && get32(packet) == 24 && (button(2) & 0x0010), "a tap between reads is reported");
    check(call(data, {0, packet}) == 0 && get32(packet) == 24 && !(button(2) & 0x0010), "and let go at the next read");
    // While the player's controls are a steering wheel's, no controller is listed; then it is back.
    rr7::hide_pad(true);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 0 && memory[info + 520] == 0, "no controller beside the wheel");
    check(call(info2, {info}) == 0 && get32(info + 4) == 0 && !(get32(info + 12) & 1), "nor in the new format");
    check(call(data, {0, packet}) == 0x80121107, "nor read");
    state.digital1 = 0x0008;
    rr7::set_pad_state(state);
    state.digital1 = 0;
    rr7::set_pad_state(state);
    rr7::hide_pad(false);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 1 && memory[info + 520] == 1, "the controller back");
    check(call(data, {0, packet}) == 0 && !(button(2) & 0x0008), "START pressed on the wheel isn't pressed again on it");
    check(call(end) == 0 && call(init, {1}) == 0 && call(data, {0, packet}) == 0 && get32(packet) == 8,
          "reinitialization resets port settings");
    check(call(data, {1, packet}) == 0x80121107, "permitted port range is distinct from configured max");
    // A test run that plays for two: the second controller is there from its first state on, with buttons of its own.
    check(call(end) == 0 && call(init, {7}) == 0, "seven allowed");
    rr7::PadState second;
    second.digital2 = 0x20;
    rr7::set_second_pad(&second);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 2 && memory[info + 520] == 1 && memory[info + 521] == 1, "two controllers");
    check(call(info2, {info}) == 0 && get32(info + 4) == 2 && (get32(info + 12) & 1) && (get32(info + 16) & 1) && !(get32(info + 20) & 1), "and in the new format");
    check(call(data, {1, packet}) == 0 && get32(packet) == 8 && button(3) == 0x20 && call(data, {0, packet}) == 0 && button(3) == 0x40, "each its own buttons");
    // The second player's controller has settings of its own.
    check(call(press, {1, 1}) == 0 && call(data, {1, packet}) == 0 && get32(packet) == 20 && call("cellPadClearBuf", {0}) == 0 &&
          call(data, {0, packet}) == 0 && get32(packet) == 8, "each its own settings");
    // Unplugged: gone from the list, nothing read; back with nothing it held.
    rr7::set_second_pad(nullptr);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 1 && memory[info + 520] == 1 && memory[info + 521] == 0, "the second unplugged");
    check(call(data, {1, packet}) == 0x80121107 && call(data, {0, packet}) == 0, "its port has no device, the first player's goes on");
    second.digital2 = 0;
    rr7::set_second_pad(&second);
    check(call("cellPadGetInfo", {info}) == 0 && memory[info + 521] == 1 && call(data, {1, packet}) == 0 && get32(packet) && button(3) == 0,
          "connected again, with nothing it held before");
    // The first player at a steering wheel: the second player's controller is the first port's (the game counts the wheels first).
    second.digital2 = 0x80;
    rr7::set_second_pad(&second);
    rr7::hide_pad(true);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 1 && memory[info + 520] == 1 && memory[info + 521] == 0, "one controller beside the wheel");
    check(call(data, {0, packet}) == 0 && button(3) == 0x80 && call(data, {1, packet}) == 0x80121107, "and it is the second player's");
    rr7::set_second_pad(nullptr);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 0 && call(data, {0, packet}) == 0x80121107, "none with theirs unplugged");
    rr7::hide_pad(false);
    check(call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 1 && call(data, {0, packet}) == 0 && button(3) == 0x40, "the wheel gone: the first player's");
    // A game that takes one controller is shown one.
    rr7::set_second_pad(&second);
    check(call(end) == 0 && call(init, {1}) == 0 && call("cellPadGetInfo", {info}) == 0 && get32(info + 4) == 1 && memory[info + 521] == 0,
          "no more controllers than were asked for");
}
