/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NAKAGAWA_PACKAGE_BUILDER_H
#define NAKAGAWA_PACKAGE_BUILDER_H

#include "nk_types.h"
#include "nk_platform.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PACKAGE_BUILD_STAGE_IDLE = 0,
    PACKAGE_BUILD_STAGE_PREFLIGHT,
    PACKAGE_BUILD_STAGE_EXTRACT,
    PACKAGE_BUILD_STAGE_COMPILE,
    PACKAGE_BUILD_STAGE_PACKAGE,
    PACKAGE_BUILD_STAGE_COMPLETE,
    PACKAGE_BUILD_STAGE_FAILED,
    PACKAGE_BUILD_STAGE_CANCELLED
} PackageBuildStage;

/* The stage a progress event's stage name (name[0..len), not NUL-terminated) is one of:
 * Preflight, Extract, Compile (also "codegen") or Package (also "build_package"); IDLE for a
 * name the builder does not know. The progress parser goes by it, and an output line gets a
 * mark for the Build screen only from an event whose stage it names
 * (package_builder_get_output_mark), so a line the parser does not count as a stage is never
 * shown as one. */
static inline PackageBuildStage package_builder_stage_named(const char *name, size_t len) {
    static const struct {
        const char *name;
        PackageBuildStage stage;
    } stages[] = {
        {"preflight", PACKAGE_BUILD_STAGE_PREFLIGHT}, {"extract", PACKAGE_BUILD_STAGE_EXTRACT},
        {"codegen", PACKAGE_BUILD_STAGE_COMPILE},     {"compile", PACKAGE_BUILD_STAGE_COMPILE},
        {"package", PACKAGE_BUILD_STAGE_PACKAGE},     {"build_package", PACKAGE_BUILD_STAGE_PACKAGE},
    };
    size_t i;
    if (name == NULL) return PACKAGE_BUILD_STAGE_IDLE;
    for (i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
        if (strlen(stages[i].name) == len && memcmp(stages[i].name, name, len) == 0) {
            return stages[i].stage;
        }
    }
    return PACKAGE_BUILD_STAGE_IDLE;
}

/* Settings > Build speed: how much of the PC a package build takes. Balanced, the
 * default, is zero so a zeroed session or settings block starts there. */
typedef enum {
    /* As many compile jobs as the free memory and the CPUs allow (#2286), at normal
       priority. */
    PACKAGE_BUILD_SPEED_BALANCED = 0,
    /* At most two jobs, and the build's whole process tree at low priority, so a game
       and other apps stay smooth while it runs. */
    PACKAGE_BUILD_SPEED_BACKGROUND,
    /* A job for every logical CPU the free memory allows, at normal priority. */
    PACKAGE_BUILD_SPEED_FASTEST,
    PACKAGE_BUILD_SPEED_COUNT
} PackageBuildSpeed;

/* "balanced", "background" or "fastest": the settings.json value and the
 * --build-speed argument nk_cli.py takes. */
const char *package_build_speed_key(PackageBuildSpeed speed);
/* "Balanced", "Background" or "Fastest": what Settings and the build card show. */
const char *package_build_speed_name(PackageBuildSpeed speed);
/* The speed a key names; false (and *out unchanged) for one this build does not know. */
bool package_build_speed_from_key(const char *key, PackageBuildSpeed *out);
/* The next speed in Settings' order: Background, Balanced, Fastest, then round. */
PackageBuildSpeed package_build_speed_next(PackageBuildSpeed speed);
/* The priority the build child starts at: low for Background only. */
NkProcessPriority package_build_speed_priority(PackageBuildSpeed speed);

typedef enum {
    PACKAGE_PROGRESS_STATUS_UNKNOWN = 0,
    PACKAGE_PROGRESS_STATUS_START,
    PACKAGE_PROGRESS_STATUS_RUNNING,
    PACKAGE_PROGRESS_STATUS_PASS,
    PACKAGE_PROGRESS_STATUS_FAIL
} PackageProgressStatus;

/* A progress event's message, with its NUL: room for the longest reason nk_cli.py gives for
 * a build that stopped (tools/nk_cli.py _package_build_failure_message):
 * "PACKAGE_BUILD_FAILED: ", the first compiler diagnostic, at most 300 characters and so at
 * most 1200 bytes of UTF-8, " (exit code <int>; full log: ", the player's log path (under
 * NK_MAX_PATH) and ")". The event, the session's reason, the Build screen's line and Copy
 * details all carry it whole. A longer message is cut at a character, never inside one, and
 * ends in "…" so the cut shows (package_builder_copy_text). */
#define PACKAGE_BUILD_MESSAGE_LEN 2048
#define PACKAGE_BUILD_FAILURE_LONGEST                                                   \
    (sizeof("PACKAGE_BUILD_FAILED: ") - 1u + 300u * 4u +                                \
     sizeof(" (exit code -2147483648; full log: ") - 1u + (NK_MAX_PATH - 1u) + 1u)
typedef char package_build_message_holds_a_failure[
    PACKAGE_BUILD_MESSAGE_LEN > PACKAGE_BUILD_FAILURE_LONGEST ? 1 : -1];

/* Copies src into dest[0..dest_size): whole when it fits, else cut at the last character
 * that leaves room for "…" (U+2026) and the NUL, so a cut never splits a UTF-8 character
 * and the reader sees that the text goes on. A dest_size under 4 holds only what fits whole
 * of src at a character boundary. Returns whether src was copied whole. */
static inline bool package_builder_copy_text(char *dest, size_t dest_size, const char *src) {
    static const char more[] = "\xE2\x80\xA6";
    size_t len;
    size_t keep;
    if (dest == NULL || dest_size == 0u) return false;
    if (src == NULL) src = "";
    len = strlen(src);
    if (len < dest_size) {
        memcpy(dest, src, len + 1u);
        return true;
    }
    keep = dest_size > sizeof(more) ? dest_size - sizeof(more) : dest_size - 1u;
    while (keep > 0u && ((unsigned char)src[keep] & 0xC0u) == 0x80u) --keep;
    memcpy(dest, src, keep);
    if (dest_size > sizeof(more)) {
        memcpy(dest + keep, more, sizeof(more));
    } else {
        dest[keep] = '\0';
    }
    return false;
}

typedef struct {
    char stage[32];
    char status[32];
    char message[PACKAGE_BUILD_MESSAGE_LEN];
    char item_id[96];
    char error_code[48];
    uint64_t item_received_bytes;
    uint64_t item_total_bytes;
    uint64_t total_received_bytes;
    uint64_t total_bytes;
    bool install_complete;
    /* Compile parts finished and planned ("completed"/"total"); total 0 when the
       event carries no part count. */
    uint32_t parts_completed;
    uint32_t parts_total;
    /* A calm note that other apps may feel slower while the build runs ("notice"),
       empty when the event carries none. */
    char notice[192];
    /* The build speed and the job count it gave, with what bound it ("speed"), empty
       when the event carries none. */
    char speed[192];
    PackageBuildStage stage_enum;
    PackageProgressStatus status_enum;
} PackageProgressEvent;

/* Upper bound on the pinned artifacts in assets/prereq_manifest.json (CPython and
 * the MSYS2 UCRT64 packages), with headroom for the list to grow. */
#define PACKAGE_BUILDER_MAX_PREREQUISITES 64
typedef struct {
    char id[64];
    char name[128];
    char version[48];
    char host[128];
    char allowed_hosts[256];
    char url[512];
    char sha256[65];
    char filename[256];
    char license[192];
    char notice_path[NK_MAX_PATH];
    uint64_t size_bytes;
    bool installed;
} PackagePrerequisite;

/* What the check of installed build tools found, in rising order: the worst finding is
 * the answer. INCOMPLETE is what downloading the tools again puts right (a missing or
 * empty file, a missing folder, a damaged record). BLOCKED is something in the way that a
 * download cannot replace, so no download is offered for it: a folder or link where a
 * file belongs, a file or link where a folder belongs, or a link or junction below the
 * tools folder (the tools folder itself may be one, to a folder the player moved it to).
 * UNCHECKED is a lookup that failed or a record past the player's limits: nothing is
 * known, so nothing is offered. */
