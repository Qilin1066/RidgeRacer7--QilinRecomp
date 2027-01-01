// The system's and the processor's names (computer.hpp). Runtime code: no std::format.
#include "computer.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <iterator>
#include <memory>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// (after windows.h)
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#else
#include <sys/utsname.h>
#include <unistd.h>

#include <fstream>
#endif

namespace rr7 {

std::string kinds_text(std::vector<CoreKind> kinds) {
    std::ranges::sort(kinds, [](const CoreKind& a, const CoreKind& b) { return a.speed > b.speed; });
    std::vector<CoreKind> sums;
    for (const CoreKind& kind : kinds) {
        if (!sums.empty() && sums.back().speed == kind.speed) sums.back().threads += kind.threads;
        else sums.push_back(kind);
    }
    if (sums.size() < 2) return {};
    std::string text = ", " + std::to_string(sums.front().threads) + " fast";
    for (size_t i = 1; i < sums.size(); ++i) text += (i + 1 == sums.size() ? " and " : ", ") + std::to_string(sums[i].threads) + (i == 1 ? " slower" : " slower still");
    return text;
}

#if defined(_WIN32)

std::string processor_kinds() {
    DWORD bytes = 0;
    (void)GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (!bytes) return {};
    const auto data = std::make_unique<std::byte[]>(bytes);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(data.get()), &bytes)) return {};
    std::vector<CoreKind> kinds;
    for (DWORD at = 0; at < bytes;) {
        const auto& core = *reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(data.get() + at);
        unsigned threads = 0;
        for (WORD i = 0; i < core.Processor.GroupCount; ++i) threads += static_cast<unsigned>(std::popcount(static_cast<uint64_t>(core.Processor.GroupMask[i].Mask)));
        kinds.push_back({core.Processor.EfficiencyClass, threads});
        at += core.Size;
    }
    return kinds_text(std::move(kinds));
}

std::string power_mode() {
    // (What the settings' "Power mode" sets, which the older power plans don't show. Not in every Windows 10: looked for.)
    const HMODULE library = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) return {};
    std::string text;
    using Get = DWORD(WINAPI*)(GUID*);
    GUID mode{};
    if (const auto get = reinterpret_cast<Get>(reinterpret_cast<void*>(GetProcAddress(library, "PowerGetEffectiveOverlayScheme"))); get && get(&mode) == ERROR_SUCCESS) {
        constexpr GUID kPerformance{0xded574b5, 0x45a0, 0x4f42, {0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38}};
        constexpr GUID kEfficiency{0x961cc777, 0x2547, 0x4f9d, {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}};
        if (IsEqualGUID(mode, kPerformance)) text = ", Windows set to best performance";
        else if (IsEqualGUID(mode, kEfficiency)) text = ", Windows set to best power efficiency";
    }
    FreeLibrary(library);
    return text;
}

std::string system_name() {
    // (Not GetVersionEx, which answers Windows 8 to a program with no manifest for a later one.)
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto entry = [&](const char* name) { return ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, name)) : nullptr; };
    using GetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    using WineVersion = const char*(__cdecl*)();
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    std::string name = "Windows";
    if (const auto get = reinterpret_cast<GetVersion>(entry("RtlGetVersion")); get && get(&v) == 0)
        name += " " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." + std::to_string(v.dwBuildNumber);
    if (const auto wine = reinterpret_cast<WineVersion>(entry("wine_get_version"))) name += std::string(" (Wine ") + wine() + ")";
    return name;
}

std::string processor_name() {
    wchar_t text[128] = L"";
    DWORD size = sizeof text;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, text,
                     &size) != ERROR_SUCCESS)
        return "unknown processor";
    std::string name;
    for (const wchar_t* p = text; *p; ++p) name += *p < 0x80 ? static_cast<char>(*p) : '?';
    while (name.ends_with(' ')) name.pop_back();  // (AMD's are filled up with blanks)
    return name;
}
uint64_t program_memory() {
    PROCESS_MEMORY_COUNTERS counters{};
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters) ? counters.PagefileUsage : 0;
}

#elif defined(__APPLE__)

namespace {
std::string sysctl_text(const char* name) {
    char text[256] = "";
    size_t size = sizeof text - 1;
    return sysctlbyname(name, text, &size, nullptr, 0) == 0 ? std::string(text) : std::string();
}
}  // namespace

std::string processor_kinds() {
    int levels = 0;
    size_t size = sizeof levels;
    if (sysctlbyname("hw.nperflevels", &levels, &size, nullptr, 0) != 0) return {};
    std::vector<CoreKind> kinds;
    for (int level = 0; level < levels && level < 8; ++level) {  // (0 the fastest)
        int threads = 0;
        size = sizeof threads;
        if (sysctlbyname(("hw.perflevel" + std::to_string(level) + ".logicalcpu").c_str(), &threads, &size, nullptr, 0) == 0 && threads > 0)
            kinds.push_back({static_cast<uint32_t>(8 - level), static_cast<unsigned>(threads)});
    }
    return kinds_text(std::move(kinds));
}
std::string power_mode() { return {}; }

std::string system_name() { return "Apple's system " + sysctl_text("kern.osproductversion"); }
std::string processor_name() {
    const std::string name = sysctl_text("machdep.cpu.brand_string");
    return name.empty() ? "unknown processor" : name;
}
uint64_t program_memory() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS ? info.phys_footprint : 0;
}

#else

namespace {
// The rest of the first line of `file` that starts with `start`, less its quotes, colon and blanks.
std::string line_of(const char* file, const std::string& start) {
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        if (!line.starts_with(start)) continue;
        line.erase(0, line.find_first_not_of(" \t:=\"", start.size()));
        while (!line.empty() && (line.back() == '"' || line.back() == ' ')) line.pop_back();
        return line;
    }
    return {};
}
}  // namespace

std::string processor_kinds() {
    std::vector<CoreKind> kinds;
    const long count = sysconf(_SC_NPROCESSORS_CONF);
    for (long i = 0; i < count; ++i) {
        std::ifstream in("/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpu_capacity");
        uint32_t capacity = 0;
        if (!(in >> capacity)) return {};
        kinds.push_back({capacity, 1});
    }
    return kinds_text(std::move(kinds));
}
std::string power_mode() { return {}; }

std::string system_name() {
    utsname u{};
    const std::string kernel = uname(&u) == 0 ? std::string(u.sysname) + " " + u.release : std::string("Linux");
    const std::string name = line_of("/etc/os-release", "PRETTY_NAME=");
    return name.empty() ? kernel : name + " (" + kernel + ")";
}
std::string processor_name() {
    std::string name = line_of("/proc/cpuinfo", "model name");
    if (name.empty()) name = line_of("/proc/cpuinfo", "Hardware");
    // An ARM64 board or handheld: its processor information names no model; its device tree does ("Raspberry Pi 5 Model B").
    if (name.empty()) {
        std::ifstream in("/proc/device-tree/model");
        std::getline(in, name, '\0');
        if (name.size() > 100) name.resize(100);
    }
    return name.empty() ? "unknown processor" : name;
}
uint64_t program_memory() {
    std::ifstream in("/proc/self/statm");
    uint64_t all = 0, resident = 0;
    const long page = sysconf(_SC_PAGESIZE);
    return in >> all >> resident && page > 0 ? resident * static_cast<uint64_t>(page) : 0;
}

#endif

}  // namespace rr7
