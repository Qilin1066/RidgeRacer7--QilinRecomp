// The graphics driver, loaded while the window is made.
//
// The Vulkan loader's first call finds and loads the driver and every layer of the computer, some hundreds of
// milliseconds, and the start stood waiting for it with the window there and nothing in it. Now a thread has it done
// from before the window on, and the renderer finds it loaded. The instance made for that stays to the end of the run:
// with the last one gone the loader may let go of the driver again.
//
// Windows; elsewhere the driver is part of the program or of the system, and nothing is done. Without a loader or a
// driver nothing happens here either, and the renderer says what is missing. After the decision whether other
// programs' layers are left out (they are read here), and before the window. For one source file of the program, one
// that has the Vulkan headers, after its other headers (Windows' macros).
#pragma once

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// (Names like any others, which it takes for its own.)
#undef near
#undef far

#include <cstdint>
#include <new>
#include <system_error>
#include <thread>

namespace qilin::driver_ahead {

struct Worker {
    std::thread thread;
    bool begun = false;
    ~Worker() {  // (an end before the renderer: no thread is left inside the driver)
        if (thread.joinable()) thread.join();
    }
};
inline Worker& worker() {
    static Worker w;
    return w;
}

inline void load() {
    const HMODULE loader = LoadLibraryA("vulkan-1.dll");  // (as volk and SDL name it)
    const auto get = loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(loader, "vkGetInstanceProcAddr"))) : nullptr;
    const auto create = get ? reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance")) : nullptr;
    if (!create) return;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "qilin";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (create(&info, nullptr, &instance) != VK_SUCCESS) return;
    if (const auto devices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get(instance, "vkEnumeratePhysicalDevices"))) {
        uint32_t n = 0;
        devices(instance, &n, nullptr);
    }
}

inline void begin() {
    Worker& w = worker();
    if (w.begun) return;
    w.begun = true;
    // Windows takes the first window a process makes for its word on scaled screens. A driver or an overlay that makes
    // one as it loads would speak before SDL does, and the game's window be enlarged, blurred: so what SDL asks for
    // (Windows 10 1703 and later) is asked for before.
    if (const HMODULE user = LoadLibraryA("user32.dll")) {
        using Set = BOOL(WINAPI*)(HANDLE);
        if (const auto set = reinterpret_cast<Set>(reinterpret_cast<void*>(GetProcAddress(user, "SetProcessDpiAwarenessContext"))))
            set(reinterpret_cast<HANDLE>(intptr_t(-4)));  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    }
    try {
        w.thread = std::thread(load);
    } catch (const std::system_error&) {  // (no thread to be had: the renderer loads it)
    } catch (const std::bad_alloc&) {
    }
}
// Before the renderer's own first call: two at the loader at once would wait for each other all the same.
inline void wait() {
    if (worker().thread.joinable()) worker().thread.join();
}

}  // namespace qilin::driver_ahead

#else

namespace qilin::driver_ahead {
inline void begin() {}
inline void wait() {}
}  // namespace qilin::driver_ahead

#endif
