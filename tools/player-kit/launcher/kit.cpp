// The download's layout, game.txt and small file helpers (kit.hpp). The
// system's own parts (own_path, show, claim_folder, cpu_identity) are
// platform_*.cpp's.
#include "kit.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#if defined(_WIN32)
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <system_error>
#include <tuple>
#include <vector>

#include "hash.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

bool plain_name(std::string_view s) {
    return portable_plain_name(s);
}

// What game.txt says when it has none of the data keys: a Dreamcast disc
// image, as the first downloads (Toy Commander's) had it.
constexpr std::string_view kDefaultExtensions = "cue;gdi;chd";
constexpr std::string_view kDefaultDiscHint = "Choose your disc's .cue file (with its .bin tracks beside it), its .gdi or its .chd.";
constexpr std::string_view kDefaultIdentify = "{qilin} identify {input} --json --build {game:build}";
constexpr std::string_view kDefaultStep = "{qilin} lift {input} --out {gen} --files 64";
constexpr int kMaxSteps = 9;

std::unexpected<std::string> bad_kit(std::string_view why) {
    return std::unexpected("kit/game.txt " + std::string(why) + ". Unpack the download again.");
}

}  // namespace

fs::path Kit::game_exe() const { return work / from_utf8(exe); }
fs::path Kit::qilin() const { return kit_tool("qilin"); }
fs::path Kit::kit_tool(std::string_view name) const { return kit / from_utf8(std::string(name) + std::string(executable_suffix())); }

fs::path Kit::compiler() const {
    // game.txt's `compiler`: a path in the kit (the bundled one), or an
    // absolute one (macOS: Apple's, from the Command Line Tools).
    const fs::path p = from_utf8(compiler_path);
    return p.is_absolute() ? p : kit / p;
}

std::string Kit::wanted() const {
    std::string s = build;
    if (!product.empty()) s += ", " + product;
    if (!disc_version.empty()) s += " version " + disc_version;
    return s;
}

std::expected<std::vector<std::string>, std::string> expand_command(const Kit& kit, std::string_view text, const fs::path& input) {
    auto words = split_command(text);
    if (!words) return std::unexpected(words.error());
    if (words->empty()) return std::unexpected(std::string("an empty command"));
    const auto lookup = [&](std::string_view name) -> std::optional<std::string> {
        if (name == "qilin") return show(kit.qilin());
        if (name == "kit") return show(kit.kit);
        if (name == "input") return show(path_for_tools(input));
        if (name == "gen") return show(kit.work / "gen");
        if (name == "work") return show(kit.work);
        if (name == "data") {
            std::error_code ec;
            const fs::path data = fs::absolute(kit.user, ec);  // (the recompiler runs in work/)
            return show(ec ? kit.user : data);
        }
        if (name.starts_with("tool:")) {
            const std::string_view tool = name.substr(5);
            if (!plain_name(tool)) return std::nullopt;
            return show(kit.kit_tool(tool));
        }
        if (name.starts_with("game:")) {
            const auto it = kit.about.find(name.substr(5));
            if (it == kit.about.end()) return std::nullopt;
            return it->second;
        }
        return std::nullopt;
    };
    std::vector<std::string> out;
    for (const std::string& word : *words) {
        auto expanded = expand_placeholders(word, lookup);
        if (!expanded) return std::unexpected(expanded.error());
#if defined(_WIN32)
        // After a \\?\ (a very deep folder's path) Windows takes a '/' for a letter of a name: "{input}/sys/main.dol" wasn't found.
        if (const auto deep = expanded->find("\\\\?\\"); deep != std::string::npos)
            std::replace(expanded->begin() + static_cast<std::ptrdiff_t>(deep), expanded->end(), '/', '\\');
#endif
        out.push_back(std::move(*expanded));
    }
    if (out.front().empty()) return std::unexpected("the command's executable is empty");
    return out;
}

