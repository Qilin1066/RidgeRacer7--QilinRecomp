// Dolphin's disc tool, fetched the first time a disc image needs it
// (disc_image.hpp): the official release from dl.dolphin-emu.org, pinned
// to one version and checked against its SHA-256 before anything in it is
// used, unpacked into <LOCALAPPDATA>/qilin/tools/dolphin-<version> (macOS:
// ~/Library/Application Support/qilin/tools/...), which every game's
// launcher shares. Nothing of Dolphin is in this repository or its
// downloads. Linux has no portable Dolphin build: there the player's own
// Dolphin is used (disc_image.cpp).
#include "disc_image.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <random>
#include <system_error>
#if defined(__APPLE__)
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#endif

#include "kit.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "tidy.hpp"
#include "process.hpp"

#if defined(_WIN32)
// The 7z decoder of the LZMA SDK (public domain, 7-Zip 25.01's C folder),
// fetched by launcher.cmake: Windows 10's own tar.exe can't read LZMA2.
extern "C" {
#include "7z.h"
#include "7zAlloc.h"
#include "7zCrc.h"
#include "7zFile.h"
}
#endif

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

#if defined(_WIN32) || defined(__APPLE__)
struct Release {
    std::string_view url;
    std::string_view sha256;
    std::uint64_t size;
};
#if defined(_WIN32)
// The x64 build (Windows on ARM runs it too).
constexpr Release kRelease{"https://dl.dolphin-emu.org/releases/2609/dolphin-2609-x64.7z",
                           "1aa25785b7d4cb76259754c5fbcdd8856857b8e7bb4e523c57a8ac56665fba75", 20'034'258};
#else
constexpr Release kRelease{"https://dl.dolphin-emu.org/releases/2609/dolphin-2609-universal.dmg",
                           "b8910a6f8710cbe93b916f5b3867a46e67e49aa8272657d282d4accae359cd6b", 41'965'559};
#endif

void remove_quietly(const fs::path& p) {
    std::error_code ec;
    remove_tree(p, ec);
}

// A folder of this launcher's own beside the final one: two launchers
// fetching at once don't write into each other's.
fs::path private_stage(const fs::path& folder) {
    const auto now = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
    const unsigned long long salt = std::random_device{}();
    return folder.parent_path() / (show(folder.filename()) + ".part-" + std::to_string(now) + "-" + std::to_string(salt));
}

#if defined(__APPLE__)
// Stages of fetches that never finished (the launcher killed, the computer switched off: the
// cleanup below never ran), each a copy of the archive and what was unpacked of it, piled up in
// the shared tools folder for good. Removed once a day old: one that young may be another
// launcher's fetch under way.
void sweep_stale_stages(const fs::path& tools) {
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(long_path(tools), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = show(it->path().filename());
        if (!name.starts_with("dolphin-") || name.find(".part-") == std::string::npos) continue;
        std::error_code age;
        const auto written = it->last_write_time(age);
        if (age || now - written < std::chrono::hours(24)) continue;
        // One whose disk image may still be mounted in it is left (removing it would reach into the volume).
        bool mount = false;
        std::error_code inner;
        for (fs::directory_iterator in(it->path(), inner), stop; !inner && in != stop; in.increment(inner))
            mount = mount || show(in->path().filename()).starts_with("mount-");
        if (mount) continue;
        remove_quietly(it->path());
    }
}
#endif
#endif

