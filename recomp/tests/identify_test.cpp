// `qilin identify` (recomp/src/identify.hpp) on game folders made in memory (elf_builder.hpp): the supported build, the
// decrypted program or the fonts missing, another game, another version, another program, and what can't be read. No
// game files are needed: the tests give a supported build of their own, hashed from the synthetic files.
// `qilin_identify_test --qilin <qilin>` runs the real qilin instead, on a game folder whose name no ANSI code page holds.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <print>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "elf.hpp"
#include "elf_builder.hpp"
#include "identify.hpp"
#include "launcher_words.hpp"
#include "sha256.hpp"
#include "title.hpp"
#include "qilin/command_line.hpp"
#include "qilin/path.hpp"

#if defined(_WIN32)
#undef near  // (<windows.h>'s, from command_line.hpp)
#undef far
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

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

// A game folder: PS3_GAME/PARAM.SFO, PS3_GAME/USRDIR/EBOOT.BIN and (if `decrypted`) EBOOT.elf, and (if `fonts`) the
// console's fonts in dev_flash beside PS3_GAME.
void make_game(const fs::path& root, const Bytes& elf, std::string_view title_id, std::string_view version, bool decrypted, bool fonts) {
    std::error_code ec;
    fs::remove_all(root, ec);
    write(root / "PS3_GAME" / "PARAM.SFO", make_sfo({{"TITLE", "RIDGE RACER 7"}, {"TITLE_ID", std::string(title_id)}, {"VERSION", std::string(version)}}));
    write(root / "PS3_GAME" / "USRDIR" / "EBOOT.BIN", make_self(elf));
    if (decrypted) write(root / "PS3_GAME" / "USRDIR" / "EBOOT.elf", elf);
    for (const std::string_view name : kDiscFiles) write(root / "PS3_GAME" / "USRDIR" / std::string(name), Bytes{7});  // (the game's data, in name)
    if (fonts)
        for (const char* name : {"SCE-PS3-NR-R-JPN.TTF", "SCE-PS3-NR-R-EXT.TTF"}) write(root / "dev_flash" / "data" / "font" / name, Bytes{1, 2, 3});
}

// Only the fonts beside the game count here (not an RPCS3 the computer running the tests may have).
fs::path flash_in_game(const GameFiles& files) {
    const fs::path flash = files.usrdir.parent_path().parent_path() / "dev_flash";
    return holds_game_fonts(flash) ? flash : fs::path();
}

