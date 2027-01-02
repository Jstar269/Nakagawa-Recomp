// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.accessibilityservice.AccessibilityService;
import android.app.Activity;
import android.app.Instrumentation;
import android.app.UiAutomation;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.SystemClock;
import android.provider.DocumentsContract;
import android.util.Log;
import android.view.KeyEvent;
import android.view.accessibility.AccessibilityNodeInfo;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;

/** One fresh launch per case. The export comes from AndroidPackageExportRouteTests (#4972). */
public final class PickerTest extends Instrumentation {
    private String scenario;
    private String repeated = ""; // the buttons whose key a window in front took away
    private UiAutomation ui;

    @Override public void onCreate(Bundle args) {
        scenario = args.getString("scenario");
        start();
    }

    @Override public void onStart() {
        Bundle result = new Bundle();
        try {
            ui = getUiAutomation();
            exercise();
            result.putString("passed", scenario);
            result.putString("repeated", repeated.trim());
            finish(Activity.RESULT_OK, result);
        } catch (Exception | AssertionError e) {
            result.putString("repeated", repeated.trim());
            result.putString("failure", Log.getStackTraceString(e));
            finish(Activity.RESULT_CANCELED, result);
        }
    }

    private static void check(boolean ok, String why) {
        if (!ok) throw new AssertionError(why);
    }

    private String log() throws Exception {
        try (var in = new ParcelFileDescriptor.AutoCloseInputStream(
                ui.executeShellCommand("logcat -d -v raw -s nakagawa:I"))) {
            return new String(in.readAllBytes(), StandardCharsets.UTF_8);
        }
    }

    private void await(String line) throws Exception {
        long end = SystemClock.elapsedRealtime() + 60000;
        while (!log().contains(line)) {
            check(SystemClock.elapsedRealtime() < end, "Missing " + line);
            ui.waitForIdle(100, 5000);
        }
    }

    private interface State { boolean reached() throws Exception; }

    /** Whether a window of Android or of another app, other than the file picker, is in front of the launcher. */
    private boolean covered() {
        AccessibilityNodeInfo root = ui.getRootInActiveWindow();
        if (root == null) return false;
        String name = root.getPackageName().toString();
        return !name.equals(getTargetContext().getPackageName()) && !name.endsWith(".documentsui");
    }

    /** Close what Android put in front of the launcher, such as a hint of its own. True if there was something. */
    private boolean uncover() throws Exception {
        boolean found = false;
        long end = SystemClock.elapsedRealtime() + 60000;
        while (covered()) {
            check(SystemClock.elapsedRealtime() < end, "Something stays in front of the launcher");
            found = true;
            ui.performGlobalAction(AccessibilityService.GLOBAL_ACTION_BACK);
            long again = SystemClock.elapsedRealtime() + 5000;
            while (covered() && SystemClock.elapsedRealtime() < again) ui.waitForIdle(100, 5000);
        }
        return found;
    }

    /* SDL draws one surface. The launcher names the button (player_ui_nk.h) that takes Enter once it is on the
       screen, and then one press is enough. Only a window in front can take the key away: the test closes it,
       presses again if the focus is still on that button, and says so in its result. */
    private void press(String id, int key, String what, State done) throws Exception {
        String focus = "[PLAYER] ANDROID_FOCUS ", here = focus + id + "\n";
        await(here);
        uncover();
        sendKeyDownUpSync(key);
        long end = SystemClock.elapsedRealtime() + 60000;
        while (!done.reached()) {
            check(SystemClock.elapsedRealtime() < end, "Missing " + what);
            ui.waitForIdle(100, 5000);
            if (!uncover()) continue;
            // The launcher may have had the key before it was covered: see first whether it acts on it.
            long acts = SystemClock.elapsedRealtime() + 5000;
            while (!done.reached() && SystemClock.elapsedRealtime() < acts) ui.waitForIdle(100, 5000);
            String log = log();
            if (!done.reached() && log.startsWith(here, log.lastIndexOf(focus))) {
                repeated += " " + id;
                sendKeyDownUpSync(key);
            }
        }
    }

    private void press(String id, int key, String line) throws Exception {
        press(id, key, line, () -> log().contains(line));
    }

    private boolean picking() {
        AccessibilityNodeInfo root = ui.getRootInActiveWindow();
        return root != null && root.getPackageName().toString().endsWith(".documentsui");
    }

