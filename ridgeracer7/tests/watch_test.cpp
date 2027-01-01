// What the watchdog makes of a game that stands still (freeze_watch.hpp), second by second, and the words for a processor's
// kinds of cores (computer.hpp); the games in a folder they are copied to (documents_game.hpp).
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "computer.hpp"
#include "documents_game.hpp"
#include "freeze_watch.hpp"

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "watch_test: %s\n", what);
    ++failures;
}
}  // namespace

int main() {
    using rr7::FreezeWatch;
    // A long load: the log hears of it, the player doesn't.
    {
        FreezeWatch watch;
        unsigned lists = 0, told = 0;
        for (int i = 1; i <= 25; ++i) {
            const auto say = watch.look(false, false, true);
            check(say.still == (i == 10), "said once, after ten seconds");
            lists += say.list, told += say.player;
        }
        const auto say = watch.look(true, false, true);
        check(lists == 2 && told == 0 && say.again_after == 25 && !say.player_again, "a long load: two lists, and nothing on the screen");
    }
    // A freeze: said on the screen after half a minute, once, and taken away if it goes on.
    {
        FreezeWatch watch;
        unsigned told = 0;
        for (int i = 1; i <= 200; ++i)
            if (watch.look(false, false, true).player) ++told, check(i == 30, "after half a minute");
        check(told == 1 && watch.look(true, false, true).player_again && !watch.look(true, false, true).player_again, "once, and taken away once");
    }
    // Paused or at a dialog, it isn't a freeze; nor is a start without a picture, which is told by itself.
    {
        FreezeWatch watch;
        bool said = false;
        for (int i = 0; i < 100; ++i) {
            const auto say = watch.look(false, i % 9 == 0, true);
            said = said || say.still || say.list || say.player;
        }
        FreezeWatch start;
        for (int i = 0; i < 100; ++i) said = said || start.look(false, false, false).player;
        check(!said, "a pause is no freeze, and a start has its own word");
    }
    // A game that stands still again and again doesn't fill the log.
    {
        FreezeWatch watch;
        unsigned lists = 0;
        for (int n = 0; n < 20; ++n) {
            for (int i = 0; i < 15; ++i) lists += watch.look(false, false, true).list;
            watch.look(true, false, true);
        }
        check(lists == 5, "the lists come to an end");
    }
    check(rr7::kinds_text({}).empty() && rr7::kinds_text({{1, 2}, {1, 2}}).empty(), "cores all alike: nothing said");
    check(rr7::kinds_text({{0, 1}, {1, 2}, {0, 1}, {1, 2}}) == ", 4 fast and 2 slower", "two kinds");
    check(rr7::kinds_text({{300, 4}, {1024, 1}, {800, 3}}) == ", 1 fast, 3 slower and 4 slower still", "three, as in a phone");
    {
        namespace fs = std::filesystem;
        const fs::path folder = fs::temp_directory_path() / ("rr7-watch-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(folder / "qilin" / "PS3_GAME"), fs::create_directories(folder / ".hidden" / "PS3_GAME"), fs::create_directories(folder / "Photos");
        auto games = rr7::games_in(folder);
        check(games.found.empty() && games.not_whole.empty(), "no game: not the data folder, nor a folder of something else");
        fs::create_directories(folder / "RR7" / "copied" / "PS3_GAME");
        games = rr7::games_in(folder);
        check(games.found.empty() && games.not_whole.find("has no USRDIR folder") != std::string::npos, "one that isn't whole says what it lacks");
        fs::create_directories(folder / "RR7" / "copied" / "PS3_GAME" / "USRDIR");
        std::ofstream(folder / "RR7" / "copied" / "PS3_GAME" / "USRDIR" / "EBOOT.BIN") << "x";
        games = rr7::games_in(folder);
        check(games.found.size() == 1 && games.found[0] == folder / "RR7" && games.not_whole.empty(), "a whole one is found");
        std::error_code ignored;
        fs::remove_all(folder, ignored);
    }
    std::printf("this computer: %s%s%s\n", rr7::processor_name().c_str(), rr7::processor_kinds().c_str(), rr7::power_mode().c_str());
    if (failures) return 1;
    std::puts("watch_test: ok");
    return 0;
}
