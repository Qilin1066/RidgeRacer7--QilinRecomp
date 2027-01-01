// What "Play on iPad" (ios_install.hpp, macOS only) reads from Apple's tools,
// as plain functions over their text: portable (no platform headers), tested
// by launcher_test.cpp with canned samples.
//
//   xcrun devicectl list devices --json-output <file>      the devices
//   xcrun devicectl device info files ... --json-output     files in the app's Documents
//   security find-identity -v -p codesigning                the signing identities
//   security find-certificate -a -p -c <name>               their certificates (PEM): the team is the subject's OU
//   defaults export com.apple.dt.Xcode (as XML)             Xcode's accounts' teams
//   security cms -D -i embedded.mobileprovision             the profile (an XML plist): its expiry
//   the kit's .entitlements file, xcodebuild's output        what the app asks for, and whether signing refused it
//   a .cue's FILE lines, a .gdi's track lines               the files a disc image is made of
//
// Each reader takes what Apple documents (or, where it doesn't, what its
// tools print) and is tolerant of members it doesn't know; the parts that
// rest on observed rather than documented output are marked "assumed".
#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <locale>
#include <sstream>
#include <set>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "disc_files.hpp"
#include "json.hpp"
#include "kit_text.hpp"

namespace qilin::launcher::ios {

using qilin::launcher::disc_files;

// Whether `text` says `what`, case-blind: Apple's messages change their capitals between versions.
inline bool says(std::string_view text, std::string_view what) {
    const auto lower = [](char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); };
    return std::search(text.begin(), text.end(), what.begin(), what.end(), [&](char a, char b) { return lower(a) == lower(b); }) != text.end();
}

// The path a tool printed: its last line that is one. What it warns of comes on lines of its own
// before it (both its streams are read as one text).
inline std::string printed_path(std::string_view text) {
    std::string_view found;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        const std::string_view line = trim(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (line.starts_with('/')) found = line;
    }
    return std::string(found);
}

// ---- The iOS kit's layout (Contents/Resources/ios-kit) ----

// Where the parts are, from ios-kit/build-flags.txt's optional keys (the
// defaults are the agreed layout): everything "Play on iPad" needs to know
// about the kit is here, so a renamed part is one line in that file.
struct KitLayout {
    std::string kit_library;       // `kit_lib`: lib/lib<game>_ios_kit.a
    // `game_lib`: an archive of the game's own merged into the lifted code's
    // (a download with several games: kit_lib the runtime they share, this
    // what makes it one of them, lib/lib$game_ios.a). Empty: none.
    std::string game_library;
    std::string project;           // `xcode_project`: xcode/QilinGame.xcodeproj
    std::string scheme;            // `xcode_scheme`: QilinGame
    std::string lifted_setting;    // `lifted_lib_setting`: QILIN_LIFTED_LIB, the build setting naming the lifted code's archive
    std::string kit_setting;       // `kit_lib_setting`: QILIN_KIT_LIB, the one naming the kit's
    std::string configuration;     // `xcode_configuration`: Release
    // For an app that asks for entitlements (a .entitlements file in the
    // project's folder): the build setting that, set empty on xcodebuild's
    // command line, builds it without them; and whether the game can't run
    // without them at all (then a free team is told before building that a
    // paid one is needed, and no build without them is tried).
    std::string entitlements_setting;    // `entitlements_setting`: QILIN_ENTITLEMENTS
    bool entitlements_required = false;  // `entitlements_required`: 1, yes or true; else 0
};

// `game` is the game's name, put for $game in kit_lib and game_lib.
inline KitLayout kit_layout(const std::map<std::string, std::string, std::less<>>& flags, std::string_view game) {
    const auto get = [&](std::string_view key, std::string fallback) {
        const auto it = flags.find(key);
        return it == flags.end() || it->second.empty() ? fallback : it->second;
    };
    KitLayout k;
    k.kit_library = put_kit_names(get("kit_lib", "lib/lib" + std::string(game) + "_ios_kit.a"), "$kit", game);
    k.game_library = put_kit_names(get("game_lib", ""), "$kit", game);
    k.project = get("xcode_project", "xcode/QilinGame.xcodeproj");
    k.scheme = get("xcode_scheme", "QilinGame");
    k.lifted_setting = get("lifted_lib_setting", "QILIN_LIFTED_LIB");
    k.kit_setting = get("kit_lib_setting", "QILIN_KIT_LIB");
    k.configuration = get("xcode_configuration", "Release");
    k.entitlements_setting = get("entitlements_setting", "QILIN_ENTITLEMENTS");
    const std::string required = get("entitlements_required", "0");
    k.entitlements_required = required == "1" || required == "yes" || required == "true";
    return k;
}

// ---- A small XML property list reader ----
//
// Into json::Value: <dict> an object, <array> an array, <string>, <date>
// (its ISO 8601 text) and <data> (its base64 text) strings, <integer> and
// <real> numbers, <true/> and <false/> booleans. Comments, the XML
// declaration and the DOCTYPE are skipped. Anything else is an error.

namespace detail {

class PlistParser {
public:
    explicit PlistParser(std::string_view text) : s_(text) {
        if (s_.starts_with("\xEF\xBB\xBF")) at_ = 3;
    }

    std::expected<json::Value, std::string> document() {
        skip_prolog();
        std::string name;
        bool empty = false;
        if (!open_tag(name, empty) || name != "plist") return std::unexpected(std::string("plist: no <plist> element"));
        json::Value v;
        if (empty) return std::unexpected(std::string("plist: missing root value"));
        if (!value(v, 0)) return std::unexpected(error_);
        if (!close_tag("plist")) return std::unexpected(error_);
        skip_prolog();
        if (!error_.empty()) return std::unexpected(error_);
        if (at_ != s_.size()) return std::unexpected(std::string("plist: trailing content"));
        return v;
    }

private:
    std::string_view s_;
    std::size_t at_ = 0;
    std::string error_;

