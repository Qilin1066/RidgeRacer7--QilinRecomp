#include "title.hpp"

#include <algorithm>
#include <fstream>
#include <vector>
#include <cstdlib>
#include <cstring>

#include "qilin/path.hpp"
#include "self.hpp"

namespace qilin {

namespace {

namespace fs = std::filesystem;

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

bool same_nocase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lower(x) == lower(y); });
}

// Prefer the disc's spelling when more than one case variant exists.
// An alternate spelling still works when it is the only match of the right type.
fs::path entry_in(const fs::path& folder, std::string_view name, bool directory) {
    fs::path alternate;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string actual = utf8_path(it->path().filename());
        if (!same_nocase(actual, name)) continue;
        std::error_code entry_ec;
        const bool right_type = directory ? it->is_directory(entry_ec) : it->is_regular_file(entry_ec);
        if (!right_type || entry_ec) continue;
        if (actual == name) return it->path();
        if (alternate.empty() || it->path() < alternate) alternate = it->path();
    }
    return alternate;
}

fs::path file_in(const fs::path& folder, std::string_view name) { return entry_in(folder, name, false); }

// The same for many names of one folder, read once. (On a share each reading of it took a moment, and each name was one.)
class Listing {
public:
    explicit Listing(const fs::path& folder) {
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) entries_.emplace_back(utf8_path(it->path().filename()), *it);
    }
    fs::path file(std::string_view name) const {
        fs::path alternate;
        for (const auto& [actual, entry] : entries_) {
            std::error_code ec;
            if (!same_nocase(actual, name) || !entry.is_regular_file(ec) || ec) continue;
            if (actual == name) return entry.path();
            if (alternate.empty() || entry.path() < alternate) alternate = entry.path();
        }
        return alternate;
    }
    std::vector<fs::path> parts(std::string_view name) const {
        std::vector<fs::path> found;
        for (int n = 66600; n < 66700; ++n) {
            fs::path part = file(std::string(name) + "." + std::to_string(n));
            if (part.empty()) break;
            found.push_back(std::move(part));
        }
        return found;
    }

private:
    std::vector<std::pair<std::string, fs::directory_entry>> entries_;
};

fs::path folder_in(const fs::path& folder, std::string_view name) {
    return entry_in(folder, name, true);
}

// The owner's discs, as they are (docs/elf-analysis.md), and their programs as RPCS3 decrypts them.
constexpr KnownBuild kBuilds[] = {
    {"095ed6cb8e90538309b57662fb19da1ba2c4bdbac5fd40dc0be6122e76d4c0db",
     "Ridge Racer 7 (USA), BLUS30001, version 01.02: EBOOT.BIN as on the disc", true},
    // As RPCS3 0.0.43 writes it: the sections outside every segment (the names, .comment) are zero-filled.
    {"689f9704ee9dbd982c48de646f07d69c193a46513d75b6f95f20a206c7754831",
     "Ridge Racer 7 (USA), BLUS30001, version 01.02: the program decrypted by RPCS3", false},
    {"8aaf2a0ff5f42a68c17270726a9d4f3cf497c09c590e1e2833f3a2e7887bf3e6",
     "Ridge Racer 7 (Japan), BLJS10001, version 01.02: EBOOT.BIN as on the disc", true},
    {"18b39bb570d95373856cc29837ed3269ab3cf7b30916e6457e148694de522603",
     "Ridge Racer 7 (Japan), BLJS10001, version 01.02: the program decrypted by RPCS3", false},
    {"82ba7683c967e6be429f28383bcee86125450e35aa5b41668caeecafad3d6552",
     "Ridge Racer 7 (Asia), BCAS20001, version 01.00: EBOOT.BIN as on the disc", true},
    {"aa38a04a9e7de99b6919874c0307275fa619d8de86e035c755dc8965ac3156de",
     "Ridge Racer 7 (Asia), BCAS20001, version 01.00: the program decrypted by RPCS3", false},
    {"a92d3d1fbafad95cf29bf9d4bc7edb7ae42bbb7d81c53ec1a7247b0fa675846b",
     "Ridge Racer 7 (Europe), BCES00009, version 01.01: EBOOT.BIN as on the disc", true},
    {"5faa5af92202c4054fd095029a0a06b15fb303e53dd8e2e11288fb726a4b03d5",
     "Ridge Racer 7 (Europe), BCES00009, version 01.01: the program decrypted by RPCS3", false},
};

}  // namespace

