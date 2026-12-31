// Disc images unpacked into a folder: by the player's Dolphin, or by the kit's own recompiler (disc_image.hpp).
#include "disc_image.hpp"

#include "build.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <future>
#include <map>
#include <system_error>
#include <thread>

#include "files_folder.hpp"
#include "hash.hpp"
#include "input.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

// In the long form on Windows: a disc image or Dolphin deeper than 260 characters was taken
// for missing, though the kit's tools read it.
bool is_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(long_path(p), ec);
}
bool is_folder(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(long_path(p), ec);
}

// The tool's own names on this system.
std::vector<std::string> tool_names() {
#if defined(_WIN32)
    return {"DolphinTool.exe"};
#else
    return {"dolphin-tool", "DolphinTool"};
#endif
}

// DolphinTool in `folder`, if it is there.
std::optional<DolphinTool> tool_in(const fs::path& folder) {
    for (const std::string& name : tool_names())
        if (const fs::path p = folder / from_utf8(name); is_file(p)) return DolphinTool{p, {}};
    return std::nullopt;
}

// The file the player's choice of Dolphin is remembered in (one for the
// download's games).
fs::path remembered_file(const Kit& kit) { return kit.shared_user() / "dolphin-tool.txt"; }

std::optional<DolphinTool> flatpak_dolphin() {
#if defined(__linux__)
    const std::string app = "org.DolphinEmu.dolphin-emu";
    const fs::path home = from_utf8(environment("HOME"));
    const bool installed = is_folder(fs::path("/var/lib/flatpak/app") / app) || (!home.empty() && is_folder(home / ".local/share/flatpak/app" / app));
    if (!installed) return std::nullopt;
    for (const char* flatpak : {"/usr/bin/flatpak", "/usr/local/bin/flatpak"})
        if (is_file(flatpak)) return DolphinTool{flatpak, {"run", "--command=dolphin-tool", "--filesystem=host", app}};
#endif
    return std::nullopt;
}

// The folders in `base` whose names start with "dolphin" (any case), and the
// Dolphin-x64 inside each, newest-named first: where Windows' "Extract All"
// puts Dolphin's download ("Downloads/dolphin-2509-x64/Dolphin-x64"), and
// winget's package folder. One level only, and at most a few hundred entries
// looked at, so a full Downloads folder costs nothing noticeable.
[[maybe_unused]] void add_dolphin_folders(std::vector<fs::path>& out, const fs::path& base) {  // used on Windows
    std::error_code ec;
    std::vector<fs::path> found;
    int looked = 0;
    for (auto it = fs::directory_iterator(long_path(base), fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator() && looked < 512; it.increment(ec), ++looked) {
        const fs::path name = it->path().filename();
        // Its own error code: one unreadable entry ended the whole search (the loop's ec), and the
        // Dolphin folders after it weren't found.
        std::error_code entry_ec;
        if (lower(show(name)).starts_with("dolphin") && it->is_directory(entry_ec)) found.push_back(base / name);
    }
    std::sort(found.begin(), found.end(), [](const fs::path& a, const fs::path& b) { return show(a.filename()) > show(b.filename()); });
    for (const fs::path& folder : found) {
        out.push_back(folder);
        out.push_back(folder / "Dolphin-x64");
    }
}

// Where Dolphin installs (or is commonly unpacked to: Windows' download is a
// folder that goes anywhere).
std::vector<fs::path> install_places() {
    std::vector<fs::path> out;
    const auto from_env = [&](const char* name, std::initializer_list<const char*> subs) {
        const std::string base = environment(name);
        if (base.empty()) return;
        for (const char* sub : subs) out.push_back(from_utf8(base) / from_utf8(sub));
    };
#if defined(_WIN32)
    from_env("ProgramFiles", {"Dolphin", "Dolphin-x64", "Dolphin Emulator"});
    from_env("ProgramFiles(x86)", {"Dolphin", "Dolphin-x64"});
    from_env("LOCALAPPDATA", {"Programs/Dolphin", "Programs/Dolphin-x64", "Dolphin", "Dolphin-x64"});
    from_env("USERPROFILE", {"scoop/apps/dolphin/current", "scoop/apps/dolphin-dev/current", "Dolphin-x64", "Downloads/Dolphin-x64",
                             "Desktop/Dolphin-x64", "Documents/Dolphin-x64", "Dolphin"});
    out.emplace_back("C:/Dolphin-x64");
    out.emplace_back("C:/Dolphin");
    // A folder named dolphin-something directly in one of these folders.
    const auto search_env = [&](const char* name, std::initializer_list<const char*> subs) {
        const std::string base = environment(name);
        if (base.empty()) return;
        for (const char* sub : subs) add_dolphin_folders(out, *sub ? from_utf8(base) / from_utf8(sub) : from_utf8(base));
    };
    search_env("USERPROFILE", {"Downloads", "Desktop", "Documents", ""});
    search_env("ProgramFiles", {""});
    search_env("LOCALAPPDATA", {"Programs", "Microsoft/WinGet/Packages"});
    add_dolphin_folders(out, "C:/");
#elif defined(__APPLE__)
    out.emplace_back("/Applications/Dolphin.app/Contents/MacOS");
    from_env("HOME", {"Applications/Dolphin.app/Contents/MacOS"});
#else
    out.emplace_back("/usr/games");
    out.emplace_back("/usr/local/games");
    from_env("HOME", {".local/bin"});  // a Dolphin built and installed for this user
#endif
    return out;
}

std::uint32_t big_endian(const unsigned char* p) {
    return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3];
}

// The disc's ID from sys/boot.bin ("RSPE01"), if it reads as one.
std::optional<std::string> disc_id(const fs::path& folder) {
    std::ifstream in(long_path(folder / "sys" / "boot.bin"), std::ios::binary);
    std::array<char, 6> id{};
    if (!in.read(id.data(), id.size())) return std::nullopt;
    for (const char c : id)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return std::nullopt;
    return std::string(id.data(), id.size());
}

struct ImageInfo {
    fs::path path;
    std::uint64_t size;
    fs::file_time_type time;
    std::optional<FileStamp> stamp;  // where it settles whether the image changed (see same_input)
    bool plain;                      // size and write time do: a drive without change times (FAT), and it wasn't written just now
    std::vector<ImageInfo> more;     // a split image's other parts (`size` is this file's own)
    std::uint64_t whole_size() const {
        std::uint64_t total = size;
        for (const ImageInfo& part : more) total += part.size;
        return total;
    }
};

std::expected<ImageInfo, std::string> file_info(const fs::path& image) {
    std::error_code ec;
    const fs::path absolute = fs::absolute(image, ec);
    const std::string name = show(image.filename());
    if (ec) return std::unexpected("Can't resolve " + name + "'s path (" + ec.message() + ").");
    const auto native = long_path(absolute);
    if (!fs::is_regular_file(native, ec)) return std::unexpected("Can't read " + name + " as a regular disc image.");
    const auto size = fs::file_size(native, ec);
    if (ec) return std::unexpected("Can't read " + name + "'s size (" + ec.message() + ").");
    const auto time = fs::last_write_time(native, ec);
    if (ec) return std::unexpected("Can't read " + name + "'s modification time (" + ec.message() + ").");
    // As FileDigests: only for a file last changed over two seconds ago. (A
    // .cue or .gdi names other files, which its own stamp says nothing of.)
    auto stamp = file_stamp(absolute);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string ext = lower(show(absolute.extension()));
    const bool sheet = ext == ".cue" || ext == ".gdi";
    const bool plain = !stamp && !sheet && time + std::chrono::seconds(4) < fs::file_time_type::clock::now();
    if (stamp && (stamp->newest + 2 >= now || sheet)) stamp.reset();
    return ImageInfo{absolute, size, time, std::move(stamp), plain, {}};
}

std::expected<ImageInfo, std::string> image_info(const fs::path& image) {
    auto info = file_info(image);
    if (!info) return info;
    for (const fs::path& part : image_parts(info->path)) {
        if (part == info->path) continue;
        auto other = file_info(part);
        if (!other) return other;
        info->more.push_back(std::move(*other));
    }
    return info;
}

bool unchanged(const ImageInfo& before) {
    const auto after = image_info(before.path);
    if (!after || before.size != after->size || before.time != after->time || before.more.size() != after->more.size()) return false;
    for (std::size_t i = 0; i < before.more.size(); ++i)
        if (before.more[i].size != after->more[i].size || before.more[i].time != after->more[i].time) return false;
    return true;
}

bool stopped(const std::atomic<bool>* cancel) { return cancel && cancel->load(); }

std::unexpected<std::string> stopped_message() { return std::unexpected(std::string(kPreparationStopped)); }

