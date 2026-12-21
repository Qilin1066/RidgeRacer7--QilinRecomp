#include "sfo.hpp"

#include <algorithm>
#include <unordered_set>

#include "bytes.hpp"
#include "qilin/path.hpp"
#include "elf.hpp"

namespace qilin {

std::expected<Sfo, std::string> Sfo::load(const std::filesystem::path& path) {
    auto bytes = read_file(path);
    if (!bytes) return std::unexpected(bytes.error());
    auto sfo = parse(*bytes);
    if (!sfo) return std::unexpected(utf8_path(path) + ": " + sfo.error());
    return sfo;
}

std::expected<Sfo, std::string> Sfo::parse(std::span<const uint8_t> file) {
    if (file.size() < 20 || file[0] != 0 || file[1] != 'P' || file[2] != 'S' || file[3] != 'F')
        return std::unexpected(std::string("not a PARAM.SFO"));
    const uint8_t* d = file.data();
    const uint32_t keys = read_le32(d + 8), data = read_le32(d + 12), count = read_le32(d + 16);
    if (data > file.size() || keys > data || keys < 20 || count > (keys - 20) / 16)
        return std::unexpected(std::string("the PARAM.SFO's tables overlap or extend outside the file"));
    const std::string_view key_table(reinterpret_cast<const char*>(d + keys), data - keys);
    std::unordered_set<std::string_view> seen;
    Sfo sfo;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = d + 20 + size_t(i) * 16;
        const uint32_t key = read_le16(e), format = read_le16(e + 2), length = read_le32(e + 4), capacity = read_le32(e + 8),
                       at = read_le32(e + 12);
        SfoEntry entry;
        const size_t key_end = key_table.find('\0', key);
        if (key_end == key_table.npos || key_end == key)
            return std::unexpected("PARAM.SFO entry " + std::to_string(i) + " has no complete key in the key table");
        const auto name = key_table.substr(key, key_end - key);
        if (!seen.insert(name).second) return std::unexpected("duplicate PARAM.SFO key " + std::string(name));
        entry.key = name;
        if (at > file.size() - data || length > file.size() - data - at)
            return std::unexpected("PARAM.SFO's " + entry.key + " is outside the file");
        if (length > capacity) return std::unexpected("PARAM.SFO's " + entry.key + " exceeds its declared capacity");
        const uint8_t* value = d + data + at;
        if (format == 0x0404) {
            if (length != 4) return std::unexpected("PARAM.SFO's " + entry.key + " is a number of " + std::to_string(length) + " bytes");
            entry.integer = true;
            entry.number = read_le32(value);
        } else if (format == 0x0204 || format == 0x0004) {
            entry.text.assign(reinterpret_cast<const char*>(value), length);
            if (format == 0x0004) {
                if (capacity > file.size() - data - at)
                    return std::unexpected("PARAM.SFO's " + entry.key + " has array storage outside the file");
                entry.array = SfoArray{entry.text, capacity};
            }
            if (const size_t end = entry.text.find('\0'); end != entry.text.npos) entry.text.resize(end);
        } else {
            return std::unexpected("PARAM.SFO's " + entry.key + " has an unknown format (" + hex(format) + ")");
        }
        sfo.entries.push_back(std::move(entry));
    }
    return sfo;
}

