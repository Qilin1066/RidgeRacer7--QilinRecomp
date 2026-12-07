#include <filesystem>
#include <fstream>
#include <iostream>
#include "kit.hpp"
#include "tidy.hpp"

using namespace qilin::launcher;
namespace fs = std::filesystem;
int main(int argc, char** argv) {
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
    return failures ? 1 : 0;
}
