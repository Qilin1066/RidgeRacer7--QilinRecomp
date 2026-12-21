// Checking the player's data (input.hpp).
#include "input.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <system_error>

#include "disc_files.hpp"
#include "disc_image.hpp"
#include "hash.hpp"
#include "json.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

bool input_name_ok(const Kit& kit, const fs::path& path) {
    if (kit.input_extensions.empty()) return true;
    std::string ext = show(path.extension());
    if (ext.starts_with('.')) ext.erase(0, 1);
    for (char& c : ext)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    for (const std::string& e : kit.input_extensions)
        if (e == ext) return true;
    return false;
}

std::optional<fs::path> input_folder_for(const Kit& kit, const fs::path& chosen) {
    if (kit.input_inside.empty() || chosen.empty()) return std::nullopt;
    std::error_code ec;
    fs::path at = fs::absolute(chosen, ec);
    if (ec) return std::nullopt;
    at = at.lexically_normal();
    if (!at.has_filename()) at = at.parent_path();  // (a folder named with its trailing separator)
    const auto exists = [](const fs::path& p) { return resolve_disc_track(long_path(p)).has_value(); };
    // (ASCII case is ignored: SYS, Main.dol.)
    const auto same = [](std::string a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
            if (lower(a[i]) != lower(b[i])) return false;
        }
        return true;
    };
    // (Joined part by part: under long_path's \\?\ prefix a '/' is no separator.)
    const auto relative = [](const std::string& inside) {
        fs::path out;
        for (const auto& part : from_utf8(inside)) out /= part;
        return out;
    };
    for (const std::string& inside : kit.input_inside)
        if (exists(at / relative(inside))) return std::nullopt;  // the game folder itself
    for (const std::string& inside_text : kit.input_inside) {
        const fs::path inside = relative(inside_text);
        std::vector<std::string> parts;
        for (const auto& part : inside) parts.push_back(show(part));
        for (std::size_t k = parts.size(); k >= 1; --k) {
            fs::path folder = at;
            bool match = true;
            for (std::size_t i = k; i-- > 0 && match;) {
                match = folder.has_filename() && same(show(folder.filename()), parts[i]);
                folder = folder.parent_path();
            }
            if (match && !folder.empty() && exists(folder / inside)) return folder;
        }
    }
    return std::nullopt;
}

namespace {

// What identify's answer depends on: its command, the recompiler's own file and every file of the
// input (a folder's, recursively) by file_stamp (identity, size, write and change time). Nothing
// when a stamp is missing (a drive without change times), a file changed in the last two seconds
// (the times' resolution: an edit in the same tick could hide), or a folder too large to list cheaply.
std::optional<std::string> identify_fingerprint(const std::vector<std::string>& words, const fs::path& qilin, const fs::path& input,
                                                const std::atomic<bool>* cancel) {
    std::string out = "identify-cache 2\n";
    const auto field = [&](std::string_view value) {
        out += std::to_string(value.size()) + ':';
        out.append(value);
    };
    out += std::to_string(words.size()) + '\n';
    for (const std::string& w : words) field(w);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto add = [&](const fs::path& file, const std::string& name) {
        if (cancel && *cancel) return false;
        const auto stamp = file_stamp(file);
        if (!stamp || stamp->newest + 2 >= now) return false;
        field(name);
        field(stamp->key);
        return true;
    };
    if (!add(qilin, "qilin")) return std::nullopt;
    std::error_code ec;
    const auto root = long_path(input);
    if (!fs::is_directory(root, ec)) {
        if (ec) return std::nullopt;
        if (!add(input, ".")) return std::nullopt;
        // A .cue or .gdi is only the sheet: identify reads the tracks it names, so a track
        // replaced beside an unchanged sheet (a bad dump made again) must be asked again.
        std::string extension = show(input.extension());
        for (char& c : extension)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (extension == ".cue" || extension == ".gdi") {
            const auto sheet = read_file(input, 1 << 20);
            if (!sheet) return std::nullopt;
            // A text that isn't a sheet at all: identify answers it from the sheet alone.
            if (const auto files = disc_files(show(input.filename()), *sheet, DiscFileMode::local_paths)) {
                const fs::path folder = fs::absolute(input, ec).parent_path();
                if (ec) return std::nullopt;
                for (std::size_t i = 1; i < files->size(); ++i) {
                    const auto track = resolve_disc_track_reference(long_path(folder), (*files)[i]);
                    if (!track || !add(*track, (*files)[i])) return std::nullopt;
                }
            }
        }
        return out;
    }
    std::vector<std::pair<std::string, fs::path>> files;
    size_t seen = 0;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if ((cancel && *cancel) || ++seen > 200000) return std::nullopt;
        // The recompiler may read through symlinks or Windows junctions the iterator does not traverse.
        const auto status = it->symlink_status(ec);
        if (ec) return std::nullopt;
        if (fs::is_regular_file(status)) files.emplace_back(show(it->path().lexically_relative(root)), it->path());
        else if (!fs::is_directory(status)) return std::nullopt;
    }
    if (ec) return std::nullopt;
    std::sort(files.begin(), files.end());
    for (const auto& [name, path] : files)
        if (!add(path, name)) return std::nullopt;
    return out;
}

