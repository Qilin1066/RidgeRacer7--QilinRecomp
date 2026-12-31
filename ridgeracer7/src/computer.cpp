// The system's and the processor's names (computer.hpp). Runtime code: no std::format.
#include "computer.hpp"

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

#if defined(_WIN32)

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

uint64_t program_memory() {
    std::ifstream in("/proc/self/statm");
    uint64_t all = 0, resident = 0;
    const long page = sysconf(_SC_PAGESIZE);
    return in >> all >> resident && page > 0 ? resident * static_cast<uint64_t>(page) : 0;
}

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

#endif

}  // namespace rr7