typedef enum {
    PACKAGE_TOOLS_OK, PACKAGE_TOOLS_INCOMPLETE, PACKAGE_TOOLS_BLOCKED, PACKAGE_TOOLS_UNCHECKED
} PackageToolsStatus;

/* What the player can do about the finding, where its likely cause is known (#4562), so
 * the card leads with that: LINK_TARGET_MISSING is a BLOCKED tools folder that is a link
 * or junction to a folder that cannot be found, most likely on a drive that is not
 * connected. RECORD_UNCHECKABLE is an UNCHECKED record past what the player can check
 * (too many files, a GCC version it cannot read): checking again finds the same, and only
 * removing the tools puts it right. NONE for every other finding. */
typedef enum {
    PACKAGE_TOOLS_CAUSE_NONE, PACKAGE_TOOLS_CAUSE_LINK_TARGET_MISSING,
    PACKAGE_TOOLS_CAUSE_RECORD_UNCHECKABLE
} PackageToolsCause;

#define PACKAGE_TOOLS_PROBLEM_MAX (NK_MAX_PATH + 128)

typedef struct {
    PackagePrerequisite items[PACKAGE_BUILDER_MAX_PREREQUISITES];
    size_t count;
    uint64_t total_bytes;
    PackageToolsStatus status;
    /* The first finding at that status, a path below the tools folder and what is wrong
     * with it ("msys64/ucrt64/bin/x.dll is empty"); empty when the status is OK. */
    char problem[PACKAGE_TOOLS_PROBLEM_MAX];
    /* The likely cause of that finding. */
    PackageToolsCause cause;
} PackagePrerequisiteList;

#define PACKAGE_BUILD_MAX_OUTPUT_LINES 8
/* An output line holds a whole progress event as package_builder_apply_event writes it,
 * "[<stage>] <status>: <message>": 1 + 31 + 2 + 31 + 2 bytes, the message
 * (PACKAGE_BUILD_MESSAGE_LEN - 1) and the NUL, so the Build screen shows a failure's reason as
 * whole as Copy details does. */
#define PACKAGE_BUILD_LINE_LEN (PACKAGE_BUILD_MESSAGE_LEN + 128)

/* What the Build screen may show of an output line in place of its text
 * (package_builder_get_output_mark). The builder gives a mark only to a line it wrote itself
 * and knows: an event of a stage the parser names (package_builder_stage_named) that starts,
 * passes or fails with a message, and the player's own line that starts a build. Every other
 * line, an unknown stage's or a malformed one's included, is RAW and shown as it is. */
typedef enum {
    PACKAGE_BUILD_LINE_RAW = 0,
    PACKAGE_BUILD_LINE_STARTED,
    PACKAGE_BUILD_LINE_PASSED,
    PACKAGE_BUILD_LINE_FAILED
} PackageBuildLineMark;

/* A failed build whose data drive has less free space than this when it ends gets a
   line on its card saying how much was free (#4202). The line is an observation, not
   the reason the build stopped: that stays the build's own. Above it nothing is said,
   whatever the log says. */
#define PACKAGE_BUILD_DISK_FULL_LIMIT_BYTES (64u * 1024u * 1024u)
/* How long a cancelled build may take to end before the player is told that it hasn't. */
#define PACKAGE_BUILD_STOP_OVERDUE_MS 10000u

/* A package build that runs on the device itself (Android, Experimental, #4900). The app's
   native library folder (nk_platform_get_tool_dir) holds the programs a toolchain APK
   bundles: libnk_python.so, libnk_cc.so (clang with the unpacked sysroot, its resource
   folder and lld), libnk_make.so and the libSDL3.so a title links. NK_ANDROID_TOOLCHAIN_DIR,
   set by the app only once its toolchain unpack is complete, names the folder holding
   build-tree/source (the project source the build runs, tools/nk_cli.py among it) and
   sdl3-include (SDL3's and SDL3_ttf's headers). */
#define PACKAGE_DEVICE_TOOLCHAIN_ENV "NK_ANDROID_TOOLCHAIN_DIR"
typedef struct {
    char python_path[NK_MAX_PATH];
    char cc_path[NK_MAX_PATH];
    char make_path[NK_MAX_PATH];
    char cli_path[NK_MAX_PATH];
    /* The folder holding SDL3/ and SDL3_ttf/ (ANDROID_SDL3_INCLUDE, ANDROID_SDL3_TTF_INCLUDE). */
    char sdl3_include[NK_MAX_PATH];
    /* The folder holding libSDL3.so (ANDROID_SDL3_LIBDIR): the tool folder. */
    char sdl3_libdir[NK_MAX_PATH];
} PackageDeviceTools;

/* Pure apart from file checks: fill *out from a tool folder and a toolchain folder when every
   program, the build tree's nk_cli.py, the SDL3 headers and the toolchain's sysroot and
   clang-resource folders are there. False, with *out cleared, when either folder is NULL or
   empty or anything is missing. Nothing is started: whether libnk_python.so runs is the
   build start's own probe (package_builder_find_python). */
bool package_builder_device_tools_at(const char *tool_dir, const char *toolchain_dir,
                                     PackageDeviceTools *out);
/* package_builder_device_tools_at for this process: nk_platform_get_tool_dir and
   NK_ANDROID_TOOLCHAIN_DIR. False on a host with no bundled tool folder. */
bool package_builder_device_tools(PackageDeviceTools *out);
/* Pure apart from file checks: whether a player on *host* can build a package. Windows, Linux
   and macOS build with the system's or the downloaded tools, and a missing tool is named when
   the build starts, so always YES. Android needs its on-device tools
   (package_builder_device_tools_at): YES with all of them, NO when one is missing, UNKNOWN
   when *tool_dir* is NULL or empty because the app's library folder was not found. */
typedef enum {
    PACKAGE_BUILD_HERE_UNKNOWN = 0,
    PACKAGE_BUILD_HERE_YES,
    PACKAGE_BUILD_HERE_NO
} PackageBuildHere;
PackageBuildHere package_builder_build_here(NkHostKind host, const char *tool_dir,
                                            const char *toolchain_dir);
/* package_builder_build_here for this process: true only for YES. The app unpacks its tools
   before the player starts, so YES and NO are kept; UNKNOWN is looked up again. */
bool package_builder_build_available_here(void);
/* Pure: whether a screen for *host* offers a package build on a player running on *actual*.
   An Android host builds only on an Android device whose own tools were found
   (*device_tools*); a PC simulating an Android host never does, whatever tools the PC has. */
static inline bool package_builder_can_build_on(NkHostKind host, NkHostKind actual, bool device_tools) {
    return host != NK_HOST_ANDROID || (actual == NK_HOST_ANDROID && device_tools);
}

typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    char title_name[NK_MAX_TITLE_LEN];
    /* Monotonic process-local identity for this build invocation. Disc IDs
       can be reused after a cache invalidation, so they are not a session key. */
    uint64_t session_generation;
    /* The stage the build is in; once a failure is recorded, the stage it failed in, which
       later events that are no failure and Cancel leave alone (#4202): the card and Copy
       details read it. */
    PackageBuildStage current_stage;
    char current_stage_name[32];
    char current_message[PACKAGE_BUILD_MESSAGE_LEN];
    char failure_boundary[PACKAGE_BUILD_MESSAGE_LEN];
    char current_item_id[96];
    char failure_code[48];
    uint64_t item_received_bytes;
    uint64_t item_total_bytes;
    uint64_t total_received_bytes;
    uint64_t total_bytes;
    bool prerequisite_install_complete;
    /* Compile parts finished and planned; parts_total stays 0 until the compile
       stage reports a count, and the build card then shows an indeterminate bar. */
    uint32_t parts_completed;
    uint32_t parts_total;
    /* The compile stage's note that other apps may feel slower; empty when the
       build runs a single job. */
    char compile_notice[192];
    /* Set by the caller before package_builder_start: Settings > Build speed. It picks
       the job count (--build-speed) and the priority the child starts at. */
    PackageBuildSpeed build_speed;
    /* The player can offer Fastest for a first build if no other build holds a lock. */
    bool idle_player;
    /* The build card's speed line: the mode's name from the start, then the child's
       own line once it has planned the jobs (an event's "speed"). */
    char speed_line[192];
    /* Set by the caller before package_builder_start: the build compiles every system
       library itself and leaves the shared library cache untouched (#1306). */
    bool no_shared_libraries;
    /* Set by the caller before package_builder_start: the enhancement package of
       the enhanced build to write, packages/<disc_id>-enhanced-<id>; the build
       runs with --experimental-60hz. <timing id>+<hook id> adds --ace-cull, the
       title's culling package beside its timing package (docs/ENHANCEMENT_CONTRACT.md
       section 9.9). Empty builds the authentic package. */
    char enhancement_package_id[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* Set with enhancement_package_id when the build is the culling package alone
       (NkGameEntry.enhancement_hook_only): --ace-cull without --experimental-60hz. */
    bool enhancement_hook_only;
    /* Set by the caller before package_builder_start: the disc image to build,
       passed as --iso-path. Two images can share a disc ID (a retail disc and a
       fan translation of it), and nk_cli.py then builds only the one named.
       Empty builds the disc ID's only image. */
    char iso_path[NK_MAX_PATH];
    /* Set by the caller before package_builder_start: the Nakagawa Android app (its APK)
       a build for Android links (#3956, Experimental). Non-empty builds the selected package
       for that app (--target android --android-apk), which nk_cli.py writes to
       <user data>/exports/android/<package>/ and never over the PC's own package.
       It logs to build_<disc_id>_android.log. Empty
       builds the package for this PC. */
    char android_apk_path[NK_MAX_PATH];
    /* Set by the caller before package_builder_start: the tools of a build that runs on this
       device itself (package_builder_device_tools; Android, Experimental, #4900). With
       device.cc_path set, the child gets CC, NK_MAKE and the SDL3 folders from it and the
       package is the device's own (no --target, no --android-apk). Empty: the host's tools. */
    PackageDeviceTools device;
    /* Set by the caller before package_builder_start: the verified release bundle
       (#1285) whose msys64/ucrt64/bin leads the build child's PATH. Empty selects
       <user data root>/prerequisites, the per-user download. */
    char prerequisites_root[NK_MAX_PATH];
    char log_file_path[NK_MAX_PATH];
    char progress_file_path[NK_MAX_PATH];
    char cancel_file_path[NK_MAX_PATH];
    int64_t progress_file_offset;
    uint64_t start_time_ms;
    uint32_t elapsed_ms;
    bool is_building;
    /* The disc is checked before the builder starts (package_builder_begin_disc_check):
       is_building is true and there is no child yet. */
    bool checking_disc;
    bool is_complete;
    bool is_failed;
    bool is_cancelled;
    /* A cancelled build whose process had not ended after the terminate wait: the
       session keeps its process handle, package_builder_poll reaps it once it ends,
       and until then no build starts in this session and the build tools stay in
       use (#4456). is_building is false meanwhile. */
    bool stop_pending;
    /* When package_builder_poll first saw that wait, and whether it has lasted
       PACKAGE_BUILD_STOP_OVERDUE_MS: the build may not end by itself any more. */
    uint64_t stop_pending_since_ms;
    bool stop_overdue;
    int exit_code;
    /* The drive the build writes to (the user data root, else the logs folder), and
       what was measured on it when the build failed: disk_nearly_full when fewer than
       disk_full_limit_bytes were free (0 there means PACKAGE_BUILD_DISK_FULL_LIMIT_BYTES).
       It is taken in the call that ends a failed session (package_builder_poll, or
       package_builder_cancel), so it exists before any card is built. The card adds it
       as a line of its own; it never says the disk is full from it (only failure_code
       PACKAGE_DISK_FULL, the driver's typed code, does). */
    char data_volume_path[NK_MAX_PATH];
    uint64_t disk_full_limit_bytes;
    uint64_t disk_free_bytes;
    bool disk_free_measured;
    bool disk_nearly_full;

    /* Circular buffer of last output lines */
    char output_lines[PACKAGE_BUILD_MAX_OUTPUT_LINES][PACKAGE_BUILD_LINE_LEN];
    /* Each line's mark and where its sentence starts in it, set by the code that wrote it */
    PackageBuildLineMark output_marks[PACKAGE_BUILD_MAX_OUTPUT_LINES];
    size_t output_sentence_at[PACKAGE_BUILD_MAX_OUTPUT_LINES];
    int output_line_count;
    int output_line_head;

    /* Live child process tracking */
    NkProcessHandle process;
} PackageBuildSession;

/* Parse a single JSON progress line into a PackageProgressEvent.
 * The JSON object must contain "stage", "status", and "message" strings, and may
 * carry integer "completed" and "total" compile part counts.
 * Returns true if valid, false on malformed or incomplete lines. */
bool package_builder_parse_progress_line(
    const char *line,
    size_t line_len,
    PackageProgressEvent *out_event
);

/* Initialize a build session for a title. */
void package_builder_init_session(
    PackageBuildSession *session,
    const char *disc_id,
    const char *title_name
);

/* The build's first part, before package_builder_start (#6154): the caller checks the disc on a
 * worker. The session counts as building, so no other build starts and Cancel ends it.
 * package_builder_end_disc_check leaves it ready for package_builder_start; it does nothing once
 * the check was cancelled. */
void package_builder_begin_disc_check(PackageBuildSession *session);
void package_builder_end_disc_check(PackageBuildSession *session);

/* Fraction of the compile parts finished, or -1 when no part count is known
 * (the build card then shows an indeterminate bar). */
float package_builder_compile_fraction(const PackageBuildSession *session);

/* The note the build card shows under its bar while the compile stage runs, or
 * NULL outside that stage or when the build gave none. */
const char *package_builder_compile_notice(const PackageBuildSession *session);

/* The build speed line the build card shows while a build runs, or NULL when none
 * runs: "Build speed: Background" until the child plans its jobs, then its own line
 * with the job count and what bound it. */
const char *package_builder_speed_line(const PackageBuildSession *session);

/* Apply a progress event to the session state machine. */
void package_builder_apply_event(
    PackageBuildSession *session,
    const PackageProgressEvent *event
);

/* Append an output line to the circular buffer, unmarked (PACKAGE_BUILD_LINE_RAW). */
void package_builder_add_output_line(
    PackageBuildSession *session,
    const char *line
);

/* Retrieve an output line by chronological index (0 = oldest, count - 1 = newest). */
const char *package_builder_get_output_line(
    const PackageBuildSession *session,
    int index
);

/* The mark of the output line at that index (PackageBuildLineMark) and, for a marked line,
 * its sentence: the part of the line after "[<stage>] <status>: ", in *sentence. RAW, with
 * *sentence NULL, for an unmarked line or an index out of range. */
PackageBuildLineMark package_builder_get_output_mark(
    const PackageBuildSession *session,
    int index,
    const char **sentence
);

/* Locate runnable CPython 3.15.x, or 3.14.x when no 3.15 runs, from PYTHON, UCRT64, or
 * PATH. Candidates must pass a bounded version probe before their paths are returned.
 * On Android the only candidate is the APK's libnk_python.so in its native library folder. */
bool package_builder_find_python(char *out_path, size_t out_size);
/* Whether the player in install_root is a Windows release install (#3749): the release
 * layout, bin/ with source/tools/nk_cli.py beside it, as the installer places it, or a ZIP
 * that still holds it packed (#4266). False on hosts with no build-tools download (Linux and Android use the system's or
 * the app's own tools by design) and for a source checkout. */
