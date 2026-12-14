// Checking the player's data (input.hpp).
#include "input.hpp"

#include <algorithm>
#include <system_error>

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

InputCheck check_input(const Kit& kit, const fs::path& input) {
    InputCheck out;
    const auto fail = [&](std::string message) {
        out.ok = false;
        out.message = std::move(message);
        return out;
    };
    std::error_code ec;
    const fs::file_status status = fs::status(long_path(input), ec);
    // Missing, or there but out of reach (no permission, a drive gone): each said as it is.
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
        return fail("Can't open " + show(input) + " (" + ec.message() + "). Choose your " + kit.input_noun + " again.");
    if (!fs::exists(status)) return fail("Can't find " + show(input) + ". Choose your " + kit.input_noun + " again.");
    if (fs::is_directory(status)) {
        if (kit.input == InputKind::File) return fail("That's a folder, not your " + kit.input_noun + ". " + kit.input_hint);
    } else {
        if (kit.input == InputKind::Folder) return fail("That's a file, not a folder. " + kit.input_hint);
        if (!fs::is_regular_file(status) || !input_name_ok(kit, input)) return fail("That's not your " + kit.input_noun + ". " + kit.input_hint);
    }

    // The recompiler's answer.
    const fs::path logs = kit.work / "logs";
    fs::create_directories(logs, ec);
    if (ec) return fail("Can't make the folder " + show(logs) + ": " + ec.message() + ".");
    const auto words = expand_command(kit, kit.identify, input);
    if (!words)
        return fail(show(kit.game_file().lexically_relative(kit.top)) + "'s identify can't be used (" + words.error() + "). Unpack the download again.");
    Command c = tool(from_utf8(words->front()), {words->begin() + 1, words->end()}, kit.work, logs / "identify.json");
    if (c.exe.is_relative()) c.exe = kit.kit / c.exe;
    c.err = logs / "identify-errors.txt";
    const auto code = run(c);
    const std::string checking = "Checking " + kit.the_input() + " failed";
    if (!code) return fail(checking + ": the recompiler didn't start (" + code.error() + ").");
    const auto text = read_file(c.out, 1 << 20);
    if (!text) return fail(checking + ": " + text.error() + ".");
    const auto doc = json::parse(*text);
    const auto first_error = [&] {
        const std::string errors = tail(c.err, 3);
        return errors.empty() ? std::string() : ": " + std::string(trim(errors.substr(0, errors.find('\n'))));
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
    if (out.message.empty()) {
        if (ok) out.message = "This is " + (out.title.empty() ? kit.build : out.title) + ": the right " + kit.input_noun + ".";
        else if (*code == 3) out.message = "This isn't " + kit.the_input() + " this download needs: it is for " + kit.wanted() + ".";
        else out.message = "Can't read " + kit.the_input() + ". This download is for " + kit.wanted() + ".";
    }
    return out;
}

std::string not_any_of(const std::vector<Kit>& kits, const InputCheck& what) {
    std::string it = what.title;
    if (!what.id.empty()) it += ", " + what.id;
    if (!what.version.empty()) it += " version " + what.version;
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
    out.check = *known;
    out.check.message = not_any_of(kits, *known);
    return out;
}

std::expected<std::vector<LibraryDisc>, std::string> scan_library(const Kit& kit, const fs::path& folder) {
    if (folder.empty()) return std::unexpected(std::string("Choose a folder to scan for discs."));
    std::error_code ec;
    const fs::path root = fs::absolute(folder, ec);
    if (ec) return std::unexpected("Can't open " + show(folder) + " (" + ec.message() + ").");
    const fs::path logs = kit.work / "logs";
    fs::create_directories(logs, ec);
    if (ec) return std::unexpected("Can't make " + show(logs) + " (" + ec.message() + ").");

    Command command = tool(kit.qilin(), {"library", show(root), "--json"}, kit.work, logs / "library.json");
    command.err = logs / "library-errors.txt";
    const auto code = run(command);
    if (!code) return std::unexpected("The disc scan couldn't start (" + code.error() + ").");
    const auto text = read_file(command.out, 16 * 1024 * 1024);
    const auto answer = json::parse(text ? std::string_view(*text) : std::string_view{});
    if (*code != 0) {
        const std::string_view message = answer ? answer->string_or("message", "") : std::string_view{};
        if (!message.empty()) return std::unexpected(std::string(message));
        const std::string errors = tail(command.err, 1);
        if (!trim(errors).empty()) return std::unexpected(std::string(trim(errors)));
        return std::unexpected("Scanning the folder failed (" + describe_exit(*code) + ").");
    }

    const auto invalid = std::unexpected(std::string("The recompiler returned an invalid disc list. See ") + show(command.out) + ".");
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
