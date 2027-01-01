#include "save_zip.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string_view>
#include <system_error>

#include "../../host/src/png_read.hpp"
#include "file_time.hpp"
#include "qilin/path.hpp"
#include "save_files.hpp"
#include "sfo.hpp"

namespace rr7 {

namespace stdfs = std::filesystem;

namespace {

constexpr size_t kMost = 64u << 20;  // of a zip, and of all it holds: the game's save is under 1 MB
constexpr size_t kMostFiles = 400;
// What the game's saves' folders begin with, each release's number (a save may keep another's): SaveBackup.java's PRODUCTS.
constexpr std::array<std::string_view, 4> kProducts{"BLJS10001", "BLUS30001", "BCAS20001", "BCES00009"};
constexpr char kFirst = 0x77;  // the first byte of GAME in every save the game writes (savedata.cpp: foreign_game_save)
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

bool ours(std::string_view folder) {
    return std::ranges::any_of(kProducts, [&](std::string_view product) { return folder.size() > product.size() && folder.starts_with(product); });
}

// An entry's path from its save's folder on: under savedata, wherever that is in the zip, or else in a folder named as a save of
// this game's is (a zip of that folder alone). Nothing for any other. SaveBackup.java's underSaves and saveAlone.
std::string path_in_saves(const std::string& name) {
    const std::string path = "/" + name;
    if (path.starts_with("/__MACOSX/")) return {};  // (what the Finder adds beside the files it packs)
    constexpr std::string_view folder = "/savedata/";
    if (const size_t at = path.find(folder); at != path.npos)
        return path.substr(0, at + 1).find("/save-history/") != path.npos ? std::string() : path.substr(at + folder.size());
    const size_t file = path.rfind('/'), save = file ? path.rfind('/', file - 1) : path.npos;
    if (save == path.npos || path.find("/save-history/") != path.npos || !ours(std::string_view(path).substr(save + 1, file - save - 1))) return {};
    return path.substr(save + 1);
}

// A name Windows takes for a device, whatever its ending: written there, the bytes go nowhere.
bool device(std::string_view name) {
    const std::string_view stem = name.substr(0, name.find('.'));
    return stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
           (stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '0' && stem[3] <= '9');
}
// The names the game's own calls take (savedata.cpp: good_name, good_file_name). Small letters aren't among them: where a file
// system doesn't tell them apart, "game" would be written over GAME.
constexpr std::string_view kLetters = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.";
bool good_save(std::string_view name) {
    return !name.empty() && name.size() < 32 && name.find_first_not_of(kLetters.substr(0, kLetters.size() - 1)) == name.npos && !device(name);
}
bool good_file(std::string_view name) {
    return !name.empty() && name.size() <= 12 && name.front() != '.' && name.back() != '.' && name.find_first_not_of(kLetters) == name.npos && !device(name);
}
// A file manager's own, or the PS3's list of hashes, which the game never asks for.
bool no_part(std::string_view name) { return name.starts_with('.') || name == "Thumbs.db" || name == "desktop.ini" || name == "PARAM.PFD"; }

// The calendar's time a zip has, by this computer's clock.
int64_t dos_time(uint32_t date, uint32_t time) {
    std::tm local{};
    local.tm_year = static_cast<int>(80 + (date >> 9)), local.tm_mon = static_cast<int>(date >> 5 & 15) - 1, local.tm_mday = static_cast<int>(date & 31);
    local.tm_hour = static_cast<int>(time >> 11), local.tm_min = static_cast<int>(time >> 5 & 63), local.tm_sec = static_cast<int>((time & 31) * 2);
    local.tm_isdst = -1;
    return static_cast<int64_t>(std::mktime(&local));
}

struct Entry {
    std::string name;
    size_t local = 0, from = 0, packed = 0, unpacked = 0;
    uint32_t method = 0, crc = 0;
    int64_t time = 0;
    bool made_then = false;  // streamed and with no more said of it: as the Android app packed it, with the time of the packing
};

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
    if (count > kMostFiles) return refuse("it holds too many files to be this game's saves");
    std::vector<Entry> entries;
    size_t at = list, total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (end - at < kListed || four(at) != 0x02014B50) return refuse(kDamaged);
        Entry entry;
        const uint32_t flags = two(at + 8);
        entry.method = two(at + 10), entry.crc = four(at + 16);
        entry.packed = four(at + 20), entry.unpacked = four(at + 24), entry.local = four(at + 42);
        const size_t name_size = two(at + 28), extra_size = two(at + 30), whole = kListed + name_size + extra_size + two(at + 32);
        if (end - at < whole) return refuse(kDamaged);
        entry.name = bytes.substr(at + kListed, name_size);
        entry.time = dos_time(two(at + 14), two(at + 12));
        entry.made_then = (flags & 8) && extra_size == 0;
        // (The time by the world's clock, where the zip has it: the calendar's is that of wherever it was packed.)
        for (size_t extra = at + kListed + name_size, stop = extra + extra_size; stop - extra >= 4;) {
            const size_t length = two(extra + 2);
            if (length > stop - extra - 4) break;
            if (two(extra) == 0x5455 && length >= 5 && (byte(extra + 4) & 1)) entry.time = int64_t{static_cast<int32_t>(four(extra + 5))};
            extra += 4 + length;
        }
        at += whole;
        // Its own header, and its bytes, all before the list.
        if (entry.local > list || list - entry.local < kLocal || four(entry.local) != 0x04034B50 || two(entry.local + 26) != name_size) return refuse(kDamaged);
        entry.from = entry.local + kLocal + name_size + two(entry.local + 28);
        if (entry.from > list || list - entry.from < entry.packed || bytes.compare(entry.local + kLocal, name_size, entry.name) != 0) return refuse(kDamaged);
        if ((flags & 1) || (entry.method != 0 && entry.method != 8)) return refuse("it is packed in a way the game doesn't read (make a plain .zip)");
        total += entry.unpacked;
        if (entry.unpacked > kMost || total > kMost) return refuse("it is too large to be this game's saves");
        if (entry.method == 0 && entry.packed != entry.unpacked) return refuse(kDamaged);
        entries.push_back(std::move(entry));
    }
    if (at != end) return refuse(kDamaged);
    // Each has bytes of its own: a zip whose files are all the same few is made to keep its reader busy.
    std::ranges::sort(entries, {}, &Entry::local);
    for (size_t i = 1; i < entries.size(); ++i)
        if (entries[i].local < entries[i - 1].from + entries[i - 1].packed) return refuse(kDamaged);
    std::map<std::string, ZippedSave> saves;
    for (const Entry& entry : entries) {
        std::string contents;
        if (entry.method == 0) contents = bytes.substr(entry.from, entry.packed);
        else if (!qilin::host::inflate_raw({reinterpret_cast<const uint8_t*>(bytes.data()) + entry.from, entry.packed}, contents, entry.unpacked)) return refuse(kDamaged);
        if (crc32(contents) != entry.crc) return refuse(kDamaged);
        std::string name = entry.name;
        std::ranges::replace(name, '\\', '/');
        const std::string path = path_in_saves(name);
        if (path.empty() || path.ends_with('/')) continue;
        if (("/" + path + "/").find("/../") != std::string::npos) return refuse("it names a file outside its folder");
        const size_t slash = path.find('/');
        if (slash == path.npos) continue;  // (a file beside the saves)
        const std::string save = path.substr(0, slash), file = path.substr(slash + 1);
        if (no_part(file)) continue;
        ZippedSave& into = saves[save];
        into.name = save;
        if (!good_save(save) || !good_file(file)) into.why = "it has a name no save of this game has";
        else if (!into.files.emplace(file, std::move(contents)).second) into.why = "it holds a file twice";
        into.packed = into.packed || entry.made_then;
        into.time = std::max(into.time, entry.time);
    }
    std::vector<ZippedSave> found;
    for (auto& [name, save] : saves) {
        const auto game = save.files.find("GAME");
        const bool as_written = game != save.files.end() && game->second.starts_with(kFirst);
        if (!ours(name) && !as_written) continue;  // (another game's)
        // What the game would take for a damaged save doesn't replace a good one.
        const auto described = save.files.find("PARAM.SFO");
        const bool whole = described != save.files.end() && save.files.size() > 1 && (as_written || (game == save.files.end() && !name.ends_with("GAME"))) &&
                           qilin::Sfo::parse({reinterpret_cast<const uint8_t*>(described->second.data()), described->second.size()});
        if (save.why.empty() && !whole) save.why = "it is incomplete, damaged, or still encrypted by the PS3 it was made on";
        found.push_back(std::move(save));
    }
    if (found.empty()) return refuse("it holds no save of this game");
    return found;
}

