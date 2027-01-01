// The settings menu's words in five languages (menu_text.hpp): every phrase the code shows has a line in
// menu_phrases_shared.inc or menu_phrases.inc, its places match and the menu's font has its letters; what
// menu_phrases.inc has, the code says. A failure names the phrase. Run with the folder of the menu's
// sources, then the folders of the others whose messages it shows. (The menu layout test draws the
// pages; the Wii games' projects have the same test for theirs.)
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include "menu_text.hpp"
#include "menu_widgets.hpp"

namespace {
namespace text = qilin::text;
using text::kLanguages;
using text::kPhrases;
using text::Language;
constexpr text::Phrase kOwn[] = {
#include "menu_phrases.inc"
};
int g_failures = 0;
void fail(const std::string& what) {
    std::printf("FAIL %s\n", what.c_str());
    ++g_failures;
}
void check(bool ok, const char* what) {
    if (!ok) fail(what);
}

// A source's texts: each literal, those put together from pieces whole, with the line it begins on, the
// code before it, and whether only a desktop build has it.
struct Literal {
    std::string text, before;
    std::size_t line = 0;
    bool desktop = false;
};
std::vector<Literal> literals(const std::string& code) {
    std::vector<Literal> out;
    std::vector<std::pair<bool, bool>> conditions;  // of each #if around: its branch is the desktop's; its #else is
    std::string since;  // the code since the last literal, comments left out
    std::size_t line = 1;
    bool line_start = true;
    for (std::size_t i = 0; i < code.size();) {
        const char c = code[i];
        if (c == '\n') {
            ++line, line_start = true, ++i;
            since += ' ';
        } else if (line_start && c == '#') {
            const std::size_t end = std::min(code.find('\n', i), code.size());
            const std::string directive = code.substr(i, end - i);
            if (directive.starts_with("#if")) {
                const bool desktop = directive.find("!defined(QILIN_MENU_HANDHELD)") != std::string::npos || directive.find("_WIN32") != std::string::npos;
                conditions.emplace_back(desktop, directive.find(" defined(QILIN_MENU_HANDHELD)") != std::string::npos);
            } else if (directive.starts_with("#else") && !conditions.empty()) {
                conditions.back().first = conditions.back().second;
            } else if (directive.starts_with("#endif") && !conditions.empty()) {
                conditions.pop_back();
            }
            i = end;
        } else if (code.compare(i, 2, "//") == 0) {
            i = std::min(code.find('\n', i), code.size());
        } else if (c == '\'' ) {
            i += code[i + 1] == '\\' ? 4 : 3;
            since += "' '", line_start = false;
        } else if (c == '"') {
            std::string text;
            for (++i; i < code.size() && code[i] != '"'; ++i) {
                if (code[i] != '\\') {
                    text += code[i];
                    continue;
                }
                ++i;
                text += code[i] == 'n' ? '\n' : code[i];
            }
            ++i, line_start = false;
            if (!out.empty() && since.find_first_not_of(' ') == std::string::npos) {
                out.back().text += text;
            } else {
                Literal found{std::move(text), since, line, false};
                for (const auto& [desktop, otherwise] : conditions) found.desktop = found.desktop || desktop;
                out.push_back(std::move(found));
            }
            since.clear();
        } else {
            if (c != ' ' && c != '\t') line_start = false;
            since += c, ++i;
        }
    }
    return out;
}
std::string source(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    std::erase(text, '\r');
    if (text.empty()) fail("can't read " + path.string());
    return text;
}

// printf's places as the table has them: "Player %u" is "Player {0}", "100%%" is "100%".
std::string with_places(std::string_view format) {
    std::string out;
    int place = 0;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%') {
            out += format[i];
        } else if (i + 1 < format.size() && format[i + 1] == '%') {
            out += '%', ++i;
        } else {
            const std::size_t end = format.find_first_of("cdfgsuxX", i);
            if (end == std::string_view::npos) return std::string(format);
            out += "{" + std::to_string(place++) + "}", i = end;
        }
    }
    return out;
}
std::multiset<std::string> places(std::string_view text) {
    std::multiset<std::string> out;
    for (std::size_t at = text::next_place(text, 0); at != std::string_view::npos; at = text::next_place(text, at + 3))
        out.insert(std::string(text.substr(at, 3)));
    return out;
}
// Whether a text has a word to translate, its places and a widget's name (##) left out.
bool has_words(std::string_view text) {
    int run = 0;
    text = text.substr(0, text.find("##"));
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        run = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ? run + 1 : 0;
        if (run == 2) return true;
    }
    return false;
}
// Whether every line and sentence of a message has a phrase.
bool covered(std::string_view text) {
    while (text.starts_with(' ') || text.starts_with('\n') || text.starts_with(". ")) text.remove_prefix(1);
    if (!has_words(text) || text::translate_one(Language::German, text, 0)) return true;
    for (const std::string_view end : {std::string_view("\n"), std::string_view(". "), std::string_view("? ")})
        if (const std::size_t at = text.find(end); at != std::string_view::npos)
            return covered(text.substr(0, at + (end == "\n" ? 0 : 1))) && covered(text.substr(at + end.size()));
    return false;
}
// Whether `piece` stands in a phrase beside a value: the code puts that message together from pieces.
// (With a value in it, its longest part.)
bool in_a_phrase(std::string_view words) {
    std::string_view piece = words;
    for (std::size_t from = 0, longest = 0; from <= words.size();) {
        const std::size_t at = text::next_place(words, from), end = at == std::string_view::npos ? words.size() : at;
        if (end - from > longest) longest = end - from, piece = words.substr(from, longest);
        if (at == std::string_view::npos) break;
        from = at + 3;
    }
    return piece.size() >= 5 && std::ranges::any_of(kPhrases, [&](const text::Phrase& phrase) {
        const std::string_view english = phrase.english;
        return text::next_place(english, 0) != std::string_view::npos && english.find(piece) != std::string_view::npos;
    });
}