namespace {

using Settings = std::map<std::string, std::string, std::less<>>;

// Where the kit is beside the launcher: <folder>/kit, or in a macOS app
// (<Title>.app/Contents/MacOS/<launcher>) Contents/Resources/kit. The app
// may be read-only (or moved aside by Gatekeeper's translocation), so its
// builds go to the data folder.
struct Layout {
    fs::path top, kit;
    bool app_bundle = false;
};

Layout layout_of(const fs::path& launcher) {
    Layout l;
    l.top = launcher.parent_path();
    l.kit = l.top / "kit";
    l.app_bundle = l.top.filename() == "MacOS" && l.top.parent_path().filename() == "Contents" &&
                   l.top.parent_path().parent_path().extension() == ".app";
    if (l.app_bundle) {
        l.top = l.top.parent_path().parent_path();
        l.kit = l.top / "Contents" / "Resources" / "kit";
    }
    return l;
}

// A plain relative path that stays inside its folder: never "..", never absolute.
std::string portable_relative_path(std::string text) {
    std::replace(text.begin(), text.end(), '\\', '/');
    return text;
}

bool inside_relative(std::string_view text) {
    const fs::path p = from_utf8(portable_relative_path(std::string(text)));
    bool inside = !p.empty() && !p.is_absolute() && !p.has_root_name() && !p.has_root_directory();
    for (const fs::path& part : p)
        inside = inside && (part.empty() || part == "." || (part != ".." && portable_plain_name(show(part))));
    return inside;
}

// One game from its settings (game.txt's, with a game's own over them).
// `source` names the file a mistake is in; `several` is a download with
// several games, whose builds go to work/<game>; `user` is the data folder
// given (the tests), its own for a download of one game, else a folder in it
// per game.
std::expected<Kit, std::string> make_kit(const fs::path& launcher, const Layout& layout, Settings about, std::string_view source,
                                         const fs::path& definition, std::string_view download, std::string_view download_title,
                                         const std::string& version, const fs::path& user) {
    const auto bad = [&](std::string_view why) -> std::unexpected<std::string> {
        return std::unexpected(std::string(source) + " " + std::string(why) + ". Unpack the download again.");
    };
    Kit k;
    k.launcher = launcher;
    k.top = layout.top;
    k.kit = layout.kit;
    k.definition = definition;
    k.about = std::move(about);
    const auto has = [&](std::string_view key) { return k.about.find(key) != k.about.end(); };
    const auto get = [&](std::string_view key, std::string_view fallback = {}) {
        const auto it = k.about.find(key);
        return it == k.about.end() ? std::string(fallback) : it->second;
    };
    k.game = get("game");
    // save_env: the game's own variable for its data folder, which it reads before QILIN_SAVE_DIR
    // (Beat the Beat's BEATTHEBEAT_SAVE_DIR). Set, it is the launcher's folder too: before, the
    // launcher kept its disc choice and build in the default folder while the game played (and
    // saved) in the other, so a build was never found ready.
    k.save_env = trim(get("save_env"));
    if (!k.save_env.empty() &&
        (!k.save_env.ends_with("_SAVE_DIR") || k.save_env.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos))
        return bad("says save_env = " + k.save_env + " (an environment variable's name ending in _SAVE_DIR)");
    k.title = get("title");
    k.exe = get("exe");
    k.boot = get("boot");
    k.build = get("build");
    k.product = get("product");
    k.disc_version = get("disc_version");
    k.package = get("package");
    k.repo = get("repo");
    k.download = download.empty() ? k.game : std::string(download);
    k.download_title = download_title.empty() ? k.title : std::string(download_title);
    k.release_tag_prefix = get("release_tag_prefix", k.download + "-v");
    k.release_asset_prefix = get("release_asset_prefix", k.package + "-");
    k.compiler_path = get("compiler", "toolchain/bin/x86_64-w64-mingw32-clang++.exe");
    k.compiler_args = split_flags(get("compiler_args"), "");
    if (k.compiler_path.empty()) return bad("has an empty compiler path");
    if (!from_utf8(k.compiler_path).is_absolute()) {
        k.compiler_path = portable_relative_path(std::move(k.compiler_path));
        if (!inside_relative(k.compiler_path)) return bad("has a compiler path outside the kit");
    }
    if (!plain_name(k.game) || k.title.empty() || !plain_name(k.exe) || k.build.empty())
        return bad("is incomplete (it needs game, title, exe and build)");
    if (has("runner_lib")) {
        // Only an archive directly in kit/lib: "lib/libgame_runner.a".
        const std::string archive = get("runner_lib");
        constexpr std::string_view lib = "lib/";
        if (!archive.starts_with(lib) || !plain_name(std::string_view(archive).substr(lib.size())) || !archive.ends_with(".a"))
            return bad("says runner_lib = " + archive + " (an archive directly in lib/, lib/<name>.a)");
        k.runner_lib = archive;
    }
    // On/off keys: absent is the default, else 0 or 1.
    const auto flag = [&](std::string_view key, bool fallback, bool& into) -> bool {
        const std::string text = get(key, fallback ? "1" : "0");
        if (text != "0" && text != "1") return false;
        into = text == "1";
        return true;
    };
    for (const auto& [key, fallback, into] : {std::tuple<std::string_view, bool, bool*>{"extract_disc_images", false, &k.extract_disc_images},
                                              {"prepare_shaders", false, &k.prepare_shaders},
                                              {"library_scan", false, &k.library_scan},
                                              {"crash_report", false, &k.crash_report},
                                              {"identify_images", false, &k.identify_images},
                                              {"saves_commands", false, &k.saves_commands},
                                              {"restarts", false, &k.restarts},
                                              {"ios", true, &k.ios}})
        if (!flag(key, fallback, *into)) return bad("says " + std::string(key) + " = " + get(key) + " (0 or 1)");
    k.companion = portable_relative_path(get("companion"));
    k.companion_label = get("companion_label");
    if (k.companion.empty() != k.companion_label.empty()) return bad("has one of companion and companion_label (both or neither)");
    if (!k.companion.empty() && (!inside_relative(k.companion) || !k.companion.ends_with(".ps1")))
        return bad("says companion = " + k.companion + " (a .ps1 file inside kit/)");
    k.content_check = get("content_check");
    k.content_unlock = get("content_unlock");
    k.content_label = get("content_label");
    if (k.content_check.empty() != k.content_unlock.empty() || k.content_check.empty() != k.content_label.empty())
        return bad("has some of content_check, content_unlock and content_label (all three or none)");
    k.ios_extra = get("ios_extra");
    k.ios_extra_folder = portable_relative_path(get("ios_extra_folder"));
    if (k.ios_extra.empty() != k.ios_extra_folder.empty() || (!k.ios_extra_folder.empty() && !inside_relative(k.ios_extra_folder)))
        return bad("has one of ios_extra and ios_extra_folder, or a folder outside the game's (both or neither)");
    k.texture_packs = portable_relative_path(get("texture_packs"));
    if (!k.texture_packs.empty() && !inside_relative(k.texture_packs))
        return bad("says texture_packs = " + k.texture_packs + " (a folder inside the game's data folder)");
    k.crash_captures = portable_relative_path(get("crash_captures"));
    if (!k.crash_captures.empty() && !inside_relative(k.crash_captures))
        return bad("says crash_captures = " + k.crash_captures + " (a folder inside the game's data folder)");
    const std::string data_folder = get("data_folder", "user");
    if (data_folder != "user" && data_folder != "beside") return bad("says data_folder = " + data_folder + " (user or beside)");
    k.data_beside = data_folder == "beside";

    // The player's data.
    const std::string input = get("input", "file");
    if (input == "file") k.input = InputKind::File;
    else if (input == "folder") k.input = InputKind::Folder;
    else if (input == "either") k.input = InputKind::Either;
    else return bad("says input = " + input + " (file, folder or either)");
    if (k.extract_disc_images && k.input != InputKind::Either) return bad("has extract_disc_images = 1, which needs input = either");
    if (k.input != InputKind::Folder) k.input_extensions = split_extensions(get("input_extensions", kDefaultExtensions));
    if (k.identify_images && !k.extract_disc_images) return bad("has identify_images = 1, which needs extract_disc_images = 1");
    k.input_noun = get("input_noun", k.input == InputKind::Folder ? "game folder" : "disc");
    k.build_time = get("build_time", "a few minutes, up to 15 on a slower computer");
    if (k.input_noun.empty()) return bad("has an empty input_noun");
    std::string hint;
    if (k.input == InputKind::Folder) hint = "Choose the folder that holds your " + k.input_noun + ".";
    else if (k.input == InputKind::Either)
        hint = "Choose the folder that holds your " + k.input_noun + ", or its " +
               (k.input_extensions.empty() ? std::string("file") : list_extensions(k.input_extensions) + " file") + ".";
    else if (k.input_extensions == split_extensions(kDefaultExtensions)) hint = kDefaultDiscHint;
    else if (k.input_extensions.empty()) hint = "Choose your " + k.input_noun + "'s file.";
    else hint = "Choose your " + k.input_noun + "'s " + list_extensions(k.input_extensions) + " file.";
    k.input_hint = get("input_hint", hint);
    k.disc_images = split_extensions(get("dolphin_images"));
    if (!k.disc_images.empty() && k.input != InputKind::Folder) return bad("has dolphin_images, which needs input = folder");
    k.native_images = split_extensions(get("native_images"));
    for (const std::string& extension : k.native_images)
        if (std::find(k.disc_images.begin(), k.disc_images.end(), extension) == k.disc_images.end())
            return bad("has native_images = " + get("native_images") + ", each of which must be in dolphin_images too");

    // The commands: identify, the recompiler's steps, the game's arguments.
    k.identify = get("identify", kDefaultIdentify);
    for (int n = 1; n <= kMaxSteps; ++n) {
        const std::string key = "step." + std::to_string(n);
        if (has(key)) {
            if (static_cast<int>(k.steps.size()) != n - 1) return bad("has " + key + " without step." + std::to_string(n - 1));
            k.steps.push_back(get(key));
        }
    }
    for (const auto& [key, value] : k.about)
        if (key.starts_with("step.")) {
            const std::string_view n = std::string_view(key).substr(5);
            int number = 0;
            const auto [p, ec] = std::from_chars(n.data(), n.data() + n.size(), number);
            if (ec != std::errc{} || p != n.data() + n.size() || number < 1 || number > kMaxSteps || n != std::to_string(number))
                return bad("has " + key + " (steps are step.1 to step." + std::to_string(kMaxSteps) + ")");
        }
    if (k.steps.empty()) k.steps.push_back(std::string(kDefaultStep));
    k.run_args = get("run_args", "{input}");
    k.run_options = get("run_options");
    k.run_once = get("run_once");
    for (const auto& [key, text] : {std::pair<std::string_view, const std::string*>{"run_options", &k.run_options}, {"run_once", &k.run_once}})
        if (const auto options = parse_run_options(*text); !options) return bad("has a " + std::string(key) + " that " + options.error());
    // `old_files = Play Ghoulies.bat; work/kit.ninja` and `old_input_file =
    // work/disc-folder.txt`: ';'-separated, relative to the download folder.
    // Toy Commander's own (the .bat, play.ps1's work/disc.txt) are tidy.cpp's
    // built-in ones.
    const auto list = [&](std::string_view key) {
        std::vector<std::string> out;
        const std::string text = get(key);
        for (std::string_view rest = text; !rest.empty();) {
            const size_t end = std::min(rest.find(';'), rest.size());
            const std::string_view item = trim(rest.substr(0, end));
            rest.remove_prefix(std::min(end + 1, rest.size()));
            if (item.empty()) continue;
            // Only plain relative paths inside the download: never "..", never absolute.
            if (inside_relative(item)) out.push_back(portable_relative_path(std::string(item)));
        }
        return out;
    };
    k.old_files = list("old_files");
    k.old_input_files = list("old_input_file");
    // input_inside (input = folder or either): what the game folder holds, so a choice of something
    // inside it (the disc's sys folder, its sys/main.dol) is taken for the folder (input_folder_for).
    k.input_inside = list("input_inside");
    const std::string programs = get("input_program");  // (not by list(), which passes over what leaves the folder)
    for (std::size_t at = 0; at <= programs.size();) {
        const std::size_t end = std::min(programs.find(';', at), programs.size());
        const std::string name(trim(std::string_view(programs).substr(at, end - at)));
        at = end + 1;
        if (name.empty()) continue;
        if (!portable_plain_name(name)) return bad("has " + name + " in input_program (files' names, without their folders)");
        k.input_program.push_back(name);
    }
    if (!trim(get("input_program")).empty()) {
        if (k.input == InputKind::File) return bad("has input_program, which needs input = folder or either");
        if (k.input_program.empty()) return bad("says input_program = " + get("input_program") + " (files' names, without their folders)");
    }
    k.input_parent = get("input_parent");
    if (!k.input_parent.empty() && (k.input != InputKind::Folder || !portable_plain_name(k.input_parent)))
        return bad("says input_parent = " + k.input_parent + " (one folder's name, with input = folder)");
    if (!trim(get("input_inside")).empty()) {
        if (k.input == InputKind::File) return bad("has input_inside, which needs input = folder or either");
        if (k.input_inside.empty()) return bad("says input_inside = " + get("input_inside") + " (paths inside the game folder, such as sys/main.dol)");
    }
    const auto number = [&](std::string_view key, std::uint64_t& into) -> bool {
        if (!has(key)) return true;
        const std::string text = get(key);
        const auto value = positive_megabytes(text);
        if (!value) return false;
        into = *value;
        return true;
    };
    for (const auto& [key, into] : {std::pair<std::string_view, std::uint64_t*>{"compile_memory_mb", &k.compile_memory_mb},
                                    {"build_space_mb", &k.build_space_mb},
                                    {"cache_mb", &k.cache_mb}})
        if (!number(key, *into)) return bad("says " + std::string(key) + " = " + get(key) + " (a number of megabytes)");
    k.version = version;

    if (!user.empty()) {
        k.user = definition.empty() ? user : user / from_utf8(k.game);
    } else if (const std::string own = k.save_env.empty() ? std::string() : environment(k.save_env.c_str()); !own.empty()) {
        k.user = from_utf8(own);  // as the game takes it: the folder itself, for this game alone
        if (k.user.is_relative()) k.user = k.top / k.user;  // (the game starts in top: game_command)
    } else if (const std::string save = environment("QILIN_SAVE_DIR"); !save.empty()) {
        k.user = from_utf8(save);  // as the game has it
        if (!definition.empty()) k.user /= from_utf8(k.game);
    } else {
#if defined(_WIN32)
        if (k.data_beside) k.user = k.top / "data" / from_utf8(k.game);
#endif
        if (k.user.empty()) {
            const fs::path base = user_data_base();
            if (base.empty()) return std::unexpected(std::string("This system names no folder for your saves (no LOCALAPPDATA or HOME)."));
            k.user = base / "qilin" / from_utf8(k.game);
        }
    }
    // Where the big files are, if the player chose a folder for them (files_folder.hpp).
    if (const auto chosen = read_file(k.user / "launcher-files-folder.txt", 64 * 1024))
        if (const fs::path base = from_utf8(trim(*chosen)); base.is_absolute()) k.keep_files_in(base);
    if (layout.app_bundle) k.work = k.user / "work";
    else k.work = definition.empty() ? k.top / "work" : k.top / "work" / from_utf8(k.game);

    // Every command must expand now, not halfway through a build.
    std::vector<std::pair<std::string, std::string>> commands = {{"identify", k.identify}, {"run_args", "game " + k.run_args}};
    for (std::size_t i = 0; i < k.steps.size(); ++i) commands.emplace_back("step." + std::to_string(i + 1), k.steps[i]);
    if (!k.content_check.empty()) {
        commands.emplace_back("content_check", k.content_check);
        commands.emplace_back("content_unlock", k.content_unlock);
    }
    if (!k.ios_extra.empty()) commands.emplace_back("ios_extra", k.ios_extra);
    for (const auto& [key, text] : commands)
        if (const auto words = expand_command(k, text, "input"); !words) return bad("has a " + key + " that can't be used (" + words.error() + ")");
    // "Play on iPad"'s own build settings (NAME=value, placeholders and all).
    if (const std::string settings = get("ios_settings"); !trim(settings).empty()) {
        const auto words = expand_command(k, "xcodebuild " + settings, "input");
        if (!words) return bad("has an ios_settings that can't be used (" + words.error() + ")");
        for (auto it = words->begin() + 1; it != words->end(); ++it) {
            const auto equals = it->find('=');
            const std::string_view name = std::string_view(*it).substr(0, equals);
            if (equals == std::string::npos || name.empty() || name.front() == '-' || name.find_first_of(" \t\r\n") != std::string_view::npos)
                return bad("has an ios_settings that isn't NAME=value (" + *it + ")");
            k.ios_settings.push_back(*it);
        }
    }

    return k;
}

std::expected<std::vector<Kit>, std::string> prepare_data_folders(std::vector<Kit> kits) {
    for (const Kit& kit : kits) {
        std::error_code ec;
        fs::create_directories(long_path(kit.user), ec);
        if (ec) return std::unexpected("Can't make the folder " + show(kit.user) + ": " + ec.message());
#if !defined(_WIN32)
        // (claim_folder would fail, which is said as "already open".)
        const int why = access(kit.user.c_str(), W_OK | X_OK) == 0 ? 0 : errno;
        if (why)
            return std::unexpected("Can't write in the folder " + show(kit.user) + ": " + std::generic_category().message(why) +
                                   ". If the launcher was once started with sudo, the folder is root's: make it your account's again.");
#endif
    }
    return kits;
}

std::string game_key(std::string name) {
    for (char& c : name)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return name;
}

}  // namespace

