package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

// A library cut short is not ready, a step Android ended is started again, and work an ended app left is told, once.
// Run with -Dqilin.pause=1.
final class DurableTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static void write(Path file, String text) throws IOException { Files.write(file, text.getBytes("UTF-8")); }

    public static void main(String[] args) throws Exception {
        Path folder = Files.createTempDirectory("durable");
        Path library = folder.resolve("libmain.so"), receipt = folder.resolve("complete");
        check(!Durable.whole(library, receipt, "disc"), "nothing built");
        Files.write(library, new byte[8000]);
        check(!Durable.whole(library, receipt, "disc"), "a library without its receipt");
        write(receipt, Durable.receipt("disc", library));
        Durable.force(folder);
        Durable.force(library);
        Durable.force(folder.resolve("not there"));
        check(Durable.whole(library, receipt, "disc"), "built");
        check(!Durable.whole(library, receipt, "another disc"), "another game's");
        Files.write(library, new byte[100]);
        check(!Durable.whole(library, receipt, "disc"), "cut short");
        Files.write(library, new byte[0]);
        check(!Durable.whole(library, receipt, "disc"), "empty");
        Files.write(library, new byte[8000]);
        write(receipt, "disc");
        check(!Durable.whole(library, receipt, "disc"), "a receipt that doesn't say the size");

        // Ended twice, then through: what it had begun goes each time, what was there before stays.
        Path into = Files.createDirectories(folder.resolve("generated"));
        write(into.resolve("before.cpp"), "before");
        int[] runs = {0};
        List<String> log = new ArrayList<>();
        Durable.again("Game recompiler", into, log::add, () -> {
            check(!Files.exists(into.resolve("part.cpp")), "what an ended run left");
            write(into.resolve("part.cpp"), "part");
            if (++runs[0] < 3) throw new Durable.Killed("ended");
        });
        check(runs[0] == 3 && log.size() == 2 && log.get(0).contains("Game recompiler"), "started again, and said in the log");
        check(new String(Files.readAllBytes(into.resolve("before.cpp"))).equals("before") && Files.exists(into.resolve("part.cpp")), "the files");
        // Ended each time: three runs, then the failure as it is.
        runs[0] = 0;
        try {
            Durable.again("Native linker", null, log::add, () -> { ++runs[0]; throw new Durable.Killed("no memory"); });
            check(false, "ended three times");
        } catch (Durable.Killed e) {
            check(runs[0] == 3 && e.getMessage().equals("no memory"), "three runs");
        }
        // Another failure is final.
        runs[0] = 0;
        try {
            Durable.again("Native linker", null, log::add, () -> { ++runs[0]; throw new IOException("wrong"); });
            check(false, "a failure");
        } catch (IOException e) {
            check(runs[0] == 1 && e.getMessage().equals("wrong"), "one run");
        }

        check(WorkNote.left(folder.toFile()) == null, "no work");
        WorkNote.begin(folder.toFile(), WorkNote.BUILD);
        check(WorkNote.left(folder.toFile())[0].equals("The build stopped"), "a build");
        check(WorkNote.left(folder.toFile()) == null, "told once");
        WorkNote.begin(folder.toFile(), WorkNote.COPY);
        check(WorkNote.left(folder.toFile())[0].equals("The copy stopped"), "a copy");
        WorkNote.begin(folder.toFile(), WorkNote.COPY);
        WorkNote.end(folder.toFile());
        check(WorkNote.left(folder.toFile()) == null, "work that ended");
        try (java.util.stream.Stream<Path> made = Files.walk(folder)) {
            made.sorted(java.util.Comparator.reverseOrder()).forEach(one -> one.toFile().delete());
        }
        System.out.println("DurableTest: ok");
    }
}
