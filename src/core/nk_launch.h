/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_LAUNCH_H
#define NK_LAUNCH_H

#include "nk_types.h"
#include "nk_platform.h"
#include "nk_title_manifest.h"
#include "nk_nickname.h"
#include "generated/nk_title_catalog.h"
#include <stdbool.h>

/* One newline-separated selection, from the refusal card through the retry. */
#define NK_LAUNCH_STICK_FOLDERS_CAPACITY 1024u

#define NK_LAUNCH_LOOSE_ROOTS_ENV_CAPACITY \
    (NK_TITLE_MAX_LOOSE_CONTENT_ROOTS * \
     (NK_MAX_PATH * 2 + 512 + NK_TITLE_MAX_LOOSE_CONTENT_EXCLUDES * 241) + 1)

#ifdef __cplusplus
extern "C" {
#endif

/* Windows startup failures, before the first boot event (nk_sdl_startup_win32.c). A text is
 * one of the two errors and then a repair: a game has its own copies of both files. */
#define NK_LAUNCH_EXIT_SDL 10
#define NK_LAUNCH_EXIT_TTF 11
#define NK_SDL_LOAD_ERROR "Windows couldn't load SDL3.dll"
#define NK_TTF_LOAD_ERROR "Windows couldn't load SDL3_ttf.dll"
#define NK_SDL_REPAIR ". Unpack or install Nakagawa again."
#define NK_SDL_REPAIR_GAME " for this game. Rebuild the game."

/* Child process exit codes used by the opt-in headless presentation check.
 * Ordinary guest exits keep their existing status. */
#define NK_LAUNCH_EXIT_ACCEPTANCE_REACHED 42
#define NK_LAUNCH_EXIT_ACCEPTANCE_PRESENTER_UNAVAILABLE 43
#define NK_LAUNCH_EXIT_ACCEPTANCE_NOT_REACHED 44

/* One identity for the launcher and every game it starts (#2006), so the desktop shows
 * them as one app: one taskbar group on Windows, one application on Linux.
 * NK_APP_USER_MODEL_ID is the Windows AppUserModelID; tools/stage_install.py writes it on
 * the shortcuts too, so a pinned shortcut groups with the running windows.
 * NK_APP_DESKTOP_ID is SDL's app identifier (the Wayland app ID and X11 class), the name
 * of the .desktop entry stage_install.py writes. NK_APP_NAME is the display name.
 * The three are defined in nk_platform.h ("The application's identity", #3395), the one
 * place the launcher, the game window (src/rt/gpu_sdl3vk/sdl3vk.c, src/rt/recomp.h) and
 * the Python tools read them from. A renamed build (APP_NAME and APP_ID in the Makefile
 * or CMake) changes them there and nowhere else, so the launcher and the games it starts
 * cannot disagree. */

/* How the child scales game frames into its window (SR_PRESENT_SCALING, issue #1129). */
enum {
    NK_PRESENT_SCALING_SHARP = 0,    /* nearest to the next integer multiple, then linear */
    NK_PRESENT_SCALING_INTEGER = 1,  /* largest integer multiple, letterboxed */
    NK_PRESENT_SCALING_BILINEAR = 2, /* linear fit, as before issue #1129 */
};

/* The presentation upscaler (SR_PRESENT_UPSCALE, #1273). Always exported: "off" for an authentic
   session whatever the setting, so neither the setting nor an inherited value can turn it on
   there; an enhanced or Ace Mode session exports the setting. */
enum {
    NK_PRESENT_UPSCALE_OFF = 0,   /* SR_PRESENT_UPSCALE=off: the frame scaling alone */
    NK_PRESENT_UPSCALE_FSR1 = 1,  /* SR_PRESENT_UPSCALE=fsr1: AMD FSR 1 EASU + RCAS */
};

/* The movie upscaler (SR_MOVIE_UPSCALE, src/rt/gpu_sdl3vk/anime4k_pass.h, #1273 and #2111), exported
   by the same rule: "off" for an authentic session, the setting for any other, never inherited. */
enum {
    NK_MOVIE_UPSCALE_OFF = 0,      /* SR_MOVIE_UPSCALE=off: a movie is enlarged as any frame is */
    NK_MOVIE_UPSCALE_FSR1 = 1,     /* SR_MOVIE_UPSCALE=fsr1 */
    NK_MOVIE_UPSCALE_ANIME4K = 2,  /* SR_MOVIE_UPSCALE=anime4k: Anime4K's CNN x2, then FSR 1 */
};

/* The player's Reduce motion choice, as the runtime's in-game overlay is told it
   (SR_REDUCE_MOTION). SYSTEM, which prepare_session leaves, follows the system's own
   setting, as the launcher's Automatic does. */
enum {
    NK_REDUCE_MOTION_SYSTEM = 0,  /* SR_REDUCE_MOTION=system */
    NK_REDUCE_MOTION_ON = 1,      /* SR_REDUCE_MOTION=on: every transition is a cut */
    NK_REDUCE_MOTION_OFF = 2,     /* SR_REDUCE_MOTION=off */
};

/* High-contrast focus follows the same Automatic/On/Off contract as Reduce motion. */
enum {
    NK_HIGH_CONTRAST_FOCUS_SYSTEM = 0,
    NK_HIGH_CONTRAST_FOCUS_ON = 1,
    NK_HIGH_CONTRAST_FOCUS_OFF = 2,
};

/* The pad button that confirms in the in-game menu, as in the launcher (#2576). The game's own
   buttons and the PSP's dialogs do not follow it. */
enum {
    NK_CONFIRM_BUTTON_SOUTH = 0,  /* SR_CONFIRM_BUTTON=south */
    NK_CONFIRM_BUTTON_EAST = 1,   /* SR_CONFIRM_BUTTON=east */
};

/* Typed runtime provider configuration */
typedef struct {
    int resolution_scale;
    bool render_scale_not_kept; /* exports SR_RENDER_SCALE_NOT_KEPT=1: a scale picked in the pause menu
                                   is for this run only, and its row doesn't say it is saved (#5339) */
    int present_scaling;  /* NK_PRESENT_SCALING_*; prepare_session defaults to SHARP */
    int present_upscale;  /* NK_PRESENT_UPSCALE_*; prepare_session defaults to OFF */
    int movie_upscale;    /* NK_MOVIE_UPSCALE_*; prepare_session defaults to OFF */
    int hdr_nits;         /* SR_HDR: white in cd/m2 for HDR10 output (#2298), 0 off; exported as low_latency is */
    bool low_latency;     /* SR_LOW_LATENCY=on (#2299); always exported, "off" for an authentic session;
                             the launcher's own SR_LOW_LATENCY=measure is kept in any other */
    /* How many times normal speed fast forward runs at (docs/ENHANCEMENT_CONTRACT.md 10.15), 2 to
       8, always exported as SR_FAST_FORWARD_SPEED. prepare_session leaves the default, 3, and any
       other value exports that too. Not on the SR_ACE line: a runtime built before the choice
       refuses a line with a key it does not know, and ignores a variable. */
    int fast_forward_speed;
    int fps_cap; /* -1 = PSP scanout pacing, 0 = uncapped host presentation */
    bool fullscreen;
    bool vsync;
    /* Vulkan experiments (#2578) inherit the environment until explicitly set. */
    bool gpu_kill_variants, gpu_kill_variants_set;
    bool gpu_prewarm, gpu_prewarm_set;
    bool gpu_startup_check, gpu_startup_check_set;
    bool pause_in_background; /* SR_PAUSE_IN_BACKGROUND: the pause menu opens when the player
                                 goes to another window (#5865) */
    bool developer_mode;    /* exports SR_DEVELOPER_MODE=1: the runtime's developer HUD and pages (#314) */
    int reduce_motion;      /* NK_REDUCE_MOTION_*, exported as SR_REDUCE_MOTION for the overlay */
    int high_contrast_focus; /* NK_HIGH_CONTRAST_FOCUS_*, exported as SR_HIGH_CONTRAST_FOCUS */
    int confirm_button;     /* NK_CONFIRM_BUTTON_*, exported as SR_CONFIRM_BUTTON for the overlay */
    bool benchmark_mode;
    bool gui_mode;        /* launch with --gui (interactive GUI) or --sched (headless scheduler) */
    uint32_t headless_accept_presented_frames; /* 0 disables the windowed acceptance checkpoint */
    int master_volume;    /* 0..100 host master gain; prepare_session defaults to 100 so a
                             caller that never sets it keeps full volume, not silence */
    /* Host input profile the child must apply, as an absolute path. The player
       resolves the effective mapping for the disc being launched (its own
       per-title entry when it has one, else the global profile, #520) and hands
       it over as NK_INPUT_PROFILE. Empty leaves the child on its own resolved
       profile path, which is the pre-#520 behaviour. */
    char input_profile_path[NK_MAX_PATH];
    /* Desktop bounds (x, y, w, h) of the display that holds the launcher window,
       exported as SR_LAUNCHER_DISPLAY_BOUNDS so the child opens its window on that
       display (sr_parse_display_bounds in src/rt/recomp.h). A width or height of
       0, as prepare_session leaves it, exports an empty value: the child then
       uses the primary display. */
    int launcher_display_bounds[4];
    /* Ace Mode (src/rt/ace.h): the line the player resolved for this title. The launcher
       exports it as SR_ACE, moving an Automatic selection to SR_ACE_LOAD_AUTO so older
       runtimes still understand the v1 line. Both variables override inherited values.
       prepare_session leaves "off", the authentic run; an empty value exports "off" too.
       With Ace on, ace_report_path names
       the runtime's per-run report (SR_ACE_REPORT, always exported, empty when there is none);
       the player creates its folder. */
    /* SR_ACE, as long as src/rt/ace.h ACE_SPEC_MAX. The core builds without src/rt on its include
       path, so src/player/player_state.c, which fills it and includes both headers, checks the
       two sizes agree at compile time. */
    char ace_spec[384];
    char ace_report_path[NK_MAX_PATH];
    /* The title's texture pack (docs/ENHANCEMENT_CONTRACT.md 10.12), exported as SR_TEX_REPLACE
       only while ace_spec carries texpack=on, and empty otherwise, so an inherited folder can
       never reach a launch. */
    char texpack_dir[NK_MAX_PATH];
    /* The console nickname the player chose (#2197, src/core/nk_nickname.h), always exported as
       SR_NICKNAME so an inherited value cannot name the console. The runtime re-validates it
       and serves NK_NICKNAME_DEFAULT, with a log line, for an empty or invalid value. */
    char nickname[NK_NICKNAME_MAX_BYTES + 1u];
    int game_language;
    bool timing_enabled;
    /* Go offline (#4959) was on when the game was started: it gets no server and no room, whatever
       the fields below say, also when the switch goes off before the game looks for its file. */
    bool offline;
    /* Opt-in ad hoc online play (#1139): off by default. Always exported as SR_ADHOC_ENABLED and
       SR_ADHOC_SERVER (0 and empty when off) so inherited values never enable online play. */
    bool online_play;
    char online_play_server[128]; /* NK_ADHOC_SERVER_MAX_LEN + 1 */
    /* The port offset the relay adds to the game's ports (SR_ADHOC_PORT_OFFSET): 0-65535,
       NK_RELAY_PORT_OFFSET (10000, PPSSPP's) as prepare_session leaves it. A value past 65535
       keeps online play off for the launch. */
    uint32_t online_play_port_offset;
    /* The nickname this launch sends to the server gets Nakagawa's mark (#5842): Online play only,
       never Local play, whose room's address is online_play_server too. Always exported as
       SR_ADHOC_NAME_MARK, 0 unless online play is on for the launch. */
    bool online_play_name_mark;
    /* Whether the game sees PSP and PPSSPP players, online and in Local play (#4952): on as
       prepare_session leaves it. Exported as SR_ADHOC_CROSS_PLAY, empty while online_play is off. */
    bool adhoc_cross_play;
    /* Whether the login may name the game's build (the room tag, #4952), as the answered card says.
       Always exported as SR_ADHOC_ROOM_TAG, 0 unless online_play is on for the launch. */
    bool adhoc_room_tag;
    /* Local play (#4085): when this device hosts, its address and subnet prefix
       ("192.168.1.20/24"), and online_play_server is that address. Always exported as
       SR_LOCAL_PLAY_HOST, empty unless online play is on for this launch and the address is
       the server's and may host, so nothing listens otherwise. Empty when not hosting. */
    char local_play_host[20];
    /* Optional local shared guest-memory channel, empty unless the player enabled
       its per-frame memory service for this launch. It never carries network data. */
    char guest_memory_channel[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    /* Cheats (#2639, src/rt/cheats.h): off as prepare_session leaves it. SR_CHEATS and
       SR_CHEATS_FILE are always exported, 0 and empty while this is off, so an inherited value
       cannot opt a launch in. On, the file is cheats_file when that names one (the player's
       --cheats-file), else cheats/<DISC-ID>.ini under the per-user data directory; the launcher
       does not create, read or check it. A session with an acceptance checkpoint refuses to
       launch with cheats on. */
    bool cheats;
    char cheats_file[NK_MAX_PATH];
    /* The file this run is recorded to while a person plays it (#4969, SR_RECORD_PLAYED in
       src/rt/replay_checkpoint.h), or "" as prepare_session leaves it. A recording has to replay
       without a cheat file or another console, so nk_launch_start refuses it with cheats or
       online play on. */
    char record_path[NK_MAX_PATH];
} NkRuntimeConfig;

typedef struct {
    bool is_elf;
    bool is_psp_container;
    bool entry_in_executable_segment;
    bool has_bss;
    uint32_t load_base;
    uint32_t image_end;
    uint32_t file_backed_end;
    uint32_t bss_start;
    uint32_t bss_end;
    uint16_t program_header_count;
    uint16_t load_segment_count;
} NkLaunchExecutableInfo;

typedef enum {
    NK_LAUNCH_DATA_ROOT_INVALID = 0,
    NK_LAUNCH_DATA_ROOT_NOT_REQUIRED,
    NK_LAUNCH_DATA_ROOT_READY,
    NK_LAUNCH_DATA_ROOT_MISSING
} NkLaunchDataRootStatus;

typedef struct {
    char user_root[NK_MAX_PATH];
    char shipped_root[NK_MAX_PATH];
} NkLaunchEnhancementSources;

typedef struct {
    char executable_path[NK_MAX_PATH];
    char image_path[NK_MAX_PATH];
    /* Promoted staging payload, when the library entry came from the setup
       wizard. This is the source executable, not the generated flat image. */
    char staged_executable_path[NK_MAX_PATH];
    char working_directory[NK_MAX_PATH];
    char iso_path[NK_MAX_PATH];
    char disc_digest[65 + 40 + 8]; /* stamp, SHA-1 and CRC-32, in hex */
    char prepared_root[NK_MAX_PATH];
    char dataroot_path[NK_MAX_PATH];
    /* Resolved, manifest-owned filesystem.loose_content_roots transport for HLE.
       Empty when an older manifest omits the optional binding. */
    char loose_content_roots[NK_LAUNCH_LOOSE_ROOTS_ENV_CAPACITY];
    char font_dir[NK_MAX_PATH];
    /* The root the caller named to nk_launch_prepare_session (a runtime root, a showcase
       root, or the per-user data directory when none was named). It holds the runtime package
       and sets the asset root; it is not where fonts live. */
    char package_root[NK_MAX_PATH];
    NkLaunchEnhancementSources enhancement_sources;
    /* The per-user data directory (the platform's, honouring --user-data-root). It is the one
       font root: the launcher looks for <this>/fonts/v2, and the runtime reads the same cache
       through SR_USER_DATA_ROOT. Filled by nk_launch_prepare_session, whatever package root
       was named. Empty only when the platform cannot resolve a per-user directory. */
    char user_data_root[NK_MAX_PATH];
    bool learn_from_play;
    NkFileLock play_lock;
    char miss_path[NK_MAX_PATH]; /* Private, per run. Empty unless the player opted in. */
    /* Memory Stick root handed to the runtime as SR_MEMSTICK. Resolved by
       nk_launch_prepare_session to a directory that is known to be writable and that
       nk_launch_memstick_root_verdict allows: an explicit SR_MEMSTICK, else for a package
       launch the shared stick, <saves>/Memory Stick (#2744), which nk_launch_start makes ready
       under the stick lock before it spawns (the game's own folder where the game cannot hold
       that lock: shared_stick_deferred), else a developer root. nk_launch_start uses it as it
       is, so a caller does not replace it. Never empty after a successful prepare: the runtime
       must not be told to write saves somewhere it cannot. */
    char memstick_root[NK_MAX_PATH];
    /* The shared stick's saves folder (NK_PATH_SAVES, resolved) when memstick_root is the
       shared stick, "" otherwise: only then does nk_launch_start take the stick lock, run the
       first move and set SR_SAVES_CLAIMS. */
    char shared_stick_saves[NK_MAX_PATH];
    /* A package launch on a platform where the game cannot keep the stick's lock once its
       launcher ends (nk_platform_title_holds_launch_lock false): the game keeps its
       own save folder, as before the shared stick, with the named note SHARED_STICK_DEFERRED,
       so no game ever runs on the shared stick unheld. */
    bool shared_stick_deferred;
    /* <saves>/.nakagawa-stick.lock, held from nk_launch_start until nk_launch_is_running,
       nk_launch_wait_status or nk_launch_stop sees the child end (a stop alone does not free
       it: stop_pending), and dropped on every start
       failure. On POSIX the game also holds it (nk_platform_spawn_locked_process). */
    NkFileLock shared_stick_lock;
    /* The player's version, recorded as written_by when the first move writes the layout
       record; "" records "unknown". */
    char stick_written_by[64];
    /* Called between the first move's groups with the groups done and their total, on the
       thread that runs nk_launch_start; false cancels the move there (SAVES_MOVE_CANCELLED).
       NULL runs the move to its end. The progress log commits each group whole, so a cancel
       or a crash leaves no half-copied unit counted as moved, and the next start resumes. */
    bool (*stick_move_step)(void *context, size_t groups_done, size_t groups_total);
    void *stick_move_context;
    /* "Start without these saves": old folders of <saves> the user chose to leave out, one
       name per line, recorded as left-by-choice before the move is planned again. Only these
       are left out; another folder that cannot move is still named and refused. */
    char stick_leave_out[NK_LAUNCH_STICK_FOLDERS_CAPACITY];
    bool stick_leave_out_unreadable;
    /* After a SAVES_NOT_MOVED refusal of folders that are unreadable or changing: their names,
       one per line, for the card that offers to start without them; "" otherwise. Names only,
       never a path. */
    char stick_move_folders[NK_LAUNCH_STICK_FOLDERS_CAPACITY];
    /* This start set an unfinished first move aside and planned it again
       (MIGRATION_RESTARTED): the old folders no longer matched its frozen plan, or the user
       chose to start without folders that changed during its copy. At most once a start. */
    bool stick_move_restarted;
    /* When this start finished the first move: each save two old folders held with different
       bytes, one line each, "<path on the stick>\t<old folder on the stick>\t<old folder not
       used>\t<its copy's folder in Kept copies>", as many as fit; stick_kept_count counts all of
       them. Two old folders with equal copies share one folder there. Names only. */
    char stick_kept[2048];
    size_t stick_kept_count;
    char title_id[64];
    char disc_id[NK_MAX_DISC_ID_LEN];
    /* PARAM.SFO TITLE of the selected disc; handed to the runtime as SR_GAME_TITLE for the caption
       and the pause overlay's title. */
    char game_title[NK_MAX_TITLE_LEN];
    /* The player's own folder, which holds the UI fonts the pause overlay draws with
       (SR_UI_ROOT). Set by the player after preparation; empty exports an empty value. */
    char ui_root[NK_MAX_PATH];
    char boot_executable[NK_MAX_EXECUTABLE_PATH];
    char selected_executable[NK_MAX_SELECTED_EXECUTABLE_PATH];
    uint32_t base_address;
    uint32_t entry_point;
    /* The enhancement package of the enhanced build this session launches, from
       NkGameEntry.enhancement_package_id; empty for the authentic package. Only
       an enhanced session exports SR_EXPERIMENTAL_60HZ=1, and not one whose build
       carries only a code-hook package (enhancement_hook_only). */
    char enhancement_package_id[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* NkGameEntry.enhancement_hook_only: no timing package in the build. */
    bool enhancement_hook_only;
    bool package_launch;
    /* The final validation's completion digest and runtime source record (#2998),
       saved after a package child starts. Empty until a package has spawned. */
    char package_identity[65];
    char runtime_source_commit[41];
    char runtime_source_origin[16];
    char runtime_source_reason[128];
    bool experimental_package;
    bool showcase_package;
    bool staged_executable_checked;
    NkLaunchExecutableInfo staged_executable_info;

    /* Runtime configuration */
    NkRuntimeConfig config;

    /* Optional player-owned BOOT_EVENT side channel for launch milestones and
       named runtime stops. The player prepares it for every child launch. */
    char boot_event_file_path[NK_MAX_PATH];
    /* The relay that carries the running game's output into that file (#3750), while one
       runs; NULL otherwise. It belongs to the session it was started in: a copy of the
       session shares it, and only nk_launch_output_finish ends it. */
    struct NkOutputRelay *output_relay;
    /* Set by nk_launch_start: the game started, but its runtime cannot hand its output to the
       launcher (NK_OUTPUT_RELAY_VERSION is not in it), as in a package built by an older
       Nakagawa. It writes boot_event_file_path itself, with no size limit. */
    bool output_unbounded;

    /* Live process tracking */
    NkProcessHandle process;
    bool is_running;
    /* nk_launch_stop asked the program to end and it had not ended after the terminate
       wait: is_running stays true, and the process handle and the stick lock are kept, until
       nk_launch_is_running or nk_launch_wait_status sees the end. */
    bool stop_pending;
    int exit_code;
    /* Exact launch-mode evidence recorded while nk_launch_start builds argv. */
    bool argv_has_gui;
    char last_error[2048];
} NkLaunchSession;

/* True when the launcher's executable search can resolve a runtime for `title_id`
 * under the root directory `root`. Requires `title_id` to name a validated
 * catalog entry and probes only that entry's identity-derived candidates (the
 * shared contract in generated/nk_title_catalog.h); an unknown title, or a
 * workspace holding only another title's build, is not "available". This is
 * the same probe used by nk_launch_prepare_session, so UI readiness cannot
 * drift from the eventual launch path. A NULL or empty `root` stands for the
 * per-user data directory (or "." when the platform names none), exactly as
 * it does for nk_launch_prepare_session. */
bool nk_launch_runtime_available(const char *root, const char *title_id);

/* True only when the selected title's identity-matched runtime executable and
 * generated image are both available under `root`. */
bool nk_launch_runtime_package_available(const char *root, const char *title_id);

/* The folder name under <root>/packages of the package `game` selects: its
 * disc ID, or <disc ID>-enhanced-<id> when game->enhancement_package_id names
 * an enhanced build. False when that id is not a valid variant name
 * (nk_title_manifest_enhancement_variant_valid), so no path is ever formed from it. */
bool nk_launch_package_dir_name(const NkGameEntry *game, char *out, size_t out_size);

const char *nk_launch_android_declaration_problem(const char *root, const NkGameEntry *game,
                                                   const NkRuntimePackageInfo *info);

/* Install the selected arm64 PC package for an existing library entry. */
bool nk_launch_import_android_package(const char *inbox, const char *user_data_root,
                                      const NkGameEntry *game, char *reason, size_t reason_size);
/* Replace that entry's installed package with the inbox's once it passes the same check
   (nk_title_manifest_replace_android_package, #4498). */
bool nk_launch_replace_android_package(const char *inbox, const char *user_data_root,
                                       const NkGameEntry *game, char *reason, size_t reason_size);

/* Validate the v1 package discovered for a concrete player library entry: the
 * authentic package, or the enhanced build game->enhancement_package_id names.
 * The root is the per-user data root (or an explicit test/user override). */
NkRuntimePackageStatus nk_launch_validate_runtime_package(
    const char *user_data_root,
    const NkGameEntry *game,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
);

/* Also bind an enhanced package to both of the currently selected source
 * declarations. Call this for launch readiness and before spawning. */
NkRuntimePackageStatus nk_launch_validate_runtime_package_for_launch(
    const char *user_data_root,
    const NkGameEntry *game,
    const NkLaunchEnhancementSources *sources,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
);

/* Resolve the manifest-declared host-data folder using the same prepared,
 * runtime-root, and extracted-ISO locations as launch-session preparation. */
NkLaunchDataRootStatus nk_launch_game_data_root_status(
    const char *runtime_root,
    const NkGameEntry *game,
    char *resolved_path,
    size_t resolved_path_size,
    char *reason,
    size_t reason_size
);

/* The root whose NK_FONT_PROJECT_SUBDIR ("font") folder holds the project's replacement fonts,
 * the folder a launch names as SR_FONTDIR and the player's font status reads (#4012):
 * `asset_root` when <asset_root>/font is a folder, else `bundled_root` when <bundled_root>/font
 * is one. `bundled_root` is the app's bundled-files folder (nk_platform_get_bundled_files_dir:
 * Android unpacks the APK's project fonts to <app files>/font), or NULL where there is none.
 * False, with out_root empty, when neither holds the folder or the root does not fit. */
bool nk_launch_project_font_root(const char *asset_root, const char *bundled_root,
                                 char *out_root, size_t out_size);

/* Stable metadata key for the player's per-title package status cache. False, with
   out_identity emptied, when the entry's iso_path has no terminator within its field or
   names a Windows device: nothing reads that path (nk_launch_validate_runtime_package
   then refuses it by name). */
bool nk_launch_runtime_package_cache_identity(
    const char *user_data_root,
    const NkGameEntry *game,
    char out_identity[65]
);

/* The player's library status memo also follows the live declaration(s). */
bool nk_launch_runtime_package_cache_identity_for_launch(
    const char *user_data_root,
    const NkGameEntry *game,
    const NkLaunchEnhancementSources *sources,
    char out_identity[65]
);

/* Validate a promoted staging EBOOT.BIN against the selected title manifest.
 * Plain ELF32/MIPS files receive full program-header, load-range, entry, and
 * BSS checks. A PSP ~PSP container is recognized as a bounded encrypted/source
 * container; its inner ELF cannot be checked until a lawful decryption phase
 * supplies it. */
NkResult nk_launch_validate_staged_executable(const NkGameEntry *game,
                                              const NkTitleEntry *manifest,
                                              NkLaunchExecutableInfo *out_info,
                                              char *error_message,
                                              size_t error_message_size);

/* Prepare a launch session for the given game entry under the root directory
 * `repo_or_install_root` (a file path is not accepted as an explicit-legacy
 * escape). The session's disc_id/title_id must resolve to ONE agreeing
 * validated catalog entry; the runtime executable and image are resolved only
 * from that entry's identity-derived candidates (no sibling-title or
 * retail-title fallback exists), and a missing runtime or image is an honest
 * fail-closed error. Staged source metadata is validated when present, and
 * the source ISO/data/save roots are resolved before returning NK_OK. An entry
 * whose enhancement_package_id names an enhanced build launches only that
 * build: when it is missing or invalid the preparation fails, and neither the
 * authentic package nor a developer layout is used in its place. */

NkResult nk_launch_prepare_session(
    NkLaunchSession *session,
    const NkGameEntry *game,
    const char *repo_or_install_root
);

/* Where a Memory Stick root candidate came from. */
typedef enum {
    /* SR_MEMSTICK in the launcher's environment: a folder someone named. */
    NK_MEMSTICK_ROOT_EXPLICIT = 0,
    /* A folder inside Nakagawa's own folders: <data folder>/saves/<disc ID> (the per-user,
       portable or --user-data-root data folder), a staged copy's memstick folder, or the
       catalog's memory_stick_root under the install. */
    NK_MEMSTICK_ROOT_DERIVED
} NkMemstickRootOrigin;

typedef enum {
    NK_MEMSTICK_ROOT_ALLOWED = 0,
    /* The top folder of a drive, share or mounted volume. */
    NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT,
    NK_MEMSTICK_ROOT_REFUSED_REMOVABLE,
    NK_MEMSTICK_ROOT_REFUSED_REMOTE,
    /* A CD or DVD drive, or a drive whose type the host could not tell. */
    NK_MEMSTICK_ROOT_REFUSED_OTHER_VOLUME,
    /* No existing folder on the path could be resolved, so it could not be checked. */
    NK_MEMSTICK_ROOT_REFUSED_UNRESOLVED
} NkMemstickRootVerdict;

/* Whether nk_launch_prepare_session lets a Memory Stick root candidate be used, so the runtime
 * never writes saves, its probe file, homebrew files or a game's own ms0: writes and deletes to
 * a real card, a network share or the top of a drive (#3739). `kind` and `is_volume_root` are
 * what nk_platform_volume_info says of the candidate (of its nearest existing folder when it
 * does not exist yet: a folder still to be made is never a volume's top folder); `resolved` is
 * false when nothing on its path could be resolved. A volume's top folder is refused whatever
 * the origin. An explicit SR_MEMSTICK is also refused on a removable, network or other volume
 * and when it cannot be resolved. A derived folder is allowed on any volume: it is a subfolder
 * of the folder the user put Nakagawa or its data in (a portable copy on a USB stick keeps
 * working), and the runtime's ms0: paths cannot leave it. On POSIX the kind is
 * NK_VOLUME_NOT_CHECKED and only a volume's top folder is refused. */
NkMemstickRootVerdict nk_launch_memstick_root_verdict(NkMemstickRootOrigin origin, bool resolved,
                                                      NkVolumeKind kind, bool is_volume_root);

/* Enhanced launches supply the same roots that were used to select the
 * declaration. Preparation copies these for the independent pre-spawn check. */
NkResult nk_launch_prepare_session_with_declarations(
    NkLaunchSession *session,
    const NkGameEntry *game,
    const char *repo_or_install_root,
    const NkLaunchEnhancementSources *sources
);

/* Features absent from a readable executable. Older packages have no feature list. */
enum {
    NK_RUNTIME_CHEATS = 1u, NK_RUNTIME_CHOICES = 2u, NK_RUNTIME_RECORD = 4u,
    NK_RUNTIME_CROSS_PLAY = 8u, NK_RUNTIME_SECOND_STICK = 16u,
    NK_RUNTIME_SHAPE = 32u, NK_RUNTIME_LINES = 64u, NK_RUNTIME_LANGUAGE = 128u,
    NK_RUNTIME_HDR = 256u, NK_RUNTIME_CAPTIONS = 512u, NK_RUNTIME_FF_SPEED = 1024u
};
unsigned nk_launch_runtime_missing(const char *executable_path);

/* Whether the runtime in a package's executable reads the cheats switch (#2639): false for a
 * package built before cheats existed, which nk_launch_start refuses to start with cheats on
 * instead of letting it ignore them silently. True when the file cannot be read. */
bool nk_launch_runtime_reads_cheats(const char *executable_path);
/* The same for recording a run a person plays (#4969): a package built before it ignores the
 * switch that makes the dialogs wait and the game run at its own speed. */
bool nk_launch_runtime_records_play(const char *executable_path);
/* The same for the Cheats panel's saved choices: false for a package built before them, which
 * nk_launch_start refuses to start with cheats on and choices saved for the title. */
bool nk_launch_runtime_reads_cheat_choices(const char *executable_path);
/* The same for the picture shape on the SR_ACE line (wideshape=, #4966): a runtime built before it
 * refuses the whole line, so its game would run with no Enhanced option at all (#5727). */
bool nk_launch_runtime_reads_wide_shape(const char *executable_path);
/* And for the second stick's buttons in the input profile (#1791): a runtime built before them
   refuses a profile that has them, and with it the player's own keys and buttons. */
bool nk_launch_runtime_reads_second_stick(const char *executable_path);
/* The same for smooth lines (lines=, contract 11.3.14). */
bool nk_launch_runtime_reads_smooth_lines(const char *executable_path);
bool nk_launch_play_pending(const char *folder, NkFileLock *lock);
bool nk_launch_play_folder(const char *root, const char *disc_id, char out[NK_MAX_PATH]);
/* The cheat file a launch with cheats on reads for a title when the session names none:
 * <user_data_root>/cheats/<DISC>.ini, or cheats/cheat.db when the title has no file of its own
 * and a database is there. The path of the title's own file is given when neither exists.
 * False, with `out_path` empty, without a data directory or a PSP disc ID, or when the path
 * does not fit. The Cheats panel lists this file. */
bool nk_launch_title_cheats_file(const char *user_data_root, const char *disc_id, char *out_path,
                                 size_t out_size);
/* Where the Cheats panel saves a title's choices (src/core/nk_cheats.h) for one list:
 * <user_data_root>/cheats/<DISC>.db.choices when `cheats_file` (nk_launch_title_cheats_file) is
 * the cheat database, else <DISC>.own.choices, with the disc ID as the package folders spell it
 * (ULUS12345). False, with `out_path` empty, without a data directory or a PSP disc ID, or when
 * the path does not fit.
 *
 * One file for each list, not one file with two parts (#5897): a choice is a cheat's name and
 * codes, so in a shared file a cheat that stands in both lists could not be on in one alone, and
 * the reader refuses a line it does not know, so a package built before a second part existed
 * would apply no cheat at all. This way the text keeps its form, every package that reads
 * choices reads both files, and each file is written whole from its own list, which bounds it. */
bool nk_launch_cheat_choices_path(const char *user_data_root, const char *disc_id, const char *cheats_file,
                                  char *out_path, size_t out_size);
/* The saved choices that decide for that list: its own file, or while it has none
 * <DISC>.choices, which older versions wrote for whichever list was open. The old file does not
 * say which list it was for, so it is read for both, as those versions did, and is never written
 * or removed: the first change in one list must not take the other's choices. An older player
 * still reads only that file, so it shows the choices it last saved itself. True when there is a
 * file; otherwise false with `out_path` empty, and the cheat file's _C lines decide. A launch
 * with cheats on names the file in SR_CHEATS_CHOICES, unless the session names its cheat file. */
bool nk_launch_saved_cheat_choices(const char *user_data_root, const char *disc_id, const char *cheats_file,
                                   char *out_path, size_t out_size);

/* Start the prepared session, launching the native runtime as a child process.
 * Immediately before spawn the session identity and the resolved executable
 * path are re-checked against each other: a session whose executable or title
 * identity was swapped after preparation is rejected instead of spawned. */
NkResult nk_launch_start(NkLaunchSession *session);

/* Write the "NK_INPUT_PROFILE=<path>" launch environment entry for `session`
 * into `buf`. Returns false when the session names no profile path (nothing to
 * add, the child keeps its own resolved profile) or when the entry would not fit
 * in `buf`; the caller adds the entry exactly when this returns true, so the
 * profile the player resolved for a disc is the profile the child loads. */
bool nk_launch_format_input_profile_env(
    const NkLaunchSession *session,
    char *buf,
    size_t buf_sz
);

/* Check if runtime child process is currently running */
bool nk_launch_is_running(NkLaunchSession *session);

/* Wait for runtime process to exit (timeout_ms < 0 for infinite). Returns the
 * exit code, or -1 when a bounded wait expired with the child still running;
 * a child that ended with no exit status (a signal on POSIX) also returns -1,
 * so a caller that must tell the two apart uses nk_launch_wait_status. */
int nk_launch_wait(NkLaunchSession *session, int timeout_ms);

/* nk_launch_wait that also says why it returned: *timed_out (when not NULL)
 * is true only when a bounded wait expired with the child still running, which
 * leaves the session running and the caller's to wait on again or stop. */
int nk_launch_wait_status(NkLaunchSession *session, int timeout_ms, bool *timed_out);

/* Ends the child if it runs and releases the session: its exit code is recorded, its handles
 * are closed and the stick is given back. A child that has not ended after the bounded
 * terminate wait (nk_platform_terminate_process) keeps all three and sets stop_pending: poll
 * nk_launch_is_running until it is gone, then call this again to close the handles. A call
 * while the stop is pending never waits. False when the child was not seen to end: the session
 * then stays running, for the caller to follow or to stop again. */
bool nk_launch_stop(NkLaunchSession *session);

/* Asks a child whose stop is pending to end once more, with the terminate wait, and answers as
 * nk_launch_stop does. For a stop the person asks for again; a tick calls nk_launch_stop. */
bool nk_launch_stop_again(NkLaunchSession *session);

/* ---- A game's output, bounded (#3750) -------------------------------------------------
 *
 * Where the host can (nk_platform_can_relay_game_output), a game whose session names a
 * boot-event file is started with its stdout and stderr on a pipe. A thread of the launcher
 * reads it and writes the file, which never grows past NK_LAUNCH_RUN_LOG_MAX_BYTES: up to that
 * size it holds the output byte for byte. Once more arrives, the file keeps the first part of
 * the run (the last line that ends within NK_LAUNCH_RUN_LOG_HEAD_BYTES, or exactly that many
 * bytes when no line ends there) and its most recent part, with one line between them. That
 * part is what each cut keeps of the last NK_LAUNCH_RUN_LOG_TAIL_BYTES the run had written:
 * from the first line start in their first NK_LAUNCH_RUN_LOG_LINE_SEARCH_BYTES (from their
 * first byte when no line starts there), so at most NK_LAUNCH_RUN_LOG_TAIL_BYTES and at least
 * NK_LAUNCH_RUN_LOG_TAIL_BYTES - NK_LAUNCH_RUN_LOG_LINE_SEARCH_BYTES, then all the run wrote
 * after the cut. The line between them reads:
 *
 *   [nakagawa] OUTPUT_CUT: <n> bytes of this run's output were left out here; ...
 *
 * which says how many bytes were left out, how many the run wrote in all, and how many of the
 * BOOT_EVENT lines among the left-out bytes follow it (the last NK_LAUNCH_RUN_LOG_GAP_EVENTS,
 * in order) and how many were left out too. Every line that holds "BOOT_EVENT" and ends within
 * NK_LAUNCH_OUTPUT_LINE_MAX bytes also reaches nk_launch_take_output_lines, whether its bytes
 * stay in the file or not. The relay's memory is fixed: it never holds the output itself. */
#define NK_LAUNCH_RUN_LOG_HEAD_BYTES (1u * 1024u * 1024u)
#define NK_LAUNCH_RUN_LOG_TAIL_BYTES (8u * 1024u * 1024u)
#define NK_LAUNCH_RUN_LOG_LINE_SEARCH_BYTES (64u * 1024u)
#define NK_LAUNCH_RUN_LOG_GAP_EVENTS 64u
/* The most the relay reads from the pipe, and writes to the file, at once: a cut happens on
   the read that would take the file past NK_LAUNCH_RUN_LOG_MAX_BYTES, before it is written. */
#define NK_LAUNCH_OUTPUT_READ_BYTES (64u * 1024u)
/* The longest line, its newline not counted, handed to nk_launch_take_output_lines; the
   player's own reader takes no longer one. */
#define NK_LAUNCH_OUTPUT_LINE_MAX 1023u

/* Whether the runtime in a package's executable hands its output to the launcher
   (NK_OUTPUT_RELAY_VERSION, nk_shared_helpers.h): a package built before #3750 appends its
   boot events to the file itself, with no size limit, and starts that way (output_unbounded).
   An executable that cannot be read answers true, so the launch reports what is wrong with
   it. */
bool nk_launch_runtime_relays_output(const char *executable_path);

/* A line the relay hands on, without its newline (and a '\r' before it), NUL-terminated. */
typedef void (*NkLaunchOutputLineFn)(void *context, const char *line, size_t length);

/* Hand the lines holding "BOOT_EVENT" or "SEMANTIC_BOUNDARY: " that the running game wrote since the last call to fn,
   oldest first, and return how many. The first call makes the caller the relay's reader:
   from then on, every such line waits for it (when NK_LAUNCH_OUTPUT_QUEUE_BYTES of them are
   waiting, the relay, and so the game's next write, waits too), so none is lost. Before it, a
   full queue drops its oldest line, and the count is reported at the end. 0 without a relay. */
#define NK_LAUNCH_OUTPUT_QUEUE_BYTES (256u * 1024u)
size_t nk_launch_take_output_lines(NkLaunchSession *session, NkLaunchOutputLineFn fn,
                                   void *context);

/* What a finished relay did. */
typedef struct {
    bool relayed;              /* the session had a relay to finish */
    bool reached_end;          /* every writer closed the pipe (else it was stopped) */
    uint64_t output_bytes;     /* what the game wrote */
    uint64_t file_bytes;       /* the file's size at the end */
    uint64_t left_out_bytes;   /* output bytes the file does not hold (0: the file is it all) */
    uint64_t left_out_events;  /* BOOT_EVENT lines among those, not kept after the marker */
    uint64_t dropped_lines;    /* lines the reader never took (a full queue before it read) */
    int write_error;           /* the OS error of the first failed write to the file, else 0 */
    int read_error;            /* the OS error that ended the pipe read, else 0 */
} NkLaunchOutputReport;

/* End the session's relay: wait up to timeout_ms for the game's output to reach its end of
   file (the game and what it started have exited or been stopped), handing the waiting
   lines to fn meanwhile (NULL drops them), then stop reading, close the file and free the
   relay. The file is complete when this returns. Safe without a relay (report->relayed
   false). */
void nk_launch_output_finish(NkLaunchSession *session, NkLaunchOutputLineFn fn, void *context,
                             unsigned timeout_ms, NkLaunchOutputReport *report);

/* Remove the run files that launchers which have ended left in cache_dir: files named
   player-boot-<process id>-<n>.events (nk_shared_boot_event_format_path) and their
   ".online-off" companions, whose process ID is not own_process_id and names no running
   process, that are plain files and that no live launcher holds open
   (nk_platform_remove_left_behind_file). A link or folder with such a name is never removed
   nor followed. Counts what was removed and what was left because it is in use; returns false
   when the folder could not be listed or a removal failed (then *failed counts those). */
bool nk_launch_remove_left_behind_run_files(const char *cache_dir, int own_process_id,
                                            unsigned *removed, unsigned *in_use,
                                            unsigned *failed);

/* Keep a finished run's output after its session ends (#1303). The boot-event
 * file holds the runtime's stdout and stderr as well as its BOOT_EVENT lines;
 * it is copied, unchanged, to <log_dir>/game-<disc id>-last.txt. An existing
 * -last file first becomes game-<disc id>-prev.txt, replacing the older -prev.
 * A run longer than max_bytes keeps its tail from the first whole line, after
 * one line saying how many bytes were cut; a relayed run's file never passes
 * NK_LAUNCH_RUN_LOG_MAX_BYTES (its middle is already left out, see above), so
 * it is kept whole. The pause menu's problem marks (SR_MARK
 * lines, #3404) in the cut part are kept too, on top of max_bytes: after a second
 * line that counts them, the last NK_LAUNCH_RUN_LOG_MARKS_MAX. The disc ID must be 1-32 letters,
 * digits, '-' or '_'. Returns true and writes the kept path to out_path; on
 * failure out_path is empty and both earlier logs keep their names. One keep of
 * a disc's logs runs at a time, across processes (the lock file -last.txt.lock,
 * tried once, never waited for): a keep that finds it taken fails at once
 * (RUN_LOG_BUSY on stderr). The copy is staged as -last.txt.next; publishing
 * is refused if the two identity reads detect a different file, or either
 * read cannot supply a file number. A partial copy the system will not let
 * it remove is named on stderr (RUN_LOG_PART_LEFT) and the next keep of that
 * disc replaces it. The events file itself is never changed.
 * Limit: a player from before #4450 does not take the lock. When it and a newer
 * player end a run of the same game at the same moment in the same logs folder,
 * one of the two runs' logs can be lost although both report it kept. */
#define NK_LAUNCH_RUN_LOG_MAX_BYTES (16u * 1024u * 1024u)
#define NK_LAUNCH_RUN_LOG_MARKS_MAX 64u
bool nk_launch_keep_run_log_in(const char *events_path, const char *log_dir,
                               const char *disc_id, uint64_t max_bytes,
                               char *out_path, size_t out_size);
/* The same in the player's logs folder (NK_PATH_LOGS, beside the developer
 * log), capped at NK_LAUNCH_RUN_LOG_MAX_BYTES. */
bool nk_launch_keep_run_log(const char *events_path, const char *disc_id,
                            char *out_path, size_t out_size);

#if defined(NK_LAUNCH_TEST_SEAMS)
/* Test seam (launch test build only; production builds carry no seam): fn is called with
 * the staging file's path during nk_launch_keep_run_log_in. NAMED: every name the
 * keep uses fits, before anything on disk is touched. PUBLISHING: the game's log lock is
 * held, the earlier logs are moved aside and the staging file is about to become -last,
 * where a test fails the publish or starts an overlapping keep. NULL turns it off. */
typedef enum {
    NK_LAUNCH_RUN_LOG_NAMED,
    NK_LAUNCH_RUN_LOG_MEASURED, /* the input length is known */
    NK_LAUNCH_RUN_LOG_PUBLISHING
} NkLaunchRunLogPoint;
typedef void (*NkLaunchRunLogCheckpointFn)(NkLaunchRunLogPoint point, const char *staged_path,
                                           void *ctx);
void nk_launch_test_set_run_log_checkpoint(NkLaunchRunLogCheckpointFn fn, void *ctx);
/* Bit 0 fails the next identity read, bit 1 fails the following read. */
void nk_launch_test_fail_run_log_identity_reads(unsigned mask);
#endif

#if defined(NK_LAUNCH_TEST_SEAMS) || defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Treat the selected absolute path as the root of a volume in the next launch. */
void nk_launch_test_set_memstick_volume_root(const char *path);
#endif

/* The card for a program the OS refused to start because a security product or
 * policy blocked it, built from the OS error the spawn reported
 * (NkProcessHandle.spawn_error). `program` names it in a sentence ("the game")
 * and `program_title` in a title ("Game"). The details hold the OS's own text for
 * the error and the program's path. Returns false, with `out` cleared, when the
 * error is not such a block (nk_platform_spawn_block says NK_SPAWN_BLOCK_NONE). */
typedef struct {
    NkSpawnBlock block;
    char code[32];
    char title[128];
    char message[512];
    char details[512];
} NkSpawnBlockReport;

bool nk_launch_describe_spawn_block(int os_error, const char *program,
                                    const char *program_title,
                                    const char *program_path,
                                    NkSpawnBlockReport *out);

/* The file the launcher creates to turn Online play off while a game runs (#1139): the run's
   boot event file with ".online-off" added, exported as SR_ADHOC_OFF_FILE. False, with out
   empty, when there is no boot event file or the result does not fit. */
bool nk_launch_adhoc_off_path(const char *boot_event_path, char *out, size_t out_size);

#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_LAUNCH_TEST_SEAMS)
#define NK_RELAY_TEST_SEAMS
/* Test builds only: the nth file operation of this kind that the output relay makes fails once
   with this error (#4178). Set before one game starts, cleared once its output is finished. */
typedef struct {
    enum { NK_RUN_OPEN, NK_RUN_SEEK, NK_RUN_WRITE, NK_RUN_TRUNCATE } operation;
    unsigned nth;
    int error;
    unsigned calls, opens, after_failure;
} NkLaunchTestFileFault;
extern NkLaunchTestFileFault *nk_launch_test_file_fault;
/* Wait until the relay has read everything the ended game wrote. */
void nk_launch_test_join_output(NkLaunchSession *session);
/* Test builds only: bytes the running game writes, given to the relay of the live
   run whose file is run_file_path as if read from the game's output, for tests that write a
   runtime's event after the game has started or ended. False when no live run has that file.
   Not while the game itself is writing. */
bool nk_launch_test_feed_output(const char *run_file_path, const char *bytes, size_t length);
#endif

#if defined(NK_SAVES_TEST_SEAMS)
/* Test builds only: 0 stands for a platform whose game cannot hold the stick's lock
   (nk_platform_title_holds_launch_lock false), 1 for one that can, -1 asks the platform. */
void nk_launch_test_set_title_holds_lock(int holds);
/* Test builds only: fn runs just before the first move's second look at the old folders, which
   follows a refused first check. NULL turns it off. */
void nk_launch_test_set_before_second_look(void (*fn)(void *ctx), void *ctx);
#endif

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Test seam (the player-state test build only): fn sees the program's path just before
 * nk_launch_start creates the game's process. False refuses it: no process is created, and the
 * start fails with NK_ERROR_PROCESS_SPAWN. That test's fixture packages hold placeholder bytes,
 * not a program, and Windows answers each one it is asked to start with a dialog that blocks the
 * run (#4854). NULL turns it off. */
typedef bool (*NkLaunchSpawnGuardFn)(const char *executable_path, void *ctx);
void nk_launch_test_set_spawn_guard(NkLaunchSpawnGuardFn fn, void *ctx);
/* The platform tool spawners also consult the same player-state test guard. */
bool nk_launch_test_spawn_allowed(const char *executable_path);
/* The OS error a tool start the guard refuses reports, and what a POSIX host, which names no
 * block of its own, reads it as; Windows reads the error itself. 0 turns it off: the host's own
 * access-denied error. */
void nk_launch_test_set_spawn_failure(int os_error, NkSpawnBlock block);
int nk_launch_test_spawn_error(int access_denied);
NkSpawnBlock nk_launch_test_spawn_block(int os_error);
#endif

#ifdef __cplusplus
}
#endif

#endif /* NK_LAUNCH_H */
