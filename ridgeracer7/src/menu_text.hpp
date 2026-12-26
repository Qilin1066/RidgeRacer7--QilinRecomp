// The words of the settings menu and its notices in the player's language, as the launcher's window
// has them: English, German, French, Spanish or Italian, by the system or as chosen on the Game page.
// The code writes whole messages in English; where one is shown, the finished text is matched with
// menu_phrases_shared.inc (what the menus of the Wii games' projects have in common) and
// menu_phrases.inc (this one's own). What the tables don't have stays English, and so do the log, file
// names and the settings file. This file, menu_widgets.hpp and menu_phrases_shared.inc are the same in
// each of those projects: a change to one goes to them all.
//
// To add a phrase: write it in English in the menu's code as for ImGui itself (menu_widgets.hpp
// translates it), and add its line to a table, each value a numbered place: "Player %u" is "Player {0}"
// there. The menu text test names a phrase without a line, one whose places don't match, and a letter
// the menu's font doesn't have.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace qilin::text {

enum class Language { English, German, French, Spanish, Italian };
struct LanguageName {
    std::string_view code;  // how the system's name for it starts
    const char* name;       // in itself
};
// In the order of settings.hpp's kMenuLanguages.
inline constexpr std::array<LanguageName, 5> kLanguages{{
    {"en", "English"}, {"de", "Deutsch"}, {"fr", "Fran\xC3\xA7" "ais"}, {"es", "Espa\xC3\xB1ol"}, {"it", "Italiano"}}};

inline std::optional<Language> language_of(std::string_view code) {  // "de", "de_AT", "de-AT"
    for (std::size_t i = 0; i < kLanguages.size(); ++i)
        if (code.substr(0, 2) == kLanguages[i].code && (code.size() == 2 || code[2] == '_' || code[2] == '-')) return static_cast<Language>(i);
    return std::nullopt;
}

struct Phrase {
    const char* english;
    std::array<const char*, 4> other;  // German, French, Spanish, Italian
};
inline constexpr Phrase kPhrases[] = {
#include "menu_phrases_shared.inc"
#include "menu_phrases.inc"
};

// The next {0} to {9} in `text` from `from`, or npos.
inline std::size_t next_place(std::string_view text, std::size_t from) {
    for (std::size_t at = text.find('{', from); at != std::string_view::npos; at = text.find('{', at + 1))
        if (at + 2 < text.size() && text[at + 1] >= '0' && text[at + 1] <= '9' && text[at + 2] == '}') return at;
    return std::string_view::npos;
}

// `pattern` with its places filled: a whole English message, for the log and the screen.
inline std::string filled(std::string_view pattern, std::initializer_list<std::string_view> values) {
    std::string out;
    std::size_t from = 0;
    for (std::size_t at = next_place(pattern, 0); at != std::string_view::npos; at = next_place(pattern, from)) {
        out += pattern.substr(from, at - from);
        const auto which = static_cast<std::size_t>(pattern[at + 1] - '0');
        if (which < values.size()) out += values.begin()[which];
        from = at + 3;
    }
    return out += pattern.substr(from);
}

// `text` as `pattern` with something in each place: what is in them, each as short as it can be and
// the last up to the pattern's end.
inline bool match_phrase(std::string_view text, std::string_view pattern, std::array<std::string_view, 10>& values) {
    std::size_t at = next_place(pattern, 0);
    if (at == std::string_view::npos) return text == pattern;
    if (!text.starts_with(pattern.substr(0, at))) return false;
    text.remove_prefix(at);
    while (at != std::string_view::npos) {
        const std::size_t next = next_place(pattern, at + 3);
        const std::string_view after = pattern.substr(at + 3, next == std::string_view::npos ? next : next - at - 3);
        std::size_t end = std::string_view::npos;
        if (next != std::string_view::npos) end = text.find(after, 1);
        else if (text.size() > after.size() && text.ends_with(after)) end = text.size() - after.size();
        if (end == std::string_view::npos) return false;
        // (A sentence that ends in a place, and another after it: each is matched by itself.)
        if (next == std::string_view::npos && (after.empty() || after.starts_with('.')) && text.substr(0, end).find(". ") != std::string_view::npos) return false;
        values[static_cast<std::size_t>(pattern[at + 1] - '0')] = text.substr(0, end);
        text.remove_prefix(end + after.size());
        at = next;
    }
    return true;
}

inline std::string translate(Language language, std::string_view text, int depth = 0);

// Where a sentence with another after it ends: its dot or question mark, or npos.
inline std::size_t sentence_end(std::string_view text, std::size_t from) {
    const std::size_t dot = text.find(". ", from), question = text.find("? ", from);
    return dot < question ? dot : question;
}

