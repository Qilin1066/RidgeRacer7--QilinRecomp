#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kit_text.hpp"

namespace qilin::launcher {

enum class DiscFileMode { portable_names, local_paths };

// The image itself first, followed by the files named in its CUE or GDI.
// A copy to another device requires paths that stay inside the disc folder.
inline std::expected<std::vector<std::string>, std::string> disc_files(
    std::string_view image_name, std::string_view text, DiscFileMode mode = DiscFileMode::portable_names) {
    std::string ext;
    if (const std::size_t dot = image_name.rfind('.'); dot != std::string_view::npos)
        for (const char c : image_name.substr(dot)) ext += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    std::string own(image_name);
    if (const std::size_t slash = own.find_last_of("/\\"); slash != std::string::npos) own.erase(0, slash + 1);
    if (own.empty() || own == "." || own == ".." || std::ranges::any_of(own, [](unsigned char c) { return c < 32; }))
        return std::unexpected(std::string("invalid disc image file name"));
    std::vector<std::string> out{own};
    const auto add = [&](std::string name) -> std::expected<void, std::string> {
        if (std::ranges::any_of(name, [](unsigned char c) { return c < 32; }))
            return std::unexpected(std::string("invalid character in track file name"));
        if (mode == DiscFileMode::portable_names) {
            std::replace(name.begin(), name.end(), '\\', '/');
            if (name.find(':') != std::string::npos) return std::unexpected(std::string("invalid character in track file name"));
            if (name.starts_with('/') || name == ".." || name.starts_with("../") ||
                name.find("/../") != std::string::npos || name.ends_with("/.."))
                return std::unexpected("a track outside the disc image's folder (" + name + ")");
        }
        while (name.starts_with("./")) name.erase(0, 2);
        if (name.empty() || name == "." || name.ends_with('/') || name.ends_with("/.") || name == own)
            return std::unexpected(std::string("a track must name a separate regular file"));
        if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(std::move(name));
        return {};
    };
    // A quoted or plain word at the start of `s`, and `s` moved past it.
    const auto word = [](std::string_view& s) -> std::optional<std::string> {
        s = trim(s);
        if (s.empty()) return std::nullopt;
        std::string w;
        if (s.front() == '"') {
            const std::size_t close = s.find('"', 1);
            if (close == std::string_view::npos) return std::nullopt;
            w = std::string(s.substr(1, close - 1));
            s.remove_prefix(close + 1);
        } else {
            const std::size_t end = std::min(s.find_first_of(" \t"), s.size());
            w = std::string(s.substr(0, end));
            s.remove_prefix(end);
        }
        return w;
    };
    if ((ext == ".cue" || ext == ".gdi") && text.find('\0') != std::string_view::npos)
        return std::unexpected("not a text track sheet (a NUL in it)");
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    if (ext == ".cue") {
        for (std::string_view rest = text; !rest.empty();) {
            const std::size_t nl = rest.find('\n');
            std::string_view line = trim(rest.substr(0, nl));
            rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
            if (line.size() < 5) continue;
            std::string head(line.substr(0, 5));
            for (char& c : head) c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
            if (head != "FILE " && head != "FILE\t") continue;
            line.remove_prefix(5);
            // FILE "name" TYPE, or FILE name TYPE (the name may hold spaces: the type is the last word).
            std::string name;
            if (trim(line).starts_with('"')) {
                const auto w = word(line);
                if (!w) return std::unexpected(std::string("a FILE line with an unclosed quote"));
                name = *w;
            } else {
                line = trim(line);
                const std::size_t last = line.find_last_of(" \t");
                name = std::string(trim(last == std::string_view::npos ? line : line.substr(0, last)));
                line = last == std::string_view::npos ? std::string_view{} : line.substr(last);
            }
            const auto type = word(line);
            if (!type || !trim(line).empty()) return std::unexpected(std::string("a FILE line needs its track type"));
            std::string kind = *type;
            for (char& c : kind) if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
            if (kind != "BINARY" && kind != "MOTOROLA" && kind != "WAVE" && kind != "AIFF" && kind != "MP3")
                return std::unexpected(std::string("unknown CUE track type"));
            if (auto added = add(name); !added) return std::unexpected(added.error());
        }
        if (out.size() == 1) return std::unexpected(std::string("the .cue names no track files"));
    } else if (ext == ".gdi") {
        std::string_view rest = text;
        bool first = true;
        std::size_t tracks = 0, count = 0;
        while (!rest.empty()) {
            const std::size_t nl = rest.find('\n');
            std::string_view line = trim(rest.substr(0, nl));
            rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
            if (line.empty()) continue;
            if (first) {
                first = false;
                const auto [end, error] = std::from_chars(line.data(), line.data() + line.size(), count);
                if (error != std::errc{} || end != line.data() + line.size() || count > 99)
                    return std::unexpected(std::string("invalid or oversized .gdi track count"));
                continue;
            }
            // number, start sector, type, sector size, file name, offset
            uint32_t metadata[4]{};
            for (auto& field : metadata) {
                line = trim(line);
                if (line.empty()) return std::unexpected("a .gdi track line is cut short");
                const auto token = line.substr(0, line.find_first_of(" \t"));
                line.remove_prefix(token.size());
                const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), field);
                if (error != std::errc{} || end != token.data() + token.size())
                    return std::unexpected("invalid numeric .gdi track metadata");
            }
            if (metadata[0] != tracks + 1 || (metadata[2] != 0 && metadata[2] != 4) ||
                (metadata[3] != 2352 && !(metadata[2] == 4 && metadata[3] == 2048)))
                return std::unexpected(std::string("invalid .gdi track number, type or sector size"));
            line = trim(line);
            const auto separator = line.find_last_of(" \t");
            if (separator == std::string_view::npos)
                return std::unexpected(std::string("a .gdi track line needs a file name and offset"));
            auto name = trim(line.substr(0, separator));
            if (name.size() >= 2 && name.front() == '"' && name.back() == '"')
                name = name.substr(1, name.size() - 2);
            if (name.empty() || name.find('"') != std::string_view::npos)
                return std::unexpected(std::string("invalid .gdi track file name"));
            const auto offset_text = line.substr(separator + 1);
            uint64_t offset = 0;
            const auto [end, error] = std::from_chars(offset_text.data(), offset_text.data() + offset_text.size(), offset);
            if (error != std::errc{} || end != offset_text.data() + offset_text.size())
                return std::unexpected(std::string("invalid .gdi track offset or trailing data"));
            if (auto added = add(std::string(name)); !added) return std::unexpected(added.error());
            ++tracks;
        }
        if (tracks == 0 || tracks != count) return std::unexpected("the .gdi says " + std::to_string(count) + " tracks and lists " + std::to_string(tracks));
    }
    return out;
}

}  // namespace qilin::launcher
