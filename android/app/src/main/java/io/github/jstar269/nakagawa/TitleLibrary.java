// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.InvalidPathException;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardOpenOption;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;
import java.util.function.Consumer;
import java.util.regex.Pattern;

/**
 * Which runtime library TitleActivity may load (#360). A title is one the APK ships, named by a
 * bare name (nk_title_showcase-scene-v1) or by its path in the native library folder, or one the
 * player built on this device, named by its absolute path in the app's files folder, where
 * package builds write. Any other name is refused, so a launch never loads a library from
 * anywhere else. Paths are compared as real paths, after symbolic links and ".." are resolved,
 * on every JVM (#5306). It also names the variables, files and arguments a launch may pass
 * (#5129), and writes a status file as the title shim does.
 *
 * <p>Plain Java with no Android classes, so tools/test_android_build.py runs it on the host.
 */
final class TitleLibrary {
    /** The launcher's session file, up to first_frame. Only the launcher draws the notice.
     * Ignore partial and oversized lines just as player_read_boot_events does. */
    static final class Startup {
        // Not SEMANTIC_BOUNDARY: the runtime writes it for an error it returns to the game too.
        private static final Pattern STOP = Pattern.compile(
                "BOOT_EVENT phase=stop reason=semantic-boundary boundary=[a-z0-9-]{1,95}"
                + "( issue=[1-9][0-9]{0,3})?");
        // gui.c emits one of these two records, optionally timestamped by the shared writer.
        private static final Pattern FRAME = Pattern.compile(
                "BOOT_EVENT phase=first_frame source=(gpu presented=1|cpu nonzero_pixels=[0-9]+ total_pixels=[0-9]+)"
                + "( t_ns=[0-9]+)?");
        private final StringBuilder line = new StringBuilder();
        boolean frame;
        boolean stop;

        void accept(int c) {
            if (frame) return;
            if (c != '\n') {
                if (c == 0) line.setLength(1024);
                else if (line.length() < 1024) line.append((char)c);
                return;
            }
            if (line.length() < 1024) {
                int n = line.length();
                if (n > 0 && line.charAt(n - 1) == '\r') line.setLength(n - 1);
                frame = FRAME.matcher(line).matches();
                if (STOP.matcher(line).matches()) stop = true;
            }
            line.setLength(0);
        }
    }

    /** A library TitleActivity may load. */
    static final class Choice {
        /** Its real path, which SDL passes to dlopen(). */
        final String path;
        /** Its System.loadLibrary() name when the APK ships it, else "". */
        final String bundledName;

        Choice(String path, String bundledName) {
            this.path = path;
            this.bundledName = bundledName;
        }
    }

    private TitleLibrary() {
    }

    /**
     * The library named by {@code library}, or null when it may not be loaded. {@code failure}
     * takes the exception when it could not be looked at.
     */
    static Choice resolve(String library, String nativeLibraryDir, String filesDir,
                          Consumer<Exception> failure) {
        if (library == null || library.isEmpty() || library.indexOf('\0') >= 0) return null;
        try {
            File libDir = real(new File(nativeLibraryDir));
            if (library.indexOf('/') < 0 && library.indexOf(File.separatorChar) < 0) {
                String name = library;
                if (name.startsWith("lib")) name = name.substring(3);
                if (name.endsWith(".so")) name = name.substring(0, name.length() - 3);
                if (name.isEmpty()) return null;
                return bundled(real(new File(libDir, "lib" + name + ".so")), libDir);
            }
            if (!new File(library).isAbsolute()) return null;
            File file = real(new File(library));
            if (!file.isFile() || !file.getName().endsWith(".so")) return null;
            if (libDir.equals(file.getParentFile())) return bundled(file, libDir);
            return inFolder(file.getPath(), ANY_NAME, filesDir, true) ? new Choice(file.getPath(), "") : null;
        } catch (IOException | SecurityException | InvalidPathException e) {
            failure.accept(e);
            return null;
        }
    }

