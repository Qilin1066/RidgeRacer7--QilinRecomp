// `qilin extract` (recomp/src/disc_image.hpp) on small disc images made in memory: whole and in parts, plain names and
// Joliet's, a file in several extents, files split in parts on the disc, and the images it must refuse. No game files are
// needed and RPCS3 is never started.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <format>
#include <functional>
#include <iterator>
#include <print>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <thread>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "deep_folder.hpp"
#include "disc_image.hpp"
#include "elf_builder.hpp"
#include "identify.hpp"
#include "launcher_words.hpp"
#include "title.hpp"

using namespace qilin;
using namespace elfb;
namespace fs = std::filesystem;

namespace {

int failures = 0;

#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::println(stderr, "{}:{}: CHECK failed: {}", __FILE__, __LINE__, #cond); \
            ++failures;                                                                 \
        }                                                                               \
    } while (0)

bool has(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

void write(const fs::path& path, const Bytes& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

Bytes contents(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

constexpr size_t kSector = 2048;

struct Node {
    std::string name;
    Bytes data;                  // a file's
    std::vector<Node> children;  // a folder's
    bool folder = false;
    size_t extent_sectors = 0;   // a file in extents of this many sectors (0: one extent)
};

Node file(std::string name, Bytes data, size_t extent_sectors = 0) { return {std::move(name), std::move(data), {}, false, extent_sectors}; }
Node folder(std::string name, std::vector<Node> children) { return {std::move(name), {}, std::move(children), true, 0}; }

struct Builder {
    Bytes image;
    bool joliet = false;

    uint32_t reserve(size_t bytes) {
        const size_t at = image.size() / kSector;
        image.resize(image.size() + std::max<size_t>(1, (bytes + kSector - 1) / kSector) * kSector);
        return static_cast<uint32_t>(at);
    }
    static Bytes record(const Bytes& name, uint32_t sector, uint32_t size, uint8_t flags) {
        Bytes r(33 + name.size() + (name.size() % 2 == 0 ? 1 : 0));
        r[0] = static_cast<uint8_t>(r.size());
        for (unsigned i = 0; i < 4; ++i) {
            r[2 + i] = r[9 - i] = static_cast<uint8_t>(sector >> (8 * i));
            r[10 + i] = r[17 - i] = static_cast<uint8_t>(size >> (8 * i));
        }
        r[25] = flags;
        r[28] = 1;
        r[32] = static_cast<uint8_t>(name.size());
        std::ranges::copy(name, r.begin() + 33);
        return r;
    }
    Bytes encoded(const std::string& name) const {
        Bytes out;
        for (const char c : name) {
            if (joliet) out.push_back(0);
            out.push_back(static_cast<uint8_t>(c));
        }
        return out;
    }
    // Writes the folder; returns its sector (each is one sector long here).
    uint32_t put(const Node& node) {
        const uint32_t self = reserve(kSector);
        Bytes listing = record({0}, self, kSector, 2);
        const auto add = [&](const Bytes& r) { listing.insert(listing.end(), r.begin(), r.end()); };
        add(record({1}, self, kSector, 2));
        for (const Node& child : node.children) {
            if (child.folder) {
                add(record(encoded(child.name), put(child), kSector, 2));
                continue;
            }
            const size_t step = child.extent_sectors ? child.extent_sectors * kSector : std::max<size_t>(1, child.data.size());
            for (size_t at = 0; at == 0 || at < child.data.size(); at += step) {
                const size_t count = std::min(step, child.data.size() - at);
                const uint32_t sector = reserve(count);
                std::copy_n(child.data.begin() + static_cast<std::ptrdiff_t>(at), count, image.begin() + static_cast<std::ptrdiff_t>(sector * kSector));
                reserve(1);  // (so that two extents never touch)
                add(record(encoded(child.name + ";1"), sector, static_cast<uint32_t>(count), at + count < child.data.size() ? 0x80 : 0));
            }
        }
        CHECK(listing.size() <= kSector);
        std::ranges::copy(listing, image.begin() + static_cast<std::ptrdiff_t>(self * kSector));
        return self;
    }
    void descriptor(size_t sector, uint8_t type, uint32_t root) {
        uint8_t* d = &image[sector * kSector];
        d[0] = type;
        std::ranges::copy(std::string_view("CD001"), d + 1);
        d[6] = 1;
        d[129] = d[130] = kSector >> 8;
        if (type == 2) d[88] = '%', d[89] = '/', d[90] = 'E';
        if (type != 255) std::ranges::copy(record({0}, root, kSector, 2), d + 156);
    }
};

// With `joliet`, the plain tree holds other names, so that reading the wrong one shows.
Bytes make_image(const std::vector<Node>& top, bool joliet = false) {
    Builder b;
    b.image.resize(19 * kSector);
    const uint32_t root = b.put(folder("", joliet ? std::vector<Node>{file("SHORT.TXT", {1})} : top));
    b.descriptor(16, 1, root);
    b.descriptor(17, 255, 0);
    if (joliet) {
        b.joliet = true;
        const uint32_t second = b.put(folder("", top));
        b.descriptor(17, 2, second);
        b.descriptor(18, 255, 0);
    }
    return b.image;
}

Bytes pattern(size_t size) {
    Bytes out(size);
    for (size_t i = 0; i < size; ++i) out[i] = static_cast<uint8_t>(i * 31 + i / 251);
    return out;
}

const Bytes kArchive = pattern(5 * kSector + 77);

std::vector<Node> disc(const std::vector<Node>& more = {}, std::string_view title_id = "BLUS30001", bool archive = true) {
    std::vector<Node> usrdir{file("EBOOT.BIN", make_self(make_elf()))};
    for (const std::string_view name : kDiscFiles)
        if (name != "RR7.DAT") usrdir.push_back(file(std::string(name), {7}));
        else if (archive) usrdir.push_back(file("RR7.DAT", kArchive, 2));  // (in three extents, as one over 4 GB is in two)
    usrdir.insert(usrdir.end(), more.begin(), more.end());
    const std::string title = title_id == "BLUS30001" ? "RIDGE RACER 7" : "ANOTHER GAME";
    return {file("PS3_DISC.SFB", {1, 2}), folder("PS3_UPDATE", {file("PS3UPDAT.PUP", {9})}),
            folder("PS3_GAME", {file("PARAM.SFO", make_sfo({{"TITLE", title}, {"TITLE_ID", std::string(title_id)}, {"VERSION", "01.02"}})),
                                folder("USRDIR", usrdir)})};
}

void test_images(const fs::path& root) {
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path flash = root / "RPCS3" / "dev_flash";
    for (const char* name : {"SCE-PS3-NR-R-JPN.TTF", "SCE-PS3-NR-R-EXT.TTF"}) write(flash / "data" / "font" / name, {1, 2, 3});

    int made = 0;
    ExtractOptions options;
    options.flash = [&](const GameFiles&) { return flash; };
    options.make_program = [&](const fs::path& game, const fs::path& from) {
        ++made;
        CHECK(from == flash);
        write(game / "PS3_GAME" / "USRDIR" / "EBOOT.elf", make_elf());
        return std::string();
    };
    const fs::path out = root / "out";
    // The message it fails with ("" when it doesn't).
    const auto extract = [&](const fs::path& image, const ExtractOptions& o) -> std::string {
        fs::remove_all(out, ec);
        try {
            (void)extract_image(image, out, o);
            return {};
        } catch (const std::exception& e) {
            CHECK(!fs::exists(out, ec));  // (nothing is left behind)
            // (As the launcher puts it: disc_image.cpp's extraction.)
            failures += english_left("Couldn't extract game.iso (exit code 1). qilin extract: " + std::string(e.what()) + " See D:/discs/extract.log.");
            return e.what();
        }
    };
    const auto good = [&](const fs::path& image) {
        const std::string wrong = extract(image, options);
        if (!wrong.empty()) std::println(stderr, "{}: {}", image.filename().string(), wrong);
        CHECK(wrong.empty());
        CHECK(contents(out / "PS3_GAME" / "USRDIR" / "RR7.DAT") == kArchive);
        CHECK(contents(out / "PS3_GAME" / "USRDIR" / "EBOOT.BIN") == make_self(make_elf()));
        CHECK(fs::exists(out / "PS3_DISC.SFB") && !fs::exists(out / "PS3_UPDATE") && holds_game_fonts(out / "dev_flash"));
        // The folder is one identify takes.
        const SupportedBuild any[] = {{"Ridge Racer 7 (USA)", "BLUS30001", "", "", "", "Ridge Racer 7"}};
        IdentifyOptions unpinned;
        unpinned.flash = [](const GameFiles& f) { return f.usrdir.parent_path().parent_path() / "dev_flash"; };
        unpinned.make_program = nullptr;
        unpinned.builds = any;
        CHECK(identify(out, unpinned).code == 0);
    };

    // Whole; and with Joliet's names.
    const Bytes image = make_image(disc());
    const fs::path iso = root / "games" / "Ridge Racer 7.iso";
    write(iso, image);
    good(iso);
    CHECK(made == 1);
    write(root / "joliet.iso", make_image(disc(), true));
    good(root / "joliet.iso");

    // A file longer than the parts it is read and written in (disc_image.cpp: at once, on two threads), in three extents.
    const Bytes large = pattern((21u << 20) + 77);
    write(root / "large.iso", make_image(disc({file("LARGE.DAT", large, 4500)})));
    good(root / "large.iso");
    CHECK(contents(out / "PS3_GAME" / "USRDIR" / "LARGE.DAT") == large);
    fs::remove(root / "large.iso");

    // In parts, cut anywhere: .0 on (past .9), .001 on, .66600 on; any part given finds the first.
    for (const auto& [first, width, size] : {std::tuple{0u, 1, image.size() / 11 + 5}, std::tuple{1u, 3, image.size() / 3 + 1},
                                             std::tuple{66600u, 5, image.size() / 2 + 9}}) {
        const fs::path in = root / std::format("parts-{}", first);
        fs::path last;
        unsigned number = first;
        for (size_t at = 0; at < image.size(); at += size, ++number) {
            const auto from = image.begin() + static_cast<std::ptrdiff_t>(at);
            last = in / std::format("game.iso.{:0{}}", number, width);
            write(last, Bytes(from, from + static_cast<std::ptrdiff_t>(std::min(size, image.size() - at))));
        }
        const fs::path start = in / std::format("game.iso.{:0{}}", first, width);
        CHECK(image_parts(start).size() == number - first && image_parts(last) == image_parts(start));
        good(start);
        good(last);
        fs::remove(last);
        CHECK(has(extract(start, options), "a part of it may be missing") || has(extract(start, options), "ends too soon"));
    }

    // A file the disc holds in parts is one again; with a part missing it is refused.
    const auto cut = [&](size_t from, size_t to) { return Bytes(kArchive.begin() + static_cast<std::ptrdiff_t>(from), kArchive.begin() + static_cast<std::ptrdiff_t>(to)); };
    write(root / "split.iso", make_image(disc({file("RR7.DAT.66600", cut(0, 5000)), file("RR7.DAT.66601", cut(5000, kArchive.size()))}, "BLUS30001", false)));
    good(root / "split.iso");
    write(root / "split.iso", make_image(disc({file("RR7.DAT.66600", cut(0, 5000)), file("RR7.DAT.66602", cut(5000, kArchive.size()))}, "BLUS30001", false)));
    CHECK(has(extract(root / "split.iso", options), "a part of PS3_GAME/USRDIR/RR7.DAT is missing"));

    // EBOOT.elf beside the image is used, and RPCS3 not asked; one that is another program's is not used.
    made = 0;
    write(iso.parent_path() / "EBOOT.elf", make_elf());
    good(iso);
    CHECK(made == 0);
    write(iso.parent_path() / "EBOOT.elf", {1, 2, 3});
    good(iso);
    CHECK(made == 1);
    fs::remove(iso.parent_path() / "EBOOT.elf");

    // What is missing is said.
    ExtractOptions without = options;
    without.flash = [](const GameFiles&) { return fs::path(); };
    CHECK(has(extract(iso, without), "fonts weren't found"));
    without = options;
    without.make_program = [](const fs::path&, const fs::path&) { return std::string("RPCS3's program wasn't found."); };
    CHECK(has(extract(iso, without), "RPCS3's program wasn't found."));

    // Refused: another game, no PS3 game, no image, a package, a cut image, a name that leaves the folder.
    write(root / "bad.iso", make_image(disc({}, "BLES00001")));
    CHECK(has(extract(root / "bad.iso", options), "This is ANOTHER GAME (BLES00001), not Ridge Racer 7."));
    write(root / "bad.iso", make_image({file("README.TXT", {1})}));
    CHECK(has(extract(root / "bad.iso", options), "holds no PS3 game"));
    write(root / "bad.iso", pattern(40 * kSector));
    CHECK(has(extract(root / "bad.iso", options), "isn't a disc image"));
    write(root / "bad.iso", {1, 2});
    CHECK(has(extract(root / "bad.iso", options), "isn't a disc image"));
    write(root / "bad.pkg", {1, 2});
    CHECK(has(extract(root / "bad.pkg", options), ".pkg"));
    CHECK(has(extract(root / "absent.iso", options), "isn't a file"));
    write(root / "bad.iso", Bytes(image.begin(), image.end() - 3 * static_cast<std::ptrdiff_t>(kSector)));
    CHECK(has(extract(root / "bad.iso", options), "incomplete"));
    write(root / "bad.iso", make_image(disc({file("../../../escaped.txt", {1})})));
    CHECK(has(extract(root / "bad.iso", options), "name that can't be used"));
    // Trimmed of its system update, which nobody here needs, or damaged only there: every file of the game is whole.
    {
        std::vector<Node> update_last = disc();
        std::ranges::rotate(update_last, update_last.begin() + 2);  // (PS3_GAME, PS3_DISC.SFB, then PS3_UPDATE)
        const Bytes whole = make_image(update_last);
        write(root / "trimmed.iso", Bytes(whole.begin(), whole.end() - 2 * static_cast<std::ptrdiff_t>(kSector)));
        good(root / "trimmed.iso");
        write(root / "trimmed.iso", Bytes(whole.begin(), whole.end() - 3 * static_cast<std::ptrdiff_t>(kSector)));
        good(root / "trimmed.iso");
        std::vector<Node> odd = disc();
        odd[1].children.push_back(file("bad|name", {1}));
        write(root / "trimmed.iso", make_image(odd));
        good(root / "trimmed.iso");
    }
#if defined(_WIN32)
    // A read that fails for a moment (a part of the image locked here; a USB drive away for an instant) is made again.
    {
        const HANDLE locked = CreateFileW(iso.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(locked != INVALID_HANDLE_VALUE && LockFile(locked, 0, 0, 0x7fffffff, 0));
        std::thread let_go([&] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); CloseHandle(locked); });
        good(iso);
        let_go.join();
    }
    // A file just unpacked, open in a scanner that shares it with nobody: waited for.
    {
        write(root / "held.elf", Bytes{1, 2, 3});
        const HANDLE held = CreateFileW((root / "held.elf").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(held != INVALID_HANDLE_VALUE);
        std::thread let_go([&] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); CloseHandle(held); });
        const auto bytes = read_file(root / "held.elf");
        let_go.join();
        CHECK(bytes && *bytes == Bytes({1, 2, 3}));
        CHECK(!read_file(root / "none.elf"));
    }
#endif
    // Encrypted: the program's sectors, or the folders', are noise.
    {
        Bytes noise = image;
        const Bytes self = make_self(make_elf());
        const auto at = std::ranges::search(noise, std::span(self).first(64)).begin();
        CHECK(at != noise.end());
        for (size_t i = 0; i < kSector; ++i) at[static_cast<std::ptrdiff_t>(i)] ^= static_cast<uint8_t>(0x5a + i);
        write(root / "bad.iso", noise);
        CHECK(has(extract(root / "bad.iso", options), "still encrypted"));
        noise = image;
        for (size_t i = 0; i < kSector; ++i) noise[19 * kSector + i] ^= static_cast<uint8_t>(0x5a + i);
        write(root / "bad.iso", noise);
        CHECK(has(extract(root / "bad.iso", options), "still encrypted"));
    }
    // A folder with something in it is never written to, nor removed.
    write(out / "mine.txt", {1});
    try {
        (void)extract_image(iso, out, options);
        CHECK(false);
    } catch (const std::exception& e) {
        CHECK(has(e.what(), "isn't an empty folder") && fs::exists(out / "mine.txt"));
    }

    // What can't be written is said with the system's reason (here a folder is in the file's place).
    try {
        DiscImage whole(iso);
        whole.write(whole.files().front(), root / "games");
        CHECK(false);
    } catch (const std::exception& e) {
        CHECK(has(e.what(), "can't be written: ") && !has(e.what(), "drive may be full"));
    }

    fs::remove_all(root, ec);
}

}  // namespace

int main() {
    test_images((fs::temp_directory_path() / "qilin-rr7-disc-image-test").concat("-" + std::to_string(std::random_device{}())));
    {
        // The same in a folder very deep in others, as the launcher names one on Windows (\\?\C:\...).
        const deep::Folder far_down("qilin-rr7-disc-image");
        test_images(far_down.path / "test");
    }
    if (failures) {
        std::println(stderr, "{} checks failed", failures);
        return 1;
    }
    std::println("qilin extract: all checks passed");
    return 0;
}
