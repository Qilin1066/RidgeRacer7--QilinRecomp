// Disc images the launcher takes for an extracted disc's folder, two ways.
//
// game.txt's `extract_disc_images = 1` (with input = either): a file with
// one of `input_extensions` is a disc image that the kit's own recompiler
// unpacks, `{qilin} extract <image> --out <folder>`, into the data folder's
// discs/<key> (<key> from the image's path, size and time); that folder is
// then the input. The same image chosen again is not unpacked again.
//
// game.txt's `dolphin_images` (with input = folder): a .wbfs, .iso or .rvz is unpacked
// by the player's own Dolphin, its DolphinTool (`extract`, the game's DATA
// partition), into the data folder's discs/<disc ID>-<image key>, and that folder is then
// the input, as one extracted by hand in Dolphin would be. The launcher
// carries no disc reader and no Nintendo key: reading the disc is Dolphin's.
//
// Dolphin is found where it installs, on PATH, through $QILIN_DOLPHIN_TOOL,
// or where the player showed it once (Dolphin.exe, DolphinTool.exe, the
// folder they are in, or Dolphin.app, dropped onto the window or chosen),
// which is remembered in the data folder's dolphin-tool.txt.
#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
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

// The DolphinTool that `path` shows: DolphinTool.exe or dolphin-tool itself,
// Dolphin.exe (or dolphin-emu) with it beside it, the folder holding it, or
// Dolphin.app. Nothing for anything else (an extracted disc's folder too).
std::optional<DolphinTool> dolphin_at(const std::filesystem::path& path);

// The DolphinTool to use: $QILIN_DOLPHIN_TOOL, the one the player showed,
// on PATH, or where Dolphin installs. Nothing if Dolphin can't be found.
std::optional<DolphinTool> find_dolphin_tool(const Kit& kit);
std::expected<void, std::string> remember_dolphin_tool(const Kit& kit, const DolphinTool& tool);

// Checks an unpacked disc's folder (sys, files) against its own
// sys/fst.bin: main.dol is present, and the extracted files have the expected sizes.
std::expected<void, std::string> check_unpacked(const std::filesystem::path& folder);

// Unpacks `image` with `tool` into discs/<disc ID>-<image key> (the log in
// discs/unpack.log): the folder, ready for identify. The folder from an
// earlier unpacking of the same file (path, size and time alike) is used
// again as it is, if it is still whole.
std::expected<std::filesystem::path, std::string> unpack_disc_image(const Kit& kit, const DolphinTool& tool, const std::filesystem::path& image);

// Removes a folder unpack_disc_image made (a disc no game here builds from).
void forget_unpacked(const std::filesystem::path& folder);

// What the launcher makes of a chosen or dropped path before identify. For
// a kit without dolphin_images or extract_disc_images, the path as it is. Dolphin shown: it is
// remembered, and the player is asked for the image (`input` empty, `ok`).
// A disc image: unpacked, and `input` is its folder (`unpacked`), or empty
// with what went wrong. Anything else: the path as it is.
struct Prepared {
    std::filesystem::path input;
    bool unpacked = false;
    bool ok = true;
    std::string message;
};
Prepared prepare_input(const Kit& kit, const std::filesystem::path& chosen);

// "a .wbfs, .iso or .rvz file": the kit's dolphin_images, for messages.
std::string image_words(const Kit& kit);

}  // namespace qilin::launcher
