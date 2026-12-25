// `qilin dlc`: the player's downloadable content, from RPCS3 into this port's hard disk (title.hpp, "Downloadable
// content"). Tool code: std::format is fine here.
//
// What the PlayStation Store sold for Ridge Racer 7 installs into /dev_hdd0/game/BLJS10001: a PARAM.SFO and, in
// USRDIR, EDAT files (encrypted). The player installs it in RPCS3 as for playing it there (File > Install
// Packages/Raps/Edats: the .pkg, and the .rap licence when it has one). Then, for each EDAT file, this copies it into
// the port's folder and runs `rpcs3 --decrypt` on the copy, which writes the decrypted X.edat.unedat beside it with the
// licence RPCS3 holds; the encrypted copy is then removed. A decrypted sound bank (.nub) must read as one
// (media.hpp), so a wrong or missing licence is caught rather than played as noise. RPCS3's own folder is only read.
// This project has no PS3 keys: the decryption is RPCS3's.
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace qilin {

struct ContentOptions {
    std::filesystem::path rpcs3;   // the folder holding RPCS3's dev_hdd0 (RPCS3's own folder on Windows), or the
                                   // content's folder itself (one holding PARAM.SFO and USRDIR)
    std::filesystem::path program; // RPCS3's program, if not in `rpcs3` (rpcs3.exe, rpcs3, RPCS3.app's)
    std::filesystem::path hdd;     // this port's dev_hdd0; empty: the data folder's (user_data_folder)
};

// Installs the content; returns what was done, a line a file. Throws std::runtime_error with a plain sentence for the
// player when something is missing or RPCS3 can't decrypt a file.
std::string install_content(const ContentOptions& options);
// The same from `from`, the content's own folder (PARAM.SFO and USRDIR) used as it is, when it isn't empty: RPCS3's, or
// this port's own (the files copied there still encrypted, issue 9), which are then decrypted where they are and kept.
// `progress`, if given, is told of each file as RPCS3 is started on it ("Unlocking 3 of 20: BGM...").
std::string install_content(const ContentOptions& options, const std::filesystem::path& from,
                            const std::function<void(const std::string&)>& progress);

// The launcher's button for it (game.txt's content_check and content_unlock, tools/player-kit/games.sh), one step for
// the player, with the RPCS3 the launcher used for EBOOT.elf:
// RPCS3's folders for the game folder `game` (where find_flash looks: flash_candidates' folders that hold a dev_hdd0),
// leaving out this port's own data folder (`hdd`'s).
std::vector<std::filesystem::path> rpcs3_folders(const std::filesystem::path& game, const std::filesystem::path& hdd);
// One sentence when content the game can't use yet is found, still encrypted, in this port's `hdd` (its dev_hdd0) or in
// RPCS3's (with no usable copy in `hdd`); "" when there is none.
std::string content_waiting(const std::filesystem::path& game, const std::filesystem::path& hdd);
// Has RPCS3 decrypt it into `hdd` (install_content), first saying why it can't where that is known without starting RPCS3
// (none found, no .rap for the pack, free content whose key RPCS3 asks for). Returns what the game is now offered;
// throws std::runtime_error with the reason.
std::string unlock_content(const std::filesystem::path& game, const std::filesystem::path& hdd,
                           const std::function<void(const std::string&)>& progress);

// `qilin decrypt`: the game's program, EBOOT.elf, made by RPCS3 from the disc's EBOOT.BIN (what Utilities > Decrypt PS3
// Binaries does, from RPCS3's command line: `rpcs3 --decrypt`). RPCS3 decrypts a copy in a folder of its own, and the
// result is kept only if it is a program whose segments are the ones EBOOT.BIN's plain headers describe; it is then put
// beside EBOOT.BIN in USRDIR. An EBOOT.elf already there that matches is kept. `options.rpcs3` is RPCS3's folder (for
// its program; `options.hdd` isn't used). Returns what was done; throws std::runtime_error as install_content does.
std::string decrypt_program(const std::filesystem::path& game, const ContentOptions& options);

}  // namespace qilin