    bool stop(std::string_view what) {
        error_ = "plist: " + std::string(what) + " at byte " + std::to_string(at_);
        return false;
    }
    void space() {
        while (at_ < s_.size() && (s_[at_] == ' ' || s_[at_] == '\t' || s_[at_] == '\n' || s_[at_] == '\r')) ++at_;
    }
    // Spaces, comments, <?...?> and <!DOCTYPE ...>.
    void skip_prolog() {
        for (;;) {
            space();
            if (s_.substr(at_, 4) == "<!--") {
                const std::size_t end = s_.find("-->", at_ + 4);
                if (end == std::string_view::npos) { at_ = s_.size(); stop("unterminated XML declaration or comment"); return; }
                at_ = end + 3;
            } else if (s_.substr(at_, 2) == "<?") {
                const std::size_t end = s_.find("?>", at_ + 2);
                if (end == std::string_view::npos) { at_ = s_.size(); stop("unterminated XML declaration or comment"); return; }
                at_ = end + 2;
            } else if (s_.substr(at_, 2) == "<!") {
                const std::size_t end = s_.find('>', at_ + 2);
                if (end == std::string_view::npos) { at_ = s_.size(); stop("unterminated XML declaration or comment"); return; }
                at_ = end + 1;
            } else {
                return;
            }
        }
    }
    // <name ...> or <name .../>: attributes are skipped.
    bool open_tag(std::string& name, bool& empty) {
        skip_prolog();
        if (at_ >= s_.size() || s_[at_] != '<' || s_.substr(at_, 2) == "</") return stop("no element where one should be");
        const std::size_t end = s_.find('>', at_);
        if (end == std::string_view::npos) return stop("an element that never closes");
        std::string_view inside = s_.substr(at_ + 1, end - at_ - 1);
        empty = !inside.empty() && inside.back() == '/';
        if (empty) inside.remove_suffix(1);
        const std::size_t name_end = std::min(inside.find_first_of(" \t\r\n"), inside.size());
        name = std::string(inside.substr(0, name_end));
        at_ = end + 1;
        return !name.empty() || stop("an element without a name");
    }
    bool close_tag(std::string_view name) {
        skip_prolog();
        const std::string want = "</" + std::string(name);
        if (s_.substr(at_, want.size()) != want) return stop("no </" + std::string(name) + ">");
        at_ += want.size();
        space();
        if (at_ >= s_.size() || s_[at_] != '>') return stop("a closing tag that never closes");
        ++at_;
        return true;
    }
    static void put_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    // The text up to the next '<', entities decoded.
    bool text(std::string& out) {
        const std::size_t end = s_.find('<', at_);
        if (end == std::string_view::npos) return stop("text that never ends");
        const std::string_view raw = s_.substr(at_, end - at_);
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] != '&') {
                const auto c = static_cast<unsigned char>(raw[i]);
                if (c < 32 && c != 9 && c != 10 && c != 13) return stop("invalid XML character");
                if (c >= 0x80) {
                    const size_t length = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
                    if (!length || length > raw.size() - i) return stop("invalid XML UTF-8");
                    uint32_t cp = c & (0x7Fu >> length);
                    for (size_t n = 1; n < length; ++n) {
                        const auto next = static_cast<unsigned char>(raw[i + n]);
                        if ((next & 0xC0) != 0x80) return stop("invalid XML UTF-8 continuation");
                        cp = (cp << 6) | (next & 63);
                    }
                    if ((length == 3 && cp < 0x800) || (length == 4 && cp < 0x10000) ||
                        (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF || cp == 0xFFFE || cp == 0xFFFF)
                        return stop("invalid XML character");
                    out.append(raw.substr(i, length));
                    i += length - 1;
                } else out += raw[i];
                continue;
            }
            const std::size_t semi = raw.find(';', i);
            if (semi == std::string_view::npos) return stop("an entity without ';'");
            const std::string_view entity = raw.substr(i + 1, semi - i - 1);
            if (entity == "lt") out += '<';
            else if (entity == "gt") out += '>';
            else if (entity == "amp") out += '&';
            else if (entity == "quot") out += '"';
            else if (entity == "apos") out += '\'';
            else if (entity.size() > 1 && entity[0] == '#') {
                std::uint32_t cp = 0;
                const bool hex = entity[1] == 'x' || entity[1] == 'X';
                const std::string_view digits = entity.substr(hex ? 2 : 1);
                if (digits.empty()) return stop("an empty character reference");
                for (const char c : digits) {
                    std::uint32_t d = 0;
                    if (c >= '0' && c <= '9') d = static_cast<std::uint32_t>(c - '0');
                    else if (hex && c >= 'a' && c <= 'f') d = static_cast<std::uint32_t>(c - 'a' + 10);
                    else if (hex && c >= 'A' && c <= 'F') d = static_cast<std::uint32_t>(c - 'A' + 10);
                    else return stop("a bad character reference");
                    cp = cp * (hex ? 16u : 10u) + d;
                    if (cp > 0x10FFFF) return stop("a character reference out of range");
                }
                if (cp != 9 && cp != 10 && cp != 13 && (cp < 32 || (cp >= 0xD800 && cp <= 0xDFFF) || cp == 0xFFFE || cp == 0xFFFF))
                    return stop("invalid XML character reference");
                put_utf8(out, cp);
            } else {
                return stop("an unknown entity");
            }
            i = semi;
        }
        at_ = end;
        return true;
    }
    bool value(json::Value& out, int depth) {
        if (depth > 100) return stop("nesting too deep");
        std::string name;
        bool empty = false;
        if (!open_tag(name, empty)) return false;
        if (name == "true" || name == "false") {
            out.kind = json::Value::Kind::Bool;
            out.boolean = name == "true";
            return empty || close_tag(name);
        }
        if (name == "string" || name == "date" || name == "data" || name == "integer" || name == "real") {
            std::string body;
            if (!empty && (!text(body) || !close_tag(name))) return false;
            if (name == "integer" || name == "real") {
                const std::string_view t = trim(body);
                if (t.empty()) return stop("an empty number");
                out.kind = json::Value::Kind::Number;
                auto digits = t;
                bool negative = false;
                if (digits.starts_with('-') || digits.starts_with('+')) { negative = digits.front() == '-'; digits.remove_prefix(1); }
                if (name == "integer" && (digits.starts_with("0x") || digits.starts_with("0X"))) {
                    digits.remove_prefix(2);
                    uint64_t integer = 0;
                    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), integer, 16);
                    if (digits.empty() || error != std::errc{} || end != digits.data() + digits.size()) return stop("a bad integer");
                    out.number = static_cast<double>(integer) * (negative ? -1 : 1);
                } else {
                    if (name == "integer" && (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos))
                        return stop("a bad decimal integer");
                    std::istringstream input{std::string(t)};
                    input.imbue(std::locale::classic());
                    if (!(input >> out.number) || input.peek() != std::char_traits<char>::eof() || !std::isfinite(out.number))
                        return stop("a bad or out-of-range number");
                }
                if (name == "integer" && std::floor(out.number) != out.number) return stop("a fractional integer");
                return true;
            }
            out.kind = json::Value::Kind::String;
            out.string = name == "string" ? std::move(body) : std::string(trim(body));
            return true;
        }
        if (name == "array") {
            out.kind = json::Value::Kind::Array;
            if (empty) return true;
            for (;;) {
                skip_prolog();
                if (s_.substr(at_, 2) == "</") return close_tag("array");
                json::Value item;
                if (!value(item, depth + 1)) return false;
                out.items.push_back(std::move(item));
            }
        }
        if (name == "dict") {
            std::set<std::string> keys;
            out.kind = json::Value::Kind::Object;
            if (empty) return true;
            for (;;) {
                skip_prolog();
                if (s_.substr(at_, 2) == "</") return close_tag("dict");
                std::string key_tag;
                bool key_empty = false;
                if (!open_tag(key_tag, key_empty)) return false;
                if (key_tag != "key") return stop("a <dict> entry without its <key>");
                json::Member m;
                if (!key_empty && (!text(m.key) || !close_tag("key"))) return false;
                if (!keys.insert(m.key).second) return stop("a duplicate dictionary key");
                if (!value(m.value, depth + 1)) return false;
                out.members.push_back(std::move(m));
            }
        }
        return stop("an unknown element <" + name + ">");
    }
};

}  // namespace detail