bool package_builder_release_install(const char *install_root);
/* Why a search returned no Python (#5898). */
typedef enum {
    PACKAGE_PYTHON_OK = 0,
    PACKAGE_PYTHON_MISSING,       /* no candidate's file is there */
    PACKAGE_PYTHON_WRONG_VERSION, /* one is, but it is not a CPython the build can use, or did
                                     not run */
    PACKAGE_PYTHON_BLOCKED        /* the system refused to start one (nk_platform_spawn_block):
                                     another download would be refused too */
} PackagePythonStatus;

typedef struct {
    PackagePythonStatus status;
    int spawn_error;           /* BLOCKED: the OS error, for nk_launch_describe_spawn_block */
    char path[NK_MAX_PATH];    /* the first candidate refused with that status; else "" */
} PackagePythonCheck;

/* The Python a package build or report runs, each candidate version-probed: the release's
 * own prereqs/python beside install_root (not on Android), then the pinned download under
 * data_root, then, unless install_root is a release install, package_builder_find_python's
 * developer search. A release install never starts an interpreter from PYTHON, the system
 * MSYS2 folder or PATH, not even for the probe; false means its own Python is missing or did
 * not pass the probe. */
bool package_builder_find_python_in_root(const char *install_root, const char *data_root,
                                        char *out_path, size_t out_size);
/* The same search with its reason, in check and returned. The first candidate that works wins;
 * BLOCKED is reported only when none works and the system refused at least one. */
PackagePythonStatus package_builder_check_python_in_root(const char *install_root,
                                                         const char *data_root, char *out_path,
                                                         size_t out_size,
                                                         PackagePythonCheck *check);

/* Maximum ordered tools/nk_cli.py candidates from
 * package_builder_cli_candidate_paths(). */
#define PACKAGE_BUILDER_CLI_MAX_CANDIDATES 4

/* Pure: fill out[0..return-1] with the ordered tools/nk_cli.py candidate paths.
 * override_root is the NK_INSTALL_ROOT value (NULL/empty when unset) and wins;
 * install_root is the executable's folder (NULL/empty when unknown). The working
 * directory is never searched: a planted tools/nk_cli.py there would run. */
int package_builder_cli_candidate_paths(
    const char *install_root,
    const char *override_root,
    char out[][NK_MAX_PATH],
    int max_out
);

/* Locate tools/nk_cli.py: NK_INSTALL_ROOT, beside/above the executable, then the
 * v0.0.1 release layout (<exe>/../source/tools). */
bool package_builder_find_cli(const char *install_root, char *out_path, size_t out_size);

/* package_builder_find_cli, or for a ZIP that holds its tools packed (#4266) the place its CLI has
 * once unpacked: no file is there, but the source folder around it holds what the player reads itself,
 * the pinned manifest and the shipped enhancement packages. Never to run. */
bool package_builder_find_shipped_cli(const char *install_root, char *out_path, size_t out_size);

/* Pure: guidance text for the CLI_NOT_FOUND card, naming every location the
 * search covers and the NK_INSTALL_ROOT fix. Fits in PlayerLastError.message. */
void package_builder_describe_cli_not_found(
    const char *install_root, char *out, size_t out_size
);

/* Locate a host build tool ("gcc", "mingw32-make") on PATH only: the spawned
 * build child sees exactly this PATH, so no hidden fallback location counts. */
bool package_builder_find_tool(const char *name, char *out_path, size_t out_size);
/* Where the build looks (#4714). On Windows, the one platform with a pinned prerequisite
 * download: the toolchain bin folder the build puts first on PATH (package_builder_start),
 * which is the download (<root>/prerequisites/msys64/ucrt64/bin) or else a system MSYS2
 * UCRT64 install (a UCRT64 bin on PATH, then MSYS_PATH, then the default install), and
 * then PATH. Elsewhere the build uses the system's tools, so the lookup is PATH only. */
bool package_builder_find_tool_in_root(const char *name, const char *data_root,
                                       char *out_path, size_t out_size);
/* Whether the per-user download's bin folder under data_root contains the PATH list
 * separator (';'), so the resolver rejects a download there as not one PATH entry and the
 * child cannot run it (#4205), whether or not the tools are downloaded yet (#4713).
 * Windows only; false elsewhere. */
bool package_builder_download_path_not_one_entry(const char *data_root);

/* Read the pinned prerequisites from assets/prereq_manifest.json adjacent to
 * the source tree containing cli_path. Only ready artifacts with an HTTPS URL,
 * a non-empty host allow-list, size, and digest are displayed. */
bool package_builder_load_prerequisites(const char *cli_path,
                                        PackagePrerequisiteList *out_list,
                                        char *error, size_t error_size);
/* Mark list items recorded in <data_root>/prerequisites/installed.json (the
 * per-user download) or, for the _at form, <prerequisites_root>/installed.json. */
void package_builder_mark_prerequisites_installed(PackagePrerequisiteList *list,
                                                   const char *data_root);
void package_builder_mark_prerequisites_installed_at(PackagePrerequisiteList *list,
                                                      const char *prerequisites_root);
/* No per-user install means the system tools may be used. problem (may be NULL) gets
 * the list's problem line, and cause (may be NULL) its likely cause. */
PackageToolsStatus package_builder_per_user_tools_status(const char *cli_path, const char *data_root,
                                                         char *problem, size_t problem_size,
                                                         PackageToolsCause *cause);
/* The folder GCC keeps cc1 and collect2 in is named for the GCC version alone: "16.2.0"
 * for the pinned package version "16.2.0-6", or for "1~16.2.0-6" with an MSYS2 epoch
 * (which pacman writes "1:"). False for a version it cannot read. */
bool package_builder_gcc_version_folder(const char *package_version, char *out, size_t out_size);
#ifdef NK_PLAYER_STATE_TEST_SEAMS
extern NkEntryKind (*package_builder_inspect_entry)(const char *, uint64_t *);
/* A test on a host without the tools download runs the checks a Windows build makes first. */
extern bool package_builder_test_download_available;
/* The default MSYS2 UCRT64 install the build and its preflight look in after MSYS_PATH
 * ("C:/msys64/ucrt64"); a test points it at a folder of its own, or at none (NULL). */
extern const char *package_builder_msys_default_prefix;
/* What package_builder_system_read_only asks about /usr. */
extern bool (*package_builder_folder_read_only)(const char *path);
#endif

/* Bundled build prerequisites (#1285). A release zip carries the pinned tree in
 * prereqs/ beside bin/ and source/: the python/, msys64/ and notices/ layout of
 * the per-user download, plus installed.json (the fetcher's schema 1 record with
 * a "bundle" section) and bundle-inventory.txt, one
 * "<sha256> <size> <relative path>" line per bundled file. */
typedef enum {
    PACKAGE_BUNDLE_ABSENT = 0,
    PACKAGE_BUNDLE_VALID,
    PACKAGE_BUNDLE_INVALID
} PackageBundleStatus;

typedef struct {
    PackageBundleStatus status;
    char root[NK_MAX_PATH];
    char python_path[NK_MAX_PATH];
    char gcc_path[NK_MAX_PATH];
    char make_path[NK_MAX_PATH];
    char error[512];
    PackagePythonCheck python_check; /* BLOCKED when that alone made the bundle INVALID */
} PackageBundledTools;

/* Pure path rule: <install_root>/../prereqs, made absolute when possible. */
bool package_builder_bundled_prerequisites_root(const char *install_root,
                                                char *out_root, size_t out_size);

/* ABSENT when bundle_root is not a directory. VALID only when installed.json is a
 * schema 1 bundle record holding exactly the pinned artifacts with their pinned
 * version, size and SHA-256, and every bundle-inventory.txt entry exists with its
 * recorded size, the entry count and byte total matching the record. File
 * contents are not hashed (packaging verifies them); no network is used. In the prereqs/ of
 * a packed ZIP (#4266) the record alone counts: its files are checked as they are unpacked. */
PackageBundleStatus package_builder_check_bundled_prerequisites(
    const char *bundle_root, const PackagePrerequisiteList *pinned,
    char *error, size_t error_size);

