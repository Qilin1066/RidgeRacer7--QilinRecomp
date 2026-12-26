package io.github.qilin1066.ridgeracer7;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.IBinder;
import android.os.PowerManager;

// While the launcher copies a disc or builds a game (minutes), the app runs this foreground service
// with a notification saying what it is doing: an app with one is not ended in the background as an
// idle one is, so the work goes on when the player switches app or the screen turns off. Before it, the
// work ran on a plain thread that Android could end with the app, a build lost halfway.
// It also holds a partial wake lock, so the compilers aren't suspended with the screen off.
// Everything here runs on the main thread (LauncherActivity's beginWork, progress and finishWork).
public final class WorkService extends Service {
    private static final String CHANNEL = "work";
    private static final String DONE_CHANNEL = "done";
    private static final int NOTIFICATION = 1, DONE = 2;
    private static WorkService running;
    private static boolean wanted;
    private static String text = "";
    private PowerManager.WakeLock awake;

    // From a screen the player is using (a foreground service can't be started from the background).
    static void start(Context c, String what) {
        wanted = true;
        text = what;
        if (running != null) { running.show(); return; }
        try {
            c.startForegroundService(new Intent(c, WorkService.class));
        } catch (RuntimeException e) {
            // Refused (the app in the background already): the work goes on without it, as it did before.
            android.util.Log.w("QilinWork", "Cannot start the foreground service", e);
            wanted = false;
        }
    }
    static void progress(String what) {
        text = what;
        if (running != null) running.show();
    }
    static void stop() {
        wanted = false;
        if (running != null) running.end();
        // (Not started yet: onStartCommand ends it at once, after the startForeground Android requires.)
    }
    // How the work ended, for a player in another app: the notification of its progress went without a word, after what may
    // be an hour's build. (Android drops it where notifications aren't allowed.)
    static void done(Context app, String title, String what) {
        NotificationManager notifications = app.getSystemService(NotificationManager.class);
        notifications.createNotificationChannel(new NotificationChannel(DONE_CHANNEL, Say.it(app, "Finished"), NotificationManager.IMPORTANCE_DEFAULT));
        notifications.notify(DONE, new Notification.Builder(app, DONE_CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_download_done)
            .setContentTitle(Say.it(app, title))
            .setContentText(Say.it(app, what))
            .setStyle(new Notification.BigTextStyle().bigText(Say.it(app, what)))
            .setContentIntent(open(app))
            .setAutoCancel(true)
            .build());
    }
    static void seen(Context app) { app.getSystemService(NotificationManager.class).cancel(DONE); }

    private static PendingIntent open(Context context) {
        Intent open = new Intent(context, LauncherActivity.class).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        return PendingIntent.getActivity(context, 0, open, PendingIntent.FLAG_IMMUTABLE);
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        running = this;
        NotificationManager manager = getSystemService(NotificationManager.class);
        manager.createNotificationChannel(new NotificationChannel(CHANNEL, Say.it(this, "Copying and building"), NotificationManager.IMPORTANCE_LOW));
        startForeground(NOTIFICATION, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        if (!wanted) {
            end();
            return START_NOT_STICKY;
        }
        if (awake == null) {
            awake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "ridgeracer7:work");
            awake.setReferenceCounted(false);
            awake.acquire(6L * 60 * 60 * 1000);  // (let go by Android itself at the most, past the longest build)
        }
        return START_NOT_STICKY;
    }
    private Notification notification() {
        return new Notification.Builder(this, CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_download)
            .setContentTitle(getString(R.string.app_name))
            .setContentText(Say.it(this, text.isEmpty() ? "Working…" : text))
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setContentIntent(open(this))
            .build();
    }
    private void show() { getSystemService(NotificationManager.class).notify(NOTIFICATION, notification()); }
    private void release() {
        if (awake != null && awake.isHeld()) awake.release();
        awake = null;
    }
    private void end() {
        if (running == this) running = null;
        release();
        stopForeground(STOP_FOREGROUND_REMOVE);
        stopSelf();
    }
    // Android 15 limits a data-sync service's time (hours, far past a build): ended when told.
    @Override public void onTimeout(int startId, int type) { end(); }
    @Override public void onDestroy() {
        if (running == this) running = null;
        release();
        super.onDestroy();
    }
    @Override public IBinder onBind(Intent intent) { return null; }
}
