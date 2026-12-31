#include "kernel.hpp"
#include "renderer.hpp"
#include "usb_wheel.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <iostream>
#include <string_view>
#include <thread>

namespace {
constexpr uint64_t not_initialized = 0x80110001, already_initialized = 0x80110002,
                   invalid_param = 0x80110004, already_registered = 0x80110006, not_found = 0x80110009;
constexpr uint32_t driver = 0x70000, second_driver = 0x70004;
constexpr std::string_view init = "cellUsbdInit", end = "cellUsbdEnd",
                           add = "cellUsbdRegisterLdd", extra = "cellUsbdRegisterExtraLdd",
                           remove_ldd = "cellUsbdUnregisterLdd", remove_extra = "cellUsbdUnregisterExtraLdd";

// The game's side, stood in for: its memory, and its functions by their descriptors' addresses.
std::array<uint8_t, 0x100000> memory{};
std::map<uint32_t, std::function<uint64_t(rr7::Cpu&)>> functions;
std::atomic<bool> pad_hidden{false};

uint64_t usb(std::string_view name, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0, uint64_t e = 0) {
    for (const auto& item : rr7::usbd_imports()) {
        if (name != item.name) continue;
        rr7::Cpu cpu{};
        cpu.r[3] = a, cpu.r[4] = b, cpu.r[5] = c, cpu.r[6] = d, cpu.r[7] = e;
        item.handler(cpu);
        return cpu.r[3];
    }
    std::cerr << "Missing USB import " << name << '\n';
    std::exit(1);
}

uint64_t call(std::string_view name, uint32_t operations = 0, uint16_t vendor = 0, uint16_t product = 0) {
    for (const auto& item : rr7::usbd_imports()) {
        if (name != item.name) continue;
        rr7::Cpu cpu{};
        cpu.r[3] = operations;
        cpu.r[4] = vendor;
        cpu.r[5] = product;
        item.handler(cpu);
        return cpu.r[3];
    }
    std::cerr << "Missing USB import " << name << '\n';
    std::exit(1);
}

void expect(bool passed, const char* scenario) {
    if (passed) return;
    std::cerr << scenario << '\n';
    std::exit(1);
}

bool soon(const std::function<bool()>& what) {
    for (int i = 0; i < 500; ++i) {
        if (what()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// The wheel plugged in, driven as the game's own library does, and unplugged.
void steering_wheel() {
    constexpr uint32_t operations = 0x1000, probe = 0x2000, attach = 0x2010, detach = 0x2020, configured = 0x2030, came = 0x2040, sent = 0x2050;
    constexpr uint32_t location = 0x3000, input = 0x3100, output = 0x3200, request = 0x3300;
    const auto at = [](uint32_t address) { return uint32_t{memory[address]}; };
    std::atomic<uint32_t> probes{0}, reports{0}, writes{0}, detached{0}, device{0}, in_pipe{0}, out_pipe{0}, wrong{0};
    std::mutex mutex;
    std::array<uint8_t, 11> last{};
    rr7::store32(operations + 4, probe), rr7::store32(operations + 8, attach), rr7::store32(operations + 12, detach);
    const auto need = [&](bool passed) { if (!passed) ++wrong; };
    functions[probe] = [&](rr7::Cpu& c) -> uint64_t {
        ++probes;
        const auto d = static_cast<uint32_t>(usb("cellUsbdScanStaticDescriptor", c.r[3], 0, 1));
        need(d && at(d) == 18 && at(d + 8) == 0x6d && at(d + 9) == 0x04 && at(d + 10) == 0x99 && at(d + 11) == 0xc2);
        return 0;
    };
    functions[attach] = [&](rr7::Cpu& c) -> uint64_t {
        const uint64_t dev = c.r[3];
        device = static_cast<uint32_t>(dev);
        const uint64_t configuration = usb("cellUsbdScanStaticDescriptor", dev, 0, 2);
        const uint64_t interface = usb("cellUsbdScanStaticDescriptor", dev, configuration, 4);
        need(configuration && at(static_cast<uint32_t>(configuration) + 8) != 50 && interface && at(static_cast<uint32_t>(interface) + 4) == 2);
        uint64_t endpoint = interface;
        for (int i = 0; i < 2; ++i) {
            endpoint = usb("cellUsbdScanStaticDescriptor", dev, endpoint, 5);
            need(endpoint && (at(static_cast<uint32_t>(endpoint) + 3) & 3) == 3);
            const auto pipe = static_cast<uint32_t>(usb("cellUsbdOpenPipe", dev, endpoint));
            (at(static_cast<uint32_t>(endpoint) + 2) & 0x80 ? in_pipe : out_pipe) = pipe;
        }
        need(usb("cellUsbdScanStaticDescriptor", dev, endpoint, 5) == 0);
        need(in_pipe && out_pipe && in_pipe != out_pipe);
        need(usb("cellUsbdSetPrivateData", dev, 0x1234) == 0 && usb("cellUsbdGetPrivateData", dev) == 0x1234);
        need(usb("cellUsbdGetDeviceLocation", dev, location) == 0);
        need(usb("cellUsbdControlTransfer", usb("cellUsbdOpenPipe", dev, 0), request, 0, configured, 77) == 0);
        return 0;
    };
    functions[configured] = [&](rr7::Cpu& c) -> uint64_t {
        need(c.r[3] == 0 && c.r[5] == 77);
        need(usb("cellUsbdInterruptTransfer", in_pipe, input, 16, came, 5) == 0);
        return 0;
    };
    functions[came] = [&](rr7::Cpu& c) -> uint64_t {
        need(c.r[3] == 0 && c.r[4] == 11 && c.r[5] == 5);
        {
            const std::lock_guard lock(mutex);
            std::copy_n(memory.begin() + input, last.size(), last.begin());
        }
        ++reports;
        need(usb("cellUsbdInterruptTransfer", in_pipe, input, 16, came, 5) == 0);
        return 0;
    };
    functions[sent] = [&](rr7::Cpu& c) -> uint64_t { need(c.r[3] == 0 && c.r[4] == 8 && c.r[5] == 9); ++writes; return 0; };
    functions[detach] = [&](rr7::Cpu& c) -> uint64_t { need(c.r[3] == device); ++detached; return 0; };

    expect(call(init) == 0 && call(extra, operations, 0x046d, 0xc294) == 0 && call(extra, operations, 0x046d, 0xc299) == 0, "The game's wheel driver");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    expect(probes == 0 && !rr7::wheel_read() && !pad_hidden, "No wheel: the driver is not called, and the controller stays");
    rr7::set_wheel(true);
    expect(soon([&] { return reports >= 5; }) && wrong == 0 && probes == 1, "A wheel plugged in is taken and read, again and again");
    expect(rr7::wheel_read() && pad_hidden, "The game reads the wheel in the controller's place");
    rr7::set_wheel_state({0x10, 0x40, 1.0f, 1.0f, 0.0f});
    expect(soon([&] { const std::lock_guard lock(mutex); return last == std::array<uint8_t, 11>{0x10, 0, 0, 0xfc, 0xff, 0, 255, 255, 0, 0, 0}; }),
           "What the player does reaches the game");
    constexpr uint8_t push[8] = {0x11, 0x08, 0xff, 0x80};
    std::copy(std::begin(push), std::end(push), memory.begin() + output);
    expect(usb("cellUsbdInterruptTransfer", out_pipe, output, 8, sent, 9) == 0 && soon([&] { return writes == 1; }) &&
           rr7::wheel_forces().push == -1.0f, "What the game sends to the motor is read");
    const uint32_t first = device;
    rr7::set_wheel(false);
    expect(soon([&] { return detached == 1 && !pad_hidden; }) && !rr7::wheel_read() && rr7::wheel_forces() == qilin::host::WheelForces{} &&
           usb("cellUsbdInterruptTransfer", in_pipe, input, 16, came, 5) != 0, "Unplugged: told once, no force left, the controller back");
    reports = 0;
    rr7::set_wheel(true);
    expect(soon([&] { return reports >= 2; }) && device != first && wrong == 0, "Plugged in again");
    expect(call(end) == 0 && !pad_hidden && !rr7::wheel_read(), "The library's end takes the wheel with it");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // (a call under way ends)
    rr7::set_wheel(false);
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t address) {
    return uint32_t{memory.at(address)} << 24 | uint32_t{memory.at(address + 1)} << 16 | uint32_t{memory.at(address + 2)} << 8 | memory.at(address + 3);
}
void store32(uint32_t address, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) memory.at(address + i) = static_cast<uint8_t>(value >> (24 - 8 * i));
}
uint32_t allocate(uint32_t, uint32_t) { return 0x4000; }
void become_guest_thread(Cpu&, uint32_t, int32_t) {}
void call_descriptor(Cpu& c, uint32_t descriptor) { c.r[3] = functions.at(descriptor)(c); }
void hide_pad(bool hidden) { pad_hidden = hidden; }
RendererGuestWrite::RendererGuestWrite(uint32_t, uint64_t) {}
RendererGuestWrite::~RendererGuestWrite() {}
}  // namespace rr7
namespace qilin::rt {
void log(const char* format, ...) {
    va_list list;
    va_start(list, format);
    std::vfprintf(stderr, format, list);
    va_end(list);
    std::fputc('\n', stderr);
}
void fatal(const char* format, ...) {
    std::fprintf(stderr, "%s\n", format);
    std::exit(1);
}
}  // namespace qilin::rt

int main() {
    expect(call(add, driver) == not_initialized && call(remove_ldd, driver) == not_initialized &&
           call(end) == not_initialized, "Exposing an uninitialized bus");
    expect(call(init) == 0 && call(init) == already_initialized, "USB initialization errors");
    expect(call(add) == invalid_param && call(remove_ldd, driver + 1) == invalid_param, "Invalid driver address");
    expect(call(extra, driver, 0x046d, 0xc293) == 0 && call(extra, driver, 0x046d, 0xc294) == 0,
           "Two USB products can share one driver operations table");
    expect(call(extra, driver, 0x046d, 0xc293) == already_registered && call(extra, driver, 0x1234, 0xc293) == 0,
           "An extra driver is unique by operations, vendor and product");
    expect(call(add, driver) == 0 && call(extra, second_driver, 0x046d, 0xc293) == 0, "Ordinary drivers and other operations tables register independently");
    expect(call(remove_extra, driver) == 0 && call(remove_extra, driver) == 0 && call(remove_extra, driver) == 0 &&
           call(remove_extra, driver) == not_found && call(remove_ldd, driver) == 0 && call(remove_extra, second_driver) == 0,
           "Each unregister call removes one matching registration and preserves other drivers");
    expect(call(add, driver) == 0 && call(extra, driver, 0x046d, 0xc294) == 0 && call(end) == 0 && call(init) == 0 &&
           call(remove_ldd, driver) == not_found && call(remove_extra, driver) == not_found, "Shutdown discards both kinds of driver registration");

    std::array<uint64_t, 8> results{};
    // (A counter and std::thread, not std::barrier and std::jthread: neither is there for macOS 10.15.)
    std::atomic<size_t> waiting{results.size()};
    std::array<std::thread, results.size()> threads;
    for (size_t i = 0; i < threads.size(); ++i) {
        threads[i] = std::thread([&, i] {
            --waiting;
            while (waiting.load()) std::this_thread::yield();
            results[i] = call(extra, driver);
        });
    }
    for (auto& thread : threads) thread.join();
    expect(std::ranges::count(results, 0u) == 1 &&
           std::ranges::count(results, already_registered) == static_cast<std::ptrdiff_t>(results.size() - 1),
           "Concurrent registration has one winner");
    expect(call(remove_extra, driver) == 0 && call(end) == 0, "Tear down the test session");
    steering_wheel();
    std::fflush(nullptr);
    std::_Exit(0);  // (the bus's thread waits on, as it does while the game runs)
}