/* Check the bundle beside install_root against the manifest next to cli_path,
 * then resolve its gcc, mingw32-make, Vulkan header and loader import library
 * (msys64/ucrt64/include/vulkan/vulkan.h, msys64/ucrt64/lib/libvulkan-1.dll.a) and
 * CPython 3.15 (the bounded version probe). INVALID carries a
 * PREREQUISITE_BUNDLE_INVALID message naming the missing file in out->error. */
PackageBundleStatus package_builder_resolve_bundled_tools(const char *install_root,
                                                          const char *cli_path,
                                                          PackageBundledTools *out);

/* The packed tools of the Windows ZIP (#4266). So that the download is ready to use in
 * seconds, the ZIP holds most of source/ and prereqs/ in source.zip and
 * prereqs/build-tools.zip. prereqs/unpack-list.txt names every file of the two whole
 * folders with its size and SHA-256 (tools/publish_audit.py, artifact_unpack_list). They
 * are unpacked once, when a build or a report first needs them, to source/ and prereqs/ in
 * <data_root>/tools/<name>, where <name> starts the SHA-256 of the list: another release has
 * a folder of its own. The installer, the Linux archive and a source checkout hold no list
 * and use the folders beside the player as before. */
typedef enum {
    PACKAGE_UNPACK_NONE = 0,  /* nothing is packed here: install_root is the root to use */
    PACKAGE_UNPACK_NEEDED,    /* not unpacked yet, or a file of the unpacked folders is gone */
    PACKAGE_UNPACK_READY,     /* unpacked, every file there with its size */
    PACKAGE_UNPACK_INVALID    /* the list is damaged; error says so */
} PackageUnpackState;

/* Whether install_root is the bin/ of a ZIP whose tools are packed. */
bool package_builder_tools_packed(const char *install_root);
/* The root the finders above take for this install: install_root itself for NONE, and the
 * unpacked source folder for READY, beside which they find prereqs/ and tools/nk_cli.py as they
 * do beside bin/. out_root is empty otherwise, and error names the damage for INVALID and, for
 * NEEDED, a file that has gone since the tools were unpacked. Reads the list and asks for each
 * file's size. */
PackageUnpackState package_builder_tools_root(const char *install_root, const char *data_root,
                                              char *out_root, size_t out_size,
                                              char *error, size_t error_size);
/* The same root for a problem report, which needs no compiler: true with the unpacked source folder
 * when everything else is there, so that a tool a virus scanner took doesn't stop the report about
 * it. False, and out_root empty, when a packed ZIP's Python and nk_cli.py are not there: then no
 * Python may be looked for at all (#3749). */
bool package_builder_report_root(const char *install_root, const char *data_root, char *out_root,
                                 size_t out_size);
/* The build identity the packed source tree has (nk_title_manifest_source_build_identity:
 * runtime sources, analyzer, code generator, planner), from the list. */
bool package_builder_packed_build_identity(const char *install_root, char out[4][65]);

/* Called between files with the bytes unpacked so far, and while another window unpacks.
 * False stops the work. */
typedef bool (*PackageUnpackProgress)(void *context, uint64_t done_bytes, uint64_t total_bytes);

typedef enum {
    PACKAGE_UNPACK_DONE = 0,
    PACKAGE_UNPACK_STOPPED,   /* progress returned false */
    PACKAGE_UNPACK_FAILED     /* error_code and error_message say why */
} PackageUnpackResult;

/* Unpacks the tools of a packed install, on the calling thread. The folder gets its name only
 * once every file in it matches the list and is on the disk, so a stop, a full disk or a power
 * cut leaves nothing a build would use, and the next call starts anew. One window unpacks at a
 * time; the others wait and then find the folder ready. The folders of other releases go last, or
 * first when the drive has no room beside them, and stay while a build runs. Error codes:
 * DISK_FULL (also before anything is written, when the drive has too little room), PATH_TOO_LONG,
 * DISK_WRITE_FAILED, and PREREQUISITE_BUNDLE_INVALID when the ZIP's own files differ from the
 * list. */
PackageUnpackResult package_builder_unpack_tools(const char *install_root, const char *data_root,
                                                 PackageUnpackProgress progress, void *context,
                                                 char *error_code, size_t error_code_size,
                                                 char *error_message, size_t error_message_size);

typedef struct {
    const char *final_url;
    bool has_content_length;
    uint64_t content_length;
    void *context;
    bool (*read)(void *context, unsigned char *buffer, size_t capacity,
                 size_t *bytes_read);
    void (*close)(void *context);
    int http_status;          /* 0 when no HTTP response arrived */
    /* Set, with false returned, when the transport refused the request before sending it, and
     * why: nothing was sent, so sending it again is refused the same way. NULL otherwise. */
    const char *refused;
    /* Set, with false returned, when the host's HTTPS client tried the request and got no
     * answer, in the client's own words (a TLS failure, a timeout): text for a log, never for
     * the page. NULL otherwise, and wherever the client says nothing. */
    const char *failure;
    char failure_text[32];    /* what failure points at when the reason holds a number */
    char media_type[96];      /* Content-Type, empty when absent */
} PackageHttpResponse;

/* An absent Content-Type leaves validation to the reader. */
bool package_http_type_matches(const PackageHttpResponse *response, const char *expected);

typedef bool (*PackageHttpOpen)(void *context, const char *url,
                                const char *allowed_hosts,
                                PackageHttpResponse *response);
typedef bool (*PackageDownloadContinue)(void *context, uint64_t received,
                                        uint64_t expected);

/* A way to end the native transport's requests from another thread (audit F-32444050: the
 * player's shutdown waited for a RetroAchievements request still on its way, up to WinHTTP's
 * timeouts). package_http_cancel sets a flag and closes nothing. The thread that owns the
 * request using it reads the flag between its short waits for the network (100 ms), then closes
 * the request itself, and no later call on it, a read of its response included, starts. A
 * request started after it is refused before anything is opened or sent (PackageHttpResponse.refused);
 * one it ends before the answer may have been sent, so that is a failure. On Windows the requests
 * are asynchronous for this: Microsoft's page on closing a WinHTTP handle says never to close a
 * synchronous request from another thread, which is how a cancel ended one before (review of
 * the launcher bundle, finding 8). With libcurl a DNS lookup in progress can delay the check
 * until it ends. Destroy it only once no request uses it. NULL from create when there is no
 * memory. */
typedef struct PackageHttpCancel PackageHttpCancel;
PackageHttpCancel *package_http_cancel_create(void);
void package_http_cancel(PackageHttpCancel *cancel);
void package_http_cancel_destroy(PackageHttpCancel *cancel);

/* Called after Go offline becomes active. Wakes every in-flight Windows request; each request's
 * own thread closes its handle. The libcurl client observes nk_offline() on its next wait. */
void package_http_end_all(void);

/* How the native transport uses one request's handle with a cancel (review of #2890): once a
 * cancel came no call starts on it, and it is closed once, by the request that owns it. A
 * cancel closes no handle, on any host, so no call can be handed one that is gone.
 *  - package_http_call_begin before each call on the handle: false when the handle is gone or a
 *    cancel came, and then nothing is called.
 *  - package_http_call_end after it: false when a cancel came during the call or before; no
 *    call follows on that handle.
 *  - package_http_call_release when the request is done: closes the handle and empties the
 *    slot.
 * With a NULL cancel, begin is true for a handle, end is true and release closes it. The slot
 * is the transport's; tests give their own close. closed_by_cancel is always false: it stays
 * for the slots written when a cancel still closed a handle. */
typedef struct PackageHttpCallSlot {
    void *handle;
    void (*close)(void *handle);
    bool closed_by_cancel;
} PackageHttpCallSlot;
bool package_http_call_begin(PackageHttpCancel *cancel, PackageHttpCallSlot *slot);
bool package_http_call_end(PackageHttpCancel *cancel, PackageHttpCallSlot *slot);
void package_http_call_release(PackageHttpCancel *cancel, PackageHttpCallSlot *slot);
/* package_http_call_end for a call that returned `worked`, which also keeps why it failed: error
 * is GetLastError's number, read before anything else can change it, or 0 when the call worked.
 * False when the call failed or a cancel came. Windows only: no other host defines it. */