inline std::expected<json::Value, std::string> parse_plist(std::string_view xml) { return detail::PlistParser(xml).document(); }

// ---- Dates ----

// Days since 1970-01-01 of a date in the proleptic Gregorian calendar
// (Howard Hinnant's days_from_civil).
inline std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
    if (m <= 2) --y;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

// "2026-12-05T10:20:30Z" (a plist's <date>, devicectl's dates: UTC, with an
// optional fraction or +hh:mm offset) as seconds since 1970; nothing if it
// isn't one.
inline std::optional<std::int64_t> parse_iso8601(std::string_view s) {
    s = trim(s);
    const auto num = [&](std::size_t at, std::size_t n) -> std::optional<int> {
        if (at + n > s.size()) return std::nullopt;
        int v = 0;
        for (std::size_t i = at; i < at + n; ++i) {
            if (s[i] < '0' || s[i] > '9') return std::nullopt;
            v = v * 10 + (s[i] - '0');
        }
        return v;
    };
    const auto y = num(0, 4), mo = num(5, 2), d = num(8, 2), h = num(11, 2), mi = num(14, 2), sec = num(17, 2);
    if (!y || !mo || !d || !h || !mi || !sec || s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' ') ||
        s[13] != ':' || s[16] != ':')
        return std::nullopt;
    if (*mo < 1 || *mo > 12 || *d < 1 || *d > 31 || *h > 23 || *mi > 59 || *sec > 60) return std::nullopt;
    constexpr unsigned month_days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    const bool leap = *y % 4 == 0 && (*y % 100 != 0 || *y % 400 == 0);
    if (unsigned(*d) > month_days[*mo - 1] + (*mo == 2 && leap ? 1u : 0u)) return std::nullopt;
    std::size_t at = 19;
    if (at < s.size() && s[at] == '.') {
        ++at;
        const auto first_digit = at;
        while (at < s.size() && s[at] >= '0' && s[at] <= '9') ++at;
        if (at == first_digit) return std::nullopt;
    }
    std::int64_t offset = 0;
    if (at < s.size() && s[at] == 'Z') {
        ++at;
    } else if (at < s.size() && (s[at] == '+' || s[at] == '-')) {
        const auto oh = num(at + 1, 2);
        const std::size_t colon = at + 3 < s.size() && s[at + 3] == ':' ? 1 : 0;
        const auto om = num(at + 3 + colon, 2);
        if (!oh || !om || *oh > 23 || *om > 59) return std::nullopt;
        offset = (s[at] == '+' ? 1 : -1) * (static_cast<std::int64_t>(*oh) * 3600 + static_cast<std::int64_t>(*om) * 60);
        at += 5 + colon;
    } else {
        return std::nullopt;
    }
    if (at != s.size()) return std::nullopt;
    const std::int64_t days = days_from_civil(*y, static_cast<unsigned>(*mo), static_cast<unsigned>(*d));
    return days * 86400 + static_cast<std::int64_t>(*h) * 3600 + static_cast<std::int64_t>(*mi) * 60 + *sec - offset;
}

