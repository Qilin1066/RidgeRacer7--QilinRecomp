// The player's language, from the system's own list of the ones they read: what a game's console
// setting starts at, the first time only (a console asks its owner; here nobody did, and a German
// computer had a German disc begin in English).
#pragma once

#include <cstddef>
#include <initializer_list>
#include <span>
#include <string_view>

#include <SDL3/SDL_locale.h>
#include <SDL3/SDL_stdinc.h>

namespace qilin::host {

// The first of `wanted` (ISO 639 codes, most wanted first) the game has: its place in `codes`, the
// game's languages by their console's numbers, where `offered` says the disc has it. -1: none.
template <class Offered>
int language_wanted(std::span<const std::string_view> wanted, std::span<const std::string_view> codes, Offered offered) {
    for (const std::string_view one : wanted)
        for (std::size_t i = 0; i < codes.size(); ++i)
            if (!one.empty() && codes[i] == one && offered(static_cast<unsigned>(i))) return static_cast<int>(i);
    return -1;
}

// The same, of the languages this system is set to.
template <class Offered>
int players_language(std::initializer_list<std::string_view> codes, Offered offered) {
    int count = 0, found = -1;
    SDL_Locale** const locales = SDL_GetPreferredLocales(&count);
    for (int i = 0; locales && i < count && found < 0; ++i) {
        const std::string_view one = locales[i]->language ? locales[i]->language : "";
        found = language_wanted(std::span(&one, 1), std::span(codes.begin(), codes.size()), offered);
    }
    SDL_free(locales);
    return found;
}

}  // namespace qilin::host
