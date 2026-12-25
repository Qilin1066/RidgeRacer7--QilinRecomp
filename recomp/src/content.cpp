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

std::string install_content(const ContentOptions& o) {
    const Source source = content_source(o.rpcs3);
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
            fs::remove(plain, ec);
            copy_to(file, to);
            // (The encrypted copy goes whatever happens: left in the port's folder when RPCS3 couldn't be started, the game
            // found it and stopped on an encrypted file, where without it the content is only absent.)
            try {
                run_decrypt(program, to);
            } catch (...) {
                fs::remove(to, ec);
                throw;
            }
            fs::remove(to, ec);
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

}  // namespace qilin