// "Saturday 5 December 2026 at 14:03" (English whatever the system's language: the window
// translates it with the sentence it stands in). As std::tm counts: months and weekdays from 0.
inline std::string date_text(int year, int month, int day, int weekday, int hour, int minute) {
    static constexpr const char* days[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static constexpr const char* months[] = {"January", "February", "March", "April", "May", "June",
                                             "July", "August", "September", "October", "November", "December"};
    if (weekday < 0 || weekday > 6 || month < 0 || month > 11) return "an unknown date";
    const auto two = [](int n) { return (n < 10 ? "0" : "") + std::to_string(n); };
    return std::string(days[weekday]) + " " + std::to_string(day) + " " + months[month] + " " + std::to_string(year) + " at " + two(hour) + ":" + two(minute);
}

// ---- The provisioning profile ----

struct Profile {
    std::int64_t created = 0;   // CreationDate
    std::int64_t expires = 0;   // ExpirationDate
    std::string name;           // Name
    std::string team_id;        // TeamIdentifier's first
    std::string team_name;      // TeamName
    std::string app_id;         // Entitlements' application-identifier
    std::size_t devices = 0;    // ProvisionedDevices
    // A free (personal) team's profile lasts 7 days, a paid membership's a
    // year: what Apple says of free provisioning. Taken from the profile's
    // own dates, so it needs nothing else to know.
    bool short_lived() const { return expires > created && expires - created <= 8 * 86400; }
};

// From `security cms -D -i embedded.mobileprovision` (an XML plist).
inline std::expected<Profile, std::string> parse_profile(std::string_view xml) {
    const auto plist = parse_plist(xml);
    if (!plist) return std::unexpected(plist.error());
    if (!plist->is_object()) return std::unexpected(std::string("the profile isn't a dictionary"));
    Profile p;
    const auto created = parse_iso8601(plist->string_or("CreationDate", ""));
    const auto expires = parse_iso8601(plist->string_or("ExpirationDate", ""));
    if (!expires) return std::unexpected(std::string("the profile has no ExpirationDate"));
    p.expires = *expires;
    p.created = created.value_or(0);
    p.name = plist->string_or("Name", "");
    p.team_name = plist->string_or("TeamName", "");
    if (const json::Value* teams = plist->find("TeamIdentifier"); teams && teams->is_array() && !teams->items.empty() && teams->items[0].is_string())
        p.team_id = teams->items[0].string;
    if (const json::Value* ent = plist->find("Entitlements"); ent && ent->is_object()) p.app_id = ent->string_or("application-identifier", "");
    if (const json::Value* devices = plist->find("ProvisionedDevices"); devices && devices->is_array()) p.devices = devices->items.size();
    return p;
}

// ---- Devices (devicectl list devices --json-output) ----

struct Device {
    std::string identifier;    // CoreDevice's identifier: what --device takes
    std::string udid;          // hardwareProperties.udid: what xcodebuild's -destination id= takes
    std::string name;          // "Player's iPad"
    std::string model;         // marketingName ("iPad Air (5th generation)"), else productType ("iPad13,16")
    std::string device_type;   // "iPad", "iPhone"
    std::string os_version;    // "18.1"
    std::string pairing;       // connectionProperties.pairingState: "paired", "unpaired", ...
    std::string transport;     // connectionProperties.transportType: "wired", "localNetwork"; empty when not reachable
    std::string tunnel;        // connectionProperties.tunnelState: "connected", "disconnected", "unavailable"
    std::string developer_mode;  // deviceProperties.developerModeStatus: "enabled", "disabled"; empty if not known

    bool paired() const { return pairing == "paired"; }
    // Reachable now, by cable or over the network (assumed: devicectl gives
    // an unreachable device no transport and the tunnel state "unavailable").
    bool reachable() const { return !transport.empty() && tunnel != "unavailable"; }
    // "18.1" -> 18; 0 if unknown.
    int os_major() const {
        int major = 0;
        const auto end = os_version.find_first_not_of("0123456789");
        const std::string_view digits = std::string_view(os_version).substr(0, end);
        const auto [last, error] = std::from_chars(digits.data(), digits.data() + digits.size(), major);
        return !digits.empty() && error == std::errc{} && last == digits.data() + digits.size() ? major : 0;
    }
    // Developer Mode came with iOS 16: before it there is none to turn on.
    bool developer_mode_on() const { return developer_mode == "enabled" || (developer_mode.empty() && os_major() > 0 && os_major() < 16); }
    bool ready() const { return reachable() && paired() && developer_mode_on(); }
    // Older than `oldest` (oldest_ios); a version that isn't known isn't.
    bool too_old(int oldest) const { return os_major() > 0 && os_major() < oldest; }
};

// The oldest iOS the kit's app runs on, from the target its flags name
// ("-target arm64-apple-ios16.0"); 0 if they name none.
inline int oldest_ios(std::string_view cxxflags) {
    constexpr std::string_view kTarget = "-apple-ios";
    const std::size_t at = cxxflags.find(kTarget);
    if (at == std::string_view::npos) return 0;
    Device target;
    target.os_version = std::string(cxxflags.substr(at + kTarget.size(), 8));
    return target.os_major();
}

// The iPhones and iPads (physical, iOS or iPadOS) in devicectl's JSON;
// Apple TVs, watches, Vision Pros and simulators are left out.
inline std::expected<std::vector<Device>, std::string> parse_devices(std::string_view text) {
    const auto doc = json::parse(text);
    if (!doc) return std::unexpected(doc.error());
    const json::Value* info = doc->find("info");
    if (info && info->is_object()) {
        const std::string_view outcome = info->string_or("outcome", "success");
        if (outcome != "success") return std::unexpected("devicectl's outcome: " + std::string(outcome));
    }
    const json::Value* result = doc->find("result");
    const json::Value* devices = result ? result->find("devices") : nullptr;
    if (!devices || !devices->is_array()) return std::unexpected(std::string("devicectl's answer has no result.devices"));
    std::vector<Device> out;
    const json::Value none;
    for (const json::Value& d : devices->items) {
        if (!d.is_object()) continue;
        const json::Value* hw_ptr = d.find("hardwareProperties");
        const json::Value* dev_ptr = d.find("deviceProperties");
        const json::Value* conn_ptr = d.find("connectionProperties");
        const json::Value& hw = hw_ptr ? *hw_ptr : none;
        const json::Value& dev = dev_ptr ? *dev_ptr : none;
        const json::Value& conn = conn_ptr ? *conn_ptr : none;
        const std::string_view platform = hw.string_or("platform", "");
        const std::string_view reality = hw.string_or("reality", "physical");
        if (platform != "iOS" || reality != "physical") continue;
        Device x;
        x.identifier = d.string_or("identifier", "");
        if (x.identifier.empty()) continue;
        x.udid = hw.string_or("udid", "");
        x.name = dev.string_or("name", "");
        x.model = hw.string_or("marketingName", hw.string_or("productType", ""));
        x.device_type = hw.string_or("deviceType", "");
        x.os_version = dev.string_or("osVersionNumber", "");
        x.pairing = conn.string_or("pairingState", "");
        x.transport = conn.string_or("transportType", "");
        x.tunnel = conn.string_or("tunnelState", "");
        x.developer_mode = dev.string_or("developerModeStatus", "");
        if (x.name.empty()) x.name = x.model.empty() ? x.identifier : x.model;
        out.push_back(std::move(x));
    }
    // The ready ones first, then the reachable ones, then the rest; by name.
    const auto rank = [](const Device& d) { return d.ready() ? 0 : d.reachable() ? 1 : 2; };
    std::stable_sort(out.begin(), out.end(), [&](const Device& a, const Device& b) {
        return rank(a) != rank(b) ? rank(a) < rank(b) : a.name < b.name;
    });
    return out;
}

// The device to install on: the first of `wanted` that is listed, else the first (parse_devices' order).
inline std::string choose_device(const std::vector<Device>& devices, const std::vector<std::string>& wanted) {
    for (const std::string& id : wanted)
        if (std::any_of(devices.begin(), devices.end(), [&](const Device& d) { return d.identifier == id; })) return id;
    return devices.empty() ? std::string() : devices[0].identifier;
}

// ---- Files already on the device (devicectl device info files) ----

struct RemoteFile {
    std::string path;          // relative to the folder asked about
    std::uint64_t size = 0;
};

// Assumed format: devicectl's documentation doesn't describe this answer,
// so every object under `result` with a name ("relativePath", "path" or
// "name") and a size ("size" or "fileSize") is taken as a file. Nothing
// found means nothing is known to be there (the disc is copied again).
inline std::vector<RemoteFile> parse_remote_files(std::string_view text) {
    std::vector<RemoteFile> out;
    const auto doc = json::parse(text);
    if (!doc) return out;
    const json::Value* result = doc->find("result");
    if (!result) return out;
    const auto walk = [&](const auto& self, const json::Value& v, int depth) -> void {
        if (depth > 32) return;
        if (v.is_object()) {
            std::string_view name = v.string_or("relativePath", "");
            if (name.empty()) name = v.string_or("path", "");
            if (name.empty()) name = v.string_or("name", "");
            const json::Value* size = v.find("size");
            if (!size || !size->is_number()) size = v.find("fileSize");
            if (!name.empty() && size && size->is_number() && std::isfinite(size->number) && size->number >= 0 &&
                size->number <= 9007199254740991.0 && std::floor(size->number) == size->number) {
                std::string p(name);
                while (p.starts_with("./")) p.erase(0, 2);
                while (p.starts_with('/')) p.erase(0, 1);
                if (p.empty() || p == ".." || p.starts_with("../") || p.ends_with("/..") || p.find("/../") != std::string::npos ||
                    std::ranges::any_of(p, [](unsigned char c) { return c < 32; })) return;
                out.push_back({std::move(p), static_cast<std::uint64_t>(size->number)});
            }
            for (const json::Member& m : v.members) self(self, m.value, depth + 1);
        } else if (v.is_array()) {
            for (const json::Value& item : v.items) self(self, item, depth + 1);
        }
    };
    walk(walk, *result, 0);
    return out;
}

// Whether `name` (a path under Documents) is there with `size` bytes: the
// listing's paths may be relative to Documents or start with "Documents/".
inline bool already_there(const std::vector<RemoteFile>& files, std::string_view name, std::uint64_t size) {
    for (const RemoteFile& f : files) {
        std::string_view p = f.path;
        if (p.starts_with("Documents/")) p.remove_prefix(10);
        if (p == name && f.size == size) return true;
    }
    return false;
}

// ---- Signing identities and teams ----

struct Identity {
    std::string sha1;   // the certificate's SHA-1, 40 hex digits
    std::string name;   // "Apple Development: Jane Doe (A1B2C3D4E5)"
};

// `security find-identity -v -p codesigning`'s lines:
//   "  1) 0123...CDEF \"Apple Development: Jane Doe (A1B2C3D4E5)\""
// Only development identities (Apple Development, or iPhone Developer from
// before 2019) can sign an app for a player's own device.
inline std::vector<Identity> parse_identities(std::string_view text) {
    std::vector<Identity> out;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = trim(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        const std::size_t paren = line.find(") ");
        if (paren == std::string_view::npos || paren == 0) continue;
        bool numbered = true;
        for (std::size_t i = 0; i < paren; ++i) numbered = numbered && line[i] >= '0' && line[i] <= '9';
        if (!numbered) continue;
        line.remove_prefix(paren + 2);
        line = trim(line);
        if (line.size() < 42 || line[40] != ' ') continue;
        const std::string_view hash = line.substr(0, 40);
        if (hash.find_first_not_of("0123456789ABCDEFabcdef") != std::string_view::npos) continue;
        line.remove_prefix(41);
        line = trim(line);
        if (line.size() < 2 || line.front() != '"') continue;
        const std::size_t close = line.find('"', 1);
        if (close == std::string_view::npos || !trim(line.substr(close + 1)).empty()) continue;
        const std::string_view name = line.substr(1, close - 1);
        if (!name.starts_with("Apple Development:") && !name.starts_with("iPhone Developer:")) continue;
        if (std::any_of(out.begin(), out.end(), [&](const Identity& i) { return i.sha1 == hash; })) continue;  // listed twice
        out.push_back({std::string(hash), std::string(name)});
    }
    return out;
}

inline std::vector<std::uint8_t> base64_decode(std::string_view text) {
    std::string compact;
    for (const unsigned char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        compact += char(c);
    }
    if (compact.size() % 4) return {};
    std::vector<std::uint8_t> out;
    const auto digit = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    for (size_t i = 0; i < compact.size(); i += 4) {
        const int a = digit(compact[i]), b = digit(compact[i + 1]);
        const bool pad2 = compact[i + 2] == '=', pad3 = compact[i + 3] == '=';
        const int c = pad2 ? 0 : digit(compact[i + 2]), d = pad3 ? 0 : digit(compact[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) || ((pad2 || pad3) && i + 4 != compact.size())) return {};
        if ((pad2 && (b & 15)) || (pad3 && !pad2 && (c & 3))) return {};
        const uint32_t block = (uint32_t(a) << 18) | (uint32_t(b) << 12) | (uint32_t(c) << 6) | uint32_t(d);
        out.push_back(uint8_t(block >> 16));
        if (!pad2) out.push_back(uint8_t(block >> 8));
        if (!pad3) out.push_back(uint8_t(block));
    }
    return out;
}

// A certificate's subject: its common name, organisational unit and
// organisation. Apple's development certificates put the team's identifier
// in OU and its name in O (the identifier in the common name's brackets is
// the person's, not the team's).
struct Subject {
    std::string common_name, unit, organisation;
};

namespace detail {

struct Der {
    const std::uint8_t* p;
    std::size_t n;
};

// One TLV at `d`: its tag, its contents, and `d` moved past it.
inline bool der_next(Der& d, std::uint8_t& tag, Der& contents) {
    if (d.n < 2) return false;
    tag = d.p[0];
    std::size_t len = d.p[1];
    std::size_t head = 2;
    if (len & 0x80) {
        const std::size_t bytes = len & 0x7F;
        if (bytes == 0 || bytes > 4 || d.n < 2 + bytes) return false;
        if (d.p[2] == 0) return false;  // DER lengths use the shortest encoding
        len = 0;
        for (std::size_t i = 0; i < bytes; ++i) len = len << 8 | d.p[2 + i];
        if (len < 128) return false;
        head += bytes;
    }
    if (d.n - head < len) return false;
    contents = {d.p + head, len};
    d.p += head + len;
    d.n -= head + len;
    return true;
}

}  // namespace detail

// From a certificate's DER bytes (X.509: the TBSCertificate's sixth field,
// after the optional version).
inline std::optional<Subject> certificate_subject(const std::vector<std::uint8_t>& der) {
    using detail::Der;
    Der all{der.data(), der.size()}, cert{}, tbs{}, field{};
    std::uint8_t tag = 0;
    if (!detail::der_next(all, tag, cert) || tag != 0x30 || all.n != 0) return std::nullopt;
    if (!detail::der_next(cert, tag, tbs) || tag != 0x30) return std::nullopt;
    // [0] version (optional), serial, signature, issuer, validity, subject.
    Der rest = tbs;
    if (!detail::der_next(rest, tag, field)) return std::nullopt;
    if (tag != 0xA0) rest = tbs;  // no version: the serial came first
    for (int i = 0; i < 4; ++i)
        if (!detail::der_next(rest, tag, field)) return std::nullopt;
    Der name{};
    if (!detail::der_next(rest, tag, name) || tag != 0x30) return std::nullopt;
    Subject s;
    while (name.n) {
        Der set{};
        if (!detail::der_next(name, tag, set)) return std::nullopt;
        if (tag != 0x31) return std::nullopt;
        while (set.n) {
            Der atv{};
            if (!detail::der_next(set, tag, atv)) return std::nullopt;
            Der oid{}, value{};
            std::uint8_t oid_tag = 0, value_tag = 0;
            if (tag != 0x30 || !detail::der_next(atv, oid_tag, oid) || oid_tag != 0x06 || !detail::der_next(atv, value_tag, value) || atv.n != 0)
                return std::nullopt;
            if (oid.n != 3 || oid.p[0] != 0x55 || oid.p[1] != 0x04) continue;  // 2.5.4.x
            if (value_tag != 0x0C && value_tag != 0x13 && value_tag != 0x14 && value_tag != 0x16 && value_tag != 0x1E) return std::nullopt;
            std::string text;
            if (value_tag == 0x1E) {  // BMPString is UCS-2 big-endian, not UTF-8
                if (value.n % 2) return std::nullopt;
                for (size_t i = 0; i < value.n; i += 2) {
                    const uint32_t cp = (uint32_t(value.p[i]) << 8) | value.p[i + 1];
                    if (cp >= 0xD800 && cp <= 0xDFFF) return std::nullopt;
                    if (cp < 0x80) text += char(cp);
                    else if (cp < 0x800) { text += char(0xC0 | (cp >> 6)); text += char(0x80 | (cp & 63)); }
                    else { text += char(0xE0 | (cp >> 12)); text += char(0x80 | ((cp >> 6) & 63)); text += char(0x80 | (cp & 63)); }
                }
            } else text.assign(reinterpret_cast<const char*>(value.p), value.n);
            if (oid.p[2] == 3) s.common_name = text;
            else if (oid.p[2] == 11) s.unit = text;
            else if (oid.p[2] == 10) s.organisation = text;
        }
    }
    return s;
}

// Every certificate in PEM text (`security find-certificate -a -p`), by subject.
inline std::vector<Subject> pem_subjects(std::string_view pem) {
    std::vector<Subject> out;
    constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----", kEnd = "-----END CERTIFICATE-----";
    for (std::size_t at = pem.find(kBegin); at != std::string_view::npos; at = pem.find(kBegin, at)) {
        const std::size_t body = at + kBegin.size();
        const std::size_t end = pem.find(kEnd, body);
        if (end == std::string_view::npos) break;
        if (const auto s = certificate_subject(base64_decode(pem.substr(body, end - body)))) out.push_back(*s);
        at = end + kEnd.size();
    }
    return out;
}

struct Team {
    std::string id;     // "ABCDE12345": DEVELOPMENT_TEAM
    std::string name;   // "Jane Doe (Personal Team)", "Example Ltd"
    bool free = false;  // a personal team without a paid membership: apps last 7 days
    bool known_free = false;  // whether `free` was said (Xcode's settings) or only guessed
    bool has_certificate = false;  // a development identity for it is in the keychain
    // Free as far as can be told: what Xcode's settings say, else Xcode's own
    // name for a free Apple ID's team, "<name> (Personal Team)".
    bool likely_free() const { return known_free ? free : name.ends_with("(Personal Team)"); }
};

inline void add_team(std::vector<Team>& teams, Team t) {
    for (Team& have : teams) {
        if (have.id != t.id) continue;
        if (have.name.empty()) have.name = t.name;
        if (t.known_free && !have.known_free) {
            have.free = t.free;
            have.known_free = true;
        }
        have.has_certificate = have.has_certificate || t.has_certificate;
        return;
    }
    teams.push_back(std::move(t));
}

// The team to sign with: the first of `wanted` that is listed, else the only one there is.
inline std::string choose_team(const std::vector<Team>& teams, const std::vector<std::string>& wanted) {
    for (const std::string& id : wanted)
        if (std::any_of(teams.begin(), teams.end(), [&](const Team& t) { return t.id == id; })) return id;
    return teams.size() == 1 ? teams[0].id : std::string();
}

// Teams from Xcode's settings (`defaults export com.apple.dt.Xcode`, as XML).
// Assumed format: Xcode keeps its accounts' teams under
// IDEProvisioningTeams (older) or IDEProvisioningTeamByIdentifier (newer) as
// dictionaries with teamID, teamName and isFreeProvisioningTeam; any such
// dictionary anywhere in the settings is taken.
inline std::vector<Team> xcode_teams(std::string_view xml) {
    std::vector<Team> out;
    const auto plist = parse_plist(xml);
    if (!plist) return out;
    const auto walk = [&](const auto& self, const json::Value& v, int depth) -> void {
        if (depth > 32) return;
        if (v.is_object()) {
            const std::string_view id = v.string_or("teamID", "");
            if (!id.empty()) {
                Team t;
                t.id = std::string(id);
                t.name = std::string(v.string_or("teamName", ""));
                if (const json::Value* f = v.find("isFreeProvisioningTeam"); f && (f->is_bool() || f->is_number())) {
                    t.free = f->is_bool() ? f->boolean : f->number != 0;
                    t.known_free = true;
                }
                add_team(out, std::move(t));
            }
            for (const json::Member& m : v.members) self(self, m.value, depth + 1);
        } else if (v.is_array()) {
            for (const json::Value& item : v.items) self(self, item, depth + 1);
        }
    };
    walk(walk, *plist, 0);
    return out;
}

// Teams from the keychain: each development identity's certificate's OU.
inline std::vector<Team> identity_teams(const std::vector<Identity>& identities, const std::vector<Subject>& certificates) {
    std::vector<Team> out;
    for (const Identity& id : identities) {
        for (const Subject& s : certificates) {
            if (s.common_name != id.name || s.unit.empty()) continue;
            Team t;
            t.id = s.unit;
            t.name = s.organisation;
            t.has_certificate = true;
            add_team(out, std::move(t));
        }
    }
    return out;
}

// ---- Entitlements ----

// The entitlements an app asks for: the keys of a .entitlements file's
// dictionary (an XML property list), in its order. Nothing if it isn't one.
inline std::vector<std::string> entitlement_keys(std::string_view xml) {
    std::vector<std::string> out;
    const auto plist = parse_plist(xml);
    if (!plist || !plist->is_object()) return out;
    for (const json::Member& m : plist->members)
        if (!m.key.empty()) out.push_back(m.key);
    return out;
}

// What Apple calls an entitlement in Xcode's capabilities, for a player
// ("Extended Virtual Addressing"); the key itself for one not known here.
inline std::string entitlement_name(std::string_view key) {
    if (key == "com.apple.developer.kernel.extended-virtual-addressing") return "Extended Virtual Addressing";
    if (key == "com.apple.developer.kernel.increased-memory-limit") return "Increased Memory Limit";
    if (key == "com.apple.developer.kernel.increased-debugging-memory-limit") return "Increased Debugging Memory Limit";
    return std::string(key);
}

// "Extended Virtual Addressing and Increased Memory Limit".
inline std::string entitlement_names(const std::vector<std::string>& keys) {
    std::string s;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (i) s += i + 1 == keys.size() ? " and " : ", ";
        s += entitlement_name(keys[i]);
    }
    return s;
}

