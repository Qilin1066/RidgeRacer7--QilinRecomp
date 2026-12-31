// The network (sys_net, cellNetCtl), as a console with no network cable
// plugged in and no wireless set up: a state the real system has, and the
// honest one for a game whose servers closed long ago.
//
// The libraries expose the disconnected state and complete the connection
// dialog through the normal system utility callback queue.
#include <algorithm>
#include <array>
#include <mutex>
#include <optional>

#include "kernel.hpp"

namespace rr7 {

namespace {

// cellNetCtl's errors (the SDK's CELL_NET_CTL_ERROR_...).
constexpr uint64_t kNotInitialised = 0x80130101u, kNotTerminated = 0x80130102u, kHandlerMax = 0x80130103u,
                   kHandlerNotFound = 0x80130104u, kInvalidId = 0x80130105u, kInvalidCode = 0x80130106u,
                   kInvalidAddress = 0x80130107u, kNotConnected = 0x80130108u, kNotAvailable = 0x80130109u,
                   kInvalidType = 0x8013010au, kInvalidSize = 0x8013010bu;
constexpr uint32_t kDialogCancelled = 0x80130190u, kDialogAborted = 0x80130191u;
constexpr uint64_t kDialogLoaded = 0x0801, kDialogFinished = 0x0802, kDialogUnloaded = 0x0803;
constexpr uint32_t kDisconnected = 0, kEthernetAddress = 2, kFirstInfoCode = 1, kLastInfoCode = 26;

std::mutex g_mutex;
[[maybe_unused]] bool g_net = false;  // (set and cleared; nothing asks it yet)
bool g_netctl = false;
std::array<uint32_t, 4> g_handlers{};
std::optional<uint32_t> g_dialog_result;

bool netctl_ready(Cpu& c) {
    if (g_netctl) return true;
    c.r[3] = kNotInitialised;
    return false;
}

bool valid_span(Cpu& c, uint32_t address, uint32_t length) {
    if (address != 0 && uint64_t{address} + length <= (uint64_t{1} << 32)) return true;
    c.r[3] = kInvalidAddress;
    return false;
}

// sys_net_initialize_network_ex(sys_net_initialize_parameter_t* {memory, its size, flags}): the socket library starts.
void sys_net_initialize_network_ex(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    g_net = true;
    c.r[3] = 0;
}

// sys_net_finalize_network()
void sys_net_finalize_network(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    g_net = false;
    c.r[3] = 0;
}

// cellNetCtlInit(), cellNetCtlTerm(): the library that reports the connection's state.
void cellNetCtlInit(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (g_netctl) {
        c.r[3] = kNotTerminated;
        return;
    }
    g_netctl = true;
    c.r[3] = kOk;
}
void cellNetCtlTerm(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!netctl_ready(c)) return;
    g_handlers.fill({});
    g_dialog_result.reset();
    g_netctl = false;
    c.r[3] = kOk;
}

void cellNetCtlGetState(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t out = static_cast<uint32_t>(c.r[3]);
    if (!netctl_ready(c) || !valid_span(c, out, 4)) return;
    store32(out, kDisconnected);
    c.r[3] = kOk;
}

void cellNetCtlGetInfo(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t code = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[4]);
    if (!netctl_ready(c) || !valid_span(c, out, code == kEthernetAddress ? 8u : 1u)) return;
    if (code < kFirstInfoCode || code > kLastInfoCode) {
        c.r[3] = kInvalidCode;
        return;
    }
    if (code != kEthernetAddress) {
        c.r[3] = kNotConnected;
        return;
    }
    // A locally administered address for this virtual wired controller.
    store32(out, 0x02000000);
    store32(out + 4, 0x00010000);
    c.r[3] = kOk;
}

void cellNetCtlAddHandler(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t function = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[5]);
    if (!netctl_ready(c) || !valid_span(c, function, 8) || !valid_span(c, out, 4)) return;
    const auto slot = std::ranges::find(g_handlers, 0u);
    if (slot == g_handlers.end()) {
        c.r[3] = kHandlerMax;
        return;
    }
    *slot = function;
    store32(out, static_cast<uint32_t>(slot - g_handlers.begin()));
    c.r[3] = kOk;
}

