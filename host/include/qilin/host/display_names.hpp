#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::host {

// Keep the first occurrence of each name and number duplicates. Reserve literal
// names before adding suffixes so a real "Monitor (2)" remains selectable.
inline void number_display_names(std::vector<std::string>& names, std::string_view unnamed = "Display") {
    std::map<std::string, std::size_t> seen;
    for (std::string& name : names) {
        if (name.empty()) name = unnamed;
        seen.try_emplace(name, 0);
    }
    for (std::string& name : names) {
        std::size_t& number = seen.find(name)->second;
        if (++number == 1) continue;
        const std::string base = name + " (";
        while (seen.contains(name = base + std::to_string(number) + ")")) ++number;
    }
}

}  // namespace qilin::host
