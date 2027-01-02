// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ShortcutInfo;
import android.content.pm.ShortcutManager;
import android.graphics.Insets;
import android.graphics.drawable.Icon;
import android.net.Uri;
import android.os.Bundle;
import android.util.Log;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;

/**
 * The page where a player adds a graphics driver and chooses which one games use (#6474,
 * docs/ANDROID_GPU_DRIVER.md). Opened from the app icon's shortcut and from Android's own page for the
 * app. Nothing here acts on what another app sends with the start: only a press on the page does.
 */
public final class GpuDriverActivity extends Activity {
    private static final int PICK = 1;
    private static final int BUILT_IN = 1;
    private static final int ADDED = 2;

    // Both for the main thread only. A file that is being checked goes on when Android closes the page,
    // and the page that is open at its end says what came of it.
    private static boolean sChecking;
    private static GpuDriverActivity sOpen;

    private GpuDrivers mDrivers;
    private RadioGroup mChoice;
    private RadioButton mBuiltIn;
    private RadioButton mAdded;
    private Button mAdd;
    private Button mRemove;
    private TextView mStatus;

    /** Android's driver interface of an Adreno chip; only such a chip has drivers to add. */
    private static boolean possible(Context context) {
        return new File("/dev/kgsl-3d0").exists()
                && new File(context.getApplicationInfo().nativeLibraryDir, "libnk_gpu_driver.so").exists();
    }

