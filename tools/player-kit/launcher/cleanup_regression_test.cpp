#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif
#include "build.hpp"
#include "disc_image.hpp"
#include "disc_sheet.hpp"
#include "extras.hpp"
#include "files_folder.hpp"
#include "folder_list.hpp"
#include "hash.hpp"
#include "kit.hpp"
#include "own_crash.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "tidy.hpp"
#include "update.hpp"

using namespace qilin::launcher;
namespace fs = std::filesystem;
int update_swap_test(const fs::path& root);  // update_swap_test.cpp
int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc == 2 && std::string_view(argv[1]) == "--write-both") {
        std::cout << "stdout" << std::endl;
        std::cerr << "stderr" << std::endl;
        return 0;
    }
#endif
    // Its folder, which is removed first and last: a new one here, or the one
    // named, which must be called cleanup... and lie directly in the current
    // folder (by whatever path that is named: a link, another case).
    if (argc == 4 && std::string_view(argv[1]) == "--crash") {  // a launcher that falls, one way or another
#if defined(_WIN32)
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#if defined(_MSC_VER)
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
#endif
        const std::string_view way = argv[2];
        keep_own_crashes(argv[3], "the test, stopped:");
        if (way == "closing") own_crashes_over();
        if (way == "exception") std::thread([] { throw std::runtime_error("the test's"); }).join();
        if (way == "abort") std::abort();
        if (way != "none") {
            void (*volatile nowhere)() = nullptr;
            nowhere();
        }
        std::_Exit(0);
    }
    // (update_swap_test.cpp's running launcher: it is ended by the test, or ends by itself.)
    if (argc == 2 && std::string_view(argv[1]) == "--wait") {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    if (argc > 3) return 2;
    const auto root = argc > 1 ? fs::absolute(argv[1]).lexically_normal()
                               : fs::current_path() / ("cleanup-check-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (std::error_code other; !fs::equivalent(root.parent_path(), fs::current_path(), other) || !root.filename().string().starts_with("cleanup")) {
        std::cerr << "usage: qilin_launcher_cleanup_test [cleanup<name>], a folder to make and remove in the current one\n";
        return 2;
    }
    if (argc == 3 && std::string_view(argv[2]) == "--update") {
        std::error_code ec;
        fs::remove_all(root, ec);
        const int result = update_swap_test(root);
        fs::remove_all(root, ec);
        return result;
    }
    if (argc == 3) {
        if (std::string_view(argv[2]) != "--existing-junction") return 2;
        Kit kit; kit.top = root / "download"; kit.kit = kit.top / "kit"; kit.work = kit.top / "work";
        kit.user = root / "data"; kit.old_files = {"legacy/keep.txt"};
        const auto sentinel = root / "outside" / "keep.txt";
        if (!fs::is_regular_file(sentinel)) return 2;
        (void)tidy_folder(kit);
        return fs::is_regular_file(sentinel) ? 0 : 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code e; fs::remove_all(path, e); } } cleanup{root};
    Kit kit;
    kit.top = root / "download"; kit.kit = kit.top / "kit"; kit.work = kit.top / "work";
    kit.user = kit.top / "data"; kit.game = "test"; kit.exe = "Test.exe";
    fs::create_directories(kit.work); fs::create_directories(kit.kit);
    int failures = 0;
    const auto check = [&](bool ok, const char* message, std::source_location at = std::source_location::current()) {
        if (!ok) { ++failures; std::cerr << at.file_name() << ':' << at.line() << ": CHECK failed: " << message << '\n'; }
    };
    const auto write = [](const fs::path& p, const char* value) { std::ofstream(p) << value; };
    const auto sample = kit.top / "sample.txt";
    write(sample, "first\r\nsecond\r\nthird\r\n");
    try {
        check(tail(sample, 0).empty(), "zero-line tail should be empty");
        check(tail(sample, -1).empty(), "negative-line tail should be empty");
    } catch (const std::out_of_range&) {
        check(false, "a nonpositive line count threw an exception");
    }
    check(tail(sample, 2) == "second\nthird", "tail changed the requested lines");
    check(!read_file(sample, 3), "small metadata size limits are enforced");
    check(write_file(sample, std::string(512 * 1024, 'x') + "\n  detail\n  error \n").has_value(), "large log fixture");
    check(tail(sample, 2) == "  detail\n  error ", "log tail keeps meaningful whitespace and reads from the end");
    check(!read_file(kit.top), "a directory is not a readable text file");
    check(!sha256_file(kit.top), "a directory is not a hashable file");
#if defined(_WIN32)
    const auto output = kit.top / "combined.txt";
    Command child;
    child.exe = fs::path(argv[0]);
    child.out = output;
    child.err = output;
    child.build_tool = false;
    child.args = {"--write-both"};
    const auto ran = run(child);
    check(ran && *ran == 0, "child writing both streams failed");
    const auto combined = read_file(output);
    check(combined && *combined == "stdout\r\nstderr\r\n", "concurrent stream offsets overwrote output");
    child.args = {std::string("abc\0def", 7)};
    check(!run(child), "an embedded NUL truncated a child argument");
    check(read_file(output) == combined, "invalid child command truncated an existing log");
#else
    // As a program that ignores SIGCHLD leaves it to the launcher it starts.
    std::signal(SIGCHLD, SIG_IGN);
    Command child;
    child.exe = fs::path(argv[0]);
    child.build_tool = false;
    child.args = {"a", "b", "c"};  // (its usage, at once: 2)
    const auto ran = run(child);
    check(ran && *ran == 2, "a child's exit code is lost where SIGCHLD was ignored");
#endif
    const auto record = kit.top / "concurrent.txt";
    const auto legacy_temp = kit.top / "concurrent.txt.tmp";
    write(legacy_temp, "separate file");
    const std::string first(32768, 'a'), second(32768, 'b');
    std::atomic<unsigned> bad_writes{0};
    std::array<std::thread, 4> writers;
    for (std::size_t i = 0; i < writers.size(); ++i) {
        writers[i] = std::thread([&, i] {
            for (int attempt = 0; attempt < 4; ++attempt) {
                if (!write_file(record, i % 2 ? first : second)) ++bad_writes;
            }
        });
    }
    for (auto& writer : writers) writer.join();
    const auto published = read_file(record);
    check(bad_writes == 0 && published && (*published == first || *published == second),
          "concurrent writes should publish one complete record");
    check(read_file(legacy_temp).value_or("") == "separate file", "write clobbered an existing sibling file");

    // Package manifests are literal paths, with an optional BOM and CRLF.
    const auto manifest = kit.kit / "files.txt";
    const auto current = kit.kit / " shipped.txt";
    const auto obsolete = kit.kit / "obsolete.txt";
    write(kit.kit / "game.txt", "");
    const auto recompiler = from_utf8("qilin" + std::string(executable_suffix()));
    write(kit.kit / recompiler, "");
    const std::string entries = "\xEF\xBB\xBF" "kit/game.txt\r\nkit/files.txt\r\nkit/" +
                                show(recompiler) + "\r\nkit/ shipped.txt\r\n";
    write(current, "keep");
    write(obsolete, "remove");
    check(write_file(manifest, entries + "../outside.txt\n").has_value(), "invalid manifest fixture");
    (void)tidy_folder(kit);
    check(fs::exists(obsolete), "malformed manifest allowed partial cleanup");
    check(write_file(manifest, entries).has_value(), "manifest fixture");
    (void)tidy_folder(kit);
    check(fs::exists(current) && !fs::exists(obsolete), "cleanup changed a literal manifest path or ignored its BOM");
    fs::remove(manifest);

    // A blocked destination must not destroy the only remembered disc path.
    write(kit.user, "not a directory");
    write(kit.work / "disc.txt", "D:/disc.iso\ntrailing text\n");
    write(kit.top / "old.txt", "D:/disc.iso\n"); kit.old_input_files = {"old.txt"};
    const auto blocked = tidy_folder(kit);
#if defined(_WIN32)
    check(fs::exists(kit.work / "disc.txt"), "lost built-in remembered path after failed migration");