const KnownBuild* known_build(std::string_view sha256) {
    for (const KnownBuild& b : kBuilds)
        if (b.sha256 == sha256) return &b;
    return nullptr;
}

std::string how_to_decrypt(const fs::path& self) {
    return utf8_path(self) +
           " is the game's program as the disc holds it: encrypted. This project has no PS3 keys and can't decrypt it.\n"
           "Make the decrypted program from your own disc once: in RPCS3, Utilities > Decrypt PS3 Binaries, choose this\n"
           "EBOOT.BIN, and it writes EBOOT.elf. Put EBOOT.elf beside EBOOT.BIN (in USRDIR) and run this again.";
}

// The decrypted program beside EBOOT.BIN: EBOOT.elf as RPCS3 names it (any case), else EBOOT.BIN.elf, as other
// decrypting tools name theirs.
static fs::path program_in(const fs::path& folder) {
    if (fs::path elf = file_in(folder, "EBOOT.elf"); !elf.empty()) return elf;
    return file_in(folder, "EBOOT.BIN.elf");
}

// The folder holding `p`, also for a name with no folder in it ("EBOOT.BIN", ".": their lexical parent is empty, which
// can't be opened, so nothing beside them was found).
static fs::path parent_of(const fs::path& p) {
    const fs::path lexical = p.parent_path();
    if (!lexical.empty() && p.filename() != "." && p.filename() != "..") return lexical;
    std::error_code ec;
    const fs::path whole = fs::weakly_canonical(fs::absolute(p, ec), ec);
    return ec ? lexical : whole.parent_path();
}

