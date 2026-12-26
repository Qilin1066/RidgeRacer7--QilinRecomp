package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

// A kept compiled file and what it is taken for (ObjectKeys with ObjectCache) on a desktop JVM.
public final class ObjectKeysTest {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    static void put(Path file, String text) throws IOException {
        Files.createDirectories(file.getParent());
        Files.write(file, text.getBytes(StandardCharsets.UTF_8));
    }
    static List<String> arguments(Path kit, String level) {
        return List.of(level, "-isystem", kit.resolve("clang/include").toString(), "-I", kit.resolve("include").toString());
    }
    static String key(Path compiler, Path kit, Path game, String level) throws IOException {
        ObjectKeys.writeId(compiler, kit);
        return new ObjectKeys(arguments(kit, level), kit, game).key(game.resolve("part.cpp"));
    }
    static void phone(Path compiler, Path kit, Path game) throws IOException {
        put(compiler, "compiler 1");
        put(kit.resolve("include/qilin/rt/system.hpp"), "runtime");
        put(kit.resolve("clang/include/stddef.h"), "builtin");
        put(kit.resolve("sysroot/usr/include/c++/v1/vector"), "library");
        put(kit.resolve("runtime.a"), "app 1");
        put(game.resolve("functions.hpp"), "functions");
        put(game.resolve("part.cpp"), "code");
    }
    interface Change { void make() throws IOException; }

    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("object-keys");
        Path compiler = root.resolve("app 1/libclang.so"), kit = root.resolve("kit"), game = root.resolve("job/generated");
        phone(compiler, kit, game);
        ObjectCache cache = new ObjectCache(root.resolve("objects"));
        final String first = key(compiler, kit, game, "-O2");
        Path object = root.resolve("part.o");
        put(object, "object");
        cache.keep(first, object);
        check(cache.find(key(compiler, kit, game, "-O2")) != null, "the same again is taken");

        // An update of the app: another folder for its programs, its own runtime, the kit unpacked again.
        Path updated = root.resolve("app 2/libclang.so"), kit2 = root.resolve("kit 2"), game2 = root.resolve("job 2/generated");
        phone(updated, kit2, game2);
        put(kit2.resolve("runtime.a"), "app 2");
        check(cache.find(key(updated, kit2, game2, "-O2")) != null, "an update that changes none of it takes it");

        // Whatever else changes, it is not.
        check(cache.find(key(compiler, kit, game, "-O1")) == null, "other flags");
        Change[] changes = {
            () -> put(compiler, "compiler 2"),
            () -> put(kit.resolve("include/qilin/rt/system.hpp"), "runtime 2"),
            () -> put(kit.resolve("clang/include/stddef.h"), "builtin 2"),
            () -> put(kit.resolve("sysroot/usr/include/c++/v1/vector"), "library 2"),
            () -> put(kit.resolve("include/another.hpp"), ""),
            () -> Files.move(kit.resolve("clang/include/stddef.h"), kit.resolve("clang/include/stdarg.h")),
            () -> put(game.resolve("functions.hpp"), "another disc's functions"),
            () -> put(game.resolve("part.cpp"), "another disc's code"),
        };
        for (int i = 0; i < changes.length; ++i) {
            changes[i].make();
            check(cache.find(key(compiler, kit, game, "-O2")) == null, "change " + i);
            Files.deleteIfExists(kit.resolve("include/another.hpp"));
            Files.deleteIfExists(kit.resolve("clang/include/stdarg.h"));
            phone(compiler, kit, game);
            check(cache.find(key(compiler, kit, game, "-O2")) != null, "change " + i + " undone");
        }
        // The same code under another name (a compiled file can hold its source's name).
        put(game.resolve("other.cpp"), "code");
        check(!new ObjectKeys(arguments(kit, "-O2"), kit, game).key(game.resolve("other.cpp")).equals(first), "another file's");
        System.out.println("What a compiled file is known by: " + checks + " checks passed");
    }
}
