package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.List;
import java.util.stream.Collectors;
import java.util.stream.Stream;

// What a phone that goes off, or a program that Android ends for want of memory, would spoil. No Android classes, so that a
// desktop JVM tests it (tools/tests/android/DurableTest.java).
final class Durable {
    // A program Android ended (signal 9): memory ran short.
    static final int KILLED = 128 + 9;
    static class Killed extends IOException {
        private static final long serialVersionUID = 1L;
        Killed(String message) { super(message); }
    }
    interface Step { void run() throws IOException, InterruptedException; }
    interface Note { void write(String line) throws IOException; }

    // How long a step waits before it is started again, for Android to have its memory back (shorter in the tests).
    private static final long PAUSE = Long.getLong("qilin.pause", 5000);

    // Each file forced (the tests: what is on the storage before something takes its place).
    static java.util.function.Consumer<Path> forced = file -> {};

    private Durable() {}

    private static List<Path> files(Path place) throws IOException {
        if (place == null || !Files.exists(place)) return new ArrayList<>();
        try (Stream<Path> all = Files.walk(place)) {
            return all.filter(Files::isRegularFile).collect(Collectors.toList());
        }
    }

    // A file, or every file of a folder, on the storage itself: Android writes it out some time later, and a phone that
    // goes off before then keeps the file's name with nothing, or not all, behind it.
    static void force(Path place) throws IOException {
        for (Path file : files(place))
            try (FileChannel written = FileChannel.open(file, StandardOpenOption.READ)) {
                written.force(true);
                forced.accept(file);
            }
    }

    // What a finished build notes beside its library: what it was made from, and its size.
    static String receipt(String input, Path library) throws IOException { return input + ":" + Files.size(library); }

    // Whether the library is there, whole, and made from `input`: one that was cut short is no game to play.
    static boolean whole(Path library, Path receipt, String input) {
        try {
            return Files.isRegularFile(library) && Files.size(library) > 0
                && new String(Files.readAllBytes(receipt), StandardCharsets.UTF_8).equals(receipt(input, library));
        } catch (IOException e) {
            return false;
        }
    }

    // One of a build's long steps beside its compilers (the recompiler, the linker): where Android ends it for want of
    // memory it is started again after a moment, twice at the most, without the files it had begun (`into`: the folder it
    // writes to, or null). Any other failure is the step's own, and ends the build at once.
    static void again(String stage, Path into, Note log, Step step) throws IOException, InterruptedException {
        List<Path> before = files(into);
        for (int left = 2;; --left) {
            try {
                step.run();
                return;
            } catch (Killed e) {
                if (left == 0) throw e;
                log.write("\n" + stage + " was ended by Android for want of memory: started again\n");
                List<Path> begun = files(into);
                begun.removeAll(before);
                for (Path file : begun) Files.delete(file);
                Thread.sleep(PAUSE);
            }
        }
    }
}