std::expected<GameFiles, std::string> find_game(const fs::path& given) {
    // A folder named with a separator at its end (as a shell's completion gives it: .../PS3_GAME/USRDIR/) is that folder:
    // its parent is the one above it. (Left as it was, USRDIR/'s parent was USRDIR itself: no PARAM.SFO was found, and
    // the disc's folder, /dev_bdvd, was taken to be PS3_GAME.)
    fs::path game = given.has_relative_path() && !given.has_filename() ? given.parent_path() : given;
    // (The current folder, "." or "..", by its own name: what is beside and above it is then found from it.)
    if (game.filename() == "." || game.filename() == "..") {
        std::error_code whole_ec;
        if (fs::path whole = fs::weakly_canonical(fs::absolute(game, whole_ec), whole_ec); !whole_ec) game = std::move(whole);
    }
    std::error_code ec;
    GameFiles files;
    if (fs::is_directory(game, ec)) {
        // The disc's folder, PS3_GAME, or USRDIR.
        fs::path ps3_game = folder_in(game, "PS3_GAME");
        fs::path usrdir = folder_in(ps3_game.empty() ? game : ps3_game, "USRDIR");
        // The folder above the disc's (where the copy was put, Downloads or Games, say): the one game folder in it.
        // (A choice one level too high said there was no PS3 game there.)
        if (ps3_game.empty() && usrdir.empty() && file_in(game, "EBOOT.BIN").empty() && program_in(game).empty()) {
            std::vector<fs::path> discs;
            for (fs::directory_iterator it(game, ec), end; !ec && it != end; it.increment(ec))
                if (std::error_code dir_ec; it->is_directory(dir_ec) && !folder_in(it->path(), "PS3_GAME").empty()) discs.push_back(it->path());
            if (discs.size() == 1) return find_game(discs.front());
            if (discs.size() > 1) {
                std::ranges::sort(discs);
                std::string names;
                for (const fs::path& d : discs) names += (names.empty() ? "" : ", ") + utf8_path(d.filename());
                return std::unexpected("no EBOOT.BIN in " + utf8_path(game) + " itself, and more than one game folder in it (" + names +
                                       "): give the one to use");
            }
        }
        if (ps3_game.empty() && !usrdir.empty()) ps3_game = game;
        // (PS3_GAME without its USRDIR: a copy cut short. It said there was no EBOOT.BIN in the folder given, and to give the
        // one holding PS3_GAME, which it was.)
        if (usrdir.empty() && !ps3_game.empty() && file_in(game, "EBOOT.BIN").empty() && program_in(game).empty())
            return std::unexpected(utf8_path(ps3_game) + " has no USRDIR folder, which holds the game's program and data: the copy is "
                                   "incomplete. Copy PS3_GAME from your disc again, whole.");
        if (usrdir.empty()) {
            usrdir = game;
            ps3_game = parent_of(game);
        }
        files.usrdir = usrdir;
        files.self = file_in(usrdir, "EBOOT.BIN");
        files.elf = program_in(usrdir);
        files.sfo = file_in(ps3_game, "PARAM.SFO");
        if (files.self.empty() && files.elf.empty())
            return std::unexpected("no EBOOT.BIN or EBOOT.elf in " + utf8_path(usrdir) +
                                   " (give the disc's folder, the one holding PS3_GAME)");
        return files;
    }
    if (!fs::is_regular_file(game, ec)) return std::unexpected("cannot open " + utf8_path(game));
    const fs::path folder = parent_of(game);
    if (same_nocase(utf8_path(game.filename()), "PARAM.SFO")) {
        files.sfo = game;
        return files;
    }
    // (Its first bytes only: a whole RR7.DAT given by mistake was read into memory, 5 GB, to say it isn't a program.)
    std::vector<uint8_t> head(4);
    {
        std::ifstream in(game, std::ios::binary);
        if (!in) return std::unexpected("cannot open " + utf8_path(game));
        in.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
        head.resize(static_cast<size_t>(in.gcount()));
    }
    if (Self::is_self(head)) {
        files.self = game;
        files.elf = program_in(folder);
    } else {
        files.elf = game;
        files.self = file_in(folder, "EBOOT.BIN");
    }
    files.usrdir = folder;
    files.sfo = file_in(parent_of(folder), "PARAM.SFO");
    return files;
}

namespace {

// The disc's folder (the one holding PS3_GAME), from the game's own files' folder.
fs::path disc_folder(const GameFiles& files) {
    if (files.usrdir.empty()) return {};
    std::error_code ec;
    fs::path usrdir = fs::weakly_canonical(files.usrdir, ec);
    if (ec) usrdir = files.usrdir;
    const fs::path ps3_game = usrdir.parent_path();
    return same_nocase(utf8_path(ps3_game.filename()), "PS3_GAME") ? ps3_game.parent_path() : usrdir;
}

}  // namespace

// This port's data folder, as qilin::host::user_folder (host/src/paths.cpp) finds it, without making it.
fs::path user_data_folder() {
    if (fs::path p = env_path("RIDGERACER7_SAVE_DIR"); !p.empty()) return p;
    if (fs::path p = env_path("QILIN_SAVE_DIR"); !p.empty()) return p;  // (the launcher's)
#if defined(_WIN32)
    // (As the game finds it: the profile's AppData\Local when a launcher's environment leaves LOCALAPPDATA out.)
    fs::path base = env_path("LOCALAPPDATA");
    if (const fs::path profile = env_path("USERPROFILE"); base.empty() && !profile.empty()) base = profile / "AppData" / "Local";
#elif defined(QILIN_IOS)
    const fs::path home = env_path("HOME"), base = home.empty() ? fs::path() : home / "Documents";
#elif defined(__APPLE__)
    const fs::path home = env_path("HOME"), base = home.empty() ? fs::path() : home / "Library" / "Application Support";
#else
    fs::path base = env_path("XDG_DATA_HOME");
    if (!base.is_absolute()) base.clear();
    if (const fs::path home = env_path("HOME"); base.empty() && !home.empty()) base = home / ".local" / "share";
#endif
    return base.empty() ? fs::path() : base / "qilin" / "ridgeracer7";
}

