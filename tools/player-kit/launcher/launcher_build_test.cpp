// The launcher's build on Windows, Linux and macOS, with stand-ins for the
// recompiler, the compiler and the game (test_stub.cpp): what is compiled
// again and what comes from the cache, the identity that decides a rebuild,
// the space check, Unicode and shell metacharacters in every path, the
// compiler's own leading arguments (zig's "c++"), game.txt's defaults (Toy
// Commander's first downloads), and a second kit with everything game.txt
// can say: a folder as the input, several steps with placeholders, a tool
// whose path has spaces, lifted files in subfolders of gen, the game's own
// arguments and the identify contract's three outcomes. A third kit with
// several games: each one's settings, folders and build, and a disc routed
// to the game it is. Then the project's
// real recompiler's identify on a Unicode path. On Windows also a locked
// .exe, another CPU and the command line's quoting. No game data.
//
//   qilin_launcher_build_test <test_stub> <qilin> <scratch folder>
//   qilin_launcher_build_test --front <launcher> <test_stub> <scratch folder>   (the program itself: test_front)
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winioctl.h>
#else
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <future>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "build.hpp"
#include "crash_report.hpp"
#include "disc_image.hpp"
#include "extras.hpp"
#include "input.hpp"
#include "ios_archive.hpp"
#include "ios_text.hpp"
#include "ios_transfer.hpp"
#include "kit.hpp"
#include "own_crash.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "profile_redaction.hpp"
#include "tidy.hpp"
#include "update.hpp"

// launcher.cmake gives the core and every target on it LAUNCHER_VERSION's number. Without it
// build.cpp and crash_report.cpp say "unknown"; this stand-in makes the checks below fail then.
#ifndef QILIN_LAUNCHER_VERSION
#define QILIN_LAUNCHER_VERSION "(not given by the build)"
#endif

namespace fs = std::filesystem;
using namespace qilin::launcher;

namespace {

int failures = 0;

void check(bool ok, const std::string& what, int line) {
    if (ok) return;
    std::printf("%s:%d: CHECK failed: %s\n", __FILE__, line, what.c_str());
    std::fflush(stdout);
    ++failures;
}
#define CHECK(x) check((x), #x, __LINE__)

void put(const fs::path& path, std::string_view text, bool append = false) {
    std::ofstream f(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
    f << text;
}

int count_lines(const fs::path& path, std::string_view what) {
    std::ifstream f(path);
    int n = 0;
    for (std::string line; std::getline(f, line);) n += line == what;
    return n;
}

std::string file_hash(const fs::path& path) {
    const auto h = sha256_file(path);
    return h ? *h : std::string();
}

#if defined(_WIN32)
void set_env(const char* name, const char* value) {
    SetEnvironmentVariableW(widen(name).c_str(), value ? widen(value).c_str() : nullptr);
}

void test_quoting() {
    for (const std::wstring s : {L"plain", L"with space", L"", L"quote\"inside", L"trailing\\", L"trailing space\\", L"a\\\\\"b",
                                 L"%PATH% & | < > ^", L"\x4fdd\x5b58 \x00e9", L"\\\\server\\share\\x y"}) {
        const std::wstring line = L"x.exe " + quote_argument(s);
        int argc = 0;
        wchar_t** argv = CommandLineToArgvW(line.c_str(), &argc);
        CHECK(argv && argc == 2 && s == argv[1]);
        if (argv) LocalFree(argv);
    }
}
#else
void set_env(const char* name, const char* value) {
    if (value) setenv(name, value, 1);
    else unsetenv(name);
}
#endif

// A copy that can run (the stand-in as each of the kit's programs).
#if !defined(_WIN32)
// The POSIX children's start: what they inherit and how a dropped handle ends them.
void test_posix_children(const fs::path& top) {
    fs::create_directories(top);
    const auto shell = [&](std::string script, fs::path out, bool build_tool = true) {
        Command c = tool("/bin/sh", {"-c", std::move(script)}, top, std::move(out));
        c.build_tool = build_tool;
        return c;
    };
    // A descriptor the launcher opened without close-on-exec stays out of the child. (Descriptor 9,
    // if it is free: every shell takes a one-digit number in a redirection.)
    if (fcntl(9, F_GETFD) == -1) {
        const int opened = open("/dev/null", O_RDONLY);
        CHECK(opened >= 0);
        const int leak = opened >= 0 ? dup2(opened, 9) : -1;
        if (opened >= 0 && opened != 9) close(opened);
        CHECK(leak == 9);
        const auto said = top / "fd.log";
        const auto code = run(shell("if (: <&9) 2>/dev/null; then echo leaked; else echo closed; fi", said));
        CHECK(code && *code == 0);
        CHECK(read_file(said).value_or("") == "closed\n");
        if (leak == 9) close(9);
    }
    // SIGPIPE ignored and SIGTERM blocked in the launcher: the child has both back (a shell
    // can't undo an ignored signal it starts with, so it would say "survived").
    {
        struct sigaction ignore {}, before {};
        ignore.sa_handler = SIG_IGN;
        sigemptyset(&ignore.sa_mask);
        sigaction(SIGPIPE, &ignore, &before);
        const auto code = run(shell("kill -PIPE $$; echo survived", top / "pipe.log"));
        CHECK(code && *code == 128 + SIGPIPE);
        sigaction(SIGPIPE, &before, nullptr);
    }
    {
        sigset_t term, old;
        sigemptyset(&term);
        sigaddset(&term, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &term, &old);
        const auto code = run(shell("kill -TERM $$; echo survived", top / "term.log"));
        pthread_sigmask(SIG_SETMASK, &old, nullptr);
        CHECK(code && *code == 128 + SIGTERM);
    }
    // A variable given twice: the last value, as on Windows.
    {
        Command c = shell("printf %s \"$QILIN_TWICE\"", top / "twice.log");
        c.environment = {{"QILIN_TWICE", "first"}, {"QILIN_TWICE", "last"}};
        const auto code = run(c);
        CHECK(code && *code == 0 && read_file(top / "twice.log").value_or("") == "last");
    }
    // A handle replaced while its child runs: a build tool ends (and is reaped), anything else
    // runs on and is reaped when it ends.
    const auto started_pid = [&](const fs::path& file) {
        for (int i = 0; i < 200; ++i) {
            const auto text = read_file(file);
            if (text && !text->empty() && text->back() == '\n') return static_cast<pid_t>(std::atoi(text->c_str()));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return pid_t{-1};
    };
    const auto gone = [](pid_t pid) {
        for (int i = 0; i < 200; ++i) {
            if (kill(pid, 0) != 0 && errno == ESRCH) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    for (const bool build_tool : {true, false}) {
        // (Named from the child's folder, top: the full path has the kit's $ and quotes in it,
        // which the shell would expand.)
        const std::string pid_name = build_tool ? "tool.pid" : "other.pid";
        const auto pid_file = top / pid_name;
        auto first = Process::start(shell("echo $$ > " + pid_name + "; exec sleep 30", top / "first.log", build_tool));
        CHECK(first.has_value());
        if (!first) continue;
        const pid_t pid = started_pid(pid_file);
        CHECK(pid > 0);
        auto second = Process::start(shell("exit 3", top / "second.log", build_tool));
        CHECK(second.has_value());
        if (!second || pid <= 0) continue;
        *first = std::move(*second);
        CHECK(first->wait() == 3);
        if (build_tool) {
            CHECK(kill(pid, 0) != 0 && errno == ESRCH);  // ended and reaped at once
        } else {
            CHECK(kill(pid, 0) == 0);  // still running
            kill(pid, SIGKILL);
            CHECK(gone(pid));  // reaped by its own thread, not left a zombie
        }
    }
}
#endif

void copy_program(const fs::path& from, const fs::path& to) {
    fs::copy_file(from, to);
    std::error_code ec;
    fs::permissions(to, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add, ec);
}

void test_ios_archive(const fs::path& top) {
    const auto folder = top / "iPad archive";
    const auto sources = folder / "gen";
    fs::create_directories(sources);
    const auto cpp = sources / "game.cpp";
    put(cpp, "original");
    const auto first_sources = ios::archive_tree_digest(sources);
    CHECK(first_sources && first_sources->size() == 64);
    if (!first_sources) return;
    const auto recipe = sha256_hex("iOS flags, SDK and kit");
    const auto archive = folder / "libqilin_lifted.a";
    const auto staged = folder / "incoming.a";
    put(archive, "!<arch>\nprevious iPad code");
    CHECK(!ios::reusable_lifted_archive(archive, recipe, *first_sources, false));
    put(staged, "!<arch>\n");  // libtool can produce an archive with no members
    CHECK(!ios::publish_lifted_archive(staged, archive, recipe, *first_sources));
    CHECK(read_file(archive) == "!<arch>\nprevious iPad code");
    put(staged, "!<arch>\nreplacement iPad code");
    CHECK(ios::publish_lifted_archive(staged, archive, recipe, *first_sources).has_value());
    CHECK(ios::reusable_lifted_archive(archive, recipe, *first_sources, false));
    CHECK(!ios::reusable_lifted_archive(archive, sha256_hex("different SDK"), *first_sources, false));
    CHECK(!ios::reusable_lifted_archive(archive, recipe, "", false));
    CHECK(ios::reusable_lifted_archive(archive, recipe, "", true));

    // What a killed launcher left of its own goes, and nothing else.
    const auto stage = ios::reserve_archive_stage(folder);
    CHECK(stage.has_value());
    if (stage) put(*stage / "libqilin_lifted.a", "half an archive");
    ios::remove_stale_archive_stages(folder);
    CHECK(stage && !fs::exists(*stage) && fs::exists(archive) && fs::exists(cpp));

    const auto time = fs::last_write_time(cpp);
    put(cpp, "modified");
    fs::last_write_time(cpp, time);
    const auto changed_sources = ios::archive_tree_digest(sources);
    CHECK(changed_sources && *changed_sources != *first_sources &&
          !ios::reusable_lifted_archive(archive, recipe, *changed_sources, false));

    const auto archived = read_file(archive);
    if (archived && !archived->empty()) {
        auto corrupt = *archived;
        corrupt.back() ^= 1;
        const auto archived_time = fs::last_write_time(archive);
        put(archive, corrupt);
        fs::last_write_time(archive, archived_time);
        CHECK(!ios::reusable_lifted_archive(archive, recipe, *first_sources, false));
    } else CHECK(false);
}

void test_ios_transfer(const fs::path& top) {
    const auto folder = top / "iPad data";
    fs::create_directories(folder / "sub folder");
    const auto datafile = folder / "sub folder" / "game.bin";
    put(datafile, "track");
    const auto directory = ios::plan_transfer(folder / ".");
    CHECK(directory && directory->total == 5 && directory->files.size() == 1 &&
          directory->files[0].destination == "iPad data/sub folder/game.bin");
    if (directory) {
        const auto before = fs::last_write_time(datafile);
        const auto original_transfer = ios::transfer_contents(*directory);
        CHECK(original_transfer && ios::transfer_contents(*directory) == original_transfer);
        put(datafile, "patch");
        fs::last_write_time(datafile, before);
        const auto same_metadata = ios::plan_transfer(folder);
        CHECK(same_metadata && same_metadata->fingerprint == directory->fingerprint);
        if (same_metadata && original_transfer) {
            const auto changed_contents = ios::transfer_contents(*same_metadata);
            CHECK(changed_contents && *changed_contents != *original_transfer);
            std::atomic<bool> stopped{true};
            CHECK(!ios::transfer_contents(*same_metadata, &stopped));
        }
        fs::last_write_time(datafile, before + std::chrono::seconds(10));
        const auto changed = ios::plan_transfer(folder);
        CHECK(changed && changed->total == directory->total && changed->fingerprint != directory->fingerprint);

        ios::Install receipt;
        receipt.device = "device";
        receipt.bundle_id = "app";
        receipt.disc = show(folder);
        receipt.transfer_fingerprint = directory->fingerprint;
        CHECK(ios::same_transfer_target(receipt, "device", "app", show(folder)));
        CHECK(!ios::same_transfer_target(receipt, "device", "different app", show(folder)));
        CHECK(!ios::same_transfer_target(receipt, "device", "app", show(folder / "other")));
        CHECK(!ios::same_transfer_target(receipt, "different device", "app", show(folder)));
        CHECK(ios::matches_transfer(receipt, directory->fingerprint));
        CHECK(changed && !ios::matches_transfer(receipt, changed->fingerprint));
    }

    // Files the game finds outside its folder go with it (a PS3's fonts), but not over the folder's own.
    {
        const auto disc = top / "iPad game", fonts = top / "emulator" / "font";
        fs::create_directories(disc / "data" / "font");
        fs::create_directories(fonts);
        put(disc / "game.bin", "game");
        put(fonts / "A.TTF", "one");
        put(fonts / "B.TTF", "three");
        const auto alone = ios::plan_transfer(disc), with = ios::plan_transfer(disc, fonts, "data/font");
        CHECK(alone && alone->files.size() == 1 && with && with->files.size() == 3 && with->total == 12 && with->fingerprint == alone->fingerprint &&
              alone->extra_fingerprint.empty() && !with->extra_fingerprint.empty() && !with->files[0].extra && with->files[1].extra && with->files[2].extra);
        CHECK(with && std::ranges::count(with->files, "iPad game/data/font/A.TTF", &ios::TransferFile::destination) == 1 &&
              std::ranges::count(with->files, "iPad game/data/font/B.TTF", &ios::TransferFile::destination) == 1);
        // The two each have their fingerprint: other fonts, or a copy that breaks off in them, don't copy the game again.
        ios::Install record;
        int copies = 0, stop_at = 0;  // (the copy that fails)
        std::set<std::string> device;
        std::vector<std::string> copied_now;
        const auto transfer = [&](bool unchanged = true) {
            const auto plan = ios::plan_transfer(disc, fonts, "data/font");
            const auto game = plan ? ios::transfer_contents(*plan) : std::string(), extra = plan ? ios::transfer_contents(*plan, nullptr, true) : std::string();
            if (!plan || !game || !extra) return false;
            const ios::Install before = record;
            copies = 0, copied_now.clear();
            const bool whole = ios::copy_transfer(*plan, *game, *extra, "disc", &before, record, [&](const ios::TransferFile& file) { return device.contains(file.destination); },
                                                  [&](const ios::TransferFile& file) -> std::expected<void, std::string> {
                                                      if (++copies == stop_at) return std::unexpected("unplugged");
                                                      device.insert(file.destination);
                                                      copied_now.push_back(file.destination.substr(file.destination.rfind('/') + 1));
                                                      return {};
                                                  },
                                                  []() -> std::expected<void, std::string> { return {}; }, [&] { return unchanged; }).has_value();
            if (whole) record.disc = "disc", record.transfer_fingerprint = *game, record.extra_fingerprint = *extra;
            return whole;
        };
        using Names = std::vector<std::string>;
        CHECK(transfer() && copied_now == (Names{"game.bin", "A.TTF", "B.TTF"}));
        CHECK(transfer() && copied_now.empty());
        put(fonts / "A.TTF", "another firmware's");
        CHECK(transfer() && copied_now == (Names{"A.TTF", "B.TTF"}));
        put(fonts / "B.TTF", "and its other");
        stop_at = 2;
        CHECK(!transfer() && copied_now == (Names{"A.TTF"}) && !record.transfer_fingerprint.empty() && record.disc == "disc" && record.extra_fingerprint.empty());
        stop_at = 0;
        CHECK(transfer() && copied_now == (Names{"A.TTF", "B.TTF"}));
        put(disc / "game.bin", "other");
        stop_at = 1;
        CHECK(!transfer() && record.transfer_fingerprint.empty() && record.disc.empty() && !record.extra_fingerprint.empty());
        stop_at = 2;
        put(fonts / "A.TTF", "a third");
        CHECK(!transfer() && copied_now == (Names{"game.bin"}) && !record.transfer_fingerprint.empty());  // (the first copy, broken off in the fonts)
        stop_at = 0;
        CHECK(transfer() && copied_now == (Names{"A.TTF", "B.TTF"}));
        put(disc / "game.bin", "fourth");
        put(fonts / "A.TTF", "fifth");
        stop_at = 2;
        CHECK(!transfer(false) && record.transfer_fingerprint.empty());  // (the game's files changed meanwhile: not noted as there)
        put(disc / "data" / "font" / "A.TTF", "own");
        const auto own = ios::plan_transfer(disc, fonts, "data/font");
        CHECK(own && own->files.size() == 3 && std::ranges::count(own->files, "iPad game/data/font/A.TTF", &ios::TransferFile::destination) == 1);
        const auto from_itself = ios::plan_transfer(disc, disc / "data" / "font", "data/font");
        CHECK(from_itself && from_itself->files.size() == 2 && from_itself->fingerprint == ios::plan_transfer(disc)->fingerprint);
        CHECK(!ios::plan_transfer(disc, top / "no such folder", "data/font"));
    }

    const auto descriptor = folder / "disc.CUE";
    put(descriptor, "FILE \"sub folder/game.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
    const auto cue = ios::plan_transfer(descriptor);
    CHECK(cue && cue->files.size() == 2 && cue->files[0].destination == "disc.CUE" &&
          cue->files[1].destination == "sub folder/game.bin");
    put(descriptor, "FILE \"sub folder/missing.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
    const auto missing = ios::plan_transfer(descriptor);
    CHECK(!missing && missing.error().find("missing.bin") != std::string::npos);
    const auto empty = folder / "empty";
    fs::create_directory(empty);
    CHECK(!ios::plan_transfer(empty));

    const auto image = folder / "large.CHD";
    constexpr std::uint64_t length = 3ull << 30;
#if defined(_WIN32)
    const HANDLE sparse = CreateFileW(image.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool created = false;
    if (sparse != INVALID_HANDLE_VALUE) {
        DWORD transferred = 0;
        if (DeviceIoControl(sparse, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &transferred, nullptr)) {
            LARGE_INTEGER end{};
            end.QuadPart = length;
            created = SetFilePointerEx(sparse, end, nullptr, FILE_BEGIN) && SetEndOfFile(sparse);
        }
        CloseHandle(sparse);
    }
#else
    put(image, "");
    std::error_code ec;
    fs::resize_file(image, length, ec);
    const bool created = !ec;
#endif
    if (created) {
        const auto large = ios::plan_transfer(image);
        CHECK(large && large->total == length && large->files.size() == 1 &&
              large->files[0].destination == "large.CHD");
    }
}

// crash_report = 1: the report's contents, the logs' ends and the newest capture.
void test_crash_report(Kit kit) {
#if defined(_WIN32)
    struct RestoreProfile {
        std::string previous = environment("USERPROFILE");
        ~RestoreProfile() { set_env("USERPROFILE", previous.empty() ? nullptr : previous.c_str()); }
    } restore_profile;
    {
        // The folder's short name says who the player is too (TEMP has it, and what the compiler writes there).
        const fs::path long_name = kit.top / "a player's long name";
        fs::create_directories(long_name);
        std::wstring spelt(1024, L'\0');
        spelt.resize(GetShortPathNameW(long_name.c_str(), spelt.data(), 1024));
        set_env("USERPROFILE", show(long_name).c_str());
        std::string text = "in " + show(fs::path(spelt)) + "\\AppData, " + show(long_name) + "\\AppData";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "in %USERPROFILE%\\AppData, %USERPROFILE%\\AppData");
        // A profile moved to another drive, a junction in its place: where it really is says so too.
        const fs::path system = from_utf8(environment("SystemRoot")) / "System32";
        (void)run(tool(system / "cmd.exe", {"/d", "/c", "mklink", "/J", "joined", "a player's long name"}, kit.top, kit.top / "junction.log"));
        set_env("USERPROFILE", show(kit.top / "joined").c_str());
        text = "in " + show(fs::canonical(long_name)) + "\\AppData, " + show(kit.top / "joined") + "\\AppData";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "in %USERPROFILE%\\AppData, %USERPROFILE%\\AppData");
        std::error_code gone;
        fs::remove(kit.top / "joined", gone);
        // At a sentence's end, in quotes with each separator twice, and by a program that prints in Windows' own code
        // page; a longer name that begins the same is another's.
        set_env("USERPROFILE", "C:\\Users\\Jos\xC3\xA9");
        text = "c:\\users\\JOS\xC3\x89\\x C:\\USERS\\jos\xC3\xA9\\x C:\\Users\\JOS\xC3\x89PHINE\\x";  // (in another case: the same folder)
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "%USERPROFILE%\\x %USERPROFILE%\\x C:\\Users\\JOS\xC3\x89PHINE\\x");
        text = "at C:\\Users\\Jos\xC3\xA9. C:\\Users\\Jos\xC3\xA9.";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "at %USERPROFILE%. %USERPROFILE%.");
        text = "\"C:\\\\Users\\\\Jos\xC3\xA9\\\\x\"";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "\"%USERPROFILE%\\\\x\"");
        text = "C:\\Users\\Jos\xC3\xA9.old C:\\Users\\Jos\xC3\xA9phine\\x";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "C:\\Users\\Jos\xC3\xA9.old C:\\Users\\Jos\xC3\xA9phine\\x");
        DWORD page = 0;
        GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER, reinterpret_cast<LPWSTR>(&page), 2);
        if (page == 1252) {
            text = "error: C:\\Users\\Jos\xE9\\a.cpp";
            qilin::ProfileRedaction().redact(text);
            CHECK(text == "error: %USERPROFILE%\\a.cpp");
        }
    }
    set_env("USERPROFILE", "C:\\Users\\Report Fixture");
    const std::string profile_path = "c:/USERS/report fixture";
    const std::string display_profile = "%USERPROFILE%";
#else
    struct RestoreHome {
        std::string previous = environment("HOME");
        ~RestoreHome() { set_env("HOME", previous.empty() ? nullptr : previous.c_str()); }
    } restore_home;
    set_env("HOME", "/home/report fixture");
    const std::string profile_path = "/home/report fixture";
    const std::string display_profile = "~";
    {
        // Only where a path starts, and never a longer name that begins with it.
        const qilin::ProfileRedaction privacy;
        std::string text = "a /home/report fixture/x b=/home/report fixture c /data/home/report fixture/y /home/report fixtures";
        privacy.redact(text);
        CHECK(text == "a ~/x b=~ c /data/home/report fixture/y /home/report fixtures");
    }
    {
        // A home reached by a link: the folder's real place names the player too.
        const fs::path real = fs::canonical(kit.top) / "real home", link = kit.top / "linked home";
        std::error_code linked;
        fs::create_directories(real);
        fs::create_directory_symlink(real, link, linked);
        CHECK(!linked);
        set_env("HOME", link.c_str());
        std::string text = "at " + real.string() + "/.local and " + link.string() + "/.local";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "at ~/.local and ~/.local");
        set_env("HOME", "/var/home/alice");
        text = "at /home/alice/x and /var/home/alice/x";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "at ~/x and ~/x");
        // Memory cards and USB drives are mounted in a folder named as the account is; another's, or a drive's name, stays.
        set_env("HOME", "/home/alice/");
        text = "at /run/media/alice/CARD/x and \"/media/alice/USB\"; /run/media/alicent/x /mnt/alice/x /media/CARD/alice";
        qilin::ProfileRedaction().redact(text);
        CHECK(text == "at /run/media/<account>/CARD/x and \"/media/<account>/USB\"; /run/media/alicent/x /mnt/alice/x /media/CARD/alice");
        set_env("HOME", "/home/report fixture");
    }