void Kit::keep_files_in(const fs::path& base) {
    files_base = base;
    files = base.empty() ? fs::path() : base / from_utf8(kFilesFolderName) / from_utf8(game);
}

std::expected<void, std::string> remember_files_folder(const Kit& kit, const fs::path& base) {
    const fs::path record = kit.user / "launcher-files-folder.txt";
    if (!base.empty()) return write_file(record, show(base));
    std::error_code ec;
    fs::remove(long_path(record), ec);
    if (ec) return std::unexpected("can't remove " + show(record) + ": " + ec.message());
    return {};
}

std::expected<std::vector<Kit>, std::string> load_kits(const fs::path& launcher) { return load_kits(launcher, {}); }

std::expected<std::vector<Kit>, std::string> load_kits(const fs::path& launcher, const fs::path& user) {
    const Layout layout = layout_of(launcher);
    const auto about_text = read_file(layout.kit / "game.txt", 1024 * 1024);
    if (!about_text) return std::unexpected("Couldn't read kit/game.txt (" + about_text.error() + "). Unpack the whole download, then start Play from its folder.");
    if (about_text->find('\0') != std::string::npos) return bad_kit("contains a NUL byte");
    Settings about = parse_settings(*about_text);
    const auto version = read_file(layout.kit / "VERSION", 1024);
    if (!version) return std::unexpected(std::string("This download has no kit/VERSION. Unpack the download again."));
    const std::string version_text(trim(*version));
    if (version_text.empty() || version_text.find_first_of("\r\n") != std::string::npos || version_text.find('\0') != std::string::npos)
        return std::unexpected(std::string("This download's kit/VERSION must contain one nonempty line."));

    std::vector<Kit> out;
    const auto games = about.find("games");
    if (games == about.end()) {
        // One game: game.txt is all of it.
        auto k = make_kit(launcher, layout, std::move(about), "kit/game.txt", {}, {}, {}, version_text, user);
        if (!k) return std::unexpected(k.error());
        out.push_back(std::move(*k));
        return prepare_data_folders(std::move(out));
    }

    // Several: game.txt names the download (`game`, `title`) and says what
    // the games share; each kit/games/<id>.txt says the rest, over it. A
    // game's `game` is its id unless it says otherwise; its `title` is its own.
    const std::string download = about.contains("game") ? about.at("game") : std::string();
    const std::string download_title = about.contains("title") ? about.at("title") : std::string();
    if (!plain_name(download) || download_title.empty()) return bad_kit("is incomplete (a download with several games needs game and title)");
    const std::vector<std::string> ids = split_names(games->second);
    if (ids.empty()) return bad_kit("has an empty games list");
    Settings shared = about;
    for (const char* key : {"games", "game", "title"}) shared.erase(key);
    std::set<std::string> definition_ids, data_ids;
    for (const std::string& id : ids) {
        if (!plain_name(id)) return bad_kit("has games = " + games->second + " (plain names, ; between them)");
        if (!definition_ids.insert(game_key(id)).second) return bad_kit("lists " + id + " more than once");
        const std::string source = "kit/games/" + id + ".txt";
        const fs::path definition = layout.kit / "games" / from_utf8(id + ".txt");
        const auto text = read_file(definition, 1024 * 1024);
        if (!text) return std::unexpected("This download has no " + source + ". Unpack the whole download again.");
        if (text->find('\0') != std::string::npos) return std::unexpected(source + " contains a NUL byte. Unpack the download again.");
        Settings mine = shared;
        mine["game"] = id;
        for (auto& [key, value] : parse_settings(*text)) {
            if (key == "games") return std::unexpected(source + " has games (only kit/game.txt has). Unpack the download again.");
            mine[key] = std::move(value);
        }
        auto k = make_kit(launcher, layout, std::move(mine), source, definition, download, download_title, version_text, user);
        if (!k) return std::unexpected(k.error());
        if (!data_ids.insert(game_key(k->game)).second)
            return std::unexpected(source + " has the same game data folder as another title (" + k->game + "). Unpack the download again.");
        out.push_back(std::move(*k));
    }
    return prepare_data_folders(std::move(out));
}

