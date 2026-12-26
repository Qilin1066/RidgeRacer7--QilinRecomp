package io.github.qilin1066.ridgeracer7;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

// The Android app's save backups (SaveBackup.java), on any computer's Java (run.sh).
final class SaveBackupTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }
    private static byte[] zip(String... namesAndTexts) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(out)) {
            for (int i = 0; i < namesAndTexts.length; i += 2) {
                zip.putNextEntry(new ZipEntry(namesAndTexts[i]));
                zip.write(namesAndTexts[i + 1].getBytes("UTF-8"));
                zip.closeEntry();
            }
        }
        return out.toByteArray();
    }
    private static boolean refused(File home, byte[] zip) {
        try {
            SaveBackup.restore(home, new ByteArrayInputStream(zip));
            return false;
        } catch (IOException expected) {
            return true;
        }
    }

    public static void main(String[] args) throws Exception {
        File home = SaveBackup.home(Path.of(args[0]).toFile());
        Path saves = home.toPath().resolve("savedata"), data = saves.resolve("RACE/DATA");
        check(!SaveBackup.exists(home), "no saves at first");
        Files.createDirectories(data.getParent());
        check(!SaveBackup.exists(home), "an empty folder isn't a save");
        Files.writeString(data, "one");
        check(SaveBackup.exists(home), "a save");
        ByteArrayOutputStream backup = new ByteArrayOutputStream();
        SaveBackup.write(home, backup);
        Files.writeString(data, "two");
        SaveBackup.restore(home, new ByteArrayInputStream(backup.toByteArray()));
        check(Files.readString(data).equals("one"), "the backup put back");
        check(Files.readString(home.toPath().resolve("savedata.before-restore/RACE/DATA")).equals("two"), "the saves it replaced are kept");
        check(!Files.exists(home.toPath().resolve("savedata.restoring")), "nothing left over");
        SaveBackup.restore(home, new ByteArrayInputStream(zip("ridgeracer7/dev_hdd0/home/00000001/savedata/RACE/DATA", "pc",
            "ridgeracer7/save-history/savedata/1/DATA", "old", "ridgeracer7/ridgeracer7.ini", "x")));
        check(Files.readString(data).equals("pc") && !Files.exists(saves.resolve("1")), "a PC's data folder, the saves alone");
        byte[] whole = backup.toByteArray();
        check(refused(home, zip("notes.txt", "x")) && refused(home, zip("savedata/../../x", "x"))
            && refused(home, java.util.Arrays.copyOf(whole, 40)) && refused(home, new byte[0])
            && refused(home, java.util.Arrays.copyOf(whole, new String(whole, java.nio.charset.StandardCharsets.ISO_8859_1).indexOf("PK\1\2"))), "what isn't a backup is refused");
        check(Files.readString(data).equals("pc") && !Files.exists(home.toPath().resolve("savedata.restoring")), "and the saves stay");
        Files.move(saves, home.toPath().resolve("savedata.stopped"));
        SaveBackup.recover(home);
        check(Files.exists(data), "a restore that stopped between the two moves: the saves are back");
        System.out.println("SaveBackupTest: ok");
    }
}