void cellNetCtlDelHandler(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t id = static_cast<uint32_t>(c.r[3]);
    if (!netctl_ready(c)) return;
    if (id >= g_handlers.size()) {
        c.r[3] = kInvalidId;
        return;
    }
    if (!g_handlers[id]) {
        c.r[3] = kHandlerNotFound;
        return;
    }
    g_handlers[id] = {};
    c.r[3] = kOk;
}

void cellNetCtlGetNatInfo(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t out = static_cast<uint32_t>(c.r[3]);
    if (!netctl_ready(c) || !valid_span(c, out, 4)) return;
    const uint32_t size = load32(out);
    if (size != 16 && size != 20) {
        c.r[3] = kInvalidSize;
        return;
    }
    if (!valid_span(c, out, size)) return;
    // Offline, UPnP and STUN are unchecked, and there is no NAT mapping.
    for (uint32_t offset = 4; offset < size; offset += 4) store32(out + offset, 0);
    c.r[3] = kOk;
}

void cellNetCtlNetStartDialogLoadAsync(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t param = static_cast<uint32_t>(c.r[3]);
    if (!netctl_ready(c) || !valid_span(c, param, 12)) return;
    if (load32(param) != 12) {
        c.r[3] = kInvalidSize;
        return;
    }
    if (load32(param + 4) >= 2) {
        c.r[3] = kInvalidType;
        return;
    }
    if (g_dialog_result) {
        c.r[3] = kNotAvailable;
        return;
    }
    g_dialog_result = kDialogCancelled;
    system_event(kDialogLoaded, 0);
    system_event(kDialogFinished, 0);
    c.r[3] = kOk;
}

void cellNetCtlNetStartDialogAbortAsync(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!netctl_ready(c)) return;
    if (!g_dialog_result) {
        c.r[3] = kNotAvailable;
        return;
    }
    g_dialog_result = kDialogAborted;
    c.r[3] = kOk;
}

void cellNetCtlNetStartDialogUnloadAsync(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t result = static_cast<uint32_t>(c.r[3]);
    if (!netctl_ready(c) || !valid_span(c, result, 8)) return;
    if (load32(result) != 8) {
        c.r[3] = kInvalidSize;
        return;
    }
    if (!g_dialog_result) {
        c.r[3] = kNotAvailable;
        return;
    }
    store32(result + 4, *g_dialog_result);
    g_dialog_result.reset();
    system_event(kDialogUnloaded, 0);
    c.r[3] = kOk;
}

// socket, bind, sendto, recvfrom, socketclose: the network is down (the system's ENETDOWN, as a library's error: below 0).
void network_down(Cpu& c) { c.r[3] = 0xffffffff80010232u; }

constexpr NativeImport kImports[] = {
    {"sys_net", "socket", network_down},
    {"sys_net", "bind", network_down},
    {"sys_net", "sendto", network_down},
    {"sys_net", "recvfrom", network_down},
    {"sys_net", "socketclose", network_down},
    {"sys_net", "sys_net_initialize_network_ex", sys_net_initialize_network_ex},
    {"sys_net", "sys_net_finalize_network", sys_net_finalize_network},
    {"cellNetCtl", "cellNetCtlInit", cellNetCtlInit},
    {"cellNetCtl", "cellNetCtlTerm", cellNetCtlTerm},
    {"cellNetCtl", "cellNetCtlGetState", cellNetCtlGetState},
    {"cellNetCtl", "cellNetCtlGetInfo", cellNetCtlGetInfo},
    {"cellNetCtl", "cellNetCtlAddHandler", cellNetCtlAddHandler},
    {"cellNetCtl", "cellNetCtlDelHandler", cellNetCtlDelHandler},
    {"cellNetCtl", "cellNetCtlGetNatInfo", cellNetCtlGetNatInfo},
    {"cellNetCtl", "cellNetCtlNetStartDialogLoadAsync", cellNetCtlNetStartDialogLoadAsync},
    {"cellNetCtl", "cellNetCtlNetStartDialogAbortAsync", cellNetCtlNetStartDialogAbortAsync},
    {"cellNetCtl", "cellNetCtlNetStartDialogUnloadAsync", cellNetCtlNetStartDialogUnloadAsync},
};

}  // namespace

std::span<const NativeImport> net_imports() { return kImports; }

}  // namespace rr7
