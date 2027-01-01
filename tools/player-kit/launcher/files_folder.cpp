// The player's own folder for the big files (files_folder.hpp).
#include "files_folder.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

#include "build.hpp"
#include "disc_image.hpp"
#include "extras.hpp"
#include "hash.hpp"
#include "kit_text.hpp"
#include "platform.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kDiscMarker = ".source.txt";

bool is_stopped(const std::atomic<bool>* cancel) { return cancel && *cancel; }

// `text` without the full stops a message ends in, to put in brackets.
std::string bare(std::string text) {
    while (text.ends_with('.')) text.pop_back();
    return text;
}

// `from` copied to `to`, and read back: what the drive has is what was read.
std::expected<void, std::string> copy_file_checked(const fs::path& from, const fs::path& to, FilesProgress* progress, const std::atomic<bool>* cancel) {
    std::ifstream in(long_path(from), std::ios::binary);
    if (!in) return std::unexpected("can't read " + show(from));
    std::ofstream out(long_path(to), std::ios::binary | std::ios::trunc);
    if (!out) return std::unexpected("can't write " + show(to));
    // (A read that fails part-way, a bad sector or a drive taken out, ends the stream like the file's end.)
    std::error_code size_ec;
    const std::uintmax_t size = fs::file_size(long_path(from), size_ec);
    if (size_ec) return std::unexpected("can't read " + show(from) + ": " + size_ec.message());
    std::uintmax_t copied = 0;
    Sha256 hash;
    std::vector<char> buffer(std::size_t{1} << 20);
    while (in) {
        if (is_stopped(cancel)) return std::unexpected(std::string(kFilesMoveStopped));
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto got = in.gcount();
        if (got <= 0) break;
        hash.add(std::string_view(buffer.data(), static_cast<std::size_t>(got)));
        if (!out.write(buffer.data(), got)) return std::unexpected("can't write " + show(to));
        copied += static_cast<std::uintmax_t>(got);
        if (progress) progress->done += static_cast<std::uint64_t>(got);
    }
    if (in.bad() || !in.eof()) return std::unexpected("can't read " + show(from));
    if (copied != size) return std::unexpected("can't read " + show(from) + " to its end");
    out.close();
    if (!out) return std::unexpected("can't write " + show(to));
    const Settling settled = settle_on_disk(to, 0, cancel);
    if (settled.writing.valid()) settled.writing.wait();  // (stopped: the copy is removed next, which needs it closed)
    if (!settled.failed.empty()) return std::unexpected("can't write " + show(to) + ": " + settled.failed);
    const auto back = sha256_file(to, cancel);
    if (is_stopped(cancel)) return std::unexpected(std::string(kFilesMoveStopped));
    if (!back) return std::unexpected(back.error());
    if (*back != hash.hex()) return std::unexpected("the copy of " + show(from) + " isn't the same as the file");
    // (The object cache keeps its newest: by their dates.)
    std::error_code ec;
    const auto when = fs::last_write_time(long_path(from), ec);
    if (!ec) fs::last_write_time(long_path(to), when, ec);
    return {};
}

// A folder's files and folders copied into `to`. A file that is there with the
// same size stays (`merge`: the object cache, whose names are their contents').
std::expected<void, std::string> copy_folder(const fs::path& from, const fs::path& to, bool merge, FilesProgress* progress,
                                             const std::atomic<bool>* cancel) {
    std::error_code ec;
    fs::create_directories(long_path(to), ec);
    if (ec) return std::unexpected("can't make " + show(to) + ": " + ec.message());
    const fs::path root = long_path(from);
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (is_stopped(cancel)) return std::unexpected(std::string(kFilesMoveStopped));
        const fs::path name = it->path().lexically_relative(root);
        const fs::file_status status = it->symlink_status(ec);
        if (ec) break;
        if (fs::is_directory(status)) {
            fs::create_directories(long_path(to / name), ec);
            if (ec) return std::unexpected("can't make " + show(to / name) + ": " + ec.message());
            continue;
        }
        if (!fs::is_regular_file(status)) return std::unexpected(show(from / name) + " is a link, not a file the launcher made");
        if (merge) {
            std::error_code there;
            const auto size = fs::file_size(long_path(to / name), there);
            if (!there && size == it->file_size(there) && !there) {
                if (progress) progress->done += size;
                continue;
            }
            // Under its own name only once it is whole: the cache believes its names.
            fs::path part = to / name;
            part += ".moving";
            const auto copied = copy_file_checked(from / name, part, progress, cancel);
            const auto placed = copied ? rename_over(long_path(part), long_path(to / name)) : std::expected<void, std::string>{};
            if (!copied || !placed) {
                fs::remove(long_path(part), there);
                return std::unexpected(copied ? placed.error() : copied.error());
            }
            continue;
        }
        if (const auto copied = copy_file_checked(from / name, to / name, progress, cancel); !copied) return copied;
    }
    if (ec) return std::unexpected("can't read " + show(from) + ": " + ec.message());
    return {};
}