// The answer kept for a fingerprint: its digest, then ok, code, title, id, version and message, a line each.
std::optional<InputCheck> cached_answer(const fs::path& file, const std::string& digest) {
    const auto text = read_file(file, 64 * 1024);
    if (!text) return std::nullopt;
    std::vector<std::string> lines;
    for (std::string_view rest = *text; !rest.empty();) {
        const std::size_t end = rest.find('\n');
        lines.emplace_back(rest.substr(0, end));
        rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
    }
    if (lines.size() != 7 || lines[0] != digest || lines[1] != "1" || lines[2] != "0") return std::nullopt;
    InputCheck out;
    out.ok = true;
    out.code = 0;
    out.title = lines[3];
    out.id = lines[4];
    out.version = lines[5];
    out.message = lines[6];
    return out;
}

std::string one_line(std::string text) {
    for (char& c : text)
        if (c == '\n' || c == '\r') c = ' ';
    return text;
}

struct InputLogs {
    fs::path directory;
    fs::path out_name;
    fs::path err_name;

    std::expected<void, std::string> reserve(const fs::path& logs, std::string_view operation) {
        static std::atomic<uint64_t> serial{0};
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 32; ++attempt) {
            const auto candidate = logs / ("." + std::string(operation) + "-" + std::to_string(tick) + "-" +
                                           std::to_string(serial.fetch_add(1, std::memory_order_relaxed)));
            std::error_code ec;
            if (fs::create_directory(long_path(candidate), ec)) {
                directory = candidate;
                return {};
            }
            if (ec && ec != std::errc::file_exists) return std::unexpected(ec.message());
        }
        return std::unexpected(std::string("could not reserve a folder for the logs"));
    }

    // Each call reads its own files. The shared copies are for diagnostics.
    void publish(const fs::path& logs) const {
        for (const auto& name : {out_name, err_name}) {
            std::error_code ignored;
            fs::copy_file(long_path(directory / name), long_path(logs / name), fs::copy_options::overwrite_existing, ignored);
        }
    }

    ~InputLogs() {
        if (directory.empty()) return;
        std::error_code ignored;
        fs::remove(long_path(directory / out_name), ignored);
        fs::remove(long_path(directory / err_name), ignored);
        fs::remove(long_path(directory), ignored);
    }
};

}  // namespace

