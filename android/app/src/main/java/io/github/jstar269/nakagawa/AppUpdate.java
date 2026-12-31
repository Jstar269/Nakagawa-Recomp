// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.net.ConnectivityManager;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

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
    /** The staged bytes no longer match the checked download. */
    static final int CHANGED = 6;
    /** The download is gone. */
    static final int MISSING = 7;

    private static final String ACTION_STATUS =
            "io.github.jstar269.nakagawa.action.UPDATE_INSTALL_STATUS";

    /**
     * How long Install waits for Android's answer. Android may send none, for example when the
     * player leaves its prompt without choosing, and the page would otherwise wait forever with
     * Check and Download unavailable. Past this the attempt ends as a refusal and its session is
     * abandoned, so a late confirmation installs nothing. Tests shorten it.
     */
    static long answerTimeoutMillis = TimeUnit.MINUTES.toMillis(5);

    /** How long Install waits for the UI thread to open the permission page. */
    static long pageTimeoutMillis = TimeUnit.SECONDS.toMillis(5);

    private static final class Attempt {
        final int sessionId;
        final ArrayBlockingQueue<Integer> answer = new ArrayBlockingQueue<>(1);

        Attempt(int sessionId) {
            this.sessionId = sessionId;
        }
    }

    private static final AtomicReference<Attempt> activeAttempt = new AtomicReference<>();

    private AppUpdate() {
    }

    /** Receives only the explicit PackageInstaller callback for the active session. */
    public static final class StatusReceiver extends BroadcastReceiver {
        @Override
        public void onReceive(Context context, Intent intent) {
            Attempt attempt = activeAttempt.get();
            if (!ACTION_STATUS.equals(intent.getAction()) || attempt == null
                    || intent.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1) != attempt.sessionId) {
                return;
            }
            int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
            if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                try {
                    Intent confirm = confirmation(intent);
                    if (confirm != null) {
                        confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                        context.startActivity(confirm);
                        return;
                    }
                } catch (RuntimeException e) {
                    Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_CONFIRMATION_FAILED", e);
                }
            }
            Log.i(NakagawaHost.TAG, "UPDATE_INSTALL_STATUS " + status + " "
                    + intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE));
            // Stop accepting callbacks before waking the worker on a terminal answer.
            if (activeAttempt.compareAndSet(attempt, null)) {
                attempt.answer.offer(status == PackageInstaller.STATUS_SUCCESS ? INSTALLED
                        : status == PackageInstaller.STATUS_FAILURE_ABORTED ? CANCELLED : FAILED);
            }
        }
    }

    /** Installs the APK matching the authenticated release digest. Blocks until Android answers,
     *  or until {@link #answerTimeoutMillis} passes with no answer. */
    static int install(String path, String expectedSha256) {
        LauncherActivity launcher = LauncherActivity.current();
        if (launcher == null || path == null) return NO_WINDOW;
        byte[] expected = parseSha256(expectedSha256);
        if (expected == null) return FAILED;
        if (!new File(path).isFile()) return MISSING;
        PackageManager packages = launcher.getPackageManager();
        String self = launcher.getPackageName();
        if (!sameApp(packages, self, path)) {
            // A damaged APK can fail Android's certificate check before staging.
            boolean matches;
            try (InputStream in = new FileInputStream(path)) {
                matches = matchesDownload(in, null, expected);
            } catch (IOException | NoSuchAlgorithmException | RuntimeException e) {
                Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_CHECK_FAILED", e);
                return FAILED;
            }
            return matches ? NOT_THIS_APP : discardChanged(path);
        }
        if (!packages.canRequestPackageInstalls()) {
            return openInstallPermission(launcher, self) ? NEEDS_PERMISSION : FAILED;
        }
        return stageAndInstall(launcher, packages, self, path, expected);
    }

    /**
     * Whether the connection in use may charge for data: Android calls it metered, as mobile data
     * and a phone's hotspot usually are. When Android can't say, the answer is true, so Download
     * asks (#5103).
     */
    static boolean connectionMayCharge() {
        LauncherActivity launcher = LauncherActivity.current();
        if (launcher == null) return true;
        try {
            ConnectivityManager network = launcher.getSystemService(ConnectivityManager.class);
            return network == null || network.isActiveNetworkMetered();
        } catch (RuntimeException e) {
            Log.e(NakagawaHost.TAG, "UPDATE_CONNECTION_CHECK_FAILED", e);
            return true;
        }
    }

    /**
     * Opens "Install unknown apps" for this app, or the list of all apps where that page is
     * missing. Android does not promise either page exists, so a refusal is caught here on the
     * UI thread instead of stopping the app; with neither page, or with a UI thread that does not
     * get to it in {@link #pageTimeoutMillis}, the install is reported refused.
     */
    private static boolean openInstallPermission(LauncherActivity launcher, String self) {
        // Taken once: by the page before it opens, or here when nobody waits for it any more. It
        // must not come up later, over what the player does then.
        AtomicBoolean taken = new AtomicBoolean();
        FutureTask<Boolean> open = new FutureTask<>(() -> {
            if (!taken.compareAndSet(false, true)) return false;
            Intent[] pages = {
                new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:" + self)),
                new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES),
            };
            for (Intent page : pages) {
                if (LauncherActivity.current() != launcher || launcher.isFinishing()) return false;
                try {
                    launcher.startActivity(page);
                    return true;
                } catch (RuntimeException e) {   // ActivityNotFoundException, SecurityException
                    Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_PERMISSION_PAGE_FAILED", e);
                }
            }
            return false;
        });
        launcher.runOnUiThread(open);
        try {
            try {
                return open.get(pageTimeoutMillis, TimeUnit.MILLISECONDS);
            } catch (TimeoutException e) {
                if (!taken.compareAndSet(false, true)) return open.get();   // it opens just now
                Log.i(NakagawaHost.TAG, "UPDATE_INSTALL_PERMISSION_PAGE_TIMEOUT");   // a busy UI thread
                return false;
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        } catch (ExecutionException e) {
            Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_PERMISSION_PAGE_FAILED", e);
            return false;
        } finally {
            taken.set(true);
        }
    }

    /** Android's prompt, which the status carries while it waits for the player. */
    @SuppressWarnings("deprecation")   // the typed getParcelableExtra is API 33; the app's minimum is 29
    private static Intent confirmation(Intent status) {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU
                ? status.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class)
                : status.getParcelableExtra(Intent.EXTRA_INTENT);
    }

    private static boolean matchesDownload(InputStream in, OutputStream out, byte[] expected)
            throws IOException, NoSuchAlgorithmException {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        byte[] buffer = new byte[65536];
        for (int n; (n = in.read(buffer)) > 0; ) {
            if (out != null) out.write(buffer, 0, n);
            digest.update(buffer, 0, n);
        }
        return MessageDigest.isEqual(expected, digest.digest());
    }

    private static int discardChanged(String path) {
        Log.i(NakagawaHost.TAG, "UPDATE_INSTALL_HASH_MISMATCH");
        if (!new File(path).delete()) Log.i(NakagawaHost.TAG, "UPDATE_DELETE_FAILED");
        return CHANGED;
    }

    /** Commits a fresh session only after its APK matches the authenticated digest. */
    private static int stageAndInstall(Context context, PackageManager packages, String self,
                                       String path, byte[] expected) {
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
            return FAILED;
        }
        Attempt attempt = new Attempt(id);
        PendingIntent sender = null;
        int result = FAILED;
        try {
            try (PackageInstaller.Session session = installer.openSession(id)) {
                boolean matches;
                try (InputStream in = new FileInputStream(path);
                     OutputStream out = session.openWrite("nakagawa.apk", 0, -1)) {
                    matches = matchesDownload(in, out, expected);
                    if (matches) session.fsync(out);
                }
                if (!matches) return discardChanged(path);
                if (!activeAttempt.compareAndSet(null, attempt)) return FAILED;
                Intent status = new Intent(context, StatusReceiver.class).setAction(ACTION_STATUS)
                        .setPackage(self);
                // Only PackageInstaller gets the token. Its fill-in supplies the status extras.
                int flags = PendingIntent.FLAG_CANCEL_CURRENT
                        | (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S ? PendingIntent.FLAG_MUTABLE : 0);
                sender = PendingIntent.getBroadcast(context, id, status, flags);
                session.commit(sender.getIntentSender());
            }
            Integer answer = attempt.answer.poll(answerTimeoutMillis, TimeUnit.MILLISECONDS);
            if (answer == null) {
                Log.i(NakagawaHost.TAG, "UPDATE_INSTALL_NO_ANSWER");
                return FAILED;   // finally clears the attempt and abandons the session
            }
            result = answer;
            return result;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return FAILED;
        } catch (IOException | NoSuchAlgorithmException | RuntimeException e) {
            Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_SESSION_FAILED", e);
            return FAILED;
        } finally {
            activeAttempt.compareAndSet(attempt, null);
            if (sender != null) sender.cancel();
            if (result == FAILED) {
                try {
                    installer.abandonSession(id);
                } catch (RuntimeException e) {
                    Log.e(NakagawaHost.TAG, "UPDATE_INSTALL_ABANDON_FAILED", e);
                }
            }
        }
    }

    private static byte[] parseSha256(String text) {
        if (text == null || text.length() != 64) return null;
        byte[] bytes = new byte[32];
        for (int i = 0; i < bytes.length; i++) {
            int high = Character.digit(text.charAt(2 * i), 16);
            int low = Character.digit(text.charAt(2 * i + 1), 16);
            if (high < 0 || low < 0) return null;
            bytes[i] = (byte) ((high << 4) | low);
        }
        return bytes;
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
