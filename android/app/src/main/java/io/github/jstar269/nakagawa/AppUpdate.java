// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;
import android.util.Log;

import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * Settings > Updates' Install on Android (part 5 of #5102): hands an APK the player downloaded
 * and verified (nk_update_download, against the release's signed SHA-256) to the system
 * installer, which asks the player to confirm. Nothing is installed without that confirmation.
 * The native side calls {@link #install} on the update's own thread
 * (nk_platform_android_install_update in src/core/nk_platform_posix.c) and waits for the answer.
 *
 * <p>"Install unknown apps" is declared in the manifest and asked for only here, when the player
 * presses Install. An APK that is not this app, or that is signed with another certificate (a
 * debug or self-built copy is), is refused before Android is asked: Android would refuse it too.
 */
final class AppUpdate {
    /** Android finished the install. Normally it stops this process first, so this is rare. */
    static final int INSTALLED = 0;
    /** The player was sent to the "install unknown apps" setting; Install works once it is on. */
    static final int NEEDS_PERMISSION = 1;
    /** The file is not an update of this app, or another certificate signed it. */
    static final int NOT_THIS_APP = 2;
    /** The player declined Android's prompt. */
    static final int CANCELLED = 3;
    /** Android refused the install, or the session could not be written. */
    static final int FAILED = 4;
    /** No launcher window to ask from. */
    static final int NO_WINDOW = 5;

    private static final String ACTION_STATUS =
            "io.github.jstar269.nakagawa.action.UPDATE_INSTALL_STATUS";

    private AppUpdate() {
    }

    /** Installs the APK at {@code path}; one of the constants above. Blocks until Android answers. */
    static int install(String path) {
        LauncherActivity launcher = LauncherActivity.current();
        if (launcher == null || path == null) return NO_WINDOW;
        PackageManager packages = launcher.getPackageManager();
        String self = launcher.getPackageName();
        if (!sameApp(packages, self, path)) return NOT_THIS_APP;
        if (!packages.canRequestPackageInstalls()) {
            Intent ask = new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                    Uri.parse("package:" + self));
            launcher.runOnUiThread(() -> launcher.startActivity(ask));
            return NEEDS_PERMISSION;
        }
        LinkedBlockingQueue<Integer> answer = new LinkedBlockingQueue<>();
        BroadcastReceiver receiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS,
                        PackageInstaller.STATUS_FAILURE);
                if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                    Intent confirm = confirmation(intent);
                    if (confirm == null) {
                        answer.offer(FAILED);
                        return;
                    }
                    confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    context.startActivity(confirm);
                    return;
                }
                Log.i(NakagawaHost.TAG, "UPDATE_INSTALL_STATUS " + status + " "
                        + intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE));
                answer.offer(status == PackageInstaller.STATUS_SUCCESS ? INSTALLED
                        : status == PackageInstaller.STATUS_FAILURE_ABORTED ? CANCELLED : FAILED);
            }
        };
        IntentFilter filter = new IntentFilter(ACTION_STATUS);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            launcher.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
            launcher.registerReceiver(receiver, filter);
        }
        try {
            if (!commit(launcher, packages, self, path)) return FAILED;
            return answer.take();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return FAILED;
        } finally {
            launcher.unregisterReceiver(receiver);
        }
    }

    /** Android's prompt, which the status carries while it waits for the player. */
    @SuppressWarnings("deprecation")   // the typed getParcelableExtra is API 33; the app's minimum is 29
    private static Intent confirmation(Intent status) {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU
                ? status.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class)
                : status.getParcelableExtra(Intent.EXTRA_INTENT);
    }

    /** Writes the APK into a new install session and commits it; false when that failed. */
    private static boolean commit(Context context, PackageManager packages, String self,
                                  String path) {
        PackageInstaller installer = packages.getPackageInstaller();
        PackageInstaller.SessionParams params =
                new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(self);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            // Android asks the player even where it could update without asking.
            params.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_REQUIRED);
        }
        int id;
        try {
            id = installer.createSession(params);
        } catch (IOException | RuntimeException e) {
            Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_SESSION_FAILED", e);
            return false;
        }
        try (PackageInstaller.Session session = installer.openSession(id)) {
            try (InputStream in = new FileInputStream(path);
                 OutputStream out = session.openWrite("nakagawa.apk", 0, -1)) {
                byte[] buffer = new byte[65536];
                for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
                session.fsync(out);
            }
            Intent status = new Intent(ACTION_STATUS).setPackage(self);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT
                    | (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S ? PendingIntent.FLAG_MUTABLE : 0);
            PendingIntent sender = PendingIntent.getBroadcast(context, id, status, flags);
            session.commit(sender.getIntentSender());
            return true;
        } catch (IOException | RuntimeException e) {
            Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_SESSION_FAILED", e);
            installer.abandonSession(id);
            return false;
        }
    }

    /** Whether the APK at {@code path} is this app, signed with the installed copy's certificate. */
    private static boolean sameApp(PackageManager packages, String self, String path) {
        try {
            PackageInfo update = packages.getPackageArchiveInfo(path,
                    PackageManager.GET_SIGNING_CERTIFICATES);
            PackageInfo installed = packages.getPackageInfo(self,
                    PackageManager.GET_SIGNING_CERTIFICATES);
            if (update == null || !self.equals(update.packageName) || update.signingInfo == null
                    || installed.signingInfo == null) {
                return false;
            }
            Signature[] theirs = update.signingInfo.getApkContentsSigners();
            Signature[] ours = installed.signingInfo.getApkContentsSigners();
            return theirs != null && ours != null && theirs.length > 0
                    && Arrays.equals(theirs, ours);
        } catch (PackageManager.NameNotFoundException | RuntimeException e) {
            Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_CHECK_FAILED", e);
            return false;
        }
    }
}
