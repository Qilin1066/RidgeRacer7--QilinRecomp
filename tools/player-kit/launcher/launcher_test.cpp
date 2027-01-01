// The launcher's portable parts: its JSON reader, version comparison, the
// releases list, the kit's text files and what "Play on iPad" reads from
// Apple's tools (ios_text.hpp). No network, no game data.
//
//   qilin_launcher_test json | version | kit | ios | words
//   qilin_launcher_test sheet <disc_sheet_vectors.txt>   the shared track sheet cases
#include <algorithm>
#include <array>
#include <cmath>
#include <clocale>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "desktop_text.hpp"
#include "disc_choice.hpp"
#include "download_tries.hpp"
#include "disc_sheet.hpp"
#include "hash.hpp"
#include "ios_text.hpp"
#include "json.hpp"
#include "kit_text.hpp"
#include "launcher_text.hpp"
#include "read_aloud.hpp"
#include "version.hpp"

using namespace qilin::launcher;

namespace {

int failures = 0;

void check(bool ok, const char* what, int line) {
    if (ok) return;
    std::printf("%s:%d: CHECK failed: %s\n", __FILE__, line, what);
    ++failures;
}
#define CHECK(x) check((x), #x, __LINE__)

// A .cue's FILE line made a whole sheet: one data track in that file.
std::string one_track(std::string_view file_line) {
    return std::string(file_line) + "  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n";
}

#include "cross_repo_regressions.inc"

void test_json() {
    CHECK(!json::parse(R"({"ok":true,"ok":false})"));
    CHECK(!json::parse(R"({"ok":true,"\u006fk":false})"));
    CHECK(!json::parse("1e9999"));
    CHECK(!json::parse("-1e9999"));
    for (const std::string& invalid : {std::string("\xC0\xAF"), std::string("\xED\xA0\x80"), std::string("\xF4\x90\x80\x80"),
                                     std::string("\x80"), std::string("\xE2\x82"), std::string("\xE2\x41\xAC")})
        CHECK(!json::parse('"' + invalid + '"'));
    CHECK(json::parse("\"\xE2\x82\xAC\xF0\x9F\x98\x80\"").has_value());
    const std::string locale = std::setlocale(LC_NUMERIC, nullptr);
    for (const char* name : {"de_DE.UTF-8", "German_Germany.1252", "fr_FR.UTF-8"}) {
        if (!std::setlocale(LC_NUMERIC, name)) continue;
        const auto decimal = json::parse("1.25");
        CHECK(decimal && decimal->number == 1.25);
    }
    std::setlocale(LC_NUMERIC, locale.c_str());
    {
        const auto v = json::parse(R"( {"a": 1, "b": [true, false, null], "c": {"d": "e"}, "n": -12.5e1, "z": 0} )");
        CHECK(v.has_value());
        CHECK(v->is_object());
        CHECK(v->find("a") && v->find("a")->number == 1);
        const json::Value* b = v->find("b");
        CHECK(b && b->is_array() && b->items.size() == 3);
        CHECK(b && b->items[0].is_bool() && b->items[0].boolean);
        CHECK(b && b->items[1].is_bool() && !b->items[1].boolean);
        CHECK(b && b->items[2].is_null());
        CHECK(v->find("c") && v->find("c")->string_or("d", "") == "e");
        CHECK(v->find("n") && std::fabs(v->find("n")->number + 125.0) < 1e-9);
        CHECK(v->find("z") && v->find("z")->number == 0);
        CHECK(!v->find("missing"));
        CHECK(v->string_or("missing", "fallback") == "fallback");
        CHECK(v->bool_or("a", true));  // a number isn't a bool: the fallback
    }
    {
        // Escapes: the simple ones, \u in each UTF-8 length, a surrogate pair.
        const auto v = json::parse(R"(["\"\\\/\b\f\n\r\t", "\u0041\u00e9\u4fdd\ud83d\ude00"])");
        CHECK(v.has_value() && v->items.size() == 2);
        CHECK(v && v->items[0].string == "\"\\/\b\f\n\r\t");
        CHECK(v && v->items[1].string == "A\xC3\xA9\xE4\xBF\x9D\xF0\x9F\x98\x80");
    }
    CHECK(json::parse("[]").has_value() && json::parse("[]")->items.empty());
    CHECK(json::parse("{}").has_value() && json::parse("{}")->members.empty());
    CHECK(json::parse("  \"text\"  ").has_value());
    // Malformed: each one an error, never a guess.
    for (const char* bad : {"", "[", "[1,]", "{\"a\" 1}", "{\"a\":1,}", "[1 2]", "tru", "nul", "\"open", "\"\\x\"", "\"\\u12\"",
                            "\"\\ud800\"", "\"\\udc00\"", "01", "1.", "-", "1e", "[1] [2]", "{1:2}", "\"tab\there\""}) {
        const auto v = json::parse(bad);
        if (v) std::printf("accepted: %s\n", bad);
        CHECK(!v.has_value());
    }
    // Nesting has a limit, so a hostile answer can't exhaust the stack.
    CHECK(!json::parse(std::string(100000, '[')).has_value());
    CHECK(json::parse(std::string(50, '[') + std::string(50, ']')).has_value());
    const auto err = json::parse("[1, x]");
    CHECK(!err && err.error().find("byte 4") != std::string::npos);
}

constexpr const char* release_asset_test_suffix = "windows-x64.zip";

void test_version() {
    for (const char* text : {"01.2.3", "1.02.3", "1.2.03", "1.2.3-2-gnothex", "1.2.3-2-gabc!", "1.2.3-2-gabc-tail"})
        CHECK(!parse_version(text));
    CHECK(parse_version("1.2.3-2-gABC123").has_value());
    const auto asset = [](std::string_view url, std::string_view size) {
        return std::string(R"([{"tag_name":"v1.2.3","draft":false,"prerelease":false,"assets":[{"name":"Kit-1.2.3-windows-x64.zip","browser_download_url":")") +
            std::string(url) + R"(","size":)" + std::string(size) + "}]}]";
    };
    for (const char* url : {"https://", "https:///file", "https://?x", "https://example.invalid/space here", "https://example.invalid/\\nfile"}) {
        const auto answer = newest_release(asset(url, "1"), "v", "Kit-");
        CHECK(answer && !*answer);
    }
    for (const char* size : {"-1", "1.5", "9007199254740992", "\"1\""}) {
        const auto answer = newest_release(asset("https://example.invalid/file", size), "v", "Kit-");
        CHECK(answer && !*answer);
    }
    for (const char* state : {"\"starter\"", "null", "\"uploaded\""}) {
        auto body = asset("https://example.invalid/file", "1");
        body.insert(body.size() - 4, std::string(",\"state\":") + state);
        const auto answer = newest_release(body, "v", "Kit-");
        CHECK(answer && answer->has_value() == (std::string_view(state) == "\"uploaded\""));
    }
    const auto empty = newest_release(asset("https://example.invalid/file", "0"), "v", "Kit-");
    CHECK(empty && !*empty);
    // GitHub's checksum of the asset: kept (lower case) when it is a SHA-256, the asset
    // skipped when it is there but isn't one, nothing when GitHub gave none.
    {
        const std::string hex(64, 'a');
        const auto with_digest = [](std::string_view digest) {
            return std::string(R"([{"tag_name":"v1.2.3","draft":false,"prerelease":false,"assets":[{"name":"Kit-1.2.3-windows-x64.zip",)") +
                R"("browser_download_url":"https://example.invalid/file","size":1,"digest":)" + std::string(digest) + "}]}]";
        };
        const auto found = newest_release(with_digest("\"sha256:" + std::string(64, 'A') + "\""), "v", "Kit-");
        CHECK(found && *found && (*found)->asset_sha256 == hex);
        const auto none = newest_release(with_digest("null"), "v", "Kit-");
        CHECK(none && *none && (*none)->asset_sha256.empty());
        const auto absent = newest_release(asset("https://example.invalid/file", "1"), "v", "Kit-");
        CHECK(absent && *absent && (*absent)->asset_sha256.empty());
        for (const std::string& bad : {"\"md5:" + hex + "\"", "\"sha256:" + hex.substr(1) + "\"", "\"sha256:" + hex.substr(1) + "g\"", std::string("1")}) {
            const auto skipped = newest_release(with_digest(bad), "v", "Kit-");
            CHECK(skipped && !*skipped);
        }
    }
    const auto v = parse_version("0.13.0");
    CHECK(v && v->major == 0 && v->minor == 13 && v->patch == 0 && v->ahead == 0);
    CHECK(parse_version("v1.2.3") && parse_version("v1.2.3")->major == 1);
    CHECK(parse_version("0.13.0\r\n").has_value());  // as kit\VERSION is written
    const auto ahead = parse_version("0.13.0-5-gabc1234");
    CHECK(ahead && ahead->ahead == 5);
    CHECK(!parse_version("0.13.0-5-gabc1234", true));  // a tag is exact
    for (const char* bad : {"", "1", "1.2", "1.2.", "a.b.c", "1.2.3x", "1.2.3-", "1.2.3-5", "1.2.3-5-x", "abc1234", "-1.2.3"}) {
        if (parse_version(bad)) std::printf("accepted: %s\n", bad);
        CHECK(!parse_version(bad));
    }
    // Compared part by part, as numbers (0.10.0 is after 0.9.0).
    CHECK(*parse_version("0.10.0") > *parse_version("0.9.0"));
    CHECK(*parse_version("1.0.0") > *parse_version("0.99.99"));
    CHECK(*parse_version("0.13.1") > *parse_version("0.13.0"));
    CHECK(*parse_version("0.13.0") == *parse_version("v0.13.0"));
    // An untagged build after 0.13.0 is newer than it, older than 0.13.1.
    CHECK(*parse_version("0.13.0-2-gdeadbee") > *parse_version("0.13.0"));
    CHECK(*parse_version("0.13.0-2-gdeadbee") < *parse_version("0.13.1"));
    CHECK(to_string(*parse_version("1.20.3")) == "1.20.3");

    // The releases list: this game's tags only, no drafts or pre-releases,
    // the newest by version (not by order), with its download attached.
    const char* releases = R"([
      {"tag_name": "toyracer-v0.9.0", "draft": false, "prerelease": false,
       "assets": [{"name": "ToyRacer--QilinRecomp-0.9.0-windows-x64.zip", "browser_download_url": "https://example.invalid/r", "size": 5}]},
      {"tag_name": "toycommander-v0.14.0", "draft": true, "prerelease": false,
       "assets": [{"name": "ToyCommander--QilinRecomp-0.14.0-windows-x64.zip", "browser_download_url": "https://example.invalid/d"}]},
      {"tag_name": "toycommander-v0.13.2", "draft": false, "prerelease": true,
       "assets": [{"name": "ToyCommander--QilinRecomp-0.13.2-windows-x64.zip", "browser_download_url": "https://example.invalid/p"}]},
      {"tag_name": "toycommander-v0.9.0", "draft": false, "prerelease": false,
       "assets": [{"name": "ToyCommander--QilinRecomp-0.9.0-windows-x64.zip", "browser_download_url": "https://example.invalid/old"}]},
      {"tag_name": "toycommander-v0.13.1", "draft": false, "prerelease": false, "body": "Notes \u00e9",
       "assets": [{"name": "notes.txt", "browser_download_url": "https://example.invalid/n"},
                  {"name": "ToyCommander--QilinRecomp-0.13.1-windows-x64.zip", "browser_download_url": "https://example.invalid/new", "size": 123456789}]},
      {"tag_name": "toycommander-v0.13.5", "draft": false, "prerelease": false, "assets": []},
      {"tag_name": "toycommander-v0.13.6-rc1", "draft": false, "prerelease": false,
       "assets": [{"name": "ToyCommander--QilinRecomp-0.13.6-rc1-windows-x64.zip", "browser_download_url": "https://example.invalid/rc"}]}
    ])";
    const auto newest = newest_release(releases, "toycommander-v", "ToyCommander--QilinRecomp-");
    CHECK(newest && *newest);
    if (newest && *newest) {
        const Release& r = **newest;
        CHECK(r.tag == "toycommander-v0.13.1");
        CHECK(r.asset_url == "https://example.invalid/new");
        CHECK(r.asset_name == "ToyCommander--QilinRecomp-0.13.1-windows-x64.zip");
        CHECK(r.asset_size == 123456789);
        CHECK(r.version > *parse_version("0.13.0"));
        CHECK(!(r.version > *parse_version("0.13.1")));
    }
    const auto racer = newest_release(releases, "toyracer-v", "ToyRacer--QilinRecomp-");
    CHECK(racer && *racer && (*racer)->tag == "toyracer-v0.9.0");
    const auto none = newest_release(releases, "othergame-v", "Other-");
    CHECK(none && !*none);
    CHECK(!newest_release("{\"message\": \"Not Found\"}", "toycommander-v", "x-"));  // an error object, not a list
    CHECK(!newest_release("not json", "toycommander-v", "x-"));
    // The version before this one, and this one again (going back, repairing).
    const auto numbered = [](std::string_view number, std::string_view body) {
        return R"({"tag_name":"v)" + std::string(number) + R"(","draft":false,"prerelease":false,"body":")" + std::string(body) + R"(","assets":[{"name":"Kit-)" +
               std::string(number) + "-" + release_asset_test_suffix + R"(","browser_download_url":"https://example.invalid/x","size":1}]})";
    };
    const std::string three = "[" + numbered("1.0.0", "") + "," + numbered("1.2.0", "## New\\r\\n* **One** thing\\r\\n") + "," + numbered("1.1.0", "") + "]";
    const Version here = *parse_version("1.2.0");
    const auto before = newest_release(three, "v", "Kit-", release_asset_test_suffix, nullptr, [&](const Version& a) { return a < here; });
    CHECK(before && *before && (*before)->tag == "v1.1.0");
    const auto same = newest_release(three, "v", "Kit-", release_asset_test_suffix, nullptr, [&](const Version& a) { return a == here; });
    CHECK(same && *same && (*same)->tag == "v1.2.0" && (*same)->notes == "New\n- One thing");
    CHECK(plain_notes("# A\n\n\n\nb\x1b[31m\n") == "A\n\nb[31m");
    CHECK(plain_notes("first line\nsecond line\n", 14) == "first line\n...\n");
}

