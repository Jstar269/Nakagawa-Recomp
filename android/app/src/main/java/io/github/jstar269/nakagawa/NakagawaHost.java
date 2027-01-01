// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.Activity;
import android.app.UiModeManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.hardware.Sensor;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.provider.DocumentsContract;
import android.system.OsConstants;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.DisplayCutout;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowInsets;
import android.window.OnBackInvokedDispatcher;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.channels.FileChannel;
import java.nio.file.FileSystemException;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * What the native code needs from Android before it starts, shared by both activities.
 *
 * <p>The native host layer (src/core/nk_platform_posix.c, Android sections) reads three
 * environment variables: NK_ANDROID_DATA_DIR, the app-private folder that holds the player's
 * data, settings, caches, logs and saves; NK_ANDROID_APP_DIR, the folder the APK's bundled files
 * (the "app" asset tree: UI fonts, bundled titles) are unpacked to, which becomes the working
 * directory; and NK_ANDROID_NATIVE_LIB_DIR, where the title runtime libraries are.
 *
 * <p>An APK built with -Pnk.toolchain also carries the on-device C toolchain (#360): its programs
 * (libnk_clang.so, libnk_ld.so, libnk_make.so, libnk_python.so) are in the native library folder,
 * and its archives in assets/toolchain/ are unpacked to toolchain/ in the files folder:
 * sysroot/, clang-resource/ (clang's -resource-dir) and python/ (Python's standard library).
 * NK_ANDROID_TOOLCHAIN_DIR names that folder, PYTHONHOME the python/ inside it and TMPDIR the
 * app's cache folder, which every program the app starts inherits. They are set only once the
 * unpack is complete; after a failed one they are absent, which means "no usable toolchain", and
 * a consumer must not guess the folder instead. The unpack (about 4,300 files) runs on a worker
 * thread (ToolchainArchive.Install), never on the UI thread: the launcher shows its progress,
 * or its failure with a way to retry, and starts the player once it is complete.
 *
 * <p>The bundled files are unpacked into the app's files folder itself: SDL_GetBasePath() is
 * "./" on Android, and SDL opens a relative path against the files folder
 * (SDL_GetAndroidInternalStoragePath), while plain fopen() resolves it against the working
 * directory. With both the same folder, the two agree.
 */
final class NakagawaHost {
    static final String TAG = "nakagawa";

    private NakagawaHost() {}

    /**
     * SDL's surface for both activities (SDLActivity.createSDLSurface). SDL asks for the
     * accelerometer on every resume (SDLSurface.handleResume); on a device with none, such as a
     * headset's panel, Android logs "sensor or listener is null" each time. With no sensor there
     * is nothing to listen to, so the request is not made; with one, SDL's own runs unchanged.
     *
     * <p>It also keeps the display cutout's insets in this window for a title's presenter
     * (#4038), which keeps the game's picture clear of them (sdl3vk_android_cutout in
     * src/rt/gpu_sdl3vk/sdl3vk.c reads {@link #sCutoutInsets}). SDL's safe area adds the system
     * gesture areas, which stay set while the bars are hidden, so it would shrink the picture on
     * a display with no cutout.
     */
    static final class Surface extends SDLSurface {
        /**
         * The cutout's safe insets in pixels, 16 bits each, left, top, right and bottom from the
         * low bits up; 0 with no cutout. One long, so the runtime's thread never reads half of
         * a change.
         */
        static volatile long sCutoutInsets;

        static final boolean sRetroid = Build.BRAND.equalsIgnoreCase("retroid")
                || Build.MANUFACTURER.equalsIgnoreCase("retroid")
                || Build.MODEL.toLowerCase(java.util.Locale.ROOT).contains("retroid");
        static volatile int sDensityDpi;

        // A display size change can leave the SDL surface the same size (#6208).
        @Override
        protected void onConfigurationChanged(Configuration config) {
            super.onConfigurationChanged(config);
            sDensityDpi = config.densityDpi;
        }

        /**
         * Without Android's default focus highlight, a gray tint over the whole view (#5342).
         * Android draws it on a view that takes the focus while touch mode is off, and leaves it
         * there when touch mode returns. This view fills the window and takes the focus back each
         * time the on-screen keyboard closes, so one press of a button or key was enough to gray
         * the player until the app closed. SDL's content shows its own focus.
         */
        Surface(Context context) {
            super(context);
            setDefaultFocusHighlightEnabled(false);
        }

        @Override
        public WindowInsets onApplyWindowInsets(View v, WindowInsets insets) {
            DisplayCutout cutout = insets.getDisplayCutout();
            sCutoutInsets = cutout == null ? 0 : packInsets(cutout.getSafeInsetLeft(),
                    cutout.getSafeInsetTop(), cutout.getSafeInsetRight(), cutout.getSafeInsetBottom());
            // SDL counts the gesture area even with the bars hidden. Keep the cutout.
            if (getContext() instanceof LauncherActivity
                    && !insets.isVisible(WindowInsets.Type.statusBars())
                    && !insets.isVisible(WindowInsets.Type.navigationBars())) {
                insets = new WindowInsets.Builder(insets)
                        .setInsets(WindowInsets.Type.systemGestures()
                                | WindowInsets.Type.mandatorySystemGestures()
                                | WindowInsets.Type.tappableElement(), android.graphics.Insets.NONE)
                        .build();
            }
            return super.onApplyWindowInsets(v, insets);
        }

        /** Four insets as {@link #sCutoutInsets} holds them, each clamped to 0..65535. */
        static long packInsets(int left, int top, int right, int bottom) {
            return field(left) | field(top) << 16 | field(right) << 32 | field(bottom) << 48;
        }

        private static long field(int value) {
            return Math.max(0, Math.min(value, 0xFFFF));
        }

        @Override
        protected void enableSensor(int sensortype, boolean enabled) {
            Sensor sensor = mSensorManager != null ? mSensorManager.getDefaultSensor(sensortype) : null;
            if (sensor == null) return;
            super.enableSensor(sensortype, enabled);
        }

        /**
         * Keys and controller buttons reach SDL only through the focused view's key listener:
         * this surface's, or SDL's text field's while the on-screen keyboard is open (#4030). SDL
         * requests the focus for the surface when it creates it, on a resume
         * (SDLSurface.handleResume) and when it hides its text field (SDLActivity's
         * COMMAND_TEXTEDIT_HIDE), never on a window focus change. From Android 7 a window that
         * loses the focus without stopping, as when a touch on a handheld's second screen moves
         * the system focus there, is never paused, so its regain is no resume either. A window
         * that gets the focus back with no view holding it gives it to the surface; a view that
         * already holds it keeps it.
         */
        @Override
        public void onWindowFocusChanged(boolean hasWindowFocus) {
            super.onWindowFocusChanged(hasWindowFocus);
            if (hasWindowFocus && getRootView().findFocus() == null) {
                Log.i(TAG, "SURFACE_FOCUS_TAKEN: the window got the focus back with no view holding it");
                requestFocus();
            }
        }
    }

    /** The smallest width from which Android calls a screen large: a tablet, or a foldable's inside. */
    private static final int LARGE_SCREEN_DP = 600;

    /** What {@link #handheldLandscape} decided for this process, or null before the first question. */
    private static Integer sHandheldLandscape;

    /**
     * The one landscape a handheld with its own buttons is held in, or SCREEN_ORIENTATION_UNSPECIFIED
     * to keep turning with the sensor (#5470). The buttons do not turn with the picture, so on such a
     * device the reversed landscape is never the right one, yet its rotation sensor can report it:
     * a Retroid Pocket Duo lying almost flat does. Four facts must agree, and any doubt keeps the
     * sensor:
     *
     * <ul>
     * <li>{@code homes}, the orientations the system's own home screens declare. Each must be a
     * landscape and one must be fixed, which is then the answer, so the player is the same way up
     * as the home screen. Rules out phones, tablets and foldables, whose home screen turns or is
     * upright, with or without a controller.
     * <li>{@code gamepad}, a gamepad with a stick at the start. Rules out a screen with a landscape
     * home and no buttons, such as a headset's panel. It decides nothing alone: a clip-on or
     * Bluetooth pad is one too, and Android calls the Retroid's own pad external.
     * <li>{@code telephony}. Rules out any phone whose maker fixed its home screen to landscape.
     * <li>{@code smallestWidthDp}, the main screen's shorter side. Rules out, from Android's own
     * large-screen line on, a tablet whose maker did the same, with a controller connected at the
     * start: everything else about it reads as a handheld.
     * </ul>
     */
    static int handheldLandscape(int[] homes, boolean gamepad, boolean telephony, int smallestWidthDp) {
        int fixed = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
        if (!gamepad || telephony || smallestWidthDp >= LARGE_SCREEN_DP) return fixed;
        for (int home : homes) {
            switch (home) {
                case ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE:
                case ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE:
                    // Two home screens fixed to opposite landscapes say nothing.
                    if (fixed != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED && fixed != home) {
                        return ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
                    }
                    fixed = home;
                    break;
                case ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE:
                case ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE:
                    break;
                default:
                    return ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
            }
        }
        return fixed;
    }

    /**
     * This device's {@link #handheldLandscape(int[], boolean, boolean, int)}. Decided once in each
     * process, so a controller connected or removed later never turns the screen.
     */
    static synchronized int deviceLandscape(Context context) {
        if (sHandheldLandscape == null) {
            PackageManager packages = context.getPackageManager();
            sHandheldLandscape = handheldLandscape(systemHomes(packages), hasGamepad(),
                    packages.hasSystemFeature(PackageManager.FEATURE_TELEPHONY),
                    Resources.getSystem().getConfiguration().smallestScreenWidthDp);
            Log.i(TAG, "HANDHELD_LANDSCAPE " + sHandheldLandscape);
        }
        return sHandheldLandscape;
    }

    /**
     * Asks for the handheld's own landscape and returns true, or returns false where the activity
     * follows the user's rotation setting, including portrait. Each activity calls it before SDL
     * starts and again in place of SDL's own request, which would let the sensor turn the window.
     */
    static boolean holdHandheldLandscape(Activity activity) {
        int landscape = deviceLandscape(activity);
        if (landscape == ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED) return false;
        activity.setRequestedOrientation(landscape);
        return true;
    }

    /**
     * What the home screens that came with the system declare. The manifest's queries element lets
     * the app see them. A negative priority is Android's stand-in shown while the device starts.
     */
    private static int[] systemHomes(PackageManager packages) {
        List<Integer> homes = new ArrayList<>();
        Intent home = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_HOME);
        for (ResolveInfo found : packages.queryIntentActivities(home, PackageManager.MATCH_SYSTEM_ONLY)) {
            if (found.priority >= 0) homes.add(found.activityInfo.screenOrientation);
        }
        return homes.stream().mapToInt(Integer::intValue).toArray();
    }

    private static boolean hasGamepad() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice device = InputDevice.getDevice(id);
            if (device != null && device.supportsSource(InputDevice.SOURCE_GAMEPAD)
                    && device.supportsSource(InputDevice.SOURCE_JOYSTICK)) return true;
        }
        return false;
    }

    /**
     * Gives the system's Back to SDL on Android 16 and newer (#3220). An app that targets API 36
     * or higher gets predictive back there: Android dispatches no KEYCODE_BACK and calls no
     * onBackPressed, and with no callback registered it finishes the activity itself. SDL 3.4
     * registers none, so Back ended a running title unsaved and never reached the launcher's UI.
     * This callback sends SDL the key Android 15 and older still dispatch, so the player and the
     * runtime see SDLK_AC_BACK on every version. On Android 13 to 15 the app does not opt in to
     * predictive back (no android:enableOnBackInvokedCallback), so the key arrives as before and
     * no callback is registered. Call after SDL's onCreate has loaded its library.
     */
    static void sendBackToSdl(Activity activity) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.BAKLAVA) return;
        activity.getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT, () -> {
                    SDLActivity.onNativeKeyDown(KeyEvent.KEYCODE_BACK);
                    SDLActivity.onNativeKeyUp(KeyEvent.KEYCODE_BACK);
                });
    }

    /** The start of an address or a path: a word with a colon inside it, a slash or an escape. */
    private static final Pattern ADDRESS = Pattern.compile("\\S*(?::\\S|[/\\\\%])");

    /**
     * Why something failed, for the log (#4872): the exception's kind and its message, cut before
     * the first address or path. A document provider's message can name the picked document, whose
     * address and folders can hold a person's name. A FileSystemException's message starts with its
     * path, so its reason is taken alone.
     */
    static String reason(Throwable failure) {
        String kind = failure.getClass().getSimpleName();
        String message = failure instanceof FileSystemException
                ? ((FileSystemException) failure).getReason() : failure.getMessage();
        if (message == null) return kind;
        Matcher address = ADDRESS.matcher(message);
        return kind + ": " + (address.find()
            ? message.substring(0, address.start()) + "(address left out)" : message);
    }

    /** Vulkan 1.1.0 as android.hardware.vulkan.version gives it (AndroidManifest.xml). */
    private static final int VULKAN_1_1 = 0x401000;

    /**
     * NK_ANDROID_VULKAN_1_1 for the player (#4872): "1" when Android lists Vulkan 1.1 or newer, "0"
     * when it does not, "" when it gives no answer, which the player says nothing about.
     */
    static String vulkanAnswer(Context context) {
        try {
            return context.getPackageManager().hasSystemFeature(
                PackageManager.FEATURE_VULKAN_HARDWARE_VERSION, VULKAN_1_1) ? "1" : "0";
        } catch (RuntimeException e) {
            Log.w(TAG, "VULKAN_VERSION_UNKNOWN", e);
            return "";
        }
    }

    /** The user data folder. Every host names it Nakagawa, with the same layout inside. */
    static File dataDir(Context context) {
        return new File(context.getFilesDir(), "Nakagawa");
    }

    static File appDir(Context context) {
        return context.getFilesDir();
    }

    private static volatile Context sContext;

    static void keepGameFolder(Uri tree) {
        sContext.getContentResolver().takePersistableUriPermission(tree, Intent.FLAG_GRANT_READ_URI_PERMISSION);
    }

    // Both processes open a fresh descriptor. Only the picker worker supplies an address.
    static int openDisc(String key, String picked, long expected) {
        try {
            var discs = sContext.getSharedPreferences("discs", Context.MODE_PRIVATE);
            String address = picked != null ? picked : discs.getString(key, null);
            if (address == null) return -2;
            Uri uri = Uri.parse(address);
            if ("com.android.externalstorage.documents".equals(uri.getAuthority())) {
                String volume = DocumentsContract.getDocumentId(uri).split(":", 2)[0];
                if (!"primary".equalsIgnoreCase(volume) && !"home".equalsIgnoreCase(volume)) {
                    boolean mounted = false;
                    for (StorageVolume v : sContext.getSystemService(StorageManager.class).getStorageVolumes()) {
                        if (volume.equalsIgnoreCase(v.getUuid())) {
                            mounted = Environment.MEDIA_MOUNTED.equals(v.getState())
                                    || Environment.MEDIA_MOUNTED_READ_ONLY.equals(v.getState());
                        }
                    }
                    if (!mounted) return -4;
                }
            }
            var resolver = sContext.getContentResolver();
            try (ParcelFileDescriptor file = resolver.openFileDescriptor(uri, "r")) {
                if (file == null) return -1;
                var fd = file.getFileDescriptor();
                long size = Os.lseek(fd, 0, OsConstants.SEEK_END);
                if (size <= 0 || size > (2L << 30) || file.getStatSize() != size
                        || (expected >= 0 && expected != size)
                        || Os.lseek(fd, 0, OsConstants.SEEK_SET) != 0) return -1;
                if (picked != null) {
                    if (Os.pread(fd, new byte[1], 0, 1, size - 1) != 1) return -1;
                    // A tree grant covers all its children. Never request a grant per game.
                    if (!DocumentsContract.isTreeUri(uri))
                        resolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
                    if (!address.equals(discs.getString(key, null)) &&
                            !discs.edit().putString(key, address).commit()) return -1;
                }
                return file.detachFd();
            }
        } catch (SecurityException denied) {
            return -3;
        } catch (java.io.FileNotFoundException missing) {
            return -2;
        } catch (IOException | ErrnoException | RuntimeException unavailable) {
            return -1;
        }
    }

    /** Every variable set here, for {@link #nativeEnvironment}. */
    private static final java.util.LinkedHashMap<String, String> sEnvironment =
        new java.util.LinkedHashMap<>();

    static synchronized void setenv(String name, String value) {
        sEnvironment.put(name, value);
        try {
            Os.setenv(name, value, true);
        } catch (ErrnoException e) {
            Log.e(TAG, "setenv " + name + " failed", e);
        }
    }

    /**
     * The variables set through {@link #setenv}, as KEY=VALUE, read by the native libraries when
     * they load (JNI_OnLoad in src/core/nk_platform_posix.c). Os.setenv changes the environment
     * of the libc the app process runs on; native code that runs on another one, as an arm64
     * library does under a device's ARM translation layer, does not see it, so the native side
     * also takes the values from here.
     */
    static synchronized String[] nativeEnvironment() {
        String[] out = new String[sEnvironment.size()];
        int i = 0;
        for (java.util.Map.Entry<String, String> e : sEnvironment.entrySet()) {
            out[i++] = e.getKey() + "=" + e.getValue();
        }
        return out;
    }

    /**
     * What nk_platform_device_form() is told (#5109): "tv" on a TV, by the mode it runs in or, for a
     * box that doesn't report the mode, by its TV home screen. "handheld" where the player is held in
     * the device's one landscape ({@link #handheldLandscape}) or a touch screen comes with a pad the
     * system calls built in. Else "touch": a pad that is only connected doesn't make a handheld.
     */
    static String deviceForm(int uiMode, boolean leanback, boolean oneLandscape, boolean touchscreen) {
        if (uiMode == Configuration.UI_MODE_TYPE_TELEVISION || leanback) return "tv";
        if (oneLandscape) return "handheld";
        if (!touchscreen) return "touch";
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice device = InputDevice.getDevice(id);
            if (device == null || device.isVirtual() || device.isExternal()) continue;
            if (!device.supportsSource(InputDevice.SOURCE_GAMEPAD)) continue;
            if (!device.supportsSource(InputDevice.SOURCE_JOYSTICK)
                    && !device.supportsSource(InputDevice.SOURCE_DPAD)) continue;
            for (boolean present : device.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B,
                    KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y)) {
                if (present) return "handheld";
            }
        }
        return "touch";
    }

    /**
     * Sets the environment and unpacks the bundled app files when this APK version has not yet.
     * The toolchain is not unpacked here, on the UI thread: the launcher starts that
     * ({@link #startToolchain}) and its variables are set once it is complete.
     */
    static void prepare(Context context) {
        sContext = context.getApplicationContext();
        File data = dataDir(context);
        File app = appDir(context);
        if (!data.isDirectory()) {
            try {
                Files.createDirectories(data.toPath());
            } catch (IOException | RuntimeException e) {
                // The app's own folder, never a document's address.
                Log.e(TAG, "DATA_FOLDER_NOT_CREATED " + data, e);
            }
        }
        setenv("NK_ANDROID_DATA_DIR", data.getAbsolutePath());
        setenv("NK_ANDROID_APP_DIR", app.getAbsolutePath());
        setenv("NK_ANDROID_NATIVE_LIB_DIR", context.getApplicationInfo().nativeLibraryDir);
        UiModeManager modes = context.getSystemService(UiModeManager.class);
        setenv("NK_ANDROID_DEVICE_FORM", deviceForm(
                modes == null ? Configuration.UI_MODE_TYPE_UNDEFINED : modes.getCurrentModeType(),
                context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_LEANBACK),
                deviceLandscape(context) != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED,
                context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_TOUCHSCREEN)));
        String apk = apkStamp(context);
        String stamp = apk != null ? apk : "unknown";
        File stampFile = new File(app, ".unpacked");
        boolean bundlesToolchain;
        // The main and :title processes both get here: the lock keeps a second one from deleting
        // or unpacking while the first does, and it then finds the first one's stamp.
        try (RandomAccessFile lockFile = new RandomAccessFile(new File(app, ".unpack.lock"), "rw");
             FileChannel channel = lockFile.getChannel()) {
            channel.lock();  // released when the channel closes
            bundlesToolchain = hasAssets(context.getAssets(), "toolchain");
            // Before the bundled files are copied: a failed copy must not also hide the
            // toolchain's own unpack and its panel.
            synchronized (NakagawaHost.class) {
                sBundlesToolchain = bundlesToolchain;
            }
            if (!stamp.equals(ToolchainArchive.readText(stampFile))) {
                // The old stamp first, so that a copy that ends part way leaves none: the APK the
                // old one names can come up again after a start that could not read the version.
                ToolchainArchive.deleteTree(stampFile);
                // Replace only what the APK bundles (assets/, demos/, titles/), never the user's
                // data. A demos/ or titles/ an earlier APK unpacked and this one does not carry
                // goes first, so the launcher does not list a demo this APK does not ship.
                String[] bundled = context.getAssets().list("app");
                for (String gone : ToolchainArchive.removeUnbundled(app, bundled)) {
                    Log.i(TAG, "BUNDLED_FOLDER_REMOVED " + gone);
                }
                if (bundled != null) {
                    for (String child : bundled) {
                        ToolchainArchive.deleteTree(new File(app, child));
                        copyAssetTree(context.getAssets(), "app/" + child, new File(app, child));
                    }
                }
                // A toolchain this APK no longer carries goes, its stamp first; one it carries
                // has its own stamp and is replaced by the launcher's unpack.
                if (!bundlesToolchain) {
                    ToolchainArchive.deleteTree(new File(app, TOOLCHAIN_STAMP));
                    ToolchainArchive.deleteTree(new File(app, "toolchain"));
                }
                // Written last, after every file is synced (copyAssetTree): without it, the next
                // start deletes and copies the bundled files again.
                ToolchainArchive.writeText(stampFile, stamp);
                Log.i(TAG, "BUNDLED_FILES_UNPACKED dir=" + app + " stamp=" + stamp);
            }
        } catch (IOException e) {
            // The stamp is not written, so the next start copies them again; until then the
            // launcher shows this failure (bundledFilesError) rather than only logging it.
            Log.e(TAG, "BUNDLED_FILES_UNPACK_FAILED dir=" + app, e);
            synchronized (NakagawaHost.class) {
                sBundledFilesError = e.getMessage() != null ? e.getMessage() : e.toString();
            }
            return;
        }
        synchronized (NakagawaHost.class) {
            sBundledFilesError = null;
        }
        // Only after a complete unpack, by an earlier start with the same stamp; otherwise the
        // variables stay unset, so nothing is pointed at a partial toolchain/.
        if (bundlesToolchain && toolchain(context).isComplete()) setToolchainEnvironment(context);
    }

    /** The APK's version and install time, or null when they cannot be read. */
    private static String apkStamp(Context context) {
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            return info.getLongVersionCode() + "-" + info.lastUpdateTime;
        } catch (Exception e) {
            Log.e(TAG, "APP_VERSION_UNREADABLE: the toolchain unpack cannot decide and leaves the files as they are", e);
            return null;
        }
    }

    /** assets/toolchain/'s archives and the folder under toolchain/ each is unpacked to. */
    private static final String[][] TOOLCHAIN_ARCHIVES = {
        {"sysroot.tar", "sysroot"},
        {"clang-resource.tar", "clang-resource"},
        {"python-stdlib.tar", "python"},
    };
    /** In the files folder: the toolchain unpack's stamp, written last, and its lock. */
    private static final String TOOLCHAIN_STAMP = ".toolchain-unpacked";
    private static final String TOOLCHAIN_LOCK = ".toolchain.lock";

    /** Whether this APK bundles a toolchain, as the last {@link #prepare} found. */
    private static boolean sBundlesToolchain;
    /** Why the last {@link #prepare} could not unpack the bundled files, or null when it did. */
    private static String sBundledFilesError;

    /**
     * Why the bundled files (UI fonts, bundled titles) could not be unpacked by the last
     * {@link #prepare}, or null when they were. Some of them may then be missing until a later
     * start unpacks them again.
     */
    static synchronized String bundledFilesError() {
        return sBundledFilesError;
    }
    /** This process's toolchain unpack: one, so an activity created again finds its run. */
    private static ToolchainArchive.Install sToolchain;
    private static ExecutorService sToolchainExecutor;

    private static synchronized ToolchainArchive.Install toolchain(Context context) {
        if (sToolchain == null) {
            AssetManager assets = context.getApplicationContext().getAssets();
            File app = appDir(context);
            sToolchain = new ToolchainArchive.Install(
                name -> new BufferedInputStream(assets.open("toolchain/" + name), 1 << 16),
                TOOLCHAIN_ARCHIVES, new File(app, "toolchain"), new File(app, TOOLCHAIN_STAMP),
                new File(app, TOOLCHAIN_LOCK), apkStamp(context));
        }
        return sToolchain;
    }

    /**
     * Starts the toolchain unpack on a worker thread when this APK bundles a toolchain that is not
     * unpacked yet. Returns that unpack, for the caller to show and to wait on before anything
     * uses the toolchain, or null when there is nothing to wait for (none bundled, complete, or
     * skipped in this process). A run already going on, or one that failed, is returned as it is:
     * {@link #retryToolchain} starts a failed one again, {@link #skipToolchain} gives up on it.
     * Only the launcher calls it; a title's runtime does not use the toolchain.
     */
    static synchronized ToolchainArchive.Install startToolchain(Context context) {
        if (!sBundlesToolchain) return null;
        ToolchainArchive.Install install = toolchain(context);
        ToolchainArchive.Status.State state = install.status().state;
        if (state == ToolchainArchive.Status.State.SKIPPED) return null;
        if (state == ToolchainArchive.Status.State.IDLE) {
            if (install.isComplete()) return null;
            install.start(toolchainExecutor(install));
        }
        return install;
    }

    /** Starts a failed toolchain unpack again; returns whether it started. */
    static synchronized boolean retryToolchain(ToolchainArchive.Install install) {
        return install.start(toolchainExecutor(install));
    }

    /**
     * Goes on without the toolchain after a failed unpack: the player starts with
     * NK_ANDROID_TOOLCHAIN_DIR, PYTHONHOME and TMPDIR unset, so building on the device is
     * unavailable, and the next start unpacks again. Returns whether the unpack had failed.
     */
    static boolean skipToolchain(ToolchainArchive.Install install) {
        boolean skipped = install.skip();
        if (skipped) {
            Log.w(TAG, "TOOLCHAIN_UNPACK_SKIPPED: the player starts without the build tools; building on the"
                + " device is unavailable until a later start unpacks them");
        }
        return skipped;
    }

    /** One worker thread, which logs each run's outcome. */
    private static Executor toolchainExecutor(ToolchainArchive.Install install) {
        if (sToolchainExecutor == null) {
            sToolchainExecutor = Executors.newSingleThreadExecutor(task -> new Thread(task, "nk-toolchain-unpack"));
        }
        ExecutorService executor = sToolchainExecutor;
        return task -> executor.execute(() -> {
            Log.i(TAG, "TOOLCHAIN_UNPACK_STARTED");
            task.run();
            ToolchainArchive.Status status = install.status();
            if (status.state == ToolchainArchive.Status.State.DONE) {
                Log.i(TAG, "TOOLCHAIN_UNPACKED files=" + status.done);
            } else {
                Log.e(TAG, "TOOLCHAIN_UNPACK_FAILED " + status);
            }
        });
    }

    /** Only once the unpack is complete: by an earlier start (prepare) or by this one's run. */
    static void setToolchainEnvironment(Context context) {
        File toolchain = new File(appDir(context), "toolchain");
        setenv("NK_ANDROID_TOOLCHAIN_DIR", toolchain.getAbsolutePath());
        setenv("PYTHONHOME", new File(toolchain, "python").getAbsolutePath());
        // clang and Python write temporary files; an app may write only its own folders.
        setenv("TMPDIR", context.getCacheDir().getAbsolutePath());
    }

    /** Whether the APK has assets under {@code path}; a failed listing is a failure, not "no". */
    private static boolean hasAssets(AssetManager assets, String path) throws IOException {
        String[] children = assets.list(path);
        return children != null && children.length > 0;
    }

    private static void copyAssetTree(AssetManager assets, String path, File target) throws IOException {
        String[] children = assets.list(path);
        if (children == null || children.length == 0) {
            File parent = target.getParentFile();
            if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                throw new IOException("cannot create " + parent);
            }
            try (InputStream in = assets.open(path); FileOutputStream out = new FileOutputStream(target)) {
                byte[] buffer = new byte[1 << 16];
                int n;
                while ((n = in.read(buffer)) > 0) out.write(buffer, 0, n);
                out.getFD().sync();  // on storage before the stamp says it is there
            }
            return;
        }
        if (!target.isDirectory() && !target.mkdirs()) throw new IOException("cannot create " + target);
        for (String child : children) copyAssetTree(assets, path + "/" + child, new File(target, child));
    }
}