InputCheck check_input(const Kit& kit, const fs::path& selection, const std::atomic<bool>* cancel) {
    InputCheck out;
    const auto fail = [&](std::string message) {
        out.ok = false;
        out.message = std::move(message);
        return out;
    };
    const auto stopped = [&] { return fail("Checking the input was stopped."); };
    if (cancel && *cancel) return stopped();
    std::error_code ec;
    if (selection.empty()) return fail("Choose your " + kit.input_noun + " again.");
    const fs::path input = fs::absolute(selection, ec);
    if (ec) return fail("Can't open " + show(selection) + " (" + ec.message() + "). Choose your " + kit.input_noun + " again.");
    if (!generic_path_text(input))
        return fail("The selected " + kit.input_noun + " has a path that cannot be encoded as UTF-8.");
    const fs::file_status status = fs::status(long_path(input), ec);
    // Missing, or there but out of reach (no permission, a drive gone): each said as it is.
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
        return fail("Can't open " + show(input) + " (" + ec.message() + "). Choose your " + kit.input_noun + " again.");
    if (!fs::exists(status)) return fail("Can't find " + show(input) + ". Choose your " + kit.input_noun + " again.");
    if (fs::is_directory(status)) {
        if (kit.input == InputKind::File) return fail("That's a folder, not your " + kit.input_noun + ". " + kit.input_hint);
    } else if (kit.disc_images.empty() || !is_disc_image(kit, input)) {  // (a Dolphin image goes to identify: refused_image)
        if (kit.input == InputKind::Folder) return fail("That's a file, not a folder. " + kit.input_hint);
        if (!fs::is_regular_file(status)) return fail("That's not your " + kit.input_noun + ". " + kit.input_hint);
        if (!input_name_ok(kit, input)) {
            // Named: "That's a .rvz file", so a player with another kind of image knows what to change.
            std::string ext = show(input.extension());
            for (char& c : ext)
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (ext.size() < 2) return fail("That's not your " + kit.input_noun + ". " + kit.input_hint);
            return fail("That's a " + ext + " file, and this download reads " + list_extensions(kit.input_extensions) + " files. " + kit.input_hint);
        }
    }

    // The recompiler's answer.
    const fs::path logs = kit.work / "logs";
    fs::create_directories(long_path(logs), ec);
    if (ec) return fail("Can't make the folder " + show(logs) + ": " + ec.message() + ".");
    const auto words = expand_command(kit, kit.identify, input);
    if (!words)
        return fail(show(kit.game_file().lexically_relative(kit.top)) + "'s identify can't be used (" + words.error() + "). Unpack the download again.");
    Command c = tool(from_utf8(words->front()), {words->begin() + 1, words->end()}, kit.work, {});
    if (c.exe.is_relative()) c.exe = kit.kit / c.exe;
    // Identifying an unchanged input can take seconds. Save successful checks, and retry failures
    // because dependencies outside the input folder, such as firmware fonts, can appear afterward.
    const fs::path cache = logs / "identify-cache.txt";
    const auto fingerprint = identify_fingerprint(*words, c.exe, input, cancel);
    if (cancel && *cancel) return stopped();
    const std::string digest = fingerprint ? sha256_hex(*fingerprint) : std::string();
    if (fingerprint)
        if (auto kept = cached_answer(cache, digest)) return *kept;
    const std::string checking = "Checking " + kit.the_input() + " failed";
    InputLogs stage{{}, "identify.json", "identify-errors.txt"};
    if (const auto reserved = stage.reserve(logs, "identify"); !reserved)
        return fail(checking + ": " + reserved.error() + ".");
    c.out = stage.directory / stage.out_name;
    c.err = stage.directory / stage.err_name;
    const auto code = run(c, cancel);
    if (cancel && *cancel) return stopped();
    if (!code) return fail(checking + ": the recompiler didn't start (" + code.error() + ").");
    stage.publish(logs);
    const auto text = read_file(c.out, 1 << 20);
    if (!text) return fail(checking + ": " + text.error() + ".");
    const auto doc = json::parse(*text);
    const auto first_error = [&] {
        // The last line it wrote: where a tool says what stopped it (the first of the last three
        // was what it was doing before).
        const std::string errors = tail(c.err, 1);
        return errors.empty() ? std::string() : ": " + std::string(trim(errors));
    };
    if (!doc || !doc->is_object() || !doc->find("ok") || !doc->find("ok")->is_bool())
        return fail(checking + " (the recompiler gave no answer, " + describe_exit(*code) + ")" + first_error() + ".");
    for (const char* field : {"title", "id", "version", "message"}) {
        const auto* value = doc->find(field);
        if (value && !value->is_string()) return fail(checking + " (the recompiler returned an invalid " + field + ").");
    }
    const bool ok = doc->bool_or("ok", false);
    // Both must agree: a tool that says ok but fails (or the reverse) is broken.
    if (ok != (*code == 0) || (*code != 0 && *code != 2 && *code != 3))
        return fail(checking + " (the recompiler's answer and its " + describe_exit(*code) + " disagree)" + first_error() + ".");
    out.title = std::string(doc->string_or("title", ""));
    out.id = std::string(doc->string_or("id", ""));
    out.version = std::string(doc->string_or("version", ""));
    out.message = std::string(doc->string_or("message", ""));
    out.ok = ok;
    out.code = *code;
    if (out.message.empty()) {
        if (ok) out.message = "This is " + (out.title.empty() ? kit.build : out.title) + ": the right " + kit.input_noun + ".";
        else if (*code == 3) out.message = "This isn't " + kit.the_input() + " this download needs: it is for " + kit.wanted() + ".";
        else out.message = "Can't read " + kit.the_input() + ". This download is for " + kit.wanted() + ".";
    }
    if (fingerprint && ok)
        (void)write_file(cache, digest + "\n1\n0\n" + one_line(out.title) + "\n" +
                                    one_line(out.id) + "\n" + one_line(out.version) + "\n" + one_line(out.message));
    else
        fs::remove(long_path(cache), ec);
    return out;
}