void test_kit() {
    // A path pasted, typed or dropped.
    CHECK(path_from_text("  \"C:\\Games\\a b.iso\"\r\n") == "C:\\Games\\a b.iso");
    CHECK(path_from_text("file:///home/x/My%20Disc.iso\nfile:///home/x/other") == "/home/x/My Disc.iso");
    CHECK(path_from_text("file:///C:/Games/50%25.iso") == "C:/Games/50%.iso" && path_from_text("file://localhost/a") == "/a");
    CHECK(path_from_text("file://nas/My%20Games/a.iso") == "//nas/My Games/a.iso" && path_from_text("file://C:/a.iso") == "C:/a.iso");
    CHECK(path_from_text("~/disc", "/home/x") == "/home/x/disc" && path_from_text("~/disc") == "~/disc" && path_from_text("a%20b") == "a%20b");
    CHECK(path_from_text("file:///a%00b").empty() && path_from_text("\"").size() == 1 && path_from_text(" ").empty());
    CHECK(time_left_text(20) == "less than a minute left" && time_left_text(61) == "about 1 minute left" && time_left_text(3600) == "about 1 hour left");
    CHECK(time_left_text(5400) == "about 1 hour 30 minutes left" && time_left_text(-1).empty());
    // Half of the source in 100 compiler seconds on 4 cores after 30 s: 50 s in all.
    CHECK(compile_time_left(50, 100, 100, 4, 30) == 20.0 && compile_time_left(50, 100, 100, 4, 80) == 0.0 && !compile_time_left(0, 100, 0, 4, 9));
    // A download whose connection breaks: on while more arrives, five minutes without any, two tries for one that never began.
    {
        constexpr std::int64_t kLong = DownloadTries::kPatience;
        DownloadTries offline;
        CHECK(offline.again(0, 0) && offline.again(0, 100) && !offline.again(0, 200));
        DownloadTries broken;
        CHECK(broken.again(500, 1000) == 2000 && broken.again(500, 3000) == 4000 && broken.again(500, 60'000) == 8000);
        CHECK(broken.again(500, 90'000) == 15000 && broken.again(500, 999 + kLong) == 15000);
        CHECK(broken.again(501, 1000 + kLong) == 2000);               // one more byte: five minutes anew
        CHECK(broken.again(100, 2000 + kLong) == 4000);               // begun again from the start: not more than ever
        CHECK(!broken.again(400, 1000 + 2 * kLong));
    }
    // An answer from a server that says how long it is: closed before that, the connection broke, and the rest is asked for.
    {
        const auto body = [](const std::optional<std::uint64_t>& size, const std::vector<int>& pieces, bool taken = true) {
            std::size_t at = 0;
            return read_body(size, [&](char*, std::size_t) -> std::optional<std::size_t> {
                if (at == pieces.size()) return std::size_t{0};
                const int piece = pieces[at++];
                return piece < 0 ? std::nullopt : std::optional(static_cast<std::size_t>(piece));
            }, [&](const char*, std::size_t) { return taken; });
        };
        CHECK(body(300, {100, 200}) == BodyEnd::Whole && body(300, {100, 199}) == BodyEnd::CutShort && body(1, {}) == BodyEnd::CutShort);
        CHECK(body({}, {100}) == BodyEnd::Whole && body(0, {}) == BodyEnd::Whole && body(300, {100, -1}) == BodyEnd::Lost && body(300, {100}, false) == BodyEnd::Stopped);
    }
    CHECK(duration_text(0) == "1 second" && duration_text(89) == "89 seconds" && duration_text(372) == "6 minutes" && duration_text(3900) == "1 hour 5 minutes");
    // The game's options as switches, and the line they make.
    {
        const auto options = parse_run_options("In full screen:--fullscreen / In a window:--windowed; Without sound:--mute;");
        CHECK(options && options->size() == 2 && (*options)[0].size() == 2 && (*options)[0][1].label == "In a window" && (*options)[1][0].option == "--mute");
        CHECK(parse_run_options("") && parse_run_options("")->empty() && !parse_run_options("Mute") && !parse_run_options("Mute:mute") &&
              !parse_run_options("Size:--size 2"));
        const std::string line = "--gpu 1 --name=\"a --mute b\"";
        CHECK(!has_option(line, "--mute") && with_option(line, "--mute", true) == line + " --mute");
        CHECK(with_option(line + " --mute", "--mute", false) == line && with_option("--mute", "--mute", false).empty() && with_option("", "--mute", true) == "--mute");
        CHECK(written_words("a \"b c").size() == 2 && written_words("  ").empty());
    }
    // A split image's parts.
    CHECK(split_number("Disc.1.iso") == 1 && split_number("a.9.xiso") == 9 && split_name("Disc.1.iso", 2) == "Disc.2.iso");
    CHECK(!split_number("Disc.iso") && !split_number("Disc.10.iso") && !split_number("Disc.0.iso") && !split_number(".1.iso") && !split_number("1.iso") &&
          !split_number("Disc.1."));
    // --list-saves: only the backups that can be used, by their number.
    {
        const auto backups = parse_saves_backups("qilin_run 1.2\nSaves in X:\n  0000006D0065  2026-12-20 10:00  1: 2026\nBackups in Y (--restore-saves N puts one back):\r\n"
                                                 "  1: 2026-12-22 14:25\r\n       0000006D0065  2026-12-22 14:20  Cooper\n  2: 2026-12-21 09:00  - can't be used: damaged\n"
                                                 "  3: 2026-12-20 08:00\n");
        CHECK(backups.size() == 2 && backups[0].number == 1 && backups[0].when == "2026-12-22 14:25" && backups[1].number == 3);
    }
    CHECK(exit_advice(1).empty() && exit_advice(0xC000001Dul).find("from scratch") != std::string::npos && exit_advice(128 + 4) == exit_advice(0xC000001Dul));
    // What Windows refuses to start: its own message is kept for the rest, and only these two get advice.
    CHECK(start_refusal(2).empty() && start_refusal(5).empty() && start_refusal(4551) == kRefusedByPolicy && start_refusal(225) == kRefusedByAntivirus);
    CHECK(start_advice("can't start a.exe: " + std::string(start_refusal(4551))).find("Windows Security") != std::string::npos);
    CHECK(start_advice("can't start a.exe: Access is denied").empty());
    CHECK(!split_command(std::string("tool\0argument", 13)));
    CHECK(split_command("tool\r\nargument\nnext").value_or(std::vector<std::string>{}) == std::vector<std::string>({"tool", "argument", "next"}));
    CHECK(!expand_placeholders("{value}", [](std::string_view) { return std::optional<std::string>(std::string("x\0y", 3)); }));
    CHECK(!expand_placeholders(std::string("x\0y", 3), [](std::string_view) { return std::optional<std::string>("x"); }));
    CHECK(split_extensions("iso,ISO,.iso;xiso") == std::vector<std::string>({"iso", "xiso"}));
    CHECK(split_extensions("iso\r\nxiso") == std::vector<std::string>({"iso", "xiso"}));
    const auto about = parse_settings("\xEF\xBB\xBFtitle=Toy Commander\r\nexe=ToyCommander.exe\r\n# a note\r\nnothing here\r\n=empty\r\n"
                                      "build = Toy Commander (USA)\r\n");
    CHECK(about.size() == 3);
    CHECK(about.at("title") == "Toy Commander");
    CHECK(about.at("exe") == "ToyCommander.exe");
    CHECK(about.at("build") == "Toy Commander (USA)");
    const auto ninja = parse_settings("# Written by CMake\ncxxflags = -O2 -DNDEBUG  -I$kit/include\nlibs = $kit/lib/libx_kit.a -lm\n");
    const auto flags = split_flags(ninja.at("cxxflags"), "../kit");
    CHECK(flags.size() == 3);
    CHECK(flags.size() == 3 && flags[0] == "-O2" && flags[1] == "-DNDEBUG" && flags[2] == "-I../kit/include");
    const auto libs = split_flags(ninja.at("libs"), "../kit");
    CHECK(libs.size() == 2 && libs[0] == "../kit/lib/libx_kit.a" && libs[1] == "-lm");
    CHECK(split_flags("", "k").empty());
    CHECK(split_flags("$kit$kit", "$kit").size() == 1 && split_flags("$kit$kit", "$kit")[0] == "$kit$kit");  // no endless replacing
    // $game: a download with several games, one build-flags.txt for all of them.
    {
        const auto mine = split_flags("$kit/lib/lib$game.a -L$kit  $kit/lib/libshared.a", "../../kit", "wiiplay");
        CHECK(mine.size() == 3 && mine[0] == "../../kit/lib/libwiiplay.a" && mine[1] == "-L../../kit" && mine[2] == "../../kit/lib/libshared.a");
        CHECK(split_flags("lib$game.a", "k").size() == 1 && split_flags("lib$game.a", "k")[0] == "lib$game.a");  // no game given: kept
        CHECK(put_kit_names("$kit$game", "$game", "$kit") == "$game$kit");  // one pass
        CHECK(put_kit_names("$gamer $kits", "K", "G") == "Gr Ks");
    }
    // game.txt's games list, and lists in sentences.
    {
        const auto names = split_names(" alpha; beta,gamma  delta ;");
        CHECK(names == std::vector<std::string>({"alpha", "beta", "gamma", "delta"}));
        CHECK(split_names(" ; ,").empty());
        CHECK(list_words({"a"}) == "a" && list_words({"a", "b"}) == "a or b" && list_words({"a", "b", "c"}) == "a, b or c");
        CHECK(list_words({"a", "b"}, "and") == "a and b" && list_words({}).empty());
    }
    CHECK(trim("  a b \r\n") == "a b");

    // game.txt's commands: split by the launcher's own rules, no shell.
    {
        const auto words = split_command("{qilin} lift  {input} --out \"{gen}/sub dir\" 'it''s' --x=\"a b\"c \"\" C:\\x\\y");
        CHECK(words.has_value());
        CHECK(words && words->size() == 9);
        if (words && words->size() == 9) {
            CHECK((*words)[0] == "{qilin}" && (*words)[1] == "lift" && (*words)[2] == "{input}" && (*words)[3] == "--out");
            CHECK((*words)[4] == "{gen}/sub dir" && (*words)[5] == "its" && (*words)[6] == "--x=a bc" && (*words)[7].empty());
            CHECK((*words)[8] == "C:\\x\\y");  // backslashes stay
        }
        CHECK(!split_command("a \"b").has_value());
        CHECK(!split_command("a 'b").has_value());
        CHECK(split_command("   ").has_value() && split_command("   ")->empty());
        CHECK(split_command("say \"don't\"").has_value() && (*split_command("say \"don't\""))[1] == "don't");
    }
    {
        const auto lookup = [](std::string_view name) -> std::optional<std::string> {
            if (name == "input") return std::string("D:/My Games/\xE4 disc.cue");
            if (name == "tool:qilin-dsp") return std::string("/kit/qilin-dsp");
            return std::nullopt;
        };
        const auto one = expand_placeholders("--in={input}", lookup);
        CHECK(one && *one == "--in=D:/My Games/\xE4 disc.cue");  // spaces stay in one argument
        CHECK(expand_placeholders("{tool:qilin-dsp}", lookup).value_or("") == "/kit/qilin-dsp");
        CHECK(expand_placeholders("{{literal}}", lookup).value_or("") == "{literal}");
        CHECK(expand_placeholders("plain", lookup).value_or("") == "plain");
        CHECK(!expand_placeholders("{nope}", lookup).has_value());
        CHECK(!expand_placeholders("{input", lookup).has_value());
        CHECK(!expand_placeholders("a}b", lookup).has_value());
    }
    {
        const auto ext = split_extensions(".CUE; gdi,chd");
        CHECK(ext.size() == 3 && ext[0] == "cue" && ext[1] == "gdi" && ext[2] == "chd");
        CHECK(list_extensions(ext) == ".cue, .gdi or .chd");
        CHECK(list_extensions({"iso"}) == ".iso");
        CHECK(split_extensions("").empty());
        CHECK(capitalised("disc") == "Disc" && capitalised("ROM set") == "ROM set" && capitalised("").empty());
    }

    // A desktop entry's values (shortcut_posix.cpp): its string escapes, and
    // in Exec a quoted argument with '%' doubled, so a path with a '%', a '$',
    // quotes or a backslash starts the launcher it names.
    CHECK(desktop_entry_value("Toy Commander") == "Toy Commander");
    CHECK(desktop_entry_value("a\\b\nc\td\re") == "a\\\\b\\nc\\td\\re");
    CHECK(desktop_exec_argument("/home/p/Play X") == "\"/home/p/Play X\"");
    CHECK(desktop_exec_argument("/home/p/100% games/Play X") == "\"/home/p/100%% games/Play X\"");
    CHECK(desktop_exec_argument("/a/$HOME `x` \"q\"") == "\"/a/\\\\$HOME \\\\`x\\\\` \\\\\"q\\\\\"\"");
    CHECK(desktop_exec_argument("/a\\b") == "\"/a\\\\\\\\b\"");  // four: the quoting's escape, then the value's
    CHECK(desktop_exec_argument("") == "\"\"");
    // A shortcut's file name (shortcut_win.cpp): what Windows refuses in a name becomes '-'.
    CHECK(shortcut_file_name("Toy Commander") == "Toy Commander");
    CHECK(shortcut_file_name("Wii Sports & Wii Play") == "Wii Sports & Wii Play");
    CHECK(shortcut_file_name("Game: The Sequel?") == "Game- The Sequel-");
    CHECK(shortcut_file_name("A/B\\C*D|E<F>G\"H") == "A-B-C-D-E-F-G-H");
    CHECK(shortcut_file_name("Trailing. ") == "Trailing");
    CHECK(shortcut_file_name("CON", "game") == "game");
    CHECK(shortcut_file_name("...", "game") == "game");
    CHECK(shortcut_file_name("Caf\xC3\xA9") == "Caf\xC3\xA9");
    // The processor as the cache knows it: the kernel's own words, their order and a second copy don't make another one of it.
    CHECK(compiled_features("fpu sse sse2 avx2 retbleed_x ibrs cpuid bmi1") == compiled_features("bmi1 avx2 sse sse2 sse2 user_shstk"));
    CHECK(compiled_features("fpu sse avx2") != compiled_features("fpu sse avx512f") && compiled_features("fp asimd evtstrm crc32 bti") == "asimd crc32 fp");
    CHECK(compiled_features("").empty() && compiled_features("cpuid ibrs").empty());
    // The advice for a computer without a working Vulkan driver, by its system and its card.
    {
        const std::string mint = system_family("NAME=\"Linux Mint\"\nID=linuxmint\nID_LIKE=\"ubuntu debian\"\n");
        CHECK(mint == "linuxmint ubuntu debian" && system_family("NAME=x\n").empty());
        GraphicsFacts facts{mint, false, true, false, false};
        CHECK(driver_advice(facts, DriverFault::NoDriver).find("apt install mesa-vulkan-drivers") != std::string::npos);
        CHECK(driver_advice(facts, DriverFault::NoLoader).find("libvulkan1 mesa-vulkan-drivers") != std::string::npos);
        CHECK(driver_advice(facts, DriverFault::TooOld).starts_with("Update"));
        facts.system = "arch";
        CHECK(driver_advice(facts, DriverFault::NoDriver).find("-S vulkan-radeon -") != std::string::npos);
        facts.system = "opensuse-tumbleweed opensuse suse";
        CHECK(driver_advice(facts, DriverFault::NoDriver).find("libvulkan_radeon -") != std::string::npos);
        facts.system = "gentoo";
        CHECK(driver_advice(facts, DriverFault::NoDriver).starts_with("Install your"));
        facts.refused = true;
        CHECK(driver_advice(facts, DriverFault::NoDriver).find("\"render\"") != std::string::npos);
        CHECK(driver_advice({"fedora", true, false, false, false}, DriverFault::NoDriver).find("NVIDIA") != std::string::npos);
        CHECK(driver_advice({"fedora", true, false, true, false}, DriverFault::NoDriver).find("dnf") != std::string::npos);  // (a laptop's two)
    }
    // The launcher's own file chooser: the drives plugged in, and the files it shows.
    CHECK(mounted_drives("/dev/sda2 / ext4 rw 0 0\n/dev/mmcblk0p1 /run/media/deck/My\\040Card ext4 rw 0 0\ntmpfs /run/user/1000 tmpfs rw 0 0\n"
                         "/dev/sdb1 /mnt/games ntfs3 rw 0 0\n/dev/sdb1 /mnt/games ntfs3 rw 0 0") ==
          std::vector<std::string>({"/run/media/deck/My Card", "/mnt/games"}));
    CHECK(has_extension("Game.ISO", {"xiso", "iso"}) && !has_extension(".iso", {"iso"}) && !has_extension("iso", {"iso"}) && !has_extension("a.xiso", {"iso"}));
    CHECK(game_mode("gamescope", "") && game_mode("", "gamescope-0") && !game_mode("KDE", ""));
    CHECK(translocated_app("/private/var/folders/x/T/AppTranslocation/1-2/d/Toy.app") && !translocated_app("/Applications/Toy.app"));
    CHECK(app_on_disk_image("/Volumes/Toy/Toy.app") && !app_on_disk_image("/Applications/Toy.app"));
    CHECK(steam_libraries("/home/p/.local/share/Steam/ubuntu12_32/steam-runtime/lib:/usr/lib") && !steam_libraries("/nix/store/x/lib") && !steam_libraries(""));
    CHECK(loader_variable("LD_LIBRARY_PATH=/app/lib") && loader_variable("LD_PRELOAD=") && !loader_variable("LD_LIBRARY_PATHS=x") &&
          !loader_variable("SYSTEM_LD_LIBRARY_PATH=/x") && !loader_variable("PATH=/usr/bin:LD_PRELOAD=x"));
    CHECK(compiler_variable("CPLUS_INCLUDE_PATH=/home/linuxbrew/.linuxbrew/include") && compiler_variable("NIX_CFLAGS_COMPILE") &&
          compiler_variable("ZIG_LIB_DIR=/x") && compiler_variable("LIBRARY_PATH=") && !compiler_variable("ZIG_GLOBAL_CACHE_DIR=/c") &&
          !compiler_variable("LD_LIBRARY_PATH=/x") && !compiler_variable("PATH=/usr/bin") && !compiler_variable("CPATHS=x"));
    CHECK(appimage_variable("APPDIR=/tmp/.mount_Q") && appimage_variable("APPIMAGE") && appimage_variable("ARGV0=x") && appimage_variable("OWD=/") &&
          !appimage_variable("APPDATA=x") && !appimage_variable("PWD=/"));
    CHECK(in_folder("/tmp/.mount_Q/usr/lib", "/tmp/.mount_Q/") && in_folder("/tmp/.mount_Q", "/tmp/.mount_Q") && in_folder("/tmp/.mount_Q/", "/tmp/.mount_Q") &&
          !in_folder("/tmp/.mount_Q2/lib", "/tmp/.mount_Q") && !in_folder("/usr/lib", "") && !in_folder("/usr/lib", "/") && !in_folder("lib", "lib"));
    CHECK(without_folders_in("/tmp/.mount_Q/usr/bin:/usr/bin:/tmp/.mount_Q:/bin", "/tmp/.mount_Q") == "/usr/bin:/bin" &&
          without_folders_in("/tmp/.mount_Q/usr/lib", "/tmp/.mount_Q") == "" && without_folders_in("/a::/b", "/tmp/x") == "/a::/b" &&
          without_folders_in("/a:/b", "relative") == "/a:/b" && without_folders_in("", "/tmp/x") == "");
    CHECK(without_appimage("XDG_DATA_DIRS=/tmp/.mount_Q/usr/share:/usr/local/share:/usr/share", "/tmp/.mount_Q") == "XDG_DATA_DIRS=/usr/local/share:/usr/share" &&
          without_appimage("GIO_MODULE_DIR=/tmp/.mount_Q/usr/lib/gio/modules", "/tmp/.mount_Q").empty() &&
          without_appimage("PATH=/tmp/.mount_Q/usr/bin", "/tmp/.mount_Q") == "PATH=/usr/local/bin:/usr/bin:/bin" &&
          without_appimage("APPDIR=/tmp/.mount_Q", "/tmp/.mount_Q").empty() && without_appimage("APPDIR=/tmp/.mount_Q", "") == "APPDIR=/tmp/.mount_Q" &&
          without_appimage("HOME=/home/p", "/tmp/.mount_Q") == "HOME=/home/p" && without_appimage("EMPTY=", "/tmp/.mount_Q") == "EMPTY=" &&
          without_appimage("odd", "/tmp/.mount_Q") == "odd" && without_appimage("A=x::y", "/tmp/.mount_Q") == "A=x::y");
    // Steam's overlay stays, with a space before it as with a colon; so does the data of a frontend kept in its own unpacked folder.
    CHECK(without_appimage("LD_PRELOAD=/tmp/.mount_Q/a.so /steam/overlay.so", "/tmp/.mount_Q") == "LD_PRELOAD=/steam/overlay.so" &&
          without_appimage("LD_PRELOAD=/steam/32.so /steam/64.so", "/tmp/.mount_Q") == "LD_PRELOAD=/steam/32.so /steam/64.so" &&
          without_appimage("RECOMPLAUNCHER_DATA=/home/p/app/data", "/home/p/app") == "RECOMPLAUNCHER_DATA=/home/p/app/data" &&
          without_appimage("GAME_SAVE_DIR=/home/p/app/saves", "/home/p/app") == "GAME_SAVE_DIR=/home/p/app/saves");
    CHECK(appimage_mount_in("/usr/lib:/tmp/.mount_QuiverXy12/usr/lib:/opt") == "/tmp/.mount_QuiverXy12" && appimage_mount_in("/tmp/.mount_Q") == "/tmp/.mount_Q" &&
          appimage_mount_in("/usr/lib:/opt/lib").empty() && appimage_mount_in("tmp/.mount_Q/lib").empty() && appimage_mount_in("").empty());
    {
        // Bazzite and Fedora Atomic: rpm-ostree, not dnf, adds a package to the system.
        GraphicsFacts atomic{system_family("ID=bazzite\nID_LIKE=\"fedora\"\n"), false, true, false, false, true};
        CHECK(driver_advice(atomic, DriverFault::NoDriver).find("rpm-ostree install mesa-vulkan-drivers") != std::string::npos &&
              driver_advice(atomic, DriverFault::NoDriver).find("dnf") == std::string::npos);
        atomic.image_based = false;
        CHECK(driver_advice(atomic, DriverFault::NoLoader).find("sudo dnf install vulkan-loader mesa-vulkan-drivers") != std::string::npos);
    }
    {
        // In a container: the computer's distribution first; a Flatpak's driver is its own, not a package of the computer's.
        const std::string sdk = "NAME=x\nPRETTY_NAME=\"Freedesktop SDK 24.08\"\n", host = "PRETTY_NAME=\"Bazzite 41\"\n";
        CHECK(distribution_name(sdk, host) == "Bazzite 41, in Freedesktop SDK 24.08" && distribution_name(sdk, "") == "Freedesktop SDK 24.08" &&
              distribution_name("", host) == "Bazzite 41" && distribution_name(host, host) == "Bazzite 41" && distribution_name("", "").empty());
        GraphicsFacts facts{"fedora", false, true, false, false, true, true};
        CHECK(driver_advice(facts, DriverFault::NoDriver).find("flatpak update") != std::string::npos);
        facts.flatpak = false;
        CHECK(driver_advice(facts, DriverFault::NoDriver).find("flatpak") == std::string::npos);
    }
    CHECK(vulkan_result_name(-9) == "VK_ERROR_INCOMPATIBLE_DRIVER" && vulkan_result_name(-3) == "VK_ERROR_INITIALIZATION_FAILED" && vulkan_result_name(-1000) == "VkResult -1000");
    CHECK(graphics_line("Card", (1u << 22) | (3u << 12) | 280u, "NVIDIA 566.36", false) == "Graphics: Card, Vulkan 1.3.280, driver NVIDIA 566.36\n" &&
          graphics_line("llvmpipe", 1u << 22, "", true) == "Graphics: llvmpipe, Vulkan 1.0.0, driver unknown (drawn by the processor)\n");
    CHECK(copied_message("Game QilinRecomp 1.2.3", "48", "Windows 10.0.26100 x64", "It stopped.", "error: x") ==
              "Game QilinRecomp 1.2.3\nLauncher 48, Windows 10.0.26100 x64\nIt stopped.\nerror: x" &&
          copied_message("G", "48", "S", "It stopped.", "") == "G\nLauncher 48, S\nIt stopped.");
    // 1280x800 at 150 % (a handheld), 780x500 and 560x400 at that scale: inside what the taskbar leaves. An ordinary screen keeps its size.
    CHECK((fit_window({1170, 750}, {1280, 728}) == WindowSize{1170, 655} && fit_window({840, 600}, {1280, 728}) == WindowSize{840, 600} &&
           fit_window({1560, 1000}, {1280, 752}) == WindowSize{1216, 676} && fit_window({780, 500}, {1920, 1032}) == WindowSize{780, 500} &&
           fit_window({780, 500}, {}) == WindowSize{780, 500}));
    // After an update: what this launcher was started with (Steam's --play, a shortcut's game, the game's own options).
    CHECK((restart_arguments("", false, {}).empty() &&
           restart_arguments("one", true, {"--a", "b c"}) == std::vector<std::string>({"--game", "one", "--play", "--", "--a", "b c"})));
    // Ctrl+V: a path with nothing at it is answered, one that is taken and ordinary text aren't.
    CHECK(pasted_path_note("D:\\Games\\gone", false).starts_with("There is nothing at D:\\Games\\gone. ") && pasted_path_note("Games/gone", false).contains("whole path") &&
          pasted_path_note("/games/here", true).empty() && pasted_path_note("a word", false).empty() && pasted_path_note("", false).empty());
    CHECK(zig_cache_folder("/told", "/xdg", "/home/p") == "/told" && zig_cache_folder("", "/xdg", "/home/p") == "/xdg/zig" &&
          zig_cache_folder("", "", "/home/p") == "/home/p/.cache/zig" && zig_cache_folder("", "", "").empty());
    // game.txt's repo (update.cpp): owner/name only, nothing that changes the address.
    CHECK(github_repo("Qilin1066/ToyCommander--QilinRecomp"));
    CHECK(github_repo("a/b.c_d-e"));
    for (const char* bad : {"", "owner", "/name", "owner/", "a/b/c", "a b/c", "a/b?x=1", "a/b#c", "../x", "a/..", "a/%2e", "a/b\n"})
        CHECK(!github_repo(bad));
    // The launcher's own SHA-256 (FIPS 180-4's examples), in pieces too.
    CHECK(sha256_hex(std::string_view()) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256_hex(std::string_view("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256_hex(std::string_view("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    {
        // The processor's own instructions and the portable code agree, however the text is cut.
        std::string text(700, 'x');
        for (std::size_t i = 0; i < text.size(); ++i) text[i] = static_cast<char>(i * 31 + i / 7);
        for (std::size_t n = 0; n <= text.size(); n += 13) {
            Sha256 fast, portable(false);
            const std::string_view part = std::string_view(text).substr(0, n);
            fast.add(part.substr(0, n / 3));
            fast.add(part.substr(n / 3));
            portable.add(part);
            CHECK(fast.hex() == portable.hex());
        }
        Sha256 h;
        const std::string a(1000, 'a');
        for (int i = 0; i < 1000; ++i) h.add(std::string_view(a).substr(0, 1 + i % 7)), h.add(std::string_view(a).substr(0, 999 - i % 7));
        CHECK(h.hex() == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");  // a million 'a's
    }
}

// What "Play on iPad" reads from Apple's tools (ios_text.hpp). The samples
// follow the formats as Apple documents them or as the tools print them; the
// ones marked "assumed" in ios_text.hpp are this project's best reading, to
// be confirmed on a Mac with Xcode and an iPad.
void test_ios() {
    test_cross_repo_regressions();
    using namespace qilin::launcher::ios;

    // `xcrun devicectl list devices --json-output`: one iPad ready, one
    // iPhone unpaired, one iPad without Developer Mode over Wi-Fi, one away,
    // an Apple TV and a simulator (both left out).
    const char* devices = R"js({
      "info": {"arguments": ["devicectl", "list", "devices", "--json-output", "/tmp/d.json"], "commandType": "devicectl.list.devices",
               "jsonVersion": 2, "outcome": "success", "version": "397.21"},
      "result": {"devices": [
        {"capabilities": [], "identifier": "AAAA1111-0000-0000-0000-000000000001",
         "connectionProperties": {"authenticationType": "manualPairing", "isMobileDeviceOnly": false, "pairingState": "paired",
                                  "potentialHostnames": ["00008103-000A.coredevice.local"], "transportType": "wired", "tunnelState": "disconnected"},
         "deviceProperties": {"bootedFromSnapshot": true, "developerModeStatus": "enabled", "ddiServicesAvailable": false,
                              "name": "Player's iPad", "osBuildUpdate": "22B83", "osVersionNumber": "18.1"},
         "hardwareProperties": {"deviceType": "iPad", "marketingName": "iPad Air (5th generation)", "platform": "iOS",
                                "productType": "iPad13,16", "reality": "physical", "udid": "00008103-000A11112222333E"},
         "tags": [], "visibilityClass": "default"},
        {"identifier": "AAAA1111-0000-0000-0000-000000000002",
         "connectionProperties": {"pairingState": "unpaired", "transportType": "wired", "tunnelState": "disconnected"},
         "deviceProperties": {"name": "Work iPhone", "osVersionNumber": "17.6.1"},
         "hardwareProperties": {"deviceType": "iPhone", "platform": "iOS", "productType": "iPhone15,2", "reality": "physical", "udid": "00008120-0002"}},
        {"identifier": "AAAA1111-0000-0000-0000-000000000003",
         "connectionProperties": {"pairingState": "paired", "transportType": "localNetwork", "tunnelState": "disconnected"},
         "deviceProperties": {"developerModeStatus": "disabled", "name": "Kitchen iPad", "osVersionNumber": "17.2"},
         "hardwareProperties": {"deviceType": "iPad", "marketingName": "iPad (10th generation)", "platform": "iOS", "reality": "physical", "udid": "u3"}},
        {"identifier": "AAAA1111-0000-0000-0000-000000000004",
         "connectionProperties": {"pairingState": "paired", "tunnelState": "unavailable"},
         "deviceProperties": {"developerModeStatus": "enabled", "name": "Away iPad", "osVersionNumber": "18.0"},
         "hardwareProperties": {"deviceType": "iPad", "platform": "iOS", "reality": "physical"}},
        {"identifier": "TV", "connectionProperties": {"pairingState": "paired", "transportType": "localNetwork", "tunnelState": "disconnected"},
         "deviceProperties": {"name": "Living Room"}, "hardwareProperties": {"deviceType": "appleTV", "platform": "tvOS", "reality": "physical"}},
        {"identifier": "SIM", "deviceProperties": {"name": "iPad Pro Simulator"}, "hardwareProperties": {"platform": "iOS", "reality": "virtual"}}
      ]}
    })js";
    const auto list = parse_devices(devices);
    CHECK(list.has_value() && list->size() == 4);
    if (list && list->size() == 4) {
        const Device& ready = (*list)[0];  // the ready one first
        CHECK(ready.identifier == "AAAA1111-0000-0000-0000-000000000001");
        CHECK(ready.name == "Player's iPad" && ready.model == "iPad Air (5th generation)" && ready.os_version == "18.1");
        CHECK(ready.udid == "00008103-000A11112222333E" && ready.device_type == "iPad");
        CHECK(ready.ready() && ready.paired() && ready.reachable() && ready.developer_mode_on() && ready.os_major() == 18);
        // Then the reachable ones by name, then the rest.
        const Device& kitchen = (*list)[1];
        CHECK(kitchen.name == "Kitchen iPad" && kitchen.reachable() && kitchen.paired() && !kitchen.developer_mode_on() && !kitchen.ready());
        const Device& phone = (*list)[2];
        CHECK(phone.name == "Work iPhone" && phone.reachable() && !phone.paired() && phone.model == "iPhone15,2");
        const Device& away = (*list)[3];
        CHECK(away.name == "Away iPad" && !away.reachable() && !away.ready());
    }
    // The choice: what is wanted, in that order, if it's listed; else the first device, or the only team.
    if (list) {
        const std::string phone = (*list)[2].identifier, first = (*list)[0].identifier;
        CHECK(choose_device(*list, {"", phone, first}) == phone && choose_device(*list, {"gone", ""}) == first && choose_device({}, {phone}).empty());
        Team one, two;
        one.id = "ONE1234567", two.id = "TWO1234567";
        CHECK(choose_team({one, two}, {"", "TWO1234567"}) == "TWO1234567" && choose_team({one, two}, {"", "gone"}).empty());
        CHECK(choose_team({one}, {"gone"}) == "ONE1234567" && choose_team({}, {"ONE1234567"}).empty());
    }
    // A path among a tool's warnings.
    CHECK(printed_path("/Applications/Xcode.app/SDKs/iPhoneOS.sdk\n") == "/Applications/Xcode.app/SDKs/iPhoneOS.sdk");
    CHECK(printed_path("objc[71]: Class A is implemented in both /usr/lib/a and /usr/lib/b.\n/Applications/My Xcode.app/iPhoneOS.sdk\r\n\n") ==
          "/Applications/My Xcode.app/iPhoneOS.sdk");
    CHECK(printed_path("xcrun: error: SDK \"iphoneos\" cannot be located\n").empty() && printed_path("").empty());
    // What a failure says (assumed messages, as xcodebuild and devicectl are known to print them).
    {
        const auto built = [](std::string_view text) { return build_failure(text, "TEAM123456", "Player's iPad"); };
        CHECK(built("xcodebuild: error: Unable to find a destination matching the provided destination specifier:\n\t{ id:0000 }").starts_with("Xcode can't reach Player's iPad"));
        CHECK(built("error: Timed out waiting for all destinations matching the provided destination specifier").starts_with("Xcode can't reach"));
        CHECK(built("Unable to find a destination\n{ name:Any iOS Device, error:iOS 18.2 is not installed. To use with Xcode").find("Components") != std::string::npos);
        CHECK(built("error: PLA Update available: agree to the latest Program License Agreement").find("developer.apple.com") != std::string::npos);
        CHECK(built("You have not agreed to the Xcode license agreements.").starts_with("Xcode's licence"));
        CHECK(built("cp LICENSE.txt\nld: symbol not found") .starts_with("Building the iPad app failed. Try again"));
        CHECK(built("Warning: unable to build chain to self-signed root\nQilinGame.app: errSecInternalComponent").find("Always Allow") != std::string::npos);
        CHECK(built("ld: write() failed, No space left on device").starts_with("This Mac's disk is full"));
        CHECK(install_failure("NSPOSIXErrorDomain error 28 - No space left on device", "iPad").starts_with("iPad hasn't enough free space"));
        CHECK(install_failure("something else", "iPad").starts_with("Installing on iPad failed. Unplug it"));
        // Apple's words for it on its forums (threads 652164, 133408), said when the app is installed.
        CHECK(install_failure("The maximum number of apps for free development profiles has been reached.", "iPad").starts_with("Apple's limit for free Apple IDs"));
        CHECK(identifier_taken("error: Failed Registering Bundle Identifier: The app identifier \"io.github.x\" cannot be registered to your development team "
                               "because it is not available. Change your bundle identifier to a unique string to try again."));
        CHECK(!identifier_taken("error: Failed Registering Bundle Identifier: Access forbidden"));
    }
    // The oldest iOS the kit is built for (docs/platforms.md's flags), and a device older than that.
    {
        CHECK(oldest_ios("-target arm64-apple-ios16.0 -O2") == 16 && oldest_ios("-target arm64-apple-ios17") == 17 && oldest_ios("-O2 -arch arm64") == 0);
        Device old;
        old.os_version = "15.8.3";
        CHECK(old.too_old(16) && !old.too_old(15) && !old.too_old(0));
        old.os_version = "16.0";
        CHECK(!old.too_old(16));
        old.os_version.clear();
        CHECK(!old.too_old(16));
    }
    CHECK(date_text(2026, 11, 5, 6, 14, 3) == "Saturday 5 December 2026 at 14:03" && date_text(2026, 12, 5, 6, 0, 0) == "an unknown date");
    // An iPhone on iOS 15 has no Developer Mode to turn on.
    {
        Device old;
        old.os_version = "15.7";
        CHECK(old.developer_mode_on());
        old.os_version = "16.0";
        CHECK(!old.developer_mode_on());
    }
    CHECK(parse_devices(R"({"info": {"outcome": "success"}, "result": {"devices": []}})").has_value());
    CHECK(!parse_devices(R"({"info": {"outcome": "failed"}, "error": {"code": 1}})").has_value());
    CHECK(!parse_devices(R"({"result": {}})").has_value());
    CHECK(!parse_devices("not json").has_value());

    // `security find-identity -v -p codesigning`.
    const char* identities =
        "  1) 0123456789ABCDEF0123456789ABCDEF01234567 \"Apple Development: Jane Doe (A1B2C3D4E5)\"\n"
        "  2) 89ABCDEF0123456789ABCDEF0123456789ABCDEF \"Developer ID Application: Example Ltd (ZZZZZZZZZZ)\"\n"
        "  3) FEDCBA9876543210FEDCBA9876543210FEDCBA98 \"iPhone Developer: Old Name (Q1Q1Q1Q1Q1)\"\n"
        "  4) 0123456789ABCDEF0123456789ABCDEF01234567 \"Apple Development: Jane Doe (A1B2C3D4E5)\"\n"
        "     3 valid identities found\n";
    const auto ids = parse_identities(identities);
    CHECK(ids.size() == 2);
    CHECK(ids.size() == 2 && ids[0].name == "Apple Development: Jane Doe (A1B2C3D4E5)" && ids[0].sha1 == "0123456789ABCDEF0123456789ABCDEF01234567");
    CHECK(ids.size() == 2 && ids[1].name == "iPhone Developer: Old Name (Q1Q1Q1Q1Q1)");
    CHECK(parse_identities("     0 valid identities found\n").empty());

    // `security find-certificate -a -p -c <name>`: a test certificate laid
    // out as Apple's development certificates are (UID, CN, OU = the team,
    // O = its name, C), signed by a stand-in issuer with an OU of its own.
    const char* pem =
        "-----BEGIN CERTIFICATE-----\n"
        "MIICDDCCAbGgAwIBAgIUFt0frHnkTuzME8FxSwfcx5i0Fy8wCgYIKoZIzj0EAwIw\n"
        "QjEUMBIGA1UEAwwLVGVzdCBJc3N1ZXIxCzAJBgNVBAsMAkczMRAwDgYDVQQKDAdU\n"
        "ZXN0IENBMQswCQYDVQQGEwJVUzAeFw0yNjExMjgwMjE3MzNaFw0yNjEyMjgwMjE3\n"
        "MzNaMIGEMRowGAYKCZImiZPyLGQBAQwKSkFORTAwMDAwMTExMC8GA1UEAwwoQXBw\n"
        "bGUgRGV2ZWxvcG1lbnQ6IEphbmUgRG9lIChBMUIyQzNENEU1KTETMBEGA1UECwwK\n"
        "VEVBTTEyMzQ1NjERMA8GA1UECgwISmFuZSBEb2UxCzAJBgNVBAYTAkdCMFkwEwYH\n"
        "KoZIzj0CAQYIKoZIzj0DAQcDQgAE6zpa177jFYS6oE3ij6ohYCDOMhoFwz1sTOwB\n"
        "CMpt9Ze/dGwbs1v9YpLbLWUipfYI5pfK7byIVD9Naxf0ithgNaNCMEAwHQYDVR0O\n"
        "BBYEFG19dSCKZtkA1ZolH/uMqXSmYiQcMB8GA1UdIwQYMBaAFNfWPOp2zJzUrlis\n"
        "B3Y0fCY/arYxMAoGCCqGSM49BAMCA0kAMEYCIQCB31isp+HfjrdSmuKRYtRTIbNo\n"
        "jNJjGm6p4xknU7e7FQIhAILpO6aBVN/IdF5CktzqB03MmQoqYr+Dexl0ZdA4ZdVJ\n"
        "-----END CERTIFICATE-----\n";
    const auto subjects = pem_subjects(pem);
    CHECK(subjects.size() == 1);
    if (subjects.size() == 1) {
        CHECK(subjects[0].common_name == "Apple Development: Jane Doe (A1B2C3D4E5)");
        CHECK(subjects[0].unit == "TEAM123456");  // the subject's, not the issuer's G3
        CHECK(subjects[0].organisation == "Jane Doe");
    }
    CHECK(pem_subjects("-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n").empty());  // not a certificate
    {
        const auto teams = identity_teams(ids, subjects);
        CHECK(teams.size() == 1 && teams[0].id == "TEAM123456" && teams[0].name == "Jane Doe" && teams[0].has_certificate && !teams[0].known_free);
    }

    // Xcode's settings (assumed layout), with a personal team and a company's.
    const char* settings = R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>DVTTextShowLineNumbers</key>
	<true/>
	<key>IDEProvisioningTeamByIdentifier</key>
	<dict>
		<key>0D8E0E9C-0000-0000-0000-000000000000</key>
		<array>
			<dict>
				<key>isFreeProvisioningTeam</key>
				<true/>
				<key>teamID</key>
				<string>TEAM123456</string>
				<key>teamName</key>
				<string>Jane Doe (Personal Team)</string>
				<key>teamType</key>
				<string>Individual</string>
			</dict>
			<dict>
				<key>isFreeProvisioningTeam</key>
				<false/>
				<key>teamID</key>
				<string>CORP000001</string>
				<key>teamName</key>
				<string>Example &amp; Sons Ltd</string>
			</dict>
		</array>
	</dict>
	<key>IDELastBuildDuration</key>
	<real>12.5</real>
	<key>Blob</key>
	<data>
	AAEC
	</data>
</dict>
</plist>
)";
    auto teams = xcode_teams(settings);
    CHECK(teams.size() == 2);
    if (teams.size() == 2) {
        CHECK(teams[0].id == "TEAM123456" && teams[0].name == "Jane Doe (Personal Team)" && teams[0].free && teams[0].known_free);
        CHECK(teams[1].id == "CORP000001" && teams[1].name == "Example & Sons Ltd" && !teams[1].free && teams[1].known_free);
    }
    // Both sources together: one team per identifier, what each knows.
    for (Team& t : identity_teams(ids, subjects)) add_team(teams, std::move(t));
    CHECK(teams.size() == 2 && teams[0].has_certificate && teams[0].name == "Jane Doe (Personal Team)" && !teams[1].has_certificate);
    CHECK(xcode_teams("<plist version=\"1.0\"><dict/></plist>").empty());
    CHECK(xcode_teams("not a plist").empty());

    // The property list reader itself.
    {
        const auto p = parse_plist("<?xml version=\"1.0\"?><!-- note --><plist version=\"1.0\"><array><integer>-42</integer><string>a&lt;b&#x41;&#66;</string>"
                                   "<string/><dict/><array/><false/><date>2026-12-05T10:20:30Z</date></array></plist>");
        CHECK(p.has_value() && p->is_array() && p->items.size() == 7);
        if (p && p->items.size() == 7) {
            CHECK(p->items[0].is_number() && p->items[0].number == -42);
            CHECK(p->items[1].string == "a<bAB");
            CHECK(p->items[2].is_string() && p->items[2].string.empty());
            CHECK(p->items[3].is_object() && p->items[4].is_array() && p->items[5].is_bool() && !p->items[5].boolean);
            CHECK(p->items[6].string == "2026-12-05T10:20:30Z");
        }
        for (const char* bad : {"", "<plist><dict><string>x</string></dict></plist>", "<plist><array><integer>1x</integer></array></plist>",
                                "<plist><string>open</plist>", "<plist><unknown/></plist>", "<plist><string>&bogus;</string></plist>"}) {
            if (parse_plist(bad)) std::printf("accepted: %s\n", bad);
            CHECK(!parse_plist(bad).has_value());
        }
    }

    // Dates.
    CHECK(parse_iso8601("1970-01-01T00:00:00Z") == 0);
    CHECK(parse_iso8601("2026-12-05T10:20:30Z") == 1796466030);
    CHECK(parse_iso8601("2024-02-29T00:00:00Z") == 1709164800);  // a leap day
    CHECK(parse_iso8601("2026-12-05T11:20:30+01:00") == 1796466030);
    CHECK(parse_iso8601("2026-12-05T10:20:30.123Z") == 1796466030);
    for (const char* bad : {"", "2026-12-05", "2026-13-05T10:20:30Z", "2026-12-05T10:20:30", "2026-12-05T10:20:30Zjunk", "26-12-05T10:20:30Z"})
        CHECK(!parse_iso8601(bad).has_value());

    // `security cms -D -i embedded.mobileprovision`: a free team's profile
    // (7 days), then a paid membership's (a year).
    const char* profile = R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>AppIDName</key>
	<string>XC io github qilinrecomp toycommander r0a1b2c3d</string>
	<key>ApplicationIdentifierPrefix</key>
	<array>
	<string>TEAM123456</string>
	</array>
	<key>CreationDate</key>
	<date>2026-11-28T09:00:00Z</date>
	<key>Platform</key>
	<array>
		<string>iOS</string>
		<string>xrOS</string>
		<string>visionOS</string>
	</array>
	<key>IsXcodeManaged</key>
	<true/>
	<key>DeveloperCertificates</key>
	<array>
		<data>MIIFxjCCBK6gAwIBAgIQ</data>
	</array>
	<key>Entitlements</key>
	<dict>
		<key>application-identifier</key>
		<string>TEAM123456.io.github.qilinrecomp.toycommander.r0a1b2c3d</string>
		<key>get-task-allow</key>
		<true/>
	</dict>
	<key>ExpirationDate</key>
	<date>2026-12-05T09:00:00Z</date>
	<key>Name</key>
	<string>iOS Team Provisioning Profile: io.github.qilinrecomp.toycommander.r0a1b2c3d</string>
	<key>ProvisionedDevices</key>
	<array>
		<string>00008103-000A11112222333E</string>
	</array>
	<key>TeamIdentifier</key>
	<array>
		<string>TEAM123456</string>
	</array>
	<key>TeamName</key>
	<string>Jane Doe</string>
	<key>TimeToLive</key>
	<integer>7</integer>
	<key>UUID</key>
	<string>11111111-2222-3333-4444-555555555555</string>
	<key>Version</key>
	<integer>1</integer>
</dict>
</plist>
)";
    const auto weekly = parse_profile(profile);
    CHECK(weekly.has_value());
    if (weekly) {
        CHECK(weekly->expires == *parse_iso8601("2026-12-05T09:00:00Z") && weekly->created == *parse_iso8601("2026-11-28T09:00:00Z"));
        CHECK(weekly->short_lived());
        CHECK(weekly->team_id == "TEAM123456" && weekly->team_name == "Jane Doe" && weekly->devices == 1);
        CHECK(weekly->app_id == "TEAM123456.io.github.qilinrecomp.toycommander.r0a1b2c3d");
    }
    std::string paid = profile;
    paid.replace(paid.find("2026-12-05T09:00:00Z"), 20, "2027-11-28T09:00:00Z");
    CHECK(parse_profile(paid) && !parse_profile(paid)->short_lived());
    CHECK(!parse_profile("<plist version=\"1.0\"><dict><key>Name</key><string>x</string></dict></plist>").has_value());  // no expiry
    CHECK(!parse_profile("").has_value());

    // The disc's files: a Redump .cue (quoted names), a plain one, a .gdi
    // (quoted and plain names), a .chd.
    const char* cue =
        "FILE \"Toy Commander (USA) (Track 01).bin\" BINARY\r\n  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n"
        "FILE \"Toy Commander (USA) (Track 02).bin\" BINARY\r\n  TRACK 02 AUDIO\r\n    INDEX 00 00:00:00\r\n    INDEX 01 00:02:00\r\n"
        "REM HIGH-DENSITY AREA\r\nFILE \"Toy Commander (USA) (Track 03).bin\" BINARY\r\n  TRACK 03 MODE1/2352\r\n    INDEX 01 00:00:00\r\n";
    const auto cue_files = disc_files("Toy Commander (USA).cue", cue);
    CHECK(cue_files && cue_files->size() == 4);
    CHECK(cue_files && cue_files->size() == 4 && (*cue_files)[0] == "Toy Commander (USA).cue" &&
          (*cue_files)[1] == "Toy Commander (USA) (Track 01).bin" && (*cue_files)[3] == "Toy Commander (USA) (Track 03).bin");
    const auto plain = disc_files("/discs/game.CUE", "file track 01.bin BINARY\ntrack 01 mode1/2352\nindex 01 00:00:00\n"
                                                     "FILE track02.bin BINARY\nTRACK 02 AUDIO\nINDEX 01 00:00:00\n"
                                                     "FILE track02.bin BINARY\nTRACK 03 AUDIO\nINDEX 01 00:01:00\n");
    CHECK(plain && plain->size() == 3 && (*plain)[0] == "game.CUE" && (*plain)[1] == "track 01.bin" && (*plain)[2] == "track02.bin");
    const char* gdi = "3\r\n1 0 4 2352 track01.bin 0\r\n2 756 0 2352 \"track 02.raw\" 0\r\n3 45000 4 2352 track 03.bin 0\r\n";
    const auto gdi_files = disc_files("disc.gdi", gdi);
    CHECK(gdi_files && gdi_files->size() == 4 && (*gdi_files)[2] == "track 02.raw" && (*gdi_files)[3] == "track 03.bin");
    CHECK(!disc_files("disc.gdi", "3\n1 0 4 2352 track01.bin 0\n").has_value());  // says 3, lists 1
    CHECK(!disc_files("disc.gdi", "1\n1 0 4\n").has_value());
    std::string oversized_gdi = "100\n";
    for (int i = 1; i <= 100; ++i)
        oversized_gdi += std::to_string(i) + " 0 4 2352 track.bin 0\n";
    CHECK(!disc_files("disc.gdi", oversized_gdi));
    CHECK(!disc_files("disc.gdi", "1\n1 0 0 2048 track.bin 0\n"));
    CHECK(!disc_files("disc.gdi", "1\n1 4294967296 4 2352 track.bin 0\n"));
    CHECK(!disc_files("disc.gdi", "1\n\"1\" 0 4 2352 track.bin 0\n"));
    CHECK(!disc_files("disc.cue", "FILE track.bin BINARY\nREM malformed" + std::string(1, '\0')));
    CHECK(disc_files("disc.gdi", "1\n1\t0 4 2048 \"track one.bin\" 4294967296\n").has_value());
    CHECK(!disc_files("disc.cue", "REM nothing\n").has_value());
    // Lines ended by a CR alone (a classic Mac sheet), as by LF or CRLF.
    {
        const auto mac_cue = disc_files("disc.cue", "FILE \"a.bin\" BINARY\r  TRACK 01 MODE1/2352\r    INDEX 01 00:00:00\r"
                                                    "FILE \"b.bin\" BINARY\r  TRACK 02 AUDIO\r    INDEX 01 00:00:00\r");
        CHECK(mac_cue && mac_cue->size() == 3 && (*mac_cue)[1] == "a.bin" && (*mac_cue)[2] == "b.bin");
        const auto mac_gdi = disc_files("disc.gdi", "2\r1 0 4 2352 a.bin 0\r2 600 0 2352 b.bin 0\r");
        CHECK(mac_gdi && mac_gdi->size() == 3 && (*mac_gdi)[2] == "b.bin");
    }
    // A track name that isn't UTF-8 (a legacy code page's byte): an error, not an exception.
    {
        bool threw = false;
        std::expected<std::filesystem::path, std::string> legacy;
        try {
            legacy = resolve_disc_track_reference(std::filesystem::temp_directory_path(), "Piste \xE9.bin");
        } catch (...) {
            threw = true;
        }
        CHECK(!threw && !legacy.has_value());
    }
    CHECK(!disc_files("disc.cue", "FILE \"track.bin\"BINARY\n").has_value());
    const auto windows_path = disc_files("disc.cue", one_track("FILE Tracks\\Track One.bin BINARY\n"));
    CHECK(windows_path && *windows_path == (std::vector<std::string>{"disc.cue", "Tracks/Track One.bin"}));
    CHECK(!disc_files("disc.cue", one_track("FILE \"../elsewhere.bin\" BINARY\n")).has_value());
    CHECK(!disc_files("disc.cue", one_track("FILE \"/etc/passwd\" BINARY\n")).has_value());
    CHECK(!disc_files("disc.cue", one_track("FILE \"C:\\\\x.bin\" BINARY\n")).has_value());
    // The same sheet read the local way keeps the folder above (the disc reader finds it there).
    const auto above = disc_files("disc.cue", one_track("FILE \"../elsewhere.bin\" BINARY\n"), DiscFileMode::local_paths);
    CHECK(above && above->size() == 2 && (*above)[1] == "../elsewhere.bin");
    const auto chd = disc_files("Toy Racer.chd", "");
    CHECK(chd && chd->size() == 1 && (*chd)[0] == "Toy Racer.chd");

    // What's in Documents already (assumed format), and the skip.
    const auto remote = parse_remote_files(R"({"info": {"outcome": "success"}, "result": {"files": [
        {"name": "game.cue", "size": 1234, "type": "file"},
        {"relativePath": "Documents/track01.bin", "size": 700000000},
        {"name": "saves", "type": "directory"}]}})");
    CHECK(remote.size() == 2);
    CHECK(already_there(remote, "game.cue", 1234) && !already_there(remote, "game.cue", 1235));
    CHECK(already_there(remote, "track01.bin", 700000000) && !already_there(remote, "track02.bin", 1));
    CHECK(parse_remote_files("not json").empty());
    Install transfer_record;
    transfer_record.installed = 1;
    transfer_record.transfer_fingerprint = "saved fingerprint";
    transfer_record.extra_fingerprint = "the fonts'";
    const auto restored_record = parse_install(format_install(transfer_record));
    CHECK(restored_record && restored_record->extra_fingerprint == "the fonts'" && installed_over(Install{}, restored_record).extra_fingerprint == "the fonts'");
    CHECK(restored_record && matches_transfer(*restored_record, "saved fingerprint"));
    const auto legacy_record = parse_install("installed=1\ndisc=disc.cue\n");
    CHECK(legacy_record && !matches_transfer(*legacy_record, "saved fingerprint"));

    // The bundle identifier, the iOS kit's layout and the remembered install.
    CHECK(make_bundle_id("toycommander", 0x0a1b2c3du) == "io.github.qilinrecomp.toycommander.r0a1b2c3d");
    CHECK(make_bundle_id("toy_racer!", 0xffffffffu) == "io.github.qilinrecomp.toyracer.rffffffff");
    CHECK(valid_bundle_id(make_bundle_id("toyracer", 7)));
    CHECK(!valid_bundle_id("") && !valid_bundle_id("nodots") && !valid_bundle_id("a..b") && !valid_bundle_id("a.b c") && !valid_bundle_id(".a.b"));
    {
        const auto layout = kit_layout(parse_settings("cxxflags = -O2\nxcode_scheme = Other\n"), "toyracer");
        CHECK(layout.kit_library == "lib/libtoyracer_ios_kit.a" && layout.project == "xcode/QilinGame.xcodeproj" && layout.scheme == "Other");
        CHECK(layout.lifted_setting == "QILIN_LIFTED_LIB" && layout.kit_setting == "QILIN_KIT_LIB" && layout.configuration == "Release");
        CHECK(layout.entitlements_setting == "QILIN_ENTITLEMENTS" && !layout.entitlements_required);
        const auto needs = kit_layout(parse_settings("entitlements_setting = MY_ENTITLEMENTS\nentitlements_required = yes\n"), "x");
        CHECK(needs.entitlements_setting == "MY_ENTITLEMENTS" && needs.entitlements_required);
        CHECK(kit_layout(parse_settings("entitlements_required = 1\n"), "x").entitlements_required);
        CHECK(!kit_layout(parse_settings("entitlements_required = no\n"), "x").entitlements_required);
        CHECK(layout.game_library.empty());
        // A download with several games: the runtime they share, and each one's own part.
        const auto shared = kit_layout(parse_settings("kit_lib = lib/libwii_ios_kit.a\ngame_lib = lib/lib$game_ios.a\n"), "wiiplay");
        CHECK(shared.kit_library == "lib/libwii_ios_kit.a" && shared.game_library == "lib/libwiiplay_ios.a");
        CHECK(kit_layout(parse_settings("kit_lib = lib/$game/kit.a\n"), "wiisports").kit_library == "lib/wiisports/kit.a");
    }

    // Entitlements: what the kit's app asks for, and xcodebuild refusing them
    // (assumed messages: what Xcode is known to print, not taken from a run here).
    {
        const char* asked = R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<!-- a comment, as the kits' files have -->
<plist version="1.0">
<dict>
	<key>com.apple.developer.kernel.extended-virtual-addressing</key>
	<true/>
	<key>com.apple.developer.kernel.increased-memory-limit</key>
	<true/>
</dict>
</plist>
)";
        const std::vector<std::string> keys = entitlement_keys(asked);
        CHECK(keys.size() == 2 && keys[0] == "com.apple.developer.kernel.extended-virtual-addressing" &&
              keys[1] == "com.apple.developer.kernel.increased-memory-limit");
        CHECK(entitlement_names(keys) == "Extended Virtual Addressing and Increased Memory Limit");
        CHECK(entitlement_names({"a", "b", "c"}) == "a, b and c" && entitlement_names({"com.example.x"}) == "com.example.x");
        CHECK(entitlements_about_memory(keys) && !entitlements_about_memory({"com.apple.developer.icloud-services"}) && !entitlements_about_memory({}));
        CHECK(entitlement_keys("<plist version=\"1.0\"><dict/></plist>").empty());
        CHECK(entitlement_keys("<plist version=\"1.0\"><array><string>x</string></array></plist>").empty());
        CHECK(entitlement_keys("not a plist").empty());

        const char* profile_refused =
            "Signing for \"QilinGame\" requires a development team.\n"
            "/Users/x/work/ios/xcode/QilinGame.xcodeproj: error: Provisioning profile \"iOS Team Provisioning Profile: io.github.qilinrecomp.game.r1\" "
            "doesn't include the com.apple.developer.kernel.extended-virtual-addressing entitlement. (in target 'QilinGame' from project 'QilinGame')\n"
            "** BUILD FAILED **\n";
        const char* personal_team =
            "/Users/x/work/ios/xcode/QilinGame.xcodeproj: error: Personal development teams, including \"Jane Doe\", do not support the Extended "
            "Virtual Addressing and Increased Memory Limit capabilities. (in target 'QilinGame' from project 'QilinGame')\n";
        const char* other_failure =
            "ProcessProductPackaging /Users/x/work/ios/xcode/QilinGame.entitlements /Users/x/DerivedData/QilinGame.app.xcent\n"
            "error: No Account for Team \"TEAM123456\". Add a new account in Accounts settings or verify that your accounts have valid credentials.\n"
            "warning: the Extended Virtual Addressing capability isn't supported by the simulator\n"
            "** BUILD FAILED **\n";
        CHECK(entitlement_refused(profile_refused, keys));
        CHECK(entitlement_refused(personal_team, keys));
        CHECK(!entitlement_refused(other_failure, keys));
        CHECK(!entitlement_refused("", keys));
        // A refusal naming only the capability's plain name.
        CHECK(entitlement_refused("error: Your team doesn't support Increased Memory Limit.\n", keys));

        Team personal;
        personal.id = "TEAM123456";
        personal.name = "Jane Doe (Personal Team)";
        CHECK(personal.likely_free());  // only the name to go on
        personal.known_free = true;
        CHECK(!personal.likely_free());  // Xcode said paid: that wins
        Team keychain;
        keychain.id = "CORP000001";
        keychain.name = "Example Ltd";
        CHECK(!keychain.likely_free());
        keychain.known_free = keychain.free = true;
        CHECK(keychain.likely_free());
    }
    {
        Install i;
        i.installed = 1796000000;
        i.expires = 1796604800;
        i.short_lived = true;
        i.team = "TEAM123456";
        i.device = "AAAA1111-0000-0000-0000-000000000001";
        i.device_name = "Player's iPad";
        i.bundle_id = "io.github.qilinrecomp.toycommander.r0a1b2c3d";
        i.app = "/Users/x/Library/Application Support/qilin/toycommander/work/ios/DerivedData/Build/Products/Release-iphoneos/QilinGame.app";
        i.disc = "/Users/x/Discs/Toy Commander (USA).cue";
        i.without = "Extended Virtual Addressing and Increased Memory Limit";
        const auto back = parse_install(format_install(i));
        CHECK(back.has_value());
        CHECK(back && back->installed == i.installed && back->expires == i.expires && back->short_lived && back->team == i.team &&
              back->device == i.device && back->device_name == i.device_name && back->bundle_id == i.bundle_id && back->app == i.app &&
              back->disc == i.disc && back->without == i.without);
        // Installed again: the new date counts at once, and what was copied to that app on that device is still known.
        Install now = i;
        now.expires = i.expires + 604800;
        now.disc.clear();
        Install before = i;
        before.transfer_fingerprint = "copied";
        const Install over = installed_over(now, before);
        CHECK(over.expires == now.expires && over.disc == i.disc && over.transfer_fingerprint == "copied");
        before.device = "another";
        CHECK(installed_over(now, before).disc.empty() && installed_over(now, std::nullopt).expires == now.expires);
        // The disc's own files among those in Documents: a file, a folder's, and what only starts like it.
        CHECK(copy_still_there(parse_remote_files(R"({"result": [{"name": "Documents/My Disc/default.xbe", "size": 3}]})"), "/Volumes/USB/My Disc/"));
        CHECK(copy_still_there({{"game.iso", 1}}, "/Volumes/USB/game.iso") && !copy_still_there({}, "/Volumes/USB/game.iso"));
        CHECK(!copy_still_there({{"qilin/game.iso", 1}, {"game.iso.old", 1}, {"My Disc 2/a", 1}}, "/Volumes/USB/game.iso") &&
              !copy_still_there({{"My Disc 2/a", 1}}, "/x/My Disc"));
        // A record from before launcher 6 has no `without`.
        CHECK(parse_install("installed=1796000000\nteam=T\n").value_or(Install{}).without.empty());
        CHECK(!parse_install("").has_value());
        CHECK(!parse_install("installed=soon\n").has_value());
    }
}

