// The kit's small text files, as the launcher reads them. Portable (no
// platform headers), tested by launcher_test.cpp.
//
//   kit\game.txt   name=value a line (package.sh writes it): the game's names,
//                  its data, how it is recompiled and started (ADOPTING.md)
//   kit\games\<id>.txt  the same, for each game of a download with several
//                  (game.txt's `games`): its keys go over game.txt's
//   kit\build-flags.txt  `name = value` lines with $kit for the kit's
//                  folder and $game for the game's name (CMake writes it):
//                  cxxflags, ldflags, libs
#pragma once

#include <expected>
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::launcher {

// Values are later converted from MiB to bytes with a 20-bit shift.
inline std::optional<uint64_t> positive_megabytes(std::string_view text) {
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !value ||
        value > (std::numeric_limits<uint64_t>::max() >> 20)) return std::nullopt;
    return value;
}

// Names used as local paths must work in a Windows download too.
inline bool portable_plain_name(std::string_view name) {
    if (name.empty() || name == "." || name == ".." || name.back() == '.' || name.back() == ' ') return false;
    if (name.find_first_of("<>:\"/\\|?*") != std::string_view::npos) return false;
    for (const unsigned char c : name) if (c < 32) return false;
    auto stem = name.substr(0, name.find('.'));
    while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
    std::string device(stem);
    for (char& c : device) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    if (device == "con" || device == "prn" || device == "aux" || device == "nul" || device == "conin$" || device == "conout$") return false;
    if (device.starts_with("com") || device.starts_with("lpt")) {
        const auto suffix = std::string_view(device).substr(3);
        if ((suffix.size() == 1 && suffix.front() >= '1' && suffix.front() <= '9') ||
            suffix == "\xC2\xB9" || suffix == "\xC2\xB2" || suffix == "\xC2\xB3") return false;
    }
    return true;
}

inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// `name=value` (or `name = value`) lines; lines starting with '#' and lines
// without '=' are skipped. A later line with the same name wins.
inline std::map<std::string, std::string, std::less<>> parse_settings(std::string_view text) {
    std::map<std::string, std::string, std::less<>> out;
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);  // a UTF-8 byte-order mark
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        out[std::string(trim(line.substr(0, eq)))] = std::string(trim(line.substr(eq + 1)));
    }
    return out;
}

// Puts `kit` for every `$kit` and `game` for every `$game` in one pass (what
// is put in is never looked at again).
inline std::string put_kit_names(std::string_view text, std::string_view kit, std::string_view game) {
    std::string out;
    for (std::size_t at = 0; at < text.size();) {
        if (text.substr(at).starts_with("$kit")) {
            out += kit;
            at += 4;
        } else if (text.substr(at).starts_with("$game")) {
            out += game;
            at += 5;
        } else {
            out += text[at++];
        }
    }
    return out;
}

// Splits a command-line fragment at spaces (the kit's flags have no quoted
// parts) and puts `kit` for every `$kit` and `game` for every `$game`.
inline std::vector<std::string> split_flags(std::string_view flags, std::string_view kit, std::string_view game = "$game") {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < flags.size()) {
        while (at < flags.size() && (flags[at] == ' ' || flags[at] == '\t' || flags[at] == '\r' || flags[at] == '\n')) ++at;
        std::size_t end = at;
        while (end < flags.size() && flags[end] != ' ' && flags[end] != '\t' && flags[end] != '\r' && flags[end] != '\n') ++end;
        if (end > at) out.push_back(put_kit_names(flags.substr(at, end - at), kit, game));
        at = end;
    }
    return out;
}

// A list of names ("wiisports; wiiplay, wiisportsresort"): `;`, `,`, spaces
// or tabs between them, empty ones skipped, case kept.
inline std::vector<std::string> split_names(std::string_view text) {
    std::vector<std::string> out;
    std::string word;
    for (const char c : text) {
        if (c == ';' || c == ',' || c == ' ' || c == '\t') {
            if (!word.empty()) out.push_back(std::move(word));
            word.clear();
        } else {
            word += c;
        }
    }
    if (!word.empty()) out.push_back(std::move(word));
    return out;
}