std::string not_any_of(const std::vector<Kit>& kits, const InputCheck& what, std::string_view kind) {
    std::string it = what.title;
    if (!what.id.empty()) it += ", " + what.id;
    if (!what.version.empty()) it += " version " + what.version;
    if (!kind.empty()) it += ", " + std::string(kind);
    // The game of the same name (before its region: "Wii Sports" of "Wii
    // Sports (Europe)"), if exactly one is: then only it is named.
    const auto name = [](std::string_view s) { return std::string(trim(s.substr(0, s.find(" (")))); };
    std::vector<std::string> wanted, same;
    for (const Kit& k : kits) {
        wanted.push_back(k.wanted());
        if (!name(what.title).empty() && (name(k.build) == name(what.title) || name(k.title) == name(what.title))) same.push_back(k.wanted());
    }
    if (same.size() == 1) wanted = same;
    std::string list;
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        if (i) list += i + 1 < wanted.size() ? "; " : wanted.size() > 2 ? "; or " : " or ";
        list += wanted[i];
    }
    return "This is " + it + ". This download is for " + list + ".";
}

// The answer of the one kit for the same game as `title` (its name before its region), when that
// kit refused it (exit 3) with words of its own: they say what this copy is and what it needs (its
// main.dol's hashes, the plan it lacks), which the general "This download is for ..." would lose.
const InputCheck* same_game_refusal(const std::vector<Kit>& kits, const std::vector<int>& order, const std::vector<InputCheck>& answers,
                                    std::string_view title) {
    const auto name = [](std::string_view s) { return std::string(trim(s.substr(0, s.find(" (")))); };
    if (name(title).empty()) return nullptr;
    const InputCheck* found = nullptr;
    for (std::size_t j = 0; j < answers.size() && j < order.size(); ++j) {
        const Kit& k = kits[static_cast<std::size_t>(order[j])];
        if (name(k.build) != name(title) && name(k.title) != name(title)) continue;
        if (found) return nullptr;  // two kits of that game: neither speaks for it
        found = &answers[j];
    }
    return found && found->code == 3 && !found->message.empty() ? found : nullptr;
}

Routed identify_input(const std::vector<Kit>& kits, const fs::path& input, int preferred) {
    Routed out;
    if (kits.empty()) return out;
    std::vector<int> order;
    const int count = static_cast<int>(kits.size());
    if (preferred >= 0 && preferred < count) order.push_back(preferred);
    for (int i = 0; i < count; ++i)
        if (i != preferred) order.push_back(i);
    std::vector<InputCheck> answers;
    for (const int i : order) {
        InputCheck check = check_input(kits[static_cast<std::size_t>(i)], input);
        if (check.ok) {
            out.game = i;
            out.check = std::move(check);
            return out;
        }
        answers.push_back(std::move(check));
    }
    out.check = answers.front();
    if (kits.size() == 1 || (preferred >= 0 && preferred < count)) return out;
    // Dropped onto a list of games: what it is, if any answer knows, and
    // which game it would have to be.
    const auto known = std::find_if(answers.begin(), answers.end(), [](const InputCheck& c) { return !c.title.empty(); });
    if (known == answers.end()) return out;
    if (const InputCheck* own = same_game_refusal(kits, order, answers, known->title)) {
        out.check = *own;
        return out;
    }
    out.check = *known;
    out.check.message = not_any_of(kits, *known);
    return out;
}

