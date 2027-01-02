// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.Activity;
import android.content.Context;
import android.os.Build;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;

/**
 * A game's start with the graphics driver the player added (#6474, docs/ANDROID_GPU_DRIVER.md). With the
 * built-in driver, which is the default, it loads nothing and changes nothing.
 */
final class GpuDriverStart {
    private static boolean sBegun;

    private GpuDriverStart() {
    }

    static GpuDrivers drivers(Context context) {
        return new GpuDrivers(new File(context.getFilesDir(), "gpu-driver"), Build.VERSION.SDK_INT,
                Os.sysconf(OsConstants._SC_PAGESIZE));
    }

    /**
     * In a game's process, after the launch's variables are set and before any library is loaded: SDL
     * and the game take the libvulkan.so that is there first. Once per process, because an activity
     * that Android starts again keeps the library its game already draws with. A run without a
     * {@code window}, which only adb can ask a debug build for, shows no pictures, so it says nothing
     * about a driver and uses the built-in one.
     */
    static void begin(Activity title, boolean window) {
        if (sBegun) return;
        sBegun = true;
        GpuDrivers drivers = drivers(title);
        GpuDrivers.Start start;
        try {
            start = drivers.begin(!window
                            || GpuDrivers.authentic(Os.getenv("SR_ACE"), Os.getenv("SR_EXPERIMENTAL_60HZ")),
                    driver -> load(title.getApplicationInfo().nativeLibraryDir, driver, drivers.trying()));
        } catch (IOException e) {
            // Without its mark on storage there is no way back, so the driver is not used.
            Log.e(NakagawaHost.TAG, "GPU_DRIVER_MARK_FAILED: the game uses the built-in driver", e);
            Toast.makeText(title, R.string.gpu_driver_toast_storage, Toast.LENGTH_LONG).show();
            return;
        }
        if (start == GpuDrivers.Start.STOPPED || start == GpuDrivers.Start.FAILED) {
            Log.w(NakagawaHost.TAG, "GPU_DRIVER_" + start + ": the game uses the built-in driver; "
                    + drivers.failure());
            Toast.makeText(title, start == GpuDrivers.Start.STOPPED ? R.string.gpu_driver_toast_stopped
                    : R.string.gpu_driver_toast_failed, Toast.LENGTH_LONG).show();
        }
    }

    private static String load(String hooks, GpuDrivers.Driver driver, File trying) {
        Log.i(NakagawaHost.TAG, "GPU_DRIVER_LOADING " + driver.library + ": " + driver.name);
        String[] answer = {""};
        long vulkan;
        try {
            System.loadLibrary("nk_gpu_driver");
            vulkan = open(hooks, driver.folder.getPath() + "/", driver.library, answer);
            if (vulkan == 0) return answer[0];
            System.loadLibrary("nk_gpu_vulkan");
        } catch (LinkageError e) {
            return String.valueOf(e.getMessage());
        }
        // From here on every Vulkan call goes through that library: a failure ends the process, and
        // the mark sends the next start to the built-in driver.
        bind(vulkan, trying.getPath());
        Log.i(NakagawaHost.TAG, "GPU_DRIVER_LOADED " + answer[0]);
        return null;
    }

    /**
     * libnk_gpu_driver.so (nk_gpu_driver.cpp): a libvulkan.so that uses the driver, with its graphics
     * device's name in answer[0], or 0 with the reason there.
     */
    private static native long open(String hooks, String folder, String library, String[] answer);

    /**
     * libnk_gpu_vulkan.so (nk_gpu_vulkan.c): sends the game's Vulkan calls to that library, and deletes
     * the mark after the first pictures.
     */
    private static native void bind(long vulkan, String mark);
}