    /**
     * The variables the launcher sets for a title: every name launch_start_child and
     * nk_launch_format_input_profile_env in src/core/nk_launch.c put in a launch's environment
     * (tools/test_android_build.py keeps the two lists the same), with the status files
     * nk_platform_spawn_process_at_priority in src/core/nk_platform_posix.c adds. The names that
     * record a session are left out: only a PC's launcher offers that.
     */
    private static final Set<String> LAUNCH_VARIABLES = Collections.unmodifiableSet(new HashSet<>(
            Arrays.asList(
                    "NK_INPUT_PROFILE", "PSP_ISO", "PSP_VFPU_TABLES", "SDL_VIDEODRIVER",
                    "SDL_VIDEO_DRIVER", "SR_ACE", "SR_ACE_LOAD_AUTO", "SR_ACE_REPORT",
                    "SR_ADHOC_BUILD", "SR_ADHOC_CROSS_PLAY", "SR_ADHOC_ENABLED", "SR_ADHOC_NAME_MARK",
                    "SR_ADHOC_OFF_FILE", "SR_ADHOC_ROOM_TAG",
                    "SR_ADHOC_PORT_OFFSET", "SR_ADHOC_SERVER", "SR_BOOT_EVENT_FILE", "SR_BOOT_PATH", "SR_CHEATS",
                    "SR_CHEATS_CHOICES", "SR_CHEATS_FILE", "SR_CODE_CAPTURE", "SR_CONFIRM_BUTTON", "SR_DATAROOT",
                    "SR_DEBUG", "SR_DEVELOPER_MODE", "SR_DISC_DIGEST", "SR_DISC_ID", "SR_EXPERIMENTAL_60HZ",
                    "SR_FAST_FORWARD_SPEED", "SR_FONTDIR", "SR_FPS_CAP", "SR_FSDIR", "SR_FULLSCREEN",
                    "SR_GAME_LANGUAGE", "SR_GAME_TITLE",
                    "SR_GLYPHS", "SR_GPU_GE", "SR_GPU_KILL_VARIANTS", "SR_GPU_PREWARM",
                    "SR_GPU_STARTUP_CHECK", "SR_GUEST_MEMORY_CHANNEL",
                    "SR_HDR", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES", "SR_HIGH_CONTRAST_FOCUS",
                    "SR_HOST_TIME_ZONE", "SR_LAUNCHER_DISPLAY_BOUNDS", "SR_LOCAL_PLAY_HOST",
                    "SR_LOOSE_CONTENT_ROOTS", "SR_LOW_LATENCY", "SR_MASTER_VOLUME", "SR_MEMSTICK",
                    "SR_MODULE_DIR", "SR_MOVIE_CAPTIONS", "SR_MOVIE_UPSCALE", "SR_NICKNAME",
                    "SR_OFFLINE_FILE", "SR_PAUSE_IN_BACKGROUND",
                    "SR_PRESENT_SCALING", "SR_PRESENT_UPSCALE", "SR_REDUCE_MOTION",
                    "SR_RENDER_SCALE_NOT_KEPT", "SR_RESOLUTION_SCALE", "SR_SAVES_CLAIMS", "SR_SMART_2D",
                    "SR_TEX_DUMP", "SR_TEX_REPLACE", "SR_TEX_SCALE", "SR_UI_ROOT",
                    "SR_USER_DATA_ROOT", "SR_VIDEO", "SR_VSYNC", "SR_WINDOW_REQUIRED")));

    /**
     * The runtime's counters a device test turns on from adb (docs/ANDROID_DEVELOPMENT.md, "Run
     * in the emulator"). The launcher never sends them; each takes a number, so none can name a
     * file.
     */
    private static final Set<String> DIAGNOSTIC_VARIABLES = Collections.unmodifiableSet(
            new HashSet<>(Arrays.asList("SR_EXIT_AT_VBLANK", "SR_GESTAT", "SR_PERF")));

    private static final Pattern NUMBER = Pattern.compile("[0-9]{1,9}");
    private static final Pattern BOOT_EVENTS = Pattern.compile("player-boot-[0-9]+-[0-9]+\\.events");
    private static final Pattern ANY_NAME = Pattern.compile(".+");
    /** A guest address as the launcher writes one: 0x%x for the base, 0x%08x for the entry. */
    private static final Pattern ADDRESS = Pattern.compile("0x[0-9A-Fa-f]{1,8}");

    /** The launcher's variables, for tools/test_android_build.py. */
    static Set<String> launchVariables() {
        return LAUNCH_VARIABLES;
    }

