package io.github.qilin1066.ridgeracer7;

import java.io.FileNotFoundException;
import java.io.IOException;

// Which failures are told as a card, drive or permission that is gone, and which keep their own words.
final class LostSourceTest {
    private static void check(boolean lost, Exception e) {
        if (LostSource.is(e) != lost) throw new AssertionError(e.toString());
    }

    public static void main(String[] args) {
        check(true, new IOException("read failed: EIO (I/O error)"));
        check(true, new IOException("The copy failed", new IOException("write failed: ENODEV (No such device)")));
        check(true, new FileNotFoundException("Missing file for 1234-5678:game.iso at /storage/1234-5678/game.iso"));
        check(true, new FileNotFoundException());
        check(true, new SecurityException("Permission Denial: opening provider com.android.externalstorage.ExternalStorageProvider"));
        check(true, new IllegalArgumentException("Failed to determine if 1234-5678:game is child of 1234-5678:: "
            + "java.io.FileNotFoundException: Missing file for 1234-5678:game"));
        check(false, new FileNotFoundException("/data/user/0/game/files/disc: open failed: ENOENT (No such file or directory)"));
        check(false, new FileNotFoundException("open failed: ENOSPC (No space left on device)"));
        check(false, new IOException("The build failed", new IOException("write failed: ENOSPC (No space left on device)")));
        check(false, new IOException("This is another game's disc."));
        check(false, new SecurityException("Starting a service needs a permission"));
        check(false, new NullPointerException());
        System.out.println("LostSourceTest: passed");
    }
}
