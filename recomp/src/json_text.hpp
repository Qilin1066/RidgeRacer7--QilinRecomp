#pragma once

#include <string>
#include <string_view>

namespace qilin {

inline std::string json_string(std::string_view text) {
    std::string out = "\"";
    while (!text.empty()) {
        const auto first = static_cast<unsigned char>(text.front());
        if (first >= 0x80) {
            const size_t length = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
            bool valid = first >= 0xc2 && first <= 0xf4 && text.size() >= length;
            if (valid) {
                const auto second = static_cast<unsigned char>(text[1]);
                valid = !(first == 0xe0 && second < 0xa0) && !(first == 0xed && second >= 0xa0) &&
                        !(first == 0xf0 && second < 0x90) && !(first == 0xf4 && second >= 0x90);
                for (size_t i = 1; i < length; ++i)
                    valid = valid && (static_cast<unsigned char>(text[i]) & 0xc0) == 0x80;
            }
            if (valid) {
                out.append(text.substr(0, length));
                text.remove_prefix(length);
                continue;
            }
            // Malformed metadata or filenames must not make the entire JSON document unreadable.
            out += "\\ufffd";
        } else if (first == '"' || first == '\\') {
            out += '\\';
            out += text.front();
        } else if (first == '\n') {
            out += "\\n";
        } else if (first == '\r') {
            out += "\\r";
        } else if (first == '\t') {
            out += "\\t";
        } else if (first < 0x20) {
            constexpr std::string_view digits = "0123456789abcdef";
            out += "\\u00";
            out += digits[first >> 4];
            out += digits[first & 0xf];
        } else {
            out += text.front();
        }
        text.remove_prefix(1);
    }
    return out + '"';
}

}  // namespace qilin
