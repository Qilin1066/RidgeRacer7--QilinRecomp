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

// A freedesktop.org desktop entry's string value (Name=, Path=, Icon=).
inline std::string desktop_entry_value(std::string_view text) {
    std::string out;
    const auto first = text.find_first_not_of(" \t\r\n");
    const auto last = text.find_last_not_of(" \t\r\n");
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c == ' ' && (i < first || i > last)) out += "\\s";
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

// "disc" as "Disc".
inline std::string capitalised(std::string s) {
    if (!s.empty() && s.front() >= 'a' && s.front() <= 'z') s.front() = static_cast<char>(s.front() - 'a' + 'A');
    return s;
}

}  // namespace qilin::launcher
