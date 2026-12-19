// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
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
import java.util.regex.Pattern;

/**
 * Which runtime library TitleActivity may load (#360). A title is one the APK ships, named by a
 * bare name (nk_title_showcase-scene-v1) or by its path in the native library folder, or one the
 * player built on this device, named by its absolute path in the app's files folder, where
 * package builds write. Any other name is refused, so a launch never loads a library from
 * anywhere else. Paths are compared after symbolic links and ".." are resolved. It also names
 * the variables and files a launch may set (#5129), and writes a status file as the title shim
 * does.
 *
 * <p>Plain Java with no Android classes, so tools/test_android_build.py runs it on the host.
 */
final class TitleLibrary {
    /** The launcher's session file, up to first_frame. Only the launcher draws the notice.
     * Ignore partial and oversized lines just as player_read_boot_events does. */
    static final class Startup {
        private static final Pattern STOP = Pattern.compile(
                "[ \\t]*SEMANTIC_BOUNDARY: [A-Za-z0-9_-]{1,95}([:;].*)?"
                + "|BOOT_EVENT phase=stop reason=semantic-boundary boundary=[a-z0-9-]{1,95}"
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
        /** Its canonical path, which SDL passes to dlopen(). */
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

    /** The library named by {@code library}, or null when it may not be loaded. */
    static Choice resolve(String library, String nativeLibraryDir, String filesDir) {
        if (library == null || library.isEmpty() || library.indexOf('\0') >= 0) return null;
        try {
            File libDir = new File(nativeLibraryDir).getCanonicalFile();
            if (library.indexOf('/') < 0 && library.indexOf(File.separatorChar) < 0) {
                String name = library;
                if (name.startsWith("lib")) name = name.substring(3);
                if (name.endsWith(".so")) name = name.substring(0, name.length() - 3);
                if (name.isEmpty()) return null;
                return bundled(new File(libDir, "lib" + name + ".so").getCanonicalFile(), libDir);
            }
            if (!new File(library).isAbsolute()) return null;
            File file = new File(library).getCanonicalFile();
            if (!file.isFile() || !file.getName().endsWith(".so")) return null;
            if (libDir.equals(file.getParentFile())) return bundled(file, libDir);
            File files = new File(filesDir).getCanonicalFile();
            for (File parent = file.getParentFile(); parent != null; parent = parent.getParentFile()) {
                if (parent.equals(files)) return new Choice(file.getPath(), "");
            }
            return null;
        } catch (IOException | SecurityException e) {
            return null;
        }
    }

    /**
     * The variables the launcher sets for a title: every name launch_start_child and
     * nk_launch_format_input_profile_env in src/core/nk_launch.c put in a launch's environment
     * (tools/test_android_build.py keeps the two lists the same), with the status files
     * nk_platform_spawn_process_at_priority in src/core/nk_platform_posix.c adds.
     */
    private static final Set<String> LAUNCH_VARIABLES = Collections.unmodifiableSet(new HashSet<>(
            Arrays.asList(
                    "NK_INPUT_PROFILE", "PSP_ISO", "PSP_VFPU_TABLES", "SDL_VIDEODRIVER",
                    "SDL_VIDEO_DRIVER", "SR_ACE", "SR_ACE_LOAD_AUTO", "SR_ACE_REPORT",
                    "SR_ADHOC_ENABLED", "SR_ADHOC_OFF_FILE", "SR_ADHOC_PORT_OFFSET",
                    "SR_ADHOC_SERVER", "SR_BOOT_EVENT_FILE", "SR_BOOT_PATH", "SR_CHEATS",
                    "SR_CHEATS_CHOICES", "SR_CHEATS_FILE", "SR_CODE_CAPTURE", "SR_DATAROOT",
                    "SR_DEBUG", "SR_DEVELOPER_MODE", "SR_DISC_ID", "SR_EXPERIMENTAL_60HZ",
                    "SR_FONTDIR", "SR_FPS_CAP", "SR_FSDIR", "SR_FULLSCREEN", "SR_GAME_TITLE",
                    "SR_GLYPHS", "SR_GPU_GE", "SR_GUEST_MEMORY_CHANNEL",
                    "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES", "SR_HIGH_CONTRAST_FOCUS",
                    "SR_HOST_TIME_ZONE", "SR_LAUNCHER_DISPLAY_BOUNDS", "SR_LOCAL_PLAY_HOST",
                    "SR_LOOSE_CONTENT_ROOTS", "SR_MASTER_VOLUME", "SR_MEMSTICK", "SR_MODULE_DIR",
                    "SR_MOVIE_UPSCALE", "SR_NICKNAME", "SR_PRESENT_SCALING", "SR_PRESENT_UPSCALE",
                    "SR_REDUCE_MOTION", "SR_RESOLUTION_SCALE", "SR_SAVES_CLAIMS", "SR_SMART_2D",
                    "SR_TEX_DUMP", "SR_TEX_REPLACE", "SR_TEX_SCALE", "SR_UI_ROOT",
                    "SR_USER_DATA_ROOT", "SR_VIDEO", "SR_VSYNC")));

    /**
     * The runtime's counters a device test turns on from adb (docs/ANDROID_DEVELOPMENT.md, "Run
     * in the emulator"). The launcher never sends them; each takes a number, so none can name a
     * file.
     */
    private static final Set<String> DIAGNOSTIC_VARIABLES = Collections.unmodifiableSet(
            new HashSet<>(Arrays.asList("SR_EXIT_AT_VBLANK", "SR_GESTAT", "SR_PERF")));

    private static final Pattern NUMBER = Pattern.compile("[0-9]{1,9}");
    private static final Pattern BOOT_EVENTS = Pattern.compile("player-boot-[0-9]+-[0-9]+\\.events");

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
     * {@code path} when it names one of the launcher's status files for a title launch,
     * title-launch-[pid]-[serial].[suffix] directly in {@code cacheDir} (android_launch_file in
     * src/core/nk_platform_posix.c), else null. The title process records these files by
     * renaming over them, so a launch never names any other file.
     */
    static String launchFile(String path, String suffix, String cacheDir) {
        Pattern name = Pattern.compile("title-launch-[0-9]+-[0-9]+\\." + Pattern.quote(suffix));
        return inCache(path, name, cacheDir) ? path : null;
    }

    /**
     * {@code path} when it names a run's boot-event file, player-boot-[pid]-[sequence].events
     * directly in {@code cacheDir} (nk_shared_boot_event_format_path in
     * src/core/nk_shared_helpers.c), else null. The title appends its log to it
     * (NK_ANDROID_LOG_FILE) and its boot events (SR_BOOT_EVENT_FILE).
     */
    static String bootEventsFile(String path, String cacheDir) {
        return inCache(path, BOOT_EVENTS, cacheDir) ? path : null;
    }

    /** Whether {@code path} is absolute, named by {@code name}, and directly in {@code cacheDir}. */
    private static boolean inCache(String path, Pattern name, String cacheDir) {
        if (path == null || path.isEmpty() || path.indexOf('\0') >= 0 || cacheDir == null) return false;
        File file = new File(path);
        File parent = file.getParentFile();
        if (!file.isAbsolute() || parent == null || !name.matcher(file.getName()).matches()) {
            return false;
        }
        try {
            return parent.getCanonicalFile().equals(new File(cacheDir).getCanonicalFile());
        } catch (IOException | SecurityException e) {
            return false;
        }
    }

    /**
     * Records {@code status} in {@code path} as nk_android_title.c does: written to a temporary
     * name, then renamed, so the launcher never reads a partial number. The temporary file is
     * always a new one: a link or file left at its name is removed, never written through.
     * Returns whether it is recorded.
     */
    static boolean writeStatus(String path, int status) {
        try {
            Path temp = Paths.get(path + ".tmp");
            if (Files.isSymbolicLink(temp) || Files.isRegularFile(temp, LinkOption.NOFOLLOW_LINKS)) {
                Files.delete(temp);
            }
            try (OutputStream out = Files.newOutputStream(temp, StandardOpenOption.CREATE_NEW,
                    StandardOpenOption.WRITE, LinkOption.NOFOLLOW_LINKS)) {
                out.write((status + "\n").getBytes(StandardCharsets.US_ASCII));
            }
            // Nothing is renamed into place after a failed write: the launcher never reads it.
            return temp.toFile().renameTo(new File(path));
        } catch (IOException | SecurityException | InvalidPathException e) {
            return false;
        }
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
