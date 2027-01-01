#include "save_zip.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <span>
#include <system_error>

#include "../../host/src/png_read.hpp"
#include "qilin/path.hpp"
#include "save_files.hpp"

namespace rr7 {

namespace stdfs = std::filesystem;

namespace {

constexpr size_t kMost = 64u << 20;  // of a zip, and of all it holds: the game's save is under 1 MB
constexpr std::string_view kSaves = "BLJS10001";  // how this game's saves are named, whichever disc it is
const char* const kDamaged = "it is damaged, or wasn't copied whole";

uint32_t crc32(std::string_view bytes) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (const char b : bytes) c = table[(c ^ static_cast<uint8_t>(b)) & 0xFF] ^ c >> 8;
    return ~c;
}

// An entry's path under savedata, wherever that is in the zip (nothing for none): SaveBackup.java's underSaves.
std::string under_saves(std::string name) {
    std::ranges::replace(name, '\\', '/');
    name.insert(0, "/");
    constexpr std::string_view folder = "/savedata/";
    const size_t at = name.find(folder);
    // (__MACOSX: what the Finder adds beside the files it packs.)
    if (at == name.npos || name.substr(0, at + 1).find("/save-history/") != name.npos || name.starts_with("/__MACOSX/")) return {};
    return name.substr(at + folder.size());
}

// The calendar's time as a zip has it, in an order that sorts.
std::string dos_time(uint32_t date, uint32_t time) {
    char text[64];
    std::snprintf(text, sizeof text, "%04u-%02u-%02u %02u:%02u:%02u", 1980 + (date >> 9), date >> 5 & 15, date & 31, time >> 11, time >> 5 & 63, (time & 31) * 2);
    return text;
}

}  // namespace

std::optional<std::vector<ZippedSave>> read_save_zip(std::string bytes, std::string* why) {
    const auto refuse = [&](const char* what) {
        if (why) *why = what;
        return std::nullopt;
    };
    const size_t size = bytes.size();
    if (size > kMost) return refuse("it is too large to be this game's saves");
    bytes.append(qilin::host::kPngPadding, '\0');  // (the reader below looks ahead)
    const auto byte = [&](size_t at) { return uint32_t{static_cast<uint8_t>(bytes[at])}; };
    const auto two = [&](size_t at) { return byte(at) | byte(at + 1) << 8; };
    const auto four = [&](size_t at) { return two(at) | two(at + 2) << 16; };
    // The end of its list, which a zip cut short hasn't: 22 bytes, then a remark as long as it says, to the very end.
    constexpr size_t kEnd = 22, kListed = 46, kLocal = 30;
    if (size < kEnd) return refuse(kDamaged);
    size_t end = size - kEnd;
    for (const size_t last = end > 65535 ? end - 65535 : 0;; --end) {
        if (four(end) == 0x06054B50 && end + kEnd + two(end + 20) == size) break;
        if (end == last) return refuse(kDamaged);
    }
    const size_t count = two(end + 10), list_size = four(end + 12), list = four(end + 16);
    if (two(end + 4) || two(end + 6) || two(end + 8) != count || list > end || list_size != end - list) return refuse(kDamaged);
    std::map<std::string, ZippedSave> saves;
    size_t at = list, total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (end - at < kListed || four(at) != 0x02014B50) return refuse(kDamaged);
        const uint32_t flags = two(at + 8), method = two(at + 10), crc = four(at + 16);
        const size_t packed = four(at + 20), unpacked = four(at + 24), name_size = two(at + 28), local = four(at + 42);
        const size_t whole = kListed + name_size + two(at + 30) + two(at + 32);
        if (end - at < whole) return refuse(kDamaged);
        const std::string name = bytes.substr(at + kListed, name_size);
        const std::string dated = dos_time(two(at + 14), two(at + 12));
        at += whole;
        // Its own header, and its bytes, all before the list.
        if (local > list || list - local < kLocal || four(local) != 0x04034B50 || two(local + 26) != name_size) return refuse(kDamaged);
        const size_t from = local + kLocal + name_size + two(local + 28);
        if (from > list || list - from < packed || bytes.compare(local + kLocal, name_size, name) != 0) return refuse(kDamaged);
        if ((flags & 1) || (method != 0 && method != 8)) return refuse("it is packed in a way the game doesn't read (make a plain .zip)");
        total += unpacked;
        if (unpacked > kMost || total > kMost) return refuse("it is too large to be this game's saves");
        std::string contents;
        if (method == 0) {
            if (packed != unpacked) return refuse(kDamaged);
            contents = bytes.substr(from, packed);
        } else if (!qilin::host::inflate_raw({reinterpret_cast<const uint8_t*>(bytes.data()) + from, packed}, contents, unpacked)) {
            return refuse(kDamaged);
        }
        if (crc32(contents) != crc) return refuse(kDamaged);
        const std::string path = under_saves(name);
        if (path.empty() || path.ends_with('/')) continue;
        if (("/" + path + "/").find("/../") != std::string::npos) return refuse("it names a file outside its folder");
        const size_t slash = path.find('/');
        if (slash == path.npos || !path.starts_with(kSaves)) continue;  // (another game's)
        const std::string save = path.substr(0, slash), file = path.substr(slash + 1);
        if (file.starts_with('.')) continue;  // (a file manager's own)
        // Names as the console has them: nothing a file system here could take for another folder, a drive or a stream.
        const auto plain = [](std::string_view text) {
            return !text.empty() && text.size() <= 64 && text.back() != '.' && std::ranges::all_of(text, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-' || c == '.';
            });
        };
        if (!plain(save) || !plain(file)) return refuse("it names a file no save of this game has");
        ZippedSave& into = saves[save];
        into.name = save;
        into.dated = std::max(into.dated, dated);
        if (!into.files.emplace(file, std::move(contents)).second) return refuse("it holds a file twice");
    }
    if (at != end) return refuse(kDamaged);
    if (saves.empty()) return refuse("it holds no save of this game");
    std::vector<ZippedSave> found;
    for (auto& [name, save] : saves) {
        // What the game would take for a damaged save doesn't replace a good one: GAME begins with the 0x77 the game writes
        // (savedata.cpp: foreign_game_save).
        const auto description = save.files.find("PARAM.SFO"), game = save.files.find("GAME");
        const bool games_own = name != "BLJS10001GAME" || (game != save.files.end() && game->second.starts_with('\x77'));
        if (description == save.files.end() || !description->second.starts_with(std::string_view("\0PSF", 4)) || !games_own)
            return refuse("its save is incomplete, damaged, or still encrypted by the PS3 it was made on");
        found.push_back(std::move(save));
    }
    return found;
}

