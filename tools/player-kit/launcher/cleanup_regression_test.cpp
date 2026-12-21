#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include "kit.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "tidy.hpp"
#include "update.hpp"

using namespace qilin::launcher;
namespace fs = std::filesystem;
int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc == 2 && std::string_view(argv[1]) == "--write-both") {
        std::cout << "stdout" << std::endl;
        std::cerr << "stderr" << std::endl;
        return 0;
    }
#endif
    if (argc != 2 && argc != 3) return 2;
    const auto root = fs::absolute(argv[1]).lexically_normal();
    if (root.parent_path() != fs::current_path() || !root.filename().string().starts_with("cleanup")) return 2;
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
    const auto check = [&](bool ok, const char* message) { if (!ok) { ++failures; std::cerr << message << '\n'; } };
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
    const auto nul_suffix = [](fs::path path) {
        auto name = path.native();
        name.push_back(fs::path::value_type{});
        name += fs::path(".other").native();
        return fs::path(std::move(name));
    };
    const auto aliased_sample = nul_suffix(sample);
    check(!read_file(aliased_sample) && tail(aliased_sample, 1).empty() && !sha256_file(aliased_sample),
          "launcher reads accepted a truncated filename");
    const auto unwritten = kit.top / "new-output.txt";
    check(!write_file(nul_suffix(unwritten), "unexpected output") && !fs::exists(unwritten),
          "launcher writes created a file under a truncated filename");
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
#if defined(_WIN32)
    check(write_file(manifest, entries + "kit/invalid-\xff.txt\n").has_value(), "invalid UTF-8 manifest fixture");
    (void)tidy_folder(kit);
    check(fs::exists(obsolete), "invalid UTF-8 manifest was used for cleanup");
    write(obsolete, "remove");
    const auto native_only = kit.kit / (std::wstring(1, static_cast<wchar_t>(0xd800)) + L".txt");
    write(native_only, "keep");
    check(fs::is_regular_file(native_only), "native-only filename fixture");
#endif
    check(write_file(manifest, entries).has_value(), "manifest fixture");
    try {
        (void)tidy_folder(kit);
    } catch (const std::system_error&) {
        check(false, "cleanup stopped on a filename with no UTF-8 representation");
    }
    check(fs::exists(current) && !fs::exists(obsolete), "cleanup changed a literal manifest path or ignored its BOM");
#if defined(_WIN32)
    check(fs::exists(native_only), "cleanup removed a filename it could not compare against the manifest");
    fs::remove(native_only);
    const auto accented = kit.kit / from_utf8("caf\xc3\xa9.txt");
    write(accented, "keep");
    check(write_file(manifest, entries + "kit/CAF\xc3\x89.TXT\n").has_value(), "non-ASCII case fixture");
    (void)tidy_folder(kit);
    check(fs::exists(accented), "cleanup removed a file listed under a different Windows Unicode case");
#endif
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

    constexpr char broken_disc[] = "D:/broken\0.iso";
    check(write_file(kit.disc_file(), {broken_disc, sizeof broken_disc - 1}).has_value(), "broken current disc fixture");
    write(kit.top / "old.txt", "D:/saved.iso");
    (void)tidy_folder(kit);
    check(read_file(kit.disc_file()).value_or("") == "D:/saved.iso", "invalid destination discarded the legacy record");
    fs::remove(kit.disc_file());
    check(write_file(kit.top / "old.txt", {broken_disc, sizeof broken_disc - 1}).has_value(), "broken legacy disc fixture");
    const auto invalid = tidy_folder(kit);
    check(!fs::exists(kit.disc_file()) && fs::exists(kit.top / "old.txt") && !invalid.problems.empty(),
          "invalid legacy path was migrated and removed");
    fs::remove(kit.top / "old.txt");
    write(kit.disc_file(), "D:/saved.iso");
#if defined(_WIN32)
    write(kit.disc_file(), "D:/invalid-\xff.iso");
    check(!read_remembered_disc(kit), "invalid UTF-8 remembered path was treated as another filename");
    write(kit.disc_file(), "D:/broken.iso\r\nsecond line");
    write(kit.top / "old.txt", "D:/saved.iso");
    (void)tidy_folder(kit);
    check(read_file(kit.disc_file()).value_or("") == "D:/saved.iso", "multiline destination discarded the legacy record");
#endif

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
    {
        Kit old_kit = kit;
        old_kit.work = deep;
        const auto obj = deep / "obj";
        fs::create_directories(long_path(obj));
        const auto dependency = obj / "old.cpp.d";
        const auto source = obj / "keep.cpp";
        write(long_path(dependency), "old dependency");
        write(long_path(source), "keep source");
        (void)tidy_folder(old_kit);
        check(!fs::exists(long_path(dependency)) && fs::exists(long_path(source)),
              "cleanup missed a legacy Ninja dependency on a long Windows path");
    }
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
        const fs::path notes = staging(".qilin-update-notes"), partial = staging(".qilin-update-4-0-copy");
        const fs::path old_named_directory = kit.top / "Play recordings.old";
        fs::create_directory(old_named_directory);
        write(kept / "KEPT.txt", "the only copy");
        const fs::path other = root / "other download.qilin-update-3-0";
        fs::create_directories(other);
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
        check(fs::exists(notes / "previous-kit" / "game.txt") && fs::exists(partial / "previous-kit" / "game.txt"),
              "start-up cleanup treated unrelated sibling folders as update staging");
        check(fs::is_directory(old_named_directory), "start-up cleanup removed an unrelated directory in the download");
        fs::remove_all(kept, ec);
        fs::remove_all(other, ec);
    }
#if defined(_WIN32)
    // A launcher started by a \\?\ path works with plain paths (RidgeRacer7 #13).
    check(plain_path(L"\\\\?\\C:\\Games\\kit") == fs::path(L"C:\\Games\\kit"), "plain_path kept a drive path's prefix");
    check(plain_path(L"\\\\?\\UNC\\server\\share\\kit") == fs::path(L"\\\\server\\share\\kit"), "plain_path kept a UNC prefix");
    check(plain_path(L"\\\\?\\Volume{1}\\kit") == fs::path(L"\\\\?\\Volume{1}\\kit"), "plain_path changed a volume path");
    check(plain_path(L"C:\\Games") == fs::path(L"C:\\Games"), "plain_path changed a plain path");
#endif
    return failures ? 1 : 0;
}
