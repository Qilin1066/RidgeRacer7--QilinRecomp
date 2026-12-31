// Disc images the launcher takes for an extracted disc's folder, two ways.
//
// game.txt's `extract_disc_images = 1` (with input = either): a file with
// one of `input_extensions` is a disc image that the kit's own recompiler
// unpacks, `{qilin} extract <image> --out <folder>`, into the data folder's
// discs/<key> (<key> from the image's path, size and time); that folder is
// then the input. The same image chosen again is not unpacked again.
//
// game.txt's `dolphin_images` (with input = folder): a disc image with one
// of these extensions (wbfs;iso;rvz;wia;gcz;ciso) is unpacked into the data
// folder's discs/<disc ID>-<image key>, and that folder is then the input, as
// one extracted by hand in Dolphin would be. Those also in `native_images`
// (rvz;wia: images that hold the game's data unencrypted) the kit's own
// recompiler unpacks, `{qilin} extract <image> --out <folder>`; it exits 4
// for an image it can't read itself, which then goes to Dolphin's disc tool
// like the rest. The launcher carries no disc reader and no Nintendo key:
// reading an encrypted disc is DolphinTool's.
//
// DolphinTool, in this order: the one the player named (RecompLauncher's
// --dolphin=<path>, $QILIN_DOLPHIN_TOOL, or Dolphin.exe, DolphinTool.exe,
// their folder or Dolphin.app dropped onto the window once, remembered in
// the data folder's dolphin-tool.txt); then Dolphin's own release, fetched
// once from dl.dolphin-emu.org (dolphin_fetch.cpp: pinned to kDolphinVersion
// and its SHA-256, into <LOCALAPPDATA>/qilin/tools, shared by every game;
// Windows and macOS); then a Dolphin installed here (on PATH, where Dolphin
// installs, a dolphin-something folder one level inside Downloads, the
// Desktop, Documents, Program Files, C:\ or winget's packages, or Flatpak).
// The player installs nothing and opens nothing.
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kit.hpp"

