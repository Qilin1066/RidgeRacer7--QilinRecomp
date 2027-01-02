package io.github.qilin1066.ridgeracer7;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

// The Android app's save backups (SaveBackup.java), on any computer's Java (run.sh).
final class SaveBackupTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }
    private static byte[] zip(String... namesAndTexts) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(out)) {
            for (int i = 0; i < namesAndTexts.length; i += 2) {
                zip.putNextEntry(new ZipEntry(namesAndTexts[i]));
                zip.write(namesAndTexts[i + 1].getBytes("UTF-8"));
                zip.closeEntry();
            }
        }
        return out.toByteArray();
    }
    // What the copies waiting in a save's history hold, the newest last.
    private static java.util.List<String> waiting(Path history, String file) throws IOException {
        java.util.List<String> texts = new java.util.ArrayList<>();
        try (java.util.stream.Stream<Path> stages = Files.list(history)) {
            for (Path stage : (Iterable<Path>) stages.sorted()::iterator)
                if (stage.getFileName().toString().startsWith(".history-")) texts.add(Files.readString(stage.resolve(Files.exists(stage.resolve("whole")) ? "whole" : "earlier").resolve(file)));
        }
        return texts;
    }
    private static void copyTree(Path from, Path to) throws IOException {
        try (java.util.stream.Stream<Path> all = Files.walk(from)) {
            for (Path file : (Iterable<Path>) all.sorted()::iterator) {
                Path output = to.resolve(from.relativize(file).toString());
                if (Files.isDirectory(file)) Files.createDirectories(output);
                else Files.copy(file, output);
            }
        }
    }
    private static boolean refused(File home, byte[] zip) {
        try {
            SaveBackup.restore(home, new ByteArrayInputStream(zip));
            return false;
        } catch (IOException expected) {
            return true;
        }
    }

    public static void main(String[] args) throws Exception {
        File home = SaveBackup.home(Path.of(args[0]).toFile());
        Path saves = home.toPath().resolve("savedata"), data = saves.resolve("RACE/DATA");
        check(!SaveBackup.exists(home), "no saves at first");
        Files.createDirectories(data.getParent());
        check(!SaveBackup.exists(home), "an empty folder isn't a save");
        Files.writeString(data, "one");
        check(SaveBackup.exists(home), "a save");
        ByteArrayOutputStream backup = new ByteArrayOutputStream();
        Files.setLastModifiedTime(data, java.nio.file.attribute.FileTime.fromMillis(1_700_000_000_000L));
        SaveBackup.write(home, backup);
        try (java.util.zip.ZipInputStream zip = new java.util.zip.ZipInputStream(new ByteArrayInputStream(backup.toByteArray()))) {
            check(zip.getNextEntry().getLastModifiedTime().toMillis() == 1_700_000_000_000L, "the zip says when the save was written, not when it was packed");
        }
        Files.writeString(data, "two");
        SaveBackup.restore(home, new ByteArrayInputStream(backup.toByteArray()));
        check(Files.readString(data).equals("one"), "the backup put back");
        Path history = home.toPath().resolve("../../../save-history").normalize();
        check(waiting(history.resolve("RACE"), "DATA").equals(java.util.List.of("two")) && !Files.exists(home.toPath().resolve("savedata.before-restore")),
            "the saves it replaced are in the save history");
        check(!Files.exists(home.toPath().resolve("savedata.restoring")), "nothing left over");
        SaveBackup.restore(home, new ByteArrayInputStream(zip("ridgeracer7/dev_hdd0/home/00000001/savedata/RACE/DATA", "pc",
            "ridgeracer7/save-history/savedata/1/DATA", "old", "ridgeracer7/ridgeracer7.ini", "x")));
        check(Files.readString(data).equals("pc") && !Files.exists(saves.resolve("1")), "a PC's data folder, the saves alone");
        byte[] whole = backup.toByteArray();
        check(refused(home, zip("notes.txt", "x")) && refused(home, zip("savedata/../../x", "x"))
            && refused(home, java.util.Arrays.copyOf(whole, 40)) && refused(home, new byte[0])
            && refused(home, java.util.Arrays.copyOf(whole, new String(whole, java.nio.charset.StandardCharsets.ISO_8859_1).indexOf("PK\1\2"))), "what isn't a backup is refused");
        check(Files.readString(data).equals("pc") && !Files.exists(home.toPath().resolve("savedata.restoring")), "and the saves stay");
        Files.move(saves, home.toPath().resolve("savedata.before-restore"));
        SaveBackup.recover(home);
        check(Files.exists(data), "a restore that stopped between the two moves: the saves are back");
        // Another game's saves, and a zip of this game's save alone.
        check(refused(home, zip("savedata/NPUB30000SAVE/GAME", "theirs")) && Files.readString(data).equals("pc"), "another game's saves are refused");
        Files.createDirectories(history.resolve("RACE/restore"));
        SaveBackup.restore(home, new ByteArrayInputStream(zip("BLJS10001GAME/GAME", "w mine", "BLJS10001GAME/PARAM.SFO", "sfo")));
        check(Files.readString(saves.resolve("BLJS10001GAME/GAME")).equals("w mine") && Files.readString(data).equals("pc"), "a save's folder alone: that save, and the others stay");
        check(!Files.exists(history.resolve("RACE/restore")), "an older copy asked for before doesn't take the restored save's place");
        // A zip a Mac made, and one a file manager of Windows' left its own in: the saves alone.
        SaveBackup.restore(home, new ByteArrayInputStream(zip("BLJS10001GAME/GAME", "w mac", "BLJS10001GAME/.DS_Store", "x", "__MACOSX/BLJS10001GAME/._GAME", "x", "BLJS10001GAME/Thumbs.db", "x")));
        try (java.util.stream.Stream<Path> files = Files.list(saves.resolve("BLJS10001GAME"))) {
            check(files.map(file -> file.getFileName().toString()).collect(java.util.stream.Collectors.toList()).equals(java.util.List.of("GAME")), "a file manager's own files aren't the save's");
        }
        check(refused(home, zip("__MACOSX/savedata/RACE/._DATA", "x")) && Files.readString(saves.resolve("BLJS10001GAME/GAME")).equals("w mac"), "nor are they saves by themselves");
        // The same backup again and again: kept once, and not at all where it is what stands there.
        DiscImport.remove(history);
        for (String text : new String[] {"a", "b", "a", "b", "b"}) SaveBackup.restore(home, new ByteArrayInputStream(zip("savedata/RACE/DATA", text)));
        check(waiting(history.resolve("RACE"), "DATA").stream().sorted().collect(java.util.stream.Collectors.toList()).equals(java.util.List.of("a", "b", "pc")), "each save it replaced once");
        DiscImport.remove(history);
        Files.createDirectories(history.resolve("RACE/1"));
        Files.writeString(history.resolve("RACE/1/DATA"), "b");
        SaveBackup.restore(home, new ByteArrayInputStream(zip("savedata/RACE/DATA", "a")));
        check(waiting(history.resolve("RACE"), "DATA").isEmpty(), "nor one that is the newest copy");
        // Version 0.19 left the saves it had set aside: a request made since then isn't an older one.
        Files.createDirectories(history.resolve("RACE/restore"));
        Files.createDirectories(home.toPath().resolve("savedata.before-restore/RACE"));
        Files.writeString(home.toPath().resolve("savedata.before-restore/RACE/DATA"), "from 0.19");
        SaveBackup.recover(home);
        check(Files.exists(history.resolve("RACE/restore")) && waiting(history.resolve("RACE"), "DATA").equals(java.util.List.of("from 0.19")), "what was asked of Save recovery stays after an update");
        try (java.util.stream.Stream<Path> stages = Files.list(history.resolve("RACE"))) {
            check(stages.noneMatch(stage -> Files.exists(stage.resolve("whole"))), "and the saves it left aren't taken for the newest");
        }
        // Saves of more than one piece that differ in the last byte alone are two.
        String longer = "x".repeat(200000);
        DiscImport.remove(history);
        for (String end : new String[] {"1", "2", "1", "2"}) SaveBackup.restore(home, new ByteArrayInputStream(zip("savedata/RACE/DATA", longer + end)));
        check(waiting(history.resolve("RACE"), "DATA").stream().filter(text -> text.startsWith("x")).count() == 2, "compared to the last byte");
        // On the storage itself before they take the place of the saves there.
        java.util.List<String> forced = new java.util.ArrayList<>();
        Durable.forced = file -> forced.add(file.getParent().getFileName() + "/" + file.getFileName());
        boolean[] before = {false};
        SaveBackup.step = what -> { if (what.equals("unpacked")) before[0] = forced.contains("RACE/DATA"); };
        SaveBackup.restore(home, new ByteArrayInputStream(zip("savedata/RACE/DATA", "pc")));
        Durable.forced = file -> {};
        SaveBackup.step = what -> {};
        check(before[0], "the restored saves are on the storage before anything is moved");
        // The phone goes off after each step: the saves are the old ones or the new, whole, and the old ones are never lost.
        String[] steps = {"unpacked", "begun", "set aside", "in place", "kept RACE"};
        for (String at : steps) {
            DiscImport.remove(home.toPath().getParent().getParent().getParent());
            Files.createDirectories(data.getParent());
            Files.writeString(data, "before");
            Files.createDirectories(history.resolve("RACE/restore"));
            final File there = home;
            SaveBackup.step = what -> {
                if (!what.equals(at)) return;
                // (As it is then, before the code's own tidying: a copy of the folder, looked at after.)
                copyTree(there.toPath().getParent().getParent().getParent(), Path.of(args[0], "off"));
            };
            DiscImport.remove(Path.of(args[0], "off"));
            SaveBackup.restore(home, new ByteArrayInputStream(zip("savedata/RACE/DATA", "after")));
            SaveBackup.step = what -> {};
            File off = Path.of(args[0], "off/dev_hdd0/home/00000001").toFile();
            SaveBackup.recover(off);
            String now = Files.readString(off.toPath().resolve("savedata/RACE/DATA"));
            boolean old = at.equals("unpacked") || at.equals("begun") || at.equals("set aside");
            check(Files.exists(Path.of(args[0], "off/save-history/RACE/restore")) == old, "what was asked before goes with the saves it was asked for, off at " + at);
            check(now.equals(old ? "before" : "after"), "the phone off at \"" + at + "\": " + now);
            check(old || waiting(Path.of(args[0], "off/save-history/RACE"), "DATA").equals(java.util.List.of("before")), "the saves before are kept, off at " + at);
            check(!Files.exists(off.toPath().resolve("savedata.restoring")) && !Files.exists(off.toPath().resolve("savedata.before-restore")) && !Files.exists(off.toPath().resolve("savedata.restore-begun")), "nothing left over, off at " + at);
        }
        System.out.println("SaveBackupTest: ok");
    }
}