// Whether each line of a message's piece, and each sentence in it, is a phrase or stands in one. (One word alone is a file's name.)
bool pieces_known(std::string_view text) {
    if (const std::size_t line = text.find('\n'); line != std::string_view::npos) return pieces_known(text.substr(0, line)) && pieces_known(text.substr(line + 1));
    while (text.starts_with("  ")) text.remove_prefix(1);
    const std::string_view trimmed = text.substr(text.starts_with(' ') ? 1 : 0);
    if (!has_words(text) || trimmed.find(' ') == std::string_view::npos) return true;
    if (covered(text) || in_a_phrase(text) || in_a_phrase(trimmed)) return true;
    const std::size_t end = text::sentence_end(text, 0);
    return end != std::string_view::npos && pieces_known(text.substr(0, end + 1)) && pieces_known(text.substr(end + 2));
}

void test_table() {
    std::set<std::string_view> seen;
    ImFont* font = ImGui::GetFont();
    for (const text::Phrase& phrase : kPhrases) {
        if (!seen.insert(phrase.english).second) fail(std::string("twice in menu_phrases.inc: ") + phrase.english);
        for (std::size_t i = 0; i < phrase.other.size(); ++i) {
            const std::string where = std::string(kLanguages[i + 1].name) + ": " + phrase.english;
            const std::string_view words = phrase.other[i] ? phrase.other[i] : "";
            if (words.empty()) {
                fail("no translation, " + where);
                continue;
            }
            const auto kinds = [](std::string_view text) { return places(with_places(text)); };
            // (A slider's format keeps its %d, everything else has numbered places.)
            const bool format = std::string_view(phrase.english).find("%d") != std::string_view::npos;
            if (format ? kinds(words) != kinds(phrase.english) : places(words) != places(phrase.english)) fail("its places don't match, " + where);
            for (const char* at = words.data(); at < words.data() + words.size();) {
                unsigned letter = static_cast<unsigned char>(*at++);
                if (letter >= 0xC0) {
                    int more = letter >= 0xF0 ? 3 : letter >= 0xE0 ? 2 : 1;
                    letter &= 0x3Fu >> more;
                    for (; more && at < words.data() + words.size(); --more) letter = letter << 6 | (static_cast<unsigned char>(*at++) & 0x3Fu);
                }
                if (!font->IsGlyphInFont(static_cast<ImWchar>(letter))) fail("the menu's font has no U+" + std::to_string(letter) + " (decimal), " + where);
            }
        }
    }
    for (const auto& language : kLanguages)
        for (const char* at = language.name; *at; ++at)
            if (static_cast<unsigned char>(*at) > 0xC3) fail(std::string("a language's name beyond Latin-1: ") + language.name);
}

// The sources of `folder`, their texts one after another as the table has them.
std::string texts_of(const std::filesystem::path& folder) {
    std::string all;
    std::error_code ec;
    for (const auto& each : std::filesystem::recursive_directory_iterator(folder, ec)) {
        const std::string name = each.path().filename().string();
        if ((!name.ends_with(".cpp") && !name.ends_with(".hpp")) || name == "menu_text.hpp") continue;
        for (const Literal& literal : literals(source(each.path()))) all += with_places(literal.text) + "\n";
    }
    return all;
}