// The unpacked discs the launcher made in `discs`.
std::expected<std::vector<fs::path>, std::string> made_discs(const fs::path& discs) {
    std::vector<fs::path> out;
    std::error_code ec;
    if (!fs::exists(long_path(discs), ec)) {
        if (ec) return std::unexpected("can't read " + show(discs) + ": " + ec.message());
        return out;
    }
    for (fs::directory_iterator it(long_path(discs), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = show(it->path().filename());
        if (name.size() <= kDiscMarker.size() || !name.ends_with(kDiscMarker)) continue;
        const fs::path folder = discs / from_utf8(std::string_view(name).substr(0, name.size() - kDiscMarker.size()));
        std::error_code status;
        if (fs::symlink_status(long_path(folder), status).type() == fs::file_type::directory) out.push_back(folder);
    }
    if (ec) return std::unexpected("can't read " + show(discs) + ": " + ec.message());
    return out;
}

fs::path note_of(const fs::path& disc, std::string_view suffix) {
    fs::path note = disc;
    note += from_utf8(suffix);
    return note;
}
constexpr std::string_view kDiscNotes[] = {".files.txt", ".image.txt", ".source.txt"};  // (the last says that it is whole)

// The discs that games of other downloads with a data folder beside these play
// from: theirs to move. Nothing when a record can't be read.
std::optional<std::vector<fs::path>> other_games_discs(const std::vector<Kit>& kits) {
    std::vector<fs::path> out;
    if (!kits.front().one_of_several()) return out;
    std::error_code ec;
    for (fs::directory_iterator it(long_path(kits.front().shared_user()), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path folder = kits.front().shared_user() / it->path().filename();
        if (std::ranges::any_of(kits, [&](const Kit& kit) { return same_or_inside(kit.user, folder); })) continue;
        const fs::path record = folder / "launcher-disc.txt";
        if (const auto text = read_file(record, 64 * 1024)) {
            if (const std::string_view line = trim(*text); !line.empty()) out.push_back(from_utf8(line));
            continue;
        }
        std::error_code status;
        if (fs::status(long_path(record), status).type() != fs::file_type::not_found) return std::nullopt;
    }
    if (ec) return std::nullopt;
    return out;
}

// One disc copied: `made` is true if it wasn't there already.
std::expected<bool, std::string> copy_disc(const fs::path& from, const fs::path& to, FilesProgress* progress, const std::atomic<bool>* cancel) {
    std::error_code ec;
    if (const auto status = fs::symlink_status(long_path(to), ec); status.type() != fs::file_type::not_found) {
        const auto here = read_file(note_of(from, kDiscMarker), 64 * 1024), there = read_file(note_of(to, kDiscMarker), 64 * 1024);
        if (here && there && *here == *there && folder_size(from) == folder_size(to) && disc_damage(to).empty()) {
            if (progress) progress->done += folder_size(from);
            return false;
        }
        return std::unexpected(show(to) + " is there already and isn't the same disc: move it somewhere else first");
    }
    // Under a name that is swept at a later unpacking if this is cut off (disc_image.cpp's stages), then in place in one rename.
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path stage = to.parent_path() / (".extract-" + std::to_string(tick) + "-moving");
    const auto give_up = [&](std::string why) {
        std::error_code ignored;
        remove_tree(stage, ignored);
        for (const std::string_view suffix : kDiscNotes) fs::remove(long_path(note_of(to, suffix)), ignored);
        return std::unexpected(std::move(why));
    };
    if (const auto copied = copy_folder(from, stage, false, progress, cancel); !copied) return give_up(copied.error());
    fs::rename(long_path(stage), long_path(to), ec);
#if defined(_WIN32)
    // (An antivirus reads what was just written: tried again for a while, as an unpacked disc's.)
    for (int tries = 0; ec && tries < 80 && !is_stopped(cancel); ++tries) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        ec.clear();
        fs::rename(long_path(stage), long_path(to), ec);
    }
#endif
    if (ec) return give_up("can't make " + show(to) + ": " + ec.message());
    for (const std::string_view suffix : kDiscNotes) {
        // (An earlier launcher's disc has fewer. One that is there and can't be read isn't left out:
        // the old disc goes with its notes, and the new one would never have it.)
        std::error_code status;
        if (fs::symlink_status(long_path(note_of(from, suffix)), status).type() == fs::file_type::not_found) continue;
        const auto text = read_file(note_of(from, suffix), 16 << 20);
        const auto written = text ? write_file(note_of(to, suffix), *text) : std::unexpected(text.error());
        if (!written) {
            const std::string why = written.error();
            std::string ignored;
            remove_unpacked_disc(to, ignored);
            return std::unexpected(why);
        }
    }
    return true;
}

// The folder the player means: absolute, there, and none that the launcher empties or an update replaces.
std::expected<fs::path, std::string> usable_folder(const std::vector<Kit>& kits, const fs::path& chosen) {
    std::error_code ec;
    fs::path folder = spelled_out(chosen, ec);
    if (ec) return std::unexpected("The folder " + show(chosen) + " can't be used: " + ec.message() + ".");
    if (!folder.has_filename() && folder.has_relative_path()) folder = folder.parent_path();  // "D:\Games\"
    if (show(folder.filename()) == kFilesFolderName) folder = folder.parent_path();           // the folder made there, chosen itself
    if (!fs::is_directory(long_path(folder), ec))
        return std::unexpected("There is no folder " + show(folder) + ". If it is on a drive that isn't connected, connect the drive and choose the folder again.");
    const Kit& first = kits.front();
    std::vector<fs::path> not_in = {first.kit};
    if (show(first.top.extension()) == ".app") not_in.push_back(first.top);
    for (const Kit& kit : kits) {
        for (const fs::path& p : {kit.work, kit.user, kit.discs(), kit.cache()}) not_in.push_back(p);
        if (const auto disc = find_remembered_disc(kit)) not_in.push_back(*disc);
    }
    for (const fs::path& p : not_in)
        if (same_or_inside(folder, p))
            return std::unexpected("The folder " + show(folder) + " is inside " + show(p) + ", which the launcher or the game uses itself. Choose another one.");
    return folder;
}

// Whether files can be made in `folder` (made if missing), by making one.
std::expected<void, std::string> try_writing(const fs::path& folder) {
    std::error_code ec;
    fs::create_directories(long_path(folder), ec);
    const fs::path probe = folder / "write-test.tmp";
    std::string why = ec.message();
    if (!ec) {
        const auto written = write_file(probe, "x");
        fs::remove(long_path(probe), ec);
        if (written) return {};
        why = written.error();
    }
    return std::unexpected("The folder " + show(folder.parent_path()) + " can't be written to (" + bare(why) + "). Choose another one, or change what this account may do there.");
}

void remove_if_empty(const fs::path& folder) {
    std::error_code ec;
    fs::remove(long_path(folder), ec);
}

}  // namespace