// "a", "a or b", "a, b or c" (`last` instead of "or" if given).
inline std::string list_words(const std::vector<std::string>& words, std::string_view last = "or") {
    std::string out;
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (i) out += i + 1 == words.size() ? " " + std::string(last) + " " : ", ";
        out += words[i];
    }
    return out;
}

// game.txt's commands (`identify`, `step.N`, `run_args`): split into
// arguments at spaces and tabs, the launcher's own rules, no shell. A part in
// double or single quotes keeps its spaces (and the other kind of quote);
// quoted and plain text side by side make one argument (--out="a b" is
// `--out=a b`). There are no escapes, so Windows paths keep their
// backslashes. An unclosed quote is an error.
inline std::expected<std::vector<std::string>, std::string> split_command(std::string_view text) {
    if (text.find('\0') != std::string_view::npos) return std::unexpected("NUL in command");
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < text.size()) {
        while (at < text.size() && space(text[at])) ++at;
        if (at >= text.size()) break;
        std::string word;
        while (at < text.size() && !space(text[at])) {
            const char c = text[at];
            if (c == '"' || c == '\'') {
                const std::size_t close = text.find(c, at + 1);
                if (close == std::string_view::npos) return std::unexpected("an unclosed " + std::string(1, c) + " in: " + std::string(text));
                word.append(text.substr(at + 1, close - at - 1));
                at = close + 1;
            } else {
                word += c;
                ++at;
            }
        }
        out.push_back(std::move(word));
    }
    return out;
}

// Puts each `{name}` in one argument through `lookup` (which returns the
// value, or nothing for a name it doesn't know: an error). `{{` and `}}` are
// a brace. Done per argument, after splitting, so a value with spaces stays
// one argument.
template <typename Lookup>
std::expected<std::string, std::string> expand_placeholders(std::string_view arg, const Lookup& lookup) {
    if (arg.find('\0') != std::string_view::npos) return std::unexpected("NUL in argument");
    std::string out;
    for (std::size_t at = 0; at < arg.size();) {
        const char c = arg[at];
        if ((c == '{' || c == '}') && at + 1 < arg.size() && arg[at + 1] == c) {
            out += c;
            at += 2;
            continue;
        }
        if (c == '}') return std::unexpected("a lone } in " + std::string(arg));
        if (c != '{') {
            out += c;
            ++at;
            continue;
        }
        const std::size_t close = arg.find('}', at + 1);
        if (close == std::string_view::npos)
            return std::unexpected("an unclosed { in " + std::string(arg) + " (a placeholder with a space in it needs quotes)");
        const std::string_view name = arg.substr(at + 1, close - at - 1);
        const std::optional<std::string> value = lookup(name);
        if (!value) return std::unexpected("an unknown placeholder {" + std::string(name) + "}");
        if (value->find('\0') != std::string::npos) return std::unexpected("NUL in placeholder value");
        out += *value;
        at = close + 1;
    }
    return out;
}

