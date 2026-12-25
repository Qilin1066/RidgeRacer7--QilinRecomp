// `qilin dlc` (content.hpp). Tool code: std::format is fine here.
#include "content.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include "elf.hpp"
#include "media.hpp"
#include "qilin/path.hpp"
#include "self.hpp"
#include "title.hpp"

namespace qilin {

namespace {

namespace fs = std::filesystem;

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error(message); }

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return s;
}

bool ends_with_nocase(const fs::path& path, std::string_view suffix) {
    const std::string name = lower(utf8_path(path.filename()));
    return name.size() >= suffix.size() && name.ends_with(lower(std::string(suffix)));
}

bool has_content(const fs::path& folder) {
    std::error_code ec;
    return fs::is_regular_file(folder / "PARAM.SFO", ec) && fs::is_directory(folder / "USRDIR", ec);
}

// Whether the folder itself holds files the game takes as content (title.hpp's content_kind).
bool holds_content_files(const fs::path& folder) {
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (it->is_regular_file(entry_ec) && content_kind(utf8_path(it->path().filename())) != ContentKind::other) return true;
    }
    return false;
}

struct Source {
    fs::path folder;  // the one whose PARAM.SFO and pictures go with the content; empty: only the files are there
    fs::path usrdir;
};

// The content: in <rpcs3>/dev_hdd0/game/BLJS10001, <rpcs3>/game/BLJS10001 (given dev_hdd0) or <rpcs3> itself; else in
// any other game folder there whose USRDIR holds files the game knows by name; else those files straight in <rpcs3>.
Source content_source(const fs::path& rpcs3) {
    const std::string name(kContentFolder);
    std::vector<fs::path> folders = {rpcs3 / "dev_hdd0" / "game" / name, rpcs3 / "game" / name, rpcs3};
    std::vector<fs::path> others;
    for (const fs::path& games : {rpcs3 / "dev_hdd0" / "game", rpcs3 / "game"}) {
        std::error_code list_ec;
        for (fs::directory_iterator it(games, list_ec), end; !list_ec && it != end; it.increment(list_ec)) others.push_back(it->path());
    }
    std::ranges::sort(others);
    folders.insert(folders.end(), others.begin(), others.end());
    for (const fs::path& p : folders)
        if (holds_content_files(p / "USRDIR")) return {p, p / "USRDIR"};
    if (holds_content_files(rpcs3)) return {{}, rpcs3};
    folders.resize(3);
    for (const fs::path& p : folders)
        if (has_content(p)) return {p, p / "USRDIR"};
    fail(std::format("No Ridge Racer 7 content was found in {}: RPCS3 installs it in dev_hdd0/game/{} (with a PARAM.SFO and a USRDIR "
                     "folder). Install the content's .pkg in RPCS3 first (File > Install Packages/Raps/Edats), then give the folder "
                     "holding RPCS3's dev_hdd0 (on Windows, the folder holding rpcs3.exe; on Linux ~/.config/rpcs3; on a Mac "
                     "~/Library/Application Support/rpcs3).",
                     utf8_path(rpcs3), name));
}

fs::path find_program(const ContentOptions& o) {
    std::error_code ec;
    if (!o.program.empty()) {
        if (!fs::is_regular_file(o.program, ec)) fail(std::format("{} isn't a program.", utf8_path(o.program)));
        return o.program;
    }
    for (const fs::path& p : {o.rpcs3 / "rpcs3.exe", o.rpcs3 / "rpcs3", o.rpcs3 / "RPCS3.app" / "Contents" / "MacOS" / "rpcs3",
                              fs::path("/Applications/RPCS3.app/Contents/MacOS/rpcs3")})
        if (fs::is_regular_file(p, ec)) return p;
#if !defined(_WIN32)
    // Linux: RPCS3 installed by a package (on the PATH), rather than beside its folder of settings, ~/.config/rpcs3.
    if (const char* path = std::getenv("PATH")) {
        const std::string_view list = path;
        for (size_t at = 0; at <= list.size();) {
            const size_t end = std::min(list.find(':', at), list.size());
            if (end > at && fs::is_regular_file(fs::path(std::string(list.substr(at, end - at))) / "rpcs3", ec))
                return fs::path(std::string(list.substr(at, end - at))) / "rpcs3";
            at = end + 1;
        }
    }
#endif
    fail(std::format("RPCS3's program wasn't found in {}: give it with --rpcs3 <program> (rpcs3.exe on Windows, the AppImage on "
                     "Linux, RPCS3.app/Contents/MacOS/rpcs3 on a Mac).",
                     utf8_path(o.rpcs3)));
}

