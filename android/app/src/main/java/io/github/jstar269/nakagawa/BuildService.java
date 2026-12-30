// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;

/**
 * Keeps a package build going while the screen is off or another app is in front (#5103).
 *
 * <p>The build is a child process of the launcher's process (nk_platform_spawn_tool). Without a
 * foreground service Android may freeze or end that process once the launcher is in the
 * background, and without a wake lock the processor sleeps once the screen is off. The player
 * tells the launcher when a build starts, moves and ends (player_host_build_state, through
 * {@link LauncherActivity}), and this service runs for exactly that long: the build's title and
 * percent are in its notification, it holds a partial wake lock, and it ends when the build ends.
 *
 * <p>Its type is dataSync, whose uses Android lists include local file processing. Android 15
 * and later give a dataSync service 6 hours in 24 while the app is in the background, and the
 * count starts again when the player brings Nakagawa to the front; {@link #onTimeout} ends the
 * service then, and the build goes on as an ordinary background process.
 *
 * <p>Notifications refused: the service still runs, and Android lists it in its task manager
 * instead of showing the notification. While the launcher is paused SDL's thread waits, so the
 * player cannot say the build ended; the service watches the build's process itself and ends
 * when that process has exited.
 */
public final class BuildService extends Service {
    static final String CHANNEL = "builds";
    private static final int ONGOING = 1;
    private static final int ENDED = 2;
    private static final String EXTRA_TITLE = "title";
    private static final String EXTRA_PERCENT = "percent";
    private static final String EXTRA_PROCESS = "process";
    /** How often the service looks whether the build's process has exited. */
    private static final long WATCH_MS = 5_000L;
    /** The wake lock's own end: Android stops a dataSync service after 6 hours anyway. */
    private static final long WAKE_LOCK_MS = 6L * 60L * 60L * 1000L;

    /** The service while it runs. These statics are read and written on the main thread only. */
    private static BuildService sRunning;
    /** Whether the player's latest word was that a build runs, and its process. */
    private static boolean sWanted;
    private static int sWantedProcess;
    /** The build process the service saw exit before the player said so: a late "running" for it
     *  starts nothing. 0 once the player has said the build ended. */
    private static int sEndedProcess;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Runnable mWatch = this::watch;
    private PowerManager.WakeLock mWakeLock;
    private String mTitle = "";
    private int mPercent = -1;
    private int mProcess;

    /**
     * On the main thread: the player's latest word on the build. Starts the service when a build
     * starts, updates its notification while it runs, and stops it when it ends.
     */
    static void update(Context context, boolean running, String title, int percent, int process) {
        BuildService service = sRunning;
        sWanted = running;
        sWantedProcess = process;
        if (!running) {
            sEndedProcess = 0;
            if (service != null) service.end(false);
            return;
        }
        if (process > 0 && process == sEndedProcess) return;
        if (service != null && service.mProcess == process) {
            service.show(title, percent);
            return;
        }
        if (service != null) service.end(false);
        Intent start = new Intent(context, BuildService.class)
            .putExtra(EXTRA_TITLE, title)
            .putExtra(EXTRA_PERCENT, percent)
            .putExtra(EXTRA_PROCESS, process);
        try {
            context.startForegroundService(start);
        } catch (IllegalStateException refused) {
            // Android 12 and later refuse a foreground service started from the background, and
            // Android 15 a dataSync one whose 6 hours are used up. The build goes on without it.
            Log.w(NakagawaHost.TAG, "BUILD_SERVICE_REFUSED: " + refused.getMessage());
        }
    }

    /**
     * Whether a process's /proc/&lt;id&gt;/stat line says it has exited: no line (the process is
     * gone), or a zombie or dead state. The state is the field after the command name, which is
     * in parentheses and may itself hold spaces and parentheses.
     */
    static boolean processEnded(String stat) {
        if (stat == null) return true;
        int close = stat.lastIndexOf(')');
        if (close < 0 || close + 2 >= stat.length()) return true;
        char state = stat.charAt(close + 2);
        return state == 'Z' || state == 'X' || state == 'x';
    }