// The window's words in other languages: every phrase whole and still in the
// code, no text of the window without one, and what messages come out as.
void test_words() {
    std::string code, window, panel;
    const auto source = [](const std::filesystem::path& path, bool comments = true) {
        std::ifstream in(path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), {});
        std::erase(text, '\r');
        for (std::size_t at = 0; !comments && (at = text.find("'\"'", at)) != std::string::npos;) text[at + 1] = ' ';  // (no text begins there)
        for (std::size_t at = 0; !comments && (at = text.find("//", at)) != std::string::npos;)  // (not an address's)
            if (at == 0 || text[at - 1] == ' ' || text[at - 1] == '\n') text.erase(at, text.find('\n', at) - at);
            else at += 2;
        for (std::size_t at = 0; (at = text.find('"', at)) != std::string::npos;) {  // literals in pieces put together
            const std::size_t next = text.find_first_not_of(" \n", at + 1);
            const bool pieces = next != std::string::npos && next > at + 1 && text[next] == '"' && text.find('\n', at) < next;
            if (pieces) text.erase(at, next - at + 1);
            else ++at;
        }
        return text;
    };
    for (const auto& entry : std::filesystem::directory_iterator(QILIN_LAUNCHER_SOURCE)) {
        const std::string name = entry.path().filename().string();
        if ((!name.ends_with(".cpp") && !name.ends_with(".hpp")) || name.find("test") != std::string::npos) continue;
        const std::string text = source(entry.path());
        if (name == "main.cpp") window = text;
        if (name.starts_with("ios_")) panel += source(entry.path(), false);
        code += text;
    }
    CHECK(window.size() > 10000);
    // An Xbox game's recompiler, whose words about a disc are in the table too (another project's has its own: not looked for there).
    const auto recompiler = std::filesystem::path(QILIN_LAUNCHER_SOURCE) / "../../../recomp/src";
    const std::string identify = source(recompiler / "identify.cpp") + source(recompiler / "xiso.cpp");
    const bool xbox = identify.find("There's no default.xbe in this folder") != std::string::npos;
    code += identify;
    // A PS3 game's downloadable content (content_check and content_unlock: Ridge Racer 7's recompiler), its words too.
    const std::string content = source(recompiler / "content.cpp") + source(recompiler / "title.cpp");
    const bool ps3_content = content.find("RPCS3 can unlock it for") != std::string::npos;
    code += content + source(recompiler / "disc_image.cpp");
    const bool ps3_folder = identify.find("The PS3's fonts weren't found either.") != std::string::npos;

    // A drive named in a message about room is in the message's language, and fits into it.
    CHECK(translate(Language::German, "Building the game needs about 2 GB free on drive C:, and it has 1 GB free.").find("drive") == std::string::npos);
    CHECK(translate(Language::Italian, "The update needs over 2 GB free on the disk holding /x, and it has 1 GB free.").find("su il") == std::string::npos);
    for (const Language language : {Language::German, Language::French, Language::Spanish, Language::Italian})
        for (const char* text : {"Building the game needs about 2 GB free on drive C:, and it has 1 GB free.", "The disk is full: drive C: has 1 GB free.",
                                 "The update needs over 2 GB free on drive C:, and it has 1 GB free.", "The update needs over 2 GB free on the disk holding /x, and it has 1 GB free."}) {
            const std::string said = translate(language, text);
            if (said.find("drive") != std::string::npos || said.find("the disk") != std::string::npos || said.find(" free") != std::string::npos)
                std::printf("English left in: %s\n", said.c_str()), ++failures;
        }
    // The troubleshooting page's table of a build that fails: its messages are looked for there, so they must be the launcher's.
    {
        std::string page = source(std::filesystem::path(QILIN_LAUNCHER_SOURCE) / "../../../docs/troubleshooting.md");
        const std::size_t from = page.find("\n## The game doesn't build"), to = from == std::string::npos ? from : page.find("\n## ", from + 4);
        page = from == std::string::npos ? std::string() : page.substr(from, to - from);
        for (std::size_t at = 0; (at = page.find("\n| \"", at)) != std::string::npos; ++at) {
            const std::string cell = page.substr(at + 3, page.find(" | ", at + 3) - at - 3);
            for (std::size_t open = cell.find('"'); open != std::string::npos;) {
                const std::size_t close = cell.find('"', open + 1);
                if (close == std::string::npos) break;
                const std::string said = cell.substr(open + 1, close - open - 1);
                if (code.find(said) == std::string::npos) std::printf("the troubleshooting page has a message the launcher hasn't: %s\n", said.c_str()), ++failures;
                open = cell.find('"', close + 1);
            }
        }
    }

    // Each button opens the chooser that can choose what it names, and only kits that name a folder are turned round.
    {
        const auto buttons = [](const Kit& kit, bool another = false) {
            std::string out;
            for (const DiscButton& b : disc_buttons(kit, another)) out += b.label + (b.folder ? " [folder]\n" : " [file]\n");
            return out;
        };
        Kit kit;
        kit.input = InputKind::Either;
        kit.extract_disc_images = true;
        kit.input_noun = "game folder";
        CHECK(buttons(kit) == "Choose your game folder [folder]\nChoose your disc image [file]\n");
        CHECK(buttons(kit, true) == "Choose another game folder [folder]\nChoose your disc image [file]\n");
        kit.input_noun = "disc";
        CHECK(buttons(kit) == "Choose your disc [file]\nChoose an extracted disc's folder [folder]\n" && buttons(kit, true) == "Choose another disc [file]\n");
        kit.extract_disc_images = false;
        CHECK(buttons(kit) == "Choose your disc [file]\nChoose a folder [folder]\n");
        kit.input = InputKind::File;
        CHECK(buttons(kit) == "Choose your disc [file]\n");
        // A refused folder: looked at again, the chooser beside it; taken, it is forgotten.
        kit.user = "data";
        RefusedDisc refused;
        const std::filesystem::path game = "games/RR7", used = "old/RR7";
        CHECK(!refused.again({}) && refused.start(kit, used) == "old" && refused.start(kit, {}).empty() && refused.start(kit, kit.discs() / "x").empty());
        refused.answered(game, false);
        CHECK(refused.again({}) == game && refused.again(used) == game && !refused.again(game) && refused.start(kit, used) == "games");
        refused.answered("else/where", false, true);  // (stopped: no answer)
        CHECK(refused.again({}) == game);
        refused.answered(game, true);
        CHECK(!refused.again({}) && refused.start(kit, used) == "old");
    }

    std::set<std::string> seen;
    bool from_recompiler = false, from_content = false, from_folder = false;
    // From the recompiler (identify) and game.txt, or with a number inside.
    const std::set<std::string_view> elsewhere = {"This is a file, not a folder. Choose the folder that holds default.xbe", "built", "This isn't the", "Can't read the", "is out (this is",
                                                  "seconds", "1 second", "minutes", "hours", "1 minute", "1 hour", "Found discs for 1 game", "0 or",
                                                  "In full screen", "In a window", "Without sound", "In stereo", "The last time it took",
                                                  "This Xbox disc image is", "This extracted disc is", "the", "release", "releases", "and", "This disc image's default.xbe is the right one",
                                                  "Europe", "Japan", "Start with the default settings",
                                                  "This is a zip archive, not a disc image: unpack it, and choose what was in it",
                                                  "This is a 7z archive, not a disc image: unpack it, and choose what was in it",
                                                  "This is a rar archive, not a disc image: unpack it, and choose what was in it", "This is a compressed disc image",
                                                  "This is an empty file: the copy or download that made it failed",
                                                  "This is an ordinary CD or DVD image, without an Xbox game partition", "Recompiling the",
                                                  // Put together from pieces by qilin identify, whose own tests see that no English is left of them.
                                                  "wasn't found in main.dol",  // (a GameCube project's recompiler)
                                                  "or another release of", "That folder can't be opened: another program may hold it, or it isn't yours to read",
                                                  "can't be read: it may be damaged. Copy the disc again",
                                                  "Use a decrypted image, or the disc's files copied to a folder (the one holding PS3_GAME). See", "RPCS3 puts it in a folder named dev_flash beside rpcs3.exe",
                                                  "RPCS3 puts it in a folder named dev_flash in your home folder's Library/Application Support/rpcs3, where it is found by itself: choose the game folder again once it is installed (or copy dev_flash into your game folder, beside PS3_GAME",
                                                  "RPCS3 puts it in a folder named dev_flash in ~/.config/rpcs3 (the Flatpak's in ~/.var/app/net.rpcs3.RPCS3/config/rpcs3), where it is found by itself: choose the game folder again once it is installed (or copy dev_flash into your game folder, beside PS3_GAME"};
    for (const LauncherPhrase& phrase : kLauncherPhrases) {
        const std::string english = with_nouns(phrase.english);
        if (!seen.insert(english).second) std::printf("twice: %s\n", english.c_str()), ++failures;
        const auto places = [](std::string_view text) {
            std::multiset<char> out;
            for (std::size_t at = next_place(text, 0); at != std::string_view::npos; at = next_place(text, at + 3)) out.insert(text[at + 1]);
            return out;
        };
        for (const char* other : phrase.other) {
            const std::string_view words = other ? other : "";
            if (words.empty() || places(words) != places(english) || words.find("{N}") != std::string_view::npos || words.find("{C}") != std::string_view::npos || words.find("{T}") != std::string_view::npos)
                std::printf("its places differ: %s -> %s\n", english.c_str(), other ? other : "(none)"), ++failures;
            // Letters the interface's fonts all have: Latin-1 (no curly quotes or dashes).
            for (const char c : words)
                if (const auto byte = static_cast<unsigned char>(c); byte > 0xC3) std::printf("a letter beyond Latin-1: %s\n", other), ++failures;
        }
        // games.sh's hints and building time
        if (english.starts_with("Choose your Xbox disc image") || english.starts_with("Choose the extracted 1.3.0 build") || english.starts_with("Choose your extracted APB ROM set") ||
            english.starts_with("Choose your disc's .cue file") || english.starts_with("Choose your disc image (") || english.starts_with("Choose your GameCube disc image") ||
            english.starts_with("Choose your Xbox ISO or XISO") || english.starts_with("Choose the .iso, raw .bin") ||
            english.starts_with("Choose your decrypted disc image") || english.starts_with("half an hour or more, longer on")) continue;
        if (english.starts_with("This Xbox disc image is {0} (")) from_recompiler = true;
        if (english == "Extracting {0}") from_recompiler = false;
        if (from_recompiler && !xbox) continue;
        // A PS3 game folder's check (Ridge Racer 7's identify and extract).
        if (english.starts_with("This download is for {0} or another release of {1}")) from_folder = true;
        const bool skip_folder = from_folder && !ps3_folder;
        if (english.starts_with("qilin extract: {0}")) from_folder = false;
        if (skip_folder) continue;
        if (english == "Unlock the music DLC with RPCS3") from_content = true;
        const bool content_end = english.starts_with("Decrypt the files in RPCS3's own window");
        const bool skip_content = from_content && !ps3_content;
        from_content = from_content && !content_end;
        if (skip_content) continue;
        static const std::regex place("\\{[0-9NCT]\\}");
        const std::string whole = phrase.english;
        for (std::sregex_token_iterator it(whole.begin(), whole.end(), place, -1), end; it != end; ++it) {
            std::string piece = it->str();
            while (!piece.empty() && std::string_view(" .,:()%-").find(piece.back()) != std::string_view::npos) piece.pop_back();
            while (!piece.empty() && std::string_view(" .,:()%-").find(piece.front()) != std::string_view::npos) piece.erase(0, 1);
            std::string literal;  // as the source has it
            for (const char c : piece) literal += c == '\\' ? "\\\\" : c == '"' ? "\\\"" : std::string(1, c);
            if (code.find(literal) == std::string::npos && !elsewhere.contains(piece))
                std::printf("not in the launcher any more: %s (%s)\n", piece.c_str(), english.c_str()), ++failures;
        }
    }

    // A whole text the window shows, with no phrase for it. (The pattern takes
    // a text's letters in runs: one by one, MSVC's regex ran out of stack.)
    static const std::regex shown("(?:\\b(?:Button|SmallButton|big_button|same_line_if_fits|Checkbox|SeparatorText|SetTooltip|wrapped|quiet)\\(|"
                                  "\\bcoloured\\(k[A-Za-z]+, |\\bTextColored\\(g_quiet, |\\b(?:state|notice|failure|crash_message|more_notice_|update_message_|scan_notice_) = |[?:] )"
                                  "\"([^\"\\\\\n]*(?:\\\\.[^\"\\\\\n]*)*)\"[),; ]");  // (on one line: a quote taken for an opening one ran on for pages, and out of stack)
    std::size_t texts = 0;
    for (std::sregex_iterator it(window.begin(), window.end(), shown), end; it != end; ++it) {
        const std::string text = (*it)[1].str();
        if (text.find('%') != std::string::npos || !std::regex_search(text, std::regex("^ *[A-Z][a-z]+"))) continue;
        if ((text.ends_with(' ') && !text.starts_with(' ')) || text.ends_with('(')) continue;  // (put together with what follows)
        if ((*it)[0].str().front() == '?' || (*it)[0].str().front() == ':') {
            if (text.find(' ') == std::string::npos && text != "Stop") continue;
            if (text.ends_with(' ') || text.starts_with(' ') || text.starts_with("Checking ") || text.starts_with("Reading ")) continue;  // a piece
        }
        ++texts;
        if (translate(Language::German, text) == text) std::printf("no translation in launcher_phrases.inc: %s\n", text.c_str()), ++failures;
    }
    CHECK(texts > 60);

    // "Play on iPad" puts its messages together from pieces: each sentence of a piece is in some phrase.
    // (Not what goes to a log, nor what is looked for in a tool's answer.)
    std::string table;
    for (const LauncherPhrase& phrase : kLauncherPhrases) {
        std::string english = with_nouns(phrase.english);
        for (std::size_t at = next_place(english, 0); at != std::string::npos; at = next_place(english, at)) english.replace(at, 3, "\n");
        table += english + "\n";
    }
    const std::set<std::string_view> not_shown = {"No space left on device", "Extended Virtual Addressing", "Increased Memory Limit",
                                                  "Increased Debugging Memory Limit", "Apple Development:", "(Personal Team)"};
    texts = 0;
    for (std::size_t at = panel.find('"'); at != std::string::npos; at = panel.find('"', at)) {
        std::size_t end = at + 1;
        while (end < panel.size() && panel[end] != '"') end += panel[end] == '\\' ? 2 : 1;
        if (end >= panel.size()) break;
        const std::string literal = panel.substr(at + 1, end - at - 1);
        const std::size_t statement = panel.find_last_of(";{}", at);
        const std::string before = panel.substr(statement + 1, at - statement - 1);
        at = end + 1;
        const std::size_t first = literal.find_first_not_of(" (");
        if (first == std::string::npos || literal[first] < 'A' || literal[first] > 'Z' || literal.find(' ', first + 1) == std::string::npos) continue;
        if (before.find("log.line(") != std::string::npos || before.ends_with("says(text, ") || before.ends_with("says(found.text, ") || not_shown.contains(literal)) continue;
        for (std::size_t from = 0; from < literal.size();) {
            const std::size_t stop = std::min(literal.find(". ", from), literal.size());
            std::string sentence = literal.substr(from, stop - from);
            from = stop + 2;
            if (const std::size_t place = sentence.find("%s"); place != std::string::npos) sentence.resize(place);
            sentence.erase(0, std::min(sentence.find_first_not_of(' '), sentence.size()));
            while (sentence.ends_with(' ') || sentence.ends_with('.')) sentence.pop_back();
            ++texts;
            if (table.find(sentence) == std::string::npos) std::printf("the iPad's panel, not in launcher_phrases.inc: %s\n", sentence.c_str()), ++failures;
        }
    }
    CHECK(texts > 100);

    CHECK(language_of("de") == Language::German && language_of("fr_CA") == Language::French && language_of("es-419") == Language::Spanish);
    CHECK(!language_of("") && !language_of("den") && !language_of("ja") && language_of("en") == Language::English);
    const auto german = [](std::string_view text) { return translate(Language::German, text); };
    CHECK(translate(Language::English, "Stop") == "Stop");
    CHECK(german("Stop") == "Anhalten");
    CHECK(german("Compiling 3 of 120, about 1 hour 5 minutes left") == "Kompilieren: 3 von 120, noch etwa 1 Stunde 5 Minuten");
    CHECK(german("Recompiling default.xbe into C++: step 1 of 2") == "default.xbe wird in C++ \xC3\xBC" "bersetzt: Schritt 1 von 2");
    // Sentences by themselves, a value in the middle translated too, and what isn't known left as it is.
    CHECK(german("The game stopped with exit code 3. Windows couldn't start it: restart the computer and play again.") ==
          "Das Spiel endete mit Code 3. Windows konnte es nicht starten: den Computer neu starten und noch einmal spielen.");
    CHECK(german(exit_advice(0xCFFFFFFFul)).starts_with("Es war eingefroren."));
    CHECK(german("Can't read D:/kit/a.o, though it is there: this account may not read it, or its drive has a fault. Unpack the download again, into a folder of your own.") ==
          "D:/kit/a.o kann nicht gelesen werden, obwohl die Datei da ist: Dieses Konto darf sie nicht lesen, oder ihr Laufwerk hat einen Fehler. "
          "Den Download noch einmal entpacken, in einen eigenen Ordner.");
    for (const unsigned long error : {4551ul, 225ul}) {  // refused by Windows: no sentence of it left in English
        const std::string why = "can't start Game.exe: " + std::string(start_refusal(error));
        const std::string said = german("The game didn't start: " + why + "." + start_advice(why));
        CHECK(said.starts_with("Das Spiel ist nicht gestartet: Game.exe l") && said.find("this computer") == std::string::npos &&
              said.find("Windows Security") == std::string::npos && said.find("found") == std::string::npos);
    }
    CHECK(german("Something nobody has translated. The update was stopped.") == "Something nobody has translated. Das Update wurde angehalten.");
    CHECK(german("A {0} in a name") == "A {0} in a name");
    // Apple's tools on a Mac, whose screen this test's own computer mostly doesn't have: every sentence.
    CHECK(german("Building the game needs Apple's command line tools: Apple's compiler, free from Apple (its licence doesn't let it come with this download). "
                 "This Mac doesn't have them yet. Install them with Apple's installer below (a few minutes), then click Check again.").starts_with("Zum Erstellen des Spiels"));
    CHECK(german("Apple's compiler (/usr/bin/clang++) doesn't start (exit code 1). Installing Apple's command line tools again usually mends that; then click Check again.")
              .find("startet nicht (") != std::string::npos);
    // "Play on iPad", which only a Mac shows: messages as they are put together, no sentence of them left in English.
    {
        using namespace qilin::launcher::ios;
        const std::string details = " The details are in work/ios/build.log (Show build.log opens it).", ipad = "Player's iPad";
        std::vector<std::string> said;
        for (const char* text : {"No space left on device", "Unable to find a destination", "Unable to find a destination: iOS 18.2 is not installed", "maximum App ID limit",
                                 "register the device", "Program License Agreement", "No Account for Team", "Xcode license", "errSecInternalComponent", "else"})
            said.push_back(build_failure(text, "TEAM123456", ipad) + details);
        for (const char* text : {"maximum number of apps", "Developer Mode", "locked", "not paired", "storage", "disconnected", "else"})
            said.push_back(install_failure(text, ipad) + details);
        said.push_back("The game is installed on " + ipad + ". But the disc wasn't seen on it (deleting the app deletes that too), and isn't at /Volumes/USB/game.iso any more "
                       "to be copied. If the game asks for it, connect its drive or choose it again, then install once more.");
        said.push_back("Copying the disc: game.iso (1 of 2, 1.0 GB of 2.0 GB)");
        said.push_back(ipad + " (iPad Air (5th generation), iPadOS 18.1, over Wi-Fi)");
        for (const std::string& text : said)
            for (const Language language : {Language::German, Language::French, Language::Spanish, Language::Italian}) {
                const std::string other = translate(language, text);
                for (const char* word : {" the ", " then ", " again", " is ", " it ", " of ", " over ", "Show "})
                    if (other.find(word) != std::string::npos) std::printf("still English (%s): %s\n", word, other.c_str()), ++failures;
            }
        CHECK(german("Works on " + ipad + " until " + date_text(2026, 11, 5, 6, 14, 3) + " (a free Apple ID's apps work for 7 days; then reinstall it: your saves stay).")
                  .starts_with("L\xC3\xA4uft auf Player's iPad bis Samstag, 5. Dezember 2026 um 14:03 Uhr (Apps"));
        CHECK(german("[to do] Your iPad (or iPhone)") == "[noch zu tun] Dein iPad (oder iPhone)");
    }
    // Other projects' recompilers' answers, which have no phrases: English as they are, not half of each.
    for (const char* text : {"This is Other Fixture (USA), disc R8QE01 revision 0.",
                             "This is Wii Sports (RSPP01), another game.", "This is {} ({}), a Wii disc.", "This is a file, not a folder.", "This is a pipe or a device, not a disc image file."})
        CHECK(german(text) == text);
    // Two of theirs that were half German.
    CHECK(german("the data folder D:/Games/data can't be made: Zugriff verweigert") == "der Datenordner D:/Games/data kann nicht angelegt werden: Zugriff verweigert");
    CHECK(german("files/opening.rel can't be made: OSLink wasn't found in main.dol.") == "files/opening.rel kann nicht angelegt werden: OSLink wurde in main.dol nicht gefunden.");
    CHECK(german("Choose your cartridge") == "Choose your cartridge");  // (a word no project has: English, not half of each)
    // Every sentence that names what the player owns, with each word a project has for it, in all four languages.
    {
        constexpr std::array<Language, 4> others{Language::German, Language::French, Language::Spanish, Language::Italian};
        const auto known = [&](const std::string& text, std::string_view english) {
            for (const Language language : others) {
                const std::string other = translate(language, text);
                bool left = other == text;
                for (const std::string_view word : {"disc ", "game folder", "ROM set", "the ", "your ", "Your ", " again", " left", "1 second ", "1 second.", "seconds", "hour "})
                    if (text.find(word) != std::string::npos && other.find(word) != std::string::npos) left = true;
                if (left && !(english == "{C}" || english == "{C}: {0}")) std::printf("still English: %s -> %s\n", text.c_str(), other.c_str()), ++failures;
                else if (left && language != Language::German) std::printf("still English: %s\n", text.c_str()), ++failures;
            }
        };
        int sentences = 0;
        const auto filled = [](std::string text) {
            for (std::size_t at = next_place(text, 0); at != std::string::npos; at = next_place(text, at)) text.replace(at, 3, "X" + std::string(1, text[at + 1]));
            return text;
        };
        for (const LauncherPhrase& phrase : kLauncherPhrases) {
            const std::string_view english = phrase.english;
            if (english.find("{N}") != std::string_view::npos || english.find("{C}") != std::string_view::npos)
                for (const char* noun : {"disc", "game folder", "ROM set"}) known(filled(with_nouns(english, noun)), english), ++sentences;
            if (english.find("{T}") != std::string_view::npos)
                for (const char* thing : {"disc image or folder", "file or folder", "file", "folder"}) known(filled(with_nouns(english, kNoun, thing)), english), ++sentences;
        }
        CHECK(sentences > 110);
        // The first screen of the three projects with a word of their own.
        const std::pair<const char*, const char*> hints[] = {
            {"game folder", "Choose the extracted 1.3.0 build (exefs and romfs), its collection folder, or the folder holding your NSP files and console keys."},
            {"game folder", "Choose your decrypted disc image (.iso, or the first part of a split one), with your RPCS3 folder beside it, or the folder holding PS3_GAME, copied from your "
                            "disc, with the EBOOT.elf RPCS3 decrypts (Utilities > Decrypt PS3 Binaries) in PS3_GAME/USRDIR beside EBOOT.BIN (made for you when RPCS3 is found with the PS3 fonts)."},
            {"ROM set", "Choose your extracted APB ROM set. For an alternate set, select its folder beside or inside the extracted apb folder."},
            {"disc", "Choose your disc's .cue file (with its .bin tracks beside it), its .gdi or its .chd."},
            {"disc", "Choose your disc image (.iso, .gcm, .ciso, .gcz, .rvz or .wia, also in a .zip or .7z), or the folder you extracted the disc into (the one holding sys and "
                     "files). It is read by this download on this computer; nothing is uploaded."},
            {"disc", "Choose your Xbox disc image (.iso or .xiso), the extracted default.xbe, or the folder containing default.xbe and the Packages and Video folders. Disc images "
                     "are extracted locally on first use."},
            {"disc", "Choose your GameCube disc image, its extracted folder, or sys/main.dol inside that folder."},
            {"disc", "Choose your disc image (.wbfs, .iso, .rvz, .wia, .gcz or .ciso), or the folder you extracted the disc into (the one holding sys and either files or root, or "
                     "the DATA folder inside it), or sys/main.dol inside the extracted disc. Nothing is uploaded: an .rvz or .wia image is read by this download, the others by "
                     "Dolphin's disc tool."},
            {"disc", "Choose your Xbox ISO or XISO, the extracted default.xbe, or the folder containing default.xbe and the disc files. Disc images are extracted locally on first use."},
            {"disc", "Choose the .iso, raw .bin or single-track .cue of your Tokyo Bus Guide or Tokyo Bus Guide 2 disc."}};
        for (const auto& [noun, hint] : hints) known("This download builds the game from your own " + std::string(noun) + ": Game, ABC-1. " + hint, "");
        known("Building the game from your game folder. This happens once (and after an update): half an hour or more, longer on a slower PC or one busy with other work.", "");
        // What a build with bad luck says, and the disk's page.
        for (const char* text : {"Can't move the game into D:\\Games\\work: access denied. Another program is holding it, most often an antivirus that is still reading it: wait a "
                                 "moment, then try again. What was compiled is kept.",
                                 "The new game can't be read back (locked). What was compiled is kept.", "The game was put together, but its program is gone again.",
                                 "This download's folder can't be reached any more (E:\\Games\\kit). If it is on a drive that was taken out, connect it again, then try again: "
                                 "what was compiled is kept.",
                                 "This download itself: 700 MB.", "Left beside this download by updates that didn't finish: 1.4 GB. The version before is in there: it isn't "
                                 "needed once this one starts the game.", "Remove what they left", "Not everything could be removed (files of this download are missing: repair it first).",
                                 "Not everything could be removed (files of this download are damaged: repair it first)."})
            known(text, "");
        // Sentences put together with a time: a download's, and each kind of duration.
        for (const double left : {20.0, 61.0, 300.0, 3600.0, 3700.0, 5400.0, 7300.0}) known("Downloading 58 MB of 177 MB, " + time_left_text(left), "");
        for (const std::int64_t seconds : {1, 54, 90, 372, 3600, 3660, 3900, 7300}) {
            known("Building for " + duration_text(seconds) + " so far.", "");
            known("The game is built: it took " + duration_text(seconds) + ".", "");
            known("Building the game from your disc. This happens once (and after an update): the last time it took " + duration_text(seconds) + " here.", "");
        }
        CHECK(german("Downloading 58 MB of 177 MB, less than a minute left") == "58 MB von 177 MB heruntergeladen, weniger als eine Minute");
        CHECK(german("Building for 54 seconds so far.").find("54 Sekunden") != std::string::npos);
        // No row twice, none without its places, no letter the fonts don't have.
        std::set<std::string> rows;
        for (const LauncherPhrase& phrase : kLauncherPhrases) rows.insert(with_nouns(phrase.english));
        for (const LauncherNounPhrase& phrase : kLauncherNounPhrases) {
            if (!rows.insert(with_nouns(phrase.english, phrase.word, phrase.word)).second) std::printf("twice: %s (%s)\n", phrase.english, phrase.word), ++failures;
            if (std::ranges::none_of(kLauncherPhrases, [&](const LauncherPhrase& base) { return std::string_view(base.english) == phrase.english; }))
                std::printf("not in launcher_phrases.inc: %s\n", phrase.english), ++failures;
            const auto places = [](std::string_view text) {
                std::multiset<char> out;
                for (std::size_t at = next_place(text, 0); at != std::string_view::npos; at = next_place(text, at + 3)) out.insert(text[at + 1]);
                return out;
            };
            for (const std::string_view other : phrase.other)
                if (other.empty() || places(other) != places(phrase.english) || std::ranges::any_of(other, [](char c) { return static_cast<unsigned char>(c) > 0xC3; }))
                    std::printf("its places or letters: %s (%s)\n", phrase.english, phrase.word), ++failures;
        }
    }
    CHECK(translate(Language::French, "Building the game from your disc. This happens once (and after an update): a few minutes, up to 15 on a slower computer.")
              .find("quelques minutes") != std::string::npos);
    // What the recompiler answers to a wrong disc, in one piece: no sentence of it left in English.
    CHECK(german("This Xbox disc image is Halo (USA, MS-004, version 1), not Grabbed by the Ghoulies. This download supports the USA and Europe releases of "
                 "Grabbed by the Ghoulies (MS-083).") ==
          "Dieses Xbox-Disc-Image ist Halo (USA, MS-004, Version 1), nicht Grabbed by the Ghoulies. Dieser Download ist f\xC3\xBCr die Ausgaben USA und "
          "Europa von Grabbed by the Ghoulies (MS-083).");
    CHECK(german("Can't open this Xbox disc image: bundles/a.bdl (sector 5, 9 bytes) is outside the image. The image is damaged or cut short: make a new "
                 "copy of your disc.").find("The ") == std::string::npos);
    for (const char* text : {"game.iso can't be read to its end (can't read E:\\game.iso). If its drive was taken out, connect it again; else copy the image to this "
                             "computer's own drive. Then choose it again. If the copy fails too, make the image again from your disc.",
                             "What comes out of game.iso couldn't all be written to D:: the drive is full, or was taken out. It needs about 4.7 GB free there: "
                             "make room and choose the image again.",
                             "Can't read the whole disc (can't open E:\\a.bdl). If its drive was taken out, connect it again and try again; else choose your disc again."}) {
        const std::string said = german(text);
        CHECK(said.find("drive") == std::string::npos && said.find("can't") == std::string::npos && said.find("again") == std::string::npos);
    }
    CHECK(german("Extracting my.iso and building the game needs about 5.0 GB free on C:. Make room and choose it again.").find("Extracting") == std::string::npos);
}