// Whether every one of them is about memory (the address space or the
// memory limit): then the game may only get less memory without them.
inline bool entitlements_about_memory(const std::vector<std::string>& keys) {
    return !keys.empty() && std::all_of(keys.begin(), keys.end(), [](const std::string& k) { return k == "com.apple.developer.kernel.extended-virtual-addressing" ||
            k == "com.apple.developer.kernel.increased-memory-limit" || k == "com.apple.developer.kernel.increased-debugging-memory-limit"; });
}

// Whether xcodebuild's output says signing failed on an entitlement the app
// asks for (`keys`). Assumed format: Xcode's error lines aren't documented;
// what it is known to print is a line with "error" that names the
// entitlement ("Provisioning profile ... doesn't include the
// com.apple.developer.kernel.extended-virtual-addressing entitlement.") or
// says a team doesn't support a capability ("Personal development teams ...
// do not support the Extended Virtual Addressing capability."). A line that
// only names the .entitlements file (a build step) doesn't count.
inline bool entitlement_refused(std::string_view text, const std::vector<std::string>& keys) {
    const auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& c : out) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        return out;
    };
    std::vector<std::string> names;
    for (const std::string& k : keys) {
        names.push_back(lower(k));
        names.push_back(lower(entitlement_name(k)));
    }
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        const std::string line = lower(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (line.find("error") == std::string::npos) continue;
        const auto has = [&](std::string_view what) { return line.find(what) != std::string::npos; };
        const bool refusal = has("support") || has("include") || has("allow") || has("permit") || has("personal");
        if (!refusal) continue;
        if (std::any_of(names.begin(), names.end(), [&](const std::string& n) { return !n.empty() && has(n); })) return true;
    }
    return false;
}