    /** The notification's percent: 0 to 100, or -1 while the build has not counted its parts. */
    static int shownPercent(int percent) {
        if (percent < 0) return -1;
        return Math.min(percent, 100);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        NotificationManager manager = getSystemService(NotificationManager.class);
        NotificationChannel channel = new NotificationChannel(CHANNEL,
                getString(R.string.build_channel_name), NotificationManager.IMPORTANCE_LOW);
        channel.setDescription(getString(R.string.build_channel_description));
        manager.createNotificationChannel(channel);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent == null) {
            // Android restarted a service whose process had ended: that build is gone.
            stopSelf();
            return START_NOT_STICKY;
        }
        String title = intent.getStringExtra(EXTRA_TITLE);
        mTitle = title == null ? "" : title;
        mPercent = shownPercent(intent.getIntExtra(EXTRA_PERCENT, -1));
        mProcess = intent.getIntExtra(EXTRA_PROCESS, 0);
        try {
            startForeground(ONGOING, ongoing(), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        } catch (RuntimeException refused) {
            Log.w(NakagawaHost.TAG, "BUILD_SERVICE_REFUSED: " + refused.getMessage());
            stopSelf();
            return START_NOT_STICKY;
        }
        if (!sWanted || sWantedProcess != mProcess) {
            // The build ended, or another began, before Android started the service for it.
            end(false);
            return START_NOT_STICKY;
        }
        sRunning = this;
        if (mWakeLock == null) {
            PowerManager power = getSystemService(PowerManager.class);
            mWakeLock = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "Nakagawa:build");
            mWakeLock.setReferenceCounted(false);
            mWakeLock.acquire(WAKE_LOCK_MS);
        }
        mHandler.removeCallbacks(mWatch);
        // A build whose process the player could not name is ended by the player alone.
        if (mProcess > 0) mHandler.postDelayed(mWatch, WATCH_MS);
        Log.i(NakagawaHost.TAG, "BUILD_SERVICE_STARTED process=" + mProcess);
        return START_NOT_STICKY;
    }

    @Override
    public void onTimeout(int startId, int foregroundServiceType) {
        // Android 15 and later: the dataSync time is used up, and the service must stop now.
        Log.w(NakagawaHost.TAG, "BUILD_SERVICE_TIMEOUT: the build goes on without the service");
        end(false);
    }

    @Override
    public void onDestroy() {
        mHandler.removeCallbacks(mWatch);
        if (mWakeLock != null && mWakeLock.isHeld()) mWakeLock.release();
        mWakeLock = null;
        if (sRunning == this) sRunning = null;
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private void show(String title, int percent) {
        mTitle = title == null ? "" : title;
        mPercent = shownPercent(percent);
        getSystemService(NotificationManager.class).notify(ONGOING, ongoing());
    }

    /** Ends the service; `exited` says it saw the build's process exit while the player waited. */
    private void end(boolean exited) {
        mHandler.removeCallbacks(mWatch);
        if (exited) {
            sEndedProcess = mProcess;
            // The player is paused and will say how the build went once it is back.
            getSystemService(NotificationManager.class).notify(ENDED,
                    new Notification.Builder(this, CHANNEL)
                        .setSmallIcon(R.drawable.ic_launcher_foreground)
                        .setContentTitle(getString(R.string.build_ended_title))
                        .setContentText(getString(R.string.build_ended_text))
                        .setAutoCancel(true)
                        .build());
        }
        stopForeground(STOP_FOREGROUND_REMOVE);
        if (sRunning == this) sRunning = null;
        stopSelf();
        Log.i(NakagawaHost.TAG, "BUILD_SERVICE_STOPPED process=" + mProcess
                + (exited ? " (the build's process exited)" : ""));
    }

    private void watch() {
        boolean exited;
        try {
            String stat = new String(Files.readAllBytes(Paths.get("/proc/" + mProcess + "/stat")),
                                     StandardCharsets.UTF_8);
            exited = processEnded(stat);
        } catch (IOException | SecurityException hidden) {
            // Android can hide a live build's stat file (#6317).
            try {
                Os.kill(mProcess, 0);
                exited = LauncherActivity.childExitedWithoutReaping(mProcess);
            } catch (ErrnoException e) {
                exited = e.errno == OsConstants.ESRCH;
            } catch (UnsatisfiedLinkError unavailable) {
                exited = false;
            }
        }
        if (exited) {
            end(true);
        } else {
            mHandler.postDelayed(mWatch, WATCH_MS);
        }
    }

    private Notification ongoing() {
        String title = mTitle.isEmpty() ? getString(R.string.build_notification_untitled)
                                        : getString(R.string.build_notification_title, mTitle);
        Notification.Builder builder = new Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_launcher_foreground)
            .setContentTitle(title)
            .setProgress(100, Math.max(mPercent, 0), mPercent < 0)
            .setOngoing(true)
            .setOnlyAlertOnce(true);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            // Android 12 and later otherwise hold a new service's notification back for 10 s.
            builder.setForegroundServiceBehavior(Notification.FOREGROUND_SERVICE_IMMEDIATE);
        }
        return builder.build();
    }
}
