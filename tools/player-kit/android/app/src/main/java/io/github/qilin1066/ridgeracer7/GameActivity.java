package io.github.qilin1066.ridgeracer7;

import org.libsdl.app.SDLActivity;

public final class GameActivity extends SDLActivity {
    static final String DISC_FOLDER = "qilin.disc-folder";

    @Override public void setOrientationBis(int width, int height, boolean resizable, String hint) {
        // Keep the manifest's userLandscape policy when SDL creates or resizes its window.
    }

    @Override public void loadLibraries() {
        System.load(getMainSharedObject());
        nativeSetenv("XDG_DATA_HOME", getFilesDir().getAbsolutePath());
    }

    @Override protected String getMainSharedObject() {
        return DeviceBuild.library(this).getAbsolutePath();
    }

    @Override protected String[] getArguments() {
        String disc = getIntent().getStringExtra(DISC_FOLDER);
        if (disc == null) disc = LauncherActivity.gameFolder(this).getAbsolutePath();
        return new String[] { disc };
    }

    @Override protected void onDestroy() {
        super.onDestroy();
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
    }
}
