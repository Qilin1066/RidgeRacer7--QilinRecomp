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

#include "disc_sheet.hpp"
#include "kit_text.hpp"

namespace qilin::launcher {

// The sheet's reading and the track files' finding are shared with the Dreamcast runtime's disc
// reader and followed by the Android app (disc_sheet.hpp): one reading, so the launcher never
// takes a sheet the recompiler refuses or lists other files than it reads.
using disc_sheet::CueFileFields;
using disc_sheet::parse_cue_file;
using disc_sheet::portable_disc_track_name;
using disc_sheet::resolve_disc_track;
using disc_sheet::resolve_disc_track_reference;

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
            // Another device's file names are UTF-8: a name in a legacy code page is never found there.
            if (!disc_sheet::valid_utf8(name)) return std::unexpected(std::string(disc_sheet::kNotUtf8));
            name = portable_disc_track_name(name);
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
    const auto kind = disc_sheet::kind_of(ext);
    if (!kind) return out;
    const auto sheet = disc_sheet::parse(text, *kind);
    if (!sheet) return std::unexpected(sheet.error());
    for (const std::string& name : sheet->files)
        if (auto added = add(name); !added) return std::unexpected(added.error());
    return out;
}

}  // namespace qilin::launcher
