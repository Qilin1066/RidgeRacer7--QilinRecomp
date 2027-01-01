// The game, however the player holds their copy: the disc's folder (the one
// holding PS3_GAME), PS3_GAME or USRDIR inside it, EBOOT.BIN, or the
// decrypted program itself. Runtime code: no std::format.
#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "elf.hpp"

namespace qilin {

struct GameFiles {
    std::filesystem::path usrdir;  // the game's own files (EBOOT.BIN, its data); empty if only a file was given
    std::filesystem::path sfo;     // PARAM.SFO, if found
    std::filesystem::path self;    // EBOOT.BIN, if found
    std::filesystem::path elf;     // the decrypted program, if found
};

// Finds the files; fails only if `game` isn't there or holds none of them.
std::expected<GameFiles, std::string> find_game(const std::filesystem::path& game);

// The decrypted program. With only EBOOT.BIN there, the error says how to
// make it. With both, the ELF must be that EBOOT.BIN's program.
std::expected<Elf, std::string> load_game_elf(const GameFiles& files);

// The builds this port knows, by SHA-256. `self`: of EBOOT.BIN as it is on
// the disc; otherwise of the decrypted program.
struct KnownBuild {
    std::string_view sha256, name;
    bool self;
};
const KnownBuild* known_build(std::string_view sha256);

// What to tell a player who has only the encrypted program.
std::string how_to_decrypt(const std::filesystem::path& self);

// The console's system software (a dev_flash folder, as RPCS3 makes it when it installs Sony's PS3UPDAT.PUP), for the
// console's own fonts. Where it is looked for, in order: in the disc's folder (beside PS3_GAME); in an RPCS3 folder
// beside the disc's folder, or beside it directly; in an RPCS3 folder beside the folder holding the disc's (a folder
// of games); in RPCS3's own folder where the system has a standard one
// (RPCS3_CONFIG_DIR if set; Linux: $XDG_CONFIG_HOME/rpcs3 or ~/.config/rpcs3, and the Flatpak's; macOS:
// ~/Library/Application Support/rpcs3); and in this port's data folder (qilin/ridgeracer7, where qilin::host::user_folder
// finds it, RIDGERACER7_SAVE_DIR too). Windows' RPCS3 keeps it beside rpcs3.exe, which can be anywhere: that is what
// the places beside the game and the data folder are for.
std::vector<std::filesystem::path> flash_candidates(const GameFiles& files);
// The folders of RPCS3's there are among those: the ones that hold its dev_flash or dev_hdd0, but for the game's own folder
// and `data_folder`.
std::vector<std::filesystem::path> rpcs3_folders(const GameFiles& files, const std::filesystem::path& data_folder);
// Whether `flash` holds the fonts the game opens (font.cpp's font set 0x101).
bool holds_game_fonts(const std::filesystem::path& flash);
// The first candidate that holds them; empty if none does.
std::filesystem::path find_flash(const GameFiles& files);
// What to tell a player whose fonts weren't found: how to install the system software with RPCS3, and where it may go.
std::string how_to_get_fonts();

// The disc's files the game reads, as its program names them: the archive, the two sound banks and the seven films.
// Without one the game doesn't stop: it asks for the file again and again, and its window stays black (GitHub issue 2).
inline constexpr std::string_view kDiscFiles[] = {"RR7.DAT",   "BGM.nub",          "Game_DJ.nub", "title.pam", "title2.pam",
                                                  "intro.pam", "ending.pam", "auroravision.pam", "e3.pam",      "menu.pam"};
// The parts of a disc file split as a PS3 or a copying tool leaves one over 4 GB on a FAT32 drive (RR7.DAT.66600, .66601, ...),
// in their order; none if there are none. The game reads them as the one file (fs.cpp).
std::vector<std::filesystem::path> split_parts(const std::filesystem::path& usrdir, std::string_view name);
// What is wrong with the disc's files in `usrdir` (PS3_GAME/USRDIR), and what to do; empty if nothing is. A file missing,
// or empty, or a part of it empty; with `archive_size` (the size the program's own directory of RR7.DAT gives, if known), an
// RR7.DAT of another size, whole or in parts. `longer`: given, one that is longer is said there and not in the answer (a release whose
// disc nobody here has measured may have more behind what its directory names).
std::string check_disc_files(const std::filesystem::path& usrdir, uint64_t archive_size = 0, std::string* longer = nullptr);
// The length of a disc file where the program's disc is known and has been measured (the American and the Japanese, which are the
// same), else 0. `sha256`: the decrypted program's.
uint64_t known_disc_file_size(std::string_view sha256, std::string_view name);
// The music and films in `usrdir` shorter than their disc's ("BGM.nub, intro.pam"): a copy cut short plays, and then stops. Empty
// if there are none, or the disc isn't known.
std::string short_disc_files(const std::filesystem::path& usrdir, std::string_view sha256);

// This port's data folder (qilin/ridgeracer7 in the per-user application data, or RIDGERACER7_SAVE_DIR), as
// qilin::host::user_folder finds it, without making it; empty if the system names none.
std::filesystem::path user_data_folder();

// ---- Downloadable content ----
//
// What the PlayStation Store sold for the game (the music packs, stickers, events) is installed in the game's folder on
// the hard disk, /dev_hdd0/game/BLJS10001 (both releases' programs name the Japanese one), as EDAT files: encrypted,
// "NPD\0" at their start, and decrypted by the console as the game reads them. This project has no PS3 keys: RPCS3
// decrypts each file once (`rpcs3 --decrypt X.edat` writes X.edat.unedat beside it, with the licence RPCS3 holds), and
// the runtime reads that copy wherever the game opens X.edat. `qilin dlc` does it for the player.
inline constexpr std::string_view kContentFolder = "BLJS10001";
inline constexpr std::string_view kDecryptedSuffix = ".unedat";
// Whether a file's name ends in ".edat" (in any case).
bool is_edat_name(std::string_view name);
// Whether a file's first bytes are an EDAT's header (encrypted).
bool is_encrypted_edat(std::span<const uint8_t> head);
// An EDAT's plain header (its first 0x40 bytes, before anything encrypted): "NPD\0", then big-endian words for the format's
// version and the licence (1 network, 2 a .rap licence file, 3 free: the key comes from the game), the type, and the
// content ID (up to 48 characters, as the PlayStation Store names the package: "JP0700-BLJS10001_00-..."). Nothing is
// decrypted to read it; nullopt if the file isn't an EDAT or can't be read.
struct EdatHeader {
    uint32_t version = 0, licence = 0, type = 0;
    std::string content_id;
};
inline constexpr uint32_t kEdatLicenceNetwork = 1, kEdatLicenceRap = 2, kEdatLicenceFree = 3;
std::optional<EdatHeader> edat_header(const std::filesystem::path& edat);
// The .rap licence file RPCS3 holds for `content_id` (installed in <dev_hdd0>/home/<user>/exdata/<content ID>.rap), under
// `root` (RPCS3's folder, or its dev_hdd0); empty if there is none.
std::filesystem::path find_rap(const std::filesystem::path& root, std::string_view content_id);
// What to tell a player whose content is still encrypted.
std::string how_to_decrypt_content(const std::filesystem::path& edat);
// A folder's names as the game is shown them, in name order: X.edat.unedat (any case) as X.edat, and once, if X.edat is
// there too. `index` is the name's place in `names`, the file the shown name stands for.
struct ListedName {
    std::string shown;
    size_t index = 0;
};
std::vector<ListedName> content_listing(std::span<const std::string> names);
// What a file's name says to the game, which reads only this much of it (0x1b3f8 to 0x1ba80 in the USA program): one of
// three prefixes, then two digits: BGM00000000000NN (DISC 2's music, 0 to 19), STICKER0000000NN (0 to 79), EVENT000000000NN
// (0 to 24). RPCS3's decrypted copies (X.edat.unedat) count as X.edat. `other`: a name the game passes over.
enum class ContentKind { other, music, sticker, event };
ContentKind content_kind(std::string_view name);
// Whether a file is what a system leaves in a folder of its own accord: hidden (a Mac's "._" twins and .DS_Store), a desktop.ini, a
// Thumbs.db.
bool is_system_litter(std::string_view name);
// Whether the EDAT file (or its name's decrypted copy beside it) can be read as it is: false if only encrypted, or if the copy is empty.
bool content_readable(const std::filesystem::path& edat);
// The downloadable content in this port's hard disk (`hdd`, its dev_hdd0), for the log and the player: how much the game
// will be offered, and what is wrong with the rest (a sentence each; empty if nothing is, or there is no content).
struct ContentReport {
    size_t music = 0, stickers = 0, events = 0;
    std::vector<std::string> problems;
};
ContentReport check_content(const std::filesystem::path& hdd);

}  // namespace qilin
