#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kit_text.hpp"

namespace qilin::launcher {

// The launcher's own copies of what the Dreamcast runtime's disc reader does
// with a sheet's track names (recomp/runtime/disc_track_path.hpp in the
// Dreamcast projects). This folder is the same in every project, so it can't
// include a file only some projects have: keep the two in step by hand.

// A FILE line's fields after "FILE": a quoted name (no quote in it), or a
// plain one whose last word is the type.
struct CueFileFields {
    std::string_view name, type;
};

inline std::expected<CueFileFields, std::string> parse_cue_file(std::string_view fields) {
    fields = trim(fields);
    if (fields.empty()) return std::unexpected(std::string("a FILE line needs a track name and type"));
    CueFileFields out;
    if (fields.front() == '"') {
        const auto close = fields.find('"', 1);
        if (close == std::string_view::npos) return std::unexpected(std::string("a FILE track name has no closing quote"));
        if (close + 1 == fields.size() || (fields[close + 1] != ' ' && fields[close + 1] != '\t'))
            return std::unexpected(std::string("separate the quoted FILE track name and type with whitespace"));
        out.name = fields.substr(1, close - 1);
        out.type = trim(fields.substr(close + 1));
    } else {
        const auto separator = fields.find_last_of(" \t");
        if (separator == std::string_view::npos) return std::unexpected(std::string("a FILE line needs a track name and type"));
        out.name = trim(fields.substr(0, separator));
        out.type = fields.substr(separator + 1);
    }
    if (out.type.size() >= 2 && out.type.front() == '"' && out.type.back() == '"')
        out.type = out.type.substr(1, out.type.size() - 2);
    if (out.name.empty() || out.name.find('"') != std::string_view::npos ||
        out.type.empty() || out.type.find_first_of(" \t\"") != std::string_view::npos)
        return std::unexpected(std::string("a FILE line needs a track name and type"));
    return out;
}

// A sheet made on Windows separates folders with backslashes.
inline std::string portable_disc_track_name(std::string_view name) {
    std::string portable(name);
    std::replace(portable.begin(), portable.end(), '\\', '/');
    return portable;
}

// A sheet made on a case-insensitive filesystem may spell a track differently
// from the file. The exact path first; only for a missing component a unique
// ASCII case match.
inline std::expected<std::filesystem::path, std::string> resolve_disc_track(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    const auto text = [](const fs::path& p) {
        const auto u8 = p.u8string();
        return std::string(u8.begin(), u8.end());
    };
    std::error_code ec;
    const auto error = [&] { return std::unexpected("cannot open " + text(path) + ": " + ec.message()); };
    auto resolved = fs::canonical(path, ec);
    if (!ec) return resolved;
    if (ec != std::errc::no_such_file_or_directory) return error();
    const auto fold = [](std::string name) {
        for (char& c : name)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return name;
    };
    const auto absolute = fs::absolute(path, ec);
    if (ec) return error();
    resolved = absolute.root_path();
    for (const auto& component : absolute.relative_path()) {
        const auto exact = resolved / component;
        if (fs::exists(exact, ec)) {
            resolved = exact;
            continue;
        }
        if (ec) return error();
        const auto wanted = fold(text(component));
        fs::path match;
        for (fs::directory_iterator it(resolved, ec), end; !ec && it != end; it.increment(ec)) {
            if (fold(text(it->path().filename())) != wanted) continue;
            if (!match.empty()) return std::unexpected("ambiguous track path " + text(path) + " in " + text(resolved));
            match = it->path();
        }
        if (ec) return error();
        if (match.empty()) return std::unexpected("cannot open " + text(path) + ": missing " + text(component));
        resolved = std::move(match);
    }
    auto canonical = fs::canonical(resolved, ec);
    if (ec) return error();
    return canonical;
}

// A sheet's track name beside the sheet in `folder`: as written, then (where
// backslashes are ordinary characters) with them read as separators.
inline std::expected<std::filesystem::path, std::string> resolve_disc_track_reference(const std::filesystem::path& folder,
                                                                                      std::string_view name) {
    // (Joined with the system's separator: `folder` may be a Windows \\?\ path, where '/' is no separator.)
    const auto native = [&](std::string_view utf8) {
        return (folder / std::filesystem::path(std::u8string(utf8.begin(), utf8.end()))).make_preferred();
    };
    // A name that isn't UTF-8 (a sheet saved by an older tool in the system's code page) can't
    // become a Windows path: the conversion throws, which ended the launcher without a word.
    try {
        auto original = resolve_disc_track(native(name));
        if (original || name.find('\\') == std::string_view::npos) return original;
        return resolve_disc_track(native(portable_disc_track_name(name)));
    } catch (const std::exception&) {
        return std::unexpected("the disc's sheet names a track file in a text that isn't UTF-8: open the .cue or .gdi in a "
                               "text editor and save it as UTF-8 (or rename the track files and the names in it to plain letters)");
    }
}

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
            name = portable_disc_track_name(name);
            if (name.find(':') != std::string::npos) return std::unexpected(std::string("invalid character in track file name"));
            if (name.starts_with('/') || name == ".." || name.starts_with("../") ||
                name.find("/../") != std::string::npos || name.ends_with("/.."))
                return std::unexpected("a track outside the disc image's folder (" + name + ")");
            if (name.ends_with('/') || name.ends_with("/."))
                return std::unexpected(std::string("a track must name a separate regular file"));
            std::string normalized;
            for (std::string_view rest = name; !rest.empty();) {
                const auto slash = rest.find('/');
                const auto part = rest.substr(0, slash);
                if (!part.empty() && part != ".") {
                    if (!normalized.empty()) normalized.push_back('/');
                    normalized.append(part);
                }
                if (slash == rest.npos) break;
                rest.remove_prefix(slash + 1);
            }
            name = std::move(normalized);
        }
        while (name.starts_with("./")) name.erase(0, 2);
        if (name.empty() || name == "." || name.ends_with('/') || name.ends_with("/.") || name == own)
            return std::unexpected(std::string("a track must name a separate regular file"));
        if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(std::move(name));
        return {};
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
            const auto fields = parse_cue_file(line);
            if (!fields) return std::unexpected(fields.error());
            std::string kind(fields->type);
            for (char& c : kind) if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
            if (kind != "BINARY" && kind != "MOTOROLA" && kind != "WAVE" && kind != "AIFF" && kind != "MP3")
                return std::unexpected(std::string("unknown CUE track type"));
            if (auto added = add(std::string(fields->name)); !added) return std::unexpected(added.error());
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