// Runs `<program> --decrypt <file>`; RPCS3 writes <file>.unedat beside it. For a file whose key it hasn't got it asks for
// one ("Enter KLIC of ...") on its input, which is empty here, so that it ends rather than wait for an answer nobody sees.
void run_decrypt(const fs::path& program, const fs::path& file) {
#if defined(_WIN32)
    // Started directly and waited for: rpcs3.exe is a windowed program, which cmd.exe wouldn't wait for.
    std::wstring line = L"\"" + program.native() + L"\" --decrypt \"" + file.native() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
    const HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, 0, nullptr);
    if (nothing != INVALID_HANDLE_VALUE) {
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdInput = startup.hStdOutput = startup.hStdError = nothing;
    }
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, nothing != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                        &startup, &process);
    const DWORD error = GetLastError();
    if (nothing != INVALID_HANDLE_VALUE) CloseHandle(nothing);
    if (!started) fail(std::format("{} couldn't be started (error {}).", utf8_path(program), error));
    const bool ended = WaitForSingleObject(process.hProcess, 10 * 60 * 1000) == WAIT_OBJECT_0;
    if (!ended) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 5000);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (!ended) fail(std::format("{} was still at work on {} after 10 minutes, and was stopped.", utf8_path(program), utf8_path(file.filename())));
#else
    const auto quoted = [](const std::string& s) {
        std::string out = "'";
        for (const char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
        return out + "'";
    };
    const std::string line = quoted(program.string()) + " --decrypt " + quoted(file.string()) + " </dev/null >/dev/null 2>&1";
    if (std::system(line.c_str()) == -1) fail(std::format("{} couldn't be started.", utf8_path(program)));
#endif
}

std::vector<uint8_t> head_of(const fs::path& path) {
    std::vector<uint8_t> head(4);
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char*>(head.data()), 4);
    head.resize(static_cast<size_t>(in.gcount()));
    return head;
}

// Whether a decrypted copy reads as what its name says: not an EDAT any more, not empty, and a sound bank if it is one.
std::string check_plain(const fs::path& plain, const fs::path& edat) {
    std::error_code ec;
    if (!fs::is_regular_file(plain, ec)) return "RPCS3 wrote no decrypted copy";
    if (const uintmax_t size = fs::file_size(plain, ec); ec) return "RPCS3's decrypted copy can't be read (" + ec.message() + ")";
    else if (size == 0) return "RPCS3's decrypted copy is empty";
    if (is_encrypted_edat(head_of(plain))) return "RPCS3's copy is still encrypted";
    if (ends_with_nocase(edat, ".nub.edat")) {
        if (auto bank = NubBank::load(plain); !bank) return "RPCS3's copy isn't a sound bank (" + bank.error() + ")";
    }
    return {};
}

// Through a file beside it, then renamed over it: a copy that failed part way (a full disk) left a cut-short file where
// the player's own had been.
void copy_to(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    fs::path part = to;
    part += ".part";
    if (!fs::copy_file(from, part, fs::copy_options::overwrite_existing, ec)) {
        std::error_code ignored;
        fs::remove(part, ignored);
        fail(std::format("{} can't be copied to {}: {}", utf8_path(from), utf8_path(to), ec.message()));
    }
    fs::rename(part, to, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(part, ignored);
        fail(std::format("{} can't be copied to {}: {}", utf8_path(from), utf8_path(to), ec.message()));
    }
}

