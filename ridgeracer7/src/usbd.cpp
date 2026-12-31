// cellUsbd: USB devices a game drives itself (this game: steering wheels,
// through a driver of its own that it registers).
//
// The bus is empty until the player has a steering wheel that can be given
// forces (usb_wheel.hpp). A Logitech G25 is then plugged in: one the game's
// driver knows, with pedals and forces. Its reports are what the player's
// own wheel, controllers and keys do, and what the game sends to its motor
// is read (logitech_force.hpp) for the host to play on the player's wheel.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <compare>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <new>
#include <set>
#include <span>
#include <unordered_set>
#include <vector>

#include "guest_thread.hpp"
#include "kernel.hpp"
#include "logitech_force.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"
#include "usb_wheel.hpp"

namespace rr7 {

namespace {

// The library's errors (the SDK's CELL_USBD_ERROR_...).
constexpr uint64_t kNotInitialised = 0x80110001u, kAlreadyInitialised = 0x80110002u,
                   kNoMemory = 0x80110003u, kInvalidParam = 0x80110004u,
                   kAlreadyRegistered = 0x80110006u, kDriverNotFound = 0x80110009u;

std::mutex g_mutex;
bool g_initialised = false;
std::unordered_set<uint32_t> g_drivers;
struct ExtraDriver {
    uint32_t operations;
    uint16_t vendor, product;
    auto operator<=>(const ExtraDriver&) const = default;
};
std::set<ExtraDriver> g_extra_drivers;

// ---- The steering wheel on the bus ----

constexpr uint16_t kLogitech = 0x046d, kG25 = 0xc299;
constexpr uint8_t kDevice = 1, kConfiguration = 2, kInterface = 4, kEndpoint = 5;  // descriptors' kinds
constexpr uint8_t kIn = 0x81, kOut = 0x02;                                         // the two endpoints
constexpr uint32_t kControlPipe = 1, kInPipe = 2, kOutPipe = 3;
constexpr auto kReportEvery = std::chrono::milliseconds(8);

// Its descriptors, one after the other. (The driver takes a wheel whose configuration asks for other than 100 mA and
// whose interface has no name.)
constexpr uint8_t kDescriptors[] = {
    18, kDevice, 0x00, 0x02, 0, 0, 0, 8, kLogitech & 0xff, kLogitech >> 8, kG25 & 0xff, kG25 >> 8, 0x22, 0x12, 0, 0, 0, 1,
    9, kConfiguration, 41, 0, 1, 1, 0, 0x80, 40,
    9, kInterface, 0, 0, 2, 3, 0, 0, 0,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, 0, 0,
    7, kEndpoint, kIn, 3, 16, 0, 2,
    7, kEndpoint, kOut, 3, 8, 0, 2,
};

struct Transfer {
    uint32_t callback, argument, count;
};
struct Wheel {
    bool wanted = false;     // the host's: a wheel is there to plug in
    uint32_t device = 0;     // its number on the bus while plugged in; each time another
    uint32_t operations = 0; // the driver that took it
    bool refused = false;    // no driver took it: not offered again until it is plugged in again, or another registers
    uint32_t data = 0;       // the driver's own (cellUsbdSetPrivateData)
    std::deque<Transfer> done;
    std::deque<Transfer> reads;  // count: the room in the buffer
    std::deque<uint32_t> read_buffers;
    std::chrono::steady_clock::time_point next_report;
    bool read = false;       // the game reads its reports
    bool forced = false;     // it has sent a force (said once)
    unsigned odd = 0;        // commands not understood, said so far
    LogitechForces forces;
    WheelState state;
};
Wheel g_wheel;
uint32_t g_next_device = 1;
uint32_t g_descriptors = 0;  // kDescriptors in the game's memory
bool g_worker = false;
std::condition_variable g_wake;

// A development aid: RR7_WHEEL=1 plugs the wheel in with none connected, and logs each command the game sends it.
bool wheel_asked() {
    static const bool asked = [] {
        const char* const v = std::getenv("RR7_WHEEL");
        return v && std::strcmp(v, "1") == 0;
    }();
    return asked;
}

// Under g_mutex: the wheel gone from the bus, with all that was under way.
void unplugged() {
    const WheelState state = g_wheel.state;
    const bool wanted = g_wheel.wanted;
    g_wheel = {};
    g_wheel.state = state;
    g_wheel.wanted = wanted;
    hide_pad(false);
}

uint32_t operation(uint32_t operations, uint32_t which) { return load32(operations + 4 * which); }

// The wheel offered to the game's drivers, until one takes it. The lock is let go for each call.
void plug_in(Cpu& cpu, std::unique_lock<std::mutex>& lock) {
    std::vector<uint32_t> tables;
    for (const ExtraDriver& d : g_extra_drivers)
        if (d.vendor == kLogitech && d.product == kG25) tables.push_back(d.operations);
    tables.insert(tables.end(), g_drivers.begin(), g_drivers.end());
    if (!g_descriptors) {
        g_descriptors = allocate(sizeof kDescriptors, 16);
        const RendererGuestWrite write(g_descriptors, sizeof kDescriptors);
        std::memcpy(guest_memory() + g_descriptors, kDescriptors, sizeof kDescriptors);
    }
    const uint32_t device = g_wheel.device = g_next_device++;
    for (const uint32_t operations : tables) {
        const auto call = [&](uint32_t which) {
            lock.unlock();
            const uint32_t function = operation(operations, which);
            cpu.r[3] = device;
            if (function) call_descriptor(cpu, function);
            const bool taken = function && static_cast<int32_t>(cpu.r[3]) == 0;
            lock.lock();
            return taken && g_initialised && g_wheel.device == device;
        };
        g_wheel.operations = operations;
        if (call(1) && call(2)) {
            qilin::rt::log("steering wheel: plugged in to the game, as a Logitech G25");
            return;
        }
        if (g_wheel.device != device) return;
    }
    qilin::rt::log("steering wheel: none of the game's %zu drivers took it", tables.size());
    unplugged();
    g_wheel.refused = true;
}

void unplug(Cpu& cpu, std::unique_lock<std::mutex>& lock) {
    const uint32_t device = g_wheel.device, operations = g_wheel.operations;
    lock.unlock();
    if (const uint32_t function = operation(operations, 3)) {
        cpu.r[3] = device;
        call_descriptor(cpu, function);
    }
    lock.lock();
    if (g_wheel.device != device) return;
    unplugged();
    qilin::rt::log("steering wheel: unplugged from the game");
}

// The bus's thread: plugs the wheel in and out, and ends the transfers.
void bus_thread() {
    Cpu cpu;
    become_guest_thread(cpu, 0x10000, 0);
    std::unique_lock lock(g_mutex);
    for (;;) {
        const bool on = g_initialised && (g_wheel.wanted || wheel_asked());
        if (g_wheel.device && !on) {
            unplug(cpu, lock);
            continue;
        }
        if (!g_wheel.device && on && !g_wheel.refused && (!g_extra_drivers.empty() || !g_drivers.empty())) {
            plug_in(cpu, lock);
            continue;
        }
        Transfer ended{};
        if (!g_wheel.done.empty()) {
            ended = g_wheel.done.front();
            g_wheel.done.pop_front();
        } else if (!g_wheel.reads.empty()) {
            const auto now = std::chrono::steady_clock::now();
            if (now < g_wheel.next_report) {
                g_wake.wait_until(lock, g_wheel.next_report);
                continue;
            }
            g_wheel.next_report = now + kReportEvery;
            ended = g_wheel.reads.front();
            const uint32_t buffer = g_wheel.read_buffers.front();
            g_wheel.reads.pop_front(), g_wheel.read_buffers.pop_front();
            const auto report = g25_report(g_wheel.state);
            ended.count = std::min(ended.count, static_cast<uint32_t>(report.size()));
            const RendererGuestWrite write(buffer, ended.count);
            std::memcpy(guest_memory() + buffer, report.data(), ended.count);
        } else {
            g_wake.wait(lock);
            continue;
        }
        if (!ended.callback) continue;
        lock.unlock();
        cpu.r[3] = 0;
        cpu.r[4] = ended.count;
        cpu.r[5] = ended.argument;
        call_descriptor(cpu, ended.callback);
        lock.lock();
    }
}

// Under g_mutex, once the game has a driver registered and there is a wheel for it.
void start_bus() {
    if (g_worker || !(g_wheel.wanted || wheel_asked())) return;
    g_worker = true;
    GuestThread(bus_thread).detach();
}

// cellUsbdInit()
void cellUsbdInit(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (g_initialised) {
        c.r[3] = kAlreadyInitialised;
        return;
    }
    g_initialised = true;
    c.r[3] = kOk;
}

void cellUsbdEnd(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInitialised;
        return;
    }
    g_drivers.clear();
    g_extra_drivers.clear();
    g_initialised = false;
    unplugged();  // (its driver is gone with the library: nothing more is told)
    g_wake.notify_all();
    c.r[3] = kOk;
}

// Extra registrations can reuse the same operations table for several USB products.
template <bool Extra>
void register_driver(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInitialised;
        return;
    }
    const auto driver = static_cast<uint32_t>(c.r[3]);
    if (driver == 0 || driver % alignof(uint32_t) != 0) {
        c.r[3] = kInvalidParam;
        return;
    }
    try {
        if constexpr (Extra) {
            const ExtraDriver match{driver, static_cast<uint16_t>(c.r[4]), static_cast<uint16_t>(c.r[5])};
            c.r[3] = g_extra_drivers.insert(match).second ? kOk : kAlreadyRegistered;
        } else {
            c.r[3] = g_drivers.insert(driver).second ? kOk : kAlreadyRegistered;
        }
    } catch (const std::bad_alloc&) {
        c.r[3] = kNoMemory;
        return;
    }
    if (c.r[3] == kOk) {
        g_wheel.refused = false;
        start_bus();
        g_wake.notify_all();
    }
}

