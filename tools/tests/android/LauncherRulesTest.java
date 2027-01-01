package io.github.qilin1066.ridgeracer7;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

// What the Android app decides without a device: the space and memory a copy or build needs, the Vulkan version, how the
// game ended, the compiled files it keeps, and the disc's copy (run.sh).
final class LauncherRulesTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) throws Exception {
        final long gb = 1L << 30;
        check(Room.problem("the copy", 7 * gb, 8 * gb) == null && Room.problem("the copy", 7 * gb, 7 * gb) == null, "room enough");
        check(Room.problem("the copy", 7 * gb, 0) == null && Room.problem("the copy", 0, gb) == null, "not known: not refused");
        String problem = Room.problem("the copy", 7 * gb, 5 * gb);
        check(problem.contains("5120 MB free") && problem.contains("the copy needs 7168 MB"), "too little: " + problem);
        check(Room.full(new IOException("x", new IOException("write failed: ENOSPC (No space left on device)"))), "a full device, as a cause");
        check(!Room.full(new IOException("Cannot open a file")) && !Room.full(new IOException()), "another failure");
        check(Room.explain(new IOException("Cannot open a file.")).equals("Cannot open a file."), "a failure in its own words");
        check(Room.explain(new IllegalStateException("x")).contains("IllegalStateException"), "an unexpected one by its name");
        Path root = Files.createTempDirectory("room");
        check(Room.toBuild(root, false, Room.BUILD) == null && Room.toBuild(root, true, Room.BUILD - 1) != null, "a first build");
        Files.createDirectories(root.resolve("kit/bin"));
        Files.write(root.resolve("kit/bin/clang"), new byte[5000]);
        Files.write(root.resolve("libmain.so"), new byte[3000]);
        check(Room.toBuild(root, true, Room.BUILD - 8000) == null, "a rebuild has the room of the build it removes");
        check(Room.toBuild(root, true, Room.BUILD - 8001) != null, "and no more");
        check(Room.toBuild(root, false, Room.BUILD - 8000) != null, "a build that goes on removes nothing");
        check(Room.toBuild(root, true, 0) == null, "not known: not refused");
        DiscImport.remove(root);
        check(Room.killed(137) && !Room.killed(1) && !Room.killed(139), "Android's kill");
        check(Room.compilers(8 * gb, 900L << 20, 8, 70) == 8 && Room.compilers(3 * gb, 900L << 20, 8, 70) == 3, "by cores, then memory");
        check(Room.compilers(-1, 900L << 20, 8, 70) == 1 && Room.compilers(8 * gb, 900L << 20, 8, 0) == 1, "one at the least");
        check(Room.compilers(8 * gb, 900L << 20, 8, 2) == 2, "no more than there are files");
        check(Room.work("spu_p41.cpp", 1400) > Room.work("lifted_00260000.cpp", 3100) && Room.work("shaders.cpp", 14000) < 3100, "the longest compile first");

        check(VulkanSupport.enough(0x00403000) && !VulkanSupport.enough(0x00402000) && !VulkanSupport.enough(0), "Vulkan 1.3 is needed");
        check(VulkanSupport.status(0x00401000).equals("This device has Vulkan 1.1. The game needs Vulkan 1.3."), "and said");

        // (ApplicationExitInfo's reasons: 1 left by itself, 2 a signal, 3 memory, 5 a native crash, 6 not answering.)
        check(GameExit.text(1, 0, 100).isEmpty() && GameExit.text(2, 9, 100).isEmpty(), "the game was left");
        check(!GameExit.text(5, 11, 100).isEmpty() && !GameExit.text(1, 1, 100).isEmpty() && !GameExit.text(6, 0, 100).isEmpty(), "it stopped");
        check(!GameExit.text(3, 0, 100).isEmpty() && GameExit.text(3, 0, 400).isEmpty(), "memory: said only when it was on screen");
        check(GameExit.text(2, 9, 100, false, false).equals(GameExit.text(3, 0, 100)), "killed in front, on a phone that doesn't record why: memory");
        check(GameExit.text(2, 9, 100, false, true).isEmpty() && GameExit.text(2, 9, 100, true, false).isEmpty() && GameExit.text(2, 9, 400, false, false).isEmpty(),
            "the game's own end, a phone that would have said memory, and the player elsewhere: nothing");
        Path home = Files.createTempDirectory("left");
        check(!GameExit.left(home.toFile(), 41), "no end noted");
        GameExit.leaving(home.toFile(), 41);
        check(GameExit.left(home.toFile(), 41) && !GameExit.left(home.toFile(), 42), "one process's own end");
        DiscImport.remove(home);