// Runs a program with these arguments (none parsed by a shell), its standard output to `out`: its exit code, or -1 if it
// couldn't be run.
int run_program(const fs::path& program, const std::vector<fs::path>& args, const fs::path& out) {
#if defined(_WIN32)
    // Quoted as CommandLineToArgvW reads it back.
    auto quote = [](const std::wstring& text) {
        std::wstring q = L"\"";
        size_t slashes = 0;
        for (const wchar_t ch : text) {
            if (ch == L'\\') {
                ++slashes;
            } else {
                if (ch == L'"') q.append(slashes + 1, L'\\');
                slashes = 0;
            }
            q += ch;
        }
        q.append(slashes, L'\\');
        return q + L"\"";
    };
    std::wstring line = quote(program.native());
    for (const fs::path& a : args) line += L" " + quote(a.native());
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    const HANDLE file = CreateFileW(out.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return -1;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = file;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(file);
    if (!started) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
#else
    std::vector<std::string> strings{program.string()};
    for (const fs::path& a : args) strings.push_back(a.string());
    std::vector<char*> argv;
    for (std::string& text : strings) argv.push_back(text.data());
    argv.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || dup2(fd, 1) < 0) _exit(127);
        execv(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

std::string file_text(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// The real qilin, as the launcher runs it, on a game folder whose name no single ANSI code page holds (Japanese and
// accents together): it must read its arguments in UTF-8 from the UTF-16 command line on Windows, and every path it
// makes from one, or finds in the folder, must stay Unicode.
int test_command_line(const fs::path& qilin_exe) {
    const fs::path root = (fs::temp_directory_path() / u8"qilin-rr7-\u30ea\u30c3\u30b8 \u00e9t\u00e9").concat("-" + std::to_string(std::random_device{}()));
    const fs::path game = root / u8"\u30ea\u30c3\u30b8\u30ec\u30fc\u30b5\u30fc7 \u00e9t\u00e9 \u00fc";
    make_game(game, make_elf(), "BLUS30001", "01.02", true, true);
    write(game / "PS3_GAME" / "USRDIR" / u8"\u4fdd\u5b58 \u00e9.txt", Bytes{1});  // (a file the search for EBOOT.BIN passes)
    const fs::path out = root / u8"identify \u00e9.json";

    // The fixture's PARAM.SFO names the supported build; its EBOOT.BIN is no disc's: exit 3, the folder read through.
    CHECK(run_program(qilin_exe, {"identify", game, "--json"}, out) == 3);
    const std::string json = file_text(out);
    CHECK(has(json, "\"id\": \"BLUS30001\"") && has(json, "\"version\": \"01.02\""));
    CHECK(has(json, "EBOOT.BIN isn't the one on the disc"));
    if (failures) std::println(stderr, "  qilin identify said: {}", json);
    // A name that isn't there is told apart (so the case above did find the folder).
    CHECK(run_program(qilin_exe, {"identify", game / u8"\u4fdd", "--json"}, out) == 2);
    CHECK(run_program(qilin_exe, {"identify", game, "--build", "--json"}, out) == 2);
    CHECK(has(file_text(out), "--build needs a name after it"));

    // The folder of the fonts, for "Play on iPad", in UTF-8; none named for a folder that isn't a game's.
    CHECK(run_program(qilin_exe, {"fonts", game}, out) == 0);
    std::string fonts = file_text(out);
    while (fonts.ends_with('\n') || fonts.ends_with('\r')) fonts.pop_back();
    CHECK(fs::equivalent(native_path(fonts), game / "dev_flash" / "data" / "font"));
    CHECK(run_program(qilin_exe, {"fonts", game / u8"\u4fdd"}, out) == 1 && file_text(out).empty());

    // A file read and one written (--json), both named by arguments.
    const fs::path info = root / u8"info \u4fdd\u5b58 \u00e9.json";
    CHECK(run_program(qilin_exe, {"info", game / "PS3_GAME" / "PARAM.SFO", "--json", info}, root / "info.txt") == 0);
    CHECK(has(file_text(info), "\"TITLE_ID\": \"BLUS30001\""));
    const fs::path malformed = root / "malformed" / "PARAM.SFO";
    write(malformed, make_sfo({{"TITLE", "Ridge \xff"}, {"TITLE_ID", "BLUS30001"}}));
    CHECK(run_program(qilin_exe, {"info", malformed, "--json", info}, root / "info.txt") == 0);
    CHECK(has(file_text(info), "\"TITLE\": \"Ridge \\ufffd\""));
    CHECK(run_program(qilin_exe, {"info", game / "absent.sfo", "--json", "--files"}, root / "info.txt") == 2);
    if (failures) std::println(stderr, "  qilin info said: {}", file_text(root / "info.txt"));

    // lift's output folder (--out), the program found in the game folder.
    const fs::path gen = root / u8"gen 保存 é";
    CHECK(run_program(qilin_exe, {"lift", game, "--out", gen}, root / "lift.txt") == 0);
    CHECK(fs::exists(gen / "stubs.cpp") && fs::exists(gen / "table.cpp"));
    if (failures) std::println(stderr, "  qilin lift said: {}", file_text(root / "lift.txt"));

    std::error_code ec;
    fs::remove_all(root, ec);
    if (failures) {
        std::println(stderr, "{} checks failed", failures);
        return 1;
    }
    std::println("qilin's command line: all checks passed");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const CommandLine command_line(argc, argv);
    if (command_line.count() == 3 && std::string_view(command_line.values()[1]) == "--qilin")
        return test_command_line(native_path(command_line.values()[2]));
    const fs::path root = (fs::temp_directory_path() / "qilin-rr7-identify-test").concat("-" + std::to_string(std::random_device{}()));
    const fs::path game = root / "Ridge Racer 7 (USA)";
    const Bytes elf = make_elf();
    const auto program = Elf::parse(elf);
    CHECK(program.has_value());
    if (!program) return 1;
    const std::string self_hash = sha256_hex(make_self(elf)), program_hash = program_sha256(*program);
    const SupportedBuild builds[] = {{"Ridge Racer 7 (USA)", "BLUS30001", "01.02", self_hash, program_hash, "Ridge Racer 7"}};
    // (The launcher shows each answer in its language: no sentence of one is left in English.)
    const auto look = [](const fs::path& input, const IdentifyOptions& o) {
        Identity id = identify(input, o);
        failures += english_left(id.message);
        return id;
    };
    const IdentifyOptions options{.want = "Ridge Racer 7 (USA)", .builds = builds, .flash = flash_in_game, .make_program = nullptr};

    // A file another program holds alone, or a folder that can't be listed, is called that: not damaged, not without a game.
    make_game(game, elf, "BLUS30001", "01.02", true, true);
#if defined(_WIN32)
    for (const fs::path& held : {game / "PS3_GAME" / "PARAM.SFO", game / "PS3_GAME" / "USRDIR" / "EBOOT.BIN", game / "PS3_GAME" / "USRDIR" / "EBOOT.elf", game,
                                 game / "PS3_GAME", game / "PS3_GAME" / "USRDIR"}) {
        const HANDLE h = CreateFileW(held.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        const Identity id = look(game, options);
        CHECK(id.code == 2 && has(id.message, "can't be opened: another program may ") && !has(id.message, "damaged"));
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
#else
    fs::permissions(game, fs::perms::none);
    if (std::error_code closed; fs::directory_iterator(game, closed), closed) {  // (root lists it all the same)
        const Identity id = look(game, options);
        CHECK(id.code == 2 && has(id.message, "That folder can't be opened"));
    }
    fs::permissions(game, fs::perms::owner_all);
#endif

    // The supported build, from the disc's folder, PS3_GAME or USRDIR.
    make_game(game, elf, "BLUS30001", "01.02", true, true);
    for (const fs::path& given : {game, game / "PS3_GAME", game / "PS3_GAME" / "USRDIR"}) {
        const Identity i = look(given, options);
        CHECK(i.code == 0 && i.ok);
        CHECK(i.title == "Ridge Racer 7 (USA)" && i.id == "BLUS30001" && i.version == "01.02");
        CHECK(has(i.message, "the right game folder"));
        const std::string json = to_json(i);
        CHECK(has(json, "\"ok\": true") && has(json, "\"id\": \"BLUS30001\""));
    }
    {
        const auto canonical = game / "PS3_GAME" / "USRDIR" / "EBOOT.elf";
        const auto alternate = canonical.parent_path() / "eboot.ELF";
        if (!fs::exists(alternate)) {  // case-sensitive filesystem
            fs::rename(canonical, alternate);
            const auto alternate_only = find_game(game);
            CHECK(alternate_only && alternate_only->elf == alternate);
            write(canonical, elf);
            const auto preferred = find_game(game);
            CHECK(preferred && preferred->elf == canonical);
            fs::remove(alternate);
        }
    }
    // The program's hash is of its segments: what lies outside them (the zeros RPCS3 writes there) doesn't count.
    {
        Bytes changed = elf;
        changed[kDataAt + 0x40] ^= 0xff;  // (padding before the section names: outside every segment)
        const auto other = Elf::parse(changed);
        CHECK(other && program_sha256(*other) == program_hash);
    }
    // No decrypted program: how to make it with RPCS3.
    make_game(game, elf, "BLUS30001", "01.02", false, true);
    {
        const Identity i = look(game, options);
        CHECK(i.code == 3 && !i.ok && i.id == "BLUS30001");
        CHECK(has(i.message, "EBOOT.elf") && has(i.message, "Decrypt PS3 Binaries") && has(i.message, "PS3_GAME/USRDIR"));
        CHECK(!has(i.message, "fonts weren't found"));
    }
    // Neither: both said at once (with RPCS3 beside the game, which does both), not the fonts only after EBOOT.elf is made.
    make_game(game, elf, "BLUS30001", "01.02", false, false);
    {
        const Identity i = look(game, options);
        CHECK(i.code == 3 && has(i.message, "Decrypt PS3 Binaries") && has(i.message, "The PS3's fonts weren't found either") &&
              has(i.message, "Install Firmware") && has(i.message, "named RPCS3"));
    }
    // The folder above the game's: the one game folder in it is used; with two, it says to choose one.
    {
        const fs::path above = game.parent_path() / "games";
        make_game(above / "Ridge Racer 7 (USA)", elf, "BLUS30001", "01.02", true, true);
        const Identity one = look(above, options);
        CHECK(one.code == 0 && one.ok && one.id == "BLUS30001");
        make_game(above / "Another copy", elf, "BLUS30001", "01.02", true, true);
        const Identity two = look(above, options);
        CHECK(two.code == 2 && has(two.message, "more than one game folder (Another copy, Ridge Racer 7 (USA))"));
        std::error_code ec;
        fs::remove_all(above, ec);
    }
    // The same in a folder whose own name has a parenthesis: the names, not part of the path (it read "(PS3) itself, ...").
    {
        const fs::path above = game.parent_path() / "Games (PS3)";
        make_game(above / "A", elf, "BLUS30001", "01.02", true, true);
        make_game(above / "B", elf, "BLUS30001", "01.02", true, true);
        const Identity two = look(above, options);
        CHECK(two.code == 2 && has(two.message, "more than one game folder (A, B): choose"));
        std::error_code ec;
        fs::remove_all(above, ec);
    }
    // PS3_GAME without USRDIR (a copy cut short): said so, not "give the folder holding PS3_GAME".
    {
        const fs::path cut = game.parent_path() / "cut short";
        write(cut / "PS3_GAME" / "PARAM.SFO", Bytes{1});
        const Identity i = look(cut, options);
        CHECK(i.code == 2 && has(i.message, "no USRDIR folder") && has(i.message, "incomplete"));
        const auto found = find_game(cut);
        CHECK(!found && has(found.error(), "has no USRDIR folder"));
        std::error_code ec;
        fs::remove_all(cut, ec);
    }
    // A name with no folder in it, from the current folder: EBOOT.BIN, and USRDIR as "." (EBOOT.elf and PARAM.SFO were not
    // found beside them: their folder was taken to be "").
    make_game(game, elf, "BLUS30001", "01.02", true, true);
    {
        std::error_code ec;
        const fs::path was = fs::current_path(ec);
        fs::current_path(game / "PS3_GAME" / "USRDIR", ec);
        if (!ec) {
            const auto by_name = find_game("EBOOT.BIN");
            CHECK(by_name && !by_name->elf.empty() && !by_name->sfo.empty());
            const auto here = find_game(".");
            CHECK(here && !here->self.empty() && !here->sfo.empty());
            const Identity dot = look(".", options);
            if (dot.code != 0) std::println(stderr, "identify(.): {}", dot.message);
            CHECK(dot.code == 0);
            fs::current_path(was, ec);
        }
    }
    // No fonts: how to install the system software.
    make_game(game, elf, "BLUS30001", "01.02", true, false);
    {
        const Identity i = look(game, options);
        CHECK(i.code == 3 && !i.ok);
        CHECK(has(i.message, "fonts") && has(i.message, "Install Firmware") && has(i.message, "dev_flash"));
    }
    // Another game, another version.
    make_game(game, elf, "BLES00001", "01.00", true, true);
    {
        const Identity i = look(game, options);
        CHECK(i.code == 3 && !i.ok && i.id == "BLES00001" && i.version == "01.00");
        CHECK(has(i.message, "BLES00001, Europe, version 01.00") && has(i.message, "This download is for Ridge Racer 7 (USA), BLUS30001 version 01.02."));
    }
    make_game(game, elf, "BLUS30001", "01.00", true, true);
    CHECK(look(game, options).code == 3);
    // Another program (a changed EBOOT.BIN; a decrypted program that isn't this EBOOT.BIN's).
    {
        Bytes changed = elf;
        changed[kTextAt] ^= 0xff;
        make_game(game, changed, "BLUS30001", "01.02", true, true);
        const Identity i = look(game, options);
        CHECK(i.code == 3 && has(i.message, "EBOOT.BIN isn't the one on the disc"));
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        write(game / "PS3_GAME" / "USRDIR" / "EBOOT.elf", changed);
        const Identity j = look(game, options);
        CHECK(j.code == 3 && has(j.message, "isn't the decrypted program"));
        write(game / "PS3_GAME" / "USRDIR" / "EBOOT.elf", Bytes{1, 2});
        CHECK(look(game, options).code == 3);
    }
    // What can't be read: nothing there, a file, an empty folder, a folder with no PARAM.SFO; a build it doesn't know.
    {
        CHECK(look(root / "nothing", options).code == 2);
        write(root / "two bytes.bin", Bytes{9, 0});
        CHECK(look(root / "two bytes.bin", options).code == 2);
        CHECK(has(look(root / "two bytes.bin", options).message, "That's a file, not a game folder."));
        write(root / "Ridge Racer 7.ISO", Bytes{9, 0});
        const Identity image = look(root / "Ridge Racer 7.ISO", options);
        CHECK(image.code == 2 && has(image.message, "disc image (.iso)") && has(image.message, "PS3_GAME"));
        CHECK(has(look(root / "nothing", options).message, "That isn't a game folder."));
        fs::create_directories(root / "empty");
        const Identity i = look(root / "empty", options);
        CHECK(i.code == 2 && !i.ok && has(i.message, "PS3_GAME"));
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        fs::remove(game / "PS3_GAME" / "PARAM.SFO");
        CHECK(look(game, options).code == 2);
        IdentifyOptions unknown = options;
        unknown.want = "Ridge Racer 7 (Japan)";
        CHECK(look(game, unknown).code == 2);
    }
    // The downloads' name takes every build under it: the USA disc pinned, the Japanese one (not yet seen) on its title id.
    {
        const SupportedBuild both[] = {builds[0], {"Ridge Racer 7 (Japan)", "BLJS10001", "", "", "", "Ridge Racer 7"}};
        const IdentifyOptions any{.want = "Ridge Racer 7", .builds = both, .flash = flash_in_game, .make_program = nullptr};
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        CHECK(look(game, any).code == 0 && look(game, any).title == "Ridge Racer 7 (USA)");
        make_game(game, elf, "BLJS10001", "01.00", true, true);
        const Identity j = look(game, any);
        CHECK(j.code == 0 && j.ok && j.title == "Ridge Racer 7 (Japan)" && j.id == "BLJS10001" && j.version == "01.00");
        CHECK(has(j.message, "BLJS10001 version 01.00") && has(j.message, "isn't officially supported"));
        // The downloads' older name is still the USA disc alone.
        CHECK(look(game, IdentifyOptions{.want = "Ridge Racer 7 (USA)", .builds = both, .flash = flash_in_game, .make_program = nullptr}).code == 3);
        // Still checked: the decrypted program is there, and is EBOOT.BIN's.
        make_game(game, elf, "BLJS10001", "01.00", false, true);
        CHECK(look(game, any).code == 3);
        make_game(game, elf, "BLES00001", "01.00", true, true);
        const Identity k = look(game, any);
        CHECK(k.code == 3 && has(k.message, "This download is for Ridge Racer 7 (USA), BLUS30001 version 01.02 or Ridge Racer 7 (Japan), BLJS10001."));
    }
    // A missing EBOOT.elf is made with the RPCS3 found beside the fonts, and checked as one put there by hand.
    {
        int asked = 0;
        const auto maker = [&](const Bytes& made_elf, std::string failure) {
            return [&asked, &game, made_elf, failure](const fs::path& at, const fs::path& flash) {
                ++asked;
                CHECK(at == game && flash == game / "dev_flash");
                if (failure.empty()) write(at / "PS3_GAME" / "USRDIR" / "EBOOT.elf", made_elf);
                return failure;
            };
        };
        make_game(game, elf, "BLUS30001", "01.02", false, true);
        IdentifyOptions with_rpcs3 = options;
        with_rpcs3.make_program = maker(elf, "");
        const Identity made = look(game, with_rpcs3);
        CHECK(asked == 1 && made.code == 0 && has(made.message, "EBOOT.elf was made from its EBOOT.BIN with RPCS3"));
        CHECK(look(game, with_rpcs3).code == 0 && asked == 1);  // (there now: not made again)
        make_game(game, elf, "BLUS30001", "01.02", false, true);
        with_rpcs3.make_program = maker(elf, "RPCS3's program wasn't found");
        const Identity failed = look(game, with_rpcs3);
        CHECK(asked == 2 && failed.code == 3 && has(failed.message, "Decrypt PS3 Binaries"));
        // No fonts found: no RPCS3 either, so it isn't asked.
        make_game(game, elf, "BLUS30001", "01.02", false, false);
        with_rpcs3.make_program = maker(elf, "");
        CHECK(look(game, with_rpcs3).code == 3 && asked == 2);
    }
    // Every release: the pinned ones, another version of each, and any other release whose PARAM.SFO names the game.
    {
        const SupportedBuild all[] = {{"Ridge Racer 7", "", "", "", "", "Ridge Racer 7"},
                                      {"Ridge Racer 7 (USA)", "BLUS30001", "", "", "", "Ridge Racer 7"},
                                      builds[0]};
        const IdentifyOptions any{.want = "Ridge Racer 7", .builds = all, .flash = flash_in_game, .make_program = nullptr};
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        const Identity pinned = look(game, any);
        CHECK(pinned.code == 0 && pinned.title == "Ridge Racer 7 (USA)" && !has(pinned.message, "isn't officially supported"));
        make_game(game, elf, "BLUS30001", "01.00", true, true);
        const Identity older = look(game, any);
        CHECK(older.code == 0 && older.title == "Ridge Racer 7 (USA)" && has(older.message, "BLUS30001 version 01.00") && has(older.message, "isn't officially supported"));
        make_game(game, elf, "BCES00009", "01.00", true, true);
        const Identity europe = look(game, any);
        CHECK(europe.code == 0 && europe.title == "Ridge Racer 7" && has(europe.message, "Ridge Racer 7, BCES00009 version 01.00"));
        // Another game isn't taken for it.
        write(game / "PS3_GAME" / "PARAM.SFO", make_sfo({{"TITLE", "RIDGE RACER 6"}, {"TITLE_ID", "BLES00001"}, {"VERSION", "01.00"}}));
        const Identity other = look(game, any);
        CHECK(other.code == 3 && has(other.message, "This download is for Ridge Racer 7 (USA), BLUS30001 version 01.02 or another release of Ridge Racer 7."));
    }
    // An unpinned version of a known regional disc can use a different display title.
    {
        for (const auto& [serial, name] : {std::pair{"BCAS20001", "Ridge Racer 7 (Asia)"},
                                          std::pair{"BCES00009", "Ridge Racer 7 (Europe)"}}) {
            make_game(game, elf, serial, "02.00", true, true);
            write(game / "PS3_GAME" / "PARAM.SFO", make_sfo({{"TITLE", "Localized display title"}, {"TITLE_ID", serial}, {"VERSION", "02.00"}}));
            for (const std::string_view want : {std::string_view("Ridge Racer 7"), std::string_view(name)}) {
                const IdentifyOptions regional{.want = want, .builds = supported_builds(), .flash = flash_in_game, .make_program = nullptr};
                const Identity alternate = look(game, regional);
                CHECK(alternate.ok && alternate.title == name && alternate.id == serial && alternate.version == "02.00");
                CHECK(has(alternate.message, "isn't officially supported"));
            }
        }
    }
    // The disc's data files: one missing, one split in parts as on a FAT32 drive, one empty (GitHub issue 2).
    {
        const fs::path usrdir = game / "PS3_GAME" / "USRDIR";
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        fs::remove(usrdir / "intro.pam");
        const Identity i = look(game, options);
        CHECK(i.code == 3 && has(i.message, "Missing from") && has(i.message, ": intro.pam."));
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        fs::remove(usrdir / "RR7.DAT");
        write(usrdir / "RR7.DAT.66600", Bytes{1});
        write(usrdir / "RR7.DAT.66601", Bytes{2});
        CHECK(look(game, options).ok && split_parts(usrdir, "RR7.DAT").size() == 2);  // (the game reads them as one: fs.cpp)
        CHECK(check_disc_files(usrdir, 2).empty() && has(check_disc_files(usrdir, 3), "in 2 parts, is 2 bytes"));
        write(usrdir / "RR7.DAT.66601", Bytes{});
        CHECK(look(game, options).code == 3);
        fs::remove(usrdir / "RR7.DAT.66600");
        CHECK(has(check_disc_files(usrdir), "Missing from"));
        fs::remove(usrdir / "RR7.DAT.66601");
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        write(usrdir / "BGM.nub", Bytes{});
        CHECK(look(game, options).code == 3);
        // Shorter than the program's directory says: only with a directory to go by (the test's program has none).
        make_game(game, elf, "BLUS30001", "01.02", true, true);
        CHECK(check_disc_files(usrdir).empty() && check_disc_files(usrdir, 1).empty());
        CHECK(has(check_disc_files(usrdir, 2), "the copy is incomplete"));
        failures += english_left(check_disc_files(usrdir, 2));
        failures += english_left("RR7.DAT can't be read (x): another program may hold it, or the folder's permissions keep it out. Close that program, or copy "
                                 "PS3_GAME again to a folder of your own.");
        write(usrdir / "RR7.DAT", Bytes{1, 2});
        CHECK(check_disc_files(usrdir, 2).empty() && has(check_disc_files(usrdir, 1), "longer than"));
        std::string longer;
        CHECK(check_disc_files(usrdir, 1, &longer).empty() && has(longer, "longer than"));  // (a disc nobody has measured)
        // Music and films cut short: named where the disc is known.
        constexpr std::string_view usa = "689f9704ee9dbd982c48de646f07d69c193a46513d75b6f95f20a206c7754831";
        CHECK(short_disc_files(usrdir, "another").empty() && short_disc_files(usrdir, usa).starts_with("BGM.nub, Game_DJ.nub, title.pam"));
        fs::resize_file(usrdir / "menu.pam", known_disc_file_size(usa, "menu.pam"));
        CHECK(!has(short_disc_files(usrdir, usa), "menu.pam") && has(short_disc_files(usrdir, usa), "e3.pam"));
        fs::resize_file(usrdir / "menu.pam", 1);
    }
    // The fonts are found beside the game by title.hpp's own search too.
    make_game(game, elf, "BLUS30001", "01.02", true, true);
    {
        const auto files = find_game(game);
        CHECK(files && fs::equivalent(find_flash(*files), game / "dev_flash"));
        CHECK(files && !flash_candidates(*files).empty());
        // "Play on iPad" of the folder PS3_GAME itself: the fonts are in it there.
        fs::rename(game / "dev_flash", game / "PS3_GAME" / "dev_flash");
        const auto alone = find_game(game / "PS3_GAME");
        CHECK(alone && fs::exists(find_flash(*alone)) && fs::equivalent(find_flash(*alone), game / "PS3_GAME" / "dev_flash"));
        fs::rename(game / "PS3_GAME" / "dev_flash", game / "dev_flash");
        // The game's folder in RPCS3's "games": the fonts are found, and RPCS3 is looked for no wider than before.
        const fs::path around = game.parent_path().parent_path() / "dev_flash";
        fs::rename(game / "dev_flash", around);
        CHECK(fs::exists(find_flash(*files)) && fs::equivalent(find_flash(*files), around));
        CHECK(std::ranges::none_of(flash_candidates(*files), [&](const fs::path& f) { return f == around; }));
        fs::rename(around, game / "dev_flash");
        // The folders a report isn't to name: RPCS3's, used or not, but not the game's (fonts in it) nor the data folder.
        const fs::path rpcs3 = game.parent_path() / "RPCS3", data = game.parent_path().parent_path() / "RPCS3";
        fs::create_directories(rpcs3 / "dev_hdd0"), fs::create_directories(data / "dev_hdd0");
        const auto folders = rpcs3_folders(*files, data);
        CHECK(std::ranges::count_if(folders, [&](const fs::path& f) { return fs::equivalent(f, rpcs3); }) == 1);
        CHECK(std::ranges::none_of(folders, [&](const fs::path& f) { return fs::equivalent(f, game) || fs::equivalent(f, data); }));
        fs::remove_all(rpcs3), fs::remove_all(data);
    }
    // A folder with the disc's image in it, and no game: the image is what to choose.
    {
        const fs::path images = game.parent_path() / "images only";
        fs::create_directories(images);
        const Identity none = look(images, options);
        std::ofstream(images / "Ridge Racer 7.ISO") << "image";
        const Identity one = look(images, options);
        CHECK(none.code == 2 && !has(none.message, "disc image"));
        CHECK(one.code == 2 && has(one.message, "There's no PS3 game in that folder.") && has(one.message, "Or choose your disc image: Ridge Racer 7.ISO in that folder is one. This download is for "));
    }
    // A JSON string keeps quotes, backslashes and control characters escaped.
    CHECK(has(to_json(Identity{0, true, "valid \xc3\xa9 wrong \xed\xa0\x80", "", "", "truncated \xe2\x82"}),
              "valid \xc3\xa9 wrong \\ufffd\\ufffd\\ufffd"));
    CHECK(has(to_json(Identity{0, true, "", "", "", "truncated \xe2\x82"}), "truncated \\ufffd\\ufffd"));
    CHECK(to_json(Identity{2, false, "a \"b\"\\", "", "", "x\ny"}) ==
          "{\"ok\": false, \"title\": \"a \\\"b\\\"\\\\\", \"id\": \"\", \"version\": \"\", \"message\": \"x\\ny\"}");
    std::error_code ec;
    fs::remove_all(root, ec);
    if (failures) {
        std::println(stderr, "{} checks failed", failures);
        return 1;
    }
    std::println("identify: all checks passed");
    return 0;
}