// The image's identity through the remembered digests (input-hashes.txt, as the build's): each
// choice of an image, and each RecompLauncher prepare, read the whole image (gigabytes) to find the
// folder it was already unpacked into. A changed image has a new stamp, so it is read again.
std::expected<std::string, std::string> extraction_input(const Kit& kit, const ImageInfo& info, const std::atomic<bool>* cancel,
                                                        std::atomic<std::uint64_t>* read = nullptr) {
    FileDigests digests(kit.user / "input-hashes.txt");
    auto identity = build_input_identity(info.path, cancel, &digests, read);
    // (A split image's other parts: another second half is another disc.)
    std::vector<std::expected<std::string, std::string>> parts;
    if (identity)
        for (const ImageInfo& part : info.more) parts.push_back(digests.digest(part.path, cancel, read));
    if (identity) digests.save();
    if (stopped(cancel)) return stopped_message();
    if (!identity) return std::unexpected(image_unreadable(info.path, identity.error()));
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const ImageInfo& part = info.more[i];
        const auto& digest = parts[i];
        if (!digest) return std::unexpected(image_unreadable(part.path, digest.error()));
        *identity += "\npart " + *digest;
    }
    if (!unchanged(info)) return std::unexpected(std::string("The disc image changed while it was being read. Choose it again."));
    return identity;
}

// A step's numbers before its name: the window reads them the other way round.
void begin_step(PrepareProgress* progress, PrepareProgress::Step step, std::uint64_t total) {
    if (!progress) return;
    progress->step = PrepareProgress::Step::None;
    progress->done = 0;
    progress->total = total;
    progress->step = step;
}

bool same_input(const Kit& kit, const ImageInfo& info, std::string_view expected, const std::atomic<bool>* cancel, PrepareProgress* progress = nullptr) {
    // The stamp taken before the image was first read still holds: it is the
    // same, without reading gigabytes again. (On a drive that keeps no change
    // time, its size and write time: an image copied over it within these
    // minutes brings its own.)
    const auto same = [](const ImageInfo& file) {
        if (file.plain) {
            std::error_code ec;
            const auto native = long_path(file.path);
            return fs::file_size(native, ec) == file.size && !ec && fs::last_write_time(native, ec) == file.time && !ec;
        }
        const auto now = file.stamp ? file_stamp(file.path) : std::nullopt;
        return now && now->key == file.stamp->key;
    };
    if (same(info) && std::ranges::all_of(info.more, same)) return true;
    begin_step(progress, PrepareProgress::Step::Checking, info.whole_size());
    const auto current = extraction_input(kit, info, cancel, progress ? &progress->done : nullptr);
    return current && *current == expected;
}

void remove_quietly(const fs::path& p) {
    std::error_code ec;
    remove_tree(p, ec);
}

constexpr std::string_view kStagePrefix = ".extract-";
constexpr const char* kStageGivenUp = "stopped.txt";  // in a stage nobody works on any more (RemoveStage)

// A stage that couldn't be removed (a file in it still open, a scanner
// reading it) is said in cleanup.log beside it, as it can hold gigabytes; the
// next unpacking a day on removes it (remove_stale_stages).
void remove_stage(const fs::path& stage) {
    std::error_code ec;
    remove_tree(stage, ec);
    if (!ec) return;
    (void)write_file(stage.parent_path() / "cleanup.log",
                     "Couldn't remove " + show(stage) + " (" + ec.message() + "): it goes at an unpacking after a day, or remove it yourself.\n");
}

// Stages given up, or a day old or more: a launcher closed, killed or stopped by a crash
// while it unpacked, whose stage would otherwise stay (gigabytes for a Wii
// disc). A stage in use is younger: an unpacking takes minutes.
void remove_stale_stages(const fs::path& discs) {
    const auto now = fs::file_time_type::clock::now();
    std::error_code ec;
    std::vector<fs::path> stale;
    for (auto it = fs::directory_iterator(long_path(discs), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const std::string name = show(it->path().filename());
        std::error_code age;
        if (!name.starts_with(kStagePrefix) || !it->is_directory(age) || it->is_symlink(age)) continue;
        const auto written = fs::last_write_time(it->path(), age);
        if ((!age && now - written >= std::chrono::hours(24)) || fs::exists(it->path() / kStageGivenUp, age)) stale.push_back(discs / it->path().filename());
    }
    for (const fs::path& stage : stale) remove_stage(stage);
}

// Every extractor owns its output path, even across launcher instances.
std::expected<fs::path, std::string> extraction_stage(const fs::path& discs) {
    static std::atomic<unsigned> serial{0};
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto stage = discs / (std::string(kStagePrefix) + std::to_string(ticks) + "-" + std::to_string(serial.fetch_add(1)));
        std::error_code ec;
        if (fs::create_directory(long_path(stage), ec)) return stage;
        if (ec && ec != std::errc::file_exists) return std::unexpected("Can't make the folder " + show(stage) + ": " + ec.message() + ".");
    }
    return std::unexpected("Can't reserve a temporary extraction folder in " + show(discs) + ".");
}

struct RemoveStage {
    const fs::path& path;
    std::shared_future<void> writing{};  // a file in it still being written after a Stop (Settling): removed once that is done
    ~RemoveStage() {
        if (!writing.valid()) {
            remove_stage(path);
            return;
        }
        std::ofstream(long_path(path / kStageGivenUp)) << "stopped\n";  // (the launcher may be closed before then)
        std::thread([at = fs::path(path), last = writing] {
            last.wait();
            remove_stage(at);
        }).detach();
    }
};

constexpr std::uint64_t kMB = std::uint64_t{1} << 20;
constexpr std::size_t kDeepest = 80;  // characters from a disc's folder to its files, at most

// What unpacking `image` needs free, with room to spare: a WBFS, CISO or
// scrubbed image holds about what it unpacks to, a compressed one (RVZ,
// WIA, GCZ) up to twice that, and a full ISO is its size at most.
std::uint64_t space_needed(std::uint64_t size, bool compressed) {
    constexpr auto reserve = 256 * kMB;
    const std::uint64_t copies = compressed ? 2 : 1;
    if (size > (UINT64_MAX - reserve) / copies) return UINT64_MAX;
    return size * copies + reserve;
}

// The size of the disc a compressed image holds, from its header (GCZ: little-endian at 16; WIA
// and RVZ: big-endian at 0x24), if it gives a plausible one: what an unpacked folder holds at most.
std::optional<std::uint64_t> disc_size_of(const fs::path& image) {
    std::ifstream in(long_path(image), std::ios::binary);
    std::array<unsigned char, 0x2C> h{};
    if (!in.read(reinterpret_cast<char*>(h.data()), static_cast<std::streamsize>(h.size()))) return std::nullopt;
    std::uint64_t size = 0;
    if (h[0] == 0x01 && h[1] == 0xC0 && h[2] == 0x0B && h[3] == 0xB1) {  // GCZ: 0xB10BC001, little-endian
        for (int i = 7; i >= 0; --i) size = size << 8 | h[16 + static_cast<std::size_t>(i)];
    } else if ((h[0] == 'W' && h[1] == 'I' && h[2] == 'A' && h[3] == 1) || (h[0] == 'R' && h[1] == 'V' && h[2] == 'Z' && h[3] == 1)) {
        size = std::uint64_t{big_endian(h.data() + 0x24)} << 32 | big_endian(h.data() + 0x28);
    } else {
        return std::nullopt;
    }
    constexpr std::uint64_t kLargestDisc = 8'600'000'000;  // a dual-layer Wii disc, and some
    if (size == 0 || size > kLargestDisc) return std::nullopt;
    return size;
}

// What unpacking the image `info` names needs free: for a compressed one, its disc's size when
// its header gives it. Twice the image's size, which was all that was asked before, is too little
// for an RVZ or GCZ of a disc that is mostly padding (a fifth of the disc's size, or less): the
// drive was taken as having room, and filled up halfway through the unpacking, where the other
// place (beside the image) had room.
std::uint64_t space_for(const ImageInfo& info, bool compressed) {
    if (compressed)
        if (const auto disc = disc_size_of(info.path)) return space_needed(std::max(*disc, info.size), false);
    return space_needed(info.size, compressed);
}

// "1.4 GB"
std::string gigabytes(std::uint64_t bytes) {
    constexpr std::uint64_t kTenth = 1024 * kMB / 10;
    const std::uint64_t tenths = bytes / kTenth + ((bytes % kTenth + kTenth / 2) / kTenth);
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " GB";
}

// Where unpacked discs go: the data folder's discs, or (the data folder's
// drive too full) a "QilinRecomp discs" folder beside the image, on its drive.
std::vector<fs::path> disc_places(const Kit& kit, const fs::path& image) {
    std::error_code ec;
    const fs::path preferred = fs::absolute(kit.discs(), ec);
    std::vector<fs::path> out{ec ? kit.discs() : preferred};
    const fs::path beside = fs::absolute(image, ec).parent_path() / "QilinRecomp discs";
    if (!ec && beside != out.front()) out.push_back(beside);
    return out;
}

// `p`, or the nearest folder around it that is there.
fs::path existing_parent(const fs::path& p, std::error_code& ec) {
    fs::path probe = p;
    while (!probe.empty() && !fs::exists(long_path(probe), ec) && !ec && probe.has_parent_path() &&
           probe.parent_path() != probe) probe = probe.parent_path();
    return probe;
}