namespace {
std::optional<std::vector<ZippedSave>> read_zip_file(const stdfs::path& zip, std::string* why) {
    std::error_code error;
    if (stdfs::file_size(zip, error) > kMost && !error) {
        if (why) *why = "it is too large to be this game's saves";
        return std::nullopt;
    }
    auto bytes = read_whole_file(zip);
    if (bytes) return read_save_zip(std::move(*bytes), why);
    if (why) *why = "it can't be read";
    return std::nullopt;
}
}  // namespace

SaveZips save_zips(const stdfs::path& data_folder) {
    std::vector<stdfs::path> zips;
    std::error_code error;
    for (stdfs::directory_iterator it(data_folder, error), end; !error && it != end; it.increment(error)) {
        std::error_code kind;
        const auto ending = it->path().extension().native();
        const auto is = [&](size_t i, char c) { return ending[i] == c || ending[i] == c - 32; };
        if (ending.size() == 4 && is(1, 'z') && is(2, 'i') && is(3, 'p') && it->is_regular_file(kind)) zips.push_back(it->path());
    }
    std::ranges::sort(zips);
    SaveZips found;
    for (const stdfs::path& zip : zips) {
        std::string name = "a .zip with a name that cannot be displayed";
        try {
            name = qilin::utf8_path(zip.filename());
        } catch (const std::system_error&) {
        }
        std::string why;
        const auto saves = read_zip_file(zip, &why);
        if (!saves) {
            found.refused.push_back(name + " can't be used: " + why + ".");
            continue;
        }
        for (const ZippedSave& save : *saves) {
            const auto written = copy_time(data_folder / "dev_hdd0" / "home" / "00000001" / "savedata" / save.name);
            found.saves.push_back({save.name, save.name + ", in " + name + ", dated " + save.dated,
                                   written == stdfs::file_time_type::min() ? std::string() : time_words(written), zip});
        }
    }
    return found;
}

bool ask_zip_save(const stdfs::path& histories, const ZipSave& wanted, std::string* why) {
    const auto saves = read_zip_file(wanted.zip, why);
    if (!saves) return false;
    for (const ZippedSave& save : *saves)
        if (save.name == wanted.save) return ask_save_files(histories, save.name, save.files, why);
    if (why) *why = "the zip holds that save no more";
    return false;
}

}  // namespace rr7