// The window read aloud: what is new, the focused control, a bar's tenths.
void test_read_aloud() {
    ReadAloud r;
    const auto frame = [&r](std::vector<std::string> lines, std::string item, float bar, std::uint64_t now) {
        r.begin();
        for (const std::string& line : lines) r.line(line);
        if (!item.empty()) r.item(item);
        if (bar >= 0) r.progress(bar, "Compiling");
        return r.end(now);
    };
    CHECK(frame({"Ready"}, "Play", -1, 0).empty());  // (off)
    r.set(true);
    auto said = frame({"Ghoulies", "Ready"}, "", -1, 1000);
    CHECK(said.size() == 1 && said[0].now && said[0].text == "Ghoulies\nReady");
    said = frame({"Ghoulies", "Ready"}, "  Play  ", -1, 1016);
    CHECK(said.size() == 1 && !said[0].now && said[0].text == "Play");  // (after the page's own text)
    CHECK(frame({"Ghoulies", "Ready"}, "Play", -1, 1032).empty());
    said = frame({"Ghoulies", "Ready"}, "More", -1, 3000);
    CHECK(said.size() == 1 && said[0].now && said[0].text == "More");
    // A line that only counts is the same one; a bar is said at each tenth.
    said = frame({"Building for 1 minute so far."}, "Stop", 0.11f, 4000);
    CHECK(said.size() == 3 && said[1].text == "11%. Compiling" && said[2].text == "Stop");
    CHECK(frame({"Building for 2 minutes so far."}, "Stop", 0.19f, 9000).size() == 1);  // (one minute, two minutes)
    CHECK(frame({"Building for 3 minutes so far."}, "Stop", 0.19f, 9500).empty());
    said = frame({"Building for 3 minutes so far."}, "Stop", 0.2f, 9600);
    CHECK(said.size() == 1 && !said[0].now && said[0].text.starts_with("20%"));
}

