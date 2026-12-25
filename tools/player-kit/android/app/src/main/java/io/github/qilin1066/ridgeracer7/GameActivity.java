package io.github.qilin1066.ridgeracer7;

import org.libsdl.app.SDLActivity;

public final class GameActivity extends SDLActivity {
    // How long the game is given to end in when Android closes its screen (onDestroy).
    private static final long EXIT_WAIT_MS = 5000;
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
        // The game is told to end and given EXIT_WAIT_MS to do so (a save under way) before SDL's
        // onDestroy, which waits 1 s only and then frees what a running SDL thread would use.
        Thread game = mSDLThread;
        if (isFinishing() && !mBrokenLibraries && game != null && game.isAlive()) {
            nativeSendQuit();
            try {
                game.join(EXIT_WAIT_MS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            if (!game.isAlive()) mSDLThread = null;  // (SDL's onDestroy then doesn't tell it again)
        }
        super.onDestroy();
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
    }
}
