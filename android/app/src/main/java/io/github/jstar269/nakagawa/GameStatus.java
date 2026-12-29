// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.Presentation;
import android.content.Context;
import android.graphics.Color;
import android.hardware.display.DisplayManager;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.WindowManager;
import android.widget.TextView;

import java.util.Locale;

/** One game's read-only panel. All callbacks run on the main looper. */
final class GameStatus implements DisplayManager.DisplayListener, Runnable {
    private static final int SECOND = 1000;
    private static final float LARGE_SP = 22;  // Android's large text appearance
    private final Context host;
    private final int percent;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private DisplayManager manager;
    private Presentation panel;
    private TextView label;
    private long started, played, next, sampled, frames;
    private String shown;

    GameStatus(Context host, int percent) {
        this.host = host;
        this.percent = percent;
    }

    static boolean available(Context host) {
        DisplayManager manager = host.getSystemService(DisplayManager.class);
        return manager != null && select(manager, host.getDisplay()) != null;
    }

    private static Display select(DisplayManager manager, Display game) {
        if (game == null) return null;
        // SDK_INT_FULL itself is new in Android 16.
        boolean internalKnown = Build.VERSION.SDK_INT >= Build.VERSION_CODES.BAKLAVA
                && Build.VERSION.SDK_INT_FULL >= Build.VERSION_CODES_FULL.BAKLAVA_1;
        for (Display d : manager.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
            // Up to 36.0 reject ordinary virtual displays and unprotected wireless outputs.
            int protectedOutput = Display.FLAG_SECURE | Display.FLAG_SUPPORTS_PROTECTED_BUFFERS;
            if (usable(d, game) && (internalKnown ? d.isInternal()
                    : (d.getFlags() & protectedOutput) == protectedOutput)) return d;
        }
        // Some handhelds omit the category. Only try an active, known internal display.
        if (internalKnown) {
            for (Display d : manager.getDisplays()) {
                if (usable(d, game) && d.isInternal()) return d;
            }
        }
        return null;
    }

    private static boolean usable(Display d, Display game) {
        return d.getDisplayId() != Display.DEFAULT_DISPLAY && d.getDisplayId() != game.getDisplayId()
                && d.isValid() && d.getState() == Display.STATE_ON && (d.getFlags() & Display.FLAG_PRIVATE) == 0;
    }

    void play(boolean active) {
        if (active == (manager != null)) return;
        long now = SystemClock.uptimeMillis();
        if (active) {
            started = now;
            manager = host.getSystemService(DisplayManager.class);
            if (manager == null) return;
            manager.registerDisplayListener(this, handler);
            refresh();
        } else {
            played += now - started;
            manager.unregisterDisplayListener(this);
            manager = null;
            close();
        }
    }

    private void close() {
        handler.removeCallbacks(this);
        Presentation old = panel;
        panel = null;
        label = null;
        shown = null;
        sampled = -1;
        if (old != null) {
            if (watching) readStatus(false);
            watching = false;
            old.dismiss();
        }
    }

    @Override public void onDisplayAdded(int id) { refresh(); }
    @Override public void onDisplayRemoved(int id) { refresh(); }
    @Override public void onDisplayChanged(int id) { refresh(); }

    private int width, height, rotation;

    private void refresh() {
        if (manager == null) return;
        Display d = select(manager, host.getDisplay());
        if (d == null) {
            close();
            return;
        }
        Display.Mode mode = d.getMode();
        if (panel != null && panel.getDisplay().getDisplayId() == d.getDisplayId()
                && width == mode.getPhysicalWidth() && height == mode.getPhysicalHeight()
                && rotation == d.getRotation()) return;
        close();
        width = mode.getPhysicalWidth();
        height = mode.getPhysicalHeight();
        rotation = d.getRotation();
        try {
            Presentation p = new Presentation(host, d);
            p.getWindow().addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                    | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE | WindowManager.LayoutParams.FLAG_SECURE);
            TextView text = new TextView(p.getContext());
            text.setBackgroundColor(Color.BLACK);
            text.setTextColor(Color.WHITE);
            text.setGravity(Gravity.CENTER);
            text.setTextSize(LARGE_SP * percent / 100);
            p.setContentView(text);
            p.setOnDismissListener(dialog -> {
                if (panel == p) close();
            });
            p.show();
            panel = p;
            label = text;
            handler.postDelayed(this, Math.max(0, next - SystemClock.uptimeMillis()));
        } catch (WindowManager.InvalidDisplayException | WindowManager.BadTokenException
                | IllegalArgumentException | SecurityException e) {
            Log.w(NakagawaHost.TAG, "Android could not show game status on this screen", e);
        }
    }

    // gui.c registers this even when SDL loaded the title by path.
    private boolean watching;
    private static native String readStatus(boolean active);

    // uint32 decimal, mode, SR_WINDOW_TITLE_GAME_MAX bytes and a GUI_TOAST_HEAD_MAX heading.
    static String[] fields(String raw) {
        final int digits = 10, title = 96, heading = 47, mode = "Authentic".length();
        if (raw == null || raw.length() > digits + mode + title + heading + 3) return null;
        String[] parts = raw.split("\n", -1);
        if (parts.length != 4 || !parts[0].matches("[0-9]{1,10}") || Long.parseLong(parts[0]) > 0xffffffffL
                || !parts[1].matches("Authentic|Enhanced|Ace") || parts[2].length() > title
                || parts[3].length() > heading) return null;
        for (String part : parts) {
            for (int i = 0; i < part.length();) {
                int c = part.codePointAt(i);
                int kind = Character.getType(c);
                if (Character.isISOControl(c) || kind == Character.FORMAT || kind == Character.SURROGATE
                        || kind == Character.LINE_SEPARATOR || kind == Character.PARAGRAPH_SEPARATOR) return null;
                i += Character.charCount(c);
            }
        }
        return parts;
    }

    @Override public void run() {
        if (panel == null || !panel.isShowing() || !panel.getDisplay().isValid()
                || panel.getDisplay().getState() != Display.STATE_ON) {
            close();
            return;
        }
        long now = SystemClock.uptimeMillis();
        next = now + SECOND;
        String[] parts;
        try {
            parts = fields(readStatus(true));
            watching = true;
        } catch (UnsatisfiedLinkError e) {
            Log.w(NakagawaHost.TAG, "This game build has no second screen support");
            close();
            return;
        }
        if (parts == null) {
            Log.w(NakagawaHost.TAG, "Invalid game status");
            close();
            return;
        }
        BatteryManager battery = host.getSystemService(BatteryManager.class);
        int charge = battery == null ? -1 : battery.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY);
        long count = Long.parseLong(parts[0]);
        String fps = sampled < 0 ? "—" : Long.toString(Math.round(
                ((count - frames) & 0xffffffffL) * (double)SECOND / (now - sampled)));
        frames = count;
        sampled = now;
        long seconds = (played + now - started) / SECOND;
        String value = String.format(Locale.ROOT, "%s\n%s\n%s FPS\nBattery %s\nPlayed %d:%02d:%02d\nLast notice  %s",
                parts[2].isEmpty() ? "—" : parts[2], parts[1], fps,
                charge >= 0 && charge <= 100 ? charge + "%" : "—",
                seconds / 3600, seconds / 60 % 60, seconds % 60, parts[3].isEmpty() ? "—" : parts[3]);
        if (!value.equals(shown)) {
            label.setText(value);
            shown = value;
        }
        handler.postDelayed(this, SECOND);
    }
}