std::vector<fs::path> flash_candidates(const GameFiles& files) {
    std::vector<fs::path> out;
    if (const fs::path disc = disc_folder(files); !disc.empty()) {
        out.push_back(disc / "dev_flash");
        // (PS3_GAME itself was the folder chosen: "Play on iPad" put the fonts in it.)
        if (const fs::path ps3_game = files.usrdir.parent_path(); same_nocase(utf8_path(ps3_game.filename()), "PS3_GAME")) out.push_back(ps3_game / "dev_flash");
        const fs::path beside = disc.parent_path();
        out.push_back(beside / "RPCS3" / "dev_flash");
        out.push_back(beside / "rpcs3" / "dev_flash");  // (the same folder where names ignore case)
        out.push_back(beside / "dev_flash");  // (iPadOS: Documents/dev_flash, beside the game's folder there)
        // The disc's folder in a folder of games (ROM, Games: ...), with RPCS3 beside that.
        out.push_back(beside.parent_path() / "RPCS3" / "dev_flash");
        out.push_back(beside.parent_path() / "rpcs3" / "dev_flash");
    }
    if (const fs::path config = env_path("RPCS3_CONFIG_DIR"); !config.empty()) out.push_back(config / "dev_flash");
#if defined(__APPLE__)
    if (const fs::path home = env_path("HOME"); !home.empty()) out.push_back(home / "Library" / "Application Support" / "rpcs3" / "dev_flash");
#elif !defined(_WIN32)
    const fs::path home = env_path("HOME");
    if (const fs::path config = env_path("XDG_CONFIG_HOME"); config.is_absolute()) out.push_back(config / "rpcs3" / "dev_flash");
    if (!home.empty()) {
        out.push_back(home / ".config" / "rpcs3" / "dev_flash");
        out.push_back(home / ".var" / "app" / "net.rpcs3.RPCS3" / "config" / "rpcs3" / "dev_flash");  // the Flatpak's
    }
#endif
    if (const fs::path data = user_data_folder(); !data.empty()) out.push_back(data / "dev_flash");
    return out;
}

std::vector<fs::path> rpcs3_folders(const GameFiles& files, const fs::path& data_folder) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const fs::path& flash : flash_candidates(files)) {
        const fs::path folder = flash.parent_path();
        const auto is = [&](const fs::path& other) { return !other.empty() && fs::equivalent(folder, other, ec); };
        if (!fs::is_directory(flash, ec) && !fs::is_directory(folder / "dev_hdd0", ec)) continue;
        if (is(data_folder) || is(disc_folder(files)) || is(files.usrdir.parent_path()) || is(files.elf.parent_path()) || std::ranges::any_of(out, is)) continue;
        out.push_back(folder);
    }
    return out;
}

bool holds_game_fonts(const fs::path& flash) {
    // font.cpp's kFontSets: the files of the one set the game opens.
    std::error_code ec;
    for (const char* name : {"SCE-PS3-NR-R-JPN.TTF", "SCE-PS3-NR-R-EXT.TTF"})
        if (!fs::is_regular_file(flash / "data" / "font" / name, ec)) return false;
    return true;
}

fs::path find_flash(const GameFiles& files) {
    for (const fs::path& p : flash_candidates(files))
        if (holds_game_fonts(p)) return p;
    // The game's folder in RPCS3's own, in its "games": the fonts are two up. For the fonts alone: where RPCS3 is asked to make
    // EBOOT.elf (flash_candidates) is no wider for it.
    if (const fs::path disc = disc_folder(files); !disc.empty())
        if (const fs::path around = disc.parent_path().parent_path() / "dev_flash"; holds_game_fonts(around)) return around;
    return {};
}

