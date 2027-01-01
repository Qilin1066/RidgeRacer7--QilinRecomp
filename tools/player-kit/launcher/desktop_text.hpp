// What the launcher reads from Linux's and macOS's own texts and says about
// them: /proc/cpuinfo, os-release, a path of Gatekeeper's. Portable (no
// platform headers), tested by launcher_test.cpp on every system.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "kit_text.hpp"

namespace qilin::launcher {

// Of /proc/cpuinfo's flags (Features on ARM), those a compiler writes
// instructions for by itself, in one order. The line also has the kernel's
// own words (a mitigation's name, "cpuid", "evtstrm"), which come and go with
// its updates: hashed whole, the processor looked like another one after such
// an update and every file of the game was compiled again.
inline std::string compiled_features(std::string_view line) {
    static constexpr std::string_view kStarts[] = {"avx", "sse", "ssse", "amx", "sve", "sme", "asimd", "bmi"};
    static constexpr std::string_view kNames[] = {
        // x86-64, as the kernel spells them
        "pni", "popcnt", "cx16", "lahf_lm", "movbe", "aes", "pclmulqdq", "vaes", "vpclmulqdq", "fma", "fma4", "xop", "tbm", "f16c", "abm", "adx",
        "sha_ni", "gfni", "3dnowprefetch", "movdiri", "movdir64b", "cmpccxadd", "apx_f", "sha512", "sm3", "sm4",
        // ARM64
        "fp", "pmull", "sha1", "sha2", "sha3", "crc32", "atomics", "fphp", "jscvt", "fcma", "lrcpc", "ilrcpc", "lrcpc3", "uscat", "flagm", "flagm2",
        "frint", "i8mm", "bf16", "lse128", "cssc", "mops"};
    std::vector<std::string_view> kept;
    for (std::size_t at = 0; at < line.size();) {
        const std::size_t end = std::min(line.find(' ', at), line.size());
        const std::string_view word = line.substr(at, end - at);
        at = end + 1;
        if (word.empty()) continue;
        const bool wanted = std::ranges::find(kNames, word) != std::end(kNames) ||
                            std::ranges::any_of(kStarts, [&](std::string_view start) { return word.starts_with(start); });
        if (wanted) kept.push_back(word);
    }
    std::ranges::sort(kept);
    kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
    std::string out;
    for (const std::string_view word : kept) out += (out.empty() ? "" : " ") + std::string(word);
    return out;
}

// What this computer has to draw with, as Linux says it.
struct GraphicsFacts {
    std::string system;    // os-release's ID and ID_LIKE: "ubuntu debian"
    bool nvidia = false, amd = false, intel = false;  // the cards' makers (PCI)
    bool refused = false;  // the card's device file is there, and this account may not open it
    bool image_based = false;  // an image-based system (rpm-ostree: Fedora Atomic, Bazzite), whose /usr dnf can't change
    bool flatpak = false;      // started in a Flatpak, whose own runtime has the driver, not the system
};

// os-release's PRETTY_NAME: the distribution as it names itself, or "".
inline std::string release_name(std::string_view os_release) {
    const auto values = parse_settings(os_release);
    const auto it = values.find("PRETTY_NAME");
    if (it == values.end()) return {};
    std::string_view name = trim(it->second);
    if (name.size() >= 2 && (name.front() == '"' || name.front() == '\'') && name.back() == name.front()) name = name.substr(1, name.size() - 2);
    return std::string(name);
}
// The distribution for a report: in a container (a Flatpak's, Steam's) `own` is the container's, `host` the
// computer's ("" outside one): "Bazzite 41, in Freedesktop SDK 24.08".
inline std::string distribution_name(std::string_view own, std::string_view host) {
    const std::string inner = release_name(own), outer = release_name(host);
    if (outer.empty() || outer == inner) return inner;
    return inner.empty() ? outer : outer + ", in " + inner;
}

// os-release's ID and ID_LIKE, without their quotes, one after the other.
inline std::string system_family(std::string_view os_release) {
    const auto values = parse_settings(os_release);
    std::string out;
    for (const char* key : {"ID", "ID_LIKE"})
        if (const auto it = values.find(key); it != values.end()) {
            std::string value = it->second;
            std::erase_if(value, [](char c) { return c == '"' || c == '\''; });
            if (!value.empty()) out += (out.empty() ? "" : " ") + value;
        }
    return out;
}

enum class DriverFault {
    NoLoader,  // there is no Vulkan at all
    NoDriver,  // Vulkan is there, but nothing of the card's
    TooOld,    // the card's driver has an older Vulkan
};

// What to do about it on this computer: the packages by the names its system
// has for them, or NVIDIA's own driver where that is the card.
inline std::string driver_advice(const GraphicsFacts& facts, DriverFault fault) {
    if (facts.refused && fault != DriverFault::NoLoader)
        return "This account may not use the graphics card: add it to the groups \"render\" and \"video\", then sign out and in again.";
    if (facts.flatpak)
        return "This was started inside a Flatpak, which brings its own graphics driver: in a terminal, flatpak update - then start this again.";
    if (fault == DriverFault::TooOld)
        return "Update this system's graphics driver: Mesa 22 and NVIDIA's 510, or later, have Vulkan 1.3 where the graphics card can do it.";
    const auto words = split_names(facts.system);
    const auto like = [&](std::string_view name) {
        return std::ranges::any_of(words, [&](const std::string& word) { return word == name || word.starts_with(std::string(name) + "-"); });
    };
    if (facts.nvidia && !facts.amd && !facts.intel)
        return "Install NVIDIA's driver from this system's own software or driver settings, then restart the computer.";
    const bool loader = fault == DriverFault::NoLoader;
    std::string command;
    if (like("arch")) {
        command = std::string("sudo pacman -S") + (loader ? " vulkan-icd-loader" : "");
        if (facts.amd || !facts.intel) command += " vulkan-radeon";
        if (facts.intel || !facts.amd) command += " vulkan-intel";
    } else if (like("debian") || like("ubuntu")) {
        command = std::string("sudo apt install") + (loader ? " libvulkan1" : "") + " mesa-vulkan-drivers";
    } else if ((like("fedora") || like("rhel")) && facts.image_based) {
        return std::string("In a terminal: rpm-ostree install") + (loader ? " vulkan-loader" : "") +
               " mesa-vulkan-drivers - then restart the computer and start this again (or update the system: rpm-ostree upgrade).";
    } else if (like("fedora") || like("rhel")) {
        command = std::string("sudo dnf install") + (loader ? " vulkan-loader" : "") + " mesa-vulkan-drivers";
    } else if (like("suse") || like("opensuse")) {
        command = std::string("sudo zypper install") + (loader ? " libvulkan1" : "");
        if (facts.amd || !facts.intel) command += " libvulkan_radeon";
        if (facts.intel || !facts.amd) command += " libvulkan_intel";
    }
    if (command.empty())
        return "Install your graphics driver's Vulkan support (Mesa's mesa-vulkan-drivers, or your NVIDIA driver's), then start this again.";
    return "In a terminal: " + command + " - then start this again.";
}

// A Vulkan result by its name, for a message somebody can look up (those starting Vulkan and
// listing the devices can give), or its number.
inline std::string vulkan_result_name(int result) {
    switch (result) {
        case -1: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case -2: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case -3: return "VK_ERROR_INITIALIZATION_FAILED";
        case -6: return "VK_ERROR_LAYER_NOT_PRESENT";
        case -7: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case -9: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        default: return "VkResult " + std::to_string(result);
    }
}

// A graphics device's line in a problem report. `driver`: as the driver itself says it ("NVIDIA 566.36",
// "radv Mesa 24.2.8"), or its number.
inline std::string graphics_line(std::string_view name, std::uint32_t api, std::string_view driver, bool software) {
    return "Graphics: " + std::string(name) + ", Vulkan " + std::to_string(api >> 22 & 0x7F) + "." + std::to_string(api >> 12 & 0x3FF) + "." +
           std::to_string(api & 0xFFF) + ", driver " + (driver.empty() ? std::string("unknown") : std::string(driver)) +
           (software ? " (drawn by the processor)" : "") + "\n";
}

// "Copy the message": what failed, with what the one who reads it asks for first.
inline std::string copied_message(std::string_view build, std::string_view launcher, std::string_view system, std::string_view failure,
                                  std::string_view errors) {
    std::string out = std::string(build) + "\nLauncher " + std::string(launcher) + ", " + std::string(system) + "\n" + std::string(failure);
    if (!errors.empty()) out += "\n" + std::string(errors);
    return out;
}

// A failed secure connection (WinHTTP's code, curl's 35 and 60): what is wrong is nearly always on this computer.
inline constexpr const char* kSecureFailure =
    "the secure connection failed (check this computer's date and time, then whether an antivirus or a proxy reads secure connections)";

// The launcher's window in the room the screen has for windows (0: unknown): a small screen at a large scale
// (1280x800 at 150 %, a handheld) had its lowest row of buttons below the edge.
struct WindowSize {
    int width = 0, height = 0;
    bool operator==(const WindowSize&) const = default;
};
inline WindowSize fit_window(WindowSize wanted, WindowSize room) {
    // (The frame and its title bar are around the size asked for.)
    if (room.width > 0) wanted.width = std::min(wanted.width, room.width * 95 / 100);
    if (room.height > 0) wanted.height = std::min(wanted.height, room.height * 90 / 100);
    return wanted;
}

// What the launcher is started again with after an update: what it was started with.
inline std::vector<std::string> restart_arguments(std::string_view game, bool play, const std::vector<std::string>& extra) {
    std::vector<std::string> out;
    if (!game.empty()) out.insert(out.end(), {"--game", std::string(game)});
    if (play) out.emplace_back("--play");
    if (!extra.empty()) {
        out.emplace_back("--");
        out.insert(out.end(), extra.begin(), extra.end());
    }
    return out;
}

// What Ctrl+V says of a pasted path that can't be taken; "" for one that can (`there`: whole, and something is at it), and
// for text that isn't a path.
inline std::string pasted_path_note(std::string_view path, bool there) {
    if (there || path.empty() || path.size() > 1024 || path.find_first_of("/\\") == std::string_view::npos) return {};
    return "There is nothing at " + std::string(path) + ". Copy the whole path, from the drive or the first slash on.";
}

// Where macOS runs an app from when it was opened without having been moved
// out of the disk image or the downloads folder: a read-only copy with
// another path each time ("App Translocation"), or the disk image itself.
inline bool translocated_app(std::string_view path) { return path.find("/AppTranslocation/") != std::string_view::npos; }
inline bool app_on_disk_image(std::string_view path) { return path.starts_with("/Volumes/"); }

// Whether the environment is Steam's for its games: its own libraries before
// the system's (LD_LIBRARY_PATH) and its overlay in every program (LD_PRELOAD).
inline bool steam_libraries(std::string_view library_path) {
    return library_path.find("steam-runtime") != std::string_view::npos || library_path.find("/ubuntu12_") != std::string_view::npos;
}

// Whether an environment variable (`NAME=value`, or its name) puts libraries of somebody else's
// choice into every program started: a Flatpak's, an AppImage's or Steam's own are for itself.
inline bool loader_variable(std::string_view entry) {
    const std::string_view name = entry.substr(0, entry.find('='));
    return name == "LD_LIBRARY_PATH" || name == "LD_PRELOAD" || name == "LD_AUDIT" || name == "DYLD_LIBRARY_PATH" ||
           name == "DYLD_FRAMEWORK_PATH" || name == "DYLD_INSERT_LIBRARIES";
}

// Whether an environment variable (`NAME=value`, or its name) makes the compiler read headers,
// libraries or parts of itself from outside the kit: a developer's setting (Nix, Homebrew, a
// toolbox, a shell profile) that the kit's zig and the Clang in it follow (zig 0.17's
// std/zig/system/NativePaths.zig and its main.zig read the NIX_, *_INCLUDE_PATH and
// LIBRARY_PATH ones; ZIG_LIB_DIR replaces the headers and libraries zig ships with).
inline constexpr std::string_view kCompilerVariables[] = {"CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
                                                          "OBJCPLUS_INCLUDE_PATH", "LIBRARY_PATH", "COMPILER_PATH", "GCC_EXEC_PREFIX",
                                                          "CCC_OVERRIDE_OPTIONS", "NIX_CFLAGS_COMPILE", "NIX_CFLAGS_LINK", "NIX_LDFLAGS",
                                                          "ZIG_LIB_DIR", "ZIG_LIBC"};
inline bool compiler_variable(std::string_view entry) {
    const std::string_view name = entry.substr(0, entry.find('='));
    return std::ranges::find(kCompilerVariables, name) != std::end(kCompilerVariables);
}

// What an AppImage's runtime gives the program in it, and so every program that one starts: the
// launcher started by a frontend that is an AppImage (Quiver's Linux download) has them too.
inline bool appimage_variable(std::string_view entry) {
    const std::string_view name = entry.substr(0, entry.find('='));
    return name == "APPDIR" || name == "APPIMAGE" || name == "ARGV0" || name == "OWD";
}

// Whether `path` is `folder` or below it, by their text (both absolute, as Linux spells them).
inline bool in_folder(std::string_view path, std::string_view folder) {
    while (folder.size() > 1 && folder.ends_with('/')) folder.remove_suffix(1);
    while (path.size() > 1 && path.ends_with('/')) path.remove_suffix(1);
    if (folder.size() < 2 || folder.front() != '/') return false;
    return path.starts_with(folder) && (path.size() == folder.size() || path[folder.size()] == '/');
}

// A list of folders with ':' between them (PATH, LD_LIBRARY_PATH) without those in `folder` or
// below it (an AppImage's mounted contents, $APPDIR). Unchanged for a folder that isn't absolute.
inline std::string without_folders_in(std::string_view list, std::string_view folder) {
    std::string out;
    bool first = true;
    for (std::string_view rest = list;;) {
        const std::size_t end = std::min(rest.find(':'), rest.size());
        const std::string_view entry = rest.substr(0, end);
        if (!in_folder(entry, folder)) {
            if (!first) out += ':';
            out += entry;
            first = false;
        }
        if (end == rest.size()) break;
        rest.remove_prefix(end + 1);
    }
    return out;
}

// Whether a variable names a place of the player's or a frontend's own data, or this launcher's: kept even
// where that is inside the AppImage's folder (one that was unpacked, with its data in it).
inline bool data_variable(std::string_view name) {
    return name == "HOME" || name == "PWD" || name == "TMPDIR" || name.starts_with("RECOMPLAUNCHER_") || name.starts_with("QILIN_") ||
           name.ends_with("_SAVE_DIR") || (name.starts_with("XDG_") && (name.ends_with("_HOME") || name == "XDG_RUNTIME_DIR"));
}

// `entry` ("NAME=value") as it is for a program that isn't of the AppImage mounted at `folder`: "" where
// nothing of it is left. Its start script puts folders of its own in front of more than PATH and
// LD_LIBRARY_PATH: XDG_DATA_DIRS (where Vulkan's drivers are looked up), GTK's, Qt's, GStreamer's and
// GIO's modules, built against the libraries in it.
inline std::string without_appimage(std::string_view entry, std::string_view folder) {
    if (folder.empty()) return std::string(entry);
    if (appimage_variable(entry)) return {};
    const std::size_t equals = entry.find('=');
    if (equals == std::string_view::npos) return std::string(entry);
    const std::string_view name = entry.substr(0, equals), value = entry.substr(equals + 1);
    if (data_variable(name)) return std::string(entry);
    // (LD_PRELOAD has spaces between its files too: Steam's overlay beside one of the AppImage's.)
    std::string list(value);
    if (name == "LD_PRELOAD") std::ranges::replace(list, ' ', ':');
    const std::string kept = without_folders_in(list, folder);
    if (kept.size() == value.size()) return std::string(entry);
    if (!kept.empty()) return std::string(name) + "=" + kept;
    return name == "PATH" ? "PATH=/usr/local/bin:/usr/bin:/bin" : std::string();
}

// The mounted AppImage that a list of folders leads into ("/tmp/.mount_QuiverXy12/usr/lib" ->
// "/tmp/.mount_QuiverXy12"), for a frontend that passes its libraries on but not APPDIR; or "".
inline std::string appimage_mount_in(std::string_view list) {
    for (std::string_view rest = list; !rest.empty();) {
        const std::size_t end = std::min(rest.find(':'), rest.size());
        const std::string_view entry = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        const std::size_t at = entry.find("/.mount_");
        if (!entry.starts_with('/') || at == std::string_view::npos) continue;
        return std::string(entry.substr(0, entry.find('/', at + 1)));
    }
    return {};
}

// Where zig keeps its own cache (its C++ library, compiled for this computer): the folder it
// is told, else in $XDG_CACHE_HOME, else in the home folder. "": nowhere, and it stops.
inline std::string zig_cache_folder(std::string_view told, std::string_view xdg_cache, std::string_view home) {
    if (!told.empty()) return std::string(told);
    if (!xdg_cache.empty()) return std::string(xdg_cache) + "/zig";
    return home.empty() ? std::string() : std::string(home) + "/.cache/zig";
}

// Steam's game mode: gamescope shows one window at a time, over the whole
// screen, and no file chooser of the system's ever comes up.
inline bool game_mode(std::string_view current_desktop, std::string_view gamescope_display) {
    return current_desktop == "gamescope" || !gamescope_display.empty();
}

inline char small_letter(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// Whether a file's name ends with one of `extensions` (lower case, no dot), in any case.
inline bool has_extension(std::string_view name, const std::vector<std::string>& extensions) {
    return std::ranges::any_of(extensions, [&](const std::string& extension) {
        if (name.size() <= extension.size() + 1 || name[name.size() - extension.size() - 1] != '.') return false;
        return std::ranges::equal(name.substr(name.size() - extension.size()), extension, [](char a, char b) { return small_letter(a) == b; });
    });
}

// /proc/self/mounts: where the drives a player plugs in are (an SD card, a
// USB stick, a second disk), without the system's own mounts.
inline std::vector<std::string> mounted_drives(std::string_view mounts) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < mounts.size();) {
        const std::size_t end = std::min(mounts.find('\n', at), mounts.size());
        const std::string_view line = mounts.substr(at, end - at);
        at = end + 1;
        const std::size_t from = line.find(' ');
        if (from == std::string_view::npos) continue;
        const std::string_view field = line.substr(from + 1, line.find(' ', from + 1) - from - 1);
        std::string place;
        for (std::size_t i = 0; i < field.size(); ++i) {
            // A space, tab, newline or backslash in it is written \040, \011, \012, \134.
            const auto digit = [&](std::size_t k) { return k < field.size() && field[k] >= '0' && field[k] <= '7'; };
            if (field[i] == '\\' && digit(i + 1) && digit(i + 2) && digit(i + 3)) {
                place += static_cast<char>((field[i + 1] - '0') * 64 + (field[i + 2] - '0') * 8 + (field[i + 3] - '0'));
                i += 3;
            } else {
                place += field[i];
            }
        }
        for (const std::string_view base : {std::string_view("/run/media/"), std::string_view("/media/"), std::string_view("/mnt/")})
            if (place.starts_with(base) && place.size() > base.size() && std::ranges::find(out, place) == out.end()) {
                out.push_back(place);
                break;
            }
    }
    return out;
}

}  // namespace qilin::launcher
