package io.github.qilin1066.ridgeracer7;

import java.io.FileNotFoundException;

// A chosen file or folder that doesn't answer any more: its card or drive was taken out, or the app it is in took the
// permission back. Android's own words for that (a path, an error's number) say nothing to the player.
final class LostSource {
    private LostSource() {}

    static final String TEXT = "A file can't be read or written any more. If what you chose is on an SD card or a USB drive, "
        + "put that back in, then choose it again.";
    private static final String[] ERRORS = { "EIO (", "ENODEV (", "ENXIO (", "ENOTCONN (" };

    static boolean is(Throwable error) {
        boolean lost = false;
        for (Throwable t = error; t != null; t = t.getCause()) {
            String text = String.valueOf(t.getMessage());
            if (text.contains("ENOSPC") || text.contains("No space left")) return false;  // (a full device, said as that)
            for (String word : ERRORS) lost |= text.contains(word);
            // (The app's own files are named by their path first; what the player chose is another app's to open.)
            if (t instanceof FileNotFoundException) lost |= !text.startsWith("/");
            else if (t instanceof SecurityException) lost |= text.contains("content:") || text.contains("rovider");
            else if (t instanceof RuntimeException) lost |= text.contains("FileNotFoundException");
        }
        return lost;
    }
}