#endif
    kit.work = kit.top / "report-work";
    kit.user = kit.top / "report-user";
    {
        // A home path on every line, cut at every place of several lines: no part of the name is left, however much
        // shorter the text became (its cut is behind the looked-behind bytes then).
        const qilin::ProfileRedaction privacy;
        const fs::path log = kit.top / "excerpt.log";
        int shown = 0;
        for (int more = 0; more < 120; ++more) {
            std::string text = "first line\n" + std::string(static_cast<std::size_t>(more), 'y') + "\n";
            for (int line = 0; line < 60; ++line) text += profile_path + "/a\n";
            put(log, text + "last line\n");
            for (const auto& [limit, head] : {std::pair{600, 0}, std::pair{600, 200}, std::pair{1200, 400}}) {
                const auto kept = log_excerpt(log, privacy, limit, head);
                CHECK(kept && kept->ends_with("/a\nlast line\n") && kept->size() < static_cast<std::size_t>(limit) + 80 && (!head || kept->starts_with("first line\n")));
                // (Each line is whole.)
                std::string_view rest = kept ? std::string_view(*kept) : std::string_view();
                while (!rest.empty()) {
                    const std::string_view line = rest.substr(0, rest.find('\n'));
                    rest.remove_prefix(line.size() + 1);
                    shown += line != display_profile + "/a" && line != "last line" && line != "first line" && !line.starts_with("[... ") &&
                             line.find_first_not_of('y') != std::string_view::npos;
                }
            }
        }
        // A last line of its own length, a progress drawn over and over: it is kept, and no part of the name where it is cut.
        for (int more = 0; more < 120; ++more) {
            std::string text = "first line\n" + std::string(static_cast<std::size_t>(more), 'y') + "\n";
            while (text.size() < 30000) text += "\r" + profile_path + "/a";
            put(log, text + "\nlast line\n");
            for (const auto& [limit, head] : {std::pair{12000, 0}, std::pair{12000, 200}}) {
                const auto kept = log_excerpt(log, privacy, limit, head);
                CHECK(kept && kept->ends_with("/a\nlast line\n") && kept->size() > 1000);
                // (Of each time drawn but the first, which is cut, all.)
                std::string_view rest = kept ? std::string_view(*kept) : std::string_view();
                if (head) rest.remove_prefix(std::min(rest.size(), rest.find("left out here ...]\n") + 19));
                const std::string cut(rest.substr(0, rest.find('\r')));
                CHECK((display_profile + "/a").ends_with(cut));
                while (rest.find('\r') != std::string_view::npos) {
                    rest.remove_prefix(rest.find('\r') + 1);
                    shown += rest.substr(0, rest.find_first_of("\r\n")) != display_profile + "/a";
                }
            }
        }
        CHECK(shown == 0);
        fs::remove(log);
    }
    kit.crash_report = true;
    CHECK(crash_captures_folder(kit).empty());
    kit.crash_captures = "captures";
    fs::create_directories(kit.work);
    const fs::path captures = crash_captures_folder(kit);
    CHECK(captures == kit.user / "captures");
    const fs::path latest = captures / "20261206-030405";
    fs::create_directories(latest);
    put(latest / "trace.txt", "interrupted capture " + profile_path + "/settings.toml\n");
    put(latest / "save.bin", "unrelated save\n");
    put(captures / "20261205-030405.tar", "older capture\n");
    put(captures / "20261231-999999.tar", "impossible timestamp\n");
    put(captures / "20270231-235959.tar", "impossible date\n");
    put(captures / "20261220-030405.tar", "");
    put(captures / "20261218-030405" / "unrelated.txt", "not capture data\n");
    put(kit.game_exe(), "report fixture executable\n");
    // Longer than what is kept: its start (the system, the card) and its end, with a name across each cut.
    const auto lines = [](std::size_t bytes) {
        std::string out;
        while (out.size() + 10 <= bytes) out += "xxxxxxxxx\n";
        return out;
    };
    put(kit.run_log(), "the card and its driver\n" + lines((128 << 10) - 40) + "at " + profile_path + "/a\n" + lines(1 << 20) + "leave this out\n" +
                           lines((1 << 20) - (128 << 10) - 40) + "\nby " + profile_path + "/b\n" + "retain this\n");
    // Kept from a failed run before the last start; the failed build's log is the one that is there.
    put(kit.work / "run-failed.log", "the run that failed, in " + profile_path + "/x\n");
    put(kit.work / "build-failed.log", "fixture build " + profile_path + "/settings.toml\n");
    put(kit.user / "update.log", "fixture update\n");
    put(kit.user / "launcher-crash.txt", "fixture launcher crash\n");
    put(kit.run_errors(), "fixture error \"" + profile_path + "\"\n");
    put(kit.build_log(), "fixture build " + profile_path + "/settings.toml\n");
#if defined(_WIN32)
    const HANDLE locked_log = CreateFileW(kit.run_errors().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(locked_log != INVALID_HANDLE_VALUE);
    const auto partial = save_crash_report(kit, 3);
    CHECK(partial && fs::is_regular_file(*partial));
    if (locked_log != INVALID_HANDLE_VALUE) CloseHandle(locked_log);
    if (partial) fs::remove(*partial);
#endif
    const auto report = save_crash_report(kit, 3);
    CHECK(report.has_value());
    if (!report) {
        std::printf("%s\n", report.error().c_str());
        return;
    }
    CHECK(report->parent_path() == kit.work / "crash-reports");
    {
        // crash-<YYYYMMDD-HHMMSS>.tar.gz, and another in the same second gets a name of its own.
        const std::string name = show(report->filename());
        CHECK(name.size() >= 28 && name.starts_with("crash-") && name.ends_with(".tar.gz") && name[14] == '-' &&
              std::all_of(name.begin() + 6, name.begin() + 14, [](char c) { return c >= '0' && c <= '9'; }));
        auto again = std::async(std::launch::async, [&] { return save_crash_report(kit, 3); });
        auto also = std::async(std::launch::async, [&] { return save_crash_report(kit, 3); });
        const auto second = again.get(), third = also.get();
        if (!second) std::printf("Saving the second report failed: %s\n", second.error().c_str());
        if (!third) std::printf("Saving the third report failed: %s\n", third.error().c_str());
        CHECK(second && third && *second != *third && *second != *report && *third != *report);
        CHECK(second && third && fs::is_regular_file(*second) && fs::is_regular_file(*third) && fs::is_regular_file(*report));
        if (second) fs::remove(*second);
        if (third) fs::remove(*third);
    }
    const fs::path extracted = kit.work / "extracted";
    fs::create_directory(extracted);
    const auto unpacked = unpack(*report, extracted, kit.work / "unpack.log");
    CHECK(unpacked.has_value());
    if (!unpacked) return;
    const auto metadata = read_file(extracted / "report.txt");
    CHECK(metadata && metadata->contains(file_hash(kit.game_exe())) && metadata->contains("Exit: exit code 3"));
    // Which launcher and which system it came from, for the one reading the report.
    CHECK(metadata && metadata->contains("\nLauncher: " QILIN_LAUNCHER_VERSION "\n") && metadata->contains("\nSystem: " + system_description() + "\n"));
    const auto output = read_file(extracted / "run.log");
    CHECK(output && output->size() <= (1 << 20) + 200 && output->size() > (1 << 20) - 1000 && output->ends_with("retain this\n"));
    CHECK(output && output->starts_with("the card and its driver\n") && output->contains("\n[... about ") && !output->contains("leave this out"));
    CHECK(output && !output->contains(profile_path) && !output->contains("eport fixture"));
    CHECK(read_file(extracted / "run-failed.log") == "the run that failed, in " + display_profile + "/x\n");
    CHECK(read_file(extracted / "update.log") == "fixture update\n" && read_file(extracted / "launcher-crash.txt") == "fixture launcher crash\n");
    CHECK(!fs::exists(extracted / "build-failed.log") && !fs::exists(extracted / "run-errors-failed.log"));
    {
        // Without the game having just stopped (a failed build, a wrong picture), and with what the program knows of the card.
        // The updates' logs of a download of several games are in its first game's folder.
        fs::create_directories(kit.top / "first game");
        put(kit.top / "first game" / "update.log", "the first game's\n");
        const auto plain = save_crash_report(kit, std::nullopt, "Graphics: a card\n", kit.top / "first game");
        CHECK(plain && show(plain->filename()).starts_with("report-"));
        const fs::path opened = kit.work / "extracted-plain";
        fs::create_directory(opened);
        CHECK(plain && unpack(*plain, opened, kit.work / "unpack-plain.log").has_value());
        CHECK(read_file(opened / "update.log") == "the first game's\n");
        const auto about = read_file(opened / "report.txt");
        CHECK(about && about->contains("\nExit: none") && about->contains("\nGraphics: a card\n") && fs::exists(opened / "build.log"));
        // Counted by themselves, and removed by themselves.
        const Storage before = measure_storage({kit});
        CHECK(before.reports >= fs::file_size(*report) && before.builds > 0);
        if (plain) fs::remove(*plain);
    }
    CHECK(read_file(extracted / "run-errors.log") == "fixture error \"" + display_profile + "\"\n");
    CHECK(read_file(extracted / "build.log") == "fixture build " + display_profile + "/settings.toml\n");
    CHECK(read_file(extracted / latest.filename() / "trace.txt") == "interrupted capture " + display_profile + "/settings.toml\n");
    CHECK(read_file(kit.build_log()) == "fixture build " + profile_path + "/settings.toml\n");
    CHECK(!fs::exists(extracted / latest.filename() / "save.bin"));

    const fs::path prefixed = captures / "capture-20261223-040506.tar";
    const fs::path fixture = kit.work / "capture-fixture";
    fs::create_directories(fixture / "capture");
    put(fixture / "capture" / "run.log", "older capture " + profile_path + "/settings.toml\n");
    put(fixture / "capture" / "settings.ini", "path=" + profile_path + "/config\n");
    put(fixture / "capture" / "frame.png", "frame bytes");
    CHECK(pack_staged(prefixed, fixture).has_value());
    // The first entry's header names no account (the owner's name, at 265): a report is sent to others.
    const auto header = read_file(prefixed);
    CHECK(header && header->size() > 512 && (*header)[265] == '\0');
    const auto prefixed_report = save_crash_report(kit, 4);
    CHECK(prefixed_report && *prefixed_report != *report && fs::is_regular_file(*prefixed_report));
    if (prefixed_report) {
        const fs::path packed_capture = kit.work / "extracted-prefixed";
        fs::create_directory(packed_capture);
        CHECK(unpack(*prefixed_report, packed_capture, kit.work / "unpack-prefixed.log").has_value());
        const fs::path inner = packed_capture / "inner";
        fs::create_directory(inner);
        CHECK(unpack(packed_capture / prefixed.filename(), inner, kit.work / "unpack-inner.log").has_value());
        CHECK(read_file(inner / "capture" / "run.log") == "older capture " + display_profile + "/settings.toml\n");
        CHECK(read_file(inner / "capture" / "settings.ini") == "path=" + display_profile + "/config\n");
        CHECK(read_file(inner / "capture" / "frame.png") == "frame bytes");
        CHECK(!fs::exists(packed_capture / latest.filename()));
        CHECK(fs::is_regular_file(*report));
    }
    {
        // The folders whose place is the player's own affair, as F9's captures hide them: none of them under the home folder.
#if defined(_WIN32)
        const std::string drive = "Q:\\Their Name";
#else
        const std::string drive = "/media/Their Name";
#endif
        const auto in = [&](const std::string& name) { return drive + (drive[0] == 'Q' ? "\\" : "/") + name; };
        Kit away = kit;
        away.files = from_utf8(in("Big files/QilinRecomp files"));
        put(away.disc_file(), in("Discs/rr7.iso") + "\n");
        put(away.run_log(), "data: " + show(away.user) + "/ridgeracer7.ini\nthe game: " + in("Discs/rr7.iso") + "\nkept in " + show(away.files) + "/discs\n" +
                                "a save of the game was found in " + in("My RPCS3/dev_hdd0") + " and copied\nopened /dev_hdd0/home\n");
        put(away.build_log(), "in " + show(away.top) + "/work\n");
        const auto hidden = save_crash_report(away, 7);
        CHECK(hidden.has_value());
        const fs::path opened = kit.work / "extracted-hidden";
        fs::create_directory(opened);
        CHECK(hidden && unpack(*hidden, opened, kit.work / "unpack-hidden.log").has_value());
        const auto log = read_file(opened / "run.log"), build = read_file(opened / "build.log");
        CHECK(log && !log->contains("Their Name") && log->starts_with("data: <data folder>") && log->contains("the game: <game folder>") && log->contains("kept in <files folder>") &&
              log->contains("found in <RPCS3 folder>") && log->ends_with("opened /dev_hdd0/home\n"));
        CHECK(build && build->starts_with("in <download folder>"));
        if (hidden) fs::remove(*hidden);
        fs::remove(away.disc_file());
    }
    // The host's own names (host/src/capture.cpp): the time, then the process, a tick and a serial.
    const fs::path hosted = captures / "capture-20261224-050607-4242-123456789-0.tar";
    put(fixture / "trace.txt", "host capture\n");
    CHECK(pack_staged(hosted, fixture).has_value());
    put(captures / "capture-20261225-050607x.tar", "not a capture name\n");
    const auto hosted_report = save_crash_report(kit, 6);
    CHECK(hosted_report && fs::is_regular_file(*hosted_report));
    if (hosted_report) {
        const fs::path packed_capture = kit.work / "extracted-hosted";
        fs::create_directory(packed_capture);
        CHECK(unpack(*hosted_report, packed_capture, kit.work / "unpack-hosted.log").has_value());
        CHECK(fs::is_regular_file(packed_capture / hosted.filename()));
        CHECK(!fs::exists(packed_capture / prefixed.filename()));
    }
    // Two in the same second: the later tick, though its digits are fewer as text sorts them.
    const fs::path later_tick = captures / "capture-20261224-050607-4242-1234567890-1.tar";
    CHECK(pack_staged(later_tick, fixture).has_value());
    const auto ticked_report = save_crash_report(kit, 6);
    CHECK(ticked_report && fs::is_regular_file(*ticked_report));
    if (ticked_report) {
        const fs::path packed_capture = kit.work / "extracted-ticked";
        fs::create_directory(packed_capture);
        CHECK(unpack(*ticked_report, packed_capture, kit.work / "unpack-ticked.log").has_value());
        CHECK(fs::is_regular_file(packed_capture / later_tick.filename()));
        CHECK(!fs::exists(packed_capture / hosted.filename()));
    }

    // Older launches can leave names reserved by their temporary folders.
    // Exhaust those names in the current seconds without creating any archives.
    const auto now = std::time(nullptr);
    for (int delta = -1; delta <= 5; ++delta) {
        const auto sample = now + delta;
        std::tm local{};
#if defined(_WIN32)
        if (localtime_s(&local, &sample) != 0) continue;
#else
        if (!localtime_r(&sample, &local)) continue;
#endif
        char stamp[32]{};
        if (!std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &local)) continue;
        for (int i = 1; i <= 100; ++i) {
            const auto name = "crash-" + std::string(stamp) + (i == 1 ? "" : "-" + std::to_string(i));
            fs::create_directory(report->parent_path() / (name + ".tmp"));
        }
    }
    const auto recovered = save_crash_report(kit, 5);
    CHECK(recovered && *recovered != *report && fs::is_regular_file(*recovered));
    if (recovered && prefixed_report) CHECK(*recovered != *prefixed_report);
    CHECK(!fs::exists(extracted / "20261205-030405.tar"));
    std::error_code ec;
    fs::remove_all(kit.work, ec);
    fs::remove_all(kit.user, ec);
}

// What the system says of itself: for the compile's parallelism and for a problem report.
void test_system() {
    const unsigned processors = usable_processors();
    CHECK(processors >= 1 && processors <= std::max(1u, std::thread::hardware_concurrency()) * 64);
    const std::string system = system_description();
#if defined(_WIN32)
    CHECK(system.starts_with("Windows ") && system.find('.') != std::string::npos);
    // A crash's status is named, not only its number.
    CHECK(describe_exit(0xC000007Bul).find("another processor") != std::string::npos);
    CHECK(describe_exit(0xCFFFFFFFul).find("stopped responding") != std::string::npos);  // frozen, not crashed
    CHECK(describe_exit(0xE0000001ul) == "exit code 0xE0000001");
#elif defined(__APPLE__)
    CHECK(system.starts_with("macOS "));
#else
    CHECK(!system.empty() && system.find('\n') == std::string::npos);
    // The memory a build counts on is known, inside a cgroup limit or not.
    CHECK(available_memory() > 0);
#endif
}

