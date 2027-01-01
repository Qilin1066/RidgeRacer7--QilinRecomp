package io.github.qilin1066.ridgeracer7;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.content.Intent;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.graphics.Insets;
import android.net.Uri;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.Handler;
import android.os.Looper;
import android.os.storage.StorageManager;
import android.provider.DocumentsContract;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.lang.ref.WeakReference;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;

// Import the player's PS3 disc and system fonts before building on the device.
public final class LauncherActivity extends Activity {
    private static final int IMPORT = 1, EXPORT_BUILD_LOG = 2, EXPORT_GAME_LOG = 3, EXPORT_PREVIOUS_GAME_LOG = 4, NOTIFICATIONS = 5,
        BACK_UP = 6, RESTORE = 7;
    // The worker can outlive an Activity. Keep its state on the main thread and send updates to the visible launcher.
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static WeakReference<LauncherActivity> visible = new WeakReference<>(null);
    private static String workStatus, resultStatus, errorTitle, errorText;
    // The copy or build the player may stop, and the signal that reaches the app a copied file is in.
    private static Thread worker;
    private static CancellationSignal copying;
    private static File noted;  // where the copy or build under way is noted (WorkNote), if one is
    private Button play, choose, stop, log, backUp, restore, remove;
    private TextView status;
    private boolean gameStopped;
    private static File discDestination(Context context) {
        File directory = context.getExternalFilesDir(null);
        return new File(directory != null ? directory : context.getFilesDir(), "disc");
    }

    // Every place a copy of the disc can be: beside external storage's, one made while that was unavailable.
    private static List<Path> discs(Context context) {
        return List.of(discDestination(context).toPath(), new File(context.getFilesDir(), "disc").toPath());
    }

    static File gameFolder(Context context) {
        Path destination = discDestination(context).toPath();
        Path active = DiscImport.installed(destination);
        Path internal = new File(context.getFilesDir(), "disc").toPath();
        if (!destination.equals(internal) && !DiscImport.complete(active)) {
            // An import made while external storage was unavailable is still usable.
            Path fallback = DiscImport.installed(internal);
            if (DiscImport.complete(fallback)) return fallback.toFile();
        }
        return active.toFile();
    }