std::vector<uint8_t> Sfo::bytes() const {
    const auto le16 = [](std::vector<uint8_t>& b, size_t at, uint32_t v) { b[at] = static_cast<uint8_t>(v), b[at + 1] = static_cast<uint8_t>(v >> 8); };
    const auto le32 = [&](std::vector<uint8_t>& b, size_t at, uint32_t v) { le16(b, at, v), le16(b, at + 2, v >> 16); };
    if (entries.size() > (UINT32_MAX - 20) / 16) return {};
    std::vector<uint8_t> index(entries.size() * 16), keys, data;
    std::unordered_set<std::string_view> seen;
    for (size_t i = 0; i < entries.size(); ++i) {
        const SfoEntry& e = entries[i];
        if (keys.size() > UINT16_MAX || e.key.empty() || e.key.find('\0') != e.key.npos) return {};
        if (!seen.insert(e.key).second) return {};
        const auto& value = e.array ? e.array->bytes : e.text;
        const uint64_t length = e.integer ? 4 : uint64_t{value.size()} + !e.array;
        const uint64_t room = e.integer ? 4 : e.array ? std::max<uint64_t>(length, e.array->capacity) : (length + 3) & ~uint64_t{3};
        if (e.key.size() >= UINT32_MAX || room > UINT32_MAX) return {};
        const uint64_t keys_end = uint64_t{keys.size()} + e.key.size() + 1;
        if (20 + index.size() + ((keys_end + 3) & ~uint64_t{3}) + data.size() + room > UINT32_MAX) return {};
        le16(index, i * 16, static_cast<uint32_t>(keys.size()));
        keys.insert(keys.end(), e.key.begin(), e.key.end());
        keys.push_back(0);
        const auto offset = data.size();
        le16(index, i * 16 + 2, e.integer ? 0x0404 : e.array ? 0x0004 : 0x0204);
        le32(index, i * 16 + 4, static_cast<uint32_t>(length));
        le32(index, i * 16 + 8, static_cast<uint32_t>(room));
        le32(index, i * 16 + 12, static_cast<uint32_t>(offset));
        if (e.integer) {
            data.resize(offset + 4);
            le32(data, offset, e.number);
        } else {
            data.insert(data.end(), value.begin(), value.end());
            data.resize(offset + static_cast<size_t>(room));
        }
    }
    while (keys.size() % 4) keys.push_back(0);
    std::vector<uint8_t> file(20);
    file[1] = 'P', file[2] = 'S', file[3] = 'F';
    le32(file, 4, 0x101);
    le32(file, 8, static_cast<uint32_t>(20 + index.size()));
    le32(file, 12, static_cast<uint32_t>(20 + index.size() + keys.size()));
    le32(file, 16, static_cast<uint32_t>(entries.size()));
    file.insert(file.end(), index.begin(), index.end());
    file.insert(file.end(), keys.begin(), keys.end());
    file.insert(file.end(), data.begin(), data.end());
    return file;
}

std::optional<std::string> Sfo::text(std::string_view key) const {
    for (const SfoEntry& e : entries)
        if (e.key == key && !e.integer) return e.text;
    return std::nullopt;
}

std::optional<uint32_t> Sfo::number(std::string_view key) const {
    for (const SfoEntry& e : entries)
        if (e.key == key && e.integer) return e.number;
    return std::nullopt;
}

namespace {

std::string names(uint32_t bits, std::span<const char* const> table) {
    std::string out;
    for (size_t i = 0; i < 32; ++i) {
        if (!(bits >> i & 1)) continue;
        if (!out.empty()) out += ", ";
        out += i < table.size() ? std::string(table[i]) : "bit " + std::to_string(i);
    }
    return out.empty() ? "none" : out;
}

}  // namespace

std::string sfo_resolutions(uint32_t bits) {
    static constexpr const char* kNames[] = {"480", "576", "720", "1080", "480 (16:9)", "576 (16:9)"};
    return names(bits, kNames);
}

std::string sfo_sound_formats(uint32_t bits) {
    // The compressed formats are two bits each, sharing bit 1.
    struct Format {
        uint32_t mask;
        const char* name;
    };
    static constexpr Format kFormats[] = {
        {0x001, "LPCM 2.0"}, {0x004, "LPCM 5.1"}, {0x010, "LPCM 7.1"}, {0x102, "Dolby Digital"}, {0x202, "DTS"}};
    std::string out;
    uint32_t known = 0;
    for (const Format& f : kFormats) {
        if ((bits & f.mask) != f.mask) continue;
        if (!out.empty()) out += ", ";
        out += f.name;
        known |= f.mask;
    }
    if (const uint32_t rest = bits & ~known) out += (out.empty() ? "" : ", ") + ("unknown bits " + hex(rest));
    return out.empty() ? "none" : out;
}

}  // namespace qilin
