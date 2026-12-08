// `qilin dlc` (content.hpp). Tool code: std::format is fine here.
#include "content.hpp"

#include <algorithm>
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

#include "media.hpp"
#include "qilin/path.hpp"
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

// The content's folder: <rpcs3>/dev_hdd0/game/BLJS10001, <rpcs3>/game/BLJS10001 (given dev_hdd0), or <rpcs3> itself.
fs::path content_folder(const fs::path& rpcs3) {
    const std::string name(kContentFolder);
    for (const fs::path& p : {rpcs3 / "dev_hdd0" / "game" / name, rpcs3 / "game" / name, rpcs3})
        if (has_content(p)) return p;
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
    fail(std::format("RPCS3's program wasn't found in {}: give it with --rpcs3 <program> (rpcs3.exe on Windows, the AppImage on "
                     "Linux, RPCS3.app/Contents/MacOS/rpcs3 on a Mac).",
                     utf8_path(o.rpcs3)));
}

// Runs `<program> --decrypt <file>`; RPCS3 writes <file>.unedat beside it.
void run_decrypt(const fs::path& program, const fs::path& file) {
#if defined(_WIN32)
    // Started directly and waited for: rpcs3.exe is a windowed program, which cmd.exe wouldn't wait for.
    std::wstring line = L"\"" + program.native() + L"\" --decrypt \"" + file.native() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
        fail(std::format("{} couldn't be started (error {}).", utf8_path(program), GetLastError()));
    WaitForSingleObject(process.hProcess, INFINITE);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
#else
    const auto quoted = [](const std::string& s) {
        std::string out = "'";
        for (const char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
        return out + "'";
    };
    const std::string line = quoted(program.string()) + " --decrypt " + quoted(file.string()) + " >/dev/null 2>&1";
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
    if (fs::file_size(plain, ec) == 0) return "RPCS3's decrypted copy is empty";
    if (is_encrypted_edat(head_of(plain))) return "RPCS3's copy is still encrypted";
    if (ends_with_nocase(edat, ".nub.edat")) {
        if (auto bank = NubBank::load(plain); !bank) return "RPCS3's copy isn't a sound bank (" + bank.error() + ")";
    }
    return {};
}

void copy_to(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    if (!fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec))
        fail(std::format("{} can't be copied to {}: {}", utf8_path(from), utf8_path(to), ec.message()));
}

}  // namespace

std::string install_content(const ContentOptions& o) {
    const fs::path source = content_folder(o.rpcs3);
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
    for (fs::directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path to = target / it->path().filename();
        if (fs::exists(to, ec)) continue;
        copy_to(it->path(), to);
        report += std::format("copied   {}\n", utf8_path(it->path().filename()));
    }

    // USRDIR: each EDAT decrypted by RPCS3; anything else copied as it is.
    const fs::path usrdir = source / "USRDIR";
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(usrdir, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec)) files.push_back(it->path());
    if (ec) fail(std::format("{} can't be read: {}", utf8_path(usrdir), ec.message()));
    std::ranges::sort(files);
    fs::path program;
    size_t decrypted = 0, kept = 0;
    for (const fs::path& file : files) {
        const fs::path relative = fs::relative(file, usrdir, ec);
        const fs::path to = target / "USRDIR" / relative;
        if (ends_with_nocase(file, kDecryptedSuffix)) continue;  // an earlier decryption's copy in RPCS3's folder: made again here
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
        const bool already = !is_encrypted_edat(head_of(file));
        if (already) {
            // Decrypted already, under its own name.
            copy_to(file, plain);
        } else {
            if (program.empty()) program = find_program(o);
            fs::remove(plain, ec);
            copy_to(file, to);
            run_decrypt(program, to);
            fs::remove(to, ec);
        }
        if (const std::string problem = check_plain(plain, file); !problem.empty()) {
            fs::remove(plain, ec);
            fail(std::format("{}: {}. RPCS3 decrypts content with the licence it holds: install the content's .rap in RPCS3 (File > "
                             "Install Packages/Raps/Edats) if it came with one, check that the game plays it in RPCS3, then run this "
                             "again.",
                             utf8_path(relative), problem));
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