std::string how_to_get_fonts() {
#if defined(QILIN_IOS)
    // The iPad has no RPCS3: the folder comes from the player's computer, where flash_candidates' first two places are
    // the game's folder (copied with it by the Mac app's "Play on iPad") and the app's Documents beside it.
    return "The game needs the PS3's own fonts, which are in the PS3's system software, and they weren't found on this iPad. On your "
           "computer, install the system software in RPCS3 once (File > Install Firmware, with Sony's PS3UPDAT.PUP): RPCS3 puts it in a "
           "folder named dev_flash (on a Mac, in your home folder's Library/Application Support/rpcs3; the game needs its data/font "
           "folder). Copy that dev_flash folder into your game folder, beside PS3_GAME, and choose Play on iPad in the Mac app again; or "
           "copy dev_flash with the Files app into this app's folder (On My iPad, Ridge Racer 7), either into the game's folder beside "
           "PS3_GAME or beside the game's folder. Then press Check again.";
#else
    std::string text =
        "The game needs the PS3's own fonts, which are in the PS3's system software, and they weren't found. Install the system software in "
        "RPCS3 once: download the PS3 system software update (PS3UPDAT.PUP) from PlayStation's website, then in RPCS3 choose File > "
        "Install Firmware and pick that file. RPCS3 puts it in a folder named dev_flash";
#if defined(_WIN32)
    text += " beside rpcs3.exe. Copy that dev_flash folder into your game folder, beside PS3_GAME, then choose the game folder again.";
#elif defined(__APPLE__)
    text += " in your home folder's Library/Application Support/rpcs3, where it is found by itself: choose the game folder again once it is "
            "installed (or copy dev_flash into your game folder, beside PS3_GAME).";
#else
    text += " in ~/.config/rpcs3 (the Flatpak's in ~/.var/app/net.rpcs3.RPCS3/config/rpcs3), where it is found by itself: choose the game "
            "folder again once it is installed (or copy dev_flash into your game folder, beside PS3_GAME).";
#endif
    return text;
#endif
}

std::vector<fs::path> split_parts(const fs::path& usrdir, std::string_view name) { return Listing(usrdir).parts(name); }

uint64_t known_disc_file_size(std::string_view sha256, std::string_view name) {
    if (sha256 != "689f9704ee9dbd982c48de646f07d69c193a46513d75b6f95f20a206c7754831" &&
        sha256 != "18b39bb570d95373856cc29837ed3269ab3cf7b30916e6457e148694de522603")
        return 0;
    struct Size {
        std::string_view name;
        uint64_t bytes;
    };
    for (const Size& s : {Size{"RR7.DAT", 5231794176}, Size{"BGM.nub", 615863504}, Size{"Game_DJ.nub", 152147600}, Size{"title.pam", 73951232},
                          Size{"title2.pam", 76324864}, Size{"intro.pam", 164446208}, Size{"ending.pam", 614176768}, Size{"auroravision.pam", 59576320},
                          Size{"e3.pam", 151226368}, Size{"menu.pam", 49606656}})
        if (s.name == name) return s.bytes;
    return 0;
}

std::string short_disc_files(const fs::path& usrdir, std::string_view sha256) {
    std::string names;
    if (!known_disc_file_size(sha256, "RR7.DAT")) return names;
    const Listing listing(usrdir);
    for (const std::string_view name : kDiscFiles) {
        std::error_code ec;
        const uint64_t whole = known_disc_file_size(sha256, name);
        const fs::path file = name == "RR7.DAT" ? fs::path() : listing.file(name);
        if (!whole || file.empty()) continue;
        if (const uint64_t size = fs::file_size(file, ec); !ec && size < whole) names += (names.empty() ? "" : ", ") + std::string(name);
    }
    return names;
}