std::expected<Kit, std::string> load_kit(const fs::path& launcher) { return load_kit(launcher, {}); }

std::expected<Kit, std::string> load_kit(const fs::path& launcher, const fs::path& user) {
    auto kits = load_kits(launcher, user);
    if (!kits) return std::unexpected(kits.error());
    return std::move(kits->front());
}

fs::path input_parent_folder(std::string_view name, const fs::path& input) {
    if (name.empty()) return {};
    std::error_code ec;
    fs::path chosen = fs::absolute(input, ec).lexically_normal();
    if (ec) return {};
    if (!chosen.has_filename()) chosen = chosen.parent_path();
    const fs::path directory = chosen.parent_path();
    const auto lower = [](std::string text) {
        for (char& c : text)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return text;
    };
    if (lower(show(directory.filename())) == lower(std::string(name)) && fs::is_directory(long_path(directory), ec)) return directory;
    const fs::path parent = directory / from_utf8(name);
    if (!fs::is_directory(long_path(parent), ec) || fs::equivalent(long_path(chosen), long_path(parent), ec) || ec) return {};
    return parent;
}

namespace {
// `native` opened to be read. On Windows a virus scanner or an indexer has a file just unpacked or built
// to itself for a moment: one that is there is tried again for up to two seconds.
std::ifstream open_to_read(const fs::path& native, [[maybe_unused]] const std::atomic<bool>* cancel = nullptr) {
    std::ifstream f(native, std::ios::binary);
#if defined(_WIN32)
    // (Not one this account may not read: no wait helps there.)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!f && !(cancel && *cancel) && std::chrono::steady_clock::now() < deadline) {
        std::error_code ec;
        if (!fs::is_regular_file(native, ec) || read_refused(native)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        f.clear();
        f.open(native, std::ios::binary);
    }
#endif
    return f;
}

// The size of an open file, before it is read: a read the drive refuses ends a stream as the file's end does, so
// fewer bytes than this are a file cut short. Asked of the stream itself: its name may be another file's by the end.
// 0 where the system gives none (/proc).
std::uint64_t size_of(std::ifstream& f) {
    f.seekg(0, std::ios::end);
    const auto end = f ? static_cast<std::streamoff>(f.tellg()) : std::streamoff{0};
    f.clear();
    f.seekg(0);
    f.clear();
    return end > 0 ? static_cast<std::uint64_t>(end) : 0;
}
}  // namespace