fs::path files_folder(const Kit& kit) { return kit.files.empty() ? kit.shared_user() : kit.files_base; }

std::string files_folder_note(const Kit& kit) {
    if (kit.files.empty()) return {};
    std::error_code ec;
    const fs::path root = kit.files_base / from_utf8(kFilesFolderName);
    if (!fs::is_directory(long_path(root), ec))
        return "The folder you chose for the big files, " + show(kit.files_base) + ", isn't there, or no longer holds them. If it is on a drive that isn't connected, "
               "connect it; else choose a folder again (More, Room on the disk).";
    const fs::path probe = root / "write-test.tmp";
    const auto written = write_file(probe, "x");
    fs::remove(long_path(probe), ec);
    if (written) return {};
    if (room_at(root) < (std::uintmax_t{1} << 20)) return {};  // (full: said with what is needed)
    return "The folder you chose for the big files, " + show(kit.files_base) + ", can't be written to. Choose another one (More, Room on the disk).";
}

std::uintmax_t files_folder_size(const std::vector<Kit>& kits) {
    std::uintmax_t bytes = 0;
    std::set<fs::path> seen;
    for (const Kit& kit : kits) {
        bytes += folder_size(kit.cache()) + folder_size(kit.ios_cache());
        if (!seen.insert(kit.discs()).second) continue;
        if (const auto discs = made_discs(kit.discs()))
            for (const fs::path& disc : *discs) bytes += folder_size(disc);
    }
    return bytes;
}

