// Release versions and GitHub's releases list, for the launcher's Update
// button. Portable (no platform headers), tested by launcher_test.cpp.
#pragma once

#include <charconv>
#include <compare>
#include <algorithm>
#include <cmath>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "json.hpp"

namespace qilin::launcher {

// X.Y.Z, as a game's tag (`toycommander-v0.13.0`) and kit\VERSION have it.
// An untagged build's VERSION is `git describe`'s: X.Y.Z-N-gHASH, N commits
// after X.Y.Z (`ahead`), so newer than X.Y.Z and older than anything after.
struct Version {
    unsigned major = 0, minor = 0, patch = 0;
    unsigned ahead = 0;
    auto operator<=>(const Version&) const = default;
};

namespace detail {
inline bool read_number(std::string_view& s, unsigned& out) {
    if (s.empty() || (s.size() > 1 && s[0] == '0' && s[1] >= '0' && s[1] <= '9')) return false;
    const char* end = s.data() + s.size();
    const auto [p, ec] = std::from_chars(s.data(), end, out);
    if (ec != std::errc{} || p == s.data()) return false;
    s.remove_prefix(static_cast<std::size_t>(p - s.data()));
    return true;
}
}  // namespace detail

// "0.13.0", "v0.13.0", "0.13.0-5-gabc1234" (with exact = false). Anything
// else (a bare commit hash, a missing part, trailing text) is no version.
inline std::optional<Version> parse_version(std::string_view s, bool exact = false) {
    if (!exact) {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.remove_suffix(1);
        if (s.starts_with('v')) s.remove_prefix(1);
    }
    Version v;
    if (!detail::read_number(s, v.major) || !s.starts_with('.')) return std::nullopt;
    s.remove_prefix(1);
    if (!detail::read_number(s, v.minor) || !s.starts_with('.')) return std::nullopt;
    s.remove_prefix(1);
    if (!detail::read_number(s, v.patch)) return std::nullopt;
    if (s.empty()) return v;
    if (exact || !s.starts_with('-')) return std::nullopt;
    s.remove_prefix(1);
    if (!detail::read_number(s, v.ahead) || !s.starts_with("-g") || s.size() < 3) return std::nullopt;
    s.remove_prefix(2);
    if (!std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }))
        return std::nullopt;
    return v;
}

// game.txt's `repo` as GitHub names repositories, `owner/name` (letters,
// digits, '-', '_' and '.'; never "." or ".."): it goes into the releases
// list's address as it is, so a space, a '?' or a third part is refused.
inline bool github_repo(std::string_view repo) {
    const std::size_t slash = repo.find('/');
    if (slash == std::string_view::npos) return false;
    const std::string_view owner = repo.substr(0, slash), name = repo.substr(slash + 1);
    const auto part = [](std::string_view s) {
        return !s.empty() && s != "." && s != ".." && std::ranges::all_of(s, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        });
    };
    return part(owner) && part(name);
}

inline std::string to_string(const Version& v) {
    std::string s = std::to_string(v.major) + '.' + std::to_string(v.minor) + '.' + std::to_string(v.patch);
    if (v.ahead) s += " (+" + std::to_string(v.ahead) + ")";
    return s;
}

// The newest published release of one game in GitHub's releases list (the
// JSON array https://api.github.com/repos/<owner>/<repo>/releases returns):
// tags `<game>-vX.Y.Z`, neither drafts nor pre-releases, with the download
// `<package>-X.Y.Z-<suffix>` attached (windows-x64.zip, linux-x86_64.tar.gz,
// linux-arm64.tar.gz, macos.dmg: platform.hpp's release_asset_suffix).
struct Release {
    Version version;
    std::string tag;
    std::string asset_name;
    std::string asset_url;  // browser_download_url
    double asset_size = 0;  // bytes, as GitHub gives it
    // The download's SHA-256 (64 lowercase hex digits) from GitHub's `digest`
    // ("sha256:<hex>", which GitHub computes for each uploaded asset); empty
    // when GitHub gave none. It catches a corrupt or swapped download; a
    // signature would also catch a release published by someone else.
    std::string asset_sha256;
    std::string notes;  // what the release's page says is new, as plain text (plain_notes)
};