// "cue;gdi;chd" (or ".cue, .GDI"): lower-case extensions without the dot.
inline std::vector<std::string> split_extensions(std::string_view text) {
    std::vector<std::string> out;
    std::string word;
    const auto flush = [&] {
        if (!word.empty() && std::ranges::find(out, word) == out.end()) out.push_back(std::move(word));
        word.clear();
    };
    for (const char c : text) {
        if (c == ';' || c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n') flush();
        else if (c == '.' && word.empty()) continue;
        else word += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    flush();
    return out;
}

// ".cue, .gdi or .chd"
inline std::string list_extensions(const std::vector<std::string>& extensions) {
    std::string out;
    for (std::size_t i = 0; i < extensions.size(); ++i) {
        if (i) out += i + 1 == extensions.size() ? " or " : ", ";
        out += "." + extensions[i];
    }
    return out;
}

// A freedesktop.org desktop entry's string value (Name=, Path=, Icon=): its
// escapes for a backslash and the characters that would end the line.
inline std::string desktop_entry_value(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out;
}

// One argument of a desktop entry's Exec key: in double quotes, with `"`, `` ` ``,
// `$` and `\` escaped inside them, then the value's own escapes over that (so a
// path's backslash is four), and `%` doubled (a lone one is a field code:
// "100% games" would be refused or expanded).
inline std::string desktop_exec_argument(std::string_view arg) {
    std::string quoted = "\"";
    for (const char c : arg) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') quoted += '\\';
        quoted += c;
    }
    quoted += '"';
    std::string out;
    for (const char c : desktop_entry_value(quoted)) {
        if (c == '%') out += '%';
        out += c;
    }
    return out;
}

// A shortcut's file name from a title ("Toy Commander.lnk"): what Windows
// can't have in a name (`:` `?` `/` and the rest) becomes '-', trailing dots
// and spaces go; a title that leaves nothing usable is `fallback`.
inline std::string shortcut_file_name(std::string_view title, std::string_view fallback = "QilinRecomp") {
    std::string out;
    for (const char c : title) {
        const auto u = static_cast<unsigned char>(c);
        out += u < 32 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos ? '-' : c;
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    return portable_plain_name(out) ? out : std::string(fallback);
}

// A path as people type, paste or drop it: quotes around it (Windows' "Copy
// as path"), a file manager's file:// address with its %20s, and `~` for
// `home` ("" where there is none). Only the first line of several.
inline std::string path_from_text(std::string_view text, std::string_view home = {}) {
    text = trim(text);
    text = trim(text.substr(0, text.find('\n')));
    if (text.size() > 1 && (text.front() == '"' || text.front() == '\'') && text.back() == text.front()) text = text.substr(1, text.size() - 2);
    if (text.starts_with("file://")) {
        text.remove_prefix(7);
        if (text.starts_with("localhost/")) text.remove_prefix(9);
        const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        std::string out;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '%' && i + 2 < text.size() && digit(text[i + 1]) >= 0 && digit(text[i + 2]) >= 0) {
                const char c = static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2]));
                if (c == '\0') return {};
                out += c;
                i += 2;
            } else {
                out += text[i];
            }
        }
        // file:///C:/Games: the drive, without the slash before it.
        if (out.size() > 2 && out[0] == '/' && out[2] == ':') out.erase(0, 1);
        // file://server/share/...: another computer's folder.
        else if (!out.empty() && out[0] != '/' && !(out.size() > 1 && out[1] == ':')) out.insert(0, "//");
        return out;
    }
    if (!home.empty() && (text == "~" || text.starts_with("~/"))) return std::string(home) + std::string(text.substr(1));
    return std::string(text);
}

// game.txt's `run_options`: what the launcher offers as switches for the
// game's own options, "In full screen:--fullscreen / In a window:--windowed;
// Without sound:--mute". `;` between switches, ` / ` between those of which
// only one can be on. Each option is one word.
struct RunOption {
    std::string label, option;
};
inline std::expected<std::vector<std::vector<RunOption>>, std::string> parse_run_options(std::string_view text) {
    std::vector<std::vector<RunOption>> out;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find(';'), text.size());
        std::string_view group = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (trim(group).empty()) continue;
        out.emplace_back();
        while (!group.empty()) {
            const std::size_t next = std::min(group.find(" / "), group.size());
            const std::string_view one = trim(group.substr(0, next));
            group.remove_prefix(std::min(next + 3, group.size()));
            const std::size_t colon = one.rfind(':');
            const std::string_view label = trim(one.substr(0, colon)), option = colon == std::string_view::npos ? std::string_view() : trim(one.substr(colon + 1));
            if (label.empty() || !option.starts_with('-') || option.find_first_of(" \t\"'") != std::string_view::npos)
                return std::unexpected("needs a label, : and one option in \"" + std::string(one) + "\"");
            out.back().push_back({std::string(label), std::string(option)});
        }
    }
    return out;
}