// One phrase's worth of `text`, or nothing. Of the phrases that fit, the one with the most words of its own.
inline std::optional<std::string> translate_one(Language language, std::string_view text, int depth) {
    std::array<std::string_view, 10> values{}, found{};
    const Phrase* best = nullptr;
    std::size_t most = 0;
    for (const Phrase& phrase : kPhrases) {
        const std::string_view english = phrase.english;
        if (english.size() <= most || !match_phrase(text, english, found)) continue;
        most = english.size(), best = &phrase, values = found;
    }
    if (!best) return std::nullopt;
    const std::string_view pattern = best->other[static_cast<std::size_t>(language) - 1];
    std::string out;
    std::size_t from = 0;
    for (std::size_t at = next_place(pattern, 0); at != std::string_view::npos; at = next_place(pattern, from)) {
        out += pattern.substr(from, at - from);
        out += translate(language, values[static_cast<std::size_t>(pattern[at + 1] - '0')], depth + 1);
        from = at + 3;
    }
    return out += pattern.substr(from);
}

// `text` in `language`: as a phrase, else its lines and its sentences each as one; what isn't in the
// table stays as it is.
inline std::string translate(Language language, std::string_view text, int depth) {
    if (language == Language::English || text.empty() || text.size() > 4000 || depth > 6) return std::string(text);
    if (const std::size_t line = text.find('\n'); line != std::string_view::npos)
        return translate(language, text.substr(0, line), depth) + "\n" + translate(language, text.substr(line + 1), depth);
    if (text.front() == ' ') return " " + translate(language, text.substr(1), depth);
    if (auto whole = translate_one(language, text, depth)) return *std::move(whole);
    for (std::size_t at = sentence_end(text, 0); at != std::string_view::npos; at = sentence_end(text, at + 1))
        if (auto first = translate_one(language, text.substr(0, at + 1), depth))
            return *first + " " + translate(language, text.substr(at + 2), depth);
    // The first sentence isn't known: the ones after it may be.
    if (const std::size_t at = sentence_end(text, 0); at != std::string_view::npos)
        return std::string(text.substr(0, at + 2)) + translate(language, text.substr(at + 2), depth);
    return std::string(text);
}

inline std::atomic<Language> g_language{Language::English};

// What the player's controller has printed on its Back and Start, and on the buttons where an Xbox pad has
// A, B, X and Y (nullptr: the same letters); pad_words.hpp sets it. None: an Xbox 360 pad's names.
struct ButtonWords {
    const char* back_start;
    std::array<const char*, 4> faces;
};
inline std::atomic<const ButtonWords*> g_buttons{nullptr};

// `text`, already in `language`, with the controller's own names for "Back + Start" and "Pad A" (B, X, Y).
inline std::string with_buttons(Language language, std::string text) {
    const ButtonWords* const words = g_buttons.load(std::memory_order_relaxed);
    if (!words) return text;
    constexpr std::string_view kBackStart = "Back + Start", kPad = "Pad ", kFaces = "ABXY";
    const std::string_view own = words->back_start;
    for (std::size_t at = text.find(kBackStart); at != std::string::npos; at = text.find(kBackStart, at + own.size()))
        text.replace(at, kBackStart.size(), own);
    for (std::size_t at = text.find(kPad); at != std::string::npos; at = text.find(kPad, at + kPad.size())) {
        const std::size_t letter = at + kPad.size(), face = letter < text.size() ? kFaces.find(text[letter]) : std::string_view::npos;
        if (face == std::string_view::npos || !words->faces[face]) continue;
        // (A letter by itself, not the first of a word.)
        const unsigned char next = letter + 1 < text.size() ? static_cast<unsigned char>(text[letter + 1]) : ' ';
        if (next >= 0x80 || std::string_view(" .,:;)/\n").find(static_cast<char>(next)) == std::string_view::npos) continue;
        text.replace(letter, 1, translate(language, words->faces[face]));
    }
    return text;
}

// `text`, a finished English message, in the player's language. For any thread (a message box comes from
// the one that failed), and for the menu, which asks for the same words each frame.
inline std::string say(std::string_view text) {
    const Language language = g_language.load(std::memory_order_relaxed);
    if (language == Language::English) return with_buttons(language, std::string(text));
    static std::mutex lock;
    static std::map<std::string, std::string, std::less<>> known;
    static Language of = Language::English;
    const std::lock_guard hold(lock);
    if (of != language || known.size() > 1000) known.clear(), of = language;  // (a countdown's texts are new each time)
    if (const auto it = known.find(text); it != known.end()) return with_buttons(language, it->second);
    return with_buttons(language, known.emplace(std::string(text), translate(language, text)).first->second);
}

}  // namespace qilin::text
