// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.graphics.Rect;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.os.FileObserver;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.RemoteException;
import android.util.Log;
import android.view.MotionEvent;
import android.view.WindowInsets;
import android.view.WindowInsetsController;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.function.BooleanSupplier;

import io.github.jstar269.nakagawa.LauncherActivity.StickLock;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

/**
 * One title's runtime, in the ":title" process. SDL calls nk_android_title_main() in the title's
 * library (android/app/src/main/cpp/nk_android_title.c), which runs the runtime's main() with the
 * launcher's arguments and ends the process when the run ends, as a desktop child process ends.
 *
 * <p>Extras: library (a bare name such as nk_title_showcase-scene-v1 or a path in the native
 * library folder for a title the APK ships; the absolute path of a title the player built, in the
 * app's files folder), args (String[]), env (String[] of KEY=VALUE), cwd, log. TitleLibrary decides
 * which libraries may load; any other refuses the launch with exit status {@link #EXIT_REFUSED}.
 * A title that does not start records {@link #EXIT_NOT_STARTED}, so the launcher never waits
 * for a run that did not begin. Only the variables the launcher sets are taken from env, its
 * status and boot-event files only in the app's cache folder (TitleLibrary.launchVariable), and
 * log only when it is that boot-event file. args other than the launcher's argument list
 * (TitleLibrary.launchArguments) refuse the launch as a library does.
 */
public class TitleActivity extends SDLActivity {
    static final String EXTRA_LIBRARY = "library";
    static final String EXTRA_ARGS = "args";
    static final String EXTRA_ENV = "env";
    static final String EXTRA_CWD = "cwd";
    static final String EXTRA_LOG = "log";
    /** The exit status of a refused library: what a POSIX shell gives a command it cannot run. */
    static final int EXIT_REFUSED = 126;
    /**
     * The exit status of a title that did not start: its library could not be loaded or has no
     * nk_android_title_main, it was stopped before its process existed, or its process ID could
     * not be recorded. What a POSIX shell gives a command it cannot find.
     */
    static final int EXIT_NOT_STARTED = 127;

    /** The shared stick's lock, held until this process ends, even if Android destroys the activity. */
    private static ParcelFileDescriptor sStickLock;

    /** The launcher's exit file for this launch, from the env extra, or null. */
    private String mExitFile;
    private FileObserver mStartupObserver;
    private BooleanSupplier mStartupStopPending;
    private String mLibraryName = "";
    private String mLibraryPath = "";
    private String[] mArgs = new String[0];

    /**
     * The same activity on a handheld held one way up (#6103). Android turns the screen to the
     * orientation of an activity's manifest entry before the activity's process exists, so
     * holdHandheldLandscape in onCreate comes too late: another direction could show first. These
     * two entries name the one landscape itself.
     */
    public static final class Landscape extends TitleActivity {
    }

    /** {@link Landscape} for a screen mounted the other way. */
    public static final class ReverseLandscape extends TitleActivity {
    }

