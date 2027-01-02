// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef NK_ENV_REGISTRY_H
#define NK_ENV_REGISTRY_H

/* The runtime's environment variables, one row each: name, kind, default, reading files, purpose.
 * A pure table (an X-macro, no definitions), so including it costs nothing: expand it with your
 * own X to build a list, a count or a help text.
 *
 * kind:  flag-presence  any value, even "0", turns it on (read as getenv(name) != NULL)
 *        flag-nonzero   on when set, non-empty and not "0"
 *        number         parsed integer or float
 *        path           file or directory
 *        string         free text or one of a few words
 *        list           comma- or colon-separated values, or a bitmask
 *        system         set by the host, read for its value (TEMP, TERM, SDL_*)
 *
 * Adding a switch means adding its row here; tools/test_env_registry.py fails on a name that is read
 * in src/rt, or in a src/core file mk/runtime_sources.mk links into the runtime, but missing from the
 * table, on a row nothing reads, and on a malformed row. Reading files are named relative to src/rt
 * (or tests/native), core/<file> for src/core and player/<file> for src/player. A name ending in _N stands for a numbered family
 * (SR_WATCH_0 .. SR_WATCH_15). The readers keep the literal name in their getenv calls: the source
 * tests assert those literals. */
#define NK_ENV_REGISTRY(X) \
    X("ATRAC3P_FIXTURE", "path", "unset: the fixture test is skipped", "atrac3p_selftest.c", "Directory holding stream.bin and meta.txt that the ATRAC3+ self-test decodes as an extra fixture.") \
    X("DBUS_SESSION_BUS_ADDRESS", "system", "set by the host; the bus socket in XDG_RUNTIME_DIR when unset", "core/nk_platform_posix.c", "Linux session bus, where the desktop is asked to keep the PC awake while the launcher builds. Only a unix: address is used, so no network and no new program.") \
    X("DBUS_SYSTEM_BUS_ADDRESS", "system", "unset: the system bus's usual socket", "core/nk_platform_posix.c", "Linux system bus, where logind is asked to keep the PC awake while the launcher builds. Like the session bus, only a unix: address is used.") \
    X("FUZZ_CONSTRAINT", "string", "unset (finite floats only)", "vfpu_fuzz.c", "The value allow_nan_inf makes the VFPU fuzzer also generate NaN and infinity operands.") \
    X("FUZZ_SEED", "number", "unset (seed from argv or built-in value)", "vfpu_fuzz.c", "Seeds the random generator of the VFPU fuzz test tool; parsed with strtoul base 0 and overrides the argument.") \
    X("FUZZ_TRIALS", "number", "200 (or first command-line argument)", "vfpu_fuzz.c", "Sets the number of random trials run by the VFPU fuzz test program.") \
    X("HOME", "system", "set by the host", "core/nk_platform_posix.c", "POSIX home folder: the base of the default per-user folders when no XDG home is set, and of the desktop and personal folders.") \
    X("NK_ANDROID_APP_DIR", "path", "unset (set by the Android activity)", "core/nk_platform_posix.c", "Android only: the folder the app unpacked its bundled files to; host startup makes it the working directory.") \
    X("NK_ANDROID_DATA_DIR", "path", "unset (set by the Android activity)", "core/nk_platform_posix.c", "Android only: the app's private files folder, under which the per-user settings, data, saves, cache and logs are laid out.") \
    X("NK_ANDROID_DEVICE_FORM", "string", "unset (a phone or tablet)", "core/nk_platform_posix.c", "The Android launcher sets tv for a TV, handheld for a touch screen with a built-in gamepad and touch for a phone or tablet (#5109).") \
    X("NK_ANDROID_DISC", "string", "unset (the launcher sets it for the builder)", "core/nk_platform_posix.c", "Android only: the inherited descriptor of the disc document the builder reads, then a colon and its library key (#5867).") \
    X("NK_ANDROID_LOG_FILE", "path", "unset (logcat only)", "core/nk_platform_posix.c", "Android only: file the host appends each stdout and stderr line to, beside logcat.") \
    X("NK_ANDROID_PACKAGE_INBOX", "path", "unset (set by the Android launcher)", "core/nk_platform_posix.c", "Arm64 Android only: the app-specific external inbox for PC-built packages and title input identities.") \
    X("NK_INPUT_PROFILE", "path", "unset: SR_INPUT_PROFILE, then input_profile.json in the config folder", "core/nk_input_profile.c", "Input profile the runtime loads; the launcher sets it to a disc's own mapping.") \
    X("NK_TEST_VRAMDUMP_LOG", "path", "unset (the self-test sets it for its child)", "hle_thread_selftest.c", "Test only: file the VRAM dump self-test's child (--vramdump-present-child) sends its standard error to.") \
    X("NK_VIDEOREC_FAKE_FFMPEG", "string", "unset (the self-test sets it per case)", "videorec_selftest.c", "How the videorec self-test, run as a fake FFmpeg, ends: enc= and mux= each ok, slow:MS, fail, dead or crash.") \
    X("NK_VIDEOREC_FAKE_STALLS", "path", "unset (the self-test and the display smoke set it)", "videorec_selftest.c", "Test only: file the stalling fake FFmpeg (the videorec self-test) writes its stall count, the stalls that held the recorder and their time to.") \
    X("PATH", "system", "set by the host", "videorec.c", "Searched, absolute entries only, for the FFmpeg executable a recording encodes with.") \
    X("PSP_ISO", "path", "unset: no ISO path from the environment", "iso_public.c", "Path of the disc image the public ISO reader opens when no image is given another way.") \
    X("PSP_VFPU_TABLES", "path", "assets/vfpu", "vfpu_tables.c", "Directory the runtime loads the VFPU lookup tables from instead of the default one.") \
    X("SCHED_DUMP", "flag-presence", "off", "sched.c", "Diagnostic switch read in sched.c that enables scheduler state dumping in the idle loop.") \
    X("SDL_VIDEODRIVER", "system", "unset (SDL picks the driver)", "gui.c", "Read with SDL_VIDEO_DRIVER to detect the offscreen driver for the headless presented-frames acceptance mode.") \
    X("SDL_VIDEO_DRIVER", "system", "unset", "gui.c", "Alias of SDL_VIDEODRIVER; a value of offscreen makes headless acceptance fail because a real presenter is required.") \
    X("SR_ACE", "string", "off", "ace.c", "Spec string that turns on the optional enhancements (filtering, text, readout, notice, wide, smooth, band-limited SAS resampling, full 32-bit colour).") \
    X("SR_ACE_LOAD_AUTO", "string", "0", "ace.c", "Launcher transport for Automatic loading speed: 1 opts in only on a valid enabled SR_ACE line without an explicit load key. The launcher always exports 0 or 1.") \
    X("SR_ACE_REPORT", "path", "unset (no report written)", "ace.c", "Output path for the per-run Enhanced or Ace JSON report.") \
    X("SR_ACE_SHADOW_CANDIDATES", "string", "off (nothing listed)", "gpu_sdl3vk/ge_gpu.c", "Exactly 1, with shadow=soft declared, prints a SOFT_SHADOW: candidate line (size, keyed digest) per distinct texture hashed.") \
    X("SR_ACE_SMOOTH_DEPTH", "string", "on", "gpu_sdl3vk/ace_hud.c", "Exactly 0 stops Ace Smooth reading the GE's depth for its in-betweens.") \
    X("SR_ACE_SMOOTH_HUD", "string", "on", "gpu_sdl3vk/ace_hud.c", "Exactly 0 stops Ace Smooth reading the HUD mask of through-mode draws for its in-betweens.") \
    X("SR_ADHOC_BUILD", "string", "unset (the build is not known)", "hle_network.c", "Online play and Local play: the game's build as 16 hex digits; Nakagawa players see only those with the same one. Any other value is no build.") \
    X("SR_ADHOC_CROSS_PLAY", "string", "1 (on)", "hle_network.c", "Online play and Local play: exactly 0 hides every player without a room tag (a PSP, PPSSPP, an older Nakagawa) from the game.") \
    X("SR_ADHOC_ENABLED", "string", "0 (off)", "hle_network.c", "Enables opt-in online ad hoc play only when set to 1; any other value keeps all host network sockets closed and online APIs refused.") \
    X("SR_ADHOC_NAME_MARK", "string", "0 (off)", "hle_network.c", "Exactly 1 ends the nickname sent to the ad hoc server with Nakagawa's mark, two spaces. The launcher sets it for Online play only.") \
    X("SR_ADHOC_OFF_FILE", "path", "unset (Online play stays on for the run)", "hle_network.c", "File the launcher creates when Online play is turned off during a run; once it exists, every relay connection ends and none is made again.") \
    X("SR_ADHOC_PORT_OFFSET", "number", "10000", "hle_network.c", "Optional port offset added to relay data ports for PPSSPP and community server compatibility (default 10000).") \
    X("SR_ADHOC_ROOM_TAG", "string", "0 (off)", "hle_network.c", "Exactly 1 sends the game's build (SR_ADHOC_BUILD) in the ad hoc login. The launcher sets it only when a card that names the build was answered.") \
    X("SR_ADHOC_SERVER", "string", "unset (off)", "hle_network.c", "Community ad hoc server address (host, host:lobby, or host:lobby,data) used when SR_ADHOC_ENABLED is on.") \
    X("SR_ALLOC_GUARD", "flag-nonzero", "on (refusal lines printed when unset)", "hle.c", "A value starting with 0 silences the allocator's refusal lines; a request the user partition cannot hold is refused either way.") \
    X("SR_ALLOC_MAX", "number", "0xFFFFFFFF (no extra cap)", "hle.c", "Hexadecimal optional stricter cap on the size of a user-partition allocation request.") \
    X("SR_ALLOC_TRACE", "flag-presence", "off", "hle.c,recomp.c", "When set, prints a trace line for guest memory allocations and partition frees to stderr.") \
    X("SR_ARGLOG", "flag-presence", "off", "sched.c", "Logs a THREAD_ARG_COPY line to stderr when a started thread's argument block is copied.") \
    X("SR_ATRACLOG", "flag-presence", "off", "hle_audio_codec.c", "Enables ATRAC audio codec diagnostic logging.") \
    X("SR_AUDIODUMP", "path", "unset or empty: no dump written", "audio_sdl3.c", "Writes the mixed audio sent to the host device as a 16-bit PCM WAV file at this path.") \
    X("SR_AUDIOSTAT", "flag-presence", "off", "audio_sdl3.c,hle.c", "When set, enables audio statistics reporting.") \
    X("SR_AUDIO_BACKEND", "string", "unset (normal audio backend)", "audio_sdl3.c,psmf_media_selftest.c", "Audio backend choice; null, none, 0 or off select the silent null backend.") \
    X("SR_AUDIO_DISABLED", "string", "unset (audio enabled)", "audio_sdl3.c", "When set to exactly 1, host audio output is disabled and the null audio backend is used.") \
    X("SR_BLOCKLOG", "flag-presence", "off", "debug.h,sched.c", "Logs each time the scheduler parks a thread in a delay or object wait; read once per process.") \
    X("SR_BOOT_EVENT_FILE", "path", "unset (no event file)", "core/nk_sdl_startup_win32.c,core/nk_shared_helpers.c,driver.c,gui.c,hle.c,hle_kernel_module.c,recomp.c", "File to which boot progress events are appended in addition to stderr.") \
    X("SR_BOOT_PATH", "path", "unset (no boot argument seeded)", "driver.c,hle_kernel_module.c", "Guest boot path (under 4096 bytes) placed in the entry's argument block; a disc0: or umd0: path marks a title booted from the disc.") \
    X("SR_BREAKLOG", "flag-presence", "off", "debug.h", "Legacy switch that turns on the memory debug log class, like SR_OORLOG.") \
    X("SR_BREAK_FATAL", "flag-nonzero", "off: BREAK is logged and execution continues", "recomp.c", "Makes a guest BREAK instruction record a fatal event and abort the process; src/ref/interp.cpp reads it too and stops with a break.") \
    X("SR_CALLCOUNT", "flag-presence", "off", "hle.c", "When set, enables per-call counting of HLE function invocations.") \
    X("SR_CALLCOUNT_ALL", "flag-presence", "off (top 18 NIDs listed)", "hle.c", "Makes the HLE call-count report list every distinct NID instead of the top 18.") \
    X("SR_CBLOG", "flag-presence", "off", "debug.h,hle.c,hle_kernel_module.c,hle_kernel_thread.c,hle_umd.c", "Logs kernel callback creation, notification and registration events and enables the misc debug class.") \
    X("SR_CBSNAP", "flag-presence", "off", "sched.c", "Diagnostic switch read in sched.c that enables callback snapshots at each delivered vblank.") \
    X("SR_CHEATS", "string", "off", "cheats.c", "Set to exactly 1 to apply the user's CWCheat file each VBLANK; set by the launcher from the player's Cheats setting (#2639).") \
    X("SR_CHEATS_CHOICES", "path", "unset (the cheat file decides)", "cheats.c", "The Cheats panel's saved choices: a cheat is on only when they name it; the launcher names the open list's file or exports it empty (#2639).") \
    X("SR_CHEATS_FILE", "path", "unset (no cheats)", "cheats.c", "The CWCheat file SR_CHEATS=1 reads; the launcher names cheats/<DISC-ID>.ini in the user data folder, or the --cheats-file path.") \
    X("SR_CODE_CAPTURE", "path", "unset (no capture written)", "recomp.c", "Folder to which a run stopped by a call into unowned RAM writes the code around the target, for tools/code_capture.py (#1933).") \
    X("SR_CONFIRM_BUTTON", "string", "south", "overlay/overlay_host.c", "The controller button that selects in the in-game menu, south or east; the other one goes back. The game's own buttons do not follow it.") \
    X("SR_CONTENT_CADENCE", "flag-nonzero", "off", "perf.c", "With the performance counters on, counts the shown frames whose picture changed, repeated or could not be sampled; never reads the GPU back.") \
    X("SR_COSIM_NID", "string", "unset (no live comparison)", "domain_mode.c,hle_thread_selftest.c", "Eight hex digits: the NID whose started module export is compared with its host handler; the game needs --lle-import-seam (#2807).") \
    X("SR_DATAROOT", "path", "unset", "hle_thread_selftest.c", "Extracted data root directory used to serve guest files from the host; the self-test saves and restores it.") \
    X("SR_DEBUG", "list", "unset (legacy per-subsystem variables decide)", "debug.h,hle.c", "Bitmask (strtoul, base 0) selecting debug log categories; 0x08 also enables GE display-list dumping.") \
    X("SR_DEBUG_COMMANDS", "path", "unset (no commands are read)", "hle_route.c", "File of read-only debug commands, run as lines are added; results go to logs/debug_commands.txt.") \
    X("SR_DEBUG_THREAD_LOG", "flag-presence", "off", "hle_kernel_interrupt.c", "Diagnostic switch read in hle_kernel_interrupt.c for thread and interrupt logging.") \
    X("SR_DELAYLOG", "flag-presence", "off", "sched.c,hle_kernel_thread.c", "Logs guest delay requests, scheduler delays and paced idle waits.") \
    X("SR_DETERMINISTIC_CLOCK", "string", "empty (off)", "sched.c", "1 makes guest time follow the guest work, not the host clock; empty or 0 keeps the paced or turbo clock. 1 with SR_NOVBPACE=0 is rejected.") \
    X("SR_DETERMINISTIC_SLICE_US", "number", "100", "sched.c", "Guest microseconds the deterministic clock charges per scheduler boundary; a value outside 1..100000 or not a number is rejected.") \
    X("SR_DEVELOPER_MODE", "flag-nonzero", "off", "gpu_sdl3vk/sdl3vk.c", "Marks a hand-started run as a developer run in the SDL3 Vulkan presenter.") \
    X("SR_DIALOG_UI", "string", "unset: shown only to a person at a visible window", "gui.c", "Whether the message dialog and the savedata list are shown in the game window and wait for an answer: 0 never, any other value also in a hidden or scripted run.") \
    X("SR_DIRECT_STATE", "string", "empty (off)", "replay_checkpoint.c", "Developer switch (#2146): 1 makes the save-state variables save and load the running guest itself; needs codegen.py --state-resume (state_direct.h).") \
    X("SR_DIRECT_STATE_IMAGE", "path", "unset", "replay_checkpoint.c", "Test-only (#2146), Linux: [stop:]<file> writes .data and .bss as a direct state is taken or loaded. Private: it can hold game bytes.") \
    X("SR_DIRECT_STATE_INSIDE", "number", "unset", "state_direct.c", "Test-only (#2146): a hexadecimal NID; only points at which a thread waits inside that import count for a direct state.") \
    X("SR_DIRECT_STATE_SKIP", "number", "0", "state_direct.c", "Test-only (#2146): the first n points at which a direct state could be taken after the request are passed over, so a test reaches other places of the program.") \
    X("SR_DISC_DIGEST", "string", "unset (the run hashes the disc image itself)", "iso_public.c", "Set by the launcher for direct save states: the library's check of the disc image (a stamp of the file, its SHA-1 and CRC-32), 112 hex digits.") \
    X("SR_DISC_ID", "string", "unset", "cheats.c,gui.c,hle_display.c,replay_checkpoint.c,gpu_sdl3vk/ge_gpu.c", "Disc ID set by the launcher: pause overlay, screenshot names, texture pack and dump [games] checks, and the cheat file's _S sections.") \
    X("SR_DISPLOG", "flag-presence", "off", "guest_interp.c,recomp.c", "Logs each guest dispatch with target, source pc and return address to stderr.") \
    X("SR_DLGLOG", "flag-presence", "off", "debug.h,hle_utility.c,savedata.c", "Prints diagnostic lines to stderr for utility dialogs and savedata dialog calls.") \
    X("SR_EXEC_SHARE_JSON", "path", "unset (no JSON written)", "perf.c", "File to which the execution-share profile is written as JSON at exit.") \
    X("SR_EXE_DIR", "path", "unset (executable directory is detected)", "hle_host.c", "Overrides the directory the host treats as the executable root; read as a wide string on Windows.") \
    X("SR_EXITSNAP", "flag-presence", "off", "hle_kernel_thread.c", "Arms capture of the last worker thread's CPU state at thread exit for later diagnostics.") \
    X("SR_EXIT_AT_VBLANK", "number", "0 (never exit)", "hle_display.c,sched.c", "Ends the run successfully once the vblank count reaches this value; also counts as pause automation.") \
    X("SR_EXIT_DUMP", "flag-presence", "off", "hle_kernel_module.c", "Writes crash_dump.bin (CpuState and 64 KiB of guest stack) and exited.flag beside the executable at sceKernelExitGame, for tools/mem_debug.py.") \
    X("SR_EXPECT_DATA_FILE_COUNT", "number", "unset", "hle_thread_selftest.c", "Expected data-file count the title-config self-test compares with sr_title_config_expected_data_file_count().") \
    X("SR_EXPECT_HLE_DIAGNOSTICS", "string", "unset", "hle_thread_selftest.c", "Expected HLE diagnostics state that the title-config self-test compares against.") \
    X("SR_EXPERIMENTAL_60HZ", "string", "unset (the stock 30 Hz game logic)", "ace.c", "Exactly 1 runs an enhancement-package build's 60 FPS game logic (read by the code tools/codegen.py generates for that build); a Lite build fixes it to 0.") \
    X("SR_FAST_FORWARD_SPEED", "number", "3", "sched.c", "How many times normal speed fast forward runs at in an Enhanced or Ace run, 2 to 8; a number outside that takes the nearest.") \
    X("SR_FBDIAG", "flag-presence", "off", "hle_display.c", "Prints a FRAMEBUF MISMATCH warning when the presented buffer differs from the GE draw target.") \
    X("SR_FBDUMP", "number", "off", "ge.c,hle_display.c", "Frame count (vcount) from which a framebuffer dump is captured; also enables the GE list snapshot.") \
    X("SR_FBSNAP", "number", "0 (off)", "debug.h,ge.c,hle_display.c", "Takes periodic framebuffer snapshots; a value below 2 selects 40 snapshots, otherwise the value is the snapshot count.") \
    X("SR_FBSNAP_AFTER", "number", "0", "hle_display.c", "Frame count after which framebuffer snapshots begin.") \
    X("SR_FBSNAP_WINDOWS", "list", "unset (no windows)", "hle_display.c", "Comma-separated lo-hi frame ranges (decimal) in which framebuffer snapshots are taken.") \
    X("SR_FIRST_FRAME_DUMP", "flag-presence", "off", "gui.c", "Writes the first presented frame's VRAM to a raw file in the working directory.") \
    X("SR_FLASH0_TEST_CASE", "string", "valid", "hle_thread_selftest.c", "Selects the synthetic flash0 font-test scenario: valid, tampered, missing-manifest, malformed-manifest or unlisted.") \
    X("SR_FLASH0_TEST_ROOT", "path", "unset (test requires it)", "hle_thread_selftest.c", "Synthetic flash0 root directory handed to the flash0 font self-tests.") \
    X("SR_FLIGHT", "string", "unset (flight recorder off)", "flight_recorder.c", "Flight recorder spec of the form classes;limit selecting event classes and a record limit.") \
    X("SR_FLIGHT_OUTPUT", "path", "flight-recorder.json", "flight_recorder.c", "File the flight recorder writes its JSON dump to.") \
    X("SR_FLIGHT_SERVICE", "list", "unset: the service class records every import", "flight_recorder.c", "Comma list of at most 16 import NIDs the flight recorder's service class is limited to.") \
    X("SR_FLIGHT_TRIGGER", "string", "unset: no trigger, recorder behaves as before", "flight_recorder.c", "Flight-recorder stop trigger spec: pc:ADDR, ge-draw:N, watch or checkpoint:KIND:N:AFTER.") \
    X("SR_FONTDIR", "path", "unset", "hle_thread_selftest.c", "Font cache directory; the flash0 self-test sets it to a test cache and restores it.") \
    X("SR_FONTLOG", "flag-presence", "off", "debug.h,flash0_font.c,hle_data.c,hle_font.c,hle_system.c", "Enables font and flash0 font-serving diagnostic logging to stderr.") \
    X("SR_FPS_CAP", "number", "native scanout rate (also for empty or 'native')", "gui.c", "Caps presented frames per second; values above 240 clamp to 240, 0 is accepted, invalid text uses native.") \
    X("SR_FSDIR", "path", "fs", "hle_host.c,hle_io.c,hle_thread_selftest.c", "Legacy flat Memory Stick folder; an ms0: read-open miss imports a file found there into memstick, and self-tests save and restore it.") \
    X("SR_FULLSCREEN", "flag-nonzero", "off (windowed)", "gpu_sdl3vk/sdl3vk.c", "When nonzero, the presenter asks SDL for desktop fullscreen before creating the Vulkan surface. Android is always fullscreen (immersive), whatever the value.") \
    X("SR_GAME_LANGUAGE", "string", "unset: English", "hle.c", "PSP language ID (0 to 11) when the system registry has no saved language.") \
    X("SR_GAME_TITLE", "string", "unset (default window caption)", "recomp.h", "Title text for the window caption and pause overlay, sanitized before use; set by the launcher.") \
    X("SR_GEDUMP", "flag-presence", "off", "ge.c,hle.c", "Enables GE display list dump logging and framebuffer snapshots.") \
    X("SR_GELOG", "flag-presence", "off", "debug.h,ge.c,hle.c,hle_ge.c", "Enables GE command-list logging, including a message when a GE stall address is reached.") \
    X("SR_GEMAT", "flag-presence", "off", "ge.c", "When set, prints the world and view matrices of the first 16 primitives to stderr.") \
    X("SR_GEMATW", "flag-presence", "off", "ge.c", "Traces the first 120 GE matrix register writes to stderr.") \
    X("SR_GESCENE", "number", "unset (no dump)", "ge.c", "GE frame number whose scene records (one per PRIM: identity, state, model-space vertices) are dumped to SR_GESCENE_DIR.") \
    X("SR_GESCENE_DIR", "path", "unset (scene dump refused)", "ge.c", "Output directory for the SR_GESCENE dump, gescene_f<frame>.bin.") \
    X("SR_GESIGNALLOG", "flag-presence", "off", "ge.c", "Logs the first few GE signal command occurrences per behavior to stderr.") \
    X("SR_GESTAT", "flag-presence", "off", "ge.c", "Prints per-frame GE statistics once per 60-vblank window to diagnose culled or rejected geometry.") \
    X("SR_GEUNK", "flag-nonzero", "on", "ge.c", "Unhandled GE commands are reported once each unless this is set to 0.") \
    X("SR_GEWATCH", "flag-presence", "off", "debug.h,ge.c,hle_display.c", "Logs GE primitive details and interleaves present lines with GE list lines to expose draw order.") \
    X("SR_GEWATCH_AFTER", "number", "0", "ge.c,hle_display.c", "Frame number from which SR_GEWATCH GE and present watch output starts.") \
    X("SR_GEWATCH_LIMIT", "number", "240", "ge.c", "Maximum number of GE watch trace lines; a non-positive value falls back to 240.") \
    X("SR_GE_ARM_RECT", "list", "unset", "debug.c,ge.c", "Comma list x0,y0,x1,y1 giving a rectangle that arms GE last-writer tracking.") \
    X("SR_GE_CAPTURE_EXIT", "flag-nonzero", "off", "ge.c", "Exits the run once the armed GE capture has been written.") \
    X("SR_GE_CAPTURE_FRAME", "number", "unset (no capture)", "ge.c", "Selects the GE frame number to capture.") \
    X("SR_GE_CAPTURE_MIN_PRIMS", "number", "1", "ge.c", "Minimum primitive count a frame needs before the GE capture is written.") \
    X("SR_GE_CAPTURE_PATH", "path", "logs/ge_capture.ngef", "ge.c", "Output file path for the GE command capture.") \
    X("SR_GE_CPU_PROFILE", "flag-nonzero", "off", "ge.c", "Enables CPU-side GE profiling counters; SR_GPU_CPU_PROFILE also enables it.") \
    X("SR_GE_ENQUEUE_TRACE", "flag-presence", "off", "hle_route.c", "Enables tracing of GE list enqueue calls in the route code.") \
    X("SR_GE_ENQUEUE_TRACE_WINDOWS", "list", "unset: trace off", "hle_ge.c", "Comma-separated FIRST-LAST ranges of GE enqueue ordinals to trace; an invalid value disables the trace.") \
    X("SR_GE_LIST_WINDOW_DISABLE", "flag-nonzero", "off (list window enabled)", "ge.c", "When nonzero, the GE reads every display-list word in VRAM with its own checked load instead of one check per window of words.") \
    X("SR_GE_PRIM_CALIBRATION", "flag-nonzero", "off", "ge.c", "Enables primitive-profile calibration when primitive profiling is on.") \
    X("SR_GE_PRIM_PROFILE", "flag-nonzero", "off", "ge.c", "Enables the GE primitive profile, which also reads SR_GE_PRIM_CALIBRATION.") \
    X("SR_GE_PRIM_PROFILE_STRIDE", "number", "512", "ge.c", "Sampling stride for the GE primitive CPU profile.") \
    X("SR_GE_REPLAY_WALL_PROFILE", "flag-nonzero", "off", "ge_replay.c", "Enables wall-clock phase profiling of GE replay; SR_GPU_CPU_PROFILE also enables it.") \
    X("SR_GE_STRIP_CACHE_DISABLE", "flag-nonzero", "off (strip cache enabled)", "ge.c", "When nonzero, disables the GE strip cache.") \
    X("SR_GE_THREAD", "string", "off (enabled only when exactly \"1\")", "hle_ge.c", "Set to 1 to run display lists on a host thread of their own in a paced run (developer switch, #4276).") \
    X("SR_GE_TIMING", "string", "off (enabled only when exactly \"1\")", "hle.c", "Set to 1 to turn on the measured GE time model and print a GE_TIMING banner.") \
    X("SR_GE_TRANSITION_TRACE", "path", "off", "ge.c", "Writes a GE transition trace to this file; 1 uses a default log path and 0 or empty disables it.") \
    X("SR_GE_VERTEX_CACHE_DISABLE", "flag-nonzero", "off (vertex cache enabled)", "ge.c", "When nonzero, disables the GE per-draw transformed-vertex cache.") \
    X("SR_GLYPHS", "string", "unset", "ace.c", "Retired (sharp game text is the SR_ACE line's glyphs=on key): any non-empty value refuses the run at start with a line that names the key.") \
    X("SR_GPU_CAPTURE_TERMINAL_CASE", "string", "unset: lifecycle self-test runs", "gpu_sdl3vk/sdl3vk.c", "Names a terminal-fault case for the GPU capture self-test; when set, the lifecycle self-test is skipped.") \
    X("SR_GPU_COHERENCE_CASE", "string", "unset (run all cases)", "gpu_sdl3vk/ge_gpu.c", "Restricts the GPU coherence self-test to one case; scaled-upload, mip-lod or readback-rows.") \
    X("SR_GPU_CPU_PROFILE", "flag-nonzero", "off", "ge.c,ge_replay.c,gpu_sdl3vk/ge_gpu.c", "Enables CPU-side profiling of GPU and GE replay paths, with wall-phase stats in replay.") \
    X("SR_GPU_DEPTH_REF", "path", "unset (no reference check)", "gpu_sdl3vk/ge_gpu_selftest.inc", "Reference file for the coherence self-test's host-depth case: a depth=32-off run writes its depth readback hash, a depth=32 run at the same scale checks it.") \
    X("SR_GPU_DST_READ", "string", "unset (the interlock where the device has it, else the snapshot)", "gpu_sdl3vk/sdl3vk.c", "Destination-read path (snapshot or interlock) of shader blends and stencil; a path the device lacks is refused, an unknown value gets the default.") \
    X("SR_GPU_DYNAMIC_STATE", "string", "on for NVIDIA's own, Intel's Windows and Mesa's software driver", "gpu_sdl3vk/sdl3vk.c", "1 sets blend, culling and depth while recording as far as a device can, so states share pipelines; depth: culling and depth alone; 0: one per state (#4076).") \
    X("SR_GPU_GE", "flag-nonzero", "off (software GE)", "gui.c", "Enables the GPU GE renderer when set to a non-empty value other than 0.") \
    X("SR_GPU_KILL_VARIANTS", "string", "off", "gpu_sdl3vk/ge_gpu.c", "Set to exactly 1 to draw a batch whose PSP state can drop no pixel with a pipeline whose shader has no discard (#2578).") \
    X("SR_GPU_LIVE_SCALE_REF", "path", "unset (the live-scale cases fail)", "gpu_sdl3vk/ge_gpu_selftest.inc", "Prefix of the coherence self-test's live-scale reference files: live-scale-ref writes PREFIX.sN at fixed scale N, live-scale checks against them.") \
    X("SR_GPU_LOG", "flag-nonzero", "off", "gpu_sdl3vk/ge_gpu.c", "Enables verbose logging in the Vulkan GE backend and also turns on its statistics.") \
    X("SR_GPU_NORTT", "flag-nonzero", "off", "gpu_sdl3vk/ge_gpu.c", "When nonzero, changes how a texture sourced from a render target is bound in the GPU path.") \
    X("SR_GPU_NO_PREWARM", "string", "off", "gpu_sdl3vk/ge_gpu.c", "Set to exactly 1 to keep SR_GPU_PREWARM off whatever it says (#2578).") \
    X("SR_GPU_PIPELINE_CACHE", "string", "on", "gpu_sdl3vk/ge_gpu.c", "Vulkan GE pipeline cache in <data root>/cache/gegpu: unset, empty, 1 or on keeps it; 0 or off turns it off; another value is refused (no cache).") \
    X("SR_GPU_PRESENT_DBG", "flag-presence", "off (first 3 early exits still logged)", "gpu_sdl3vk/ge_gpu.c", "Logs every GPU present call and every early-exit decline to stderr.") \
    X("SR_GPU_PREWARM", "string", "off", "gpu_sdl3vk/ge_gpu.c", "Set to exactly 1 to keep the title's pipeline keys beside the pipeline cache and make those pipelines on a worker at the next start.") \
    X("SR_GPU_READBACK_FULL", "flag-nonzero", "off (only the rows guest memory keeps are copied)", "gpu_sdl3vk/ge_gpu.c", "When enabled, a readback to guest memory copies the whole scaled target, the reference path for the narrowed copy.") \
    X("SR_GPU_SCALE", "number", "1 (falls back to SR_RESOLUTION_SCALE)", "gpu_sdl3vk/ge_gpu.c", "Internal render scale multiplier for the GPU GE renderer.") \
    X("SR_GPU_SOFT_SHADOW_REF", "path", "unset (no reference check)", "gpu_sdl3vk/ge_gpu_selftest.inc", "Reference file for the coherence self-test's soft-shadow case: the run without the key writes it, the runs with it at the same scale and xBRZ factor check it.") \
    X("SR_GPU_SPECIAL_PIPELINES", "string", "on", "gpu_sdl3vk/ge_gpu.c", "Makes a pipeline of psp.frag for each draw state: 1 or unset on a worker while the general one draws, 2 at the first draw (self-tests), 0 none.") \
    X("SR_GPU_SSAA_REF", "path", "unset (no reference check)", "gpu_sdl3vk/ge_gpu_selftest.inc", "Reference file for the coherence self-test ssaa-edge case: a run without supersampling writes it, a supersampled run at that scale checks it.") \
    X("SR_GPU_STARTUP_CHECK", "string", "off", "gpu_sdl3vk/ge_gpu.c", "1 compares six small GPU draws with ge.c's result before the first frame; a wrong one leaves the run to the software renderer. fail pretends one.") \
    X("SR_GPU_STATS", "flag-nonzero", "off", "gpu_sdl3vk/ge_gpu.c,gui.c", "Prints Vulkan GE backend statistics, with a line for each accepted present that handed primitives to the software rasterizer and their totals at shutdown.") \
    X("SR_GPU_SUBMIT_BATCH", "number", "SUBMIT_BATCH_MAX", "gpu_sdl3vk/ge_gpu.c", "Number of GPU ops per submit batch; values outside 1 to the maximum are ignored.") \
    X("SR_GPU_SYNC_SUBMIT", "flag-nonzero", "off (asynchronous submit)", "gpu_sdl3vk/ge_gpu.c", "When enabled, GPU command submission is synchronous instead of asynchronous.") \
    X("SR_GPU_TEX_SHADOW_DISABLE", "flag-nonzero", "off (texture shadow enabled)", "gpu_sdl3vk/ge_gpu.c", "Disables the GPU texture shadow when set to a non-empty value other than 0.") \
    X("SR_GPU_TIMESTAMPS", "flag-nonzero", "off", "gpu_sdl3vk/ge_gpu.c,gpu_sdl3vk/sdl3vk.c", "Times GE command buffers by op kind and the presentation blit with GPU timestamp queries (GEGPU_TS lines, SR_PERF_FRAMES gpu_* columns).") \
    X("SR_GPU_TNL", "string", "off", "ge.c", "Set to exactly 1 to hand eligible transform-mode triangles to the GPU backend for vertex transform.") \
    X("SR_GPU_TWIN_CAPTURE", "string", "unset (captures follow the shown image)", "ge.c,gpu_sdl3vk/ge_gpu.c", "Set to authentic to make the presenter show, and so capture, the authentic image while the host twin is on.") \
    X("SR_GPU_TWIN_COLOR", "string", "off", "ge.c,gpu_sdl3vk/ge_gpu.c", "Overrides the player's Full 32-bit colour in both renderers, Ace Mode only: 1 full colour, native authentic colour, 0 or off none; others refused.") \
    X("SR_GPU_TWIN_DUMP", "path", "unset (no dump)", "gpu_sdl3vk/ge_gpu_selftest.inc", "File prefix where the coherence self-test's twin-scene case writes each shown frame as raw RGBA.") \
    X("SR_GPU_TWIN_REF", "path", "unset (no reference check)", "gpu_sdl3vk/ge_gpu_selftest.inc", "Reference file for the coherence self-test's twin cases: a twin-off run writes it, a twin-on run at the same scale checks it.") \
    X("SR_GPU_XFER_RING_KB", "number", "built-in default ring size", "gpu_sdl3vk/ge_gpu.c", "Transfer ring size in KiB (0 disables, above 65536 ignored).") \
    X("SR_GUEST_MEMORY_CHANNEL", "string", "unset", "gui.c", "Optional local shared guest-memory channel set by the player for a vblank-synchronized host read callback.") \
    X("SR_HDR", "string", "off", "gpu_sdl3vk/sdl3vk.c", "HDR10 output: white in cd/m2 (80 to 500), or off. Enhanced and Ace only, on a display that offers HDR10; the picture stays SDR below that white.") \
    X("SR_HEADLESS", "flag-nonzero", "off", "audio_sdl3.c,gui.c,sched.c", "Marks the run headless: silent audio, headless presenter and no pause UI (audio check wants exactly 1).") \
    X("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES", "string", "unset (off)", "cheats.c,gui.c,sched.c", "Requests the headless presented-frames acceptance checkpoint; any non-empty value enables it. Cheats are refused for such a run.") \
    X("SR_HEAP_BASE", "number", "first page-aligned address after the loaded image", "hle.c", "Hexadecimal base address for the user heap partition.") \
    X("SR_HEAP_DIAG", "flag-presence", "off", "recomp.c", "When set, prints live heap blocks and rejected foreign frees to stderr.") \
    X("SR_HEAP_REUSE_OFF", "flag-presence", "off (heap free-list reuse enabled)", "recomp.c", "Disables guest heap block reuse so free is a no-op, restoring bump-only allocation.") \
    X("SR_HEAP_WATCH", "flag-presence", "off", "recomp.c", "Tracks first writes to freed allocator headers and reports them to stderr.") \
    X("SR_HIGH_CONTRAST_FOCUS", "string", "Automatic (system setting)", "gui.c,overlay/overlay_host.c", "Player's high-contrast focus choice for the in-game UI, falling back to the platform preference.") \
    X("SR_HLELOG", "flag-presence", "off", "debug.h,hle.c", "Enables general HLE call logging.") \
    X("SR_HLE_DIAGNOSTICS", "flag-presence", "off", "title_config.c", "When set, enables HLE diagnostics if the title config has a valid diagnostics profile.") \
    X("SR_HOST_TIME_ZONE", "string", "unset (time zone keeps its seed)", "hle.c", "Host time zone as <minutes>,<0|1> (offset and daylight flag); invalid values are ignored with a message.") \
    X("SR_HUD", "flag-nonzero", "off", "gpu_sdl3vk/sdl3vk.c,perf.c", "Enables the developer HUD and performance counters when set to a non-empty value other than 0.") \
    X("SR_IDENTITY_SEED", "string", "nakagawa-deterministic-profile-v1", "hle.c", "Seed for the synthetic WLAN MAC and OpenPSID of a fresh profile under SR_DETERMINISTIC_CLOCK=1; ignored otherwise.") \
    X("SR_INLOG", "flag-presence", "off", "debug.h,gpu_sdl3vk/sdl3vk.c,hle_input.c", "Logs controller input: published button changes in the SDL backend and HLE input calls.") \
    X("SR_INPUT_PROFILE", "path", "unset", "core/nk_input_profile.c", "Older name of NK_INPUT_PROFILE, read only when that one is unset or empty.") \
    X("SR_IOLOG", "flag-presence", "off", "debug.h,hle_data.c,hle_io.c", "When set, logs file I/O operations to stderr and enables the file-system debug category.") \
    X("SR_LAUNCHER_DISPLAY_BOUNDS", "list", "unset (primary display)", "gpu_sdl3vk/sdl3vk.c,gui.c", "Display bounds as x,y,w,h used to open the launcher window on a chosen display.") \
    X("SR_LOADSTATE", "path", "unset (no state is loaded)", "cheats.c,replay_checkpoint.c", "Loads a save state (#2146): the run replays it, checks the guest state at its frame, prints a LOADSTATE_ verdict and goes live; needs SR_DETERMINISTIC_CLOCK=1.") \
    X("SR_LOCAL_PLAY_HOST", "string", "unset (not hosting)", "hle_network.c", "Local play: address/prefix this game hosts on (the address in SR_ADHOC_SERVER); empty: nothing listens.") \
    X("SR_LOOSE_CONTENT_ROOTS", "list", "unset (no loose content roots)", "hle_thread_selftest.c", "Serialized list of extra loose-content root directories bound alongside the primary root.") \
    X("SR_LOW_LATENCY", "string", "off", "gpu_sdl3vk/sdl3vk.c", "Low latency: on skips a frame when frames stay queued for a VSync display (Enhanced and Ace only, VK_KHR_present_wait); measure only counts them; off.") \
    X("SR_MASTER_VOLUME", "number", "100", "audio_sdl3.c", "Master audio volume as a percentage, converted to a gain by the audio backend.") \
    X("SR_MEMSTICK", "path", "memstick", "hle_thread_selftest.c,vfs_path.h", "Host directory that serves as the guest ms0: memory stick root.") \
    X("SR_MISS_SEEDS", "path", "unset (no file written)", "perf.c", "File to which the run's distinct dispatch-miss targets are written at exit, one guest address per line, for tools/miss_seeds.py.") \
    X("SR_MMCSS", "string", "empty or 1 (on)", "sched.c", "Windows, paced runs: empty or 1 puts the scheduler thread in the MMCSS task Games, except while it needs most of a core; anything else keeps it out.") \
    X("SR_MODS", "string", "unset (no mods)", "hle_io.c,iso_mods.c", "The mods that are on, by folder name below SR_MODS_DIR, separated by a slash, the uppermost first; their files are read in place of the disc's (#6047).") \
    X("SR_MODS_DIR", "path", "unset (no mods)", "iso_mods.c", "Folder that holds the game's mods, each a folder with files under the disc's own paths.") \
    X("SR_MODULE_DIR", "path", "place_game_here/EXTRACTED/decrypted", "hle_kernel_module.c,hle_thread_selftest.c", "Directory holding the decrypted guest modules the runtime loads.") \
    X("SR_MOVIE_CAPTIONS", "path", "unset", "gui.c", "The user's caption file for movies, read when the SR_ACE line carries captions=on; presentation only.") \
    X("SR_MOVIE_UPSCALE", "string", "off", "gui.c", "Movie upscaler for movie frames (CPU-presented, or GE frames showing a decoded movie): off, fsr1 or anime4k (Anime4K CNN x2, then FSR 1); presentation only.") \
    X("SR_MPEGAV", "flag-presence", "off", "hle.c", "Enables MPEG/PSMF audio-video sync logging (also enabled by SR_MPEGLOG).") \
    X("SR_MPEGLOG", "flag-presence", "off", "debug.h,h264_ffmpeg.c,h264_mf.c,hle.c,hle_mpeg.c,mpeg.c", "Enables MPEG and H.264 decoder diagnostic logging in the video and MPEG HLE code.") \
    X("SR_MSGLOG", "flag-presence", "off", "hle_kernel_sync.c", "When set, logs message pipe creation and calls to stderr.") \
    X("SR_NAN_TRAP_CONTEXT", "flag-nonzero", "off", "debug.c", "Dumps scheduler CPU state and guest memory context when a NaN trap fires.") \
    X("SR_NAN_TRAP_LIMIT", "number", "SR_NAN_TRAP_DEFAULT_LIMIT", "debug.c", "Limit for the NaN trap, accepted from 0 to 1000000; invalid values are rejected.") \
    X("SR_NICKNAME", "string", "unset: the neutral Player", "hle.c", "Player-chosen console nickname, served as /CONFIG/SYSTEM/owner_name if valid (1 to 32 UTF-8 bytes, no control characters, not all spaces), else Player, logged.") \
    X("SR_NIDLOG", "flag-presence", "off", "debug.h,hle.c", "Logs each HLE call by NID; read once per process.") \
    X("SR_NO2DZ", "flag-presence", "off", "ge.c", "When set, disables the depth test for through-mode (2D) primitives.") \
    X("SR_NOATEST", "flag-presence", "off", "ge.c", "Skips the GE alpha test so every fragment passes.") \
    X("SR_NOBILINEAR", "flag-presence", "off", "ge.c", "Forces nearest-texel sampling in the software GE instead of bilinear filtering.") \
    X("SR_NOCULL", "flag-presence", "off", "ge.c,gpu_sdl3vk/ge_gpu.c", "Disables back-face culling in the software and Vulkan GE paths.") \
    X("SR_NOFOG", "flag-presence", "off", "ge.c", "When set, disables fog in the GE rasterizer.") \
    X("SR_NOH264", "flag-presence", "off (hardware or library H.264 decoder used when available)", "h264_ffmpeg.c,h264_mf.c,h264_null.c", "Disables the platform H.264 decoder backends so decoder creation fails.") \
    X("SR_NOINPUT", "flag-presence", "off", "hle_route.c", "Treats input as already present so the route does not wait for pad input.") \
    X("SR_NOLIGHT", "flag-presence", "off", "ge.c", "Diagnostic switch read in ge.c that disables lighting in the GE transform path.") \
    X("SR_NOVBPACE", "string", "empty or 0 (paced)", "sched.c", "Value 1 turns vblank pacing off (turbo); empty or 0 keeps pacing; anything else is rejected.") \
    X("SR_OFFLINE_FILE", "path", "unset", "core/nk_shared_helpers.c", "The file of the launcher's Go offline: once the run has seen it, it connects to nothing, online or on the home network, until it ends.") \
    X("SR_OORLOG", "flag-presence", "off", "debug.h,recomp.c", "Logs out-of-range guest memory accesses to stderr and enables the memory debug category.") \
    X("SR_OSK_SCRIPT", "path", "unset", "hle_thread_selftest.c,hle_utility.c", "Path to a script of scripted answers for the on-screen keyboard dialog.") \
    X("SR_OSK_TEXT", "string", "unset: on-screen keyboard is answered by a person", "hle_thread_selftest.c,hle_utility.c", "Answers every on-screen keyboard field with this text; CANCEL cancels every field.") \
    X("SR_OUTPUT_RELAY", "string", "unset (boot events also appended to SR_BOOT_EVENT_FILE)", "core/nk_shared_helpers.c", "Set by the player to nakagawa-output-relay-1 when it relays the game's output (#3750): boot events and named stops go to stderr only.") \
    X("SR_PAD", "list", "0x0008 (START)", "debug.h,hle_route.c", "Hex button mask for the automatic input pulse; also enables the input debug category.") \
    X("SR_PADPERIOD", "number", "240", "hle_route.c", "Period in frames of the automatic pad pulse; values of 0 or less use 240.") \
    X("SR_PADSCRIPT", "path", "unset", "core/nk_input_profile.c,hle_route.c,sched.c", "Path to a pad input script loaded by the route code; its presence also affects pause behavior.") \
    X("SR_PADSCRIPT_READ_BUDGET", "number", "1800", "hle_route.c", "Vblank count a pad script may be read for; a value below 1 or not a number is refused.") \
    X("SR_PADSTART", "number", "0", "hle_route.c", "Frame number before which the automatic input pulses are held back.") \
    X("SR_PADWIDTH", "number", "4", "hle_route.c", "Width in frames of each automatic pad pulse; 0 or less disables the pulse.") \
    X("SR_PARTITION_TOP", "string", "unset", "hle.c", "Read with SR_HEAP_BASE when initializing the user memory partition bounds.") \
    X("SR_PAUSE_IN_BACKGROUND", "flag-nonzero", "off", "gpu_sdl3vk/sdl3vk.c", "Nonzero: the pause menu opens once the player is in another window; never in an online session, a driven or recorded run, a hidden window or on Android.") \
    X("SR_PAUSE_SCRIPT", "string", "unset: no pause script", "sched.c", "Pause script of <vcount>:<host_ms>[:user] entries separated by commas; an invalid value exits with an error.") \
    X("SR_PCSAMPLE", "flag-presence", "off", "sched.c", "When set, enables scheduler PC sampling.") \
    X("SR_PERF", "flag-nonzero", "off", "perf.c", "Enables runtime performance counters with stderr reporting; an explicit 0 also keeps CSV/JSON output off.") \
    X("SR_PERF_AB", "string", "unset", "perf.c", "ge.vertex_cache enables alternating reference/optimized software GE arms in SR_PERF_WINDOWS.") \
    X("SR_PERF_CSV", "path", "unset (no CSV)", "perf.c", "File the performance counters are written to as CSV; setting it enables perf collection.") \
    X("SR_PERF_FRAMES", "path", "unset: no per-frame file", "perf.c", "File that gets one CSV row per new game frame: its host work, wall time and the cost by area; setting it enables perf collection.") \
    X("SR_PERF_JSON", "path", "unset: no JSON performance file", "perf.c", "File path to which the performance recorder writes its JSON report.") \
    X("SR_PERF_RUN_ID", "string", "unset", "perf.c", "Unique opaque run ID for SR_PERF_WINDOWS, matched against stderr and the JSON summary.") \
    X("SR_PERF_WINDOWS", "string", "unset", "perf.c", "Comma-separated begin-end route step ordinal pairs for load and A/B measurement. Requires a JSON output and a run ID.") \
    X("SR_PICTURE", "string", "off", "gui.c", "Brightness, contrast, saturation, gamma and glow of the window's picture as name=percent parts, or off. Enhanced and Ace only; bad values are refused.") \
    X("SR_PIXWHO", "list", "unset", "ge.c", "Comma pair x,y selecting a pixel whose writers are reported.") \
    X("SR_PPM_DUMP", "path", "unset (no dump)", "driver.c", "Output file path for a 64x64 PPM dump of the framebuffer at exit.") \
    X("SR_PRESENT_SCALING", "string", "sharp", "gpu_sdl3vk/sdl3vk.c", "Present scaling mode: sharp, integer or bilinear; unknown values warn and use sharp.") \
    X("SR_PRESENT_TRACE", "flag-presence", "off", "gui.c,hle_display.c", "Emits a boot event for each presented frame on the offscreen sink and traces display presents.") \
    X("SR_PRESENT_UPSCALE", "string", "off", "gui.c", "Presentation upscaler: off or fsr1 (AMD FSR 1 EASU + RCAS to the picture's place in the window; presentation only). Unknown values warn, stay off.") \
    X("SR_PROFILE", "flag-nonzero", "off", "recomp.c", "When set and not 0, enables hot-path profiling with a dump at exit.") \
    X("SR_PROFILE_DUMP_VBLANKS", "number", "0 (no periodic dump)", "hle_display.c", "Dumps the profile every N vertical blanks.") \
    X("SR_PSMF_MEDIA_DEBUG", "flag-presence", "off", "psmf_media_selftest.c", "Prints media chain counters in the PSMF media selftest.") \
    X("SR_PSMF_SELFTEST_DEBUG", "flag-presence", "off", "psmf_producer_selftest.c", "Makes the PSMF producer self-test print extra statistics lines to stderr.") \
    X("SR_QUIET", "flag-nonzero", "off", "driver.c", "When nonzero, redirects stdout and stderr to the null device.") \
    X("SR_REAL_MODULE_START", "string", "unset (libfont and runtime-placed modules the host does not serve)", "hle_kernel_module.c,hle_thread_selftest.c", "own also starts and stops the game's own scePsmfPlayer, scePsmf and sceMpeg at a fixed address; 1 allows every start, 0 none; others warn and use the default.") \
    X("SR_RECORD", "path", "unset (no recording)", "cheats.c,replay_checkpoint.c", "Records the run (checkpoints, pad samples, keyboard and dialog answers) to this file for SR_REPLAY; needs SR_DETERMINISTIC_CLOCK=1.") \
    X("SR_RECORD_PLAYED", "string", "empty (off)", "gui.c,replay_checkpoint.c", "1 when a person plays the run SR_RECORD records: window dialogs wait for them, the game runs at its own speed and keeps the real date; needs SR_RECORD.") \
    X("SR_REDUCE_MOTION", "string", "Automatic (system setting)", "gui.c,overlay/overlay_host.c", "Player's Reduce motion choice for the overlay, falling back to the platform preference.") \
    X("SR_RENDER_SCALE_NOT_KEPT", "flag-nonzero", "off (the launcher keeps it)", "gui.c", "Set while the launcher's Performance mode is on: a render scale picked in the pause menu is for this run only, so its row does not say it is saved.") \
    X("SR_REPLAY", "path", "unset (no replay)", "cheats.c,replay_checkpoint.c", "Replays an SR_RECORD file in a fresh run, checking each checkpoint; prints one REPLAY_ verdict and goes live when used up.") \
    X("SR_REPLAY_CHECKPOINTS", "path", "unset (no checkpoints)", "replay_checkpoint.c", "Writes digests of the threads, scheduler, VRAM and RAM every N vblanks to this file; tools/nkstate.py ckpt-diff names where two runs split.") \
    X("SR_REPLAY_CHECKPOINT_EVERY", "number", "60", "replay_checkpoint.c", "Vblanks between checkpoints for SR_REPLAY_CHECKPOINTS and SR_RECORD, 1..100000; another value stops the run.") \
    X("SR_RESOLUTION_SCALE", "number", "1", "gpu_sdl3vk/ge_gpu.c", "Internal render scale for the Vulkan GE backend; SR_GPU_SCALE is read first as the other spelling.") \
    X("SR_ROUTE_LEARN", "flag-presence", "off", "hle_route.c", "When set, enables route learning mode in the input route code.") \
    X("SR_ROUTE_NO_EXIT", "flag-presence", "off (route failure exits the process)", "hle_route.c", "Keeps the process running instead of exiting after a route failure report.") \
    X("SR_RTRACE", "flag-presence", "off", "ge.c", "Enables the GE rendering trace, with its frame budget set by SR_RTRACE_FRAMES.") \
    X("SR_RTRACE_FRAMES", "number", "2", "ge.c", "Number of frames traced per window when SR_RTRACE is set; a non-positive value gives 2.") \
    X("SR_SAMPLE_OUT", "path", "samples.csv", "hle_route.c", "Output CSV file for state samples taken by the sampling route.") \
    X("SR_SAMPLE_SPEC", "path", "unset (no state sampling)", "hle_route.c", "Path of a spec file listing guest state samples to take.") \
    X("SR_SASLOG", "flag-presence", "off", "hle_audio.c", "Enables SAS audio diagnostic logging.") \
    X("SR_SAVEDATA_LIST_SELECT", "string", "unset: the user picks from the list", "savedata.c", "Save name to choose automatically in the savedata list dialog; CANCEL cancels it.") \
    X("SR_SAVESTATE_AT", "list", "unset (F2 only)", "replay_checkpoint.c", "Up to 8 ascending VBLANK numbers, comma-separated, at which the run saves a state as F2 does; needs SR_SAVESTATE_DIR.") \
    X("SR_SAVESTATE_DIR", "path", "unset (save states off)", "cheats.c,replay_checkpoint.c", "Folder save states are written to (#2146): the run keeps its recording from boot and F2 saves <disc>.nkstate there; needs SR_DETERMINISTIC_CLOCK=1.") \
    X("SR_SAVES_CLAIMS", "path", "unset: no names are recorded", "hle_data.c", "The game's saves claims record, set by the launcher: the savedata game names of saves it wrote and new ms0: files outside PSP/SAVEDATA it creates.") \
    X("SR_SMART_2D", "string", "unset", "ace.c", "Retired (the smart 2D filter is the SR_ACE line's smart2d=on key): any non-empty value refuses the run at start with a line that names the key.") \
    X("SR_STALE_DETECT", "flag-nonzero", "off", "stale_code.c", "When nonzero, enables stale translated-code detection.") \
    X("SR_STATLOG", "flag-presence", "off", "debug.h,hle_io.c", "Logs memory stick Getstat results to stderr.") \
    X("SR_STOP_AT_FLOOR", "flag-nonzero", "off", "recomp.c", "Stops the run with INTERP_FLOOR_STOP at the first interpreter-floor entry, to show that a route runs only generated code (#3910).") \
    X("SR_STORE_CONTEXT_LIMIT", "number", "1", "debug.c", "Number of store-context entries kept, accepted from 1 to 1024.") \
    X("SR_STORE_CONTEXT_MEM", "string", "unset", "debug.c", "Debug spec naming a register, words and offset of memory to store as context, parsed with sscanf.") \
    X("SR_STORE_CONTEXT_PC", "number", "unset", "debug.c", "Guest PC (decimal or 0x hex) used as store context for the value watch logging.") \
    X("SR_SYSLOG", "flag-presence", "off", "debug.h,hle.c,sched.c", "Enables system and thread-exit diagnostic logging to stderr.") \
    X("SR_SYSTEM_REGISTRY", "path", "registry/system.json under the app data directory", "hle_data.c", "Overrides the location of the system registry file.") \
    X("SR_TEST_COMPACT_EXIT_DUMP", "string", "unset: the exit-game child runs its usual case", "hle_thread_selftest.c", "Compact-layout self-test switch: scratchpad or swizzled has the exit-game child dump that window with its stack at the window's end.") \
    X("SR_TEST_EXITGAME_ATEXIT", "flag-presence", "off", "hle_thread_selftest.c", "Self-test switch that registers an atexit probe in the exit-game test.") \
    X("SR_TEST_EXITGAME_CHEATS", "path", "unset: the exit-game child loads no cheats", "hle_thread_selftest.c", "Self-test path: the exit-game child starts a cheat that is held and sends stderr to this file, so the test reads the hold counts sceKernelExitGame gives.") \
    X("SR_TEST_EXITGAME_INTERRUPT", "flag-presence", "off", "hle_thread_selftest.c", "Test hook in the HLE thread selftest that clears the current thread when set.") \
    X("SR_TEST_EXITGAME_STATUS", "flag-presence", "off", "hle_thread_selftest.c", "Test hook in the HLE thread selftest: the exit-game child calls sceKernelExitGameWithStatus.") \
    X("SR_TEST_GUEST_MODULE_LOAD", "string", "unset: the test returns immediately", "hle_thread_selftest.c", "Selects the mode of the guest-module-load binding self-test.") \
    X("SR_TEXDUMP", "flag-presence", "off", "ge.c", "When set, enables texture dumping.") \
    X("SR_TEXDUMP_AFTER", "number", "0", "ge.c", "First GE frame from which textures are dumped when SR_TEXDUMP is set.") \
    X("SR_TEX_DUMP", "string", "unset", "gui.c", "1 starts the texture dump with a hand-started Enhanced or Ace run, into <user data>/texdump/<disc ID>; the launcher always masks it.") \
    X("SR_TEX_DUMP_BUDGET_MB", "number", "4096", "gpu_sdl3vk/ge_gpu.c", "Most MiB (1 to 65536) a run's player texture dump writes; the file that would pass it is not written and the dump stops.") \
    X("SR_TEX_DUMP_MAX_FILES", "number", "20000", "gpu_sdl3vk/ge_gpu.c", "Most files (1 to 1000000) a run's player texture dump writes; reaching it stops the dump and the pause menu row says so.") \
    X("SR_TEX_REPLACE", "path", "unset", "gpu_sdl3vk/ge_gpu.c", "Texture pack folder (PPSSPP layout) the Vulkan GE reads when the SR_ACE line carries texpack=on; the launcher always exports it, empty unless the pack is on.") \
    X("SR_TEX_REPLACE_BUDGET_MB", "number", "256", "gpu_sdl3vk/ge_gpu.c", "Host memory, in MiB, for the replacement pack's decoded images; past it the least recently used is dropped.") \
    X("SR_TEX_SCALE", "string", "unset", "ace.c", "Retired (texture scaling is the SR_ACE line's texscale=2..6 key): any non-empty value refuses the run at start with a line that names the key.") \
    X("SR_TEX_SCALE_BUDGET_MB", "number", "512", "gpu_sdl3vk/tex_scale.c", "GPU memory, in MiB, the scaled texture copies may use; past it a texture is drawn unscaled.") \
    X("SR_THLOG", "flag-presence", "off", "debug.h,sched.c", "Enables scheduler and thread logging, including the sched debug class.") \
    X("SR_TOUCH_PAD", "string", "on (Android only)", "gpu_sdl3vk/sdl3vk.c", "0 or off turns the Android on-screen touch pad off: fingers press no PSP buttons and no pad is drawn. Desktop builds route no touch either way.") \
    X("SR_TRACE", "path", "logs/trace_window.txt", "flight_recorder.c", "Output file for the PC trace window; used only when SR_TRACE_PC is set.") \
    X("SR_TRACE_F", "list", "unset", "flight_recorder.c", "Comma list of FPU register indices (0..31) whose absolute value each trace-window record carries.") \
    X("SR_TRACE_LIMIT", "number", "0 (no limit)", "flight_recorder.c", "Records the trace window writes before it completes (base 0); a malformed count refuses the window.") \
    X("SR_TRACE_PC", "string", "unset (no trace window)", "flight_recorder.c", "PC window spec for the trace window recorder, written to the SR_TRACE path.") \
    X("SR_TRACE_V", "list", "unset", "flight_recorder.c", "Comma list of VFPU register indices (0..127) whose absolute value each trace-window record carries.") \
    X("SR_TRACK_LAST_WRITER", "flag-nonzero", "off", "debug.c", "When set and not 0, enables tracking of the last writer of memory words.") \
    X("SR_UI_ROOT", "path", "unset (overlay default)", "gui.c", "Root directory of the overlay UI pages and fonts.") \
    X("SR_UI_TEST_NO_WORKING_FOLDER", "flag-presence", "off", "overlay/overlay_host.c", "Test builds only: the overlay reads no UI font from the working folder, as a release runtime never does.") \
    X("SR_USER_DATA_ROOT", "path", "platform data directory", "hle_host.c,gpu_sdl3vk/pipeline_cache.h", "Absolute directory used as the user data root; an invalid value is refused.") \
    X("SR_VALUE_WATCH_N", "string", "unset", "debug.c", "Value watch slot N (0..15), formatted 0xVALUE,label; reports when the watched value is seen.") \
    X("SR_VBLANK_Q_US", "number", "16000", "sched.c", "Vblank pacing quantum in microseconds.") \
    X("SR_VBLOG", "flag-presence", "off", "debug.h,sched.c", "Enables per-VBLANK scheduler logging.") \
    X("SR_VDUMP", "flag-presence", "off", "ge.c", "Dumps GE vertex data for each vertex type seen.") \
    X("SR_VERIFY", "number", "unset (verify build off)", "verify.c", "Verify build only: checks the first N calls of each translated function against the reference interpreter, then power-of-two counts.") \
    X("SR_VERIFY_CAPTURE", "path", "unset (no captures)", "verify.c", "Verify build only: directory that receives a replayable .nksnap capture of each mismatching call.") \
    X("SR_VERIFY_CAPTURE_MAX", "number", "4", "verify.c", "Verify build only: most captures written per run.") \
    X("SR_VERIFY_EVERY", "number", "unset", "verify.c", "Verify build only: checks every Nth call of each translated function instead of the power-of-two sampler.") \
    X("SR_VERIFY_RANGE", "string", "unset (all functions)", "verify.c", "Verify build only: LO-HI hex address range of function entries that are checked.") \
    X("SR_VERIFY_RATE", "number", "unset (no budget)", "verify.c", "Verify build only: checks per second budget; calls over it are skipped and counted.") \
    X("SR_VERIFY_REPORT", "path", "unset (no report written)", "verify.c", "Verify build only: path of the per-function calls and checks report.") \
    X("SR_VERIFY_STEPS", "number", "1000000", "verify.c", "Verify build only: reference-interpreter step limit for one checked call.") \
    X("SR_VIDEO", "string", "unset: the Vulkan presenter is used", "gui.c,osk_text_entry.c,sched.c", "Selects the presenter: gdi for the Win32 window, offscreen for headless, otherwise Vulkan.") \
    X("SR_VIDEOREC_CODEC", "string", "ffv1", "videorec.c", "Encoder for a recording: ffv1, x264rgb, nvenc (all lossless) or raw (unencoded, no FFmpeg). Another value or an encoder that cannot run refuses the recording.") \
    X("SR_VIDEOREC_DIR", "path", "unset (no recording)", "videorec.c", "Records each VBLANK's presented picture and the mixed audio, on one guest timeline, into this folder. Needs SR_DETERMINISTIC_CLOCK=1; refused without it.") \
    X("SR_VIDEOREC_FFMPEG", "path", "unset (first absolute PATH entry holding ffmpeg)", "videorec.c", "Absolute path of the FFmpeg a recording encodes and muxes with; a path that is not absolute or not an executable file refuses the recording.") \
    X("SR_VIDEOREC_SIZE", "string", "unset (the window's size at the first recorded present)", "videorec.c", "Output size of a recording as WxH (even numbers), independent of the window; the picture is scaled as the window scales it.") \
    X("SR_VIDEOREC_START", "number", "0 (from the first presented picture)", "videorec.c", "VBLANK number a recording starts at; earlier pictures and sound are not recorded.") \
    X("SR_VRAMDUMP", "string", "unset (off)", "hle_display.c", "Selection of VRAM dumps to write; requires SR_VRAMDUMP_DIR to name an output directory.") \
    X("SR_VRAMDUMP_DIR", "path", "unset (VRAM dump refused)", "hle_display.c", "Existing output directory required when SR_VRAMDUMP selects VRAM dumps.") \
    X("SR_VSYNC", "number", "1 (vsync on)", "gpu_sdl3vk/sdl3vk.c", "Set to 0 to request presenting without vsync; unset or non-zero keeps vsync.") \
    X("SR_VULKAN_VALIDATION", "flag-nonzero", "off", "gpu_sdl3vk/sdl3vk.c", "Enables Vulkan validation layers when the value parses as a nonzero integer.") \
    X("SR_WAIT_TIMING", "string", "off (enabled only when exactly \"1\")", "hle_kernel_thread.c", "Fit the four delays and plain semaphore, event flag, mailbox and thread end timeouts to PSP measurements.") \
    X("SR_WAKELOG", "flag-presence", "off", "debug.h,hle.c,sched.c", "When set, logs thread wakeups to stderr and enables the misc debug category.") \
    X("SR_WATCH", "string", "unset (no watch)", "flight_recorder.c", "Memory watch region given as ADDR:LEN.") \
    X("SR_WATCHDOG_EXIT", "number", "0 (disabled)", "hle_display.c", "Aborts after this many vblanks with no new frame when above zero.") \
    X("SR_WATCHPOINTS_FILE", "path", "watchpoints.json", "debug.c", "JSON file listing memory watchpoints to load.") \
    X("SR_WATCH_CONTEXT_FPR", "list", "unset", "debug.c", "Comma pair index,value naming a floating-point register and value for watch context.") \
    X("SR_WATCH_CONTEXT_LIMIT", "number", "1", "debug.c", "Number of context entries kept for a memory watch; accepts 1 to 1024.") \
    X("SR_WATCH_CONTEXT_PC", "number", "unset", "debug.c", "Guest PC (any C integer base, up to 32 bits) used as the watch context.") \
    X("SR_WATCH_N", "string", "unset", "debug.c", "Memory watch slot N (0..15), formatted 0xSTART,0xEND,label.") \
    X("SR_WINDOW_HIDDEN", "flag-nonzero", "off", "core/nk_sdl_startup_win32.c,gpu_sdl3vk/sdl3vk.c,gui.c,osk_text_entry.c,player/player_host.c", "Nonzero: the presenter and GDI windows are made hidden, no native keyboard box opens, and a player message box goes to stderr with its Escape answer instead.") \
    X("SR_WINDOW_REQUIRED", "flag-nonzero", "off: a window launch no presenter could open runs without a window", "gui.c", "Nonzero (the player sets 1): a window launch that no presenter could open stops before the game starts, named window-unavailable (#5083).") \
    X("SR_YIELDLOG", "flag-presence", "off", "sched.c", "Logs the first 200 worker-thread yields to stderr.") \
    X("SteamDeck", "system", "set by Steam on a Steam Deck", "core/nk_platform_posix.c,core/nk_platform_win32.c", "1 on a Steam Deck: nk_platform_device_form then names the device a handheld (#5109).") \
    X("TEMP", "system", "falls back to TMPDIR, then current dir or /tmp", "audio_sdl3.c,profiler_selftest.c", "Host temporary directory used for scratch files by the audio and profiler code.") \
    X("TMPDIR", "system", "unset: falls back to the current directory", "audio_sdl3.c,profiler_selftest.c,vfs_contained_selftest.c", "Host temp directory (after TEMP) where self-tests place their scratch files.") \
    X("USER", "system", "set by the host", "core/nk_platform_posix.c", "POSIX user name the platform layer reports (nk_platform_env_user_name).") \
    X("USERNAME", "system", "set by the host", "core/nk_platform_win32.c", "Windows user name the platform layer reports (nk_platform_env_user_name).") \
    X("USERPROFILE", "system", "set by the host", "core/nk_platform_win32.c", "Windows home folder the platform layer reports (nk_platform_env_home_dir).") \
    X("WINDIR", "system", "set by the host; the usual Windows folder when unset", "core/nk_platform_win32.c", "Windows folder whose Fonts folder is searched for the open-source fallback fonts.") \
    X("XDG_CACHE_HOME", "system", "unset: HOME/.cache", "core/nk_platform_posix.c", "Linux XDG cache base, holding the cache folder.") \
    X("XDG_CONFIG_HOME", "system", "unset: HOME/.config", "core/nk_platform_posix.c", "Linux XDG config base: the older layout's settings folder and the user-dirs.dirs file naming the personal folders.") \
    X("XDG_DATA_HOME", "system", "unset: HOME/.local/share", "core/nk_platform_posix.c", "Linux XDG data base, holding the per-user settings, data and saves folders.") \
    X("XDG_RUNTIME_DIR", "system", "set by the host", "core/nk_platform_posix.c", "Linux folder of the person's session, looked in for the session bus when DBUS_SESSION_BUS_ADDRESS is unset.") \
    X("XDG_STATE_HOME", "system", "unset: HOME/.local/state", "core/nk_platform_posix.c", "Linux XDG state base, holding the logs folder.")

#endif /* NK_ENV_REGISTRY_H */
