// The files of lifted code (lift_files.hpp).
#include "lift_files.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <system_error>

#include "elf.hpp"
#include "qilin/path.hpp"

namespace qilin {
namespace fs = std::filesystem;

namespace {

void split(std::span<const LiftedSize> functions, size_t most_functions, size_t most_bytes, uint64_t range, uint64_t size, size_t first, size_t last,
           std::vector<LiftedFile>& files) {
    if (first == last) return;
    size_t bytes = 0;
    for (size_t i = first; i < last; ++i) bytes += functions[i].bytes + 1;
    if (last - first == 1 || (last - first <= most_functions && (!most_bytes || bytes <= most_bytes))) {
        files.push_back({static_cast<uint32_t>(range), first, last});
        return;
    }
    const uint64_t half = size / 2, middle = range + half;
    const auto at = std::ranges::lower_bound(functions.subspan(first, last - first), middle, {}, [](const LiftedSize& f) { return uint64_t{f.start}; });
    const size_t cut = first + static_cast<size_t>(at - functions.subspan(first, last - first).begin());
    split(functions, most_functions, most_bytes, range, half, first, cut, files);
    split(functions, most_functions, most_bytes, middle, half, cut, last, files);
}

// A name a lift gives a file: lifted_<hex digits>.cpp or spu_p<digits>.cpp, and the header of an earlier lift's.
bool lift_name(std::string_view name) {
    if (name == "functions.hpp") return true;
    if (!name.ends_with(".cpp")) return false;
    name.remove_suffix(4);
    const bool ppu = name.starts_with("lifted_");
    if (!ppu && !name.starts_with("spu_p")) return false;
    name.remove_prefix(ppu ? 7 : 5);
    return !name.empty() && std::ranges::all_of(name, [&](char c) { return (c >= '0' && c <= '9') || (ppu && c >= 'A' && c <= 'F'); });
}

}  // namespace

std::vector<LiftedFile> split_lifted(std::span<const LiftedSize> functions, size_t most_functions, size_t most_bytes) {
    std::vector<LiftedFile> files;
    split(functions, std::max<size_t>(most_functions, 1), most_bytes, 0, uint64_t{1} << 32, 0, functions.size(), files);
    return files;
}

std::vector<LiftedFile> split_programs(std::span<const size_t> bytes) {
    constexpr size_t kMostBytes = size_t{3} << 19;
    constexpr uint32_t kSlot = uint32_t{1} << 16;  // (a program's number is the upper half of its "address")
    std::vector<LiftedSize> programs;
    for (size_t i = 0; i < bytes.size(); ++i) programs.push_back({static_cast<uint32_t>(i) * kSlot, bytes[i]});
    return split_lifted(programs, programs.size(), kMostBytes);
}

std::string lifted_file_name(uint32_t range) { return std::format("lifted_{:08X}.cpp", range); }

std::string declarations_for(std::string_view code) {
    std::vector<uint32_t> named;
    for (size_t at = code.find("fn_"); at != std::string_view::npos; at = code.find("fn_", at + 3)) {
        const size_t digits = at + 3, end = digits + 8;
        const auto word = [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
        // (fn_00010200_start and its like are the file's own, and defined before they are used.)
        if (end > code.size() || (end < code.size() && word(code[end])) || (at && word(code[at - 1]))) continue;
        uint32_t address = 0;
        const auto [stop, error] = std::from_chars(code.data() + digits, code.data() + end, address, 16);
        if (error == std::errc() && stop == code.data() + end) named.push_back(address);
    }
    std::ranges::sort(named);
    named.erase(std::ranges::unique(named).begin(), named.end());
    if (named.empty()) return {};
    std::string text = "#ifndef QILIN_GUEST_FN\n#define QILIN_GUEST_FN\n#endif\n";
    text.reserve(text.size() + named.size() * 41);
    for (const uint32_t address : named) std::format_to(std::back_inserter(text), "QILIN_GUEST_FN void fn_{:08X}(Cpu& c);\n", address);
    return text;
}

std::expected<bool, std::string> write_if_changed(const fs::path& path, std::string_view text) {
    // (Its size first: a file of another length needn't be read.)
    std::error_code ec;
    if (const auto size = fs::file_size(path, ec); !ec && size == text.size())
        if (const auto old = read_file(path); old && old->size() == text.size() && (text.empty() || std::memcmp(old->data(), text.data(), text.size()) == 0))
            return false;
    errno = 0;
    std::ofstream f(path, std::ios::binary);
    if (f) f.write(text.data(), static_cast<std::streamsize>(text.size()));
    const int why = f ? 0 : errno;
    errno = 0;
    f.close();  // (a write that fails as the file is flushed, a full disk, is seen only here)
    if (const int reason = why ? why : errno; !f)
        return std::unexpected(std::format("cannot write {}: {}", utf8_path(path), reason ? std::generic_category().message(reason) : "the disk may be full"));
    return true;
}

std::expected<size_t, std::string> remove_stale_lift(const fs::path& folder, const std::set<std::string>& written) {
    std::vector<fs::path> stale;
    std::error_code listing;
    for (fs::directory_iterator it(folder, listing), end; !listing && it != end; it.increment(listing)) {
        const std::string name = utf8_path(it->path().filename());
        if (lift_name(name) && !written.contains(name)) stale.push_back(it->path());
    }
    if (listing) return std::unexpected(std::format("cannot list {}: {}", utf8_path(folder), listing.message()));
    for (const fs::path& old : stale) {
        std::error_code gone;
        if (!fs::remove(old, gone) || gone) return std::unexpected(std::format("cannot remove {}, an earlier lift's file", utf8_path(old)));
    }
    return stale.size();
}

std::string spirv_definition(std::string_view name, std::span<const uint32_t> words) {
    std::string bytes;
    bytes.reserve(words.size() * 4);
    for (const uint32_t w : words)
        for (unsigned shift = 0; shift < 32; shift += 8) bytes += static_cast<char>(static_cast<unsigned char>(w >> shift));
    // Visual Studio takes literals up to 65,535 bytes, in pieces of 16,380: a longer module is several arrays, one after
    // another. Each literal's own closing zero is the array's last byte, so an array ends where the module has a zero
    // (its last byte is one: OpFunctionEnd's, 0x00010038).
    constexpr size_t kMost = 60000, kPiece = 4000;
    std::string members, values;
    values.reserve(bytes.size() * 2);
    size_t at = 0, part = 0;
    while (at < bytes.size()) {
        size_t end = std::min(bytes.size(), at + kMost);
        while (end > at && bytes[end - 1] != 0) --end;
        if (end == at) return {};  // (no zero in 60,000 bytes, or none at the end: no module)
        std::format_to(std::back_inserter(members), " char p{}[{}];", part, end - at);
        values += part++ ? ",\n    \"" : "\n    \"";
        for (size_t i = at; i + 1 < end; ++i) {
            const auto b = static_cast<unsigned char>(bytes[i]);
            if (i > at && (i - at) % kPiece == 0) values += "\"\n    \"";
            if (b >= 0x20 && b < 0x7f && b != '"' && b != '\\' && b != '?') {
                values += static_cast<char>(b);
                continue;
            }
            // Octal: at most three digits belong to an escape, so only a digit after it needs all three.
            const bool digit = i + 2 < end && (i + 1 - at) % kPiece != 0 && bytes[i + 1] >= '0' && bytes[i + 1] <= '7';
            values += '\\';
            if (digit || b >= 64) values += static_cast<char>('0' + (b >> 6));
            if (digit || b >= 8) values += static_cast<char>('0' + ((b >> 3) & 7));
            values += static_cast<char>('0' + (b & 7));
        }
        values += '"';
        at = end;
    }
    return std::format("const union {{ struct {{{} }} bytes; uint32_t words[{}]; }} {} = {{{{{}}}}};\n", members, words.size(), name, values);
}

}  // namespace qilin