// Release notes as plain text to read in the window: no carriage returns or
// control characters, Markdown's heading marks and bold gone, bullets kept,
// cut at a line within `most` bytes.
inline std::string plain_notes(std::string_view markdown, std::size_t most = 8192) {
    std::string out;
    while (!markdown.empty()) {
        const std::size_t end = std::min(markdown.find('\n'), markdown.size());
        std::string_view line = markdown.substr(0, end);
        markdown.remove_prefix(std::min(end + 1, markdown.size()));
        if (const std::size_t marks = line.find_first_not_of('#'); marks != 0 && marks != std::string_view::npos && line[marks] == ' ')
            line.remove_prefix(marks + 1);  // "## Fixed"
        std::string plain;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line.substr(i).starts_with("**")) ++i;
            else if (static_cast<unsigned char>(line[i]) >= 32 && line[i] != 127) plain += line[i];
            else if (line[i] == '\t') plain += ' ';
        }
        if (const std::size_t text = plain.find_first_not_of(' '); text == std::string::npos) plain.clear();
        else if (plain.compare(text, 2, "* ") == 0) plain[text] = '-';
        if (out.size() + plain.size() + 1 > most) return out + "...\n";
        if (plain.empty() && (out.empty() || out.ends_with("\n\n"))) continue;  // no run of empty lines
        out += plain + "\n";
    }
    while (out.ends_with('\n')) out.pop_back();
    return out;
}

// `tag_prefix` and `asset_prefix` are game.txt's release_tag_prefix
// (`<game>-v` by default) and release_asset_prefix (`<package>-`).
// `accept`: only versions it says yes to (the ones before this one, to go
// back; this one, to repair it).
inline std::expected<std::optional<Release>, std::string> newest_release(std::string_view releases_json, std::string_view tag_prefix,
                                                                         std::string_view asset_prefix,
                                                                         std::string_view suffix = "windows-x64.zip",
                                                                         size_t* release_count = nullptr,
                                                                         const std::function<bool(const Version&)>& accept = {}) {
    auto doc = json::parse(releases_json);
    if (!doc) return std::unexpected(doc.error());
    if (!doc->is_array()) return std::unexpected(std::string("GitHub's answer isn't a list of releases"));
    if (release_count) *release_count = doc->items.size();
    const std::string prefix(tag_prefix);
    const std::string package(asset_prefix);
    std::optional<Release> best;
    for (const json::Value& r : doc->items) {
        if (!r.is_object() || r.bool_or("draft", true) || r.bool_or("prerelease", true)) continue;
        const std::string_view tag = r.string_or("tag_name", "");
        if (!tag.starts_with(prefix)) continue;
        const auto v = parse_version(tag.substr(prefix.size()), true);
        if (!v || (best && *v <= best->version) || (accept && !accept(*v))) continue;
        const std::string want = package + std::string(tag.substr(prefix.size())) + "-" + std::string(suffix);
        const json::Value* assets = r.find("assets");
        if (!assets || !assets->is_array()) continue;
        for (const json::Value& a : assets->items) {
            if (a.string_or("name", "") != want) continue;
            if (const auto* state = a.find("state"); state && (!state->is_string() || state->string != "uploaded")) continue;
            const std::string_view url = a.string_or("browser_download_url", "");
            if (!url.starts_with("https://")) continue;
            if (url.size() <= 8 || url[8] == '/' || url[8] == '?' || url[8] == '#') continue;
            if (std::ranges::any_of(url, [](unsigned char c) { return c <= 32 || c == 127; })) continue;
            Release found;
            found.version = *v;
            found.tag = std::string(tag);
            found.asset_name = want;
            found.asset_url = std::string(url);
            if (const json::Value* size = a.find("size")) {
                if (!size->is_number() || size->number <= 0 || size->number > 9007199254740991.0 || std::floor(size->number) != size->number) continue;
                found.asset_size = size->number;
            }
            // A digest that is there but isn't a SHA-256 skips the asset, as a bad size does:
            // an update the launcher can't check is never taken for one it checked.
            if (const json::Value* digest = a.find("digest"); digest && !digest->is_null()) {
                if (!digest->is_string()) continue;
                const std::string_view text = digest->string;
                if (!text.starts_with("sha256:") || text.size() != 7 + 64) continue;
                std::string hex;
                for (const char c : text.substr(7)) {
                    if (c >= '0' && c <= '9') hex += c;
                    else if (c >= 'a' && c <= 'f') hex += c;
                    else if (c >= 'A' && c <= 'F') hex += static_cast<char>(c - 'A' + 'a');
                    else break;
                }
                if (hex.size() != 64) continue;
                found.asset_sha256 = std::move(hex);
            }
            found.notes = plain_notes(r.string_or("body", ""));
            best = std::move(found);
            break;
        }
    }
    return best;
}

}  // namespace qilin::launcher
