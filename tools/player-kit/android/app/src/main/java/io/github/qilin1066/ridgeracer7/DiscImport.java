package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.io.UncheckedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.Iterator;
import java.util.UUID;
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
        String identity = attributes.size() + ":" + attributes.lastModifiedTime().toMillis();
        try {
            return identity + ":" + new String(Files.readAllBytes(disc.resolve(GENERATION)), StandardCharsets.US_ASCII);
        } catch (NoSuchFileException legacyImport) {
            return identity;
        }
    }

    private static boolean exists(Path path) {
        return Files.exists(path, LinkOption.NOFOLLOW_LINKS);
    }

    static boolean complete(Path disc) {
        Path fonts = disc.resolve("dev_flash/data/font");
        return nonemptyFile(disc.resolve("PS3_GAME/USRDIR/EBOOT.elf"))
            && nonemptyFile(fonts.resolve("SCE-PS3-NR-R-JPN.TTF"))
            && nonemptyFile(fonts.resolve("SCE-PS3-NR-R-EXT.TTF"));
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

    // The launcher calls this after validation, with only one import running.
    static void publish(Path staged, Path disc) throws IOException {
        Files.write(staged.resolve(GENERATION), UUID.randomUUID().toString().getBytes(StandardCharsets.US_ASCII),
            StandardOpenOption.CREATE_NEW);
        publish(staged, disc, previous(disc));
    }

    static void publish(Path staged, Path destination, Path backup) throws IOException {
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
