// Disc images unpacked into a folder: by the player's Dolphin, or by the kit's own recompiler (disc_image.hpp).
#include "disc_image.hpp"

#include "build.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <map>
#include <system_error>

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

bool is_file(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(long_path(p), ec);
}
bool is_folder(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_directory(long_path(p), ec);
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
    std::error_code ec;
    const fs::path directory = fs::absolute(folder, ec);
    if (ec) return std::nullopt;
    for (const std::string& name : tool_names())
        if (const fs::path p = directory / from_utf8(name); is_file(p)) return DolphinTool{p, {}};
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
        if (lower(show(name)).starts_with("dolphin") && it->is_directory(ec)) found.push_back(base / name);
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
};

std::expected<ImageInfo, std::string> image_info(const fs::path& image) {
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
    return ImageInfo{absolute, size, time};
}

bool unchanged(const ImageInfo& before) {
    const auto after = image_info(before.path);
    return after && before.size == after->size && before.time == after->time;
}

bool stopped(const std::atomic<bool>* cancel) { return cancel && cancel->load(); }

std::unexpected<std::string> stopped_message() { return std::unexpected(std::string(kPreparationStopped)); }

std::expected<std::string, std::string> extraction_input(const ImageInfo& info, const std::atomic<bool>* cancel) {
    auto identity = build_input_identity(info.path, cancel);
    if (stopped(cancel)) return stopped_message();
    if (!identity) return identity;
    if (!unchanged(info)) return std::unexpected(std::string("The disc image changed while it was being read. Choose it again."));
    return identity;
}

bool same_input(const ImageInfo& info, std::string_view expected, const std::atomic<bool>* cancel) {
    const auto current = extraction_input(info, cancel);
    return current && *current == expected;
}

void remove_quietly(const fs::path& p) {
    std::error_code ec;
    fs::remove_all(long_path(p), ec);
}

constexpr std::string_view kStagePrefix = ".extract-";

// A stage that couldn't be removed (a file in it still open, a scanner
// reading it) is said in cleanup.log beside it, as it can hold gigabytes; the
// next unpacking a day on removes it (remove_stale_stages).
void remove_stage(const fs::path& stage) {
    std::error_code ec;
    fs::remove_all(long_path(stage), ec);
    if (!ec) return;
    (void)write_file(stage.parent_path() / "cleanup.log",
                     "Couldn't remove " + show(stage) + " (" + ec.message() + "): it goes at an unpacking after a day, or remove it yourself.\n");
}

// Stages a day old or more: a launcher closed, killed or stopped by a crash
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
        if (!age && now - written >= std::chrono::hours(24)) stale.push_back(discs / it->path().filename());
    }
    for (const fs::path& stage : stale) remove_stage(stage);
}

// Every extractor owns its output path, even across launcher instances.
std::expected<fs::path, std::string> extraction_stage(const fs::path& discs) {
    remove_stale_stages(discs);
    static std::atomic<unsigned> serial{0};
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto stage = discs / (std::string(kStagePrefix) + std::to_string(ticks) + "-" + std::to_string(serial.fetch_add(1)));
        std::error_code ec;
        if (fs::create_directory(long_path(stage), ec)) return stage;
        if (ec && ec != std::errc::file_exists) return std::unexpected("Can't create " + show(stage) + ": " + ec.message() + ".");
    }
    return std::unexpected("Can't reserve a temporary extraction folder in " + show(discs) + ".");
}

struct RemoveStage {
    const fs::path& path;
    ~RemoveStage() { remove_stage(path); }
};

constexpr std::uint64_t kMB = std::uint64_t{1} << 20;

// Free space where `p` is, in bytes ($QILIN_FREE_SPACE_MB in its place: the tests). A drive
// that can't say (some network and FUSE file systems) is taken as having room: the unpack
// itself then says if it hasn't, where "needs about 9 GB free" would be no help.
std::uint64_t free_space(const fs::path& p) {
    // (A value that isn't a number is ignored, never thrown: std::stoull would end the launcher.)
    if (const std::string set = environment("QILIN_FREE_SPACE_MB"); !set.empty()) {
        std::uint64_t mb = 0;
        const auto [end, error] = std::from_chars(set.data(), set.data() + set.size(), mb);
        if (error == std::errc{} && end == set.data() + set.size() && mb <= (UINT64_MAX >> 20)) return mb * kMB;
    }
    std::error_code ec;
    const fs::space_info s = fs::space(p, ec);
    return ec || s.available == static_cast<std::uintmax_t>(-1) ? UINT64_MAX : s.available;
}