#if defined(_WIN32)
// Writes the files `wanted` (paths in the archive, '/' between names) into
// `into`, each under its own name.
std::expected<void, std::string> unpack_7z(const fs::path& archive, const std::vector<std::string_view>& wanted, const fs::path& into,
                                           const std::atomic<bool>* cancel) {
    ISzAlloc alloc{SzAlloc, SzFree};
    CFileInStream stream{};
    CLookToRead2 look{};
    File_Construct(&stream.file);
    if (InFile_OpenW(&stream.file, long_path(archive).c_str()) != 0) return std::unexpected("can't open " + show(archive));
    FileInStream_CreateVTable(&stream);
    LookToRead2_CreateVTable(&look, False);
    constexpr std::size_t kBuffer = std::size_t{1} << 18;
    look.buf = static_cast<Byte*>(ISzAlloc_Alloc(&alloc, kBuffer));
    if (!look.buf) {
        File_Close(&stream.file);
        return std::unexpected(std::string("out of memory"));
    }
    look.bufSize = kBuffer;
    look.realStream = &stream.vt;
    LookToRead2_INIT(&look)
    CrcGenerateTable();
    CSzArEx db;
    SzArEx_Init(&db);
    SRes res = SzArEx_Open(&db, &look.vt, &alloc, &alloc);
    std::string error;
    std::vector<std::string> found;  // each wanted file once: an archive naming one twice doesn't stand in for another
    UInt32 block = 0xFFFFFFFFu;  // the solid block decoded last, kept for the next file
    Byte* out = nullptr;
    std::size_t out_size = 0;
    for (UInt32 i = 0; res == SZ_OK && error.empty() && i < db.NumFiles; ++i) {
        if (cancel && cancel->load()) {  // Stop, between files (each is decoded whole)
            error = "stopped";
            break;
        }
        if (SzArEx_IsDir(&db, i)) continue;
        std::vector<UInt16> name(SzArEx_GetFileNameUtf16(&db, i, nullptr));
        SzArEx_GetFileNameUtf16(&db, i, name.data());
        std::string path;  // the names wanted are ASCII: anything else can't match
        for (const UInt16 c : name) {
            if (c == 0) break;
            path += c == '\\' ? '/' : c < 0x80 ? static_cast<char>(c) : '?';
        }
        if (std::find(wanted.begin(), wanted.end(), path) == wanted.end() || std::find(found.begin(), found.end(), path) != found.end())
            continue;
        std::size_t offset = 0, size = 0;
        res = SzArEx_Extract(&db, &look.vt, i, &block, &out, &out_size, &offset, &size, &alloc, &alloc);
        if (res != SZ_OK) break;
        const fs::path to = into / from_utf8(path.substr(path.rfind('/') + 1));
        std::ofstream file(long_path(to), std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(out + offset), static_cast<std::streamsize>(size));
        file.close();  // (a full drive may show only when the last of it is written out)
        if (!file) error = "can't write " + show(to) + " (is the drive full?)";
        found.push_back(path);
    }
    ISzAlloc_Free(&alloc, out);
    SzArEx_Free(&db, &alloc);
    ISzAlloc_Free(&alloc, look.buf);
    File_Close(&stream.file);
    if (!error.empty()) return std::unexpected(error);
    if (res != SZ_OK) return std::unexpected("its archive can't be read (7z error " + std::to_string(res) + ")");
    if (found.size() != wanted.size()) return std::unexpected(std::string("its archive doesn't hold DolphinTool and its licences"));
    return {};
}
#endif

