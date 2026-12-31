// The console's terminal (system calls 402 and 403): where a program's
// printf goes. What the game writes is shown in the runtime's log, a line
// at a time, marked as the game's own words.
#include <array>
#include <mutex>
#include <string>

#include "kernel.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"

namespace rr7 {

namespace {

std::mutex g_mutex;
struct Line {
    std::string text;
    bool continued = false;
};
std::array<Line, 16> g_lines;

bool fits_guest(uint32_t address, uint32_t size) {
    return address && uint64_t{address} + size <= (uint64_t{1} << 32);
}

// sys_tty_write(channel, buffer, length, uint32_t* written)
void sys_tty_write(Cpu& c) {
    const auto channel = static_cast<uint32_t>(c.r[3]);
    const uint32_t buffer = static_cast<uint32_t>(c.r[4]), length = static_cast<uint32_t>(c.r[5]), written = static_cast<uint32_t>(c.r[6]);
    if (!fits_guest(written, 4) || (length && channel < g_lines.size() && !fits_guest(buffer, length))) {
        c.r[3] = kEfault;
        return;
    }
    tty_text(channel, buffer, length);
    const RendererGuestWrite access(written, 4);
    store32(written, length);
    c.r[3] = kOk;
}

// sys_tty_read(channel, buffer, length, uint32_t* read): nobody is typing.
void sys_tty_read(Cpu& c) {
    const auto read = static_cast<uint32_t>(c.r[6]);
    if (!fits_guest(read, 4)) {
        c.r[3] = kEfault;
        return;
    }
    const RendererGuestWrite access(read, 4);
    store32(read, 0);
    c.r[3] = kOk;
}

constexpr NativeSystemCall kCalls[] = {
    {402, sys_tty_read},
    {403, sys_tty_write},
};

}  // namespace

void tty_text(uint32_t channel, uint32_t buffer, uint32_t length) {
    if (channel >= g_lines.size()) return;
    if (length) renderer_guest_access(buffer, length);
    const std::lock_guard lock(g_mutex);
    auto& line = g_lines[channel];
    for (uint32_t i = 0; i < length; ++i) {
        const char ch = static_cast<char>(guest_memory()[buffer + i]);
        if (ch == '\n') {
            if (!line.continued || !line.text.empty()) qilin::rt::log("[the game] %s", line.text.c_str());
            line.text.clear();
            line.continued = false;
        } else if (ch != '\r') {
            if (ch == '\0') line.text += "\\0";
            else line.text += ch;
            // (Output with no line ends grew without bound, for the whole run, and was logged as one line.)
            if (line.text.size() >= 4096) {
                qilin::rt::log("[the game] %s", line.text.c_str());
                line.text.clear();
                line.continued = true;
            }
        }
    }
}

std::span<const NativeSystemCall> tty_system_calls() { return kCalls; }

}  // namespace rr7