// The first of `places` with room for `need` bytes, made; or why there is none.
// `build`: what the build that follows takes in `work`, needed too on its drive only.
std::expected<fs::path, std::string> place_with_room(const std::vector<fs::path>& places, std::uint64_t need, std::string what,
                                                     std::uint64_t build = 0, const fs::path& work = {}) {
    std::error_code work_error;
    const fs::path work_probe = build ? existing_parent(work, work_error) : fs::path{};
    std::uint64_t least = UINT64_MAX;  // of the places' needs, for the message
    std::string blocked, where;        // where: those that could be used but for their room
    for (const fs::path& place : places) {
        std::error_code ec;
        remove_stale_stages(place);  // (before its room is asked: they can be what fills the drive)
        // Check the nearest existing parent before making anything.
        const fs::path probe = existing_parent(place, ec);
        if (ec || !fs::is_directory(long_path(probe), ec)) {
            blocked = "Can't use the folder " + show(place) + (ec ? ": " + ec.message() : ": it isn't a directory") + ".";
            continue;
        }
        const std::uint64_t wanted = build && need <= UINT64_MAX - build && same_drive(probe, work_probe) ? need + build : need;
        if (room_at(probe) < wanted) {
            least = std::min(least, wanted);
            const std::string drive = show(place.root_name().empty() ? place : place.root_name());
            if (where != drive) where += (where.empty() ? "" : " or ") + drive;  // (once, where both places are on one drive)
            continue;
        }
        fs::create_directories(long_path(place), ec);
        if (!ec) return place;
        blocked = "Can't make the folder " + show(place) + ": " + ec.message() + ".";
    }
    // (Room can be made; a drive that can't be written, the image's own perhaps, is no help to be told of.)
    if (where.empty()) return std::unexpected(blocked);
    if (least > need) what += " and building the game";
    return std::unexpected(what + " needs about " + gigabytes(least) + " free on " + where + ". Make room and choose it again.");
}

// What was unpacked didn't all get onto the drive.
std::string not_all_written(const fs::path& image, const fs::path& place, std::uint64_t bytes) {
    return "What comes out of " + show(image.filename()) + " couldn't all be written to " + show(place.root_name().empty() ? place : place.root_name()) +
           ": the drive is full, or was taken out. It needs about " + gigabytes(bytes) + " free there: make room and choose the image again.";
}

// How much of a folder is written so far. (Windows' list of a folder has a file's size only once the file is closed.)
std::uint64_t written_so_far(const fs::path& root) {
    std::uint64_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(long_path(root), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry;
        if (!it->is_regular_file(entry)) continue;
        auto size = it->file_size(entry);
        if (!entry && !size) size = fs::file_size(it->path(), entry);
        if (!entry) total += size;
    }
    return total;
}

bool nonempty_folder(const fs::path& path) {
    std::error_code ec;
    return fs::directory_iterator(long_path(path), ec) != fs::directory_iterator{} && !ec;
}

// Beside an unpacked folder: every file's size and name, as they were written (disc_damage).
fs::path files_note(const fs::path& folder) {
    fs::path note = folder;
    note += ".files.txt";
    return note;
}

void write_files_note(const fs::path& folder) {
    std::error_code ec;
    const fs::path root = long_path(folder);
    std::string text;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec) || ec) continue;
        const auto size = it->file_size(ec);
        if (ec) break;
        std::string name = show(it->path().lexically_relative(root));
        std::replace(name.begin(), name.end(), '\\', '/');
        text += std::to_string(size) + "\t" + name + "\n";
    }
    if (!ec) (void)write_file(files_note(folder), text);  // (without it the folder is taken as it is, as an earlier launcher's)
}

// An unpacked folder that holds what was written into it.
bool whole_folder(const fs::path& folder) { return nonempty_folder(folder) && disc_damage(folder).empty(); }

bool has_extension(const std::vector<std::string>& extensions, const fs::path& path) {
    std::string ext = lower(show(path.extension()));
    if (ext.starts_with('.')) ext.erase(0, 1);
    for (const std::string& e : extensions)
        if (e == ext) return true;
    return false;
}

// "wbfs": a path's extension, lower case, without its dot.
std::string ext_of(const fs::path& path) {
    std::string ext = lower(show(path.extension()));
    if (ext.starts_with('.')) ext.erase(0, 1);
    return ext;
}