namespace {

// (Not waited for where another program holds it, as a save is: it is listed again at the player's word.)
std::optional<std::vector<ZippedSave>> read_zip_file(const stdfs::path& zip, std::string* why) {
    std::error_code error;
    const auto refuse = [&](const char* what) {
        if (why) *why = what;
        return std::nullopt;
    };
    if (stdfs::file_size(zip, error) > kMost && !error) return refuse("it is too large to be this game's saves");
    const auto close_file = [](std::FILE* file) { std::fclose(file); };
    const std::unique_ptr<std::FILE, decltype(close_file)> file(qilin::open_file(zip, "rb"), close_file);
    if (!file) return refuse("it can't be opened (another program may have it open)");
    std::string bytes;
    for (size_t n = 1; n && bytes.size() <= kMost;) {
        const size_t from = bytes.size();
        bytes.resize(from + (1u << 20));
        n = std::fread(bytes.data() + from, 1, 1u << 20, file.get());
        bytes.resize(from + n);
    }
    if (std::ferror(file.get())) return refuse("it can't be read");
    return read_save_zip(std::move(bytes), why);
}

std::string marks_of(const ZippedSave& save) {
    std::string marks = std::to_string(save.time);
    for (const auto& [file, bytes] : save.files) marks += " " + file + " " + std::to_string(bytes.size()) + " " + std::to_string(crc32(bytes));
    return marks;
}

}  // namespace