std::expected<std::string, std::string> read_file(const fs::path& path) {
    return read_file(path, std::numeric_limits<size_t>::max());
}

std::expected<std::string, std::string> read_file(const fs::path& path, size_t limit) {
    const auto native = long_path(path);
    std::error_code ec;
    if (!fs::is_regular_file(native, ec)) return std::unexpected("can't open " + show(path));
    std::ifstream f = open_to_read(native);
    if (!f) return std::unexpected("can't open " + show(path));
    const std::uint64_t size = size_of(f);
    std::string text;
    char buffer[8192];
    do {
        f.read(buffer, sizeof buffer);
        const auto count = static_cast<size_t>(f.gcount());
        if (count > limit - text.size()) return std::unexpected(show(path) + " exceeds the size limit");
        text.append(buffer, count);
    } while (f);
    if (f.bad() || !f.eof() || text.size() < size) return std::unexpected("can't read " + show(path));
    return text;
}

std::optional<fs::path> read_remembered_disc(const Kit& kit) {
    const auto contents = read_file(kit.disc_file(), 64 * 1024);
    if (!contents || contents->find('\0') != std::string::npos) return std::nullopt;
    std::string_view text(*contents);
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    if (trim(text).empty()) return std::nullopt;

    const auto last = text.find_last_not_of("\r\n");
    if (last + 1 != text.size()) {
#if !defined(_WIN32)
        // A native filename may itself end in a line break.
        const auto exact = from_utf8(text);
        std::error_code ec;
        if (fs::exists(exact, ec)) return exact;
#endif
        text = text.substr(0, last + 1);
    }
    auto path = from_utf8(text);
    if (path.empty()) return std::nullopt;
    return path;
}