template <typename IsWhole>
std::optional<fs::path> cached_disc(const std::vector<fs::path>& places, std::string_view source, IsWhole is_whole) {
    for (const fs::path& place : places) {
        std::error_code ec;
        for (auto it = fs::directory_iterator(long_path(place), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            const fs::path marker = it->path();
            if (marker.extension() != ".txt" || marker.stem().extension() != ".source") continue;
            const fs::path folder = place / marker.stem().stem();
            if (const auto text = read_file(marker, 64 * 1024); text && *text == source && is_whole(folder)) return folder;
        }
    }
    return std::nullopt;
}

// Moves an unpacked folder out of its place in one rename, into `aside`
// (which must not exist yet). Only a folder that was there whole ever
// appears under a disc's name (it is renamed into place), and the launcher
// never deletes one there file by file: a folder under a disc's name is
// whole, or damaged by something else, and is never one half-deleted, so
// another launcher finding it can judge it by its contents alone.
bool move_aside(const fs::path& folder, const fs::path& aside) {
    std::error_code ec;
    fs::rename(long_path(folder), long_path(aside), ec);
    return !ec;
}

// Puts a folder just unpacked under its own name. On Windows that fails while
// an antivirus or the search indexer reads one of the new files, as they do
// for some seconds after gigabytes were written: tried again for up to twenty,
// rather than throwing minutes of unpacking away. Not when the name is taken,
// nor when the drive has gone with the folder.
void move_into_place(const fs::path& data, const fs::path& folder, const std::atomic<bool>* cancel, std::error_code& ec) {
    ec.clear();
    fs::rename(long_path(data), long_path(folder), ec);
#if defined(_WIN32)
    for (int tries = 0; ec && tries < 80 && !stopped(cancel); ++tries) {
        std::error_code there;
        if (fs::exists(long_path(folder), there) || !fs::exists(long_path(data), there)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        ec.clear();
        fs::rename(long_path(data), long_path(folder), ec);
    }
#else
    (void)cancel;
#endif
}

// Removes an unpacked folder and what is written about it beside it. One
// that can't be moved (a file in it open, on Windows) stays, as it was.
void forget_folder(const fs::path& folder) {
    const auto trash = extraction_stage(folder.parent_path());
    if (!trash) return;
    const RemoveStage cleanup{*trash};
    if (!move_aside(folder, *trash / "forgotten")) return;
    std::error_code ec;
    for (const char* suffix : {".source.txt", ".image.txt", ".files.txt"})
        fs::remove(long_path(folder.parent_path() / (show(folder.filename()) + suffix)), ec);
}

// The folders unpacked earlier from the same image file for the same reader
// (`image`, written beside each as <folder>.image.txt), apart from `kept`: a
// changed or repaired image is unpacked again, and the copy it replaces
// (gigabytes for a Wii disc) goes, as when a disc's folder was replaced in
// place. Another image's folders, even of the same disc, stay.
void forget_replaced(const std::vector<fs::path>& places, const fs::path& kept, std::string_view image) {
    for (const fs::path& place : places) {
        std::error_code ec;
        std::vector<fs::path> replaced;
        for (auto it = fs::directory_iterator(long_path(place), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            const fs::path marker = it->path();
            if (marker.extension() != ".txt" || marker.stem().extension() != ".image") continue;
            const fs::path folder = place / marker.stem().stem().filename();
            if (folder == kept) continue;
            if (const auto text = read_file(place / marker.filename(), 64 * 1024); text && *text == image) replaced.push_back(folder);
        }
        for (const fs::path& folder : replaced) forget_folder(folder);
    }
}

// Beside an unpacked folder: where its image is (`image`, as forget_replaced compares it). Written again
// when the image was found somewhere else, or another one put in its old place would take the folder away.
void note_image(const fs::path& folder, std::string_view image) {
    const fs::path note = folder.parent_path() / (show(folder.filename()) + ".image.txt");
    if (const auto text = read_file(note, 64 * 1024); !text || *text != image) (void)write_file(note, image);
}

// `unwritten`: what to say when the drive didn't take it all.
template <typename IsWhole>
std::expected<fs::path, std::string> publish_disc(const fs::path& data, RemoveStage& stage, const fs::path& discs,
                                                const std::string& key, std::string_view source, std::string_view image,
                                                const std::vector<fs::path>& places, IsWhole is_whole, const std::string& unwritten,
                                                const std::atomic<bool>* cancel, PrepareProgress* progress = nullptr) {
    fs::path folder = discs / key;
    fs::path marker = discs / (key + ".source.txt");
    const auto reusable = [&] {
        const auto established = read_file(marker, 64 * 1024);
        return established && *established == source && is_whole(folder);
    };
    if (reusable()) {
        note_image(folder, image);
        return folder;
    }
    if (progress) begin_step(progress, PrepareProgress::Step::Settling, folder_size(data));
    Settling settling = settle_on_disk(data, 0, cancel, progress ? &progress->done : nullptr);
    stage.writing = std::move(settling.writing);
    if (stopped(cancel)) return stopped_message();
    if (!settling.failed.empty()) return std::unexpected(unwritten);
    std::error_code ec;
    move_into_place(data, folder, cancel, ec);
    bool placed = !ec;  // the folder is this stage's, not another prepare's that got there first
    if (ec && stopped(cancel)) return stopped_message();
    // Already there: the same contents (the key says so), whole, from
    // another launcher or prepare that got there first and may not have
    // written its marker yet. Used, and this copy goes with the stage.
    if (ec && is_whole(folder)) ec.clear();
    else if (ec && move_aside(folder, stage.path / "replaced")) {
        // An earlier unpacking of the same contents that is no longer whole
        // (a file in it changed or went): taken away in one rename (to go
        // with this stage), and this one put in its place.
        fs::rename(long_path(data), long_path(folder), ec);
        placed = !ec;
        if (ec && is_whole(folder)) ec.clear();  // another one got there in between
    }
    if (ec) {
        // Still there (a file in it open): kept, and this one beside it. The suffix belongs to this stage.
        const std::string alternate = key + "-" + show(stage.path.filename()).substr(kStagePrefix.size());
        folder = discs / alternate;
        marker = discs / (alternate + ".source.txt");
        move_into_place(data, folder, cancel, ec);
        if (ec && stopped(cancel)) return stopped_message();
        if (std::error_code gone; ec && !fs::exists(long_path(data), gone)) return std::unexpected(unwritten);
        if (ec) return std::unexpected("Can't move the extracted disc to " + show(folder) + ": " + ec.message() + ".");
        placed = true;
    }
    // Without its notes the folder is never reused nor forgotten: each retry (a full drive) left
    // another unpacked disc of gigabytes behind. It goes, and the reason is said.
    // A note another prepare of the same contents wrote meanwhile is as good as this one's.
    const auto note = [](const fs::path& at, std::string_view text) {
        auto written = write_file(at, text);
        if (!written) {
            if (const auto there = read_file(at, 64 * 1024); there && *there == text) written = std::expected<void, std::string>{};
        }
        return written;
    };
    write_files_note(folder);  // (the sizes first: the other two say that it is whole)
    const auto noted = note(marker, source);
    const auto named = noted ? note(discs / (show(folder.filename()) + ".image.txt"), image) : noted;
    if (!noted || !named) {
        // Only a folder this stage put there goes: one another prepare published is theirs, in use.
        if (placed) {
            remove_quietly(folder);
            std::error_code removed;
            fs::remove(long_path(marker), removed);
        }
        return std::unexpected("Can't note the unpacked disc in " + show(discs) + " (" + (!noted ? noted.error() : named.error()) +
                               "). Is the drive full?");
    }
    forget_replaced(places, folder, image);
    return folder;
}

// What the files in an image take unpacked, in bytes, as the kit's recompiler
// says it (`{qilin} extract <image> --size`, one number). Nothing from one that can't.
std::optional<std::uint64_t> files_size(const Kit& kit, const fs::path& image, const std::atomic<bool>* cancel) {
    std::error_code ec;
    fs::create_directories(long_path(kit.user), ec);
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path answer = kit.user / ("image-size-" + std::to_string(tick) + ".tmp");
    const auto code = run(for_build(tool(kit.qilin(), {"extract", show(path_for_tools(image)), "--size"}, kit.user, answer)), cancel);
    const auto text = read_file(answer, 4096);
    fs::remove(long_path(answer), ec);
    if (!code || *code != 0 || !text) return std::nullopt;
    const std::string_view number = trim(*text);
    std::uint64_t bytes = 0;
    const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), bytes);
    if (error != std::errc{} || end != number.data() + number.size() || !bytes) return std::nullopt;
    return bytes;
}

// extract_disc_images: the kit's own recompiler unpacks the image
// (`{qilin} extract <image> --out <folder>`, exit 0 when the folder is
// whole) into discs/<key>, keyed by the source contents and the kit's extractor.
std::expected<fs::path, std::string> extract_disc_image(const Kit& kit, const fs::path& image, const std::atomic<bool>* cancel,
                                                        PrepareProgress* progress) {
    const auto info = image_info(image);
    if (!info) return std::unexpected(info.error());
    begin_step(progress, PrepareProgress::Step::Reading, info->whole_size());
    const auto input_identity = extraction_input(kit, *info, cancel, progress ? &progress->done : nullptr);
    if (!input_identity) return std::unexpected(input_identity.error());
    const std::string name = show(info->path.filename());
    const auto extractor = sha256_file(kit.qilin(), cancel);
    if (stopped(cancel)) return stopped_message();
    if (!extractor) return std::unexpected(unreadable_kit_file(kit.qilin(), extractor.error()));
    const std::string from = "qilin-extract\n" + sha256_hex(kit.game) + "\n" + *extractor + "\n" + *input_identity + "\n";
    const std::string key = sha256_hex(from).substr(0, 16);
    const std::vector<fs::path> places = disc_places(kit, image);
    const std::string image_record = "qilin-extract\n" + kit.game + "\n" + show(info->path) + "\n";
    if (const auto cached = cached_disc(places, from, whole_folder); cached && unchanged(*info)) {
        note_image(*cached, image_record);
        return *cached;
    }
    // The build comes after it, on the download's drive: where that is the same
    // one, room for both, or the build would stop after minutes of unpacking.
    std::error_code built;
    const std::uint64_t build = fs::exists(long_path(kit.game_exe()), built) ? 0 : kit.build_space_mb * kMB;
    // An image is mostly larger than the files in it: what they need, where the recompiler can say.
    const auto exact = files_size(kit, info->path, cancel);
    if (stopped(cancel)) return stopped_message();
    // (A compressed image unpacks to up to twice its size, as for the other two ways: its own size says nothing
    // of what comes out, and an RVZ, WIA, GCZ or CHD extraction could start on a drive it then filled.)
    const std::string kind = lower(show(image.extension()));
    const bool compressed = kind == ".rvz" || kind == ".wia" || kind == ".gcz" || kind == ".chd";
    const std::uint64_t need = compressed ? (exact ? space_needed(*exact, false) : space_needed(info->whole_size(), true))
                                          : space_needed(std::min(info->whole_size(), exact.value_or(UINT64_MAX)), false);
    const auto discs = place_with_room(places, need, "Extracting " + name, build, kit.work);
    if (!discs) return std::unexpected(discs.error());
    const auto stage = extraction_stage(*discs);
    if (!stage) return std::unexpected(stage.error());
    RemoveStage cleanup{*stage};
    const fs::path staging = *stage / "output";
    Command command = for_build(tool(kit.qilin(), {"extract", show(path_for_tools(info->path)), "--out", show(path_for_tools(staging, kDeepest))}, *discs, *stage / "extract.log"));
    command.err = *stage / "extract-errors.log";
    std::expected<unsigned long, std::string> code;
    {
        // What it has written so far, for the player (looked at twice a second).
        std::atomic<bool> extracted{false};
        std::thread watcher;
        if (progress) {
            begin_step(progress, PrepareProgress::Step::Extracting, exact.value_or(0));
            watcher = std::thread([&] {
                for (int tick = 0; !extracted; ++tick) {
                    if (tick % 10 == 0) progress->done = written_so_far(staging);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            });
        }
        code = run(command, cancel);
        extracted = true;
        if (watcher.joinable()) watcher.join();
    }
    if (stopped(cancel)) return stopped_message();
    if (!code) return std::unexpected("The disc extractor couldn't start: " + code.error() + ".");
    // Keep the conventional logs for the player, and read only this attempt's diagnostics.
    for (const auto& log : {command.out, command.err})
        if (const auto content = read_file(log, 4 * 1024 * 1024)) (void)write_file(*discs / log.filename(), *content);
    if (*code != 0 || !nonempty_folder(staging)) {
        const std::string said = std::string(trim(tail(command.err, 3)));
        if (const std::string advice = extraction_advice(info->path, said, *discs, need); !advice.empty())
            return std::unexpected(advice);
        return std::unexpected("Couldn't extract " + name + " (" + (*code == 0 ? std::string("it gave no files") : describe_exit(*code)) + ")." +
                               (said.empty() ? "" : " " + said) + " See " +
                               show(*discs / command.out.filename()) + ".");
    }
    if (!same_input(kit, *info, *input_identity, cancel, progress)) {
        if (stopped(cancel)) return stopped_message();
        return std::unexpected("The disc image changed while it was being extracted. Choose it again.");
    }
    return publish_disc(staging, cleanup, *discs, key, from, image_record, places, whole_folder, not_all_written(info->path, *discs, need), cancel, progress);
}

// native_images: the kit's own recompiler unpacks the image, as above, into
// discs/<disc ID>-<key> (checked against its own fst.bin, as Dolphin's
// are). `declined`: set when it exits 4, an image it can't read itself (an
// encrypted Wii disc), for DolphinTool to unpack instead.
std::expected<fs::path, std::string> extract_natively(const Kit& kit, const fs::path& image, bool& declined,
                                                     const std::atomic<bool>* cancel) {
    declined = false;
    const auto info = image_info(image);
    if (!info) return std::unexpected(info.error());
    const auto input_identity = extraction_input(kit, *info, cancel);
    if (!input_identity) return std::unexpected(input_identity.error());
    const std::string name = show(info->path.filename());
    const auto extractor = sha256_file(kit.qilin(), cancel);
    if (stopped(cancel)) return stopped_message();
    if (!extractor) return std::unexpected(unreadable_kit_file(kit.qilin(), extractor.error()));
    const std::string from = "qilin-extract\n" + sha256_hex(kit.game) + "\n" + *extractor + "\n" + *input_identity + "\n";
    const std::vector<fs::path> places = disc_places(kit, image);
    const auto is_whole = [](const fs::path& folder) { return disc_id(folder).has_value() && check_unpacked(folder).has_value(); };
    const std::string image_record = "qilin-extract\n" + kit.game + "\n" + show(info->path) + "\n";
    if (const auto cached = cached_disc(places, from, is_whole); cached && unchanged(*info)) {
        note_image(*cached, image_record);
        return *cached;
    }
    const auto discs = place_with_room(places, space_for(*info, true), "Unpacking " + name);
    if (!discs) return std::unexpected(discs.error());
    const auto stage = extraction_stage(*discs);
    if (!stage) return std::unexpected(stage.error());
    RemoveStage cleanup{*stage};
    const fs::path staging = *stage / "output";
    Command command = for_build(tool(kit.qilin(), {"extract", show(path_for_tools(info->path)), "--out", show(path_for_tools(staging, kDeepest))}, *discs, *stage / "extract.log"));
    command.err = *stage / "extract-errors.log";
    const auto code = run(command, cancel);
    if (stopped(cancel)) return stopped_message();
    if (!code) return std::unexpected("The disc reader couldn't start: " + code.error() + ".");
    for (const auto& log : {command.out, command.err})
        if (const auto content = read_file(log, 4 * 1024 * 1024)) (void)write_file(*discs / log.filename(), *content);
    if (*code == 4) {
        declined = true;
        return std::unexpected(std::string("declined"));
    }
    const std::string said = std::string(trim(tail(command.err, 3)));
    if (*code != 0) {
        if (const std::string advice = extraction_advice(info->path, said, *discs, space_needed(info->size, true)); !advice.empty())
            return std::unexpected(advice);
        return std::unexpected("Couldn't read " + name + " (" + describe_exit(*code) + ")." + (said.empty() ? "" : " " + said) +
                               (image_at_fault(info->path, said) ? " If Dolphin can't start it either, the image is damaged: make it again from your disc." : ""));
    }
    if (const auto whole = check_unpacked(staging); !whole)
        return std::unexpected("Reading " + name + " came out incomplete (" + whole.error() + "). Make sure the drive has room and choose it again.");
    if (!same_input(kit, *info, *input_identity, cancel)) {
        if (stopped(cancel)) return stopped_message();
        return std::unexpected("The disc image changed while it was being read. Choose it again.");
    }
    const auto id = disc_id(staging);
    if (!id) return std::unexpected(name + "'s sys/boot.bin doesn't name a disc.");
    const std::string key = *id + "-" + sha256_hex(from).substr(0, 16);
    return publish_disc(staging, cleanup, *discs, key, from, image_record, places, is_whole,
                        not_all_written(info->path, *discs, space_needed(info->size, true)), cancel);
}

}  // namespace

void remove_cut_unpackings(const Kit& kit) { remove_stale_stages(kit.discs()); }

std::string image_unreadable(const fs::path& image, std::string_view why) {
    while (why.ends_with('.')) why.remove_suffix(1);
    return show(image.filename()) + " can't be read to its end (" + std::string(why) +
           "). If its drive was taken out, connect it again; else copy the image to this computer's own drive. Then choose it again. If the copy "
           "fails too, make the image again from your disc.";
}

std::string extraction_advice(const fs::path& image, std::string_view said, const fs::path& place, std::uint64_t bytes) {
    std::error_code ec;
    if (!fs::exists(long_path(image), ec)) return image_unreadable(image, "it isn't there any more");
    // (The words of the kit's extractor, an Xbox game's: "cannot read <file>", "cannot write <file> (is the disk full?)";
    // a Wii game's: "can't read 512 bytes at 0x40 of the image", "can't write <file> (is the drive full?)".)
    if (said.find("cannot read ") != std::string_view::npos || (said.find("can't read ") != std::string_view::npos && said.find(" of the image") != std::string_view::npos))
        return image_unreadable(image, said);
    // ("cannot finish writing <file> (is the disk full?)": the last of a file. The place itself gone: whatever it said.)
    if (std::ranges::none_of(std::array<std::string_view, 5>{"cannot write ", "can't write ", "(is the disk full?)", "(is the drive full?)", "not enough free space"},
                             [&](std::string_view words) { return said.find(words) != std::string_view::npos; }) &&
        fs::exists(long_path(place), ec))
        return {};
    return not_all_written(image, place, bytes);
}

bool image_at_fault(const fs::path& image, std::string_view said) {
    // (Not the image's own name, which may have any word in it.)
    std::string words(said);
    const std::string name = show(image.filename());
    for (std::size_t at = 0; !name.empty() && (at = words.find(name, at)) != std::string::npos;) words.erase(at, name.size());
    return std::ranges::any_of(std::array<std::string_view, 19>{"damaged", "cut short", "malformed", "invalid", "ends early", "ends inside", "ends without", "starts without",
                                                                "shorter than", "longer than", "is too short", "outside", "beyond its end", "implausibl", "doesn't match",
                                                                "don't make its", "decompresses to", "twice", "overlap"},
                               [&](std::string_view fault) { return words.find(fault) != std::string::npos; });
}

bool system_at_fault(std::string_view said) {
    const std::string words = lower(std::string(said));
    return std::ranges::any_of(std::array<std::string_view, 12>{"denied", "not permitted", "no space", "not enough space", "disk full", "disk is full", "no such file",
                                                                "cannot find", "read-only", "being used by another", "input/output error", "out of memory"},
                               [&](std::string_view fault) { return words.find(fault) != std::string::npos; });
}

bool setup_at_fault(std::string_view refusal) {
    if (refusal.find(" can't be read to its end (") != std::string_view::npos) return false;  // (image_unreadable)
    // (By what Dolphin said, not by the image's own name before it.)
    if (refusal.starts_with("Dolphin couldn't unpack ")) {
        const auto said = refusal.rfind(" Dolphin said: ");
        return said != std::string_view::npos && system_at_fault(refusal.substr(said));
    }
    // (dolphin_missing: no connection, or no Dolphin here. On a Mac another kind of image is the way, and it says so.)
    if (refusal.starts_with("To read ") && refusal.find(" this download uses Dolphin's disc tool") != std::string_view::npos) return true;
    return std::ranges::any_of(std::array<std::string_view, 17>{"Make room and", "make room and", "the drive full?", "Make sure the drive has room", "Can't make the folder ",
                                                                "Can't use the folder ", "Can't reserve a temporary", "Can't move the extracted disc", "Can't move the joined",
                                                                "Can't note the unpacked disc", "Can't record the joined image", "Can't write ", "The disc extractor couldn't start",
                                                                "The disc reader couldn't start", "Can't start Dolphin's", "This download is incomplete: ", "though it is there: "},
                               [&](std::string_view words) { return refusal.find(words) != std::string_view::npos; }) ||
           refusal.starts_with("The folder you chose for the big files, ");
}

std::vector<std::string> disc_damage(const fs::path& disc) {
    std::vector<std::string> out;
    const auto note = read_file(files_note(disc), 16 << 20);
    std::error_code ec;
    if (!note || !fs::is_directory(long_path(disc), ec)) return out;
    for (std::string_view rest = *note; !rest.empty();) {
        const std::size_t end = std::min(rest.find('\n'), rest.size());
        const std::string_view line = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        const std::size_t tab = line.find('\t');
        std::uint64_t size = 0;
        if (tab == std::string_view::npos || std::from_chars(line.data(), line.data() + tab, size).ptr != line.data() + tab) continue;
        const std::string_view name = line.substr(tab + 1);
        std::error_code missing;
        const auto now = fs::file_size(long_path(disc / from_utf8(name)), missing);
        // (Gone or cut short. One that only can't be looked at just now, held by another program, isn't damage.)
        if (missing ? missing == std::errc::no_such_file_or_directory : now < size) out.emplace_back(name);
    }
    return out;
}

std::vector<fs::path> image_parts(const fs::path& image) {
    std::vector<fs::path> out{image};
    const std::string name = show(image.filename());
    if (split_number(name) != 1) return out;
    for (int n = 2; n <= 9; ++n) {
        const fs::path part = image.parent_path() / from_utf8(split_name(name, n));
        if (!is_file(long_path(part))) break;
        out.push_back(part);
    }
    return out;
}

fs::path first_part(const fs::path& chosen) {
    const std::string name = show(chosen.filename());
    if (split_number(name) < 2) return chosen;
    const fs::path first = chosen.parent_path() / from_utf8(split_name(name, 1));
    return is_file(long_path(first)) ? first : chosen;
}

bool is_disc_image(const Kit& kit, const fs::path& path) {
    if (!is_file(path)) return false;
    if (kit.extract_disc_images) return kit.input_extensions.empty() || has_extension(kit.input_extensions, path);
    return !kit.disc_images.empty() && has_extension(kit.disc_images, path);
}

bool is_native_image(const Kit& kit, const fs::path& path) { return is_file(path) && has_extension(kit.native_images, path); }

std::optional<DolphinTool> dolphin_at(const fs::path& path) {
    if (is_file(path)) {
        const std::string name = lower(show(path.filename()));
        for (const std::string& tool : tool_names())
            if (name == lower(tool)) return DolphinTool{path, {}};
        if (name == "dolphin.exe" || name == "dolphin" || name == "dolphin-emu") return tool_in(path.parent_path());
        return std::nullopt;
    }
    if (!is_folder(path)) return std::nullopt;
    if (lower(show(path.extension())) == ".app") return tool_in(path / "Contents" / "MacOS");
    // Not an extracted disc's folder, which is the player's data.
    if (is_folder(path / "sys") || is_folder(path / "DATA") || is_folder(path / "files")) return std::nullopt;
    return tool_in(path);
}

std::optional<DolphinTool> named_dolphin_tool(const Kit& kit) {
    if (const std::string set = environment("QILIN_DOLPHIN_TOOL"); !set.empty())
        if (auto t = dolphin_at(from_utf8(set))) return t;
    if (const auto text = read_file(remembered_file(kit)))
        if (const std::string_view line = trim(*text); !line.empty())
            if (auto t = dolphin_at(from_utf8(line))) return t;
    return std::nullopt;
}

std::optional<DolphinTool> find_dolphin_tool(const Kit& kit) {
    if (auto t = named_dolphin_tool(kit)) return t;
#if defined(_WIN32)
    constexpr char kSeparator = ';';
#else
    constexpr char kSeparator = ':';
#endif
    const std::string path = environment("PATH");
    for (std::string_view rest = path; !rest.empty();) {
        const std::size_t end = rest.find(kSeparator);
        std::string_view dir = trim(rest.substr(0, end));
#if defined(_WIN32)
        // Windows takes a PATH entry in quotes ("C:\Program Files\Dolphin"), as installers write it.
        if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') dir = trim(dir.substr(1, dir.size() - 2));
#endif
        rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
        if (!dir.empty())
            if (auto t = tool_in(from_utf8(dir))) return t;
    }
    for (const fs::path& place : install_places())
        if (auto t = tool_in(place)) return t;
    return flatpak_dolphin();
}

std::expected<void, std::string> remember_dolphin_tool(const Kit& kit, const DolphinTool& tool) {
    std::error_code ec;
    fs::create_directories(kit.shared_user(), ec);
    return write_file(remembered_file(kit), show(tool.exe) + "\n");
}

std::expected<void, std::string> check_unpacked(const fs::path& folder) {
    std::error_code ec;
    const fs::path dol = long_path(folder / "sys" / "main.dol");
    const auto dol_size = fs::file_size(dol, ec);
    if (ec) return std::unexpected("sys/main.dol can't be read: " + ec.message());
    if (!dol_size) return std::unexpected("sys/main.dol is empty");

    const fs::path fst_path = long_path(folder / "sys" / "fst.bin");
    const auto fst_size = fs::file_size(fst_path, ec);
    std::array<unsigned char, 12> entry{};
    if (ec || fst_size < entry.size()) return std::unexpected("sys/fst.bin is missing or empty");
    std::ifstream in(fst_path, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(entry.data()), entry.size())) return std::unexpected("sys/fst.bin can't be read");
    // A directory has type 1, a file type 0. The root's end index counts all entries.
    const std::uint32_t entries = big_endian(&entry[8]);
    if (entry[0] != 1 || big_endian(&entry[4]) != 0 || entries == 0 || entries > fst_size / entry.size())
        return std::unexpected("sys/fst.bin has an invalid root directory");

    std::map<std::uint32_t, std::uint64_t> expected_sizes;
    std::uint64_t want_files = 0, want_bytes = 0;
    for (std::uint32_t i = 1; i < entries; ++i) {
        if (!in.read(reinterpret_cast<char*>(entry.data()), entry.size()))
            return std::unexpected("sys/fst.bin ended before its listed entries");
        if (entry[0] > 1) return std::unexpected("sys/fst.bin has an unknown entry type");
        if (entry[0] == 0) {
            const auto length = big_endian(&entry[8]);
            ++expected_sizes[length];
            ++want_files;
            want_bytes += length;
        }
    }

    std::uint64_t files = 0, bytes = 0;
    bool wrong_size = false;
    const fs::path files_path = long_path(folder / "files");
    if (fs::exists(files_path, ec) && !ec)
        for (auto it = fs::recursive_directory_iterator(files_path, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) {
                if (ec) break;
                continue;
            }
            // The file managers' own files (Finder's .DS_Store and ._ copies, Explorer's
            // Thumbs.db and desktop.ini), left in it by opening the folder, are no disc's
            // files: they made a whole unpacked disc count as damaged, unpacked again.
            const std::string name = lower(show(it->path().filename()));
            if (name == ".ds_store" || name.starts_with("._") || name == "thumbs.db" || name == "desktop.ini") continue;
            const auto size = it->file_size(ec);
            if (ec) break;
            ++files;
            if (size > UINT64_MAX - bytes) return std::unexpected("its files exceed the disc size");
            bytes += size;
            const auto expected = size <= UINT32_MAX ? expected_sizes.find(static_cast<std::uint32_t>(size)) : expected_sizes.end();
            if (expected == expected_sizes.end()) {
                wrong_size = true;
            } else if (--expected->second == 0) {
                expected_sizes.erase(expected);
            }
        }
    if (ec) return std::unexpected("its files can't be read: " + ec.message());
    if (files != want_files || bytes != want_bytes)
        return std::unexpected("it has " + std::to_string(files) + " of the disc's " + std::to_string(want_files) + " files (" +
                               std::to_string(bytes >> 20) + " of " + std::to_string(want_bytes >> 20) + " MB)");
    if (wrong_size || !expected_sizes.empty()) return std::unexpected("its file sizes do not match sys/fst.bin");
    return {};
}

