// The menu's Back+Start shortcut (menu_shortcut.hpp): neither button reaches
// the game on the way to the menu, a lone press still does (a little late),
// and a tap shorter than the wait isn't lost.
#include "qilin/host/menu_shortcut.hpp"

#include <cstdio>

int main() {
    using qilin::MenuShortcut;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    constexpr unsigned back = MenuShortcut::kBack, start = MenuShortcut::kStart;
    {
        MenuShortcut m;
        check(!m.button(1, true, true, false, true, 1000), "Start alone doesn't open the menu");
        check(m.game_buttons(1, start, 1000) == 0, "the chord's first button is kept from the game");
        check(m.game_buttons(1, start, 1100) == 0, "... while the other may still come");
        check(m.button(1, false, true, false, true, 1120), "Back then opens the menu");
        check(m.game_buttons(1, start | back, 1130) == 0, "neither button reaches the game");
        check(m.game_buttons(1, start | back, 5000) == 0, "... however long they're held");
        m.button(1, true, false, true, true, 5100);
        check(m.game_buttons(1, back, 5110) == 0, "Back still held after Start is let go: still hidden");
        m.button(1, false, false, true, true, 5200);
        check(m.game_buttons(1, 0, 5210) == 0, "both let go");
        check(m.game_buttons(1, start, 6000) == start, "a later press is the game's again (no state left)");
    }
    {
        MenuShortcut m;
        m.button(2, true, true, false, true, 0);
        check(m.game_buttons(2, start, 10) == 0, "Start pressed at time 0 is held back");
        check(m.game_buttons(2, start, MenuShortcut::kChordMs) == start, "a lone Start reaches the game after the wait");
        m.button(2, true, false, false, true, 400);
        check(m.game_buttons(2, 0, 410) == 0, "and is let go as usual");
    }
    {
        MenuShortcut m;
        m.button(3, true, true, false, true, 2000);
        check(m.game_buttons(3, start, 2010) == 0, "a quick tap: held back");
        m.button(3, true, false, false, true, 2040);
        check(m.game_buttons(3, 0, 2050) == start, "the tap is still delivered after it's let go");
        check(m.game_buttons(3, 0, 2040 + MenuShortcut::kTapMs) == 0, "for a moment only");
    }
    {
        MenuShortcut m;
        check(m.button(4, false, true, false, true, 0) == false && m.button(4, true, true, false, true, 30), "Back then Start opens");
        check(m.game_buttons(4, back | start, 40) == 0, "Back first is not seen by the game either");
    }
    {
        MenuShortcut m;
        check(m.button(5, true, true, true, true, 0), "with the menu open, Start alone closes it");
        check(m.game_buttons(5, start, 10) == 0 && m.game_buttons(5, start, 1000) == 0,
              "the Start that closed the menu doesn't press Start in the game");
        m.button(5, true, false, false, true, 1100);
        check(m.game_buttons(5, 0, 1110) == 0, "let go");
    }
    {
        MenuShortcut m;
        m.button(6, true, true, false, false, 0);  // not allowed (another window has the focus, a binding is being set)
        check(m.game_buttons(6, start, 10) == start, "when the shortcut can't fire, nothing is held back");
    }
    {
        MenuShortcut m;
        m.button(7, true, true, false, true);  // a caller without times
        check(m.button(7, false, true, false, true), "without times: the chord still opens the menu");
        check(m.game_buttons(8, start, 0) == start, "another controller is untouched");
    }
    return failures ? 1 : 0;
}
