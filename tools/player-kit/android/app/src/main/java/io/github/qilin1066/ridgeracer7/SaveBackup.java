package io.github.qilin1066.ridgeracer7;

import java.io.BufferedInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.List;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

// The game's saves to and from a zip the player keeps: the runtime's data folder is inside the app, where no file manager
// reaches it, so a new phone or an uninstall lost them. The zip holds the savedata folder of the console's hard disk, as
// a PC's data folder has it (dev_hdd0/home/00000001/savedata), so saves can be moved between a PC and a phone.
final class SaveBackup {
    private static final String SAVES = "savedata", KEPT = "savedata.before-restore", STAGED = "savedata.restoring";
    private static final long LIMIT = 1L << 30;  // far above any saves: a wrong or broken zip can't fill the device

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
                zip.putNextEntry(new ZipEntry(SAVES + "/" + root.relativize(file).toString().replace('\\', '/')));
                Files.copy(file, zip);
                zip.closeEntry();
            }
        }
    }

    // An entry's path under savedata, wherever that is in the zip ("" for none): a PC's whole data folder zipped has
    // more in it than the saves.
    static String underSaves(String name) {
        String path = "/" + name.replace('\\', '/');
        int at = path.indexOf("/" + SAVES + "/");
        return at < 0 || path.substring(0, at + 1).contains("/save-history/") ? "" : path.substring(at + SAVES.length() + 2);
    }

    // Everything unpacked before the present saves are touched; those are kept as savedata.before-restore.
    static void restore(File home, InputStream in) throws IOException {
        recover(home);
        Path staged = new File(home, STAGED).toPath(), saves = new File(home, SAVES).toPath(), kept = new File(home, KEPT).toPath();
        Files.createDirectories(staged);
        try {
            int found = 0;
            long total = 0;
            byte[] buffer = new byte[1 << 16];
            try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(in))) {
                for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                    String name = underSaves(entry.getName());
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
            } catch (ZipException | EOFException | IllegalArgumentException e) {  // (the last: a name in no encoding it knows)
                throw new IOException("This zip is damaged, or wasn't copied whole. Copy it to this device again, then choose it. ("
                    + e.getMessage() + ")", e);
            }
            if (found == 0)
                throw new IOException("There are no saves in this file. Choose a zip made with \"Back up saves\", or one holding the savedata folder.");
            DiscImport.remove(kept);
            if (Files.exists(saves)) Files.move(saves, kept, StandardCopyOption.ATOMIC_MOVE);
            Files.move(staged, saves, StandardCopyOption.ATOMIC_MOVE);
        } finally {
            recover(home);
        }
    }

    // After a restore that stopped: the saves set aside go back if nothing took their place, and its unpacked files go.
    static void recover(File home) throws IOException {
        Path saves = new File(home, SAVES).toPath(), kept = new File(home, KEPT).toPath();
        if (Files.exists(kept) && !Files.exists(saves)) Files.move(kept, saves, StandardCopyOption.ATOMIC_MOVE);
        DiscImport.remove(new File(home, STAGED).toPath());
    }
}
