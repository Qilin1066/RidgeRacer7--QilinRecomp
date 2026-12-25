package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

// What the Android app decides without a device: the space and memory a copy or build needs, the Vulkan version, how the
// game ended, and the compiled files it keeps (run.sh).
final class LauncherRulesTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) throws Exception {
        final long gb = 1L << 30;
        check(Room.problem("the copy", 7 * gb, 8 * gb) == null && Room.problem("the copy", 7 * gb, 7 * gb) == null, "room enough");
        check(Room.problem("the copy", 7 * gb, 0) == null && Room.problem("the copy", 0, gb) == null, "not known: not refused");
        String problem = Room.problem("the copy", 7 * gb, 5 * gb);
        check(problem.contains("5120 MB free") && problem.contains("the copy needs 7168 MB"), "too little: " + problem);
        check(Room.full(new IOException("x", new IOException("write failed: ENOSPC (No space left on device)"))), "a full device, as a cause");
        check(!Room.full(new IOException("Cannot open a file")) && !Room.full(new IOException()), "another failure");
        check(Room.explain(new IOException("Cannot open a file.")).equals("Cannot open a file."), "a failure in its own words");
        check(Room.explain(new IllegalStateException("x")).contains("IllegalStateException"), "an unexpected one by its name");
        check(Room.killed(137) && !Room.killed(1) && !Room.killed(139), "Android's kill");
        check(Room.compilers(8 * gb, 900L << 20, 8, 70) == 8 && Room.compilers(3 * gb, 900L << 20, 8, 70) == 3, "by cores, then memory");
        check(Room.compilers(-1, 900L << 20, 8, 70) == 1 && Room.compilers(8 * gb, 900L << 20, 8, 0) == 1, "one at the least");
        check(Room.compilers(8 * gb, 900L << 20, 8, 2) == 2, "no more than there are files");
        check(Room.work("spu_p41.cpp", 1400) > Room.work("lifted_00260000.cpp", 3100) && Room.work("shaders.cpp", 14000) < 3100, "the longest compile first");

        check(VulkanSupport.enough(0x00403000) && !VulkanSupport.enough(0x00402000) && !VulkanSupport.enough(0), "Vulkan 1.3 is needed");
        check(VulkanSupport.status(0x00401000).equals("This device has Vulkan 1.1. The game needs Vulkan 1.3."), "and said");

        // (ApplicationExitInfo's reasons: 1 left by itself, 2 a signal, 3 memory, 5 a native crash, 6 not answering.)
        check(GameExit.text(1, 0, 100).isEmpty() && GameExit.text(2, 9, 100).isEmpty(), "the game was left");
        check(!GameExit.text(5, 11, 100).isEmpty() && !GameExit.text(1, 1, 100).isEmpty() && !GameExit.text(6, 0, 100).isEmpty(), "it stopped");
        check(!GameExit.text(3, 0, 100).isEmpty() && GameExit.text(3, 0, 400).isEmpty(), "memory: said only when it was on screen");

        check(!ObjectCache.key(List.of("ab", "c")).equals(ObjectCache.key(List.of("a", "bc"))), "two lists, two keys");
        Path folder = Path.of(args[0]);
        Files.createDirectories(folder);
        Path objects = folder.resolve("objects"), made = folder.resolve("chunk-0.o");
        String key = ObjectCache.key(List.of("source", "flags")), other = ObjectCache.key(List.of("other"));
        ObjectCache first = new ObjectCache(objects);
        check(first.find(key) == null, "nothing kept yet");
        Files.writeString(made, "compiled");
        Path kept = first.keep(key, made);
        check(!Files.exists(made) && Files.readString(kept).equals("compiled"), "kept");
        Files.writeString(made, "another");
        first.keep(other, made);
        ObjectCache second = new ObjectCache(objects);
        check(kept.equals(second.find(key)), "found by the next build");
        second.trim();
        check(second.find(key) != null && second.find(other) == null, "what a whole build didn't use goes");
        Files.writeString(kept, "comp");
        check(new ObjectCache(objects).find(key) == null, "one cut short is compiled again");
        System.out.println("LauncherRulesTest: ok");
    }
}