SaveZips save_zips(const stdfs::path& data_folder, std::chrono::milliseconds most) {
    const auto begun = std::chrono::steady_clock::now();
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
        if (std::chrono::steady_clock::now() - begun > most) {
            found.refused.push_back("There are too many .zip files to look at: " + name + " and those after it are left out.");
            break;
        }
        std::string why;
        const auto saves = read_zip_file(zip, &why);
        if (!saves) {
            found.refused.push_back(name + " can't be used: " + why + ".");
            continue;
        }
        for (const ZippedSave& save : *saves) {
            if (!save.why.empty()) {
                found.refused.push_back(name + ", " + save.name + " can't be used: " + save.why + ".");
                continue;
            }
            const stdfs::path here = data_folder / "dev_hdd0" / "home" / "00000001" / "savedata" / save.name;
            const auto written = copy_time(here);
            const bool there = written != stdfs::file_time_type::min();
            ZipSave one;
            one.save = save.name;
            one.label = description_words(save.files.at("PARAM.SFO"), save.name) + ", in " + name + (save.packed ? ", packed " : ", saved ") + clock_words(save.time);
            if (there) one.now = save_words(here, save.name) + ", saved " + time_words(written);
            // (A zip has every other second only. One packed before the save here was written holds an older one too.)
            one.older = there && save.time + 2 < std::chrono::floor<std::chrono::seconds>(qilin::unix_time(written)).count();
            one.packed = save.packed;
            one.zip = zip;
            one.marks = marks_of(save);
            found.saves.push_back(std::move(one));
        }
    }
    return found;
}

bool ask_zip_save(const stdfs::path& histories, const ZipSave& wanted, std::string* why) {
    const auto saves = read_zip_file(wanted.zip, why);
    if (!saves) return false;
    for (const ZippedSave& save : *saves)
        if (save.name == wanted.save && save.why.empty() && marks_of(save) == wanted.marks) return ask_save_files(histories, save.name, save.files, why);
    if (why) *why = "the .zip has changed since it was listed: look at the list again";
    return false;
}

}  // namespace rr7