std::expected<fs::path, std::string> unpack_disc_image(const Kit& kit, const std::optional<DolphinTool>& configured,
                                                       const fs::path& image, bool frontend, const std::atomic<bool>* cancel) {
    const auto info = image_info(image);
    if (!info) return std::unexpected(info.error());
    const auto input_identity = extraction_input(kit, *info, cancel);
    if (!input_identity) return std::unexpected(input_identity.error());
    const std::string name = show(info->path.filename());
    const std::vector<fs::path> places = disc_places(kit, image);

    const std::string from = "dolphin-extract\n" + *input_identity + "\n";
    const auto is_whole = [](const fs::path& folder) {
        const auto id = disc_id(folder);
        return id && show(folder.filename()).starts_with(*id + "-") && check_unpacked(folder).has_value();
    };
    const std::string image_record = "dolphin-extract\n" + show(info->path) + "\n";
    if (const auto cached = cached_disc(places, from, is_whole); cached && unchanged(*info)) {
        note_image(*cached, image_record);
        return *cached;
    }

    // The player's choice, else Dolphin's own release (fetched once), else an installed Dolphin.
    std::optional<DolphinTool> dolphin = configured ? configured : named_dolphin_tool(kit);
    std::string fetch_failed;
    if (!dolphin) {
        if (auto fetched = fetch_dolphin_tool(cancel)) dolphin = *fetched;
        else fetch_failed = fetched.error();
        if (stopped(cancel)) return stopped_message();
    }
    if (!dolphin) dolphin = find_dolphin_tool(kit);
    if (!dolphin) return std::unexpected(dolphin_missing(kit, frontend, ext_of(image), fetch_failed));

    // Where there is room: DolphinTool says nothing when a write fails (a
    // full drive leaves files empty and it still "finishes successfully").
    const std::string ext = lower(show(image.extension()));
    const std::uint64_t need = space_for(*info, ext == ".rvz" || ext == ".wia" || ext == ".gcz");
    const auto room = place_with_room(places, need, "Unpacking " + name);
    if (!room) return std::unexpected(room.error());
    const fs::path discs = *room;

    const auto stage = extraction_stage(discs);
    if (!stage) return std::unexpected(stage.error());
    RemoveStage cleanup{*stage};
    const fs::path staging = *stage / "output";
    std::vector<std::string> args = dolphin->prefix;
    for (const char* a : {"extract", "-i"}) args.emplace_back(a);
    args.push_back(show(info->path));
    args.emplace_back("-o");
    args.push_back(show(staging));
    for (const char* a : {"-p", "DATA", "-q"}) args.emplace_back(a);
    // A build tool (the default): it goes with the launcher, so a closed or
    // killed launcher doesn't leave it writing a whole disc into the stage.
    Command command = tool(dolphin->exe, std::move(args), discs, *stage / "unpack.log");
    const auto said = [&] {
        const std::string last = std::string(trim(tail(command.out, 3)));
        return last.empty() ? std::string() : " Dolphin said: " + last;
    };
    const fs::path data = staging / "DATA";
    // Twice at most: a second go for whatever made the first come out incomplete.
    for (int attempt = 1;; ++attempt) {
        remove_quietly(staging);
        const auto code = run(for_system(command), cancel);
        if (stopped(cancel)) return stopped_message();
        if (const auto content = read_file(command.out, 4 * 1024 * 1024))
            (void)write_file(discs / command.out.filename(), std::string(kDolphinNote) + ": " + show(dolphin->exe) + "\n" + *content);
        if (!code) return std::unexpected("Can't start Dolphin's DolphinTool (" + show(dolphin->exe) + "): " + code.error() + ".");
        if (*code != 0)
            return std::unexpected("Dolphin couldn't unpack " + name + "." + said() +
                                   (system_at_fault(said()) ? std::string()
                                                            : " If Dolphin itself can't start it either, the image is damaged: in Dolphin, right-click the game, "
                                                              "Properties, Verify tab, Verify Integrity, and dump the disc again if it fails."));
        if (!is_folder(data)) return std::unexpected(name + " has no game partition for Dolphin to unpack: is it a Wii disc?" + said());
        const auto whole = check_unpacked(data);
        if (whole) break;
        const std::uint64_t left = room_at(discs);
        remove_quietly(staging);
        if (left < 256 * kMB)
            return std::unexpected("The drive ran out of space while Dolphin unpacked " + name + " into " + show(discs) + " (" + whole.error() +
                                   "). It needs about " + gigabytes(need) + " free: make room and choose it again.");
        if (attempt == 2)
            return std::unexpected("Your Dolphin's DolphinTool didn't unpack " + name + " correctly (" + whole.error() +
                                   "), twice, though it said it had. Extract the disc in Dolphin itself (right-click the game, "
                                   "Properties, Filesystem tab, right-click the disc, Extract Entire Disc) and choose that folder with "
                                   "\"Choose an extracted disc's folder\".");
    }
    if (!same_input(kit, *info, *input_identity, cancel)) {
        if (stopped(cancel)) return stopped_message();
        return std::unexpected("The disc image changed while it was being unpacked. Choose it again.");
    }
    const auto id = disc_id(data);
    if (!id) return std::unexpected(name + "'s unpacked sys/boot.bin doesn't name a disc.");
    const std::string key = *id + "-" + sha256_hex(from).substr(0, 16);
    return publish_disc(data, cleanup, discs, key, from, image_record, places, is_whole, not_all_written(info->path, discs, need), cancel);
}