template <bool Extra>
void unregister_driver(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInitialised;
        return;
    }
    const auto driver = static_cast<uint32_t>(c.r[3]);
    if (driver == 0 || driver % alignof(uint32_t) != 0) {
        c.r[3] = kInvalidParam;
        return;
    }
    if constexpr (Extra) {
        // The extra unregister call supplies only the operations address. So
        // remove one entry for it so each successful registration has a matching teardown.
        const auto found = g_extra_drivers.lower_bound({driver, 0, 0});
        if (found == g_extra_drivers.end() || found->operations != driver) {
            c.r[3] = kDriverNotFound;
            return;
        }
        g_extra_drivers.erase(found);
        c.r[3] = kOk;
    } else {
        c.r[3] = g_drivers.erase(driver) != 0 ? kOk : kDriverNotFound;
    }
}

// Whether a device number is the wheel's, under g_mutex; otherwise its error.
bool wheel_is(Cpu& c, uint64_t device) {
    if (!g_initialised) c.r[3] = kNotInitialised;
    else if (!g_wheel.device || static_cast<uint32_t>(device) != g_wheel.device) c.r[3] = kInvalidParam;
    else return true;
    return false;
}

// cellUsbdScanStaticDescriptor(device, after, kind): the next descriptor of that kind (0: any) after that one, or from
// the first if none is given; 0 if there is no other.
void cellUsbdScanStaticDescriptor(Cpu& c) {
    const auto after = static_cast<uint32_t>(c.r[4]);
    const auto kind = static_cast<uint8_t>(c.r[5]);
    const std::lock_guard lock(g_mutex);
    const bool there = wheel_is(c, c.r[3]);
    c.r[3] = 0;
    if (!there) return;
    size_t at = 0;
    if (after) {
        if (after < g_descriptors || after - g_descriptors >= sizeof kDescriptors) return;
        at = after - g_descriptors;
        at += kDescriptors[at] ? kDescriptors[at] : sizeof kDescriptors;
    }
    for (; at + 1 < sizeof kDescriptors && kDescriptors[at]; at += kDescriptors[at])
        if (!kind || kDescriptors[at + 1] == kind) {
            c.r[3] = g_descriptors + static_cast<uint32_t>(at);
            return;
        }
}