    /**
     * The entry the launcher starts, for its own NakagawaHost.deviceLandscape. A running title
     * covers the launcher in their one task, so no other entry starts beside it.
     */
    static Class<? extends TitleActivity> entry(int landscape) {
        switch (landscape) {
            case ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE:
                return Landscape.class;
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE:
                return ReverseLandscape.class;
            default:
                return TitleActivity.class;   // follows the user's rotation setting
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        NakagawaHost.holdHandheldLandscape(this);
        NakagawaHost.prepare(this);
        String library = getIntent().getStringExtra(EXTRA_LIBRARY);
        String[] args = getIntent().getStringArrayExtra(EXTRA_ARGS);
        String[] env = getIntent().getStringArrayExtra(EXTRA_ENV);
        String cwd = getIntent().getStringExtra(EXTRA_CWD);
        String log = getIntent().getStringExtra(EXTRA_LOG);
        String pidFile = null;
        if (args != null) mArgs = args;
        // A debug build lets adb start this activity (src/debug/AndroidManifest.xml), so only
        // the launcher's own variables and files are taken (#5129).
        String cache = new File(NakagawaHost.dataDir(this), "cache").getPath();
        if (env != null) {
            for (int i = 0; i < env.length; i++) {
                String entry = env[i];
                int eq = entry == null ? -1 : entry.indexOf('=');
                if (eq <= 0) {
                    Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY skipped env entry " + i
                            + ": no name before '='");
                    continue;
                }
                String name = entry.substring(0, eq);
                String value = entry.substring(eq + 1);
                if (!TitleLibrary.launchVariable(name, value, cache)) {
                    Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY ignored " + name
                            + ": not a variable or file the launcher sets");
                    continue;
                }
                if (name.equals("NK_ANDROID_EXIT_FILE")) mExitFile = value;
                if (name.equals("NK_ANDROID_PID_FILE")) pidFile = value;
                NakagawaHost.setenv(name, value);
            }
        }
        // Before any game code is loaded: the launcher may have stopped this title already.
        if (pidFile != null) {
            TitleLibrary.StartFailure reason = TitleLibrary.recordStart(pidFile, Process.myPid(),
                    e -> Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY could not write its process ID", e));
            if (reason != null) {
                Log.w(NakagawaHost.TAG, "TITLE_ACTIVITY not started: " + reason);
                endProcess(EXIT_NOT_STARTED, reason);
                return;
            }
        }
        // On the shared Memory Stick no game code runs without the stick's lock (#3919).
        if (StickLock.KEY.equals(getIntent().getAction()) && sStickLock == null
                && !takeStickLock(getIntent())) {
            Log.e(NakagawaHost.TAG, "STICK_HANDOFF_FAILED: the launcher did not give this title the"
                    + " shared Memory Stick's lock, so it does not start");
            endProcess(EXIT_NOT_STARTED, TitleLibrary.StartFailure.STICK);   // does not return
            return;
        }
        if (log != null && TitleLibrary.bootEventsFile(log, cache) == null) {
            Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY ignored log " + log
                    + ": not the launcher's boot-event file");
            log = null;
        }
        if (library != null) {
            TitleLibrary.Choice choice = TitleLibrary.resolve(
                    library, getApplicationInfo().nativeLibraryDir, getFilesDir().getPath(),
                    e -> Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY could not read library " + library, e));
            if (choice == null) {
                Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY refused library " + library
                        + ": not a library the APK ships nor one built in the app's files folder");
                endProcess(EXIT_REFUSED, null);   // does not return
                return;
            }
            mLibraryName = choice.bundledName;
            mLibraryPath = choice.path;
        }
        // The runtime reads its image and writes a trace by the names in args (src/rt/driver.c).
        if (!TitleLibrary.launchArguments(mArgs, getFilesDir().getPath())) {
            Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY refused args: not the launcher's argument list,"
                    + " --image <image in the app's files folder> <base> <entry> none none --gui|--sched");
            endProcess(EXIT_REFUSED, null);   // does not return
            return;
        }
        // The working directory stays the app's files folder, where SDL also resolves relative
        // paths (NakagawaHost). A desktop child starts in its package folder; the runtime
        // reads nothing relative to it that the arguments and environment do not name.
        if (cwd != null) Log.i(NakagawaHost.TAG, "TITLE_ACTIVITY package folder " + cwd);
        if (log != null) NakagawaHost.setenv("NK_ANDROID_LOG_FILE", log);
        Log.i(NakagawaHost.TAG, "TITLE_ACTIVITY library=" + mLibraryPath + " args=" + mArgs.length);
        super.onCreate(savedInstanceState);
        if (mBrokenLibraries) {
            // SDL could not load a library (its message is in the log above it) and shows its own
            // dialog, which would leave this process alive with no status for the launcher.
            Log.e(NakagawaHost.TAG, "TITLE_LIBRARY_LOAD_FAILED library=" + mLibraryPath
                    + ": the runtime did not start");
            endProcess(EXIT_NOT_STARTED, TitleLibrary.StartFailure.LIBRARY);
            return;
        }
        // Edge to edge (#4001): the runtime makes the game window fullscreen, which SDL turns
        // into immersive mode with both system bars hidden, and the window may also lie in a
        // display cutout, so no strip of the display is kept back. SDL asks Android for every
        // edge of the cutout as it applies the fullscreen style, on every supported version.
        hideSystemBars(this);
        // Back pauses the game (the runtime takes SDLK_AC_BACK as Esc); it never ends the run.
        NakagawaHost.sendBackToSdl(this);
        // watchStartup() is not called: a run that really stopped ends its process, which brings the
        // launcher back, and Quit from the raised launcher leaves the old game's activity in the way.
    }

    /**
     * Hides both system bars before the window's first picture (#6263). SDL's onCreate asks for a
     * window with bars, and the runtime makes its window fullscreen only once it runs: until then
     * Android showed its clock on a strip in the system's own color. Call after SDL's onCreate;
     * its fullscreen style then finds the bars hidden and keeps them so.
     */
    private static void hideSystemBars(Activity activity) {
        activity.getWindow().setDecorFitsSystemWindows(false);
        WindowInsetsController bars = activity.getWindow().getDecorView().getWindowInsetsController();
        if (bars == null) return;
        bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        bars.hide(WindowInsets.Type.systemBars());
    }

    /** Asks the launcher for the shared stick's locked descriptor (LauncherActivity.StickLock). */
    private static boolean takeStickLock(Intent intent) {
        Bundle extras = intent.getExtras();
        IBinder launcher = extras == null ? null : extras.getBinder(StickLock.KEY);
        if (launcher == null) return false;
        Parcel request = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            if (!launcher.transact(StickLock.TAKE, request, reply, 0)) return false;
            sStickLock = reply.readFileDescriptor();
            return sStickLock != null;
        } catch (RemoteException | RuntimeException e) {
            Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY got no answer for the Memory Stick's lock", e);
            return false;
        } finally {
            reply.recycle();
            request.recycle();
        }
    }

    /* Android pauses the launcher's SDL loop behind this activity. Bring that same
       launcher forward once so it can read the event and offer Quit to library.
       The title stays alive until the player quits it. */
    private void watchStartup(File log) {
        File cache = new File(NakagawaHost.dataDir(this), "cache");
        if (TitleLibrary.bootEventsFile(log.getPath(), cache.getPath()) == null) return;
        mStartupObserver = new FileObserver(cache, FileObserver.MODIFY) {
            final TitleLibrary.Startup startup = new TitleLibrary.Startup();
            long offset;

            private boolean readEvents() {
                try (FileInputStream file = new FileInputStream(log)) {
                    file.getChannel().position(offset);
                    BufferedInputStream input = new BufferedInputStream(file);
                    long end = file.getChannel().size();
                    while (!startup.frame && offset < end) {
                        int c = input.read();
                        if (c < 0) return false;
                        startup.accept(c);
                        offset++;
                    }
                    return offset <= end;
                } catch (IOException e) {
                    Log.w(NakagawaHost.TAG, "Could not read the game's startup events", e);
                    return false;
                }
            }

            @Override
            public void onEvent(int event, String path) {
                if (!log.getName().equals(path) || startup.frame || startup.stop || !readEvents()) return;
                if (startup.frame || startup.stop) stopWatching();
                if (startup.stop && !startup.frame) {
                    runOnUiThread(() -> {
                        // A second write can precede either this callback or focus, even
                        // when Android has not yet delivered its MODIFY notification.
                        mStartupStopPending = () -> readEvents() && !startup.frame;
                        if (hasWindowFocus()) showStartupStop();
                    });
                }
            }
        };
        mStartupObserver.startWatching();
    }

    /* A stop can arrive before Android first gives the title focus. */
    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused && mStartupStopPending != null) showStartupStop();
    }

    private void showStartupStop() {
        BooleanSupplier pending = mStartupStopPending;
        mStartupStopPending = null;
        if (!isFinishing() && !isDestroyed() && pending.getAsBoolean()) {
            startActivity(new Intent(this, LauncherActivity.class)
                    .addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT));
        }
    }

    @Override
    protected void onDestroy() {
        if (mStartupObserver != null) mStartupObserver.stopWatching();
        super.onDestroy();
    }

    /**
     * On SDL's thread. nk_android_title_main ends the process itself when the run ends
     * (nk_android_title.c), so SDL's main returns here only when it never ran: SDL could not
     * dlopen() the library, or the library has no nk_android_title_main. SDL does not say which,
     * so a package's library is loaded once more here, which gives the loader's own error.
     */
    @Override
    protected void main() {
        super.main();
        TitleLibrary.StartFailure reason = TitleLibrary.StartFailure.ENTRY;
        if (mLibraryName.isEmpty()) {
            try {
                System.load(mLibraryPath);
            } catch (UnsatisfiedLinkError | SecurityException e) {
                Log.e(NakagawaHost.TAG, "TITLE_LIBRARY_LOAD_FAILED library=" + mLibraryPath, e);
                reason = TitleLibrary.StartFailure.LIBRARY;
            }
        }
        Log.e(NakagawaHost.TAG, "TITLE_MAIN_NOT_RUN library=" + mLibraryPath
                + ": nk_android_title_main did not run, so the runtime did not start");
        endProcess(EXIT_NOT_STARTED, reason);
    }

    /**
     * Ends this process with {@code status}, as a desktop child ends when its program cannot run:
     * the status goes to NK_ANDROID_EXIT_FILE, which the launcher reads
     * (nk_platform_is_process_running in src/core/nk_platform_posix.c). The activity is finished
     * first: Android starts an activity on screen again when its process ends without that, and it
     * would only refuse again, without end, over the launcher and its message (#5484).
     */
    private void endProcess(int status, TitleLibrary.StartFailure reason) {
        if (mExitFile != null && !TitleLibrary.writeStatus(mExitFile, status, reason,
                e -> Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY could not write " + mExitFile, e))) {
            Log.e(NakagawaHost.TAG, "TITLE_ACTIVITY could not record the exit status " + status
                    + " in " + mExitFile);
        }
        finish();
        Process.killProcess(Process.myPid());
        System.exit(status);
    }

    /** SDL asks for fullUser on a resizable window that allows both orientations (#5862). */
    static final String TITLE_ORIENTATIONS = "LandscapeLeft LandscapeRight Portrait PortraitUpsideDown";

    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        if (NakagawaHost.holdHandheldLandscape(this)) return;
        super.setOrientationBis(w, h, resizable, TITLE_ORIENTATIONS);
    }

    private boolean mResumed, mPlaying, mFocusHeld;
    private int[] mEdges = new int[0];
    private final AudioFocusRequest mFocus = new AudioFocusRequest.Builder(
            AudioManager.AUDIOFOCUS_GAIN_TRANSIENT).build();

    /** Called by the title's SDL thread when play or the touch layout changes. */
    public void setPlayState(boolean playing, int[] edges) {
        runOnUiThread(() -> {
            mPlaying = playing;
            mEdges = edges;
            applyPlayState();
        });
    }

    private void applyPlayState() {
        boolean active = mResumed && mPlaying;
        if (active != mFocusHeld) {
            AudioManager audio = getSystemService(AudioManager.class);
            if (!active) {
                audio.abandonAudioFocusRequest(mFocus);
                mFocusHeld = false;
            } else {
                mFocusHeld = audio.requestAudioFocus(mFocus) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
                if (!mFocusHeld) Log.w(NakagawaHost.TAG, "Android denied audio focus");
            }
        }
        ArrayList<Rect> rects = new ArrayList<>();
        if (active) {
            for (int i = 0; i < mEdges.length; i += 4) {
                rects.add(new Rect(mEdges[i], mEdges[i + 1], mEdges[i + 2], mEdges[i + 3]));
            }
        }
        if (mSurface != null) mSurface.setSystemGestureExclusionRects(rects);
    }

    @Override
    protected void onResume() {
        super.onResume();
        mResumed = true;
        applyPlayState();
    }

    @Override
    protected void onPause() {
        mResumed = false;
        applyPlayState();
        super.onPause();
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent event) {
        if (mSurface != null && event.getActionMasked() == MotionEvent.ACTION_DOWN) {
            mSurface.requestUnbufferedDispatch(event);
        }
        return super.dispatchTouchEvent(event);
    }

    /** SDL3 always; a library the APK ships by name, while SDL dlopen()s a built one by path. */
    /** SDL's surface, without its accelerometer request on a device that has none. */
    @Override
    protected SDLSurface createSDLSurface(Context context) {
        return new NakagawaHost.Surface(context);
    }

    @Override
    protected String[] getLibraries() {
        if (mLibraryName.isEmpty()) return new String[] { "SDL3" };
        return new String[] { "SDL3", mLibraryName };
    }

    @Override
    protected String getMainSharedObject() {
        return mLibraryPath;
    }

    @Override
    protected String getMainFunction() {
        return "nk_android_title_main";
    }

    @Override
    protected String[] getArguments() {
        return mArgs;
    }
}
