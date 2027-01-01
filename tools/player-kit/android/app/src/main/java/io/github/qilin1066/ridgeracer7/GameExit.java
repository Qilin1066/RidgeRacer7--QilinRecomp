package io.github.qilin1066.ridgeracer7;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;

// How the game's last runs ended, as Android keeps it: a game that stopped with an error left the player on the app's
// "Ready to play" without a word.
final class GameExit {
    private static final int RUNS = 5;

    private GameExit() {}

    // The game's process is about to end itself, which Android records as a signal: noted, or it couldn't be told from
    // Android ending it for want of memory on a phone that has no record of its own for that.
    static void leaving(File home, int process) {
        try {
            Files.write(new File(home, "game.left").toPath(), String.valueOf(process).getBytes(StandardCharsets.US_ASCII));
        } catch (IOException e) {
            android.util.Log.w("QilinLauncher", "The game's own end can't be noted", e);
        }
    }
    static boolean left(File home, int process) {
        try {
            return new String(Files.readAllBytes(new File(home, "game.left").toPath()), StandardCharsets.US_ASCII).equals(String.valueOf(process));
        } catch (IOException e) {
            return false;
        }
    }

    // `memoryTold`: this phone's Android records an end for want of memory as one (ActivityManager says whether it does).
    // `left`: the game ended itself.
    static String text(int reason, int status, int importance, boolean memoryTold, boolean left) {
        // (SIGKILL, in front of the player, and not by the game: nothing else does that.)
        boolean memory = reason == ApplicationExitInfo.REASON_SIGNALED && status == 9 && !memoryTold && !left;
        return text(memory ? ApplicationExitInfo.REASON_LOW_MEMORY : reason, status, importance);
    }

    // For the player; "" where there's nothing to say: the game was left (GameActivity ends its own process, which
    // Android records as a signal), or Android ended it while the player was elsewhere.
    static String text(int reason, int status, int importance) {
        switch (reason) {
        case ApplicationExitInfo.REASON_EXIT_SELF:
            if (status == 0) return "";
            break;
        case ApplicationExitInfo.REASON_CRASH:
        case ApplicationExitInfo.REASON_CRASH_NATIVE:
        case ApplicationExitInfo.REASON_INITIALIZATION_FAILURE:
            break;
        case ApplicationExitInfo.REASON_ANR:
            return "The game stopped answering, so it was closed. If it happens again, tap Save troubleshooting log and send the file with your report.";
        case ApplicationExitInfo.REASON_LOW_MEMORY:
            if (importance > ActivityManager.RunningAppProcessInfo.IMPORTANCE_VISIBLE) return "";
            return "Android closed the game because this device ran short of memory. Close your other apps, or set a lower render resolution in the game's settings, then play again.";
        default:
            return "";
        }
        return "The game stopped because of an error. Tap Save troubleshooting log before you play again, and send the file with your report.";
    }

    static List<ApplicationExitInfo> last(Context context) {
        List<ApplicationExitInfo> runs = new ArrayList<>();
        try {
            for (ApplicationExitInfo run : context.getSystemService(ActivityManager.class).getHistoricalProcessExitReasons(null, 0, 0))
                if (run.getProcessName() != null && run.getProcessName().endsWith(":game") && runs.size() < RUNS) runs.add(run);
        } catch (RuntimeException e) {
            android.util.Log.w("QilinLauncher", "Android doesn't say how the game ended", e);
        }
        return runs;  // the newest first
    }
}