// The launcher itself (`program`), as RecompLauncher's setup and `--setup` start it: what is asked before a disc is
// unpacked, and `wrong-input` only for a disc that is wrong. No graphics driver is found where one is taken away
// (the Vulkan loader's own switches), and none is needed: nothing here is built to its end.
int test_front(const fs::path& program, const fs::path& stub, const fs::path& scratch) {
    std::error_code ec;
    fs::remove_all(scratch, ec);
    const fs::path top = scratch / "a download", data = scratch / "data";
    const std::string suffix(executable_suffix());
    for (const fs::path& folder : {top / "kit" / "lib", top / "kit" / "include", data, top / "wrong"}) fs::create_directories(folder);
    const fs::path launcher = top / ("Play Fixture" + suffix);
    copy_program(program, launcher);
    copy_program(stub, top / "kit" / ("qilin" + suffix));
    copy_program(stub, top / "kit" / ("compiler" + suffix));
    put(top / "kit" / "VERSION", "front-test\n");
    put(top / "kit" / "lib" / "libfixture_kit.a", "fixture");
    put(top / "kit" / "include" / "stub.hpp", "header");
    put(top / "kit" / "build-flags.txt", "cxxflags = -O2\nldflags = -static\nlibs = $kit/lib/libfixture_kit.a\n");
    put(top / "kit" / "game.txt", "game=fixturegame\ntitle=Fixture\nexe=Fixture" + suffix + "\nbuild=Fixture (World)\npackage=Fixture\ncompiler=compiler" + suffix +
                                      "\ninput=either\nextract_disc_images=1\ndisc_images=iso\ninput_extensions=iso\n");
    put(top / "good.iso", "xboximage");
    put(top / "broken.iso", "not a disc");
    put(top / "packed.zip", "PK");
    put(top / "wrong" / "identity.txt", "wrong");
    auto kits = load_kits(launcher, data);
    CHECK(kits.has_value());
    if (!kits) return std::printf("%s\n", kits.error().c_str()), 1;
    Kit& kit = kits->front();
    kit.work = kit.user / "work";

    struct Said {
        unsigned long code = 0;
        std::string out, err;
        bool wrong_input() const { return out.starts_with("wrong-input game ") || out.contains("\nwrong-input game "); }
    };
    using Environment = std::vector<std::pair<std::string, std::string>>;
    const Environment no_driver = {{"VK_LOADER_DRIVERS_DISABLE", "*"}, {"VK_DRIVER_FILES", show(scratch / "none.json")}, {"VK_ICD_FILENAMES", show(scratch / "none.json")}};
    const Environment no_room = {{"QILIN_FREE_SPACE_MB", "1"}};
    const auto start = [&](std::vector<std::string> args, const Environment& given) {
        Command c = tool(launcher, std::move(args), top, scratch / "out.txt");
        c.err = scratch / "err.txt";
        c.environment = given;
        c.environment.emplace_back("RECOMPLAUNCHER_DATA", show(data));
        c.environment.emplace_back("QILIN_SAVE_DIR", show(data));
        Said said;
        const auto code = run(c);
        CHECK(code.has_value());
        said.code = code.value_or(0);
        said.out = read_file(c.out).value_or("");
        said.err = read_file(c.err).value_or("");
        return said;
    };
    const auto prepare = [&](const fs::path& disc, const Environment& given) {
        return start({"--recomplauncher-prepare", "--disc=game:" + show(disc)}, given);
    };
    const auto unpacked = [&] {
        for (const auto& entry : fs::directory_iterator(kit.discs(), ec))
            if (entry.is_directory()) return true;
        return false;
    };
    const auto print = [](const Said& said) { std::printf("  exit %lu\n  out: %s\n  err: %s\n", said.code, said.out.c_str(), said.err.c_str()); };
    [[maybe_unused]] const int before = failures;
    [[maybe_unused]] constexpr std::string_view kNeeds = "The game needs a graphics driver with Vulkan 1.3.";

    // Not built yet. (Exit codes: "not 0" where the driver was asked, as a sanitizer may have its own to say of it.)
#if !defined(__APPLE__)  // (its MoltenVK is in the app: not asked)
    Said said = prepare(top / "good.iso", no_driver);
    CHECK(said.code != 0 && said.err.contains(kNeeds) && !said.wrong_input() && !unpacked());
    if (failures != before) print(said);
    said = start({"--setup", show(top / "good.iso")}, no_driver);
    CHECK(said.code != 0 && said.err.contains(kNeeds) && !unpacked());
#endif
    // (Where there is no driver for this test, that is said first.)
    const Said full = prepare(top / "good.iso", no_room);
    CHECK(full.code != 0 && !full.wrong_input() && !unpacked() &&
          (full.err.contains("Building the game needs about ") || full.err.contains("The game needs a graphics driver")));

    // Built, by this kit, from another disc: the driver is asked only once the disc is known to need a build.
    const auto identity = build_identity(kit);
    CHECK(identity.has_value());
    fs::create_directories(kit.work, ec);
    put(kit.game_exe(), "game");
    const auto built_by = [&](const std::string& with) { put(kit.work / "built-with.txt", with + "\n" + std::string(64, '0') + "\n" + file_hash(kit.game_exe()) + "\n"); };
    built_by(identity.value_or(""));
    for (const auto& [disc, why] : {std::pair<const char*, const char*>{"packed.zip", "is a packed file"}, {"broken.iso", "broken.iso"}, {"wrong", "Other Game (Europe)"}}) {
        const Said refused = prepare(top / disc, {});
        const auto at = refused.out.find("wrong-input game ");
        const bool right = refused.code == 1 && refused.wrong_input() && refused.out.find(why, at) != std::string::npos;
        CHECK(right);
        if (!right) print(refused);
    }
    const Said no_place = prepare(top / "good.iso", no_room);
    CHECK(no_place.code == 1 && !no_place.wrong_input() && no_place.err.contains("Make room"));
#if !defined(__APPLE__)
    // Built by an earlier download: the update has to build it, so nothing is unpacked first.
    built_by("an earlier kit");
    said = prepare(top / "good.iso", no_driver);
    CHECK(said.code != 0 && said.err.contains(kNeeds) && !said.wrong_input() && !unpacked());
    built_by(identity.value_or(""));
    said = prepare(top / "good.iso", no_driver);
    CHECK(said.code != 0 && said.err.contains(kNeeds) && !said.wrong_input() && unpacked());
#endif
    // The launcher's own crash in a setup without a window: said at the next one, and left for the window to say.
    put(kit.shared_user() / "launcher-crash-new.txt", "stopped there\n");
    const Said after_crash = prepare(top / "broken.iso", {});
    CHECK(after_crash.err.contains("The launcher stopped unexpectedly the last time."));
    CHECK(!prepare(top / "broken.iso", {}).err.contains("stopped unexpectedly"));  // (once)
    put(kit.shared_user() / "launcher-crash-new.txt", "stopped elsewhere\n");
    CHECK(prepare(top / "broken.iso", {}).err.contains("stopped unexpectedly"));  // (another)
    put(kit.shared_user() / "launcher-crash-new.txt", "stopped there\n");
    CHECK(take_own_crash(kit.shared_user()) && read_file(kit.shared_user() / "launcher-crash.txt") == "stopped there\n");
    CHECK(!prepare(top / "broken.iso", {}).err.contains("stopped unexpectedly"));

    // `--play` (Steam, a frontend) when an update has to be built first: the game starts once it is. In the launcher's
    // window, on SDL's stand-in for a screen; where this computer has a driver for the build at all.
    const fs::path home = scratch / "home";
    fs::create_directories(home);
    const Environment own_data = {{"LOCALAPPDATA", show(home)}, {"XDG_DATA_HOME", show(home)}, {"HOME", show(home)}, {"SDL_VIDEO_DRIVER", "dummy"}, {"SDL_AUDIO_DRIVER", "dummy"}};
    const Said built = start({"--setup", show(top / "good.iso")}, own_data);
    if (built.code == 0) {
        const auto launched = [&] { return fs::exists(top / "work" / "launched.txt"); };
        CHECK(!launched());
        put(top / "kit" / "VERSION", "front-test-2\n");
        Command c = tool(launcher, {"--play"}, top, scratch / "window.txt");
        c.environment = own_data;
        c.environment.emplace_back("QILIN_SAVE_DIR", show(data));  // (as the setup above had it: the disc is remembered there)
        std::atomic<bool> enough{false};
        auto window = std::async(std::launch::async, [&] { return run(c, &enough); });
        for (int tenths = 0; tenths < 600 && window.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready; ++tenths) {}
        const bool ended = window.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
        enough = true;
        (void)window.get();
        CHECK(ended && launched());
    } else {
        std::printf("  (not built here, so --play after an update isn't checked: %s)\n", built.err.c_str());
    }
    if (failures) return std::printf("%d failed\n", failures), 1;
    std::printf("launcher front test: passed\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
#if defined(__linux__)
    // (Started anew: 7 where the AppImage's own is gone, and the arguments, the other libraries and a frontend's data are as they were.)
    if (argc == 4 && std::string_view(argv[1]) == "--leave-appimage") {
        leave_appimage(argv);
        return std::string_view(argv[2]) == "two words" && !*argv[3] && environment("APPDIR").empty() && environment("LD_LIBRARY_PATH") == "/opt/lib" &&
                       environment("RECOMPLAUNCHER_DATA") == "/tmp/.mount_QuiverX/data" && environment(kLeftAppImage).starts_with("/tmp/.mount_QuiverX") ? 7 : 1;
    }
#endif
    const bool front = argc == 5 && std::string_view(argv[1]) == "--front";
    if (argc != 4 && !front) {
        std::printf("usage: qilin_launcher_build_test <test_stub> <qilin> <scratch folder>\n");
        return 2;
    }
#if defined(_WIN32)
    (void)argv;
    // The command line as UTF-16 (the scratch folder may be anywhere).
    int wargc = 0;
    wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (front && wargv && wargc == 5) return test_front(wargv[2], wargv[3], wargv[4]);
    if (!wargv || wargc != 4) return 2;
    const fs::path stub = wargv[1], qilin = wargv[2], scratch = wargv[3];
    LocalFree(wargv);

    test_quoting();
    // A download folder with spaces, a non-ASCII letter and shell characters.
    const fs::path top = scratch / fs::path(u8"kit with spaces \u00e9 & %PATH%");
    const std::string exe = "Fixture.exe";
    // The Windows kit's compiler: game.txt's default.
    const fs::path compiler = top / "kit" / "toolchain" / "bin" / "x86_64-w64-mingw32-clang++.exe";
    const std::string compiler_lines;
#else
    if (front) return test_front(argv[2], argv[3], argv[4]);
    const fs::path stub = argv[1], qilin = argv[2], scratch = argv[3];
    // Quotes and a semicolon too: a POSIX name can hold them.
    const fs::path top = scratch / fs::path(u8"kit with spaces \u00e9 & $PATH ;'q' \"d\"");
    const std::string exe = "Fixture";
    // The Linux kit's compiler: zig, run as `zig c++`.
    const fs::path compiler = top / "kit" / "toolchain" / "zig" / "zig";
    const std::string compiler_lines = "compiler=toolchain/zig/zig\ncompiler_args=c++\n";
#endif
    const std::string suffix(executable_suffix());
    test_system();
    std::error_code ec;
    fs::remove_all(top, ec);
    for (const char* dir : {"kit/lib", "kit/include", "user"}) fs::create_directories(top / dir);
    fs::create_directories(compiler.parent_path());
#if defined(_WIN32)
    {
        // Build identity reopens the verbatim paths produced by directory enumeration.
        const auto icon = top / "kit" / "lib" / "icon.o";
        put(icon, "fixture icon");
        const auto prefixed = long_path(icon);
        CHECK(long_path(prefixed).native() == prefixed.native());
        const auto digest = sha256_file(icon);
        CHECK(digest.has_value() && sha256_file(prefixed) == digest);
        fs::remove(icon);
    }
#endif
    {
        const auto output = top / "startup-stdout.log";
        const auto errors = top / "startup-stderr.log";
        put(output, "previous stdout");
        put(errors, "previous stderr");
        Command child = tool(top / "missing.exe", {}, top, output);
        child.err = errors;
        CHECK(!run(child));
        CHECK(read_file(output) == "previous stdout" && read_file(errors) == "previous stderr");
        child.exe = stub;
        child.cwd = top / "missing working directory";
        CHECK(!run(child));
        CHECK(read_file(output) == "previous stdout" && read_file(errors) == "previous stderr");
        child.cwd = top;
        child.err = top / "missing log directory" / "stderr.log";
        CHECK(!run(child));
        CHECK(read_file(output) == "previous stdout");
    }
#if !defined(_WIN32)
    test_posix_children(top / "posix-children");
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
    {
        // A relative XDG_DATA_HOME is ignored, as the game's data folder ignores it: the saves
        // don't follow the working directory.
        const std::string old_xdg = environment("XDG_DATA_HOME"), old_home = environment("HOME");
        const bool had_xdg = std::getenv("XDG_DATA_HOME") != nullptr, had_home = std::getenv("HOME") != nullptr;
        set_env("HOME", "/fixture-home");
        set_env("XDG_DATA_HOME", "relative/data");
        CHECK(user_data_base() == fs::path("/fixture-home/.local/share"));
        set_env("XDG_DATA_HOME", "/fixture-data");
        CHECK(user_data_base() == fs::path("/fixture-data"));
        set_env("XDG_DATA_HOME", had_xdg ? old_xdg.c_str() : nullptr);
        set_env("HOME", had_home ? old_home.c_str() : nullptr);
    }
#endif
    const fs::path launcher = top / ("Play Fixture" + suffix);
    copy_program(stub, launcher);
    copy_program(stub, top / "kit" / ("qilin" + suffix));
    copy_program(stub, compiler);
    put(top / "kit" / "include" / "stub.hpp", "header1");
    put(top / "kit" / "VERSION", "launcher-test\n");
    const std::string fixture_txt = "game=fixturegame\r\ntitle=Fixture\r\nexe=" + exe +
                                    "\r\nboot=FIXTURE.BIN\r\nbuild=Fixture (World)\r\nproduct=T-0\r\n"
                                    "disc_version=1.000\r\npackage=Fixture--QilinRecomp\r\n" + compiler_lines;
    // data_folder = beside: Windows keeps the data beside the launcher (the default, `user`, is checked below).
    put(top / "kit" / "game.txt", fixture_txt + "data_folder=beside\r\n");
    const fs::path archive = top / "kit" / "lib" / "libfixture_kit.a";
    put(archive, "fixture");
    put(top / "kit" / "build-flags.txt", "cxxflags = -O2 -I$kit/include\nldflags = -static\nlibs = $kit/lib/libfixture_kit.a\n");
    const fs::path disc = top / fs::path(u8"disc %PATH% & \u4fdd\u5b58.cue");
    const fs::path track = top / fs::path(u8"track 01 \u00e9.bin");
    put(track, "synthetic track");
    put(disc, "REM right: a synthetic cue\nFILE \"" + show(track.filename()) + "\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");

    auto loaded = load_kit(launcher, top / "user");
    CHECK(loaded.has_value());
    if (!loaded) {
        std::printf("%s\n", loaded.error().c_str());
        return 1;
    }
    const Kit kit = *loaded;
    CHECK(kit.title == "Fixture" && kit.exe == exe && kit.version == "launcher-test");
    // The optional features: all off unless game.txt switches them on.
    CHECK(!kit.extract_disc_images && !kit.prepare_shaders && !kit.library_scan && !kit.crash_report && kit.ios && kit.runner_lib.empty() &&
          kit.crash_captures.empty());
    test_crash_report(kit);
    test_ios_transfer(top);
    test_ios_archive(top);
    {
        // "Show build.log" before there is one: a reason for the window, nothing started.
        const auto opened = open_with_system(top / "work" / "no such build.log");
        CHECK(!opened && opened.error().find("no such build.log") != std::string::npos);
    }
    {
        // A build.log that can't be written (a folder is in its place): the build says so at
        // once, rather than going on with every line of its log lost.
        Kit unwritable = kit;
        unwritable.work = top / "work-log-blocked";
        fs::create_directories(unwritable.work / "logs");
        fs::create_directories(unwritable.build_log());
        BuildProgress p;
        std::atomic<bool> stop{false};
        const auto r = build_game(unwritable, top / "missing.cue", p, stop, BuildOptions{});
        CHECK(!r && r.error().starts_with("Can't write ") && r.error().find("build.log") != std::string::npos);
        fs::remove_all(unwritable.work);
    }
    CHECK(kit.compiler() == compiler);
    CHECK(kit.wanted() == "Fixture (World), T-0 version 1.000");
    // game.txt's defaults: Toy Commander's first downloads.
    CHECK(kit.input == InputKind::File && kit.input_noun == "disc");
    CHECK(kit.input_extensions == std::vector<std::string>({"cue", "gdi", "chd"}));
    CHECK(kit.identify == "{qilin} identify {input} --json --build {game:build}");
    CHECK(kit.steps == std::vector<std::string>({"{qilin} lift {input} --out {gen} --files 64"}));
    CHECK(kit.run_args == "{input}" && kit.compile_memory_mb == 1200 && kit.build_space_mb == 2048 && kit.cache_mb == 2048);
    CHECK(kit.release_tag_prefix == "fixturegame-v" && kit.release_asset_prefix == "Fixture--QilinRecomp-" && kit.repo.empty());
    // A download of one game: the download's names are the game's, its folders as always.
    CHECK(!kit.one_of_several() && kit.download == "fixturegame" && kit.download_title == "Fixture" && kit.ios_settings.empty());
    CHECK(kit.user == top / "user" && kit.work == top / "work");
#if defined(_WIN32)
    {
        const std::string old_save = environment("QILIN_SAVE_DIR"), old_appdata = environment("LOCALAPPDATA");
        set_env("QILIN_SAVE_DIR", nullptr);
        set_env("LOCALAPPDATA", show(top / "unused-appdata").c_str());
        const auto portable = load_kit(launcher);
        CHECK(portable && portable->user == top / "data" / "fixturegame" && portable->data_beside);
        CHECK(portable && fs::is_directory(portable->user));
        CHECK(!fs::exists(top / "unused-appdata"));
        const std::string custom = show(top / fs::path(u8"custom 保存"));
        set_env("QILIN_SAVE_DIR", custom.c_str());
        const auto override = load_kit(launcher);
        CHECK(override && override->user == from_utf8(custom));
        // Without data_folder: the per-user folder, as the first downloads had it,
        // and the game isn't told where (its own default is the same place).
        set_env("QILIN_SAVE_DIR", nullptr);
        put(top / "kit" / "game.txt", fixture_txt);
        const auto per_user = load_kit(launcher);
        CHECK(per_user && per_user->user == top / "unused-appdata" / "qilin" / "fixturegame" && !per_user->data_beside);
        if (per_user) {
            const auto command = game_command(*per_user, disc);
            CHECK(command && std::ranges::none_of(command->environment, [](const auto& v) { return v.first == "QILIN_SAVE_DIR"; }));
        }
        put(top / "kit" / "game.txt", fixture_txt + "data_folder=beside\r\n");
        fs::remove_all(top / "unused-appdata", ec);
        set_env("QILIN_SAVE_DIR", old_save.empty() ? nullptr : old_save.c_str());
        set_env("LOCALAPPDATA", old_appdata.empty() ? nullptr : old_appdata.c_str());
    }
#endif
    // The optional keys: what each takes, and a plain message for anything else.
    {
        const auto with = [&](const std::string& lines) {
            put(top / "kit" / "game.txt", fixture_txt + lines);
            return load_kit(launcher, top / "user");
        };
        const auto on = with("input=either\ninput_extensions=iso;xiso\nextract_disc_images=1\nprepare_shaders=1\nlibrary_scan=1\n"
                             "crash_report=1\ncrash_captures=captures\nios=0\nrunner_lib=lib/librunner_fixture.a\n");
        CHECK(on && on->input == InputKind::Either && on->extract_disc_images && on->prepare_shaders && on->library_scan && on->crash_report &&
              on->crash_captures == "captures" && !on->ios && on->runner_lib == "lib/librunner_fixture.a" && !on->data_beside);
        CHECK(on && on->input_hint == "Choose the folder that holds your disc, or its .iso or .xiso file.");
        const auto error = [&](const std::string& lines) {
            const auto k = with(lines);
            return k ? std::string() : k.error();
        };
        CHECK(error("prepare_shaders=yes\n") == "kit/game.txt says prepare_shaders = yes (0 or 1). Unpack the download again.");
        CHECK(error("extract_disc_images=1\n") == "kit/game.txt has extract_disc_images = 1, which needs input = either. Unpack the download again.");
        CHECK(error("input=folder\ndolphin_images=wbfs;iso\nnative_images=rvz\n") ==
              "kit/game.txt has native_images = rvz, each of which must be in dolphin_images too. Unpack the download again.");
        const auto native = with("input=folder\ndolphin_images=wbfs;rvz;wia\nnative_images=rvz;wia\n");
        CHECK(native && (native->native_images == std::vector<std::string>{"rvz", "wia"}));
        CHECK(error("input=both\n") == "kit/game.txt says input = both (file, folder or either). Unpack the download again.");
        CHECK(error("input_inside=sys/main.dol\n") == "kit/game.txt has input_inside, which needs input = folder or either. Unpack the download again.");
        CHECK(error("input=folder\ninput_inside=../x\n").starts_with("kit/game.txt says input_inside = ../x (paths inside the game folder"));
        CHECK(error("data_folder=elsewhere\n").starts_with("kit/game.txt says data_folder = elsewhere (user or beside)"));
        CHECK(error("crash_captures=../outside\n").starts_with("kit/game.txt says crash_captures = ../outside"));
        for (const char* bad : {"runner_lib=librunner.a\n", "runner_lib=lib/sub/librunner.a\n", "runner_lib=lib/librunner.so\n"})
            CHECK(error(bad).find("(an archive directly in lib/, lib/<name>.a)") != std::string::npos);
        // One game's extras, each off without its key.
        CHECK(error("input_program=EBOOT.elf\n").starts_with("kit/game.txt has input_program"));
        for (const char* name : {"../EBOOT.elf", "sub/EBOOT.elf", "C:\\EBOOT.elf"})
            CHECK(error("input_program=PARAM.SFO; " + std::string(name) + "\n").starts_with("kit/game.txt has " + std::string(name) + " in input_program"));
        CHECK(error("input_parent=apb\n").starts_with("kit/game.txt says input_parent = apb"));  // (this kit's input is a file)
        CHECK(error("texture_packs=../outside\n").starts_with("kit/game.txt says texture_packs = ../outside"));
        CHECK(error("companion=arcade/play.ps1\n").find("both or neither") != std::string::npos);
        CHECK(error("companion=arcade/play.exe\ncompanion_label=Play it\n").starts_with("kit/game.txt says companion = arcade/play.exe"));
        // ios_extra and ios_extra_folder: both, inside the game's folder.
        CHECK(error("ios_extra={qilin} fonts {input}\n").find("both or neither") != std::string::npos);
        CHECK(error("ios_extra={qilin} fonts {input}\nios_extra_folder=../x\n").find("both or neither") != std::string::npos);
        CHECK(with("ios_extra={qilin} fonts {input}\nios_extra_folder=dev_flash/data/font\n").has_value());
        // content_check, content_unlock and content_label: all three or none; {data} is the data folder, whole.
        CHECK(error("content_check={qilin} dlc --check {input}\n").find("all three or none") != std::string::npos);
        {
            const auto content = with("content_check={qilin} dlc --check {input} --to {data}/dev_hdd0\ncontent_unlock={qilin} dlc --unlock {input}\n"
                                      "content_label=Unlock it\n");
            CHECK(content && content->content_label == "Unlock it" && content->content_unlock == "{qilin} dlc --unlock {input}");
            if (content) {
                const auto words = expand_command(*content, content->content_check, disc);
                CHECK(words && words->size() == 6 && words->back() == show(fs::absolute(content->user)) + "/dev_hdd0");
            }
        }
        {
            put(top / "kit" / "game.txt", fixture_txt + "restarts=1\ntexture_packs=textures/load\ncompanion=arcade/play.ps1\ncompanion_label=Play it\n");
            const auto extras = load_kit(launcher);
            CHECK(extras && extras->restarts && extras->texture_packs == "textures/load" && extras->companion_label == "Play it");
            if (extras) {
                CHECK(!has_companion(*extras) && !open_companion(*extras));
                fs::create_directories(top / "kit" / "arcade");
                put(top / "kit" / "arcade" / "play.ps1", "exit");
#if defined(_WIN32)
                CHECK(has_companion(*extras));
#else
                CHECK(!has_companion(*extras));
#endif
                fs::remove_all(top / "kit" / "arcade", ec);
            }
        }
        // save_env: the game's own data folder variable, which it reads first. Set by the player, the
        // launcher's folder is that one (it kept its build elsewhere), handed to the game absolute.
        CHECK(error("save_env=fixture_dir\n").starts_with("kit/game.txt says save_env = fixture_dir (an environment variable's name"));
        {
            const std::string old_own = environment("FIXTURE_SAVE_DIR");
            put(top / "kit" / "game.txt", fixture_txt + "save_env=FIXTURE_SAVE_DIR\nrestarts=1\n");
            set_env("FIXTURE_SAVE_DIR", show(top / "own saves").c_str());
            const auto own = load_kit(launcher);
            CHECK(own && own->save_env == "FIXTURE_SAVE_DIR" && own->user == top / "own saves" && fs::is_directory(top / "own saves"));
            if (own) {
                const auto command = game_command(*own, disc);
                CHECK(command && std::ranges::any_of(command->environment, [&](const auto& v) {
                          return v.first == "FIXTURE_SAVE_DIR" && v.second == show(fs::absolute(top / "own saves"));
                      }));
                CHECK(command && std::ranges::any_of(command->environment, [](const auto& v) { return v.first == "QILIN_LAUNCHED" && v.second == "1"; }));
            }
            set_env("FIXTURE_SAVE_DIR", "relative saves");  // taken from where the game starts: the download's folder
            const auto relative = load_kit(launcher);
            CHECK(relative && relative->user == top / "relative saves");
            set_env("FIXTURE_SAVE_DIR", nullptr);
            const auto unset = load_kit(launcher);
            CHECK(unset && unset->user != top / "own saves");
            set_env("FIXTURE_SAVE_DIR", old_own.empty() ? nullptr : old_own.c_str());
            fs::remove_all(top / "own saves", ec);
            fs::remove_all(top / "relative saves", ec);
        }
        put(top / "kit" / "game.txt", fixture_txt + "data_folder=beside\r\n");
    }
    put(kit.user / "fixturegame.ini", "msaa = 4\n");
    put(kit.user / "memory_card_a1.bin", "saved progress");
    {
        const auto all = load_kits(launcher, top / "user");
        CHECK(all && all->size() == 1 && all->front().game == "fixturegame");
    }
#if !defined(_WIN32)
    if (geteuid() != 0) {  // (root may write anywhere)
        const fs::path shut = top / "shut";
        fs::create_directory(shut);
        fs::permissions(shut, fs::perms::owner_read | fs::perms::owner_exec);
        const auto kits = load_kits(launcher, shut);
        CHECK(!kits && kits.error().starts_with("Can't write in the folder "));
        fs::permissions(shut, fs::perms::owner_all);
    }
    {
        // The kit's own programs: without a frontend's libraries, which a program that isn't the kit's keeps...
        const std::string before = environment("LD_LIBRARY_PATH");
        setenv("LD_LIBRARY_PATH", "/nowhere/of/a/frontend", 1);
        const fs::path said = top / "said.txt";
        const Command shell = tool("/bin/sh", {"-c", "echo \"[$LD_LIBRARY_PATH]\""}, top, said);
#if defined(__linux__)  // (macOS takes it from its own programs itself)
        CHECK(run(shell) == 0ul && read_file(said) == std::string("[/nowhere/of/a/frontend]\n"));
#endif
        CHECK(run(for_build(shell)) == 0ul && read_file(said) == std::string("[]\n"));
        if (before.empty()) unsetenv("LD_LIBRARY_PATH");
        else setenv("LD_LIBRARY_PATH", before.c_str(), 1);
    }
    {
        // A developer's include folders reach no compiler of the kit's; a frontend's AppImage (Quiver's)
        // gives nothing of its own to anything the launcher starts.
        const std::array names{"CPLUS_INCLUDE_PATH", "APPDIR", "APPIMAGE", "LD_LIBRARY_PATH", "PATH"};
        std::array<std::string, 5> old;
        for (std::size_t i = 0; i < names.size(); ++i) old[i] = environment(names[i]);
        setenv("CPLUS_INCLUDE_PATH", "/opt/dev/include", 1);
        setenv("APPDIR", "/tmp/.mount_QuiverX/", 1);
        setenv("APPIMAGE", "/home/p/Quiver.AppImage", 1);
        setenv("LD_LIBRARY_PATH", "/tmp/.mount_QuiverX/usr/lib:/opt/lib", 1);
        setenv("PATH", "/tmp/.mount_QuiverX/usr/bin:/usr/bin:/bin", 1);
        const fs::path said = top / "said.txt";
        const Command shell = tool("/bin/sh", {"-c", "echo \"[$CPLUS_INCLUDE_PATH|$APPDIR|$APPIMAGE|$LD_LIBRARY_PATH|$PATH]\""}, top, said);
#if defined(__linux__)
        CHECK(run(shell) == 0ul && read_file(said) == std::string("[/opt/dev/include|||/opt/lib|/usr/bin:/bin]\n"));
        CHECK(run(for_build(shell)) == 0ul && read_file(said) == std::string("[||||/usr/bin:/bin]\n"));
        setenv("PATH", "/tmp/.mount_QuiverX/usr/bin", 1);
        CHECK(run(shell) == 0ul && read_file(said) == std::string("[/opt/dev/include|||/opt/lib|/usr/local/bin:/usr/bin:/bin]\n"));
        // The launcher itself starts anew without them, in the same process, whether or not APPDIR was passed on.
        // (By fork and exec, as a frontend starts it: Process::start leaves them out by itself.)
        setenv("PATH", "/usr/bin:/bin", 1);
        const std::string data_before = environment("RECOMPLAUNCHER_DATA");
        setenv("RECOMPLAUNCHER_DATA", "/tmp/.mount_QuiverX/data", 1);
        const std::string program = own_path().string();
        for (const bool told : {true, false}) {
            if (!told) unsetenv("APPDIR");
            const pid_t child = fork();
            if (child == 0) {
                execl(program.c_str(), program.c_str(), "--leave-appimage", "two words", "", static_cast<char*>(nullptr));
                _exit(99);
            }
            int status = 0;
            CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 7);
        }
        set_env("RECOMPLAUNCHER_DATA", data_before.empty() ? nullptr : data_before.c_str());
#else
        CHECK(run(for_build(shell)) == 0ul && read_file(said).value_or("").starts_with("[|/tmp/.mount_QuiverX/|"));
#endif
        for (std::size_t i = 0; i < names.size(); ++i)
            if (old[i].empty()) unsetenv(names[i]);
            else setenv(names[i], old[i].c_str(), 1);
    }
    {
        // A disc beside the download, named through a link to its folder (Bazzite's /home, a link to
        // /var/home): remembered by where it really is, so it is found again after the folder moves.
        const fs::path real = top / "var-home" / "dl";
        const fs::path home_link = top / "home";
        fs::create_directories(real);
        std::error_code linked;
        fs::create_directory_symlink(top / "var-home", home_link, linked);
        if (!linked) {
            put(real / "disc.chd", "disc");
            Kit at = kit;
            at.top = real;
            at.user = top / "linked-user";
            fs::create_directories(at.user);
            CHECK(remember_disc(at, home_link / "dl" / "disc.chd").has_value() && read_file(at.user / "launcher-disc-nearby.txt") == std::string("disc.chd"));
        }
    }
    {
        const fs::path said = top / "said.txt";
        // ...and with the execute bit an unpacker dropped.
        const fs::path plain = top / "a program";
        copy_program(stub, plain);
        fs::permissions(plain, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);
        const Command version = tool(plain, {"--version"}, top, said);
        CHECK(!run(version));
        CHECK(run(for_build(version)) == 0ul && (fs::status(plain).permissions() & fs::perms::all) ==
                                                    (fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec));
        const auto missing = run(for_build(tool(top / "no program", {}, top, said)));
        CHECK(!missing && missing.error().find("No such file") != std::string::npos);
        CHECK(programs_off_note(top / "not" / "there").empty());
    }
    {
        // zig's cache: its usual place where that can be written to, else beside the build.
        const std::array names{"ZIG_GLOBAL_CACHE_DIR", "XDG_CACHE_HOME", "HOME"};
        std::array<std::string, 3> old;
        for (std::size_t i = 0; i < names.size(); ++i) old[i] = environment(names[i]), unsetenv(names[i]);
        const Command zig = tool(top / "zig", {"c++"}, top, {});
        const std::vector<std::pair<std::string, std::string>> beside{{"ZIG_GLOBAL_CACHE_DIR", (top / "zig-cache").string()}};
        CHECK(for_build(zig).environment == beside);
        const fs::path home = top / "a home";
        fs::create_directory(home);
        setenv("HOME", home.c_str(), 1);
        CHECK(for_build(zig).environment.empty() && for_build(tool(top / "clang++", {}, top, {})).environment.empty());
        if (geteuid() != 0) {
            fs::permissions(home, fs::perms::owner_read | fs::perms::owner_exec);
            CHECK(for_build(zig).environment == beside);
            fs::permissions(home, fs::perms::owner_all);
        }
        for (std::size_t i = 0; i < names.size(); ++i)
            if (old[i].empty()) unsetenv(names[i]);
            else setenv(names[i], old[i].c_str(), 1);
    }
#endif
    {
        // A developer's header folders reach no compiler of the kit's, whatever their letters' case on Windows.
        const std::string before = environment("CPATH"), other = environment("QILIN_TEST_KEPT");
        set_env("CPATH", nullptr);
#if defined(_WIN32)
        set_env("CPath", "D:/somewhere/include");
        const Command shell = tool(fs::path(environment("ComSpec")), {"/c", "set"}, top, top / "said.txt");
#else
        set_env("CPATH", "/somewhere/include");
        const Command shell = tool("/usr/bin/env", {}, top, top / "said.txt");
#endif
        set_env("QILIN_TEST_KEPT", "kept");
        CHECK(run(shell) == 0ul && read_file(top / "said.txt").value_or("").contains("/somewhere/include"));
        CHECK(run(for_build(shell)) == 0ul && !read_file(top / "said.txt").value_or("/somewhere/include").contains("/somewhere/include"));
        CHECK(read_file(top / "said.txt").value_or("").contains("QILIN_TEST_KEPT=kept"));
        set_env("CPATH", before.empty() ? nullptr : before.c_str());
        set_env("QILIN_TEST_KEPT", other.empty() ? nullptr : other.c_str());
    }
    {
        const auto words = expand_command(kit, kit.steps[0], disc);
        CHECK(words && *words == std::vector<std::string>({show(kit.qilin()), "lift", show(disc), "--out", show(kit.work / "gen"), "--files", "64"}));
        const auto id = expand_command(kit, kit.identify, disc);
        CHECK(id && id->size() == 6 && (*id)[5] == "Fixture (World)");  // {game:build}, spaces and all, one argument
    }
    const fs::path calls = kit.work / "tool-calls.txt";
    const auto compiles = [&] { return count_lines(calls, "compile"); };
    const auto links = [&] { return count_lines(calls, "link"); };
#define CHECK_CALLS(c, l)                                                                                   \
    do {                                                                                                    \
        const int got_c = compiles(), got_l = links();                                                      \
        check(got_c == (c) && ((l) < 0 || got_l == (l)),                                                    \
              "tool calls: " + std::to_string(got_c) + " compiles, " + std::to_string(got_l) + " links", __LINE__); \
    } while (0)

    BuildOptions options;
    options.check_input = true;  // the stub's identify says "right"
    options.need_bytes = 0;
    options.native.clear();
    BuildProgress progress;
    std::atomic<bool> cancel{false};
    const auto build = [&] {
        const auto r = build_game(kit, disc, progress, cancel, options);
        if (!r) std::printf("build: %s\n", r.error().c_str());
        return r.has_value();
    };

    // The first build compiles; the .exe is in place and up to date.
#if defined(_WIN32)
    {
        const auto relative = fs::path(std::string(125, 'a')) / std::string(125, 'b');
        const auto deep = fs::absolute(kit.kit) / relative;
        CHECK(deep.native().size() >= MAX_PATH);
        fs::create_directories(long_path(deep));
        const auto compiler_in_kit = deep / "compiler.exe";
        fs::copy_file(stub, long_path(compiler_in_kit), fs::copy_options::overwrite_existing);
        Kit nested = kit;
        nested.compiler_path = show(relative / "compiler.exe");
        CHECK(build_identity(nested).has_value());
        const auto probe = run(tool(compiler_in_kit, {"--version"}, top, top / "deep-compiler.log"));
        CHECK(probe && *probe == 0);

        // An explicitly named bundled tool must invalidate a build when it changes.
        const auto step = relative / "step.exe";
        CHECK(write_file(deep / "step.exe", "first step").has_value());
        nested.steps = {show(step)};
        const auto old_step = build_identity(nested);
        CHECK(write_file(deep / "step.exe", "second step, different size").has_value());
        const auto new_step = build_identity(nested);
        CHECK(old_step && new_step && old_step != new_step);

        wchar_t short_folder[MAX_PATH];
        const auto short_length = GetShortPathNameW(long_path(deep).c_str(), short_folder, MAX_PATH);
        if (short_length && short_length < MAX_PATH) {
            put(long_path(deep / "relative.cue"), "right");
            const auto child = run(tool(stub, {"identify", "relative.cue", "--json"}, deep, top / "deep-cwd.log"));
            CHECK(child && *child == 0);
        }
        const auto sheet = deep / "test.cue";
        const auto deep_track = deep / "track.bin";
        CHECK(write_file(sheet, "FILE \"track.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n").has_value());
        CHECK(write_file(deep_track, "synthetic track").has_value());
        const auto original_disc = build_input_identity(sheet);
        CHECK(write_file(deep_track, "changed track").has_value());
        const auto changed_disc = build_input_identity(sheet);
        CHECK(original_disc && changed_disc && original_disc != changed_disc);
        std::error_code cleanup;
        fs::remove_all(long_path(fs::absolute(kit.kit) / *relative.begin()), cleanup);
    }
#endif
    auto identity = build_identity(kit);
    CHECK(identity.has_value());
    CHECK(!up_to_date(kit, *identity));
    CHECK(build());
    CHECK_CALLS(2, 1);
    CHECK(progress.stage == Stage::Done && progress.total == 2 && progress.done == 2);
    CHECK(fs::is_regular_file(kit.game_exe()));
    CHECK(up_to_date(kit, *identity, disc));
    CHECK(fs::is_regular_file(kit.build_log()));
    // build.log names the launcher that built it, by LAUNCHER_VERSION's number.
    CHECK(read_file(kit.build_log()).value_or("").contains(" (launcher " QILIN_LAUNCHER_VERSION ")\r\n"));  // (build.log lines end in CR LF)
    {
        // The disc's sheet and track moved (a USB drive with another letter, a card mounted elsewhere): the same
        // disc, and nothing is compiled again.
        const auto elsewhere = top / "another drive";
        fs::create_directories(elsewhere);
        fs::copy_file(disc, elsewhere / disc.filename(), fs::copy_options::overwrite_existing);
        fs::copy_file(track, elsewhere / track.filename(), fs::copy_options::overwrite_existing);
        CHECK(up_to_date(kit, *identity, elsewhere / disc.filename()) && built_from(kit, elsewhere / disc.filename()));
        put(elsewhere / track.filename(), " of another disc", true);
        CHECK(!up_to_date(kit, *identity, elsewhere / disc.filename()));
        fs::remove_all(elsewhere, ec);
        // Finder's and Explorer's own files in the kit are nothing the game is built from.
        for (const char* name : {"lib/.DS_Store", "include/desktop.ini"}) {
            fs::create_directories((kit.kit / name).parent_path());
            put(kit.kit / name, "x");
            CHECK(build_identity(kit) == identity);
            fs::remove(kit.kit / name, ec);
        }
        const auto other = top / "another supported disc.cue";
        fs::copy_file(disc, other, fs::copy_options::overwrite_existing);
        put(other, "REM another disc\n", true);
        fs::last_write_time(other, fs::last_write_time(disc));
        CHECK(!up_to_date(kit, *identity, other));
        // The previous build is playable from its own disc only (after a failed rebuild).
        CHECK(built_from(kit, disc) && !built_from(kit, other) && !built_from(kit, {}));
        const auto original = read_file(disc);
        const auto time = fs::last_write_time(disc);
        CHECK(original.has_value());
        if (original) {
            put(disc, " modified", true);
            CHECK(!up_to_date(kit, *identity, disc));
            put(disc, *original);
            fs::last_write_time(disc, time);
            CHECK(up_to_date(kit, *identity, disc));
            auto edited = *original;
            const auto mode = edited.find("2352");
            CHECK(mode != std::string::npos);
            if (mode != std::string::npos) {
                edited.replace(mode, 4, "2048");
                put(disc, edited);
                fs::last_write_time(disc, time);
                CHECK(!up_to_date(kit, *identity, disc));
                put(disc, *original);
                fs::last_write_time(disc, time);
            }
        }
        const auto track_content = read_file(track);
        const auto track_time = fs::last_write_time(track);
        CHECK(track_content.has_value());
        if (track_content) {
            put(track, " changed", true);
            CHECK(!up_to_date(kit, *identity, disc));
            fs::remove(track, ec);
            CHECK(!up_to_date(kit, *identity, disc));
            put(track, *track_content);
            fs::last_write_time(track, track_time);
            CHECK(up_to_date(kit, *identity, disc));
        }
        const auto executable = read_file(kit.game_exe());
        CHECK(executable && !executable->empty());
        if (executable && !executable->empty()) {
            const auto write_time = fs::last_write_time(kit.game_exe());
            auto corrupted = *executable;
            corrupted.back() ^= 1;
            put(kit.game_exe(), corrupted);
            fs::last_write_time(kit.game_exe(), write_time);
            CHECK(!up_to_date(kit, *identity, disc));
            put(kit.game_exe(), *executable);
            fs::last_write_time(kit.game_exe(), write_time);
            CHECK(up_to_date(kit, *identity, disc));
        }
        // Remembered digests (FileDigests): files last changed over two seconds
        // ago are read once, then known by their stamp...
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        CHECK(up_to_date(kit, *identity, disc));
        const auto remembered = read_file(kit.user / "input-hashes.txt");
        CHECK(remembered && remembered->find(show(track.filename()) + "|") != std::string::npos &&
              remembered->find(show(kit.game_exe().filename()) + "|") != std::string::npos);
        CHECK(up_to_date(kit, *identity, disc));
        // ...by a build too, which believes none remembered from before.
        put(kit.user / "input-hashes.txt", "");
        CHECK(build());
        const auto by_build = read_file(kit.user / "input-hashes.txt");
        CHECK(by_build && by_build->find(show(track.filename()) + "|") != std::string::npos);
        if (remembered) {
            auto wrong = *remembered;
            for (std::size_t at = 0; at < wrong.size(); at = wrong.find('\n', at) + 1) wrong[at] = wrong[at] == '0' ? '1' : '0';
            put(kit.user / "input-hashes.txt", wrong);
            CHECK(build());
            CHECK(up_to_date(kit, *identity, disc));
        }
        // A drive without change times (FAT, exFAT): not read whole at each start either (a digest that is
        // remembered is believed), but another file, with another write time, is.
        {
            set_env("QILIN_NO_CHANGE_TIME", "1");
            // (The game too: one of the last few seconds isn't remembered.)
            fs::last_write_time(kit.game_exe(), fs::last_write_time(kit.game_exe()) - std::chrono::hours(1));
            CHECK(up_to_date(kit, *identity, disc) && up_to_date(kit, *identity, disc));
            const auto by_time = read_file(kit.user / "input-hashes.txt");
            CHECK(by_time.has_value());
            if (by_time) {
                auto wrong = *by_time;
                for (std::size_t at = 0; at < wrong.size(); at = wrong.find('\n', at) + 1) wrong[at] = wrong[at] == '0' ? '1' : '0';
                put(kit.user / "input-hashes.txt", wrong);
                CHECK(!up_to_date(kit, *identity, disc));  // (believed)
                put(kit.user / "input-hashes.txt", *by_time);
                const auto exe_time = fs::last_write_time(kit.game_exe());
                const auto whole = read_file(kit.game_exe());
                auto other_game = whole.value_or("x");
                other_game.back() ^= 1;
                put(kit.game_exe(), other_game);
                // (Of the same write time first: the archives of disc collections give every file the same one.)
                fs::last_write_time(kit.game_exe(), exe_time);
                CHECK(!up_to_date(kit, *identity, disc));
                fs::last_write_time(kit.game_exe(), exe_time + std::chrono::seconds(10));
                CHECK(!up_to_date(kit, *identity, disc));
                put(kit.game_exe(), whole.value_or(""));
                fs::last_write_time(kit.game_exe(), exe_time);
                CHECK(up_to_date(kit, *identity, disc));
            }
            set_env("QILIN_NO_CHANGE_TIME", nullptr);
        }
#if defined(_WIN32)
        // A file of the download in another program's hands: waited for, and never called an incomplete download.
        {
            const auto hold = [&](const fs::path& file) {
                return CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            };
            put(kit.user / "file-hashes.txt", "");
            HANDLE held = hold(kit.flags_file());
            CHECK(held != INVALID_HANDLE_VALUE);
            const auto refused = build_identity(kit);
            CHECK(!refused && refused.error().starts_with("Can't read ") && !refused.error().contains("incomplete"));
            std::thread release([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                CloseHandle(held);
            });
            CHECK(build_identity(kit) == identity);
            release.join();
            // The build's own record too: unread, the game counted as never built.
            held = hold(kit.work / "built-with.txt");
            CHECK(held != INVALID_HANDLE_VALUE);
            std::thread later([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                CloseHandle(held);
            });
            CHECK(up_to_date(kit, *identity, disc));
            later.join();
        }
#endif
        CHECK(unreadable_kit_file(top / "gone.a", "can't open gone.a") == "This download is incomplete: can't open gone.a. Unpack it again.");
        CHECK(!unreadable_kit_file(kit.flags_file(), "can't open it").contains("incomplete"));
        // One this account may not read: no other program is blamed, and nothing is waited for.
        {
            const fs::path closed = top / "closed.a";
            put(closed, "x");
#if defined(_WIN32)
            const auto rights = [&](std::vector<std::string> args) {
                args.insert(args.begin(), show(closed));
                (void)run(tool(from_utf8(environment("SystemRoot")) / "System32" / "icacls.exe", std::move(args), top, top / "rights.log"));
            };
            rights({"/deny", "*S-1-1-0:(RD)"});
#else
            fs::permissions(closed, fs::perms::none, ec);
#endif
            if (read_refused(closed)) {  // (not for root)
                const auto asked = std::chrono::steady_clock::now();
                CHECK(!sha256_file(closed) && !read_file(closed));
                CHECK(std::chrono::steady_clock::now() - asked < std::chrono::seconds(1));
                CHECK(unreadable_kit_file(closed, "can't open it").contains("this account may not read it"));
            }
#if defined(_WIN32)
            else CHECK(!"the file's rights couldn't be changed");
            rights({"/remove:d", "*S-1-1-0"});
#endif
            fs::remove(closed, ec);
        }
#if defined(__linux__)
        CHECK(room_at("/proc") == UINTMAX_MAX);  // (a file system that says it has no size isn't a full one)
#endif
        // ...and an edit of the same size with the old write time is still seen.
        if (track_content && !track_content->empty()) {
            auto edited = *track_content;
            edited.back() ^= 1;
            put(track, edited);
            fs::last_write_time(track, track_time);
            CHECK(!up_to_date(kit, *identity, disc));
            put(track, *track_content);
            fs::last_write_time(track, track_time);
            CHECK(up_to_date(kit, *identity, disc));
        }
    }
    std::string hash = file_hash(kit.game_exe());

    // Built again, unchanged: everything from the cache, linked again. With
    // prepare_shaders = 1, a runner that can't prepare its shaders leaves the
    // new build playable, and scratch folders it didn't make alone.
    {
        Kit shaders = kit;
        shaders.prepare_shaders = true;
        const fs::path old_scratch = kit.work / "shader-prep-leftover";
        fs::create_directory(old_scratch);
        put(old_scratch / "keep.txt", "earlier run");
        const auto built = build_game(shaders, disc, progress, cancel, options);
        if (!built) std::printf("build: %s\n", built.error().c_str());
        CHECK(built.has_value());
        CHECK_CALLS(2, 4);  // (two of them the remembered digests' builds)
        CHECK(progress.cached == 2);
        CHECK(progress.stage == Stage::Done && progress.shaders == ShaderPreparation::Skipped && up_to_date(kit, *identity));
        const std::string shader_log = read_file(kit.build_log()).value_or("");
        CHECK(shader_log.find("empty shader disk and disc received") != std::string::npos);
        CHECK(shader_log.find("Shader preparation skipped: exit code 2") != std::string::npos);
        CHECK(read_file(old_scratch / "keep.txt").value_or("") == "earlier run");
        for (const auto& entry : fs::directory_iterator(kit.work))
            CHECK(!show(entry.path().filename()).starts_with("shader-prep-") || entry.path() == old_scratch);
        fs::remove_all(old_scratch, ec);
        // Not asked for (game.txt without it, or the option off): nothing run.
        CHECK(build());
        CHECK(progress.shaders == ShaderPreparation::NotRequested);
        options.prepare_shaders = false;
        CHECK(build_game(shaders, disc, progress, cancel, options).has_value());
        CHECK(progress.shaders == ShaderPreparation::NotRequested);
        options.prepare_shaders = true;
        CHECK_CALLS(2, 6);
    }

    // A new download folder (no work\ at all) knows the cache.
    fs::remove_all(kit.work);
    CHECK(build());
    CHECK_CALLS(0, 1);  // tool-calls.txt started again with the work folder

    // A changed runtime library (same version, old timestamp): out of date,
    // relinked, nothing compiled.
    put(archive, "same version, new contents", true);
    fs::last_write_time(archive, fs::last_write_time(archive) - std::chrono::hours(24 * 365));
    identity = build_identity(kit);
    CHECK(!up_to_date(kit, *identity));
    CHECK(build());
    CHECK_CALLS(0, 2);
    CHECK(file_hash(kit.game_exe()) != hash);
    CHECK(up_to_date(kit, *identity));

    // A changed header compiles again (whatever its timestamp).
    put(top / "kit" / "include" / "stub.hpp", "header2");
    fs::last_write_time(top / "kit" / "include" / "stub.hpp", fs::last_write_time(archive));
    CHECK(build());
    CHECK_CALLS(2, -1);  // the two sources
    // So does another compiler...
    set_env("QILIN_STUB_COMPILER", "2");
    CHECK(build());
    CHECK_CALLS(4, -1);
    int compiled = 4;
#if defined(_WIN32)
    // ...and another CPU (-march=native), which also makes the build out of
    // date. (Linux and macOS ask the system, not the environment.)
    std::wstring cpu(512, L'\0');
    cpu.resize(GetEnvironmentVariableW(L"PROCESSOR_IDENTIFIER", cpu.data(), 512));
    set_env("PROCESSOR_IDENTIFIER", "synthetic different processor");
    identity = build_identity(kit);
    CHECK(!up_to_date(kit, *identity));
    CHECK(build());
    compiled += 2;
    CHECK_CALLS(compiled, -1);
    SetEnvironmentVariableW(L"PROCESSOR_IDENTIFIER", cpu.c_str());
#endif
    // Back to the first: still in the cache.
    set_env("QILIN_STUB_COMPILER", nullptr);
    put(top / "kit" / "include" / "stub.hpp", "header1");
    CHECK(build());
    CHECK_CALLS(compiled, -1);
    // Built from scratch: compiled again, cache or not.
    options.use_cache = false;
    CHECK(build());
    CHECK_CALLS(compiled + 2, -1);
    options.use_cache = true;
    CHECK(fs::is_regular_file(kit.work / (exe + ".previous")));

#if defined(_WIN32)
    // A running (locked) game: the build fails, and the old .exe and its
    // record stay as they were. (Linux and macOS replace a running
    // program's file without trouble.)
    hash = file_hash(kit.game_exe());
    const auto stamp = built_with(kit);
    put(archive, "another update", true);
    {
        const HANDLE locked = CreateFileW(kit.game_exe().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(locked != INVALID_HANDLE_VALUE);
        const auto r = build_game(kit, disc, progress, cancel, options);
        CHECK(!r.has_value());
        CHECK(!r && r.error().find("Can't replace Fixture.exe") != std::string::npos);
        CloseHandle(locked);
    }
    CHECK(file_hash(kit.game_exe()) == hash);
    CHECK(built_with(kit) == stamp);
    // Held for five seconds only (a virus scanner reading a large program): waited for.
    {
        const HANDLE held = CreateFileW(kit.game_exe().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(held != INVALID_HANDLE_VALUE);
        std::thread release([&] {
            while (progress.stage != Stage::Linking) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            std::this_thread::sleep_for(std::chrono::seconds(5));
            CloseHandle(held);
        });
        progress.stage = Stage::Checking;
        CHECK(build());
        progress.stage = Stage::Linking;  // (a build that failed before it: the thread's end)
        release.join();
    }
    // A log another program holds for a moment: the tool starts all the same.
    {
        const fs::path out = top / "held-output.log";
        const HANDLE held = CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        CHECK(held != INVALID_HANDLE_VALUE);
        std::thread release([held] {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            CloseHandle(held);
        });
        const auto code = run(tool(compiler, {"--version"}, top, out));
        release.join();
        CHECK(code && *code == 0);
    }
#endif

    // The recompiled C++ goes with a build that is done, but where the recompiler keeps a record of it.
    {
#if defined(__APPLE__)
        constexpr bool sources_go = false;  // (Install on iPhone or iPad builds from them)
#else
        constexpr bool sources_go = true;
#endif
        CHECK(fs::exists(kit.work / "gen") == !sources_go && !fs::exists(kit.work / "obj"));
        Kit stamped = kit;
        stamped.steps.front() += " --stamp {work}/lift.stamp";
        const auto r = build_game(stamped, disc, progress, cancel, options);
        CHECK(r && fs::exists(kit.work / "gen" / "fixture.cpp") && !fs::exists(kit.work / "obj"));
        CHECK(build());
    }
    // A linker and a compiler that find a file in another program's hands are run once more.
    set_env("QILIN_STUB_HELD", "1");
    options.use_cache = false;
    CHECK(build());
    options.use_cache = true;
    set_env("QILIN_STUB_HELD", nullptr);
    {
        // zig's cache in the home folder damaged: linked once more with one beside the build, which goes again. Not where the game's own code is at fault.
        Kit by_zig = kit;
        by_zig.compiler_path = "toolchain/zig-test/zig" + suffix;
        const fs::path zig = by_zig.compiler();
        fs::create_directories(zig.parent_path());
        copy_program(stub, zig);
        const auto linked = [&](const char* fault) {
            set_env("QILIN_STUB_ZIG_CACHE", fault);
            const auto r = build_game(by_zig, disc, progress, cancel, options);
            set_env("QILIN_STUB_ZIG_CACHE", nullptr);
            CHECK(!fs::exists(kit.work / "zig-cache-once"));
            return std::pair(r.has_value(), read_file(kit.build_log()).value_or("").contains("Linking failed: once more, with a cache of its own"));
        };
        CHECK(linked("cache") == std::pair(true, true));
        CHECK(linked("symbol") == std::pair(false, false));
        CHECK(read_file(kit.build_log()).value_or("").contains("System: " + system_description()));
        fs::remove_all(zig.parent_path());
        CHECK(build());
    }
    // The download on a stick that was pulled: said as that, and the build goes on when it is back.
    {
        const fs::path away = top / "kit-away";
        fs::rename(top / "kit", away);
        const auto r = build_game(kit, disc, progress, cancel, options);
        fs::rename(away, top / "kit");
        CHECK(!r && r.error().starts_with("This download's folder can't be reached any more ("));
        CHECK(build());
    }

    // Not enough room: said plainly, with the drive and the amounts.
    options.need_bytes = ~0ull >> 2;
    {
        const auto r = build_game(kit, disc, progress, cancel, options);
#if defined(_WIN32)
        CHECK(!r && r.error().find("free on drive") != std::string::npos);
#else
        CHECK(!r && r.error().find("free on the disk holding") != std::string::npos);
#endif
    }
    options.need_bytes = 0;

    // The cache is trimmed to its newest: with no room, nothing stays.
    options.cache_bytes = 0;
    CHECK(build());
    CHECK(std::none_of(fs::directory_iterator(kit.cache()), fs::directory_iterator(), [](const auto& entry) { return entry.path().extension() == ".o"; }));
    options.cache_bytes = 2ull << 30;

    // The game gets the disc's path intact, and its output goes to the logs.
    {
        const auto c = game_command(kit, disc);
        CHECK(c && c->args == std::vector<std::string>({show(disc)}));
        auto game = Process::start(*c);
        CHECK(game.has_value());
        CHECK(game && game->wait() == 0);
        const auto launched = read_file(kit.work / "launched.txt");  // the stand-in writes beside itself: the game is in work.
        CHECK(launched && *launched == show(disc));
        CHECK(fs::exists(kit.run_errors()));
#if defined(_WIN32)
        const auto save_dir = read_file(kit.work / "save-dir.txt");
        CHECK(save_dir && *save_dir == show(fs::absolute(kit.user)));
#endif
    }

    // Tidying: what older downloads left behind goes; the release's files,
    // the game, the build and anything of the player's stay.
    {
        put(top / "kit" / "files.txt",
            "kit/game.txt\r\nkit/files.txt\r\nkit/qilin" + suffix + "\r\nkit/VERSION\r\nkit/build-flags.txt\r\nkit/lib/libfixture_kit.a\r\n"
            "kit/include/stub.hpp\r\n" + compiler.lexically_relative(top).generic_string() + "\r\nLICENSES/a/LICENSE.txt\r\n");
        fs::create_directories(top / "LICENSES" / "a");
        fs::create_directories(top / "LICENSES" / "ninja");
        fs::create_directories(top / "kit" / "gone" / "deeper");
        put(top / "LICENSES" / "a" / "LICENSE.txt", "kept");
        put(top / "LICENSES" / "ninja" / "COPYING", "old");
        put(top / "kit" / "play.ps1", "old");
        put(top / "kit" / "ninja.exe", "old");
        put(top / "kit" / "gone" / "deeper" / "x.txt", "old");
        put(top / "mine.txt", "the player's");
        std::vector<fs::path> gone = {top / "LICENSES" / "ninja", top / "kit" / "play.ps1", top / "kit" / "ninja.exe", top / "kit" / "gone"};
#if defined(_WIN32)
        // What the first Windows downloads kept at the top and in work.
        put(top / "Play Fixture.bat", "old");
        put(top / "Fixture.exe", "old");
        put(top / "run.log", "old");
        put(kit.work / "build.ninja", "old");
        put(kit.work / ".ninja_log", "old");
        fs::create_directories(kit.work / "obj");
        put(kit.work / "obj" / "lifted_000.o.d", "old");
        put(kit.work / "disc.txt", "\xEF\xBB\xBF" + show(disc) + "\r\n");  // play.ps1's remembered disc
        fs::remove(kit.disc_file(), ec);
        gone.insert(gone.end(), {top / "Play Fixture.bat", top / "Fixture.exe", top / "run.log", kit.work / "build.ninja",
                                 kit.work / ".ninja_log", kit.work / "obj" / "lifted_000.o.d", kit.work / "disc.txt"});
#else
        CHECK(write_file(kit.disc_file(), show(disc)).has_value());  // the launcher's remembered disc stays
#endif
        const Tidied t = tidy_folder(kit);
        CHECK(t.problems.empty());
        for (const fs::path& p : gone) check(!fs::exists(p, ec), "left behind: " + show(p), __LINE__);
        for (const fs::path& p : {top / "kit" / "game.txt", top / "kit" / ("qilin" + suffix), compiler, top / "kit" / "lib" / "libfixture_kit.a",
                                  top / "LICENSES" / "a" / "LICENSE.txt", launcher, disc, top / "mine.txt", kit.game_exe(),
                                  kit.work / "built-with.txt"})
            check(fs::exists(p, ec), "removed: " + show(p), __LINE__);
        const auto remembered = read_file(kit.disc_file());
        CHECK(remembered && *remembered == show(disc));
        CHECK(up_to_date(kit, *build_identity(kit)));
        // A list that doesn't name the kit's own files is the wrong one: nothing goes.
        put(top / "kit" / "files.txt", "README.txt\r\n");
        put(top / "kit" / "stray.txt", "x");
        (void)tidy_folder(kit);
        CHECK(fs::exists(top / "kit" / "stray.txt"));
        fs::remove(top / "kit" / "stray.txt", ec);
        fs::remove(top / "kit" / "files.txt", ec);
    }

    // The input check's plain messages for what isn't a disc, and the
    // identify contract's three outcomes.
    CHECK(!check_input(kit, top / "missing.cue").ok);
    CHECK(check_input(kit, top / "missing.cue").message.starts_with("Can't find"));
    put(top / "notes.txt", "right");
    CHECK(check_input(kit, top / "notes.txt").message.starts_with("That's a .txt file, and this download reads .cue, .gdi or .chd files. Choose your disc's .cue file"));
    put(top / "no extension", "right");
    CHECK(check_input(kit, top / "no extension").message.starts_with("That's not your disc. Choose your disc's .cue file"));
    CHECK(check_input(kit, top / "kit").message.starts_with("That's a folder"));
    CHECK(input_name_ok(kit, "a.CUE") && input_name_ok(kit, "a.gdi") && input_name_ok(kit, "a.chd") && !input_name_ok(kit, "a.bin"));
    // A split image (game.chd.001, .002 ...): offered by the whole's name, joined in the data folder's discs, used again.
    {
        CHECK(input_name_ok(kit, "a.chd.001") && !input_name_ok(kit, "a.bin.001") && !input_name_ok(kit, "a.001"));
        CHECK(split_image_whole("x/a.chd.001") == fs::path("x/a.chd") && split_image_whole("x/a.chd.002").empty());
        const fs::path parts = top / "split";
        fs::create_directories(parts, ec);
        put(parts / "game.chd.001", "first ");
        put(parts / "game.chd.002", "second ");
        put(parts / "game.chd.003", "third");
        CHECK(is_split_image(kit, parts / "game.chd.001") && !is_split_image(kit, parts / "game.chd.002"));
        const Prepared joined = prepare_input(kit, parts / "game.chd.001");
        if (!joined.ok) std::printf("%s\n", joined.message.c_str());
        CHECK(joined.ok && joined.input.filename() == "game.chd" && read_file(joined.input).value_or("") == "first second third");
        CHECK(prepare_input(kit, parts / "game.chd.001").input == joined.input);  // the same parts: the same join
        put(parts / "game.chd.003", "third, longer");
        const Prepared again = prepare_input(kit, parts / "game.chd.001");
        CHECK(again.ok && read_file(again.input).value_or("") == "first second third, longer");
        fs::remove(parts / "game.chd.002", ec);
        const Prepared gap = prepare_input(kit, parts / "game.chd.001");
        CHECK(!gap.ok && gap.message.starts_with("game.chd.002 is missing"));
        fs::remove_all(parts, ec);
    }
    {
        const InputCheck right = check_input(kit, disc);
        CHECK(right.ok && right.title == "Fixture (World)" && right.id == "T-0" && right.version == "1.000");
        CHECK(right.message == "This is Fixture (World), T-0 version 1.000: the right one.");
        const fs::path other = top / fs::path(u8"other \u00e9.gdi");
        put(other, "wrong");
        const InputCheck wrong = check_input(kit, other);
        CHECK(!wrong.ok && wrong.message.starts_with("This is Other Game (Europe).") && wrong.title == "Other Game (Europe)");
        put(other, "garbage");
        const InputCheck unreadable = check_input(kit, other);
        CHECK(!unreadable.ok && unreadable.message == "Can't read it at all.");
        put(other, "liar");  // ok, but exit 3: a broken tool, said so
        CHECK(!check_input(kit, other).ok && check_input(kit, other).message.find("disagree") != std::string::npos);
        // A build stops at the check, before any step.
        put(other, "wrong");
        const auto r = build_game(kit, other, progress, cancel, options);
        CHECK(!r && r.error().starts_with("This is Other Game (Europe)."));
    }
    // identify's definite answer is kept for an input (and recompiler) unchanged for over two
    // seconds, and asked again once the input changes.
    {
        const fs::path kept = top / "kept answer.cue";
        put(kept, "right");
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        CHECK(check_input(kit, kept).ok);
        const fs::path cache = kit.work / "logs" / "identify-cache.txt";
        auto text = read_file(cache).value_or("");
        const auto said = text.rfind("This is Fixture");
        CHECK(said != std::string::npos);
        if (said != std::string::npos) {
            CHECK(write_file(cache, text.substr(0, said) + "Kept from before.").has_value());
            const InputCheck again = check_input(kit, kept);
            CHECK(again.ok && again.code == 0 && again.message == "Kept from before.");
        }
        put(kept, "wrong");
        const InputCheck changed = check_input(kit, kept);
        CHECK(!changed.ok && changed.code == 3 && changed.message.starts_with("This is Other Game (Europe)."));
        // A refusal isn't kept: what it asks for may be put somewhere else.
        CHECK(!read_file(cache));
        // A sheet's answer is asked again when a track it names changes and the sheet doesn't.
        const fs::path sheet = top / "kept sheet.cue";
        put(top / "kept track.bin", "wrong");
        put(sheet, "FILE \"kept track.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        CHECK(!check_input(kit, sheet).ok);
        put(top / "kept track.bin", "right");
        CHECK(check_input(kit, sheet).ok);
    }

    // input_parent: a split ROM set's shared chips are part of the input, around the set or beside it.
    {
        const fs::path split = top / "split ROMs";
        const fs::path clone = split / "apb6", parent = split / "apb";
        fs::create_directories(clone);
        fs::create_directories(parent);
        put(clone / "identity.txt", "right");
        put(parent / "shared.rom", "shared ROM");
        // (A project with its own file in place of build.cpp defines this form.)
        std::expected<std::string, std::string> (*const five)(const fs::path&, const std::atomic<bool>*, FileDigests*, std::atomic<std::uint64_t>*, std::string_view) =
            &build_input_identity;
        CHECK(five(clone, nullptr, nullptr, nullptr, {}) == build_input_identity(clone));
        const auto of = [](const fs::path& folder) { return build_input_identity(folder, nullptr, nullptr, nullptr, "apb"); };
        const auto original = of(clone), original_parent = of(parent), alone = build_input_identity(clone);
        CHECK(original && alone && *original != *alone);
        put(parent / "shared.rom", "changed shared ROM");
        const auto changed = of(clone);
        CHECK(original && changed && *original != *changed && build_input_identity(clone) == alone);
        CHECK(original_parent && of(parent) != original_parent);
        const fs::path merged = parent / "apb6", other = parent / "apb5";
        fs::rename(clone, merged);
        put(other / "unique.rom", "revision 5");
        const auto nested = of(merged);
        CHECK(nested.has_value());
        put(other / "unique.rom", "edited revision 5");
        CHECK(of(merged) == nested);  // (another set's own files aren't this one's)
        put(parent / "shared.rom", "edited shared ROM");
        CHECK(nested && of(merged) != nested);
        CHECK(input_parent_folder("apb", split / "nothing" / "here").empty() && input_parent_folder("", merged).empty());
        fs::remove_all(split, ec);
    }

    // A second kit: everything game.txt can say beyond the defaults.
    {
        const fs::path top2 = scratch / fs::path(u8"folder kit \u00fc 'x'");
        fs::remove_all(top2, ec);
        for (const char* dir : {"kit/lib", "kit/include", "user"}) fs::create_directories(top2 / dir);
        const fs::path compiler2 = top2 / compiler.lexically_relative(top);
        fs::create_directories(compiler2.parent_path());
        const fs::path launcher2 = top2 / ("Play Folder Fixture" + suffix);
        copy_program(stub, launcher2);
        copy_program(stub, top2 / "kit" / ("qilin" + suffix));
        copy_program(stub, top2 / "kit" / ("qilin helper" + suffix));  // a tool whose path has a space
        copy_program(stub, compiler2);
        put(top2 / "kit" / "include" / "stub.hpp", "header1");
        put(top2 / "kit" / "VERSION", "launcher-test\n");
        put(top2 / "kit" / "lib" / "libfolder_kit.a", "folder");
        put(top2 / "kit" / "build-flags.txt", "cxxflags = -O2 -I$kit/include\nlibs = $kit/lib/libfolder_kit.a\n");
        const std::string game_txt =
            "game=foldergame\ntitle=Folder Fixture\nexe=" + exe + "\nbuild=Folder Fixture (World)\npackage=Folder--QilinRecomp\n"
            "repo=example/Folder--QilinRecomp\nrelease_tag_prefix=folder-v\n" + compiler_lines +
            "input=folder\ninput_noun=game folder\n"
            "input_hint=Choose the folder you extracted the disc into, the one holding default.xbe.\n"
            "identify={qilin} identify {input} --json\n"
            "step.1={qilin} lift {input} --out {gen} --files 64\n"
            "step.2=\"{tool:qilin helper}\" sub {input} --out \"{gen}/sub dir\" \"--note=two words\"\n"
            "compile_memory_mb=3000\nbuild_space_mb=1\ncache_mb=64\nrun_args=--data {input} --fullscreen\n"
            "old_files=Play Folder.bat; work/old build.ninja ;../outside.txt\nold_input_file=work/disc-folder.txt\n"
            "input_inside=identity.txt; ../not/inside\n";
        put(top2 / "kit" / "game.txt", game_txt);
        const fs::path data = top2 / fs::path(u8"game data \u4fdd & %PATH% $HOME");
        fs::create_directories(data / "sys");
        put(data / "identity.txt", "right");

        auto loaded2 = load_kit(launcher2, top2 / "user");
        CHECK(loaded2.has_value());
        if (!loaded2) {
            std::printf("%s\n", loaded2.error().c_str());
            return 1;
        }
        const Kit kit2 = *loaded2;
        CHECK(kit2.input == InputKind::Folder && kit2.input_noun == "game folder" && kit2.input_extensions.empty());
        CHECK(kit2.steps.size() == 2 && kit2.compile_memory_mb == 3000 && kit2.build_space_mb == 1 && kit2.cache_mb == 64);
        CHECK(kit2.release_tag_prefix == "folder-v" && kit2.release_asset_prefix == "Folder--QilinRecomp-" && kit2.repo == "example/Folder--QilinRecomp");
        // An older download's own leftovers (game.txt's old_files and
        // old_input_file): removed, the remembered data taken over, and
        // nothing outside the download folder touched.
        CHECK(kit2.old_files.size() == 2 && kit2.old_input_files.size() == 1);
        {
            fs::create_directories(kit2.work);
            put(top2 / "Play Folder.bat", "old");
            put(kit2.work / "old build.ninja", "old");
            put(top2.parent_path() / "outside.txt", "not the launcher's");
            put(kit2.work / "disc-folder.txt", "\xEF\xBB\xBF" + show(data) + "\r\n");
            std::error_code rm;
            fs::remove(kit2.disc_file(), rm);
            const Tidied t = tidy_folder(kit2);
            CHECK(t.problems.empty());
            CHECK(!fs::exists(top2 / "Play Folder.bat") && !fs::exists(kit2.work / "old build.ninja") && !fs::exists(kit2.work / "disc-folder.txt"));
            CHECK(fs::exists(top2.parent_path() / "outside.txt"));
            const auto taken = read_file(kit2.disc_file());
            CHECK(taken && *taken == show(data));
            fs::remove(kit2.disc_file(), rm);
            fs::remove(top2.parent_path() / "outside.txt", rm);
        }
        CHECK(kit2.the_input() == "the game folder");
        {
            const auto words = expand_command(kit2, kit2.steps[1], data);
            CHECK(words && *words == std::vector<std::string>({show(kit2.kit_tool("qilin helper")), "sub", show(data), "--out",
                                                               show(kit2.work / "gen") + "/sub dir", "--note=two words"}));
        }

        // The identify contract on a folder, and what isn't one.
        CHECK(check_input(kit2, data).ok);
        CHECK(check_input(kit2, data / "identity.txt").message.starts_with("That's a file, not a folder. Choose the folder you extracted"));
        // input_inside (Punch-Out!!'s download refused the wii_disc's sys folder and its main.dol, which the
        // game takes): a choice inside the game folder stands for the folder, and is checked as it.
        CHECK(kit2.input_inside == std::vector<std::string>{"identity.txt"});  // ("..": never outside the folder)
        CHECK(input_folder_for(kit2, data / "identity.txt") == data && prepare_input(kit2, data / "identity.txt").input == data &&
              check_input(kit2, prepare_input(kit2, data / "identity.txt").input).ok);
        CHECK(!input_folder_for(kit2, data) && prepare_input(kit2, data).input == data);  // the folder itself, as before
        {
            Kit wii = kit2;
            wii.input_inside = {"sys/main.dol"};
            wii.disc_images = {"iso", "rvz"};
            const fs::path wii_disc = top2 / fs::path(u8"Punch-Out!! [R7PP01] \u4fdd");
            fs::create_directories(wii_disc / "sys");
            put(wii_disc / "sys" / "main.dol", "dol");
            CHECK(fs::is_regular_file(wii_disc / "sys" / "main.dol"));
            CHECK(input_folder_for(wii, wii_disc / "sys") == wii_disc);
            CHECK(input_folder_for(wii, wii_disc / "SYS" / "Main.dol") == wii_disc || !fs::exists(wii_disc / "SYS"));  // (case: where the system ignores it)
            CHECK(input_folder_for(wii, wii_disc / "sys" / "main.dol") == wii_disc);
            const auto upper = top2 / "disc with uppercase names";
            fs::create_directories(upper / "SYS");
            put(upper / "identity.txt", "right");
            const auto dol = upper / "SYS" / "MAIN.DOL";
            put(dol, "boot executable");
            CHECK(!is_disc_image(wii, dol));
            const auto prepared = prepare_input(wii, dol, std::nullopt, true);
            CHECK(prepared.ok && prepared.input == upper && !prepared.unpacked);
            CHECK(check_input(wii, prepared.input).ok);
            CHECK(input_folder_for(wii, wii_disc / "sys" / "") == wii_disc);  // (with its trailing separator)
            CHECK(!input_folder_for(wii, wii_disc) && !input_folder_for(wii, wii_disc / "files") && !input_folder_for(wii, top2));
            fs::create_directories(top2 / "loose");
            put(top2 / "loose" / "main.dol", "dol");  // a main.dol outside any sys folder: not taken for a folder
            CHECK(!input_folder_for(wii, top2 / "loose" / "main.dol"));
            std::error_code rm;
            fs::remove_all(wii_disc, rm);
            fs::remove_all(upper, rm);
            fs::remove_all(top2 / "loose", rm);
        }
        put(data / "identity.txt", "wrong");
        CHECK(!check_input(kit2, data).ok && check_input(kit2, data).message.starts_with("This is Other Game"));
        fs::remove(data / "identity.txt");
        CHECK(!check_input(kit2, data).ok && check_input(kit2, data).message == "Can't read it at all.");
        put(data / "identity.txt", "right");

        // The build: both steps in order, the subfolder's file compiled to
        // the same path under obj, then linked; the second time from the cache.
        BuildOptions options2;
        options2.native.clear();
        const fs::path calls2 = kit2.work / "tool-calls.txt";
        const auto build2 = [&] {
            const auto r = build_game(kit2, data, progress, cancel, options2);
            if (!r) std::printf("build (folder kit): %s\n", r.error().c_str());
            return r.has_value();
        };
        CHECK(build2());
        CHECK(count_lines(calls2, "lift") == 1 && count_lines(calls2, "sub") == 1 && count_lines(calls2, "compile") == 3);
        CHECK(progress.total == 3 && progress.stage == Stage::Done);
        {
            const auto log = read_file(kit2.build_log());
            CHECK(log && log->find("obj/sub dir/extra.o") != std::string::npos && log->find("obj/fixture.o") != std::string::npos);
        }
        CHECK(!fs::exists(kit2.work / "obj"));  // a finished build's objects are kept in the cache only
        {
            std::ifstream f(calls2);
            std::string first, second;
            std::getline(f, first);
            std::getline(f, second);
            CHECK(first == "lift" && second == "sub");
        }
        CHECK(build2());
        CHECK(count_lines(calls2, "compile") == 3 && progress.cached == 3);
        const auto folder_identity = build_identity(kit2);
        CHECK(folder_identity && up_to_date(kit2, *folder_identity, data));
        const auto added = data / "other-game-file.bin";
        put(added, "game data");
        CHECK(folder_identity && !up_to_date(kit2, *folder_identity, data));
        fs::remove(added, ec);
        CHECK(folder_identity && up_to_date(kit2, *folder_identity, data));
        // input_program: only the files the game is made from are read, at a build and at Play; another is the game's own affair.
        {
            Kit part = kit2;
            part.input_program = {"IDENTITY.txt"};
            const auto large = data / "deep" / "archive.dat";
            fs::create_directories(data / "deep");
            put(large, std::string(100'000, 'x'));
            CHECK(up_to_date(part, *folder_identity, data) == false && !built_from(part, data));  // (the folder has one file more)
            fs::remove(large);
            CHECK(built_from(part, data));  // (a build from before the key, known by the whole folder)
            put(large, std::string(100'000, 'x'));
            CHECK(build_game(part, data, progress, cancel, options2).has_value());
            CHECK(progress.check_total == 5 && progress.check_bytes == 5);
            ReadingProgress reading;
            CHECK(up_to_date(part, *folder_identity, data, nullptr, &reading) && reading.total == 5 && reading.done == 5);
            put(large, "another mod");
            CHECK(up_to_date(part, *folder_identity, data) && built_from(part, data));
            put(data / "deep" / "Identity.TXT", "one more program");
            CHECK(!up_to_date(part, *folder_identity, data) && !built_from(part, data));
            fs::remove(data / "deep" / "Identity.TXT");
            CHECK(up_to_date(part, *folder_identity, data));
            put(data / "identity.txt", "right ");
            CHECK(!up_to_date(part, *folder_identity, data) && !built_from(part, data));
            put(data / "identity.txt", "right");
            // None of them there: the whole folder counts. And never is a part taken for a whole.
            const std::vector<std::string> names = {"identity.txt"}, none = {"missing.bin"};
            const auto of = [&](std::span<const std::string> program) { return build_input_identity(data, nullptr, nullptr, nullptr, {}, program); };
            CHECK(of(none) == of({}) && of(names) != of({}));
            fs::remove_all(data / "deep");
            CHECK(of(names) != of({}));
            CHECK(build2());
        }
        // A new helper tool means a new build.
        const auto before = build_identity(kit2);
        put(top2 / "kit" / ("qilin helper" + suffix), "x", true);
        const auto after = build_identity(kit2);
        CHECK(before && after && *before != *after);
        // The game gets run_args, the folder's path as one argument.
        {
            const auto c = game_command(kit2, data);
            CHECK(c && c->args == std::vector<std::string>({"--data", show(data), "--fullscreen"}));
            auto game = Process::start(*c);
            CHECK(game && game->wait() == 0);
            const auto launched = read_file(kit2.work / "launched.txt");
            CHECK(launched && *launched == show(data));
        }
        // A step that fails names itself.
        put(top2 / "kit" / "game.txt", game_txt + "step.2=\"{tool:qilin helper}\" sub {input} --out {gen} \"--note=wrong\"\n");
        {
            const auto k = load_kit(launcher2, top2 / "user");
            CHECK(k.has_value());
            const auto r = k ? build_game(*k, data, progress, cancel, options2) : std::expected<void, std::string>();
            CHECK(!r && r.error().find("failed at step 2 of 2") != std::string::npos);
        }
        // game.txt's mistakes are said at start-up, not halfway through a build.
        const auto broken = [&](const std::string& extra, std::string_view says) {
            put(top2 / "kit" / "game.txt", game_txt + extra);
            const auto k = load_kit(launcher2, top2 / "user");
            check(!k && k.error().find(says) != std::string::npos, "game.txt with " + extra + ": " + (k ? std::string("loaded") : k.error()), __LINE__);
        };
        broken("step.4=x\n", "step.4 without step.3");
        broken("step.10=x\n", "step.10");
        broken("step.2={qilin} {nothing}\n", "unknown placeholder {nothing}");
        broken("identify={qilin} \"unclosed\n", "unclosed");
        broken("run_args={game:missing}\n", "unknown placeholder {game:missing}");
        broken("input=disc\n", "input = disc");
        broken("compile_memory_mb=lots\n", "compile_memory_mb");
        put(top2 / "kit" / "game.txt", game_txt);
    }

    // A download with several games (game.txt's games, each one's
    // kit/games/<id>.txt over game.txt): each game its own data folder and
    // work/<game>, the shared kit once, a disc routed to the game it is.
    {
        const fs::path top3 = scratch / fs::path(u8"several games \u00fc & 'x'");
        fs::remove_all(top3, ec);
        for (const char* dir : {"kit/lib", "kit/include", "kit/games", "user"}) fs::create_directories(top3 / dir);
        const fs::path compiler3 = top3 / compiler.lexically_relative(top);
        fs::create_directories(compiler3.parent_path());
        const fs::path launcher3 = top3 / ("Play Pair Fixture" + suffix);
        copy_program(stub, launcher3);
        copy_program(stub, top3 / "kit" / ("qilin" + suffix));
        copy_program(stub, compiler3);
        put(top3 / "kit" / "include" / "stub.hpp", "header1");
        put(top3 / "kit" / "VERSION", "launcher-test\n");
        for (const char* lib : {"libalpha.a", "libbeta.a", "libshared.a"}) put(top3 / "kit" / "lib" / lib, lib);
        put(top3 / "kit" / "build-flags.txt", "cxxflags = -O2 -I$kit/include\nlibs = $kit/lib/lib$game.a $kit/lib/libshared.a\n");
        const std::string shared =
            "game=pair\r\ntitle=Pair Fixture\r\ngames=alpha; beta\r\npackage=Pair--QilinRecomp\r\nrepo=example/Pair--QilinRecomp\r\n" +
            compiler_lines + "input=folder\r\ninput_noun=extracted disc\r\nbuild_space_mb=1\r\ndata_folder=beside\r\n";
        const std::string alpha = "title=Alpha\nexe=" + exe + "\nbuild=Alpha (USA)\nproduct=A-1\ndisc_version=1\n";
        const std::string beta = "title=Beta\nexe=" + exe + "\nbuild=Beta (USA)\nproduct=B-1\nrun_args=--data {input} --fullscreen\n"
                                 "ios_settings=QILIN_GAME={game:game} \"QILIN_DISPLAY_NAME={game:title} Game\"\n";
        put(top3 / "kit" / "game.txt", shared);
        put(top3 / "kit" / "games" / "alpha.txt", alpha);
        put(top3 / "kit" / "games" / "beta.txt", beta);

        auto loaded3 = load_kits(launcher3, top3 / "user");
        CHECK(loaded3.has_value());
        if (!loaded3) {
            std::printf("%s\n", loaded3.error().c_str());
            return 1;
        }
        const std::vector<Kit> kits = *loaded3;
        CHECK(kits.size() == 2);
        if (kits.size() != 2) return 1;
        const Kit& a = kits[0];
        const Kit& b = kits[1];
        CHECK(a.game == "alpha" && a.title == "Alpha" && b.game == "beta" && b.title == "Beta");
        CHECK(a.one_of_several() && b.one_of_several() && a.definition == top3 / "kit" / "games" / "alpha.txt");
        // The download's names are game.txt's; the shared keys reach every game.
        CHECK(a.download == "pair" && b.download_title == "Pair Fixture" && a.release_tag_prefix == "pair-v");
        CHECK(b.release_asset_prefix == "Pair--QilinRecomp-" && b.repo == "example/Pair--QilinRecomp" && a.package == "Pair--QilinRecomp");
        CHECK(a.input == InputKind::Folder && b.input_noun == "extracted disc" && a.build_space_mb == 1);
        CHECK(a.run_args == "{input}" && b.run_args == "--data {input} --fullscreen");
        CHECK(a.wanted() == "Alpha (USA), A-1 version 1" && b.wanted() == "Beta (USA), B-1");
        // Each its own data folder and build folder; the kit is one.
        CHECK(a.user == top3 / "user" / "alpha" && b.user == top3 / "user" / "beta");
#if defined(_WIN32)
        {
            const std::string old_save = environment("QILIN_SAVE_DIR");
            set_env("QILIN_SAVE_DIR", nullptr);
            const auto portable = load_kits(launcher3);
            CHECK(portable && portable->size() == 2);
            if (portable && portable->size() == 2) {
                CHECK((*portable)[0].user == top3 / "data" / "alpha");
                CHECK((*portable)[1].user == top3 / "data" / "beta");
            }
            set_env("QILIN_SAVE_DIR", old_save.empty() ? nullptr : old_save.c_str());
        }
#endif
        CHECK(a.work == top3 / "work" / "alpha" && b.work == top3 / "work" / "beta");
        CHECK(a.disc_file() != b.disc_file() && a.cache() != b.cache() && a.kit == b.kit && a.qilin() == b.qilin());
        CHECK(a.ios_settings.empty() && b.ios_settings == std::vector<std::string>({"QILIN_GAME=beta", "QILIN_DISPLAY_NAME=Beta Game"}));
        {
            const auto id = expand_command(b, b.identify, top3);
            CHECK(id && id->size() == 6 && (*id)[5] == "Beta (USA)");  // {game:build}: the game's own
        }
        {
            const auto first = load_kit(launcher3, top3 / "user");
            CHECK(first && first->game == "alpha");
        }

        // The discs: each one's identify says which game it is.
        const auto data = [&](const char* name, std::string_view says) {
            const fs::path d = top3 / fs::path(name);
            fs::create_directories(d);
            put(d / "identity.txt", says);
            return d;
        };
        const fs::path disc_a = data("disc a", "for:Alpha (USA)");
        const fs::path disc_b = data("disc b", "for:Beta (USA)");
        const fs::path disc_eu = data("disc eu", "for:Alpha (Europe)");
        const fs::path disc_other = data("disc other", "for:Gamma (Japan)");
        const fs::path disc_bad = data("disc bad", "garbage");
        {
            const Routed r = identify_input(kits, disc_b);
            CHECK(r.game == 1 && r.check.ok && r.check.message == "This is Beta (USA): the right one.");
            // Chosen with Alpha's button, it is still Beta's disc.
            CHECK(identify_input(kits, disc_b, 0).game == 1);
            CHECK(identify_input(kits, disc_a, 1).game == 0);
            // Another region of one of them: that game's own identify says it (its words name what the
            // copy needs, a plan or the hashes to report), not the general "This download is for ...".
            const Routed eu = identify_input(kits, disc_eu);
            CHECK(eu.game < 0 && eu.check.code == 3 && eu.check.message == "This is Alpha (Europe), not Alpha (USA).");
            const Routed other = identify_input(kits, disc_other);
            CHECK(other.game < 0 && other.check.message == "This is Gamma (Japan), X-2 version 2. This download is for Alpha (USA), A-1 version 1 or Beta (USA), B-1.");
            // Chosen with a game's own button: that game's identify says it.
            CHECK(identify_input(kits, disc_eu, 1).check.message == "This is Alpha (Europe), not Beta (USA).");
            // Not readable at all: the recompiler's own words.
            CHECK(identify_input(kits, disc_bad).game < 0 && identify_input(kits, disc_bad).check.message == "Can't read it at all.");
            CHECK(identify_input(kits, disc_a / "identity.txt").check.message.starts_with("That's a file, not a folder."));
            // A download of one game: its own answer, as before.
            const Routed one = identify_input({kit}, top / "notes.txt");
            CHECK(one.game < 0 && one.check.message == check_input(kit, top / "notes.txt").message);
            CHECK(identify_input({kit}, disc).game == 0);
        }

        // Each game is built on its own: its own definition in its identity,
        // its own library in its link, its own work folder.
        const auto id_a = build_identity(a), id_b = build_identity(b);
        CHECK(id_a && id_b && *id_a != *id_b);
        BuildOptions options3;
        options3.native.clear();
        {
            const auto r = build_game(a, disc_a, progress, cancel, options3);
            if (!r) std::printf("build (alpha): %s\n", r.error().c_str());
            CHECK(r.has_value());
        }
        CHECK(fs::is_regular_file(a.game_exe()) && up_to_date(a, *id_a));
        CHECK(!fs::exists(b.game_exe()) && !up_to_date(b, *id_b));
        {
            const auto log = read_file(a.build_log());
            CHECK(log && log->find("../../kit/lib/libalpha.a") != std::string::npos && log->find("../../kit/lib/libshared.a") != std::string::npos);
            CHECK(log && log->find("libbeta.a") == std::string::npos);
        }
        // Beta's disc doesn't build Alpha.
        CHECK(!build_game(a, disc_b, progress, cancel, options3).has_value());
        // A change to one game's definition is that game's alone.
        put(top3 / "kit" / "games" / "beta.txt", beta + "# changed\n");
        CHECK(build_identity(a) == id_a && build_identity(b) != id_b);
        {
            const auto r = build_game(b, disc_b, progress, cancel, options3);
            if (!r) std::printf("build (beta): %s\n", r.error().c_str());
            CHECK(r.has_value());
            const auto c = game_command(b, disc_b);
            CHECK(c && c->args == std::vector<std::string>({"--data", show(disc_b), "--fullscreen"}));
        }
        CHECK(fs::is_regular_file(b.game_exe()) && fs::is_regular_file(a.game_exe()));
        CHECK(tidy_folder(kits).problems.empty());

        {
            const std::string prior = environment("QILIN_SAVE_DIR");
            const auto override_root = top3 / "overridden saves";
            set_env("QILIN_SAVE_DIR", show(override_root).c_str());
            const auto overrides = load_kits(launcher3);
            CHECK(overrides && overrides->size() == 2);
            if (overrides) {
                const auto command = game_command(overrides->back(), disc_b);
                CHECK(command && std::ranges::any_of(command->environment, [&](const auto& entry) {
                    return entry.first == "QILIN_SAVE_DIR" && from_utf8(entry.second) == override_root / "beta";
                }));
            }
            set_env("QILIN_SAVE_DIR", prior.empty() ? nullptr : prior.c_str());
        }
        {
            put(top3 / "kit/game.txt", shared + "old_files=work\\legacy.log\n");
            put(top3 / "kit/games/beta.txt", beta + "crash_captures=captures\\history/\n");
            const auto compatible = load_kits(launcher3, top3 / "portable legacy paths");
            CHECK(compatible && compatible->back().old_files == std::vector<std::string>{"work/legacy.log"});
            CHECK(compatible && compatible->back().crash_captures == "captures/history/");

            put(top3 / "kit/games/beta.txt", "invalid");
            const auto unvalidated = top3 / "unused profile folders";
            CHECK(!load_kits(launcher3, unvalidated) && !fs::exists(unvalidated));
        }

        // The definitions' mistakes are said at start-up.
        const auto broken3 = [&](const std::string& game_txt, const std::string& beta_txt, std::string_view says) {
            put(top3 / "kit" / "game.txt", game_txt);
            put(top3 / "kit" / "games" / "beta.txt", beta_txt);
            const auto k = load_kits(launcher3, top3 / "user");
            check(!k && k.error().find(says) != std::string::npos, "games: " + std::string(says) + ": " + (k ? std::string("loaded") : k.error()), __LINE__);
        };
        broken3(shared + "games=alpha; gamma\n", beta, "kit/games/gamma.txt");
        broken3(shared, "exe=" + exe + "\nbuild=Beta (USA)\n", "kit/games/beta.txt is incomplete");
        broken3(shared, beta + "game=alpha\n", "same game");
        broken3(shared, beta + "game=ALPHA\n", "same game");
        broken3(shared + "games=alpha; ALPHA\n", beta, "more than once");
        broken3(shared + "compiler=../clang\n", beta, "compiler path outside the kit");
        broken3(shared, beta + "ios_settings=-configuration=Release\n", "isn't NAME=value");
        broken3(shared + "title=\n", beta, "needs game and title");
        broken3(shared + "games= ; \n", beta, "empty games list");
        broken3(shared + "games=alpha; ../beta\n", beta, "plain names");
        broken3(shared, beta + "games=x\n", "only kit/game.txt");
        broken3(shared, beta + "ios_settings=NOVALUE\n", "isn't NAME=value");
        broken3(shared, beta + "step.2={qilin} x\n", "kit/games/beta.txt has step.2 without step.1");
        put(top3 / "kit" / "game.txt", shared);
        put(top3 / "kit" / "games" / "beta.txt", beta);
        fs::remove_all(top3, ec);
    }

    // Cache a source, then change one compiler input at a time while the
    // source text and the compiler's version output stay identical.
    {
        CompileJob job;
        job.cwd = kit.work;
        job.gen = "cache-test-gen";
        job.obj = "cache-test-obj";
        job.logs = job.cwd / "cache-test-logs";
        job.cache = top / "test-cache";
        job.compiler = compiler;
        job.include = kit.kit / "include";
        job.target = "cache regression";
        job.jobs = 1;
        const auto source_dir = job.cwd / job.gen;
        fs::create_directories(source_dir);
        put(source_dir / "a.cpp", "// identical\n");
        BuildLog log(job.cwd / "cache-test.log");
        // A failure says which call, why, and what build.log said of the cache.
        const auto cache_log = [&] {
            std::string said;
            if (const auto text = read_file(job.cwd / "cache-test.log"))
                for (std::size_t at = text->find("Not cached"); at != std::string::npos; at = text->find("Not cached", at + 1))
                    said += " [" + text->substr(at, text->find('\r', at) - at) + "]";
            return said;
        };
        const auto compile = [&](int cached, int line) {
            BuildProgress counters;
            const auto result = compile_lifted(job, log, counters, cancel);
            check(result.has_value() && counters.cached == cached,
                  "compile: " + (result ? std::string("built") : result.error()) + ", " + std::to_string(counters.cached.load()) +
                      " from the cache, not " + std::to_string(cached) + cache_log(),
                  line);
        };
        compile(0, __LINE__);
        compile(1, __LINE__);
        {
            // A cache that takes nothing (its drive is full, here a file is in its place): counted, and said where the game is ready.
            const auto usual = job.cache;
            job.cache = job.cwd / "no-cache";
            put(job.cache, "a file, not a folder");
            BuildProgress counters;
            CHECK(compile_lifted(job, log, counters, cancel).has_value() && counters.uncached == 1 && cache_note(kit, counters).contains(show(kit.cache())));
            fs::remove(job.cache);
            job.cache = usual;
            BuildProgress good;
            CHECK(compile_lifted(job, log, good, cancel).has_value() && good.uncached == 0 && cache_note(kit, good).empty());
        }
#if defined(_WIN32)
        // A replaced PE may have exactly the old size, mtime and version string.
        const auto overlay_compiler = job.cwd / "cache-compiler.exe";
        copy_program(compiler, overlay_compiler);
        const auto base_bytes = read_file(overlay_compiler);
        CHECK(base_bytes.has_value());
        if (base_bytes) {
            put(overlay_compiler, *base_bytes + "A");
            CHECK(read_file(overlay_compiler) == *base_bytes + "A");
            const auto compiler_stamp = fs::last_write_time(overlay_compiler);
            const auto original_cache = job.cache;
            job.cache = job.cwd / "replacement-compiler-cache";
            job.compiler = overlay_compiler;
            compile(0, __LINE__);
            compile(1, __LINE__);
            put(overlay_compiler, *base_bytes + "B");
            CHECK(read_file(overlay_compiler) == *base_bytes + "B");
            fs::last_write_time(overlay_compiler, compiler_stamp);
            compile(0, __LINE__);
            compile(1, __LINE__);
            job.compiler = compiler;
            job.cache = original_cache;
        }
#endif
        // (The object, whatever its key begins with: earlier.txt is there too, and comes first for some keys.)
        fs::path record;
        for (const auto& entry : fs::directory_iterator(job.cache))
            if (entry.path().extension() == ".o") record = entry.path();
        std::printf("the cached object: %s\n", record.filename().string().c_str());
        const auto good_record = read_file(record);
        CHECK(good_record && !good_record->empty());
        if (good_record && !good_record->empty()) {
            auto corrupt = *good_record;
            corrupt.back() ^= 1;
            put(record, corrupt);
            CHECK(read_file(record) == corrupt);
            compile(0, __LINE__);
            check(read_file(record) == *good_record, "the damaged record is written again" + cache_log(), __LINE__);
            compile(1, __LINE__);

            corrupt = *good_record;
            corrupt.pop_back();
            put(record, corrupt);
            CHECK(read_file(record) == corrupt);
            compile(0, __LINE__);
            check(read_file(record) == *good_record, "the shortened record is written again" + cache_log(), __LINE__);
        }
        for (const auto& cached_object : fs::directory_iterator(job.cache)) put(cached_object.path(), "");
        compile(0, __LINE__);
        compile(1, __LINE__);
        const fs::path preserved = job.cache / "user-notes.txt";
        const fs::path abandoned = job.cache / "old.o.1-0.tmp";
        put(preserved, "keep");
        put(abandoned, "partial");
        const auto yesterday = fs::file_time_type::clock::now() - std::chrono::hours(48);
        fs::last_write_time(preserved, yesterday);
        fs::last_write_time(abandoned, yesterday);
        trim_cache(job.cache, UINT64_MAX);
        CHECK(fs::is_regular_file(preserved) && !fs::exists(abandoned));
        const auto large = job.cache / "large.o";
        const auto good_size = fs::file_size(record);
        put(large, std::string(static_cast<std::size_t>(good_size + 1), 'x'));
        trim_cache(job.cache, good_size);
        CHECK(!fs::exists(large));
        CHECK(std::any_of(fs::directory_iterator(job.cache), fs::directory_iterator(), [](const auto& entry) {
            return entry.path().extension() == ".o";
        }));
        const auto original_logs = job.logs;
        job.logs = job.cwd / "never-start-log-directory";
        const std::atomic<bool> cancelled(true);
        BuildProgress cancelled_progress;
        CHECK(!compile_lifted(job, log, cancelled_progress, cancelled) && !fs::exists(job.logs));
        job.logs = original_logs;
#if defined(_WIN32)
        // Another program holding the previous object for a moment (an
        // antivirus reading a file just written) only delays the build: the
        // cached object is put in its place, or it is removed and compiled again.
        const auto hold_briefly = [&](const fs::path& file) {
            const HANDLE held = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            CHECK(held != INVALID_HANDLE_VALUE);
            return std::thread([held] {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
            });
        };
        {
            auto release = hold_briefly(job.cwd / job.obj / "a.o");
            compile(1, __LINE__);
            release.join();
            job.use_cache = false;
            release = hold_briefly(job.cwd / job.obj / "a.o");
            compile(0, __LINE__);
            release.join();
            job.use_cache = true;
        }
#endif
        job.environment = {{"QILIN_STUB_EMPTY_COMPILE", "1"}};
#if defined(_WIN32)
        const auto stale = job.cwd / job.obj / "a.o";
        const HANDLE locked = CreateFileW(stale.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(locked != INVALID_HANDLE_VALUE);
        if (locked != INVALID_HANDLE_VALUE) {
            BuildProgress locked_progress;
            const auto blocked = compile_lifted(job, log, locked_progress, cancel);
            CHECK(!blocked && blocked.error().find("can't remove the previous object") != std::string::npos);
            CloseHandle(locked);
        }
#endif
        BuildProgress empty_progress;
        const auto empty = compile_lifted(job, log, empty_progress, cancel);
        CHECK(!empty && empty.error().find("the compiler produced no object") != std::string::npos);
        {
            // What the compiler said goes to the player: the window, a frontend and the terminal.
            job.environment = {{"QILIN_STUB_COMPILE_ERROR", "1"}};
            BuildProgress wrong_progress;
            const auto wrong = compile_lifted(job, log, wrong_progress, cancel);
            CHECK(!wrong && wrong_progress.cause == "gen/a.cpp:3:5: error: use of undeclared identifier 'x'\n    3 | x;\n1 error generated.");
            const std::string report = wrong ? std::string() : failure_report(kit, wrong.error(), wrong_progress);
            CHECK(report.starts_with("gen/a.cpp:3:5: error:") && report.substr(report.rfind('\n') + 1).find("It said: gen/a.cpp:3:5: error:") != std::string::npos);
        }
        {
            // Compilers that run out of memory side by side are run again one
            // at a time; one that does so alone fails the build, and says why.
            const auto forget = [&] {
                for (const auto& entry : fs::directory_iterator(job.cwd / job.obj))
                    if (entry.path().extension() == ".asked") fs::remove(entry.path());
            };
            const unsigned jobs = job.jobs;
            const bool use_cache = job.use_cache;
            job.use_cache = false;
            job.environment = {{"QILIN_STUB_OUT_OF_MEMORY", "1"}};
            put(source_dir / "memory.cpp", "// a second file\n");
            job.jobs = 2;
            BuildProgress starved_progress;
            const auto again = compile_lifted(job, log, starved_progress, cancel);
            CHECK(again && again->size() == 2 && starved_progress.done == 2);
            forget();
            job.jobs = 1;
            BuildProgress alone_progress;
            const auto alone = compile_lifted(job, log, alone_progress, cancel);
            CHECK(!alone && alone.error().find("ran out of memory") != std::string::npos);
            forget();
            fs::remove(source_dir / "memory.cpp");
            job.jobs = jobs;
            job.use_cache = use_cache;
        }
        {
            // zig's second copy of each object: in a cache of the compile's own, and gone with it.
            const fs::path before = job.compiler;
            const bool use_cache = job.use_cache;
            job.compiler = job.cwd / "zig-test" / ("zig" + suffix);
            fs::create_directories(job.compiler.parent_path());
            copy_program(compiler, job.compiler);
            job.use_cache = false;
            job.environment = {{"QILIN_STUB_ZIG", "1"}};
            compile(0, __LINE__);
            const auto where = read_file(job.cwd / job.obj / "a.o.zig");
            CHECK(where && from_utf8(*where).parent_path() == job.cwd / job.obj && !fs::exists(from_utf8(*where)));
            fs::remove(job.cwd / job.obj / "a.o.zig", ec);
            job.compiler = before;
            job.use_cache = use_cache;
        }
        job.environment.clear();
        job.memory_mb = UINT64_C(1) << 44;
        job.jobs = 0;
        fs::rename(source_dir / "a.cpp", source_dir / "b.cpp");
        compile(0, __LINE__);
        job.compiler_args = {"c++"};
        compile(0, __LINE__);
        job.environment = {{"QILIN_CACHE_TEST", "changed"}};
        compile(0, __LINE__);
        compile(1, __LINE__);
        const fs::path old_include = job.include;
        job.include = job.cwd / "plain-file-instead-of-include";
        put(job.include, "not a directory");
        BuildProgress listing_progress;
        const auto bad_headers = compile_lifted(job, log, listing_progress, cancel);
        CHECK(!bad_headers && bad_headers.error().find("Can't list") != std::string::npos);
        job.include = old_include;
        {
            // An object an earlier launcher kept, under the key it gave it: taken over, and then known by today's.
            const auto key_of = [&](const std::string& header_digest) {
                std::string key = "object-cache-v5";
                const auto part = [&](std::string_view value) { key += std::to_string(value.size()) + ":" + std::string(value); };
                part(job.target), part(show(job.compiler)), part(file_hash(job.compiler)), part("1"), part("c++"), part("0"), part("1"), part("QILIN_CACHE_TEST"), part("changed");
                Command version = tool(job.compiler, {"c++", "--version"}, job.cwd, job.cwd / "version.txt");
                version.environment = job.environment;
                CHECK(run(version) == 0ul);
                part(read_file(version.out).value_or("")), part("include/stub.hpp"), part(header_digest);
                const auto time = fs::last_write_time(job.compiler).time_since_epoch().count();
                std::string listing = "compiler|" + std::to_string(fs::file_size(job.compiler)) + "|" + std::to_string(static_cast<long long>(time)) + "\n";
                if (!job.toolchain.empty()) {  // (one of a single file)
                    const fs::path only = job.toolchain / "include" / "vector";
                    listing += "include/vector|" + std::to_string(fs::file_size(only)) + "|" +
                               std::to_string(static_cast<long long>(fs::last_write_time(only).time_since_epoch().count())) + "\n";
                }
                part("toolchain"), part(sha256_hex(listing));
                const std::string source = job.gen + "/b.cpp";
                return sha256_hex(sha256_hex(key) + std::to_string(source.size()) + ":" + source + file_hash(source_dir / "b.cpp"));
            };
            const auto usual = job.cache;
            job.cache = top / "earlier-cache";
            const auto keep_as = [&](const std::string& key) {
                fs::remove_all(job.cache);
                fs::create_directories(job.cache);
                const std::string object = "an earlier launcher's object";
                put(job.cache / (key + ".o"), sha256_hex(key + object) + object);
            };
            keep_as(key_of(file_hash(job.include / "stub.hpp")));
            compile(1, __LINE__);
            CHECK(read_file(job.cwd / job.obj / "b.o") == std::string("an earlier launcher's object"));
            CHECK(std::ranges::count_if(fs::directory_iterator(job.cache), fs::directory_iterator(), [](const auto& entry) { return entry.path().extension() == ".o"; }) == 2);
            compile(1, __LINE__);
            keep_as(key_of(std::string(64, '0')));  // (made with another header)
            compile(0, __LINE__);
            // Once, while this launcher's first build lasts, and with the toolchain that one began with: they knew it by sizes and dates.
            const std::string header_digest = file_hash(job.include / "stub.hpp");
            const fs::path tools = top / "earlier-toolchain", patched = tools / "include" / "vector";
            fs::create_directories(tools / "include");
            put(patched, "// one\n");
            job.toolchain = tools;
            const auto patch = [&](const std::string& text) {
                const auto time = fs::last_write_time(patched);
                put(patched, text);
                fs::last_write_time(patched, time);
            };
            keep_as(key_of(header_digest));
            compile(1, __LINE__);
            patch("// two\n");
            compile(0, __LINE__);
            CHECK(read_file(job.cwd / job.obj / "b.o") != std::string("an earlier launcher's object"));
            keep_as(key_of(header_digest));
            {
                // (Stopped before it was whole: this build began, and another toolchain is there now.)
                put(source_dir / "broken.cpp", "broken\n");
                set_env("QILIN_STUB_COMPILE_ERROR", "1");
                BuildProgress counters;
                CHECK(!compile_lifted(job, log, counters, cancel) && counters.cached == 1);
                set_env("QILIN_STUB_COMPILE_ERROR", nullptr);
                fs::remove(source_dir / "broken.cpp");
                compile(1, __LINE__);
                fs::remove(job.cache / "earlier.txt");
                put(source_dir / "broken.cpp", "broken\n");
                set_env("QILIN_STUB_COMPILE_ERROR", "1");
                BuildProgress again;
                CHECK(!compile_lifted(job, log, again, cancel));
                set_env("QILIN_STUB_COMPILE_ERROR", nullptr);
                fs::remove(source_dir / "broken.cpp");
                patch("// 333\n");
                compile(0, __LINE__);
            }
            job.toolchain.clear();
            job.cache = usual;
        }
        // (The kit's own toolchain from here on: what Apple's reads isn't known, and every header counts.)
        const fs::path own_tools = top / "own-toolchain";
        fs::create_directories(own_tools / "include");
        put(own_tools / "include" / "vector", "// Nothing of \"rt/one.hpp\"; the #include check, #include_next Somebody's limits.h\n"
                                              "#if defined(__has_include) && __has_include(<later.hpp>)\n#include <later.hpp>\n#endif\n#include_next <Shared.hpp>\n");
        job.toolchain = own_tools;
        compile(0, __LINE__);
        // A file beside the source that it doesn't include is none of its own; one it does, by whatever way, is.
        const auto generated_include = source_dir / "table.inc";
        put(generated_include, "// first table");
        compile(1, __LINE__);
        put(source_dir / "b.cpp", "#include \"table.inc\"\n");
        compile(0, __LINE__);
        compile(1, __LINE__);
        put(generated_include, "// patched table");
        compile(0, __LINE__);
        compile(1, __LINE__);
        {
            const fs::path include = job.cwd / "cache-test-include", kept = job.include;
            fs::create_directories(include / "rt" / "deep");
            job.include = include;
            put(include / "rt" / "one.hpp", "#pragma once\n#include \"deep/Two.hpp\"\n");
            put(include / "rt" / "deep" / "two.hpp", "int two;\n");
            put(include / "rt" / "other.hpp", "int other;\n");
            const auto changes = [&](const fs::path& file, int cached, int line) {
                put(file, read_file(file).value_or("") + "// changed\n");
                compile(cached, line);
                compile(1, line);
            };
            compile(1, __LINE__);  // (the kit's headers, none of which it reads)
            put(source_dir / "b.cpp", "#if 0\n #  include \\\r\n <rt/one.hpp> // one\n#endif\n");
            compile(0, __LINE__);
            compile(1, __LINE__);
            changes(include / "rt" / "other.hpp", 1, __LINE__);
            changes(generated_include, 1, __LINE__);
            changes(include / "rt" / "one.hpp", 0, __LINE__);
            changes(include / "rt" / "deep" / "two.hpp", 0, __LINE__);
            // One of a name included that wasn't there, or is there twice: the compiler may take it.
            put(source_dir / "two.hpp", "int nearer;\n");
            compile(0, __LINE__);
            changes(source_dir / "two.hpp", 0, __LINE__);
            put(include / "rt" / "one.hpp.gch", "a compiled header");
            compile(0, __LINE__);
            // Another source included, and a header that can't be told from the text: each counts, or all.
            put(source_dir / "b.cpp", "#include \"a_part.cpp\"\n");
            put(source_dir / "a_part.cpp", "int part;\n");
            {
                BuildProgress counters;
                CHECK(compile_lifted(job, log, counters, cancel).has_value() && counters.cached == 0);
                put(source_dir / "a_part.cpp", "int part = 1;\n");
                BuildProgress part;
                CHECK(compile_lifted(job, log, part, cancel).has_value() && part.cached == 0 && part.total == 2);
            }
            fs::remove(source_dir / "a_part.cpp");
            put(source_dir / "b.cpp", "#define ANY <rt/one.hpp>\n#include ANY\n");
            compile(0, __LINE__);
            changes(include / "rt" / "other.hpp", 0, __LINE__);
            changes(generated_include, 0, __LINE__);
            // A flag that reads a file of its own: all of them.
            put(source_dir / "b.cpp", "int plain;\n");
            compile(0, __LINE__);
            changes(include / "rt" / "other.hpp", 1, __LINE__);
            const auto flags = job.cxxflags;
            job.cxxflags = {"-include", "rt/other.hpp"};
            compile(0, __LINE__);
            changes(include / "rt" / "other.hpp", 0, __LINE__);
            job.cxxflags = flags;
            // A header of the toolchain's that includes, or asks for, a name the kit has or gets: the kit's comes first.
            put(source_dir / "b.cpp", "#include <vector>\n");
            compile(0, __LINE__);
            compile(1, __LINE__);
            changes(include / "rt" / "other.hpp", 1, __LINE__);
            put(include / "shared.hpp", "int shared;\n");
            compile(0, __LINE__);
            changes(include / "shared.hpp", 0, __LINE__);
            put(source_dir / "later.hpp", "int later;\n");
            compile(0, __LINE__);
            changes(source_dir / "later.hpp", 0, __LINE__);
            fs::remove(source_dir / "later.hpp");
            fs::remove(include / "shared.hpp");
            // A name that means another file, and a .cpp reached by a macro: nothing is left out.
            put(source_dir / "b.cpp", "#pragma include_alias(\"alias.hpp\", \"rt/other.hpp\")\n#include \"alias.hpp\"\n");
            compile(0, __LINE__);
            changes(include / "rt" / "other.hpp", 0, __LINE__);
            put(source_dir / "b.cpp", "#define ANY \"rt/part.cpp\"\n#include ANY\n");
            put(include / "rt" / "part.cpp", "int part;\n");
            compile(0, __LINE__);
            changes(include / "rt" / "part.cpp", 0, __LINE__);
            fs::remove(include / "rt" / "part.cpp");
            // Headers beyond gen and the kit's folder: beside gen, by a macro, and in another folder of the flags', with what they include.
            const fs::path outside = job.cwd / "cache-test-outside";
            fs::create_directories(outside / "sub");
            put(job.cwd / "cache-test-out.hpp", "#include \"cache-test-outside/deeper.hpp\"\n");
            put(outside / "deeper.hpp", "int deeper;\n");
            put(source_dir / "b.cpp", "#include \"../cache-test-out.hpp\"\n");
            compile(0, __LINE__);
            changes(job.cwd / "cache-test-out.hpp", 0, __LINE__);
            changes(outside / "deeper.hpp", 0, __LINE__);
            put(source_dir / "b.cpp", "#define TEXT(x) #x\n#define OUT TEXT(../cache-test-out.hpp)\n#include OUT\n");
            compile(0, __LINE__);
            changes(job.cwd / "cache-test-out.hpp", 0, __LINE__);
            changes(outside / "deeper.hpp", 0, __LINE__);
            put(source_dir / "b.cpp", "#include \"sub/sound.hpp\"\n");
            put(outside / "sub" / "sound.hpp", "int sound;\n");
            compile(0, __LINE__);
            changes(outside / "sub" / "sound.hpp", 1, __LINE__);
            for (const std::vector<std::string>& more : {std::vector<std::string>{"-Icache-test-outside"}, {"-isystem", "cache-test-outside"}, {"@cache-test-flags.txt"}}) {
                put(job.cwd / "cache-test-flags.txt", "-O2 -I cache-test-outside\n");
                job.cxxflags = more;
                compile(0, __LINE__);
                changes(outside / "sub" / "sound.hpp", 0, __LINE__);
                changes(outside / "deeper.hpp", 1, __LINE__);
            }
            job.cxxflags = flags;
            fs::remove_all(outside);
            put(source_dir / "b.cpp", "int plain;\n");
            job.include = kept;
            fs::remove(source_dir / "two.hpp");
        }
        using Names = std::set<std::string>;
        CHECK(included_names("#include <bit>\n#include \"qilin/rt/CPU.hpp\"\n") == (Names{"bit", "qilin/rt/CPU.hpp"}));
        CHECK(included_names("# /* */ include \"a.h\"\n%:include <b.h>\n#inc\\\nlude \"c.h\"\n") == (Names{"a.h", "b.h", "c.h"}));
        CHECK(included_names("what it includes; kInclude = 1; include the rest\nimported = embedded;\n") == Names{});
        CHECK(included_names("#include_next <a.h>\n#if __has_include(<b.h>) || __has_include_next(\"c\\d.h\")\n#pragma push_macro(\"max\")\n") == (Names{"a.h", "b.h", "c/d.h"}));
        CHECK(included_names("#ifdef __has_include\n#endif\n#if defined(__has_include)\n#endif\n") == Names{});
        // (The toolchain's headers write of includes; a source that does so has every header counted.)
        for (const char* words : {"/* The system's limits.h may #include_next GCC's. */\n", "#error \"the __has_include check\"\n", "#endif // __has_include_next\n"})
            CHECK(!included_names(words) && included_names(words, true) == Names{});
        for (const char* unknown : {"#include HEADER\n", "/* one */ #include HEADER // two\n", "#include_alias\n", "asm(\".incbin \\\"a.bin\\\"\");\n"})
            check(!included_names(unknown, true), std::string("told from the library's text: ") + unknown, __LINE__);
        for (const char* unknown : {"#include HEADER\n", "#include /* */ \"a.h\"\n", "#/**/include\n", "#if __has_include(HEADER)\n", "#include_next HEADER\n", "#define ASK __has_include\n", "#pragma include_alias(\"a.h\", \"b.h\")\n",
                                    "_Pragma(\"include_alias(<a.h>, <b.h>)\")\n", "#pragma clang  module import a\n", "#pragma GCC pch_preprocess \"a.gch\"\n", "#include \"a\n",
                                    "#embed \"data.bin\"\n", "#import \"a.h\"\n", "import <a.h>;\n", "asm(\".incbin \\\"a.bin\\\"\");\n", "?\?=include \"a.h\"\n",
                                    "#if __has_embed(\"a\")\n", "#include \"CPU~1.HPP\"\n", "#include \"cpu.hpp.\"\n", "#inc\\\rlude \"a.h\"\n", "#include \"folder/\"\n"})
            check(!included_names(unknown), std::string("told from the text: ") + unknown, __LINE__);
        // A toolchain whose files change (a patched header), its --version the same.
        const fs::path toolchain = top / "cache-test-toolchain";
        fs::create_directories(toolchain / "include" / "c++");
        put(toolchain / "include" / "c++" / "vector", "// one\n");
        job.toolchain = toolchain;
        compile(0, __LINE__);
        compile(1, __LINE__);
        put(toolchain / "include" / "c++" / "vector", "// one, patched\n");
        compile(0, __LINE__);
        compile(1, __LINE__);
        // The same toolchain unpacked by another program, with other dates: the same objects.
        for (const auto& file : fs::recursive_directory_iterator(toolchain))
            if (file.is_regular_file()) fs::last_write_time(file.path(), fs::last_write_time(file.path()) - std::chrono::hours(3));
        compile(1, __LINE__);
        // Remembered once nothing in it is new, and then not believed for a file patched in place, its size and date kept.
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        compile(1, __LINE__);
        CHECK(fs::is_regular_file(job.cache / "toolchain.txt"));
        compile(1, __LINE__);
        const auto patched_time = fs::last_write_time(toolchain / "include" / "c++" / "vector");
        put(toolchain / "include" / "c++" / "vector", "// one, PATCHED\n");
        fs::last_write_time(toolchain / "include" / "c++" / "vector", patched_time);
        compile(0, __LINE__);
        compile(1, __LINE__);
        fs::rename(toolchain / "include" / "c++" / "vector", toolchain / "include" / "c++" / "deque");
        compile(0, __LINE__);
        // The download moved, its compiler saying where it lies: the same objects. One told to read a file elsewhere: others.
        fs::create_directories(toolchain / "bin");
        copy_program(compiler, toolchain / "bin" / compiler.filename());
        job.compiler = toolchain / "bin" / compiler.filename();
        set_env("QILIN_STUB_SAYS_PLACE", "1");
        compile(0, __LINE__);
        const fs::path moved = top / "cache test toolchain, moved";
        fs::rename(toolchain, moved);
        job.toolchain = moved;
        job.compiler = moved / "bin" / compiler.filename();
        compile(1, __LINE__);
        set_env("QILIN_STUB_SAYS_PLACE", "a player's own.cfg");
        compile(0, __LINE__);
        set_env("QILIN_STUB_SAYS_PLACE", nullptr);
        job.compiler = compiler;
    }

    // Invalid releases and cancelled updates stop before touching staging.
    {
        Release release;
        release.asset_name = "../outside.zip";
        UpdateProgress download;
        download.received = 100;
        download.total = 120;
        download.unpacking = true;
        const auto invalid_name = install_update(kit, release, download, cancel);
        CHECK(!invalid_name && invalid_name.error().find("invalid download name") != std::string::npos);
        CHECK(download.received == 0 && download.total == 0 && !download.unpacking);
        release.asset_name = "fixture.zip";
        release.asset_size = 0.5;
        const auto invalid_size = install_update(kit, release, download, cancel);
        CHECK(!invalid_size && invalid_size.error().find("invalid download size") != std::string::npos);
        release.asset_size = 0;
        const std::atomic<bool> stopped{true};
        const auto cancelled = install_update(kit, release, download, stopped);
        CHECK(!cancelled && cancelled.error().find("stopped") != std::string::npos);
        // A drive without room for it: said before anything is downloaded, and nothing made beside the folder.
        release.asset_size = 1125899906842624.0;  // 1 PiB
        const auto no_room = install_update(kit, release, download, cancel);
        CHECK(!no_room && no_room.error().find("free on " + disk_of(kit.top.parent_path()) + ", and it has ") != std::string::npos && no_room.error().ends_with("Nothing was changed."));
        bool staged = false;
        for (const auto& entry : fs::directory_iterator(kit.top.parent_path(), ec))
            staged = staged || show(entry.path().filename()).starts_with(show(kit.top.filename()) + ".qilin-update-");
        CHECK(!staged);
    }

    // The real recompiler's identify (the contract every project's qilin
    // keeps: ADOPTING.md) on a Unicode path: not the supported build, or not
    // readable at all, said as JSON.
    {
        const fs::path boot = top / fs::path(u8"\u4fdd\u5b58.bin");
        put(boot, std::string("\x09\x00", 2));
        Command c = tool(qilin, {"identify", show(boot), "--json"}, top, top / fs::path(u8"\u4fdd\u5b58.json"));
        c.err = top / "qilin-errors.txt";
        const auto code = run(c);
        CHECK(code && (*code == 2 || *code == 3));
        const auto text = read_file(c.out);
        CHECK(text && text->find("\"ok\": false") != std::string::npos && text->find("\"message\": \"") != std::string::npos);
    }

    CHECK(read_file(kit.user / "fixturegame.ini") == std::string("msaa = 4\n"));
    CHECK(read_file(kit.user / "memory_card_a1.bin") == std::string("saved progress"));

    {
        const auto current = build_identity(kit);
        CHECK(current.has_value());
        const fs::path output = kit.game_exe();
        const auto saved = output.parent_path() / "saved-build-for-empty-link-test";
        fs::copy_file(output, saved, fs::copy_options::overwrite_existing);
        put(output, "");
        CHECK(!up_to_date(kit, current.value_or("")));
        fs::copy_file(saved, output, fs::copy_options::overwrite_existing);
        BuildProgress counters;
        BuildOptions opts;
        opts.jobs = 1;
        opts.check_input = false;
        opts.need_bytes = 0;  // the stub tests the link result, independent of host disk space
        set_env("QILIN_STUB_EMPTY_LINK", "1");
        const auto empty_link = build_game(kit, disc, counters, cancel, opts);
        set_env("QILIN_STUB_EMPTY_LINK", nullptr);
        CHECK(!empty_link && empty_link.error().find("its program is gone again") != std::string::npos);
        // A compile that fails because the drive filled up says so, not only "failed (exit code 1)".
        fs::remove_all(kit.cache(), ec);
        set_env("QILIN_STUB_DISK_FULL", "1");
        const auto disk_full = build_game(kit, disc, counters, cancel, opts);
        set_env("QILIN_STUB_DISK_FULL", nullptr);
        CHECK(!disk_full && disk_full.error().find("failed (exit code 1). The disk is full: ") != std::string::npos &&
              disk_full.error().find("Free some space there") != std::string::npos);
        CHECK(fs::file_size(output) == fs::file_size(saved));
        fs::remove(saved, ec);
    }

    {
        const auto changed_input = top / "another supported disc.cue";
        const auto previous = file_hash(kit.game_exe());
        const auto previous_record = read_file(kit.work / "built-with.txt");
        set_env("QILIN_STUB_MUTATE_LIFT_INPUT", "1");
        const auto changed = build_game(kit, changed_input, progress, cancel, options);
        set_env("QILIN_STUB_MUTATE_LIFT_INPUT", nullptr);
        CHECK(!changed && changed.error().find("input changed during the build") != std::string::npos);
        CHECK(file_hash(kit.game_exe()) == previous && read_file(kit.work / "built-with.txt") == previous_record);
    }

    {
        Kit gdi_kit = kit;
        gdi_kit.work = top / "gdi-work";
        const auto gdi = top / "set" / "disc.GDI";
        fs::create_directory(gdi.parent_path());
        put(gdi, "1\n1 0 4 2352 ../" + show(track.filename()) + " 0\n");
        auto gdi_options = options;
        gdi_options.check_input = false;
        CHECK(build_game(gdi_kit, gdi, progress, cancel, gdi_options).has_value());
        const auto gdi_identity = build_identity(gdi_kit);
        CHECK(gdi_identity && up_to_date(gdi_kit, *gdi_identity, gdi));
        const auto write_time = fs::last_write_time(track);
        const auto contents = read_file(track);
        CHECK(contents.has_value());
        if (contents) {
            put(track, " GDI track changed", true);
            CHECK(gdi_identity && !up_to_date(gdi_kit, *gdi_identity, gdi));
            put(track, *contents);
            fs::last_write_time(track, write_time);
        }
    }

    // The object cache in a data folder whose files' paths pass Windows' 260
    // characters (long paths off, as by default): written, renamed and
    // trimmed all the same.
    {
        fs::path deep = scratch / "long cache";
        while (deep.native().size() < 230) deep /= "a rather long folder name";
        const fs::path cache = long_path(deep);
        std::error_code err;
        fs::create_directories(cache, err);
        CHECK(!err);
        const std::string key(64, 'c');
        const fs::path cached = cache / (key + ".o");
        fs::path temporary = cached;
        temporary += ".12345.tmp";
        CHECK(deep.native().size() + key.size() + 13 > 260);
        const fs::path report_path = deep / (key + ".txt");
        CHECK(write_file(report_path, "first line\nlast line\n").has_value());
        CHECK(read_file(report_path) == "first line\nlast line\n");
        CHECK(tail(report_path, 1) == "last line" && sha256_file(report_path).has_value());
        fs::remove(long_path(report_path), err);
        put(temporary, "object");
        CHECK(fs::exists(temporary, err));
        fs::rename(temporary, cached, err);
        CHECK(!err && fs::is_regular_file(cached, err));
        trim_cache(deep, 0);  // keep nothing: the long-named object goes
        CHECK(!fs::exists(cached, err));
        fs::remove_all(long_path(scratch / "long cache"), err);
    }

    // Disc images unpacked by Dolphin's DolphinTool (disc_image.hpp), the stub
    // standing in for it with a synthetic disc.
    {
        Kit ik = kit;
        ik.disc_images = {"wbfs", "iso"};
        const fs::path dolphin = top / "dolphin folder";
        fs::create_directories(dolphin);
#if defined(_WIN32)
        const fs::path tool_path = dolphin / "DolphinTool.exe", program = dolphin / "Dolphin.exe";
#else
        const fs::path tool_path = dolphin / "dolphin-tool", program = dolphin / "dolphin-emu";
#endif
        copy_program(stub, tool_path);
        put(program, "not run");
        const fs::path image = top / fs::path(u8"Wii é game.WBFS");
        put(image, "wiiimage first");
        CHECK(is_disc_image(ik, image) && !is_disc_image(kit, image) && !is_disc_image(ik, disc));
        // Dolphin shown by its tool, its program beside it, or their folder.
        // Never downloaded here: the fetch is tested apart, below.
        set_env("QILIN_DOLPHIN_FETCH", "0");
        CHECK(dolphin_at(tool_path) && dolphin_at(tool_path)->exe == tool_path);
        CHECK(dolphin_at(program) && dolphin_at(program)->exe == tool_path);
        CHECK(dolphin_at(dolphin) && dolphin_at(dolphin)->exe == tool_path);
        CHECK(!dolphin_at(image));
        set_env("QILIN_DOLPHIN_TOOL", nullptr);
        // Shown once: remembered.
        const Prepared shown = prepare_input(ik, dolphin);
        CHECK(shown.ok && shown.input.empty() && shown.message.starts_with("Found Dolphin"));
        // The folder Dolphin extracted the whole disc into (its partitions): DATA is the game.
        {
            const fs::path parts = top / "partitions";
            fs::create_directories(parts / "DATA" / "sys");
            fs::create_directories(parts / "UPDATE" / "sys");
            put(parts / "DATA" / "sys" / "main.dol", "dol");
            const Prepared data = prepare_input(ik, parts);
            CHECK(data.ok && data.input == parts / "DATA" && !data.unpacked);
            fs::create_directories(parts / "sys");
            put(parts / "sys" / "main.dol", "dol");  // a sys of its own: taken as it is
            CHECK(prepare_input(ik, parts).input == parts);
            fs::remove_all(parts, ec);
        }
        const auto found = find_dolphin_tool(ik);
        CHECK(found && found->exe == tool_path);
        // Unpacked into discs/<disc ID>, whole, nothing left half-done.
        const Prepared first = prepare_input(ik, image);
        if (!first.ok) std::printf("%s\n", first.message.c_str());
        CHECK(first.ok && first.unpacked && first.input.parent_path() == ik.discs() && show(first.input.filename()).starts_with("FXTE01-"));
        CHECK(check_unpacked(first.input).has_value());
        put(first.input / "files" / "a.bin", "four");
        put(first.input / "files" / "d" / "b.bin", "four");
        const auto wrong_sizes = check_unpacked(first.input);
        CHECK(!wrong_sizes && wrong_sizes.error().find("file sizes do not match") != std::string::npos);
        put(first.input / "files" / "a.bin", "abc");
        put(first.input / "files" / "d" / "b.bin", "bbbbb");
        CHECK(check_unpacked(first.input).has_value());
        // A file manager's own files in it (opening the folder leaves them) aren't the disc's: still whole.
        put(first.input / "files" / ".DS_Store", "finder");
        put(first.input / "files" / "d" / "._b.bin", "apple double");
        put(first.input / "files" / "Thumbs.db", "explorer");
        put(first.input / "files" / "d" / "desktop.ini", "explorer");
        CHECK(check_unpacked(first.input).has_value());
        for (const auto* junk : {".DS_Store", "Thumbs.db", "d/._b.bin", "d/desktop.ini"}) fs::remove(first.input / "files" / junk, ec);
        CHECK(!fs::exists(ik.discs() / ".unpacking", ec));
        // The same image again: its folder as it is, not unpacked again.
        put(first.input / "kept.txt", "kept");
        const Prepared again = prepare_input(ik, image);
        CHECK(again.ok && again.input == first.input && fs::exists(first.input / "kept.txt", ec));
        // Reuse the completed extraction even when DolphinTool is gone.
        const fs::path moved_tool = tool_path.parent_path() / "missing-tool";
        fs::rename(tool_path, moved_tool);
        const Prepared no_tool = prepare_input(ik, image);
        CHECK(no_tool.ok && no_tool.input == first.input);
        fs::rename(moved_tool, tool_path);

        // A kit extractor has its own output format. It must not reuse Dolphin's files.
        auto other_backend = ik;
        other_backend.extract_disc_images = true;
        other_backend.input_extensions = {"wbfs"};
        const Prepared wrong_backend = prepare_input(other_backend, image);
        CHECK(!wrong_backend.ok && wrong_backend.input.empty());

        // A cached folder with the wrong disc ID must not be reused: unpacked
        // again in its place.
        put(first.input / "sys" / "boot.bin", "OTHER1 synthetic");
        const Prepared repaired = prepare_input(ik, image);
        CHECK(repaired.ok && repaired.input == first.input && show(repaired.input.filename()).starts_with("FXTE01-"));
        CHECK(!fs::exists(first.input / "kept.txt", ec) && read_file(first.input / "sys" / "boot.bin").value_or("").starts_with("FXTE01"));
        // Another image of the same disc has its own folder, which stays...
        const fs::path second_image = top / "second copy.wbfs";
        put(second_image, "wiiimage second");
        const Prepared second = prepare_input(ik, second_image);
        CHECK(second.ok && second.input != first.input && fs::exists(first.input, ec));
        // ...while a changed image is unpacked again, and its earlier folder goes.
        const auto image_time = fs::last_write_time(image);
        put(image, "wiiimage other");
        fs::last_write_time(image, image_time);
        const Prepared changed = prepare_input(ik, image);
        CHECK(changed.ok && changed.input != first.input && !fs::exists(first.input, ec) &&
              !fs::exists(ik.discs() / (show(first.input.filename()) + ".source.txt"), ec) && fs::exists(second.input, ec));
        const fs::path mutating_image = top / "mutating.iso";
        put(mutating_image, "wiiimage mutate");
        const Prepared mutated = prepare_input(ik, mutating_image);
        CHECK(!mutated.ok && mutated.input.empty() && mutated.message.find("changed while it was being unpacked") != std::string::npos);
        // Dolphin leaving a file out yet exiting 0, and Dolphin failing: said, nothing left behind.
        const fs::path short_image = top / "short.iso";
        put(short_image, "short");
        const Prepared incomplete = prepare_input(ik, short_image);
        CHECK(!incomplete.ok && incomplete.input.empty() && incomplete.message.starts_with("Your Dolphin's DolphinTool didn't unpack short.iso correctly (it has 1 of the disc's 2 files") &&
              incomplete.message.find("Extract Entire Disc") != std::string::npos);
        CHECK(!fs::exists(ik.discs() / ".unpacking", ec) && fs::exists(changed.input / "sys" / "main.dol", ec));
        const fs::path bad_image = top / "bad.wbfs";
        put(bad_image, "not a disc");
        const Prepared failed = prepare_input(ik, bad_image);
        CHECK(!failed.ok && failed.message.starts_with("Dolphin couldn't unpack bad.wbfs."));
        // No room for it on either drive (the data folder's, the image's): said before Dolphin runs.
        set_env("QILIN_FREE_SPACE_MB", "1");
        const Prepared no_room = prepare_input(ik, short_image);
        // The same where the place beside the image can't be used at all: the room is what is said.
        const fs::path walled = top / "walled";
        fs::create_directories(walled, ec);
        put(walled / "short.iso", "short");
        put(walled / "QilinRecomp discs", "a file, not a folder");
        const Prepared one_place = prepare_input(ik, walled / "short.iso");
        CHECK(!one_place.ok && one_place.message.starts_with("Unpacking short.iso needs about 0.3 GB free on ") &&
              one_place.message.find(" or ") == std::string::npos);
        set_env("QILIN_FREE_SPACE_MB", nullptr);
        CHECK(!no_room.ok && no_room.message.starts_with("Unpacking short.iso needs about 0.3 GB free on "));
        // No room is nothing to choose another disc for (RecompLauncher's setup asked for one); a bad image is.
        CHECK(setup_at_fault(no_room.message) && setup_at_fault(one_place.message));
        for (const char* place : {"Couldn't write a.iso in D:/discs: is the drive full?", "The disc extractor couldn't start: access is denied.",
                                  "What comes out of a.iso couldn't all be written to D:: the drive is full, or was taken out. It needs about 4.7 GB free there: make room and choose the image again.",
                                  "Dolphin couldn't unpack a.iso. Dolphin said: Permission denied"})
            CHECK(setup_at_fault(place));
        CHECK(!setup_at_fault(image_unreadable("a.iso", "a read failed")) && !setup_at_fault("Dolphin couldn't unpack a.iso. Dolphin said: bad partition") &&
              !setup_at_fault("a.zip is a packed file (an archive). Unpack it first") &&
              !setup_at_fault("Dolphin couldn't unpack Access Denied.iso. Dolphin said: bad partition"));
#if !defined(__APPLE__)
        CHECK(setup_at_fault(dolphin_missing(ik, true, "wbfs", "no connection")));  // (offline: the disc is right)
#endif
        // Stop: DolphinTool (the stub, taking a minute) is ended at once, and its stage goes.
        // A stage a crashed launcher left a day ago goes at the next unpacking; a fresh one stays.
        {
            const fs::path stale = ik.discs() / ".extract-stale", fresh = ik.discs() / ".extract-fresh";
            fs::create_directories(stale / "output", ec);
            fs::create_directories(fresh, ec);
            fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(48), ec);
            const fs::path slow_image = top / "slow.wbfs";
            put(slow_image, "wiiimage slow");
            std::atomic<bool> stop{false};
            const auto began = std::chrono::steady_clock::now();
            auto stopper = std::async(std::launch::async, [&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                stop = true;
            });
            const Prepared stopped = prepare_input(ik, slow_image, std::nullopt, false, &stop);
            stopper.get();
            const auto took = std::chrono::steady_clock::now() - began;
            CHECK(!stopped.ok && stopped.input.empty() && stopped.message == kPreparationStopped);
            CHECK(took < std::chrono::seconds(20));
            CHECK(!fs::exists(stale, ec) && fs::exists(fresh, ec));
            std::size_t stages = 0;
            for (const auto& entry : fs::directory_iterator(ik.discs(), ec))
                if (show(entry.path().filename()).starts_with(".extract-")) ++stages;
            CHECK(stages == 1);  // only the fresh one
            fs::remove_all(fresh, ec);
            // Stopped before it starts: nothing runs.
            const Prepared at_once = prepare_input(ik, slow_image, std::nullopt, false, &stop);
            CHECK(!at_once.ok && at_once.message == kPreparationStopped);
        }
        // An update unpacked in a folder whose name the ANSI code page can't
        // hold (Windows' tar.exe takes only that): it is run beside the archive.
        {
            const fs::path unicode_folder = top / fs::path(u8"\u0414\u043c\u0438\u0442\u0440\u0438\u0439 \u6771\u4eac");
            fs::create_directories(unicode_folder / "in", ec);
            fs::create_directories(unicode_folder / "out", ec);
            put(unicode_folder / "in" / "hello.txt", "packed");
            const fs::path update_archive = unicode_folder / "update.tar.gz";
            const auto packed = pack_staged(update_archive, unicode_folder / "in");
            if (!packed) std::printf("pack_staged: %s\n", packed.error().c_str());
            const auto unpacked_update = unpack(update_archive, unicode_folder / "out", unicode_folder / "unpack.log");
            if (!unpacked_update) std::printf("unpack: %s\n", unpacked_update.error().c_str());
            CHECK(packed && unpacked_update && read_file(unicode_folder / "out" / "hello.txt") == "packed");
            fs::remove_all(unicode_folder, ec);
        }
        // A folder, or a kit without images: the path as it is.
        CHECK(prepare_input(ik, top).input == top && prepare_input(kit, image).input == image);
        CHECK(fs::exists(changed.input, ec));

        // An image identify can read and that isn't the game's: refused before
        // Dolphin runs, with what it is; one it can't read, or the game's, isn't.
        const fs::path other_image = top / "other game.wbfs";
        put(other_image, "wrong image");
        const auto refused = refused_image({ik}, other_image);
        CHECK(refused && refused->code == 3 && refused->message.starts_with("This is Other Game (Europe)."));
        CHECK(!refused_image({ik}, image) && !refused_image({ik}, top) && !refused_image({kit}, other_image));
        put(other_image, "right image");
        CHECK(!refused_image({ik}, other_image));
        // Dropped onto a list of games: what it is, which game, and the image's kind.
        put(other_image, "wrong image");
        Kit ik2 = ik;
        ik2.game = "second-fixture";
        const auto listed = refused_image({ik, ik2}, other_image);
        CHECK(listed && listed->message.find("T-1 version 1.050, a .wbfs image. This download is for ") != std::string::npos);

        // native_images: the kit's own recompiler reads them (the stub's
        // `extract`), into discs/<disc ID>-<key>; one it declines (exit 4, an
        // encrypted image) goes to DolphinTool.
        Kit nk = ik;
        nk.disc_images = {"wbfs", "iso", "rvz"};
        nk.native_images = {"rvz"};
        const fs::path native = top / "native.rvz";
        put(native, "nativeimage");
        CHECK(is_native_image(nk, native) && !is_native_image(nk, image) && !is_native_image(ik, native));
        const Prepared read = prepare_input(nk, native);
        if (!read.ok) std::printf("%s\n", read.message.c_str());
        CHECK(read.ok && read.unpacked && show(read.input.filename()).starts_with("FXTE01-") && check_unpacked(read.input).has_value());
        const Prepared read_again = prepare_input(nk, native);
        CHECK(read_again.ok && read_again.input == read.input);
        const fs::path encrypted = top / "encrypted.rvz";
        put(encrypted, "wiiimage encrypted");
        const Prepared handed_on = prepare_input(nk, encrypted);
        CHECK(handed_on.ok && handed_on.unpacked && handed_on.input != read.input && check_unpacked(handed_on.input).has_value());
        const fs::path broken = top / "broken.rvz";
        put(broken, "not a disc");
        const Prepared refused_native = prepare_input(nk, broken);
        CHECK(!refused_native.ok && refused_native.message.starts_with("Couldn't read broken.rvz"));

        // No Dolphin at all: why the fetch failed, what needs none, how to show one.
        const std::string window = dolphin_missing(nk, false, "wbfs", "no connection"), frontend = dolphin_missing(ik, true);
#if defined(__APPLE__)
        // (The Mac's Dolphin has no disc tool: the ways that work there, and nothing about a download or the internet.)
        CHECK(window.starts_with("This Mac can't read a .wbfs file directly") && window.find("Convert the image to .rvz") != std::string::npos &&
              window.find("Extract Entire Disc") != std::string::npos && window.find("onto this window") != std::string::npos &&
              window.find("internet") == std::string::npos && window.find("no connection") == std::string::npos);
        CHECK(frontend.starts_with("This Mac can't read a .wbfs or .iso file") && frontend.find("in the Dolphin row") != std::string::npos &&
              frontend.find("onto this window") == std::string::npos && frontend.find(".rvz") == std::string::npos);
        CHECK(fetched_dolphin_folder().empty() && !fetched_dolphin_tool());
#else
        CHECK(window.starts_with("To read a .wbfs file this download uses Dolphin's disc tool") &&
              window.find("onto this window") != std::string::npos && window.find("nothing is uploaded") != std::string::npos &&
              window.find("A .rvz image needs no Dolphin") != std::string::npos);
        if (!fetched_dolphin_folder().empty()) CHECK(window.find("(no connection)") != std::string::npos);
        CHECK(frontend.starts_with("To read a .wbfs or .iso file") && frontend.find("in the Dolphin row") != std::string::npos &&
              frontend.find("onto this window") == std::string::npos && frontend.find("needs no Dolphin") == std::string::npos);
#endif

        // The fetch: a download that isn't the pinned release is refused, and
        // nothing is left behind (a copy stands in for the download).
        {
            const std::string old_appdata = environment("LOCALAPPDATA"), old_home = environment("HOME");
            const fs::path appdata = top / "fetch appdata";
            set_env("LOCALAPPDATA", show(appdata).c_str());
            set_env("HOME", show(appdata).c_str());
            const fs::path fake = top / "fake dolphin.7z";
            put(fake, "not Dolphin");
            set_env("QILIN_DOLPHIN_ARCHIVE", show(fake).c_str());
            const auto off = fetch_dolphin_tool();
            CHECK(!off);
#if defined(_WIN32)
            CHECK(!off && off.error().find("QILIN_DOLPHIN_FETCH=0") != std::string::npos);
#endif
            set_env("QILIN_DOLPHIN_FETCH", nullptr);
            const auto fetched = fetch_dolphin_tool();
            CHECK(!fetched);
            if (!fetched_dolphin_folder().empty()) {
                CHECK(fetched.error().find("isn't the file this launcher expects") != std::string::npos);
                CHECK(fs::is_empty(fetched_dolphin_folder().parent_path(), ec) && !fs::exists(fetched_dolphin_folder(), ec));
            } else {
                CHECK(fetched.error().find("no portable build") != std::string::npos || fetched.error().find("has no disc tool") != std::string::npos);
                CHECK(!fs::exists(appdata, ec));  // (nothing fetched, no folder made)
            }
            set_env("QILIN_DOLPHIN_ARCHIVE", nullptr);
            set_env("QILIN_DOLPHIN_FETCH", "0");
            set_env("LOCALAPPDATA", old_appdata.empty() ? nullptr : old_appdata.c_str());
            set_env("HOME", old_home.empty() ? nullptr : old_home.c_str());
        }
        set_env("QILIN_DOLPHIN_FETCH", nullptr);
    }

    // extract_disc_images (input = either): the kit's own extractor unpacks
    // an image into discs/<key>, used again while the image is the same.
    {
        Kit ek = kit;
        ek.input = InputKind::Either;
        ek.input_extensions = {"iso", "xiso"};
        ek.extract_disc_images = true;
        Kit any_extension = ek;
        any_extension.input_extensions.clear();
        const auto extensionless = top / "disc without extension";
        put(extensionless, "xboximage");
        CHECK(is_disc_image(any_extension, extensionless) && image_words(any_extension) == "a file");
        const fs::path image = top / fs::path(u8"Xbox \u00e9 game.ISO");
        put(image, "xboximage first");
        CHECK(is_disc_image(ek, image) && !is_disc_image(ek, disc) && !is_disc_image(ek, top));
        const Prepared first = prepare_input(ek, image);
        if (!first.ok) std::printf("%s\n", first.message.c_str());
        CHECK(first.ok && first.unpacked && first.input.parent_path() == ek.discs() && fs::exists(first.input / "default.xbe", ec));
        CHECK(check_input(ek, first.input).ok);
        put(first.input / "kept.txt", "kept");
        const Prepared again = prepare_input(ek, image);
        CHECK(again.ok && again.input == first.input && fs::exists(first.input / "kept.txt", ec));
        // A whole folder of the same contents without its marker yet, as
        // another launcher leaves it between publishing and marking it: used
        // as it is, never deleted from under its writer.
        CHECK(fs::remove(ek.discs() / (show(first.input.filename()) + ".source.txt"), ec));
        const Prepared unmarked = prepare_input(ek, image);
        CHECK(unmarked.ok && unmarked.input == first.input && fs::exists(first.input / "kept.txt", ec) &&
              fs::exists(ek.discs() / (show(first.input.filename()) + ".source.txt"), ec));
        // Prepares of one image at once: each ends with the same whole folder.
        {
            const fs::path twin = top / "twin.iso";
            for (int round = 0; round < 3; ++round) {
                put(twin, "xboximage twin " + std::to_string(round));
                std::vector<Prepared> results(4);
                std::vector<std::thread> threads;
                for (Prepared& r : results) threads.emplace_back([&ek, &twin, &r] { r = prepare_input(ek, twin); });
                for (std::thread& t : threads) t.join();
                for (const Prepared& r : results)
                    CHECK(r.ok && !r.input.empty() && r.input == results[0].input && fs::exists(r.input / "default.xbe", ec));
            }
        }

        // An image larger than the room there is, its files not: the recompiler is asked what they need.
        {
            const fs::path sized = top / "sized.iso", unsized = top / "unsized.iso";
            put(sized, "xboximage sized");
            put(unsized, "xboximage unsized");
            for (const fs::path& p : {sized, unsized}) fs::resize_file(p, 60u << 20, ec);
            set_env("QILIN_FREE_SPACE_MB", "300");
            const Prepared fits = prepare_input(ek, sized), refused = prepare_input(ek, unsized);
            set_env("QILIN_FREE_SPACE_MB", nullptr);
            CHECK(fits.ok && fs::exists(fits.input / "default.xbe", ec));
            CHECK(!refused.ok && refused.message.starts_with("Extracting unsized.iso needs about 0.3 GB free on "));
            // The same image elsewhere is not unpacked again.
            const fs::path moved = top / "moved.iso";
            fs::rename(sized, moved, ec);
            const Prepared found = prepare_input(ek, moved);
            CHECK(found.ok && found.input == fits.input);
            // Another image in its old place has a folder of its own, and leaves that one alone.
            put(sized, "xboximage other than it");
            const Prepared newcomer = prepare_input(ek, sized);
            CHECK(newcomer.ok && newcomer.input != found.input && fs::exists(found.input / "default.xbe", ec));
            fs::remove(sized, ec);
            // What an unpacking cut off left goes before the room is asked, also where there is none.
            const fs::path cut = ek.discs() / ".extract-cut";
            fs::create_directories(cut, ec);
            put(cut / "stopped.txt", "stopped");
            set_env("QILIN_FREE_SPACE_MB", "1");
            CHECK(!prepare_input(ek, unsized).ok && !fs::exists(cut, ec));
            // ...and where a setup asks for the build's room first, and unpacks nothing without it.
            fs::create_directories(cut, ec);
            put(cut / "stopped.txt", "stopped");
            remove_cut_unpackings(ek);
            CHECK(!fs::exists(cut, ec));
            set_env("QILIN_FREE_SPACE_MB", nullptr);
            fs::remove(moved, ec);
            fs::remove(unsized, ec);
        }

        // Equal-size edits with the old write time must select a fresh cache entry.
        const auto original_time = fs::last_write_time(image);
        put(image, "xboximage other");
        fs::last_write_time(image, original_time);
        const Prepared modified = prepare_input(ek, image);
        CHECK(modified.ok && modified.input != first.input && !fs::exists(first.input, ec));

        // Separate games can ship different extraction formats in the kit.
        auto other_game = ek;
        other_game.game = "other-fixture";
        const Prepared separate = prepare_input(other_game, image);
        CHECK(separate.ok && separate.input != modified.input);
        const fs::path bad = top / "bad.xiso";
        put(bad, "not a disc");
        const Prepared failed = prepare_input(ek, bad);
        CHECK(!failed.ok && failed.input.empty() && failed.message.starts_with("Couldn't extract bad.xiso (exit code 1). stub: not a disc image"));
        // A folder is taken as it is; input = either takes both kinds.
        CHECK(prepare_input(ek, first.input).input == first.input);
        CHECK(check_input(ek, disc).message.starts_with("That's a .cue file, and this download reads .iso or .xiso files."));
        CHECK(fs::exists(modified.input, ec) && fs::exists(separate.input, ec));
#if defined(_WIN32)
        // An image, and a disc's folder, past the 260 characters: found, checked and unpacked, by programs that know no such paths.
        fs::path deep = fs::absolute(top) / "deep";
        while (deep.native().size() < 262) deep /= "a rather long folder name";
        fs::create_directories(long_path(deep / "disc"), ec);
        put(long_path(deep / "disc" / "identity.txt"), "right");
        put(long_path(deep / "game.iso"), "xboximage deep");
        CHECK(is_disc_image(ek, deep / "game.iso") && check_input(ek, deep / "disc").ok);
        const Prepared from_deep = prepare_input(ek, deep / "game.iso");
        if (!from_deep.ok) std::printf("%s\n", from_deep.message.c_str());
        CHECK(from_deep.ok && from_deep.unpacked && check_input(ek, from_deep.input).ok);
        // A folder that is found itself, and one of whose files isn't.
        fs::path partly = fs::absolute(top) / "partly";
        partly /= std::string(230 - partly.native().size(), 'p');
        fs::create_directories(long_path(partly), ec);
        put(long_path(partly / "short.bin"), "x");
        CHECK(path_for_tools(partly) == partly);
        put(long_path(partly / (std::string(30, 'f') + ".bin")), "x");
        CHECK(path_for_tools(partly) == long_path(partly) && path_for_tools(top) == top);
        const auto words = expand_command(ek, "game {input}", partly);
        CHECK(words && words->back() == show(long_path(partly)));
        fs::remove_all(long_path(fs::absolute(top) / "deep"), ec);
        fs::remove_all(long_path(fs::absolute(top) / "partly"), ec);
#endif
    }

    {
        const auto mislabelled = top / "metadata-contract.cue";
        put(mislabelled, "identify trailing");
        const auto trailing = check_input(kit, mislabelled);
        CHECK(!trailing.ok && trailing.title.empty() && trailing.message.find("no answer") != std::string::npos);
        put(mislabelled, "identify invalid field");
        const auto wrong_type = check_input(kit, mislabelled);
        CHECK(!wrong_type.ok && wrong_type.title.empty() && wrong_type.message.find("invalid title") != std::string::npos);
        put(mislabelled, "identify invalid exit");
        const auto wrong_status = check_input(kit, mislabelled);
        CHECK(!wrong_status.ok && wrong_status.title.empty() && wrong_status.message.find("disagree") != std::string::npos);
        put(mislabelled, "identify oversized");
        const auto oversized = check_input(kit, mislabelled);
        CHECK(!oversized.ok && oversized.message.find("size limit") != std::string::npos);
    }

    // library_scan: the recompiler's list of the discs in a folder.
    {
        const fs::path shelf = top / fs::path(u8"disc shelf \u00e9");
        fs::create_directories(shelf);
        put(shelf / "a.disc", "alpha\n");
        put(shelf / "b.disc", "beta\n");
        const auto found = scan_library(kit, shelf);
        if (!found) std::printf("%s\n", found.error().c_str());
        CHECK(found && found->size() == 2 && (*found)[0].game == "alpha" && (*found)[0].path == fs::absolute(shelf / "a.disc"));
        const auto missing = scan_library(kit, top / "no such folder");
        CHECK(!missing && missing.error() == "That folder can't be read.");
    }

    // runner_lib: the game's own archive, linked and part of its identity;
    // its lift must say it lifted this game.
    {
        Kit rk = kit;
        rk.work = top / "runner-work";
        rk.runner_lib = "lib/librunner_fixture.a";
        const fs::path runner = top / "kit" / "lib" / "librunner_fixture.a";
        put(runner, "runner one");
        const auto before = build_identity(rk);
        BuildProgress rp;
        const auto unmarked = build_game(rk, disc, rp, cancel, options);
        CHECK(!unmarked && unmarked.error().starts_with("The recompiler didn't complete a lift for Fixture."));
        set_env("QILIN_STUB_LIFT_GAME", "fixturegame");
        const auto built = build_game(rk, disc, rp, cancel, options);
        set_env("QILIN_STUB_LIFT_GAME", nullptr);
        if (!built) std::printf("build: %s\n", built.error().c_str());
        CHECK(built.has_value());
        CHECK(read_file(rk.build_log()).value_or("").find("librunner_fixture.a") != std::string::npos);
        put(runner, "runner two");
        const auto after = build_identity(rk);
        CHECK(before && after && *before != *after);
        fs::remove(runner, ec);
        fs::remove_all(rk.work, ec);
    }

    // A stamp that cannot be replaced must leave the installed game as it was.
    {
        Kit rollback = kit;
        rollback.work = top / "publish-rollback";
        fs::create_directories(rollback.work / "built-with.txt");
        const auto fresh = build_game(rollback, disc, progress, cancel, options);
        CHECK(!fresh && fresh.error().find("built-with.txt") != std::string::npos);
        CHECK(!fs::exists(rollback.game_exe()));
        put(rollback.game_exe(), "previous executable");
        const auto upgrade = build_game(rollback, disc, progress, cancel, options);
        CHECK(!upgrade && upgrade.error().find("built-with.txt") != std::string::npos);
        CHECK(read_file(rollback.game_exe()).value_or("") == "previous executable");
        CHECK(fs::is_directory(rollback.work / "built-with.txt"));
    }

    // Replacing bytes without changing size or mtime must invalidate the installed build.
    {
        Kit selected = kit;
        selected.work = top / "content-identity";
        const auto data = top / "content-files";
        fs::create_directories(data);
        const auto image = data / "image.bin";
        const auto cue = top / "content.cue";
        const auto gdi = top / "content.gdi";
        put(cue, "FILE \"content-files/image.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
        put(gdi, "1\n1 0 4 2352 content-files/image.bin 0\n");
        const auto id = build_identity(selected);
        CHECK(id.has_value());
        auto identity_options = options;
        identity_options.check_input = false;
        identity_options.prepare_shaders = false;
        for (const auto& input : {image, cue, gdi, data}) {
            put(image, "original");
            const auto written = fs::last_write_time(image);
            CHECK(build_game(selected, input, progress, cancel, identity_options).has_value());
            CHECK(id && up_to_date(selected, *id, input));
            put(image, "modified");
            fs::last_write_time(image, written);
            CHECK(id && !up_to_date(selected, *id, input));
            put(image, "original");
            CHECK(id && up_to_date(selected, *id, input));
        }
        cancel = true;
        CHECK(!sha256_file(image, &cancel));
        cancel = false;
    }

    if (failures) {
        std::printf("%d failed\n", failures);
        return 1;
    }
    std::printf("launcher build test: passed\n");
    return 0;
}
