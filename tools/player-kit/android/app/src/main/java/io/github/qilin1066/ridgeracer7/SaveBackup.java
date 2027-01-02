package io.github.qilin1066.ridgeracer7;

import java.io.BufferedInputStream;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.List;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipOutputStream;

// The game's saves to and from a zip the player keeps: the runtime's data folder is inside the app, where no file manager
// reaches it, so a new phone or an uninstall lost them. The zip holds the savedata folder of the console's hard disk, as
// a PC's data folder has it (dev_hdd0/home/00000001/savedata), so saves can be moved between a PC and a phone.
final class SaveBackup {
    private static final String SAVES = "savedata", KEPT = "savedata.before-restore", STAGED = "savedata.restoring",
        BEGUN = "savedata.restore-begun";
    private static final long LIMIT = 1L << 30;  // far above any saves: a wrong or broken zip can't fill the device

    // What the game's saves' folders begin with: each release's number (a save may keep another's), then GAME or REPLAY and more.
    private static final String[] PRODUCTS = {"BLJS10001", "BLUS30001", "BCAS20001", "BCES00009"};
    private static final int FIRST = 0x77;  // the first byte of GAME in every save the game writes

    // Each step of a restore as it is done (the tests: what a phone that goes off there leaves).
    interface Step { void done(String what) throws IOException; }
    static Step step = what -> {};

    private SaveBackup() {}

    // The folder the savedata folder is in; `files` is the app's own.
    static File home(File files) { return new File(files, "qilin/ridgeracer7/dev_hdd0/home/00000001"); }

    static boolean exists(File home) {
        Path saves = new File(home, SAVES).toPath();
        if (!Files.isDirectory(saves)) return false;
        try (Stream<Path> entries = Files.walk(saves)) {
            return entries.anyMatch(Files::isRegularFile);
        } catch (IOException | java.io.UncheckedIOException e) {
            return true;  // (the backup itself says what can't be read)
        }
    }

    static void write(File home, OutputStream out) throws IOException {
        Path root = new File(home, SAVES).toPath();
        List<Path> all;
        try (Stream<Path> entries = Files.walk(root)) {
            all = entries.filter(Files::isRegularFile).sorted().collect(Collectors.toList());
        }
        try (ZipOutputStream zip = new ZipOutputStream(out)) {
            for (Path file : all) {
                ZipEntry entry = new ZipEntry(SAVES + "/" + root.relativize(file).toString().replace('\\', '/'));
                // (When the save was written: without it the zip said when it was made, and a PC showed an old save as the newer.)
                entry.setLastModifiedTime(Files.getLastModifiedTime(file));
                zip.putNextEntry(entry);
                Files.copy(file, zip);
                zip.closeEntry();
            }
        }
    }

    // What a computer's file manager puts beside the files it packs: a Mac's __MACOSX folder, with a "._GAME" for every GAME,
    // .DS_Store, Windows' Thumbs.db. They went into the saves, and into every backup made after. (save_zip.cpp: the same on a PC.)
    private static boolean fileManagers(String name) {
        String path = name.replace('\\', '/'), file = path.substring(path.lastIndexOf('/') + 1);
        return path.startsWith("__MACOSX/") || file.startsWith(".") || file.equals("Thumbs.db") || file.equals("desktop.ini");
    }

    // An entry's path under savedata, wherever that is in the zip ("" for none): a PC's whole data folder zipped has
    // more in it than the saves.
    static String underSaves(String name) {
        String path = "/" + name.replace('\\', '/');
        int at = path.indexOf("/" + SAVES + "/");
        return at < 0 || path.substring(0, at + 1).contains("/save-history/") ? "" : path.substring(at + SAVES.length() + 2);
    }

    // The same for a zip of a save's folder alone, which has no savedata in it: "BLJS10001GAME/GAME", from that folder on.
    private static String saveAlone(String name) {
        String path = name.replace('\\', '/');
        int file = path.lastIndexOf('/'), folder = path.lastIndexOf('/', file - 1);
        if (file < 0 || ("/" + path).contains("/save-history/") || ("/" + path).contains("/" + SAVES + "/")) return "";
        return ours(path.substring(folder + 1, file)) ? path.substring(folder + 1) : "";
    }

    private static boolean ours(String folder) {
        for (String product : PRODUCTS) if (folder.startsWith(product) && folder.length() > product.length()) return true;
        return false;
    }