    private int vulkanVersion() {
        for (FeatureInfo f : getPackageManager().getSystemAvailableFeatures())
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(f.name)) return f.version;
        return 0;
    }
    private String title() { return getString(R.string.app_name); }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout view = new LinearLayout(this);
        view.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        view.setPadding(pad, pad, pad, pad);
        TextView name = new TextView(this);
        name.setText(Say.it(this, title())); name.setTextSize(28);
        name.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(name);
        TextView notice = new TextView(this);
        notice.setText(Say.it(this, "Experimental Android build\nAndroid 13+ · ARM64 · Vulkan 1.3"));
        notice.setTextSize(14); notice.setPadding(0, 8, 0, pad); view.addView(notice);
        status = new TextView(this); status.setTextSize(18);
        status.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(status);
        TextView instruction = new TextView(this);
        instruction.setText(Say.it(this, "Choose your own disc folder. Keep your decrypted EBOOT.elf in PS3_GAME/USRDIR "
            + "and the fonts from your PS3's system software in dev_flash/data/font."));
        instruction.setPadding(0, 8, 0, 12); view.addView(instruction);
        choose = new Button(this); choose.setAllCaps(false); view.addView(choose);
        choose.setOnClickListener(v -> {
            if (workStatus == null) pick(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION), IMPORT);
        });
        play = new Button(this); play.setText(Say.it(this, "Play")); play.setAllCaps(false); view.addView(play);
        play.setOnClickListener(v -> {
            if (workStatus != null) return;
            File disc = gameFolder(this);
            if (!DiscImport.complete(disc.toPath())) {
                Uri rest = unfinished();
                if (rest != null) transfer(IMPORT, rest);
                else update();
                return;
            }
            if (DeviceBuild.ready(this, disc)) {
                gameStopped = false;
                resultStatus = null;
                startGame(disc, 80);
            } else buildGame(false);
        });
        stop = new Button(this); stop.setText(Say.it(this, "Stop")); stop.setAllCaps(false); view.addView(stop);
        stop.setOnClickListener(v -> stopWork());
        Button help = new Button(this);
        help.setText(Say.it(this, "Setup help"));
        view.addView(help);
        help.setOnClickListener(v -> message("Playing Ridge Racer 7",
            "Prepare your disc folder as described in the project's README, including your EBOOT.elf and "
            + "dev_flash fonts. On a PC, this project's launcher makes the whole folder from your disc image or disc folder and your RPCS3: "
            + "copy that folder to this device. In a disc folder of your own, put RPCS3's dev_flash folder beside PS3_GAME first. "
            + "Import that folder here. Play it by touch or with a game controller.\n\nAndroid lets no app use the Download folder itself, or the top of a "
            + "memory card: put the game's folder in them, and choose that one."));
        log = new Button(this); log.setText(Say.it(this, "Save troubleshooting log")); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> chooseLog());
        backUp = new Button(this); backUp.setText(Say.it(this, "Back up saves")); backUp.setAllCaps(false); view.addView(backUp);
        backUp.setOnClickListener(v -> {
            if (workStatus != null) return;
            if (!SaveBackup.exists(SaveBackup.home(getFilesDir()))) { message("No saves yet", "The game hasn't saved anything on this device."); return; }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("application/zip").addCategory(Intent.CATEGORY_OPENABLE)
                .putExtra(Intent.EXTRA_TITLE, "Ridge Racer 7 saves.zip"), BACK_UP);
        });
        restore = new Button(this); restore.setText(Say.it(this, "Restore saves")); restore.setAllCaps(false); view.addView(restore);
        restore.setOnClickListener(v -> {
            if (workStatus != null) return;
            if (gameRunning()) { message("The game is running", "Leave the game first, then restore your saves."); return; }
            pick(new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*").addCategory(Intent.CATEGORY_OPENABLE), RESTORE);
        });
        // The disc's copy and the build take gigabytes; and a build that is there and won't start had no way out but clearing
        // the app's storage, the saves with it (the same disc chosen again builds nothing new).
        remove = new Button(this); remove.setText(Say.it(this, "Remove or rebuild the game…")); remove.setAllCaps(false); view.addView(remove);
        remove.setOnClickListener(v -> {
            if (workStatus != null) return;
            if (gameRunning()) { message("The game is running", "Leave the game first."); return; }
            AlertDialog.Builder ask = new AlertDialog.Builder(this).setTitle(Say.it(this, "Remove or rebuild the game?"))
                .setMessage(Say.it(this, "Remove takes the copy of your disc and the built game off this device. Your saves are kept: choose the "
                    + "disc folder again to play on.\n\nRebuild keeps the copy of your disc and builds the game again from the "
                    + "beginning, for a game that doesn't start."))
                .setPositiveButton(Say.it(this, "Remove"), (dialog, which) -> removeGame()).setNegativeButton(Say.it(this, "Cancel"), null);
            if (VulkanSupport.enough(vulkanVersion()) && DiscImport.complete(gameFolder(this).toPath()))
                ask.setNeutralButton(Say.it(this, "Rebuild"), (dialog, which) -> buildGame(true));
            ask.show();
        });
        ScrollView scroll = new ScrollView(this);
        scroll.setOnApplyWindowInsetsListener((window, insets) -> {
            Insets safe = insets.getInsetsIgnoringVisibility(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            window.setPadding(safe.left, safe.top, safe.right, safe.bottom);
            return insets;
        });
        scroll.addView(view); setContentView(scroll);
        scroll.requestApplyInsets();
        // A copy or a build that the app was ended in the middle of: said as the screen comes to the front (refresh).
        if (workStatus == null) {
            String[] left = WorkNote.left(getFilesDir());
            if (left != null && errorTitle == null) { errorTitle = left[0]; errorText = left[1]; }
        }
        update();
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
    }
    @Override protected void onResume() {
        super.onResume();
        // (A restore the system ended half way: the saves it had set aside go back.)
        if (workStatus == null && !gameRunning()) {
            try {
                SaveBackup.recover(SaveBackup.home(getFilesDir()));
            } catch (IOException ignored) {}  // (tried again before the next restore)
        }
        gameStopped = lastGameStopped(logFile(EXPORT_GAME_LOG));
        WorkService.seen(this);
        MAIN.postDelayed(this::tellGameExit, 1000);  // (Android notes a process's end a moment after it)
        visible = new WeakReference<>(this);
        refresh();
    }
    @Override protected void onPause() {
        play.removeCallbacks(waiting);
        if (visible.get() == this) visible.clear();
        super.onPause();
    }
    private Runnable waiting;  // for the last game's end

    // The game just left takes some seconds to end (its save is written last), and one started in its process
    // meanwhile ended with it: that end is waited for, eight seconds at most.
    // Play is off from here: a second tap before the game's screen came up started a second game activity,
    // which SDL refuses by ending the process, the first game with it.
    private void startGame(File disc, int looks) {
        waiting = null;
        if (workStatus != null) return;
        play.setEnabled(false);
        if (looks > 0 && gameRunning()) {
            status.setText(Say.it(this, "The last game is still ending…"));
            waiting = () -> startGame(disc, looks - 1);
            play.postDelayed(waiting, 100);
            return;
        }
        startActivity(new Intent(this, GameActivity.class).putExtra(GameActivity.DISC_FOLDER, disc.getAbsolutePath()));
    }
    // A game that has just been ended by Android or by an error, said once.
    private void tellGameExit() {
        if (visible.get() != this) return;
        List<ApplicationExitInfo> runs = GameExit.last(this);
        if (runs.isEmpty()) return;
        ApplicationExitInfo run = runs.get(0);
        android.content.SharedPreferences told = getSharedPreferences("launcher", MODE_PRIVATE);
        if (run.getTimestamp() <= told.getLong("exit", 0)) return;
        told.edit().putLong("exit", run.getTimestamp()).apply();
        String text = GameExit.text(run.getReason(), run.getStatus(), run.getImportance(),
            ActivityManager.isLowMemoryKillReportSupported(), GameExit.left(getFilesDir(), run.getPid()));
        if (!text.isEmpty() && System.currentTimeMillis() - run.getTimestamp() < 10 * 60 * 1000) message("The game stopped", text);
    }
    private static void refresh() {
        LauncherActivity launcher = visible.get();
        if (launcher == null || launcher.isFinishing() || launcher.isDestroyed()) return;
        launcher.update();
        if (errorTitle != null) {
            launcher.message(errorTitle, errorText);
            errorTitle = errorText = null;
        }
    }
    // A copy or build runs on its own thread with WorkService in the foreground: before, Android could end the app
    // with it once the player switched app or the screen went off, and the build was lost halfway.
    private boolean beginWork(String status) {
        if (workStatus != null) return false;
        workStatus = status;
        resultStatus = errorTitle = errorText = null;
        update();
        if (checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[] { android.Manifest.permission.POST_NOTIFICATIONS }, NOTIFICATIONS);
        WorkService.start(getApplicationContext(), status);
        return true;
    }
    // The copy or build that has just begun, noted for the next start should the app be ended in the middle of it.
    private void note(String what) {
        noted = getFilesDir();
        WorkNote.begin(noted, what);
    }
    private void stopWork() {
        if (worker == null) return;
        workStatus = "Stopping…";
        if (copying != null) copying.cancel();
        worker.interrupt();
        worker = null;
        update();
    }
    private static void progress(String status) {
        MAIN.post(() -> {
            if (worker == null && "Stopping…".equals(workStatus)) return;
            workStatus = status;
            WorkService.progress(status);
            refresh();
        });
    }
    private static void finishWork(String status, String title, String details) { finishWork(null, status, title, details, null); }
    // `done`: what a player in another app is told when it went well (null: nothing).
    private static void finishWork(Context app, String status, String title, String details, String done) {
        MAIN.post(() -> {
            WorkService.stop();
            worker = null;
            copying = null;
            if (noted != null) WorkNote.end(noted);
            noted = null;
            if (app != null && visible.get() == null && (title != null || done != null))
                WorkService.done(app, title != null ? title : app.getString(R.string.app_name), title != null ? details : done);
            workStatus = null;
            resultStatus = status;
            errorTitle = title;
            errorText = details;
            refresh();
        });
    }
    private void selfTest() {
        if (!beginWork("Starting the compiler self-test…")) return;
        Context context = getApplicationContext();
        new Thread(() -> {
            String result;
            try {
                DeviceBuild.selfTest(context, LauncherActivity::progress);
                result = "SELFTEST OK\n";
            } catch (Exception e) {
                result = "SELFTEST FAILED: " + e + "\n";
            }
            try {
                java.nio.file.Files.write(DeviceBuild.log(context).toPath(), result.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                    java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
            } catch (IOException ignored) {}
            finishWork(result.trim(), null, null);
        }, "self-test").start();
    }
    private File logFile(int request) {
        if (request == EXPORT_BUILD_LOG) return DeviceBuild.log(this);
        String game = getString(R.string.qilin_game);
        String suffix = request == EXPORT_PREVIOUS_GAME_LOG ? ".old.log" : ".log";
        return new File(getFilesDir(), "qilin/" + game + "/" + game + suffix);
    }
    private static boolean lastGameStopped(File log) {
        try (RandomAccessFile file = new RandomAccessFile(log, "r")) {
            long size = file.length();
            int length = (int) Math.min(size, 16 * 1024);
            long start = size - length;
            boolean partialLine = false;
            if (start > 0) {
                file.seek(start - 1);
                partialLine = file.read() != '\n';
            }
            byte[] tail = new byte[length];
            file.seek(start);
            file.readFully(tail);
            String text = new String(tail, StandardCharsets.UTF_8);
            if (partialLine) {
                int next = text.indexOf('\n');
                if (next < 0) return false;
                text = text.substring(next + 1);
            }
            // The runtime appends a build banner if the previous log cannot be rotated.
            // Stack and thread details can follow the stop line within that session.
            boolean stopped = false;
            Iterator<String> lines = text.lines().iterator();
            while (lines.hasNext()) {
                String line = lines.next();
                if (line.startsWith("Ridge Racer 7 QilinRecomp ")) stopped = false;
                else if (line.startsWith("stopped: ") && !line.startsWith("stopped: RR7_SECONDS's ")) stopped = true;
            }
            return stopped;
        } catch (IOException ignored) {
            return false;
        }
    }
    private void chooseLog() {
        if (workStatus != null) return;
        List<Integer> requests = new ArrayList<>();
        List<String> labels = new ArrayList<>();
        if (logFile(EXPORT_GAME_LOG).isFile()) {
            requests.add(EXPORT_GAME_LOG);
            labels.add(Say.it(this, "Latest game session"));
        }
        if (logFile(EXPORT_PREVIOUS_GAME_LOG).isFile()) {
            requests.add(EXPORT_PREVIOUS_GAME_LOG);
            labels.add(Say.it(this, "Previous game session"));
        }
        if (logFile(EXPORT_BUILD_LOG).isFile()) {
            requests.add(EXPORT_BUILD_LOG);
            labels.add(Say.it(this, "On-device build"));
        }
        if (requests.isEmpty()) {
            message("No troubleshooting log yet", "Build or start the game first.");
            return;
        }
        new AlertDialog.Builder(this).setTitle(Say.it(this, "Save troubleshooting log"))
            .setItems(labels.toArray(new String[0]), (dialog, which) -> {
                int request = requests.get(which);
                pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                    .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, logFile(request).getName()), request);
            }).show();
    }
    // The system's file picker: a device without one (a TV box, a pared-down system) said nothing and the app
    // stopped; now it says what is missing.
    private void pick(Intent intent, int request) {
        try {
            startActivityForResult(intent, request);
        } catch (android.content.ActivityNotFoundException missing) {
            message("No file picker", "This device has no app for choosing files and folders (Android's Files or "
                + "Documents app). Install or enable one, then try again.");
        }
    }
    // The game was built here and its disc's copy is on the shared storage, which Android doesn't give now. The app
    // asked for the disc again, as if it had never been there.
    private boolean storageAway() {
        return getExternalFilesDir(null) == null && DeviceBuild.library(this).isFile();
    }
    static final String STORAGE_AWAY = "The device's storage isn't available right now, and the game is on it. If this stays so, restart the device.";
    private void update() {
        choose.setEnabled(workStatus == null);
        log.setEnabled(workStatus == null);
        backUp.setEnabled(workStatus == null);
        restore.setEnabled(workStatus == null);
        remove.setEnabled(workStatus == null);
        stop.setVisibility(worker != null ? android.view.View.VISIBLE : android.view.View.GONE);
        if (workStatus != null) {
            choose.setText(Say.it(this, "Choose game folder"));
            play.setEnabled(false);
            status.setText(Say.it(this, workStatus));
            return;
        }
        int vulkan = vulkanVersion();
        boolean supported = VulkanSupport.enough(vulkan);
        File disc = gameFolder(this);
        boolean imported = DiscImport.complete(disc.toPath());
        boolean ready = imported && DeviceBuild.ready(this, disc), away = !imported && storageAway();
        if (away) choose.setEnabled(false);
        status.setText(Say.it(this, resultStatus != null ? resultStatus : !supported ? VulkanSupport.status(vulkan)
            : ready && gameStopped ? "The game stopped unexpectedly. Save the latest game session log for details."
            : ready ? "Ready to play" : imported ? "Ready to build on this device" : away ? STORAGE_AWAY : "Choose your disc folder to get started"));
        choose.setText(Say.it(this, imported ? "Change game folder" : "Choose game folder"));
        play.setText(Say.it(this, ready ? "Play" : "Build game"));
        play.setEnabled(supported && imported);
        Path copy = discDestination(this).toPath();
        boolean begun = CopyMarks.from(DiscImport.marks(copy), DiscImport.importing(copy)) != null;
        boolean goesOn = !imported && !away && begun && supported && unfinished() != null;
        if (goesOn) {
            play.setText(Say.it(this, "Go on copying"));
            play.setEnabled(true);
        }
        if (!imported && !away && begun && supported && resultStatus == null)
            status.setText(Say.it(this, goesOn ? "Part of your disc is copied" : "Part of your disc is copied: choose the same folder again to go on"));
        remove.setVisibility(discs(this).stream().anyMatch(DiscImport::anything) ? android.view.View.VISIBLE : android.view.View.GONE);
    }
    // The folder of a copy that was cut off, where Android still lets the app read it; else null.
    private Uri unfinished() {
        Path copy = discDestination(this).toPath();
        String chosen = CopyMarks.chosen(CopyMarks.from(DiscImport.marks(copy), DiscImport.importing(copy)));
        if (chosen == null) return null;
        for (android.content.UriPermission leave : getContentResolver().getPersistedUriPermissions())
            if (leave.isReadPermission() && leave.getUri().toString().equals(chosen)) return leave.getUri();
        return null;
    }
    // Kept while its copy isn't whole, so that the copy can go on without the folder being looked for and chosen again.
    // (Android keeps a limited number of them for an app: every other one is given back.)
    private static void keepLeave(Context context, Uri uri) {
        android.content.ContentResolver resolver = context.getContentResolver();
        for (android.content.UriPermission old : resolver.getPersistedUriPermissions())
            if (!old.getUri().equals(uri)) resolver.releasePersistableUriPermission(old.getUri(), Intent.FLAG_GRANT_READ_URI_PERMISSION);
        if (uri == null) return;
        try {
            resolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
        } catch (SecurityException e) {
            android.util.Log.w("QilinLauncher", "This folder's app lets it be read only once", e);  // (chosen again, then)
        }
    }
    private void removeGame() {
        if (!beginWork("Removing the game…")) return;
        Context context = getApplicationContext();
        new Thread(() -> {
            try {
                DeviceBuild.removeGame(context, discs(context));
                finishWork("The game is removed. Your saves are kept.", null, null);
            } catch (Exception e) {
                finishWork(null, "Could not remove the game", Room.explain(e));
            }
        }, "game-remove").start();
    }
    private void buildGame(boolean afresh) {
        if (!beginWork("Preparing the build…")) return;
        note(WorkNote.BUILD);
        Context context = getApplicationContext();
        worker = new Thread(() -> {
            try {
                String problem = DeviceBuild.roomProblem(context, afresh, freeSpace(context, context.getFilesDir()));
                if (problem != null) throw new IOException(problem);
                DeviceBuild.build(context, afresh, LauncherActivity::progress);
                finishWork(context, null, null, null, "The game is built and ready to play.");
            } catch (Exception e) {
                if (stopped(e)) finishWork("The build was stopped. It goes on from there when you build again.", null, null);
                else finishWork(context, null, "Could not build the game", Room.explain(e), null);
            }
        }, "game-build");
        worker.start();
        update();
    }

    // Whether the player's Stop ended it.
    private static boolean stopped(Throwable e) {
        return e instanceof InterruptedException || e instanceof java.io.InterruptedIOException
            || e instanceof java.nio.channels.ClosedByInterruptException || e instanceof android.os.OperationCanceledException;
    }
    // What can be written beside `folder`, with what Android can free from other apps' caches; 0 where it doesn't say.
    private static long freeSpace(Context context, File folder) {
        long now = folder.getUsableSpace();
        try {
            StorageManager storage = context.getSystemService(StorageManager.class);
            return Math.max(now, storage.getAllocatableBytes(storage.getUuidForPath(folder)));
        } catch (IOException | RuntimeException e) {
            return now;
        }
    }
    // Has Android free it, where less than that is free at once.
    private static void makeRoom(Context context, File folder, long bytes) {
        if (bytes <= 0 || folder.getUsableSpace() >= bytes) return;
        try {
            StorageManager storage = context.getSystemService(StorageManager.class);
            storage.allocateBytes(storage.getUuidForPath(folder), bytes);
        } catch (IOException | RuntimeException e) {
            android.util.Log.w("QilinLauncher", "Android couldn't make room", e);  // (the copy says so if it runs out)
        }
    }
    private void message(String title, String text) {
        if (isFinishing() || isDestroyed()) return;
        new AlertDialog.Builder(this).setTitle(Say.it(this, title)).setMessage(Say.it(this, text)).setPositiveButton("OK", null).show();
    }
    private boolean gameRunning() {
        List<ActivityManager.RunningAppProcessInfo> all = getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (all != null)
            for (ActivityManager.RunningAppProcessInfo process : all)
                if (process.processName.endsWith(":game")) return true;
        return false;
    }
    // The saves' zip written to the file chosen, or read from it.
    private void moveSaves(Uri uri, boolean back) {
        if (back && gameRunning()) { message("The game is running", "Leave the game first, then restore your saves."); return; }
        if (!beginWork(back ? "Restoring your saves…" : "Backing up your saves…")) return;
        Context context = getApplicationContext();
        new Thread(() -> {
            File home = SaveBackup.home(context.getFilesDir());
            try {
                if (back) {
                    try (InputStream in = context.getContentResolver().openInputStream(uri)) {
                        if (in == null) throw new IOException("Cannot open the chosen file.");
                        SaveBackup.restore(home, in);
                    }
                    finishWork("Your saves are restored.", null, null);
                } else {
                    // Made here first: a save that can't be read, or no room, would end the backup after the file chosen,
                    // often the last backup, had been emptied for it.
                    File made = new File(context.getCacheDir(), "saves.zip");
                    try {
                        try (OutputStream out = Files.newOutputStream(made.toPath())) { SaveBackup.write(home, out); }
                        try (OutputStream out = openOutput(context, uri)) { Files.copy(made.toPath(), out); }
                        checkBackup(context, made.toPath(), uri);
                    } finally {
                        Files.deleteIfExists(made.toPath());
                    }
                    finishWork("Your saves are backed up. Keep a copy of the file somewhere other than this device.", null, null);
                }
            } catch (Exception e) {
                finishWork(null, back ? "Could not restore the saves" : "Could not back up the saves", Room.explainSaves(e));
            }
        }, "saves").start();
    }
    private static void checkBackup(Context context, Path made, Uri uri) throws IOException, InterruptedException {
        // (Some apps are still putting it away as they take the last byte: looked at again before it is called cut short.)
        for (int looks = 0; ; ++looks) {
            try (InputStream back = context.getContentResolver().openInputStream(uri)) {
                if (back == null || WholeCopy.same(made, back)) return;
            } catch (IOException | RuntimeException e) {
                android.util.Log.w("QilinLauncher", "The backup can't be read back", e);  // (an app that only takes files: nothing is known)
                return;
            }
            if (looks == 2) throw new IOException(WholeCopy.CUT);
            Thread.sleep(1500);
        }
    }
    private static OutputStream openOutput(Context context, Uri uri) throws IOException {
        // "wt" empties a file chosen over an old one; a provider that refuses that mode is given "w".
        OutputStream opened;
        try {
            opened = context.getContentResolver().openOutputStream(uri, "wt");
        } catch (IllegalArgumentException | UnsupportedOperationException | java.io.FileNotFoundException refused) {
            opened = context.getContentResolver().openOutputStream(uri, "w");
        }
        if (opened == null) throw new IOException("Cannot write the chosen file.");
        return opened;
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (request == BACK_UP || request == RESTORE) { moveSaves(data.getData(), request == RESTORE); return; }
        if (request < IMPORT || request > EXPORT_PREVIOUS_GAME_LOG) return;
        transfer(request, data.getData());
    }
    // The disc copied from the folder `uri`, or a log written to it.
    private void transfer(int request, Uri uri) {
        if (!beginWork(request == IMPORT ? "Copying the game…" : "Exporting log…")) return;
        Context context = getApplicationContext();
        File sourceLog = request == IMPORT ? null : logFile(request);
        CancellationSignal signal = new CancellationSignal();
        Thread copy = new Thread(() -> {
            try {
                if (request == IMPORT) {
                    Path disc = discDestination(context).toPath();
                    Path temporary = DiscImport.importing(disc);
                    progress("Looking through the folder…");
                    String chosen = DocumentsContract.getTreeDocumentId(uri);
                    String folder = DocumentTree.discFolder(context.getContentResolver(), uri, chosen);
                    // One that was cut off goes on from the files it has, if it is of the same folder.
                    CopyMarks marks = new CopyMarks(DiscImport.marks(disc), CopyMarks.of(uri.toString(), folder.equals(chosen) ? null : folder), temporary);
                    boolean copied = false;
                    try {
                        GameName.check(context.getContentResolver(), uri, folder, signal);
                        String needs = DocumentTree.needs(context.getContentResolver(), uri, folder);
                        if (needs != null) throw new IOException(needs);
                        keepLeave(context, uri);  // (not for a wrong folder, which would take the place of an unfinished copy's)
                        long size = DocumentTree.size(context.getContentResolver(), uri, folder);
                        // (What an earlier copy left is part of it, or goes.)
                        File beside = disc.getParent().toFile();
                        long left = DiscImport.size(temporary);
                        String problem = Room.problem("the copy of the disc", Math.max(size - left, 0), freeSpace(context, beside));
                        if (problem != null) throw new IOException(problem);
                        marks.begin();
                        makeRoom(context, beside, size - DiscImport.size(temporary));
                        DocumentTree.copy(context.getContentResolver(), uri, folder, temporary, marks, signal,
                            bytes -> progress("Preparing your game… " + (bytes >> 20) + (size >= bytes ? " of " + (size >> 20) : "") + " MB copied"));
                        marks.finish();
                        copied = true;
                        String missing = DiscImport.missing(temporary);
                        if (missing != null)
                            throw new IOException("Missing from the folder, or empty: " + missing + ". Copy the game's folder to this device again, whole, then choose it.");
                        DeviceBuild.checkDisc(context, temporary.toFile());
                        progress("Finishing the copy…");
                        DiscImport.publish(temporary, disc);
                        marks.discard();
                        keepLeave(context, null);
                    } catch (Exception failure) {
                        // (Cut off part way: what is there is kept, for the same folder chosen again.)
                        if (!copied || stopped(failure)) throw failure;
                        try {
                            marks.discard();
                            DiscImport.remove(temporary);
                        } catch (IOException cleanupFailure) {
                            failure.addSuppressed(cleanupFailure);
                        }
                        throw failure;
                    }
                } else {
                    try (OutputStream out = openOutput(context, uri); InputStream in = new FileInputStream(sourceLog)) {
                        byte[] buffer = new byte[65536]; int n;
                        while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                    }
                }
                finishWork(request == IMPORT ? context : null, null, null, null, "The disc is copied. The game can be built now.");
            } catch (Exception e) {
                if (request == IMPORT && stopped(e)) finishWork("The copy was stopped. Choose the same folder again: it goes on from what is there.", null, null);
                else finishWork(request == IMPORT ? context : null, null, "Could not complete the copy", Room.explain(e), null);
            }
        }, "disc-copy");
        if (request == IMPORT) {
            worker = copy;
            copying = signal;
            note(WorkNote.COPY);
        }
        copy.start();
        update();
    }
}