std::optional<InputCheck> refused_image(const std::vector<Kit>& kits, const fs::path& image, int preferred) {
    if (kits.empty() || kits.front().disc_images.empty() || !is_disc_image(kits.front(), image)) return std::nullopt;
    std::vector<int> order;
    const int count = static_cast<int>(kits.size());
    if (preferred >= 0 && preferred < count) order.push_back(preferred);
    for (int i = 0; i < count; ++i)
        if (i != preferred) order.push_back(i);
    std::vector<InputCheck> answers;
    for (const int i : order) {
        InputCheck check = check_input(kits[static_cast<std::size_t>(i)], image);
        if (check.code != 3) return std::nullopt;  // its game, or a header identify can't read
        answers.push_back(std::move(check));
    }
    if (kits.size() == 1) return answers.front();
    const auto known = std::find_if(answers.begin(), answers.end(), [](const InputCheck& c) { return !c.title.empty(); });
    if (known == answers.end()) return answers.front();
    if (const InputCheck* own = same_game_refusal(kits, order, answers, known->title)) return *own;
    InputCheck out = *known;
    std::string ext = show(image.extension());
    for (char& c : ext)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    out.message = not_any_of(kits, *known, ext.size() > 1 ? "a " + ext + " image" : std::string());
    return out;
}

std::expected<std::vector<LibraryDisc>, std::string> scan_library(const Kit& kit, const fs::path& folder) {
    if (folder.empty()) return std::unexpected(std::string("Choose a folder to scan for discs."));
    if (!generic_path_text(folder)) return std::unexpected("The selected folder has a path that cannot be encoded as UTF-8.");
    std::error_code ec;
    const fs::path root = fs::absolute(folder, ec);
    if (ec) return std::unexpected("Can't open " + show(folder) + " (" + ec.message() + ").");
    const fs::path logs = kit.work / "logs";
    fs::create_directories(long_path(logs), ec);
    if (ec) return std::unexpected("Can't make " + show(logs) + " (" + ec.message() + ").");

    InputLogs stage{{}, "library.json", "library-errors.txt"};
    if (const auto reserved = stage.reserve(logs, "library"); !reserved)
        return std::unexpected("The disc scan couldn't prepare its logs (" + reserved.error() + ").");
    Command command = tool(kit.qilin(), {"library", show(root), "--json"}, kit.work, stage.directory / stage.out_name);
    command.err = stage.directory / stage.err_name;
    const auto code = run(command);
    if (!code) return std::unexpected("The disc scan couldn't start (" + code.error() + ").");
    stage.publish(logs);
    const auto text = read_file(command.out, 16 * 1024 * 1024);
    const auto answer = json::parse(text ? std::string_view(*text) : std::string_view{});
    if (*code != 0) {
        const std::string_view message = answer ? answer->string_or("message", "") : std::string_view{};
        if (!message.empty()) return std::unexpected(std::string(message));
        const std::string errors = tail(command.err, 1);
        if (!trim(errors).empty()) return std::unexpected(std::string(trim(errors)));
        return std::unexpected("Scanning the folder failed (" + describe_exit(*code) + ").");
    }

    const auto invalid = std::unexpected(std::string("The recompiler returned an invalid disc list. See ") + show(logs / stage.out_name) + ".");
    if (!answer || !answer->is_object()) return invalid;
    const json::Value* discs = answer->find("discs");
    const json::Value* message = answer->find("message");
    if (!discs || !discs->is_array() || !message || !message->is_string()) return invalid;

    std::vector<LibraryDisc> found;
    found.reserve(discs->items.size());
    for (const json::Value& disc : discs->items) {
        const std::string_view game = disc.string_or("game", "");
        const std::string_view name = disc.string_or("path", "");
        if (!portable_plain_name(game) || name.empty() || name.find('\0') != std::string_view::npos) return invalid;
        fs::path path = from_utf8(name);
        if (!path.is_absolute()) return invalid;
        found.push_back({std::string(game), std::move(path)});
    }
    return found;
}

}  // namespace qilin::launcher