std::expected<std::string, std::string> choose_files_folder(std::vector<Kit>& kits, const fs::path& chosen, FilesProgress* progress,
                                                           const std::atomic<bool>* cancel) {
    if (kits.empty()) return std::unexpected(std::string("There is no game to do this for."));
    fs::path base;
    if (!chosen.empty()) {
        const auto usable = usable_folder(kits, chosen);
        if (!usable) return std::unexpected(usable.error());
        base = *usable;
    }
    std::vector<Kit> now = kits;
    for (Kit& kit : now) kit.keep_files_in(base);
    const std::string there = show(files_folder(now.front()));
    std::error_code ec;
    if (!base.empty()) {
        const fs::path root = base / from_utf8(kFilesFolderName);
        const bool had = fs::exists(long_path(root), ec);
        if (const auto writable = try_writing(root); !writable) {
            if (!had) remove_if_empty(root);
            return std::unexpected(writable.error());
        }
    }
    if (std::ranges::equal(kits, now, {}, &Kit::files, &Kit::files)) return "The big files are in " + there + ".";

    // What goes: the caches, and every disc of the launcher's; not one that a
    // game of another download plays from, which stays there too.
    struct Disc {
        fs::path from, to;
        bool others = false;
    };
    struct Cache {
        fs::path from, to;
    };
    std::vector<Disc> discs;
    std::vector<Cache> caches;
    const auto others = other_games_discs(kits);
    if (!others) return std::unexpected(std::string("It can't be read which disc a game uses: try again in a moment."));
    std::uint64_t need = 0;
    // (The folder they are in now isn't there, its drive taken out: nothing to copy, and what is on it stays.)
    const bool out_of_reach = !kits.front().files.empty() && !fs::is_directory(long_path(kits.front().files_base / from_utf8(kFilesFolderName)), ec);
    for (std::size_t i = 0; i < kits.size() && !out_of_reach; ++i) {
        const Kit &before = kits[i], &after = now[i];
        for (const auto& [from, to] : {std::pair{before.cache(), after.cache()}, std::pair{before.ios_cache(), after.ios_cache()}})
            if (from != to && fs::is_directory(long_path(from), ec)) caches.push_back({from, to}), need += folder_size(from);
        if (before.discs() == after.discs() || std::ranges::any_of(discs, [&](const Disc& d) { return d.from.parent_path() == before.discs(); })) continue;
        const auto made = made_discs(before.discs());
        if (!made) return std::unexpected("Nothing was moved: " + bare(made.error()) + ".");
        for (const fs::path& disc : *made) {
            const bool shared = std::ranges::any_of(*others, [&](const fs::path& used) { return same_or_inside(used, disc); });
            const bool ours = std::ranges::any_of(kits, [&](const Kit& kit) {
                const auto used = read_remembered_disc(kit);
                return used && same_or_inside(*used, disc);
            });
            if (shared && !ours) continue;
            discs.push_back({disc, after.discs() / disc.filename(), shared});
            need += folder_size(disc);
        }
    }
    if (progress) progress->done = 0, progress->total = need;

    // Room for all of it (and a little: the folder is for files still to come).
    const fs::path new_shared = base.empty() ? now.front().shared_user() : base;
    const std::uintmax_t there_is = room_at(new_shared);
    constexpr std::uint64_t kSpare = 64ull << 20;
    if (there_is < need + kSpare)
        return std::unexpected("Moving the big files needs about " + show_bytes(need + kSpare) + " free in " + there + ", and there are " +
                               show_bytes(there_is) + ". Nothing was moved: make room there, or choose another folder.");

    // Copied and read back. Until all of it is, nothing that is in use changes.
    std::vector<fs::path> made_here;    // discs that weren't there before
    std::vector<fs::path> new_caches;   // likewise
    const auto undo = [&](std::string why) {
        std::string ignored;
        for (const fs::path& disc : made_here) remove_unpacked_disc(disc, ignored);
        std::error_code gone;
        for (const fs::path& cache : new_caches) remove_tree(cache, gone);
        if (!base.empty()) {
            for (const Kit& kit : now) remove_if_empty(kit.discs()), remove_if_empty(kit.files);
            remove_if_empty(base / from_utf8(kFilesFolderName));
        }
        if (is_stopped(cancel)) return std::unexpected(std::string(kFilesMoveStopped));
        return std::unexpected("The big files couldn't be moved to " + there + " (" + bare(std::move(why)) + "). Everything is where it was.");
    };
    for (const Cache& cache : caches) {
        if (!fs::exists(long_path(cache.to), ec)) new_caches.push_back(cache.to);
        if (const auto copied = copy_folder(cache.from, cache.to, true, progress, cancel); !copied) return undo(copied.error());
    }
    for (const Disc& disc : discs) {
        fs::create_directories(long_path(disc.to.parent_path()), ec);
        const auto copied = copy_disc(disc.from, disc.to, progress, cancel);
        if (!copied) return undo(copied.error());
        if (*copied) made_here.push_back(disc.to);
    }
    if (is_stopped(cancel)) return undo({});

    // The games use the copies from here: first the folder, then where the disc
    // is. At every point in between what is remembered is there.
    std::vector<std::pair<std::size_t, fs::path>> repointed;  // (whose disc record changed, what it was)
    std::size_t recorded = 0;
    const auto put_back = [&](const std::string& why) {
        for (const auto& [i, old] : repointed) (void)remember_disc(kits[i], old);
        for (std::size_t i = 0; i < recorded; ++i) (void)remember_files_folder(kits[i], kits[i].files_base);
        return undo(why);
    };
    for (std::size_t i = 0; i < kits.size(); ++i) {
        if (const auto saved = remember_files_folder(now[i], base); !saved) return put_back(saved.error());
        recorded = i + 1;
    }
    for (std::size_t i = 0; i < kits.size(); ++i) {
        const auto used = read_remembered_disc(kits[i]);
        if (!used) continue;
        for (const Disc& disc : discs) {
            if (!same_or_inside(*used, disc.from)) continue;
            // (The folder itself, or one in it.)
            // By what is there: one folder may have several names.
            std::error_code real;
            const fs::path in_use = fs::canonical(long_path(*used), real), whole = fs::canonical(long_path(disc.from), real);
            if (real) return put_back("can't read " + show(*used) + ": " + real.message());
            const fs::path inside = in_use.lexically_relative(whole);
            fs::path moved = disc.to;
            if (!inside.empty() && inside != "." && *inside.begin() != "..") moved /= inside;
            if (!fs::exists(long_path(moved), ec)) return put_back("the disc isn't at " + show(moved));
            repointed.emplace_back(i, *used);
            if (const auto saved = remember_disc(now[i], moved); !saved) return put_back(saved.error());
            break;
        }
    }

    // Only now what is no longer used goes.
    std::string left;
    for (const Disc& disc : discs)
        if (!disc.others) remove_unpacked_disc(disc.from, left);
    for (const Cache& cache : caches) {
        std::error_code gone;
        remove_tree(cache.from, gone);
        if (gone && left.empty()) left = show(cache.from) + ": " + gone.message();
    }
    for (const Kit& kit : kits) {
        remove_if_empty(kit.discs());
        if (!kit.files.empty()) remove_if_empty(kit.files), remove_if_empty(kit.files_base / from_utf8(kFilesFolderName));
    }
    const std::string old = show(files_folder(kits.front()));
    kits = std::move(now);
    std::string said = "The big files are in " + there + " from now on. Your saves and settings stay in " + show(kits.front().shared_user()) + ".";
    if (out_of_reach) said += " What is in " + old + " couldn't be reached and is still there.";
    if (!left.empty()) said += " A copy left in the old place couldn't be removed (" + bare(left) + "): delete it once nothing uses it.";
    return said;
}

}  // namespace qilin::launcher