    /** Puts the page on the app icon's menu (a long press), where an added driver is possible. */
    static void offer(Activity launcher) {
        if (!possible(launcher)) return;
        try {
            launcher.getSystemService(ShortcutManager.class).pushDynamicShortcut(
                    new ShortcutInfo.Builder(launcher, "gpu-driver")
                            .setShortLabel(launcher.getString(R.string.gpu_driver_title))
                            .setIcon(Icon.createWithResource(launcher, R.mipmap.ic_launcher))
                            .setIntent(new Intent(launcher, GpuDriverActivity.class).setAction(Intent.ACTION_VIEW))
                            .build());
        } catch (RuntimeException e) {
            Log.w(NakagawaHost.TAG, "GPU_DRIVER_SHORTCUT_FAILED", e);   // no home screen keeps one, as on a TV
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setTitle(R.string.gpu_driver_title);
        mDrivers = GpuDriverStart.drivers(this);
        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(24 * getResources().getDisplayMetrics().density);
        page.setPadding(pad, pad, pad, pad);
        text(page, 24).setText(R.string.gpu_driver_title);
        text(page, 16).setText(R.string.gpu_driver_about);
        text(page, 16).setText(R.string.gpu_driver_warning);
        mChoice = new RadioGroup(this);
        mBuiltIn = choice(BUILT_IN);
        mBuiltIn.setText(R.string.gpu_driver_built_in);
        mAdded = choice(ADDED);
        page.addView(mChoice);
        mStatus = text(page, 16);
        mStatus.setAccessibilityLiveRegion(TextView.ACCESSIBILITY_LIVE_REGION_POLITE);
        mAdd = button(page, R.string.gpu_driver_add);
        mAdd.setOnClickListener(v -> pick());
        mRemove = button(page, R.string.gpu_driver_remove);
        mRemove.setOnClickListener(v -> change(() -> mDrivers.remove(), R.string.gpu_driver_removed));
        ScrollView scroll = new ScrollView(this);
        scroll.setFilterTouchesWhenObscured(true);   // no press counts while another app covers the page
        scroll.addView(page);
        // Android 15 and newer draw the page behind the system bars; older ones keep it clear themselves.
        scroll.setOnApplyWindowInsetsListener((view, insets) -> {
            Insets bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return WindowInsets.CONSUMED;
        });
        setContentView(scroll);
    }

    private TextView text(LinearLayout page, int size) {
        TextView view = new TextView(this);
        view.setTextSize(size);
        view.setPadding(0, 0, 0, Math.round(12 * getResources().getDisplayMetrics().density));
        page.addView(view);
        return view;
    }

    private RadioButton choice(int id) {
        RadioButton button = new RadioButton(this);
        button.setId(id);
        button.setTextSize(18);
        button.setOnClickListener(v -> change(() -> mDrivers.choose(id == ADDED), 0));
        mChoice.addView(button);
        return button;
    }

    private Button button(LinearLayout page, int label) {
        Button button = new Button(this);
        button.setText(label);
        page.addView(button);
        return button;
    }

    @Override
    protected void onResume() {
        super.onResume();
        sOpen = this;
        if (sChecking) showChecking();
        else show(null);
    }

    @Override
    protected void onDestroy() {
        if (sOpen == this) sOpen = null;
        super.onDestroy();
    }

    private void showChecking() {
        for (TextView view : new TextView[] {mBuiltIn, mAdded, mAdd, mRemove}) view.setEnabled(false);
        mStatus.setText(R.string.gpu_driver_checking);
    }

    /** Draws what is there now, with {@code said} or else what the last start with the added driver came to. */
    private void show(String said) {
        try {
            mDrivers.tidy();
            if (!gameRuns()) mDrivers.settle();
        } catch (IOException e) {
            Log.w(NakagawaHost.TAG, "GPU_DRIVER_MARK_FAILED", e);   // the next game's start does it again
        }
        boolean possible = possible(this);
        GpuDrivers.Driver added = mDrivers.added();
        mAdded.setText(added == null ? getString(R.string.gpu_driver_none)
                : getString(R.string.gpu_driver_added, added.name));
        mAdded.setEnabled(possible && added != null);
        mBuiltIn.setEnabled(true);
        mChoice.check(mDrivers.chosen() ? ADDED : BUILT_IN);
        mAdd.setEnabled(possible);
        mRemove.setEnabled(added != null);
        String failure = mDrivers.failure();
        if (said != null) {
            mStatus.setText(said);
        } else if (!possible) {
            mStatus.setText(R.string.gpu_driver_impossible);
        } else if (mDrivers.chosen() && !mDrivers.canMark()) {
            mStatus.setText(R.string.gpu_driver_no_mark);
        } else if (failure == null) {
            mStatus.setText("");
        } else {
            mStatus.setText(failure.isEmpty() ? getString(R.string.gpu_driver_stopped)
                    : getString(R.string.gpu_driver_failed, failure));
        }
    }

    /** Whether the process of TitleActivity lives; Android names an app only its own processes. */
    private boolean gameRuns() {
        var processes = getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (processes == null) return false;
        for (ActivityManager.RunningAppProcessInfo process : processes) {
            if (process.processName.endsWith(":title")) return true;
        }
        return false;
    }

    private interface Change {
        void run() throws IOException;
    }

    private void change(Change change, int done) {
        String said = done == 0 ? null : getString(done);
        try {
            change.run();
        } catch (IOException e) {
            Log.e(NakagawaHost.TAG, "GPU_DRIVER_CHANGE_FAILED", e);
            said = getString(R.string.gpu_driver_storage);
        }
        show(said);
    }

    private void pick() {
        // Any type: the apps that hand over files name a ZIP's in several ways.
        try {
            startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT)
                    .addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), PICK);
        } catch (ActivityNotFoundException e) {
            show(getString(R.string.gpu_driver_no_picker));
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        Uri file = request == PICK && result == RESULT_OK && data != null ? data.getData() : null;
        if (file == null || sChecking) return;
        sChecking = true;
        sOpen = this;
        showChecking();
        new Thread(() -> {
            String said = add(file);
            runOnUiThread(() -> {
                sChecking = false;
                if (sOpen != null) sOpen.show(said);
            });
        }, "gpu-driver").start();
    }

    private String add(Uri file) {
        try (InputStream in = getContentResolver().openInputStream(file)) {
            if (in == null) throw new FileNotFoundException();
            mDrivers.add(in);
            return getString(R.string.gpu_driver_done);
        } catch (GpuDrivers.RefusedException e) {
            Log.w(NakagawaHost.TAG, "GPU_DRIVER_REFUSED " + e.reason + ": " + e.getMessage());
            return getString(R.string.gpu_driver_refused, getString(sentence(e.reason)));
        } catch (IOException | RuntimeException e) {
            // The other app's own failures arrive as any exception.
            Log.w(NakagawaHost.TAG, "GPU_DRIVER_NOT_ADDED " + e.getClass().getSimpleName());
            return getString(R.string.gpu_driver_refused, getString(R.string.gpu_driver_storage));
        }
    }

    private static int sentence(GpuDrivers.Refusal reason) {
        switch (reason) {
            case TOO_BIG: return R.string.gpu_driver_too_big;
            case NO_DESCRIPTION: return R.string.gpu_driver_no_description;
            case NEWER_ANDROID: return R.string.gpu_driver_newer_android;
            case OTHER_PROCESSOR: return R.string.gpu_driver_other_processor;
            case BAD_LIBRARY: return R.string.gpu_driver_bad_library;
            case PAGE_SIZE: return R.string.gpu_driver_page_size;
            case NOT_A_DRIVER: return R.string.gpu_driver_not_a_driver;
            default: return R.string.gpu_driver_bad_zip;
        }
    }
}
