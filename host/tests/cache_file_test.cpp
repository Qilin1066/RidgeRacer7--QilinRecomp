#include "qilin/host/cache_file.hpp"

#include <cerrno>
#include <cstdio>
#include <fstream>
#include <string>
#include <chrono>
#include <iterator>
#include <stdexcept>
#include <thread>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}
std::string read(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
}

int main() {
    namespace fs = std::filesystem;
    namespace cache = qilin::host::cache_file;
    const auto root = fs::temp_directory_path() /
        ("qilin-cache-file-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    if (!fs::create_directory(root, ec)) return 1;
    const auto path = root / fs::path(u8"cache-\u00e9-\u4fdd\u5b58.bin"), blocked = root / "blocked";
    check(cache::write(path, "old") && cache::write(path, "new") && read(path) == "new", "replace a cache completely");
    check(cache::append(path, "tail") && read(path) == "newtail", "append a whole key batch");
    check(!cache::write_stream(path, {}) && read(path) == "newtail", "a missing stream writer preserves the cache");
    bool threw = false;
    try {
        cache::write_stream(path, [](std::FILE* file) -> bool {
            std::fputs("partial", file);
            throw std::runtime_error("stream failure");
        });
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw && read(path) == "newtail", "stream exceptions leave the cache readable");
    const auto original = fs::current_path();
    fs::current_path(root);
    const bool relative_written = cache::write_stream("relative", [&](std::FILE* file) {
        fs::current_path(original);
        return std::fputs("relative cache", file) >= 0;
    });
    fs::current_path(original);
    check(relative_written && read(root / "relative") == "relative cache", "a streamed cache keeps its original destination");
    check(fs::remove(root / "relative"), "remove the relative cache fixture");
    check(fs::create_directory(blocked), "create blocked destination");
    check(!cache::write(blocked, "bad") && !cache::append(blocked, "bad") && fs::is_directory(blocked),
          "failed writes preserve their destination");
    check(!cache::write(root / "missing" / "cache", "bad") && read(path) == "newtail", "missing parent does not alter another cache");
    check(fs::remove(blocked), "remove blocked destination");
    check(cache::append(blocked, "retry") && read(blocked) == "retry", "failed destinations can be retried");
    std::string journal(2 * 65536 + 31, '\0');
    for (size_t i = 0; i < journal.size(); ++i) journal[i] = static_cast<char>(i % 251);
    check(cache::write(path, journal) && cache::append(path, "batch") && read(path) == journal + "batch",
          "a journal spanning multiple blocks is copied without changing binary data");
    const std::string first(10000, 'a'), second(10000, 'b');
    bool first_ok = false, second_ok = false;
    std::thread a([&] { first_ok = cache::write(path, first); });
    std::thread b([&] { second_ok = cache::write(path, second); });
    a.join(); b.join();
    const auto result = read(path);
    check(first_ok && second_ok && (result == first || result == second), "concurrent replacements use separate temporaries");
    {
        // The older versions' temporaries: gone with the next write once a day old and their program ended,
        // and nothing else. (4000000 and more: no program's number.)
#ifdef _WIN32
        const std::string own = std::to_string(_getpid());
#else
        const std::string own = std::to_string(getpid());
#endif
        // (Looked for at the first write in a folder, then once an hour: a folder of their own.)
        const auto older = root / "older";
        fs::create_directories(older, ec);
        const auto leave = [&](const std::string& name, int hours) {
            std::ofstream(older / name) << "left";
            fs::last_write_time(older / name, fs::file_time_type::clock::now() - std::chrono::hours(hours));
            return older / name;
        };
        const auto gone = leave("pipelines.bin.tmp.400000004.0", 25), gone_keys = leave("pipelines.keys.tmp.400000004.12", 25);
        const std::filesystem::path stay[] = {
            leave("pipelines.bin.tmp.400000004.1", 23), leave("pipelines.bin.tmp." + own + ".0", 25), leave("pipelines.bin", 999),
            leave("pipelines.keys", 999), leave("pipelines.bin.tmp.400000004", 25),
            leave("pipelines.bin.tmp.a.0", 25), leave("pipelines.bin.tmp.400000004.0.bin", 25), leave("save.gci.tmp.400000004.0", 25),
            leave("pipelines.bin.tmp.4000000040.0", 25)};
        check(cache::write(older / "beside", "beside") && !fs::exists(gone) && !fs::exists(gone_keys), "an older version's temporaries are removed");
        for (const auto& file : stay) check(fs::exists(file) && fs::remove(file), "a young one, a running program's and other files stay");
        fs::remove(older / "beside", ec);
        fs::remove(older, ec);
    }
    for (const auto& entry : fs::directory_iterator(root))
        check(entry.path().filename().native().find(fs::path(".tmp.").native()) == fs::path::string_type::npos, "no temporary files remain");
    // A link to the file: its target replaced, the link kept (where the link's system allows one).
    const auto target = root / "target.ini", link = root / "link.ini";
    check(cache::write(target, "first"), "write a link's target");
    if (fs::create_symlink(target, link, ec); !ec) {
        check(cache::write(link, "second") && fs::is_symlink(fs::symlink_status(link)) && read(target) == "second",
              "a write through a symbolic link replaces its target and keeps the link");
        fs::remove(link, ec);
    }
    ec.clear();
#if defined(_WIN32)
    // A read-only file is replaced, not waited on for a second and left.
    check(fs::exists(target) && SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_READONLY) && cache::write(target, "third") && read(target) == "third",
          "a read-only file is replaced");
    // One that another program holds isn't, and stays read-only.
    if (const HANDLE held = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr); held != INVALID_HANDLE_VALUE) {
        check(SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_READONLY) && !cache::write(target, "refused") && read(target) == "third" &&
                  (GetFileAttributesW(target.c_str()) & FILE_ATTRIBUTE_READONLY) != 0,
              "a read-only file that can't be replaced stays read-only");
        CloseHandle(held);
        SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
