package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.io.UncheckedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.Iterator;
import java.util.stream.Stream;

final class DiscImport {
    private static final String GENERATION = ".qilin-import";

    private DiscImport() {}

    private static Path previous(Path disc) {
        return disc.resolveSibling("disc.previous");
    }

    static Path installed(Path disc) {
        return installed(disc, previous(disc));
    }

    static Path installed(Path destination, Path backup) {
        return !exists(destination) && exists(backup) ? backup : destination;
    }

    static String buildIdentity(Path disc, Path executable) throws IOException {
        BasicFileAttributes attributes = Files.readAttributes(executable, BasicFileAttributes.class);
        if (!attributes.isRegularFile()) throw new IOException("The game executable is not a file.");
        // The program's own hash, written at the import: the same disc imported again keeps its build (a copy's
        // new file time and a fresh random token made every import, the same disc's too, a whole build again).
        try {
            return attributes.size() + ":" + new String(Files.readAllBytes(disc.resolve(GENERATION)), StandardCharsets.US_ASCII);
        } catch (NoSuchFileException legacyImport) {
            return attributes.size() + ":" + attributes.lastModifiedTime().toMillis();
        }
    }

    static String sha256(Path file) throws IOException {
        java.security.MessageDigest digest;
        try {
            digest = java.security.MessageDigest.getInstance("SHA-256");
        } catch (java.security.NoSuchAlgorithmException missing) {
            throw new IOException("This system has no SHA-256.", missing);
        }
        try (java.io.InputStream in = Files.newInputStream(file)) {
            byte[] buffer = new byte[1 << 16];
            for (int n; (n = in.read(buffer)) != -1; ) digest.update(buffer, 0, n);
        }
        StringBuilder hex = new StringBuilder();
        for (byte b : digest.digest()) hex.append(String.format(java.util.Locale.ROOT, "%02x", b));
        return hex.toString();
    }

    private static boolean exists(Path path) {
        return Files.exists(path, LinkOption.NOFOLLOW_LINKS);
    }

    static boolean complete(Path disc) { return missing(disc) == null; }

    // The first of the game's files that isn't there, or is empty; null if all are.
    static String missing(Path disc) {
        for (String file : DiscNeeds.FILES)
            if (!nonemptyFile(disc.resolve(file)) && !nonemptyFile(disc.resolve(file + DiscNeeds.FIRST_PART))) return file;
        return null;
    }

    private static boolean nonemptyFile(Path path) {
        try {
            return Files.isRegularFile(path) && Files.size(path) > 0;
        } catch (IOException e) {
            return false;
        }
    }

    static void remove(Path directory) throws IOException {
        if (!exists(directory)) return;
        try (Stream<Path> paths = Files.walk(directory)) {
            Iterator<Path> children = paths.sorted(java.util.Comparator.reverseOrder()).iterator();
            while (children.hasNext()) Files.delete(children.next());
        } catch (UncheckedIOException error) {
            throw error.getCause();
        }
    }

    // The bytes of a folder's files.
    static long size(Path directory) throws IOException {
        if (!exists(directory)) return 0;
        try (Stream<Path> paths = Files.walk(directory)) {
            return paths.mapToLong(path -> Files.isRegularFile(path) ? path.toFile().length() : 0).sum();
        } catch (UncheckedIOException error) {
            throw error.getCause();
        }
    }

    // A copy that was cut off, and what tells which of its files are whole (CopyMarks).
    static Path importing(Path disc) { return disc.resolveSibling("disc.importing"); }
    static Path marks(Path disc) { return disc.resolveSibling("disc.importing.files"); }

    // The disc's copy, the one it replaced and one that was cut off.
    private static Path[] all(Path disc) { return new Path[] {disc, previous(disc), importing(disc), marks(disc)}; }

    static void removeAll(Path disc) throws IOException {
        for (Path copy : all(disc)) remove(copy);
    }

    // Whether anything of them is there, a removal's rest too: one the app was ended in the middle of leaves gigabytes
    // of a copy that is no game any more.
    static boolean anything(Path disc) {
        for (Path copy : all(disc)) if (exists(copy)) return true;
        return false;
    }

    // The launcher calls this after validation, with only one import running.
    static void publish(Path staged, Path disc) throws IOException {
        Files.write(staged.resolve(GENERATION), ("sha256:" + sha256(staged.resolve("PS3_GAME/USRDIR/EBOOT.elf")))
            .getBytes(StandardCharsets.US_ASCII));  // (there already where a publish was cut off)
        publish(staged, disc, previous(disc));
    }

    static void publish(Path staged, Path destination, Path backup) throws IOException {
        // On the storage first: a phone that went off just after a copy or a build kept neither the old one nor the new.
        Durable.force(staged);
        if (exists(backup)) {
            if (exists(destination)) remove(backup);
            else Files.move(backup, destination, StandardCopyOption.ATOMIC_MOVE);
        }
        boolean replacing = exists(destination);
        if (replacing) Files.move(destination, backup, StandardCopyOption.ATOMIC_MOVE);
        try {
            Files.move(staged, destination, StandardCopyOption.ATOMIC_MOVE);
        } catch (IOException installError) {
            if (replacing) {
                try {
                    Files.move(backup, destination, StandardCopyOption.ATOMIC_MOVE);
                } catch (IOException restoreError) {
                    installError.addSuppressed(restoreError);
                }
            }
            throw installError;
        }
        if (replacing) {
            try {
                remove(backup);
            } catch (IOException cleanupError) {
                // The replacement is installed. Retry cleanup the next time.
            }
        }
    }
}
