package io.github.qilin1066.ridgeracer7;

import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;

// Whether a file written to a place the player chose (an online folder's app, a drive nearly full) is there whole: read back
// and compared. Some take every byte and keep fewer, and a backup was said to be made that held no saves. Plain Java, no
// Android classes: tools/tests/android/LauncherRulesTest.java.
final class WholeCopy {
    static final String CUT = "The backup didn't arrive whole where you saved it. Save it somewhere else, such as on this device.";
    private WholeCopy() {}

    static boolean same(Path made, InputStream written) throws IOException {
        try (InputStream one = new BufferedInputStream(Files.newInputStream(made)); InputStream other = new BufferedInputStream(written)) {
            for (;;) {
                int a = one.read(), b = other.read();
                if (a != b) return false;
                if (a < 0) return true;
            }
        }
    }
}