// cellUsbdOpenPipe(device, endpoint descriptor, or 0 for the control pipe)
void cellUsbdOpenPipe(Cpu& c) {
    const auto endpoint = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (!wheel_is(c, c.r[3])) return;
    if (!endpoint) {
        c.r[3] = kControlPipe;
        return;
    }
    const uint32_t at = endpoint - g_descriptors;
    if (endpoint < g_descriptors || at + 2 >= sizeof kDescriptors || kDescriptors[at + 1] != kEndpoint) c.r[3] = kInvalidParam;
    else c.r[3] = kDescriptors[at + 2] == kIn ? kInPipe : kOutPipe;
}

bool pipe_is_open(Cpu& c, uint64_t pipe) {
    if (!g_initialised) c.r[3] = kNotInitialised;
    else if (!g_wheel.device || static_cast<uint32_t>(pipe) - kControlPipe > kOutPipe - kControlPipe) c.r[3] = kInvalidParam;
    else return true;
    return false;
}

void cellUsbdClosePipe(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!pipe_is_open(c, c.r[3])) return;
    if (static_cast<uint32_t>(c.r[3]) == kInPipe) {
        g_wheel.reads.clear(), g_wheel.read_buffers.clear();
        g_wheel.read = false;
        hide_pad(false);
    }
    c.r[3] = kOk;
}

