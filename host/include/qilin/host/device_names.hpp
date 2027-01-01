// A sound device chosen by name, found again among those there now. No SDL here: audio_out_test.cpp.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::host {

// Windows names a USB headset after the port it was first seen in: "Headset (Name)", and in another port "Headset (2- Name)".
// The name without that number.
inline std::string name_without_port_number(std::string_view name) {
    std::string plain(name);
    for (std::size_t open = plain.find('('); open != std::string::npos; open = plain.find('(', open + 1)) {
        std::size_t end = open + 1;
        while (end < plain.size() && plain[end] >= '0' && plain[end] <= '9') ++end;
        if (end > open + 1 && plain.compare(end, 2, "- ") == 0) plain.erase(open + 1, end + 2 - (open + 1));
    }
    return plain;
}

// Which of `names` is the device called `wanted`, or names.size(): the very name, or else the only one that differs by
// its port's number alone (with two such, which was meant can't be told).
inline std::size_t find_device(const std::vector<std::string>& names, std::string_view wanted) {
    for (std::size_t i = 0; i < names.size(); ++i)
        if (names[i] == wanted) return i;
    const std::string plain = name_without_port_number(wanted);
    std::size_t found = names.size();
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (name_without_port_number(names[i]) != plain) continue;
        if (found != names.size()) return names.size();
        found = i;
    }
    return found;
}

}  // namespace qilin::host