namespace {

// One file onto the drive: "", or why the drive lost it. (One that another program
// holds, or a drive that knows no such request, isn't a loss: it is written later.)
std::string settle_file(const fs::path& at) {
#if defined(_WIN32)
    std::FILE* const file = _wfopen(at.c_str(), L"r+b");
    if (!file) return errno == ENOENT ? system_message(2) : std::string();  // (there a moment ago)
    std::string why;
    if (_commit(_fileno(file)) != 0) {
        // Write-protected, not ready, bad sectors, full, not there any more, a broken network: winerror.h's numbers.
        const unsigned long error = _doserrno;
        for (const unsigned long lost : {19ul, 21ul, 23ul, 27ul, 29ul, 31ul, 39ul, 55ul, 59ul, 64ul, 112ul, 433ul, 1006ul, 1117ul, 1167ul})
            if (error == lost) why = system_message(error);
    }
#else
    std::FILE* const file = std::fopen(at.c_str(), "rb");
    if (!file) return errno == ENOENT || errno == EIO ? system_message(static_cast<unsigned long>(errno)) : std::string();
    std::string why;
    if (fsync(fileno(file)) != 0) {
        const int error = errno;
        for (const int lost : {EIO, ENOSPC, EDQUOT, ENXIO, ENODEV, ESTALE, ETIMEDOUT})
            if (error == lost) why = system_message(static_cast<unsigned long>(error));
    }
#endif
    std::fclose(file);
    return why;
}

}  // namespace