// What unpacking `image` needs free, with room to spare: a WBFS, CISO or
// scrubbed image holds about what it unpacks to, a compressed one (RVZ,
// WIA, GCZ) up to twice that, and a full ISO is its size at most.
std::uint64_t space_needed(std::uint64_t size, bool compressed) {
    constexpr auto reserve = 256 * kMB;
    const std::uint64_t copies = compressed ? 2 : 1;
    if (size > (UINT64_MAX - reserve) / copies) return UINT64_MAX;
    return size * copies + reserve;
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

// The first of `places` with room for `need` bytes, made; or why there is none.
std::expected<fs::path, std::string> place_with_room(const std::vector<fs::path>& places, std::uint64_t need, const std::string& what) {
    std::string blocked;
    for (const fs::path& place : places) {
        std::error_code ec;
        fs::path probe = place;
        // Check the nearest existing parent before making anything.
        while (!probe.empty() && !fs::exists(long_path(probe), ec) && !ec && probe.has_parent_path() &&
               probe.parent_path() != probe) probe = probe.parent_path();
        if (ec || !fs::is_directory(long_path(probe), ec)) {
            blocked = "Can't use the folder " + show(place) + (ec ? ": " + ec.message() : ": it isn't a directory") + ".";
            continue;
        }
        if (free_space(long_path(probe)) < need) continue;
        fs::create_directories(long_path(place), ec);
        if (!ec) return place;
        blocked = "Can't make the folder " + show(place) + ": " + ec.message() + ".";
    }
    if (!blocked.empty()) return std::unexpected(blocked);
    std::string where;
    for (const fs::path& place : places) where += (where.empty() ? "" : " or ") + show(place.root_name().empty() ? place : place.root_name());
    return std::unexpected(what + " needs about " + gigabytes(need) + " free on " + where + ". Make room and choose it again.");
}

bool nonempty_folder(const fs::path& path) {
    std::error_code ec;
    return fs::directory_iterator(long_path(path), ec) != fs::directory_iterator{} && !ec;
}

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

// Removes an unpacked folder and what is written about it beside it. One
// that can't be moved (a file in it open, on Windows) stays, as it was.
void forget_folder(const fs::path& folder) {
    const auto trash = extraction_stage(folder.parent_path());
    if (!trash) return;
    const RemoveStage cleanup{*trash};
    if (!move_aside(folder, *trash / "forgotten")) return;
    std::error_code ec;
    for (const char* suffix : {".source.txt", ".image.txt"})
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

template <typename IsWhole>
std::expected<fs::path, std::string> publish_disc(const fs::path& data, const fs::path& stage, const fs::path& discs,
                                                const std::string& key, std::string_view source, std::string_view image,
                                                const std::vector<fs::path>& places, IsWhole is_whole) {
    fs::path folder = discs / key;
    fs::path marker = discs / (key + ".source.txt");
    const auto reusable = [&] {
        const auto established = read_file(marker, 64 * 1024);
        return established && *established == source && is_whole(folder);
    };
    if (reusable()) return folder;
    std::error_code ec;
    fs::rename(long_path(data), long_path(folder), ec);
    // Already there: the same contents (the key says so), whole, from
    // another launcher or prepare that got there first and may not have
    // written its marker yet. Used, and this copy goes with the stage.
    if (ec && is_whole(folder)) ec.clear();
    else if (ec && move_aside(folder, stage / "replaced")) {
        // An earlier unpacking of the same contents that is no longer whole
        // (a file in it changed or went): taken away in one rename (to go
        // with this stage), and this one put in its place.
        fs::rename(long_path(data), long_path(folder), ec);
        if (ec && is_whole(folder)) ec.clear();  // another one got there in between
    }
    if (ec) {
        // Still there (a file in it open): kept, and this one beside it. The suffix belongs to this stage.
        const std::string alternate = key + "-" + show(stage.filename()).substr(kStagePrefix.size());
        folder = discs / alternate;
        marker = discs / (alternate + ".source.txt");
        fs::rename(long_path(data), long_path(folder), ec);
        if (ec) return std::unexpected("Can't move the extracted disc to " + show(folder) + ": " + ec.message() + ".");
    }
    (void)write_file(marker, source);  // Without metadata, this cache entry will not be reused.
    (void)write_file(discs / (show(folder.filename()) + ".image.txt"), image);
    forget_replaced(places, folder, image);
    return folder;
}

// extract_disc_images: the kit's own recompiler unpacks the image
// (`{qilin} extract <image> --out <folder>`, exit 0 when the folder is
// whole) into discs/<key>, keyed by the source contents and the kit's extractor.
std::expected<fs::path, std::string> extract_disc_image(const Kit& kit, const fs::path& image, const std::atomic<bool>* cancel) {
    const auto info = image_info(image);
    if (!info) return std::unexpected(info.error());
    const auto input_identity = extraction_input(*info, cancel);
    if (!input_identity) return std::unexpected(input_identity.error());
    const std::string name = show(info->path.filename());
    const auto extractor = sha256_file(kit.qilin(), cancel);
    if (stopped(cancel)) return stopped_message();
    if (!extractor) return std::unexpected(extractor.error());
    const std::string from = "qilin-extract\n" + sha256_hex(kit.game) + "\n" + *extractor + "\n" + *input_identity + "\n";
    const std::string key = sha256_hex(from).substr(0, 16);
    const std::vector<fs::path> places = disc_places(kit, image);
    if (const auto cached = cached_disc(places, from, nonempty_folder); cached && unchanged(*info)) return *cached;
    const auto discs = place_with_room(places, space_needed(info->size, false), "Extracting " + name);
    if (!discs) return std::unexpected(discs.error());
    const auto stage = extraction_stage(*discs);
    if (!stage) return std::unexpected(stage.error());
    const RemoveStage cleanup{*stage};
    const fs::path staging = *stage / "output";
    Command command = tool(kit.qilin(), {"extract", show(info->path), "--out", show(staging)}, *discs, *stage / "extract.log");
    command.err = *stage / "extract-errors.log";
    const auto code = run(command, cancel);
    if (stopped(cancel)) return stopped_message();
    if (!code) return std::unexpected("The disc extractor couldn't start: " + code.error() + ".");
    // Keep the conventional logs for the player, and read only this attempt's diagnostics.
    for (const auto& log : {command.out, command.err})
        if (const auto content = read_file(log, 4 * 1024 * 1024)) (void)write_file(*discs / log.filename(), *content);
    if (*code != 0 || !nonempty_folder(staging)) {
        const std::string said = std::string(trim(tail(command.err, 3)));
        return std::unexpected("Couldn't extract " + name + " (" + (*code == 0 ? std::string("it gave no files") : describe_exit(*code)) + ")." +
                               (said.empty() ? "" : " " + said) + " See " +
                               show(*discs / command.out.filename()) + ".");
    }
    if (!same_input(*info, *input_identity, cancel)) {
        if (stopped(cancel)) return stopped_message();
        return std::unexpected("The disc image changed while it was being extracted. Choose it again.");
    }
    const std::string image_record = "qilin-extract\n" + kit.game + "\n" + show(info->path) + "\n";
    return publish_disc(staging, *stage, *discs, key, from, image_record, places, nonempty_folder);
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
    const auto input_identity = extraction_input(*info, cancel);
    if (!input_identity) return std::unexpected(input_identity.error());
    const std::string name = show(info->path.filename());
    const auto extractor = sha256_file(kit.qilin(), cancel);
    if (stopped(cancel)) return stopped_message();
    if (!extractor) return std::unexpected(extractor.error());
    const std::string from = "qilin-extract\n" + sha256_hex(kit.game) + "\n" + *extractor + "\n" + *input_identity + "\n";
    const std::vector<fs::path> places = disc_places(kit, image);
    const auto is_whole = [](const fs::path& folder) { return disc_id(folder).has_value() && check_unpacked(folder).has_value(); };
    if (const auto cached = cached_disc(places, from, is_whole); cached && unchanged(*info)) return *cached;
    const auto discs = place_with_room(places, space_needed(info->size, true), "Unpacking " + name);
    if (!discs) return std::unexpected(discs.error());
    const auto stage = extraction_stage(*discs);
    if (!stage) return std::unexpected(stage.error());
    const RemoveStage cleanup{*stage};
    const fs::path staging = *stage / "output";
    Command command = tool(kit.qilin(), {"extract", show(info->path), "--out", show(staging)}, *discs, *stage / "extract.log");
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
    if (*code != 0)
        return std::unexpected("Couldn't read " + name + " (" + describe_exit(*code) + ")." + (said.empty() ? "" : " " + said) +
                               " If Dolphin can't start it either, the image is damaged: make it again from your disc.");
    if (const auto whole = check_unpacked(staging); !whole)
        return std::unexpected("Reading " + name + " came out incomplete (" + whole.error() + "). Make sure the drive has room and choose it again.");
    if (!same_input(*info, *input_identity, cancel)) {
        if (stopped(cancel)) return stopped_message();
        return std::unexpected("The disc image changed while it was being read. Choose it again.");
    }
    const auto id = disc_id(staging);
    if (!id) return std::unexpected(name + "'s sys/boot.bin doesn't name a disc.");
    const std::string key = *id + "-" + sha256_hex(from).substr(0, 16);
    const std::string image_record = "qilin-extract\n" + kit.game + "\n" + show(info->path) + "\n";
    return publish_disc(staging, *stage, *discs, key, from, image_record, places, is_whole);
}

}  // namespace

bool is_disc_image(const Kit& kit, const fs::path& path) {
    if (!is_file(path)) return false;
    if (kit.extract_disc_images) return kit.input_extensions.empty() || has_extension(kit.input_extensions, path);
    return !kit.disc_images.empty() && has_extension(kit.disc_images, path);
}

bool is_native_image(const Kit& kit, const fs::path& path) { return is_file(path) && has_extension(kit.native_images, path); }

std::optional<DolphinTool> dolphin_at(const fs::path& selection) {
    if (selection.empty()) return std::nullopt;
    std::error_code ec;
    const fs::path path = fs::absolute(selection, ec);
    if (ec) return std::nullopt;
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
        const std::string_view dir = trim(rest.substr(0, end));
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

    const auto name_bytes = fst_size - std::uint64_t{entries} * entry.size();
    if (entries > 1) {
        in.seekg(-1, std::ios::end);
        if (name_bytes == 0 || in.get() != 0) return std::unexpected("sys/fst.bin has an unterminated name table");
        in.seekg(entry.size(), std::ios::beg);
    }

    struct Directory {
        std::uint32_t index, end;
    };
    std::vector<Directory> directories{{0, entries}};
    std::map<std::uint32_t, std::uint64_t> expected_sizes;
    std::uint64_t want_files = 0, want_bytes = 0;
    for (std::uint32_t i = 1; i < entries; ++i) {
        if (!in.read(reinterpret_cast<char*>(entry.data()), entry.size()))
            return std::unexpected("sys/fst.bin ended before its listed entries");
        if (entry[0] > 1) return std::unexpected("sys/fst.bin has an unknown entry type");
        if ((big_endian(entry.data()) & 0x00ffffff) >= name_bytes)
            return std::unexpected("sys/fst.bin has a name outside its name table");
        if (entry[0] == 0) {
            const auto length = big_endian(&entry[8]);
            ++expected_sizes[length];
            ++want_files;
            want_bytes += length;
        } else {
            // Directory entries delimit a contiguous subtree in the preorder file table.
            while (directories.back().end <= i) directories.pop_back();
            const auto end = big_endian(&entry[8]);
            if (big_endian(&entry[4]) != directories.back().index || end <= i || end > directories.back().end)
                return std::unexpected("sys/fst.bin has an invalid directory range or parent");
            directories.push_back({i, end});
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
    const auto input_identity = extraction_input(*info, cancel);
    if (!input_identity) return std::unexpected(input_identity.error());
    const std::string name = show(info->path.filename());
    const std::vector<fs::path> places = disc_places(kit, image);

    const std::string from = "dolphin-extract\n" + *input_identity + "\n";
    const auto is_whole = [](const fs::path& folder) {
        const auto id = disc_id(folder);
        return id && show(folder.filename()).starts_with(*id + "-") && check_unpacked(folder).has_value();
    };
    if (const auto cached = cached_disc(places, from, is_whole); cached && unchanged(*info)) return *cached;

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
    const std::uint64_t need = space_needed(info->size, ext == ".rvz" || ext == ".wia" || ext == ".gcz");
    const auto room = place_with_room(places, need, "Unpacking " + name);
    if (!room) return std::unexpected(room.error());
    const fs::path discs = *room;

    const auto stage = extraction_stage(discs);
    if (!stage) return std::unexpected(stage.error());
    const RemoveStage cleanup{*stage};
    const fs::path staging = *stage / "output";
    std::vector<std::string> args = dolphin->prefix;
    for (const char* a : {"extract", "-i"}) args.emplace_back(a);
    args.push_back(show(info->path));
    args.emplace_back("-o");
    args.push_back(show(staging));
    for (const char* a : {"-p", "DATA", "-q"}) args.emplace_back(a);
    Command command = tool(dolphin->exe, std::move(args), discs, *stage / "unpack.log");
    command.build_tool = false;
    const auto said = [&] {
        const std::string last = std::string(trim(tail(command.out, 3)));
        return last.empty() ? std::string() : " Dolphin said: " + last;
    };
    const fs::path data = staging / "DATA";
    // Twice at most: a second go for whatever made the first come out incomplete.
    for (int attempt = 1;; ++attempt) {
        remove_quietly(staging);
        const auto code = run(command, cancel);
        if (stopped(cancel)) return stopped_message();
        if (const auto content = read_file(command.out, 4 * 1024 * 1024))
            (void)write_file(discs / command.out.filename(), std::string(kDolphinNote) + ": " + show(dolphin->exe) + "\n" + *content);
        if (!code) return std::unexpected("Can't start Dolphin's DolphinTool (" + show(dolphin->exe) + "): " + code.error() + ".");
        if (*code != 0)
            return std::unexpected("Dolphin couldn't unpack " + name + "." + said() +
                                   " If Dolphin itself can't start it either, the image is damaged: in Dolphin, right-click the game, "
                                   "Properties, Verify tab, Verify Integrity, and dump the disc again if it fails.");
        if (!is_folder(data)) return std::unexpected(name + " has no game partition for Dolphin to unpack: is it a Wii disc?" + said());
        const auto whole = check_unpacked(data);
        if (whole) break;
        const std::uint64_t left = free_space(discs);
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
    if (!same_input(*info, *input_identity, cancel)) {
        if (stopped(cancel)) return stopped_message();
        return std::unexpected("The disc image changed while it was being unpacked. Choose it again.");
    }
    const auto id = disc_id(data);
    if (!id) return std::unexpected(name + "'s unpacked sys/boot.bin doesn't name a disc.");
    const std::string key = *id + "-" + sha256_hex(from).substr(0, 16);
    const std::string image_record = "dolphin-extract\n" + show(info->path) + "\n";
    return publish_disc(data, *stage, discs, key, from, image_record, places, is_whole);
}

std::string dolphin_missing(const Kit& kit, bool frontend, std::string_view extension, std::string_view why) {
#if defined(_WIN32)
    const std::string program = "Dolphin.exe";
#elif defined(__APPLE__)
    const std::string program = "Dolphin.app";
#else
    const std::string program = "dolphin-emu";
#endif
    const std::string image = extension.empty() ? image_words(kit) : "a ." + std::string(extension) + " file";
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
}

std::string image_words(const Kit& kit) {
    const auto& extensions = kit.extract_disc_images ? kit.input_extensions : kit.disc_images;
    return extensions.empty() ? "a file" : "a " + list_extensions(extensions) + " file";
}

Prepared prepare_input(const Kit& kit, const fs::path& selection, const std::optional<DolphinTool>& dolphin, bool frontend,
                       const std::atomic<bool>* cancel) {
    Prepared p;
    if (selection.empty()) return p;
    std::error_code path_error;
    const fs::path chosen = fs::absolute(selection, path_error);
    if (path_error) return {{}, false, false, "Couldn't resolve the game input: " + path_error.message() + "."};
    p.input = chosen;
    // Something inside the game folder (game.txt's input_inside: the disc's sys folder, its
    // main.dol): the folder holding it is the input. ("That's a file, not a folder" before.)
    if (const auto folder = input_folder_for(kit, chosen)) {
        p.input = *folder;
        return p;
    }
    if (kit.extract_disc_images) {
        if (!is_disc_image(kit, chosen)) return p;
        p.input.clear();
        const auto folder = extract_disc_image(kit, chosen, cancel);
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
        const fs::path data = chosen / "DATA";
        if (std::error_code ec; !fs::is_directory(long_path(chosen / "sys"), ec) &&
                                fs::is_regular_file(long_path(data / "sys" / "main.dol"), ec)) {
            p.input = data;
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