    private static List<Path> folders(Path place) throws IOException {
        if (!Files.isDirectory(place)) return List.of();
        try (Stream<Path> entries = Files.list(place)) {
            return entries.filter(Files::isDirectory).sorted().collect(Collectors.toList());
        }
    }

    // Whether one of the saves is this game's: by its name, by one of that name being here, or by what its file begins with.
    private static boolean holdsOurs(Path staged, Path saves) throws IOException {
        for (Path save : folders(staged)) {
            Path game = save.resolve("GAME");
            if (ours(save.getFileName().toString()) || Files.isDirectory(saves.resolve(save.getFileName()))) return true;
            if (Files.isRegularFile(game)) try (InputStream in = Files.newInputStream(game)) { if (in.read() == FIRST) return true; }
        }
        return false;
    }

    private static Path histories(File home) { return home.toPath().resolve("../../../save-history").normalize(); }

    // The saves a restore replaced, each into the save history as a copy that waits: the game's next start puts it among the others
    // by its time (save_files.cpp, settle_save_history), and Save recovery shows it. In savedata.before-restore no file manager
    // reached them, and the next restore deleted them: the wrong zip chosen cost the progress. Each moved whole; one that can't be
    // stays where it is, for the next time.
    // Without `justNow` they are an earlier version's, set aside at any time since: under a name that is put by its files' time alone.
    private static void keepReplaced(File home, boolean justNow) throws IOException {
        Path kept = new File(home, KEPT).toPath();
        for (Path save : folders(kept)) {
            boolean empty;
            try (Stream<Path> files = Files.list(save)) { empty = files.noneMatch(Files::isRegularFile); }
            Path history = histories(home).resolve(save.getFileName());
            // (Kept already: the same backup restored again and again pushed the good copies out, one for each time.)
            if (empty || same(save, new File(home, SAVES).toPath().resolve(save.getFileName())) || keptAlready(save, history)) continue;
            Path stage;
            for (int n = 0; Files.exists(stage = history.resolve(".history-" + System.currentTimeMillis() + "-" + n)); ) ++n;
            Files.createDirectories(stage);
            Files.move(save, stage.resolve(justNow ? "whole" : "earlier"), StandardCopyOption.ATOMIC_MOVE);
            step.done("kept " + save.getFileName());
        }
        DiscImport.remove(kept);
    }

    private static List<Path> files(Path folder) throws IOException {
        if (!Files.isDirectory(folder)) return List.of();
        try (Stream<Path> files = Files.list(folder)) { return files.filter(Files::isRegularFile).sorted().collect(Collectors.toList()); }
    }

    // (Files.mismatch isn't Android's.)
    private static boolean sameBytes(Path a, Path b) throws IOException {
        if (Files.size(a) != Files.size(b)) return false;
        byte[] ours = new byte[1 << 16], theirs = new byte[1 << 16];
        try (DataInputStream one = new DataInputStream(Files.newInputStream(a)); DataInputStream other = new DataInputStream(Files.newInputStream(b))) {
            for (long left = Files.size(a); left > 0;) {
                int size = (int) Math.min(left, ours.length);
                one.readFully(ours, 0, size);
                other.readFully(theirs, 0, size);
                if (!Arrays.equals(ours, theirs)) return false;  // (what is past `size` is the same in both, from the piece before)
                left -= size;
            }
        }
        return true;
    }

    private static boolean same(Path a, Path b) throws IOException {
        List<Path> ours = files(a), theirs = files(b);
        if (ours.size() != theirs.size()) return false;
        for (Path file : ours) {
            Path other = b.resolve(file.getFileName());
            if (!Files.isRegularFile(other) || !sameBytes(file, other)) return false;
        }
        return true;
    }

    // As the newest copy (not of a save the player deleted: its mark is a file more), or as one that waits.
    private static boolean keptAlready(Path save, Path history) throws IOException {
        if (same(save, history.resolve("1"))) return true;
        for (Path stage : folders(history))
            if (stage.getFileName().toString().startsWith(".history-") && (same(save, stage.resolve("whole")) || same(save, stage.resolve("earlier")))) return true;
        return false;
    }

    // Save recovery's requests, made before the restore: carried out at the next start, one put an older copy over the save just
    // restored.
    private static void forgetRequests(File home) throws IOException {
        for (Path history : folders(histories(home))) DiscImport.remove(history.resolve("restore"));
    }