Settling settle_on_disk(const fs::path& path, std::uintmax_t smallest, const std::atomic<bool>* cancel, std::atomic<std::uint64_t>* done) {
    // The thread's own, as it may outlive this call.
    struct Shared {
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> done{0};
        std::string failed;
    };
    const auto shared = std::make_shared<Shared>();
    std::packaged_task<void()> work([shared, smallest, root = long_path(path)] {
        std::error_code ec;
        if (fs::is_regular_file(fs::symlink_status(root, ec))) {
            shared->failed = settle_file(root);
            return;
        }
        for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            if (shared->stop) return;
            std::error_code entry;
            if (!fs::is_regular_file(it->symlink_status(entry))) continue;
            const auto size = it->file_size(entry);
            if (entry || !size || size < smallest) continue;
            shared->failed = settle_file(it->path());
            if (!shared->failed.empty()) return;
            shared->done += size;
        }
        if (ec) shared->failed = ec.message();
    });
    Settling out;
    std::shared_future<void> working = work.get_future().share();
    std::thread(std::move(work)).detach();
    while (working.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (done) *done = shared->done.load();
        if (!cancel || !cancel->load()) continue;
        shared->stop = true;
        if (working.wait_for(std::chrono::milliseconds(300)) == std::future_status::ready) break;
        out.writing = std::move(working);
        return out;
    }
    if (done) *done = shared->done.load();
    out.failed = std::move(shared->failed);
    return out;
}

std::expected<void, std::string> write_file(const fs::path& path, std::string_view text) {
    // Match the runtime file store's exclusive temporary-file creation.
    static std::atomic<unsigned> serial{0};
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    fs::path temporary;
    std::FILE* file = nullptr;
    for (int attempt = 0; attempt < 32; ++attempt) {
        temporary = path;
        temporary += ".tmp." + std::to_string(pid) + "." + std::to_string(serial.fetch_add(1));
        temporary = long_path(temporary);
#if defined(_WIN32)
        file = _wfopen(temporary.c_str(), L"wbx");
#else
        file = std::fopen(temporary.c_str(), "wbx");
#endif
        if (file || errno != EEXIST) break;
    }
    if (!file) return std::unexpected("can't open a temporary file for " + show(path));
    const bool written = text.empty() || std::fwrite(text.data(), 1, text.size(), file) == text.size();
    // On the disk before it takes the old one's place, or a power cut can leave the name with nothing in it.
    if (written && std::fflush(file) == 0) {
#if defined(_WIN32)
        (void)_commit(_fileno(file));  // (where a drive can't, it is as good as it was)
#elif defined(__APPLE__) && defined(F_FULLFSYNC)
        if (fcntl(fileno(file), F_FULLFSYNC) != 0) (void)fsync(fileno(file));
#else
        (void)fsync(fileno(file));
#endif
    }
    if (std::fclose(file) != 0 || !written) {
        std::error_code ec;
        fs::remove(temporary, ec);
        return std::unexpected("can't write " + show(path));  // (not the temporary's \\?\ name)
    }
    // On Windows two simultaneous replacements can contend even when each
    // writer owns a distinct temporary. Serialize publication in this process.
    static std::mutex publish;
    const std::lock_guard guard(publish);
    if (const auto moved = rename_over(temporary, long_path(path)); !moved) {
        std::error_code ec;
        fs::remove(temporary, ec);
        return std::unexpected("can't write " + show(path) + ": " + moved.error());
    }
#if !defined(_WIN32)
    // The new name is an entry in its folder: on the disk once the folder is.
    const fs::path folder = path.has_parent_path() ? path.parent_path() : fs::path(".");
    if (const int fd = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
#endif
    return {};
}

std::expected<std::string, std::string> sha256_file(const fs::path& path, const std::atomic<bool>* cancel, std::atomic<std::uint64_t>* read) {
    // In pieces: the compiler and the kit's library are hundreds of MB.
    const auto native = long_path(path);
    std::error_code ec;
    if (!fs::is_regular_file(native, ec)) return std::unexpected("can't open " + show(path));
    std::ifstream f = open_to_read(native, cancel);
    if (!f) return std::unexpected("can't open " + show(path));
    const std::uint64_t size = size_of(f);
    Sha256 h;
    std::uint64_t total = 0;
    std::vector<char> buffer(1 << 20);
    while (f) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return std::unexpected(std::string("The build was stopped."));
        f.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto got = f.gcount();
        if (got > 0) h.add(std::span(reinterpret_cast<const std::uint8_t*>(buffer.data()), static_cast<std::size_t>(got)));
        if (read && got > 0) *read += static_cast<std::uint64_t>(got);
        total += static_cast<std::uint64_t>(std::max<std::streamsize>(got, 0));
    }
    if (f.bad() || !f.eof() || total < size) return std::unexpected("can't read " + show(path));
    return h.hex();
}