// The words of a line of options as they are written, quotes and all
// (split_command gives them without).
inline std::vector<std::string_view> written_words(std::string_view text) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0; at < text.size();) {
        if (text[at] == ' ' || text[at] == '\t') {
            ++at;
            continue;
        }
        const std::size_t start = at;
        while (at < text.size() && text[at] != ' ' && text[at] != '\t') {
            if (text[at] == '"' || text[at] == '\'') at = std::min(text.find(text[at], at + 1), text.size() - 1);
            ++at;
        }
        out.push_back(text.substr(start, at - start));
    }
    return out;
}
inline bool has_option(std::string_view line, std::string_view option) { return std::ranges::contains(written_words(line), option); }
// `line` with `option` in it, or without it; everything else stays as written.
inline std::string with_option(std::string_view line, std::string_view option, bool on) {
    std::string out;
    for (const std::string_view word : written_words(line))
        if (word != option) out += (out.empty() ? "" : " ") + std::string(word);
    if (on) out += (out.empty() ? "" : " ") + std::string(option);
    return out;
}

// A split disc image's part n: NAME.1.iso, NAME.2.iso ... The part's number
// in a file's name (1 to 9), or 0, and the name with another number in it.
inline int split_number(std::string_view name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot < 3 || dot + 1 == name.size() || name[dot - 2] != '.') return 0;
    return name[dot - 1] >= '1' && name[dot - 1] <= '9' ? name[dot - 1] - '0' : 0;
}
inline std::string split_name(std::string_view name, int number) {
    std::string out(name);
    if (split_number(name) && number >= 1 && number <= 9) out[name.rfind('.') - 1] = static_cast<char>('0' + number);
    return out;
}

// "40 seconds", "6 minutes", "1 hour 5 minutes": how long something took.
inline std::string duration_text(std::int64_t seconds) {
    const auto some = [](std::int64_t n, const char* what) { return std::to_string(n) + " " + what + (n == 1 ? "" : "s"); };
    if (seconds < 90) return some(std::max<std::int64_t>(seconds, 1), "second");
    const std::int64_t minutes = (seconds + 30) / 60;
    if (minutes < 60) return some(minutes, "minute");
    return some(minutes / 60, "hour") + (minutes % 60 ? " " + some(minutes % 60, "minute") : std::string());
}

// The backups in what the game's --list-saves prints ("  3: 2026-12-22
// 14:25", newest first), by their number. One it can't use says so after
// its time, and is left out.
struct SavesBackup {
    int number = 0;
    std::string when;
};
inline std::vector<SavesBackup> parse_saves_backups(std::string_view text) {
    std::vector<SavesBackup> out;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        const std::string_view line = trim(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
        int number = 0;
        const auto [at, error] = std::from_chars(line.data(), line.data() + line.size(), number);
        const auto used = static_cast<std::size_t>(at - line.data());
        if (error != std::errc{} || number < 1 || !line.substr(used).starts_with(": ")) continue;
        const std::string_view when = line.substr(used + 2);
        // Only a time and nothing after it: "2026-12-22 14:25".
        if (when.size() == 16 && when.find_first_not_of("0123456789-: ") == std::string_view::npos) out.push_back({number, std::string(when)});
    }
    return out;
}

// "about 3 minutes left", for a build or a download.
inline std::string time_left_text(double seconds) {
    if (!(seconds >= 0)) return {};
    if (seconds < 50) return "less than a minute left";
    const auto minutes = static_cast<long long>(std::min(seconds, 360000.0) / 60 + 0.5);
    const auto some = [](long long n, const char* what) { return std::to_string(n) + " " + what + (n == 1 ? "" : "s"); };
    if (minutes < 60) return "about " + some(minutes, "minute") + " left";
    // Over an hour, to the nearest five minutes: it is no better known than that.
    const long long fives = (minutes + 2) / 5 * 5;
    return "about " + some(fives / 60, "hour") + (fives % 60 ? " " + some(fives % 60, "minute") : std::string()) + " left";
}

