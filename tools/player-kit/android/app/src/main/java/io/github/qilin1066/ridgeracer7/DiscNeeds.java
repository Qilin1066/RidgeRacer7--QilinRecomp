package io.github.qilin1066.ridgeracer7;

import java.util.ArrayList;
import java.util.List;

// What a chosen folder must have before its gigabytes are copied: they were copied whole, and only then was a file said to
// be missing. Plain Java, no Android classes: tools/tests/android/LauncherRulesTest.java.
final class DiscNeeds {
    static final String[] FILES = {
        "PS3_GAME/USRDIR/EBOOT.elf", "dev_flash/data/font/SCE-PS3-NR-R-JPN.TTF", "dev_flash/data/font/SCE-PS3-NR-R-EXT.TTF" };

    interface Folder {
        // Whether the folder has a file (or a folder) of this name, with something in it; names as they are on a PS3.
        boolean has(String path) throws java.io.IOException;
    }

    private DiscNeeds() {}

    // Null if the folder has all of it, else what to tell the player. image: a disc image lies in the folder.
    static String problem(Folder folder, boolean image) throws java.io.IOException {
        StringBuilder text = new StringBuilder();
        boolean disc = folder.has("PS3_GAME");
        List<String> missing = new ArrayList<>();
        for (String file : FILES) if ((disc || !file.startsWith("PS3_GAME/")) && !folder.has(file)) missing.add(file);
        if (disc && missing.isEmpty()) return null;
        if (!disc) {
            text.append(image ? "A disc image (.iso) can't be used on this device as it is." : "This folder has no PS3_GAME folder in it.");
            text.append(" Choose the folder that holds PS3_GAME.");
        }
        if (!missing.isEmpty()) {
            text.append(text.length() == 0 ? "" : "\n").append("Missing from the folder: ").append(String.join(", ", missing));
            text.append("\nThis device can't make these files.");
        }
        return text.append(" On a PC, this project's launcher makes the whole folder from your disc image or disc folder and your RPCS3: "
            + "copy that folder to this device.").append("\nNothing was copied.").toString();
    }
}