std::optional<std::string> file_samples(const fs::path& path) {
    constexpr std::uint64_t kPiece = 4096, kStart = 32768;
    std::ifstream f(long_path(path), std::ios::binary | std::ios::ate);
    const auto end = f ? static_cast<std::streamoff>(f.tellg()) : std::streamoff{-1};
    if (end < 0) return std::nullopt;
    const auto size = static_cast<std::uint64_t>(end);
    Sha256 h;
    std::vector<char> buffer(static_cast<std::size_t>(kStart));
    const auto add = [&](std::uint64_t at, std::uint64_t length) {
        length = std::min(length, size - at);
        f.seekg(static_cast<std::streamoff>(at));
        if (!f.read(buffer.data(), static_cast<std::streamsize>(length))) return false;
        h.add(std::span(reinterpret_cast<const std::uint8_t*>(buffer.data()), static_cast<std::size_t>(length)));
        return true;
    };
    if (size <= kStart) {
        if (size && !add(0, size)) return std::nullopt;
    } else {
        // (The start, the descriptors of an ISO 9660 disc at 32 KB and an Xbox one at 64 KB, four on the way, the end.)
        for (const std::uint64_t at : {std::uint64_t{0}, kStart, 2 * kStart, size / 5, size / 5 * 2, size / 5 * 3, size / 5 * 4, size - kPiece})
            if (at < size && !add(at, kPiece)) return std::nullopt;
    }
    return h.hex().substr(0, 16);
}

std::uintmax_t room_at(const fs::path& path) {
    constexpr auto kPlenty = std::numeric_limits<std::uintmax_t>::max();
    // (A value that isn't a number is ignored, never thrown: std::stoull would end the launcher.)
    if (const std::string set = environment("QILIN_FREE_SPACE_MB"); !set.empty()) {
        std::uint64_t mb = 0;
        const auto [end, error] = std::from_chars(set.data(), set.data() + set.size(), mb);
        if (error == std::errc{} && end == set.data() + set.size() && mb <= (UINT64_MAX >> 20)) return std::uintmax_t{mb} << 20;
    }
    std::error_code ec;
    const fs::space_info space = fs::space(long_path(path), ec);
    return ec || space.capacity == 0 ? kPlenty : space.available;
}

std::string tail(const fs::path& path, int lines) {
    if (lines <= 0) return {};
    const auto native = long_path(path);
    std::error_code ec;
    if (!fs::is_regular_file(native, ec)) return {};
    std::ifstream f(native, std::ios::binary | std::ios::ate);
    const auto length = f.tellg();
    if (length < 0) return {};
    const auto bytes = std::min<std::streamoff>(static_cast<std::streamoff>(length), 256 * 1024);
    const auto first = length - bytes;
    std::string text(static_cast<size_t>(bytes), '\0');
    if (!f.seekg(first) || !f.read(text.data(), static_cast<std::streamsize>(text.size()))) return {};
    std::string_view s = text;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
    std::size_t at = s.size();
    for (int n = 0; n < lines && at > 0; ++n) {
        const std::size_t nl = s.rfind('\n', at - 1);
        if (nl == std::string_view::npos) {
            at = 0;
            break;
        }
        at = nl;
    }
    if (at < s.size() && s[at] == '\n') ++at;
    std::string out(s.substr(at));
    std::erase(out, '\r');
    return out;
}

}  // namespace qilin::launcher