// cellUsbdControlTransfer(pipe, request, buffer, done, its argument): the wheel takes every request, and has nothing to say.
void cellUsbdControlTransfer(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!pipe_is_open(c, c.r[3])) return;
    g_wheel.done.push_back({static_cast<uint32_t>(c.r[6]), static_cast<uint32_t>(c.r[7]), 0});
    g_wake.notify_all();
    c.r[3] = kOk;
}

// A command to the wheel's motor. Under g_mutex.
void force_command(std::span<const uint8_t> bytes) {
    const bool known = g_wheel.forces.command(bytes);
    if (wheel_asked() || (!known && g_wheel.odd < 8)) {
        char text[3 * 8 + 1]{};
        for (size_t i = 0; i < std::min<size_t>(bytes.size(), 8); ++i) std::snprintf(text + 3 * i, 4, " %02x", bytes[i]);
        qilin::rt::log("steering wheel: the game sends%s%s", text, known ? "" : ", which isn't understood");
        if (!known) ++g_wheel.odd;
    }
    if (!g_wheel.forced && g_wheel.forces.forces().any()) {
        g_wheel.forced = true;
        qilin::rt::log("steering wheel: the game's first force");
    }
}

// cellUsbdInterruptTransfer(pipe, buffer, size, done, its argument)
void cellUsbdInterruptTransfer(Cpu& c) {
    const auto pipe = static_cast<uint32_t>(c.r[3]), buffer = static_cast<uint32_t>(c.r[4]), size = static_cast<uint32_t>(c.r[5]);
    const auto callback = static_cast<uint32_t>(c.r[6]), argument = static_cast<uint32_t>(c.r[7]);
    const std::lock_guard lock(g_mutex);
    if (!pipe_is_open(c, pipe)) return;
    if (pipe == kControlPipe || !buffer || !size || uint64_t{buffer} + size > uint64_t{1} << 32) {
        c.r[3] = kInvalidParam;
        return;
    }
    if (pipe == kInPipe) {
        g_wheel.reads.push_back({callback, argument, size});
        g_wheel.read_buffers.push_back(buffer);
        if (!g_wheel.read) {
            g_wheel.read = true;
            hide_pad(true);  // (the player's controls are the wheel's now: the pad would be a second player's)
            qilin::rt::log("steering wheel: the game reads it");
        }
    } else {
        force_command({guest_memory() + buffer, std::min(size, 8u)});
        g_wheel.done.push_back({callback, argument, size});
    }
    g_wake.notify_all();
    c.r[3] = kOk;
}

void cellUsbdSetPrivateData(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!wheel_is(c, c.r[3])) return;
    g_wheel.data = static_cast<uint32_t>(c.r[4]);
    c.r[3] = kOk;
}

void cellUsbdGetPrivateData(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    c.r[3] = wheel_is(c, c.r[3]) ? g_wheel.data : 0;
}