void test_code(const std::filesystem::path& folder, const std::vector<std::filesystem::path>& others) {
    // What of the menus' texts nobody reads on screen: files' names, ImGui's names, a report's text (it
    // stays English).
    const std::set<std::string_view> unseen = {
        "SELECT", "START", "The ", "file://", "screenshots", "captures", "capture-", "save-history", "dev_hdd0", "pages", "bindings", ".tar", ".png", ").png", "/frame_", "/ridgeracer7.ini",
        "/ridgeracer7.log", "ridgeracer7.log", "/info.txt", "Ridge Racer 7 ", "Ridge Racer 7 QilinRecomp ", "unknown", "unknown time", "%d ms", "UTC%c%d:%02d",
        "off", "native", "quality", "balanced", "performance", "auto", "edges", "middle", "stretched", "original", "custom", "cross", "circle",
        "ridgeracer7.crash.log", "PLAYSTATION", "Network", "frames captured: ", " (the settings menu was open: the paused picture)\n",
        " (the game stopped drawing before capture completed)\n", "frames shown so far: ",
        "%.1f fps (%.2f ms), 1%% low %.1f, 0.1%% low %.1f, worst %.1f ms over %zu frames",
        };
    std::string all = texts_of(folder);
    for (const std::filesystem::path& other : others) all += texts_of(other);
    std::size_t shown = 0;
    for (const char* name : {"menu.cpp"}) {
        if (!std::filesystem::exists(folder / name)) continue;
        for (const Literal& each : literals(source(folder / name))) {
            const std::string_view before = each.before;
            const auto in = [&](const char* call) { return before.ends_with(call); };
            if (in("log(") || in("fprintf(stderr, ") || in("#include ") || in("load(") || unseen.contains(each.text)) continue;
            if (in("::ImGui::Text(") || each.text.starts_with("qilin_run: ")) continue;  // figures alone; the log's
            if (each.text.starts_with('.') && each.text.find(' ') == std::string::npos) continue;  // a file's ending
            if (each.text.starts_with('/') && each.text.find(' ') == std::string::npos) continue;
            if (!has_words(with_places(each.text))) continue;
            ++shown;
            const std::string_view words = std::string_view(each.text).substr(0, each.text.find("##"));
            if (!covered(words) && !covered(with_places(words)) && !in_a_phrase(with_places(words)))
                fail(std::string("no phrase for ") + name + " line " + std::to_string(each.line) + ": " + with_places(words));
        }
    }
    check(shown > 130, "the menu's texts are found");
    // And what the saves and the disc's files say by themselves.
    for (const char* name : {"savedata.cpp", "fs.cpp"})
        for (const Literal& each : literals(source(folder / name)))
            if ((each.before.ends_with("add_player_note(") || each.before.ends_with("tell_of_disc(")) && !covered(each.text) && !in_a_phrase(with_places(each.text)))
                fail(std::string("no phrase for ") + name + " line " + std::to_string(each.line) + ": " + each.text);
    // And what is said of the controllers.
    for (const Literal& each : literals(source(folder / "pad_words_said.hpp")))
        if (!each.before.ends_with("#include ") && has_words(each.text) && !covered(each.text) && !in_a_phrase(with_places(each.text)))
            fail("no phrase for pad_words_said.hpp line " + std::to_string(each.line) + ": " + each.text);
    // The saves another program holds or the disk didn't take, and what is said as the game starts, in pieces with values between.
    for (const auto& [name, call] : {std::pair("held_save.hpp", "say("), std::pair("main.cpp", "problems.push_back("), std::pair("main.cpp", "problems->push_back("),
                                     std::pair("settings.cpp", "problems->push_back("), std::pair("save_files.cpp", "said.push_back(")}) {
        if (!std::filesystem::exists(folder / name)) continue;
        bool inside = false;
        for (const Literal& each : literals(source(folder / name))) {
            const std::size_t end = each.before.rfind(';'), from = end == std::string::npos ? 0 : end;
            inside = (inside && end == std::string::npos) || each.before.find(call, from) != std::string::npos;
            if (inside && !pieces_known(each.text)) fail(std::string("no phrase for ") + name + " line " + std::to_string(each.line) + ": " + each.text);
        }
    }
    // The notices the main loop says through the menu (those it also takes back have a name: ..._text).
    if (std::filesystem::exists(folder / "main.cpp"))
        for (const Literal& each : literals(source(folder / "main.cpp")))
            if ((each.before.ends_with("notify(") || std::string_view(each.before).substr(0, each.before.find_last_not_of(' ') + 1).ends_with("_text =") || each.before.ends_with("pause_for(") || each.before.ends_with("pause_note(away ? ")) &&
                !covered(each.text) && !in_a_phrase(with_places(each.text)))
                fail("no phrase for main.cpp line " + std::to_string(each.line) + ": " + each.text);
    // A phrase of this project's own that the code no longer says: the longest piece between its places.
    // (A message made from pieces has them apart in the source: 14 letters in a row are enough.)
    for (const text::Phrase& phrase : kOwn) {
        const std::string_view english = phrase.english;
        std::string_view longest;
        for (std::size_t from = 0; from <= english.size();) {
            const std::size_t at = text::next_place(english, from);
            const std::string_view piece = english.substr(from, at == std::string_view::npos ? at : at - from);
            if (piece.size() > longest.size()) longest = piece;
            if (at == std::string_view::npos) break;
            from = at + 3;
        }
        // (What stands in brackets is put together from its words.)
        while (longest.starts_with(' ') || longest.starts_with('(')) longest.remove_prefix(1);
        while (longest.ends_with(' ') || longest.ends_with(')') || longest.ends_with(';')) longest.remove_suffix(1);
        // (A copy's label, whose words save_files.cpp puts in the middle: ", " + how + " ".)
        bool said = all.find(longest) != std::string::npos || english == "{0}, deleted {1}" || english == "{0}, replaced {1}";
        for (std::size_t from = 0; !said && from + 14 <= longest.size(); ++from) said = all.find(longest.substr(from, 14)) != std::string::npos;
        if (!said) fail(std::string("in menu_phrases.inc but no longer in the code: ") + phrase.english);
    }
}

