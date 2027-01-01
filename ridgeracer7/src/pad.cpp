// sys_io's controller functions (cellPad...).
//
// The player's controller (the window's gamepad, or the keyboard: main.cpp
// reads them) is the console's first controller, a DualShock 3 (Sony's
// vendor and product ids: *a stated choice*). The second player's, while
// they have one (set_second_pad), is the next port; every other port has
// none. The game asks for two controllers and looks at two ports.
//
// The data's layout is the SDK's, and agrees with the game's own reading of
// it: a length in halfwords (8 for the buttons and sticks, 20 with the
// buttons' pressure, 24 with the motion sensors), then the halfwords:
// [2] and [3] the buttons, [4] to [7] the right and left sticks (0 to 255,
// 128 the middle, y down), [8] to [19] the pressures.
#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

#include "kernel.hpp"
#include "renderer.hpp"
#include "usb_wheel.hpp"

namespace rr7 {

namespace {

// The library's errors (the SDK's CELL_PAD_ERROR_...).
constexpr uint64_t kInvalidParameter = 0x80121102u, kAlreadyInitialised = 0x80121103u, kUninitialised = 0x80121104u,
                   kNoDevice = 0x80121107u, kUnsupportedGamepad = 0x80121108u;
constexpr uint32_t kMostPads = 127;  // the size of the tables in CellPadInfo
constexpr uint32_t kPorts = 7;
constexpr uint32_t kPress = 1u << 1, kSensor = 1u << 2;
constexpr uint32_t kCapability = 1u | kPress | kSensor;
constexpr uint32_t kPadDataSize = 4 + 2 * 64;
constexpr uint16_t kVendorSony = 0x054c, kProductDualShock3 = 0x0268;

std::mutex g_mutex;
uint32_t g_max_connect = 0;
std::array<uint32_t, kPorts> g_settings;
bool g_changed_assignment = false;
bool g_hidden = false;  // the first player's controls are a steering wheel's (usbd.cpp): theirs isn't listed
bool g_second = false;  // the second player has a controller
struct Pad {
    bool report_again = false;
    PadState state;
    // The buttons pressed since the game last read them (g_mutex): a press and release between two of its reads (the
    // window's loop runs two to four times a read at 120 to 240 Hz) is reported once, where it was never seen.
    uint16_t tapped1 = 0, tapped2 = 0;
    std::array<uint16_t, 24> last_report{};
    uint64_t last_sensor_time = 0;
};
std::array<Pad, 2> g_pad;  // the players'

// The controllers listed, and the player whose a port's is. (Where the first player has the wheel, the second one's is the first
// port's: the game counts the wheels, then the ports, and takes the first two as its players'.)
uint32_t pads_listed() { return (g_hidden ? 0u : 1u) + (g_second ? 1u : 0u); }
Pad& pad_at(uint32_t port) { return g_pad[g_hidden ? 1 : port]; }

bool output_span(uint32_t address, uint32_t size) {
    return address != 0 && uint64_t{address} + size <= (uint64_t{1} << 32);
}

// cellPadInit(the most controllers the game will use)
void cellPadInit(Cpu& c) {
    const uint32_t max_connect = static_cast<uint32_t>(c.r[3]);
    const std::lock_guard lock(g_mutex);
    if (g_max_connect) {
        c.r[3] = kAlreadyInitialised;
        return;
    }
    if (max_connect == 0 || max_connect > kMostPads) {
        c.r[3] = kInvalidParameter;
        return;
    }
    g_max_connect = max_connect;
    g_settings.fill(0);
    g_changed_assignment = true;
    for (Pad& pad : g_pad) pad.report_again = true;
    c.r[3] = kOk;
}

// cellPadEnd()
void cellPadEnd(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_max_connect) {
        c.r[3] = kUninitialised;
        return;
    }
    g_max_connect = 0;
    c.r[3] = kOk;
}

// cellPadGetInfo(CellPadInfo* info): how many may connect, how many are, the system's flags, then tables of vendor
// ids, product ids and statuses (1: connected) for 127 ports.
void cellPadGetInfo(Cpu& c) {
    const uint32_t info = static_cast<uint32_t>(c.r[3]);
    const std::lock_guard lock(g_mutex);
    if (!g_max_connect) {
        c.r[3] = kUninitialised;
        return;
    }
    constexpr uint32_t size = (12 + 5 * kMostPads + 3) & ~3u;
    if (!output_span(info, size)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const RendererGuestWrite write(info, size);
    std::memset(guest_memory() + info, 0, size);
    store32(info, g_max_connect);
    g_changed_assignment = false;
    c.r[3] = kOk;
    const uint32_t pads = std::min(pads_listed(), g_max_connect);
    store32(info + 4, pads);
    const uint32_t vendors = info + 12, products = vendors + 2 * kMostPads, statuses = products + 2 * kMostPads;
    for (uint32_t port = 0; port < pads; ++port) {
        uint8_t *const vendor = guest_memory() + vendors + 2 * port, *const product = guest_memory() + products + 2 * port;
        vendor[0] = kVendorSony >> 8, vendor[1] = kVendorSony & 0xff;
        product[0] = kProductDualShock3 >> 8, product[1] = kProductDualShock3 & 0xff;
        guest_memory()[statuses + port] = 1;
    }
}

void cellPadGetInfo2(Cpu& c) {
    const auto info = static_cast<uint32_t>(c.r[3]);
    const std::lock_guard lock(g_mutex);
    constexpr uint32_t stride = 4 * kPorts;
    constexpr uint32_t size = 12 + 4 * stride;
    if (!g_max_connect || !output_span(info, size)) {
        c.r[3] = g_max_connect ? kInvalidParameter : kUninitialised;
        return;
    }
    const RendererGuestWrite write(info, size);
    std::memset(guest_memory() + info, 0, size);
    const uint32_t ports = std::min(kPorts, g_max_connect);
    store32(info, ports);
    const uint32_t pads = std::min(pads_listed(), ports);
    store32(info + 4, pads);
    for (uint32_t port = 0; port < std::max(pads, 1u); ++port) store32(info + 12 + 4 * port, (g_changed_assignment ? 2u : 0u) | (port < pads ? 1u : 0u));
    for (uint32_t port = 0; port < ports; ++port) store32(info + 12 + stride + 4 * port, g_settings[port]);
    for (uint32_t port = 0; port < std::max(pads, 1u); ++port) store32(info + 12 + 2 * stride + 4 * port, kCapability);
    g_changed_assignment = false;
    c.r[3] = kOk;
}

// Whether a port is a connected one; otherwise its error.
bool valid_port(Cpu& c, uint32_t port, bool arguments_valid = true) {
    if (!g_max_connect) {
        c.r[3] = kUninitialised;
        return false;
    }
    if (port >= kMostPads || !arguments_valid) {
        c.r[3] = kInvalidParameter;
        return false;
    }
    return true;
}

bool connected(Cpu& c, uint32_t port, bool arguments_valid = true) {
    if (!valid_port(c, port, arguments_valid)) return false;
    if (port >= pads_listed()) {
        c.r[3] = kNoDevice;
        return false;
    }
    return true;
}

void cellPadGetCapabilityInfo(Cpu& c) {
    const auto port = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    constexpr uint32_t size = 32 * 4;
    if (!connected(c, port, output_span(out, size))) return;
    const RendererGuestWrite write(out, size);
    std::memset(guest_memory() + out, 0, size);
    store32(out, kCapability);
    c.r[3] = kOk;
}

void pad_report(uint32_t port, uint32_t data) {
    Pad& pad = pad_at(port);
    const uint32_t settings = g_settings[port];
    const bool sensor = (settings & kSensor) != 0;
    const uint32_t length = sensor ? 24 : (settings & kPress) ? 20 : 8;
    std::array<uint16_t, 24> button{};
    button[1] = static_cast<uint16_t>(0x70u | (length / 2));
    button[2] = static_cast<uint16_t>(pad.state.digital1 | pad.tapped1);
    button[3] = static_cast<uint16_t>(pad.state.digital2 | pad.tapped2);
    pad.tapped1 = pad.tapped2 = 0;
    button[4] = pad.state.right_x;
    button[5] = pad.state.right_y;
    button[6] = pad.state.left_x;
    button[7] = pad.state.left_y;
    if (settings & kPress) std::ranges::copy(pad.state.pressure, button.begin() + 8);
    if (sensor) {
        button[20] = 512;
        button[21] = 399;
        button[22] = 512;
        button[23] = 512;
    }
    const uint64_t now = sensor ? system_time() : 0;
    if (!pad.report_again && button == pad.last_report && (!sensor || now - pad.last_sensor_time < 10000)) {
        const RendererGuestWrite write(data, 4);
        store32(data, 0);
        return;
    }
    pad.report_again = false;
    pad.last_report = button;
    pad.last_sensor_time = now;
    const uint32_t fields = sensor ? 24 : 20;
    const RendererGuestWrite write(data, 4 + 2 * fields);
    store32(data, length);
    auto* const output = guest_memory() + data + 4;
    for (uint32_t i = 0; i < fields; ++i) {
        output[2 * i] = static_cast<uint8_t>(button[i] >> 8);
        output[2 * i + 1] = static_cast<uint8_t>(button[i]);
    }
}

// cellPadGetData(port, CellPadData* data)
void cellPadGetData(Cpu& c) {
    const uint32_t port = static_cast<uint32_t>(c.r[3]), data = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (!connected(c, port, output_span(data, kPadDataSize))) return;
    pad_report(port, data);
    c.r[3] = kOk;
}

void cellPadGetDataExtra(Cpu& c) {
    const uint32_t port = static_cast<uint32_t>(c.r[3]), device = static_cast<uint32_t>(c.r[4]), data = static_cast<uint32_t>(c.r[5]);
    const std::lock_guard lock(g_mutex);
    if (!connected(c, port, output_span(data, kPadDataSize) && (!device || output_span(device, 4)))) return;
    pad_report(port, data);
    if (device) {
        const RendererGuestWrite write(device, 4);
        store32(device, 0);
    }
    const uint32_t extra = data + 4 + 2 * 24;
    const RendererGuestWrite write(extra, 4);
    store32(extra, 0);
    c.r[3] = kOk;
}

// The next successful read reports the current state after a clear.
void cellPadClearBuf(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto port = static_cast<uint32_t>(c.r[3]);
    if (!connected(c, port)) return;
    Pad& pad = pad_at(port);
    pad.report_again = true;
    pad.tapped1 = pad.tapped2 = 0;  // (the presses held for the next read go with the buffer)
    c.r[3] = kOk;
}

void set_port_setting(uint32_t port, uint32_t mode) {
    if (port < pads_listed() && g_settings[port] != mode) pad_at(port).report_again = true;
    g_settings[port] = mode;
}

void cellPadSetPortSetting(Cpu& c) {
    const auto port = static_cast<uint32_t>(c.r[3]), setting = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (!valid_port(c, port)) return;
    if (port < kPorts) set_port_setting(port, setting & (kPress | kSensor));
    c.r[3] = kOk;
}

void set_mode(Cpu& c, uint32_t flag) {
    const auto port = static_cast<uint32_t>(c.r[3]), mode = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (!valid_port(c, port, mode <= 1)) return;
    const uint32_t listed = std::max(pads_listed(), 1u);
    if (port < listed) set_port_setting(port, mode ? g_settings[port] | flag : g_settings[port] & ~flag);
    c.r[3] = port >= listed && port < kPorts ? kUnsupportedGamepad : kOk;
}

// cellPadSetPressMode(port, mode), cellPadSetSensorMode(port, mode): the buttons' pressures, the motion sensors, on or off.
void cellPadSetPressMode(Cpu& c) { set_mode(c, kPress); }
void cellPadSetSensorMode(Cpu& c) { set_mode(c, kSensor); }
// cellPadInfoPressMode(port), cellPadInfoSensorMode(port): whether the controller has them (a DualShock 3 has both).
void cellPadInfoPressMode(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (connected(c, static_cast<uint32_t>(c.r[3]))) c.r[3] = 1;
}
void cellPadInfoSensorMode(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (connected(c, static_cast<uint32_t>(c.r[3]))) c.r[3] = 1;
}

constexpr NativeImport kImports[] = {
    {"sys_io", "cellPadInit", cellPadInit},
    {"sys_io", "cellPadEnd", cellPadEnd},
    {"sys_io", "cellPadGetInfo", cellPadGetInfo},
    {"sys_io", "cellPadGetInfo2", cellPadGetInfo2},
    {"sys_io", "cellPadGetCapabilityInfo", cellPadGetCapabilityInfo},
    {"sys_io", "cellPadGetData", cellPadGetData},
    {"sys_io", "cellPadGetDataExtra", cellPadGetDataExtra},
    {"sys_io", "cellPadClearBuf", cellPadClearBuf},
    {"sys_io", "cellPadSetPressMode", cellPadSetPressMode},
    {"sys_io", "cellPadSetSensorMode", cellPadSetSensorMode},
    {"sys_io", "cellPadSetPortSetting", cellPadSetPortSetting},
    {"sys_io", "cellPadInfoPressMode", cellPadInfoPressMode},
    {"sys_io", "cellPadInfoSensorMode", cellPadInfoSensorMode},
};

}  // namespace

namespace {
void set_state(Pad& pad, const PadState& state) {
    pad.tapped1 = static_cast<uint16_t>(pad.tapped1 | (state.digital1 & ~pad.state.digital1));
    pad.tapped2 = static_cast<uint16_t>(pad.tapped2 | (state.digital2 & ~pad.state.digital2));
    pad.state = state;
}
}  // namespace

void set_pad_state(const PadState& state) {
    const std::lock_guard lock(g_mutex);
    set_state(g_pad[0], state);
}

void set_second_pad(const PadState* state) {
    const std::lock_guard lock(g_mutex);
    if (g_second != (state != nullptr)) {
        g_second = state != nullptr;
        g_changed_assignment = true;
        g_pad[1] = {};  // (nothing it held as it went is held as it comes back)
        g_pad[1].report_again = true;
    }
    if (state) set_state(g_pad[1], *state);
}

void hide_pad(bool hidden) {
    const std::lock_guard lock(g_mutex);
    if (g_hidden == hidden) return;
    g_hidden = hidden;
    g_changed_assignment = true;
    for (Pad& pad : g_pad) {
        pad.tapped1 = pad.tapped2 = 0;  // (what was pressed on the wheel meanwhile isn't pressed again, all at once, as it goes)
        pad.report_again = true;
    }
}

std::span<const NativeImport> pad_imports() { return kImports; }

}  // namespace rr7