    // Everything unpacked, and on the storage itself, before the present saves are touched; those go to the save history.
    static void restore(File home, InputStream in) throws IOException {
        recover(home);
        Path staged = new File(home, STAGED).toPath(), saves = new File(home, SAVES).toPath(), kept = new File(home, KEPT).toPath();
        Files.createDirectories(staged);
        try {
            int found = 0;
            boolean alone = false;
            long total = 0;
            byte[] buffer = new byte[1 << 16];
            try (WholeZip zip = new WholeZip(new BufferedInputStream(in))) {
                for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                    if (fileManagers(entry.getName())) continue;
                    String name = underSaves(entry.getName());
                    if (name.isEmpty() && !entry.isDirectory() && !(name = saveAlone(entry.getName())).isEmpty()) alone = true;
                    if (name.isEmpty() || entry.isDirectory() || name.endsWith("/")) continue;
                    Path output = staged.resolve(name).normalize();
                    if (!output.startsWith(staged) || output.equals(staged)) throw new IOException("The zip holds an invalid path.");
                    Files.createDirectories(output.getParent());
                    try (OutputStream file = Files.newOutputStream(output)) {
                        for (int size; (size = zip.read(buffer)) != -1;) {
                            total += size;
                            if (total > LIMIT) throw new IOException("The zip is too large to be this game's saves.");
                            file.write(buffer, 0, size);
                        }
                    }
                    ++found;
                }
                zip.check();
            } catch (ZipException | EOFException | IllegalArgumentException e) {  // (the last: a name in no encoding it knows)
                throw new IOException("This zip is damaged, or wasn't copied whole. Copy it to this device again, then choose it. ("
                    + e.getMessage() + ")", e);
            }
            if (found == 0)
                throw new IOException("There are no saves in this file. Choose a zip made with \"Back up saves\", or one holding the savedata folder.");
            if (!holdsOurs(staged, saves))
                throw new IOException("The saves in this file are another game's. Yours are as they were.");
            // (A save's folder alone is that save: the others stay.)
            if (alone)
                for (Path save : folders(saves))
                    if (!Files.exists(staged.resolve(save.getFileName()))) copy(save, staged.resolve(save.getFileName()));
            // A phone that went off soon after had the saves' names with nothing behind them.
            Durable.force(staged);
            step.done("unpacked");
            Files.write(new File(home, BEGUN).toPath(), new byte[0]);
            step.done("begun");
            if (Files.exists(saves)) Files.move(saves, kept, StandardCopyOption.ATOMIC_MOVE);
            step.done("set aside");
            Files.move(staged, saves, StandardCopyOption.ATOMIC_MOVE);
            step.done("in place");
        } finally {
            recover(home);
        }
    }

    private static void copy(Path from, Path to) throws IOException {
        List<Path> all;
        try (Stream<Path> entries = Files.walk(from)) {
            all = entries.sorted().collect(Collectors.toList());
        }
        for (Path file : all) {
            Path output = to.resolve(from.relativize(file).toString());
            if (Files.isDirectory(file)) Files.createDirectories(output);
            else Files.copy(file, output, StandardCopyOption.COPY_ATTRIBUTES);
        }
    }

    // What ends a restore, also one that stopped: the saves set aside go back if nothing took their place, and to the history if the
    // restored ones did; its unpacked files go. What was asked of Save recovery before is forgotten only after a restore that put its
    // saves in place, which its mark says and its unpacked files gone: version 0.19 left the saves it had set aside for good, and a
    // request made since then went with them at the first start after an update.
    static void recover(File home) throws IOException {
        Path saves = new File(home, SAVES).toPath(), kept = new File(home, KEPT).toPath();
        Path staged = new File(home, STAGED).toPath(), begun = new File(home, BEGUN).toPath();
        if (Files.exists(kept) && !Files.exists(saves)) Files.move(kept, saves, StandardCopyOption.ATOMIC_MOVE);
        else {
            if (Files.exists(begun) && !Files.exists(staged) && Files.exists(saves)) forgetRequests(home);
            if (Files.exists(kept)) keepReplaced(home, Files.exists(begun));
        }
        Files.deleteIfExists(begun);  // (before the unpacked files: without them it says that they are in place)
        DiscImport.remove(staged);
    }
}