std::string check_disc_files(const fs::path& usrdir, uint64_t archive_size, std::string* longer) {
    const Listing listing(usrdir);
    std::string problems, missing;
    const auto add = [&](const std::string& text) { problems += (problems.empty() ? "" : "\n") + text; };
    std::error_code ec;
    for (const std::string_view name : kDiscFiles) {
        const fs::path file = listing.file(name);
        const auto parts = file.empty() ? listing.parts(name) : std::vector<fs::path>();
        if (file.empty() && parts.empty()) {
            missing += (missing.empty() ? "" : ", ") + std::string(name);
            continue;
        }
        uint64_t size = 0;
        if (parts.empty()) size = fs::file_size(file, ec);
        for (const fs::path& part : parts) {
            const uint64_t here = fs::file_size(part, ec);
            if (ec) break;
            if (!here) {
                size = 0;
                break;
            }
            size += here;
        }
        if (ec) {
            add(std::string(name) + " can't be read (" + ec.message() + "): another program may hold it, or the folder's permissions "
                "keep it out. Close that program, or copy PS3_GAME again to a folder of your own.");
            continue;
        }
        if (size == 0) {
            add(std::string(name) + " is empty: the copy is incomplete. Copy PS3_GAME from your disc again, whole.");
            continue;
        }
        if (archive_size && same_nocase(name, "RR7.DAT") && size < archive_size)
            add("RR7.DAT" + (parts.empty() ? std::string() : ", in " + std::to_string(parts.size()) + " parts,") + " is " + std::to_string(size) +
                " bytes, and the game's own directory of it says " + std::to_string(archive_size) +
                ": the copy is incomplete (a copy to a FAT32 drive stops at 4 GB). Copy PS3_GAME from your disc again, whole, to an NTFS or "
                "exFAT drive.");
        // (Passed before, and then the game asked for it for ever behind a black window.)
        else if (archive_size && same_nocase(name, "RR7.DAT") && size > archive_size) {
            const std::string text = "RR7.DAT is " + std::to_string(size) + " bytes, longer than the " + std::to_string(archive_size) +
                                     " the game's own directory of it says: it is another release's, or changed. Copy PS3_GAME from your disc again, whole.";
            if (longer) *longer = text;
            else add(text);
        }
    }
    if (!missing.empty())
        add("Missing from " + utf8_path(usrdir) + ": " + missing + ". Copy PS3_GAME from your disc again, whole.");
    return problems;
}

bool is_edat_name(std::string_view name) { return name.size() > 5 && same_nocase(name.substr(name.size() - 5), ".edat"); }

bool is_encrypted_edat(std::span<const uint8_t> head) { return head.size() >= 4 && std::memcmp(head.data(), "NPD", 4) == 0; }

std::optional<EdatHeader> edat_header(const fs::path& edat) {
    std::ifstream in(edat, std::ios::binary);
    uint8_t head[0x40] = {};
    in.read(reinterpret_cast<char*>(head), sizeof head);
    if (in.gcount() != static_cast<std::streamsize>(sizeof head) || !is_encrypted_edat(head)) return std::nullopt;
    const auto word = [&](size_t at) { return uint32_t{head[at]} << 24 | uint32_t{head[at + 1]} << 16 | uint32_t{head[at + 2]} << 8 | head[at + 3]; };
    EdatHeader header{word(4), word(8), word(12), {}};
    for (size_t at = 0x10; at < 0x40 && head[at]; ++at) {
        // (Letters, digits, '-' and '_' only: anything else is no content ID, and isn't put in a message or a file name.)
        const char c = static_cast<char>(head[at]);
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            header.content_id.clear();
            break;
        }
        header.content_id += c;
    }
    return header;
}