// How long a build's compiling still takes, in seconds: what a byte of
// source has cost so far (`busy` seconds of compiling for `done` bytes), for
// all `total` bytes, shared by `jobs` compilers, less what has passed.
// Nothing until a file is finished.
inline std::optional<double> compile_time_left(std::uint64_t done, std::uint64_t total, double busy, unsigned jobs, double elapsed) {
    if (!done || !total || !(busy > 0) || !jobs) return std::nullopt;
    const double all = busy / static_cast<double>(done) * static_cast<double>(total) / jobs;
    return std::max(all - elapsed, 0.0);
}

// What a program's end by an error means to a player and what to do about
// it ("" for one with nothing to add): Windows' exception codes and, on
// Linux and macOS, 128 + the signal.
inline std::string exit_advice(unsigned long code) {
    const bool windows = code > 0xFFFF;
    const unsigned long signal = !windows && code > 128 ? code - 128 : 0;
    if (code == 0xC0000005ul || code == 0xC00000FDul || signal == 11 || signal == 7 || signal == 10)
        return "It crashed. If it happens again at the same place, please report it.";
    if (code == 0xC000001Dul || signal == 4)
        return "It met an instruction this processor doesn't have, as after a new processor or a changed virtual machine: "
               "build the game again from scratch.";
    if (code == 0xC0000135ul || code == 0xC0000139ul || code == 0xC000007Bul)
        return "A file it needs is missing or damaged; an antivirus may have taken it. Build the game again.";
    if (code == 0xC0000017ul || code == 0xC000012Dul || signal == 9)
        return "It was stopped, most likely because the computer ran out of memory: close other programs and play again.";
    if (code == 0xCFFFFFFFul) return "It had frozen. Please report what you did just before, with the crash report.";
    if (code == 0xC0000142ul) return "Windows couldn't start it: restart the computer and play again.";
    return {};
}

// Why Windows didn't start a program, for the reasons its own message leaves a
// player alone with ("" for the others): an application control policy (Smart
// App Control of Windows 11 refuses programs nobody signed or has seen, which
// a game built here always is) and an antivirus. winerror.h's numbers.
inline constexpr std::string_view kRefusedByPolicy = "Windows refuses it (Smart App Control, or a rule of whoever manages this computer)";
inline constexpr std::string_view kRefusedByAntivirus = "Windows found a virus or unwanted software in it";
inline std::string_view start_refusal(unsigned long error) {
    if (error == 4551 || (error >= 4556 && error <= 4559) || (error >= 4580 && error <= 4582)) return kRefusedByPolicy;
    if (error == 225 || error == 226) return kRefusedByAntivirus;
    return {};
}

// What Smart App Control leaves to do.
inline constexpr std::string_view kAboutSmartAppControl =
    "It has no exception for a single program: it can only be turned off as a whole, in Windows Security, App & browser control. "
    "It protects the whole computer, so that is for you to decide.";

// What to add to a message that says so.
inline std::string start_advice(std::string_view message) {
    if (message.find(kRefusedByPolicy) != std::string_view::npos)
        return " Smart App Control refuses programs it doesn't know, and a game built on this computer is new to it. " + std::string(kAboutSmartAppControl);
    if (message.find(kRefusedByAntivirus) != std::string_view::npos)
        return " A program made on this computer is new to every antivirus: in its settings, leave this folder alone, then try again.";
    return {};
}

// "disc" as "Disc".
inline std::string capitalised(std::string s) {
    if (!s.empty() && s.front() >= 'a' && s.front() <= 'z') s.front() = static_cast<char>(s.front() - 'a' + 'A');
    return s;
}

}  // namespace qilin::launcher
