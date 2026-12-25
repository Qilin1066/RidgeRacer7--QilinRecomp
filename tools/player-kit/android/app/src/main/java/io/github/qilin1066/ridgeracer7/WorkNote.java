package io.github.qilin1066.ridgeracer7;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

// The copy or the build under way, noted on the device: Android ending the app in the middle of one (memory ran short, the
// app was swiped away, the phone restarted) left no word, and the start screen was as if nothing had been begun. Written as
// the work starts and removed as it ends, however it ends; one still there at the app's start is told, once. No Android
// classes (tools/tests/android/DurableTest.java).
final class WorkNote {
    static final String BUILD = "build", COPY = "copy";

    private WorkNote() {}

    private static Path file(File folder) { return new File(folder, "work-under-way").toPath(); }

    static void begin(File folder, String what) {
        try {
            Files.write(file(folder), what.getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            // (a full device: the work itself says so)
        }
    }

    static void end(File folder) {
        try {
            Files.deleteIfExists(file(folder));
        } catch (IOException e) {
            // (told at the next start for nothing, at the worst)
        }
    }

    // What to tell of work that an ended app left unfinished, {title, text}; null: nothing.
    static String[] left(File folder) {
        String what;
        try {
            what = new String(Files.readAllBytes(file(folder)), StandardCharsets.UTF_8);
        } catch (IOException e) {
            return null;
        }
        end(folder);
        return what.equals(BUILD)
            ? new String[] {"The build stopped", "The app was ended before the build was done: it was closed, or the phone restarted or ran short of memory. Tap Build game: what is already compiled is kept."}
            : new String[] {"The copy stopped", "The app was ended before the game was copied: it was closed, or the phone restarted or ran short of memory. Choose the same folder again: it goes on from there."};
    }
}