fs::path find_rap(const fs::path& root, std::string_view content_id) {
    if (content_id.empty()) return {};
    const std::string name = std::string(content_id) + ".rap";
    std::error_code ec;
    for (const fs::path& homes : {root / "dev_hdd0" / "home", root / "home"})
        for (fs::directory_iterator it(homes, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code entry_ec;
            if (const fs::path rap = it->path() / "exdata" / native_path(name); fs::is_regular_file(rap, entry_ec)) return rap;
        }
    return {};
}

std::string how_to_decrypt_content(const fs::path& edat) {
    return utf8_path(edat) +
           " is downloadable content as the PlayStation Store delivers it: encrypted (an EDAT file). This project has no PS3 keys and "
           "can't decrypt it. Install the content in RPCS3 (its .pkg, and its .rap licence if it came with one: RPCS3's File > Install "
           "Packages/Raps/Edats), then run\n  qilin dlc <your RPCS3 folder>\nonce: it has RPCS3 decrypt each file and puts the copies "
           "where this game looks for them.";
}

std::vector<ListedName> content_listing(std::span<const std::string> names) {
    const auto decrypted = [](std::string_view name) {
        return name.size() > kDecryptedSuffix.size() && same_nocase(name.substr(name.size() - kDecryptedSuffix.size()), kDecryptedSuffix) &&
               is_edat_name(name.substr(0, name.size() - kDecryptedSuffix.size()));
    };
    std::vector<ListedName> out;
    for (size_t i = 0; i < names.size(); ++i) {
        const std::string_view name = names[i];
        if (!decrypted(name)) {
            out.push_back({names[i], i});
            continue;
        }
        const std::string_view shown = name.substr(0, name.size() - kDecryptedSuffix.size());
        if (std::ranges::any_of(names, [&](const std::string& other) { return same_nocase(other, shown); })) continue;
        out.push_back({std::string(shown), i});
    }
    std::ranges::sort(out, {}, &ListedName::shown);
    return out;
}

namespace {

// Whether a decrypted copy is there with nothing in it: RPCS3 stopped as it made it.
bool empty_file(const fs::path& path) {
    std::error_code ec;
    const uint64_t size = fs::file_size(path, ec);
    return !ec && size == 0;
}

// Whether the file starts as an encrypted EDAT; false too if it can't be read (the open says why).
bool encrypted_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    uint8_t head[4] = {};
    in.read(reinterpret_cast<char*>(head), sizeof head);
    return in.gcount() == static_cast<std::streamsize>(sizeof head) && is_encrypted_edat(head);
}

fs::path with_decrypted_suffix(fs::path edat) {
    edat += std::string(kDecryptedSuffix);
    return edat;
}

}  // namespace

ContentKind content_kind(std::string_view name) {
    if (name.size() > kDecryptedSuffix.size() && same_nocase(name.substr(name.size() - kDecryptedSuffix.size()), kDecryptedSuffix))
        name.remove_suffix(kDecryptedSuffix.size());
    if (!is_edat_name(name)) return ContentKind::other;
    struct Prefix {
        std::string_view text;
        int count;
        ContentKind kind;
    };
    for (const Prefix& p : {Prefix{"BGM00000000000", 20, ContentKind::music}, Prefix{"STICKER0000000", 80, ContentKind::sticker},
                            Prefix{"EVENT000000000", 25, ContentKind::event}}) {
        if (!name.starts_with(p.text) || name.size() < p.text.size() + 2) continue;
        const char tens = name[p.text.size()], ones = name[p.text.size() + 1];
        if (tens < '0' || tens > '9' || ones < '0' || ones > '9') continue;
        if ((tens - '0') * 10 + (ones - '0') < p.count) return p.kind;
    }
    return ContentKind::other;
}

bool is_system_litter(std::string_view name) { return name.starts_with('.') || same_nocase(name, "desktop.ini") || same_nocase(name, "Thumbs.db"); }

bool content_readable(const fs::path& edat) {
    std::error_code ec;
    const fs::path plain = with_decrypted_suffix(edat);
    if (fs::is_regular_file(plain, ec)) return !empty_file(plain) && !encrypted_file(plain);
    return !encrypted_file(edat);
}

