// The launcher window's words in the player's language (Windows's, macOS's or
// the desktop's, or the one chosen on the More page): the menu in the game
// has the same five. The code writes its messages in English, put together
// from pieces; here the finished text is matched with launcher_phrases.inc.
// What the terminal, RecompLauncher, the logs and "Copy the message" get
// stays English, for whoever reads a report.
#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qilin::launcher {

enum class Language { English, German, French, Spanish, Italian };
struct LanguageName {
    std::string_view code;  // launcher-settings.txt's, and how the system's name for it starts
    const char* name;       // in itself
};
inline constexpr std::array<LanguageName, 5> kLanguages{{
    {"en", "English"}, {"de", "Deutsch"}, {"fr", "Fran\xC3\xA7" "ais"}, {"es", "Espa\xC3\xB1ol"}, {"it", "Italiano"}}};

inline std::optional<Language> language_of(std::string_view code) {  // "de", "de_AT", "de-AT"
    for (std::size_t i = 0; i < kLanguages.size(); ++i)
        if (code.substr(0, 2) == kLanguages[i].code && (code.size() == 2 || code[2] == '_' || code[2] == '-')) return static_cast<Language>(i);
    return std::nullopt;
}

struct LauncherPhrase {
    const char* english;
    std::array<const char*, 4> other;  // German, French, Spanish, Italian
};
inline constexpr LauncherPhrase kLauncherPhrases[] = {
#include "launcher_phrases.inc"
};

// The sentences with {N}, {C} or {T} once more, for a project with another word there: the word each is for.
struct LauncherNounPhrase {
    const char* english;
    const char* word;
    std::array<const char*, 4> other;
};
inline constexpr LauncherNounPhrase kLauncherNounPhrases[] = {
#include "launcher_nouns.inc"
};

// The words an English phrase has where it says {N} (a download's input_noun), {C} (the same with a
// capital) and {T} (what is dragged onto the window), in launcher_phrases.inc.
inline constexpr std::string_view kNoun = "disc", kThing = "disc image or folder";
inline std::string with_nouns(std::string_view english, std::string_view noun = kNoun, std::string_view thing = kThing) {
    std::string out(english), capital(noun);
    if (!capital.empty() && capital[0] >= 'a' && capital[0] <= 'z') capital[0] = static_cast<char>(capital[0] - 'a' + 'A');
    for (const auto& [mark, word] : {std::pair<std::string_view, std::string_view>{"{N}", noun}, {"{C}", capital}, {"{T}", thing}})
        for (std::size_t at = out.find(mark); at != std::string::npos; at = out.find(mark, at + word.size())) out.replace(at, mark.size(), word);
    return out;
}

// The next {0} to {9} in `text` from `from`, or npos.
inline std::size_t next_place(std::string_view text, std::size_t from) {
    for (std::size_t at = text.find('{', from); at != std::string_view::npos; at = text.find('{', at + 1))
        if (at + 2 < text.size() && text[at + 1] >= '0' && text[at + 1] <= '9' && text[at + 2] == '}') return at;
    return std::string_view::npos;
}

// `text` as `pattern` with something in each place: what is in them, each as
// short as it can be and the last up to the pattern's end.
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
        // ("The game stopped with {0}." and another sentence: each is matched by itself.)
        if (next == std::string_view::npos && after.starts_with('.') && text.substr(0, end).find(". ") != std::string_view::npos) return false;
        values[static_cast<std::size_t>(pattern[at + 1] - '0')] = text.substr(0, end);
        text.remove_prefix(end + after.size());
        at = next;
    }
    return true;
}

inline std::string translate(Language language, std::string_view text, int depth = 0);

// One phrase's worth of `text`, or nothing. Of the phrases that fit, the one with the most words of its own.
inline std::optional<std::string> translate_one(Language language, std::string_view text, int depth) {
    static const std::vector<std::pair<std::string, const std::array<const char*, 4>*>> phrases = [] {
        std::vector<std::pair<std::string, const std::array<const char*, 4>*>> out;
        for (const LauncherPhrase& phrase : kLauncherPhrases) out.emplace_back(with_nouns(phrase.english), &phrase.other);
        for (const LauncherNounPhrase& phrase : kLauncherNounPhrases) out.emplace_back(with_nouns(phrase.english, phrase.word, phrase.word), &phrase.other);
        return out;
    }();
    std::array<std::string_view, 10> values{}, found{};
    const std::array<const char*, 4>* best = nullptr;
    std::size_t most = 0;
    for (const auto& [english, other] : phrases) {
        if (english.size() <= most || !match_phrase(text, english, found)) continue;
        most = english.size();
        best = other;
        values = found;
    }
    if (!best) return std::nullopt;
    const std::string_view pattern = (*best)[static_cast<std::size_t>(language) - 1];
    std::string out;
    std::size_t from = 0;
    for (std::size_t at = next_place(pattern, 0); at != std::string_view::npos; at = next_place(pattern, from)) {
        out += pattern.substr(from, at - from);
        out += translate(language, values[static_cast<std::size_t>(pattern[at + 1] - '0')], depth + 1);
        from = at + 3;
    }
    return out += pattern.substr(from);
}

// `text` in `language`: as a phrase, else its sentences each as one; what isn't in the table stays as it is.
inline std::string translate(Language language, std::string_view text, int depth) {
    if (language == Language::English || text.empty() || text.size() > 4000 || depth > 4) return std::string(text);
    if (auto whole = translate_one(language, text, depth)) return *std::move(whole);
    // Each line by itself: a sentence that ends one isn't followed by a space.
    if (const std::size_t line = text.find('\n'); line != std::string_view::npos)
        return translate(language, text.substr(0, line), depth) + "\n" + translate(language, text.substr(line + 1), depth);
    if (text.front() == ' ') return " " + translate(language, text.substr(1), depth);  // (a sentence that is added to others)
    for (std::size_t at = text.find(". "); at != std::string_view::npos; at = text.find(". ", at + 1))
        if (auto first = translate_one(language, text.substr(0, at + 1), depth))
            return *first + " " + translate(language, text.substr(at + 2), depth);
    // The first sentence isn't known: the ones after it may be.
    if (const std::size_t at = text.find(". "); at != std::string_view::npos)
        return std::string(text.substr(0, at + 2)) + translate(language, text.substr(at + 2), depth);
    return std::string(text);
}

inline Language g_language = Language::English;  // the window's (one thread)

// For the window, which asks for the same words each frame.
inline std::string tr(std::string_view text) {
    if (g_language == Language::English) return std::string(text);
    static std::map<std::string, std::string, std::less<>> known;
    static Language of = Language::English;
    if (of != g_language || known.size() > 1000) known.clear(), of = g_language;  // (progress texts are new each time)
    if (const auto it = known.find(text); it != known.end()) return it->second;
    return known.emplace(std::string(text), translate(g_language, text)).first->second;
}

}  // namespace qilin::launcher