// Whether `elf` is EBOOT.BIN's program: an ELF whose segments are those the SELF's plain headers describe.
std::string matches(const fs::path& elf, const Self& self) {
    const auto program = Elf::load(elf);
    if (!program) return "it isn't a program that can be read (" + program.error() + ")";
    if (const std::string differs = differs_from(self, program->layout()); !differs.empty()) return "it isn't EBOOT.BIN's program (" + differs + ")";
    return {};
}

}  // namespace

std::string decrypt_program(const fs::path& game, const ContentOptions& o) {
    const auto files = find_game(game);
    if (!files) fail(files.error());
    if (files->self.empty() || files->usrdir.empty())
        fail(std::format("No EBOOT.BIN was found in {}: give the disc's folder, the one holding PS3_GAME.", utf8_path(game)));
    const auto self = Self::load(files->self);
    if (!self) fail(std::format("{} can't be read ({}): copy PS3_GAME from your disc again.", utf8_path(files->self), self.error()));
    const fs::path target = files->usrdir / "EBOOT.elf";
    std::error_code ec;
    if (fs::is_regular_file(target, ec) && matches(target, *self).empty())
        return std::format("{} is already there, and is this disc's program: kept.\n", utf8_path(target));

    const fs::path program = find_program(o);
    // A folder of its own: RPCS3 writes beside what it decrypts, and nothing of the game's folder is touched until the
    // result is known good.
    const fs::path work = fs::temp_directory_path(ec) / std::format("qilin-decrypt-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    if (ec) fail("This system names no folder for temporary files.");
    struct Cleanup {
        fs::path folder;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(folder, ignored);
        }
    } cleanup{work};
    copy_to(files->self, work / "EBOOT.BIN");
    run_decrypt(program, work / "EBOOT.BIN");
    // (RPCS3 names it EBOOT.elf; any one program it writes there is taken.)
    fs::path made;
    for (fs::directory_iterator it(work, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file() && ends_with_nocase(it->path(), ".elf")) made = it->path();
    if (made.empty())
        fail(std::format("RPCS3 wrote no decrypted program for {}. Check that {} is RPCS3 and can start, or decrypt it in RPCS3 itself: "
                         "Utilities > Decrypt PS3 Binaries, then pick EBOOT.BIN in PS3_GAME/USRDIR.",
                         utf8_path(files->self), utf8_path(program)));
    if (const std::string wrong = matches(made, *self); !wrong.empty())
        fail(std::format("RPCS3's decrypted program can't be used: {}. Copy PS3_GAME from your disc again, then try again.", wrong));
    copy_to(made, target);
    return std::format("{}: made by RPCS3 from EBOOT.BIN, and checked against it.\n", utf8_path(target));
}

std::string install_content(const ContentOptions& o) { return install_content(o, {}, {}); }

std::string install_content(const ContentOptions& o, const fs::path& from, const std::function<void(const std::string&)>& progress) {
    const Source source = from.empty() ? content_source(o.rpcs3) : Source{from, from / "USRDIR"};
    fs::path hdd = o.hdd;
    if (hdd.empty()) {
        const fs::path data = user_data_folder();
        if (data.empty()) fail("This system names no folder for the game's data: give the port's dev_hdd0 with --to <folder>.");
        hdd = data / "dev_hdd0";
    }
    const fs::path target = hdd / "game" / std::string(kContentFolder);
    std::string report;
    std::error_code ec;

    // The folder's own files (PARAM.SFO, its pictures): the game's game data check reads PARAM.SFO (gamedata.cpp).
    // (None there: the runtime takes the folder without one.)
    fs::directory_iterator own;
    if (!source.folder.empty()) own = fs::directory_iterator(source.folder, ec);
    for (fs::directory_iterator& it = own; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        // (An entry's own error no longer ends the listing: it shared `ec`, and the files after it went uncopied.)
        if (std::error_code entry_ec; !it->is_regular_file(entry_ec)) continue;
        const fs::path to = target / it->path().filename();
        if (std::error_code exists_ec; fs::exists(to, exists_ec)) continue;
        copy_to(it->path(), to);
        report += std::format("copied   {}\n", utf8_path(it->path().filename()));
    }

    // USRDIR: each EDAT decrypted by RPCS3; anything else copied as it is.
    const fs::path& usrdir = source.usrdir;
    std::vector<fs::path> files;
    if (source.folder.empty()) {
        // (A folder of the player's own: only the content in it, not whatever else it holds.)
        for (fs::directory_iterator it(usrdir, ec), end; !ec && it != end; it.increment(ec))
            if (std::error_code entry_ec; it->is_regular_file(entry_ec) && content_kind(utf8_path(it->path().filename())) != ContentKind::other)
                files.push_back(it->path());
    } else {
        for (fs::recursive_directory_iterator it(usrdir, ec), end; !ec && it != end; it.increment(ec))
            if (std::error_code entry_ec; it->is_regular_file(entry_ec)) files.push_back(it->path());
    }
    if (ec) fail(std::format("{} can't be read: {}", utf8_path(usrdir), ec.message()));
    std::ranges::sort(files);
    // The port's own folder (its files copied in still encrypted): each is decrypted where it is, and kept.
    std::error_code same_ec;
    const bool in_place = fs::equivalent(usrdir, target / "USRDIR", same_ec);
    const size_t edats = static_cast<size_t>(std::ranges::count_if(files, [](const fs::path& f) { return is_edat_name(utf8_path(f.filename())); }));
    size_t edat_number = 0;
    fs::path program;
    size_t decrypted = 0, kept = 0;
    // What the content's own header says of its licence, for the message when RPCS3 can't decrypt a file (title.hpp's
    // edat_header: the plain header, nothing decrypted). A .rap that RPCS3 doesn't hold is the usual reason.
    const auto licence_note = [&](const fs::path& edat) -> std::string {
        const auto header = edat_header(edat);
        if (!header || header->content_id.empty()) return {};
        if (header->licence == kEdatLicenceFree)
            return std::format(" It is free content ({}): its key (a KLIC) comes from the game, and RPCS3 asks for it.", header->content_id);
        if (header->licence != kEdatLicenceRap) return std::format(" Its content ID is {}.", header->content_id);
        if (const fs::path rap = find_rap(o.rpcs3, header->content_id); !rap.empty())
            return std::format(" Its licence, {}, is in RPCS3 ({}).", utf8_path(rap.filename()), utf8_path(rap.parent_path()));
        std::string where;
        if (const fs::path copied = find_rap(hdd, header->content_id); !copied.empty())
            where = std::format(" There is a copy in {}, where only RPCS3 could use it.", utf8_path(copied.parent_path()));
        return std::format(" Its licence is the file {}.rap, which RPCS3 doesn't hold (in dev_hdd0/home/<user>/exdata under {}).{} Install it in "
                           "RPCS3 with File > Install Packages/Raps/Edats.",
                           header->content_id, utf8_path(o.rpcs3), where);
    };
    for (const fs::path& listed : files) {
        // A copy the player had RPCS3 decrypt (X.edat.unedat) is dealt with at its X.edat, or stands for it if that is gone.
        fs::path file = listed;
        if (ends_with_nocase(listed, kDecryptedSuffix)) {
            const std::string name = utf8_path(listed.filename());
            file.replace_filename(native_path(name.substr(0, name.size() - kDecryptedSuffix.size())));
            if (fs::exists(file, ec) || !is_edat_name(utf8_path(file.filename()))) continue;
        }
        const fs::path relative = file.lexically_relative(usrdir);
        const fs::path to = target / "USRDIR" / relative;
        fs::path ready = file;
        ready += std::string(kDecryptedSuffix);
        if (!is_edat_name(utf8_path(file.filename()))) {
            if (!fs::exists(to, ec)) copy_to(file, to);
            continue;
        }
        ++edat_number;
        fs::path plain = to;
        plain += std::string(kDecryptedSuffix);
        if (fs::exists(plain, ec) && check_plain(plain, file).empty()) {
            ++kept;
            continue;
        }
        const bool copied = check_plain(ready, file).empty();  // decrypted beside it already
        const bool already = copied || !is_encrypted_edat(head_of(file));
        if (copied) {
            copy_to(ready, plain);
        } else if (already) {
            // Decrypted already, under its own name.
            copy_to(file, plain);
        } else {
            if (program.empty()) program = find_program(o);
            if (progress) progress(std::format("Unlocking {} of {}: {}", edat_number, edats, utf8_path(file.filename())));
            fs::remove(plain, ec);
            if (!in_place) copy_to(file, to);
            // (The encrypted copy goes whatever happens: left in the port's folder when RPCS3 couldn't be started, the game
            // found it and stopped on an encrypted file, where without it the content is only absent. One that was there
            // to begin with is the player's own, and stays.)
            try {
                run_decrypt(program, to);
            } catch (...) {
                if (!in_place) fs::remove(to, ec);
                throw;
            }
            if (!in_place) fs::remove(to, ec);
        }
        if (const std::string problem = check_plain(plain, file); !problem.empty()) {
            fs::remove(plain, ec);
            fail(std::format("{}: {}.{} RPCS3 decrypts content with the licence it holds: install the content's .rap in RPCS3 (File > "
                             "Install Packages/Raps/Edats) if it came with one, check that the game plays it in RPCS3, then run this "
                             "again. If that isn't enough, RPCS3 is asking for the file's key (a KLIC), which this tool can't give it: decrypt the "
                             "files in RPCS3's own window (Utilities > Decrypt PS3 Binaries), which asks you for it, leave the .unedat files it "
                             "makes beside the .edat files, and run this again: they are used as they are.",
                             utf8_path(relative), problem, licence_note(file)));
        }
        ++decrypted;
        report += std::format("{} {}\n", already ? "copied   " : "decrypted", utf8_path(relative));
    }
    if (decrypted + kept == 0)
        fail(std::format("{} holds no EDAT files: there is no downloadable content to install.", utf8_path(usrdir)));
    report += std::format("{} file(s) decrypted, {} there already, in {}\n", decrypted, kept, utf8_path(target));
    return report;
}

std::vector<fs::path> rpcs3_folders(const fs::path& game, const fs::path& hdd) {
    GameFiles files;
    if (auto found = find_game(game)) files = std::move(*found);
    std::vector<fs::path> out;
    for (const fs::path& flash : flash_candidates(files)) {
        const fs::path folder = flash.parent_path();
        std::error_code ec;
        if (!fs::is_directory(folder / "dev_hdd0", ec)) continue;
        // (This port's own data folder, which has a dev_hdd0 too: the one the launcher gives, and the usual one.)
        if (fs::equivalent(folder, hdd.parent_path(), ec) || fs::equivalent(folder, user_data_folder(), ec)) continue;
        if (std::ranges::any_of(out, [&](const fs::path& known) {
                std::error_code same_ec;
                return fs::equivalent(known, folder, same_ec);
            }))
            continue;  // (RPCS3 and rpcs3 beside the game, where names ignore case)
        out.push_back(folder);
    }
    return out;
}

namespace {

// The content files in `usrdir` (its own folder, not below) still encrypted and with no usable copy in the port's
// `right` (its game folder's USRDIR): what the launcher's button would unlock.
std::vector<fs::path> waiting_in(const fs::path& usrdir, const fs::path& right) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(usrdir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec)) continue;
        std::string name;
        try {
            name = utf8_path(it->path().filename());
        } catch (const std::system_error&) {
            continue;
        }
        if (!is_edat_name(name) || content_kind(name) == ContentKind::other) continue;
        if (fs::exists(right / it->path().filename(), entry_ec) && content_readable(right / it->path().filename())) continue;
        if (content_readable(it->path())) continue;  // (decrypted already: install_content copies it without RPCS3)
        out.push_back(it->path());
    }
    std::ranges::sort(out);
    return out;
}