ContentReport check_content(const fs::path& hdd) {
    ContentReport report;
    const fs::path right = hdd / "game" / std::string(kContentFolder) / "USRDIR";
    std::error_code ec;
    size_t encrypted = 0, unknown = 0, misplaced = 0, raps = 0;
    std::string unknown_name, licence;
    fs::path misplaced_in, rap_in;
    // (Only as deep as a console's own folders go, and the folder the game reads told from the others by its path.)
    for (fs::recursive_directory_iterator it(hdd, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        if (it.depth() >= 4) it.disable_recursion_pending();
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec)) continue;
        std::string name;
        try {
            name = utf8_path(it->path().filename());
        } catch (const std::system_error&) {
            continue;  // (a name with no UTF-8 spelling is none of the game's)
        }
        if (name.starts_with("._")) continue;  // (a Mac's twin of the file beside it)
        if (name.size() > 4 && same_nocase(std::string_view(name).substr(name.size() - 4), ".rap")) {
            if (++raps == 1) rap_in = it->path().parent_path();
            continue;
        }
        const bool copy = name.size() > kDecryptedSuffix.size() && same_nocase(std::string_view(name).substr(name.size() - kDecryptedSuffix.size()), kDecryptedSuffix);
        fs::path edat = it->path();
        if (copy) {
            const std::string plain_name = name.substr(0, name.size() - kDecryptedSuffix.size());
            edat.replace_filename(native_path(plain_name));
            if (!is_edat_name(plain_name) || fs::exists(edat, entry_ec)) continue;  // (counted by its EDAT)
        } else if (!is_edat_name(name)) {
            continue;
        }
        const ContentKind kind = content_kind(name);
        if (it->path().parent_path() != right) {
            if (kind != ContentKind::other && ++misplaced == 1) misplaced_in = it->path().parent_path();
        } else if (kind == ContentKind::other) {
            if (++unknown == 1) unknown_name = name;
        } else if (!content_readable(edat)) {
            if (++encrypted == 1) {
                if (const auto header = edat_header(edat); header && !header->content_id.empty())
                    licence = header->licence == kEdatLicenceRap    ? " Their licence is a .rap file, " + header->content_id + ".rap."
                              : header->licence == kEdatLicenceFree ? " They are free content (" + header->content_id + "), whose key RPCS3 asks for."
                                                                    : " Their content ID is " + header->content_id + ".";
            }
        } else {
            ++(kind == ContentKind::music ? report.music : kind == ContentKind::sticker ? report.stickers : report.events);
        }
    }
    const std::string fix = " In the launcher, click Unlock the music DLC with RPCS3 (or run  qilin dlc <your RPCS3 folder>  from the download's kit "
                            "folder), then start the game again.";
    const std::string elsewhere_fix = " Run  qilin dlc <your RPCS3 folder>  (qilin is in the download's kit folder), then start the game again.";
    if (encrypted)
        report.problems.push_back(std::to_string(encrypted) + " downloadable content file(s) in " + utf8_path(right) +
                                  " are still encrypted, and only RPCS3 can decrypt them (copying the .edat and .rap files isn't enough): the game leaves "
                                  "them out, and DISC 2: Net DISC stays greyed out without any music." + licence + fix);
    // (A .rap copied in beside the content, as a player did for issue 9: only RPCS3 can use it.)
    if (raps && encrypted)
        report.problems.push_back(std::to_string(raps) + " .rap licence file(s) in " + utf8_path(rap_in) +
                                  " do nothing here: this game has no PS3 keys and can't use a licence itself. Install each .rap in RPCS3 (File > "
                                  "Install Packages/Raps/Edats), check that the content plays there, then run  qilin dlc <your RPCS3 folder>.");
    if (misplaced)
        report.problems.push_back(std::to_string(misplaced) + " downloadable content file(s) are in " + utf8_path(misplaced_in) +
                                  ", where the game doesn't look: it reads only " + utf8_path(right) + "." + elsewhere_fix);
    if (unknown)
        report.problems.push_back(std::to_string(unknown) + " .edat file(s) in " + utf8_path(right) + " (" + unknown_name +
                                  ") have names the game passes over: it takes BGM00000000000NN, STICKER0000000NN and EVENT000000000NN. Keep the "
                                  "names the content's package gave them.");
    return report;
}

std::expected<Elf, std::string> load_game_elf(const GameFiles& files) {
    if (files.elf.empty()) {
        if (files.self.empty()) return std::unexpected(std::string("no program to read"));
        return std::unexpected(how_to_decrypt(files.self));
    }
    auto elf = Elf::load(files.elf);
    if (!elf) return elf;
    if (!files.self.empty()) {
        auto self = Self::load(files.self, false);
        if (!self) return std::unexpected(self.error());
        if (const std::string what = differs_from(*self, elf->layout()); !what.empty())
            return std::unexpected(utf8_path(files.elf) + " is not the program in " + utf8_path(files.self) + ": they differ in " + what);
    }
    return elf;
}

}  // namespace qilin
