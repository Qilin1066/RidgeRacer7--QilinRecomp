// `qilin extract <image> --out <folder>`: the player's PS3 disc image, unpacked to the game folder the rest of the tools
// and the game read (title.hpp). Tool code: std::format is fine here.
//
// What is read: a disc image whose files are plain (an .iso made from the disc's files, or a decrypted dump), whole or
// split in numbered parts (.iso.0, .iso.1, ...; .iso.001, ...; .iso.66600, ...: how a file over 4 GB is kept on a FAT32
// drive). An image as the drive reads it off the disc is encrypted, sector by sector, with the disc's own key: this
// project has no PS3 keys, so such an image is recognised and refused, with what to do instead.
//
// An image holds neither the decrypted program nor the console's fonts, so both are found first, from the image's place
// as identify finds them from the game folder's: EBOOT.elf beside the image, else made by RPCS3 (content.hpp), and the
// fonts in RPCS3's dev_flash. Without them nothing large is unpacked. Only PS3_GAME and PS3_DISC.SFB are taken: the
// disc's PS3_UPDATE is the console's own updater, which the game never reads.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "identify.hpp"

namespace qilin {

// The parts of the image `given` belongs to, in order: itself alone, or, when its extension is a number, every part from
// the first there is (whichever of them is given).
std::vector<std::filesystem::path> image_parts(const std::filesystem::path& given);

// A disc image's files (ISO 9660, with Joliet's names when it has them). Every function throws std::runtime_error with a
// plain sentence for the player.
class DiscImage {
public:
    struct Extent {
        uint64_t offset = 0, size = 0;  // in the image, in bytes
    };
    struct File {
        std::string path;  // UTF-8, '/' between folders: "PS3_GAME/USRDIR/RR7.DAT"
        std::vector<Extent> extents;  // (a file over 4 GB has several)
        uint64_t size() const;
    };

    explicit DiscImage(const std::filesystem::path& image);

    const std::vector<File>& files() const { return files_; }
    const File* find(std::string_view path) const;  // in any case; null if it isn't there
    std::vector<uint8_t> read(const File& file, uint64_t most);
    void write(const File& file, const std::filesystem::path& to);

private:
    struct Part {
        std::filesystem::path path;
        std::ifstream in;
        uint64_t start = 0, size = 0;
    };
    void read_at(uint64_t offset, std::span<uint8_t> out);
    void read_folder(const Extent& extent, const std::string& path, bool joliet, int depth);
    void join_split_files();

    std::vector<Part> parts_;
    std::vector<File> files_;
    uint64_t size_ = 0;
    size_t entries_ = 0;
};

struct ExtractOptions {
    std::span<const SupportedBuild> builds = supported_builds();
    // As IdentifyOptions': where the fonts are, and how EBOOT.elf is made (the tests give their own).
    std::function<std::filesystem::path(const GameFiles&)> flash = find_flash;
    std::function<std::string(const std::filesystem::path&, const std::filesystem::path&)> make_program = make_program_with_rpcs3;
};

// Unpacks the image into `out`, which must not exist yet or be empty; left without a file in it if anything fails.
// Returns what was done, a line each; throws std::runtime_error.
std::string extract_image(const std::filesystem::path& image, const std::filesystem::path& out, const ExtractOptions& options = {});

}  // namespace qilin
