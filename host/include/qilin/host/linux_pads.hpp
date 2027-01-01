// The controllers in Linux's own list of input devices
// (/proc/bus/input/devices), for the ones SDL can't open and so doesn't
// mention (display.cpp). Text only: tested on every system.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qilin::host {

struct ListedPad {
    std::string name;
    std::string event;  // its device's name in /dev/input: "event7"
    unsigned vendor = 0, product = 0;
};

// A block a device, its name before its handlers, and those before the keys
// it has. A controller: one the kernel gives a "js", with a joystick's or a
// gamepad's first button and no letter A (keyboards and mice get a "js" too).
inline std::vector<ListedPad> listed_pads(std::string_view text) {
    std::vector<ListedPad> out;
    ListedPad now;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = text.substr(at, end - at);
        at = end + 1;
        if (line.starts_with("I:")) {
            now = {};
            const auto id = [&](std::string_view what) {
                const size_t from = line.find(what);
                return from == std::string_view::npos ? 0u : static_cast<unsigned>(std::strtoul(std::string(line.substr(from + what.size(), 4)).c_str(), nullptr, 16));
            };
            now.vendor = id("Vendor="), now.product = id("Product=");
        } else if (line.starts_with("N: Name=\"")) {
            now.name = line.substr(9, line.rfind('"') - 9);
        } else if (line.starts_with("H: Handlers=")) {
            const size_t event = line.find("event");
            if (line.find("js") != std::string_view::npos && event != std::string_view::npos)
                now.event = line.substr(event, line.find(' ', event) - event);
        } else if (line.starts_with("B: KEY=") && !now.event.empty()) {
            // Words of 64 bits in hexadecimal, the highest first.
            std::vector<uint64_t> words;
            for (size_t from = 7; from < line.size();) {
                const size_t to = std::min(line.find(' ', from), line.size());
                if (to > from) words.push_back(std::strtoull(std::string(line.substr(from, to - from)).c_str(), nullptr, 16));
                from = to + 1;
            }
            const auto has = [&](size_t key) { return key / 64 < words.size() && (words[words.size() - 1 - key / 64] >> (key % 64) & 1) != 0; };
            if ((has(0x120) || has(0x130)) && !has(30)) out.push_back(now);
        }
    }
    return out;
}

// Whether a controller this account may not read there reaches the game all the same: SDL has it through another device of it,
// or Steam gives the game one of its own in its place. `listed`: the vendor and product of each joystick SDL has.
inline bool read_another_way(const ListedPad& pad, const std::vector<std::pair<unsigned, unsigned>>& listed) {
    return std::any_of(listed.begin(), listed.end(), [&](const std::pair<unsigned, unsigned>& one) {
        return one == std::pair{pad.vendor, pad.product} || one == std::pair{0x28deu, 0x11ffu};
    });
}

}  // namespace qilin::host
