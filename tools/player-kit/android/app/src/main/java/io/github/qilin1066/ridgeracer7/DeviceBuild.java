package io.github.qilin1066.ridgeracer7;

import android.content.Context;
import java.io.BufferedInputStream;
import java.io.File;
import java.io.IOException;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.channels.OverlappingFileLockException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.List;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

final class DeviceBuild {
    private static final String TRIPLE = "aarch64-linux-android";
    private static final String PLATFORM = TRIPLE + "33";

    private DeviceBuild() {}

    static File tool(Context context, String name) {
        return new File(context.getApplicationInfo().nativeLibraryDir, "lib" + name + ".so");
    }

    static boolean installed(Context context) { return context.getPackageName().endsWith(".device"); }

    static File log(Context context) { return new File(context.getFilesDir(), "device-build.log"); }

    private static Path work(Context context) {
        return context.getDir("recompile", Context.MODE_PRIVATE).toPath();
    }

    static File library(Context context) { return work(context).resolve("libmain.so").toFile(); }

    private static String kitId(Context context) {
        return Long.toString(new File(context.getApplicationInfo().sourceDir).lastModified());
    }

    private static String inputId(Context context) {
        File disc = DeviceRecipe.identityFile(context);
        return kitId(context) + ":" + disc.length() + ":" + disc.lastModified();
    }

    private static String readText(Path file) throws IOException {
        return new String(Files.readAllBytes(file), StandardCharsets.UTF_8);
    }

    private static void writeText(Path file, String contents) throws IOException {
        Files.write(file, contents.getBytes(StandardCharsets.UTF_8));
    }

    static boolean ready(Context context) {
        if (!installed(context)) return true;
        try {
            return library(context).length() > 0 &&
                   readText(work(context).resolve("complete")).equals(inputId(context));
        } catch (IOException e) {
            return false;
        }
    }

