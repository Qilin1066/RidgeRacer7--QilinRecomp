// PARAM.SFO: the disc's own description of the game (its title, its id, its
// version, the picture and sound formats it supports). Little-endian, unlike
// everything else on the disc. Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qilin {

struct SfoArray {
    std::string bytes;
    uint32_t capacity = 0;
};

struct SfoEntry {
    std::string key;
    bool integer = false;
    uint32_t number = 0;  // if integer
    std::string text;     // the text value or the prefix of a byte array before its first zero
    std::optional<SfoArray> array = std::nullopt;  // the complete value of a byte array
};

struct Sfo {
    std::vector<SfoEntry> entries;

    static std::expected<Sfo, std::string> parse(std::span<const uint8_t> file);
    static std::expected<Sfo, std::string> load(const std::filesystem::path& path);

    // The file's bytes for these entries, in their order (a console's are in the keys' order).
    // An empty vector means the keys or total size cannot be encoded as a valid SFO.
    std::vector<uint8_t> bytes() const;

    std::optional<std::string> text(std::string_view key) const;
    std::optional<uint32_t> number(std::string_view key) const;
};

// RESOLUTION's bits as the picture modes they stand for ("480p, 720p, 1080i,
// 1080p"), and SOUND_FORMAT's as the sound formats.
std::string sfo_resolutions(uint32_t bits);
std::string sfo_sound_formats(uint32_t bits);

}  // namespace qilin