bool package_http_call_finish(PackageHttpCancel *cancel, PackageHttpCallSlot *slot, bool worked,
                              uint32_t *error);

/* The reason a request that failed with WinHTTP's `error` (GetLastError) gives the developer log
 * as PackageHttpResponse.failure: fixed words for a timeout, a host name not found, no
 * connection, a closed connection and a certificate that is not accepted, else the number,
 * written into text. It never holds an address. */
const char *package_http_winhttp_failure(uint32_t error, char *text, size_t text_size);

/* After the initial cancel check, a request may have been sent. Report cancellation in
 * failure, otherwise the unusable answer's status or the words for WinHTTP's error. */
void package_http_winhttp_open_failure(PackageHttpResponse *response, bool cancelled,
                                       int http_status, uint32_t error);

/* What the native transport's context may say; a NULL context keeps its defaults. */
typedef struct {
    /* NULL keeps "NakagawaRecomp/PrerequisiteBootstrap". UTF-8 of fewer than
     * NK_ACH_USER_AGENT_MAX bytes (nk_achievements.h), the one limit its writer and this
     * transport share; a longer or malformed one is refused (PackageHttpResponse.refused). */
    const char *user_agent;
    /* NULL: the request cannot be ended from another thread. */
    PackageHttpCancel *cancel;
} PackageHttpOptions;

/* The native HTTPS transport, redirects followed only within the allowed hosts: WinHTTP on
 * Windows, the system's libcurl on Linux (loaded at the first request, never at start; where
 * it is missing every request is refused with PACKAGE_HTTP_REFUSED_NO_CLIENT), the system's own
 * client on Android (HttpsGet.java, built on package_http_open_following), NULL where there is
 * none. Its context is NULL or a PackageHttpOptions. A status other than 200 fails, and the
 * response then carries it in http_status. */
PackageHttpOpen package_builder_native_transport(void);
/* Whether that transport can send a request on this device: there is one and, on Linux, the
 * system's libcurl loads (package_http_curl_system). The first call loads it, so ask when the
 * answer is needed, never at start. Connects to nothing. */
bool package_builder_can_download(void);

/* One HTTPS request through the same native implementation used by the download
 * transport. The caller supplies an exact allowed-host set; redirects are refused, and
 * non-200 HTTP responses are returned for the caller to parse. The libcurl and Android
 * transports send GET only: any other method fails there with nothing sent. */
bool package_builder_native_transport_request(
    void *options, const char *url, const char *allowed_hosts,
    const char *method, const char *content_type,
    const void *body, size_t body_size, PackageHttpResponse *response);
/* One HTTPS GET that carries the user's own key as "Authorization: Bearer <key>" (#2810). It
 * goes to key_host and nowhere else: url must name exactly that one host, no redirect is
 * followed, and whatever status answers comes back for the caller to read. A key that is empty,
 * longer than PACKAGE_HTTP_KEY_MAX or not visible ASCII sends nothing. The key is never put in
 * the address, the response or a log. */
#define PACKAGE_HTTP_KEY_MAX 128u
bool package_builder_native_transport_get_with_key(
    void *options, const char *url, const char *key_host, const char *key,
    PackageHttpResponse *response);
/* The same GET, except that a redirect to a full https:// URL in allowed_hosts is followed, at
 * most five times, each hop checked against allowed_hosts. Any other redirect is not followed: its
 * Location comes back as response->final_url for the caller's check to refuse. That includes a
 * relative Location, which is used as it is written. A sixth redirect, or one without a Location,
 * returns false. Other non-200 answers come back for the caller to read, as with the request
 * above (#5244). */
bool package_builder_native_transport_get_following(
    void *options, const char *url, const char *allowed_hosts, PackageHttpResponse *response);
/* Whether `url` is an https:// URL whose host (no user info, no port) is one of the
 * ';'-separated `allowed_hosts`, compared without case: the check every caller makes
 * on PackageHttpResponse.final_url after a transport followed redirects. */
bool package_builder_url_allowed(const char *url, const char *allowed_hosts);

/* One HTTPS GET that follows no redirect, as a host's HTTPS client makes it (#5102): the
   answer's status, its Location header when it is a redirect, its Content-Length when it
   has one, and a reader for its body. location and the reader stay valid until close. */
typedef struct {
    int status;               /* the HTTP status */
    const char *location;     /* the Location header, or NULL */
    bool has_content_length;
    uint64_t content_length;
    void *context;
    bool (*read)(void *context, unsigned char *buffer, size_t capacity,
                 size_t *bytes_read);
    void (*close)(void *context);
    /* With false returned, and either may stay NULL: why nothing was sent
       (PackageHttpResponse.refused), or the client's own words for a request that got no
       answer, by a cancel too (PackageHttpResponse.failure). Both must outlive the call. */
    const char *refused;
    const char *failure;
    char media_type[96];
} PackageHttpHop;

#ifdef NK_PLAYER_UI_REGRESSION_TEST
bool package_http_test_loopback(const PackageHttpOptions *options, const char *url,
                                const char *hosts, const char *method, const char *type,
                                const void *body, size_t size, PackageHttpResponse *out);
#endif

/* Sends one GET for url with user_agent and fills hop. False when no answer arrived (no
   connection, a TLS failure, a timeout) or nothing was sent, and then hop has nothing to
   close. url passed the caller's host check and is otherwise untrusted text: a redirect's
   Location reaches the client as the server wrote it. */
typedef bool (*PackageHttpGetOnce)(void *context, const char *url, const char *user_agent,
                                   PackageHttpHop *hop);

/* PackageHttpResponse.refused when a host's HTTPS client is not there to send anything
   (Linux: the system's libcurl is missing, or lacks a function the transport needs, as one
   before 7.66.0 lacks curl_multi_poll). */
#define PACKAGE_HTTP_REFUSED_NO_CLIENT "refused: this device has no HTTPS client to use"
/* PackageHttpResponse.refused, and PackageHttpHop's, while Go offline is on (nk_offline). */
#define PACKAGE_HTTP_REFUSED_OFFLINE "refused: Go offline is on"
#define PACKAGE_HTTP_REFUSED_LOCAL_CURL "refused: libcurl beside the Nakagawa executable"

/* The redirect rule the WinHTTP transport keeps, for any host's one-request client: url
   must be allowed (package_builder_url_allowed); a 301, 302, 303, 307 or 308 is followed to
   its Location, at most five times, each Location checked the same way; a Location outside
   allowed_hosts is not asked for and comes back as response->final_url, with true, for the
   caller to refuse (as every caller checks final_url); a redirect without a Location, a
   sixth redirect and any status but 200 fail. A Location is used as it is written, so a
   relative one is refused as outside the hosts. The user agent is options->user_agent
   (NULL options or user agent: "NakagawaRecomp/PrerequisiteBootstrap", as WinHTTP's);
   one of NK_ACH_USER_AGENT_MAX bytes or more is refused (response->refused) before anything
   is sent. options->cancel is looked at before each request; ending one is the client's own.
   Every answer that is not handed back is closed. When it fails, response->http_status is the
   status that failed it (0 when no answer arrived), and refused and failure are the client's. An
   address from a Location that the client refuses is the redirect's failure: http_status is the
   redirect's and refused is NULL, as the request before it was sent. A cancel between two hops is
   a failure for the same reason. */
bool package_http_open_following(PackageHttpGetOnce get_once, void *get_context,
                                 const PackageHttpOptions *options, const char *url,
                                 const char *allowed_hosts, PackageHttpResponse *response);

/* The same rule for the following GET above: an answer that is neither a redirect nor 200 comes
   back too, with true, for the caller to read. */
bool package_http_open_following_any(PackageHttpGetOnce get_once, void *get_context,
                                     const PackageHttpOptions *options, const char *url,
                                     const char *allowed_hosts, PackageHttpResponse *response);

