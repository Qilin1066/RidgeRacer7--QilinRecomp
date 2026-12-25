package io.github.qilin1066.ridgeracer7;

import android.app.ActivityManager;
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
import java.util.Collections;
import java.util.Comparator;
import java.util.List;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorCompletionService;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

final class DeviceBuild {
    // The CPU the app's libraries were installed for: ARM64 on a phone, x86_64 in CI's emulator
    // (the self-test APK). Everything the build compiles and links is for that CPU.
    private static final boolean X86_64 = System.getProperty("os.arch", "").contains("x86_64");
    private static final String TRIPLE = X86_64 ? "x86_64-linux-android" : "aarch64-linux-android";
    private static final String PLATFORM = TRIPLE + "33";
    private static final String ABI_LIB = "sysroot/usr/lib/" + TRIPLE;
    private static final String API_LIB = ABI_LIB + "/33";
    private static final List<String> REQUIRED_KIT_FILES = List.of(
        "runtime.a", "libs.a", "builtins.a",
        "include/qilin/rt/cpu.hpp", "clang/include/stddef.h", "sysroot/usr/include/c++/v1/vector",
        ABI_LIB + "/libc++_static.a", ABI_LIB + "/libc++abi.a", ABI_LIB + "/libunwind.a",
        API_LIB + "/crtbegin_so.o", API_LIB + "/crtend_so.o", API_LIB + "/libandroid.so",
        API_LIB + "/liblog.so", API_LIB + "/libOpenSLES.so", API_LIB + "/libdl.so",
        API_LIB + "/libm.so", API_LIB + "/libc.so");

    private DeviceBuild() {}

    static File tool(Context context, String name) {
        return new File(context.getApplicationInfo().nativeLibraryDir, "lib" + name + ".so");
    }

    static boolean installed(Context context) { return context.getPackageName().endsWith(".device"); }

    static File log(Context context) { return new File(context.getFilesDir(), "device-build.log"); }

    private static Path work(Context context) {
        return context.getDir("recompile", Context.MODE_PRIVATE).toPath();
    }

    static Path installedBuild(Path root) {
        Path selected = DiscImport.installed(root.resolve("game-runtime"), root.resolve("game-runtime.previous"));
        return Files.exists(selected) ? selected : root;
    }

    static File library(Context context) { return installedBuild(work(context)).resolve("libmain.so").toFile(); }

    private static String kitId(Context context) {
        return BuildConfig.VERSION_CODE + ":" + new File(context.getApplicationInfo().sourceDir).lastModified();
    }

    private static String inputId(Context context, File disc) throws IOException {
        return kitId(context) + ":" + DiscImport.buildIdentity(disc.toPath(), DeviceRecipe.identityFile(disc).toPath());
    }

    private static String readText(Path file) throws IOException {
        return new String(Files.readAllBytes(file), StandardCharsets.UTF_8);
    }

    private static void writeText(Path file, String contents) throws IOException {
        Files.write(file, contents.getBytes(StandardCharsets.UTF_8));
    }

    static boolean ready(Context context, File disc) {
        if (!installed(context)) return true;
        try {
            Path build = installedBuild(work(context));
            return Durable.whole(build.resolve("libmain.so"), build.resolve("complete"), inputId(context, disc));
        } catch (IOException e) {
            return false;
        }
    }