std::string dolphin_missing(const Kit& kit, bool frontend, std::string_view extension, std::string_view why) {
#if defined(_WIN32)
    const std::string program = "Dolphin.exe";
#elif defined(__APPLE__)
    const std::string program = "dolphin-tool";
#else
    const std::string program = "dolphin-emu";
#endif
    const std::string image = extension.empty() ? image_words(kit) : "a ." + std::string(extension) + " file";
#if defined(__APPLE__)
    // The Mac's Dolphin comes without its disc tool, so neither a download nor an installed one helps: what does is said.
    (void)why;
    std::string mac = "This Mac can't read " + image + " directly: that takes Dolphin's disc tool, which Dolphin's Mac download doesn't include. ";
    mac += kit.native_images.empty() ? "Extract the disc" : "Convert the image to .rvz in Dolphin (right-click the game, Convert File, RVZ) and choose that, or extract the disc";
    mac += " in Dolphin (right-click the game, Properties, Filesystem, right-click the disc, Extract Entire Disc) and choose that folder. Dolphin: " +
           std::string(kDolphinDownload) + ". Nothing is uploaded. If you have " + program + " (built from Dolphin's source), ";
    return mac + (frontend ? "pick it in the Dolphin row and run the setup again." : "drag it onto this window, and choose the image again.");
#else
    std::string out = "To read " + image + " this download uses Dolphin's disc tool, on this computer (nothing is uploaded). ";
    if (fetched_dolphin_folder().empty())
        out += "Dolphin has no portable build for this system to download, and no Dolphin is installed here: install it (" +
               std::string(kDolphinDownload) + ", or Flatpak: flatpak install flathub org.DolphinEmu.dolphin-emu) and choose the image again.";
    else
        out += "It is downloaded once from dolphin-emu.org, and that didn't work" + (why.empty() ? std::string() : " (" + std::string(why) + ")") +
               ". Check the internet connection and choose the image again.";
    if (!kit.native_images.empty())
        out += " A " + list_extensions(kit.native_images) + " image needs no Dolphin: this download reads it itself (Dolphin on any computer "
               "makes one: right-click the game, Convert File, RVZ).";
    out += " An installed Dolphin works too: ";
    if (frontend) out += "pick it (" + program + ", or the folder it's in) in the Dolphin row and run the setup again.";
    else out += "drag " + program + ", or the folder it's in, onto this window, and choose the image again.";
    return out;
#endif
}

