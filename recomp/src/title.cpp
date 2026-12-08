#include "title.hpp"

#include <algorithm>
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

// A file in `folder` by name, whatever its letters' case (a disc's names are
// upper case; tools that write beside them don't always keep to that).
fs::path file_in(const fs::path& folder, std::string_view name) {
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec) && same_nocase(utf8_path(it->path().filename()), name)) return it->path();
    return {};
}

fs::path folder_in(const fs::path& folder, std::string_view name) {
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_directory(ec) && same_nocase(utf8_path(it->path().filename()), name)) return it->path();
    return {};
}

// The one build so far: the owner's disc, as it is (docs/elf-analysis.md).
// The decrypted program's hash joins it when the first analysis records it.
constexpr KnownBuild kBuilds[] = {
    {"095ed6cb8e90538309b57662fb19da1ba2c4bdbac5fd40dc0be6122e76d4c0db",
     "Ridge Racer 7 (USA), BLUS30001, version 01.02: EBOOT.BIN as on the disc", true},
    // As RPCS3 0.0.43 writes it: the sections outside every segment (the names, .comment) are zero-filled.
    {"689f9704ee9dbd982c48de646f07d69c193a46513d75b6f95f20a206c7754831",
     "Ridge Racer 7 (USA), BLUS30001, version 01.02: the program decrypted by RPCS3", false},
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

std::expected<GameFiles, std::string> find_game(const fs::path& game) {
    std::error_code ec;
    GameFiles files;
    if (fs::is_directory(game, ec)) {
        // The disc's folder, PS3_GAME, or USRDIR.
        fs::path ps3_game = folder_in(game, "PS3_GAME");
        fs::path usrdir = folder_in(ps3_game.empty() ? game : ps3_game, "USRDIR");
        if (ps3_game.empty() && !usrdir.empty()) ps3_game = game;
        if (usrdir.empty()) {
            usrdir = game;
            ps3_game = game.parent_path();
        }
        files.usrdir = usrdir;
        files.self = file_in(usrdir, "EBOOT.BIN");
        files.elf = file_in(usrdir, "EBOOT.elf");
        files.sfo = file_in(ps3_game, "PARAM.SFO");
        if (files.self.empty() && files.elf.empty())
            return std::unexpected("no EBOOT.BIN or EBOOT.elf in " + utf8_path(usrdir) +
                                   " (give the disc's folder, the one holding PS3_GAME)");
        return files;
    }
    if (!fs::is_regular_file(game, ec)) return std::unexpected("cannot open " + utf8_path(game));
    const fs::path folder = game.parent_path();
    if (same_nocase(utf8_path(game.filename()), "PARAM.SFO")) {
        files.sfo = game;
        return files;
    }
    auto head = read_file(game);
    if (!head) return std::unexpected(head.error());
    if (Self::is_self(*head)) {
        files.self = game;
        files.elf = file_in(folder, "EBOOT.elf");
    } else {
        files.elf = game;
        files.self = file_in(folder, "EBOOT.BIN");
    }
    files.usrdir = folder;
    files.sfo = file_in(folder.parent_path(), "PARAM.SFO");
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
#if defined(_WIN32)
    const fs::path base = env_path("LOCALAPPDATA");
#elif defined(QILIN_IOS)
    const fs::path home = env_path("HOME"), base = home.empty() ? fs::path() : home / "Documents";
#elif defined(__APPLE__)
    const fs::path home = env_path("HOME"), base = home.empty() ? fs::path() : home / "Library" / "Application Support";
#else
    fs::path base = env_path("XDG_DATA_HOME");
    if (const fs::path home = env_path("HOME"); base.empty() && !home.empty()) base = home / ".local" / "share";
#endif
    return base.empty() ? fs::path() : base / "qilin" / "ridgeracer7";
}

std::vector<fs::path> flash_candidates(const GameFiles& files) {
    std::vector<fs::path> out;
    if (const fs::path disc = disc_folder(files); !disc.empty()) {
        out.push_back(disc / "dev_flash");
        const fs::path beside = disc.parent_path();
        out.push_back(beside / "RPCS3" / "dev_flash");
        out.push_back(beside / "rpcs3" / "dev_flash");  // (the same folder where names ignore case)
        out.push_back(beside / "dev_flash");  // (iPadOS: Documents/dev_flash, beside the game's folder there)
    }
    if (const fs::path config = env_path("RPCS3_CONFIG_DIR"); !config.empty()) out.push_back(config / "dev_flash");
#if defined(__APPLE__)
    if (const fs::path home = env_path("HOME"); !home.empty()) out.push_back(home / "Library" / "Application Support" / "rpcs3" / "dev_flash");
#elif !defined(_WIN32)
    const fs::path home = env_path("HOME");
    if (const fs::path config = env_path("XDG_CONFIG_HOME"); !config.empty()) out.push_back(config / "rpcs3" / "dev_flash");
    if (!home.empty()) {
        out.push_back(home / ".config" / "rpcs3" / "dev_flash");
        out.push_back(home / ".var" / "app" / "net.rpcs3.RPCS3" / "config" / "rpcs3" / "dev_flash");  // the Flatpak's
    }
#endif
    if (const fs::path data = user_data_folder(); !data.empty()) out.push_back(data / "dev_flash");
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

bool is_edat_name(std::string_view name) { return name.size() > 5 && same_nocase(name.substr(name.size() - 5), ".edat"); }

bool is_encrypted_edat(std::span<const uint8_t> head) { return head.size() >= 4 && std::memcmp(head.data(), "NPD", 4) == 0; }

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

std::expected<Elf, std::string> load_game_elf(const GameFiles& files) {
    if (files.elf.empty()) {
        if (files.self.empty()) return std::unexpected(std::string("no program to read"));
        return std::unexpected(how_to_decrypt(files.self));
    }
    auto elf = Elf::load(files.elf);
    if (!elf) return elf;
    if (!files.self.empty()) {
        auto self = Self::load(files.self);
        if (!self) return std::unexpected(self.error());
        if (const std::string what = differs_from(*self, elf->layout()); !what.empty())
            return std::unexpected(utf8_path(files.elf) + " is not the program in " + utf8_path(files.self) + ": they differ in " + what);
    }
    return elf;
}

}  // namespace qilin
