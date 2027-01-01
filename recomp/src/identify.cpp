// `qilin identify` (identify.hpp). Developer tool code: std::format is fine here.
#include "identify.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <optional>
#include <print>
#include <system_error>
#include <vector>

#include "archive.hpp"
#include "content.hpp"
#include "json_text.hpp"
#include "qilin/path.hpp"
#include "self.hpp"
#include "sfo.hpp"
#include "sha256.hpp"

namespace qilin {

namespace fs = std::filesystem;

namespace {

// The owner's discs, one of each region's (docs/elf-analysis.md). The program's hash is of its loaded segments in the EBOOT.elf RPCS3 wrote
// (for the American disc, RPCS3 0.0.43's, whose whole file's SHA-256 is title.cpp's 689f9704...). The Japanese disc
// (GitHub issue 10) is a program of its own, built apart (its code 1,136 bytes longer, every function moved): lifted
// whole and played from start-up to a race, in English and in Japanese, December 2026.
//
// Other versions of these discs match their title IDs. An unknown title ID still needs the game's name in PARAM.SFO.
// The pinned versions follow the fallbacks so the last matching entry keeps its executable checks.
constexpr SupportedBuild kBuilds[] = {
    {"Ridge Racer 7", "", "", "", "", "Ridge Racer 7"},
    {"Ridge Racer 7 (USA)", "BLUS30001", "", "", "", "Ridge Racer 7"},
    {"Ridge Racer 7 (Japan)", "BLJS10001", "", "", "", "Ridge Racer 7"},
    {"Ridge Racer 7 (Asia)", "BCAS20001", "", "", "", "Ridge Racer 7"},
    {"Ridge Racer 7 (Europe)", "BCES00009", "", "", "", "Ridge Racer 7"},
    {"Ridge Racer 7 (USA)", "BLUS30001", "01.02", "095ed6cb8e90538309b57662fb19da1ba2c4bdbac5fd40dc0be6122e76d4c0db",
     "1e074ef0fcd7282bf6662e37feb799c766b62fd9f67cd7491c3ecd566874fdfc", "Ridge Racer 7"},
    {"Ridge Racer 7 (Japan)", "BLJS10001", "01.02", "8aaf2a0ff5f42a68c17270726a9d4f3cf497c09c590e1e2833f3a2e7887bf3e6",
     "a5cde1f25005a534265f43c4bdf2316a80fda013eb055eb55b68b27b775ed26b", "Ridge Racer 7"},
    // Asia's: the Japanese program's code, byte for byte, with data of its own (its RR7.DAT's directory among it).
    {"Ridge Racer 7 (Asia)", "BCAS20001", "01.00", "82ba7683c967e6be429f28383bcee86125450e35aa5b41668caeecafad3d6552",
     "447b475afb98c72562df2ca2013b74991c51ea1efc102fed1040c7db34e5ce2f", "Ridge Racer 7"},
    // Europe's: a program of its own (35 functions more, a newer SDK's libraries: the resolution converter, cellResc,
    // for a PAL television, and the decoders' end of sequence), in English, Japanese, French, Spanish, German and Italian.
    {"Ridge Racer 7 (Europe)", "BCES00009", "01.01", "a92d3d1fbafad95cf29bf9d4bc7edb7ae42bbb7d81c53ec1a7247b0fa675846b",
     "fb3e92bd88d4d8167bfa5c87b2b22a8caf20edf8e14cb16b201ac045afa75ecf", "Ridge Racer 7"},
};

// "Ridge Racer 7 (USA), BLUS30001 version 01.02"; "Ridge Racer 7 (Japan), BLJS10001"; "another release of Ridge Racer 7"
std::string describe(const SupportedBuild& b) {
    if (b.title_id.empty()) return std::format("another release of {}", b.name);
    return b.version.empty() ? std::format("{}, {}", b.name, b.title_id) : std::format("{}, {} version {}", b.name, b.title_id, b.version);
}

// The game's own name in PARAM.SFO, as every release has it so far ("RIDGE RACER 7"; spaces and case aside).
bool names_the_game(std::string_view title, std::string_view name) {
    const auto squeeze = [](std::string_view s) {
        std::string out;
        for (const char c : s)
            if (c != ' ') out += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        return out;
    };
    return !title.empty() && squeeze(title) == squeeze(name);
}

// The region a PS3 title id names: a disc's (BLUS, BCES, ...) or the PlayStation Store's (NPUB, NPEB, ...); empty when
// it names none it knows.
std::string_view region_of(std::string_view title_id) {
    if (title_id.size() < 4) return {};
    const char r = title_id[0] == 'B' ? title_id[2] : title_id.starts_with("NP") ? title_id[2] : '\0';
    switch (r) {
    case 'U': return "USA";
    case 'E': return "Europe";
    case 'J': return "Japan";
    case 'A': case 'H': return "Asia";
    case 'K': return "Korea";
    default: return {};
    }
}

Identity answer(int code, std::string message) {
    Identity i;
    i.code = code;
    i.ok = code == 0;
    i.message = std::move(message);
    return i;
}

}  // namespace

std::span<const SupportedBuild> supported_builds() { return kBuilds; }

bool is_supported_game(std::string_view title_id, std::string_view title, std::span<const SupportedBuild> builds) {
    return std::ranges::any_of(builds, [&](const SupportedBuild& b) { return b.title_id.empty() ? names_the_game(title, b.name) : b.title_id == title_id; });
}

std::string make_program_with_rpcs3(const fs::path& game, const fs::path& flash) {
    if (flash.empty()) return "RPCS3 wasn't found";
    try {
        (void)decrypt_program(game, ContentOptions{flash.parent_path(), {}, {}});
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}

std::string program_sha256(const Elf& elf) {
    Sha256 hash;
    for (const ElfSegment& s : elf.segments())
        if (s.type == kPtLoad && s.file_size != 0) hash.update(elf.bytes_at(s.address, s.file_size));
    return to_hex(hash.finish());
}

// Whether a file that is there opens for reading (not one another program holds alone, or another account's).
static bool opens(const fs::path& file) { return std::ifstream(file, std::ios::binary).is_open(); }

Identity identify(const fs::path& input, const IdentifyOptions& options) {
    // Which builds are wanted: --build's, or every one this port supports.
    std::vector<const SupportedBuild*> wanted;
    for (const SupportedBuild& b : options.builds)
        if (options.want.empty() || b.name == options.want || (!b.download.empty() && b.download == options.want)) wanted.push_back(&b);
    if (wanted.empty()) return answer(2, std::format("This recompiler doesn't support the build \"{}\": the download is damaged. Unpack it again.", options.want));
    // (Named once each: a release not pinned is left out of the list where its pinned version is in it.)
    std::vector<std::string> named;
    for (const SupportedBuild* b : wanted) {
        const bool pinned_too = !b->pinned() && !b->title_id.empty() &&
                                std::ranges::any_of(wanted, [&](const SupportedBuild* p) { return p->pinned() && p->title_id == b->title_id; });
        if (!pinned_too) named.push_back(describe(*b));
    }
    std::ranges::sort(named, [](const std::string& a, const std::string& b) { return a.starts_with("another") < b.starts_with("another"); });
    std::string needed = "This download is for ";
    for (size_t n = 0; n < named.size(); ++n) needed += (n == 0 ? "" : n + 1 == named.size() ? " or " : ", ") + named[n];
    needed += ".";

    std::error_code ec;
    if (!fs::is_directory(input, ec)) {
        const std::u8string u8 = input.extension().u8string();
        std::string ext(u8.begin(), u8.end());
        for (char& c : ext) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        const std::string what = !fs::exists(input, ec)  ? "That isn't a game folder."
                                 : ext == ".iso"         ? "That's a disc image (.iso), not a game folder: the launcher unpacks one when you choose it, or run `qilin extract`."
                                 : ext == ".pkg"         ? "That's a PlayStation Store package (.pkg), not a game folder: this download reads a disc's files."
                                                         : "That's a file, not a game folder.";
        return answer(2, what + " Choose the folder holding PS3_GAME, the copy of your Ridge Racer 7 disc. " + needed);
    }
    // A folder that can't be listed: not one without a game in it, as it was called.
    for (const fs::path& folder : {input, input / "PS3_GAME", input / "USRDIR", input / "PS3_GAME" / "USRDIR"}) {
        if (!fs::is_directory(folder, ec)) continue;
        const fs::directory_iterator listing(folder, ec);
        if (!ec) continue;
        std::println(stderr, "qilin identify: cannot list {}: {}", utf8_path(folder), ec.message());
        return answer(2, (folder == input ? std::string("That folder") : "That folder's " + utf8_path(folder.filename())) +
                             " can't be opened: another program may hold it, or it isn't yours to read. " + needed);
    }
    // What to say of a file of the game's that doesn't load: held or closed to this account, or damaged.
    const auto unread = [&](const char* name, const fs::path& file) {
        return std::string("The game folder's ") + name + " can't be " +
               (opens(file) ? "read: it may be damaged. Copy the disc again. " : "opened: another program may have it open, or it isn't yours to read. ");
    };
    const auto files = find_game(input);
    // (The names after " in it (": the folder's own path, before them, may hold a parenthesis too, "D:/Games (PS3)".)
    if (const size_t list = files ? std::string::npos : files.error().find(" in it ("); list != std::string::npos)
        return answer(2, "That folder holds more than one game folder (" +
                             files.error().substr(list + 8, files.error().rfind(')') - list - 8) +
                             "): choose the one holding PS3_GAME, the copy of your Ridge Racer 7 disc. " + needed);
    if (!files && files.error().find(" has no USRDIR folder") != std::string::npos)
        return answer(2, "That game folder's PS3_GAME has no USRDIR folder in it, so the copy is incomplete. Copy PS3_GAME from your Ridge "
                         "Racer 7 disc again, whole. " + needed);
    if (!files || files->usrdir.empty()) {
        // (A disc image in it: the launcher takes the image itself, which a chooser for folders doesn't show.)
        std::string image;
        for (fs::directory_iterator it(input, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code kind;
            std::string ending = utf8_path(it->path().extension());
            for (char& c : ending) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            if (const std::string name = utf8_path(it->path().filename()); ending == ".iso" && !name.starts_with('.') && it->is_regular_file(kind) && (image.empty() || name < image)) image = name;
        }
        return answer(2, "There's no PS3 game in that folder. Choose the folder holding PS3_GAME (with PS3_GAME/USRDIR/EBOOT.BIN in it), the copy of "
                         "your Ridge Racer 7 disc. " + (image.empty() ? std::string() : "Or choose your disc image: " + image + " in that folder is one. ") + needed);
    }
    if (files->sfo.empty())
        return answer(2, "That folder has a PS3 game's USRDIR but no PARAM.SFO beside it, so it can't be checked. Choose the folder holding PS3_GAME, "
                         "copied whole from your disc. " + needed);
    const auto sfo = Sfo::load(files->sfo);
    if (!sfo) return answer(2, unread("PARAM.SFO", files->sfo) + needed);

    Identity id;
    id.title = sfo->text("TITLE").value_or("");
    id.id = sfo->text("TITLE_ID").value_or("");
    id.version = sfo->text("VERSION").value_or(sfo->text("APP_VER").value_or(""));
    const auto with = [&](int code, std::string message) {
        Identity out = id;
        out.code = code;
        out.ok = code == 0;
        out.message = std::move(message);
        return out;
    };
    // The game and its version, from PARAM.SFO.
    const SupportedBuild* build = nullptr;
    for (const SupportedBuild* b : wanted)
        if ((b->title_id.empty() ? names_the_game(id.title, b->name) : b->title_id == id.id) && (b->version.empty() || b->version == id.version))
            build = b;
    if (!build) {
        const std::string_view region = region_of(id.id);
        const std::string what = std::format("{} ({}{}{})", id.title.empty() ? std::string("a PS3 game") : id.title, id.id.empty() ? "no title id" : id.id,
                                             region.empty() ? std::string() : ", " + std::string(region),
                                             id.version.empty() ? "" : ", version " + id.version);
        return with(3, "This is " + what + ". " + needed);
    }
    id.title = std::string(build->name);
    // (A build not pinned is named with the version its PARAM.SFO gives.)
    const std::string what = build->version.empty() ? std::format("{}, {}{}", build->name, build->title_id.empty() ? id.id : build->title_id,
                                                                  id.version.empty() ? "" : " version " + id.version)
                                                    : describe(*build);
    // EBOOT.BIN as the disc holds it (an update's, or another copy's, is a different program).
    std::optional<Self> self;
    if (!files->self.empty()) {
        auto loaded = Self::load(files->self);
        if (!loaded) return with(2, unread("EBOOT.BIN", files->self) + needed);
        self = std::move(*loaded);
        if (build->pinned() && self->sha256 != build->self_sha256)
            return with(3, "This is " + std::string(build->name) + ", but its EBOOT.BIN isn't the one on the disc (it may be from a game update, or "
                           "changed). Copy PS3_GAME from your disc again. " + needed);
    }
    // The decrypted program, which the player makes with RPCS3: done here when the RPCS3 holding the PS3's fonts is found
    // and can (its command line's --decrypt), else the player is told how.
    fs::path elf_path = files->elf;
    std::string made;
    if (elf_path.empty() && self && options.make_program && options.flash) {
        if (const fs::path flash = options.flash(*files); !flash.empty()) {
            if (const std::string failed = options.make_program(input, flash); failed.empty()) {
                if (const auto again_found = find_game(input); again_found && !again_found->elf.empty()) {
                    elf_path = again_found->elf;
                    made = " EBOOT.elf was made from its EBOOT.BIN with RPCS3, found beside the PS3's fonts.";
                }
            } else {
                std::println(stderr, "qilin identify: RPCS3 couldn't make EBOOT.elf: {}", failed);
            }
        }
    }
    if (elf_path.empty()) {
        std::string message = "This is " + what + ", the right game, but the decrypted program, EBOOT.elf, isn't in the folder yet. This project has "
                              "no PS3 keys and can't decrypt the game, so make EBOOT.elf once with RPCS3: in RPCS3 choose Utilities > Decrypt PS3 "
                              "Binaries and pick EBOOT.BIN in your game folder's PS3_GAME/USRDIR. RPCS3 writes EBOOT.elf beside it (if it ends up "
                              "anywhere else, move it into PS3_GAME/USRDIR, beside EBOOT.BIN). Then choose the game folder again.";
        // The fonts too, said now rather than after EBOOT.elf is made: both come from RPCS3.
        if (!options.flash || options.flash(*files).empty())
            message += "\n\nThe PS3's fonts weren't found either. " + how_to_get_fonts() +
                       "\n\nOr do both at once: put your RPCS3 folder, with the system software installed in it, beside your game folder, "
                       "named RPCS3. This download then makes EBOOT.elf with it and uses its fonts.";
        return with(3, std::move(message));
    }
    const auto elf = Elf::load(elf_path);
    const std::string again = " Make it again with RPCS3 (Utilities > Decrypt PS3 Binaries, then pick EBOOT.BIN in PS3_GAME/USRDIR), then choose the "
                              "game folder again.";
    if (!elf && !opens(elf_path))
        return with(2, "This is " + what + ", but its EBOOT.elf can't be opened: another program may have it open, or it isn't yours to read.");
    if (!elf) return with(3, "This is " + what + ", but its EBOOT.elf isn't a program that can be read: it may be damaged." + again);
    const std::string program_hash = program_sha256(*elf);
    if (build->pinned() && program_hash != build->program_sha256)
        return with(3, "This is " + what + ", but its EBOOT.elf isn't the decrypted program of this disc's EBOOT.BIN." + again);
    if (self) {
        // (The segments' hash says it already; the headers too, as load_game_elf checks them for the game.)
        if (!differs_from(*self, elf->layout()).empty())
            return with(3, "This is " + what + ", but its EBOOT.elf doesn't match its EBOOT.BIN." + again);
    }
    // The disc's data files, whole: RR7.DAT as long as the program's own directory of it says (archive.hpp).
    {
        const auto archive = find_archive(*elf);
        std::string longer;
        const bool measured = known_disc_file_size(program_hash, "RR7.DAT") != 0;
        if (const std::string problems = check_disc_files(files->usrdir, archive ? archive->size() : 0, measured ? nullptr : &longer); !problems.empty())
            return with(3, "This is " + what + ", but its game files aren't all there. " + problems);
        if (!longer.empty()) std::println(stderr, "qilin identify: {}", longer);
    }
    // The console's fonts.
    if (!options.flash || options.flash(*files).empty())
        return with(3, "This is " + what + ", the right game, with its EBOOT.elf. " + how_to_get_fonts());
    if (!build->pinned()) {
        // For the player to report, so that the build can be pinned (the launcher shows only that it is the right folder).
        std::println(stderr, "qilin identify: {} isn't a release this version has a description of: EBOOT.BIN {}, program {}", what,
                     self ? self->sha256 : std::string("(not there)"), program_hash);
        return with(0, "This is " + what + ": the right game folder, with its decrypted EBOOT.elf and the PS3's fonts. This release isn't "
                       "officially supported: if building or playing it stops, please report it, with the hashes this check printed." + made);
    }
    return with(0, "This is " + what + ": the right game folder, with its decrypted EBOOT.elf and the PS3's fonts." + made);
}

std::string to_json(const Identity& i) {
    return std::format("{{\"ok\": {}, \"title\": {}, \"id\": {}, \"version\": {}, \"message\": {}}}", i.ok ? "true" : "false", json_string(i.title),
                       json_string(i.id), json_string(i.version), json_string(i.message));
}

}  // namespace qilin
