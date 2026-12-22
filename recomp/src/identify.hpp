// `qilin identify <game folder> --json [--build <name>]`: what the player's game folder is, for the players' launcher
// (tools/player-kit/launcher), as the contract every QilinRecomp project's recompiler keeps (ADOPTING.md there). One JSON
// object on standard output:
//
//   {"ok": true|false, "title": "...", "id": "...", "version": "...", "message": "..."}
//
// and the exit code: 0 when it is the supported build and everything the game needs from the player is there, 3 when it
// can be read but isn't that (another game, region or version; or the right game with the decrypted program or the
// console's fonts missing: the message says what to do), 2 when it can't be read at all. The message is a plain
// sentence for the player.
//
// The input is the disc's folder (the one holding PS3_GAME; PS3_GAME or USRDIR inside it do too, as title.hpp's
// find_game takes them). What is checked: PARAM.SFO's title id and version (any version, for a build not pinned); EBOOT.BIN's SHA-256 (the disc's, as it is);
// the decrypted EBOOT.elf the player makes with RPCS3 (this project has no PS3 keys), by the SHA-256 of its loaded
// segments (what any correct decryption holds, whatever it leaves outside them) and its program headers against
// EBOOT.BIN's; the disc's data files (title.hpp's check_disc_files: all there, none split in parts, RR7.DAT as long as
// the program's directory of it says); and the console's fonts (title.hpp's find_flash). Nothing is written.
#pragma once

#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "title.hpp"

namespace qilin {

struct Identity {
    int code = 2;  // 0, 3 or 2, as above
    bool ok = false;
    std::string title, id, version, message;
};

// A build this port supports: its name, PARAM.SFO's title id and version, the SHA-256 of EBOOT.BIN and of the
// decrypted program's loaded segments (program_sha256), and the name of the downloads that take it (game.txt's `build`,
// which `--build` gives; a build's own name is taken too). An empty version or hash is a build not yet pinned: one the
// project hasn't seen (another version of a disc; with an empty title id too, any release whose PARAM.SFO's title
// names the game, as Europe's), taken on its title id with EBOOT.elf checked against its
// EBOOT.BIN, and left to the recompiler's own checks, which stop on anything they don't know.
struct SupportedBuild {
    std::string_view name, title_id, version, self_sha256, program_sha256, download;
    bool pinned() const { return !self_sha256.empty() && !program_sha256.empty(); }
};
std::span<const SupportedBuild> supported_builds();

// Whether PARAM.SFO's title id or title is that of one of `builds` (any version of it).
bool is_supported_game(std::string_view title_id, std::string_view title, std::span<const SupportedBuild> builds = supported_builds());

// The SHA-256 of every loaded segment's bytes in the file, in program-header order.
std::string program_sha256(const Elf& elf);

// Makes EBOOT.elf in the game folder `game` when it isn't there yet, with the RPCS3 whose system software `flash` is
// (its folder: Windows' RPCS3 keeps both together; on a Mac RPCS3.app is looked for in Applications too), as
// `qilin decrypt` does (content.hpp): the result is checked against EBOOT.BIN before it is kept. Returns what went
// wrong, or empty when it was made. Nothing is written to standard output (identify's JSON is all there is).
std::string make_program_with_rpcs3(const std::filesystem::path& game, const std::filesystem::path& flash);

struct IdentifyOptions {
    std::string_view want;                                                   // a supported build's name, or empty for any
    std::span<const SupportedBuild> builds = supported_builds();             // (the tests give their own)
    std::function<std::filesystem::path(const GameFiles&)> flash = find_flash;  // where the fonts are; empty: not found
    // How a missing EBOOT.elf is made (an empty function: it isn't; the tests never start RPCS3).
    std::function<std::string(const std::filesystem::path&, const std::filesystem::path&)> make_program = make_program_with_rpcs3;
};

Identity identify(const std::filesystem::path& input, const IdentifyOptions& options = {});

std::string to_json(const Identity& identity);

}  // namespace qilin
