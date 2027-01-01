package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.nio.file.Path;
import java.util.List;

// The space a copy or a build needs, in words the player can act on (tested on a desktop JVM: LauncherRulesTest).
final class Room {
    // The build's own needs: its compiler unpacked, the game's code and what is compiled from it.
    static final long BUILD = 768L << 20;

    // What a build makes or unpacks in its folder, and a build from nothing removes first.
    static final List<String> MADE = List.of("game-runtime", "game-runtime.previous", "complete", "libmain.so", "job", "objects", "kit",
        "kit.previous");

    private Room() {}

    // Whether there is room for a build in `root`: less is needed by what an earlier one keeps, and one from nothing
    // (`afresh`) has the room as well that the build it removes gives back.
    static String toBuild(Path root, boolean afresh, long free) {
        if (!afresh) return problem("the build", Math.max(BUILD - size(root.resolve("objects")), 256L << 20), free);
        long back = 0;
        for (String made : MADE) back += size(root.resolve(made));
        return problem("the build", BUILD, free <= 0 ? free : free + back);
    }

    private static long size(Path made) {
        try {
            return DiscImport.size(made);
        } catch (IOException | RuntimeException e) {
            return 0;
        }
    }

    // Whether there is room for `size` bytes with `free` usable (either -1 or 0: not known, so not refused).
    static String problem(String what, long size, long free) {
        if (size <= 0 || free <= 0 || size <= free) return null;
        return "This device has " + (free >> 20) + " MB free, and " + what + " needs " + (size >> 20)
            + " MB. Free some space, then try again.";
    }

    // Whether `e` (or what caused it) is the storage being full: ENOSPC, or a quota's EDQUOT.
    static boolean full(Throwable e) {
        for (int depth = 0; e != null && depth < 8; e = e.getCause(), ++depth) {
            String text = String.valueOf(e.getMessage());
            if (text.contains("ENOSPC") || text.contains("No space left") || text.contains("EDQUOT") || text.contains("quota exceeded"))
                return true;
        }
        return false;
    }

    // The same of something small, the saves: nothing is compiled there.
    static String explainSaves(Exception e) {
        return full(e) ? "The device ran out of space. Free some, then try again." : explain(e);
    }

    // What to say of a copy or build that failed.
    static String explain(Exception e) {
        if (full(e)) return "The device ran out of space. Free some, then try again: what is already compiled is kept.";
        if (LostSource.is(e)) return LostSource.TEXT;
        String message = e.getMessage();
        return e instanceof IOException && message != null && !message.isEmpty() ? message : e.toString();
    }

    // Whether a tool's exit code is Android ending it (SIGKILL): memory ran short.
    static boolean killed(int code) { return code == 128 + 9; }

    // How many compilers run at once: one per core, no more than fit in the memory Android can still give before it
    // starts closing apps (this one among them), and no more than there are files.
    static int compilers(long available, long each, int cores, int files) {
        return (int) Math.max(1, Math.min(Math.min(available / each, files), cores));
    }

    // How long a generated file takes to compile, against others: its size, but an SPU program takes about three times
    // the other code's time for each byte, and the shaders, which are data, next to none (docs/toolchain.md, "The lifted
    // files"). By size alone the longest compile of all, an SPU program's, started halfway and could end long after the rest.
    static long work(String name, long size) {
        return name.startsWith("spu_p") ? size * 3 : name.equals("shaders.cpp") ? size / 10 : size;
    }
}
