package io.github.qilin1066.ridgeracer7;

import java.util.ArrayList;
import java.util.List;

// What a chosen folder must have before its gigabytes are copied: they were copied whole, and only then was a file said to
// be missing. Plain Java, no Android classes: tools/tests/android/LauncherRulesTest.java.
final class DiscNeeds {
    private static final String DISC = "PS3_GAME/USRDIR/";
    // (The disc's own files as title.hpp's kDiscFiles has them. Without one the copy of gigabytes was made, and the game built, and it
    // stopped as it started.)
    static final String[] FILES = {
        DISC + "EBOOT.elf", "dev_flash/data/font/SCE-PS3-NR-R-JPN.TTF", "dev_flash/data/font/SCE-PS3-NR-R-EXT.TTF",
        DISC + "RR7.DAT", DISC + "BGM.nub", DISC + "Game_DJ.nub", DISC + "title.pam", DISC + "title2.pam", DISC + "intro.pam",
        DISC + "ending.pam", DISC + "auroravision.pam", DISC + "e3.pam", DISC + "menu.pam" };
    // What a file over 4 GB is called in parts, as a FAT32 drive has it: this after its name for the first. The game reads them so.
    static final String FIRST_PART = ".66600";

    interface Folder {
        // Whether the folder has a file (or a folder) of this name, in any letters; names as they are on a PS3.
        boolean has(String path) throws java.io.IOException;
    }

    private DiscNeeds() {}

    // Whether what a folder's app lists is this file or folder, in any letters. (Not by its size: 0 is also what an app that
    // doesn't know it says, and a whole folder was refused for it. The copy finds an empty file.)
    static boolean is(String listed, String name) { return listed.equalsIgnoreCase(name); }

    // The folder that is the game's: the one chosen, or the only one in it that holds a PS3_GAME. The folder above the game's
    // ("Games", a card's) was refused, where the computers take it. None or several: the one chosen, and problem() says why not.
    static String discFolder(String chosen, List<String> inside, Discs disc) throws java.io.IOException {
        if (disc.in(chosen)) return chosen;
        String found = null;
        for (String folder : inside) {
            if (!disc.in(folder)) continue;
            if (found != null) return chosen;
            found = folder;
        }
        return found != null ? found : chosen;
    }
    interface Discs {
        boolean in(String folder) throws java.io.IOException;  // whether PS3_GAME is right in it
    }

    // The console's own updater, beside the game on the disc: no game reads it, and it is hundreds of megabytes.
    static boolean leftOut(String place, String listed) { return place.isEmpty() && is(listed, "PS3_UPDATE"); }

    // The name a copy gives an entry of `place` ("" or "PS3_GAME/"): the PS3's own letters for the files above and the folders
    // they are in, which are looked for by them, whatever a PC or another app made of them.
    static String name(String place, String listed) {
        String path = place + listed;
        for (String file : FILES)
            if (file.regionMatches(true, 0, path, 0, path.length()) && (file.length() == path.length() || file.charAt(path.length()) == '/'))
                return file.substring(place.length(), path.length());
            else if (file.startsWith(DISC) && path.length() == file.length() + FIRST_PART.length() && file.regionMatches(true, 0, path, 0, file.length())
                && path.substring(file.length()).matches("\\.666[0-9][0-9]"))
                return file.substring(place.length()) + path.substring(file.length());  // (a split file's part)
        return listed;
    }

    // Null if the folder has all of it, else what to tell the player. image: a disc image lies in the folder.
    static String problem(Folder folder, boolean image) throws java.io.IOException {
        StringBuilder text = new StringBuilder();
        boolean disc = folder.has("PS3_GAME");
        List<String> missing = new ArrayList<>();
        for (String file : FILES) if ((disc || !file.startsWith("PS3_GAME/")) && !folder.has(file)
            && !(file.startsWith(DISC) && !file.endsWith(".elf") && folder.has(file + FIRST_PART))) missing.add(file);
        if (disc && missing.isEmpty()) return null;
        if (!disc) {
            text.append(image ? "A disc image (.iso) can't be used on this device as it is." : "This folder has no PS3_GAME folder in it.");
            text.append(" Choose the folder that holds PS3_GAME.");
        }
        if (!missing.isEmpty()) {
            text.append(text.length() == 0 ? "" : "\n").append("Missing from the folder: ").append(String.join(", ", missing));
            text.append("\nThis device can't make these files.");
        }
        return text.append(" On a PC, this project's launcher makes the whole folder from your disc image, with your RPCS3 beside it: "
            + "copy that folder to this device. In a disc folder of your own, put RPCS3's dev_flash folder beside PS3_GAME first.").append("\nNothing was copied.").toString();
    }
}