std::string image_words(const Kit& kit) {
    const auto& extensions = kit.extract_disc_images ? kit.input_extensions : kit.disc_images;
    return extensions.empty() ? "a file" : "a " + list_extensions(extensions) + " file";
}

namespace {

// What a chosen folder that isn't the game's own holds of it: a folder one
// level down that is (the only one), else the disc images right in it.
struct FolderHolds {
    std::optional<fs::path> game;
    std::vector<fs::path> images;
};
FolderHolds inside_folder(const Kit& kit, const fs::path& chosen) {
    FolderHolds out;
    if (kit.input_inside.empty() || !is_folder(chosen)) return out;
    const auto is_game = [&](const fs::path& folder) {
        return std::ranges::any_of(kit.input_inside, [&](const std::string& inside) {
            fs::path whole = folder;
            for (const auto& part : fs::path(inside)) whole /= part;
            std::error_code ec;
            return fs::exists(long_path(whole), ec);
        });
    };
    if (is_game(chosen)) return out;
    std::vector<fs::path> games;
    std::size_t seen = 0;
    std::error_code ec;
    // (A drive's root or Downloads by mistake: only so many entries are looked at.)
    for (fs::directory_iterator it(long_path(chosen), ec), end; !ec && it != end && seen < 5000; it.increment(ec), ++seen) {
        const fs::path entry = chosen / it->path().filename();
        if (is_folder(entry)) {
            if (is_game(entry)) games.push_back(entry);
        } else if (!kit.input_extensions.empty() && is_disc_image(kit, entry)) {
            if (first_part(entry) == entry) out.images.push_back(entry);  // (a split image is one)
        }
    }
    if (games.size() == 1) out.game = games.front();
    std::sort(out.images.begin(), out.images.end());
    return out;
}

}  // namespace

fs::path split_image_whole(const fs::path& path) {
    if (path.extension() != ".001" || !path.has_stem()) return {};
    return path.parent_path() / path.stem();
}

bool is_split_image(const Kit& kit, const fs::path& path) {
    if (kit.input == InputKind::Folder) return false;
    const fs::path whole = split_image_whole(path);
    if (whole.empty() || !whole.has_extension() || !is_file(path)) return false;
    return (!kit.input_extensions.empty() && input_name_ok(kit, whole)) || has_extension(kit.disc_images, whole);
}

