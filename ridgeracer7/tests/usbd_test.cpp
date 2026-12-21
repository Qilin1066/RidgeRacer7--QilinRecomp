#include "machine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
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
}  // namespace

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
}
