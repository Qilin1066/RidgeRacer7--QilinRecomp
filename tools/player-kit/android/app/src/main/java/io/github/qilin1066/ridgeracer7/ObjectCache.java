package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.stream.Collectors;
import java.util.stream.Stream;

// One game's compiled files, kept beside its library: a build that was stopped (the app closed, the
// phone out of storage) goes on from there, and an app update compiles only what it changed. Each is
// named by a digest of everything that decides it (key), with its own digest beside it, so a file cut
// short is compiled again. Keeping one is never what a build fails over.
final class ObjectCache {
    private final Path folder;
    private final Set<String> used = new HashSet<>();

    ObjectCache(Path folder) { this.folder = folder; }

    private static MessageDigest sha256() {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);  // (every Android has it)
        }
    }
    private static String hex(byte[] digest) {
        StringBuilder text = new StringBuilder();
        for (byte b : digest) text.append(Character.forDigit((b >> 4) & 15, 16)).append(Character.forDigit(b & 15, 16));
        return text.toString();
    }
    static String digest(Path file) throws IOException {
        MessageDigest sum = sha256();
        try (InputStream in = Files.newInputStream(file)) {
            byte[] buffer = new byte[1 << 16];
            for (int n = in.read(buffer); n != -1; n = in.read(buffer)) sum.update(buffer, 0, n);
        }
        return hex(sum.digest());
    }
    // The digest of several texts, each with its length, so that no two lists read the same.
    static String key(List<String> parts) {
        MessageDigest sum = sha256();
        for (String part : parts) {
            byte[] bytes = part.getBytes(StandardCharsets.UTF_8);
            sum.update((bytes.length + ":").getBytes(StandardCharsets.UTF_8));
            sum.update(bytes);
        }
        return hex(sum.digest());
    }

    // The kept file for a key, or null.
    synchronized Path find(String key) {
        used.add(key);
        Path object = folder.resolve(key + ".o"), sum = folder.resolve(key + ".sum");
        try {
            if (Files.isRegularFile(object) && Files.isRegularFile(sum)
                && digest(object).equals(new String(Files.readAllBytes(sum), StandardCharsets.UTF_8))) return object;
        } catch (IOException e) {
            // (unreadable: compiled again)
        }
        return null;
    }
    // Keeps a file just compiled: where it is from now on (where it was, if it can't be kept).
    Path keep(String key, Path object) {
        Path kept = folder.resolve(key + ".o"), sum = folder.resolve(key + ".sum");
        try {
            Files.createDirectories(folder);
            String digest = digest(object);
            Files.deleteIfExists(sum);
            Files.move(object, kept, StandardCopyOption.REPLACE_EXISTING);
            try {
                Files.write(sum, digest.getBytes(StandardCharsets.UTF_8));
            } catch (IOException e) {  // (a full storage: this build has its file all the same)
                Files.deleteIfExists(sum);
            }
            return kept;
        } catch (IOException e) {
            return Files.isRegularFile(kept) && !Files.exists(object) ? kept : object;
        }
    }
    // After a whole build: what it didn't use goes (an earlier version's).
    synchronized void trim() {
        try (Stream<Path> files = Files.list(folder)) {
            for (Path file : files.collect(Collectors.toList())) {
                String name = file.getFileName().toString();
                int dot = name.lastIndexOf('.');
                if (!used.contains(dot < 0 ? name : name.substring(0, dot))) Files.deleteIfExists(file);
            }
        } catch (IOException e) {
            // (they only take room)
        }
    }
}