namespace qilin::launcher {

struct DolphinTool {
    std::filesystem::path exe;
    std::vector<std::string> prefix;  // before `extract`: flatpak's "run --command=dolphin-tool <app>"
};

// Whether `path` is a file with one of the kit's dolphin_images extensions
// (with extract_disc_images: one of its input_extensions).
bool is_disc_image(const Kit& kit, const std::filesystem::path& path);
// A split image's first part, "game.iso.001" (7-Zip's, HJSplit's and most file
// splitters' parts .001, .002 ...): the whole it is part of, "game.iso"; empty for
// any other name. is_split_image: such a first part, a file, whose whole the kit
// takes (its input_extensions, or its dolphin_images). prepare_input joins the
// parts into the data folder's discs (checked, reused while the parts are
// unchanged) and goes on with the whole as if it had been chosen.
std::filesystem::path split_image_whole(const std::filesystem::path& path);
bool is_split_image(const Kit& kit, const std::filesystem::path& path);
// Whether it is one of those the kit's own recompiler reads (native_images).
bool is_native_image(const Kit& kit, const std::filesystem::path& path);

// The files gone from an unpacked disc's folder, or shorter than they were
// written (its .files.txt beside it has their sizes): deleted, cleaned away,
// or taken by an antivirus. Empty for a whole one, and for a folder without
// that note (the player's own, or one an earlier launcher unpacked).
std::vector<std::string> disc_damage(const std::filesystem::path& disc);

// The files of an image that is split into several (NAME.1.iso, NAME.2.iso
// ..., as the FAT drives of an Xbox needed), in order, for its first one;
// just the image itself for any other.
std::vector<std::filesystem::path> image_parts(const std::filesystem::path& image);
// The first part, for a later one with it beside it; else the path as it is.
std::filesystem::path first_part(const std::filesystem::path& chosen);

// The DolphinTool that `path` shows: DolphinTool.exe or dolphin-tool itself,
// Dolphin.exe (or dolphin-emu) with it beside it, the folder holding it, or
// Dolphin.app. Nothing for anything else (an extracted disc's folder too).
std::optional<DolphinTool> dolphin_at(const std::filesystem::path& path);

// The DolphinTool the player named ($QILIN_DOLPHIN_TOOL, or the one shown
// once), else one installed here (on PATH, where Dolphin installs). Nothing
// if there is none: the fetched one is apart (below).
std::optional<DolphinTool> find_dolphin_tool(const Kit& kit);
// The one the player named only.
std::optional<DolphinTool> named_dolphin_tool(const Kit& kit);
std::expected<void, std::string> remember_dolphin_tool(const Kit& kit, const DolphinTool& tool);

// Checks an unpacked disc's folder (sys, files) against its own
// sys/fst.bin: main.dol is present, and the extracted files have the expected sizes.
std::expected<void, std::string> check_unpacked(const std::filesystem::path& folder);

// Reuses an extraction of this image when its content identity and files still match.
// If there is no cache entry, uses the configured DolphinTool or finds one.
// `frontend`: started by RecompLauncher, which has no window to drag Dolphin
// onto (its Dolphin row, recomplauncher.json's `dolphin` input, instead).
// `cancel`: set, the image's hashing, Dolphin's download or DolphinTool
// itself stops, its half-made folder goes, and the answer is kPreparationStopped.
std::expected<std::filesystem::path, std::string> unpack_disc_image(const Kit& kit, const std::optional<DolphinTool>& configured,
                                                                  const std::filesystem::path& image, bool frontend = false,
                                                                  const std::atomic<bool>* cancel = nullptr);

// An image that can't be read to its end (its drive taken out, a bad sector): `why`, and what to do.
std::string image_unreadable(const std::filesystem::path& image, std::string_view why);
// The kit's extractor failed on `image` with `said` (the end of its errors): what to do, where that tells
// it: the image can't be read, or what comes out of it can't be written to `place`, which needs `bytes` free. Else "".
std::string extraction_advice(const std::filesystem::path& image, std::string_view said, const std::filesystem::path& place, std::uint64_t bytes);
// Whether what the kit's own reader said is about what is in the image: only then is it called damaged.
bool image_at_fault(const std::filesystem::path& image, std::string_view said);
// Whether what Dolphin's tool said is the computer's fault (no permission, no room), not the image's.
bool system_at_fault(std::string_view said);
// Removes what an unpacking that was cut off a day ago or more left in the discs' folder: gigabytes, which can be
// all that is missing where there is no room for a build.
void remove_cut_unpackings(const Kit& kit);
// Whether what prepare_input refused with is no fault of the chosen disc: no room, a folder that can't be written,
// a tool that doesn't start or couldn't be downloaded, a file of the download. Another disc is no help then, and a frontend mustn't ask for one.
bool setup_at_fault(std::string_view refusal);

// What a disc's preparation stopped by the player says.
inline constexpr std::string_view kPreparationStopped = "Stopped: nothing was kept. Choose it again to start over.";

// Where a player gets Dolphin.
inline constexpr std::string_view kDolphinDownload = "https://dolphin-emu.org/download/";

// The Dolphin release fetched for its disc tool (dolphin_fetch.cpp).
inline constexpr std::string_view kDolphinVersion = "2609";
// What the launcher says (the log, the progress line) when it reads a disc
// with it: the player is told, not asked.
inline constexpr std::string_view kDolphinNote =
#if defined(_WIN32)
    "Reading the disc with Dolphin's disc tool (downloaded once from dolphin-emu.org, GPL)";
#else  // (the player's own)
    "Reading the disc with Dolphin's disc tool";
#endif
// <LOCALAPPDATA>/qilin/tools/dolphin-<version>; empty where Dolphin has no
// download with its disc tool (Linux has no portable build, the Mac's holds
// Dolphin without the tool).
std::filesystem::path fetched_dolphin_folder();
// DolphinTool from there, if it has been fetched.
std::optional<DolphinTool> fetched_dolphin_tool();
// The same, downloading, checking and unpacking it first if it isn't there
// ($QILIN_DOLPHIN_ARCHIVE: a copy of the download to use instead;
// $QILIN_DOLPHIN_FETCH=0: never download). Why not, when it can't. `cancel`
// stops the download (nothing is kept).
std::expected<DolphinTool, std::string> fetch_dolphin_tool(const std::atomic<bool>* cancel = nullptr);

// What to say when no DolphinTool could be had: why the fetch failed
// (`why`), what still works (the kit's native_images, an extracted folder)
// and, last, how to show an installed Dolphin (`frontend`: RecompLauncher's
// Dolphin row). `extension`: the image's ("wbfs"), or empty for the kit's list.
std::string dolphin_missing(const Kit& kit, bool frontend, std::string_view extension = {}, std::string_view why = {});

// What the launcher makes of a chosen or dropped path before identify. For
// a kit without dolphin_images or extract_disc_images, the path as it is. Dolphin shown: it is
// remembered, and the player is asked for the image (`input` empty, `ok`).
// A disc image: unpacked, and `input` is its folder (`unpacked`), or empty
// with what went wrong. Anything else: the path as it is.
// How far preparing an image is, for a bar (extract_disc_images only).
struct PrepareProgress {
    // Settling: what was unpacked goes onto the drive itself (settle_on_disk). Checking: the image read
    // once more, where nothing else says whether it changed (written just before, or its details changed meanwhile).
    enum class Step { None, Joining, Reading, Extracting, Checking, Settling };
    std::atomic<Step> step{Step::None};
    std::atomic<std::uint64_t> done{0};   // in bytes
    std::atomic<std::uint64_t> total{0};  // 0: not known (Extracting, from a recompiler that can't say)
};

struct Prepared {
    std::filesystem::path input;
    bool unpacked = false;
    bool ok = true;
    std::string message;
};
// `dolphin`: the DolphinTool to use (RecompLauncher's --dolphin), else it is found.
// `cancel`: the player's Stop (not ok, kPreparationStopped, nothing kept).
Prepared prepare_input(const Kit& kit, const std::filesystem::path& chosen, const std::optional<DolphinTool>& dolphin = std::nullopt,
                       bool frontend = false, const std::atomic<bool>* cancel = nullptr, PrepareProgress* progress = nullptr);

// "a .wbfs, .iso or .rvz file": the kit's dolphin_images, for messages.
// (native_images are among them.)
std::string image_words(const Kit& kit);

}  // namespace qilin::launcher