#endif
    check(fs::exists(kit.top / "old.txt"), "lost configured remembered path after failed migration");
    check(!blocked.problems.empty(), "failed migration was not reported");
    fs::remove(kit.user); fs::create_directories(kit.user);
    (void)tidy_folder(kit);
    const auto remembered = read_file(kit.disc_file());
    check(remembered && *remembered == "D:/disc.iso", "remembered path includes trailing lines");
    // An empty destination contains no remembered path; recover the old one.
    write(kit.disc_file(), ""); write(kit.top / "old.txt", "D:/recovered.iso");
    (void)tidy_folder(kit);
    const auto recovered = read_file(kit.disc_file());
    check(recovered && *recovered == "D:/recovered.iso", "empty destination discarded the legacy record");
    check(write_file(kit.disc_file(), "\xEF\xBB\xBF\r\n").has_value(), "BOM-only fixture");
    write(kit.top / "old.txt", "D:/from-bom.iso");
    (void)tidy_folder(kit);
    check(read_file(kit.disc_file()).value_or("") == "D:/from-bom.iso", "BOM-only destination discarded the legacy record");

    kit.old_input_files.clear();
    kit.old_files = {fs::relative(kit.disc_file(), kit.top).generic_string()};
    (void)tidy_folder(kit);
    check(fs::exists(kit.disc_file()), "legacy cleanup removed the current disc record");
    kit.old_files.clear();

    const auto shipped = kit.top / "shipped.txt";
    write(shipped, "current release");
    write(kit.kit / "game.txt", "");
    const auto tool = from_utf8("qilin" + std::string(executable_suffix()));
    write(kit.kit / tool, "");
    check(write_file(kit.kit / "files.txt", "kit/game.txt\nkit/files.txt\nkit/" + show(tool) + "\nshipped.txt\n").has_value(),
          "current release manifest fixture");
    // The launcher's own records and the built game, whatever a list says (another game's too).
    const std::vector<std::string> records = {"work/built-with.txt", "work/other/built-with.txt", "data/input-hashes.txt", "work/legacy.log"};
    for (const std::string& rel : records) {
        fs::create_directories((kit.top / rel).parent_path());
        write(kit.top / rel, "record");
    }
    write(kit.game_exe(), "game");
    kit.old_files = records;
    kit.old_files.push_back("work/" + kit.exe);
    (void)tidy_folder(kit);
    for (std::size_t i = 0; i < records.size(); ++i)
        check(fs::exists(kit.top / records[i]) == (i < 3), "a list of old files took the launcher's own record, or left an old file");
    check(fs::exists(kit.game_exe()), "a list of old files took the built game");
    {
        // A download of several: the list is all games', and names another one's here.
        Kit other_kit = kit;
        other_kit.work = kit.top / "work" / "second";
        fs::create_directories(other_kit.work);
        write(other_kit.game_exe(), "game");
        kit.old_files = {"work/second/" + kit.exe};
        (void)tidy_folder(std::vector<Kit>{kit, other_kit});
        check(fs::exists(other_kit.game_exe()), "a list of old files took another game of the download");
        fs::remove_all(other_kit.work);
    }
    fs::remove(kit.game_exe());
    for (const std::string& rel : records) fs::remove(kit.top / rel);
    fs::remove(kit.top / "work" / "other");
    kit.old_files = {"shipped.txt"};
    (void)tidy_folder(kit);
    check(fs::exists(shipped), "a legacy rule removed a file listed in the current release");
    kit.old_files.clear();
    fs::remove(kit.kit / "files.txt");
    kit.old_input_files = {"old.txt"};

#if defined(_WIN32)
    const auto deep_root = kit.top / "long legacy fixture";
    auto deep = deep_root;
    while (deep.native().size() < 280) deep /= "subdirectory of a download";
    fs::create_directories(long_path(deep));
    const auto old_deep = deep / "obsolete.txt";
    write(long_path(old_deep), "old");
    kit.old_files = {show(old_deep.lexically_relative(kit.top))};
    (void)tidy_folder(kit);
    check(!fs::exists(long_path(old_deep)), "cleanup missed an obsolete file on a long Windows path");
    fs::remove_all(long_path(deep_root));
    kit.old_files.clear();