/* The same client for the single request of the native entry point above: url
   must be allowed, no redirect is followed, and whatever status answers comes back, with
   true, for the caller to read (final_url is url). */
bool package_http_open_once(PackageHttpGetOnce get_once, void *get_context,
                            const PackageHttpOptions *options, const char *url,
                            const char *allowed_hosts, PackageHttpResponse *response);

/* The functions of libcurl the Linux transport calls, typed as libcurl's C interface
   declares them with its handles written as void * and its enumerations as int. The
   transport takes them from the system's libcurl at run time (package_http_curl_system), so
   the player builds and starts without libcurl. Transfer tests give a table of their own
   and send nothing. */
typedef struct {
    int (*global_init)(long flags);
    void *(*easy_init)(void);
    int (*easy_setopt)(void *easy, int option, ...);
    int (*easy_getinfo)(void *easy, int info, ...);
    int (*easy_pause)(void *easy, int bitmask);
    void (*easy_cleanup)(void *easy);
    const char *(*easy_strerror)(int code);
    void *(*multi_init)(void);
    int (*multi_add_handle)(void *multi, void *easy);
    int (*multi_remove_handle)(void *multi, void *easy);
    int (*multi_perform)(void *multi, int *running_handles);
    int (*multi_poll)(void *multi, void *extra_fds, unsigned int extra_nfds, int timeout_ms,
                      int *numfds);
    void *(*multi_info_read)(void *multi, int *msgs_in_queue);
    int (*multi_cleanup)(void *multi);
} PackageCurlApi;

/* Fills api with what lookup finds under each function's libcurl name. False, with api
   cleared, when one is missing: a libcurl without a function the transport needs is no
   libcurl. */
bool package_http_curl_bind(PackageCurlApi *api,
                            void *(*lookup)(void *context, const char *symbol), void *context);

/* How the Linux loader reaches a library: the system's functions in the player, a test's own in
   a test. resolve is nk_platform_real_path's; open, lookup and close are dlopen's, dlsym's and
   dlclose's. */
typedef struct {
    bool (*resolve)(const char *path, char *resolved, size_t capacity);
    void *(*open)(const char *path);
    void *(*lookup)(void *library, const char *symbol);
    int (*close)(void *library);
} PackageCurlOpener;

/* The choice package_http_curl_system makes, on Linux only: "libcurl.so.4" in each system library
   folder, then "libcurl-gnutls.so.4" in each. The first that opens, has every function and starts
   (curl_global_init) stays open and fills api; one that opens and fails is closed and the next
   is tried. False, with api cleared, when none is left. */
bool package_http_curl_load(PackageCurlApi *api, const PackageCurlOpener *opener);

/* The system's libcurl ("libcurl.so.4", else "libcurl-gnutls.so.4"), loaded and bound on the
   first call from any thread and kept for the life of the process. NULL when it is missing,
   incomplete, refused because a copy is beside the executable, or on a host other than Linux.
   Loading it connects to nothing. */
const PackageCurlApi *package_http_curl_system(void);

/* What package_http_curl_get_once takes as its context. */
typedef struct {
    const PackageCurlApi *api;    /* NULL: refused with PACKAGE_HTTP_REFUSED_NO_CLIENT */
    PackageHttpCancel *cancel;    /* NULL: ended only by its timeouts or its reader's close */
    const char *key;              /* NULL, or the bearer key of get_with_key above */
} PackageCurlClient;

/* A PackageHttpGetOnce over libcurl: one GET with the user agent and nothing else of the
   caller's but the client's key, when it has one. libcurl follows no redirect (the caller's rule decides), speaks HTTPS
   only, and checks the certificate and the host name: its defaults, asked for by name and
   never turned off. The connect timeout is 15 seconds except during synchronous DNS, and
   libcurl stops a transfer below 1 byte per second for 30 seconds. The body is pulled by the
   hop's read, a chunk at a time. A
   url that holds a space or a control character is refused unsent. */
bool package_http_curl_get_once(void *context, const char *url, const char *user_agent,
                                PackageHttpHop *hop);
/* Opens the session the native transport would open for `options`, reads back the user
 * agent it carries into `agent`, and closes it: nothing is sent. NULL when it opened, else the
 * refusal PackageHttpResponse.refused would name (or that this build has no native transport),
 * with `agent` empty. */
const char *package_builder_native_session_user_agent(const PackageHttpOptions *options,
                                                      char *agent, size_t agent_size);

/* Download one manifest item to a .part file, check exact byte count and SHA-256,
 * then atomically promote it. A NULL transport selects native WinHTTP on Windows, whose
 * context is NULL or a PackageHttpOptions (its cancel ends the request); elsewhere it is
 * refused (PLATFORM_UNSUPPORTED), so a caller on another host passes its transport. */
bool package_builder_download_verified(
    const PackagePrerequisite *item, const char *destination,
    PackageHttpOpen transport, void *transport_context,
    PackageDownloadContinue progress, void *progress_context,
    char *error_code, size_t error_code_size,
    char *error_message, size_t error_message_size);

typedef struct {
    void *thread_handle;
    /* Ends the download's request when cancel is called; the session's own from a start to
       its close, NULL otherwise. */
    PackageHttpCancel *http_cancel;
    volatile int64_t received_bytes;
    volatile int done;
    volatile int cancel_requested;
    bool succeeded;
    char error_code[48];
    char error_message[512];
    char archive_path[NK_MAX_PATH];
    char python_path[NK_MAX_PATH];
    char prerequisites_root[NK_MAX_PATH];
    char staging_path[NK_MAX_PATH];
    PackagePrerequisite item;
} PackageBootstrapSession;

/* Puts the finished tree at staged_dir in final_dir's place. The old tree is moved to
 * "<final_dir>.old" and removed only once the new one is in place; when that fails it comes
 * back, so there is always one of the two (#5571). An older one a stop left there is put back
 * first. False leaves staged_dir where it is. */
bool package_builder_replace_tree(const char *staged_dir, const char *final_dir);

/* Windows-only install of the pinned embedded CPython ("cpython-embed-amd64") into
 * <data_root>/prerequisites/python on a worker thread: it downloads and verifies the
 * archive, expands it into python.pending, then moves it into place. start returns
 * false on bad arguments, on other platforms, while the session's previous worker is
 * still running (a finished one is joined first), or when the thread cannot start.
 * poll reports progress and, once `finished`, the outcome with its error code and
 * message; it returns false only for a NULL session or an unsupported platform.
 * cancel asks the worker to stop, and ends a download that waits for the network within
 * about a tenth of a second; close waits for the worker and releases its handle. */
bool package_builder_bootstrap_python_start(
    PackageBootstrapSession *session, const PackagePrerequisite *python_item,
    const char *data_root);
bool package_builder_bootstrap_python_poll(PackageBootstrapSession *session,
                                          uint64_t *received_bytes,
                                          bool *finished, bool *succeeded,
                                          char *error_code, size_t error_code_size,
                                          char *error_message, size_t error_message_size);
void package_builder_bootstrap_python_cancel(PackageBootstrapSession *session);
void package_builder_bootstrap_python_close(PackageBootstrapSession *session);

/* Resets the session and starts the verified Python prerequisite fetcher from
 * python_path, writing its log, progress and cancel files for this session. On failure,
 * failure_code and failure_boundary say why. `bootstrapped_python` is not used. */
NkResult package_builder_start_prerequisite_fetch(
    PackageBuildSession *session, const char *python_path, const char *cli_path,
    const char *data_root, const char *log_dir, bool bootstrapped_python);
/* Asks a running prerequisite fetch to stop by writing a cancel marker file:
 * cancel_file_path, or the session's own when that is NULL or empty. Does nothing
 * while the session is not building. */
void package_builder_request_prerequisite_cancel(
    PackageBuildSession *session, const char *cancel_file_path);
/* For the player's close: asks a running prerequisite fetch to stop, gives it
 * PACKAGE_PREREQUISITE_STOP_GRACE_MS to end by itself, then ends its process as
 * package_builder_cancel does (#5665). An ended fetch does no harm: a file counts as
 * downloaded only once its size and SHA-256 were checked, and the next fetch drops what this
 * one left half done. Blocks for the grace and the terminate wait at most. */