    private static void unpack(Context context, Path kit) throws IOException {
        Path marker = kit.resolve("apk-version");
        String version = kitId(context);
        if (Files.isRegularFile(marker) && readText(marker).equals(version)) return;
        Files.deleteIfExists(marker);
        try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(
                context.getAssets().open("device-kit.zip")))) {
            for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                Path output = kit.resolve(entry.getName()).normalize();
                if (!output.startsWith(kit)) throw new IOException("Invalid path in the compiler kit");
                if (entry.isDirectory()) Files.createDirectories(output);
                else {
                    Files.createDirectories(output.getParent());
                    Files.copy(zip, output, StandardCopyOption.REPLACE_EXISTING);
                }
            }
        }
        writeText(marker, version);
    }

    static void run(Context context, Path directory, String stage, List<String> args)
            throws IOException, InterruptedException {
        ProcessBuilder process = new ProcessBuilder(args);
        process.directory(directory.toFile());
        process.environment().put("TMPDIR", directory.toString());
        process.redirectErrorStream(true);
        process.redirectOutput(ProcessBuilder.Redirect.appendTo(log(context)));
        Process child = process.start();
        try {
            int code = child.waitFor();
            if (code != 0) throw new IOException(stage + " failed (" + code + "). See the build log.");
        } catch (InterruptedException e) {
            child.destroyForcibly();
            throw e;
        }
    }

    static void checkDisc(Context context, File disc) throws IOException, InterruptedException {
        DeviceRecipe.checkDisc(context, work(context), disc);
    }

    static void build(Context context, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        try (FileChannel channel = FileChannel.open(root.resolve("build.lock"),
                StandardOpenOption.CREATE, StandardOpenOption.WRITE);
             FileLock lock = channel.tryLock()) {
            if (lock == null) throw new IOException("A build is already running.");
            buildLocked(context, root, progress);
        } catch (OverlappingFileLockException e) {
            throw new IOException("A build is already running.", e);
        }
    }

    private static void clearJob(Path stage) throws IOException {
        if (!Files.isDirectory(stage)) return;
        try (Stream<Path> files = Files.walk(stage)) {
            for (Path file : files.sorted(java.util.Comparator.reverseOrder()).collect(Collectors.toList()))
                Files.deleteIfExists(file);
        }
    }

    private static void buildLocked(Context context, Path root, Consumer<String> progress)
            throws IOException, InterruptedException {
        Path kit = root.resolve("kit");
        Path done = root.resolve("complete");
        String input = inputId(context);
        Files.deleteIfExists(done);
        writeText(log(context).toPath(), "Preparing the game on this device\n");
        progress.accept("Preparing compiler files…");
        unpack(context, kit);
        File disc = DeviceRecipe.input(context);
        checkDisc(context, disc);
        Path stage = root.resolve("job");
        clearJob(stage);
        Files.createDirectory(stage);
        try {
            Path generated = Files.createDirectory(stage.resolve("generated"));
            progress.accept("Recompiling your game image…");
            DeviceRecipe.generate(context, disc, kit, stage, generated);
            List<Path> sources;
            try (Stream<Path> entries = Files.walk(generated)) {
                sources = entries.filter(file -> file.toString().endsWith(".cpp")).sorted()
                    .collect(Collectors.toList());
            }
            if (sources.size() < 2) throw new IOException("The recompiler did not generate game code.");
            String clang = tool(context, "qilin_clang").getPath();
            Path include = kit.resolve("sysroot/usr/include");
            List<String> objects = new ArrayList<>();
            for (int i = 0; i < sources.size(); ++i) {
                Path source = sources.get(i);
                String object = stage.resolve("chunk-" + i + ".o").toString();
                progress.accept("Compiling " + (i + 1) + " of " + sources.size() + " files…");
                List<String> compile = new ArrayList<>(List.of(clang, "clang", "--target=" + PLATFORM,
                    "-std=c++23", "-O2", "-DNDEBUG", "-fPIC", "-ffp-contract=off", "-w", "-nostdinc",
                    "-isystem", include.resolve("c++/v1").toString(),
                    "-isystem", kit.resolve("clang/include").toString(),
                    "-isystem", include.resolve(TRIPLE).toString(), "-isystem", include.toString(),
                    "-I", kit.resolve("include").toString(), "-I", generated.toString()));
                compile.addAll(DeviceRecipe.compilerFlags());
                compile.addAll(List.of("-c", source.toString(), "-o", object));
                run(context, stage, "Native compilation", compile);
                objects.add(object);
            }
            progress.accept("Linking the game runtime…");
            Path abiLib = kit.resolve("sysroot/usr/lib").resolve(TRIPLE);
            Path apiLib = abiLib.resolve("33");
            Path output = stage.resolve("libmain.so");
            List<String> link = new ArrayList<>(List.of(clang, "ld.lld", "-m", "aarch64linux", "-shared",
                "--no-undefined", "--eh-frame-hdr", "--fix-cortex-a53-843419",
                "-z", "now", "-z", "relro", "-z", "max-page-size=16384", "-soname", "libmain.so",
                "-o", output.toString(), apiLib.resolve("crtbegin_so.o").toString()));
            link.addAll(objects);
            link.addAll(List.of("--whole-archive", kit.resolve("runtime.a").toString(),
                "--no-whole-archive", kit.resolve("libs.a").toString(), "-L" + apiLib, "-L" + abiLib,
                "-landroid", "-llog", "-lOpenSLES", "--start-group", "-l:libc++_static.a",
                "-l:libc++abi.a", "-l:libunwind.a", kit.resolve("builtins.a").toString(),
                "--end-group", "-ldl", "-lm", "-lc", apiLib.resolve("crtend_so.o").toString()));
            run(context, stage, "Native linker", link);
            if (!input.equals(inputId(context))) throw new IOException("The game image changed during compilation.");
            if (Files.size(output) == 0 || !output.toFile().setReadOnly())
                throw new IOException("Could not make the game runtime read-only.");
            Files.move(output, library(context).toPath(), StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE);
            writeText(done, input);
        } finally {
            clearJob(stage);
        }
    }
}
