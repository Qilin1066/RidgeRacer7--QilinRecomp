// What the watchdog (main.cpp) makes of a game that shows no new frame, second by second: when the log hears of it, with where
// the game's threads are, and when the player does.
#pragma once

namespace rr7 {

class FreezeWatch {
public:
    struct Say {
        bool still = false;      // no new frame for ten seconds
        bool list = false;       // where its threads are: then, and two seconds on, when the two lists show which of them move
        bool player = false;     // half a minute, longer than a load takes: said on the screen
        unsigned again_after = 0;  // a new frame, after so many seconds (ten and more)
        bool player_again = false;  // and what was said on the screen is over
    };
    // Each second. `flipped`: a new frame since the last; `held`: the game is paused or waits for the player's answer;
    // `shown`: it has shown a picture at all (a start without one is watched by itself).
    Say look(bool flipped, bool held, bool shown) {
        Say say;
        if (flipped || held) {
            if (still_ >= 10) say.again_after = still_;
            say.player_again = told_;
            still_ = 0, told_ = false;
            return say;
        }
        ++still_;
        if (still_ == 10) say.still = true, ++freezes_;
        say.list = (still_ == 10 && freezes_ <= 3) || (still_ == 12 && freezes_ <= 2);
        if (still_ == 30 && shown) say.player = told_ = true;
        return say;
    }

private:
    unsigned still_ = 0, freezes_ = 0;
    bool told_ = false;
};

}  // namespace rr7