// Whole messages as they are shown.
void test_messages() {
    const auto is = [](const char* english, const char* want) {
        const std::string got = text::translate(Language::German, english);
        if (got != want) fail(std::string("\"") + got + "\" should be \"" + want + "\"");
    };
    using text::language_of;
    check(language_of("de_AT") == Language::German && language_of("es-419") == Language::Spanish && !language_of("ja") && !language_of("den"), "language_of");
    check(text::translate(Language::English, "Close") == "Close", "English is left as it is");
    // (ImGui shows a label up to its first ##.)
    check(qilin::widgets::named("#").starts_with("# ##"), "a key called # has its name on its button");
    is("Screenshot: C:/Bilder/1.png", "Bildschirmfoto: C:/Bilder/1.png");
    is("Captured for a report: C:/x", "Für einen Bericht aufgezeichnet: C:/x");
    is("RACE, found in RPCS3, saved 2026-12-22 18:04:05", "RACE, in RPCS3 gefunden, gespeichert 2026-12-22 18:04:05");
    is("F1 or Esc (controller: Back + Start): settings.\nAccelerate: Cross (key Z), brake: Square (no key) (the game's controller configuration A)",
       "F1 oder Esc (Controller: Back + Start): Einstellungen.\nGas: Kreuz (Taste Z), Bremse: Quadrat (keine Taste) (Controller-Belegung A des Spiels)");
    is("Shift up: R1 (W; Pad RB), down: L1 (Q; Pad LB). Menus: Cross (Z; Pad A) to confirm, Circle (X; Pad B) to go back.",
       "Hochschalten: R1 (W; Pad RB), herunter: L1 (Q; Pad LB). Menüs: Kreuz (Z; Pad A) bestätigt, Kreis (X; Pad B) geht zurück.");
    is("ridgeracer7.ini: 2 lines didn't read and went back to the default:\n  line 3: vsync is true or false\n  ... (the log has the rest)",
       "ridgeracer7.ini: 2 Zeilen waren nicht lesbar und stehen wieder auf dem Standard:\n  line 3: vsync ist true oder false\n  ... (der Rest steht im Protokoll)");
    is("This graphics device cannot use the requested render resolution. Using 2x.",
       "Dieses Grafikgerät kann die gewünschte Renderauflösung nicht nutzen. Es wird 2x verwendet.");
    is("phone.zip can't be used: it is damaged, or wasn't copied whole.", "phone.zip ist nicht verwendbar: beschädigt oder nicht ganz kopiert.");
    is("Play Data, User, 120.5km/74.9mi (BLJS10001GAME), in phone.zip, saved 2026-12-30 18:04:06",
       "Play Data, User, 120.5km/74.9mi (BLJS10001GAME), in phone.zip, gespeichert 2026-12-30 18:04:06");
    is("It takes the place of Play Data, User, 120.5km/74.9mi (BLJS10001GAME), saved 2026-12-24 18:03:22. That one is kept as a copy first.",
       "Er ersetzt Play Data, User, 120.5km/74.9mi (BLJS10001GAME), gespeichert 2026-12-24 18:03:22. Der bleibt vorher als Kopie erhalten.");
    is("phone.zip, BLJS10001GAME can't be used: it has a name no save of this game has.",
       "phone.zip, BLJS10001GAME ist nicht verwendbar: mit einem Namen, den kein Spielstand dieses Spiels hat.");
    is("A controller was disconnected: the game is paused. Connect it again, then close this menu.",
       "Ein Controller wurde getrennt: Das Spiel ist angehalten. Verbinde ihn wieder und schließe dann dieses Menü.");
    is("The data folder C:/x can't be written (Permission denied):\n  nothing of this run is kept (saves, settings, the pipelines made).",
       "Der Datenordner C:/x ist nicht beschreibbar (Permission denied):\n  Von diesem Lauf bleibt nichts erhalten (Spielstände, Einstellungen, angelegte Pipelines).");
    is("A, B and C can't be saved: another program (a virus scanner, a cloud folder or a backup, say) is using them.\nThe saves from before are kept.",
       "A, B und C können nicht gespeichert werden: Ein anderes Programm (etwa Virenscanner, Cloud-Ordner oder Backup) benutzt die Spielstände.\nDie Spielstände von vorher bleiben.");
    is("A couldn't be saved (No space left on device).\nMake room on the drive, or see that the game's data folder can be written, and save again.",
       "A konnte nicht gespeichert werden (No space left on device).\nSchaffe Platz auf dem Laufwerk oder sorge dafür, dass der Datenordner des Spiels beschreibbar ist, und speichere noch einmal.");
    is("DualSense was disconnected.", "DualSense wurde getrennt.");
    is("Left Shift moved here from X.", "Umschalt links wurde von \"X\" hierher verschoben.");
    is("R moved here from X. X has nothing to press it now.", "R wurde von \"X\" hierher verschoben. X hat jetzt keine Taste mehr.");
}