#if defined(__APPLE__)
// Dolphin.app copied whole out of the disk image (its dolphin-tool may load
// what the app carries beside it), the image mounted read-only and hidden,
// on a mount point made for it alone (mkdtemp: never one already there, or
// a volume left mounted by an earlier try). `mounted`: set while the image
// may still be attached, so the stage isn't removed through it.
std::expected<void, std::string> unpack_dmg(const fs::path& dmg, const fs::path& into, const fs::path& stage, bool& mounted,
                                            const std::atomic<bool>* cancel) {
    const fs::path log = stage / "unpack.log";
    std::string pattern = (stage / "mount-XXXXXX").string();
    if (!mkdtemp(pattern.data())) return std::unexpected("can't make a mount point in " + show(stage) + ": " + std::strerror(errno));
    const fs::path mount = pattern;
    mounted = true;
    Command attach = tool("/usr/bin/hdiutil", {"attach", "-nobrowse", "-readonly", "-noautoopen", "-mountpoint", show(mount), show(dmg)},
                          stage, log);
    attach.build_tool = false;
    const auto attached = run(attach);
    if (!attached || *attached != 0) {
        // Nothing is mounted on an empty mount point that can be removed.
        std::error_code ec;
        if (fs::remove(mount, ec)) mounted = false;
        return std::unexpected("macOS couldn't open the disk image (hdiutil " + (attached ? describe_exit(*attached) : attached.error()) + ")");
    }
    Command copy = tool("/usr/bin/ditto", {show(mount / "Dolphin.app"), show(into / "Dolphin.app")}, stage, log);
    copy.append = true;
    copy.build_tool = false;
    // Stop ends the copy (Dolphin.app is large; it ran on to the end): the image is still ejected.
    const auto copied = run(copy, cancel);
    // Detached, forced if the first try fails (Spotlight or a virus scanner
    // still reading it); only then is the mount point (and the stage) removed.
    for (const bool force : {false, true}) {
        Command detach = tool("/usr/bin/hdiutil", {"detach", show(mount), force ? "-force" : "-quiet"}, stage, log);
        detach.append = true;
        detach.build_tool = false;
        if (const auto detached = run(detach); detached && *detached == 0) {
            std::error_code ec;
            if (fs::remove(mount, ec)) mounted = false;
            break;
        }
    }
    if (mounted) return std::unexpected("macOS couldn't eject Dolphin's disk image, mounted at " + show(mount) + ": eject it in Finder");
    if (!copied || *copied != 0)
        return std::unexpected("Dolphin.app couldn't be copied out of it (" + (copied ? describe_exit(*copied) : copied.error()) + ")");
    return {};
}
#endif

}  // namespace

fs::path fetched_dolphin_folder() {
#if defined(_WIN32) || defined(__APPLE__)
    const fs::path base = user_data_base();
    if (base.empty()) return {};
    return base / "qilin" / "tools" / ("dolphin-" + std::string(kDolphinVersion));
#else
    return {};
#endif
}

std::optional<DolphinTool> fetched_dolphin_tool() {
    const fs::path folder = fetched_dolphin_folder();
    if (folder.empty()) return std::nullopt;
#if defined(__APPLE__)
    return dolphin_at(folder / "Dolphin.app");
#else
    return dolphin_at(folder);
#endif
}