// ---- Plain messages for what xcodebuild and devicectl say ----

constexpr const char* kDiskFull = "No space left on device";  // the system's words for it (ENOSPC), of the Mac's disk too
constexpr const char* kMacFull = "This Mac's disk is full. Free some space, then try again: what is compiled is kept.";

constexpr const char* kAppLimit =
    "Apple's limit for free Apple IDs has been reached (a few apps per device, and 10 new app identifiers a week). Delete another app you "
    "installed from Xcode from the iPad, or wait a few days, then try again.";

// The app's identifier belongs to another team: Apple gives each to one only, the first that signs with it.
inline bool identifier_taken(std::string_view text) { return says(text, "cannot be registered to your development team"); }

inline std::string build_failure(std::string_view text, const std::string& team, const std::string& device) {
    if (says(text, kDiskFull)) return kMacFull;
    // Asked for by name: gone since the checks (the first build compiles for many minutes), or of an
    // iOS this Xcode hasn't the platform for.
    if (says(text, "Unable to find a destination") || says(text, "Timed out waiting for all destinations")) {
        if (says(text, "is not installed"))
            return "Xcode hasn't the iOS platform it needs for " + device + ". Open Xcode, install it in Settings > Components, then try again.";
        return "Xcode can't reach " + device + ". Plug it into this Mac, unlock it and keep it unlocked, then try again: what is compiled is kept.";
    }
    if (says(text, "maximum App ID limit") || says(text, "maximum number of apps"))
        return kAppLimit;
    if (says(text, "has no devices") || says(text, "register the device") || says(text, "device registration"))
        return "Xcode couldn't register the iPad with your team. Keep it plugged in and unlocked, then try again.";
    // The developer programme's own agreement, renewed now and then: not Xcode's, and not agreed to in Xcode.
    if (says(text, "Program License Agreement"))
        return "Apple has a new Program License Agreement for team " + team + ". Its owner signs in at developer.apple.com/account and agrees to "
               "it; then try again.";
    if (says(text, "No Account for Team") || says(text, "No signing certificate") || says(text, "requires a development team") ||
        says(text, "not signed in") || says(text, "session has expired"))
        return "Xcode couldn't sign with team " + team + ". Open Xcode > Settings > Accounts, check that your Apple ID is there and "
               "signed in (sign in again if it asks), then try again.";
    if (says(text, "Xcode license") || says(text, "Xcode/iOS license") || says(text, "xcodebuild -license"))
        return "Xcode's licence hasn't been agreed to yet. Open Xcode once and agree to it, then try again.";
    // codesign wasn't let at the key (Apple's "Resolving errSecInternalComponent errors during code signing").
    if (says(text, "errSecInternalComponent"))
        return "macOS didn't let Xcode use your signing key. Try again, and when macOS asks for your keychain's password, enter your Mac's "
               "password and click Always Allow.";
    return "Building the iPad app failed. Try again; if it fails again, send build.log with a problem report.";
}