    /**
     * Whether a launch may set {@code name} to {@code value}: a variable the launcher sends, a
     * status or boot-event file only in {@code cacheDir} under the launcher's own name, or one of
     * the numeric counters. Any other name is refused, so a launch never changes the app's own
     * folders (NK_ANDROID_DATA_DIR) or the library loader's variables.
     */
    static boolean launchVariable(String name, String value, String cacheDir) {
        if (name == null || value == null || value.indexOf('\0') >= 0) return false;
        switch (name) {
            case "NK_ANDROID_EXIT_FILE":
                return launchFile(value, "exit", cacheDir) != null;
            case "NK_ANDROID_PID_FILE":
                return launchFile(value, "pid", cacheDir) != null;
            case "SR_BOOT_EVENT_FILE":
                return bootEventsFile(value, cacheDir) != null;
            default:
                if (LAUNCH_VARIABLES.contains(name)) return true;
                return DIAGNOSTIC_VARIABLES.contains(name) && NUMBER.matcher(value).matches();
        }
    }

    /**
     * Whether a launch may pass {@code args} to the runtime: an argument list the launcher builds
     * for a title (launch_start_child in src/core/nk_launch.c, less the program path, as SDL
     * supplies argv[0]). That is {@code --image <image> <base> <entry> none none} and then
     * {@code --gui} or {@code --sched}, with the image a file in {@code filesDir}; or, for a
     * title with no image, nothing or {@code --gui} alone. The runtime reads the image and the
     * file the first trace slot names, and writes a trace over the file the second names
     * (src/rt/driver.c), so a launch never names any other file (#5129).
     */
    static boolean launchArguments(String[] args, String filesDir) {
        if (args == null || args.length == 0) return true;
        if (Arrays.asList(args).contains(null)) return false;
        if (args.length == 1) return args[0].equals("--gui");
        return args.length == 7 && args[0].equals("--image")
                && inFolder(args[1], ANY_NAME, filesDir, true) && new File(args[1]).isFile()
                && ADDRESS.matcher(args[2]).matches() && ADDRESS.matcher(args[3]).matches()
                && args[4].equals("none") && args[5].equals("none")
                && (args[6].equals("--gui") || args[6].equals("--sched"));
    }

    /**
     * {@code file} with every symbolic link and ".." resolved. A Windows JVM's canonical form of a
     * File keeps links as they are, so the host tests would not check what Android does (#5306).
     * A file that does not exist cannot be resolved and throws, so it is refused.
     */
    private static File real(File file) throws IOException {
        return file.toPath().toRealPath().toFile();
    }

    /**
     * {@code path} when it names one of the launcher's status files for a title launch,
     * title-launch-[pid]-[serial].[suffix] directly in {@code cacheDir} (android_launch_file in
     * src/core/nk_platform_posix.c), else null. The title process records these files by
     * renaming over them, so a launch never names any other file.
     */
    static String launchFile(String path, String suffix, String cacheDir) {
        Pattern name = Pattern.compile("title-launch-[0-9]+-[0-9]+\\." + Pattern.quote(suffix));
        return inFolder(path, name, cacheDir, false) ? path : null;
    }

    /**
     * {@code path} when it names a run's boot-event file, player-boot-[pid]-[sequence].events
     * directly in {@code cacheDir} (nk_shared_boot_event_format_path in
     * src/core/nk_shared_helpers.c), else null. The title appends its log to it
     * (NK_ANDROID_LOG_FILE) and its boot events (SR_BOOT_EVENT_FILE).
     */
    static String bootEventsFile(String path, String cacheDir) {
        return inFolder(path, BOOT_EVENTS, cacheDir, false) ? path : null;
    }

    /**
     * Whether {@code path} is absolute, named by {@code name}, and in {@code folder} once symbolic
     * links and ".." are resolved. Without {@code nested} it lies directly in the folder and only
     * its folder is resolved: the status and boot-event files, named by the launcher there. With
     * {@code nested} it may lie at any depth and the file itself is resolved too, so a link that
     * leads out of the folder is refused: a library or image, read wherever a link leads.
     */
    private static boolean inFolder(String path, Pattern name, String folder, boolean nested) {
        if (path == null || path.isEmpty() || path.indexOf('\0') >= 0 || folder == null) return false;
        File file = new File(path);
        if (!file.isAbsolute() || !name.matcher(file.getName()).matches()) return false;
        try {
            File root = real(new File(folder));
            File parent = (nested ? real(file) : file).getParentFile();
            if (parent == null) return false;
            if (!nested) return real(parent).equals(root);
            for (; parent != null; parent = parent.getParentFile()) {
                if (parent.equals(root)) return true;
            }
            return false;
        } catch (IOException | SecurityException | InvalidPathException e) {
            return false;
        }
    }

