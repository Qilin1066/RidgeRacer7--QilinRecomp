package io.github.qilin1066.ridgeracer7;

import android.graphics.Rect;
import android.hardware.display.DisplayManager;
import android.view.Display;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import java.util.List;
import org.libsdl.app.SDLActivity;

public final class GameActivity extends SDLActivity {
    // How long the game is given to end in when Android closes its screen (onDestroy).
    private static final long EXIT_WAIT_MS = 5000;
    static final String DISC_FOLDER = "qilin.disc-folder";

    @Override public void setOrientationBis(int width, int height, boolean resizable, String hint) {
        // Keep the manifest's userLandscape policy when SDL creates or resizes its window.
    }

    // Opened again from the recent apps after the game was removed, or after an update that needs a new build: there is
    // nothing to start, and the app's own screen says what to do.
    private boolean stale;

    @Override public void loadLibraries() {
        stale = !DeviceBuild.ready(this, new java.io.File(disc()));
        if (stale) throw new UnsatisfiedLinkError("The game has to be built first.");  // (SDL starts nothing then)
        System.load(getMainSharedObject());
        nativeSetenv("XDG_DATA_HOME", getFilesDir().getAbsolutePath());
    }

    @Override protected void onCreate(android.os.Bundle state) {
        super.onCreate(state);
        if (!stale) {
            // The edges are the thumbs' too, not the system's gestures'.
            getWindow().getDecorView().addOnLayoutChangeListener((view, left, top, right, bottom, l, t, r, b) ->
                view.setSystemGestureExclusionRects(List.of(new Rect(0, 0, right - left, bottom - top))));
            followPictureRate();
            registerReceiver(saverChanged, new android.content.IntentFilter(android.os.PowerManager.ACTION_POWER_SAVE_MODE_CHANGED));
            return;
        }
        if (isTaskRoot()) startActivity(new android.content.Intent(this, LauncherActivity.class));
        finish();
    }

    @Override protected String getMainSharedObject() {
        return DeviceBuild.library(this).getAbsolutePath();
    }

    private String disc() {
        String disc = getIntent().getStringExtra(DISC_FOLDER);
        return disc != null ? disc : LauncherActivity.gameFolder(this).getAbsolutePath();
    }

    @Override protected String[] getArguments() { return new String[] { disc() }; }

    // The game's word (main.cpp): the pictures a second it shows, 0 for as many as the screen does. The screen's own rate
    // then follows where it can do so unseen: 60 pictures a second on a screen at 90 come unevenly, and one at 120 only
    // empties the battery.
    private static final int PICTURE_RATE = 0x8001;
    private int pictureRate;

    private void askPictureRate() {
        Surface surface = mSurface.getHolder().getSurface();
        if (surface.isValid()) surface.setFrameRate(pictureRate, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
    }

    @Override protected boolean onUnhandledMessage(int command, Object value) {
        if (command != PICTURE_RATE || !(value instanceof Integer)) return false;
        pictureRate = (Integer)value;
        if (mSurface != null) askPictureRate();
        return true;
    }

    // SDL reads the screen's rate only when the surface changes, and the game times its frames by it.
    private float screenRate;
    private final DisplayManager.DisplayListener screens = new DisplayManager.DisplayListener() {
        @Override public void onDisplayAdded(int display) {}
        @Override public void onDisplayRemoved(int display) {}
        @Override public void onDisplayChanged(int display) {
            Display screen = getDisplay();
            if (screen == null || screen.getDisplayId() != display || mSurface == null) return;
            float rate = screen.getRefreshRate();
            Rect picture = mSurface.getHolder().getSurfaceFrame(), whole = getWindowManager().getMaximumWindowMetrics().getBounds();
            if (Math.abs(rate - screenRate) < 0.5f || picture.isEmpty() || !mSurface.getHolder().getSurface().isValid()) return;
            screenRate = rate;
            nativeSetScreenResolution(picture.width(), picture.height(), whole.width(), whole.height(),
                getResources().getConfiguration().densityDpi / 160f, rate);
            onNativeResize();
        }
    };

    // The window has another surface: told by itself, as SDL may leave out that the app was away (display.hpp).
    private static native void nativeNewSurface();
    private void followPictureRate() {
        if (mSurface == null) return;
        mSurface.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder holder) {  // (a new one after each time away; SDL's own callback has had it)
                askPictureRate();
                if (mBrokenLibraries) return;
                try {
                    nativeNewSurface();
                } catch (UnsatisfiedLinkError e) {
                    android.util.Log.w("RidgeRacer7", "The game isn't told of a new surface: it was built by an older app");
                }
            }
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}
            @Override public void surfaceDestroyed(SurfaceHolder holder) {}
        });
        getSystemService(DisplayManager.class).registerDisplayListener(screens, null);
    }

    // The battery saver: the game then leaves out the pictures between its own (phone.cpp).
    private static native void nativeSaving(boolean on);
    private void tellSaving() {
        android.os.PowerManager power = getSystemService(android.os.PowerManager.class);
        if (!mBrokenLibraries && power != null) nativeSaving(power.isPowerSaveMode());
    }
    private final android.content.BroadcastReceiver saverChanged = new android.content.BroadcastReceiver() {
        @Override public void onReceive(android.content.Context context, android.content.Intent intent) { tellSaving(); }
    };
    // Played while another window has the focus (a handheld's floating panel, a chat bubble, split screen): the game is told
    // that it is in front, or it stood still for as long (PhoneRules.Focus).
    private final PhoneRules.Focus focus = new PhoneRules.Focus();
    private boolean resumed;
    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        focus.system(hasFocus);
    }
    private void playedHere() {
        if (!stale && !mBrokenLibraries && resumed && focus.input()) nativeFocusChanged(true);
    }
    @Override public boolean dispatchTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) playedHere();
        return super.dispatchTouchEvent(event);
    }
    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_DOWN) playedHere();
        return super.dispatchKeyEvent(event);
    }
    // (A stick or cross pad pushed well over: a resting stick's drift isn't play.)
    private static final int[] CONTROLLER_AXES = { MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y };
    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_MOVE && (event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            for (int axis : CONTROLLER_AXES)
                if (Math.abs(event.getAxisValue(axis)) > 0.5f) { playedHere(); break; }
        return super.dispatchGenericMotionEvent(event);
    }
    @Override protected void onPause() {
        resumed = false;
        super.onPause();
    }

    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        if (!stale) tellSaving();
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
        getSystemService(DisplayManager.class).unregisterDisplayListener(screens);
        if (!stale) unregisterReceiver(saverChanged);
        super.onDestroy();
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
    }
}