        check(DiscNeeds.discFolder("a", List.of("b", "c"), "a"::equals).equals("a"), "the game's folder chosen");
        check(DiscNeeds.discFolder("a", List.of("b", "c"), "c"::equals).equals("c"), "the folder above it");
        check(DiscNeeds.discFolder("a", List.of("b", "c"), one -> !one.equals("a")).equals("a"), "two games in it: neither is taken");
        check(DiscNeeds.leftOut("", "ps3_update") && !DiscNeeds.leftOut("PS3_GAME/", "PS3_UPDATE") && !DiscNeeds.leftOut("", "PS3_GAME"), "the console's updater isn't copied");
        check(CopyMarks.chosen(CopyMarks.of("content://x/tree/a%23b", "primary:Games/RR7")).equals("content://x/tree/a%23b")
            && CopyMarks.chosen(CopyMarks.of("content://x", null)).equals("content://x") && CopyMarks.chosen(null) == null, "the folder to go on from");
        check(!Room.explainSaves(new IOException("ENOSPC (No space left on device)")).contains("compiled") && Room.explainSaves(new IOException()).contains("IOException"),
            "a backup that failed, in words");
        Path zip = Files.createTempFile("backup", ".zip");
        Files.write(zip, new byte[] { 1, 2, 3 });
        check(WholeCopy.same(zip, new java.io.ByteArrayInputStream(new byte[] { 1, 2, 3 })), "a backup that arrived whole");
        check(!WholeCopy.same(zip, new java.io.ByteArrayInputStream(new byte[] { 1, 2 })) && !WholeCopy.same(zip, new java.io.ByteArrayInputStream(new byte[0])), "one cut short");
        Files.delete(zip);

        List<String> whole = List.of("PS3_GAME", "PS3_GAME/USRDIR/EBOOT.elf", "dev_flash/data/font/SCE-PS3-NR-R-JPN.TTF", "dev_flash/data/font/SCE-PS3-NR-R-EXT.TTF",
            "PS3_GAME/USRDIR/RR7.DAT", "PS3_GAME/USRDIR/BGM.nub", "PS3_GAME/USRDIR/Game_DJ.nub", "PS3_GAME/USRDIR/title.pam", "PS3_GAME/USRDIR/title2.pam",
            "PS3_GAME/USRDIR/intro.pam", "PS3_GAME/USRDIR/ending.pam", "PS3_GAME/USRDIR/auroravision.pam", "PS3_GAME/USRDIR/e3.pam", "PS3_GAME/USRDIR/menu.pam");
        List<String> noMusic = new java.util.ArrayList<>(whole), split = new java.util.ArrayList<>(whole);
        noMusic.remove("PS3_GAME/USRDIR/BGM.nub");
        check(DiscNeeds.problem(noMusic::contains, false).contains("Missing from the folder: PS3_GAME/USRDIR/BGM.nub\n"), "a file of the disc's missing, before gigabytes are copied");
        split.set(split.indexOf("PS3_GAME/USRDIR/RR7.DAT"), "PS3_GAME/USRDIR/RR7.DAT.66600");
        check(DiscNeeds.problem(split::contains, false) == null, "the archive in parts, as a FAT32 drive has it");
        check(DiscNeeds.problem(whole::contains, false) == null && DiscNeeds.problem(whole::contains, true) == null, "a whole folder, an image beside it or not");
        String lacks = DiscNeeds.problem(List.of("PS3_GAME", whole.get(2))::contains, false);
        check(lacks.contains(whole.get(1)) && lacks.contains(whole.get(3)) && !lacks.contains(whole.get(2)) && lacks.endsWith("Nothing was copied."),
            "only what is missing is named: " + lacks);
        check(lacks.contains("put RPCS3's dev_flash folder beside PS3_GAME") && !lacks.contains("or disc folder"), "the PC's launcher adds the fonts to an image's folder alone: " + lacks);
        check(DiscNeeds.problem(path -> false, true).startsWith("A disc image (.iso)") && DiscNeeds.problem(path -> false, false).startsWith("This folder has no PS3_GAME"),
            "a disc image, and another folder");
        check(DiscNeeds.is("ps3_game", "PS3_GAME") && !DiscNeeds.is("PS3_GAME2", "PS3_GAME"), "a folder in small letters is the same folder");
        check(DiscNeeds.name("", "ps3_game").equals("PS3_GAME") && DiscNeeds.name("PS3_GAME/USRDIR/", "eboot.ELF").equals("EBOOT.elf")
            && DiscNeeds.name("dev_flash/data/font/", "sce-ps3-nr-r-jpn.ttf").equals("SCE-PS3-NR-R-JPN.TTF")
            && DiscNeeds.name("PS3_GAME/USRDIR/", "RR7.dat").equals("RR7.DAT"), "copied under the names looked for");
        check(DiscNeeds.name("", "Ps3").equals("Ps3") && DiscNeeds.name("PS3_GAME/USRDIR/", "other.dat").equals("other.dat")
            && DiscNeeds.name("other/", "eboot.elf").equals("eboot.elf"), "all else as it is");
        check(!ObjectCache.key(List.of("ab", "c")).equals(ObjectCache.key(List.of("a", "bc"))), "two lists, two keys");
        Path folder = Path.of(args[0]);
        Files.createDirectories(folder);
        Path objects = folder.resolve("objects"), made = folder.resolve("chunk-0.o");
        String key = ObjectCache.key(List.of("source", "flags")), other = ObjectCache.key(List.of("other"));
        ObjectCache first = new ObjectCache(objects);
        check(first.find(key) == null, "nothing kept yet");
        Files.writeString(made, "compiled");
        Path kept = first.keep(key, made);
        check(!Files.exists(made) && Files.readString(kept).equals("compiled"), "kept");
        Files.writeString(made, "another");
        first.keep(other, made);
        ObjectCache second = new ObjectCache(objects);
        check(kept.equals(second.find(key)), "found by the next build");
        second.trim();
        check(second.find(key) != null && second.find(other) == null, "what a whole build didn't use goes");
        Files.writeString(kept, "comp");
        check(new ObjectCache(objects).find(key) == null, "one cut short is compiled again");

