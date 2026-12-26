#pragma once

// A disc's track sheet (.cue, .gdi), read one way by everything that reads one: the launcher
// (disc_files.hpp: which files a disc is), the Dreamcast recompilers' and runtimes' disc readers
// (recomp/runtime/disc_track_path.hpp includes this file) and the Android app, whose
// DiscSheets.java follows the same rules, checked on the same cases (disc_sheet_vectors.txt,
// read by launcher_test.cpp's "sheet" part and by the app's DiscSheetsTest). Only the text is
// read here; which file types and track modes a reader plays, and where the tracks lie on the
// disc, are the reader's own.
//
// The rules:
// - A sheet is at most 1 MiB of text without a NUL. A UTF-8 byte-order mark at its start is
//   skipped. Lines end at LF, CRLF or a CR alone; spaces and tabs separate words; keywords are
//   in any case.
// - CUE: FILE "name" TYPE, or FILE name TYPE (everything up to the last word is the name), TYPE
//   one of BINARY, MOTOROLA, WAVE, AIFF, MP3. TRACK nn MODE, numbered 1, 2, 3 ..., MODE one of
//   AUDIO, CDG, MODE1/2048, MODE1/2352, MODE2/2048, MODE2/2324, MODE2/2336, MODE2/2352,
//   CDI/2336, CDI/2352. INDEX nn mm:ss:ff, 00 or 01 first and then in order, never going back.
//   PREGAP mm:ss:ff once, before a track's first INDEX; POSTGAP mm:ss:ff once, after its INDEX 01.
//   REM lines are remarks (REM SINGLE-DENSITY AREA and REM HIGH-DENSITY AREA mark a GD-ROM's two
//   areas); CATALOG, CDTEXTFILE, FLAGS, ISRC, PERFORMER, SONGWRITER and TITLE describe and are
//   passed over; any other keyword is refused. Every FILE has a TRACK, every TRACK an INDEX 01.
//   A FILE that names the file the tracks before it are in again goes on in that file; one that
//   names an earlier track's file after another file is refused.
// - GDI: the number of tracks (1 to 99) on the first line, then one line per track: its number
//   (1, 2, 3 ...), start sector, type (0 audio, 4 data), sector size (2352, or 2048 for data),
//   file name (quoted, or everything up to the last word) and byte offset. As many track lines
//   as the first line says.
// - A track's file name is as written, without its quotes, and has no control character. The
//   files are listed once each, in the order the sheet first names them.
//
// No std::format (runtime code includes this) and nothing outside the standard library: the
// launcher's folder is copied unchanged into projects that have no Dreamcast runtime.

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace qilin::disc_sheet {

inline constexpr std::size_t kMaxSheetBytes = std::size_t{1} << 20;
inline constexpr uint32_t kMaxTracks = 99;
inline constexpr uint32_t kMaxGapSectors = 600000;

enum class Kind { cue, gdi };

// A sheet by its file name's extension (any case); none for another file.
inline std::optional<Kind> kind_of(std::string_view file_name) {
    const auto dot = file_name.rfind('.');
    if (dot == std::string_view::npos) return std::nullopt;
    std::string ext(file_name.substr(dot));
    for (char& c : ext)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (ext == ".cue") return Kind::cue;
    if (ext == ".gdi") return Kind::gdi;
    return std::nullopt;
}

namespace detail {

inline std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

inline std::string upper(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return out;
}

// Words separated by any run of spaces and tabs, joined by one space.
inline std::string collapse(std::string_view text) {
    std::string out;
    for (text = trim(text); !text.empty(); text = trim(text)) {
        const auto end = std::min(text.find_first_of(" \t"), text.size());
        if (!out.empty()) out += ' ';
        out.append(text.substr(0, end));
        text.remove_prefix(end);
    }
    return out;
}

inline bool has_control(std::string_view name) {
    return std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
}

}  // namespace detail

// ---- One line's fields ----

// A FILE line's fields after "FILE": a quoted name (no quote in it), or a plain one whose last
// word is the type.
struct CueFileFields {
    std::string_view name, type;
};

inline std::expected<CueFileFields, std::string> parse_cue_file(std::string_view fields) {
    fields = detail::trim(fields);
    if (fields.empty()) return std::unexpected(std::string("a FILE line needs a track name and type"));
    CueFileFields out;
    if (fields.front() == '"') {
        const auto close = fields.find('"', 1);
        if (close == std::string_view::npos) return std::unexpected(std::string("a FILE track name has no closing quote"));
        if (close + 1 == fields.size() || (fields[close + 1] != ' ' && fields[close + 1] != '\t'))
            return std::unexpected(std::string("separate the quoted FILE track name and type with whitespace"));
        out.name = fields.substr(1, close - 1);
        out.type = detail::trim(fields.substr(close + 1));
    } else {
        const auto separator = fields.find_last_of(" \t");
        if (separator == std::string_view::npos) return std::unexpected(std::string("a FILE line needs a track name and type"));
        out.name = detail::trim(fields.substr(0, separator));
        out.type = fields.substr(separator + 1);
    }
    if (out.type.size() >= 2 && out.type.front() == '"' && out.type.back() == '"')
        out.type = out.type.substr(1, out.type.size() - 2);
    if (out.name.empty() || out.name.find('"') != std::string_view::npos ||
        out.type.empty() || out.type.find_first_of(" \t\"") != std::string_view::npos)
        return std::unexpected(std::string("a FILE line needs a track name and type"));
    return out;
}

// A .gdi track line's six fields (the name without its quotes).
struct GdiTrackFields {
    std::string_view number, start, type, sector_size, name, offset;
};

inline std::expected<GdiTrackFields, std::string> parse_gdi_track(std::string_view line) {
    constexpr std::string_view whitespace = " \t\r\n\f\v";
    GdiTrackFields fields;
    for (auto* field : {&fields.number, &fields.start, &fields.type, &fields.sector_size}) {
        line.remove_prefix(std::min(line.find_first_not_of(whitespace), line.size()));
        const auto end = line.find_first_of(whitespace);
        if (line.empty() || end == std::string_view::npos)
            return std::unexpected(std::string("a track line needs a number, sector, type, sector size, file and offset"));
        *field = line.substr(0, end);
        line.remove_prefix(end);
    }
    line.remove_prefix(std::min(line.find_first_not_of(whitespace), line.size()));
    if (line.empty()) return std::unexpected(std::string("a track line needs a file name and offset"));
    line = line.substr(0, line.find_last_not_of(whitespace) + 1);
    const auto separator = line.find_last_of(" \t");
    if (separator == std::string_view::npos) return std::unexpected(std::string("a track line needs a file name and offset"));
    fields.offset = line.substr(separator + 1);
    fields.name = line.substr(0, separator);
    const auto first = fields.name.find_first_not_of(whitespace);
    if (first == std::string_view::npos) return std::unexpected(std::string("malformed track file name"));
    fields.name = fields.name.substr(first, fields.name.find_last_not_of(whitespace) - first + 1);
    if (fields.name.size() >= 2 && fields.name.front() == '"' && fields.name.back() == '"') {
        fields.name.remove_prefix(1);
        fields.name.remove_suffix(1);
    }
    if (fields.name.empty() || fields.name.find('"') != std::string_view::npos ||
        fields.name.find('\0') != std::string_view::npos)
        return std::unexpected(std::string("malformed track file name"));
    return fields;
}

// A whole decimal number, all of `field`.
template <typename UInt = uint32_t>
inline bool parse_disc_number(std::string_view field, UInt& out) {
    if (field.empty()) return false;
    const auto [end, ec] = std::from_chars(field.data(), field.data() + field.size(), out);
    return ec == std::errc{} && end == field.data() + field.size();
}

// mm:ss:ff (75 frames a second) as sectors; nothing for anything else after it.
inline std::optional<uint32_t> parse_cue_time(std::string_view fields) {
    fields.remove_prefix(std::min(fields.find_first_not_of(" \t"), fields.size()));
    const auto end_time = fields.find_first_of(" \t");
    if (end_time != std::string_view::npos && fields.find_first_not_of(" \t", end_time) != std::string_view::npos)
        return std::nullopt;
    fields = fields.substr(0, end_time);
    uint32_t parts[3]{};
    for (std::size_t i = 0; i < 3; ++i) {
        const std::size_t separator = i == 2 ? fields.size() : fields.find(':');
        if (separator == std::string_view::npos || !parse_disc_number(fields.substr(0, separator), parts[i]))
            return std::nullopt;
        fields.remove_prefix(std::min(separator + 1, fields.size()));
    }
    const uint64_t sector = (uint64_t{parts[0]} * 60 + parts[1]) * 75 + parts[2];
    if (parts[1] >= 60 || parts[2] >= 75 || sector > std::numeric_limits<uint32_t>::max()) return std::nullopt;
    return static_cast<uint32_t>(sector);
}

struct CueIndex {
    uint32_t number = 0, sector = 0;  // sector: from the start of the track's file
};

inline std::expected<CueIndex, std::string> parse_cue_index(std::string_view fields) {
    fields.remove_prefix(std::min(fields.find_first_not_of(" \t"), fields.size()));
    const auto split = fields.find_first_of(" \t");
    uint32_t number = 0;
    if (split == std::string_view::npos || !parse_disc_number(fields.substr(0, split), number) || number > 99)
        return std::unexpected(std::string("invalid CUE INDEX number"));
    const auto sector = parse_cue_time(fields.substr(split));
    if (!sector) return std::unexpected(std::string("invalid CUE INDEX time (expected MM:SS:FF)"));
    return CueIndex{number, *sector};
}

// ---- The whole sheet ----

struct Track {
    uint32_t number = 0;
    unsigned line = 0;        // the TRACK line's (a .gdi's track line's) number, from 1
    std::string file;         // as the sheet names it, without quotes
    std::string file_type;    // CUE: BINARY, MOTOROLA, WAVE, AIFF or MP3 (capitals); GDI: empty
    std::string mode;         // CUE: AUDIO, MODE1/2352 ... (capitals); GDI: AUDIO, MODE1/2352 or MODE1/2048
    bool audio = false;       // AUDIO (and CDG) tracks; a .gdi's type 0
    uint32_t sector_bytes = 2352;
    // CUE: in the same file as the track before it (no FILE between them, or one naming it again).
    bool shares_file = false;
    // CUE: after REM HIGH-DENSITY AREA (and no SINGLE-DENSITY AREA since).
    bool high_density = false;
    std::optional<uint32_t> pregap, postgap;  // CUE PREGAP, POSTGAP in sectors
    std::vector<CueIndex> indexes;            // CUE, in order
    uint32_t start = 0;                       // GDI: the start sector
    uint64_t offset = 0;                      // GDI: the byte offset in its file

    // CUE: the INDEX 01's position in the file (every track has one).
    uint32_t index1() const {
        for (const CueIndex& i : indexes)
            if (i.number == 1) return i.sector;
        return 0;
    }
};

struct Sheet {
    Kind kind = Kind::cue;
    std::vector<Track> tracks;
    std::vector<std::string> files;  // each once, in order
    bool area_marked = false;        // CUE: an area remark seen
};

namespace detail {

inline std::unexpected<std::string> at(unsigned line, std::string_view message) {
    return std::unexpected("line " + std::to_string(line) + ": " + std::string(message));
}

struct CueMode {
    std::string_view name;
    uint32_t bytes;
    bool audio;
};
inline constexpr CueMode kCueModes[] = {
    {"AUDIO", 2352, true},       {"CDG", 2448, true},         {"MODE1/2048", 2048, false}, {"MODE1/2352", 2352, false},
    {"MODE2/2048", 2048, false}, {"MODE2/2324", 2324, false}, {"MODE2/2336", 2336, false}, {"MODE2/2352", 2352, false},
    {"CDI/2336", 2336, false},   {"CDI/2352", 2352, false},
};
inline constexpr std::string_view kCueFileTypes[] = {"BINARY", "MOTOROLA", "WAVE", "AIFF", "MP3"};
inline constexpr std::string_view kCueDescriptive[] = {"CATALOG", "CDTEXTFILE", "FLAGS", "ISRC", "PERFORMER", "SONGWRITER", "TITLE"};

template <typename Each>
inline void each_line(std::string_view text, Each&& each) {
    unsigned number = 0;
    while (!text.empty()) {
        const auto end = text.find_first_of("\r\n");
        ++number;
        each(number, trim(text.substr(0, end)));
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n' ? 2 : 1));
    }
}

inline std::expected<Sheet, std::string> parse_cue(std::string_view text) {
    Sheet sheet;
    sheet.kind = Kind::cue;
    std::string error;
    bool file_open = false, file_has_track = true, high = false, have_index1 = false;
    std::string file, file_type;
    unsigned last_line = 0;
    const auto finish_track = [&](unsigned line) -> bool {
        if (sheet.tracks.empty() || have_index1) return true;
        error = "line " + std::to_string(line) + ": track " + std::to_string(sheet.tracks.back().number) + " has no INDEX 01";
        return false;
    };
    each_line(text, [&](unsigned line, std::string_view words) {
        last_line = line;
        if (!error.empty() || words.empty()) return;
        const auto fail = [&](std::string_view message) { error = at(line, message).error(); };
        const auto split = std::min(words.find_first_of(" \t"), words.size());
        const std::string key = upper(words.substr(0, split));
        const std::string_view rest = words.substr(split);
        Track* track = sheet.tracks.empty() ? nullptr : &sheet.tracks.back();
        if (key == "REM") {
            const std::string remark = upper(collapse(rest));
            if (remark == "HIGH-DENSITY AREA") {
                high = sheet.area_marked = true;
            } else if (remark == "SINGLE-DENSITY AREA") {
                sheet.area_marked = true;
                if (high && track && track->high_density) return fail("single-density track area follows the high-density area");
                high = false;
            }
        } else if (std::find(std::begin(kCueDescriptive), std::end(kCueDescriptive), key) != std::end(kCueDescriptive)) {
            // Descriptive: no part of the disc's layout.
        } else if (key == "FILE") {
            const auto fields = parse_cue_file(rest);
            if (!fields) return fail(fields.error());
            const std::string type = upper(fields->type);
            if (std::find(std::begin(kCueFileTypes), std::end(kCueFileTypes), type) == std::end(kCueFileTypes))
                return fail("unknown CUE file type '" + std::string(fields->type) + "'");
            if (has_control(fields->name)) return fail("a control character in a track file name");
            if (!file_has_track) return fail("a FILE with no TRACK");
            const std::string name(fields->name);
            if (file_open && name == file) {
                // The file the tracks before are in, named again: they go on in it.
                if (type != file_type) return fail(name + " is named again as another type of file");
                return;
            }
            if (std::find(sheet.files.begin(), sheet.files.end(), name) != sheet.files.end())
                return fail(name + " is named again after another file");
            sheet.files.push_back(name);
            file = name;
            file_type = type;
            file_open = true;
            file_has_track = false;
        } else if (key == "TRACK") {
            const auto fields = trim(rest);
            const auto gap = fields.find_first_of(" \t");
            const auto number_text = fields.substr(0, gap);
            const auto mode_text = gap == std::string_view::npos ? std::string_view{} : trim(fields.substr(gap));
            uint32_t number = 0;
            if (mode_text.empty() || mode_text.find_first_of(" \t") != std::string_view::npos || !parse_disc_number(number_text, number))
                return fail("a malformed TRACK line");
            if (!finish_track(line)) return;
            if (!file_open) return fail("TRACK before FILE");
            if (number != sheet.tracks.size() + 1 || number > kMaxTracks) return fail("tracks are not numbered in order");
            const std::string mode = upper(mode_text);
            const auto known = std::find_if(std::begin(kCueModes), std::end(kCueModes), [&](const CueMode& m) { return m.name == mode; });
            if (known == std::end(kCueModes)) return fail("unknown track mode '" + std::string(mode_text) + "'");
            Track t;
            t.number = number;
            t.line = line;
            t.file = file;
            t.file_type = file_type;
            t.mode = mode;
            t.audio = known->audio;
            t.sector_bytes = known->bytes;
            t.shares_file = file_has_track;
            t.high_density = high;
            sheet.tracks.push_back(std::move(t));
            file_has_track = true;
            have_index1 = false;
        } else if (key == "PREGAP") {
            if (!track || !file_has_track || !track->indexes.empty() || track->pregap)
                return fail("PREGAP must appear once per track before INDEX");
            const auto time = parse_cue_time(rest);
            if (!time || *time > kMaxGapSectors) return fail("invalid CUE PREGAP time (expected MM:SS:FF)");
            track->pregap = *time;
        } else if (key == "POSTGAP") {
            if (!track || !file_has_track || !have_index1 || track->postgap)
                return fail("POSTGAP must appear once per track after INDEX");
            const auto time = parse_cue_time(rest);
            if (!time || *time > kMaxGapSectors) return fail("invalid CUE POSTGAP time (expected MM:SS:FF)");
            track->postgap = *time;
        } else if (key == "INDEX") {
            if (!track || !file_has_track) return fail("INDEX before its TRACK");
            if (track->postgap) return fail("INDEX after POSTGAP");
            const auto entry = parse_cue_index(rest);
            if (!entry) return fail(entry.error());
            const CueIndex* last = track->indexes.empty() ? nullptr : &track->indexes.back();
            if ((!last && entry->number > 1) || (last && entry->number != last->number + 1))
                return fail("INDEX numbers are out of order");
            if (last && entry->sector < last->sector) return fail("INDEX positions go backwards");
            track->indexes.push_back(*entry);
            if (entry->number == 1) have_index1 = true;
        } else {
            return fail("'" + std::string(words.substr(0, split)) + "' is not supported");
        }
    });
    if (!error.empty()) return std::unexpected(error);
    if (!finish_track(last_line)) return std::unexpected(error);
    if (!file_has_track) return std::unexpected(std::string("a FILE with no TRACK"));
    if (sheet.tracks.empty()) return std::unexpected(std::string("the .cue names no track files"));
    return sheet;
}

inline std::expected<Sheet, std::string> parse_gdi(std::string_view text) {
    Sheet sheet;
    sheet.kind = Kind::gdi;
    std::string error;
    std::optional<uint32_t> count;
    each_line(text, [&](unsigned line, std::string_view words) {
        if (!error.empty() || words.empty()) return;
        const auto fail = [&](std::string_view message) { error = at(line, message).error(); };
        if (!count) {
            uint32_t n = 0;
            if (!parse_disc_number(words, n) || n == 0 || n > kMaxTracks)
                return fail("the first line must be the number of tracks (1 to 99)");
            count = n;
            return;
        }
        if (sheet.tracks.size() == *count) return fail("more track lines than the first line's count");
        const auto fields = parse_gdi_track(words);
        if (!fields) return fail(fields.error());
        uint32_t number = 0, start = 0, type = 0, size = 0;
        uint64_t offset = 0;
        if (!parse_disc_number(fields->number, number) || !parse_disc_number(fields->start, start) ||
            !parse_disc_number(fields->type, type) || !parse_disc_number(fields->sector_size, size) ||
            !parse_disc_number(fields->offset, offset))
            return fail("a field that should be a number isn't");
        if (number != sheet.tracks.size() + 1) return fail("tracks are not numbered in order");
        if (type != 0 && type != 4) return fail("track type " + std::string(fields->type) + " is not supported (0 is audio, 4 data)");
        if (size != 2352 && !(type == 4 && size == 2048))
            return fail("sectors of " + std::string(fields->sector_size) + " bytes are not supported (2352, or 2048 for data)");
        if (detail::has_control(fields->name)) return fail("a control character in a track file name");
        Track t;
        t.number = number;
        t.line = line;
        t.file = std::string(fields->name);
        t.audio = type == 0;
        t.mode = t.audio ? "AUDIO" : size == 2048 ? "MODE1/2048" : "MODE1/2352";
        t.sector_bytes = size;
        t.start = start;
        t.offset = offset;
        if (std::find(sheet.files.begin(), sheet.files.end(), t.file) == sheet.files.end()) sheet.files.push_back(t.file);
        sheet.tracks.push_back(std::move(t));
    });
    if (!error.empty()) return std::unexpected(error);
    if (!count) return std::unexpected(std::string("the .gdi is empty"));
    if (sheet.tracks.size() != *count)
        return std::unexpected("the .gdi says " + std::to_string(*count) + " tracks and lists " + std::to_string(sheet.tracks.size()));
    return sheet;
}

}  // namespace detail

// The sheet's tracks and files, or what is wrong with it ("line 4: ..." where a line is).
inline std::expected<Sheet, std::string> parse(std::string_view text, Kind kind) {
    if (text.size() > kMaxSheetBytes) return std::unexpected(std::string("too large for a track sheet"));
    if (text.find('\0') != std::string_view::npos) return std::unexpected(std::string("not a text track sheet (a NUL in it)"));
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    return kind == Kind::cue ? detail::parse_cue(text) : detail::parse_gdi(text);
}

// ---- Finding a track's file ----

namespace detail {
inline std::string path_text(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}
}  // namespace detail

// Whether `text` is well-formed UTF-8 (no overlong form, surrogate or code point past U+10FFFF):
// a track name another device can find (an Android or iOS file name is always UTF-8).
inline bool valid_utf8(std::string_view text) {
    for (std::size_t at = 0; at < text.size();) {
        const auto lead = static_cast<unsigned char>(text[at]);
        if (lead < 0x80) {
            ++at;
            continue;
        }
        const std::size_t length = lead >= 0xC2 && lead <= 0xDF ? 2 : lead >= 0xE0 && lead <= 0xEF ? 3 : lead >= 0xF0 && lead <= 0xF4 ? 4 : 0;
        if (!length || at + length > text.size()) return false;
        uint32_t cp = lead & (0x7Fu >> length);
        for (std::size_t i = 1; i < length; ++i) {
            const auto next = static_cast<unsigned char>(text[at + i]);
            if ((next & 0xC0) != 0x80) return false;
            cp = cp << 6 | (next & 0x3Fu);
        }
        if ((length == 3 && cp < 0x800) || (length == 4 && cp < 0x10000) || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return false;
        at += length;
    }
    return true;
}

// A sheet made on Windows separates folders with backslashes.
inline std::string portable_disc_track_name(std::string_view name) {
    std::string portable(name);
    std::replace(portable.begin(), portable.end(), '\\', '/');
    return portable;
}

// The launcher gives a folder too deep for Windows' 260 characters as \\?\C:\... (or
// \\?\UNC\server\share\...). A path found from it has lost that form when the library's canonical
// took it off, and couldn't be opened: put back. Every other path, and other systems', is as it was.
inline std::filesystem::path keep_long_form(const std::filesystem::path& given, std::filesystem::path found) {
#if defined(_WIN32)
    constexpr std::wstring_view kLong = L"\\\\?\\", kNetwork = L"\\\\";
    if (given.native().starts_with(kLong) && !found.native().starts_with(kLong)) {
        const std::wstring& name = found.native();
        return name.starts_with(kNetwork) ? std::filesystem::path(L"\\\\?\\UNC\\" + name.substr(kNetwork.size()))
                                          : std::filesystem::path(std::wstring(kLong) + name);
    }
#else
    static_cast<void>(given);
#endif
    return found;
}

namespace detail {

// Where the walk through a path's folders begins: its root, or for \\?\UNC\server\share\... the share.
// (Neither "UNC" nor the server is a folder: asking whether they exist is an "Incorrect function.")
inline std::pair<std::filesystem::path, std::filesystem::path> walk_from(const std::filesystem::path& absolute) {
#if defined(_WIN32)
    constexpr std::wstring_view kNetwork = L"\\\\?\\UNC\\";
    const std::wstring& name = absolute.native();
    if (name.starts_with(kNetwork)) {
        const auto server = name.find(L'\\', kNetwork.size());
        const auto share = server == std::wstring::npos ? server : name.find(L'\\', server + 1);
        if (share != std::wstring::npos) return {name.substr(0, share + 1), name.substr(share + 1)};
    }
#endif
    return {absolute.root_path(), absolute.relative_path()};
}

inline std::expected<std::filesystem::path, std::string> find_disc_track(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto error = [&] { return std::unexpected("cannot open " + path_text(path) + ": " + ec.message()); };
    auto resolved = fs::canonical(path, ec);
    if (!ec) return resolved;
    if (ec != std::errc::no_such_file_or_directory) {
        // Some volumes (RAM disks, network and user-space mounts) can't give a file's final
        // path on Windows ("Incorrect function"): a file that is there is opened as named.
        std::error_code there;
        if (fs::is_regular_file(path, there)) {
            auto named = fs::absolute(path, there);
            if (!there) return named;
        }
        return error();
    }
    const auto fold = [](std::string name) {
        for (char& c : name)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return name;
    };
    const auto absolute = fs::absolute(path, ec);
    if (ec) return error();
    fs::path folders;
    std::tie(resolved, folders) = walk_from(absolute);
    for (const auto& component : folders) {
        const auto exact = resolved / component;
        if (fs::exists(exact, ec)) {
            resolved = exact;
            continue;
        }
        if (ec) return error();
        const auto wanted = fold(path_text(component));
        fs::path match;
        for (fs::directory_iterator it(resolved, ec), end; !ec && it != end; it.increment(ec)) {
            if (fold(path_text(it->path().filename())) != wanted) continue;
            if (!match.empty()) return std::unexpected("ambiguous track path " + path_text(path) + " in " + path_text(resolved));
            match = it->path();
        }
        if (ec) return error();
        if (match.empty()) return std::unexpected("cannot open " + path_text(path) + ": missing " + path_text(component));
        resolved = std::move(match);
    }
    auto canonical = fs::canonical(resolved, ec);
    if (ec) return fs::is_regular_file(resolved, ec) ? std::expected<fs::path, std::string>(resolved) : error();
    return canonical;
}

}  // namespace detail

// A sheet made on a case-insensitive filesystem may spell a track differently from the file.
// The exact path first; only for a missing component a unique ASCII case match. The path found
// is in the form `path` was given in.
inline std::expected<std::filesystem::path, std::string> resolve_disc_track(const std::filesystem::path& path) {
    auto found = detail::find_disc_track(path);
    if (found) *found = keep_long_form(path, std::move(*found));
    return found;
}

inline constexpr std::string_view kNotUtf8 =
    "the disc's sheet names a track file in a text that isn't UTF-8: open the .cue or .gdi in a text editor and save it "
    "as UTF-8 (or rename the track files and the names in it to plain letters)";

// A sheet's track name beside the sheet in `folder`: as written, then (where backslashes are
// ordinary characters) with them read as separators.
inline std::expected<std::filesystem::path, std::string> resolve_disc_track_reference(const std::filesystem::path& folder,
                                                                                      std::string_view name) {
    // (Joined with the system's separator: `folder` may be a Windows \\?\ path, where '/' is no separator.)
    const auto native = [&](std::string_view utf8) {
        return (folder / std::filesystem::path(std::u8string(utf8.begin(), utf8.end()))).make_preferred();
    };
    // A name that isn't UTF-8 (a sheet saved by an older tool in the system's code page) can't
    // become a Windows path: the conversion throws.
    try {
        auto original = resolve_disc_track(native(name));
        if (original || name.find('\\') == std::string_view::npos) return original;
        return resolve_disc_track(native(portable_disc_track_name(name)));
    } catch (const std::exception&) {
        return std::unexpected(std::string(kNotUtf8));
    }
}

}  // namespace qilin::disc_sheet