// The names on the player's controller stand in for an Xbox 360 pad's (pad_words.hpp).
void test_button_names() {
    namespace say = qilin::text;
    static constexpr say::ButtonWords kPad{"Create + Options", {"Cross", nullptr, nullptr, nullptr}};
    const Language before = say::g_language.exchange(Language::English);
    say::g_buttons = &kPad;
    check(say::say("(controller: Back + Start)") == "(controller: Create + Options)", "a controller's own Back and Start");
    check(say::say("Pad A") == "Pad Cross" && say::say("Pad B") == "Pad B" && say::say("Pad Back") == "Pad Back", "a controller's own letters");
    static constexpr say::ButtonWords kOwnNames{"Create + Options", {"Cross", nullptr, nullptr, nullptr}, "Create", "Options", {"L1", "R1", "L2", "R2"}};
    say::g_buttons = &kOwnNames;
    check(say::say("Pad LB, Pad RT (Pad Back) Pad Start.") == "Pad L1, Pad R2 (Pad Create) Pad Options.", "a controller's own shoulders, Back and Start");
    check(say::say("Pad Left, Pad Alpha") == "Pad Left, Pad Alpha", "no other word is taken for one");
    say::g_buttons = &kPad;
    say::g_language = Language::German;
    check(say::say("Pad A") == "Pad Kreuz", "a controller's own letters in German");
    say::g_buttons = nullptr;
    check(say::say("Back + Start") == "Back + Start", "an Xbox 360 pad's names");
    say::g_language = before;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: %s <the menu's sources> [other sources...]\n", argv[0]);
        return 2;
    }
    // The menu's font and style as Menu's scale_style has them, with nothing drawn.
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr, io.LogFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    io.DisplaySize = ImVec2(640, 360);
    ImGuiStyle style;
    style.ScaleAllSizes(1.25f);
    style.FontScaleMain = 1.25f;
    ImGui::GetStyle() = style;
    ImGui::NewFrame();
    const std::filesystem::path folder = argv[1];
    test_table();
    test_code(folder, {argv + 2, argv + argc});
    test_messages();
    test_button_names();
    ImGui::EndFrame();
    ImGui::DestroyContext();
    std::printf("%s: %zu phrases\n", g_failures ? "FAILED" : "ok", std::size(kPhrases));
    return g_failures ? 1 : 0;
}
