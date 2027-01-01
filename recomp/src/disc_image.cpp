// `qilin extract` (disc_image.hpp). Tool code: std::format is fine here.
#include "disc_image.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "bytes.hpp"
#include "elf.hpp"
#include "qilin/path.hpp"
#include "self.hpp"
#include "sfo.hpp"

namespace qilin {

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kSector = 2048;
constexpr std::string_view kProgram = "PS3_GAME/USRDIR/EBOOT.BIN";
constexpr std::string_view kDecrypted = "PS3_GAME/USRDIR/EBOOT.elf";
constexpr std::string_view kDescription = "PS3_GAME/PARAM.SFO";

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error(message); }

[[noreturn]] void fail_encrypted() {
    fail("This disc image is still encrypted, as a PC drive reads it off the disc, and this project has no PS3 keys to decrypt it. Use a "
         "decrypted image, or the disc's files copied to a folder (the one holding PS3_GAME).");
}

[[noreturn]] void fail_damaged(std::string_view what) {
    fail(std::format("This disc image can't be read: {}. It may be damaged or incomplete: make it from your disc again.", what));
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

bool all_digits(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

// UTF-16BE, as Joliet writes names; empty if it isn't valid.
std::string utf8_of_utf16be(std::span<const uint8_t> bytes) {
    std::string out;
    for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
        uint32_t c = read_be16(&bytes[i]);
        if (c >= 0xd800 && c < 0xe000) {
            if (c >= 0xdc00 || i + 3 >= bytes.size()) return {};
            const uint32_t low = read_be16(&bytes[i + 2]);
            if (low < 0xdc00 || low >= 0xe000) return {};
            c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
            i += 2;
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xc0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xe0 | c >> 12);
            out += static_cast<char>(0x80 | (c >> 6 & 0x3f));
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else {
            out += static_cast<char>(0xf0 | c >> 18);
            out += static_cast<char>(0x80 | (c >> 12 & 0x3f));
            out += static_cast<char>(0x80 | (c >> 6 & 0x3f));
            out += static_cast<char>(0x80 | (c & 0x3f));
        }
    }
    return out;
}

// A name that is one file's or folder's, wherever it is written: an image can't name a place outside the output folder.
bool safe_name(std::string_view name) {
    if (name.empty() || name == "." || name == ".." || name.back() == '.' || name.back() == ' ') return false;
    // (Nor a Windows device's name, whatever follows a dot: "NUL" was written to nowhere, "CON" to the console.)
    std::string stem = lower(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
        (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '1' && stem[3] <= '9'))
        return false;
    return std::ranges::none_of(name, [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos;
    });
}

// Whether the image's file is one the game folder needs (disc_image.hpp).
bool wanted(std::string_view path) {
    const std::string name = lower(path);
    return name.starts_with("ps3_game/") || name == "ps3_disc.sfb";
}

// Whether a folder, or what is in it, is the game's. (Not by `wanted`: the folder's own name has no '/' after it.) What is wrong
// with the rest of a disc is no matter: an image trimmed of its system update (PS3_UPDATE, half a gigabyte nobody here needs) was
// refused as cut short, with every file of the game whole.
bool game_folder(std::string_view path) {
    const std::string name = lower(path);
    return name == "ps3_game" || name.starts_with("ps3_game/");
}

std::string gigabytes(uint64_t bytes) { return std::format("{:.1f} GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0)); }

// Whether `elf` is the decrypted program of `self`.
bool is_program_of(const fs::path& elf, const Self& self) {
    const auto program = Elf::load(elf);
    return program && differs_from(self, program->layout()).empty();
}

}  // namespace

std::vector<fs::path> image_parts(const fs::path& given) {
    const std::string extension = utf8_path(given.extension());
    const std::string_view digits = extension.empty() ? std::string_view() : std::string_view(extension).substr(1);
    if (!all_digits(digits) || digits.size() > 6) return {given};
    const auto numbered = [&](unsigned n) {
        fs::path part = given;
        part.replace_extension(std::format(".{:0{}}", n, digits.size()));
        return part;
    };
    std::error_code ec;
    unsigned first = static_cast<unsigned>(std::stoul(std::string(digits)));
    std::vector<fs::path> parts;
    // (Padded names keep their width: .9 is followed by .10, .009 by .010.)
    const auto there = [&](unsigned n) { return fs::is_regular_file(numbered(n), ec); };
    if (!there(first)) return {given};
    // (.10 is preceded by .9, a digit shorter: the width is only a least one, so .10's own needs one digit.)
    if (digits.front() != '0' && digits.size() > 1 && digits.size() < 5) {
        fs::path single = given;
        single.replace_extension(".0");
        fs::path one = given;
        one.replace_extension(".1");
        if (fs::is_regular_file(single, ec)) return image_parts(single);
        if (fs::is_regular_file(one, ec)) return image_parts(one);
    }
    while (first > 0 && there(first - 1)) --first;
    for (unsigned n = first; there(n); ++n) parts.push_back(numbered(n));
    return parts;
}

uint64_t DiscImage::File::size() const {
    uint64_t total = 0;
    for (const Extent& e : extents) total += e.size;
    return total;
}

DiscImage::DiscImage(const fs::path& image) {
    for (const fs::path& path : image_parts(image)) {
        std::error_code ec;
        const uint64_t size = fs::file_size(path, ec);
        Part part{path, std::ifstream(path, std::ios::binary), size_, size};
        if (ec || !part.in) fail(std::format("{} can't be opened: another program may have it open, or it isn't yours to read.", utf8_path(path)));
        size_ += size;
        parts_.push_back(std::move(part));
    }

    // The volume descriptors, from sector 16: the primary one, and Joliet's (the same files under their full names).
    std::optional<Extent> primary, joliet;
    for (uint64_t sector = 16; sector < 16 + 64 && (sector + 1) * kSector <= size_; ++sector) {
        std::array<uint8_t, kSector> d{};
        read_at(sector * kSector, d);
        if (std::string_view(reinterpret_cast<const char*>(&d[1]), 5) != "CD001" || d[0] == 255) break;
        if (d[0] != 1 && d[0] != 2) continue;
        if (read_le16(&d[128]) != kSector) fail_damaged("its blocks aren't a disc's 2,048 bytes");
        const Extent root{read_le32(&d[156 + 2]) * kSector, read_le32(&d[156 + 10])};
        if (d[0] == 1 && !primary) primary = root;
        const bool unicode = d[88] == '%' && d[89] == '/' && (d[90] == '@' || d[90] == 'C' || d[90] == 'E');
        if (d[0] == 2 && unicode && !joliet) joliet = root;
    }
    if (!primary) fail("This file isn't a disc image: it has no disc's file system in it. Choose your disc's .iso (for one in parts, its first part).");
    read_folder(joliet ? *joliet : *primary, {}, joliet.has_value(), 0);
    join_split_files();

    const std::string extension = utf8_path(image.extension());
    const bool numbered = extension.size() > 1 && all_digits(std::string_view(extension).substr(1));
    std::set<std::string> names;
    for (const File& f : files_) {
        if (!wanted(f.path)) continue;
        if (!names.insert(lower(f.path)).second) fail_damaged(std::format("it holds two files named {}", f.path));
        for (const Extent& e : f.extents)
            if (e.offset > size_ || e.size > size_ - e.offset)
                fail_damaged(numbered ? std::format("it ends before {} does, so a part of it may be missing", f.path)
                                               : std::format("it ends before {} does", f.path));
    }
}

void DiscImage::read_at(uint64_t offset, std::span<uint8_t> out) {
    if (offset > size_ || out.size() > size_ - offset) fail_damaged("it ends too soon");
    for (Part& p : parts_) {
        if (out.empty()) return;
        if (offset >= p.start + p.size) continue;
        const uint64_t at = offset - p.start;
        const size_t count = static_cast<size_t>(std::min<uint64_t>(out.size(), p.size - at));
        // A USB or network drive away for a moment: the part is opened again and the read made again, for some six seconds. (One such
        // moment threw away what minutes had unpacked.)
        for (int tries = 0;; ++tries) {
            p.in.clear();
            p.in.seekg(static_cast<std::streamoff>(at));
            p.in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(count));
            if (static_cast<size_t>(p.in.gcount()) == count) break;
            constexpr std::array kWaits{50, 250, 500, 1000, 2000, 2000};  // ms
            if (tries == static_cast<int>(kWaits.size())) fail_damaged("the drive it is on gave a read error");
            std::this_thread::sleep_for(std::chrono::milliseconds(kWaits[static_cast<size_t>(tries)]));
            p.in = std::ifstream(p.path, std::ios::binary);
        }
        offset += count;
        out = out.subspan(count);
    }
}

void DiscImage::read_folder(const Extent& extent, const std::string& path, bool joliet, int depth) {
    constexpr uint64_t kLargestFolder = 16 << 20;
    constexpr size_t kMostEntries = 200'000;
    if (depth > 16 || extent.size > kLargestFolder) fail_damaged("its folders make no sense");
    std::vector<uint8_t> bytes(static_cast<size_t>(extent.size));
    read_at(extent.offset, bytes);
    // A folder begins with its own entry. (Encrypted sectors hold noise there.)
    // (A folder too short to hold even that is damaged, not encrypted: it told the player to find a decrypted image.)
    if (bytes.size() < 34) fail_damaged("a folder in it is cut short");
    if (bytes[0] < 34 || bytes[32] != 1 || bytes[33] != 0 || read_le32(&bytes[2]) != read_be32(&bytes[6])) fail_encrypted();

    bool unfinished = false;  // the last file goes on in the next entry
    for (size_t at = 0; at < bytes.size();) {
        const size_t length = bytes[at];
        if (length == 0) {  // (an entry never crosses a sector: the rest of this one is empty)
            at = (at / kSector + 1) * kSector;
            continue;
        }
        if (length < 34 || at + length > bytes.size() || size_t{33} + bytes[at + 32] > length) fail_damaged("a folder in it makes no sense");
        const uint8_t* e = &bytes[at];
        at += length;
        const std::span<const uint8_t> raw(e + 33, e[32]);
        if (raw.size() == 1 && raw[0] <= 1) continue;  // itself, and the folder above
        if (++entries_ > kMostEntries) fail_damaged("it lists too many files");
        std::string name = joliet ? utf8_of_utf16be(raw) : std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
        if (const size_t version = name.rfind(';'); version != std::string::npos) name.resize(version);
        if (name.ends_with('.')) name.pop_back();
        if (!safe_name(name)) {
            if (!path.empty() && !game_folder(path)) continue;
            fail_damaged("a file in it has a name that can't be used");
        }
        name = path.empty() ? name : path + "/" + name;
        if (e[26] != 0 || e[27] != 0) fail_damaged(std::format("{} is interleaved", name));
        // (After the entry's extended attributes, if it has any.)
        const Extent data{(uint64_t{read_le32(e + 2)} + e[1]) * kSector, read_le32(e + 10)};
        const bool folder = e[25] & 0x02, more = e[25] & 0x80;
        if (unfinished) {
            if (folder || files_.back().path != name) fail_damaged(std::format("{} has no end", files_.back().path));
            files_.back().extents.push_back(data);
        } else if (folder) {
            const size_t before = files_.size();
            try {
                read_folder(data, name, joliet, depth + 1);
            } catch (const std::runtime_error&) {
                if (game_folder(name)) throw;
                files_.resize(before);
            }
            continue;
        } else {
            files_.push_back({name, {data}});
        }
        unfinished = more;
    }
    if (unfinished) fail_damaged(std::format("{} has no end", files_.back().path));
}

// <name>.66600, .66601, ...: a file over 4 GB, split by the tool that copied the disc. One file again.
void DiscImage::join_split_files() {
    std::map<std::string, std::map<unsigned, size_t>> split;  // the whole file's name: its parts, as files_ has them
    for (size_t i = 0; i < files_.size(); ++i) {
        const std::string& path = files_[i].path;
        if (path.size() < 7 || path[path.size() - 6] != '.') continue;
        const std::string digits = path.substr(path.size() - 5);
        if (digits.starts_with("666") && all_digits(digits)) split[path.substr(0, path.size() - 6)][static_cast<unsigned>(std::stoul(digits))] = i;
    }
    std::set<size_t> joined;
    std::vector<File> whole;
    for (const auto& [name, parts] : split) {
        File file{name, {}};
        unsigned next = 66600;
        for (const auto& [number, index] : parts) {
            if (number != next++) fail_damaged(std::format("a part of {} is missing", name));
            // (insert: GCC 14's vector has no append_range.)
            file.extents.insert(file.extents.end(), files_[index].extents.begin(), files_[index].extents.end());
            joined.insert(index);
        }
        whole.push_back(std::move(file));
    }
    for (size_t i = 0; i < files_.size(); ++i)
        if (!joined.contains(i)) whole.push_back(std::move(files_[i]));
    files_ = std::move(whole);
}

const DiscImage::File* DiscImage::find(std::string_view path) const {
    const std::string name = lower(path);
    const auto it = std::ranges::find_if(files_, [&](const File& f) { return lower(f.path) == name; });
    return it == files_.end() ? nullptr : &*it;
}

std::vector<uint8_t> DiscImage::read(const File& file, uint64_t most) {
    std::vector<uint8_t> out(static_cast<size_t>(std::min(most, file.size())));
    std::span<uint8_t> left(out);
    for (const Extent& e : file.extents) {
        const size_t count = static_cast<size_t>(std::min<uint64_t>(left.size(), e.size));
        read_at(e.offset, left.first(count));
        left = left.subspan(count);
    }
    return out;
}

void DiscImage::write(const File& file, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    // The system's own reason, taken where the writing first fails: a name it doesn't take was called a full drive.
    int why = 0;
    errno = 0;
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    if (!out) why = errno;
    constexpr size_t kChunk = 4 << 20;
    // Each part of the file in turn, read into `chunk` (kChunk at the most); false after the last.
    size_t extent = 0;
    uint64_t done = 0;
    const auto read_next = [&](std::vector<uint8_t>& chunk) {
        while (extent < file.extents.size() && done == file.extents[extent].size) ++extent, done = 0;
        if (extent == file.extents.size()) return false;
        const Extent& e = file.extents[extent];
        chunk.resize(static_cast<size_t>(std::min<uint64_t>(kChunk, e.size - done)));
        read_at(e.offset + done, chunk);
        done += chunk.size();
        return true;
    };
    const auto put = [&](const std::vector<uint8_t>& chunk) {
        errno = 0;
        out.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        if (!out && !why) why = errno;  // (errno is this thread's: `why` is read once the writer has ended)
        return static_cast<bool>(out);
    };
    if (file.size() <= kChunk) {
        for (std::vector<uint8_t> chunk; out && read_next(chunk);) put(chunk);
    } else {
        // Read here and written by a thread of its own, up to three parts between them, so that the drive read from and the
        // one written to both work all the time: they took turns, each idle while the other was at it.
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::vector<uint8_t>> full, spare(3);
        bool ended = false, failed = false;
        std::thread writer([&] {
            for (;;) {
                std::vector<uint8_t> chunk;
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock, [&] { return ended || !full.empty(); });
                    if (full.empty()) return;
                    chunk = std::move(full.front());
                    full.pop_front();
                }
                const bool written = put(chunk);
                const std::lock_guard lock(mutex);
                spare.push_back(std::move(chunk));
                failed = failed || !written;
                changed.notify_all();
            }
        });
        const auto finish = [&] {
            {
                const std::lock_guard lock(mutex);
                ended = true;
            }
            changed.notify_all();
            writer.join();
        };
        try {
            for (;;) {
                std::vector<uint8_t> chunk;
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock, [&] { return failed || !spare.empty(); });
                    if (failed) break;
                    chunk = std::move(spare.front());
                    spare.pop_front();
                }
                if (!read_next(chunk)) break;
                {
                    const std::lock_guard lock(mutex);
                    full.push_back(std::move(chunk));
                }
                changed.notify_all();
            }
        } catch (...) {
            finish();
            throw;
        }
        finish();
    }
    const bool written = out.good();
    errno = 0;
    out.close();
    if (written && !out) why = errno;
    if (!out)
        fail(std::format("{} can't be written: {}.", utf8_path(to),
                         why ? std::generic_category().message(why) : "the drive may be full, or the folder closed to writing"));
}