namespace {

constexpr unsigned kMaxSplitParts = 999;

// The parts .001, .002 ... of `whole` (the first as chosen), joined into
// discs/joined-<key>/<whole's name> in the first of the disc places with room;
// a join of the same parts (paths, sizes, times) already there is reused.
std::expected<fs::path, std::string> join_split_image(const Kit& kit, const fs::path& first, const fs::path& whole,
                                                      const std::atomic<bool>* cancel, PrepareProgress* progress) {
    std::vector<ImageInfo> parts;
    std::uint64_t total = 0;
    std::string from = "qilin-join\n";
    const auto part_path = [&](unsigned n) {
        char suffix[8];
        std::snprintf(suffix, sizeof suffix, ".%03u", n);
        fs::path part = whole;
        part += suffix;
        return part;
    };
    for (unsigned n = 1; n <= kMaxSplitParts; ++n) {
        const fs::path part = n == 1 ? first : part_path(n);
        if (n > 1 && !is_file(part)) {
            // A gap (.003 there, .002 not) is a set missing a part, not a shorter one.
            if (n < kMaxSplitParts && is_file(part_path(n + 1)))
                return std::unexpected(show(part.filename()) + " is missing from the split image: put every part beside " + show(first.filename()) +
                                       " and choose it again.");
            break;
        }
        const auto info = image_info(part);
        if (!info) return std::unexpected(info.error());
        if (info->size > UINT64_MAX - total) return std::unexpected("The parts of " + show(whole.filename()) + " are too large to join.");
        total += info->size;
        from += show(info->path) + "\n" + std::to_string(info->size) + "\n" + std::to_string(static_cast<long long>(info->time.time_since_epoch().count())) + "\n";
        parts.push_back(*info);
    }
    begin_step(progress, PrepareProgress::Step::Joining, total);
    const std::string name = show(whole.filename());
    const std::string folder = "joined-" + sha256_hex(from).substr(0, 16);
    const std::vector<fs::path> places = disc_places(kit, first);
    for (const fs::path& place : places) {
        const fs::path done = place / folder / whole.filename();
        std::error_code ec;
        const auto record = read_file(place / (folder + ".source.txt"), 1 << 20);
        if (record && *record == from && fs::is_regular_file(long_path(done), ec) && fs::file_size(long_path(done), ec) == total && !ec)
            return done;
    }
    const auto discs = place_with_room(places, space_needed(total, false), "Joining " + name);
    if (!discs) return std::unexpected(discs.error());
    const auto stage = extraction_stage(*discs);
    if (!stage) return std::unexpected(stage.error());
    RemoveStage cleanup{*stage};
    const fs::path data = *stage / folder;
    std::error_code ec;
    fs::create_directory(long_path(data), ec);
    if (ec) return std::unexpected("Can't make the folder " + show(data) + ": " + ec.message() + ".");
    {
        const fs::path staged = data / whole.filename();
        std::ofstream out(long_path(staged), std::ios::binary);
        if (!out) return std::unexpected("Can't write " + show(staged) + ".");
        std::vector<char> buffer(std::size_t{4} << 20);
        for (const ImageInfo& part : parts) {
            std::ifstream in(long_path(part.path), std::ios::binary);
            if (!in) return std::unexpected("Can't read " + show(part.path.filename()) + ".");
            for (std::uint64_t left = part.size; left != 0;) {
                if (stopped(cancel)) return stopped_message();
                const auto n = static_cast<std::streamsize>(std::min<std::uint64_t>(left, buffer.size()));
                if (!in.read(buffer.data(), n))
                    return std::unexpected("Couldn't read all of " + show(part.path.filename()) + ": it ended early or a read failed.");
                if (!out.write(buffer.data(), n)) return std::unexpected("Couldn't write " + name + " in " + show(*discs) + ": is the drive full?");
                left -= static_cast<std::uint64_t>(n);
                if (progress) progress->done += static_cast<std::uint64_t>(n);
            }
        }
        out.close();
        if (!out) return std::unexpected("Couldn't finish writing " + name + " in " + show(*discs) + ": is the drive full?");
    }
    for (const ImageInfo& part : parts)
        if (!unchanged(part)) return std::unexpected(show(part.path.filename()) + " changed while the parts were being joined. Choose it again.");
    if (progress) begin_step(progress, PrepareProgress::Step::Settling, total);
    Settling settling = settle_on_disk(data, 0, cancel, progress ? &progress->done : nullptr);
    cleanup.writing = std::move(settling.writing);
    if (stopped(cancel)) return stopped_message();
    if (!settling.failed.empty()) return std::unexpected("Couldn't finish writing " + name + " in " + show(*discs) + ": is the drive full?");
    // Its note beside it, as an unpacked disc has: More finds it there, to move it or free its room.
    const fs::path target = *discs / folder, marker = *discs / (folder + ".source.txt");
    fs::remove(long_path(marker), ec);  // (a damaged one's)
    remove_tree(target, ec);
    move_into_place(data, target, cancel, ec);
    if (ec && stopped(cancel)) return stopped_message();
    if (ec) return std::unexpected("Can't move the joined " + name + " into " + show(target) + ": " + ec.message() + ".");
    if (const auto written = write_file(marker, from); !written)
        return std::unexpected("Can't record the joined image: " + written.error() + ".");
    return target / whole.filename();
}

}  // namespace

Prepared prepare_input(const Kit& kit, const fs::path& chosen, const std::optional<DolphinTool>& dolphin, bool frontend,
                       const std::atomic<bool>* cancel, PrepareProgress* progress) {
    const StayAwake awake;  // (an image takes minutes to read and unpack)
    Prepared p;
    p.input = chosen;
    const auto refuse = [&](std::string message) {
        p.input.clear();
        p.ok = false;
        p.message = std::move(message);
        return p;
    };
    // An archive as many dumps come: "not your disc" didn't say that the disc is inside it.
    // (Not where game.txt lets any file in: a ROM set may be a .zip.)
    if ((kit.input == InputKind::Folder || !kit.input_extensions.empty()) && is_file(chosen) &&
        has_extension({"zip", "7z", "rar", "gz", "xz", "bz2", "zst"}, chosen) &&
        !has_extension(kit.input_extensions, chosen) && !has_extension(kit.disc_images, chosen))
        return refuse(show(chosen.filename()) + " is a packed file (an archive). Unpack it first (" +
                      (ext_of(chosen) == "zip" ? "open it and drag out what is in it" : "with 7-Zip or your system's archive program") +
                      "), then choose the " + kit.input_noun + " that was in it.");
    // Something inside the game folder (game.txt's input_inside: the disc's sys folder, its
    // main.dol): the folder holding it is the input. ("That's a file, not a folder" before.)
    if (const auto folder = input_folder_for(kit, chosen)) {
        p.input = *folder;
        return p;
    }
    // A split image's first part: its parts joined, then the whole taken as if chosen.
    if (is_split_image(kit, chosen)) {
        const auto joined = join_split_image(kit, chosen, split_image_whole(chosen), cancel, progress);
        if (!joined) {
            p.input.clear();
            p.ok = false;
            p.message = joined.error();
            return p;
        }
        Prepared whole = prepare_input(kit, *joined, dolphin, frontend, cancel, progress);
        whole.unpacked = true;
        return whole;
    }
    if (kit.extract_disc_images) {
        fs::path image = first_part(chosen);
        // (identify_images: identify has read it by now, so what is in the file counts, not its name.)
        if (!is_disc_image(kit, image) && !(kit.identify_images && is_file(image))) {
            // The folder around the game, one level up (an archive's own folder, a folder per game).
            const FolderHolds holds = inside_folder(kit, chosen);
            if (holds.game) p.input = *holds.game;
            else if (holds.images.size() > 1)
                return refuse("There are " + std::to_string(holds.images.size()) + " disc images in that folder (" + show(holds.images[0].filename()) +
                              ", " + show(holds.images[1].filename()) + (holds.images.size() > 2 ? "..." : "") + "): choose the one to use.");
            // The disc itself in a computer's drive, which reads only the short film every Xbox disc has for DVD players.
            if (!holds.game && holds.images.empty() && std::ranges::find(kit.input_inside, "default.xbe") != kit.input_inside.end() &&
                is_folder(chosen / "VIDEO_TS"))
                return refuse("A computer's drive can't read an Xbox disc: it finds only the short film for DVD players. The disc's image has to "
                              "be made with an Xbox, or with one of the few drives that can read its discs.");
            if (holds.game || holds.images.empty()) return p;
            image = holds.images.front();
        }
        if (const std::string note = files_folder_note(kit); !note.empty()) return refuse(note);
        p.input.clear();
        const auto folder = extract_disc_image(kit, image, cancel, progress);
        if (!folder) {
            p.ok = false;
            p.message = folder.error();
            return p;
        }
        p.input = *folder;
        p.unpacked = true;
        return p;
    }
    if (kit.disc_images.empty()) return p;
    if (!is_disc_image(kit, chosen)) {
        // The folder Dolphin's Extract Entire Disc was given holds the partitions
        // (DATA, and UPDATE or CHANNEL): the game is in DATA, so that is used.
        if (!is_folder(chosen / "sys") && is_file(chosen / "DATA" / "sys" / "main.dol")) {
            p.input = chosen / "DATA";
            return p;
        }
        if (const auto shown = dolphin_at(chosen)) {
            p.input.clear();
            if (const auto saved = remember_dolphin_tool(kit, *shown); !saved) {
                p.ok = false;
                p.message = "Found Dolphin's DolphinTool, but can't remember it: " + saved.error() + ".";
                return p;
            }
            p.message = "Found Dolphin. Now choose your disc image, " + image_words(kit) + ", or drag it onto this window.";
        }
        return p;
    }
    if (const std::string note = files_folder_note(kit); !note.empty()) return refuse(note);
    p.input.clear();
    if (has_extension(kit.native_images, chosen)) {
        bool declined = false;
        const auto read = extract_natively(kit, chosen, declined, cancel);
        if (read) {
            p.input = *read;
            p.unpacked = true;
            return p;
        }
        if (!declined) {
            p.ok = false;
            p.message = read.error();
            return p;
        }
    }
    const auto folder = unpack_disc_image(kit, dolphin, chosen, frontend, cancel);
    if (!folder) {
        p.ok = false;
        p.message = folder.error();
        return p;
    }
    p.input = *folder;
    p.unpacked = true;
    return p;
}

}  // namespace qilin::launcher