struct Waiting {
    fs::path rpcs3;               // RPCS3's folder that holds them; empty: they are in the port's own folder
    fs::path from;                // the content's folder (PARAM.SFO and USRDIR)
    std::vector<fs::path> files;  // still encrypted
};

// RPCS3's content first (what it installed from the .pkg, and its own .rap with it), then the port's own folder.
Waiting find_waiting(const std::vector<fs::path>& folders, const fs::path& hdd) {
    const fs::path own = hdd / "game" / std::string(kContentFolder);
    for (const fs::path& rpcs3 : folders) {
        Source source;
        try {
            source = content_source(rpcs3);
        } catch (const std::exception&) {
            continue;
        }
        if (source.folder.empty()) continue;
        if (auto files = waiting_in(source.usrdir, own / "USRDIR"); !files.empty()) return {rpcs3, source.folder, std::move(files)};
    }
    if (auto files = waiting_in(own / "USRDIR", own / "USRDIR"); !files.empty()) return {{}, own, std::move(files)};
    return {};
}

}  // namespace

std::string content_waiting(const fs::path& game, const fs::path& hdd) {
    const Waiting waiting = find_waiting(rpcs3_folders(game, hdd), hdd);
    if (waiting.files.empty()) return {};
    const size_t music = static_cast<size_t>(std::ranges::count_if(waiting.files, [](const fs::path& f) {
        return content_kind(utf8_path(f.filename())) == ContentKind::music;
    }));
    return std::format("Downloadable content was found still encrypted: {} file(s), {} of them music for DISC 2: Net DISC. RPCS3 can unlock it for "
                       "this game.",
                       waiting.files.size(), music);
}

