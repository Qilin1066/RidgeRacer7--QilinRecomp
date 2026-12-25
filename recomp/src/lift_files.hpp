// How lifted code is laid out in files, for the compiler that builds them on the player's own computer or phone
// (docs/toolchain.md, "The lifted files"):
//
// - a file holds the functions of one range of the guest's addresses, and is named by where the range starts. The
//   ranges are halves of halves: a range that holds too much is split in the middle, again and again. So the size of
//   one function decides only its own range's split, and a lifter change that touches a few functions leaves every
//   other file's text and name as they were (files filled one after another shifted all those after the first change,
//   and the player's update compiled them all);
// - each file declares the functions it calls, and no others: no header lists all 14,000 for every file to read, and
//   a change of the list is no change to a file that calls none of what changed;
// - the shaders are string literals, not lists of numbers: a compiler reads them in a fraction of the time and memory.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qilin {

// One function's lifted text: where it starts in the guest's program, and how long the text is.
struct LiftedSize {
    uint32_t start;
    size_t bytes;
};

// One file: functions[first] up to functions[last], and the start of the range of addresses they are in.
struct LiftedFile {
    uint32_t range;
    size_t first, last;
};

// The files for `functions` (in address order, each start once), in address order: each at most `most_functions` and
// `most_bytes` (0: any), but for a function that is larger on its own.
std::vector<LiftedFile> split_lifted(std::span<const LiftedSize> functions, size_t most_functions, size_t most_bytes);

// The files for the SPU programs, by the size of each one's text: LiftedFile's `first` and `last` are the programs'
// numbers. The headers a program needs take a compiler as long as a small program itself, so the small ones share a
// file: ranges of numbers, halved like the addresses above until they hold at most 1.5 MiB or one program.
std::vector<LiftedFile> split_programs(std::span<const size_t> bytes);

// "lifted_00160000.cpp"
std::string lifted_file_name(uint32_t range);

// The declaration ("QILIN_GUEST_FN void fn_00010200(Cpu& c);" and a line end) of every function `code` names, in address
// order, after a definition of QILIN_GUEST_FN as nothing where cpu.hpp has none. It is how lifted functions are called: a
// file declares its own functions too, and a definition takes the calling convention of the declaration before it.
std::string declarations_for(std::string_view code);

// Writes a file unless it already says the same: one left alone keeps its time, and a build compiles only what changed.
// True if it was written; the error names the file.
std::expected<bool, std::string> write_if_changed(const std::filesystem::path& path, std::string_view text);

// Removes what an earlier lift wrote in `folder` and this one didn't (`written`, by name): every .cpp there is built, so
// they would define the same functions again. Only names a lift gives are touched. How many were removed.
std::expected<size_t, std::string> remove_stale_lift(const std::filesystem::path& folder, const std::set<std::string>& written);

// A SPIR-V module as the definition of a constant whose bytes are its words, on a little-endian host (all of this
// project's are), aligned as they are:
//     const union { struct { char p0[60000]; char p1[812]; } bytes; uint32_t words[15203]; } name = {{"...", "..."}};
// (`words` for its address alone: with a cast in its place Visual Studio filled the shaders' table as the game started.)
// Nothing if it doesn't end in a zero byte, as every module does. `spirv_words` is how an initialiser reads it.
std::string spirv_definition(std::string_view name, std::span<const uint32_t> words);
inline std::string spirv_words(std::string_view name) { return std::string(name) + ".words"; }

}  // namespace qilin
