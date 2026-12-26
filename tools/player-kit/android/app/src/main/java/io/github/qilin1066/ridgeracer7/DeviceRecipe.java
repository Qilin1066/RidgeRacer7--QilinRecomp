package io.github.qilin1066.ridgeracer7;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.file.Path;
import java.util.List;

final class DeviceRecipe {
    // What one compile needs at its peak (tools/player-kit/games.sh, COMPILE_MEMORY_MB).
    static final long COMPILE_MEMORY_MB = 700;

    private DeviceRecipe() {}

    static File input(Context context) { return LauncherActivity.gameFolder(context); }
    static File identityFile(File disc) { return new File(disc, "PS3_GAME/USRDIR/EBOOT.elf"); }
    static List<String> compilerFlags() { return List.of(); }

    static void checkDisc(Context context, Path work, File disc) throws IOException, InterruptedException {
        DeviceBuild.run(context, work, "Disc check", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
            "identify", disc.getPath(), "--json", "--build", "Ridge Racer 7"));
    }

    static void generate(Context context, File disc, Path kit, Path stage, Path output)
            throws IOException, InterruptedException {
        String tool = DeviceBuild.tool(context, "qilin_lift").getPath();
        DeviceBuild.runAgain(context, stage, "Game recompiler",
            List.of(tool, "lift", disc.getPath(), "--out", output.toString(), "--file-kb", "3072"), output);
        DeviceBuild.runAgain(context, stage, "Shader translator",
            List.of(tool, "shaders", disc.getPath(), "--out", output.toString()), output);
    }
}