// ---- The shared track sheet cases (disc_sheet_vectors.txt; the Android app's test reads them too) ----

// A case's field as bytes: \n \r \t \\ and \xHH.
std::string unescape(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\\' || i + 1 == text.size()) {
            out += text[i];
            continue;
        }
        const char e = text[++i];
        if (e == 'n') out += '\n';
        else if (e == 'r') out += '\r';
        else if (e == 't') out += '\t';
        else if (e == 'x' && i + 2 < text.size()) {
            const auto hex = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
            out += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 2;
        } else {
            out += e;
        }
    }
    return out;
}

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> out;
    for (std::size_t start = 0;;) {
        const std::size_t end = text.find(separator, start);
        out.emplace_back(text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        if (end == std::string_view::npos) return out;
        start = end + 1;
    }
}

// "!" for a refusal, else the files (and before them "<tracks>:" for the parse), joined by '|'.
std::string shown(const std::vector<std::string>& files) {
    std::string out;
    for (const std::string& f : files) out += (out.empty() ? "" : "|") + f;
    return out;
}

std::string expected_files(std::string_view field) {
    std::vector<std::string> files;
    for (const std::string& f : split(field, '|')) files.push_back(unescape(f));
    return shown(files);
}

void test_sheet(const char* vectors) {
    std::ifstream in(vectors ? vectors : "", std::ios::binary);
    CHECK(in.good());
    std::string line;
    int cases = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const auto fields = split(line, '\t');
        if (fields.size() != 5 || (fields[0] != "cue" && fields[0] != "gdi")) {
            std::printf("FAILED: a malformed case: %s\n", line.c_str());
            ++failures;
            continue;
        }
        ++cases;
        const bool gdi = fields[0] == "gdi";
        const std::string sheet = unescape(fields[3]);
        const auto parsed = qilin::disc_sheet::parse(sheet, gdi ? qilin::disc_sheet::Kind::gdi : qilin::disc_sheet::Kind::cue);
        const std::string got_parse = parsed ? std::to_string(parsed->tracks.size()) + ":" + shown(parsed->files) : "!";
        std::string want_parse = fields[1];
        if (want_parse != "!") {
            const auto colon = want_parse.find(':');
            want_parse = want_parse.substr(0, colon + 1) + expected_files(std::string_view(want_parse).substr(colon + 1));
        }
        if (got_parse != want_parse) {
            std::printf("FAILED: %s (%s): read as %s%s%s\n", fields[4].c_str(), fields[0].c_str(), got_parse.c_str(),
                        parsed ? "" : ", ", parsed ? "" : parsed.error().c_str());
            ++failures;
        }
        const auto copied = disc_files(gdi ? "disc.gdi" : "disc.cue", sheet);
        std::string got_copy = "!";
        if (copied) got_copy = shown(std::vector<std::string>(copied->begin() + 1, copied->end()));
        const std::string want_copy = fields[2] == "!" ? "!" : fields[2] == "=" && parsed ? shown(parsed->files) : expected_files(fields[2]);
        if (got_copy != want_copy) {
            std::printf("FAILED: %s (%s): copied as %s%s%s\n", fields[4].c_str(), fields[0].c_str(), got_copy.c_str(),
                        copied ? "" : ", ", copied ? "" : copied.error().c_str());
            ++failures;
        }
    }
    CHECK(cases >= 50);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view which = argc > 1 ? argv[1] : "";
    if (which.empty() || which == "json") test_json();
    if (which.empty() || which == "version") test_version();
    if (which.empty() || which == "kit") test_kit();
    if (which.empty() || which == "ios") test_ios();
    if (which.empty() || which == "words") test_words(), test_read_aloud();
    if (which == "sheet") test_sheet(argc > 2 ? argv[2] : nullptr);
    if (failures) {
        std::printf("%d failed\n", failures);
        return 1;
    }
    std::printf("launcher tests (%s): passed\n", which.empty() ? "all" : argv[1]);
    return 0;
}
