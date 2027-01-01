// Whether the players' launcher has a translation for all of what qilin says to it (tools/player-kit/launcher/launcher_phrases.inc).
#pragma once

#include <cstdio>
#include <string>
#include <string_view>

#include "../../tools/player-kit/launcher/launcher_text.hpp"

// How many of the launcher's other languages leave a sentence of `message` in English: each is printed.
inline int english_left(std::string_view message) {
    using namespace qilin::launcher;
    int left = 0;
    for (const Language language : {Language::German, Language::French, Language::Spanish, Language::Italian}) {
        const std::string said = " " + translate(language, message) + " ";
        for (const std::string_view word : {" the ", " The ", "isn't", "can't", "weren't", "doesn't", "aren't", " folder", "Choose ", " choose ", " This ", " That", " again", " another ", " then ",
                                            " with ", " has ", " from ", " It ", " is ", " RPCS3 puts "})
            if (said.find(word) != std::string::npos) {
                std::fprintf(stderr, "still English (\"%.*s\"): %s\n", static_cast<int>(word.size()), word.data(), said.c_str());
                ++left;
                break;
            }
    }
    return left;
}