std::string extract_image(const fs::path& image, const fs::path& out, const ExtractOptions& options) {
    std::error_code ec;
    if (!fs::is_regular_file(image, ec)) fail(std::format("{} isn't a file: give a disc image.", utf8_path(image)));
    if (lower(utf8_path(image.extension())) == ".pkg")
        fail("That's a PlayStation Store package (.pkg), not a disc image. Ridge Racer 7's downloadable content is installed with RPCS3 and "
             "`qilin dlc`; the game itself is read from its disc.");
    if (fs::exists(out, ec) && (!fs::is_directory(out, ec) || !fs::is_empty(out, ec)))
        fail(std::format("{} is there already, and isn't an empty folder: give a new one.", utf8_path(out)));

    DiscImage disc(image);
    const DiscImage::File* sfo_file = disc.find(kDescription);
    const DiscImage::File* self_file = disc.find(kProgram);
    if (!sfo_file || !self_file) fail("This disc image holds no PS3 game: it has no PS3_GAME folder with its PARAM.SFO and USRDIR/EBOOT.BIN.");
    // The right game, from the image itself: not after gigabytes are unpacked.
    constexpr uint64_t kLargestSfo = 1 << 20;
    const auto sfo = Sfo::parse(disc.read(*sfo_file, kLargestSfo));
    if (!sfo || !Self::is_self(disc.read(*self_file, 4))) fail_encrypted();
    const std::string title = sfo->text("TITLE").value_or(""), id = sfo->text("TITLE_ID").value_or("");
    if (!is_supported_game(id, title, options.builds))
        fail(std::format("This is {} ({}), not Ridge Racer 7.", title.empty() ? "another PS3 game" : title, id.empty() ? "no title id" : id));

    // The fonts, looked for as if the game folder were beside the image, then in the folders above it (RPCS3's own
    // folder, with the image in its `games`).
    const fs::path here = fs::absolute(image, ec).parent_path();
    const fs::path as_folder = here / image.stem();
    fs::path flash = options.flash ? options.flash(GameFiles{as_folder / "PS3_GAME" / "USRDIR", {}, {}, {}}) : fs::path();
    if (flash.empty() && holds_game_fonts(here.parent_path() / "dev_flash")) flash = here.parent_path() / "dev_flash";
    if (flash.empty())
        fail("The disc image is the right game, but the PS3's fonts weren't found, and an image doesn't hold them. Put your RPCS3 folder, with the "
             "PS3 system software installed in it (File > Install Firmware), beside the image, named RPCS3, then choose the image again. RPCS3 "
             "also makes the decrypted program, EBOOT.elf, there.");

    // From here files are written; none is left behind by a failure. (An empty folder given was the player's own: only
    // what was written in it goes, where the folder itself was removed too.)
    const bool given_folder = fs::is_directory(out, ec);
    struct Cleanup {
        const fs::path& folder;
        bool own_folder;
        bool keep = false;
        ~Cleanup() {
            if (keep) return;
            std::error_code ignored;
            if (own_folder) {
                fs::remove_all(folder, ignored);
                return;
            }
            std::vector<fs::path> written;
            for (fs::directory_iterator it(folder, ignored), end; !ignored && it != end; it.increment(ignored)) written.push_back(it->path());
            for (const fs::path& p : written) {
                std::error_code each;
                fs::remove_all(p, each);
            }
        }
    } cleanup{out, !given_folder};
    fs::create_directories(out, ec);
    if (ec) fail(std::format("{} can't be made: {}.", utf8_path(out), ec.message()));

    uint64_t total = 0;
    for (const DiscImage::File& f : disc.files())
        if (wanted(f.path)) total += f.size();
    constexpr uint64_t kReserve = 64 << 20;  // the decrypted program and the fonts
    if (const fs::space_info space = fs::space(out, ec); !ec && space.available < total + kReserve)
        fail(std::format("Unpacking this disc image needs {} free on the drive holding {}, and it has {}.", gigabytes(total + kReserve), utf8_path(out),
                         gigabytes(space.available)));

    // The program first, encrypted and decrypted: seconds, before the minutes the rest takes.
    const fs::path self_path = out / native_path(self_file->path);
    const fs::path elf_path = out / native_path(kDecrypted);
    disc.write(*sfo_file, out / native_path(sfo_file->path));
    disc.write(*self_file, self_path);
    const auto self = Self::load(self_path);
    if (!self) fail_damaged("its EBOOT.BIN makes no sense");
    std::string report;
    for (const fs::path& beside : {here / "EBOOT.elf", as_folder / "EBOOT.elf"}) {
        if (!fs::is_regular_file(beside, ec) || !is_program_of(beside, *self)) continue;
        fs::copy_file(beside, elf_path, ec);
        if (ec) fail(std::format("{} can't be copied: {}.", utf8_path(beside), ec.message()));
        report += "EBOOT.elf: the one beside the disc image\n";
        break;
    }
    const DiscImage::File* packed_elf = disc.find(kDecrypted);
    if (report.empty() && packed_elf) {
        disc.write(*packed_elf, elf_path);
        if (is_program_of(elf_path, *self)) report += "EBOOT.elf: the disc image's own\n";
        else fs::remove(elf_path, ec);
    }
    if (report.empty()) {
        const std::string wrong = options.make_program ? options.make_program(out, flash) : "RPCS3 wasn't asked";
        if (!wrong.empty())
            fail(std::format("The disc image is the right game, but its program couldn't be decrypted with RPCS3: {} You can also decrypt EBOOT.BIN in "
                             "RPCS3 yourself (Utilities > Decrypt PS3 Binaries) and put EBOOT.elf beside the image.",
                             wrong));
        report += "EBOOT.elf: made by RPCS3 from EBOOT.BIN\n";
    }

    size_t count = 2;
    for (const DiscImage::File& f : disc.files()) {
        if (!wanted(f.path) || &f == sfo_file || &f == self_file || &f == packed_elf) continue;
        disc.write(f, out / native_path(f.path));
        ++count;
    }
    // The fonts go with the folder: where the image was, and RPCS3 with it, isn't known from there.
    const fs::path fonts = fs::path("dev_flash") / "data" / "font";
    if (!holds_game_fonts(out / "dev_flash")) {
        fs::create_directories(out / fonts, ec);
        fs::copy(flash / "data" / "font", out / fonts, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (ec) fail(std::format("The PS3's fonts can't be copied from {}: {}.", utf8_path(flash), ec.message()));
    }
    report += std::format("{} files, {}, and the PS3's fonts, in {}\n", count, gigabytes(total), utf8_path(out));
    cleanup.keep = true;
    return report;
}

}  // namespace qilin