#define PACKAGE_PREREQUISITE_STOP_GRACE_MS 2000
void package_builder_stop_prerequisite_fetch(PackageBuildSession *session);
/* Deletes the per-user download folder, <data_root>/prerequisites, and the tools a packed ZIP
 * unpacked into <data_root>/tools (#4266). Returns false, with
 * error_code and error_message set, when data_root is missing, the path is too long, or
 * some files could not be removed. On success error_message is empty unless only
 * a link was removed: it then tells the player where the tools remain or, for a link
 * whose folder cannot be found (a dangling link: its drive not connected, or the folder
 * gone), that Nakagawa could not find the build tools folder. With no download folder
 * there is nothing to remove: it returns true with error_code TOOLS_NOT_DOWNLOADED and
 * no message (#4798). For an unreadable build lock, details gets its path. */
bool package_builder_remove_downloaded_tools(const char *data_root,
                                            char *error_code, size_t error_code_size,
                                            char *error_message, size_t error_message_size,
                                            char *details, size_t details_size);
#if defined(NK_PLAYER_UI_REGRESSION_TEST) || defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Test only: what package_builder_unpack_tools asks for the free space, and what puts a file it
   wrote on the disk (from several threads). */
extern bool (*package_builder_unpack_free_space)(const char *path, uint64_t *available);
extern bool (*package_builder_unpack_flush)(FILE *file);
#endif

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* Test only: package_builder_remove_downloaded_tools calls hook with each build lock's path
   after the listing and before the probe, so a test can change the file in between. NULL
   clears it. */
void package_builder_test_set_lock_probe_hook(void (*hook)(const char *lock_path, void *ctx),
                                              void *ctx);
/* Set before starting workers. A nonzero port sends native requests to 127.0.0.1 without TLS.
   Zero restores the normal destination. */
void package_builder_test_http_loopback(unsigned short port);
/* Windows only. close_thread gives the ID of the thread that
   closed a request's handle last and forgets it (0: none since the last call). calls_alive
   counts what requests still share with WinHTTP's callback: 0 once every closed request's
   handle is gone. */
unsigned long package_builder_test_winhttp_close_thread(void);
long package_builder_test_winhttp_calls_alive(void);
#endif
/* Delete the shared library cache, <data_root>/cache/shared-libraries: the compiled
 * system libraries builds share (#1306), which live only there. A missing cache
 * counts as cleared. */
bool package_builder_clear_shared_library_cache(const char *data_root,
                                                char *error_code, size_t error_code_size,
                                                char *error_message, size_t error_message_size);

/* The make the package build runs: MSYS2's mingw32-make on Windows, the system
 * make elsewhere. tools/title_codegen_plan.py defaults to the same name, so the
 * player's preflight looks for the tool the build will actually call. */
const char *package_builder_make_tool_name(void);

/* Whether this host has the pinned build-tool download (the prerequisite consent
 * card): Windows only. Elsewhere the build runs the system's python, gcc and make,
 * and a missing one is reported by package_builder_toolchain_missing. */
bool package_builder_toolchain_download_available(void);

/* Whether this is a Linux system whose own files are read-only (SteamOS, Fedora
 * Silverblue, Bazzite), so the usual package install does not work there. False in a
 * container on such a system, whose own /usr is writable. */
bool package_builder_system_read_only(void);

/* Pure: report the first missing build tool (python, gcc, then the make
 * package_builder_make_tool_name names). Returns false and clears the outputs
 * when all three are present. On success out_tool holds the tool name and
 * out_message a BUILD_TOOLCHAIN_MISSING card body that names it and how to
 * install it: on Windows through the pinned prerequisite consent card, elsewhere
 * from the system's own packages, since no other platform has a download. On Linux
 * with system_read_only (package_builder_system_read_only) the usual package install
 * does not work, so it names the container route instead (#4057). */
bool package_builder_toolchain_missing(
    bool have_python, bool have_gcc, bool have_make, bool system_read_only,
    char *out_tool, size_t out_tool_size,
    char *out_message, size_t out_message_size
);

/* The UCRT64 bin folder that must lead the build child's PATH, so python, make
 * and gcc all come from one toolchain (#2278). In order: a verified release
 * bundle's msys64/ucrt64/bin (prerequisites_root, which alone decides when set),
 * the per-user download under data_root, then a system MSYS2 UCRT64 install: a
 * bin on path_env whose parent folder is named ucrt64, msys_hint (a prefix or its
 * bin, as MSYS_PATH), then msys_default_prefix (NULL off Windows). A candidate
 * counts only when its bin/gcc.exe exists and, for a system install, so does
 * include/SDL3/SDL.h. A bin on path_env counts only when its parent folder is
 * named exactly ucrt64. Returns false, with out empty, when no complete toolchain
 * is found: PATH is then left alone and sdl3-check names the problem. */
bool package_builder_resolve_toolchain_bin(const char *prerequisites_root,
                                           const char *data_root,
                                           const char *path_env,
                                           const char *msys_hint,
                                           const char *msys_default_prefix,
                                           char *out, size_t out_size);

/* Compose "<toolchain_bin><list separator><path_env>" for the build child's
 * PATH. False, with out empty, when toolchain_bin is NULL or empty or the result
 * does not fit out_size; package_builder_start then passes no PATH override, so
 * the child inherits PATH unchanged. The buffer there is 32768 bytes, the Windows
 * variable limit, so composing fails only when PATH plus the toolchain folder and
 * its separator would pass 32767 characters. */
bool package_builder_compose_build_path(const char *toolchain_bin, const char *path_env,
                                        char *out, size_t out_size);

/* NULL if the build tools can use the package folder. */
const char *package_builder_path_problem(const char *root, const char *disc_id);

/* Start the package build as a child process with nk_platform_spawn_tool (on
 * Android only a tool in the app's native library folder can start). A verified
 * release bundle (#4199) or a per-user download selected to lead PATH on Windows
 * (#4205) sets the child's VULKAN_SDK to its own msys64/ucrt64 prefix and removes
 * VK_SDK_PATH. Other builds inherit both unchanged. */
NkResult package_builder_start(
    PackageBuildSession *session,
    const char *python_path,
    const char *cli_path,
    const char *user_data_root,
    const char *log_dir
);

/* Poll for newly streamed lines and child process completion. */
void package_builder_poll(PackageBuildSession *session, uint64_t current_time_ms);
/* Check for a result before acting on input, without advancing the elapsed clock. */
void package_builder_refresh(PackageBuildSession *session);

/* Whether a build of this session is still alive: it runs, or it was cancelled and its
   process has not ended yet. The one question for a new build and for whatever deletes or
   moves the folders a build writes to (#5921). */
bool package_builder_is_alive(const PackageBuildSession *session);

/* Terminate child process cleanly and transition to CANCELLED. */
void package_builder_cancel(PackageBuildSession *session);

/* What the host is told about a running build (#5103). Android keeps the build going in a
   foreground service while the screen is off or another app is in front, with this progress in
   its notification; other hosts are told nothing. */
typedef struct {
    bool running;      /* a build's child process runs (is_building) */
    int percent;       /* compile parts done, 0 to 100; -1 until the compile stage counts them */
    int process_id;    /* the child's process ID while running, else 0 */
    char title[NK_MAX_TITLE_LEN];  /* the game's title while running, else empty */
} PackageBuildHostState;

/* The state `session` is in for the host. A session that is not building reads as all zero, so
   a build's end is one change however it ended. */
void package_builder_host_state(const PackageBuildSession *session, PackageBuildHostState *out);
/* Whether the host must be told again: anything in the two states differs. */
bool package_builder_host_state_changed(const PackageBuildHostState *before,
                                        const PackageBuildHostState *now);

#ifdef __cplusplus
}
#endif

#endif /* NAKAGAWA_PACKAGE_BUILDER_H */
