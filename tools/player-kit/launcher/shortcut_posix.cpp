// The launcher in the applications menu on Linux: a freedesktop.org desktop
// entry in ~/.local/share/applications (shortcut.hpp). Nothing on macOS.
#include "shortcut.hpp"

#include <system_error>

#include "kit_text.hpp"
#include "platform.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

#if defined(__APPLE__)

const char* shortcut_label() { return nullptr; }
fs::path desktop_shortcut(const Kit&) { return {}; }
bool has_desktop_shortcut(const Kit&) { return true; }
std::expected<void, std::string> make_desktop_shortcut(const Kit&) { return {}; }
void remove_desktop_shortcut(const Kit&) {}
void repair_desktop_shortcut(const Kit&) {}

#else

namespace {

// `window`: with the windows' name, which launchers before 26 left out.
std::string entry_text(const Kit& kit, bool window = true) {
    std::string text = "[Desktop Entry]\n";
    text += "Type=Application\n";
    text += "Version=1.0\n";
    // Every value with the desktop entry's escapes (kit_text.hpp): a path may hold a backslash or a '%'.
    text += "Name=" + desktop_entry_value(kit.title) + "\n";
    text += "Comment=" + desktop_entry_value("Play " + kit.title + " (QilinRecomp), built from your own " + kit.input_noun) + "\n";
    // A game of several is started by name (the launcher's --game).
    text += "Exec=" + desktop_exec_argument(show(kit.launcher)) +
            (kit.one_of_several() ? " --game " + desktop_exec_argument(kit.game) : std::string()) + "\n";
    // The menu hides the entry once the launcher isn't there (the download moved or deleted),
    // rather than keeping one that starts nothing.
    text += "TryExec=" + desktop_entry_value(show(kit.launcher)) + "\n";
    text += "Path=" + desktop_entry_value(show(kit.top)) + "\n";
    text += "Icon=" + desktop_entry_value(show(kit.kit / "icon.png")) + "\n";
    text += "Terminal=false\n";
    text += "Categories=Game;\n";
    text += "StartupNotify=true\n";
    // Whose windows are this entry's: the name the launcher and the game give theirs (window_name).
    if (window) text += "StartupWMClass=" + desktop_entry_value(window_name(kit)) + "\n";
    return text;
}

}  // namespace

const char* shortcut_label() { return "Add to the applications menu"; }

std::string window_name(const Kit& kit) { return "qilinrecomp-" + kit.game; }

fs::path desktop_shortcut(const Kit& kit) {
    const fs::path base = user_data_base();  // $XDG_DATA_HOME or ~/.local/share
    return base.empty() ? fs::path() : base / "applications" / (window_name(kit) + ".desktop");
}

bool has_desktop_shortcut(const Kit& kit) {
    const fs::path entry = desktop_shortcut(kit);
    const auto text = entry.empty() ? std::expected<std::string, std::string>(std::unexpected(std::string())) : read_file(entry);
    return text && *text == entry_text(kit);  // one for another folder is made again for this one
}

std::expected<void, std::string> make_desktop_shortcut(const Kit& kit) {
    const fs::path entry = desktop_shortcut(kit);
    if (entry.empty()) return std::unexpected(std::string("this system names no folder for applications (no HOME)"));
    std::error_code ec;
    fs::create_directories(entry.parent_path(), ec);
    if (ec) return std::unexpected("can't make " + show(entry.parent_path()) + ": " + ec.message());
    if (auto written = write_file(entry, entry_text(kit)); !written) return written;
    fs::permissions(entry, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add, ec);
    return {};
}

void remove_desktop_shortcut(const Kit& kit) {
    std::error_code ec;
    if (has_desktop_shortcut(kit)) fs::remove(desktop_shortcut(kit), ec);
}

void repair_desktop_shortcut(const Kit& kit) {
    const fs::path entry = desktop_shortcut(kit);
    const auto text = entry.empty() ? std::expected<std::string, std::string>(std::unexpected(std::string())) : read_file(entry, 64 * 1024);
    if (!text) return;
    // Its folder (Path=), with entry_text's escaped backslashes undone; other escapes aren't guessed at.
    const auto at = text->find("\nPath=");
    if (at == std::string::npos) return;
    const std::string_view value = std::string_view(*text).substr(at + 6, text->find('\n', at + 6) - (at + 6));
    std::string folder;
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\') {
            if (i + 1 >= value.size() || value[i + 1] != '\\') return;
            ++i;
        }
        folder += value[i];
    }
    std::error_code ec;
    if (!fs::path(folder).is_absolute()) return;
    // This folder's own from an earlier launcher is brought up to date too (one the player changed stays).
    if (*text == entry_text(kit, false) || fs::status(folder, ec).type() == fs::file_type::not_found) (void)make_desktop_shortcut(kit);
}

#endif

}  // namespace qilin::launcher
