// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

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
            finish(Activity.RESULT_OK, result);
        } catch (Exception | AssertionError e) {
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

    // SDL draws one surface. Wait for the real button IDs in player_ui_nk.h before pressing Enter.
    private void press(String id) throws Exception {
        await("[PLAYER] ANDROID_FOCUS " + id + "\n");
        sendKeyDownUpSync(KeyEvent.KEYCODE_ENTER);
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
            if (!file && !selected && (node = find(ExportProvider.TITLE)) != null) {
                selected = true;
            } else if (!file && !opened) {
                node = find("Show roots");
                if (node == null) node = find("Open from");
                opened = node != null;
            }
            if (node == null) continue;
            while (node != null && !node.isClickable()) node = node.getParent();
            check(node != null && node.performAction(AccessibilityNodeInfo.ACTION_CLICK), "Cannot pick " + name);
            if (file) return;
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
        press("10000"); // The only game. The start screen is up for a second first and takes no key.
        await("[PLAYER] ANDROID_GAME_PAGE disc_id=ULUS99998 build=none");
        await("[PLAYER] ANDROID_FOCUS 2003\n"); // Saves
        sendKeyDownUpSync(KeyEvent.KEYCODE_DPAD_UP);
        await("[PLAYER] ANDROID_FOCUS 200a\n"); // Play mode
        sendKeyDownUpSync(KeyEvent.KEYCODE_DPAD_UP);
        press("2025"); // Choose exported file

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
            press("4416");
            await("[PLAYER] ADD_BUILD_ANSWERED add=0");
            check(!log().contains("EXPORT_OPEN"), "Read after Cancel");
        } else {
            sendKeyDownUpSync(KeyEvent.KEYCODE_TAB);
            press("4417"); // Add
            await("[PLAYER] ADD_BUILD_ANSWERED add=1");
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