inline std::string install_failure(std::string_view text, const std::string& device) {
    if (says(text, "maximum number of apps")) return kAppLimit;
    if (says(text, "Developer Mode"))
        return "Developer Mode is off on " + device + ": Settings > Privacy & Security > Developer Mode, then try again.";
    if (says(text, "locked")) return "Unlock " + device + " and keep it unlocked while the game installs, then try again.";
    if (says(text, "not paired") || says(text, "pairing") || says(text, "trust"))
        return "Unlock " + device + " and tap Trust when it asks whether to trust this computer, then try again.";
    if (says(text, "not enough space") || says(text, "insufficient") || says(text, "storage") || says(text, kDiskFull))
        return device + " hasn't enough free space for the game and its data. Free some, then try again.";
    if (says(text, "unavailable") || says(text, "not connected") || says(text, "disconnected"))
        return device + " isn't connected any more. Plug it in, unlock it, then try again.";
    return "Installing on " + device + " failed. Unplug it, plug it in again and unlock it, then try again.";
}

// ---- What is remembered ----

// The bundle identifier made once per player and game: Apple's rules allow
// letters, digits, '-' and '.'.
inline std::string make_bundle_id(std::string_view game, std::uint32_t salt) {
    std::string clean;
    for (const char c : game)
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-') clean += c;
    if (clean.empty()) clean = "game";
    constexpr size_t overhead = std::string_view("io.github.qilinrecomp.").size() + 10;
    if (clean.size() > 155 - overhead) clean.resize(155 - overhead);
    char hex[9];
    std::snprintf(hex, sizeof hex, "%08x", static_cast<unsigned>(salt));
    return "io.github.qilinrecomp." + clean + ".r" + hex;
}