        // A copy that was cut off goes on from the files it has whole.
        Path copy = folder.resolve("disc.importing"), list = folder.resolve("disc.importing.files");
        Files.createDirectories(copy);
        Files.writeString(copy.resolve("left"), "an earlier version's");
        CopyMarks marks = new CopyMarks(list, "folder one", copy);
        check(CopyMarks.from(list, copy) == null, "nothing noted");
        marks.begin();
        check(!Files.exists(copy.resolve("left")), "files that nothing speaks for go");
        Files.createDirectories(copy.resolve("PS3_GAME"));
        Files.writeString(copy.resolve("PS3_GAME/a"), "whole");
        marks.add("PS3_GAME/a", 5, 77);
        marks.finish();
        Files.writeString(copy.resolve("PS3_GAME/b"), "cut sho");
        marks = new CopyMarks(list, "folder one", copy);
        marks.begin();
        check("folder one".equals(CopyMarks.from(list, copy)), "of which folder");
        check(marks.has("PS3_GAME/a", 5, 77), "a file it has");
        check(!marks.has("PS3_GAME/a", 5, 78) && !marks.has("PS3_GAME/a", 6, 77), "one changed since");
        check(!marks.has("PS3_GAME/b", 12, 77), "one it was in the middle of");
        marks.add("PS3_GAME/a", 5, -1);
        check(!marks.has("PS3_GAME/a", 5, -1), "one whose app doesn't say when it was changed");
        Files.writeString(copy.resolve("PS3_GAME/a"), "who");
        check(!marks.has("PS3_GAME/a", 5, 77), "one cut short");
        marks = new CopyMarks(list, "folder two", copy);
        check(Files.exists(copy.resolve("PS3_GAME/a")), "another folder chosen: nothing goes yet");
        marks.begin();
        check(!Files.exists(copy.resolve("PS3_GAME")) && !marks.has("PS3_GAME/a", 5, 77), "it begins anew");

        // "Remove" takes each copy, and nothing beside them.
        Path disc = folder.resolve("disc"), saves = folder.resolve("saves");
        Files.createDirectories(disc.resolve("PS3_GAME/USRDIR"));
        Files.writeString(disc.resolve("PS3_GAME/USRDIR/EBOOT.elf"), "game");
        Files.createDirectories(folder.resolve("disc.previous"));
        Files.writeString(saves, "saves");
        check(DiscImport.size(disc) == 4, "a copy's size");
        // (A removal the app was ended in: what is left is no game, and can still be removed.)
        for (String file : whole.subList(1, whole.size())) {
            Files.createDirectories(disc.resolve(file).getParent());
            Files.writeString(disc.resolve(file), "x");
        }
        check(DiscImport.complete(disc), "a whole copy");
        Files.move(disc.resolve("PS3_GAME/USRDIR/RR7.DAT"), disc.resolve("PS3_GAME/USRDIR/RR7.DAT.66600"));
        check(DiscImport.complete(disc), "one with the archive in parts");
        check(DiscNeeds.name("PS3_GAME/USRDIR/", "rr7.dat.66600").equals("RR7.DAT.66600") && DiscNeeds.name("PS3_GAME/USRDIR/", "Rr7.Dat.66601").equals("RR7.DAT.66601")
            && DiscNeeds.name("PS3_GAME/USRDIR/", "rr7.dat.66600x").equals("rr7.dat.66600x") && DiscNeeds.name("PS3_GAME/USRDIR/", "other.66600").equals("other.66600"),
            "parts in other letters are copied under the names looked for, or a good copy is thrown away");
        Files.write(disc.resolve("PS3_GAME/USRDIR/intro.pam"), new byte[0]);
        check(!DiscImport.complete(disc) && DiscImport.missing(disc).equals("PS3_GAME/USRDIR/intro.pam"), "one with an empty film isn't, and it is named");
        Files.writeString(disc.resolve("PS3_GAME/USRDIR/intro.pam"), "x");
        Files.delete(disc.resolve("PS3_GAME/USRDIR/EBOOT.elf"));
        check(!DiscImport.complete(disc) && DiscImport.anything(disc), "a removal's rest is seen");
        DiscImport.removeAll(disc);
        check(!DiscImport.anything(disc), "nothing left to remove");
        check(!Files.exists(disc) && !Files.exists(folder.resolve("disc.previous")) && !Files.exists(copy) && !Files.exists(list), "all gone");
        check(Files.readString(saves).equals("saves"), "the saves stay");
        System.out.println("LauncherRulesTest: ok");
    }
}