    /**
     * Why a title did not start: written after its exit status 127, for the launcher's details
     * (player_early_exit_details in src/player/player_state.c). Its library did not load; the
     * library has no entry; its process ID could not be recorded; the launcher stopped it before
     * it had a process; the launcher did not give it the shared Memory Stick's lock.
     */
    enum StartFailure { LIBRARY, ENTRY, PROCESS, STOPPED, STICK }

    /**
     * Records {@code status} in {@code path} as nk_android_title.c does: written to a temporary
     * name, then renamed, so the launcher never reads a partial number. The temporary file is
     * always a new one: a link or file left at its name is removed, never written through.
     * Returns whether it is recorded; {@code failure} takes the exception that stopped it.
     */
    static boolean writeStatus(String path, int status, StartFailure reason, Consumer<Exception> failure) {
        try {
            Path temp = Paths.get(path + ".tmp");
            if (Files.isSymbolicLink(temp) || Files.isRegularFile(temp, LinkOption.NOFOLLOW_LINKS)) {
                Files.delete(temp);
            }
            try (OutputStream out = Files.newOutputStream(temp, StandardOpenOption.CREATE_NEW,
                    StandardOpenOption.WRITE, LinkOption.NOFOLLOW_LINKS)) {
                String suffix = reason == null ? "" : " " + reason.name();
                out.write((status + suffix + "\n").getBytes(StandardCharsets.US_ASCII));
            }
            // Nothing is renamed into place after a failed write: the launcher never reads it.
            return temp.toFile().renameTo(new File(path));
        } catch (IOException | SecurityException | InvalidPathException e) {
            failure.accept(e);
            return false;
        }
    }

    // Only the title opens this file in its process. Closing any descriptor for it would
    // drop the lock. The C shim replaces the pid file, so it cannot hold the lock (#6317).
    private static FileLock sLaunchLock;

    /**
     * Records this process's {@code pid} in {@code pidFile} (NK_ANDROID_PID_FILE) and returns
     * null if the title may start. It may not when the launcher was asked to stop it before this
     * process existed: the ".stop" file android_refuse_start (src/core/nk_platform_posix.c) left
     * beside it says so and is removed here. The pid comes first and the look second, the
     * launcher's order reversed, so a stop is never missed by both (#5952). A pid that cannot be
     * recorded refuses the start too: the launcher could not end that title. {@code failure} takes
     * the exception that kept it from being recorded.
     */
    static StartFailure recordStart(String pidFile, int pid, Consumer<Exception> failure) {
        String base = pidFile.substring(0, pidFile.length() - "pid".length());
        Path lock = Paths.get(base + "lock");
        try {
            if (sLaunchLock != null) throw new IOException("This process already holds a launch lock");
            FileChannel channel = FileChannel.open(lock, StandardOpenOption.CREATE,
                    StandardOpenOption.WRITE, LinkOption.NOFOLLOW_LINKS);
            try {
                sLaunchLock = channel.tryLock();
                if (sLaunchLock == null) throw new IOException("Another process holds the launch lock");
            } finally {
                if (sLaunchLock == null) channel.close();
            }
        } catch (IOException | SecurityException e) {
            failure.accept(e);
            return StartFailure.PROCESS;
        }
        if (!writeStatus(pidFile, pid, null, failure)) return StartFailure.PROCESS;
        File stop = new File(base + "stop");
        if (!stop.exists()) return null;
        stop.delete();
        new File(pidFile).delete();
        lock.toFile().delete();
        return StartFailure.STOPPED;
    }

    /** A library directly in the native library folder, named lib[name].so. */
    private static Choice bundled(File file, File libDir) {
        String fileName = file.getName();
        if (!libDir.equals(file.getParentFile()) || !file.isFile()
                || !fileName.startsWith("lib") || !fileName.endsWith(".so")
                || fileName.length() <= "lib.so".length()) {
            return null;
        }
        return new Choice(file.getPath(), fileName.substring(3, fileName.length() - 3));
    }
}