inline bool valid_bundle_id(std::string_view id) {
    if (id.empty() || id.size() > 155 || id.front() == '.' || id.back() == '.' || id.find("..") != std::string_view::npos) return false;
    for (const char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) return false;
    return id.find('.') != std::string_view::npos;
}

// The last install: when, with which team, on which device, until when
// (ios-install.txt in the data folder: name=value lines).
struct Install {
    std::int64_t installed = 0;  // seconds since 1970
    std::int64_t expires = 0;    // the profile's ExpirationDate; 0 if unknown
    bool short_lived = false;    // a 7-day (free team's) profile
    std::string team;
    std::string device;          // devicectl's identifier
    std::string device_name;
    std::string bundle_id;
    std::string app;             // the built .app (for Reinstall)
    std::string disc;            // the source whose files were copied
    std::string transfer_fingerprint;
    std::string extra_fingerprint;  // and of the files copied beside it (game.txt's ios_extra), which change on their own
    std::string without;         // the entitlements the app asked for and was built without (entitlement_names), or empty
};

inline bool same_transfer_target(const Install& before, std::string_view device, std::string_view bundle, std::string_view disc) {
    return !disc.empty() && before.device == device && before.bundle_id == bundle && before.disc == disc;
}

inline bool matches_transfer(const Install& before, std::string_view fingerprint) {
    return !fingerprint.empty() && before.transfer_fingerprint == fingerprint;
}

// The record of an install just made over `before`: the app opens until its new date whatever comes of
// the copy after it, and what the same app on the same device had in Documents stays there.
inline Install installed_over(Install now, const std::optional<Install>& before) {
    if (before && before->device == now.device && before->bundle_id == now.bundle_id) {
        now.disc = before->disc;
        now.transfer_fingerprint = before->transfer_fingerprint;
        now.extra_fingerprint = before->extra_fingerprint;
    }
    return now;
}

// Whether something of `source` (a file or folder copied before, not here any more) is in Documents:
// deleting the app from the device deletes that too.
inline bool copy_still_there(const std::vector<RemoteFile>& files, std::string_view source) {
    while (source.ends_with('/')) source.remove_suffix(1);
    const std::string_view name = source.substr(source.rfind('/') + 1);
    return !name.empty() && std::ranges::any_of(files, [&](const RemoteFile& file) {
        std::string_view path = file.path;
        if (path.starts_with("Documents/")) path.remove_prefix(10);
        return path == name || (path.starts_with(name) && path.substr(name.size()).starts_with('/'));
    });
}

inline std::string format_install(const Install& i) {
    return "installed=" + std::to_string(i.installed) + "\nexpires=" + std::to_string(i.expires) + "\nshort_lived=" + (i.short_lived ? "1" : "0") +
           "\nteam=" + i.team + "\ndevice=" + i.device + "\ndevice_name=" + i.device_name + "\nbundle_id=" + i.bundle_id + "\napp=" + i.app +
           "\ndisc=" + i.disc + "\ntransfer_fingerprint=" + i.transfer_fingerprint + "\nextra_fingerprint=" + i.extra_fingerprint + "\nwithout=" + i.without + "\n";
}

inline std::optional<Install> parse_install(std::string_view text) {
    const auto v = parse_settings(text);
    const auto get = [&](std::string_view key) {
        const auto it = v.find(key);
        return it == v.end() ? std::string() : it->second;
    };
    const auto number = [&](std::string_view key) -> std::optional<std::int64_t> {
        const std::string s = get(key);
        if (s.empty()) return 0;
        std::int64_t n = 0;
        const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
        if (error != std::errc{} || end != s.data() + s.size() || n < 0) return std::nullopt;
        return n;
    };
    Install i;
    const auto installed = number("installed"), expires = number("expires");
    if (!installed || !*installed || !expires) return std::nullopt;
    i.installed = *installed;
    i.expires = *expires;
    i.short_lived = get("short_lived") == "1";
    i.team = get("team");
    i.device = get("device");
    i.device_name = get("device_name");
    i.bundle_id = get("bundle_id");
    i.app = get("app");
    i.disc = get("disc");
    i.transfer_fingerprint = get("transfer_fingerprint");
    i.extra_fingerprint = get("extra_fingerprint");
    i.without = get("without");
    return i;
}

}  // namespace qilin::launcher::ios
