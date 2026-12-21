// cellUsbd: USB devices a game drives itself (this game: steering wheels,
// through a driver of its own that it registers).
//
// What is here is a USB bus with nothing plugged in: the library starts,
// and tracks the game's registered drivers until shutdown. Driver probes
// are called only on attachment, so this bus does not invoke them.
#include "kernel.hpp"

#include <compare>
#include <new>
#include <set>
#include <unordered_set>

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
        // The extra unregister call supplies only the operations address. On the empty bus,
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

constexpr NativeImport kImports[] = {
    {"cellUsbd", "cellUsbdInit", cellUsbdInit},
    {"cellUsbd", "cellUsbdEnd", cellUsbdEnd},
    {"cellUsbd", "cellUsbdRegisterLdd", register_driver<false>},
    {"cellUsbd", "cellUsbdRegisterExtraLdd", register_driver<true>},
    {"cellUsbd", "cellUsbdUnregisterLdd", unregister_driver<false>},
    {"cellUsbd", "cellUsbdUnregisterExtraLdd", unregister_driver<true>},
};

}  // namespace

std::span<const NativeImport> usbd_imports() { return kImports; }

}  // namespace rr7
