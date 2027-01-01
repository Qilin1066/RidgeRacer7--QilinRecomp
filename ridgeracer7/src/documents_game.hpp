// The games in a folder the player copies them to (an iPad's or iPhone's Documents: main.cpp's game_in_documents), and what
// is wrong with one that isn't whole: it was answered "No game here yet", with the folder there to see.
#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "qilin/path.hpp"
#include "title.hpp"

namespace rr7 {

// Whether `folder`, or one in it, has a PS3_GAME: a game's, though something is missing from it.
inline bool holds_game_folder(const std::filesystem::path& folder) {
    std::error_code ec;
    if (std::filesystem::is_directory(folder / "PS3_GAME", ec)) return true;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (std::error_code none; std::filesystem::is_directory(it->path() / "PS3_GAME", none)) return true;
    return false;
}

struct GamesThere {
    std::vector<std::filesystem::path> found;  // by name
    std::string not_whole;                     // find_game's word on one that can't be used
};
// (Not "._" folders and the like: the Mac's resource forks, made by some copies. Nor the data folder, nor the fonts'.)
inline GamesThere games_in(const std::filesystem::path& folder) {
    GamesThere games;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = qilin::utf8_path(it->path().filename());
        std::error_code none;
        if (name.empty() || name[0] == '.' || name == "qilin" || name == "dev_flash" || !it->is_directory(none)) continue;
        if (const auto game = qilin::find_game(it->path())) games.found.push_back(it->path());
        else if (holds_game_folder(it->path())) games.not_whole = game.error();
    }
    std::ranges::sort(games.found);
    return games;
}

}  // namespace rr7
