package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.stream.Collectors;
import java.util.stream.Stream;

// What a compiled file kept for later (ObjectCache) is known by: all that decides its contents, so none is ever taken
// for another compiler's, other flags', another header's or another disc's; and nothing else, so an update of the app
// that changes none of them compiles nothing. No Android classes: tested on a desktop JVM (ObjectKeysTest).
final class ObjectKeys {
    private final List<String> common = new ArrayList<>();
    private final Path generated;

    // arguments: the compiler's, without the source's and the object's names; kit: the compiler's files, unpacked, with
    // their id (writeId); generated: the recompiled game, whose headers each of its sources may include.
    ObjectKeys(List<String> arguments, Path kit, Path generated) throws IOException {
        this.generated = generated;
        common.add(String.valueOf(arguments.size()));
        for (String argument : arguments) common.add(placed(placed(argument, kit, "kit:"), generated, "generated:"));
        common.add(new String(Files.readAllBytes(kit.resolve("compiler-id")), StandardCharsets.UTF_8));
        addFiles(common, generated, generated, false);
    }

    String key(Path source) throws IOException {
        List<String> parts = new ArrayList<>(common);
        parts.add(generated.relativize(source).toString());
        parts.add(ObjectCache.digest(source));
        return ObjectCache.key(parts);
    }

    // The compiler and every header it may read, by their contents: once, as the kit is unpacked.
    static void writeId(Path compiler, Path kit) throws IOException {
        List<String> parts = new ArrayList<>(List.of(ObjectCache.digest(compiler)));
        for (String folder : List.of("include", "clang/include", "sysroot/usr/include")) addFiles(parts, kit, kit.resolve(folder), true);
        Files.write(kit.resolve("compiler-id"), ObjectCache.key(parts).getBytes(StandardCharsets.UTF_8));
    }

    // Where the kit or the game lies on this phone is no part of what the compiler makes.
    private static String placed(String argument, Path folder, String name) {
        String path = folder.toString();
        return argument.equals(path) || argument.startsWith(path + folder.getFileSystem().getSeparator()) ? name + argument.substring(path.length()) : argument;
    }

    private static void addFiles(List<String> parts, Path root, Path folder, boolean sources) throws IOException {
        List<Path> files;
        try (Stream<Path> found = Files.walk(folder)) {
            files = found.filter(file -> Files.isRegularFile(file) && (sources || !file.toString().endsWith(".cpp"))).sorted().collect(Collectors.toList());
        }
        for (Path file : files) {
            parts.add(root.relativize(file).toString());
            parts.add(ObjectCache.digest(file));
        }
    }
}