std::expected<DolphinTool, std::string> fetch_dolphin_tool(const std::atomic<bool>* cancel) {
    if (auto there = fetched_dolphin_tool()) return *there;
#if defined(_WIN32) || defined(__APPLE__)
    if (environment("QILIN_DOLPHIN_FETCH") == "0") return std::unexpected(std::string("fetching it is turned off (QILIN_DOLPHIN_FETCH=0)"));
    const fs::path folder = fetched_dolphin_folder();
    if (folder.empty()) return std::unexpected(std::string("this system names no folder for it (no LOCALAPPDATA or HOME)"));
    std::error_code ec;
    fs::create_directories(long_path(folder.parent_path()), ec);
    if (ec) return std::unexpected("can't make " + show(folder.parent_path()) + ": " + ec.message());
#if defined(_WIN32)
    // Stages an earlier launcher left (closed during the download): gone once nothing has written to
    // them for six hours.
    (void)sweep_stale(folder.parent_path(), show(folder.filename()) + ".part-", std::chrono::hours(6), false);
#else
    sweep_stale_stages(folder.parent_path());
#endif
    const fs::path stage = private_stage(folder);
    remove_quietly(stage);
    fs::create_directories(long_path(stage), ec);
    if (ec) return std::unexpected("can't make " + show(stage) + ": " + ec.message());
    struct Cleanup {
        fs::path path;
        bool keep = false;  // (macOS: Dolphin's disk image may still be mounted in it)
        ~Cleanup() {
            if (!keep) remove_quietly(path);
        }
    } cleanup{stage};
    const auto stopped = [&] { return cancel && cancel->load(); };
    const auto stopped_message = [] { return std::unexpected(std::string("stopped")); };

    // The download, or (tests, a computer offline) a copy of it already here.
    const fs::path archive = stage / from_utf8(std::string(kRelease.url.substr(kRelease.url.rfind('/') + 1)));
    if (const std::string local = environment("QILIN_DOLPHIN_ARCHIVE"); !local.empty()) {
        fs::copy_file(long_path(from_utf8(local)), long_path(archive), ec);
        if (ec) return std::unexpected("can't copy " + local + ": " + ec.message());
    } else {
        std::atomic<std::uint64_t> received{0};
        const std::atomic<bool> never{false};
        const auto got = download(std::string(kRelease.url), archive, received, cancel ? *cancel : never);
        if (stopped()) return stopped_message();
        if (!got) return std::unexpected("downloading it from " + std::string(kRelease.url) + " failed: " + got.error());
    }
    const auto size = fs::file_size(long_path(archive), ec);
    const auto digest = sha256_file(archive, cancel);
    if (stopped()) return stopped_message();
    if (ec || size != kRelease.size || !digest || *digest != kRelease.sha256)
        return std::unexpected("the download from " + std::string(kRelease.url) + " isn't the file this launcher expects (" +
                               (ec ? ec.message() : std::to_string(size) + " bytes" + (digest ? ", SHA-256 " + *digest : std::string())) +
                               "), so it wasn't used");

    const fs::path unpacked = stage / "dolphin";
    fs::create_directories(long_path(unpacked), ec);
    if (ec) return std::unexpected("can't make " + show(unpacked) + " (" + ec.message() + ")");
#if defined(_WIN32)
    if (const auto done = unpack_7z(archive,
                                    {"Dolphin-x64/DolphinTool.exe", "Dolphin-x64/COPYING", "Dolphin-x64/Licenses/GPL-2.0-or-later.txt",
                                     "Dolphin-x64/Licenses/BSD-3-Clause.txt", "Dolphin-x64/Licenses/MIT.txt", "Dolphin-x64/Licenses/CC0-1.0.txt"},
                                    unpacked, cancel); !done) {
        if (stopped()) return stopped_message();
        return std::unexpected("unpacking it failed: " + done.error());
    }
#else
    if (const auto done = unpack_dmg(archive, unpacked, stage, cleanup.keep, cancel); !done) {
        if (stopped() && !cleanup.keep) return stopped_message();
        return std::unexpected("unpacking it failed: " + done.error());
    }
#endif
    (void)write_file(unpacked / "SOURCE.txt",
                     "Dolphin's disc tool, downloaded by the QilinRecomp launcher to read disc images on this computer.\n"
                     "Dolphin " + std::string(kDolphinVersion) + ", from " + std::string(kRelease.url) + "\nSHA-256 " +
                         std::string(kRelease.sha256) + "\nDolphin is free software under the GNU GPL, version 2 or later (COPYING, GPL-2.0-or-later.txt); "
                         "its source: https://github.com/dolphin-emu/dolphin\n");
    // Stopped while it unpacked: not put in place (the stage goes with the cleanup).
    if (stopped()) return stopped_message();
    // Into place in one rename; another launcher's copy that got there first is as good.
    fs::rename(long_path(unpacked), long_path(folder), ec);
    if (auto there = fetched_dolphin_tool()) return *there;
    // One there without its tool (a virus scanner took DolphinTool, or an
    // older launcher was stopped while putting it there) would otherwise
    // block every fetch: moved aside in one rename (to go with the stage), then this one in its place.
    if (std::error_code aside; ec && fs::exists(long_path(folder), aside)) {
        fs::rename(long_path(folder), long_path(stage / "broken"), aside);
        if (!aside) {
            fs::rename(long_path(unpacked), long_path(folder), ec);
            if (auto there = fetched_dolphin_tool()) return *there;
        }
    }
    return std::unexpected("it couldn't be put in " + show(folder) + (ec ? ": " + ec.message() : std::string()));
#else
    (void)cancel;
    return std::unexpected(std::string("Dolphin has no portable build for this system to download"));
#endif
}

}  // namespace qilin::launcher