// cellUsbdGetDeviceLocation(device, seven bytes): the ports it is behind, the first at the console itself.
void cellUsbdGetDeviceLocation(Cpu& c) {
    const auto out = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (!wheel_is(c, c.r[3])) return;
    if (!out || uint64_t{out} + 7 > uint64_t{1} << 32) {
        c.r[3] = kInvalidParam;
        return;
    }
    const RendererGuestWrite write(out, 7);
    std::memset(guest_memory() + out, 0, 7);
    guest_memory()[out] = 1;
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"cellUsbd", "cellUsbdInit", cellUsbdInit},
    {"cellUsbd", "cellUsbdEnd", cellUsbdEnd},
    {"cellUsbd", "cellUsbdRegisterLdd", register_driver<false>},
    {"cellUsbd", "cellUsbdRegisterExtraLdd", register_driver<true>},
    {"cellUsbd", "cellUsbdUnregisterLdd", unregister_driver<false>},
    {"cellUsbd", "cellUsbdUnregisterExtraLdd", unregister_driver<true>},
    {"cellUsbd", "cellUsbdScanStaticDescriptor", cellUsbdScanStaticDescriptor},
    {"cellUsbd", "cellUsbdOpenPipe", cellUsbdOpenPipe},
    {"cellUsbd", "cellUsbdClosePipe", cellUsbdClosePipe},
    {"cellUsbd", "cellUsbdControlTransfer", cellUsbdControlTransfer},
    {"cellUsbd", "cellUsbdInterruptTransfer", cellUsbdInterruptTransfer},
    {"cellUsbd", "cellUsbdSetPrivateData", cellUsbdSetPrivateData},
    {"cellUsbd", "cellUsbdGetPrivateData", cellUsbdGetPrivateData},
    {"cellUsbd", "cellUsbdGetDeviceLocation", cellUsbdGetDeviceLocation},
};

}  // namespace

std::span<const NativeImport> usbd_imports() { return kImports; }

std::array<uint8_t, 11> g25_report(const WheelState& s) {
    // The hat: 0 up, clockwise to 7 up and left; 8 let go.
    const unsigned d = s.digital1 >> 4 & 15u;  // up 1, right 2, down 4, left 8
    static constexpr uint8_t kHat[16] = {8, 0, 2, 1, 4, 8, 3, 8, 6, 7, 8, 8, 5, 8, 8, 8};
    // Its buttons, from the lowest bit, by the console's own.
    static constexpr struct {
        bool second;
        uint16_t bit;
    } kButtons[] = {{true, 0x40}, {true, 0x80}, {true, 0x20}, {true, 0x10}, {true, 0x08}, {true, 0x04},
                    {true, 0x02}, {true, 0x01}, {false, 0x01}, {false, 0x08}, {false, 0x04}, {false, 0x02}};
    unsigned buttons = 0;
    for (size_t i = 0; i < std::size(kButtons); ++i)
        if ((kButtons[i].second ? s.digital2 : s.digital1) & kButtons[i].bit) buttons |= 1u << i;
    const auto part = [](float v) { return std::isfinite(v) ? v : 0.0f; };
    const auto turn = static_cast<unsigned>(std::clamp(8192 + static_cast<int>(std::lround(std::clamp(part(s.steer), -1.0f, 1.0f) * 8192)), 0, 16383));
    const auto pedal = [&](float v) { return static_cast<uint8_t>(255 - std::lround(std::clamp(part(v), 0.0f, 1.0f) * 255)); };
    return {static_cast<uint8_t>((buttons & 15u) << 4 | kHat[d]), static_cast<uint8_t>(buttons >> 4), 0,  // (the gear lever in neutral)
            static_cast<uint8_t>((turn & 0x3fu) << 2), static_cast<uint8_t>(turn >> 6), pedal(s.gas), pedal(s.brake), 255, 0, 0, 0};
}

void set_wheel(bool plugged_in) {
    const std::lock_guard lock(g_mutex);
    if (g_wheel.wanted == plugged_in) return;
    g_wheel.wanted = plugged_in;
    g_wheel.refused = false;
    if (g_initialised && (!g_extra_drivers.empty() || !g_drivers.empty())) start_bus();
    g_wake.notify_all();
}

void set_wheel_state(const WheelState& state) {
    const std::lock_guard lock(g_mutex);
    g_wheel.state = state;
}

bool wheel_read() {
    const std::lock_guard lock(g_mutex);
    return g_wheel.read;
}

qilin::host::WheelForces wheel_forces() {
    const std::lock_guard lock(g_mutex);
    return g_wheel.forces.forces();
}

}  // namespace rr7
