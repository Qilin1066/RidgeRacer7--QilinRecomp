package io.github.qilin1066.ridgeracer7;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.List;

// Import the player's PS3 disc and system fonts before building on the device.
public final class LauncherActivity extends Activity {
    private static final int IMPORT = 1, EXPORT_BUILD_LOG = 2, EXPORT_GAME_LOG = 3, EXPORT_PREVIOUS_GAME_LOG = 4;
    private Button play, choose, log;
    private boolean copying, building;
    private TextView status;
    static File gameFolder(Context context) {
        File directory = context.getExternalFilesDir(null);
        return new File(directory != null ? directory : context.getFilesDir(), "disc");
    }

    private static boolean complete(File folder) {
        return new File(folder, "PS3_GAME/USRDIR/EBOOT.elf").isFile()
            && new File(folder, "dev_flash/data/font").isDirectory();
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
        choose.setOnClickListener(v -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), IMPORT));
        play = new Button(this); play.setText("Play"); play.setAllCaps(false); view.addView(play);
        play.setOnClickListener(v -> {
            if (DeviceBuild.ready(this)) startActivity(new Intent(this, GameActivity.class));
            else buildGame();
        });
        Button help = new Button(this);
        help.setText("Setup help");
        view.addView(help);
        help.setOnClickListener(v -> message("Playing Ridge Racer 7",
            "Prepare your disc folder as described in the project's README, including your EBOOT.elf and "
            + "dev_flash fonts. Import that folder here and connect a game controller to play."));
        log = new Button(this); log.setText("Save troubleshooting log"); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> chooseLog());
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(view); setContentView(scroll);
        update();
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
    }
    private void selfTest() {
        building = true; update();
        new Thread(() -> {
            String result;
            try {
                DeviceBuild.selfTest(this, value -> runOnUiThread(() -> status.setText(value)));
                result = "SELFTEST OK\n";
            } catch (Exception e) {
                result = "SELFTEST FAILED: " + e + "\n";
            }
            try {
                java.nio.file.Files.write(DeviceBuild.log(this).toPath(), result.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                    java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
            } catch (IOException ignored) {}
            String shown = result.trim();
            runOnUiThread(() -> { building = false; update(); status.setText(shown); });
        }, "self-test").start();
    }
    private File logFile(int request) {
        if (request == EXPORT_BUILD_LOG) return DeviceBuild.log(this);
        String game = getString(R.string.qilin_game);
        String suffix = request == EXPORT_PREVIOUS_GAME_LOG ? ".old.log" : ".log";
        return new File(getFilesDir(), "qilin/" + game + "/" + game + suffix);
    }
    private void chooseLog() {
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
                startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                    .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, logFile(request).getName()), request);
            }).show();
    }
    private void update() {
        choose.setEnabled(!copying && !building);
        log.setEnabled(!copying && !building);
        if (copying || building) { play.setEnabled(false); return; }
        boolean supported = hasVulkan13();
        boolean imported = complete(gameFolder(this));
        boolean ready = imported && DeviceBuild.ready(this);
        status.setText(!supported ? "This device needs a Vulkan 1.3 driver to play."
            : ready ? "Ready to play" : imported ? "Ready to build on this device" : "Choose your disc folder to get started");
        choose.setText(imported ? "Change game folder" : "Choose game folder");
        play.setText(ready ? "Play" : "Build game");
        play.setEnabled(supported && imported);
    }
    private void buildGame() {
        if (building || copying) return;
        building = true;
        update();
        new Thread(() -> {
            try {
                DeviceBuild.build(this, value -> runOnUiThread(() -> status.setText(value)));
                runOnUiThread(() -> { building = false; update(); });
            } catch (Exception e) {
                runOnUiThread(() -> {
                    building = false;
                    update();
                    message("Could not build the game", e.getMessage());
                });
            }
        }, "game-build").start();
    }

    private void message(String title, String text) {
        new AlertDialog.Builder(this).setTitle(title).setMessage(text).setPositiveButton("OK", null).show();
    }
    private static void delete(File file) {
        File[] children = file.isDirectory() ? file.listFiles() : null;
        if (children != null) for (File child : children) delete(child);
        file.delete();
    }
    // One folder of the chosen tree, into `into`: its files and folders by their own names
    // (none starting with a dot, as a Mac's "._" files, and none that could leave the folder).
    private long copyTree(Uri tree, String id, File into, long copied) throws IOException {
        if (!into.isDirectory() && !into.mkdirs()) throw new IOException("Cannot create " + into);
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        String[] columns = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE };
        try (Cursor c = getContentResolver().query(children, columns, null, null, null)) {
            if (c == null) throw new IOException("Cannot read the chosen folder.");
            while (c.moveToNext()) {
                String child = c.getString(0), name = c.getString(1), mime = c.getString(2);
                if (name == null || name.isEmpty() || name.startsWith(".") || name.contains("/")) continue;
                File target = new File(into, name);
                if (Document.MIME_TYPE_DIR.equals(mime)) { copied = copyTree(tree, child, target, copied); continue; }
                try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, child));
                     OutputStream out = new FileOutputStream(target)) {
                    if (in == null) throw new IOException("Cannot open " + name);
                    byte[] buffer = new byte[1024 * 1024]; int n; long shown = copied / (64L << 20);
                    while ((n = in.read(buffer)) != -1) {
                        out.write(buffer, 0, n); copied += n;
                        if (copied / (64L << 20) != shown) {
                            shown = copied / (64L << 20);
                            long mb = copied >> 20;
                            runOnUiThread(() -> status.setText("Preparing your game… " + mb + " MB copied"));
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
        if (copying) return;
        Uri uri = data.getData();
        copying = true; update();
        status.setText(request == IMPORT ? "Copying the game…" : "Exporting log…");
        new Thread(() -> {
            File temporary = new File(gameFolder(this).getParentFile(), "disc.importing");
            try {
                if (request == IMPORT) {
                    delete(temporary);
                    copyTree(uri, DocumentsContract.getTreeDocumentId(uri), temporary, 0);
                    if (!complete(temporary))
                        throw new IOException("Choose the disc folder containing PS3_GAME/USRDIR/EBOOT.elf and dev_flash/data/font.");
                    DeviceBuild.checkDisc(this, temporary);
                    delete(gameFolder(this));
                    if (!temporary.renameTo(gameFolder(this))) throw new IOException("Cannot keep the copied game.");
                } else {
                    try (InputStream in = new FileInputStream(logFile(request));
                         OutputStream out = getContentResolver().openOutputStream(uri)) {
                        if (out == null) throw new IOException("Cannot write the log.");
                        byte[] buffer = new byte[65536]; int n;
                        while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                    }
                }
                runOnUiThread(() -> { copying = false; update(); });
            } catch (Exception e) {
                if (request == IMPORT) delete(temporary);
                runOnUiThread(() -> { copying = false; update(); message("Could not complete the copy", e.toString()); });
            }
        }, "disc-copy").start();
    }
}