#else
    // The file's permissions are kept.
    fs::permissions(target, fs::perms::owner_read | fs::perms::owner_write, ec);
    check(!ec && cache::write(target, "third") && read(target) == "third" &&
              (fs::status(target).permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write),
          "a replaced file keeps its permissions");
#endif
    // What a write that never finished left goes at a later write, once it is old; a new one (another game's, writing
    // now) and files of other names stay.
    {
        // (Looked for at the first write in a folder, then once an hour.)
        const auto folder = root / "left";
        fs::create_directories(folder, ec);
        const auto kept = folder / "kept";
        const auto old = folder / ".qilin.tmp.cache.123.4", young = folder / ".qilin.tmp.cache.123.5", other = folder / ".qilin.tmp.cache.notes";
        for (const auto& p : {old, young, other}) std::ofstream(p) << "x";
        for (const auto& p : {old, other}) fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(3), ec);
        check(!ec && cache::write(kept, "again") && !fs::exists(old) && fs::exists(young) && fs::exists(other),
              "an abandoned temporary is removed, a new one and other files are left");
        for (const auto& p : {young, other, kept}) fs::remove(p, ec);
        fs::remove(folder, ec);
    }
    // A file system without a sync (some network and FUSE ones): written all the same. Any other failure of it is one.
    cache::set_sync([](std::FILE*) { return EINVAL; });
    check(cache::write(path, "no sync here") && read(path) == "no sync here", "a file system without a sync");
    cache::set_sync([](std::FILE*) { return EIO; });
    check(!cache::write(path, "lost") && read(path) == "no sync here", "a sync that fails fails the write");
    cache::set_sync(nullptr);
    fs::remove(target, ec);
    fs::remove(path, ec);
    fs::remove(blocked, ec);
    fs::remove(root, ec);
    return failures ? 1 : 0;
}
