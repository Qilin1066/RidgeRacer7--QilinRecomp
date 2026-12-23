package io.github.qilin1066.ridgeracer7;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.graphics.Insets;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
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
import java.nio.file.StandardOpenOption;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;

// Import the player's PS3 disc and system fonts before building on the device.
public final class LauncherActivity extends Activity {
    private static final int IMPORT = 1, EXPORT_BUILD_LOG = 2, EXPORT_GAME_LOG = 3, EXPORT_PREVIOUS_GAME_LOG = 4, NOTIFICATIONS = 5;
    // The worker can outlive an Activity. Keep its state on the main thread and send updates to the visible launcher.
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static WeakReference<LauncherActivity> visible = new WeakReference<>(null);
    private static String workStatus, resultStatus, errorTitle, errorText;
    private Button play, choose, log;
    private TextView status;
    private boolean gameStopped;
    private static File discDestination(Context context) {
        File directory = context.getExternalFilesDir(null);
        return new File(directory != null ? directory : context.getFilesDir(), "disc");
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

    private boolean hasVulkan13() {
        for (FeatureInfo f : getPackageManager().getSystemAvailableFeatures())
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(f.name) && f.version >= 0x00403000) return true;
        return false;
    }
    private String title() { return getString(R.string.app_name); }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout view = new LinearLayout(this);
        view.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        view.setPadding(pad, pad, pad, pad);
        TextView name = new TextView(this);
        name.setText(title()); name.setTextSize(28);
        name.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(name);
        TextView notice = new TextView(this);
        notice.setText("Experimental Android build\nAndroid 13+ · ARM64 · Vulkan 1.3");
        notice.setTextSize(14); notice.setPadding(0, 8, 0, pad); view.addView(notice);
        status = new TextView(this); status.setTextSize(18);
        status.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(status);
        TextView instruction = new TextView(this);
        instruction.setText("Choose your own disc folder. Keep your decrypted EBOOT.elf in PS3_GAME/USRDIR "
            + "and the fonts from your PS3's system software in dev_flash/data/font.");
        instruction.setPadding(0, 8, 0, 12); view.addView(instruction);
        choose = new Button(this); choose.setAllCaps(false); view.addView(choose);
        choose.setOnClickListener(v -> {
            if (workStatus == null) pick(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), IMPORT);
        });
        play = new Button(this); play.setText("Play"); play.setAllCaps(false); view.addView(play);
        play.setOnClickListener(v -> {
            if (workStatus != null) return;
            File disc = gameFolder(this);
            if (!DiscImport.complete(disc.toPath())) {
                update();
                return;
            }
            if (DeviceBuild.ready(this, disc)) {
                gameStopped = false;
                resultStatus = null;
                startActivity(new Intent(this, GameActivity.class).putExtra(GameActivity.DISC_FOLDER, disc.getAbsolutePath()));
            } else buildGame();
        });
        Button help = new Button(this);
        help.setText("Setup help");
        view.addView(help);
        help.setOnClickListener(v -> message("Playing Ridge Racer 7",
            "Prepare your disc folder as described in the project's README, including your EBOOT.elf and "
            + "dev_flash fonts. Import that folder here and connect a game controller to play."));
        log = new Button(this); log.setText("Save troubleshooting log"); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> chooseLog());
        ScrollView scroll = new ScrollView(this);
        scroll.setOnApplyWindowInsetsListener((window, insets) -> {
            Insets safe = insets.getInsetsIgnoringVisibility(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            window.setPadding(safe.left, safe.top, safe.right, safe.bottom);
            return insets;
        });
        scroll.addView(view); setContentView(scroll);
        scroll.requestApplyInsets();
        update();
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
    }
    @Override protected void onResume() {
        super.onResume();
        gameStopped = lastGameStopped(logFile(EXPORT_GAME_LOG));
        visible = new WeakReference<>(this);
        refresh();
    }
    @Override protected void onPause() {
        if (visible.get() == this) visible.clear();
        super.onPause();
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
    private static void progress(String status) {
        MAIN.post(() -> {
            workStatus = status;
            WorkService.progress(status);
            refresh();
        });
    }
    private static void finishWork(String status, String title, String details) {
        MAIN.post(() -> {
            WorkService.stop();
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
            labels.add("Latest game session");
        }
        if (logFile(EXPORT_PREVIOUS_GAME_LOG).isFile()) {
            requests.add(EXPORT_PREVIOUS_GAME_LOG);
            labels.add("Previous game session");
        }
        if (logFile(EXPORT_BUILD_LOG).isFile()) {
            requests.add(EXPORT_BUILD_LOG);
            labels.add("On-device build");
        }
        if (requests.isEmpty()) {
            message("No troubleshooting log yet", "Build or start the game first.");
            return;
        }
        new AlertDialog.Builder(this).setTitle("Save troubleshooting log")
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
    private void update() {
        choose.setEnabled(workStatus == null);
        log.setEnabled(workStatus == null);
        if (workStatus != null) {
            choose.setText("Choose game folder");
            play.setEnabled(false);
            status.setText(workStatus);
            return;
        }
        boolean supported = hasVulkan13();
        File disc = gameFolder(this);
        boolean imported = DiscImport.complete(disc.toPath());
        boolean ready = imported && DeviceBuild.ready(this, disc);
        status.setText(resultStatus != null ? resultStatus : !supported ? "This device needs a Vulkan 1.3 driver to play."
            : ready && gameStopped ? "The game stopped unexpectedly. Save the latest game session log for details."
            : ready ? "Ready to play" : imported ? "Ready to build on this device" : "Choose your disc folder to get started");
        choose.setText(imported ? "Change game folder" : "Choose game folder");
        play.setText(ready ? "Play" : "Build game");
        play.setEnabled(supported && imported);
    }
    private void buildGame() {
        if (!beginWork("Preparing the build…")) return;
        Context context = getApplicationContext();
        new Thread(() -> {
            try {
                DeviceBuild.build(context, LauncherActivity::progress);
                finishWork(null, null, null);
            } catch (Exception e) {
                finishWork(null, "Could not build the game", e.toString());
            }
        }, "game-build").start();
    }

    private void message(String title, String text) {
        if (isFinishing() || isDestroyed()) return;
        new AlertDialog.Builder(this).setTitle(title).setMessage(text).setPositiveButton("OK", null).show();
    }
    // Copy the chosen tree with one directory cursor open at a time. Skip hidden entries and names with separators.
    private static long copyTree(Context context, Uri tree, String id, Path into, byte[] buffer) throws IOException {
        final class Folder {
            final String id;
            final Path path;
            final Folder parent;

            Folder(String id, Path path, Folder parent) {
                this.id = id;
                this.path = path;
                this.parent = parent;
            }
        }
        ArrayDeque<Folder> pending = new ArrayDeque<>();
        pending.push(new Folder(id, into, null));
        long copied = 0;
        String[] columns = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE };
        while (!pending.isEmpty()) {
            Folder folder = pending.pop();
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, folder.id);
            try (Cursor c = context.getContentResolver().query(children, columns, null, null, null)) {
                if (c == null) throw new IOException("Cannot read " + folder.path.getFileName() + ".");
                while (c.moveToNext()) {
                    String child = c.getString(0), name = c.getString(1), mime = c.getString(2);
                    if (name == null || name.isEmpty() || name.startsWith(".") || name.contains("/")) continue;
                    Path target = folder.path.resolve(name);
                    if (Document.MIME_TYPE_DIR.equals(mime)) {
                        for (Folder parent = folder; parent != null; parent = parent.parent) {
                            if (parent.id.equals(child)) throw new IOException("A folder points back to one of its parents: " + name);
                        }
                        Files.createDirectory(target);
                        pending.push(new Folder(child, target, folder));
                        continue;
                    }
                    try (InputStream in = context.getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, child));
                         OutputStream out = Files.newOutputStream(target, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
                        if (in == null) throw new IOException("Cannot open " + name);
                        int n;
                        long shown = copied / (64L << 20);
                        while ((n = in.read(buffer)) != -1) {
                            out.write(buffer, 0, n);
                            copied += n;
                            if (copied / (64L << 20) != shown) {
                                shown = copied / (64L << 20);
                                progress("Preparing your game… " + (copied >> 20) + " MB copied");
                            }
                        }
                    }
                }
            }
        }
        return copied;
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request < IMPORT || request > EXPORT_PREVIOUS_GAME_LOG ||
                result != RESULT_OK || data == null || data.getData() == null) return;
        if (!beginWork(request == IMPORT ? "Copying the game…" : "Exporting log…")) return;
        Uri uri = data.getData();
        Context context = getApplicationContext();
        File sourceLog = request == IMPORT ? null : logFile(request);
        new Thread(() -> {
            try {
                if (request == IMPORT) {
                    Path disc = discDestination(context).toPath();
                    Path temporary = disc.resolveSibling("disc.importing");
                    DiscImport.remove(temporary);
                    Files.createDirectory(temporary);
                    try {
                        copyTree(context, uri, DocumentsContract.getTreeDocumentId(uri), temporary, new byte[1024 * 1024]);
                        if (!DiscImport.complete(temporary))
                            throw new IOException("The disc folder needs PS3_GAME/USRDIR/EBOOT.elf and both PS3 fonts "
                                + "(SCE-PS3-NR-R-JPN.TTF and SCE-PS3-NR-R-EXT.TTF) in dev_flash/data/font.");
                        DeviceBuild.checkDisc(context, temporary.toFile());
                        DiscImport.publish(temporary, disc);
                    } catch (Exception failure) {
                        try {
                            DiscImport.remove(temporary);
                        } catch (IOException cleanupFailure) {
                            failure.addSuppressed(cleanupFailure);
                        }
                        throw failure;
                    }
                } else {
                    // "wt" empties a file chosen over an old one; a provider that refuses that mode is given "w".
                    OutputStream opened;
                    try {
                        opened = context.getContentResolver().openOutputStream(uri, "wt");
                    } catch (IllegalArgumentException | UnsupportedOperationException | java.io.FileNotFoundException refused) {
                        opened = context.getContentResolver().openOutputStream(uri, "w");
                    }
                    try (OutputStream out = opened; InputStream in = new FileInputStream(sourceLog)) {
                        if (out == null) throw new IOException("Cannot write the log.");
                        byte[] buffer = new byte[65536]; int n;
                        while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                    }
                }
                finishWork(null, null, null);
            } catch (Exception e) {
                finishWork(null, "Could not complete the copy", e.toString());
            }
        }, "disc-copy").start();
    }
}