#endif

    // A destination directory is not a valid remembered path.
    fs::remove(kit.disc_file()); fs::create_directory(kit.disc_file());
    write(kit.top / "old.txt", "D:/other.iso");
    (void)tidy_folder(kit);
    check(fs::exists(kit.top / "old.txt"), "directory mistaken for migrated record");
    fs::remove(kit.disc_file()); write(kit.disc_file(), "D:/disc.iso");
    kit.old_input_files = {fs::relative(kit.disc_file(), kit.top).generic_string()};
    (void)tidy_folder(kit);
    check(fs::exists(kit.disc_file()), "cleanup removed its current remembered path");
    // Configured cleanup never leaves the download, including parent links.
    fs::create_directories(root / "outside"); write(root / "outside" / "keep.txt", "keep");
    kit.old_input_files.clear(); kit.old_files = {"../outside/keep.txt"};
    (void)tidy_folder(kit);
    check(fs::exists(root / "outside" / "keep.txt"), "cleanup escaped download root");
    fs::create_directory_symlink(root / "outside", kit.top / "legacy", ec);
    if (!ec) {
        kit.old_files = {"legacy/keep.txt"};
        (void)tidy_folder(kit);
        check(fs::exists(root / "outside" / "keep.txt"), "cleanup followed a parent directory link");
    } else std::cout << "Directory-link case unavailable: " << ec.message() << '\n';

    // What updates left behind is removed at the next start: an earlier launcher's
    // kit.old, LICENSES.old, staged launcher and download folder, and this one's
    // download folders without a kept-file. A kept one stays.
    {
        kit.launcher = kit.top / from_utf8("Play Test" + std::string(executable_suffix()));
        write(kit.launcher, "launcher");
        const auto staging = [&](const char* name) {
            const fs::path p = root / (show(kit.top.filename()) + name);
            fs::create_directories(p / "previous-kit");
            write(p / "previous-kit" / "game.txt", "old");
            return p;
        };
        const fs::path stale = staging(".qilin-update-1-0"), legacy = staging(".qilin-update"), kept = staging(".qilin-update-2-0");
        write(kept / "KEPT.txt", "the only copy");
        const fs::path other = root / "other download.qilin-update-3-0";
        fs::create_directories(other);
        // Another launcher's download under way (its in-use lock held: here, by this test) stays.
        const fs::path busy = staging(".qilin-update-4-0");
        auto busy_lock = FileLock::try_hold(busy / "in-use.lock");
        check(busy_lock.has_value(), "an in-use lock couldn't be taken");
        // A player's own folder (and on Windows a file that isn't a program) named like an update's leftovers stay.
        const fs::path own = staging(".qilin-update-my copy");
        const fs::path notes = kit.top / (executable_suffix().empty() ? "Play notes.old.txt" : "Play notes.old");
        write(notes, "mine");
        fs::create_directories(kit.top / "kit.old" / "lib");
        fs::create_directories(kit.top / "LICENSES.old");
        const fs::path staged_launcher = kit.top / from_utf8(show(kit.launcher.filename()) + ".qilin-new");
        write(staged_launcher, "new");
        clean_after_update(kit);
        const auto gone = [&] {
            return !fs::exists(stale) && !fs::exists(legacy) && !fs::exists(kit.top / "kit.old") && !fs::exists(kit.top / "LICENSES.old") &&
                   !fs::exists(staged_launcher);
        };
        for (int wait = 0; wait < 100 && !gone(); ++wait) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(gone(), "an update's leftovers were not removed at start-up");
        check(fs::exists(kept / "previous-kit" / "game.txt") && fs::exists(other) && fs::exists(kit.launcher) && fs::exists(kit.kit),
              "start-up cleanup removed a kept download, another download's folder or the live files");
        check(fs::exists(own / "previous-kit" / "game.txt") && fs::exists(notes),
              "start-up cleanup removed a player's own folder or file named like an update's");
        check(fs::exists(busy / "previous-kit" / "game.txt"), "start-up cleanup removed another launcher's download in progress");
        busy_lock.reset();
        fs::remove_all(busy, ec);
        fs::remove_all(kept, ec);
        fs::remove_all(other, ec);
        fs::remove_all(own, ec);
        fs::remove(notes, ec);
    }
    {
        // A folder reached through a link (Bazzite's /home is one to /var/home), and one a link leads into.
        const fs::path real = root / "var home" / "player";
        std::error_code link_error;
        fs::create_directories(real / "discs" / "game" / "disc");
        fs::create_directory_symlink(root / "var home", root / "home", link_error);
        if (!link_error) fs::create_directory_symlink(real / "discs" / "game", root / "a disc", link_error);
        if (link_error) std::cout << "(no links can be made here: not checked)\n";
        else
            check(same_or_inside(root / "home" / "player" / "discs" / "game", real) && same_or_inside(real / "discs", root / "home" / "player") &&
                      same_or_inside(root / "a disc" / "disc", real / "discs") && !same_or_inside(root / "home", real) &&
                      !same_or_inside(root / "a disc", real / "disc"),
                  "a folder under another name isn't recognised");
        fs::remove(root / "home", link_error), fs::remove(root / "a disc", link_error);
#if defined(_WIN32)
        // The same folder in the form a very deep one has.
        const fs::path prefixed(L"\\\\?\\" + fs::absolute(real / "discs").make_preferred().native());
        check(same_or_inside(prefixed / "game", real) && same_or_inside(real / "discs" / "game", prefixed) && same_or_inside(prefixed / "gone", real) && !same_or_inside(prefixed, real / "disc"),
              "a disc in use given by its long path doesn't count as in its folder");
#endif
    }

    // The player's own folder for the big files: unpacked discs and the object cache move, saves never do.
    {
        const auto put = [&](const fs::path& p, const std::string& text) {
            fs::create_directories(p.parent_path());
            std::ofstream(p, std::ios::binary) << text;
        };
        const auto disc = [&](const Kit& k, const char* name, const char* contents = "xbe") {
            const fs::path folder = k.discs() / name;
            put(folder / "disc" / "default.xbe", contents);
            put(folder / fs::path(u8"sp\u00e4t \u4fdd") / "a.bin", "12345");
            put(k.discs() / (std::string(name) + ".source.txt"), std::string("source of ") + name);
            put(k.discs() / (std::string(name) + ".files.txt"), "3\tdisc/default.xbe\n");
            return folder;
        };
        const auto names = [](const fs::path& folder) {
            std::error_code none;
            std::vector<std::string> out;
            for (fs::directory_iterator it(folder, none), end; !none && it != end; it.increment(none)) out.push_back(show(it->path().filename()));
            std::ranges::sort(out);
            return out;
        };
        Kit game = kit;
        game.game = "one";
        game.top = root / "big download", game.kit = game.top / "kit", game.work = game.top / "work";
        game.user = root / "big data" / "one";
        const fs::path base = root / fs::path(u8"gro\u00dfe Platte \u30b2\u30fc\u30e0");  // (letters no code page has together)
        const fs::path files = base / "QilinRecomp files";
        fs::create_directories(base), fs::create_directories(game.kit), fs::create_directories(game.work);
        // Not used: every path as it always was, and nothing to say.
        check(game.cache() == game.user / "build-cache" && game.discs() == game.user / "discs" && game.ios_cache() == game.user / "build-cache-ios" &&
                  files_folder_note(game).empty() && files_folder(game) == game.user,
              "without a chosen folder the big files aren't where they were");
        const fs::path used = disc(game, "used"), unused = disc(game, "unused");
        put(game.cache() / "a.o", "object");
        fs::last_write_time(game.cache() / "a.o", fs::file_time_type::clock::now() - std::chrono::hours(50));
        const auto dated = fs::last_write_time(game.cache() / "a.o");
        put(game.user / "nand" / "save.bin", "saved");
        put(game.user / "game.ini", "mine");
        put(game.discs() / "my own" / "file.txt", "mine");  // (not the launcher's: no .source.txt)
        check(remember_disc(game, used / "disc").has_value(), "the disc isn't remembered");

        std::vector<Kit> kits{game};
        const auto refused = [&](const fs::path& to, std::string_view why) {
            const auto moved = choose_files_folder(kits, to);
            return !moved && moved.error().find(why) != std::string::npos && kits.front().files.empty() && fs::exists(used / "disc" / "default.xbe") &&
                   fs::exists(game.cache() / "a.o") && find_remembered_disc(game) == used / "disc" && !fs::exists(game.user / "launcher-files-folder.txt");
        };
        check(refused(root / "not there", "There is no folder"), "a folder that isn't there was taken");
        check(refused(game.user / "game.ini", "There is no folder"), "a file was taken for a folder");
        check(refused(used, "uses itself") && refused(game.user, "uses itself") && refused(game.kit, "uses itself") && refused(game.work, "uses itself"),
              "a folder the launcher empties was taken");
        {
            const std::atomic<bool> stop{true};
            const auto moved = choose_files_folder(kits, base, nullptr, &stop);
            check(!moved && moved.error() == kFilesMoveStopped && !fs::exists(files) && kits.front().files.empty() && fs::exists(used / "disc" / "default.xbe"),
                  "a stopped move left something behind");
        }
        {   // Something else under a disc's name there: nothing of the move stays, and it stays.
            put(files / "one" / "discs" / "used" / "mine.txt", "mine");
            check(refused(base, "isn't the same disc") && fs::exists(files / "one" / "discs" / "used" / "mine.txt") && !fs::exists(files / "one" / "build-cache") &&
                      names(files / "one" / "discs") == std::vector<std::string>{"used"},
                  "a move onto something else's folder wasn't undone");
            fs::remove_all(files);
        }
#if !defined(_WIN32)
        if (geteuid() != 0) {
            fs::permissions(base, fs::perms::owner_read | fs::perms::owner_exec);
            check(refused(base, "can't be written to"), "a read-only folder was taken");
            fs::permissions(base, fs::perms::owner_all);
        }
#endif
#if defined(_WIN32)
        {   // A read that fails part-way (a bad sector, a drive taken out; here a range another program holds): a short copy isn't the file.
            const fs::path large = game.cache() / "large.o";
            put(large, std::string(std::size_t{3} << 20, 'x'));
            const HANDLE held = CreateFileW(large.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            check(held != INVALID_HANDLE_VALUE && LockFile(held, DWORD{3} << 19, 0, 1, 0), "a range of the file can't be held");
            check(refused(base, "to its end") && fs::file_size(large) == std::size_t{3} << 20 && !fs::exists(files), "a file that can't be read to its end was moved cut short");
            check(!sha256_file(large).has_value() && !read_file(large).has_value(), "half a file counts as read");
            CloseHandle(held);
            fs::remove(large);
        }
#endif
        {   // A disc's note that is there and can't be read (another program has it, or the account may not): not moved without it.
            const fs::path note = game.discs() / "used.files.txt";
#if defined(_WIN32)
            const HANDLE taken = CreateFileW(note.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            check(taken != INVALID_HANDLE_VALUE, "a note can't be held");
            check(refused(base, "used.files.txt") && !fs::exists(files), "a disc was moved without a note that can't be read");
            CloseHandle(taken);
#else
            if (geteuid() != 0) {
                fs::permissions(note, fs::perms::none);
                check(refused(base, "used.files.txt") && !fs::exists(files), "a disc was moved without a note that can't be read");
                fs::permissions(note, fs::perms::owner_read | fs::perms::owner_write);
            }
#endif
            check(read_file(note) == std::string("3\tdisc/default.xbe\n"), "the note of a disc that wasn't moved is gone");
        }
        FilesProgress progress;
        const auto moved = choose_files_folder(kits, base, &progress);
        if (!moved) std::cerr << moved.error() << '\n';
        const Kit there = kits.front();
        check(moved && moved->find("Your saves and settings stay in " + show(game.user)) != std::string::npos && progress.total > 0 && progress.done == progress.total,
              "the big files weren't moved");
        check(there.discs() == files / "one" / "discs" && there.cache() == files / "one" / "build-cache" && there.user == game.user && there.work == game.work,
              "the wrong folders moved");
        check(read_file(there.cache() / "a.o") == std::string("object") && fs::last_write_time(there.cache() / "a.o") == dated &&
                  fs::exists(there.discs() / "used" / fs::path(u8"sp\u00e4t \u4fdd") / "a.bin") && fs::exists(there.discs() / "unused.source.txt") &&
                  find_remembered_disc(there) == there.discs() / "used" / "disc" && disc_damage(there.discs() / "used").empty(),
              "the big files aren't all in the new folder");
        check(!fs::exists(used) && !fs::exists(unused) && !fs::exists(game.cache()) && read_file(game.user / "nand" / "save.bin") == std::string("saved") &&
                  read_file(game.user / "game.ini") == std::string("mine") && fs::exists(game.discs() / "my own" / "file.txt") &&
                  names(game.discs()) == std::vector<std::string>{"my own"},
              "the old place isn't as it should be");
        check(read_file(game.user / "launcher-files-folder.txt") == show(base) && files_folder_note(there).empty(), "the folder isn't remembered");
        check(choose_files_folder(kits, files).has_value() && kits.front().files == there.files, "choosing the same folder again moved something");
        const Storage measured = measure_storage({there});
        check(measured.cache == 6 && measured.unused_discs == 8 && measured.used_discs == 8, "the disk use isn't the new folder's");
        const auto saves = back_up_saves(there, root);
        check(saves.has_value(), "the saves can't be copied");

        // Its drive taken out: said, before an image is unpacked into another drive's folder of that name.
        fs::rename(files, base / "taken out");
        check(files_folder_note(there).find("isn't there") != std::string::npos && !fs::exists(files), "a missing folder isn't noticed");
        {
            Kit images = there;
            images.input = InputKind::Either;
            images.input_extensions = {"iso"};
            images.extract_disc_images = true;
            put(root / "big.iso", "image");
            const auto prepared = prepare_input(images, root / "big.iso");
            check(!prepared.ok && prepared.message.find("isn't there") != std::string::npos && !fs::exists(files), "an image is unpacked though the chosen folder isn't there");
        }
        {   // Given up meanwhile: what is on it is neither copied nor lost.
            std::vector<Kit> without = kits;
            const auto back = choose_files_folder(without, {});
            check(back && back->find("still there") != std::string::npos && without.front().files.empty() && !fs::exists(game.user / "launcher-files-folder.txt"),
                  "a folder whose drive is out can't be given up");
            fs::rename(base / "taken out", files);
            check(find_remembered_disc(game) == there.discs() / "used" / "disc", "the disc on the drive isn't remembered any more");
            check(choose_files_folder(without, base).has_value() && fs::exists(there.cache() / "a.o"), "the folder can't be chosen again");
        }
        const auto back = choose_files_folder(kits, {});
        check(back && kits.front().files.empty() && !fs::exists(files) && find_remembered_disc(game) == used / "disc" && fs::exists(unused / "disc" / "default.xbe") &&
                  read_file(game.cache() / "a.o") == std::string("object") && !fs::exists(game.user / "launcher-files-folder.txt"),
              "the big files didn't come back");

        // Several games in one download, beside another download's: one folder of discs, a cache each, and the other's disc stays its own.
        Kit a = game, b = game, other = game;
        a.game = "aa", b.game = "bb", other.game = "cc";
        for (Kit* k : {&a, &b, &other}) {
            k->definition = k->kit / (k->game + ".txt");
            k->user = root / "shared data" / k->game;
            put(k->cache() / (k->game + ".o"), k->game);
            put(k->user / "save.bin", k->game);
        }
        const fs::path one = disc(a, "one"), both = disc(a, "both"), theirs = disc(a, "theirs");
        check(one.parent_path() == root / "shared data" / "discs", "the games' discs aren't shared");
        check(remember_disc(a, one / "disc").has_value() && remember_disc(b, both / "disc").has_value() && remember_disc(other, theirs / "disc").has_value(), "remembering");
        std::vector<Kit> pair{a, b};
        const auto several = choose_files_folder(pair, base);
        if (!several) std::cerr << several.error() << '\n';
        check(several && pair[0].cache() == files / "aa" / "build-cache" && pair[1].cache() == files / "bb" / "build-cache" && pair[0].discs() == files / "discs" &&
                  pair[1].discs() == files / "discs" && fs::exists(pair[1].cache() / "bb.o"),
              "the games' folders are wrong");
        check(find_remembered_disc(a) == files / "discs" / "one" / "disc" && find_remembered_disc(b) == files / "discs" / "both" / "disc" && !fs::exists(one) && !fs::exists(both),
              "the games' discs didn't move");
        check(fs::exists(theirs / "disc" / "default.xbe") && find_remembered_disc(other) == theirs / "disc" && fs::exists(other.cache() / "cc.o") &&
                  !fs::exists(files / "discs" / "theirs") && !fs::exists(other.user / "launcher-files-folder.txt"),
              "another download's files moved too");
        for (const Kit& k : {a, b, other}) check(read_file(k.user / "save.bin") == k.game, "a game's saves moved");
        // Removing a game takes its files there; nothing of the player's.
        put(base / "holiday.jpg", "mine");
        check(remove_build(pair[0], pair).empty() && !fs::exists(files / "aa") && !fs::exists(files / "discs" / "one") && fs::exists(files / "discs" / "both") &&
                  fs::exists(base / "holiday.jpg") && fs::exists(a.user / "save.bin"),
              "removing a game took the wrong files from the chosen folder");
    }
    // Freeing room and removing a game take the build and unpacked discs no
    // game uses, never saves, settings or a folder the launcher didn't make.
    {
        Kit game = kit;
        game.user = root / "game data";
        game.work = game.top / "built";
        game.title = "Test Game";
        game.input = InputKind::Either;
        game.input_inside = {"default.xbe"};
        game.input_extensions = {"iso"};
        game.extract_disc_images = true;
        const auto disc = [&](const char* name) {
            fs::create_directories(game.discs() / name / "disc");
            write(game.discs() / name / "disc" / "default.xbe", "xbe");
            write(game.discs() / (std::string(name) + ".source.txt"), "source");
            return game.discs() / name;
        };
        const fs::path used = disc("used"), unused = disc("unused"), mine = game.discs() / "my own folder";
        fs::create_directories(mine);
        fs::create_directories(game.cache());
        fs::create_directories(game.work);
        write(game.cache() / "a.o", "object");
        fs::create_directories(game.ios_cache());
        write(game.ios_cache() / "a.o", "iPad");
        write(game.work / "game", "exe");
        write(game.user / "settings.ini", "mine");
        fs::create_directories(game.user / "saves");
        write(game.user / "saves" / "one.bin", "saved");
        check(remember_disc(game, used / "disc").has_value() && find_remembered_disc(game) == used / "disc", "the disc isn't remembered");
#if defined(_WIN32)
        {   // One with a file open stays whole and known, never half gone without its notes.
            write(unused / "a.bin", "a");
            const std::ifstream held(unused / "disc" / "default.xbe");
            check(!remove_unused_discs({game}).empty() && fs::exists(unused / "a.bin") && fs::exists(game.discs() / "unused.source.txt"),
                  "a disc with a file open was half removed");
        }
        fs::remove(unused / "a.bin");
#endif
        const Storage storage = measure_storage({game});
        check(storage.cache == 10 && storage.unused_discs == 3, "the disk use is wrong");
        check(remove_unused_discs({game}).empty() && fs::exists(used) && !fs::exists(unused) && fs::exists(mine), "the wrong unpacked discs went");
        const auto copy = back_up_saves(game, root);
        check(copy && fs::file_size(*copy) > 0 && copy->filename().string().starts_with("Test Game saves "), "the saves weren't copied");
        check(remove_build(game, {game}).empty() && !fs::exists(game.work) && !fs::exists(game.cache()) && !fs::exists(game.ios_cache()) && !fs::exists(used),
              "the build stayed");
        check(read_file(game.user / "settings.ini") == std::string("mine") && fs::exists(game.user / "saves" / "one.bin") && fs::exists(mine),
              "removing the game touched the player's files");
        check(!read_remembered_disc(game), "the disc is still remembered");

        // A disc in use by another name for its folder isn't unused; nor is any while a game's record can't be read.
        {
            const fs::path linked = disc("linked"), other_name = root / "other name for discs";
            std::error_code link_error;
            fs::create_directory_symlink(game.discs(), other_name, link_error);
            if (!link_error) {
                check(remember_disc(game, other_name / "linked" / "disc").has_value() && remove_unused_discs({game}).empty() && fs::exists(linked),
                      "a disc in use by another name was removed as unused");
                fs::remove(other_name);
            }
            fs::remove(game.disc_file());
            fs::create_directory(game.disc_file());  // (can't be read, as a file an antivirus has open)
            check(remove_unused_discs({game}).empty() && fs::exists(linked), "a disc was removed though which one is in use isn't known");
            check(!remove_build(game, {game}).empty() && fs::exists(linked), "a build was removed though which disc is in use isn't known");
            fs::remove(game.disc_file());
            check(remove_unused_discs({game}).empty() && !fs::exists(linked), "the unused disc stayed");
        }
        // A file gone from an unpacked disc, or cut short, is noticed; a whole one, a changed longer file and a folder without the note aren't.
        {
            const fs::path held = root / "held disc";
            fs::create_directories(held / "bundles");
            write(held / "default.xbe", "xbe");
            write(held / "bundles" / "a.bdl", "12345");
            check(disc_damage(held).empty(), "a folder without a note is called damaged");
            check(write_file(root / "held disc.files.txt", "3\tdefault.xbe\n5\tbundles/a.bdl\n").has_value(), "the note can't be written");
            check(disc_damage(held).empty(), "a whole disc is called damaged");
            write(held / "bundles" / "a.bdl", "123456789");
            check(disc_damage(held).empty(), "a longer file is called damaged");
            write(held / "bundles" / "a.bdl", "12");
            check(disc_damage(held) == std::vector<std::string>{"bundles/a.bdl"}, "a file cut short isn't noticed");
            fs::remove(held / "bundles" / "a.bdl");
            check(disc_damage(held) == std::vector<std::string>{"bundles/a.bdl"}, "a missing file isn't noticed");
        }
        // The disc itself in the computer's drive, which shows a film.
        {
            const fs::path drive = root / "drive";
            fs::create_directories(drive / "VIDEO_TS");
            const auto film = prepare_input(game, drive);
            check(!film.ok && film.message.starts_with("A computer's drive can't read an Xbox disc"), "a disc in the drive isn't explained");
        }
        // The built game's program taken: only once it was built.
        {
            fs::create_directories(game.work);
            check(!game_taken(game), "a game never built was taken");
            write(game.work / "built-with.txt", "x");
            check(game_taken(game), "a program that is gone isn't noticed");
            write(game.game_exe(), "exe");
            check(!game_taken(game), "a program that is there is called gone");
            fs::remove(game.work / "built-with.txt");
            fs::remove(game.game_exe());
        }
#if !defined(__APPLE__)
        // An update cut off between the old kit's going and the new one's coming.
        {
            const fs::path top = root / "cut off", launcher = top / "Play Test";
            const fs::path kept = root / "cut off.qilin-update-7-0" / "previous-kit";
            fs::create_directories(top);
            fs::create_directories(kept);
            write(launcher, "launcher");
            write(kept / "game.txt", "old");
            check(restore_cut_off_update(launcher) && fs::exists(top / "kit" / "game.txt") && !fs::exists(kept), "the kit an update moved aside isn't put back");
            check(!restore_cut_off_update(launcher), "a kit that is there is replaced");
        }
#endif
        // The player's own disc in the work folder: nothing goes until it is moved.
        {
            const fs::path mine_there = game.work / "My Disc";
            fs::create_directories(mine_there);
            write(mine_there / "default.xbe", "xbe");
            fs::create_directories(game.cache());
            check(remember_disc(game, mine_there).has_value() && !remove_build(game, {game}).empty() && fs::exists(mine_there / "default.xbe") &&
                      fs::exists(game.cache()) && read_remembered_disc(game),
                  "removing the build took the player's own disc");
            fs::remove_all(game.work);
            check(remove_build(game, {game}).empty() && !read_remembered_disc(game), "a build whose disc is gone can't be removed");
        }

        // The player's own disc kept in the download's kit folder: nothing the launcher tidies there takes it, and an update waits until it is moved.
        {
            Kit held = game;
            held.top = root / "disc in kit";
            held.kit = held.top / "kit";
            held.work = held.top / "work";
            held.user = root / "disc in kit data";
            held.input_noun = "disc";
            fs::create_directories(held.user);
            for (const char* folder : {"lib", "gone", "empty", "My Disc/bundles", "My Disc/none", "Remembered/files"}) fs::create_directories(held.kit / folder);
            const fs::path listed_image = held.kit / "lib" / "of the release.iso";
            for (const fs::path& p : {held.kit / "game.txt", held.kit / tool, listed_image, held.kit / "lib" / "old.a", held.kit / "gone" / "x.hpp"}) write(p, "kit");
            check(write_file(held.kit / "files.txt", "kit/game.txt\nkit/files.txt\nkit/lib/of the release.iso\nkit/" + show(tool) + "\n").has_value(), "the kit's list");
            const std::vector<fs::path> discs = {held.kit / "Game.1.ISO", held.kit / "Game.2.ISO", held.kit / "My Disc" / "Default.xbe",
                                                 held.kit / "My Disc" / "bundles" / "a.bdl", held.kit / "Remembered" / "files" / "a.bin"};
            for (const fs::path& p : discs) write(p, "disc");
            check(remember_disc(held, held.kit / "Remembered").has_value(), "the disc in the kit folder isn't remembered");
            (void)tidy_folder(held);
            check(std::ranges::all_of(discs, [](const fs::path& p) { return fs::exists(p); }), "tidying took the player's own disc");
            check(fs::is_directory(held.kit / "My Disc" / "none") && !fs::exists(held.kit / "empty"), "the wrong empty folder went");
            check(!fs::exists(held.kit / "lib" / "old.a") && !fs::exists(held.kit / "gone"), "beside a disc, what an older kit left stays");
            const auto update = [&held] {
                UpdateProgress progress;
                const std::atomic<bool> cancel{false};
                const auto done = install_update(held, Release{}, progress, cancel);  // (a release without a name: nothing is fetched)
                return done ? std::string() : done.error();
            };
            for (const char* name : {"Game.1.ISO", "Game.2.ISO", "My Disc", "Remembered"}) {
                const std::string said = update();
                check(said.starts_with("Your disc ") && said.find(", which an update replaces: move it somewhere else first.") != std::string::npos,
                      "an update would take the player's own disc");
                fs::remove_all(held.kit / name);
            }
            check(update() == "The release has an invalid download name.", "an update is refused for a file of the release's own");

            // An image in the work folder, which goes with the build; what a build itself makes there doesn't count.
            fs::create_directories(held.work / "gen");
            write(held.work / "gen" / "made.iso", "a step's");
            write(held.work / "Game.iso", "disc");
            check(remove_build(held, {held}).find("Game.iso is inside ") != std::string::npos && fs::exists(held.work / "Game.iso"),
                  "removing the build took the player's own disc image");
            fs::remove(held.work / "Game.iso");
            check(remove_build(held, {held}).empty() && !fs::exists(held.work), "a build without a disc in it can't be removed");
        }

        // A disc unpacked beside its image goes with the game too; one that isn't the launcher's doesn't.
        const fs::path beside = root / "images" / "QilinRecomp discs", there = beside / "Test Game";
        fs::create_directories(there / "disc");
        write(there / "disc" / "default.xbe", "xbe");
        write(beside / "Test Game.source.txt", "source");
        check(remember_disc(game, there / "disc").has_value() && remove_build(game, {game}).empty() && !fs::exists(beside) && fs::exists(root / "images"),
              "the disc beside its image stayed");
        fs::create_directories(there / "disc");
        check(remember_disc(game, there / "disc").has_value() && remove_build(game, {game}).empty() && fs::exists(there / "disc"), "a folder of the player's went");

        // The launcher's own file chooser lists every entry, the last by name too, and a name as it is.
        {
            const fs::path many = root / "many";
            fs::create_directories(many / "zz folder");
            for (int i = 0; i < 5100; ++i) write(many / ("disc " + std::to_string(10000 + i) + ".iso"), "");
            write(many / "a ##1.ISO", "");
            write(many / "notes.txt", "");
            std::string problem;
            const auto listed = list_folder(many, {"iso"}, true, problem);
            check(problem.empty() && listed.size() == 5102 && listed.front().folder && listed[1].name == "a ##1.ISO" && listed.back().name == "disc 15099.iso",
                  "the file chooser leaves entries out");
            check(list_folder(many, {}, false, problem).size() == 1 && list_folder(many, {}, true, problem).size() == 5103, "the wrong entries are listed");
            check(list_folder(many / "gone", {}, true, problem).empty() && !problem.empty(), "a folder that is gone isn't said");
            fs::remove_all(many, ec);
        }

        // An image that can't be read, and a drive that can't be written: said, with what to do.
        {
            const fs::path image = root / "read.iso";
            write(image, "image");
            check(extraction_advice(image, "cannot read default.xbe", root, 1).find("read.iso can't be read to its end (cannot read default.xbe). If") == 0,
                  "a bad sector isn't explained");
            check(extraction_advice(image, "cannot write default.xbe (is the disk full?)", root, 5'000'000'000).find("make room") != std::string::npos,
                  "a full drive isn't explained");
            check(extraction_advice(image, "cannot finish writing C:/a.bin (is the disk full?)", root, 1).find("make room") != std::string::npos,
                  "a drive full at a file's end isn't explained");
            check(extraction_advice(image, "cannot make a temporary extraction directory", root / "pulled out", 1).find("was taken out") != std::string::npos,
                  "the unpacking's drive taken out isn't explained");
            check(extraction_advice(image, "not an Xbox disc image", root, 1).empty(), "another failure is explained as a drive's");
            // A Wii game's reader says it in other words.
            check(extraction_advice(image, "Couldn't unpack it: can't read 512 bytes at 0x40 of the image.", root, 1).find("read.iso can't be read to its end") == 0,
                  "a bad sector of a Wii image isn't explained");
            check(extraction_advice(image, "can't write C:/files/a.bin (is the drive full?)", root, 5'000'000'000).find("make room") != std::string::npos,
                  "a drive filled by a Wii disc isn't explained");
            // "Damaged" only where the image is, whatever its name.
            for (const char* fault : {"block 12 is damaged (its zlib data doesn't decompress)", "the image is cut short: 512 bytes at 0x40 lie beyond its end",
                                      "its file system table is malformed (3 entries)", "a chunk decompresses to 3 bytes, not 4", "chunk 4 is used twice"})
                check(image_at_fault(image, fault) && extraction_advice(image, fault, root, 1).empty(), "a damaged image isn't called so");
            for (const char* fault : {"", "The recompiler failed: bad allocation.", "can't create C:/files/a.bin: Permission denied", "can't open read.iso: Permission denied",
                                      "an RVZ image of a newer version (0x2)"})
                check(!image_at_fault(image, fault), "an image is called damaged for something else");
            check(!image_at_fault(root / "damaged.rvz", "can't open damaged.rvz: Permission denied"), "an image is called damaged for its name");
            check(system_at_fault("Error: Access is denied.") && system_at_fault("No space left on device") && !system_at_fault("Failed to read the disc's partition"),
                  "Dolphin's reasons are mixed up");
            fs::remove(image);
            check(extraction_advice(image, "", root, 1).find("it isn't there any more") != std::string::npos, "a drive taken out isn't explained");
        }

        // What only sees whether the game is up to date ends when the window closes.
        {
            const std::atomic<bool> closing{true};
            const fs::path read = root / "read";
            fs::create_directories(read);
            fs::create_directories(game.work);
            write(read / "default.xbe", "xbe");
            write(game.game_exe(), "exe");
            const auto input = build_input_identity(read), program = sha256_file(game.game_exe());
            check(input && program && write_file(game.work / "built-with.txt", "kit\n" + *input + "\n" + *program + "\n").has_value(), "the build's record");
            check(up_to_date(game, "kit", read) && !up_to_date(game, "kit", read, &closing), "closing waits for the reading");
            {
                // How far it is, for the window: a start reads the whole disc again where its drive gives files no stamp.
                ReadingProgress reading;
                check(up_to_date(game, "kit", read, nullptr, &reading) && reading.total == 3 && reading.done == 3, "how far the disc's reading is isn't said");
            }
            // The disc's folder moved is the same disc; one of the same names with other contents isn't.
            fs::rename(read, root / "read elsewhere");
            check(up_to_date(game, "kit", root / "read elsewhere"), "a disc's folder that was moved asks for a new build");
            write(root / "read elsewhere" / "default.xbe", "xbf");
            check(!up_to_date(game, "kit", root / "read elsewhere"), "another disc is taken for the one built");
            check(disc_gone(read) && disc_gone(root / "no drive" / "game") && !disc_gone(root / "read elsewhere") && !disc_gone(root / "read elsewhere" / "default.xbe"),
                  "Play takes a game folder that is there for one that is gone, or the other way round");
            fs::remove_all(game.work);
        }

#if defined(_WIN32)
        // A disc in a folder past Windows' 260 characters: a command's path in it, and its track sheet.
        {
            fs::path below = root / "below";
            while (below.native().size() < 270) below /= std::string(40, 'd');
            fs::create_directories(long_path(below / "sys"));
            write(long_path(below / "sys" / "main.dol"), "dol");
            write(long_path(below / "one.bin"), "one");
            const std::string sheet = "3\n1 0 4 2352 One.bin 0\n2 600 0 2352 one.bin 0\n3 45000 4 2352 one.bin 0\n";
            write(long_path(below / "disc.gdi"), sheet.c_str());
            const auto words = expand_command(game, "tool {input}/sys/main.dol --file={input}/sys/main.dol a/b", below);
            check(words && words->size() == 4 && fs::is_regular_file(from_utf8((*words)[1])) && fs::is_regular_file(from_utf8((*words)[2].substr(7))),
                  "a file in a very deep folder isn't found by a command");
            check(words && words->back() == "a/b" && expand_command(game, "tool {input}/x", root)->back() == show(root) + "/x", "another word was changed");
            const auto track = qilin::disc_sheet::resolve_disc_track_reference(long_path(below), "ONE.BIN");
            check(track && std::ifstream(*track).good(), "a track in a very deep folder can't be opened");
            // On a network drive too; one that isn't there is called missing. (Where this computer shares its drives with itself.)
            const fs::path network = L"\\\\?\\UNC\\localhost\\" + std::wstring(1, below.native()[0]) + L"$" + below.native().substr(2);
            if (fs::is_directory(network, ec)) {
                const auto shared = qilin::disc_sheet::resolve_disc_track_reference(network, "ONE.BIN");
                check(shared && std::ifstream(*shared).good(), "a track in a very deep network folder can't be opened");
                const auto gone = qilin::disc_sheet::resolve_disc_track_reference(network, "gone.bin");
                check(!gone && gone.error().ends_with(": missing gone.bin"), "a missing track in a network folder isn't called missing");
            } else {
                std::cerr << "(no network path to this computer's own drive: not looked at)\n";
            }
            // Launchers before 47 named a sheet and its tracks by their full, plain paths: a game they built is still known.
            const fs::path plain = root / "plain";
            fs::create_directories(plain);
            write(plain / "one.bin", "one");
            const std::string cue = "FILE \"one.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n";
            std::ofstream(plain / "disc.cue", std::ios::binary) << cue;
            Sha256 expected;
            const auto add = [&](const std::string& name, const std::string& contents) {
                expected.add(sha256_hex(name));
                expected.add(sha256_hex(contents));
            };
            expected.add(sha256_hex(show(fs::weakly_canonical(long_path(plain / "disc.cue")))));
            expected.add(sha256_hex(std::string()));
            expected.add(sha256_hex(cue));
            add(show(fs::canonical(plain / "one.bin")), "one");
            Kit earlier = game;
            earlier.work = root / "earlier work";
            fs::create_directories(earlier.work);
            write(earlier.game_exe(), "exe");
            check(write_file(earlier.work / "built-with.txt", "kit\n" + expected.hex() + "\n" + sha256_hex(std::string_view("exe")) + "\n").has_value(), "the build's record");
            check(up_to_date(earlier, "kit", plain / "disc.cue") && built_from(earlier, plain / "disc.cue"), "a sheet's earlier build record isn't known any more");
            std::ofstream(plain / "one.bin", std::ios::binary) << "two";
            check(!up_to_date(earlier, "kit", plain / "disc.cue"), "another disc is taken for the one an earlier launcher built");
            fs::remove_all(long_path(root / "below"));
        }
#endif

        // One launcher for a folder: the second is told so.
        check(claim_folder(game) && !claim_folder(game), "two launchers for one folder");
#if !defined(_WIN32)
        {   // No place for its lock isn't a launcher open.
            Kit lockless = game;
            lockless.user = root / "no such folder";
            check(claim_folder(lockless), "a folder without a lock is called open");
        }
#endif

        // A disc beside the download, both moved.
        fs::create_directories(game.top / "My Disc");
        write(game.top / "My Disc" / "default.xbe", "xbe");
        check(remember_disc(game, game.top / "My Disc").has_value(), "the disc beside the download isn't remembered");
        Kit moved = game;
        moved.top = root / "moved";
        fs::create_directories(moved.top);
        fs::rename(game.top / "My Disc", moved.top / "My Disc");
        check(find_remembered_disc(moved) == moved.top / "My Disc", "a disc moved with the download isn't found");

        // The same inside the work folder, which goes with the build: not with the player's disc in it.
        {
            fs::create_directories(game.work / "Mine");
            write(game.work / "Mine" / "default.xbe", "xbe");
            check(remember_disc(game, game.work / "Mine").has_value(), "the disc in the work folder isn't remembered");
            Kit away = moved;
            away.work = moved.top / "built";
            fs::rename(game.work, away.work);
            check(!remove_build(away, {away}).empty() && fs::exists(away.work / "Mine" / "default.xbe"), "a disc moved with the download went with the build");
            fs::remove_all(away.work);
            check(remember_disc(game, moved.top / "My Disc").has_value(), "the disc isn't remembered");
        }

        // A link in what is removed (a folder kept on another drive) goes, what it leads to stays.
        {
            const fs::path elsewhere = root / "elsewhere";
            fs::create_directories(elsewhere / "deeper");
            write(elsewhere / "mine.txt", "mine");
            write(elsewhere / "deeper" / "mine.txt", "mine");
            const auto link = [&](const fs::path& at) {
                fs::create_directories(at.parent_path());
#if defined(_WIN32)
                Command junction;
                wchar_t system[MAX_PATH] = L"";
                (void)GetSystemDirectoryW(system, MAX_PATH);
                junction.exe = fs::path(system) / "cmd.exe";
                junction.args = {"/c", "mklink", "/J", show(at), show(elsewhere)};
                junction.build_tool = false;
                junction.out = junction.err = root / "mklink.txt";
                (void)run(junction);
#else
                fs::create_directory_symlink(elsewhere, at);
#endif
                check(fs::exists(at / "mine.txt"), "no link to test with");
            };
            const auto whole = [&] { return fs::exists(elsewhere / "mine.txt") && fs::exists(elsewhere / "deeper" / "mine.txt"); };
            Kit linked = moved;
            linked.work = moved.top / "linked";
            link(linked.work / "gen" / "link");
            check(remove_build(linked, {linked}).empty() && !fs::exists(linked.work), "a build with a link in it isn't removed");
            check(whole(), "what a link in the build leads to went with the build");
            // The build's folder itself such a link: that is said, with where it leads.
            check(build_behind_link(linked).empty(), "a folder that isn't there is called a link");
            fs::create_directories(linked.work);
            check(build_behind_link(linked).empty(), "a folder is called a link");
            fs::remove(linked.work);
            link(linked.work);
            std::error_code same;
            check(fs::equivalent(build_behind_link(linked), elsewhere, same), "a build's folder that is a link isn't known for one");
            check(remove_build(linked, {linked}).empty() && !fs::exists(linked.work) && whole(), "a build's folder that is a link isn't removed as one");
            // Files put on the drive are as they were, through a link nothing.
            link(root / "settled" / "link");
            write(root / "settled" / "a.bin", "bytes");
            std::atomic<std::uint64_t> on_drive{0};
            check(settle_on_disk(root / "settled", 0, nullptr, &on_drive).failed.empty(), "putting files on the drive fails");
            check(on_drive >= 5, "files put on the drive aren't counted");  // (libc++ on Windows goes into the link)
            const std::atomic<bool> stop{true};
            check(settle_on_disk(root / "settled", 0, &stop).failed.empty(), "a Stop while files go onto the drive is called a failure");
            settle_on_disk(root / "settled" / "a.bin");
            settle_on_disk(root / "settled" / "none");
            check(read_file(root / "settled" / "a.bin").value_or("") == "bytes" && whole(), "putting files on the drive changed them");
            std::error_code gone;
            link(root / "itself");
            remove_tree(root / "itself", gone);
            check(!gone && !fs::exists(root / "itself") && whole(), "a link was not removed as one");
            remove_tree(root / "itself", gone);
            check(!gone, "removing what isn't there is an error");
        }

        // The folder around the game stands for it; an archive says to unpack it; two images ask which.
        check(prepare_input(moved, moved.top).input == moved.top / "My Disc", "the game one folder down isn't taken");
        write(moved.top / "disc.zip", "PK");
        const auto archive = prepare_input(moved, moved.top / "disc.zip");
        check(!archive.ok && archive.message.find("Unpack it first") != std::string::npos, "an archive isn't explained");
        const fs::path images = root / "images";
        fs::create_directories(images);
        write(images / "a.iso", "a");
        write(images / "b.iso", "b");
        const auto two = prepare_input(moved, images);
        check(!two.ok && two.message.find("a.iso, b.iso") != std::string::npos, "two images in a folder aren't said");

        // A split image is one disc: any part stands for the first, and a folder of its parts holds one image.
        write(images / "c.1.iso", "first");
        write(images / "c.2.iso", "second");
        check(first_part(images / "c.2.iso") == images / "c.1.iso" && first_part(images / "a.iso") == images / "a.iso" &&
                  first_part(images / "d.2.iso") == images / "d.2.iso",
              "a split image's first part isn't found");
        check(image_parts(images / "c.1.iso") == std::vector<fs::path>{images / "c.1.iso", images / "c.2.iso"} && image_parts(images / "a.iso").size() == 1,
              "a split image's parts aren't found");
        fs::remove(images / "a.iso");
        const auto one_and_split = prepare_input(moved, images);
        check(!one_and_split.ok && one_and_split.message.starts_with("There are 2 disc images") && one_and_split.message.find("b.iso, c.1.iso") != std::string::npos,
              "a split image counts as two");

        // How long a build took: only a time that can be one.
        check(!last_build_time(game), "a build time from nowhere");
        write(game.user / "launcher-build-time.txt", "372\n");
        check(last_build_time(game) == 372, "the build time isn't read");
        write(game.user / "launcher-build-time.txt", "soon");
        check(!last_build_time(game), "a damaged build time is believed");

        // The folder and its room.
        check(folder_note(game).empty(), "a good folder is warned about");
        Kit clouded = game;
        clouded.top = root / "Dropbox (Work)" / "game";
        clouded.work = clouded.top / "work";
        check(folder_note(clouded).find("Dropbox") != std::string::npos, "a folder a cloud service keeps isn't noticed");
#if defined(_WIN32)
        // As long as the compiler still starts from it, and no longer.
        Kit far_down = game;
        const auto work_of = [&](std::size_t length) {
            const fs::path in = fs::absolute(root);
            return in / std::string(std::max<std::size_t>(length, in.native().size() + 7) - in.native().size() - 6, 'd') / "work";
        };
        far_down.work = work_of(210);
        check(folder_note(far_down).empty(), "a folder the compiler works in is warned about");
        fs::remove_all(long_path(far_down.work.parent_path()));
        far_down.work = work_of(216);
        check(folder_note(far_down).find("too long") != std::string::npos, "a folder too deep for the compiler isn't noticed");
        fs::remove_all(long_path(far_down.work.parent_path()));
#endif
        Kit small = game;
        small.build_space_mb = 1;
        check(room_note(small).empty(), "there isn't room for a build of a megabyte");
        Kit huge = game;
        huge.build_space_mb = std::uint64_t{1} << 40;
        fs::create_directories(huge.work);
        check(room_note(huge).starts_with("Building the game needs about "), "no room isn't said");
        const auto copy_name = saves_copy_path(game, root, ".zip");
        write(copy_name, "taken");
        check(!copy_name.empty() && saves_copy_path(game, root, ".zip") != copy_name, "a copy of the saves would go over another");

        // Settings come back as they were saved.
        LauncherSettings settings;
        settings.text_percent = 150;
        settings.high_contrast = true;
        settings.look_for_updates = true;
        settings.read_aloud = true;
        settings.skip_update = "1.2.3";
        settings.run_options["test"] = "--mute --name=\"a = b\"";
        settings.language = "fr";
        check(save_settings(game, settings).has_value(), "the window's settings aren't saved");
        const LauncherSettings back = load_settings(game);
        check(back.text_percent == 150 && back.high_contrast && !back.start_game && back.look_for_updates && back.read_aloud && back.language == "fr" && back.skip_update == "1.2.3" &&
                  back.run_options == settings.run_options,
              "the window's settings didn't come back");
        // A newer launcher's own setting stays when this one saves.
        write(game.user / "launcher-settings.txt", (read_file(game.user / "launcher-settings.txt").value_or("") + "of_a_later_version=1=2\n").c_str());
        check(save_settings(game, settings).has_value() && save_settings(game, settings).has_value(), "the settings aren't saved again");
        const std::string saved = read_file(game.user / "launcher-settings.txt").value_or("");
        check(saved.find("of_a_later_version=1=2\n") != std::string::npos && saved.find("of_a_later") == saved.rfind("of_a_later") &&
                  saved.find("language") == saved.rfind("language"),
              "a newer launcher's setting was dropped, or one is there twice");

        write(kit.kit / "files.txt", "kit/files.txt\nkit/gone.dll\nLICENSES/x.txt\n");
        check(missing_files(kit) == std::vector<std::string>{"kit/gone.dll"}, "a missing file of the download isn't noticed");
    }
    {
        // Scratch a killed launcher left: shader preparation's, and write_file's temporaries, go
        // once nothing has written to them for an hour; fresh ones (another launcher's) stay.
        const auto age = [&](const fs::path& p) {
            std::error_code e;
            fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(2), e);
        };
        const fs::path old_prep = kit.work / "shader-prep-111-0", new_prep = kit.work / "shader-prep-222-0";
        fs::create_directories(old_prep / "disk");
        fs::create_directories(new_prep / "disk");
        { std::ofstream(old_prep / "prepare.log") << "old"; }
        { std::ofstream(new_prep / "prepare.log") << "new"; }
        age(old_prep / "prepare.log"), age(old_prep / "disk"), age(old_prep);
        const fs::path old_tmp = kit.user / "launcher-disc.txt.tmp.4242.7", new_tmp = kit.user / "launcher-disc.txt.tmp.4243.0",
                       other = kit.user / "notes.tmp.txt";
        fs::create_directories(kit.user);
        { std::ofstream(old_tmp) << "x"; }
        { std::ofstream(new_tmp) << "x"; }
        { std::ofstream(other) << "x"; }
        age(old_tmp), age(other);
        (void)tidy_folder(kit);
        check(!fs::exists(old_prep) && fs::exists(new_prep) && !fs::exists(old_tmp) && fs::exists(new_tmp) && fs::exists(other),
              "stale scratch wasn't swept, or fresh scratch or another file was");
        const fs::path busy = kit.work / "shader-prep-333-0";
        fs::create_directories(busy);
        { std::ofstream(busy / "prepare.log") << "still writing"; }
        age(busy);
        check(!remove_stale_folder(busy, std::chrono::hours(1)) && fs::exists(busy / "prepare.log"),
              "a scratch folder with a file written lately was removed");
        fs::remove_all(new_prep, ec), fs::remove_all(busy, ec), fs::remove(new_tmp, ec), fs::remove(other, ec);
    }
#if defined(_WIN32)
    // A launcher started by a \\?\ path works with plain paths (RidgeRacer7 #13).
    check(plain_path(L"\\\\?\\C:\\Games\\kit") == fs::path(L"C:\\Games\\kit"), "plain_path kept a drive path's prefix");
    check(plain_path(L"\\\\?\\UNC\\server\\share\\kit") == fs::path(L"\\\\server\\share\\kit"), "plain_path kept a UNC prefix");
    check(plain_path(L"\\\\?\\Volume{1}\\kit") == fs::path(L"\\\\?\\Volume{1}\\kit"), "plain_path changed a volume path");
    check(plain_path(L"C:\\Games") == fs::path(L"C:\\Games"), "plain_path changed a plain path");
    {
        // The long form's prefix is no part of a path's spelling, and half a character no reason to end.
        std::error_code e;
        check(spelled_out(L"\\\\?\\C:\\Games\\a\\..\\kit", e) == fs::path(L"C:\\Games\\kit") && !e, "a long path loses its drive");
        check(spelled_out(L"\\\\?\\Volume{1}\\a\\..\\kit", e) == fs::path(L"\\\\?\\Volume{1}\\kit"), "a volume's path loses its volume");
        check(generic_name(L"C:\\\x00e4\\b") == "C:/\xC3\xA4/b", "a path's name isn't UTF-8 with slashes");
        const std::wstring half = std::wstring(L"half ") + wchar_t(0xD800) + L".txt";
        check(!generic_name(half).empty() && generic_name(half) != generic_name(L"half .txt"), "half a character has no name");
        Kit odd;
        odd.top = root / "odd name";
        odd.kit = odd.top / "kit";
        odd.work = odd.top / "work";
        fs::create_directories(odd.kit);
        write(odd.kit / "files.txt", "kit/files.txt\nkit/game.txt\nkit/qilin.exe\n");
        write(odd.kit / "game.txt", "x");
        std::ofstream(odd.kit / half) << "x";
        try {
            (void)tidy_folder(odd);
            check(fs::exists(odd.kit / "game.txt") && !fs::exists(odd.kit / half), "a file of the release was tidied away, or one with half a character stayed");
        } catch (const std::exception& e2) {
            check(false, (std::string("a file with half a character in its name ends the launcher: ") + e2.what()).c_str());
        }
        fs::remove_all(odd.top, e);
    }
#endif
    // The launcher's own crash: a report for the next start, once; none for a crash as it closes.
#if defined(_MSC_VER) && defined(__clang__)
    // (clang-cl: Microsoft's runtime ends another thread's exception without saying which it was.
    // The downloads' launcher is LLVM-MinGW's, whose runtime does say.)
    constexpr const char* uncaught = "gave up (abort)";
#else
    constexpr const char* uncaught = "nobody caught: the test's";
#endif
    for (const auto& [way, left] : {std::pair{"crash", "called from:"}, {"exception", uncaught}, {"abort", "gave up (abort)"}, {"closing", ""}, {"none", ""}}) {
        const auto folder = root / "own crash";
        fs::remove_all(folder);
        fs::create_directories(folder);
        Command c;
        c.exe = fs::absolute(argv[0]);
        c.args = {"--crash", way, show(folder)};
        (void)run(c);
        const bool told = take_own_crash(folder);
        const std::string report = read_file(folder / kOwnCrashReport).value_or("");
        check(told == (*left != 0) && (!told || (report.starts_with("the test, stopped:\n") && report.find(left) != std::string::npos)), way);
        check(!take_own_crash(folder), "a crash is told of twice");
    }
    // Once the launcher closes, no build tool starts any more. (Last: for good.)
    {
        stop_build_tools(true);
        Command late;
        late.exe = fs::path(argv[0]);
        late.args = {"a", "b", "c"};  // (its usage, at once)
        const auto ran_late = run(late);
        check(!ran_late || *ran_late > 128, "a build tool ran after the launcher closed");
    }
    std::cerr << (failures ? std::to_string(failures) + " check(s) failed\n" : std::string("all tests passed\n"));
    return failures ? 1 : 0;
}
