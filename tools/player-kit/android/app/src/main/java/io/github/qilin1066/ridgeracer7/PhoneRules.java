package io.github.qilin1066.ridgeracer7;

// What the game is told of the phone it runs on, decided without Android (PhoneRulesTest).
final class PhoneRules {
    private PhoneRules() {}
    // A controller's axes that are play: the left stick, the cross pad, and the triggers, by both of the names phones have for
    // them (in the game's configurations D and E they are all a race is driven with). MotionEvent's AXIS_X, AXIS_Y,
    // AXIS_HAT_X, AXIS_HAT_Y, AXIS_LTRIGGER, AXIS_RTRIGGER, AXIS_GAS, AXIS_BRAKE.
    private static final int[] WAYS = { 0, 1, 15, 16 }, TRIGGERS = { 17, 18, 22, 23 };
    // Whether one is well over: a resting stick's drift isn't play.
    static boolean played(java.util.function.IntToDoubleFunction axis) {
        for (int one : WAYS) if (Math.abs(axis.applyAsDouble(one)) > 0.5) return true;
        for (int one : TRIGGERS) if (axis.applyAsDouble(one) > 0.5) return true;  // (some rest at -1)
        return false;
    }
    // Whether the game has been told that it is in front. Another window can keep Android's focus while the player
    // plays (a handheld's floating panel, a chat bubble, the other half of a split screen): the game was then paused
    // for as long. What a player does reaches a window only when it is meant for it, so a touch or a press that
    // arrives puts the game in front again.
    static final class Focus {
        private boolean told = true;
        void system(boolean has) { told = has; }
        // A touch or a press came: true if the game must be told that it is in front.
        boolean input() {
            if (told) return false;
            return told = true;
        }
    }
}