    private AccessibilityNodeInfo find(String text) {
        AccessibilityNodeInfo root = ui.getRootInActiveWindow();
        if (root == null || !root.getPackageName().toString().endsWith(".documentsui")) return null;
        for (AccessibilityNodeInfo node : root.findAccessibilityNodeInfosByText(text)) {
            if (node.isVisibleToUser() && (text.equalsIgnoreCase(String.valueOf(node.getText()))
                    || text.equalsIgnoreCase(String.valueOf(node.getContentDescription())))) return node;
        }
        return null;
    }

    private void pick(String name) throws Exception {
        boolean opened = false, selected = false;
        long end = SystemClock.elapsedRealtime() + 60000;
        while (SystemClock.elapsedRealtime() < end) {
            ui.waitForIdle(200, 5000);
            AccessibilityNodeInfo node = find(name);
            boolean file = node != null;
            boolean root = !file && !selected && (node = find(ExportProvider.TITLE)) != null;
            if (!file && !root && !opened) {
                node = find("Show roots");
                if (node == null) node = find("Open from");
            }
            while (node != null && !node.isClickable()) node = node.getParent();
            // The picker redraws its lists while they load, and a row that is gone refuses the click: look again.
            if (node == null || !node.performAction(AccessibilityNodeInfo.ACTION_CLICK)) continue;
            if (file) return;
            if (root) selected = true;
            else opened = true;
        }
        throw new AssertionError("DocumentsUI did not offer " + name);
    }

    private boolean granted(Uri uri) {
        return getTargetContext().checkUriPermission(uri, Process.myPid(), Process.myUid(),
                Intent.FLAG_GRANT_READ_URI_PERMISSION) == PackageManager.PERMISSION_GRANTED;
    }

    private void unchanged(File root, byte[] library, File inbox) throws Exception {
        check(Arrays.equals(library, Files.readAllBytes(new File(root, "library.json").toPath())),
                "Library changed");
        for (File folder : new File[]{root, inbox}) {
            for (String kind : new String[]{"packages", "title-input-identities"}) {
                check(!new File(folder, kind + "/ULUS99998").exists(), kind + " changed");
            }
        }
    }

    private void exercise() throws Exception {
        Context app = getTargetContext();
        startActivitySync(new Intent(app, LauncherActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        await("[PLAYER] ANDROID_GAME disc_id=ULUS99998 build=empty");
        File root = NakagawaHost.dataDir(app);
        File inbox = app.getExternalFilesDir("package-import");
        check(inbox != null, "No inbox");
        byte[] library = Files.readAllBytes(new File(root, "library.json").toPath());
        // The only game.
        press("10000", KeyEvent.KEYCODE_ENTER, "[PLAYER] ANDROID_GAME_PAGE disc_id=ULUS99998 build=none");
        press("2003", KeyEvent.KEYCODE_DPAD_LEFT, "[PLAYER] ANDROID_FOCUS 2025\n"); // Saves
        press("2025", KeyEvent.KEYCODE_ENTER, "Android's file picker", this::picking); // Choose exported file

        String id = "unreadable".equals(scenario) ? "broken" : "game";
        Uri uri = DocumentsContract.buildDocumentUri(getContext().getPackageName() + ".exports", id);
        pick(id + ".nkandroid");
        await("[PLAYER] ANDROID_FOCUS 4416\n"); // Add this game build? Cancel has focus.
        check(granted(uri), "No read grant");
        check(!log().contains("EXPORT_OPEN"), "Read before Add");
        unchanged(root, library, inbox);
        if ("revoked".equals(scenario)) {
            app.getContentResolver().call(uri, "revoke", null, null);
            check(!granted(uri), "Read grant still held");
        }
        if ("cancel".equals(scenario)) {
            press("4416", KeyEvent.KEYCODE_ENTER, "[PLAYER] ADD_BUILD_ANSWERED add=0");
            check(!log().contains("EXPORT_OPEN"), "Read after Cancel");
        } else {
            press("4416", KeyEvent.KEYCODE_TAB, "[PLAYER] ANDROID_FOCUS 4417\n"); // Add
            press("4417", KeyEvent.KEYCODE_ENTER, "[PLAYER] ADD_BUILD_ANSWERED add=1");
            if ("add".equals(scenario)) {
                await("EXPORT_OPEN game");
                await("[PLAYER] Exported file unpacked into the package inbox.");
                return; // The host restarts the app and plays this build.
            }
            await("[PLAYER] ANDROID_FILE_FAILED:");
            if ("unreadable".equals(scenario)) await("EXPORT_OPEN broken");
            else check(!log().contains("EXPORT_OPEN"), "Read after revocation");
        }
        unchanged(root, library, inbox);
    }
}