    private static void unpack(Context context, Path kit) throws IOException {
        String version = kitId(context);
        if (reusableKit(kit, version)) return;
        try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(
                context.getAssets().open("device-kit.zip")))) {
            replaceKit(kit, zip, version);
        }
    }

    static void replaceKit(Path kit, ZipInputStream zip, String version) throws IOException {
        Path staging = Files.createTempDirectory(kit.getParent(), ".compiler-kit-");
        try {
            for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                String name = entry.getName();
                if (name.indexOf('\0') >= 0) throw new IOException("Invalid path in the compiler kit.");
                Path output = staging.resolve(name).normalize();
                if (!output.startsWith(staging) || output.equals(staging)) throw new IOException("Invalid path in the compiler kit.");
                if (entry.isDirectory()) {
                    Files.createDirectories(output);
                } else {
                    Files.createDirectories(output.getParent());
                    Files.copy(zip, output);
                }
            }
            String missing = missingKitFile(staging);
            if (missing != null) throw new IOException("The compiler kit is missing " + missing + ".");
            Files.write(staging.resolve("apk-version"), version.getBytes(StandardCharsets.UTF_8), StandardOpenOption.CREATE_NEW);
            DiscImport.publish(staging, kit, kit.resolveSibling("kit.previous"));
        } catch (IOException | RuntimeException failure) {
            try {
                DiscImport.remove(staging);
            } catch (IOException cleanup) {
                failure.addSuppressed(cleanup);
            }
            throw failure;
        }
    }

    static boolean reusableKit(Path kit, String version) {
        try {
            return readText(kit.resolve("apk-version")).equals(version) && missingKitFile(kit) == null;
        } catch (IOException badCache) {
            return false;
        }
    }

    private static String missingKitFile(Path kit) throws IOException {
        for (String required : REQUIRED_KIT_FILES) {
            Path file = kit.resolve(required);
            if (!Files.isRegularFile(file) || Files.size(file) == 0) return required;
        }
        return null;
    }

    // What the compiled files depend on besides themselves: the compiler, and every header it may read, by their contents
    // (an app update that brings the same ones keeps the files). Read once for each kit unpacked.
    private static String compilerId(Context context, Path kit) throws IOException {
        Path known = kit.resolve("compiler-id");
        if (Files.isRegularFile(known) && Files.size(known) > 0) return readText(known);
        List<String> parts = new ArrayList<>(List.of(ObjectCache.digest(tool(context, "qilin_clang").toPath())));
        for (String folder : List.of("include", "clang/include", "sysroot/usr/include")) {
            List<Path> headers;
            try (Stream<Path> found = Files.walk(kit.resolve(folder))) {
                headers = found.filter(Files::isRegularFile).sorted().collect(Collectors.toList());
            }
            for (Path header : headers) {
                parts.add(kit.relativize(header).toString());
                parts.add(ObjectCache.digest(header));
            }
        }
        String id = ObjectCache.key(parts);
        writeText(known, id);
        return id;
    }

    private static void appendLog(Context context, String text) throws IOException {
        Files.write(log(context).toPath(), text.getBytes(StandardCharsets.UTF_8), StandardOpenOption.CREATE, StandardOpenOption.APPEND);
    }

    // A program Android ended (SIGKILL), for want of memory.
    static final class KilledException extends Durable.Killed {
        KilledException(String stage) {
            super(stage + " was stopped by Android: the device ran out of memory. Close other apps, then tap Build game again: "
                + "what is already compiled is kept.");
        }
    }

    static void run(Context context, Path directory, String stage, List<String> args)
            throws IOException, InterruptedException {
        // The self-test APK runs each program under its tracer (selftest-trace.c): a call the system
        // call filter refuses is named in the log.
        File tracer = tool(context, "qilin_trace");
        if (BuildConfig.DEBUG && tracer.exists()) {
            List<String> traced = new ArrayList<>(args);
            traced.add(0, tracer.getPath());
            args = traced;
        }
        ProcessBuilder process = new ProcessBuilder(args);
        process.directory(directory.toFile());
        process.redirectInput(new File("/dev/null"));
        process.environment().put("TMPDIR", directory.toString());
        // An app has no home folder; zig's compiler wants one, and its caches, somewhere it can write.
        String home = context.getFilesDir().getPath();
        process.environment().put("HOME", home);
        process.environment().put("ZIG_GLOBAL_CACHE_DIR", home + "/zig-cache");
        process.environment().put("ZIG_LOCAL_CACHE_DIR", home + "/zig-cache");
        process.redirectErrorStream(true);
        process.redirectOutput(ProcessBuilder.Redirect.appendTo(log(context)));
        Process child = process.start();
        try {
            int code = child.waitFor();
            if (Room.killed(code)) throw new KilledException(stage);
            if (code != 0) throw new IOException(stage + " failed (" + code + "). See the build log.");
        } catch (InterruptedException e) {
            child.destroyForcibly();
            boolean interruptedAgain = false;
            for (;;) {
                try {
                    child.waitFor();
                    break;
                } catch (InterruptedException ignored) {
                    interruptedAgain = true;
                }
            }
            if (interruptedAgain) Thread.currentThread().interrupt();
            throw e;
        }
    }

    // As run, for the long steps beside the compilers: one that Android ends for want of memory is started again (Durable).
    // `into`: the folder it writes its files to, or null.
    static void runAgain(Context context, Path directory, String stage, List<String> args, Path into)
            throws IOException, InterruptedException {
        Durable.again(stage, into, line -> appendLog(context, line), () -> run(context, directory, stage, args));
    }

    static void checkDisc(Context context, File disc) throws IOException, InterruptedException {
        DeviceRecipe.checkDisc(context, work(context), disc);
    }

    // Why there is no room for a build, or null (Room.toBuild).
    static String roomProblem(Context context, boolean afresh, long free) { return Room.toBuild(work(context), afresh, free); }

    private interface Locked { void run() throws IOException, InterruptedException; }

    private static final class BuildStage implements AutoCloseable {
        final Path directory;

        BuildStage(Path directory) throws IOException {
            this.directory = directory;
            DiscImport.remove(directory);
            Files.createDirectory(directory);
        }

        @Override public void close() throws IOException {
            DiscImport.remove(directory);
        }
    }

    private static void withBuildLock(Path root, Locked body) throws IOException, InterruptedException {
        try (FileChannel channel = FileChannel.open(root.resolve("build.lock"),
                StandardOpenOption.CREATE, StandardOpenOption.WRITE);
             FileLock lock = channel.tryLock()) {
            if (lock == null) throw new IOException("A build is already running.");
            body.run();
        } catch (OverlappingFileLockException e) {
            throw new IOException("A build is already running.", e);
        }
    }

    // `afresh`: from nothing, for a build that is there and doesn't start (removeBuild).
    static void build(Context context, boolean afresh, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            if (afresh) removeBuild(root);
            buildLocked(context, root, progress);
        });
    }

    // Everything a build made or unpacked. (At the folder's top: where an earlier version kept its library.)
    private static void removeBuild(Path root) throws IOException {
        for (String made : Room.MADE) DiscImport.remove(root.resolve(made));
    }

    // The game off this device: its build and the disc's copies. The saves are elsewhere, and stay.
    static void removeGame(Context context, List<Path> discs) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            removeBuild(root);
            for (Path disc : discs) DiscImport.removeAll(disc);
        });
    }

    // The sources compiled and linked with the runtime into libmain.so in the stage folder (`generated`
    // on the include path): the same steps for the game and for the self-test (which keeps nothing: cache is null).
    // Several files are compiled at a time, the largest first, as many as the cores and the free memory allow; one compiled
    // before (a build that was stopped, an app update that left it the same) is taken as it is.
    private static Path compileAndLink(Context context, Path kit, Path stage, Path generated, List<Path> sources,
            ObjectCache cache, Consumer<String> progress) throws IOException, InterruptedException {
        String clang = tool(context, "qilin_clang").getPath();
        Path include = kit.resolve("sysroot/usr/include");
        // (Hidden: the game's 14,000 functions are the library's own. Visible, each was in its table of names for the
        // system to look through, and a call from one file to another went by way of a stub that loads the address.)
        List<String> flags = new ArrayList<>(List.of("--target=" + PLATFORM,
            "-std=c++23", "-O2", "-DNDEBUG", "-fPIC", "-fvisibility=hidden", "-ffp-contract=off", "-w", "-nostdinc"));
        flags.addAll(DeviceRecipe.compilerFlags());
        List<String> common = new ArrayList<>(flags);
        if (cache != null) {
            common.add(compilerId(context, kit));
            List<Path> headers;
            try (Stream<Path> entries = Files.walk(generated)) {
                headers = entries.filter(file -> file.toString().endsWith(".hpp")).sorted().collect(Collectors.toList());
            }
            for (Path header : headers) {
                common.add(generated.relativize(header).toString());
                common.add(ObjectCache.digest(header));
            }
        }
        String[] objects = new String[sources.size()], keys = new String[sources.size()];
        List<Integer> order = new ArrayList<>();
        for (int i = 0; i < sources.size(); ++i) {
            if (cache != null) {
                List<String> parts = new ArrayList<>(common);
                parts.add(generated.relativize(sources.get(i)).toString());
                parts.add(ObjectCache.digest(sources.get(i)));
                keys[i] = ObjectCache.key(parts);
                Path kept = cache.find(keys[i]);
                if (kept != null) {
                    objects[i] = kept.toString();
                    continue;
                }
            }
            order.add(i);
        }
        order.sort(Comparator.comparingLong((Integer i) -> -Room.work(sources.get(i).getFileName().toString(), sources.get(i).toFile().length())));
        final int kept = sources.size() - order.size();
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        context.getSystemService(ActivityManager.class).getMemoryInfo(memory);
        int jobs = Room.compilers(memory.availMem - memory.threshold, DeviceRecipe.COMPILE_MEMORY_MB << 20,
            Runtime.getRuntime().availableProcessors(), order.size());
        appendLog(context, "Compiling " + order.size() + " files, " + jobs + " at a time (" + kept + " kept from an earlier build)\n");
        progress.accept("Compiling " + kept + " of " + sources.size() + " files…");
        List<List<String>> commands = new ArrayList<>(Collections.nCopies(sources.size(), null));
        ExecutorService pool = Executors.newFixedThreadPool(jobs);
        try {
            // (Each says -1, or which file it was that Android ended the compiler of.)
            ExecutorCompletionService<Integer> compiles = new ExecutorCompletionService<>(pool);
            for (int i : order) {
                String object = stage.resolve("chunk-" + i + ".o").toString();
                objects[i] = object;
                List<String> compile = new ArrayList<>(List.of(clang, "clang"));
                compile.addAll(flags);
                compile.addAll(List.of("-isystem", include.resolve("c++/v1").toString(),
                    "-isystem", kit.resolve("clang/include").toString(),
                    "-isystem", include.resolve(TRIPLE).toString(), "-isystem", include.toString(),
                    "-I", kit.resolve("include").toString(), "-I", generated.toString(),
                    "-c", sources.get(i).toString(), "-o", object));
                commands.set(i, compile);
                compiles.submit(() -> {
                    try {
                        run(context, stage, "Compiling " + sources.get(i).getFileName(), compile);
                    } catch (KilledException e) {
                        return i;
                    }
                    if (cache != null) objects[i] = cache.keep(keys[i], new java.io.File(object).toPath()).toString();
                    return -1;
                });
            }
            int done = kept;
            List<Integer> again = new ArrayList<>();
            for (int ended = 0; ended < order.size(); ++ended) {
                int stopped;
                try {
                    stopped = compiles.take().get();
                } catch (ExecutionException e) {
                    if (e.getCause() instanceof IOException) throw (IOException) e.getCause();
                    throw new IOException("Compiling the game failed: " + e.getCause(), e);
                }
                if (stopped >= 0) again.add(stopped);
                else progress.accept("Compiling " + ++done + " of " + sources.size() + " files…");
            }
            // Those whose compiler Android ended beside the others, for want of memory: one at a time.
            for (int i : again) {
                String name = sources.get(i).getFileName().toString();
                appendLog(context, name + ": its compiler was ended for want of memory; again on its own\n");
                run(context, stage, "Compiling " + name, commands.get(i));
                if (cache != null) objects[i] = cache.keep(keys[i], new java.io.File(objects[i]).toPath()).toString();
                progress.accept("Compiling " + ++done + " of " + sources.size() + " files…");
            }
        } finally {
            // (After a failure or a stop: the compilers still running are ended, run's InterruptedException, before the
            // folder they write to is cleared.)
            pool.shutdownNow();
            pool.awaitTermination(10, TimeUnit.SECONDS);
        }
        progress.accept("Linking the game runtime…");
        Path abiLib = kit.resolve(ABI_LIB);
        Path apiLib = kit.resolve(API_LIB);
        Path output = stage.resolve("libmain.so");
        List<String> link = new ArrayList<>(List.of(clang, "ld.lld", "-m", X86_64 ? "elf_x86_64" : "aarch64linux",
            "-shared", "--no-undefined", "--eh-frame-hdr",
            // (The runtime's calls to itself go straight there too: nothing else in the process defines its names.)
            "-Bsymbolic"));
        if (!X86_64) link.add("--fix-cortex-a53-843419");
        link.addAll(List.of("-z", "now", "-z", "relro", "-z", "max-page-size=16384", "-soname", "libmain.so",
            "-o", output.toString(), apiLib.resolve("crtbegin_so.o").toString()));
        link.addAll(List.of(objects));
        link.addAll(List.of("--whole-archive", kit.resolve("runtime.a").toString(),
            "--no-whole-archive", kit.resolve("libs.a").toString(), "-L" + apiLib, "-L" + abiLib,
            "-landroid", "-llog", "-lOpenSLES", "--start-group", "-l:libc++_static.a",
            "-l:libc++abi.a", "-l:libunwind.a", kit.resolve("builtins.a").toString(),
            "--end-group", "-ldl", "-lm", "-lc", apiLib.resolve("crtend_so.o").toString()));
        runAgain(context, stage, "Native linker", link, null);
        return output;
    }

    // The toolchain on this device, end to end, without a disc: the recompiler started, then the
    // compiler and the linker run as a build runs them on the lifted code's stand-ins
    // (tools/player-kit/link_check.cpp; the recompiler has no program of its own to make). CI runs
    // it in an emulator (a debug APK, LauncherActivity's qilin.selftest extra).
    static void selfTest(Context context, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            writeText(log(context).toPath(), "Self-test\n");
            Path kit = root.resolve("kit");
            unpack(context, kit);
            try (BuildStage build = new BuildStage(root.resolve("selftest"))) {
                Path stage = build.directory;
                // The compiler on its own first, from this app's process (Android's system call
                // filter applies to it, not to a debugging shell's).
                run(context, stage, "Self-test compiler version", List.of(tool(context, "qilin_clang").getPath(), "version"));
                run(context, stage, "Self-test recompiler", List.of(tool(context, "qilin_lift").getPath(), "--version"));
                Path output = compileAndLink(context, kit, stage, stage,
                    List.of(kit.resolve("selftest/link_check.cpp")), null, progress);
                if (Files.size(output) == 0) throw new IOException("The self-test linked an empty library.");
            }
        });
    }

    private static void buildLocked(Context context, Path root, Consumer<String> progress)
            throws IOException, InterruptedException {
        Path kit = root.resolve("kit");
        File disc = DeviceRecipe.input(context);
        String input = inputId(context, disc);
        writeText(log(context).toPath(), "Preparing the game on this device\n");
        progress.accept("Preparing compiler files…");
        unpack(context, kit);
        checkDisc(context, disc);
        boolean published = false;
        try (BuildStage build = new BuildStage(root.resolve("job"))) {
            Path stage = build.directory;
            Path generated = Files.createDirectory(stage.resolve("generated"));
            progress.accept("Recompiling your game image…");
            DeviceRecipe.generate(context, disc, kit, stage, generated);
            List<Path> sources;
            try (Stream<Path> entries = Files.walk(generated)) {
                sources = entries.filter(file -> file.toString().endsWith(".cpp")).sorted()
                    .collect(Collectors.toList());
            }
            if (sources.size() < 2) throw new IOException("The recompiler did not generate game code.");
            ObjectCache cache = new ObjectCache(root.resolve("objects"));
            Path output = compileAndLink(context, kit, stage, generated, sources, cache, progress);
            if (!input.equals(inputId(context, disc))) throw new IOException("The game image changed during compilation.");
            if (Files.size(output) == 0 || !output.toFile().setReadOnly())
                throw new IOException("Could not make the game runtime read-only.");
            publishBuild(root, output, input);
            cache.trim();
            published = true;
        } catch (IOException failure) {
            if (!published) throw failure;
            String warning = "The runtime was installed, but temporary build files could not be removed: " + failure + "\n";
            try {
                Files.write(log(context).toPath(), warning.getBytes(StandardCharsets.UTF_8), StandardOpenOption.APPEND);
            } catch (IOException logFailure) {
                android.util.Log.w("QilinRecomp", warning, logFailure);
            }
        }
    }

    static void publishBuild(Path root, Path output, String input) throws IOException {
        Path release = Files.createDirectory(output.resolveSibling("published"));
        writeText(release.resolve("complete"), Durable.receipt(input, output));
        Files.move(output, release.resolve("libmain.so"), StandardCopyOption.ATOMIC_MOVE);
        DiscImport.publish(release, root.resolve("game-runtime"), root.resolve("game-runtime.previous"));
    }
}