std::string unlock_content(const fs::path& game, const fs::path& hdd, const std::function<void(const std::string&)>& progress) {
    const std::vector<fs::path> folders = rpcs3_folders(game, hdd);
    const Waiting waiting = find_waiting(folders, hdd);
    if (waiting.files.empty()) {
        const ContentReport ready = check_content(hdd);
        if (ready.music + ready.stickers + ready.events)
            return std::format("Nothing to unlock: {} music track(s), {} sticker(s) and {} event(s) are ready already.", ready.music, ready.stickers,
                               ready.events);
        fail("No downloadable content was found, in RPCS3 or in this game's folder. Install the content's .pkg in RPCS3 first (File > Install "
             "Packages/Raps/Edats), then try again.");
    }
    if (folders.empty())
        fail("RPCS3 wasn't found. Unlocking needs the RPCS3 that made EBOOT.elf: put its folder beside your game folder, or run "
             "qilin dlc <your RPCS3 folder> from the download's kit folder.");
    // What RPCS3 would fail on, said before it is started 20 times: the licence the files' plain header names (title.hpp's
    // edat_header: nothing decrypted). RPCS3's own folder is only read.
    fs::path rpcs3 = waiting.rpcs3.empty() ? folders.front() : waiting.rpcs3;
    if (const auto header = edat_header(waiting.files.front()); header && !header->content_id.empty()) {
        if (header->licence == kEdatLicenceRap) {
            fs::path rap;
            for (const fs::path& f : waiting.rpcs3.empty() ? folders : std::vector<fs::path>{waiting.rpcs3})
                if (rap = find_rap(f, header->content_id); !rap.empty()) {
                    rpcs3 = f;
                    break;
                }
            if (rap.empty()) {
                std::string text = std::format("RPCS3 has no licence (.rap) for this pack ({}): install {}.rap in RPCS3 (File > Install "
                                               "Packages/Raps/Edats), then try again.",
                                               header->content_id, header->content_id);
                if (const fs::path copied = find_rap(hdd, header->content_id); !copied.empty())
                    text += std::format(" The copy in {} can't be used there: only RPCS3 can use it.", utf8_path(copied.parent_path()));
                fail(text);
            }
        } else if (header->licence == kEdatLicenceFree) {
            fail(std::format("This pack is free content ({}): RPCS3 asks for its key (a KLIC) as it decrypts, which can't be answered from "
                             "here. Decrypt the files in RPCS3's own window (Utilities > Decrypt PS3 Binaries), leave the .unedat files "
                             "beside the .edat files, then try again.",
                             header->content_id));
        }
    }
    (void)install_content(ContentOptions{rpcs3, {}, hdd}, waiting.from, progress);
    const ContentReport ready = check_content(hdd);
    return std::format("Done: {} music track(s), {} sticker(s) and {} event(s) can now be used. The game finds them the next time it starts.",
                       ready.music, ready.stickers, ready.events);
}

}  // namespace qilin
