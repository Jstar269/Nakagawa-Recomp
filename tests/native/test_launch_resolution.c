/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Launch-session resolution: identity-bound runtime/image discovery, sibling
 * image discovery, and save routing.
 *
 * Hostile contract (#366): generic launch resolution may only select a
 * runtime/image from the selected title's own validated identity
 * (catalog game_name / title id). A stale sibling-title build, a root-level
 * binary, or a retail-specific image probe must never satisfy another title;
 * identity disagreement between session disc and title is rejected before any
 * spawn. The alongside-image and save-routing behaviours remain host-shaped
 * regressions: the sibling transform must work for extensionless POSIX names
 * and replace, not append to, a Windows extension.
 *
 * These tests run identically on Win32 and POSIX: nothing here depends on a
 * particular separator or on an executable carrying an extension.
 */

#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nk_font.h"
#include "nk_iso.h"
#include "nk_launch.h"
#include "nk_memstick_layout.h"
#include "nk_pbp_homebrew.h"
#include "nk_psp_keystore.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_title_manifest.h"
#include "nk_types.h"
#include "native_test_isolation.h"
#include "picture_controls.h"
#include "recomp.h"   /* the runtime's SR_LAUNCHER_DISPLAY_BOUNDS reader */

/* The per-run root setup and its recursive cleanup run inside assert(); keep
 * them even in a build that defines NDEBUG (#735). */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(_WIN32) && !defined(_WIN64)
#include <signal.h>
#include <sys/resource.h>
#include <utime.h>
#endif

#if defined(_WIN32) || defined(_WIN64)
#include <direct.h>
#include <process.h>
#include <fcntl.h>
#include <io.h>
#include "nk_win32_path.h"
#include <psapi.h>
#include <wchar.h>
#define test_rmdir _rmdir
#else
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#define test_rmdir rmdir
#endif

static const NkTitleEntry *lookup_title_snapshot(
    const char *title_id, NkTitleEntrySnapshot *snapshot) {
    return snapshot && nk_title_catalog_find_by_id(title_id, snapshot)
        ? &snapshot->entry : NULL;
}

static void make_catalog_data_root(const char *root, const char *title_id) {
    NkTitleEntrySnapshot snapshot = {0};
    const NkTitleEntry *entry = lookup_title_snapshot(title_id, &snapshot);
    assert(entry != NULL);
    if (entry->data_root && entry->data_root[0]) {
        char path[NK_MAX_PATH * 2];
        char separator = nk_platform_path_separator();
        int written = snprintf(path, sizeof(path), "%s%c%s", root, separator,
                              entry->data_root);
        assert(written > 0 && (size_t)written < sizeof(path));
        for (size_t i = 0; path[i]; i++) {
            if (path[i] == '/' || path[i] == '\\') path[i] = separator;
        }
        assert(nk_platform_mkdir_p(path));
    }
    nk_title_catalog_snapshot_release(&snapshot);
}

static void write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    if (data && *data) {
        assert(fwrite(data, 1, strlen(data), f) == strlen(data));
    }
    fclose(f);
}

/* A disc image as the homebrew import writes it, as far as a launch looks: the primary
   volume descriptor with the import's volume identifier (nk_pbp_homebrew.c). */
/* Link-escape legs (review of #2426, N2/m1) this host could not run because it cannot make
   a folder link. Any such leg makes the run end in SKIP (exit 77), never a pass. */
static int s_link_legs_not_run;

/* Bring In legs this host could not run because a path they publish passes its file-path
   limit (#3854): MAX_PATH on Windows without long paths, NK_MAX_PATH elsewhere. Each leg
   first checks that Bring In names the limit (BRING_IN_PATH_TOO_LONG) and writes nothing;
   any such leg makes the run end in SKIP (exit 77), never a pass. */
static int s_path_limit_legs_not_run;

/* Non-Bring In fixture legs this host could not run because a scratch path under `base`
   passes the file-path limit (#3859). The gate in main() names them before any fixture is
   made and the run ends in SKIP (exit 77), never an assert on a scratch folder. */
static int s_fixture_path_legs_not_run;

/* A folder link at link_path leading to target: a symlink on POSIX, a junction (which needs
   no rights) on Windows. False where the host cannot make one. */
static bool make_folder_link(const char *link_path, const char *target) {
#ifdef _WIN32
    char command[NK_MAX_PATH * 8];
    int written = snprintf(command, sizeof(command), "cmd /c mklink /J \"%s\" \"%s\" >NUL",
                           link_path, target);
    return written > 0 && (size_t)written < sizeof(command) && system(command) == 0;
#else
    return symlink(target, link_path) == 0;
#endif
}

static void write_homebrew_image(const char *path, bool imported) {
    static unsigned char head[17u * 2048u];
    unsigned char *pvd = head + 16u * 2048u;
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    memset(head, 0, sizeof(head));
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    memset(pvd + 8, ' ', 64);
    memcpy(pvd + 40, imported ? "NAKAGAWA_HOMEBREW" : "SOME_OTHER_DISC", imported ? 17 : 15);
    assert(fwrite(head, 1, sizeof(head), f) == sizeof(head));
    assert(fclose(f) == 0);
}

/* A package that holds nothing but a PARAM.SFO with this title (at most 63 bytes). */
static void write_titled_package(const char *path, const char *title) {
    unsigned char pbp[40 + 108] = "\0PBP";
    unsigned char *sfo = pbp + 40;
    FILE *f = fopen(path, "wb");
    assert(f != NULL && strlen(title) < 64u);
    pbp[4] = 0; pbp[5] = 0; pbp[6] = 1;
    pbp[8] = 40;
    for (int i = 1; i < 8; ++i) pbp[8 + 4 * i] = sizeof(pbp);
    memcpy(sfo, "\0PSF\1\1\0\0", 8);
    sfo[8] = 36;                                 /* key table */
    sfo[12] = 44;                                /* data table */
    sfo[16] = 1;                                 /* one entry */
    sfo[22] = 0x04; sfo[23] = 0x02;              /* offset 0 in the key table; UTF-8 text */
    sfo[24] = (unsigned char)(strlen(title) + 1u);
    sfo[28] = 64;
    memcpy(sfo + 36, "TITLE", 6);
    memcpy(sfo + 44, title, strlen(title) + 1u);
    assert(fwrite(pbp, 1, sizeof(pbp), f) == sizeof(pbp));
    assert(fclose(f) == 0);
}

/* Start the probe, wait for it, and read what it reported into observed. */
static void run_probe(NkLaunchSession *session, const char *report_path, char *observed,
                      size_t observed_cap) {
    FILE *report;
    size_t got;
    NkResult started = nk_launch_start(session);
    if (started != NK_OK) fprintf(stderr, "[LAUNCH_TEST] child start: %s\n", session->last_error);
    assert(started == NK_OK);
    assert(nk_launch_wait(session, -1) == 0);
    nk_launch_stop(session);
    report = fopen(report_path, "rb");
    assert(report != NULL);
    got = fread(observed, 1, observed_cap - 1u, report);
    observed[got] = '\0';
    assert(!ferror(report));
    assert(fclose(report) == 0);
}

/* Copy src into a fixed field of the session, which must hold it whole. */
static void copy_field(char *field, size_t field_size, const char *src) {
    size_t length = strlen(src);
    assert(length < field_size);
    memcpy(field, src, length + 1u);
}

static char *read_text_file(const char *path);
static void homebrew_import(const char *key, const char *source_folder, char iso[NK_MAX_PATH]);
static void homebrew_first_move_launch(NkLaunchSession *session, const char *root,
                                       const char *report_path, char *observed,
                                       size_t observed_cap);
static void launch_join_path(char *out, size_t out_size, const char *dir,
                             char sep, const char *name);

static void assert_file_text(const char *path, const char *expected) {
    char *text = read_text_file(path);
    assert(text != NULL && strcmp(text, expected) == 0);
    free(text);
}

/* The whole file as text (NUL-terminated), or NULL when it cannot be read. */
static char *read_text_file(const char *path) {
    FILE *f = nk_fopen_utf8(path, "rb");
    char *text;
    long size;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    text = (char *)malloc((size_t)size + 1u);
    if (text && fread(text, 1, (size_t)size, f) != (size_t)size) {
        free(text);
        text = NULL;
    }
    if (text) text[size] = '\0';
    fclose(f);
    return text;
}

static void set_environment_value(const char *name, const char *value) {
#if defined(_WIN32) || defined(_WIN64)
    assert(_putenv_s(name, value) == 0);
#else
    assert(setenv(name, value, 1) == 0);
#endif
}

static void restore_environment_value(const char *name, const char *value,
                                      bool was_set) {
#if defined(_WIN32) || defined(_WIN64)
    assert(_putenv_s(name, was_set ? value : "") == 0);
#else
    if (was_set) assert(setenv(name, value, 1) == 0);
    else assert(unsetenv(name) == 0);
#endif
}

/* Set `name` to a UTF-8 `value` the way a wrapper's environment carries it: on Windows through
 * the wide environment (the narrow CRT copy then holds only the code-page approximation). */
static void set_environment_utf8(const char *name, const char *value) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide_name[64];
    WCHAR wide_value[1024];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide_name, 64) > 0);
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1, wide_value, 1024) > 0);
    assert(_wputenv_s(wide_name, wide_value) == 0);
#else
    assert(setenv(name, value, 1) == 0);
#endif
}

/* The process's current directory, in UTF-8, and a change to another one. */
static void test_get_cwd(char *out, size_t cap) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[1024];
    assert(_wgetcwd(wide, 1024) != NULL);
    assert(WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)cap, NULL, NULL) > 0);
#else
    assert(getcwd(out, cap) != NULL);
#endif
}

static void test_set_cwd(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[1024];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024) > 0);
    assert(_wchdir(wide) == 0);
#else
    assert(chdir(path) == 0);
#endif
}

static char *capture_environment_value(const char *name, bool *was_set) {
    const char *current = getenv(name);
    *was_set = current != NULL;
    if (!current) return NULL;

    size_t length = strlen(current);
    char *copy = (char *)malloc(length + 1);
    assert(copy != NULL);
    memcpy(copy, current, length + 1);
    return copy;
}

static void copy_executable(const char *source_path, const char *destination_path) {
    FILE *source = fopen(source_path, "rb");
    FILE *destination = fopen(destination_path, "wb");
    assert(source != NULL);
    assert(destination != NULL);

    uint8_t buffer[16384];
    size_t count;
    while ((count = fread(buffer, 1, sizeof(buffer), source)) != 0) {
        assert(fwrite(buffer, 1, count, destination) == count);
    }
    assert(!ferror(source));
#if !defined(_WIN32) && !defined(_WIN64)
    assert(fchmod(fileno(destination), S_IRUSR | S_IWUSR | S_IXUSR) == 0);
#endif
    assert(fclose(destination) == 0);
    assert(fclose(source) == 0);
}

/* SR_NICKNAME as the runtime reads it, UTF-8 (sr_utf8_env_alloc): through the wide environment
 * on Windows, where the narrow getenv() yields active-code-page bytes. NULL when it is unset. */
static const char *probe_env_utf8(const char *name, char *out, size_t cap) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide_name[64];
    WCHAR wide_value[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, wide_name, 64) <= 0) return NULL;
    SetLastError(0); /* an empty value also answers 0, without ERROR_ENVVAR_NOT_FOUND */
    DWORD n = GetEnvironmentVariableW(wide_name, wide_value, 1024);
    if (n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return NULL;
    if (n >= 1024) return NULL;
    wide_value[n] = 0;
    if (WideCharToMultiByte(CP_UTF8, 0, wide_value, -1, out, (int)cap, NULL, NULL) <= 0)
        return NULL;
    return out;
#else
    const char *value = getenv(name);
    if (!value) return NULL;
    snprintf(out, cap, "%s", value);
    return out;
#endif
}

static bool relay_test_write_output(void);

static int write_launch_environment_probe(void) {
    const char *report_path = getenv("NK_LAUNCH_TEST_REPORT_FILE");
    if (!report_path || !*report_path) return 2;

    FILE *f = fopen(report_path, "wb");
    if (!f) return 3;
    const char *iso = getenv("PSP_ISO");
    const char *unrelated = getenv("NK_LAUNCH_TEST_UNRELATED");
    const char *fps = getenv("SR_FPS_CAP");
    const char *vsync = getenv("SR_VSYNC");
    const char *pause_in_background = getenv("SR_PAUSE_IN_BACKGROUND");
    const char *scale = getenv("SR_RESOLUTION_SCALE");
    const char *present_scaling = getenv("SR_PRESENT_SCALING");
    const char *present_upscale = getenv("SR_PRESENT_UPSCALE");
    const char *movie_upscale = getenv("SR_MOVIE_UPSCALE");
    const char *low_latency = getenv("SR_LOW_LATENCY");
    const char *hdr = getenv("SR_HDR");
    const char *picture = getenv("SR_PICTURE");
    const char *fullscreen = getenv("SR_FULLSCREEN");
    const char *launcher_display = getenv("SR_LAUNCHER_DISPLAY_BOUNDS");
    const char *volume = getenv("SR_MASTER_VOLUME");
    const char *input_profile = getenv("NK_INPUT_PROFILE");
    const char *novbpace = getenv("SR_NOVBPACE");
    const char *font_dir = getenv("SR_FONTDIR");
    const char *data_root = getenv("SR_DATAROOT");
    const char *module_dir = getenv("SR_MODULE_DIR");
    const char *user_data_root = getenv("SR_USER_DATA_ROOT");
    const char *game_title = getenv("SR_GAME_TITLE");
    const char *disc_id = getenv("SR_DISC_ID");
    const char *ui_root = getenv("SR_UI_ROOT");
    const char *experimental_60hz = getenv("SR_EXPERIMENTAL_60HZ");
    const char *developer_mode = getenv("SR_DEVELOPER_MODE");
    const char *reduce_motion = getenv("SR_REDUCE_MOTION");
    const char *scale_not_kept = getenv("SR_RENDER_SCALE_NOT_KEPT");
    const char *confirm_button = getenv("SR_CONFIRM_BUTTON");
    const char *ace = getenv("SR_ACE");
    const char *captions = getenv("SR_MOVIE_CAPTIONS");
    const char *ace_load_auto = getenv("SR_ACE_LOAD_AUTO");
    const char *ff_speed = getenv("SR_FAST_FORWARD_SPEED");
    const char *ace_report = getenv("SR_ACE_REPORT");
    const char *texpack = getenv("SR_TEX_REPLACE");
    const char *texdump = getenv("SR_TEX_DUMP");
    const char *retired_glyphs = getenv("SR_GLYPHS");
    const char *retired_tex_scale = getenv("SR_TEX_SCALE");
    const char *retired_smart_2d = getenv("SR_SMART_2D");
    const char *host_time_zone = getenv("SR_HOST_TIME_ZONE");
    const char *code_capture = getenv("SR_CODE_CAPTURE");
    const char *boot_path = getenv("SR_BOOT_PATH");
    const char *adhoc_enabled = getenv("SR_ADHOC_ENABLED");
    const char *offline = getenv("SR_OFFLINE_FILE");
    const char *adhoc_name_mark = getenv("SR_ADHOC_NAME_MARK");
    const char *adhoc_server = getenv("SR_ADHOC_SERVER");
    const char *adhoc_offset = getenv("SR_ADHOC_PORT_OFFSET");
    const char *adhoc_off_file = getenv("SR_ADHOC_OFF_FILE");
    const char *local_play_host = getenv("SR_LOCAL_PLAY_HOST");
    const char *adhoc_build = getenv("SR_ADHOC_BUILD");
    const char *cross_play = getenv("SR_ADHOC_CROSS_PLAY");
    const char *room_tag = getenv("SR_ADHOC_ROOM_TAG");
    char nickname_utf8[512];
    const char *nickname = probe_env_utf8("SR_NICKNAME", nickname_utf8, sizeof(nickname_utf8));
    const char *cheats = getenv("SR_CHEATS");
    const char *cheats_file = getenv("SR_CHEATS_FILE");
    const char *cheats_choices = getenv("SR_CHEATS_CHOICES");
    const char *window_required = getenv("SR_WINDOW_REQUIRED");
    int ok = fprintf(f,
                     "PSP_ISO=%s\n"
                     "NK_LAUNCH_TEST_UNRELATED=%s\n"
                     "SR_FPS_CAP=%s\n"
                     "SR_VSYNC=%s\n"
                     "SR_RESOLUTION_SCALE=%s\n"
                     "SR_PRESENT_SCALING=%s\n"
                     "SR_PRESENT_UPSCALE=%s\n"
                     "SR_MOVIE_UPSCALE=%s\n"
                     "SR_LOW_LATENCY=%s\n"
                     "SR_HDR=%s\n"
                     "SR_PICTURE=%s\n"
                     "SR_FULLSCREEN=%s\n"
                     "SR_LAUNCHER_DISPLAY_BOUNDS=%s\n"
                     "SR_MASTER_VOLUME=%s\n"
                     "NK_INPUT_PROFILE=%s\n"
                     "SR_NOVBPACE=%s\n"
                     "SR_FONTDIR=%s\n"
                     "SR_DATAROOT=%s\n"
                     "SR_MODULE_DIR=%s\n"
                     "SR_USER_DATA_ROOT=%s\n"
                     "SR_GAME_TITLE=%s\n"
                     "SR_DISC_ID=%s\n"
                     "SR_UI_ROOT=%s\n"
                     "SR_EXPERIMENTAL_60HZ=%s\n"
                     "SR_DEVELOPER_MODE=%s\n"
                     "SR_REDUCE_MOTION=%s\n"
                     "SR_RENDER_SCALE_NOT_KEPT=%s\n"
                     "SR_CONFIRM_BUTTON=%s\n"
                     "SR_ACE=%s\n"
                     "SR_MOVIE_CAPTIONS=%s\n"
                     "SR_ACE_LOAD_AUTO=%s\n"
                     "SR_FAST_FORWARD_SPEED=%s\n"
                     "SR_ACE_REPORT=%s\n"
                     "SR_TEX_REPLACE=%s\n"
                     "SR_TEX_DUMP=%s\n"
                     "SR_GLYPHS=%s\n"
                     "SR_TEX_SCALE=%s\n"
                     "SR_SMART_2D=%s\n"
                     "SR_HOST_TIME_ZONE=%s\n"
                     "SR_CODE_CAPTURE=%s\nSR_MISS_SEEDS=%s\n"
                     "SR_BOOT_PATH=%s\n"
                     "SR_NICKNAME=%s\n"
                     "SR_ADHOC_ENABLED=%s\n"
                     "SR_OFFLINE_FILE=%s\n"
                     "SR_ADHOC_NAME_MARK=%s\n"
                     "SR_ADHOC_SERVER=%s\n"
                     "SR_ADHOC_PORT_OFFSET=%s\n"
                     "SR_ADHOC_OFF_FILE=%s\n"
                     "SR_LOCAL_PLAY_HOST=%s\n"
                     "SR_ADHOC_BUILD=%s\n"
                     "SR_ADHOC_CROSS_PLAY=%s\n"
                     "SR_ADHOC_ROOM_TAG=%s\n"
                     "SR_CHEATS=%s\n"
                     "SR_CHEATS_FILE=%s\n",
                     iso ? iso : "<unset>",
                     unrelated ? unrelated : "<unset>",
                     fps ? fps : "<unset>",
                     vsync ? vsync : "<unset>",
                     scale ? scale : "<unset>",
                     present_scaling ? present_scaling : "<unset>",
                     present_upscale ? present_upscale : "<unset>",
                     movie_upscale ? movie_upscale : "<unset>",
                     low_latency ? low_latency : "<unset>",
                     hdr ? hdr : "<unset>",
                     picture ? picture : "<unset>",
                     fullscreen ? fullscreen : "<unset>",
                     launcher_display ? launcher_display : "<unset>",
                     volume ? volume : "<unset>",
                     input_profile ? input_profile : "<unset>",
                     novbpace ? novbpace : "<unset>",
                     font_dir ? font_dir : "<unset>",
                     data_root ? data_root : "<unset>",
                     module_dir ? module_dir : "<unset>",
                     user_data_root ? user_data_root : "<unset>",
                     game_title ? game_title : "<unset>",
                     disc_id ? disc_id : "<unset>",
                     ui_root ? ui_root : "<unset>",
                     experimental_60hz ? experimental_60hz : "<unset>",
                     developer_mode ? developer_mode : "<unset>",
                     reduce_motion ? reduce_motion : "<unset>",
                     scale_not_kept ? scale_not_kept : "<unset>",
                     confirm_button ? confirm_button : "<unset>",
                     ace ? ace : "<unset>",
                     captions ? captions : "<unset>",
                     ace_load_auto ? ace_load_auto : "<unset>",
                     ff_speed ? ff_speed : "<unset>",
                     ace_report ? ace_report : "<unset>",
                     texpack ? texpack : "<unset>",
                     texdump ? texdump : "<unset>",
                     retired_glyphs ? retired_glyphs : "<unset>",
                     retired_tex_scale ? retired_tex_scale : "<unset>",
                     retired_smart_2d ? retired_smart_2d : "<unset>",
                     host_time_zone ? host_time_zone : "<unset>",
                     code_capture ? code_capture : "<unset>",
                     getenv("SR_MISS_SEEDS") ? getenv("SR_MISS_SEEDS") : "<unset>",
                     boot_path ? boot_path : "<unset>",
                     nickname ? nickname : "<unset>",
                     adhoc_enabled ? adhoc_enabled : "<unset>",
                     offline ? offline : "<unset>",
                     adhoc_name_mark ? adhoc_name_mark : "<unset>",
                     adhoc_server ? adhoc_server : "<unset>",
                     adhoc_offset ? adhoc_offset : "<unset>",
                     adhoc_off_file ? adhoc_off_file : "<unset>",
                     local_play_host ? local_play_host : "<unset>",
                     adhoc_build ? adhoc_build : "<unset>",
                     cross_play ? cross_play : "<unset>",
                     room_tag ? room_tag : "<unset>",
                     cheats ? cheats : "<unset>",
                     cheats_file ? cheats_file : "<unset>") >= 0;
    if (fprintf(f, "SR_CHEATS_CHOICES=%s\n", cheats_choices ? cheats_choices : "<unset>") < 0) ok = 0;
    if (fprintf(f, "SR_PAUSE_IN_BACKGROUND=%s\n",
                pause_in_background ? pause_in_background : "<unset>") < 0)
        ok = 0;
    static const char *const recording[] = {"SR_RECORD", "SR_RECORD_PLAYED", "SR_DETERMINISTIC_CLOCK",
                                            "SR_REPLAY_CHECKPOINT_EVERY", "SR_REPLAY", "SR_SAVESTATE_DIR"};
    for (size_t i = 0; i < sizeof(recording) / sizeof(recording[0]); i++) {
        const char *value = getenv(recording[i]);
        if (fprintf(f, "%s=%s\n", recording[i], value ? value : "<unset>") < 0) ok = 0;
    }
    if (fprintf(f, "SR_WINDOW_REQUIRED=%s\n", window_required ? window_required : "<unset>") < 0)
        ok = 0;
    if (fclose(f) != 0) ok = 0;
    /* The game's output (#3750), when the test asks for it. */
    if (!relay_test_write_output()) ok = 0;
    /* Subtest 21 sets NK_LAUNCH_TEST_DIE so the probe ends without an exit status the wait can
     * tell from a timeout's: killed by a signal on POSIX, exit code 0xFFFFFFFF on Windows. */
    if (getenv("NK_LAUNCH_TEST_DIE") != NULL) {
#if defined(_WIN32) || defined(_WIN64)
        ExitProcess(0xFFFFFFFFu);
#else
        raise(SIGKILL);
#endif
    }
#if !defined(_WIN32) && !defined(_WIN64)
    /* Subtest 21 sets NK_LAUNCH_TEST_OUTLIVE_STOP for the probe that outlives nk_launch_stop:
     * it says in "<path>.ready" that it runs, and ends with code 9 once <path> exists. The
     * test names it to the platform's seam, so no stop reaches it. */
    const char *outlive_stop = getenv("NK_LAUNCH_TEST_OUTLIVE_STOP");
    if (outlive_stop != NULL) {
        char ready[1100];
        snprintf(ready, sizeof(ready), "%s.ready", outlive_stop);
        FILE *mark = fopen(ready, "wb");
        if (mark == NULL || fclose(mark) != 0) return 5;
        const struct timespec nap = { 0, 10000000L };
        for (int i = 0; i < 3000 && access(outlive_stop, F_OK) != 0; ++i) (void)nanosleep(&nap, NULL);
        return 9;
    }
#endif
    /* Subtest 21 sets NK_LAUNCH_TEST_HOLD so the probe stays alive long
     * enough for nk_launch_stop to have a running child to stop. */
    if (getenv("NK_LAUNCH_TEST_HOLD") != NULL) {
#if defined(_WIN32) || defined(_WIN64)
        Sleep(30000);
#else
        sleep(30);
#endif
    }
    return ok ? 0 : 4;
}

/* True once the process with this id has exited, waiting up to timeout_ms.
 * nk_launch_stop closes the session's own handles, so the check goes through
 * the OS by pid, as test_posix_process.c and test_win32_process.c do. */
static bool test_child_exited(int pid, unsigned timeout_ms) {
#if defined(_WIN32) || defined(_WIN64)
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (h == NULL) return GetLastError() == ERROR_INVALID_PARAMETER;
    DWORD res = WaitForSingleObject(h, (DWORD)timeout_ms);
    CloseHandle(h);
    return res == WAIT_OBJECT_0;
#else
    /* The POSIX stop path reaps the child before it returns. */
    (void)timeout_ms;
    return kill((pid_t)pid, 0) != 0 && errno == ESRCH;
#endif
}

/* Milliseconds on a clock that only goes forward, for the stop tests. */
static uint64_t test_stop_clock_ms(void) {
#if defined(_WIN32) || defined(_WIN64)
    return (uint64_t)GetTickCount64();
#else
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
#endif
}

static void write_valid_elf(const char *path, uint32_t base, uint32_t entry);
static void write_bytes(const char *path, const void *data, size_t size);
static bool ends_with(const char *s, const char *suffix);
static void make_game(NkGameEntry *game, const char *iso_path);

static void test_no_iso_child_environment(const char *test_executable,
                                          const char *base, char sep) {
    printf("[LAUNCH_TEST] Subtest 18: no-ISO child environment isolation\n");
    fflush(stdout);

    char root[800];
    char runtime_dir[900];
    char runtime_path[1000];
    char image_path[1000];
    char stage_root[900];
    char staged_eboot[1000];
    char staged_xbdata[1000];
    char report_path[1000];
    char absolute_test_executable[1000];
    snprintf(root, sizeof(root), "%s%cno_iso_environment", base, sep);
    snprintf(runtime_dir, sizeof(runtime_dir), "%s%cbuild%cdisplay-smoke",
             root, sep, sep);
#if defined(_WIN32) || defined(_WIN64)
    snprintf(runtime_path, sizeof(runtime_path), "%s%cdisplay-smoke.exe",
             runtime_dir, sep);
#else
    snprintf(runtime_path, sizeof(runtime_path), "%s%cdisplay-smoke",
             runtime_dir, sep);
#endif
    snprintf(image_path, sizeof(image_path), "%s%cdisplay-smoke_image.bin",
             runtime_dir, sep);
    snprintf(stage_root, sizeof(stage_root), "%s%cprepared", root, sep);
    snprintf(staged_eboot, sizeof(staged_eboot), "%s%cEBOOT.BIN",
             stage_root, sep);
    snprintf(staged_xbdata, sizeof(staged_xbdata), "%s%cxbdata",
             stage_root, sep);
    snprintf(report_path, sizeof(report_path), "%s%creport.txt", root, sep);

    assert(nk_platform_mkdir_p(root));
    assert(nk_platform_mkdir_p(runtime_dir));
    assert(nk_platform_mkdir_p(staged_xbdata));
    assert(nk_platform_absolute_path(test_executable, absolute_test_executable,
                                     sizeof(absolute_test_executable)));
    copy_executable(absolute_test_executable, runtime_path);
    write_file(image_path, "synthetic image");
    write_valid_elf(staged_eboot, 0x08810000u, 0x08810000u);

    NkGameEntry game;
    NkLaunchSession session;
    make_game(&game, "");
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00006");
    snprintf(game.title_id, sizeof(game.title_id), "display-smoke-v1");
    make_catalog_data_root(stage_root, game.title_id);
    assert(strlen(stage_root) < sizeof(game.prepared_root));
    memcpy(game.prepared_root, stage_root, strlen(stage_root) + 1);
    game.assets_staged = true;

    /* --user-data-root: the player overrides the per-user data directory with the same platform
     * call used here. The override must reach the child as SR_USER_DATA_ROOT, not the default. */
    char custom_user_root[NK_MAX_PATH * 4];
    snprintf(custom_user_root, sizeof(custom_user_root), "%s%cuser_data_override", root, sep);
    assert(nk_platform_mkdir_p(custom_user_root));
    assert(nk_platform_set_app_data_dir_override(custom_user_root));
    {
        /* Every per-user folder follows the override: the data folder is the root itself and
           settings, cache, logs and saves are folders in it, so a player opened on another root
           reads and writes nothing of the default profile. */
        static const struct { NkPathType type; const char *leaf; } folders[] = {
            {NK_PATH_CONFIG, "config"}, {NK_PATH_CACHE, "cache"},
            {NK_PATH_LOGS, "logs"}, {NK_PATH_SAVES, "saves"},
        };
        char resolved[NK_MAX_PATH];
        char expected[NK_MAX_PATH * 4 + 16];
        assert(nk_platform_resolve_path(NK_PATH_DATA, resolved, sizeof(resolved)));
        assert(strcmp(resolved, custom_user_root) == 0);
        for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
            snprintf(expected, sizeof(expected), "%s%c%s", custom_user_root, sep, folders[i].leaf);
            assert(nk_platform_resolve_path(folders[i].type, resolved, sizeof(resolved)));
            assert(strcmp(resolved, expected) == 0);
        }
    }

    /* One font root: the per-user data directory (the override above in this run). Fonts are
     * imported there, so the launcher exports the root to the runtime. A cache under the package
     * root is not the one the runtime reads. */
    char per_user_root[NK_MAX_PATH];
    assert(nk_platform_get_app_data_dir(per_user_root, sizeof(per_user_root)));
    char per_user_fonts[NK_MAX_PATH * 2];
    char per_user_cache[NK_MAX_PATH * 2 + 32];
    char per_user_manifest[NK_MAX_PATH * 4];
    snprintf(per_user_fonts, sizeof(per_user_fonts), "%s%cfonts", per_user_root, sep);
    snprintf(per_user_cache, sizeof(per_user_cache), "%s%cv2", per_user_fonts, sep);
    snprintf(per_user_manifest, sizeof(per_user_manifest), "%s%cmanifest.json", per_user_cache, sep);
    char package_fonts[NK_MAX_PATH * 2];
    char package_cache[NK_MAX_PATH * 2 + 32];
    char package_manifest[NK_MAX_PATH * 4];
    snprintf(package_fonts, sizeof(package_fonts), "%s%cfonts", root, sep);
    snprintf(package_cache, sizeof(package_cache), "%s%cv2", package_fonts, sep);
    snprintf(package_manifest, sizeof(package_manifest), "%s%cmanifest.json", package_cache, sep);
    assert(nk_platform_mkdir_p(per_user_cache));
    assert(nk_platform_mkdir_p(package_cache));
    write_file(per_user_manifest, "{}");
    write_file(package_manifest, "{}");
    /* The project fonts the launcher falls back to. The per-user manifest above is a partial
     * import (it stands for one or more slots); the runtime still serves the project font for
     * the slots it does not cover, so SR_FONTDIR names this directory and never the cache. */
    char project_font[NK_MAX_PATH * 2];
    snprintf(project_font, sizeof(project_font), "%s%cfont", root, sep);
    assert(nk_platform_mkdir_p(project_font));

    bool had_iso;
    bool had_report;
    bool had_unrelated;
    char *old_iso = capture_environment_value("PSP_ISO", &had_iso);
    char *old_report = capture_environment_value("NK_LAUNCH_TEST_REPORT_FILE",
                                                 &had_report);
    char *old_unrelated = capture_environment_value("NK_LAUNCH_TEST_UNRELATED",
                                                   &had_unrelated);
    bool had_novbpace;
    char *old_novbpace = capture_environment_value("SR_NOVBPACE", &had_novbpace);
    bool had_user_root;
    char *old_user_root = capture_environment_value("SR_USER_DATA_ROOT", &had_user_root);
    bool had_game_title;
    char *old_game_title = capture_environment_value("SR_GAME_TITLE", &had_game_title);
    bool had_ui_root;
    char *old_ui_root = capture_environment_value("SR_UI_ROOT", &had_ui_root);
    set_environment_value("PSP_ISO", "poisoned-parent.iso");
    set_environment_value("SR_NOVBPACE", "1");
    set_environment_value("NK_LAUNCH_TEST_REPORT_FILE", report_path);
    set_environment_value("NK_LAUNCH_TEST_UNRELATED", "preserve-me");
    /* An inherited SR_USER_DATA_ROOT must not reach the child: the session's root wins. */
    set_environment_value("SR_USER_DATA_ROOT", "poisoned-parent-root");
    /* Nor another game's name or another player's folder (the pause overlay's, #1159). */
    set_environment_value("SR_GAME_TITLE", "poisoned-parent-title");
    set_environment_value("SR_UI_ROOT", "poisoned-parent-ui-root");
    /* An inherited 60 Hz opt-in must not reach the child: only the session decides. */
    bool had_60hz;
    char *old_60hz = capture_environment_value("SR_EXPERIMENTAL_60HZ", &had_60hz);
    set_environment_value("SR_EXPERIMENTAL_60HZ", "1");
    /* Nor an inherited developer mode (#314): the launcher's setting decides. */
    bool had_developer;
    char *old_developer = capture_environment_value("SR_DEVELOPER_MODE", &had_developer);
    set_environment_value("SR_DEVELOPER_MODE", "1");
    /* Nor an inherited Reduce motion choice: the launcher's setting decides. */
    bool had_reduce_motion;
    char *old_reduce_motion = capture_environment_value("SR_REDUCE_MOTION", &had_reduce_motion);
    set_environment_value("SR_REDUCE_MOTION", "on");
    /* Nor an inherited confirm button (#2576). */
    bool had_confirm;
    char *old_confirm = capture_environment_value("SR_CONFIRM_BUTTON", &had_confirm);
    set_environment_value("SR_CONFIRM_BUTTON", "east");
    /* Nor an inherited Pause in background (#5865). */
    bool had_pause_in_background;
    char *old_pause_in_background = capture_environment_value("SR_PAUSE_IN_BACKGROUND",
                                                              &had_pause_in_background);
    set_environment_value("SR_PAUSE_IN_BACKGROUND", "1");
    /* Nor an inherited nickname (#2197): the session's, the neutral "Player" that
       nk_launch_prepare_session gives a launch the player did not configure, masks it. */
    bool had_nickname;
    char *old_nickname = capture_environment_value("SR_NICKNAME", &had_nickname);
    set_environment_value("SR_NICKNAME", "poisoned-parent-nickname");
    /* Nor inherited cheats (#2639): a session that did not turn them on runs without them,
       whatever switch and file the parent had. */
    bool had_cheats, had_cheats_file;
    char *old_cheats = capture_environment_value("SR_CHEATS", &had_cheats);
    char *old_cheats_file = capture_environment_value("SR_CHEATS_FILE", &had_cheats_file);
    bool had_cheats_choices;
    char *old_cheats_choices = capture_environment_value("SR_CHEATS_CHOICES", &had_cheats_choices);
    set_environment_value("SR_CHEATS_CHOICES", "poisoned-parent-choices");
    set_environment_value("SR_CHEATS", "1");
    set_environment_value("SR_CHEATS_FILE", "poisoned-parent-cheats");
    /* Nor an inherited Ace Mode line (src/rt/ace.h): a session the player did not resolve on
       is authentic, "off", and exports no report path (A1). */
    /* Nor an inherited presentation upscaler (#1273): an authentic session runs it off. */
    bool had_upscale;
    char *old_upscale = capture_environment_value("SR_PRESENT_UPSCALE", &had_upscale);
    set_environment_value("SR_PRESENT_UPSCALE", "fsr1");
    /* Nor an inherited movie upscaler: authentic runs it off, an enhanced session follows the setting. */
    bool had_movie;
    char *old_movie = capture_environment_value("SR_MOVIE_UPSCALE", &had_movie);
    set_environment_value("SR_MOVIE_UPSCALE", "anime4k");
    /* Nor an inherited low latency (#2299) or HDR output (#2298): authentic runs both off. */
    bool had_hdr;
    char *old_hdr = capture_environment_value("SR_HDR", &had_hdr);
    set_environment_value("SR_HDR", "400");
    bool had_picture;
    char *old_picture = capture_environment_value("SR_PICTURE", &had_picture);   /* #2580, the same */
    set_environment_value("SR_PICTURE", "brightness=150");
    bool had_latency;
    char *old_latency = capture_environment_value("SR_LOW_LATENCY", &had_latency);
    set_environment_value("SR_LOW_LATENCY", "on");
    bool had_ace;
    char *old_ace = capture_environment_value("SR_ACE", &had_ace);
    set_environment_value("SR_ACE", "v1;af=16;text=on;readout=on;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off");
    bool had_ace_load_auto;
    bool had_captions;
    char *old_captions = capture_environment_value("SR_MOVIE_CAPTIONS", &had_captions);
    set_environment_value("SR_MOVIE_CAPTIONS", "parent.txt");
    char *old_ace_load_auto = capture_environment_value("SR_ACE_LOAD_AUTO", &had_ace_load_auto);
    set_environment_value("SR_ACE_LOAD_AUTO", "1");
    bool had_ace_report;
    char *old_ace_report = capture_environment_value("SR_ACE_REPORT", &had_ace_report);
    set_environment_value("SR_ACE_REPORT", "poisoned-parent-report.json");
    /* Nor an inherited texture pack: only a line with texpack=on exports the title's folder. */
    bool had_texpack;
    char *old_texpack = capture_environment_value("SR_TEX_REPLACE", &had_texpack);
    set_environment_value("SR_TEX_REPLACE", "poisoned-parent-pack");
    /* Nor an inherited texture dump: the player starts one from the pause menu, in that run. */
    bool had_texdump;
    char *old_texdump = capture_environment_value("SR_TEX_DUMP", &had_texdump);
    set_environment_value("SR_TEX_DUMP", "1");
    /* Nor a variable a launch-line key retired: the runtime refuses to start while one is set
       (src/rt/ace.c), so one left in the player's environment would stop every game it starts. */
    bool had_glyphs, had_tex_scale, had_smart_2d;
    char *old_glyphs = capture_environment_value("SR_GLYPHS", &had_glyphs);
    set_environment_value("SR_GLYPHS", "on");
    char *old_tex_scale = capture_environment_value("SR_TEX_SCALE", &had_tex_scale);
    set_environment_value("SR_TEX_SCALE", "4");
    char *old_smart_2d = capture_environment_value("SR_SMART_2D", &had_smart_2d);
    set_environment_value("SR_SMART_2D", "on");
    bool had_host_zone;
    char *old_host_zone = capture_environment_value("SR_HOST_TIME_ZONE", &had_host_zone);
    set_environment_value("SR_HOST_TIME_ZONE", "poisoned-parent-zone");
    /* Nor another launcher's display: the game window must open on this launcher's. */
    bool had_launcher_display;
    char *old_launcher_display = capture_environment_value("SR_LAUNCHER_DISPLAY_BOUNDS",
                                                           &had_launcher_display);
    set_environment_value("SR_LAUNCHER_DISPLAY_BOUNDS", "7,7,7,7");
    /* Nor a shell's choice of whether the game may run with no window (#5083). */
    bool had_window_required;
    char *old_window_required = capture_environment_value("SR_WINDOW_REQUIRED",
                                                          &had_window_required);
    set_environment_value("SR_WINDOW_REQUIRED", "0");
    /* With no SR_CODE_CAPTURE of the user's, the launcher names the title's own capture folder
       (#1933); the user's value is checked on the second launch below. */
    bool had_code_capture;
    char *old_code_capture = capture_environment_value("SR_CODE_CAPTURE", &had_code_capture);
    restore_environment_value("SR_CODE_CAPTURE", NULL, false);
    /* Nor inherited opt-in ad hoc online play (#1139): offline stays forced to 0/empty. */
    bool had_adhoc_en, had_adhoc_srv, had_adhoc_off, had_adhoc_off_file;
    char *old_adhoc_en = capture_environment_value("SR_ADHOC_ENABLED", &had_adhoc_en);
    char *old_adhoc_srv = capture_environment_value("SR_ADHOC_SERVER", &had_adhoc_srv);
    char *old_adhoc_off = capture_environment_value("SR_ADHOC_PORT_OFFSET", &had_adhoc_off);
    char *old_adhoc_off_file = capture_environment_value("SR_ADHOC_OFF_FILE", &had_adhoc_off_file);
    set_environment_value("SR_ADHOC_ENABLED", "1");
    bool had_adhoc_mark;
    char *old_adhoc_mark = capture_environment_value("SR_ADHOC_NAME_MARK", &had_adhoc_mark);
    set_environment_value("SR_ADHOC_NAME_MARK", "1");
    set_environment_value("SR_ADHOC_SERVER", "poisoned.adhoc.example:27312");
    set_environment_value("SR_ADHOC_PORT_OFFSET", "9999");
    set_environment_value("SR_ADHOC_OFF_FILE", "poisoned-online-off-file");
    bool had_local_play_host;
    char *old_local_play_host = capture_environment_value("SR_LOCAL_PLAY_HOST", &had_local_play_host);
    set_environment_value("SR_LOCAL_PLAY_HOST", "192.168.77.5/24");
    bool had_adhoc_build;
    char *old_adhoc_build = capture_environment_value("SR_ADHOC_BUILD", &had_adhoc_build);
    set_environment_value("SR_ADHOC_BUILD", "poisoned-build");
    bool had_cross_play;
    char *old_cross_play = capture_environment_value("SR_ADHOC_CROSS_PLAY", &had_cross_play);
    set_environment_value("SR_ADHOC_CROSS_PLAY", "poisoned-switch");
    bool had_room_tag;
    char *old_room_tag = capture_environment_value("SR_ADHOC_ROOM_TAG", &had_room_tag);
    set_environment_value("SR_ADHOC_ROOM_TAG", "1");

    /* The enhanced build launches or nothing does (docs/ENHANCEMENT_CONTRACT.md
       section 9): with no packages/<disc>-enhanced-<id>, neither the developer
       layout that serves this entry nor any other package stands in for it, and
       an id that is not a package name is refused before a path is formed. */
    {
        static NkLaunchSession enhanced_session;
        NkGameEntry enhanced_game = game;
        snprintf(enhanced_game.enhancement_package_id,
                 sizeof(enhanced_game.enhancement_package_id), "fixture-60hz");
        assert(nk_launch_prepare_session(&enhanced_session, &enhanced_game, root) != NK_OK);
        assert(strstr(enhanced_session.last_error, "enhanced runtime package is missing") != NULL);
        assert(enhanced_session.executable_path[0] == '\0');
        assert(!enhanced_session.package_launch);
        assert(!enhanced_session.enhancement_hook_only);
        /* A culling build (contract 9.9) is held to its own folder the same way, and the
           session keeps whether it carries a timing package. */
        snprintf(enhanced_game.enhancement_package_id,
                 sizeof(enhanced_game.enhancement_package_id), "fixture-60hz+fixture-cull");
        assert(nk_launch_prepare_session(&enhanced_session, &enhanced_game, root) != NK_OK);
        assert(strstr(enhanced_session.last_error, "enhanced runtime package is missing") != NULL);
        assert(strcmp(enhanced_session.enhancement_package_id, "fixture-60hz+fixture-cull") == 0);
        assert(!enhanced_session.enhancement_hook_only);
        snprintf(enhanced_game.enhancement_package_id,
                 sizeof(enhanced_game.enhancement_package_id), "fixture-cull");
        enhanced_game.enhancement_hook_only = true;
        assert(nk_launch_prepare_session(&enhanced_session, &enhanced_game, root) != NK_OK);
        assert(enhanced_session.enhancement_hook_only);
        enhanced_game.enhancement_hook_only = false;
        snprintf(enhanced_game.enhancement_package_id,
                 sizeof(enhanced_game.enhancement_package_id), "fixture-60hz+fixture-60hz");
        assert(nk_launch_prepare_session(&enhanced_session, &enhanced_game, root) != NK_OK);
        assert(strstr(enhanced_session.last_error, "not a valid package name") != NULL);
        snprintf(enhanced_game.enhancement_package_id,
                 sizeof(enhanced_game.enhancement_package_id), "../escape");
        assert(nk_launch_prepare_session(&enhanced_session, &enhanced_game, root) != NK_OK);
        assert(strstr(enhanced_session.last_error, "not a valid package name") != NULL);
        assert(enhanced_session.executable_path[0] == '\0');
    }
    assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
    /* The authentic entry prepares the authentic route and exports 60 Hz off. */
    assert(session.enhancement_package_id[0] == '\0');
    /* Prepare leaves the launcher's display unknown until the player sets it. */
    assert(session.config.launcher_display_bounds[2] == 0);
    assert(session.config.launcher_display_bounds[3] == 0);
    assert(session.iso_path[0] == '\0');
    assert(strcmp(session.game_title, "Launch Resolution Fixture") == 0);
    /* The player names its own folder after preparation (player_state.c). */
    char player_folder[sizeof(session.ui_root)];
    int player_folder_len = snprintf(player_folder, sizeof(player_folder), "%s%cplayer", root, sep);
    assert(player_folder_len > 0 && (size_t)player_folder_len < sizeof(player_folder));
    memcpy(session.ui_root, player_folder, (size_t)player_folder_len + 1);
    assert(session.staged_executable_checked);
    assert(session.config.fps_cap == -1);
    assert(ends_with(session.executable_path, "display-smoke") ||
           ends_with(session.executable_path, "display-smoke.exe"));
    /* Prepare defaults: a caller that never configures the session must not
       hand the runtime a muted or zeroed volume (#settings). */
    assert(session.config.master_volume == 100);
    assert(session.config.present_upscale == NK_PRESENT_UPSCALE_OFF);
    assert(!session.config.low_latency && session.config.hdr_nits == 0);
    assert(session.config.picture_brightness == 100 && session.config.picture_contrast == 100 &&
           session.config.picture_saturation == 100 && session.config.picture_gamma == 100 &&
           session.config.picture_glow == 0);
    /* Apply settings the way the player does (apply_settings_to_session)
       before spawning, so every setting reaches the child environment. */
    session.config.resolution_scale = 2;
    session.config.present_scaling = NK_PRESENT_SCALING_INTEGER;
    session.config.present_upscale = NK_PRESENT_UPSCALE_FSR1;  /* the setting; authentic still exports off */
    assert(session.config.movie_upscale == NK_MOVIE_UPSCALE_OFF);
    session.config.movie_upscale = NK_MOVIE_UPSCALE_FSR1;      /* likewise */
    session.config.low_latency = true;                         /* the same */
    session.config.hdr_nits = 200;
    session.config.picture_brightness = 110;
    session.config.picture_contrast = 95;
    session.config.picture_saturation = 0;
    session.config.picture_gamma = 120;
    session.config.picture_glow = 25;
    session.config.fps_cap = 30;
    session.config.vsync = false;
    assert(!session.config.pause_in_background);
    session.config.fullscreen = true;
    session.config.master_volume = 55;
    /* The launcher window is on a second display, to the right of the primary and
       above its top edge (main.c player_note_launcher_display). */
    session.config.launcher_display_bounds[0] = 1920;
    session.config.launcher_display_bounds[1] = -200;
    session.config.launcher_display_bounds[2] = 2560;
    session.config.launcher_display_bounds[3] = 1440;
    /* The host input profile the player resolved for the disc being launched
       (#520). A disc with its own mapping gets its own profile file; this is
       what the child runtime loads instead of the global one. */
    char title_profile[1000];
    snprintf(title_profile, sizeof(title_profile), "%s%cdisc_profile.json",
             root, sep);
    write_file(title_profile, "synthetic per-title input profile");
    session.config.input_profile_path[0] = '\0';
    {
        char entry[1200];
        assert(nk_launch_format_input_profile_env(&session, entry, sizeof(entry)) == false);
        assert(entry[0] == '\0');
    }
    /* The launcher's own resolved path is what a session carries, so a path
     * this long cannot be a real one; copying it must be refused, not truncated. */
    assert(strlen(title_profile) < sizeof(session.config.input_profile_path));
    memcpy(session.config.input_profile_path, title_profile, strlen(title_profile) + 1);
    {
        char entry[1200];
        assert(nk_launch_format_input_profile_env(&session, entry, sizeof(entry)) == true);
        char expected[1200];
        snprintf(expected, sizeof(expected), "NK_INPUT_PROFILE=%s", title_profile);
        assert(strcmp(entry, expected) == 0);
        /* An entry that cannot fit is dropped rather than truncated. */
        char tiny[8];
        assert(nk_launch_format_input_profile_env(&session, tiny, sizeof(tiny)) == false);
        assert(tiny[0] == '\0');
        assert(nk_launch_format_input_profile_env(NULL, entry, sizeof(entry)) == false);
    }
    assert(nk_launch_start(&session) == NK_OK);

    int child_exit = nk_launch_wait(&session, -1);
    nk_launch_stop(&session);
    assert(child_exit == 0);

    /* A session whose child has ended may be started again without a stop in
       between; the ended child's process and job handles are closed by the new
       start, not left open and overwritten. */
    {
#ifdef _WIN32
        DWORD handles_before = 0;
        assert(GetProcessHandleCount(GetCurrentProcess(), &handles_before));
#endif
        assert(nk_launch_start(&session) == NK_OK);
        assert(nk_launch_wait(&session, -1) == 0);
        assert(!session.is_running);
        assert(nk_launch_start(&session) == NK_OK);
        assert(nk_launch_wait(&session, -1) == 0);
        nk_launch_stop(&session);
#ifdef _WIN32
        DWORD handles_after = 0;
        assert(GetProcessHandleCount(GetCurrentProcess(), &handles_after));
        printf("[LAUNCH_TEST] handles before restart %lu, after %lu\n",
               (unsigned long)handles_before, (unsigned long)handles_after);
        assert(handles_after <= handles_before);
#endif
    }
    assert(getenv("PSP_ISO") != NULL);
    assert(strcmp(getenv("PSP_ISO"), "poisoned-parent.iso") == 0);
    assert(getenv("NK_LAUNCH_TEST_UNRELATED") != NULL);
    assert(strcmp(getenv("NK_LAUNCH_TEST_UNRELATED"), "preserve-me") == 0);

    FILE *report = fopen(report_path, "rb");
    assert(report != NULL);
    char observed[8192];
    size_t observed_size = fread(observed, 1, sizeof(observed) - 1, report);
    observed[observed_size] = '\0';
    assert(!ferror(report));
    assert(fclose(report) == 0);
    assert(strstr(observed, "PSP_ISO=\n") != NULL);
    assert(strstr(observed,
                  "NK_LAUNCH_TEST_UNRELATED=preserve-me\n") != NULL);
    /* Every wired Settings value must reach the spawned child (#settings):
       frame cap, vsync, frame scaling, fullscreen and master volume. Not the render scale: this
       session is Authentic, which draws at 1x though the session asks for 2x (#6091). */
    assert(strstr(observed, "SR_FPS_CAP=30\n") != NULL);
    assert(strstr(observed, "SR_VSYNC=0\n") != NULL);
    assert(strstr(observed, "SR_PAUSE_IN_BACKGROUND=0\n") != NULL);   /* off, whatever the parent set */
    assert(session.config.resolution_scale == 2);
    assert(strstr(observed, "SR_RESOLUTION_SCALE=1\n") != NULL);
    assert(strstr(observed, "SR_PRESENT_SCALING=integer\n") != NULL);
    /* Authentic: off, though the parent says fsr1 and the setting asks for it. */
    assert(session.config.present_upscale == NK_PRESENT_UPSCALE_FSR1);
    assert(strstr(observed, "SR_PRESENT_UPSCALE=off\n") != NULL);
    assert(strstr(observed, "SR_MOVIE_UPSCALE=off\n") != NULL);
    assert(session.config.low_latency && strstr(observed, "SR_LOW_LATENCY=off\n") != NULL);
    assert(session.config.hdr_nits == 200 && strstr(observed, "SR_HDR=off\n") != NULL);
    assert(session.config.picture_brightness == 110 && strstr(observed, "SR_PICTURE=off\n") != NULL);
    assert(strstr(observed, "SR_FULLSCREEN=1\n") != NULL);
    assert(strstr(observed, "SR_MASTER_VOLUME=55\n") != NULL);
    /* The launcher's display reaches the child, windowed or fullscreen, and the
       inherited value does not. */
    assert(strstr(observed, "SR_LAUNCHER_DISPLAY_BOUNDS=1920,-200,2560,1440\n") != NULL);
    assert(strstr(observed, "7,7,7,7") == NULL);
    /* A game the player starts needs its window (#5083), whatever the parent set. */
    assert(strstr(observed, "SR_WINDOW_REQUIRED=1\n") != NULL);
    /* The per-title mapping the player resolved reaches the child as
       NK_INPUT_PROFILE, so the launched title uses its own mapping (#520). */
    {
        char expected[1200];
        snprintf(expected, sizeof(expected), "NK_INPUT_PROFILE=%s\n", title_profile);
        assert(strstr(observed, expected) != NULL);
    }
    /* The per-user data directory reaches the runtime as SR_USER_DATA_ROOT, and the font cache
     * the runtime serves from is the one under it. The package root's own fonts/v2 (the
     * launcher's old lookup) is not named at all. */
    {
        char expected[NK_MAX_PATH * 2 + 64];
        snprintf(expected, sizeof(expected), "SR_USER_DATA_ROOT=%s\n", per_user_root);
        assert(strstr(observed, expected) != NULL);
        /* SR_FONTDIR names the project fonts only. Naming the per-user cache here would make the
         * runtime refuse the project source, so a partial import would drop the other slots. */
        snprintf(expected, sizeof(expected), "SR_FONTDIR=%s\n", project_font);
        assert(strstr(observed, expected) != NULL);
        snprintf(expected, sizeof(expected), "SR_FONTDIR=%s\n", per_user_cache);
        assert(strstr(observed, expected) == NULL);
        snprintf(expected, sizeof(expected), "SR_FONTDIR=%s\n", package_cache);
        assert(strstr(observed, expected) == NULL);
        /* The inherited poison is replaced by the session root. */
        assert(strstr(observed, "poisoned-parent-root") == NULL);
    }
    /* The pause overlay's name, disc ID and font folder (#1159) come from the session. */
    {
        char expected[NK_MAX_PATH + 32];
        assert(strstr(observed, "SR_GAME_TITLE=Launch Resolution Fixture\n") != NULL);
        assert(strstr(observed, "SR_DISC_ID=TEST00006\n") != NULL);
        snprintf(expected, sizeof(expected), "SR_UI_ROOT=%s\n", player_folder);
        assert(strstr(observed, expected) != NULL);
        assert(strstr(observed, "poisoned-parent-title") == NULL);
        assert(strstr(observed, "poisoned-parent-ui-root") == NULL);
    }
    /* A normal launch clears SR_NOVBPACE from the child environment even if set in parent */
    assert(strstr(observed, "SR_NOVBPACE=<unset>\n") != NULL);
    assert(strstr(observed, "SR_EXPERIMENTAL_60HZ=0\n") != NULL);
    assert(strstr(observed, "SR_DEVELOPER_MODE=0\n") != NULL);
    assert(strstr(observed, "SR_REDUCE_MOTION=system\n") != NULL);
    assert(strstr(observed, "SR_RENDER_SCALE_NOT_KEPT=0\n") != NULL); /* always told (#5339) */
    assert(strstr(observed, "SR_CONFIRM_BUTTON=south\n") != NULL);
    assert(strcmp(session.config.nickname, NK_NICKNAME_DEFAULT) == 0);
    assert(strstr(observed, "SR_NICKNAME=Player\n") != NULL);
    assert(strstr(observed, "poisoned-parent-nickname") == NULL);
    assert(strstr(observed, "SR_ADHOC_ENABLED=0\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_NAME_MARK=0\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_SERVER=\n") != NULL);
    assert(strstr(observed, "poisoned.adhoc.example") == NULL);
    assert(strstr(observed, "SR_ADHOC_PORT_OFFSET=\n") != NULL);
    assert(strstr(observed, "9999") == NULL);
    assert(strstr(observed, "SR_ADHOC_OFF_FILE=\n") != NULL);
    assert(strstr(observed, "poisoned-online-off-file") == NULL);
    /* Local play (#4085): an inherited host address never makes a launch listen. */
    assert(strstr(observed, "SR_LOCAL_PLAY_HOST=\n") != NULL);
    assert(strstr(observed, "192.168.77.5") == NULL);
    assert(session.config.online_play_port_offset == 10000u);   /* prepare_session's default */
    assert(!session.config.cheats && session.config.cheats_file[0] == '\0');   /* prepare_session's default */
    assert(strstr(observed, "SR_CHEATS=0\n") != NULL);
    assert(strstr(observed, "SR_CHEATS_FILE=\n") != NULL);
    assert(strstr(observed, "poisoned-parent-cheats") == NULL);
    /* Nor an inherited choices file: with cheats off the variable is exported empty. */
    assert(strstr(observed, "SR_CHEATS_CHOICES=\n") != NULL);
    assert(strstr(observed, "poisoned-parent-choices") == NULL);
    assert(strcmp(session.config.ace_spec, "off") == 0);   /* prepare_session's default */
    assert(strstr(observed, "SR_ACE=off\n") != NULL);
    assert(strstr(observed, "SR_MOVIE_CAPTIONS=\n"));
    assert(strstr(observed, "SR_ACE_REPORT=\n") != NULL);   /* the parent's path is masked */
    assert(strstr(observed, "poisoned-parent-report") == NULL);
    assert(strstr(observed, "SR_TEX_REPLACE=\n") != NULL);  /* and the parent's pack */
    assert(strstr(observed, "SR_TEX_DUMP=\n") != NULL);     /* and the parent's dump switch */
    assert(strstr(observed, "poisoned-parent-pack") == NULL);
    /* The host's local time zone for the runtime's first-run seed (#1382): "<minutes>,<0|1>"
       from the platform, never an inherited value. */
    {
        int zone_minutes = 0;
        bool daylight = false;
        char expected_zone[64];
        assert(nk_platform_local_time_zone(&zone_minutes, &daylight));
        assert(zone_minutes >= -720 && zone_minutes <= 840);
        snprintf(expected_zone, sizeof(expected_zone), "SR_HOST_TIME_ZONE=%d,%d\n", zone_minutes,
                 daylight ? 1 : 0);
        assert(strstr(observed, expected_zone) != NULL);
        assert(strstr(observed, "poisoned-parent-zone") == NULL);
    }
    /* An Authentic session's child inherits none of the retired switches the parent has set:
       each reaches it empty, which the runtime reads as unset. */
    assert(strstr(observed, "SR_GLYPHS=\n") != NULL);
    assert(strstr(observed, "SR_TEX_SCALE=\n") != NULL);
    assert(strstr(observed, "SR_SMART_2D=\n") != NULL);
    /* The title's code-capture folder (#1933) under the per-user data directory, beside its
       bring-up cache, where `nk_cli.py bringup` reads the captures on its next build. The runtime
       does not create the folder, so the launcher has. */
    {
        char capture_dir[NK_MAX_PATH * 2 + 64];
        char expected[NK_MAX_PATH * 2 + 96];
        snprintf(capture_dir, sizeof(capture_dir), "%s%ccache%cbringup%cTEST00006%ccaptures",
                 per_user_root, sep, sep, sep, sep);
        snprintf(expected, sizeof(expected), "SR_CODE_CAPTURE=%s\n", capture_dir);
        assert(strstr(observed, expected) != NULL);
        assert(nk_platform_dir_exists(capture_dir));
    }
    assert(strstr(observed, "SR_MISS_SEEDS=<unset>\n") != NULL);
    /* A folder the user named is kept for the next launch. */
    set_environment_value("SR_CODE_CAPTURE", "user-named-capture-folder");

    /* Diagnostic benchmark mode preserves SR_NOVBPACE in child environment */
    session.config.benchmark_mode = true;
    /* An enhanced session (prepare copies the id from the entry) turns 60 Hz on. */
    snprintf(session.enhancement_package_id, sizeof(session.enhancement_package_id),
             "fixture-60hz");
    session.config.timing_enabled = true;
    session.config.developer_mode = true;
    session.config.reduce_motion = NK_REDUCE_MOTION_OFF;
    session.config.render_scale_not_kept = true;
    session.config.confirm_button = NK_CONFIRM_BUTTON_EAST;
    /* The nickname the player chose reaches the child as SR_NICKNAME (#2197). */
    snprintf(session.config.nickname, sizeof(session.config.nickname), "%s",
             "Kaz \xE3\x83\x8A");
    /* Opt-in online play reaches the child only when explicitly enabled with a valid server (#1139). */
    session.config.online_play = true;
    snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
             "%s", "socom.cc");
    /* The port offset the player chose reaches the child, and so does the file it creates to
       turn Online play off during the run: the boot event file's name plus ".online-off". */
    session.config.online_play_port_offset = 12345u;
    {
        int n = snprintf(session.boot_event_file_path, sizeof(session.boot_event_file_path),
                         "%s%cboot-events.log", root, sep);
        assert(n > 0 && (size_t)n < sizeof(session.boot_event_file_path));
    }
    /* Cheats turned on name the title's own file under the per-user data directory (#2639). */
    session.config.cheats = true;
    session.config.pause_in_background = true;
    /* Automatic travels separately, even when the clock rules in the runtime
       prevent it from running (enhancement contract 10.15.1). */
    snprintf(session.config.ace_spec, sizeof(session.config.ace_spec),
             "v1;af=8;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off;load=auto");
    int ace_report_len = snprintf(session.config.ace_report_path,
                                  sizeof(session.config.ace_report_path),
                                  "%s%cace%cTEST00001.json", root, sep, sep);
    assert(ace_report_len > 0 && (size_t)ace_report_len < sizeof(session.config.ace_report_path));
    /* A pack folder without texpack=on on the line is not exported. */
    snprintf(session.config.texpack_dir, sizeof(session.config.texpack_dir), "fixture-pack-folder");
    session.config.fps_cap = -1;
    /* A launcher that does not know its display exports an empty value, which
       still masks the inherited one; the child then uses the primary display. */
    memset(session.config.launcher_display_bounds, 0,
           sizeof(session.config.launcher_display_bounds));
    assert(nk_launch_start(&session) == NK_OK);
    child_exit = nk_launch_wait(&session, -1);
    nk_launch_stop(&session);
    assert(child_exit == 0);
    report = fopen(report_path, "rb");
    assert(report != NULL);
    observed_size = fread(observed, 1, sizeof(observed) - 1, report);
    observed[observed_size] = '\0';
    assert(!ferror(report));
    assert(fclose(report) == 0);
    assert(strstr(observed, "SR_FPS_CAP=native\n") != NULL);
    assert(strstr(observed, "SR_NOVBPACE=1\n") != NULL);
    assert(strstr(observed, "SR_EXPERIMENTAL_60HZ=1\n") != NULL);
    /* An enhanced build isn't Authentic: the session's scale reaches it. */
    assert(strstr(observed, "SR_RESOLUTION_SCALE=2\n") != NULL);
    assert(strstr(observed, "SR_DEVELOPER_MODE=1\n") != NULL);
    assert(strstr(observed, "SR_REDUCE_MOTION=off\n") != NULL);
    assert(strstr(observed, "SR_PAUSE_IN_BACKGROUND=1\n") != NULL);
    assert(strstr(observed, "SR_RENDER_SCALE_NOT_KEPT=1\n") != NULL);
    assert(strstr(observed, "SR_CONFIRM_BUTTON=east\n") != NULL);
    assert(strstr(observed, "SR_NICKNAME=Kaz \xE3\x83\x8A\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_ENABLED=1\n") != NULL);
    assert(strstr(observed, "SR_ACE_LOAD_AUTO=1\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_SERVER=socom.cc\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_PORT_OFFSET=12345\n") != NULL);
    {
        char expected_off[NK_MAX_PATH + 64];
        snprintf(expected_off, sizeof(expected_off), "SR_ADHOC_OFF_FILE=%s.online-off\n",
                 session.boot_event_file_path);
        assert(strstr(observed, expected_off) != NULL);
        char helper[NK_MAX_PATH];
        assert(nk_launch_adhoc_off_path(session.boot_event_file_path, helper, sizeof(helper)) &&
               strncmp(expected_off + strlen("SR_ADHOC_OFF_FILE="), helper, strlen(helper)) == 0);
        assert(!nk_launch_adhoc_off_path("", helper, sizeof(helper)) && helper[0] == '\0');
        assert(!nk_launch_adhoc_off_path(session.boot_event_file_path, helper, 8u) &&
               helper[0] == '\0');
        /* A long boot-event path still names the off marker in the child. */
        char ordinary[NK_MAX_PATH];
        snprintf(ordinary, sizeof(ordinary), "%s", session.boot_event_file_path);
        size_t length = strlen(root);
        assert(length < 500u);
        memcpy(session.boot_event_file_path, root, length);
        while (length < 501u) {
            session.boot_event_file_path[length++] = sep;
            size_t part = 501u - length < 100u ? 501u - length : 100u;
            memset(session.boot_event_file_path + length, 'x', part);
            length += part;
        }
        session.boot_event_file_path[length] = '\0';
        /* The launcher writes the game's output to that file, so its folder is there. */
        char long_folder[NK_MAX_PATH];
        snprintf(long_folder, sizeof(long_folder), "%s", session.boot_event_file_path);
        *strrchr(long_folder, sep) = '\0';
        if (nk_platform_mkdir_p(long_folder)) {
            run_probe(&session, report_path, observed, sizeof(observed));
            snprintf(expected_off, sizeof(expected_off), "SR_ADHOC_OFF_FILE=%s.online-off\n",
                     session.boot_event_file_path);
            assert(strstr(observed, expected_off) != NULL);
        } else {
            printf("[LAUNCH_TEST] a boot-event path of 501 bytes: NOT_RUN (this host makes no "
                   "folder that deep, as Windows without long paths)\n");
        }
        snprintf(session.boot_event_file_path, sizeof(session.boot_event_file_path), "%s", ordinary);
    }
    {
        char expected[NK_MAX_PATH * 2 + 64];
        snprintf(expected, sizeof(expected), "SR_CHEATS_FILE=%s%ccheats%cTEST00006.ini\n",
                 per_user_root, sep, sep);
        assert(strstr(observed, "SR_CHEATS=1\n") != NULL);
        assert(strstr(observed, expected) != NULL);
        assert(strstr(observed, "poisoned-parent-cheats") == NULL);
        /* The title has no saved choices yet: the variable is exported empty, so the cheat
           file's own _C lines decide and an inherited value names nothing. */
        assert(strstr(observed, "SR_CHEATS_CHOICES=\n") != NULL);
        assert(strstr(observed, "poisoned-parent-choices") == NULL);
    }
    {
        /* Nakagawa's mark on the name (#5842): only when the launch asks for it, only with online
           play on, and never for a game that hosts Local play. */
        assert(strstr(observed, "SR_ADHOC_NAME_MARK=0\n") != NULL);
        session.config.online_play_name_mark = true;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_ADHOC_NAME_MARK=1\n") != NULL);
        session.config.online_play = false;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_ADHOC_NAME_MARK=0\n") != NULL);
        session.config.online_play = true;
        snprintf(session.config.local_play_host, sizeof(session.config.local_play_host), "%s",
                 "192.168.1.20/24");
        snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
                 "%s", "192.168.1.20");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_ADHOC_NAME_MARK=0\n") != NULL);
        /* Go offline (#4959): the game gets the name of the launcher's file, never an inherited one,
           and with the switch on Online play and Local play stay out of it, whatever the session
           says. */
        bool had_offline;
        char *old_offline = capture_environment_value("SR_OFFLINE_FILE", &had_offline);
        set_environment_value("SR_OFFLINE_FILE", "inherited/go-offline");
        assert(nk_offline_use_file("this/launcher/go-offline") && !nk_offline());
        assert(strstr(observed, "SR_LOCAL_PLAY_HOST=192.168.1.20/24\n") != NULL);
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_OFFLINE_FILE=this/launcher/go-offline\n") &&
               strstr(observed, "SR_ADHOC_ENABLED=1\n"));
        session.config.offline = true;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_ADHOC_ENABLED=0\n"));
        assert(strstr(observed, "SR_ADHOC_SERVER=\n") && strstr(observed, "SR_LOCAL_PLAY_HOST=\n"));
        assert(strstr(observed, "SR_ADHOC_OFF_FILE=\n"));
        session.config.offline = false;
        assert(nk_offline_use_file(NULL));
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_OFFLINE_FILE=\n"));
        restore_environment_value("SR_OFFLINE_FILE", old_offline, had_offline);
        session.config.online_play_name_mark = false;
        session.config.local_play_host[0] = '\0';
        snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
                 "%s", "socom.cc");
    }
    {
        /* Local play (#4085): this game hosts only when the host address is the server's own and
           may host, with online play on for the launch; otherwise SR_LOCAL_PLAY_HOST is exported
           empty and nothing listens. */
        snprintf(session.config.local_play_host, sizeof(session.config.local_play_host), "%s",
                 "192.168.1.20/24");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_LOCAL_PLAY_HOST=\n") != NULL);   /* the server is socom.cc */
        snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
                 "%s", "192.168.1.20");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_ADHOC_ENABLED=1\n") != NULL);
        assert(strstr(observed, "SR_ADHOC_SERVER=192.168.1.20\n") != NULL);
        assert(strstr(observed, "SR_LOCAL_PLAY_HOST=192.168.1.20/24\n") != NULL);
        /* The room tag's build (#4952), for Online play and Local play alike and for no other launch.
           This session is no package, so its build is not known (test_player_state.c launches
           packages). */
        assert(strstr(observed, "SR_ADHOC_BUILD=unknown\n") != NULL);
        /* "Play with PSP and PPSSPP players" (#4952): on as prepare_session leaves it, and off. */
        assert(strstr(observed, "SR_ADHOC_CROSS_PLAY=1\n") != NULL);
        /* The build is sent only when the answered card named it: not as prepare_session leaves it,
           and an inherited 1 is masked. */
        assert(strstr(observed, "SR_ADHOC_ROOM_TAG=0\n") != NULL);
        session.config.adhoc_room_tag = true;
        session.config.adhoc_cross_play = false;
        snprintf(session.config.local_play_host, sizeof(session.config.local_play_host), "%s",
                 "192.168.1.0/24");                                 /* the subnet, not a device */
        snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
                 "%s", "192.168.1.0");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_LOCAL_PLAY_HOST=\n") != NULL);
        assert(strstr(observed, "SR_ADHOC_CROSS_PLAY=0\n") != NULL);
        assert(strstr(observed, "SR_ADHOC_ROOM_TAG=1\n") != NULL);
        {
            /* With the switch off a package built before it does not start; with it on, or with Online
               play and Local play off, the switch keeps nothing from starting. */
            char kept[NK_MAX_PATH + 8];
            assert(snprintf(kept, sizeof(kept), "%s.kept", session.executable_path) < (int)sizeof(kept));
            assert(rename(session.executable_path, kept) == 0);
            write_file(session.executable_path, "an older runtime: it names SR_ADHOC_CROSS and SR_CHEATS_" "FILE");
            for (int off = 0; off < 3; off++) {
                session.config.adhoc_cross_play = off == 1;
                session.config.online_play = off != 2;
                session.last_error[0] = '\0';
                assert(nk_launch_start(&session) != NK_OK);   /* the last two: it is no program */
                assert((strstr(session.last_error, "\"Play with PSP and PPSSPP players\" is off, but this game's "
                                                   "package was built before that switch existed") != NULL) == (off == 0));
            }
            assert(remove(session.executable_path) == 0 && rename(kept, session.executable_path) == 0);
            session.config.adhoc_cross_play = false;
            session.config.online_play = true;
        }
        session.config.adhoc_cross_play = true;
        snprintf(session.config.local_play_host, sizeof(session.config.local_play_host), "%s",
                 "8.8.8.8/24");                                     /* not a home network */
        snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
                 "%s", "8.8.8.8");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_LOCAL_PLAY_HOST=\n") != NULL);
        snprintf(session.config.local_play_host, sizeof(session.config.local_play_host), "%s",
                 "192.168.1.20/24");
        snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
                 "%s", "192.168.1.20");
        session.config.online_play = false;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_ADHOC_ENABLED=0\n") != NULL);
        assert(strstr(observed, "SR_LOCAL_PLAY_HOST=\n") != NULL);
        assert(strstr(observed, "SR_ADHOC_BUILD=\n") != NULL);
        assert(strstr(observed, "SR_ADHOC_CROSS_PLAY=\n") != NULL);
        assert(strstr(observed, "SR_ADHOC_ROOM_TAG=0\n") != NULL);
        session.config.adhoc_room_tag = false;
        session.config.online_play = true;
        snprintf(session.config.online_play_server, sizeof(session.config.online_play_server),
                 "%s", "socom.cc");
        session.config.local_play_host[0] = '\0';
    }
    {
        /* The Cheats panel's saved choices (src/core/nk_cheats.h): once the title has the
           file, a launch with cheats on names it; a package built before the panel existed
           refuses to start rather than ignore it; and a session that names its own cheat file
           (--cheats-file) is read as written, without the choices. */
        char cheats_dir[NK_MAX_PATH + 16];
        char choices[NK_MAX_PATH];
        char older[NK_MAX_PATH];
        char database[NK_MAX_PATH + 32];
        char own[NK_MAX_PATH + 48];
        char expected[NK_MAX_PATH * 2 + 64];
        char kept[NK_MAX_PATH + 8];
        assert(snprintf(cheats_dir, sizeof(cheats_dir), "%s%ccheats", per_user_root, sep) < (int)sizeof(cheats_dir));
        assert(nk_platform_mkdir_p(cheats_dir));
        assert(snprintf(own, sizeof(own), "%s%cTEST00006.ini", cheats_dir, sep) < (int)sizeof(own));
        assert(snprintf(database, sizeof(database), "%s%ccheat.db", cheats_dir, sep) < (int)sizeof(database));
        assert(snprintf(older, sizeof(older), "%s%cTEST00006.choices", cheats_dir, sep) < (int)sizeof(older));
        /* One file for each list (#5897). */
        assert(nk_launch_cheat_choices_path(per_user_root, session.disc_id, database, choices, sizeof(choices)));
        assert(snprintf(expected, sizeof(expected), "%s%cTEST00006.db.choices", cheats_dir, sep) <
               (int)sizeof(expected));
        assert(strcmp(choices, expected) == 0);
        assert(!nk_launch_cheat_choices_path("", session.disc_id, own, choices, sizeof(choices)) &&
               choices[0] == '\0');
        assert(!nk_launch_cheat_choices_path(per_user_root, session.disc_id, own, choices, 8u) &&
               choices[0] == '\0');
        assert(!nk_launch_saved_cheat_choices(per_user_root, session.disc_id, own, choices, sizeof(choices)) &&
               choices[0] == '\0');
        assert(nk_launch_cheat_choices_path(per_user_root, session.disc_id, own, choices, sizeof(choices)));
        assert(snprintf(expected, sizeof(expected), "%s%cTEST00006.own.choices", cheats_dir, sep) <
               (int)sizeof(expected));
        assert(strcmp(choices, expected) == 0);
        /* The game is given the choices of the list it reads. The own file has none yet, so the
           database's are not its; the file older versions wrote for both lists is, until the
           list has its own. */
        assert(snprintf(kept, sizeof(kept), "%s%cTEST00006.db.choices", cheats_dir, sep) < (int)sizeof(kept));
        write_file(database, "_S TEST-00006\n");
        write_file(kept, "nakagawa-cheat-choices 1\n");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(snprintf(expected, sizeof(expected), "SR_CHEATS_FILE=%s\nSR_CHEATS_CHOICES=%s\n", database, kept) <
               (int)sizeof(expected));
        assert(strstr(observed, expected) != NULL);
        write_file(own, "_S TEST-00006\n");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(snprintf(expected, sizeof(expected), "SR_CHEATS_FILE=%s\nSR_CHEATS_CHOICES=\n", own) <
               (int)sizeof(expected));
        assert(strstr(observed, expected) != NULL);
        write_file(older, "nakagawa-cheat-choices 1\n");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(snprintf(expected, sizeof(expected), "SR_CHEATS_CHOICES=%s\n", older) < (int)sizeof(expected));
        assert(strstr(observed, expected) != NULL);
        write_file(choices, "nakagawa-cheat-choices 1\n");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(snprintf(expected, sizeof(expected), "SR_CHEATS_CHOICES=%s\n", choices) < (int)sizeof(expected));
        assert(strstr(observed, expected) != NULL);
        assert(remove(own) == 0);
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(snprintf(expected, sizeof(expected), "SR_CHEATS_CHOICES=%s\n", kept) < (int)sizeof(expected));
        assert(strstr(observed, expected) != NULL);
        assert(remove(database) == 0 && remove(kept) == 0 && remove(older) == 0);
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(snprintf(expected, sizeof(expected), "SR_CHEATS_CHOICES=%s\n", choices) < (int)sizeof(expected));
        assert(strstr(observed, expected) != NULL);
        assert(nk_launch_runtime_reads_cheat_choices(session.executable_path));
        assert(snprintf(kept, sizeof(kept), "%s.kept", session.executable_path) < (int)sizeof(kept));
        assert(rename(session.executable_path, kept) == 0);
        /* It relays its output (#3750), so the start reaches the cheats check. */
        write_file(session.executable_path,
                   "a runtime from before the panel: it names SR_CHEATS_FILE and SR_CHEATS_CHOICE, never the choices"
                   " (" NK_OUTPUT_RELAY_VERSION ")");
        assert(nk_launch_runtime_reads_cheats(session.executable_path));
        assert(!nk_launch_runtime_reads_cheat_choices(session.executable_path));
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "choices from the Cheats panel") != NULL &&
               strstr(session.last_error, "Rebuild the package, or turn cheats off") != NULL);
        assert(remove(session.executable_path) == 0 && rename(kept, session.executable_path) == 0);
        snprintf(session.config.cheats_file, sizeof(session.config.cheats_file), "named-cheats.ini");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_CHEATS_FILE=named-cheats.ini\n") != NULL);
        assert(strstr(observed, "SR_CHEATS_CHOICES=\n") != NULL);
        session.config.cheats_file[0] = '\0';
        session.config.cheats = false;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_CHEATS=0\n") != NULL && strstr(observed, "SR_CHEATS_CHOICES=\n") != NULL);
        session.config.cheats = true;
        assert(remove(choices) == 0);
    }
    {
        /* A cheat database (cheats/cheat.db, src/player/cheat_db.h) is read when the title has
           no file of its own, and the title's own file wins once it exists. */
        char cheats_dir[NK_MAX_PATH + 16];
        char database[NK_MAX_PATH + 32];
        char own[NK_MAX_PATH + 48];
        char expected[NK_MAX_PATH * 2 + 64];
        snprintf(cheats_dir, sizeof(cheats_dir), "%s%ccheats", per_user_root, sep);
        snprintf(database, sizeof(database), "%s%ccheat.db", cheats_dir, sep);
        snprintf(own, sizeof(own), "%s%cTEST00006.ini", cheats_dir, sep);
        assert(nk_platform_mkdir_p(cheats_dir));
        write_file(database, "_S TEST-00006\n_C0 fixture\n_L 0x00000000 0x00000000\n");
        for (int round = 0; round < 2; round++) {
            if (round == 1) write_file(own, "_S TEST-00006\n");
            assert(nk_launch_start(&session) == NK_OK);
            child_exit = nk_launch_wait(&session, -1);
            nk_launch_stop(&session);
            assert(child_exit == 0);
            report = fopen(report_path, "rb");
            assert(report != NULL);
            observed_size = fread(observed, 1, sizeof(observed) - 1, report);
            observed[observed_size] = '\0';
            assert(fclose(report) == 0);
            snprintf(expected, sizeof(expected), "SR_CHEATS_FILE=%s\n", round == 0 ? database : own);
            assert(strstr(observed, expected) != NULL);
        }
        assert(remove(own) == 0 && remove(database) == 0);
    }
    assert(strstr(observed, "SR_ACE=v1;af=8;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off\n") != NULL);
    assert(strstr(observed, "SR_TEX_REPLACE=\n") != NULL);
    assert(strstr(observed, "fixture-pack-folder") == NULL);
    /* An enhanced session follows the settings, not the parent's anime4k. */
    assert(strstr(observed, "SR_PRESENT_UPSCALE=fsr1\n") != NULL);
    assert(strstr(observed, "SR_MOVIE_UPSCALE=fsr1\n") != NULL);
    assert(strstr(observed, "SR_HDR=200\n") != NULL);
    {
        /* The line the runtime gets is one its own parser takes, value for value. */
        static const char want[] = "brightness=110,contrast=95,saturation=0,gamma=120,glow=25";
        PictureControls got;
        char why[96];
        assert(strstr(observed, "SR_PICTURE=brightness=110,contrast=95,saturation=0,gamma=120,glow=25\n") != NULL);
        assert(picture_parse(want, &got, why, sizeof(why)) && got.brightness == 110 && got.contrast == 95 &&
               got.saturation == 0 && got.gamma == 120 && got.glow == 25);
    }
    assert(strstr(observed, "SR_LOW_LATENCY=on\n") != NULL);
    {
        char expected_report[1200];
        snprintf(expected_report, sizeof(expected_report), "SR_ACE_REPORT=%s\n",
                 session.config.ace_report_path);
        assert(strstr(observed, expected_report) != NULL);
    }
    assert(strstr(observed, "SR_LAUNCHER_DISPLAY_BOUNDS=\n") != NULL);
    assert(strstr(observed, "7,7,7,7") == NULL);
    assert(strstr(observed, "SR_CODE_CAPTURE=user-named-capture-folder\n") != NULL);
    session.learn_from_play = true;
    session.config.picture_brightness = session.config.picture_contrast = 100;   /* all neutral */
    session.config.picture_saturation = session.config.picture_gamma = 100;
    session.config.picture_glow = 0;
    run_probe(&session, report_path, observed, sizeof(observed));
    assert(strstr(observed, "SR_PICTURE=off\n") != NULL);
    char seed_prefix[NK_MAX_PATH * 2];
    snprintf(seed_prefix, sizeof(seed_prefix), "SR_MISS_SEEDS=%s%ccache%cbringup%cTEST00006%cmiss-",
             per_user_root, sep, sep, sep, sep);
    assert(strstr(observed, seed_prefix) != NULL);
    char folder[NK_MAX_PATH], path[NK_MAX_PATH + 32];
    assert(nk_launch_play_folder(per_user_root, session.disc_id, folder));
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "%s%cmiss-%d.part", folder, sep, i);
        FILE *run = nk_platform_fopen_private(path, "wbx");
        assert(run && fclose(run) == 0);
    }
    run_probe(&session, report_path, observed, sizeof(observed));
    assert(strstr(observed, "SR_MISS_SEEDS=<unset>") != NULL);
    NkFileLock owner, review;
    snprintf(path, sizeof(path), "%s%cmiss.lock", folder, sep);
    assert(nk_platform_file_lock_acquire(&owner, path, 0));
    assert(!nk_launch_play_pending(folder, &review));
    snprintf(path, sizeof(path), "%s%cmiss-0.part", folder, sep);
    assert(nk_platform_file_exists(path));
    nk_platform_file_lock_drop(&owner);
    assert(nk_launch_play_pending(folder, &review));
    assert(!nk_platform_file_exists(path));
    nk_platform_file_lock_drop(&review);
    session.learn_from_play = false;
    /* The launcher's own SR_LOW_LATENCY=measure reaches an enhanced session, with the part on or
       off (docs/SETUP.md's before figure), and never an authentic one. Any other inherited value
       does not turn the part on. */
    {
        char ace_line[sizeof(session.config.ace_spec)], package[sizeof(session.enhancement_package_id)];
        memcpy(ace_line, session.config.ace_spec, sizeof(ace_line));
        memcpy(package, session.enhancement_package_id, sizeof(package));
        set_environment_value("SR_LOW_LATENCY", "measure");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_LOW_LATENCY=measure\n") != NULL);
        session.config.low_latency = false;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_LOW_LATENCY=measure\n") != NULL);
        /* Authentic: the clocks off as well as every part. */
        session.config.timing_enabled = false;
        snprintf(session.config.ace_spec, sizeof(session.config.ace_spec), "off");
        session.enhancement_package_id[0] = '\0';
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_LOW_LATENCY=off\n") != NULL);
        session.config.timing_enabled = true;
        memcpy(session.config.ace_spec, ace_line, sizeof(ace_line));
        memcpy(session.enhancement_package_id, package, sizeof(package));
        set_environment_value("SR_LOW_LATENCY", "on");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_LOW_LATENCY=off\n") != NULL);
        session.config.low_latency = true;
    }
    restore_environment_value("SR_CODE_CAPTURE", old_code_capture, had_code_capture);
    free(old_code_capture);
    session.enhancement_package_id[0] = '\0';
    session.config.timing_enabled = false;
    /* An offset past 65535 keeps Online play off for the launch, file and all. */
    session.config.online_play_port_offset = 70000u;
    run_probe(&session, report_path, observed, sizeof(observed));
    assert(strstr(observed, "SR_ADHOC_ENABLED=0\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_SERVER=\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_PORT_OFFSET=\n") != NULL);
    assert(strstr(observed, "SR_ADHOC_OFF_FILE=\n") != NULL);
    session.config.online_play_port_offset = 10000u;
    session.boot_event_file_path[0] = '\0';
    session.config.online_play = false;
    session.config.online_play_server[0] = '\0';
    session.config.developer_mode = false;
    session.config.reduce_motion = NK_REDUCE_MOTION_SYSTEM;
    session.config.render_scale_not_kept = false;
    session.config.confirm_button = NK_CONFIRM_BUTTON_SOUTH;
    /* A run a person plays is recorded (#4969) with cheats and online play off, and inherited
       replay and save-state switches, which the runtime refuses beside it, never reach it. */
    {
        assert(nk_launch_runtime_records_play(session.executable_path));
        snprintf(session.config.record_path, sizeof(session.config.record_path), "played.nkrec");
        const bool had_online_play = session.config.online_play;
        assert(session.config.cheats);
        session.config.online_play = false;
        assert(nk_launch_start(&session) != NK_OK &&
               strstr(session.last_error, "A recorded run needs cheats and online play off") != NULL);
        session.config.cheats = false;
        session.config.online_play = true;
        assert(nk_launch_start(&session) != NK_OK);
        session.config.online_play = false;
        set_environment_value("SR_REPLAY", "poisoned-parent-replay");
        set_environment_value("SR_SAVESTATE_DIR", "poisoned-parent-states");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_RECORD=played.nkrec\nSR_RECORD_PLAYED=1\nSR_DETERMINISTIC_CLOCK=1\n"
                                "SR_REPLAY_CHECKPOINT_EVERY=3600\nSR_REPLAY=<unset>\nSR_SAVESTATE_DIR=<unset>\n") != NULL);
        assert(strstr(observed, "SR_ACE_LOAD_AUTO=1\n") != NULL);
        restore_environment_value("SR_REPLAY", NULL, false);
        restore_environment_value("SR_SAVESTATE_DIR", NULL, false);
        session.config.record_path[0] = '\0';
        session.config.cheats = true;
        session.config.online_play = had_online_play;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_RECORD=<unset>\nSR_RECORD_PLAYED=<unset>\nSR_DETERMINISTIC_CLOCK=<unset>\n") != NULL);
    }
    /* The acceptance checkpoint is evidence: an Enhanced or Ace line refuses to launch it. */
    session.config.headless_accept_presented_frames = 3u;
    assert(nk_launch_start(&session) != NK_OK);
    assert(strstr(session.last_error, "Enhanced or Ace is on") != NULL);
    session.config.headless_accept_presented_frames = 0u;
    snprintf(session.config.ace_spec, sizeof(session.config.ace_spec), "off");
    session.config.ace_report_path[0] = '\0';
    /* Nor does it launch with cheats on (#2639): the checkpoint is the game as it is. */
    session.config.headless_accept_presented_frames = 3u;
    assert(nk_launch_start(&session) != NK_OK);
    assert(strstr(session.last_error, "Cheats are on") != NULL);
    session.config.headless_accept_presented_frames = 0u;
    /* Nor does a package whose runtime was built before cheats existed (review of #2652): it
       would start, apply nothing and show no marker. The launcher asks the executable whether
       it reads the switch; this one, put in the package's place, does not. */
    {
        char kept[NK_MAX_PATH + 8];
        char block[70000];
        assert(nk_launch_runtime_reads_cheats(session.executable_path));
        assert(snprintf(kept, sizeof(kept), "%s.kept", session.executable_path) < (int)sizeof(kept));
        assert(rename(session.executable_path, kept) == 0);
        /* It relays its output (#3750), so the start reaches the cheats check. */
        write_file(session.executable_path, "an older runtime: it names SR_CHEATS_FIL and SR_CHEATS, never the file's variable"
                   " (" NK_OUTPUT_RELAY_VERSION ")");
        assert(!nk_launch_runtime_reads_cheats(session.executable_path));
        assert(!nk_launch_runtime_records_play(session.executable_path));
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "built before cheats existed") != NULL &&
               strstr(session.last_error, "Rebuild the package to use cheats, or turn cheats off") != NULL);
        /* The name is found wherever it lies, across the reader's block boundary too. */
        memset(block, 'x', sizeof(block));
        memcpy(block + 65536 - 5, "SR_CHEATS_" "FILE", 14u);
        write_bytes(session.executable_path, block, sizeof(block));
        assert(nk_launch_runtime_reads_cheats(session.executable_path));
        memcpy(block + 65536 - 5, "SR_CHEATS_" "FILX", 14u);
        write_bytes(session.executable_path, block, sizeof(block));
        assert(!nk_launch_runtime_reads_cheats(session.executable_path));
        assert(nk_launch_runtime_reads_cheats("no-such-package-executable"));
        /* A read that fails (audit 2026-11-17): a folder opens on POSIX and its first read
           fails, which is an executable that cannot be read, not an older runtime. Windows
           refuses to open it, the same answer. */
        assert(nk_launch_runtime_reads_cheats("."));
        assert(remove(session.executable_path) == 0 && rename(kept, session.executable_path) == 0);
    }
    /* A file the session names (the player's --cheats-file) is the one exported, while cheats
       are on; with them off it names nothing. */
    snprintf(session.config.cheats_file, sizeof(session.config.cheats_file), "named-cheats.ini");

    /* Either an enhanced build or Ace Mode alone is enough to follow the upscale settings
       (an enhancement package or Ace, not both): one launch with each. */
    session.config.movie_upscale = NK_MOVIE_UPSCALE_ANIME4K;
    for (int only = 0; only < 2; only++) {
        session.config.timing_enabled = only == 0;
        if (only == 0) {
            snprintf(session.enhancement_package_id, sizeof(session.enhancement_package_id),
                     "fixture-60hz");
        } else {
            snprintf(session.config.ace_spec, sizeof(session.config.ace_spec),
                     "v1;af=8;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off");
        }
        assert(nk_launch_start(&session) == NK_OK);
        child_exit = nk_launch_wait(&session, -1);
        nk_launch_stop(&session);
        assert(child_exit == 0);
        report = fopen(report_path, "rb");
        assert(report != NULL);
        observed_size = fread(observed, 1, sizeof(observed) - 1, report);
        observed[observed_size] = '\0';
        assert(!ferror(report));
        assert(fclose(report) == 0);
        assert(strstr(observed, only == 0 ? "SR_ACE=off\n"
                                          : "SR_ACE=v1;af=8;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off\n") != NULL);
        assert(strstr(observed, "SR_PRESENT_UPSCALE=fsr1\n") != NULL);
        assert(strstr(observed, "SR_MOVIE_UPSCALE=anime4k\n") != NULL);
        assert(strstr(observed, "SR_LOW_LATENCY=on\n") != NULL);
        assert(strstr(observed, only == 0 ? "SR_CHEATS=1\n" : "SR_CHEATS=0\n") != NULL);
        assert(strstr(observed, only == 0 ? "SR_CHEATS_FILE=named-cheats.ini\n" : "SR_CHEATS_FILE=\n") != NULL);
        assert(strstr(observed, "poisoned-parent-cheats") == NULL);
        session.config.cheats = false;   /* the second launch: the named file with cheats off */
        session.enhancement_package_id[0] = '\0';
        snprintf(session.config.ace_spec, sizeof(session.config.ace_spec), "off");
    }
    session.config.cheats_file[0] = '\0';

    /* A culling build (contract 9.9, 11.3.6) exports 60 Hz on only when it carries the timing
       package: beside it, on; the culling package alone, whose site runs on its own SR_ACE
       key, off, whatever the parent had. */
    for (int hook_only = 0; hook_only < 2; hook_only++) {
        snprintf(session.enhancement_package_id, sizeof(session.enhancement_package_id), "%s",
                 hook_only ? "fixture-cull" : "fixture-60hz+fixture-cull");
        session.enhancement_hook_only = hook_only != 0;
        session.config.timing_enabled = !hook_only;
        set_environment_value("SR_EXPERIMENTAL_60HZ", "1");
        assert(nk_launch_start(&session) == NK_OK);
        child_exit = nk_launch_wait(&session, -1);
        nk_launch_stop(&session);
        assert(child_exit == 0);
        report = fopen(report_path, "rb");
        assert(report != NULL);
        observed_size = fread(observed, 1, sizeof(observed) - 1, report);
        observed[observed_size] = '\0';
        assert(!ferror(report));
        assert(fclose(report) == 0);
        assert(strstr(observed, hook_only ? "SR_EXPERIMENTAL_60HZ=0\n"
                                          : "SR_EXPERIMENTAL_60HZ=1\n") != NULL);
    }
    session.config.timing_enabled = false;
    session.enhancement_package_id[0] = '\0';
    session.enhancement_hook_only = false;

    /* A line with texpack=on exports the title's pack folder (contract section 10.12). */
    snprintf(session.config.ace_spec, sizeof(session.config.ace_spec),
             "v1;af=8;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off;texpack=on");
    assert(nk_launch_start(&session) == NK_OK);
    child_exit = nk_launch_wait(&session, -1);
    nk_launch_stop(&session);
    assert(child_exit == 0);
    report = fopen(report_path, "rb");
    assert(report != NULL);
    observed_size = fread(observed, 1, sizeof(observed) - 1, report);
    observed[observed_size] = '\0';
    assert(!ferror(report));
    assert(fclose(report) == 0);
    assert(strstr(observed, ";tess=off;twin=off;texpack=on\n") != NULL);
    assert(strstr(observed, "SR_TEX_REPLACE=fixture-pack-folder\n") != NULL);
    assert(strstr(observed, "SR_TEX_DUMP=\n") != NULL);   /* masked in an Ace session too */
    assert(strstr(observed, "poisoned-parent-pack") == NULL);
    snprintf(session.config.ace_spec, sizeof(session.config.ace_spec), "off");
    session.config.texpack_dir[0] = '\0';

    /* A line with texscale and smart2d reaches the runtime whole (contract section 10.10): the
       launcher exports the session's line as SR_ACE, and the line alone switches the two parts.
       The retired SR_TEX_SCALE=4, SR_SMART_2D=on and SR_GLYPHS=on the parent has set reach the
       child empty, so the runtime does not refuse the run for them. */
    snprintf(session.config.ace_spec, sizeof(session.config.ace_spec),
             "v1;tier=enhanced;af=8;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off;"
             "texscale=4;smart2d=on");
    assert(nk_launch_start(&session) == NK_OK);
    child_exit = nk_launch_wait(&session, -1);
    nk_launch_stop(&session);
    assert(child_exit == 0);
    report = fopen(report_path, "rb");
    assert(report != NULL);
    observed_size = fread(observed, 1, sizeof(observed) - 1, report);
    observed[observed_size] = '\0';
    assert(!ferror(report));
    assert(fclose(report) == 0);
    assert(strstr(observed, "SR_ACE=v1;tier=enhanced;af=8;text=on;readout=off;notice=on;wide=off;smooth=off;"
                            "sas=off;tess=off;twin=off;texscale=4;smart2d=on\n") != NULL);
    assert(strstr(observed, "SR_TEX_REPLACE=\n") != NULL);   /* no pack rides along */
    assert(strstr(observed, "SR_TEX_SCALE=\n") != NULL && strstr(observed, "SR_SMART_2D=\n") != NULL &&
           strstr(observed, "SR_GLYPHS=\n") != NULL);
    assert(strstr(observed, "SR_TEX_SCALE=4") == NULL && strstr(observed, "SR_SMART_2D=on") == NULL &&
           strstr(observed, "SR_GLYPHS=on") == NULL);
    snprintf(session.config.ace_spec, sizeof(session.config.ace_spec), "off");

    /* Automatic is an additive child flag so older runtime packages still read the other v1
       selections. Run as a real child, with the load token in the middle of the producer line. */
    {
        static const char *const tiers[] = { "enhanced", "ace" };
        const char *rest = "af=8;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off";
        char expected[sizeof(session.config.ace_spec) + 8];
        for (size_t i = 0; i < sizeof(tiers) / sizeof(tiers[0]); ++i) {
            snprintf(session.config.ace_spec, sizeof(session.config.ace_spec),
                     "v1;tier=%s;%s;texscale=4;load=auto;smart2d=on", tiers[i], rest);
            set_environment_value("SR_ACE_LOAD_AUTO", "0");
            run_probe(&session, report_path, observed, sizeof(observed));
            snprintf(expected, sizeof(expected), "SR_ACE=v1;tier=%s;%s;texscale=4;smart2d=on\n", tiers[i], rest);
            assert(strstr(observed, expected) != NULL);
            assert(strstr(observed, "SR_ACE_LOAD_AUTO=1\n") != NULL);
            assert(strstr(observed, "SR_MOVIE_CAPTIONS=\n"));
            snprintf(session.config.ace_spec, sizeof(session.config.ace_spec),
                     "v1;tier=%s;%s;captions=on", tiers[i], rest);
            run_probe(&session, report_path, observed, sizeof(observed));
            char path[NK_MAX_PATH + 64];
            snprintf(path, sizeof(path), "SR_MOVIE_CAPTIONS=%s%ccaptions.txt\n", per_user_root, sep);
            assert(strstr(observed, path));
        }
        set_environment_value("SR_ACE_LOAD_AUTO", "1");
        static const char *const loads[] = { "fast", "off", "auto;load=off", "automatic" };
        for (size_t i = 0; i < sizeof(loads) / sizeof(loads[0]); ++i) {
            snprintf(session.config.ace_spec, sizeof(session.config.ace_spec),
                     "v1;tier=ace;%s;load=%s", rest, loads[i]);
            run_probe(&session, report_path, observed, sizeof(observed));
            snprintf(expected, sizeof(expected), "SR_ACE=%s\n", session.config.ace_spec);
            assert(strstr(observed, expected) && strstr(observed, "SR_ACE_LOAD_AUTO=0\n"));
        }
        /* The fast-forward speed (#2579) rides beside the line, never on it; a value outside 2 to 8
           and an Authentic run export the default, over an inherited one. */
        bool had_ff_speed;
        char *old_ff_speed = capture_environment_value("SR_FAST_FORWARD_SPEED", &had_ff_speed);
        assert(session.config.fast_forward_speed == 3);
        static const struct { int chosen; const char *sent; } speeds[] = {
            {3, "3"}, {2, "2"}, {8, "8"}, {1, "3"}, {9, "3"}, {0, "3"},
        };
        snprintf(session.config.ace_spec, sizeof(session.config.ace_spec), "v1;tier=enhanced;%s", rest);
        for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]); ++i) {
            session.config.fast_forward_speed = speeds[i].chosen;
            set_environment_value("SR_FAST_FORWARD_SPEED", "5");
            run_probe(&session, report_path, observed, sizeof(observed));
            snprintf(expected, sizeof(expected), "\nSR_FAST_FORWARD_SPEED=%s\n", speeds[i].sent);
            assert(strstr(observed, expected) && !strstr(session.config.ace_spec, "ffspeed"));
        }
        session.config.fast_forward_speed = 8;
        snprintf(session.config.ace_spec, sizeof(session.config.ace_spec), "off");
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "\nSR_FAST_FORWARD_SPEED=3\n") != NULL);
        restore_environment_value("SR_FAST_FORWARD_SPEED", old_ff_speed, had_ff_speed);
        free(old_ff_speed);
        session.config.fast_forward_speed = 3;
        assert(strstr(observed, "SR_ACE=off\n") && strstr(observed, "SR_ACE_LOAD_AUTO=0\n"));
        session.config.headless_accept_presented_frames = 3u;
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_ACE=off\n") && strstr(observed, "SR_ACE_LOAD_AUTO=0\n"));
        /* The acceptance checkpoint keeps its own refusal when no window opens (#5083). */
        assert(strstr(observed, "SR_WINDOW_REQUIRED=0\n") != NULL);
        session.config.headless_accept_presented_frames = 0u;
    }

    /* Audit 2026-11-17 (F-aeae5960): a session that resolves no data root, project fonts,
       module folder or per-title input profile hands the child none, whatever the launcher's
       own environment holds. They were exported only when the session had a value, so a
       player started from a shell that set them passed another tree's to every such title. */
    {
        static const char *const names[] = {
            "SR_DATAROOT", "SR_FONTDIR", "SR_MODULE_DIR", "NK_INPUT_PROFILE"
        };
        bool had[4];
        char *old_values[4];
        for (size_t i = 0; i < 4u; i++) {
            old_values[i] = capture_environment_value(names[i], &had[i]);
            set_environment_value(names[i], "poisoned-parent-path");
        }
        char saved_dataroot[sizeof(session.dataroot_path)];
        char saved_font[sizeof(session.font_dir)];
        char saved_prepared[sizeof(session.prepared_root)];
        char saved_profile[sizeof(session.config.input_profile_path)];
        memcpy(saved_dataroot, session.dataroot_path, sizeof(saved_dataroot));
        memcpy(saved_font, session.font_dir, sizeof(saved_font));
        memcpy(saved_prepared, session.prepared_root, sizeof(saved_prepared));
        memcpy(saved_profile, session.config.input_profile_path, sizeof(saved_profile));
        session.dataroot_path[0] = '\0';
        session.font_dir[0] = '\0';
        session.prepared_root[0] = '\0';
        session.config.input_profile_path[0] = '\0';
        assert(nk_launch_start(&session) == NK_OK);
        child_exit = nk_launch_wait(&session, -1);
        nk_launch_stop(&session);
        assert(child_exit == 0);
        report = fopen(report_path, "rb");
        assert(report != NULL);
        observed_size = fread(observed, 1, sizeof(observed) - 1, report);
        observed[observed_size] = '\0';
        assert(!ferror(report));
        assert(fclose(report) == 0);
        assert(strstr(observed, "SR_DATAROOT=<unset>\n") != NULL);
        assert(strstr(observed, "SR_FONTDIR=<unset>\n") != NULL);
        assert(strstr(observed, "SR_MODULE_DIR=<unset>\n") != NULL);
        assert(strstr(observed, "NK_INPUT_PROFILE=<unset>\n") != NULL);
        assert(strstr(observed, "poisoned-parent-path") == NULL);
        memcpy(session.dataroot_path, saved_dataroot, sizeof(saved_dataroot));
        memcpy(session.font_dir, saved_font, sizeof(saved_font));
        memcpy(session.prepared_root, saved_prepared, sizeof(saved_prepared));
        memcpy(session.config.input_profile_path, saved_profile, sizeof(saved_profile));
        for (size_t i = 0; i < 4u; i++) {
            restore_environment_value(names[i], old_values[i], had[i]);
            free(old_values[i]);
        }
    }

    /* #2143: an imported homebrew program runs from its Memory Stick folder. The import's
       copy of the folder it was picked from sits beside its disc image ("<image>.ms0",
       nk_pbp_homebrew.h); the launch puts it on the title's Memory Stick and boots
       ms0:/PSP/GAME/<folder>/EBOOT.PBP. Failing before: the launch booted
       disc0:/PSP_GAME/SYSDIR/EBOOT.BIN and the program's folder was on no Memory Stick. */
    {
        char hb_dir[NK_MAX_PATH * 2];
        char hb_iso[NK_MAX_PATH * 2 + 32];
        char hb_view_root[NK_MAX_PATH * 2 + 32];
        char hb_view[NK_MAX_PATH * 2 + 96];
        char hb_src[NK_MAX_PATH * 2 + 64];
        char hb_pbp[NK_MAX_PATH * 2 + 96];
        char hb_file[NK_MAX_PATH * 2 + 128];
        char hb_stick[NK_MAX_PATH * 2 + 32];
        char hb_stick_folder[NK_MAX_PATH * 2 + 96];
        char problem[512];
        char saved_iso[sizeof(session.iso_path)];
        char saved_stick[sizeof(session.memstick_root)];
        snprintf(saved_iso, sizeof(saved_iso), "%s", session.iso_path);
        snprintf(saved_stick, sizeof(saved_stick), "%s", session.memstick_root);
        /* In the data folder's discs/, the only place the import writes images. */
        snprintf(hb_dir, sizeof(hb_dir), "%s%cuser_data_override%cdiscs%cXHBT00001", root, sep,
                 sep, sep);
        snprintf(hb_iso, sizeof(hb_iso), "%s%cXHBT00001.iso", hb_dir, sep);
        snprintf(hb_view_root, sizeof(hb_view_root), "%s%cXHBT00001.ms0", hb_dir, sep);
        snprintf(hb_src, sizeof(hb_src), "%s%chomebrew-source%cMYHB", root, sep, sep);
        snprintf(hb_pbp, sizeof(hb_pbp), "%s%cEBOOT.PBP", hb_src, sep);
        snprintf(hb_stick, sizeof(hb_stick), "%s%chomebrew-stick", root, sep);
        snprintf(hb_stick_folder, sizeof(hb_stick_folder), "%s%cPSP%cGAME%cMYHB", hb_stick, sep,
                 sep, sep);
        assert(nk_platform_mkdir_p(hb_dir));
        snprintf(hb_file, sizeof(hb_file), "%s%clevels", hb_src, sep);
        assert(nk_platform_mkdir_p(hb_file));
        assert(nk_platform_mkdir_p(hb_stick_folder));
        write_homebrew_image(hb_iso, true);
        write_file(hb_pbp, "PBP program");
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_src, sep);
        write_file(hb_file, "shipped with the program");
        snprintf(hb_file, sizeof(hb_file), "%s%cSETTINGS.INI", hb_src, sep);
        write_file(hb_file, "shipped settings");
        snprintf(hb_file, sizeof(hb_file), "%s%clevels%cONE.TXT", hb_src, sep, sep);
        write_file(hb_file, "level one");
        snprintf(hb_file, sizeof(hb_file), "%s%cZED.TXT", hb_src, sep);
        write_file(hb_file, "zed one");
        assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem, sizeof(problem)));
        /* What the program wrote on an earlier run stays. */
        snprintf(hb_file, sizeof(hb_file), "%s%cSETTINGS.INI", hb_stick_folder, sep);
        write_file(hb_file, "the player's own settings");
        /* A file of the program's own with the copy's temporary name is not touched. */
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT.nkcopy", hb_stick_folder, sep);
        write_file(hb_file, "the program's own");
        copy_field(session.iso_path, sizeof(session.iso_path), hb_iso);
        /* #3511: on the shared stick another program's EBOOT must stop the launch
           before even missing files from the import are copied into its folder. */
        {
            NkMemstickPaths shared;
            NkMemstickLayout ready;
            char saves[NK_MAX_PATH], boot[NK_MAX_PATH], data[NK_MAX_PATH];
            launch_join_path(saves, sizeof(saves), root, sep, "hb-saves");
            assert(nk_memstick_layout_paths(saves, &shared));
            assert(nk_memstick_layout_init(&ready, NK_MEMSTICK_STATE_READY, "test"));
            assert(nk_platform_mkdir_p(shared.stick));
            assert(nk_memstick_layout_write(saves, &ready, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
            nk_memstick_layout_free(&ready);
            snprintf(hb_file, sizeof(hb_file), "%s%cPSP%cGAME%cMYHB", shared.stick, sep, sep, sep);
            assert(nk_platform_mkdir_p(hb_file));
            launch_join_path(boot, sizeof(boot), hb_file, sep, "EBOOT.PBP");
            launch_join_path(data, sizeof(data), hb_file, sep, "DATA.TXT");
            write_file(boot, "another program");
            assert(nk_pbp_homebrew_stick_owner(hb_iso, "MYHB", shared.stick) ==
                   NK_PBP_HB_STICK_OTHER_PROGRAM);
            copy_field(session.shared_stick_saves, sizeof(session.shared_stick_saves), saves);
            copy_field(session.memstick_root, sizeof(session.memstick_root), shared.stick);
            assert(remove(report_path) == 0);
            assert(nk_launch_start(&session) == NK_ERROR_ALREADY_EXISTS);
            assert(strcmp(session.last_error, "HOMEBREW_FOLDER_TAKEN: PSP/GAME/MYHB") == 0);
            assert(!session.is_running && !session.shared_stick_lock.held);
            assert(nk_platform_path_missing(report_path));
            assert_file_text(boot, "another program");
            assert(nk_platform_path_missing(data));
            /* The refusal names the program that has the folder (#5947). */
            write_titled_package(boot, "Other Program");
            assert(nk_launch_start(&session) == NK_ERROR_ALREADY_EXISTS);
            assert(strcmp(session.last_error,
                          "HOMEBREW_FOLDER_TAKEN: PSP/GAME/MYHB (Other Program)") == 0);
            /* A title that is not text is left out. */
            write_titled_package(boot, "Other\nProgram");
            assert(nk_launch_start(&session) == NK_ERROR_ALREADY_EXISTS);
            assert(strcmp(session.last_error, "HOMEBREW_FOLDER_TAKEN: PSP/GAME/MYHB") == 0);

            /* The same launch with the folder free seeds it and starts the child. */
            assert(remove(boot) == 0);
            run_probe(&session, report_path, observed, sizeof(observed));
            assert(strstr(observed, "SR_BOOT_PATH=ms0:/PSP/GAME/MYHB/EBOOT.PBP\n") != NULL);
            assert_file_text(boot, "PBP program");
            assert_file_text(data, "shipped with the program");

            /* Version 2, added from the same place, starts too and leaves the save (#5947).
               Failing before: HOMEBREW_FOLDER_TAKEN. */
            {
                char second_iso[NK_MAX_PATH], save[NK_MAX_PATH];
                launch_join_path(save, sizeof(save), hb_file, sep, "PROGRESS.SAV");
                write_file(save, "the save of version 1");
                write_file(hb_pbp, "PBP program, version 2");
                homebrew_import("XHBT00002", hb_src, second_iso);
                copy_field(session.iso_path, sizeof(session.iso_path), second_iso);
                run_probe(&session, report_path, observed, sizeof(observed));
                assert_file_text(boot, "PBP program, version 2");
                assert_file_text(save, "the save of version 1");
                write_file(hb_pbp, "PBP program");
                copy_field(session.iso_path, sizeof(session.iso_path), hb_iso);
            }
            homebrew_first_move_launch(&session, root, report_path, observed, sizeof(observed));
            session.shared_stick_saves[0] = '\0';
        }
        copy_field(session.memstick_root, sizeof(session.memstick_root), hb_stick);

        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_BOOT_PATH=ms0:/PSP/GAME/MYHB/EBOOT.PBP\n") != NULL);
        snprintf(hb_file, sizeof(hb_file), "%s%cEBOOT.PBP", hb_stick_folder, sep);
        assert_file_text(hb_file, "PBP program");
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_stick_folder, sep);
        assert_file_text(hb_file, "shipped with the program");
        snprintf(hb_file, sizeof(hb_file), "%s%clevels%cONE.TXT", hb_stick_folder, sep, sep);
        assert_file_text(hb_file, "level one");
        snprintf(hb_file, sizeof(hb_file), "%s%cSETTINGS.INI", hb_stick_folder, sep);
        assert_file_text(hb_file, "the player's own settings");
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT.nkcopy", hb_stick_folder, sep);
        assert_file_text(hb_file, "the program's own");
        snprintf(hb_file, sizeof(hb_file), "%s%cZED.TXT", hb_stick_folder, sep);
        assert_file_text(hb_file, "zed one");
        /* Nothing the folder does not hold appears: a path it lacks stays missing. */
        snprintf(hb_file, sizeof(hb_file), "%s%cMISSING.BIN", hb_stick_folder, sep);
        assert(nk_platform_path_missing(hb_file));

        /* A newer release copied over the folder and added again: what the program left as
           it was is replaced, what it changed stays (review of #2426, M2). */
        snprintf(hb_file, sizeof(hb_file), "%s%clevels%cONE.TXT", hb_stick_folder, sep, sep);
        write_file(hb_file, "changed by the program");
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_src, sep);
        write_file(hb_file, "the newer release");
        snprintf(hb_file, sizeof(hb_file), "%s%clevels%cONE.TXT", hb_src, sep, sep);
        write_file(hb_file, "the newer level one");
        snprintf(hb_file, sizeof(hb_file), "%s%cSETTINGS.INI", hb_src, sep);
        write_file(hb_file, "newer shipped settings");
        assert(!nk_pbp_homebrew_view_current(hb_pbp, hb_view_root));
        assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem, sizeof(problem)));
        assert(nk_pbp_homebrew_view_current(hb_pbp, hb_view_root));
        run_probe(&session, report_path, observed, sizeof(observed));
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_stick_folder, sep);
        assert_file_text(hb_file, "the newer release");
        snprintf(hb_file, sizeof(hb_file), "%s%clevels%cONE.TXT", hb_stick_folder, sep, sep);
        assert_file_text(hb_file, "changed by the program");
        snprintf(hb_file, sizeof(hb_file), "%s%cSETTINGS.INI", hb_stick_folder, sep);
        assert_file_text(hb_file, "the player's own settings");

        /* A seed that stops part way still records what it placed, so a later release
           reaches those files; a view file that differs from the manifest stops the launch
           and leaves the view to be written afresh (review of #2426, M-new-1, m-new-4).
           Sorted, DATA.TXT is seeded before NEW.TXT, whose view copy is damaged; ZED.TXT,
           after it, is not reached and keeps its earlier record (review of #2426, m-new2-1),
           so release four's ZED.TXT replaces it. */
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_src, sep);
        write_file(hb_file, "release three");
        snprintf(hb_file, sizeof(hb_file), "%s%cNEW.TXT", hb_src, sep);
        write_file(hb_file, "a new file");
        assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem, sizeof(problem)));
        snprintf(hb_file, sizeof(hb_file), "%s%cPSP%cGAME%cMYHB%cNEW.TXT", hb_view_root, sep, sep,
                 sep, sep);
        write_file(hb_file, "a bad file");
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "is damaged") != NULL);
        assert(strstr(session.last_error, "Add the program's EBOOT.PBP again") != NULL);
        assert(!nk_pbp_homebrew_view_current(hb_pbp, hb_view_root));
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_stick_folder, sep);
        assert_file_text(hb_file, "release three");
        snprintf(hb_file, sizeof(hb_file), "%s%cNEW.TXT", hb_stick_folder, sep);
        assert(nk_platform_path_missing(hb_file));
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_src, sep);
        write_file(hb_file, "release four");
        snprintf(hb_file, sizeof(hb_file), "%s%cZED.TXT", hb_src, sep);
        write_file(hb_file, "zed two");
        assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem, sizeof(problem)));
        run_probe(&session, report_path, observed, sizeof(observed));
        snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_stick_folder, sep);
        assert_file_text(hb_file, "release four");
        snprintf(hb_file, sizeof(hb_file), "%s%cNEW.TXT", hb_stick_folder, sep);
        assert_file_text(hb_file, "a new file");
        snprintf(hb_file, sizeof(hb_file), "%s%cZED.TXT", hb_stick_folder, sep);
        assert_file_text(hb_file, "zed two");

        /* Each Memory Stick keeps its own record: a run on another stick does not make the
           title's own stick take its old files for current ones (review of #2426, m-new-1). */
        {
            char hb_other_stick[NK_MAX_PATH * 2 + 32];
            snprintf(hb_other_stick, sizeof(hb_other_stick), "%s%chomebrew-stick-copy", root, sep);
            assert(nk_platform_mkdir_p(hb_other_stick));
            snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_src, sep);
            write_file(hb_file, "release five");
            assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem,
                                              sizeof(problem)));
            copy_field(session.memstick_root, sizeof(session.memstick_root), hb_other_stick);
            run_probe(&session, report_path, observed, sizeof(observed));
            copy_field(session.memstick_root, sizeof(session.memstick_root), hb_stick);
            run_probe(&session, report_path, observed, sizeof(observed));
            snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_stick_folder, sep);
            assert_file_text(hb_file, "release five");
        }

        /* A file on a stick that already holds the view's bytes, with no record (the folder
           copied there by hand), is the seed's: a later release replaces it (review of
           #2426, m-new2-1). */
        {
            char hb_third[NK_MAX_PATH * 2 + 32];
            char hb_third_folder[NK_MAX_PATH * 2 + 96];
            snprintf(hb_third, sizeof(hb_third), "%s%chomebrew-stick-third", root, sep);
            snprintf(hb_third_folder, sizeof(hb_third_folder), "%s%cPSP%cGAME%cMYHB", hb_third,
                     sep, sep, sep);
            assert(nk_platform_mkdir_p(hb_third_folder));
            snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_third_folder, sep);
            write_file(hb_file, "release five");
            copy_field(session.memstick_root, sizeof(session.memstick_root), hb_third);
            run_probe(&session, report_path, observed, sizeof(observed));
            assert_file_text(hb_file, "release five");
            snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_src, sep);
            write_file(hb_file, "release six");
            assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem,
                                              sizeof(problem)));
            run_probe(&session, report_path, observed, sizeof(observed));
            snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", hb_third_folder, sep);
            assert_file_text(hb_file, "release six");
            copy_field(session.memstick_root, sizeof(session.memstick_root), hb_stick);
        }

        /* A view file of another size than the manifest says is damage too: the launch stops
           and the view is no longer current (review of #2426, m-new2-1). */
        snprintf(hb_file, sizeof(hb_file), "%s%cPSP%cGAME%cMYHB%cZED.TXT", hb_view_root, sep, sep,
                 sep, sep);
        write_file(hb_file, "a longer, damaged zed");
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "is damaged") != NULL);
        assert(!nk_pbp_homebrew_view_current(hb_pbp, hb_view_root));
        assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem, sizeof(problem)));

        /* A link or junction already on the stick is not written through (review of
           #2426, N2): the seed stops by name and nothing lands outside the program's
           folder, whether the link is the program's folder or a folder inside it. Nor is
           one above the program's folder: with the stick's PSP folder a link, not even an
           empty folder is made through it (review of #2426, m1). */
        {
            char link_stick[NK_MAX_PATH * 2 + 32];
            char link_folder[NK_MAX_PATH * 2 + 96];
            char outside[NK_MAX_PATH * 2 + 32];
            char link_path[NK_MAX_PATH * 2 + 128];
            snprintf(outside, sizeof(outside), "%s%chomebrew-outside", root, sep);
            assert(nk_platform_mkdir_p(outside));
            for (int level = 0; level < 3; ++level) {
                snprintf(link_stick, sizeof(link_stick), "%s%chomebrew-stick-linked%d", root, sep,
                         level);
                snprintf(link_folder, sizeof(link_folder), "%s%cPSP%cGAME", link_stick, sep, sep);
                if (level == 1) {
                    snprintf(link_folder, sizeof(link_folder), "%s%cPSP%cGAME%cMYHB", link_stick,
                             sep, sep, sep);
                } else if (level == 2) {
                    snprintf(link_folder, sizeof(link_folder), "%s", link_stick);
                }
                assert(nk_platform_mkdir_p(link_folder));
                snprintf(link_path, sizeof(link_path), "%s%c%s", link_folder, sep,
                         level == 0 ? "MYHB" : level == 1 ? "levels" : "PSP");
                if (!make_folder_link(link_path, outside)) {
                    printf("[LAUNCH_TEST] NOT_RUN: link-escape leg %d: this host cannot make a "
                           "folder link\n", level);
                    s_link_legs_not_run++;
                    continue;
                }
                copy_field(session.memstick_root, sizeof(session.memstick_root), link_stick);
                assert(nk_launch_start(&session) != NK_OK);
                /* POSIX already refuses to make a folder through a linked part of its path. */
                assert(strstr(session.last_error, "leads outside") != NULL ||
                       strstr(session.last_error, "could not be made on the Memory Stick") !=
                           NULL);
                snprintf(hb_file, sizeof(hb_file), "%s%cDATA.TXT", outside, sep);
                assert(nk_platform_path_missing(hb_file));
                snprintf(hb_file, sizeof(hb_file), "%s%cONE.TXT", outside, sep);
                assert(nk_platform_path_missing(hb_file));
                snprintf(hb_file, sizeof(hb_file), "%s%cGAME", outside, sep);
                assert(nk_platform_path_missing(hb_file));
                copy_field(session.memstick_root, sizeof(session.memstick_root), hb_stick);
            }
        }

        /* The reason a seed stopped reaches the player whole, however long the stick's path.
           Failing before: nk_launch_start cut the seed's problem to its first 400 characters,
           which with a long folder were the path alone, so the reason ("could not be made on
           the Memory Stick") was lost; the link-escape legs above failed that way with a
           268-character TMPDIR. The stick here is under a file, so it cannot be made on any
           system, and its path is padded past 400 characters whatever TMPDIR is. */
        {
            char blocker[NK_MAX_PATH * 2 + 32];
            char long_stick[NK_MAX_PATH * 2 + 64];
            const size_t want = 446u; /* the stick's PSP/GAME/MYHB is then 460 characters */
            snprintf(blocker, sizeof(blocker), "%s%chomebrew-stick-under-a-file", root, sep);
            write_file(blocker, "a file where a folder of the stick would go");
            snprintf(long_stick, sizeof(long_stick), "%s", blocker);
            while (strlen(long_stick) + 2u <= want) {
                size_t len = strlen(long_stick);
                size_t pad = want - len - 1u;
                if (pad > 200u) pad = 200u;
                long_stick[len] = sep;
                memset(long_stick + len + 1u, 'p', pad);
                long_stick[len + 1u + pad] = '\0';
            }
            assert(strlen(long_stick) >= want - 1u);
            copy_field(session.memstick_root, sizeof(session.memstick_root), long_stick);
            assert(nk_launch_start(&session) != NK_OK);
            if (strstr(session.last_error, "could not be made on the Memory Stick") == NULL) {
                printf("[LAUNCH_TEST] long-stick seed error lost its reason: %s\n",
                       session.last_error);
                fflush(stdout);
                assert(!"the seed's reason must reach last_error past a long stick path");
            }
            assert(strstr(session.last_error, "could not be put on its Memory Stick") != NULL);
            assert(nk_platform_get_file_size(blocker) > 0);
            copy_field(session.memstick_root, sizeof(session.memstick_root), hb_stick);
            remove(blocker);
        }

        /* A view.manifest naming a path outside the program's folder is damage: the launch
           stops and nothing is written there (review of #2426). So is one naming a file in a
           folder it never listed, since the seed checks for links only the folders it lists
           (review of #2426, M2). */
        {
            static const char *const hostile[] = { "../x", "/x", "a\\x", "C:x", "a//x",
                                                   "unlisted/x" };
            char manifest_path[NK_MAX_PATH * 2 + 64];
            char *manifest_text;
            snprintf(manifest_path, sizeof(manifest_path), "%s%cview.manifest", hb_view_root,
                     sep);
            manifest_text = read_text_file(manifest_path);
            assert(manifest_text != NULL);
            for (size_t h = 0; h < sizeof(hostile) / sizeof(hostile[0]); ++h) {
                char *bad = (char *)malloc(strlen(manifest_text) + 128u);
                assert(bad != NULL);
                snprintf(bad, strlen(manifest_text) + 128u, "%sF %064d 1 %s\n", manifest_text,
                         0, hostile[h]);
                write_file(manifest_path, bad);
                free(bad);
                assert(nk_launch_start(&session) != NK_OK);
                assert(strstr(session.last_error, "is damaged") != NULL);
                snprintf(hb_file, sizeof(hb_file), "%s%cPSP%cGAME%cx", hb_stick, sep, sep, sep);
                assert(nk_platform_path_missing(hb_file));
            }
            /* M2 alone: the file is really in the view, under a folder the list never names,
               with its own size and digest, so only the missing D entry tells it from a
               listed one. Failing before: the launch went on and made the folder on the stick
               without checking it for a link. */
            {
                char planted[NK_MAX_PATH * 2 + 96];
                uint8_t digest[32];
                char hex[65];
                NkSha256 sha;
                char *bad;
                snprintf(planted, sizeof(planted), "%s%cPSP%cGAME%cMYHB%cunlisted", hb_view_root,
                         sep, sep, sep, sep);
                assert(nk_platform_mkdir_p(planted));
                snprintf(planted + strlen(planted), sizeof(planted) - strlen(planted), "%cx", sep);
                write_file(planted, "planted");
                nk_sha256_init(&sha);
                nk_sha256_update(&sha, (const uint8_t *)"planted", 7u);
                nk_sha256_finish(&sha, digest);
                for (int b = 0; b < 32; ++b) snprintf(hex + 2 * b, 3, "%02x", digest[b]);
                bad = (char *)malloc(strlen(manifest_text) + 128u);
                assert(bad != NULL);
                snprintf(bad, strlen(manifest_text) + 128u, "%sF %s 7 unlisted/x\n",
                         manifest_text, hex);
                write_file(manifest_path, bad);
                free(bad);
                assert(nk_launch_start(&session) != NK_OK);
                assert(strstr(session.last_error, "is damaged") != NULL);
                snprintf(hb_file, sizeof(hb_file), "%s%cPSP%cGAME%cMYHB%cunlisted", hb_stick, sep,
                         sep, sep, sep);
                assert(nk_platform_path_missing(hb_file));
            }
            free(manifest_text);
            assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem,
                                              sizeof(problem)));
        }

        /* A second folder in the view is not a program's folder: the launch stops. */
        snprintf(hb_view, sizeof(hb_view), "%s%cPSP%cGAME%cOTHER", hb_view_root, sep, sep, sep);
        assert(nk_platform_mkdir_p(hb_view));
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "Memory Stick folder") != NULL);
        assert(strstr(session.last_error, "damaged") != NULL);

        /* An imported program's image without its folder stops the launch by name, rather
           than boot the program where it cannot find its files (review of #2426, M1). */
        assert(nk_platform_remove_tree(hb_view_root, NULL));
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "no copy of its Memory Stick folder") != NULL);
        assert(strstr(session.last_error, "Add the program's EBOOT.PBP again") != NULL);

        /* With no Memory Stick folder for the title, nothing is copied anywhere else. */
        assert(nk_pbp_homebrew_write_view(hb_pbp, hb_view_root, NULL, problem, sizeof(problem)));
        session.memstick_root[0] = '\0';
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "no Memory Stick folder") != NULL);
        /* Nor with a relative one, which would land wherever the player was started
           (nk_platform_path_is_absolute). */
        copy_field(session.memstick_root, sizeof(session.memstick_root), "hb-relative-stick");
        assert(nk_launch_start(&session) != NK_OK);
        assert(strstr(session.last_error, "no Memory Stick folder") != NULL);
        assert(nk_platform_path_missing("hb-relative-stick"));
        copy_field(session.memstick_root, sizeof(session.memstick_root), hb_stick);

        /* An image with the import's volume identifier outside the data folder's discs/ is
           not the import's: a folder beside it is no view, and the image keeps its disc boot
           path (review of #2426, N1). Failing before: the folder was trusted as the view
           and seeded onto the Memory Stick. */
        {
            char elsewhere[NK_MAX_PATH * 2 + 32];
            char odd_iso[NK_MAX_PATH * 2 + 64];
            char odd_view[NK_MAX_PATH * 2 + 64];
            snprintf(elsewhere, sizeof(elsewhere), "%s%chomebrew-elsewhere", root, sep);
            assert(nk_platform_mkdir_p(elsewhere));
            snprintf(odd_iso, sizeof(odd_iso), "%s%cXHBT00002.iso", elsewhere, sep);
            snprintf(odd_view, sizeof(odd_view), "%s%cXHBT00002.ms0", elsewhere, sep);
            write_homebrew_image(odd_iso, true);
            assert(nk_pbp_homebrew_write_view(hb_pbp, odd_view, NULL, problem, sizeof(problem)));
            assert(nk_pbp_homebrew_find_view(odd_iso, NULL, 0) == NK_PBP_HB_VIEW_NONE);
            copy_field(session.iso_path, sizeof(session.iso_path), odd_iso);
            run_probe(&session, report_path, observed, sizeof(observed));
            assert(strstr(observed, "SR_BOOT_PATH=ms0:") == NULL);
            copy_field(session.iso_path, sizeof(session.iso_path), hb_iso);
        }

        /* Any other disc image keeps its disc boot path, whatever lies beside it. */
        write_homebrew_image(hb_iso, false);
        run_probe(&session, report_path, observed, sizeof(observed));
        assert(strstr(observed, "SR_BOOT_PATH=ms0:") == NULL);

        snprintf(session.iso_path, sizeof(session.iso_path), "%s", saved_iso);
        snprintf(session.memstick_root, sizeof(session.memstick_root), "%s", saved_stick);
    }

    restore_environment_value("SR_ACE", old_ace, had_ace);
    free(old_ace);
    restore_environment_value("SR_ACE_LOAD_AUTO", old_ace_load_auto, had_ace_load_auto);
    free(old_ace_load_auto);
    restore_environment_value("SR_MOVIE_CAPTIONS", old_captions, had_captions);
    free(old_captions);
    restore_environment_value("SR_TEX_REPLACE", old_texpack, had_texpack);
    free(old_texpack);
    restore_environment_value("SR_TEX_DUMP", old_texdump, had_texdump);
    free(old_texdump);
    restore_environment_value("SR_GLYPHS", old_glyphs, had_glyphs);
    free(old_glyphs);
    restore_environment_value("SR_TEX_SCALE", old_tex_scale, had_tex_scale);
    free(old_tex_scale);
    restore_environment_value("SR_SMART_2D", old_smart_2d, had_smart_2d);
    free(old_smart_2d);
    restore_environment_value("SR_PRESENT_UPSCALE", old_upscale, had_upscale);
    free(old_upscale);
    restore_environment_value("SR_HDR", old_hdr, had_hdr);
    free(old_hdr);
    restore_environment_value("SR_PICTURE", old_picture, had_picture);
    free(old_picture);
    restore_environment_value("SR_LOW_LATENCY", old_latency, had_latency);
    free(old_latency);
    restore_environment_value("SR_MOVIE_UPSCALE", old_movie, had_movie);
    free(old_movie);
    restore_environment_value("SR_ACE_REPORT", old_ace_report, had_ace_report);
    free(old_ace_report);
    restore_environment_value("SR_EXPERIMENTAL_60HZ", old_60hz, had_60hz);
    restore_environment_value("SR_REDUCE_MOTION", old_reduce_motion, had_reduce_motion);
    free(old_reduce_motion);
    restore_environment_value("SR_CONFIRM_BUTTON", old_confirm, had_confirm);
    free(old_confirm);
    restore_environment_value("SR_PAUSE_IN_BACKGROUND", old_pause_in_background, had_pause_in_background);
    free(old_pause_in_background);
    free(old_60hz);
    restore_environment_value("SR_DEVELOPER_MODE", old_developer, had_developer);
    restore_environment_value("SR_NICKNAME", old_nickname, had_nickname);
    free(old_nickname);
    restore_environment_value("SR_ADHOC_ENABLED", old_adhoc_en, had_adhoc_en);
    restore_environment_value("SR_ADHOC_NAME_MARK", old_adhoc_mark, had_adhoc_mark);
    free(old_adhoc_en);
    restore_environment_value("SR_ADHOC_SERVER", old_adhoc_srv, had_adhoc_srv);
    free(old_adhoc_srv);
    restore_environment_value("SR_ADHOC_PORT_OFFSET", old_adhoc_off, had_adhoc_off);
    free(old_adhoc_off);
    restore_environment_value("SR_ADHOC_OFF_FILE", old_adhoc_off_file, had_adhoc_off_file);
    restore_environment_value("SR_LOCAL_PLAY_HOST", old_local_play_host, had_local_play_host);
    restore_environment_value("SR_ADHOC_BUILD", old_adhoc_build, had_adhoc_build);
    restore_environment_value("SR_ADHOC_CROSS_PLAY", old_cross_play, had_cross_play);
    restore_environment_value("SR_ADHOC_ROOM_TAG", old_room_tag, had_room_tag);
    free(old_adhoc_off_file);
    restore_environment_value("SR_CHEATS", old_cheats, had_cheats);
    restore_environment_value("SR_CHEATS_FILE", old_cheats_file, had_cheats_file);
    restore_environment_value("SR_CHEATS_CHOICES", old_cheats_choices, had_cheats_choices);
    free(old_cheats_choices);
    free(old_cheats);
    free(old_cheats_file);
    free(old_developer);
    restore_environment_value("SR_LAUNCHER_DISPLAY_BOUNDS", old_launcher_display,
                              had_launcher_display);
    free(old_launcher_display);
    restore_environment_value("SR_WINDOW_REQUIRED", old_window_required, had_window_required);
    free(old_window_required);
    restore_environment_value("SR_HOST_TIME_ZONE", old_host_zone, had_host_zone);
    free(old_host_zone);
    restore_environment_value("PSP_ISO", old_iso, had_iso);
    restore_environment_value("SR_NOVBPACE", old_novbpace, had_novbpace);
    restore_environment_value("NK_LAUNCH_TEST_REPORT_FILE", old_report,
                              had_report);
    restore_environment_value("NK_LAUNCH_TEST_UNRELATED", old_unrelated,
                              had_unrelated);
    restore_environment_value("SR_USER_DATA_ROOT", old_user_root, had_user_root);
    restore_environment_value("SR_GAME_TITLE", old_game_title, had_game_title);
    restore_environment_value("SR_UI_ROOT", old_ui_root, had_ui_root);
    free(old_iso);
    free(old_novbpace);
    free(old_report);
    free(old_unrelated);
    free(old_user_root);
    free(old_game_title);
    free(old_ui_root);
    assert(nk_platform_set_app_data_dir_override(NULL));

    remove(report_path);
    remove(title_profile);
    remove(runtime_path);
    remove(image_path);
    remove(staged_eboot);
    remove(per_user_manifest);
    test_rmdir(per_user_cache);
    test_rmdir(per_user_fonts);
    test_rmdir(custom_user_root);
    test_rmdir(project_font);
    remove(package_manifest);
    test_rmdir(package_cache);
    test_rmdir(package_fonts);
    {
        char stage_memstick[1000];
        snprintf(stage_memstick, sizeof(stage_memstick), "%s%cmemstick",
                 stage_root, sep);
        test_rmdir(stage_memstick);
    }
    test_rmdir(staged_xbdata);
    test_rmdir(stage_root);
    test_rmdir(runtime_dir);
    {
        char build_dir[900];
        snprintf(build_dir, sizeof(build_dir), "%s%cbuild", root, sep);
        test_rmdir(build_dir);
    }
    test_rmdir(root);
}

static void write_le16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void write_le32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void fixture_error(const char *path, char *why, size_t capacity) {
    const int saved = errno;
    int error = nk_platform_last_stream_error();
    char text[512];
    if (!nk_platform_describe_os_error(error, text, sizeof(text)))
        snprintf(text, sizeof(text), "%s", strerror(saved));
    snprintf(why, capacity, "Cannot write %s: %s (OS error %d)", path, text, error);
}

static FILE *open_fixture(const char *path, FILE *(*open_file)(const char *, const char *),
                          uint64_t deadline, char *why, size_t capacity) {
    for (;;) {
        nk_platform_clear_stream_error();
        FILE *file = open_file(path, "wb");
        if (file) return file;
        if (!nk_platform_os_error_is_open_elsewhere(nk_platform_last_stream_error()) ||
            test_stop_clock_ms() >= deadline) {
            fixture_error(path, why, capacity);
            return NULL;
        }
#ifdef _WIN32
        SwitchToThread();
#endif
    }
}

static void write_bytes(const char *path, const void *data, size_t size) {
    char why[NK_MAX_PATH + 512] = "";
    FILE *f = open_fixture(path, nk_fopen_utf8, test_stop_clock_ms() + 500u, why, sizeof(why));
    if (!f) fprintf(stderr, "%s\n", why);
    assert(f != NULL);
    nk_platform_clear_stream_error();
    const size_t written = fwrite(data, 1, size, f);
    if (written != size) fixture_error(path, why, sizeof(why));
    const int closed = fclose(f);
    if (closed != 0 && written == size) fixture_error(path, why, sizeof(why));
    if (why[0]) fprintf(stderr, "%s\n", why);
    assert(written == size && closed == 0);
}

#ifdef _WIN32
static int open_fault;
static FILE *fail_one_open(const char *path, const char *mode) {
    if (!open_fault) return nk_fopen_utf8(path, mode);
    _set_doserrno(open_fault);
    open_fault = 0;
    errno = EACCES;
    return NULL;
}
#endif

static void test_fixture_open(const char *base, char sep) {
    char path[NK_MAX_PATH + 32], why[sizeof(path) + 512] = "";
    snprintf(path, sizeof(path), "%.*s%cmissing%cgame.exe", NK_MAX_PATH - 1, base, sep, sep);
    assert(!open_fixture(path, nk_fopen_utf8, UINT64_MAX, why, sizeof(why)));
    assert(strstr(why, path) && strstr(why, "OS error"));
#ifdef _WIN32
    snprintf(path, sizeof(path), "%s%cgame.exe", base, sep);
    const int held[] = {ERROR_SHARING_VIOLATION, ERROR_LOCK_VIOLATION};
    for (int i = 0; i < 2; ++i) {
        open_fault = held[i];
        FILE *file = open_fixture(path, fail_one_open, UINT64_MAX, why, sizeof(why));
        assert(file && fclose(file) == 0);
        open_fault = held[i];
        assert(!open_fixture(path, fail_one_open, 0, why, sizeof(why)));
        assert(strstr(why, path) && strstr(why, "OS error"));
    }
    open_fault = ERROR_ACCESS_DENIED;
    assert(!open_fixture(path, fail_one_open, UINT64_MAX, why, sizeof(why)));
    assert(strstr(why, path) && strstr(why, "OS error 5"));
    assert(nk_remove_utf8(path) == 0);
#endif
}

/* write_valid_elf, plus a SceModuleInfo the first PT_LOAD's p_paddr names and a syslib
 * export table whose module_start is base + 4: the PSP starts the image there, not at
 * `entry` (sr_prx_start_entry in src/rt/prx_loader.h). */
static void write_module_start_elf(const char *path, uint32_t base, uint32_t entry) {
    uint8_t image[0x100] = { 0 };
    memcpy(image, "\x7f" "ELF", 4);
    image[4] = 1;
    image[5] = 1;
    image[6] = 1;
    write_le16(image + 16, 2);
    write_le16(image + 18, 8);
    write_le32(image + 20, 1);
    write_le32(image + 24, entry);
    write_le32(image + 28, 52);
    write_le16(image + 40, 52);
    write_le16(image + 42, 32);
    write_le16(image + 44, 1);
    write_le32(image + 52 + 0, 1);       /* PT_LOAD */
    write_le32(image + 52 + 4, 0x80);    /* offset */
    write_le32(image + 52 + 8, base);    /* vaddr */
    write_le32(image + 52 + 12, 0x80 + 0x10); /* paddr: the module info's file offset */
    write_le32(image + 52 + 16, 0x80);   /* filesz */
    write_le32(image + 52 + 20, 0x80);   /* memsz */
    write_le32(image + 52 + 24, 5);      /* PF_R | PF_X */
    write_le32(image + 52 + 28, 16);
    uint8_t *segment = image + 0x80;
    write_le32(segment + 0x10 + 36, base + 0x48);       /* ent_top */
    write_le32(segment + 0x10 + 40, base + 0x58);       /* ent_end */
    write_le16(segment + 0x48 + 6, 0x8000);             /* syslib attribute */
    segment[0x48 + 8] = 4;                              /* record length in words */
    write_le16(segment + 0x48 + 10, 1);                 /* one function export */
    write_le32(segment + 0x48 + 12, base + 0x60);       /* export table */
    write_le32(segment + 0x60, 0xD632ACDBu);            /* module_start NID */
    write_le32(segment + 0x64, base + 4);               /* its address */
    write_bytes(path, image, sizeof(image));
}

static void write_valid_elf(const char *path, uint32_t base, uint32_t entry) {
    uint8_t image[0x100] = { 0 };
    memcpy(image, "\x7f" "ELF", 4);
    image[4] = 1; /* ELFCLASS32 */
    image[5] = 1; /* little endian */
    image[6] = 1; /* ELF version */
    write_le16(image + 16, 2); /* ET_EXEC */
    write_le16(image + 18, 8); /* EM_MIPS */
    write_le32(image + 20, 1);
    write_le32(image + 24, entry);
    write_le32(image + 28, 52);
    write_le32(image + 32, 0);
    write_le32(image + 36, 0);
    write_le16(image + 40, 52);
    write_le16(image + 42, 32);
    write_le16(image + 44, 1);
    uint8_t *ph = image + 52;
    write_le32(ph + 0, 1);       /* PT_LOAD */
    write_le32(ph + 4, 0x80);    /* source offset */
    write_le32(ph + 8, base);
    write_le32(ph + 12, base);
    write_le32(ph + 16, 16);     /* file-backed bytes */
    write_le32(ph + 20, 32);     /* 16 bytes of BSS */
    write_le32(ph + 24, 5);      /* R-X */
    write_le32(ph + 28, 4);
    for (size_t i = 0; i < 16; i++) image[0x80 + i] = (uint8_t)(0x80 + i);
    write_bytes(path, image, sizeof(image));
}

static void write_psp_container(const char *path) {
    uint8_t image[0x150] = { 0 };
    memcpy(image, "~PSP", 4);
    image[0x27] = 1;                 /* one PT_LOAD segment */
    write_le32(image + 0x38, 0);     /* no BSS */
    write_le32(image + 0x54, 0x1000); /* segment file size */
    write_bytes(path, image, sizeof(image));
}

static bool ends_with(const char *s, const char *suffix) {
    size_t ls = strlen(s);
    size_t lf = strlen(suffix);
    return ls >= lf && strcmp(s + (ls - lf), suffix) == 0;
}

static void make_game(NkGameEntry *game, const char *iso_path) {
    memset(game, 0, sizeof(*game));
    snprintf(game->disc_id, sizeof(game->disc_id), "TEST00001");
    snprintf(game->title_id, sizeof(game->title_id), "synthetic-allegrex-v1");
    snprintf(game->title_name, sizeof(game->title_name), "Launch Resolution Fixture");
    snprintf(game->iso_path, sizeof(game->iso_path), "%s", iso_path);
}

static void test_write_iso_both_endian32(uint8_t *out, uint32_t value) {
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
    out[4] = (uint8_t)(value >> 24);
    out[5] = (uint8_t)(value >> 16);
    out[6] = (uint8_t)(value >> 8);
    out[7] = (uint8_t)value;
}

static size_t test_write_iso_directory_record(uint8_t *out, const uint8_t *name,
                                              size_t name_size, uint32_t lba,
                                              uint32_t size, bool is_directory) {
    size_t record_size = 33u + name_size;
    if (record_size & 1u) record_size++;
    assert(record_size <= UINT8_MAX);
    memset(out, 0, record_size);
    out[0] = (uint8_t)record_size;
    test_write_iso_both_endian32(out + 2, lba);
    test_write_iso_both_endian32(out + 10, size);
    out[25] = is_directory ? 0x02u : 0u;
    out[28] = 1u; /* volume sequence number, little-endian */
    out[31] = 1u; /* volume sequence number, big-endian */
    out[32] = (uint8_t)name_size;
    memcpy(out + 33, name, name_size);
    return record_size;
}

static size_t test_write_iso_directory(uint8_t *out, uint32_t lba,
                                       uint32_t parent_lba,
                                       const uint8_t *child_name,
                                       size_t child_name_size,
                                       uint32_t child_lba,
                                       uint32_t child_size,
                                       bool child_is_directory) {
    static const uint8_t current_name = 0;
    static const uint8_t parent_name = 1;
    size_t used = 0;
    used += test_write_iso_directory_record(out + used, &current_name, 1u,
                                            lba, 2048u, true);
    used += test_write_iso_directory_record(out + used, &parent_name, 1u,
                                            parent_lba, 2048u, true);
    used += test_write_iso_directory_record(out + used, child_name,
                                            child_name_size, child_lba,
                                            child_size, child_is_directory);
    assert(used <= 2048u);
    return used;
}

static void test_write_build_identity_iso(const char *path,
                                          const uint8_t *executable,
                                          size_t executable_size) {
    enum { SECTOR_SIZE = 2048, PVD_LBA = 16, ROOT_LBA = 17,
           GAME_LBA = 18, SYSDIR_LBA = 19, EBOOT_LBA = 20,
           ISO_SECTORS = 21 };
    static const uint8_t game_name[] = "PSP_GAME";
    static const uint8_t sysdir_name[] = "SYSDIR";
    static const uint8_t eboot_name[] = "EBOOT.BIN;1";
    uint8_t image[ISO_SECTORS * SECTOR_SIZE] = { 0 };
    uint8_t *pvd = image + PVD_LBA * SECTOR_SIZE;
    assert(executable && executable_size > 0 && executable_size <= SECTOR_SIZE);
    pvd[0] = 1u;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1u;
    test_write_iso_both_endian32(pvd + 158, ROOT_LBA);
    pvd[181] = 0x02; /* the root record is a directory */
    test_write_iso_both_endian32(pvd + 166, SECTOR_SIZE);
    test_write_iso_directory(image + ROOT_LBA * SECTOR_SIZE,
                             ROOT_LBA, ROOT_LBA, game_name,
                             sizeof(game_name) - 1u, GAME_LBA,
                             SECTOR_SIZE, true);
    test_write_iso_directory(image + GAME_LBA * SECTOR_SIZE,
                             GAME_LBA, ROOT_LBA, sysdir_name,
                             sizeof(sysdir_name) - 1u, SYSDIR_LBA,
                             SECTOR_SIZE, true);
    test_write_iso_directory(image + SYSDIR_LBA * SECTOR_SIZE,
                             SYSDIR_LBA, GAME_LBA, eboot_name,
                             sizeof(eboot_name) - 1u, EBOOT_LBA,
                             (uint32_t)executable_size, false);
    memcpy(image + EBOOT_LBA * SECTOR_SIZE, executable, executable_size);
    write_bytes(path, image, sizeof(image));
}

static void test_sha256_hex(const uint8_t *bytes, size_t size, char out[65]) {
    static const char hex[] = "0123456789abcdef";
    NkSha256 ctx;
    uint8_t digest[32];
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, bytes, size);
    nk_sha256_finish(&ctx, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        out[i * 2u] = hex[digest[i] >> 4];
        out[i * 2u + 1u] = hex[digest[i] & 0x0fu];
    }
    out[64] = '\0';
}

/* Audit 2026-11-17 (F-4d727f52): with no root the readiness probe looks where
 * nk_launch_prepare_session looks, the per-user data directory. It used to
 * probe the current directory, so the player's readiness gate and the launch
 * could disagree about the same runtime. */
static void test_null_root_probes_user_data_dir(const char *base, char sep,
                                                const char *iso_path) {
    printf("[LAUNCH_TEST] NULL root: readiness and prepare share one root\n");
    fflush(stdout);
    const char *title_id = "pspdev-phase5-v1";
    NkTitleEntrySnapshot snapshot = {0};
    const NkTitleEntry *title = lookup_title_snapshot(title_id, &snapshot);
    assert(title != NULL && title->game_name != NULL);

    /* The current directory holds no runtime for this title, so a probe of "."
     * cannot satisfy the checks below. */
    assert(!nk_launch_runtime_available(".", title_id));

    char user_root[NK_MAX_PATH];
    char runtime_dir[NK_MAX_PATH * 2];
    char exe[NK_MAX_PATH * 3];
    char img[NK_MAX_PATH * 3];
    launch_join_path(user_root, sizeof(user_root), base, sep, "null_root_user_data");
    snprintf(runtime_dir, sizeof(runtime_dir), "%s%cbuild%c%s", user_root, sep, sep,
             title->game_name);
    assert(nk_platform_mkdir_p(runtime_dir));
    snprintf(exe, sizeof(exe), "%s%c%s", runtime_dir, sep, title->game_name);
    snprintf(img, sizeof(img), "%s%c%s_image.bin", runtime_dir, sep, title->game_name);
    write_file(exe, "binary");
    write_file(img, "image");
    make_catalog_data_root(user_root, title_id);

    assert(nk_platform_set_app_data_dir_override(user_root));
    assert(nk_launch_runtime_available(user_root, title_id));
    assert(nk_launch_runtime_available(NULL, title_id));
    assert(nk_launch_runtime_available("", title_id));

    NkGameEntry game;
    NkLaunchSession session;
    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005");
    snprintf(game.title_id, sizeof(game.title_id), "%s", title_id);
    memset(game.disc_stamp, 'b', 64);
    memset(game.content_sha1, 'c', 40);
    memset(game.content_crc32, 'd', 8);
    assert(nk_launch_prepare_session(&session, &game, NULL) == NK_OK);
    assert(strlen(session.disc_digest) == 112 && session.disc_digest[0] == 'b' &&
           session.disc_digest[64] == 'c' && session.disc_digest[104] == 'd');
    assert(strstr(session.executable_path, "null_root_user_data") != NULL);

    /* Without the runtime both say no. */
    remove(exe);
    assert(!nk_launch_runtime_available(NULL, title_id));
    assert(nk_launch_prepare_session(&session, &game, NULL) != NK_OK);
    assert(nk_platform_set_app_data_dir_override(NULL));
    remove(img);
    nk_title_catalog_snapshot_release(&snapshot);
}

static void test_build_identity_run_entry(const char *base, char sep) {
    static const char title_id[] = "build-identity-entry-v1";
    static const char game_name[] = "build-identity-entry";
    static const char disc_id[] = "TEST00077";
    static const uint32_t executable_entry = 0x08802000u;
    static const uint32_t fallback_entry = 0x08803000u;
    static const uint8_t listed_executable[] = "synthetic-listed-executable";
    static const uint8_t unlisted_executable[] = "synthetic-unlisted-executable";
    static const uint8_t experimental_executable[] = "synthetic-experimental-executable";
    static const uint8_t known_bad_executable[] = "synthetic-known-bad-executable";
    char manifest_path[1000];
    char listed_iso[1000];
    char unlisted_iso[1000];
    char experimental_iso[1000];
    char known_bad_iso[1000];
    char experimental_digest[65];
    char known_bad_digest[65];
    char runtime_dir[1100];
    char runtime_path[1200];
    char image_path[1200];
    char build_root[1000];
    char data_path[1100];
    char memory_stick_path[1100];
    char digest[65];
    char manifest_json[4096];
    char error[512] = "";
    NkTitleEntrySnapshot snapshot = { 0 };
    NkBuildIdentity identity;
    NkGameEntry game;
    NkLaunchSession session;
    int written;

    printf("[LAUNCH_TEST] Build identity selects the executable entry only for an unlisted build\n");
    snprintf(manifest_path, sizeof(manifest_path), "%s%cbuild-identity-entry.json", base, sep);
    snprintf(listed_iso, sizeof(listed_iso), "%s%cbuild-identity-listed.iso", base, sep);
    snprintf(unlisted_iso, sizeof(unlisted_iso), "%s%cbuild-identity-unlisted.iso", base, sep);
    snprintf(experimental_iso, sizeof(experimental_iso), "%s%cbuild-identity-experimental.iso",
             base, sep);
    snprintf(known_bad_iso, sizeof(known_bad_iso), "%s%cbuild-identity-known-bad.iso", base, sep);
    snprintf(build_root, sizeof(build_root), "%s%cbuild", base, sep);
    snprintf(runtime_dir, sizeof(runtime_dir), "%s%c%s", build_root, sep, game_name);
    snprintf(runtime_path, sizeof(runtime_path), "%s%c%s", runtime_dir, sep, game_name);
    snprintf(image_path, sizeof(image_path), "%s%c%s_image.bin", runtime_dir, sep, game_name);
    snprintf(data_path, sizeof(data_path), "%s%cbuild-identity-data", base, sep);
    snprintf(memory_stick_path, sizeof(memory_stick_path), "%s%cbuild-identity-ms", base, sep);
    assert(strlen(listed_iso) < NK_MAX_PATH && strlen(unlisted_iso) < NK_MAX_PATH);

    test_write_build_identity_iso(listed_iso, listed_executable, sizeof(listed_executable));
    test_write_build_identity_iso(unlisted_iso, unlisted_executable, sizeof(unlisted_executable));
    test_write_build_identity_iso(experimental_iso, experimental_executable,
                                  sizeof(experimental_executable));
    test_write_build_identity_iso(known_bad_iso, known_bad_executable,
                                  sizeof(known_bad_executable));
    test_sha256_hex(listed_executable, sizeof(listed_executable), digest);
    test_sha256_hex(experimental_executable, sizeof(experimental_executable),
                    experimental_digest);
    test_sha256_hex(known_bad_executable, sizeof(known_bad_executable), known_bad_digest);
    written = snprintf(manifest_json, sizeof(manifest_json),
        "{\"schema_version\":1,\"id\":\"%s\",\"game_name\":\"%s\","
        "\"display_name\":\"Build Identity Entry Fixture\",\"kind\":\"retail\","
        "\"disc\":{\"id\":\"%s\",\"region\":\"NA\","
        "\"revision_policy\":\"exact-disc-id\",\"builds\":["
        "{\"executable_sha256\":\"%s\",\"status\":\"supported\","
        "\"label\":\"Recorded fixture build\"},"
        "{\"executable_sha256\":\"%s\",\"status\":\"experimental\","
        "\"label\":\"Experimental fixture build\"},"
        "{\"executable_sha256\":\"%s\",\"status\":\"known-bad\","
        "\"label\":\"Patched fixture build\","
        "\"reason\":\"This fixture copy was patched after release.\"}]},"
        "\"executable\":{\"base\":142606336,\"entry\":%u,"
        "\"bss_metadata_source\":\"none\",\"extra_executable_spans\":[]},"
        "\"modules\":[],\"filesystem\":{\"data_root\":\"build-identity-data\","
        "\"memory_stick_root\":\"build-identity-ms\","
        "\"device_prefixes\":[\"host0:\"]},\"hle_profile\":\"standard\","
        "\"feature_requirements\":[\"allegrex\"],\"verification_profile\":\"smoke\","
        "\"runtime_bindings\":{\"schema_version\":1,\"fallback_entry\":%u}}",
        title_id, game_name, disc_id, digest, experimental_digest, known_bad_digest,
        executable_entry, fallback_entry);
    assert(written > 0 && (size_t)written < sizeof(manifest_json));
    write_file(manifest_path, manifest_json);
    if (!nk_title_manifest_load_overlay_ext(manifest_path, false, error, sizeof(error))) {
        printf("[LAUNCH_TEST] build-identity manifest rejected: %s\n", error);
        assert(!"build-identity fixture manifest must validate");
    }

    assert(nk_platform_mkdir_p(runtime_dir));
    write_file(runtime_path, "runtime");
    write_file(image_path, "image");
    make_catalog_data_root(base, title_id);
    assert(nk_title_catalog_find_by_id(title_id, &snapshot));
    assert(snapshot.entry.executable_entry == executable_entry);
    assert(snapshot.entry.run_entry == fallback_entry);
    nk_title_catalog_snapshot_release(&snapshot);

    assert(nk_title_manifest_identify_build(disc_id, listed_iso, "EBOOT.BIN", &identity));
    assert(identity.status == NK_BUILD_SUPPORTED);
    make_game(&game, listed_iso);
    snprintf(game.disc_id, sizeof(game.disc_id), "%s", disc_id);
    snprintf(game.title_id, sizeof(game.title_id), "%s", title_id);
    snprintf(game.selected_executable, sizeof(game.selected_executable), "EBOOT.BIN");
    assert(nk_launch_prepare_session(&session, &game, base) == NK_OK);
    assert(session.entry_point == fallback_entry);

    assert(nk_title_manifest_identify_build(disc_id, unlisted_iso, "EBOOT.BIN", &identity));
    assert(identity.status == NK_BUILD_UNLISTED);
    make_game(&game, unlisted_iso);
    snprintf(game.disc_id, sizeof(game.disc_id), "%s", disc_id);
    snprintf(game.title_id, sizeof(game.title_id), "%s", title_id);
    snprintf(game.selected_executable, sizeof(game.selected_executable), "EBOOT.BIN");
    assert(nk_launch_prepare_session(&session, &game, base) == NK_OK);
    assert(session.entry_point == executable_entry);

    /* An experimental build is a recorded build: it launches with the recorded run entry. */
    assert(nk_title_manifest_identify_build(disc_id, experimental_iso, "EBOOT.BIN", &identity));
    assert(identity.status == NK_BUILD_EXPERIMENTAL);
    make_game(&game, experimental_iso);
    snprintf(game.disc_id, sizeof(game.disc_id), "%s", disc_id);
    snprintf(game.title_id, sizeof(game.title_id), "%s", title_id);
    snprintf(game.selected_executable, sizeof(game.selected_executable), "EBOOT.BIN");
    assert(nk_launch_prepare_session(&session, &game, base) == NK_OK);
    assert(session.entry_point == fallback_entry);

    /* Audit 2026-11-17 (F-a35da00a): a known-bad build is refused by the launch core itself,
     * with its recorded reason, as the card preflight and the Python staging refuse it. A
     * direct launch, or one prepared after the disc changed since its card was checked, used
     * to start it with the runtime bindings recorded for the supported executable. */
    assert(nk_title_manifest_identify_build(disc_id, known_bad_iso, "EBOOT.BIN", &identity));
    assert(identity.status == NK_BUILD_KNOWN_BAD);
    make_game(&game, known_bad_iso);
    snprintf(game.disc_id, sizeof(game.disc_id), "%s", disc_id);
    snprintf(game.title_id, sizeof(game.title_id), "%s", title_id);
    snprintf(game.selected_executable, sizeof(game.selected_executable), "EBOOT.BIN");
    assert(nk_launch_prepare_session(&session, &game, base) == NK_ERROR_UNSUPPORTED_TITLE);
    assert(strstr(session.last_error, "BUILD_KNOWN_BAD") != NULL);
    assert(strstr(session.last_error, "Patched fixture build") != NULL);
    assert(strstr(session.last_error, "patched after release") != NULL);
    assert(session.entry_point == 0u);

    /* An executable the image does not hold is not reported as another build:
       the card names the read failure, and the recorded bindings stay off. */
    {
        char described[512];
        assert(nk_title_manifest_identify_build(disc_id, listed_iso, "BOOT.BIN", &identity));
        assert(identity.status == NK_BUILD_UNLISTED && identity.sha256[0] == '\0');
        nk_title_manifest_describe_build(&identity, described, sizeof(described));
        assert(strstr(described, "PSP_GAME/SYSDIR/BOOT.BIN could not be found or read") != NULL);
        assert(strstr(described, "not a build Nakagawa has recorded") == NULL);
        assert(strstr(described, "Supported build: Recorded fixture build") != NULL);
    }

    nk_title_catalog_clear_overlay();
    remove(manifest_path);
    remove(listed_iso);
    remove(unlisted_iso);
    remove(experimental_iso);
    remove(known_bad_iso);
    remove(runtime_path);
    remove(image_path);
    test_rmdir(data_path);
    test_rmdir(memory_stick_path);
    test_rmdir(runtime_dir);
    test_rmdir(build_root);
}

#if defined(_WIN32) || defined(_WIN64)
static void test_windows_data_directory_candidate_order(void) {
    char base[128] = "untouched";
    assert(nk_platform_resolve_windows_data_base(
        "C:\\Known Local", "C:\\Local Env", "C:\\Roaming Env",
        base, sizeof(base)));
    assert(strcmp(base, "C:\\Local Env") == 0);

    assert(nk_platform_resolve_windows_data_base(
        "C:\\Known Local", "", "C:\\Roaming Env", base, sizeof(base)));
    assert(strcmp(base, "C:\\Known Local") == 0);

    assert(nk_platform_resolve_windows_data_base(
        NULL, "", "C:\\Roaming Env", base, sizeof(base)));
    assert(strcmp(base, "C:\\Roaming Env") == 0);

    strcpy(base, "untouched");
    assert(!nk_platform_resolve_windows_data_base(
        NULL, "", NULL, base, sizeof(base)));
    assert(strcmp(base, "untouched") == 0);

    bool local_was_set = false;
    bool roaming_was_set = false;
    bool userprofile_was_set = false;
    char *saved_local = capture_environment_value("LOCALAPPDATA", &local_was_set);
    char *saved_roaming = capture_environment_value("APPDATA", &roaming_was_set);
    char *saved_userprofile = capture_environment_value(
        "USERPROFILE", &userprofile_was_set);
    set_environment_value("LOCALAPPDATA", "");
    set_environment_value("APPDATA", "");
    set_environment_value("USERPROFILE", "C:\\Legacy Root Fixture");
    char legacy_root[128];
    assert(nk_platform_get_legacy_app_data_dir(
        legacy_root, sizeof(legacy_root)));
    assert(strcmp(legacy_root,
                  "C:\\Legacy Root Fixture\\Nakagawa\\data") == 0);
    restore_environment_value("USERPROFILE", saved_userprofile,
                              userprofile_was_set);
    restore_environment_value("LOCALAPPDATA", saved_local, local_was_set);
    restore_environment_value("APPDATA", saved_roaming, roaming_was_set);
    free(saved_local);
    free(saved_roaming);
    free(saved_userprofile);
}
#endif

#if defined(__ANDROID__)
/* Android has no HOME or XDG folders: every per-user folder is under the app's private files
 * folder, which the activities pass as NK_ANDROID_DATA_DIR (nk_platform_posix.c). HOME and
 * XDG_DATA_HOME are ignored, and without NK_ANDROID_DATA_DIR there is no data folder at all
 * rather than a guessed one. */
static void test_posix_data_directory_rule(void) {
    bool android_was_set = false;
    bool home_was_set = false;
    bool xdg_was_set = false;
    char *saved_android = capture_environment_value("NK_ANDROID_DATA_DIR", &android_was_set);
    char *saved_home = capture_environment_value("HOME", &home_was_set);
    char *saved_xdg = capture_environment_value("XDG_DATA_HOME", &xdg_was_set);
    set_environment_value("HOME", "/synthetic/profile");
    set_environment_value("XDG_DATA_HOME", "/synthetic/xdg");
    set_environment_value("NK_ANDROID_DATA_DIR", "/synthetic/files/Nakagawa");

    char data_root[256];
    assert(nk_platform_resolve_app_data_dir(data_root, sizeof(data_root)));
    assert(strcmp(data_root, "/synthetic/files/Nakagawa") == 0);
    assert(nk_platform_resolve_path(NK_PATH_CONFIG, data_root, sizeof(data_root)));
    assert(strcmp(data_root, "/synthetic/files/Nakagawa/config") == 0);
    assert(nk_platform_resolve_path(NK_PATH_SAVES, data_root, sizeof(data_root)));
    assert(strcmp(data_root, "/synthetic/files/Nakagawa/saves") == 0);
    set_environment_value("NK_ANDROID_DATA_DIR", "");
    assert(!nk_platform_resolve_app_data_dir(data_root, sizeof(data_root)));

    restore_environment_value("NK_ANDROID_DATA_DIR", saved_android, android_was_set);
    restore_environment_value("HOME", saved_home, home_was_set);
    restore_environment_value("XDG_DATA_HOME", saved_xdg, xdg_was_set);
    free(saved_android);
    free(saved_home);
    free(saved_xdg);
}
#elif defined(__APPLE__)
static void test_posix_data_directory_rule(void) {
    bool home_was_set = false;
    char *saved_home = capture_environment_value("HOME", &home_was_set);
    set_environment_value("HOME", "/synthetic/profile");

    char data_root[256];
    assert(nk_platform_resolve_app_data_dir(data_root, sizeof(data_root)));
    assert(strcmp(data_root,
                  "/synthetic/profile/Library/Application Support/" NK_APP_DATA_FOLDER "/data") == 0);

    restore_environment_value("HOME", saved_home, home_was_set);
    free(saved_home);
}
#elif !defined(_WIN32) && !defined(_WIN64)
static void test_posix_data_directory_rule(void) {
    bool home_was_set = false;
    bool xdg_was_set = false;
    char *saved_home = capture_environment_value("HOME", &home_was_set);
    char *saved_xdg = capture_environment_value("XDG_DATA_HOME", &xdg_was_set);
    set_environment_value("HOME", "/synthetic/profile");
    set_environment_value("XDG_DATA_HOME", "/synthetic/xdg");

    char data_root[256];
    assert(nk_platform_resolve_app_data_dir(data_root, sizeof(data_root)));
    assert(strcmp(data_root, "/synthetic/xdg/" NK_APP_DATA_FOLDER "/data") == 0);
    set_environment_value("XDG_DATA_HOME", "");
    assert(nk_platform_resolve_app_data_dir(data_root, sizeof(data_root)));
    assert(strcmp(data_root,
                  "/synthetic/profile/.local/share/" NK_APP_DATA_FOLDER "/data") == 0);

    restore_environment_value("HOME", saved_home, home_was_set);
    restore_environment_value("XDG_DATA_HOME", saved_xdg, xdg_was_set);
    free(saved_home);
    free(saved_xdg);
}
#endif

/* A per-user profile directory may hold non-ASCII characters (an accented
 * given name, a Japanese user name). Every user-data and install path the
 * product builds therefore carries UTF-8, and on Windows the narrow CRT
 * re-reads those bytes in the active ANSI code page, so a name it cannot
 * represent resolves to a different directory or no directory at all. This
 * subtest drives the three user-data surfaces named by #324 through one such
 * root:
 *
 *   - nk_launch's writability probe (which decides where saves are routed),
 *   - the shared UTF-8 fopen/remove/rename primitives every consumer uses,
 *   - the font cache open under <user_data>/fonts/v2.
 *
 * The fixture names mix Latin-1-supplement and CJK characters: an ANSI code
 * page that can represent neither loses the name, and one that can represent
 * only the first part still misroutes the rest, so neither host can satisfy
 * the path through a narrow call.
 *
 * The names are spelled as explicit UTF-8 byte escapes, split into adjacent
 * literals so no hex escape swallows a following hex digit, so the byte string
 * is exact whatever source charset a compiler assumes (MSVC without /utf-8
 * would re-encode raw literals in the active code page). The bytes are
 * U+00FC, U+00EF, U+00E9 (Latin-1 supplement) and U+65E5 U+672C (CJK). The
 * comment itself stays ASCII for the same reason. */
#define NK_NONASCII_ROOT "nk_" "\xC3\xBC" "n" "\xC3\xAF" "code_" "\xE6\x97\xA5\xE6\x9C\xAC"
#define NK_NONASCII_LEAF "caf" "\xC3\xA9" "_" "\xC3\xBC" "n" "\xC3\xAF" "code_" "\xE6\x97\xA5\xE6\x9C\xAC" ".bin"

/* The narrow _rmdir/rmdir would fail on the same non-ASCII name the fixture
 * exercises, so cleanup converts the name the same way the product does. */
static void remove_dir_utf8(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[32768];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                            (int)(sizeof(wide) / sizeof(wide[0]))) > 0) {
        RemoveDirectoryW(wide);
    }
#else
    rmdir(path);
#endif
}

static void write_file_utf8(const char *path, const char *data) {
    FILE *f = nk_fopen_utf8(path, "wb");
    assert(f != NULL);
    if (data && *data) {
        assert(fwrite(data, 1, strlen(data), f) == strlen(data));
    }
    assert(fclose(f) == 0);
}


/* #4012: the project font folder a launch names as SR_FONTDIR (step 5 of
 * nk_launch_prepare_session) and the player's font status reads. A package launch's asset root
 * is the per-user data folder, which holds no font folder on Android; the APK's project fonts
 * are unpacked to the app's bundled-files folder instead, <files>/font. The asset root's own
 * folder stays first, and a root without one is never named. */
static void test_project_font_root(const char *base, char sep) {
    printf("[LAUNCH_TEST] Subtest: project font root (asset root, then the bundled files)\n");
    char asset[700];
    char bundled[700];
    char asset_font[760];
    char bundled_font[760];
    char out[700];
    snprintf(asset, sizeof(asset), "%s%cfont_root_asset", base, sep);
    snprintf(bundled, sizeof(bundled), "%s%cfont_root_bundled", base, sep);
    snprintf(asset_font, sizeof(asset_font), "%s%c%s", asset, sep, NK_FONT_PROJECT_SUBDIR);
    snprintf(bundled_font, sizeof(bundled_font), "%s%c%s", bundled, sep, NK_FONT_PROJECT_SUBDIR);
    assert(nk_platform_mkdir_p(asset));
    assert(nk_platform_mkdir_p(bundled));

    /* Neither root holds a font folder: nothing is named. */
    strcpy(out, "stale");
    assert(!nk_launch_project_font_root(asset, bundled, out, sizeof(out)));
    assert(out[0] == '\0');

    /* Android: only the bundled files hold the fonts (the per-user data folder has none). */
    assert(nk_platform_mkdir_p(bundled_font));
    assert(nk_launch_project_font_root(asset, bundled, out, sizeof(out)));
    assert(strcmp(out, bundled) == 0);
    /* No bundled-files folder (the desktop): nothing beyond the asset root is read. */
    assert(!nk_launch_project_font_root(asset, NULL, out, sizeof(out)));
    assert(!nk_launch_project_font_root(asset, "", out, sizeof(out)));
    assert(nk_launch_project_font_root(NULL, bundled, out, sizeof(out)));
    assert(strcmp(out, bundled) == 0);

    /* The asset root's own font folder comes first. */
    assert(nk_platform_mkdir_p(asset_font));
    assert(nk_launch_project_font_root(asset, bundled, out, sizeof(out)));
    assert(strcmp(out, asset) == 0);
    /* A root that does not fit is not cut short into another folder's name. */
    assert(!nk_launch_project_font_root(asset, bundled, out, 4));
    assert(out[0] == '\0');

    /* A font *file* is not a font folder. */
    remove_dir_utf8(asset_font);
    write_file_utf8(asset_font, "not a folder");
    assert(nk_launch_project_font_root(asset, bundled, out, sizeof(out)));
    assert(strcmp(out, bundled) == 0);
    assert(nk_remove_utf8(asset_font) == 0);

#if !defined(__ANDROID__)
    /* The desktop has no bundled-files folder, whatever the environment says. */
    {
        bool was_set = false;
        char *saved = capture_environment_value("NK_ANDROID_APP_DIR", &was_set);
        set_environment_value("NK_ANDROID_APP_DIR", bundled);
        assert(!nk_platform_get_bundled_files_dir(out, sizeof(out)));
        assert(out[0] == '\0');
        restore_environment_value("NK_ANDROID_APP_DIR", saved, was_set);
        free(saved);
    }
#else
    /* Android: the activity's NK_ANDROID_APP_DIR, where the APK's "app" tree is unpacked. */
    {
        bool was_set = false;
        char *saved = capture_environment_value("NK_ANDROID_APP_DIR", &was_set);
        set_environment_value("NK_ANDROID_APP_DIR", bundled);
        assert(nk_platform_get_bundled_files_dir(out, sizeof(out)));
        assert(strcmp(out, bundled) == 0);
        set_environment_value("NK_ANDROID_APP_DIR", "");
        assert(!nk_platform_get_bundled_files_dir(out, sizeof(out)));
        restore_environment_value("NK_ANDROID_APP_DIR", saved, was_set);
        free(saved);
    }
#endif

    remove_dir_utf8(bundled_font);
    remove_dir_utf8(bundled);
    remove_dir_utf8(asset);
}

/* ---- The game's output, bounded (#3750) ----
 *
 * The probe child (--image) writes N bytes of a known pattern to its stdout when
 * NK_LAUNCH_TEST_OUTPUT_BYTES is set: 64-byte lines, or, with NK_LAUNCH_TEST_OUTPUT_NO_NEWLINE,
 * one line with no end. With NK_LAUNCH_TEST_OUTPUT_EVENTS_AT it writes
 * NK_LAUNCH_TEST_OUTPUT_EVENTS BOOT_EVENT lines (the last of them a named stop) to its stderr
 * once that many pattern bytes are out, as a runtime writes its events. The launcher's real
 * relay reads all of it through the pipe the start made. Nothing here is stored but the run
 * file the relay keeps. */

#define RELAY_TEST_LINE 64u
#define RELAY_TEST_STOP_LINE \
    "BOOT_EVENT phase=stop reason=semantic-boundary boundary=probe-flood-stop issue=3750"

static unsigned char relay_test_pattern_byte(uint64_t at, bool no_newline) {
    if (no_newline) return 'x';
    if (at % RELAY_TEST_LINE == RELAY_TEST_LINE - 1u) return '\n';
    return (unsigned char)('a' + (unsigned)((at / RELAY_TEST_LINE + at % RELAY_TEST_LINE) % 26u));
}

static void relay_test_pattern(uint64_t at, unsigned char *out, size_t length, bool no_newline) {
    for (size_t i = 0u; i < length; i++) out[i] = relay_test_pattern_byte(at + i, no_newline);
}

/* The cut hand-off's edge (NK_LAUNCH_TEST_OUTPUT_EDGE): the pattern, with numbered BOOT_EVENT
 * lines on both sides of RELAY_EDGE_AT, where the kept tail starts. The run is cut on the read
 * that would take the file past NK_LAUNCH_RUN_LOG_MAX_BYTES, which starts less than
 * NK_LAUNCH_OUTPUT_READ_BYTES below it, so the tail's first candidate byte lies in
 * (RELAY_EDGE_AT - NK_LAUNCH_OUTPUT_READ_BYTES, RELAY_EDGE_AT]. One line of that length ends
 * at RELAY_EDGE_AT, so no line starts in that range, its end is within the line search of
 * every candidate, and the tail starts at RELAY_EDGE_AT however the pipe's reads fell:
 *
 *   events 1..RELAY_EDGE_BELOW   the long line   events RELAY_EDGE_BELOW+1.. (the tail's first)
 *                                                 ^ RELAY_EDGE_AT
 *
 * The tail holds more events than NK_LAUNCH_RUN_LOG_GAP_EVENTS itself. They stay in the tail
 * only, and the cut still keeps the last NK_LAUNCH_RUN_LOG_GAP_EVENTS of those below the edge
 * after its marker and counts the rest as left out. */
#define RELAY_EDGE_AT ((uint64_t)NK_LAUNCH_RUN_LOG_MAX_BYTES - NK_LAUNCH_RUN_LOG_TAIL_BYTES)
#define RELAY_EDGE_LONG ((uint64_t)NK_LAUNCH_OUTPUT_READ_BYTES)
#define RELAY_EDGE_BELOW 70u
#define RELAY_EDGE_ABOVE 66u
#define RELAY_EDGE_EVENTS_AT (RELAY_EDGE_AT - RELAY_EDGE_LONG - RELAY_EDGE_BELOW * RELAY_TEST_LINE)
#define RELAY_EDGE_END (RELAY_EDGE_AT + RELAY_EDGE_ABOVE * RELAY_TEST_LINE)
/* One cut only: the file reaches the bound again only some MiB later. */
#define RELAY_EDGE_BYTES ((uint64_t)NK_LAUNCH_RUN_LOG_MAX_BYTES + 1024u * 1024u)
#define RELAY_EDGE_PREFIX "BOOT_EVENT phase=probe-edge n="
typedef char relay_edge_layout_holds[
    (NK_LAUNCH_OUTPUT_READ_BYTES <= NK_LAUNCH_RUN_LOG_LINE_SEARCH_BYTES &&
     RELAY_EDGE_ABOVE > NK_LAUNCH_RUN_LOG_GAP_EVENTS &&
     RELAY_EDGE_BELOW > NK_LAUNCH_RUN_LOG_GAP_EVENTS &&
     RELAY_EDGE_EVENTS_AT > NK_LAUNCH_RUN_LOG_HEAD_BYTES &&
     RELAY_EDGE_EVENTS_AT % RELAY_TEST_LINE == 0u) ? 1 : -1];

/* Event n of the edge run, one pattern line long. */
static void relay_edge_line(unsigned n, unsigned char out[RELAY_TEST_LINE]) {
    char text[RELAY_TEST_LINE];
    int length = snprintf(text, sizeof(text), RELAY_EDGE_PREFIX "%u ", n);
    assert(length > 0 && (size_t)length < RELAY_TEST_LINE);
    memset(out, '.', RELAY_TEST_LINE - 1u);
    memcpy(out, text, (size_t)length);
    out[RELAY_TEST_LINE - 1u] = '\n';
}

static void relay_edge_fill(uint64_t at, unsigned char *out, size_t length) {
    unsigned char line[RELAY_TEST_LINE];
    for (size_t i = 0u; i < length; i++, at++) {
        bool below = at >= RELAY_EDGE_EVENTS_AT && at < RELAY_EDGE_AT - RELAY_EDGE_LONG;
        if (below || (at >= RELAY_EDGE_AT && at < RELAY_EDGE_END)) {
            uint64_t index = below ? (at - RELAY_EDGE_EVENTS_AT) / RELAY_TEST_LINE
                                   : RELAY_EDGE_BELOW + (at - RELAY_EDGE_AT) / RELAY_TEST_LINE;
            relay_edge_line((unsigned)index + 1u, line);
            out[i] = line[at % RELAY_TEST_LINE];
        } else if (at >= RELAY_EDGE_AT - RELAY_EDGE_LONG && at < RELAY_EDGE_AT) {
            out[i] = at == RELAY_EDGE_AT - 1u ? '\n' : 'y';
        } else {
            out[i] = relay_test_pattern_byte(at, false);
        }
    }
}

/* The probe's part when the launcher stops reading first (NK_LAUNCH_TEST_OUTPUT_UNTIL_CLOSED):
   it writes until a write fails, which only the launcher closing the pipe ends, writes that
   write's errno to result_path, and ends normally. */
static bool relay_test_write_until_closed(const char *result_path) {
    static const char line[] = "probe output while the launcher reads it\n";
    int error = 0;
    for (;;) {
#if defined(_WIN32) || defined(_WIN64)
        int wrote = _write(1, line, (unsigned)(sizeof(line) - 1u));
#else
        ssize_t wrote = write(STDOUT_FILENO, line, sizeof(line) - 1u);
#endif
        if (wrote > 0) continue;
        if (wrote < 0 && errno == EINTR) continue;
        error = wrote < 0 ? errno : 0;
        break;
    }
    FILE *file = fopen(result_path, "wb");
    if (!file) return false;
    bool ok = fprintf(file, "%d", error) > 0;
    if (fclose(file) != 0) ok = false;
    return ok;
}

static uint64_t relay_test_env_u64(const char *name) {
    const char *value = getenv(name);
    return value && *value ? (uint64_t)strtoull(value, NULL, 10) : 0u;
}

/* The probe's part: the pattern, and the events at their place. Returns false on a failed
   write. */
/* A boot event as the runtime writes it (nk_shared_boot_event_vwrite, which gui.c and driver.c
   call): to stderr, and only there when the launcher relays the output. */
static void relay_test_runtime_event(const char *format, ...) {
    va_list args;
    va_start(args, format);
    nk_shared_boot_event_vwrite(stderr, 0u, format, args);
    va_end(args);
}

/* A process the probe leaves behind, holding its output open (NK_LAUNCH_TEST_OUTPUT_HOLDER
   names the file that gets its process ID): it sleeps, then ends. False when it could not be
   started. */
static bool relay_test_leave_holder(const char *pid_path) {
    FILE *pid_file = fopen(pid_path, "wb");
    if (!pid_file) return false;
    bool ok;
#if defined(_WIN32) || defined(_WIN64)
    /* Started with the probe's own standard handles, which are the output pipe's write end,
       as a program a game starts inherits them. Its mode comes on its command line, so it does
       not depend on how the C runtime passes environment changes on. */
    wchar_t self[NK_MAX_PATH];
    wchar_t command[NK_MAX_PATH + 32];
    DWORD length = GetModuleFileNameW(NULL, self, NK_MAX_PATH);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    STARTUPINFOW startup;
    PROCESS_INFORMATION started;
    memset(&startup, 0, sizeof(startup));
    memset(&started, 0, sizeof(started));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = out;
    startup.hStdError = err;
    ok = length > 0u && length < NK_MAX_PATH &&
         SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
         SetHandleInformation(err, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
         _snwprintf(command, NK_MAX_PATH + 32, L"\"%ls\" --output-holder", self) > 0 &&
         CreateProcessW(self, command, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &startup,
                        &started);
    if (ok) {
        ok = fprintf(pid_file, "%lu", (unsigned long)started.dwProcessId) > 0;
        CloseHandle(started.hThread);
        CloseHandle(started.hProcess);
    }
#else
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    if (child == 0) {
        /* Holds the inherited stdout and stderr, which are the pipe's write end. */
        sleep(30);
        _exit(0);
    }
    ok = child > 0 && fprintf(pid_file, "%ld", (long)child) > 0;
#endif
    if (fclose(pid_file) != 0) ok = false;
    return ok;
}

/* #4253: race each event against a burst of newline-free stdout. */
static void relay_test_flood(void *arg) {
    atomic_uint *round = arg;
    char block[256];
    memset(block, 'x', sizeof(block));
    for (unsigned n = 1; n <= NK_LAUNCH_RUN_LOG_GAP_EVENTS; n++) {
        while (atomic_load(round) != 2 * n - 1) {}
        for (int i = 0; i < 32; i++) {
            assert(fwrite(block, 1, sizeof(block), stdout) == sizeof(block));
            assert(fflush(stdout) == 0);
        }
        atomic_store(round, 2 * n);
    }
}

static void relay_test_race(void) {
    NkThread *thread;
    atomic_uint round = 0;
    assert(nk_platform_thread_start(&thread, relay_test_flood, &round));
    for (unsigned n = 1; n <= NK_LAUNCH_RUN_LOG_GAP_EVENTS; n++) {
        char id[16];
        snprintf(id, sizeof(id), "%u", n);
        atomic_store(&round, 2 * n - 1);
        if (n % 2) nk_shared_timing_run_observed(true, "TEST", "1", "a", id, "c", "d");
        else nk_shared_relayed_stop("race", n);
        while (atomic_load(&round) != 2 * n) {}
    }
    nk_platform_thread_join(thread);
}

static bool relay_test_write_output(void) {
    /* What the runtime's main does first (driver.c). */
    nk_shared_output_relay_prepare();
    const char *holder = getenv("NK_LAUNCH_TEST_OUTPUT_HOLDER");
    if (holder && *holder && !relay_test_leave_holder(holder)) return false;
    const char *until_closed = getenv("NK_LAUNCH_TEST_OUTPUT_UNTIL_CLOSED");
    if (until_closed && *until_closed) return relay_test_write_until_closed(until_closed);
    const char *bytes_text = getenv("NK_LAUNCH_TEST_OUTPUT_BYTES");
    if (!bytes_text || !*bytes_text) return true;
#if defined(_WIN32) || defined(_WIN64)
    /* Byte for byte as the test counts them: the CRT would write "\r\n" for each "\n". */
    (void)_setmode(_fileno(stdout), _O_BINARY);
    (void)_setmode(_fileno(stderr), _O_BINARY);
#endif
    uint64_t total = relay_test_env_u64("NK_LAUNCH_TEST_OUTPUT_BYTES");
    bool no_newline = getenv("NK_LAUNCH_TEST_OUTPUT_NO_NEWLINE") != NULL;
    bool edge = getenv("NK_LAUNCH_TEST_OUTPUT_EDGE") != NULL;
    bool events = getenv("NK_LAUNCH_TEST_OUTPUT_EVENTS_AT") != NULL;
    uint64_t events_at = relay_test_env_u64("NK_LAUNCH_TEST_OUTPUT_EVENTS_AT");
    uint64_t event_count = relay_test_env_u64("NK_LAUNCH_TEST_OUTPUT_EVENTS");
    static unsigned char block[65536];
    for (uint64_t at = 0u; at < total || (events && at == events_at);) {
        if (events && at == events_at) {
            if (fflush(stdout) != 0) return false;
            if (getenv("NK_LAUNCH_TEST_OUTPUT_RACE")) relay_test_race();
            /* Through the runtime's writer, as a game's events reach the launcher. */
            for (uint64_t n = 1u; n <= event_count; n++) {
                if (n == event_count) {
                    relay_test_runtime_event("%s", RELAY_TEST_STOP_LINE);
                } else {
                    relay_test_runtime_event("BOOT_EVENT phase=probe-flood n=%llu",
                                             (unsigned long long)n);
                }
            }
            /* What the pause menu's Mark a problem writes, among the output that is cut later. */
            const char *mark = getenv("NK_LAUNCH_TEST_OUTPUT_MARK");
            if (mark && *mark) fprintf(stderr, "%s\n", mark);
            if (ferror(stderr)) return false;
            events = false;
            continue;
        }
        uint64_t end = total;
        if (events && events_at > at && events_at < end) end = events_at;
        size_t piece = end - at > sizeof(block) ? sizeof(block) : (size_t)(end - at);
        if (edge)
            relay_edge_fill(at, block, piece);
        else
            relay_test_pattern(at, block, piece, no_newline);
        if (fwrite(block, 1u, piece, stdout) != piece) return false;
        at += piece;
    }
    return fflush(stdout) == 0;
}

typedef struct {
    unsigned lines;
    unsigned race_events;
    unsigned probe_events;
    unsigned edge_events;
    bool stop_seen;
} RelayTestLines;

static void relay_test_take_line(void *context, const char *line, size_t length) {
    RelayTestLines *seen = (RelayTestLines *)context;
    assert(strlen(line) == length);
    seen->lines++;
    if (strncmp(line, "BOOT_EVENT phase=probe-flood n=", 31u) == 0) seen->probe_events++;
    if (strstr(line, "phase=timing_package") || strstr(line, "boundary=race ")) {
        char expected[256];
        unsigned n = ++seen->race_events;
        snprintf(expected, sizeof(expected), n % 2 ?
                 "BOOT_EVENT phase=timing_package mode=timing "
                 "disc_id=TEST disc_version=1 executable_sha256=a declaration_id=%u "
                 "declaration_sha256=c symbol_map_sha256=d" :
                 "BOOT_EVENT phase=stop reason=semantic-boundary boundary=race issue=%u", n);
        assert(strcmp(line, expected) == 0);
    }
    /* The edge run's events, each once and in order. */
    if (strncmp(line, RELAY_EDGE_PREFIX, sizeof(RELAY_EDGE_PREFIX) - 1u) == 0) {
        assert(strtoul(line + sizeof(RELAY_EDGE_PREFIX) - 1u, NULL, 10) ==
               (unsigned long)seen->edge_events + 1u);
        seen->edge_events++;
    }
    if (strcmp(line, RELAY_TEST_STOP_LINE) == 0) seen->stop_seen = true;
}

static uint64_t relay_test_file_size(const char *path) {
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    assert(nk_fseek64(file, 0, SEEK_END) == 0);
    int64_t size = nk_ftell64(file);
    assert(size >= 0);
    assert(fclose(file) == 0);
    return (uint64_t)size;
}

/* The file's bytes [file_at, file_at + length) are the pattern's [stream_at, ...). */
static void relay_test_assert_pattern(FILE *file, uint64_t file_at, uint64_t stream_at,
                                      uint64_t length, bool no_newline) {
    static unsigned char got[65536];
    static unsigned char want[65536];
    assert(nk_fseek64(file, (int64_t)file_at, SEEK_SET) == 0);
    while (length > 0u) {
        size_t piece = length > sizeof(got) ? sizeof(got) : (size_t)length;
        assert(fread(got, 1u, piece, file) == piece);
        relay_test_pattern(stream_at, want, piece, no_newline);
        assert(memcmp(got, want, piece) == 0);
        stream_at += piece;
        length -= piece;
    }
}

/* The peak memory this process has used. */
static uint64_t relay_test_peak_memory(void) {
#if defined(_WIN32) || defined(_WIN64)
    PROCESS_MEMORY_COUNTERS counters;
    memset(&counters, 0, sizeof(counters));
    assert(GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)));
    return (uint64_t)counters.PeakWorkingSetSize;
#else
    struct rusage usage;
    assert(getrusage(RUSAGE_SELF, &usage) == 0);
#if defined(__APPLE__)
    return (uint64_t)usage.ru_maxrss;
#else
    return (uint64_t)usage.ru_maxrss * 1024u;
#endif
#endif
}

typedef struct {
    NkLaunchOutputReport report;
    RelayTestLines lines;
    uint64_t file_size;
} RelayTestRun;

/* One run of the probe through nk_launch_start, its output relayed into run_path. */
static void relay_test_run(NkLaunchSession *session, const char *run_path, uint64_t bytes,
                           bool no_newline, int64_t events_at, unsigned events,
                           RelayTestRun *out) {
    char text[32];
    memset(out, 0, sizeof(*out));
    (void)remove(run_path);
    copy_field(session->boot_event_file_path, sizeof(session->boot_event_file_path), run_path);
    snprintf(text, sizeof(text), "%llu", (unsigned long long)bytes);
    set_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", text);
    if (no_newline)
        set_environment_value("NK_LAUNCH_TEST_OUTPUT_NO_NEWLINE", "1");
    else
        restore_environment_value("NK_LAUNCH_TEST_OUTPUT_NO_NEWLINE", NULL, false);
    if (events_at >= 0) {
        snprintf(text, sizeof(text), "%lld", (long long)events_at);
        set_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS_AT", text);
        snprintf(text, sizeof(text), "%u", events);
        set_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS", text);
    } else {
        restore_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS_AT", NULL, false);
        restore_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS", NULL, false);
    }
    assert(nk_launch_start(session) == NK_OK);
    assert(session->output_relay != NULL);
    assert(nk_launch_wait(session, -1) == 0);
    nk_launch_output_finish(session, relay_test_take_line, &out->lines, 10000u, &out->report);
    assert(session->output_relay == NULL);
    nk_launch_stop(session);
    assert(out->report.relayed && out->report.reached_end);
    assert(out->report.write_error == 0 && out->report.read_error == 0);
    if (events_at < 0) assert(out->report.output_bytes == bytes);
    out->file_size = relay_test_file_size(run_path);
    assert(out->report.file_bytes == out->file_size);
    assert(out->file_size <= NK_LAUNCH_RUN_LOG_MAX_BYTES);
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", NULL, false);
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_NO_NEWLINE", NULL, false);
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS_AT", NULL, false);
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS", NULL, false);
}

/* A cut file: the head, then the marker, the kept event lines and the latest bytes. Checks the
   marker's numbers against the report, the head and (for a plain pattern) the tail against the
   pattern. Returns the file offset where the kept event lines start; *gap_end is where the tail
   starts. */
static uint64_t relay_test_assert_cut(const char *run_path, const RelayTestRun *run,
                                      bool no_newline, bool plain, uint64_t *gap_end,
                                      unsigned *kept_events) {
    static const char marker_start[] = "[nakagawa] OUTPUT_CUT: ";
    FILE *file = fopen(run_path, "rb");
    assert(file != NULL);
    /* The pattern's lines end at every 64th byte, so the head ends at a line end. */
    uint64_t head = NK_LAUNCH_RUN_LOG_HEAD_BYTES;
    relay_test_assert_pattern(file, 0u, 0u, head, no_newline);
    char marker[1024];
    assert(nk_fseek64(file, (int64_t)head, SEEK_SET) == 0);
    /* A head that ends inside a line gets a line end of its own before the marker. */
    if (no_newline) assert(fgetc(file) == '\n');
    assert(fgets(marker, sizeof(marker), file) != NULL);
    assert(strncmp(marker, marker_start, sizeof(marker_start) - 1u) == 0);
    unsigned long long left_out = strtoull(marker + sizeof(marker_start) - 1u, NULL, 10);
    assert(left_out == run->report.left_out_bytes && left_out > 0u);
    assert(strstr(marker, "within 16 MiB") != NULL);
    unsigned kept = 0u;
    unsigned long long more = 0u;
    const char *kept_text = strstr(marker, "The ");
    assert(kept_text && sscanf(kept_text, "The %u BOOT_EVENT lines", &kept) == 1);
    const char *more_text = strstr(marker, "were kept; ");
    assert(more_text && sscanf(more_text, "were kept; %llu more", &more) == 1);
    assert(more == run->report.left_out_events);
    uint64_t gap_start = (uint64_t)nk_ftell64(file);
    for (unsigned i = 0u; i < kept; i++) {
        char line[NK_LAUNCH_OUTPUT_LINE_MAX + 2u];
        assert(fgets(line, sizeof(line), file) != NULL);
        assert(strncmp(line, "BOOT_EVENT ", 11u) == 0);
    }
    *gap_end = (uint64_t)nk_ftell64(file);
    *kept_events = kept;
    uint64_t tail = run->file_size - *gap_end;
    /* What is kept and what was left out add up to everything the game wrote. */
    if (plain) {
        assert(head + left_out + tail == run->report.output_bytes);
        relay_test_assert_pattern(file, *gap_end, head + left_out, tail, no_newline);
        assert(tail >= NK_LAUNCH_RUN_LOG_TAIL_BYTES - RELAY_TEST_LINE);
    }
    assert(fclose(file) == 0);
    return gap_start;
}

static bool relay_test_file_holds(const char *path, const char *needle, uint64_t *count);

/* The file's bytes [file_at, file_at + length) are the edge run's [stream_at, ...). */
static void relay_edge_assert_bytes(FILE *file, uint64_t file_at, uint64_t stream_at,
                                    uint64_t length) {
    static unsigned char got[65536];
    static unsigned char want[65536];
    assert(nk_fseek64(file, (int64_t)file_at, SEEK_SET) == 0);
    while (length > 0u) {
        size_t piece = length > sizeof(got) ? sizeof(got) : (size_t)length;
        assert(fread(got, 1u, piece, file) == piece);
        relay_edge_fill(stream_at, want, piece);
        assert(memcmp(got, want, piece) == 0);
        stream_at += piece;
        length -= piece;
    }
}

/* The edge run's file: what the reader received, what the marker says, which events follow it
   and where the tail starts (see relay_edge_fill). */
static void relay_test_assert_edge(const char *run_path, const RelayTestRun *run) {
    const unsigned total = RELAY_EDGE_BELOW + RELAY_EDGE_ABOVE;
    const unsigned want_kept = NK_LAUNCH_RUN_LOG_GAP_EVENTS;
    const unsigned first_kept = RELAY_EDGE_BELOW - want_kept + 1u;
    uint64_t gap_end = 0u;
    unsigned kept = 0u;
    uint64_t count = 0u;

    /* The reader got every event once, in order, wherever the file keeps it. */
    assert(run->lines.lines == total && run->lines.edge_events == total);
    assert(run->report.dropped_lines == 0u);

    uint64_t gap_start = relay_test_assert_cut(run_path, run, false, false, &gap_end, &kept);
    assert(relay_test_file_holds(run_path, "[nakagawa] OUTPUT_CUT: ", &count) && count == 1u);
    /* The marker: the bytes between the head and the edge were left out; it keeps the last
       NK_LAUNCH_RUN_LOG_GAP_EVENTS events below the edge and counts the others;
       the tail's own events are neither. */
    assert(run->report.left_out_bytes == RELAY_EDGE_AT - NK_LAUNCH_RUN_LOG_HEAD_BYTES);
    assert(kept == want_kept);
    assert(run->report.left_out_events == RELAY_EDGE_BELOW - want_kept);
    assert(kept + run->report.left_out_events + RELAY_EDGE_ABOVE == total);

    FILE *file = fopen(run_path, "rb");
    assert(file != NULL);
    /* When the cut came, the run had written less than one read past the bound, so the tail
       it kept was the last NK_LAUNCH_RUN_LOG_TAIL_BYTES from the first line start: at least
       NK_LAUNCH_RUN_LOG_TAIL_BYTES - NK_LAUNCH_RUN_LOG_LINE_SEARCH_BYTES of them. */
    {
        char marker[1024];
        unsigned long long written = 0u;
        assert(nk_fseek64(file, (int64_t)NK_LAUNCH_RUN_LOG_HEAD_BYTES, SEEK_SET) == 0);
        assert(fgets(marker, sizeof(marker), file) != NULL);
        const char *written_text = strstr(marker, "had written ");
        assert(written_text && sscanf(written_text, "had written %llu bytes", &written) == 1);
        assert(written > (unsigned long long)NK_LAUNCH_RUN_LOG_MAX_BYTES -
                             NK_LAUNCH_OUTPUT_READ_BYTES &&
               written <= NK_LAUNCH_RUN_LOG_MAX_BYTES);
        assert(written - RELAY_EDGE_AT <= NK_LAUNCH_RUN_LOG_TAIL_BYTES);
        assert(written - RELAY_EDGE_AT >=
               NK_LAUNCH_RUN_LOG_TAIL_BYTES - NK_LAUNCH_RUN_LOG_LINE_SEARCH_BYTES);
    }
    /* After the marker: the events just below the edge, whole and in order, then the tail
       from the edge's first byte, which is the first event above it, to the end. */
    for (unsigned n = first_kept; n <= RELAY_EDGE_BELOW; n++) {
        unsigned char want[RELAY_TEST_LINE];
        unsigned char got[RELAY_TEST_LINE];
        relay_edge_line(n, want);
        assert(nk_fseek64(file, (int64_t)(gap_start + (uint64_t)(n - first_kept) *
                                                          RELAY_TEST_LINE),
                          SEEK_SET) == 0);
        assert(fread(got, 1u, sizeof(got), file) == sizeof(got));
        assert(memcmp(got, want, sizeof(got)) == 0);
    }
    assert(gap_end == gap_start + (uint64_t)want_kept * RELAY_TEST_LINE);
    assert(run->file_size - gap_end == RELAY_EDGE_BYTES - RELAY_EDGE_AT);
    relay_edge_assert_bytes(file, gap_end, RELAY_EDGE_AT, run->file_size - gap_end);

    /* Each event is in the file once at most: those left out not at all, the others once. */
    unsigned seen[RELAY_EDGE_BELOW + RELAY_EDGE_ABOVE + 1u];
    memset(seen, 0, sizeof(seen));
    char line[NK_LAUNCH_OUTPUT_LINE_MAX + 2u];
    assert(nk_fseek64(file, 0, SEEK_SET) == 0);
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, RELAY_EDGE_PREFIX, sizeof(RELAY_EDGE_PREFIX) - 1u) != 0) continue;
        unsigned long n = strtoul(line + sizeof(RELAY_EDGE_PREFIX) - 1u, NULL, 10);
        assert(n >= 1u && n <= total);
        seen[n]++;
    }
    for (unsigned n = 1u; n <= total; n++) assert(seen[n] == (n < first_kept ? 0u : 1u));
    assert(fclose(file) == 0);
}

static bool relay_test_file_holds(const char *path, const char *needle, uint64_t *count) {
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    char line[2048];
    *count = 0u;
    while (fgets(line, sizeof(line), file)) {
        if (strstr(line, needle)) ++*count;
    }
    assert(fclose(file) == 0);
    return *count > 0u;
}

#if !defined(_WIN32) && !defined(_WIN64)
static bool relay_test_file_link(const char *link_path, const char *target) {
    return symlink(target, link_path) == 0;
}

static bool relay_test_is_link(const char *path) {
    struct stat info;
    return lstat(path, &info) == 0 && S_ISLNK(info.st_mode);
}
#else
static bool relay_test_is_link(const char *path) {
    WCHAR wide[NK_MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, NK_MAX_PATH) <= 0) return false;
    DWORD attributes = GetFileAttributesW(wide);
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

static bool relay_test_file_link(const char *link_path, const char *target) {
    WCHAR wide_link[NK_MAX_PATH];
    WCHAR wide_target[NK_MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, link_path, -1, wide_link, NK_MAX_PATH) <= 0 ||
        MultiByteToWideChar(CP_UTF8, 0, target, -1, wide_target, NK_MAX_PATH) <= 0)
        return false;
    /* Needs Developer Mode or the right to make links; without them the leg is NOT_RUN. */
    return CreateSymbolicLinkW(wide_link, wide_target, 0x2u /* ALLOW_UNPRIVILEGED_CREATE */) != 0;
}
#endif

static bool relay_test_exists(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    fclose(file);
    return true;
}

/* The most a test root can hold, as main() declares it: the paths below add a folder and a file name. */
enum { RELAY_TEST_ROOT_MAX = 800 };

/* A later start removes what an ended launcher left in the cache folder, never a file a live
   launcher holds, never through a link (#3750). */
static void test_left_behind_run_files(const char *root, char sep, int dead_pid) {
    char dir[RELAY_TEST_ROOT_MAX + 16];
    char path[RELAY_TEST_ROOT_MAX + 80];
    char held_path[RELAY_TEST_ROOT_MAX + 80];
    char own_path[RELAY_TEST_ROOT_MAX + 80];
    char other_path[RELAY_TEST_ROOT_MAX + 80];
    char target[RELAY_TEST_ROOT_MAX + 80];
    char link_path[RELAY_TEST_ROOT_MAX + 80];
    char folder_path[RELAY_TEST_ROOT_MAX + 80];
    char folder_link[RELAY_TEST_ROOT_MAX + 80];
    char companion[RELAY_TEST_ROOT_MAX + 80];
    int own = (int)nk_platform_process_id();
    unsigned removed = 0u, in_use = 0u, failed = 0u;
    snprintf(dir, sizeof(dir), "%s%cleft-behind", root, sep);
    assert(nk_platform_mkdir_p(dir));
    assert(!nk_platform_process_id_running(dead_pid));
    assert(nk_platform_process_id_running(own));
    snprintf(path, sizeof(path), "%s%cplayer-boot-%d-1.events", dir, sep, dead_pid);
    snprintf(companion, sizeof(companion), "%s%cplayer-boot-%d-1.events.online-off", dir, sep,
             dead_pid);
    snprintf(held_path, sizeof(held_path), "%s%cplayer-boot-%d-2.events", dir, sep, dead_pid);
    snprintf(own_path, sizeof(own_path), "%s%cplayer-boot-%d-3.events", dir, sep, own);
    snprintf(other_path, sizeof(other_path), "%s%cplayer-boot-%d-4.events.kept", dir, sep,
             dead_pid);
    snprintf(target, sizeof(target), "%s%clink-target.txt", root, sep);
    snprintf(link_path, sizeof(link_path), "%s%cplayer-boot-%d-5.events", dir, sep, dead_pid);
    snprintf(folder_path, sizeof(folder_path), "%s%clink-folder", root, sep);
    snprintf(folder_link, sizeof(folder_link), "%s%cplayer-boot-%d-6.events", dir, sep,
             dead_pid);
    write_file(path, "left by a launcher that was ended\n");
    write_file(companion, "");
    write_file(held_path, "held by a launcher that still runs\n");
    write_file(own_path, "this launcher's own run\n");
    write_file(other_path, "not a run file\n");
    write_file(target, "a file a link leads to\n");
    assert(nk_platform_mkdir_p(folder_path));
    bool file_link = relay_test_file_link(link_path, target);
    bool folder_linked = make_folder_link(folder_link, folder_path);
    if (!file_link || !folder_linked) {
        s_link_legs_not_run++;
        printf("[LAUNCH_TEST] NOT_RUN left-behind run file %s link: this host cannot make it\n",
               !file_link ? "file" : "folder");
    }
    /* The relay's own open is what holds a live run's file. */
    FILE *held = nk_platform_run_file_open(held_path);
    assert(held != NULL);

    assert(nk_launch_remove_left_behind_run_files(dir, own, &removed, &in_use, &failed));
    assert(removed == 2u && in_use == 1u && failed == 0u);
    assert(!relay_test_exists(path) && !relay_test_exists(companion));
    assert(relay_test_exists(held_path));
    assert(relay_test_exists(own_path));
    assert(relay_test_exists(other_path));
    assert(relay_test_exists(target));
    if (file_link) {
        /* The link is left, and what it leads to is untouched. */
        assert(relay_test_is_link(link_path));
        assert_file_text(target, "a file a link leads to\n");
    }
    if (folder_linked) assert(nk_platform_dir_exists(folder_path));

    /* Once the holder lets go, the next start removes it. */
    assert(fclose(held) == 0);
    assert(nk_launch_remove_left_behind_run_files(dir, own, &removed, &in_use, &failed));
    assert(removed == 1u && in_use == 0u && failed == 0u);
    assert(!relay_test_exists(held_path));
    assert(!nk_launch_remove_left_behind_run_files("", own, &removed, &in_use, &failed));
    /* A link is refused by name too: on Linux the folder's list leaves links out. */
    if (file_link) assert(nk_platform_remove_left_behind_file(link_path) == NK_LEFT_BEHIND_NOT_PLAIN);

#if !defined(_WIN32) && !defined(_WIN64)
    const int free_before = dup(0);
    assert(free_before >= 0 && close(free_before) == 0);
    /* Every step stays in the folder the path names: here that is the current one, one that is
       not there, and a path that names no file in it. A pipe is no file a launcher left. */
    char here[PATH_MAX];
    assert(getcwd(here, sizeof(here)) != NULL && chdir(dir) == 0);
    write_file("alone.events", "");
    assert(nk_platform_remove_left_behind_file("alone.events") == NK_LEFT_BEHIND_REMOVED);
    assert(!relay_test_exists("alone.events"));
    assert(nk_platform_remove_left_behind_file("no-such-folder/x.events") == NK_LEFT_BEHIND_GONE);
    assert(nk_platform_remove_left_behind_file("./") == NK_LEFT_BEHIND_FAILED);
    assert(mkfifo("pipe.events", 0600) == 0);
    assert(nk_platform_remove_left_behind_file("pipe.events") == NK_LEFT_BEHIND_NOT_PLAIN);
    assert(unlink("pipe.events") == 0 && chdir(here) == 0);
    /* No folder stays open: the next free descriptor is the one from before. */
    const int free_after = dup(0);
    assert(free_after == free_before && close(free_after) == 0);
#endif

    if (file_link) assert(remove(link_path) == 0);
    /* The folder link itself, never what it leads to: a junction is removed as a folder, a
       POSIX symbolic link as a file. */
#if defined(_WIN32) || defined(_WIN64)
    if (folder_linked) assert(test_rmdir(folder_link) == 0);
#else
    if (folder_linked) assert(unlink(folder_link) == 0);
#endif
    assert(remove(own_path) == 0 && remove(other_path) == 0 && remove(target) == 0);
    assert(test_rmdir(folder_path) == 0);
    assert(test_rmdir(dir) == 0);
}

/* Turns a copy of this test program into a runtime from before the output relay: the text the
   launcher looks for (NK_OUTPUT_RELAY_VERSION) is no longer in it, and everything else is. */
static void relay_test_make_older_runtime(const char *path) {
    static const char text[] = NK_OUTPUT_RELAY_VERSION;
    const size_t length = sizeof(text) - 1u;
    FILE *file = fopen(path, "r+b");
    assert(file != NULL && fseek(file, 0, SEEK_END) == 0);
    long size = ftell(file);
    assert(size > 0 && fseek(file, 0, SEEK_SET) == 0);
    char *bytes = (char *)malloc((size_t)size);
    assert(bytes != NULL && fread(bytes, 1u, (size_t)size, file) == (size_t)size);
    unsigned found = 0u;
    for (size_t at = 0u; at + length <= (size_t)size; at++) {
        if (bytes[at] != text[0] || memcmp(bytes + at, text, length) != 0) continue;
        assert(fseek(file, (long)(at + length - 1u), SEEK_SET) == 0 && fputc('0', file) == '0');
        found++;
    }
    free(bytes);
    assert(fclose(file) == 0 && found > 0u);
}

static void test_bounded_game_output(const char *test_executable, const char *base, char sep) {
    printf("[LAUNCH_TEST] The game's output, bounded (#3750)\n");
    fflush(stdout);
    char root[800];
    char runtime_dir[900];
    char runtime_path[1000];
    char image_path[1000];
    char stage_root[900];
    char staged_eboot[1000];
    char staged_xbdata[1000];
    char report_path[1000];
    char run_path[1000];
    char absolute_test_executable[1000];

    snprintf(root, sizeof(root), "%s%coutput_relay_env", base, sep);
    snprintf(runtime_dir, sizeof(runtime_dir), "%s%cbuild%cdisplay-smoke", root, sep, sep);
#if defined(_WIN32) || defined(_WIN64)
    snprintf(runtime_path, sizeof(runtime_path), "%s%cdisplay-smoke.exe", runtime_dir, sep);
#else
    snprintf(runtime_path, sizeof(runtime_path), "%s%cdisplay-smoke", runtime_dir, sep);
#endif
    snprintf(image_path, sizeof(image_path), "%s%cdisplay-smoke_image.bin", runtime_dir, sep);
    snprintf(stage_root, sizeof(stage_root), "%s%cprepared", root, sep);
    snprintf(staged_eboot, sizeof(staged_eboot), "%s%cEBOOT.BIN", stage_root, sep);
    snprintf(staged_xbdata, sizeof(staged_xbdata), "%s%cxbdata", stage_root, sep);
    snprintf(report_path, sizeof(report_path), "%s%creport.txt", root, sep);
    snprintf(run_path, sizeof(run_path), "%s%cplayer-boot-run.events", root, sep);

    assert(nk_platform_mkdir_p(root));
    assert(nk_platform_mkdir_p(runtime_dir));
    assert(nk_platform_mkdir_p(staged_xbdata));
    assert(nk_platform_absolute_path(test_executable, absolute_test_executable,
                                     sizeof(absolute_test_executable)));
    copy_executable(absolute_test_executable, runtime_path);
    write_file(image_path, "synthetic image");
    write_valid_elf(staged_eboot, 0x08810000u, 0x08810000u);

    NkGameEntry game;
    make_game(&game, "");
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00006");
    snprintf(game.title_id, sizeof(game.title_id), "display-smoke-v1");
    make_catalog_data_root(stage_root, game.title_id);
    assert(strlen(stage_root) < sizeof(game.prepared_root));
    memcpy(game.prepared_root, stage_root, strlen(stage_root) + 1);
    game.assets_staged = true;

    bool had_report;
    char *old_report = capture_environment_value("NK_LAUNCH_TEST_REPORT_FILE", &had_report);
    set_environment_value("NK_LAUNCH_TEST_REPORT_FILE", report_path);

    NkLaunchSession session;
    RelayTestRun run;
    assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
    assert(nk_platform_can_relay_game_output());
    assert(nk_launch_runtime_relays_output(session.executable_path));

#if defined(NK_RELAY_TEST_SEAMS)
    /* #4178: one operation on the run file fails and every later one would work again, so an
       attempt after the failure is seen. The events still arrive and the error is reported. */
    NkLaunchTestFileFault faults[] = {
        {NK_RUN_WRITE, 2, ENOSPC, 0, 0, 0},
        {NK_RUN_SEEK, 2, EIO, 0, 0, 0},
        {NK_RUN_TRUNCATE, 1, EACCES, 0, 0, 0},
    };
    for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
        NkLaunchTestFileFault *fault = &faults[i];
        const bool child_writes = fault->operation == NK_RUN_TRUNCATE;
        (void)remove(run_path);
        copy_field(session.boot_event_file_path, sizeof(session.boot_event_file_path), run_path);
        if (child_writes) {
            set_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", "20971520");
            set_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS_AT", "19922944");
            set_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS", "2");
        }
        nk_launch_test_file_fault = fault;
        assert(nk_launch_start(&session) == NK_OK);
        assert(nk_launch_wait(&session, -1) == 0);
        if (child_writes) {
            restore_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", NULL, false);
            restore_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS_AT", NULL, false);
            restore_environment_value("NK_LAUNCH_TEST_OUTPUT_EVENTS", NULL, false);
        } else {
            static const char *const parts[] = {"head\n", "lost\n",
                                                "BOOT_EVENT phase=probe-flood n=1\n",
                                                RELAY_TEST_STOP_LINE "\n"};
            nk_launch_test_join_output(&session);
            for (size_t j = 0; j < sizeof(parts) / sizeof(parts[0]); j++)
                assert(nk_launch_test_feed_output(run_path, parts[j], strlen(parts[j])));
        }
        memset(&run, 0, sizeof(run));
        nk_launch_output_finish(&session, relay_test_take_line, &run.lines, 10000u, &run.report);
        nk_launch_stop(&session);
        nk_launch_test_file_fault = NULL;
        assert(run.report.write_error == fault->error);
        assert(run.report.reached_end && !run.report.read_error && !run.report.dropped_lines);
        assert(run.lines.lines == 2 && run.lines.probe_events == 1 && run.lines.stop_seen);
        assert(fault->opens == 1 && fault->calls == fault->nth && !fault->after_failure);
        assert(run.report.file_bytes == relay_test_file_size(run_path));
        assert(run.report.file_bytes <= NK_LAUNCH_RUN_LOG_MAX_BYTES);
        assert(child_writes ? run.report.output_bytes > 20971520u : run.report.file_bytes == 5u);
    }
#endif

    /* Under the bound, and exactly at it: the file is the output, byte for byte. */
    relay_test_run(&session, run_path, 100000u, false, -1, 0u, &run);
    assert(run.file_size == 100000u && run.report.left_out_bytes == 0u);
    {
        FILE *file = fopen(run_path, "rb");
        assert(file != NULL);
        relay_test_assert_pattern(file, 0u, 0u, run.file_size, false);
        assert(fclose(file) == 0);
    }
    /* The runtime is told to write its events to stderr only. */
    {
        char *observed = read_text_file(report_path);
        assert(observed != NULL);
        free(observed);
    }
    relay_test_run(&session, run_path, NK_LAUNCH_RUN_LOG_MAX_BYTES, false, -1, 0u, &run);
    assert(run.file_size == NK_LAUNCH_RUN_LOG_MAX_BYTES && run.report.left_out_bytes == 0u);
    {
        FILE *file = fopen(run_path, "rb");
        assert(file != NULL);
        relay_test_assert_pattern(file, 0u, 0u, run.file_size, false);
        assert(fclose(file) == 0);
    }
    uint64_t gap_end = 0u;
    unsigned kept = 0u;
    uint64_t count = 0u;

    /* One byte over: the head, one marker, and the latest bytes. */
    relay_test_run(&session, run_path, NK_LAUNCH_RUN_LOG_MAX_BYTES + 1u, false, -1, 0u, &run);
    (void)relay_test_assert_cut(run_path, &run, false, true, &gap_end, &kept);
    assert(kept == 0u && run.report.left_out_events == 0u);
    assert(relay_test_file_holds(run_path, "[nakagawa] OUTPUT_CUT: ", &count) && count == 1u);

    /* Far over: hundreds of MiB pass through, the file stays within the bound and this
       process's memory does not grow with them. */
    uint64_t peak_before = relay_test_peak_memory();
    relay_test_run(&session, run_path, (uint64_t)320u * 1024u * 1024u, false, -1, 0u, &run);
    uint64_t peak_after = relay_test_peak_memory();
    (void)relay_test_assert_cut(run_path, &run, false, true, &gap_end, &kept);
    assert(relay_test_file_holds(run_path, "[nakagawa] OUTPUT_CUT: ", &count) && count == 1u);
    printf("[LAUNCH_TEST] 320 MiB of output: file %llu bytes, peak memory %llu -> %llu bytes\n",
           (unsigned long long)run.file_size, (unsigned long long)peak_before,
           (unsigned long long)peak_after);
    assert(peak_after <= peak_before + 8u * 1024u * 1024u);

    /* A flood with no line end: the same bound, the head cut inside the line. */
    relay_test_run(&session, run_path, (uint64_t)40u * 1024u * 1024u, true, -1, 0u, &run);
    (void)relay_test_assert_cut(run_path, &run, true, true, &gap_end, &kept);
    assert(run.lines.lines == 0u);

    /* Events inside a flood with no line end: each starts a line of its own, so none is
       swallowed by the endless line before it, and each reaches the reader. */
    relay_test_run(&session, run_path, (uint64_t)40u * 1024u * 1024u, true,
                   (int64_t)20 * 1024 * 1024 + 7, 100u, &run);
    assert(run.lines.stop_seen && run.lines.probe_events == 99u && run.lines.lines == 100u);
    assert(run.report.dropped_lines == 0u);
    (void)relay_test_assert_cut(run_path, &run, true, false, &gap_end, &kept);
    assert(kept == NK_LAUNCH_RUN_LOG_GAP_EVENTS);

    /* A problem marked in the part that is left out stays: the report reads it from this file.
       Failing before: the player saw that the moment was marked, and the report had no mark. */
    set_environment_value("NK_LAUNCH_TEST_OUTPUT_MARK",
                          "SR_MARK: problem=video utc=2026-12-28T10:00:00Z run_ms=10000 vblank=600 "
                          "mode=authentic");
    relay_test_run(&session, run_path, (uint64_t)40u * 1024u * 1024u, false,
                   (int64_t)20 * 1024 * 1024, 3u, &run);
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_MARK", NULL, false);
    (void)relay_test_assert_cut(run_path, &run, false, false, &gap_end, &kept);
    assert(kept == 3u && run.report.left_out_events == 0u);
    assert(relay_test_file_holds(run_path, "SR_MARK: problem=video ", &count) && count == 1u);

    /* A mark only quotes. One that names an event is no event: the reader gets the three real ones.
       Failing before: a mark with window_ready in it told the launcher that the window was up. */
    set_environment_value("NK_LAUNCH_TEST_OUTPUT_MARK",
                          "SR_MARK BOOT_EVENT phase=window_ready backend=sdl");
    relay_test_run(&session, run_path, (uint64_t)1024u * 1024u, false, (int64_t)512 * 1024, 3u, &run);
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_MARK", NULL, false);
    assert(run.lines.stop_seen && run.lines.probe_events == 2u && run.lines.lines == 3u);
    assert(relay_test_file_holds(run_path, "SR_MARK BOOT_EVENT phase=window_ready ", &count) && count == 1u);

    /* Run once whole and once with every event between the retained head and tail.
       Read the actual file back through the same exact-line check as the queue. */
    set_environment_value("NK_LAUNCH_TEST_OUTPUT_RACE", "1");
    assert(NK_EVENT_LINE_MAX == NK_LAUNCH_OUTPUT_LINE_MAX);
    for (int cut = 0; cut <= 1; cut++) {
        uint64_t bytes = (cut ? 17u : 3u) * 1024u * 1024u;
        relay_test_run(&session, run_path, bytes, true, 2 * 1024 * 1024, 0, &run);
        assert(run.lines.race_events == NK_LAUNCH_RUN_LOG_GAP_EVENTS);
        assert(run.report.dropped_lines == 0 && run.report.left_out_events == 0);
        assert((run.report.left_out_bytes > 0) == cut);
        FILE *file = fopen(run_path, "rb");
        assert(file);
        RelayTestLines seen = {0};
        char line[NK_LAUNCH_OUTPUT_LINE_MAX + 2];
        bool start = true;
        while (fgets(line, sizeof(line), file)) {
            size_t length = strlen(line);
            bool end = line[length - 1] == '\n';
            if (strstr(line, "BOOT_EVENT")) {
                assert(start && end);
                line[--length] = '\0';
                relay_test_take_line(&seen, line, length);
            }
            start = end;
        }
        assert(!ferror(file) && fclose(file) == 0);
        assert(seen.race_events == NK_LAUNCH_RUN_LOG_GAP_EVENTS);
    }
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_RACE", NULL, false);

    /* A process the game left running still holds the pipe after the game exits: the final
       read waits only as long as it is given, says the output did not reach its end, and
       keeps what arrived. */
    {
        char pid_path[1000 + 16];
        snprintf(pid_path, sizeof(pid_path), "%s%cholder.pid", root, sep);
        (void)remove(pid_path);
        (void)remove(run_path);
        copy_field(session.boot_event_file_path, sizeof(session.boot_event_file_path), run_path);
        set_environment_value("NK_LAUNCH_TEST_OUTPUT_HOLDER", pid_path);
        set_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", "4096");
        assert(nk_launch_start(&session) == NK_OK);
        assert(nk_launch_wait(&session, -1) == 0);
        restore_environment_value("NK_LAUNCH_TEST_OUTPUT_HOLDER", NULL, false);
        restore_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", NULL, false);
        char *pid_text = read_text_file(pid_path);
        assert(pid_text != NULL);
        long holder_pid = strtol(pid_text, NULL, 10);
        free(pid_text);
        assert(holder_pid > 0 && nk_platform_process_id_running((int)holder_pid));
        NkLaunchOutputReport report;
        RelayTestLines lines;
        memset(&lines, 0, sizeof(lines));
        time_t started = time(NULL);
        nk_launch_output_finish(&session, relay_test_take_line, &lines, 500u, &report);
        assert(time(NULL) - started <= 5);
        assert(session.output_relay == NULL);
        assert(report.relayed && !report.reached_end && report.read_error == 0);
        assert(report.write_error == 0 && report.output_bytes == 4096u);
        assert(relay_test_file_size(run_path) == 4096u);
#if defined(_WIN32) || defined(_WIN64)
        /* The game's job ends what it left running when the launcher lets the game go. */
        assert(nk_platform_process_id_running((int)holder_pid));
        nk_launch_stop(&session);
        assert(test_child_exited((int)holder_pid, 10000u));
#else
        assert(kill((pid_t)holder_pid, SIGKILL) == 0);
        nk_launch_stop(&session);
#endif
        assert(remove(pid_path) == 0);
    }

    /* Events in the part left out: every one reaches the reader, the named stop included;
       the file keeps the latest NK_LAUNCH_RUN_LOG_GAP_EVENTS of them after the marker and
       counts the rest. */
    relay_test_run(&session, run_path, (uint64_t)64u * 1024u * 1024u, false,
                   (int64_t)20 * 1024 * 1024, 100u, &run);
    assert(run.lines.stop_seen && run.lines.probe_events == 99u && run.lines.lines == 100u);
    assert(run.report.dropped_lines == 0u);
    (void)relay_test_assert_cut(run_path, &run, false, false, &gap_end, &kept);
    assert(kept == NK_LAUNCH_RUN_LOG_GAP_EVENTS);
    assert(run.report.left_out_events == 100u - NK_LAUNCH_RUN_LOG_GAP_EVENTS);
    assert(relay_test_file_holds(run_path, RELAY_TEST_STOP_LINE, &count) && count == 1u);
    assert(!relay_test_file_holds(run_path, "BOOT_EVENT phase=probe-flood n=36\n", &count));
    assert(relay_test_file_holds(run_path, "BOOT_EVENT phase=probe-flood n=37\n", &count));

    /* Events on both sides of the read that cuts: the cut leaves none of them out, so its
       marker keeps none and counts none, not even those still to be written. */
    relay_test_run(&session, run_path, RELAY_EDGE_BYTES, false,
                   (int64_t)NK_LAUNCH_RUN_LOG_MAX_BYTES - NK_LAUNCH_OUTPUT_READ_BYTES, 4000u, &run);
    assert(run.lines.stop_seen && run.lines.probe_events == 3999u);
    (void)relay_test_assert_cut(run_path, &run, false, false, &gap_end, &kept);
    assert(kept == 0u && run.report.left_out_events == 0u);

    /* The cut hand-off's edge: an event that starts the kept tail stays in the tail only, the
       one after it too, and the ones just below it follow the marker, each once. */
    set_environment_value("NK_LAUNCH_TEST_OUTPUT_EDGE", "1");
    relay_test_run(&session, run_path, RELAY_EDGE_BYTES, false, -1, 0u, &run);
    restore_environment_value("NK_LAUNCH_TEST_OUTPUT_EDGE", NULL, false);
    relay_test_assert_edge(run_path, &run);

    /* The launcher stops reading while the game still writes (it ended, or its final read
       gave up on a process that held the pipe): the game's next write fails and the game goes
       on to its normal end, as it did when it wrote the file itself. On POSIX that write is
       EPIPE because the runtime ignores SIGPIPE when relayed
       (nk_shared_output_relay_prepare); the signal would end the game instead. */
    {
        char result_path[1000 + 16];
        snprintf(result_path, sizeof(result_path), "%s%cclosed-early.txt", root, sep);
        (void)remove(result_path);
        (void)remove(run_path);
        copy_field(session.boot_event_file_path, sizeof(session.boot_event_file_path), run_path);
        set_environment_value("NK_LAUNCH_TEST_OUTPUT_UNTIL_CLOSED", result_path);
        assert(nk_launch_start(&session) == NK_OK);
        NkLaunchOutputReport report;
        nk_launch_output_finish(&session, NULL, NULL, 0u, &report);
        assert(report.relayed && !report.reached_end);
        assert(report.read_error == 0 && report.write_error == 0);
        int code = nk_launch_wait(&session, -1);
        restore_environment_value("NK_LAUNCH_TEST_OUTPUT_UNTIL_CLOSED", NULL, false);
        char *result = read_text_file(result_path);
        printf("[LAUNCH_TEST] reader closed first: the game exited %d after a write failed "
               "with errno %s\n", code, result ? result : "<none>");
        fflush(stdout);
        assert(code == 0);
        assert(result != NULL);
#if defined(_WIN32) || defined(_WIN64)
        assert(atoi(result) != 0);
#else
        assert(atoi(result) == EPIPE);
#endif
        free(result);
        nk_launch_stop(&session);
        assert(remove(result_path) == 0);
    }

    /* A runtime from before the relay starts as it always did and writes the file itself, with no
       bound: every byte is there, past 16 MiB too. The rebuilt one is bounded again. */
    {
        char kept_runtime[1000 + 8];
        char text[32];
        const uint64_t bytes = NK_LAUNCH_RUN_LOG_MAX_BYTES + 100000u;
        assert(snprintf(kept_runtime, sizeof(kept_runtime), "%s.kept", session.executable_path) <
               (int)sizeof(kept_runtime));
        (void)remove(run_path);
        assert(rename(session.executable_path, kept_runtime) == 0);
        copy_executable(absolute_test_executable, session.executable_path);
        relay_test_make_older_runtime(session.executable_path);
        assert(!nk_launch_runtime_relays_output(session.executable_path));
        snprintf(text, sizeof(text), "%llu", (unsigned long long)bytes);
        set_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", text);
        assert(nk_launch_start(&session) == NK_OK);
        assert(session.output_unbounded && session.output_relay == NULL);
        assert(nk_launch_wait(&session, -1) == 0);
        nk_launch_stop(&session);
        restore_environment_value("NK_LAUNCH_TEST_OUTPUT_BYTES", NULL, false);
        assert(relay_test_file_size(run_path) == bytes);
        FILE *file = fopen(run_path, "rb");
        assert(file != NULL);
        relay_test_assert_pattern(file, 0u, 0u, bytes, false);
        assert(fclose(file) == 0);
        assert(remove(session.executable_path) == 0);
        assert(rename(kept_runtime, session.executable_path) == 0);
        relay_test_run(&session, run_path, 10u, false, -1, 0u, &run);
        assert(!session.output_unbounded);
    }

    /* The run before this one ended; its process ID is one no live launcher has. */
    relay_test_run(&session, run_path, 10u, false, -1, 0u, &run);
    int dead_pid = session.process.process_id;
    if (dead_pid <= 0) dead_pid = 0x7ffffff0;
    (void)remove(run_path);
    test_left_behind_run_files(root, sep, dead_pid);

    restore_environment_value("NK_LAUNCH_TEST_REPORT_FILE", old_report, had_report);
    free(old_report);
    remove(report_path);
    remove(runtime_path);
    remove(image_path);
    remove(staged_eboot);
    {
        char stage_memstick[1000];
        snprintf(stage_memstick, sizeof(stage_memstick), "%s%cmemstick", stage_root, sep);
        test_rmdir(stage_memstick);
    }
    test_rmdir(staged_xbdata);
    test_rmdir(stage_root);
    test_rmdir(runtime_dir);
    {
        char build_dir[900];
        snprintf(build_dir, sizeof(build_dir), "%s%cbuild", root, sep);
        test_rmdir(build_dir);
    }
    test_rmdir(root);
}

static void test_launch_stop_functionality(const char *test_executable, const char *base, char sep) {
    printf("[LAUNCH_TEST] Subtest 21: nk_launch_stop state changes and process termination\n");
    fflush(stdout);

    /* 1. NULL session safety */
    nk_launch_stop(NULL);

    /* 2. Stopping a session that is not running */
    NkLaunchSession session;
    memset(&session, 0, sizeof(session));
    session.is_running = false;
    nk_launch_stop(&session);
    assert(session.is_running == false);

    /* 3. Stopping an actively running session */
    char root[800];
    char runtime_dir[900];
    char runtime_path[1000];
    char image_path[1000];
    char stage_root[900];
    char staged_eboot[1000];
    char staged_xbdata[1000];
    char report_path[1000];
    char absolute_test_executable[1000];

    snprintf(root, sizeof(root), "%s%cstop_test_env", base, sep);
    snprintf(runtime_dir, sizeof(runtime_dir), "%s%cbuild%cdisplay-smoke", root, sep, sep);
#if defined(_WIN32) || defined(_WIN64)
    snprintf(runtime_path, sizeof(runtime_path), "%s%cdisplay-smoke.exe", runtime_dir, sep);
#else
    snprintf(runtime_path, sizeof(runtime_path), "%s%cdisplay-smoke", runtime_dir, sep);
#endif
    snprintf(image_path, sizeof(image_path), "%s%cdisplay-smoke_image.bin", runtime_dir, sep);
    snprintf(stage_root, sizeof(stage_root), "%s%cprepared", root, sep);
    snprintf(staged_eboot, sizeof(staged_eboot), "%s%cEBOOT.BIN", stage_root, sep);
    snprintf(staged_xbdata, sizeof(staged_xbdata), "%s%cxbdata", stage_root, sep);
    snprintf(report_path, sizeof(report_path), "%s%creport.txt", root, sep);

    assert(nk_platform_mkdir_p(root));
    assert(nk_platform_mkdir_p(runtime_dir));
    assert(nk_platform_mkdir_p(staged_xbdata));
    assert(nk_platform_absolute_path(test_executable, absolute_test_executable, sizeof(absolute_test_executable)));
    copy_executable(absolute_test_executable, runtime_path);
    write_file(image_path, "synthetic image");
    write_valid_elf(staged_eboot, 0x08810000u, 0x08810000u);

    NkGameEntry game;
    make_game(&game, "");
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00006");
    snprintf(game.title_id, sizeof(game.title_id), "display-smoke-v1");
    make_catalog_data_root(stage_root, game.title_id);
    assert(strlen(stage_root) < sizeof(game.prepared_root));
    memcpy(game.prepared_root, stage_root, strlen(stage_root) + 1);
    game.assets_staged = true;

    bool had_report;
    char *old_report = capture_environment_value("NK_LAUNCH_TEST_REPORT_FILE", &had_report);
    set_environment_value("NK_LAUNCH_TEST_REPORT_FILE", report_path);

    bool had_hold;
    char *old_hold = capture_environment_value("NK_LAUNCH_TEST_HOLD", &had_hold);
    set_environment_value("NK_LAUNCH_TEST_HOLD", "1");

    assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
    assert(nk_launch_start(&session) == NK_OK);
    assert(session.is_running == true);
    assert(nk_launch_is_running(&session) == true);

    /* 4. Call nk_launch_stop on active session: the child must be alive
     * before the stop and gone after it. */
    int child_pid = session.process.process_id;
    assert(child_pid > 0);
    assert(!test_child_exited(child_pid, 0));
    nk_launch_stop(&session);
    assert(session.is_running == false);
    assert(nk_launch_is_running(&session) == false);
    assert(test_child_exited(child_pid, 5000));

    /* 5. Repeated call to nk_launch_stop on stopped session (idempotency) */
    nk_launch_stop(&session);
    assert(session.is_running == false);

    /* A child the host would not end keeps its session: the launcher goes on following it, and a
     * later stop can still end it. Failing before: the session was marked stopped and its handle
     * closed while the child ran on. */
    {
        NkProcessHandle real;
        assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
        assert(nk_launch_start(&session) == NK_OK);
        child_pid = session.process.process_id;
        native_test_make_unstoppable(&session.process, &real);
        bool stopped = nk_launch_stop(&session);
        bool followed = session.is_running && nk_launch_is_running(&session);
        native_test_make_stoppable(&session.process, &real);
        bool alive = !test_child_exited(child_pid, 0);
        session.is_running = true;
        /* A stop that is pending only looks (#5952); asking again is what ends it. */
        assert(session.stop_pending && !nk_launch_stop(&session));
        assert(nk_launch_stop_again(&session));
        assert(!session.is_running && test_child_exited(child_pid, 5000));
        assert(!stopped && followed && alive);
    }

    /* While the end is pending, the looks force it again by themselves, about once a second:
     * a child the stop missed ends without anyone asking again. A look never waits for it, and
     * a look made before the second is over only looks. Failing before: the looks only looked,
     * so this child ran on until the 20 s below were over. */
    {
        NkProcessHandle real;
        assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
        assert(nk_launch_start(&session) == NK_OK);
        child_pid = session.process.process_id;
        native_test_make_unstoppable(&session.process, &real);
        assert(!nk_launch_stop(&session) && session.stop_pending);
        native_test_make_stoppable(&session.process, &real);
        const uint64_t stop_returned = test_stop_clock_ms();
        uint64_t longest_look = 0u;
        bool ended = false, early_look_only_looked = true;
        while (!ended && test_stop_clock_ms() - stop_returned < 20000u) {
            const uint64_t before = test_stop_clock_ms();
            ended = !nk_launch_is_running(&session);
            const uint64_t after = test_stop_clock_ms();
            if (after - before > longest_look) longest_look = after - before;
            if (ended && after - stop_returned < NK_PLATFORM_FORCE_AGAIN_MS / 2u) {
                early_look_only_looked = false;
            }
            if (!ended) nk_platform_pause(10u);
        }
        const uint64_t took = test_stop_clock_ms() - stop_returned;
        assert(ended && !session.is_running && !session.stop_pending);
        assert(early_look_only_looked && took >= NK_PLATFORM_FORCE_AGAIN_MS / 2u);
        assert(longest_look < 500u);
        assert(test_child_exited(child_pid, 5000));
        assert(nk_launch_stop(&session) && session.process.native_handle == NULL);
        printf("[LAUNCH_TEST] a pending stop was forced again by the looks after %u ms; the "
               "longest look took %u ms\n", (unsigned)took, (unsigned)longest_look);
    }
#if !defined(_WIN32) && !defined(_WIN64)
    /* 5b. #5952: a child that outlives the stop stays the session's, with its handle, until it
     * is gone, and its own exit code is the session's. Failing before: is_running is false
     * right after the stop. */
    {
        char release[1000];
        char ready[1100];
        snprintf(release, sizeof(release), "%s%coutlive", root, sep);
        snprintf(ready, sizeof(ready), "%s.ready", release);
        set_environment_value("NK_LAUNCH_TEST_OUTLIVE_STOP", release);
        assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
        assert(nk_launch_start(&session) == NK_OK);
        restore_environment_value("NK_LAUNCH_TEST_OUTLIVE_STOP", NULL, false);
        const struct timespec nap = { 0, 10000000L };
        for (int i = 0; i < 1000 && nk_platform_path_missing(ready); ++i) (void)nanosleep(&nap, NULL);
        assert(!nk_platform_path_missing(ready));
        child_pid = session.process.process_id;
        nk_platform_test_set_unstoppable(child_pid);
        nk_launch_stop(&session);
        assert(session.is_running && session.stop_pending);
        assert(session.process.process_id == child_pid);
        assert(!test_child_exited(child_pid, 0));
        nk_launch_stop(&session);
        assert(session.stop_pending && nk_launch_is_running(&session));
        assert(nk_launch_start(&session) == NK_ERROR_ALREADY_EXISTS);
        write_file(release, "end");
        assert(nk_launch_wait(&session, 20000) == 9);
        nk_platform_test_set_unstoppable(0);
        assert(!session.is_running && !session.stop_pending && session.exit_code == 9);
        nk_launch_stop(&session);
        assert(session.process.native_handle == NULL && session.exit_code == 9);
        assert(test_child_exited(child_pid, 5000));
        remove(release);
        remove(ready);
    }
#endif

    /* 6. Audit 2026-11-17 (F-a2e4f9bb): a bounded wait says whether it timed out apart from
     * the exit code. A child with no exit status (a signal on POSIX, 0xFFFFFFFF on Windows)
     * also reads as -1, and the headless routes reported such a crash as a timeout. */
    {
        bool timed_out = false;
        assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
        assert(nk_launch_start(&session) == NK_OK);
        /* Still holding: the wait expires, says so, and the session stays the caller's. */
        assert(nk_launch_wait_status(&session, 200, &timed_out) == -1);
        assert(timed_out);
        assert(session.is_running);
        nk_launch_stop(&session);
        assert(!session.is_running);

        restore_environment_value("NK_LAUNCH_TEST_HOLD", NULL, false);
        bool had_die;
        char *old_die = capture_environment_value("NK_LAUNCH_TEST_DIE", &had_die);
        set_environment_value("NK_LAUNCH_TEST_DIE", "1");
        assert(nk_launch_prepare_session(&session, &game, root) == NK_OK);
        assert(nk_launch_start(&session) == NK_OK);
        timed_out = true;
        assert(nk_launch_wait_status(&session, 30000, &timed_out) == -1);
        assert(!timed_out);
        assert(!session.is_running);
        nk_launch_stop(&session);
        restore_environment_value("NK_LAUNCH_TEST_DIE", old_die, had_die);
        free(old_die);
    }

    restore_environment_value("NK_LAUNCH_TEST_REPORT_FILE", old_report, had_report);
    free(old_report);
    restore_environment_value("NK_LAUNCH_TEST_HOLD", old_hold, had_hold);
    free(old_hold);

    remove(runtime_path);
    remove(image_path);
    remove(staged_eboot);
    {
        char stage_memstick[1000];
        snprintf(stage_memstick, sizeof(stage_memstick), "%s%cmemstick", stage_root, sep);
        test_rmdir(stage_memstick);
    }
    test_rmdir(staged_xbdata);
    test_rmdir(stage_root);
    test_rmdir(runtime_dir);
    {
        char build_dir[900];
        snprintf(build_dir, sizeof(build_dir), "%s%cbuild", root, sep);
        test_rmdir(build_dir);
    }
    test_rmdir(root);
}

/* True when `path` ends with the relative `suffix`. Separators compare equal.
 * The resolver joins a data root with the native separator but keeps the
 * catalog's '/' inside the relative part, and Windows absolute-path
 * normalization rewrites that '/', so a raw strstr would be platform-sensitive. */
static bool launch_path_ends_with(const char *path, const char *suffix) {
    size_t path_len = strlen(path);
    size_t suffix_len = strlen(suffix);
    if (suffix_len > path_len) return false;
    const char *tail = path + (path_len - suffix_len);
    for (size_t i = 0; i < suffix_len; i++) {
        char a = tail[i] == '\\' ? '/' : tail[i];
        char b = suffix[i] == '\\' ? '/' : suffix[i];
        if (a != b) return false;
    }
    return true;
}

/* Writes "<dir><sep><name>" into out and asserts that the result fits. */
static void launch_join_path(char *out, size_t out_size, const char *dir,
                             char sep, const char *name) {
    int written = snprintf(out, out_size, "%s%c%s", dir, sep, name);
    assert(written > 0 && (size_t)written < out_size);
}

/* Removes an empty directory and fails if anything was left inside it. */
static void launch_remove_empty_dir(const char *path) {
    int rc = test_rmdir(path);
    assert(rc == 0 && "fixture directory must be empty when removed");
}

/* Removes the pspdev data-root fixture under `root` (root/tests/fixtures/pspdev_phase5)
 * and then `root` itself. */
static void launch_remove_data_root_tree(const char *root, char sep) {
    char tests[NK_MAX_PATH * 3];
    char fixtures[NK_MAX_PATH * 3];
    char pspdev[NK_MAX_PATH * 3];
    launch_join_path(tests, sizeof(tests), root, sep, "tests");
    launch_join_path(fixtures, sizeof(fixtures), tests, sep, "fixtures");
    launch_join_path(pspdev, sizeof(pspdev), fixtures, sep, "pspdev_phase5");
    launch_remove_empty_dir(pspdev);
    launch_remove_empty_dir(fixtures);
    launch_remove_empty_dir(tests);
    launch_remove_empty_dir(root);
}

static void test_game_data_root_status(const char *base, char sep) {
    printf("[LAUNCH_TEST] Subtest 20: nk_launch_game_data_root_status coverage\n");
    fflush(stdout);

    char resolved[NK_MAX_PATH];
    char reason[512];
    NkGameEntry g;
    NkLaunchDataRootStatus status;

    /* Every scenario owns its fixture directory under base, so no scenario can
     * be satisfied by another scenario's files. All of them are removed below,
     * and launch_remove_empty_dir asserts that nothing was left behind. */
    char empty_root[NK_MAX_PATH * 2];
    char runtime_root[NK_MAX_PATH * 2];
    char prepared_root[NK_MAX_PATH * 2];
    char iso_dir[NK_MAX_PATH * 2];
    char iso_path[NK_MAX_PATH * 2];
    char iso_extracted[NK_MAX_PATH * 2];
    char iso_psp_game[NK_MAX_PATH * 2];
    char iso_usrdir[NK_MAX_PATH * 2];
    char iso_tests[NK_MAX_PATH * 2];
    char iso_fixtures[NK_MAX_PATH * 2];
    char iso_data_root[NK_MAX_PATH * 2];
    launch_join_path(empty_root, sizeof(empty_root), base, sep, "data_root_empty");
    launch_join_path(runtime_root, sizeof(runtime_root), base, sep, "data_root_runtime");
    launch_join_path(prepared_root, sizeof(prepared_root), base, sep, "data_root_prepared");
    launch_join_path(iso_dir, sizeof(iso_dir), base, sep, "data_root_iso");
    launch_join_path(iso_path, sizeof(iso_path), iso_dir, sep, "game.iso");
    launch_join_path(iso_extracted, sizeof(iso_extracted), iso_dir, sep, "EXTRACTED");
    launch_join_path(iso_psp_game, sizeof(iso_psp_game), iso_extracted, sep, "PSP_GAME");
    launch_join_path(iso_usrdir, sizeof(iso_usrdir), iso_psp_game, sep, "USRDIR");
    launch_join_path(iso_tests, sizeof(iso_tests), iso_usrdir, sep, "tests");
    launch_join_path(iso_fixtures, sizeof(iso_fixtures), iso_tests, sep, "fixtures");
    launch_join_path(iso_data_root, sizeof(iso_data_root), iso_fixtures, sep, "pspdev_phase5");
    assert(nk_platform_mkdir_p(empty_root));

    /* a. A missing library entry is refused before any path is consulted. */
    status = nk_launch_game_data_root_status(NULL, NULL, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_INVALID);
    assert(strstr(reason, "Library entry is missing.") != NULL);
    assert(resolved[0] == '\0');

    /* b. An unknown title fails catalog identity before any data-root lookup. */
    make_game(&g, "");
    snprintf(g.title_id, sizeof(g.title_id), "non-existent-title-id");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST99999");
    status = nk_launch_game_data_root_status(empty_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_INVALID);
    assert(strstr(reason, "No catalog entry describes this title") != NULL);

    /* c. showcase-scene-v1 declares an empty data_root, so none is required. */
    make_game(&g, "");
    snprintf(g.title_id, sizeof(g.title_id), "showcase-scene-v1");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST00007");
    status = nk_launch_game_data_root_status(empty_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_NOT_REQUIRED);
    assert(resolved[0] == '\0');

    /* d. pspdev-phase5-v1 needs tests/fixtures/pspdev_phase5. The runtime root is
     * empty and nothing is staged, so the answer is MISSING and the reason
     * names the required folder. */
    make_game(&g, "");
    snprintf(g.title_id, sizeof(g.title_id), "pspdev-phase5-v1");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST00005");
    status = nk_launch_game_data_root_status(empty_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_MISSING);
    assert(strstr(reason, "tests/fixtures/pspdev_phase5") != NULL);
    assert(resolved[0] == '\0');

    /* e. The runtime root holds the data root, and nothing is staged. */
    make_catalog_data_root(runtime_root, "pspdev-phase5-v1");
    make_game(&g, "");
    snprintf(g.title_id, sizeof(g.title_id), "pspdev-phase5-v1");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST00005");
    status = nk_launch_game_data_root_status(runtime_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_READY);
    assert(launch_path_ends_with(resolved, "tests/fixtures/pspdev_phase5"));

    /* f. The staged prepared root holds the data root. The runtime root is
     * empty, so only the prepared-root branch can produce READY. */
    make_catalog_data_root(prepared_root, "pspdev-phase5-v1");
    make_game(&g, "");
    snprintf(g.title_id, sizeof(g.title_id), "pspdev-phase5-v1");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST00005");
    g.assets_staged = true;
    assert(strlen(prepared_root) < sizeof(g.prepared_root));
    memcpy(g.prepared_root, prepared_root, strlen(prepared_root) + 1);
    status = nk_launch_game_data_root_status(empty_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_READY);
    assert(launch_path_ends_with(resolved, "tests/fixtures/pspdev_phase5"));

    /* g. Only the extracted disc folder holds the data root:
     * <iso dir>/EXTRACTED/PSP_GAME/USRDIR/tests/fixtures/pspdev_phase5. The runtime
     * root is empty and nothing is staged. */
    assert(nk_platform_mkdir_p(iso_data_root));
    write_file(iso_path, "iso");
    assert(strlen(iso_path) < NK_MAX_PATH);
    make_game(&g, iso_path);
    snprintf(g.title_id, sizeof(g.title_id), "pspdev-phase5-v1");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST00005");
    status = nk_launch_game_data_root_status(empty_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_READY);
    assert(launch_path_ends_with(resolved, "tests/fixtures/pspdev_phase5"));

    /* h. Passing NULL output buffers resolves status safely without writing buffers. */
    make_game(&g, "");
    snprintf(g.title_id, sizeof(g.title_id), "pspdev-phase5-v1");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST00005");
    status = nk_launch_game_data_root_status(runtime_root, &g, NULL, 0, NULL, 0);
    assert(status == NK_LAUNCH_DATA_ROOT_READY);

    /* i. NULL or empty runtime_root falls back safely to default root. */
    make_game(&g, "");
    snprintf(g.title_id, sizeof(g.title_id), "showcase-scene-v1");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST00007");
    status = nk_launch_game_data_root_status(NULL, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_NOT_REQUIRED);
    status = nk_launch_game_data_root_status("", &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_NOT_REQUIRED);

    /* j. Experimental profile query for missing experimental title returns INVALID. */
    make_game(&g, "");
    g.is_experimental = true;
    snprintf(g.title_id, sizeof(g.title_id), "experimental-nonexistent");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST99998");
    status = nk_launch_game_data_root_status(empty_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_INVALID);
    assert(strlen(reason) > 0);

    /* k. Experimental profile query for existing experimental title returns READY. */
    char exp_data_dir[NK_MAX_PATH * 4];
    char exp_prof_file[NK_MAX_PATH * 4];
    char exp_prof_dir[NK_MAX_PATH * 4];
    char exp_prof_root[NK_MAX_PATH * 4];
    char exp_prof_json[2048];
    const char *exp_hash = "0000000000000000000000000000000000000000000000000000000000000000";

    launch_join_path(exp_data_dir, sizeof(exp_data_dir), runtime_root, sep, "data");
    assert(nk_platform_mkdir_p(exp_data_dir));
    launch_join_path(exp_prof_root, sizeof(exp_prof_root), runtime_root, sep, "experimental");
    launch_join_path(exp_prof_dir, sizeof(exp_prof_dir), exp_prof_root, sep, "TEST99997");
    assert(nk_platform_mkdir_p(exp_prof_dir));
    launch_join_path(exp_prof_file, sizeof(exp_prof_file), exp_prof_dir, sep, "profile.json");

    int exp_len = snprintf(exp_prof_json, sizeof(exp_prof_json),
        "{\"schema_version\":1,\"manifest\":{\"schema_version\":1,"
        "\"id\":\"experimental-test99997\",\"game_name\":\"experimental-test99997\","
        "\"display_name\":\"Experimental Test\",\"kind\":\"retail\","
        "\"disc\":{\"id\":\"TEST99997\",\"region\":\"NA\","
        "\"revision_policy\":\"exact-disc-id\"},"
        "\"executable\":{\"base\":0,\"entry\":0,\"bss_metadata_source\":\"none\","
        "\"extra_executable_spans\":[]},\"modules\":[],"
        "\"filesystem\":{\"data_root\":\"data\",\"memory_stick_root\":\"savedata\","
        "\"device_prefixes\":[\"disc0:\",\"ms0:\"]},\"hle_profile\":\"generic\","
        "\"feature_requirements\":[],\"verification_profile\":\"experimental-unverified\"},"
        "\"input_identity\":{\"disc_id\":\"TEST99997\","
        "\"selected_executable\":\"PSP_GAME/SYSDIR/EBOOT.BIN\","
        "\"executable_sha256\":\"%s\",\"elf_sha256\":\"%s\"}}\n",
        exp_hash, exp_hash);
    assert(exp_len > 0 && (size_t)exp_len < sizeof(exp_prof_json));
    write_file(exp_prof_file, exp_prof_json);

    make_game(&g, "");
    g.is_experimental = true;
    snprintf(g.title_id, sizeof(g.title_id), "experimental-test99997");
    snprintf(g.disc_id, sizeof(g.disc_id), "TEST99997");
    snprintf(g.selected_executable, sizeof(g.selected_executable), "EBOOT.BIN");
    status = nk_launch_game_data_root_status(runtime_root, &g, resolved, sizeof(resolved),
                                             reason, sizeof(reason));
    assert(status == NK_LAUNCH_DATA_ROOT_READY);
    assert(launch_path_ends_with(resolved, "data"));

    /* Cleanup experimental profile files before directory tree cleanup. */
    assert(remove(exp_prof_file) == 0);
    assert(test_rmdir(exp_prof_dir) == 0);
    assert(test_rmdir(exp_prof_root) == 0);
    assert(test_rmdir(exp_data_dir) == 0);

    /* Cleanup, deepest first. Each removal asserts the directory was empty. */
    assert(remove(iso_path) == 0);
    launch_remove_data_root_tree(iso_usrdir, sep);
    launch_remove_empty_dir(iso_psp_game);
    launch_remove_empty_dir(iso_extracted);
    launch_remove_empty_dir(iso_dir);
    launch_remove_data_root_tree(runtime_root, sep);
    launch_remove_data_root_tree(prepared_root, sep);
    launch_remove_empty_dir(empty_root);
}

static void test_non_ascii_user_data_root(const char *base, char sep) {
    printf("[LAUNCH_TEST] Subtest 19: non-ASCII user-data root\n");
    fflush(stdout);

    char root[900];
    char probe_dir[1000];
    char probe_file[1100];
    char font_parent[1100];
    char font_dir[1200];
    char manifest[1300];
    char pgf[1400];
    snprintf(root, sizeof(root), "%s%c" NK_NONASCII_ROOT, base, sep);
    assert(nk_platform_mkdir_p(root));
    /* nk_launch probes a subdirectory of the save root, so create it here. */
    snprintf(probe_dir, sizeof(probe_dir), "%s%csaves" NK_NONASCII_ROOT, base, sep);
    assert(nk_platform_mkdir_p(probe_dir));

    /* The shared UTF-8 file primitives: create, read back, rename, remove.
     * Every one of these reaches a user-data path, so a narrow call here is
     * the defect #324 reports. */
    snprintf(probe_file, sizeof(probe_file), "%s%c" NK_NONASCII_LEAF, root, sep);
    write_file_utf8(probe_file, "non-ascii user data");
    FILE *readback = nk_fopen_utf8(probe_file, "rb");
    assert(readback != NULL);
    char observed[64] = "";
    size_t got = fread(observed, 1, sizeof(observed) - 1, readback);
    assert(got == strlen("non-ascii user data"));
    assert(fclose(readback) == 0);
    assert(strcmp(observed, "non-ascii user data") == 0);

    char renamed[1200];
    snprintf(renamed, sizeof(renamed), "%s%c" NK_NONASCII_LEAF ".renamed", root, sep);
    assert(nk_rename_utf8(probe_file, renamed) == 0);
    assert(!nk_platform_file_exists(probe_file));
    assert(nk_platform_file_exists(renamed));
    assert(nk_remove_utf8(renamed) == 0);
    assert(!nk_platform_file_exists(renamed));
    /* Removing what is not there fails rather than claiming success. */
    assert(nk_remove_utf8(renamed) != 0);

    /* nk_launch's writability probe: an entire session must resolve a
     * memstick root below a non-ASCII prepared root, because ensure_writable_dir
     * both creates and removes a probe file there. */
    const char *unicode_name = "display-smoke";
    char runtime_dir[1000];
    char runtime_exe[1100];
    char runtime_img[1200];
    snprintf(runtime_dir, sizeof(runtime_dir), "%s%cbuild%c%s", root, sep, sep,
             unicode_name);
    assert(nk_platform_mkdir_p(runtime_dir));
    snprintf(runtime_exe, sizeof(runtime_exe), "%s%c%s", runtime_dir, sep, unicode_name);
    snprintf(runtime_img, sizeof(runtime_img), "%s%c%s_image.bin", runtime_dir, sep,
             unicode_name);
    write_file_utf8(runtime_exe, "binary");
    write_file_utf8(runtime_img, "image");

    NkGameEntry unicode_game;
    NkLaunchSession unicode_session;
    make_game(&unicode_game, "");
    snprintf(unicode_game.disc_id, sizeof(unicode_game.disc_id), "TEST00006");
    snprintf(unicode_game.title_id, sizeof(unicode_game.title_id), "display-smoke-v1");
    make_catalog_data_root(root, unicode_game.title_id);
    assert(strlen(root) < sizeof(unicode_game.prepared_root));
    memcpy(unicode_game.prepared_root, root, strlen(root) + 1);
    unicode_game.assets_staged = true;
    char staged_xbdata[1100];
    snprintf(staged_xbdata, sizeof(staged_xbdata), "%s%cxbdata", root, sep);
    assert(nk_platform_mkdir_p(staged_xbdata));
    char staged_eboot[1100];
    snprintf(staged_eboot, sizeof(staged_eboot), "%s%cEBOOT.BIN", root, sep);
    /* The staged image is validated against the selected title's own catalog
     * addresses, so it is written at that title's declared base/entry. */
    NkTitleEntrySnapshot unicode_entry_snapshot = {0};
    const NkTitleEntry *unicode_entry = lookup_title_snapshot(
        unicode_game.title_id, &unicode_entry_snapshot);
    assert(unicode_entry != NULL);
    write_valid_elf(staged_eboot, unicode_entry->executable_base,
                    unicode_entry->run_entry);
    nk_title_catalog_snapshot_release(&unicode_entry_snapshot);

    NkResult unicode_result =
        nk_launch_prepare_session(&unicode_session, &unicode_game, root);
    if (unicode_result != NK_OK) {
        printf("[LAUNCH_TEST] unicode prepare failed: [%s]",
               unicode_session.last_error);
        fflush(stdout);
    }
    assert(unicode_result == NK_OK);
    assert(unicode_session.memstick_root[0] != '\0');
    assert(strstr(unicode_session.memstick_root, NK_NONASCII_ROOT) != NULL);
    assert(nk_platform_dir_exists(unicode_session.memstick_root));

    /* Audit 2026-11-17 (F-8fbc6b7c): a wrapper's SR_MEMSTICK naming a folder outside the ANSI
     * code page is read whole. The narrow getenv gave the code-page bytes, which no UTF-8 path
     * reader accepts, so the launch stopped with "SR_MEMSTICK is set but is not a writable
     * directory". */
    {
        char forced_stick[1000];
        char expected_stick[NK_MAX_PATH];
        bool had_stick;
        char *old_stick = capture_environment_value("SR_MEMSTICK", &had_stick);
        snprintf(forced_stick, sizeof(forced_stick), "%s%cforced_" NK_NONASCII_ROOT, base, sep);
        assert(nk_platform_mkdir_p(forced_stick));
        assert(nk_platform_absolute_path(forced_stick, expected_stick, sizeof(expected_stick)));
        set_environment_utf8("SR_MEMSTICK", forced_stick);
        static NkLaunchSession forced_session;
        NkResult forced_result =
            nk_launch_prepare_session(&forced_session, &unicode_game, root);
        restore_environment_value("SR_MEMSTICK", old_stick, had_stick);
        free(old_stick);
        if (forced_result != NK_OK) {
            printf("[LAUNCH_TEST] non-ASCII SR_MEMSTICK refused: [%s]\n",
                   forced_session.last_error);
        }
        assert(forced_result == NK_OK);
        assert(strcmp(forced_session.memstick_root, expected_stick) == 0);
        remove_dir_utf8(forced_stick);
    }

    /* The font cache open: the cache lives at <user_data>/fonts/v2, so its
     * manifest read is another user-data narrow open (#324). */
    snprintf(font_parent, sizeof(font_parent), "%s%cfonts", root, sep);
    assert(nk_platform_mkdir_p(font_parent));
    snprintf(font_dir, sizeof(font_dir), "%s%cv2", font_parent, sep);
    assert(nk_platform_mkdir_p(font_dir));
    /* A malformed manifest is enough to prove the file was OPENED: the
     * "malformed JSON" verdict is only reachable after a successful read,
     * while an unopenable path reports "unreadable". */
    snprintf(manifest, sizeof(manifest), "%s%cmanifest.json", font_dir, sep);
    write_file_utf8(manifest, "{ this is not json");
    char font_message[512] = "";
    NkFontStatus font_status = nk_font_check_cache(root, font_message,
                                                   sizeof(font_message));
    assert(font_status == NK_FONT_STATUS_INVALID);
    assert(!strcmp(font_message, "The list of your imported fonts is damaged. Select Remove "
                                 "imported fonts, then import them again."));
    FILE *cache = nk_fopen_utf8(manifest, "rb");
    assert(cache && nk_font_check_cache_latin_index_file(root, 0, cache, font_message,
                                                        sizeof(font_message)) ==
                    NK_FONT_SLOT_CHECK_MANIFEST_INVALID);
    assert(fclose(cache) == 0);
    assert(strstr(font_message, "is malformed") != NULL);
    assert(strstr(font_message, "unreadable") == NULL);
    snprintf(pgf, sizeof(pgf), "%s%cnkjpn.pgf", font_dir, sep);
    /* A 16-byte file, shorter than the reader's 392-byte base header. The reader's
     * "truncated" refusal is only reachable once the non-ASCII path was opened, so it
     * distinguishes a successful open from the "cannot open the file" verdict a narrow
     * fopen produces. */
    static const uint8_t pgf_header[16] = {
        0x00, 0x00, 0x10, 0x00, 'N', 'O', 'P', 'E',
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    write_bytes(pgf, pgf_header, sizeof(pgf_header));
    uint64_t pgf_size = 0;
    char pgf_sha[65] = "";
    char pgf_error[256] = "";
    assert(!nk_font_validate_pgf(pgf, &pgf_size, pgf_sha, pgf_error,
                                 sizeof(pgf_error)));
    assert(strstr(pgf_error, "cannot open the file") == NULL);
    assert(strstr(pgf_error, "truncated") != NULL);

    /* The key file lives under the same per-user root. A malformed key file
     * is enough to prove it was OPENED: "no key file at" is the verdict an
     * unopenable path produces, and it must not appear for an existing file. */
    {
        char key_path[1300];
        char key_error[256] = "";
        snprintf(key_path, sizeof(key_path), "%s%ckeys.json", root, sep);
        write_file_utf8(key_path, "{ this is not json");
        NkKeystore *keystore = nk_keystore_create();
        assert(keystore != NULL);
        assert(nk_keystore_load_file(keystore, key_path, key_error,
                                     sizeof(key_error)) != 0);
        assert(strstr(key_error, "no key file at") == NULL);
        assert(strlen(key_error) > 0);
        nk_keystore_free(keystore);
        nk_remove_utf8(key_path);
    }

    nk_remove_utf8(staged_eboot);
    nk_remove_utf8(manifest);
    nk_remove_utf8(pgf);
    remove_dir_utf8(staged_xbdata);
    {
        char memstick[1200];
        snprintf(memstick, sizeof(memstick), "%s%cmemstick", root, sep);
        remove_dir_utf8(memstick);
    }
    remove_dir_utf8(font_dir);
    remove_dir_utf8(font_parent);
    nk_remove_utf8(runtime_img);
    nk_remove_utf8(runtime_exe);
    remove_dir_utf8(runtime_dir);
    {
        char build_dir[1000];
        snprintf(build_dir, sizeof(build_dir), "%s%cbuild", root, sep);
        remove_dir_utf8(build_dir);
    }
    remove_dir_utf8(root);
    remove_dir_utf8(probe_dir);
}

/* Read a whole small file into out; returns its length or -1. */
static long read_small_file(const char *path, char *out, size_t out_size) {
    FILE *f = nk_fopen_utf8(path, "rb");
    if (!f) return -1;
    size_t got = fread(out, 1, out_size - 1u, f);
    fclose(f);
    out[got] = '\0';
    return (long)got;
}

/* 22. A finished run's output is kept as game-<disc>-last.txt with a -prev
 * copy, and a long run keeps its tail from a whole line (#1303). */
static void test_keep_run_log(const char *base, char sep) {
    printf("[LAUNCH_TEST] Subtest 22: a finished run's output is kept in the logs folder\n");
    fflush(stdout);
    char events[700];
    char log_dir[700];
    char last[800];
    char prev[800];
    char part[800];
    char kept[800];
    char text[4096];
    snprintf(events, sizeof(events), "%s%crun-log.events", base, sep);
    snprintf(log_dir, sizeof(log_dir), "%s%crun-logs", base, sep);
    snprintf(last, sizeof(last), "%s%cgame-TEST00001-last.txt", log_dir, sep);
    snprintf(prev, sizeof(prev), "%s%cgame-TEST00001-prev.txt", log_dir, sep);
    snprintf(part, sizeof(part), "%s%cgame-TEST00001-last.txt.part", log_dir, sep);
    remove(last);
    remove(prev);

    /* The first run is copied unchanged; the events file stays as it was. */
    static const char first_run[] = "BOOT_EVENT phase=window_ready\nfirst run line\n";
    write_file(events, first_run);
    assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept)));
    assert(strcmp(kept, last) == 0);
    assert(read_small_file(last, text, sizeof(text)) == (long)strlen(first_run));
    assert(strcmp(text, first_run) == 0);
    assert(read_small_file(events, text, sizeof(text)) == (long)strlen(first_run));
    assert(!nk_platform_file_exists(prev));
    assert(!nk_platform_file_exists(part));

    /* The next run replaces -last and the first run becomes -prev. A run over
       the cap keeps its tail: the cut lands mid-line, so the kept text starts
       at the next whole line after a note saying how much was cut. */
    char second_run[1024];
    size_t used = 0;
    for (int i = 0; i < 40; i++) {
        used += (size_t)snprintf(second_run + used, sizeof(second_run) - used,
                                 "second run line %02d\n", i);
    }
    write_file(events, second_run);
    assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 100u, kept, sizeof(kept)));
    assert(read_small_file(prev, text, sizeof(text)) == (long)strlen(first_run));
    assert(strcmp(text, first_run) == 0);
    long kept_len = read_small_file(last, text, sizeof(text));
    assert(kept_len > 0);
    assert(strncmp(text, "[nakagawa] the first ", 21) == 0);
    const char *body = strchr(text, '\n');
    assert(body != NULL);
    body++;
    assert(strncmp(body, "second run line ", 16) == 0);
    assert(strlen(body) <= 100u);
    assert(strstr(body, "second run line 39\n") != NULL);
    assert(strcmp(body + strlen(body) - 19u, "second run line 39\n") == 0);
    {
        /* The note names what the file holds: the cut moved on to a whole line,
           so fewer than the cap's bytes are kept, and the two counts add up to
           the run. */
        unsigned long long cut_bytes = 0;
        unsigned long long kept_bytes = 0;
        assert(sscanf(text, "[nakagawa] the first %llu bytes of this run were cut; "
                            "the last %llu bytes are kept", &cut_bytes, &kept_bytes) == 2);
        assert(kept_bytes == (unsigned long long)strlen(body));
        assert(kept_bytes < 100u);
        assert(cut_bytes + kept_bytes == (unsigned long long)strlen(second_run));
    }
    assert(!nk_platform_file_exists(part));

    /* A third run drops the oldest copy. */
    write_file(events, "third run line\n");
    assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept)));
    assert(read_small_file(prev, text, sizeof(text)) == kept_len);
    assert(read_small_file(last, text, sizeof(text)) > 0);
    assert(strcmp(text, "third run line\n") == 0);

    /* A disc ID that is not a plain name, or a missing events file, keeps
       nothing and leaves the earlier copies alone. */
    assert(!nk_launch_keep_run_log_in(events, log_dir, "..", 1024u, kept, sizeof(kept)));
    assert(kept[0] == '\0');
    assert(!nk_launch_keep_run_log_in(events, log_dir, "ULUS/10000", 1024u, kept, sizeof(kept)));
    assert(!nk_launch_keep_run_log_in(events, log_dir, "", 1024u, kept, sizeof(kept)));
    remove(events);
    assert(!nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept)));
    assert(kept[0] == '\0');
    assert(read_small_file(last, text, sizeof(text)) > 0);
    assert(strcmp(text, "third run line\n") == 0);

    remove(last);
    remove(prev);
    {
        char lock_file[820];
        snprintf(lock_file, sizeof(lock_file), "%s.lock", last);
        remove(lock_file);
    }
    test_rmdir(log_dir);
}

/* The problem marks in the part a keep cuts stay in the kept log, whole and in order, before the
 * tail (#3404): the pause menu said that the report lists them. */
static void test_keep_run_log_marks(const char *base, char sep) {
#define MARK_LINE(kind, frame) "SR_MARK: problem=" kind " utc=2026-11-02T12:05:09Z run_ms=20000 " \
                               "vblank=" frame " mode=authentic\n"
    static char run[40000];
    static char text[40000];
    char events[700];
    char log_dir[700];
    char last[800];
    char prev[800];
    char kept[800];
    char lock_file[820];
    printf("[LAUNCH_TEST] Subtest 22b: a cut run keeps its problem marks\n");
    fflush(stdout);
    snprintf(events, sizeof(events), "%s%crun-marks.events", base, sep);
    snprintf(log_dir, sizeof(log_dir), "%s%crun-marks", base, sep);
    snprintf(last, sizeof(last), "%s%cgame-TEST00001-last.txt", log_dir, sep);
    snprintf(prev, sizeof(prev), "%s%cgame-TEST00001-prev.txt", log_dir, sep);

    /* One mark first, one across the 16 KiB the keep reads at a time, lines that only mention a
       mark or are too long to be one, a mark the cut lands in, and one in the kept tail. */
    size_t used = (size_t)snprintf(run, sizeof(run), "%sguest says %s", MARK_LINE("audio", "1"),
                                   MARK_LINE("other", "90"));
    used += (size_t)snprintf(run + used, sizeof(run) - used, "SR_MARK: problem=audio %0300d\n", 0);
    while (used < 16384u - 20u) run[used++] = 'x';
    run[used++] = '\n';
    used += (size_t)snprintf(run + used, sizeof(run) - used, "%s", MARK_LINE("video", "2"));
    assert(used > 16384u);
    used += (size_t)snprintf(run + used, sizeof(run) - used, "frame\n%s", MARK_LINE("input", "3"));
    const size_t cut = used;
    used += (size_t)snprintf(run + used, sizeof(run) - used, "tail\n%slast line\n",
                             MARK_LINE("other", "4"));
    write_file(events, run);
    assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", (uint64_t)(used - cut) + 10u,
                                     kept, sizeof(kept)));
    assert(read_small_file(last, text, sizeof(text)) > 0);
    static const char expected[] =
        "[nakagawa] problem marks in the cut part: 3; the last 3 are kept here\n"
        MARK_LINE("audio", "1") MARK_LINE("video", "2") MARK_LINE("input", "3")
        "tail\n" MARK_LINE("other", "4") "last line\n";
    const char *body = strchr(text, '\n');
    assert(strncmp(text, "[nakagawa] the first ", 21) == 0 && body != NULL);
    assert(strcmp(body + 1, expected) == 0);

    /* More marks than a cut keeps: the newest are kept, and the count says how many there were. */
    const unsigned marks = NK_LAUNCH_RUN_LOG_MARKS_MAX + 3u;
    used = 0;
    for (unsigned i = 0; i < marks; ++i) {
        used += (size_t)snprintf(run + used, sizeof(run) - used,
                                 "SR_MARK: problem=audio n=%u\r\n", i);
    }
    used += (size_t)snprintf(run + used, sizeof(run) - used, "0123456789\nend\n");
    write_file(events, run);
    assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 10u, kept, sizeof(kept)));
    assert(read_small_file(last, text, sizeof(text)) > 0);
    char line[120];
    snprintf(line, sizeof(line), "problem marks in the cut part: %u; the last %u are kept here\n",
             marks, NK_LAUNCH_RUN_LOG_MARKS_MAX);
    body = strstr(text, line);
    assert(body != NULL);
    body += strlen(line);
    for (unsigned i = 3u; i < marks; ++i) {
        int length = snprintf(line, sizeof(line), "SR_MARK: problem=audio n=%u\r\n", i);
        assert(strncmp(body, line, (size_t)length) == 0);
        body += length;
    }
    assert(strcmp(body, "end\n") == 0);

    remove(events);
    remove(last);
    remove(prev);
    snprintf(lock_file, sizeof(lock_file), "%s.lock", last);
    remove(lock_file);
    test_rmdir(log_dir);
#undef MARK_LINE
}

#if defined(NK_LAUNCH_TEST_SEAMS)
/* usleep left POSIX in 2008, the edition this file asks for (_POSIX_C_SOURCE above), so a call is
 * an implicit declaration: a warning in GCC 13, an error from GCC 14 on. nanosleep replaces it. */
static void run_log_test_nap(void) {
#if defined(_WIN32) || defined(_WIN64)
    Sleep(20);
#else
    const struct timespec nap = {0, 20L * 1000L * 1000L};
    (void)nanosleep(&nap, NULL);
#endif
}

/* Milliseconds on a clock that only goes forward. */
static uint64_t run_log_test_ms(void) {
#if defined(_WIN32) || defined(_WIN64)
    return (uint64_t)GetTickCount64();
#else
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
#endif
}

/* Wait up to 60 s for a child to write its marker; the order is set by the marker, the bound
   only turns a child that never got there into a failure. */
static bool run_log_wait_for_file(const char *path) {
    for (unsigned waited = 0; waited < 60000u; waited += 20u) {
        if (nk_platform_file_exists(path)) return true;
        run_log_test_nap();
    }
    return false;
}

static bool run_log_file_is(const char *path, const char *bytes) {
    char text[4096];
    return read_small_file(path, text, sizeof(text)) == (long)strlen(bytes) &&
           strcmp(text, bytes) == 0;
}

/* --keep-run-log-child <mode> <events> <log_dir> <marker>: one keep in a process of its own,
   exit 0 when it kept the log and 1 when it did not. "run" just keeps; "pause" writes the
   marker at the publish point and waits there to be killed; "hold" opens its staging file at
   the publish point, without delete sharing, until the keep returns; "identity-first",
   "identity-second" and "identity-both" fail that read of the staging file's identity. */
static const char *s_run_log_child_marker;
static FILE *s_run_log_child_stage;

static void run_log_child_seam(NkLaunchRunLogPoint point, const char *staged_path, void *ctx) {
    const char *mode = (const char *)ctx;
    if (point != NK_LAUNCH_RUN_LOG_PUBLISHING) return;
    if (strcmp(mode, "pause") == 0) {
        write_file(s_run_log_child_marker, "paused\n");
        for (;;) run_log_test_nap(); /* the parent kills this process here */
    }
    if (strcmp(mode, "hold") == 0) {
        s_run_log_child_stage = nk_fopen_utf8(staged_path, "rb");
        assert(s_run_log_child_stage != NULL);
    }
}

static int keep_run_log_child(const char *mode, const char *events, const char *log_dir,
                              const char *marker) {
    char kept[800];
    s_run_log_child_marker = marker;
    nk_launch_test_set_run_log_checkpoint(run_log_child_seam, (void *)mode);
    if (strcmp(mode, "identity-first") == 0) nk_launch_test_fail_run_log_identity_reads(1u);
    if (strcmp(mode, "identity-second") == 0) nk_launch_test_fail_run_log_identity_reads(2u);
    if (strcmp(mode, "identity-both") == 0) nk_launch_test_fail_run_log_identity_reads(3u);
    bool ok = nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept));
    if (s_run_log_child_stage) fclose(s_run_log_child_stage);
    return ok ? 0 : 1;
}

static void run_log_start_child(const char *self, const char *mode, const char *events,
                                const char *log_dir, const char *marker, const char *output,
                                NkProcessHandle *process) {
    const char *args[] = { self, "--keep-run-log-child", mode, events, log_dir, marker, NULL };
    remove(marker);
    if (output) remove(output);
    assert(nk_platform_spawn_process(self, args, NULL, NULL, output, process));
}

typedef struct {
    NkLaunchRunLogPoint point;  /* where the checkpoint acts */
    int action;                 /* RUN_LOG_* below */
    const char *path;           /* TAKE: where the staging file goes; NESTED, CHILD: run B's
                                   events; OLD_BUILD: the old build's staging file; REPLACE:
                                   the file moved over the staging file */
    const char *log_dir;
    const char *self;           /* CHILD: this test program */
    const char *output;         /* CHILD: where run B's stdout and stderr go */
    const char *marker;         /* CHILD: run B's marker (its mode writes none) */
    bool other_kept;            /* NESTED: run B kept its log */
    uint64_t other_ms;          /* NESTED: how long run B's keep took */
    int child_exit;             /* CHILD: run B's exit code */
    int calls;
} RunLogSeam;

enum {
    RUN_LOG_TAKE_STAGE,
    RUN_LOG_NESTED_KEEP,
    RUN_LOG_CHILD_KEEP,
    RUN_LOG_OLD_BUILD,
    RUN_LOG_REPLACE_STAGE,
    RUN_LOG_APPEND,
    RUN_LOG_TRUNCATE,
    RUN_LOG_COUNT
};

static void run_log_seam(NkLaunchRunLogPoint point, const char *staged_path, void *ctx) {
    RunLogSeam *seam = (RunLogSeam *)ctx;
    if (point != seam->point) return;
    seam->calls++;
    if (seam->action == RUN_LOG_COUNT) return;
    /* Act once: a keep started here passes this checkpoint too. */
    nk_launch_test_set_run_log_checkpoint(NULL, NULL);
    if (seam->action == RUN_LOG_APPEND) {
        FILE *file = nk_fopen_utf8(seam->path, "ab");
        assert(file && fputs("later\n", file) >= 0 && fclose(file) == 0);
    } else if (seam->action == RUN_LOG_TRUNCATE) {
        FILE *file = nk_fopen_utf8(seam->path, "wb");
        assert(file && nk_fseek64(file, 89999, SEEK_SET) == 0);
        assert(fputc(0, file) == 0 && fclose(file) == 0);
    } else if (seam->action == RUN_LOG_TAKE_STAGE) {
        /* Something takes the staging file away, so the move to -last is refused. */
        assert(nk_rename_utf8(staged_path, seam->path) == 0);
    } else if (seam->action == RUN_LOG_NESTED_KEEP) {
        /* Run B of the same disc ends, in this process, while run A has moved -last aside. */
        char kept[800];
        uint64_t start = run_log_test_ms();
        seam->other_kept = nk_launch_keep_run_log_in(seam->path, seam->log_dir, "TEST00001",
                                                     1024u, kept, sizeof(kept));
        seam->other_ms = run_log_test_ms() - start;
    } else if (seam->action == RUN_LOG_CHILD_KEEP) {
        /* Run B, a process of its own, keeps while run A holds the lock, and has ended before
           A goes on: what B did, it did against the held lock. */
        NkProcessHandle child;
        run_log_start_child(seam->self, "run", seam->path, seam->log_dir, seam->marker,
                            seam->output, &child);
        seam->child_exit = nk_platform_wait_process(&child, 60000);
        nk_platform_close_process(&child);
    } else if (seam->action == RUN_LOG_OLD_BUILD) {
        /* A build from before #4450 stages its own run under the name it always used. */
        write_file(seam->path, "old build line\n");
    } else {
        /* Something puts another file where the staging file was. */
        write_file(seam->path, "replacing line\n");
        assert(nk_rename_utf8(seam->path, staged_path) == 0);
    }
}
#endif

/* 22b. Keeping a run's log never loses an earlier one or another run's, a keep of a disc
 * whose logs another keep holds fails at once instead of waiting, only bytes this keep wrote
 * are published, and a keep that was killed part way is finished by the next (#4450). */
static void test_keep_run_log_publish_safety(const char *self, const char *base, char sep) {
    printf("[LAUNCH_TEST] Subtest 22b: a failed or overlapping keep loses no run log\n");
    fflush(stdout);
#if defined(NK_LAUNCH_TEST_SEAMS)
    char events[700];
    char other_events[700];
    char log_dir[700];
    char last[800];
    char prev[800];
    char part[820];
    char old_part[820];
    char held[820];
    char lock_file[820];
    char taken[800];
    char marker[800];
    char child_log[800];
    char kept[800];
    char report[4096];
    snprintf(events, sizeof(events), "%s%crun-log-safety.events", base, sep);
    snprintf(other_events, sizeof(other_events), "%s%crun-log-safety-other.events", base, sep);
    snprintf(log_dir, sizeof(log_dir), "%s%crun-logs-safety", base, sep);
    snprintf(last, sizeof(last), "%s%cgame-TEST00001-last.txt", log_dir, sep);
    snprintf(prev, sizeof(prev), "%s%cgame-TEST00001-prev.txt", log_dir, sep);
    snprintf(part, sizeof(part), "%s.next", last);
    snprintf(old_part, sizeof(old_part), "%s.part", last);
    snprintf(held, sizeof(held), "%s.held", prev);
    snprintf(lock_file, sizeof(lock_file), "%s.lock", last);
    snprintf(taken, sizeof(taken), "%s%ctaken-staging-file", base, sep);
    snprintf(marker, sizeof(marker), "%s%crun-log-child.marker", base, sep);
    snprintf(child_log, sizeof(child_log), "%s%crun-log-child.out", base, sep);
    static const char older_log[] = "older run line\n";
    static const char earlier_log[] = "earlier run line\n";
    static const char run_a[] = "run A line\n";
    static const char run_b[] = "run B line\n";
    static const char run_c[] = "run C line\n";
    bool published;

    /* #6210: neither the line search nor the copy can use bytes added after measurement. */
    RunLogSeam change = {.point = NK_LAUNCH_RUN_LOG_MEASURED, .path = events};
    for (int i = 0; i < 3; ++i) {
        FILE *file = nk_fopen_utf8(events, "wb");
        assert(file && nk_fseek64(file, 131072, SEEK_SET) == 0);
        assert(fputs(i == 1 ? "\nok" : "end", file) >= 0 && fclose(file) == 0);
        change.action = i == 2 ? RUN_LOG_TRUNCATE : RUN_LOG_APPEND;
        nk_launch_test_set_run_log_checkpoint(run_log_seam, &change);
        published = nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 65536u, kept, sizeof(kept));
        assert(change.calls == i + 1 && published == (i != 2));
        assert(read_small_file(last, report, sizeof(report)) > 0);
        assert(strstr(report, i == 0 ? "last 0 bytes are kept\n" : "last 2 bytes are kept\nok"));
        assert(!strstr(report, "later"));
    }

    write_file(events, "names run line\n");
    /* 0. Every log folder that fitted before #4450 still fits: a -last path that leaves
       exactly the room of the old ".part" suffix in NK_MAX_PATH gets as far as the folder
       (here the events file, so nothing is made), and one byte more is refused as before. */
    {
        static const char name[] = "game-TEST00001-last.txt";
        char long_dir[NK_MAX_PATH + 8];
        size_t fits = (size_t)NK_MAX_PATH - 1u - strlen(".part") - 1u - strlen(name);
        int w = snprintf(long_dir, sizeof(long_dir), "%s%c", events, sep);
        assert(w > 0 && (size_t)w < fits);
        memset(long_dir + w, 'd', fits - (size_t)w);
        long_dir[fits] = '\0';
        RunLogSeam named = { NK_LAUNCH_RUN_LOG_NAMED, RUN_LOG_COUNT, NULL, NULL, NULL, NULL, NULL,
                             false, 0, 0, 0 };
        nk_launch_test_set_run_log_checkpoint(run_log_seam, &named);
        assert(!nk_launch_keep_run_log_in(events, long_dir, "TEST00001", 1024u, kept,
                                          sizeof(kept)));
        assert(named.calls == 1);
        long_dir[fits] = 'd';
        long_dir[fits + 1u] = '\0';
        assert(!nk_launch_keep_run_log_in(events, long_dir, "TEST00001", 1024u, kept,
                                          sizeof(kept)));
        nk_launch_test_set_run_log_checkpoint(NULL, NULL);
        assert(named.calls == 1);
    }

    /* 1. The publish fails after the earlier -last was moved aside: both earlier logs are
       back under their own names with their bytes, and nothing but the lock file is left. */
    assert(nk_platform_mkdir_p(log_dir));
    write_file(prev, older_log);
    write_file(last, earlier_log);
    write_file(events, "failed publish run line\n");
    RunLogSeam fail_seam = { NK_LAUNCH_RUN_LOG_PUBLISHING, RUN_LOG_TAKE_STAGE, taken, log_dir,
                             NULL, NULL, NULL, false, 0, 0, 0 };
    nk_launch_test_set_run_log_checkpoint(run_log_seam, &fail_seam);
    published = nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept));
    nk_launch_test_set_run_log_checkpoint(NULL, NULL);
    assert(fail_seam.calls == 1);
    assert(!published);
    assert(kept[0] == '\0');
    assert(run_log_file_is(last, earlier_log));
    assert(run_log_file_is(prev, older_log));
    assert(nk_remove_utf8(taken) == 0);

    /* 2. Run B of the same disc ends while run A has moved -last aside. Each run that says
       it kept its log has it among the two kept logs; B, which cannot have the game's logs
       then, says at once that it kept nothing (it does not wait: the launcher's window
       thread calls this), so its caller keeps its output. */
    write_file(events, run_a);
    write_file(other_events, run_b);
    RunLogSeam overlap_seam = { NK_LAUNCH_RUN_LOG_PUBLISHING, RUN_LOG_NESTED_KEEP, other_events,
                                log_dir, NULL, NULL, NULL, false, 0, 0, 0 };
    nk_launch_test_set_run_log_checkpoint(run_log_seam, &overlap_seam);
    published = nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept));
    nk_launch_test_set_run_log_checkpoint(NULL, NULL);
    assert(overlap_seam.calls == 1);
    assert(published);
    assert(!overlap_seam.other_kept ||
           run_log_file_is(last, run_b) || run_log_file_is(prev, run_b));
    assert(!overlap_seam.other_kept);
    /* Well under the 10 s a waiting keep took; a refused lock takes no time at all. */
    assert(overlap_seam.other_ms < 5000u);
    assert(run_log_file_is(last, run_a));
    assert(run_log_file_is(prev, earlier_log));
    assert(run_log_file_is(other_events, run_b));
    assert(!nk_platform_file_exists(part));
    assert(!nk_platform_file_exists(held));

    /* 3. A build from before #4450 stages its run as -last.txt.part while this keep is
       about to publish: this keep publishes its own bytes, never the old build's. */
    write_file(events, run_c);
    RunLogSeam old_seam = { NK_LAUNCH_RUN_LOG_PUBLISHING, RUN_LOG_OLD_BUILD, old_part, log_dir,
                            NULL, NULL, NULL, false, 0, 0, 0 };
    nk_launch_test_set_run_log_checkpoint(run_log_seam, &old_seam);
    published = nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept));
    nk_launch_test_set_run_log_checkpoint(NULL, NULL);
    assert(old_seam.calls == 1);
    assert(published);
    assert(run_log_file_is(last, run_c));
    assert(run_log_file_is(prev, run_a));
    assert(run_log_file_is(old_part, "old build line\n"));
    assert(nk_remove_utf8(old_part) == 0);

    /* 4. Another file is put where the staging file was: it is not the file this keep wrote,
       so it is not published (nor removed), and both earlier logs are back. */
    write_file(events, run_b);
    RunLogSeam replace_seam = { NK_LAUNCH_RUN_LOG_PUBLISHING, RUN_LOG_REPLACE_STAGE, taken,
                                log_dir, NULL, NULL, NULL, false, 0, 0, 0 };
    nk_launch_test_set_run_log_checkpoint(run_log_seam, &replace_seam);
    published = nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept));
    nk_launch_test_set_run_log_checkpoint(NULL, NULL);
    assert(replace_seam.calls == 1);
    assert(!published);
    assert(run_log_file_is(last, run_c));
    assert(run_log_file_is(prev, run_a));
    assert(run_log_file_is(part, "replacing line\n"));
    assert(nk_remove_utf8(part) == 0);

    /* 5. Run B, a process of its own, keeps while run A holds the game's logs. B has ended
       before A goes on, with a failure that names the busy lock: B tried the lock while A
       held it and did not wait for it. A then keeps its own log. */
    write_file(events, run_a);
    write_file(other_events, run_b);
    RunLogSeam child_seam = { NK_LAUNCH_RUN_LOG_PUBLISHING, RUN_LOG_CHILD_KEEP, other_events,
                              log_dir, self, child_log, marker, false, 0, -2, 0 };
    nk_launch_test_set_run_log_checkpoint(run_log_seam, &child_seam);
    published = nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept));
    nk_launch_test_set_run_log_checkpoint(NULL, NULL);
    assert(child_seam.calls == 1);
    assert(child_seam.child_exit == 1);
    assert(read_small_file(child_log, report, sizeof(report)) >= 0);
    assert(strstr(report, "[nakagawa] RUN_LOG_BUSY: ") != NULL);
    assert(published);
    assert(run_log_file_is(last, run_a));
    assert(run_log_file_is(prev, run_c));
    assert(run_log_file_is(other_events, run_b));
    remove(child_log);

    /* 6. A keep is killed with the earlier -prev set aside and the earlier -last at -prev.
       While it lives, another keep of the disc fails and changes nothing; once it is gone the
       OS has let go of its lock, and the next keep puts both earlier logs back first and
       then keeps its own as usual. */
    NkProcessHandle paused;
    write_file(prev, older_log);
    write_file(last, earlier_log);
    write_file(other_events, "killed keep line\n");
    run_log_start_child(self, "pause", other_events, log_dir, marker, NULL, &paused);
    assert(run_log_wait_for_file(marker));
    assert(!nk_platform_file_exists(last));
    assert(run_log_file_is(prev, earlier_log));
    assert(run_log_file_is(held, older_log));
    write_file(events, run_a);
    assert(!nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept)));
    assert(!nk_platform_file_exists(last));
    assert(run_log_file_is(held, older_log));
    nk_platform_terminate_process(&paused);
    nk_platform_close_process(&paused);
    assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept)));
    assert(run_log_file_is(last, run_a));
    assert(run_log_file_is(prev, earlier_log));
    assert(!nk_platform_file_exists(part));
    assert(!nk_platform_file_exists(held));

    /* 7. The same with -last the only earlier log: the killed keep moved it to -prev and set
       nothing aside. The next keep, which itself keeps nothing (its run left no output),
       still puts -last back. */
    assert(nk_remove_utf8(prev) == 0);
    write_file(last, earlier_log);
    run_log_start_child(self, "pause", other_events, log_dir, marker, NULL, &paused);
    assert(run_log_wait_for_file(marker));
    assert(!nk_platform_file_exists(last));
    assert(run_log_file_is(prev, earlier_log));
    assert(!nk_platform_file_exists(held));
    nk_platform_terminate_process(&paused);
    nk_platform_close_process(&paused);
    remove(events);
    assert(!nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept)));
    assert(run_log_file_is(last, earlier_log));
    assert(!nk_platform_file_exists(prev));
    write_file(events, run_a);
    assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept, sizeof(kept)));
    assert(run_log_file_is(last, run_a));
    assert(run_log_file_is(prev, earlier_log));
    assert(!nk_platform_file_exists(part));

    /* 8. A reader holds the staging file open without delete sharing, so neither the publish
       nor the removal can happen: the earlier logs are put back, the file left is named, and
       the next keep replaces it. */
#if defined(_WIN32) || defined(_WIN64)
    {
        NkProcessHandle holder;
        static const char held_run[] = "held staging line\n";
        write_file(prev, older_log);
        write_file(last, earlier_log);
        write_file(other_events, held_run);
        run_log_start_child(self, "hold", other_events, log_dir, marker, child_log, &holder);
        assert(nk_platform_wait_process(&holder, 60000) == 1);
        nk_platform_close_process(&holder);
        assert(run_log_file_is(last, earlier_log));
        assert(run_log_file_is(prev, older_log));
        assert(run_log_file_is(part, held_run));
        assert(read_small_file(child_log, report, sizeof(report)) >= 0);
        assert(strstr(report, "[nakagawa] RUN_LOG_PART_LEFT: ") != NULL);
        assert(strstr(report, part) != NULL);
        write_file(events, run_a);
        assert(nk_launch_keep_run_log_in(events, log_dir, "TEST00001", 1024u, kept,
                                         sizeof(kept)));
        assert(run_log_file_is(last, run_a));
        assert(run_log_file_is(prev, earlier_log));
        assert(!nk_platform_file_exists(part));
        remove(child_log);
    }
#else
    printf("[LAUNCH_TEST] Subtest 22b leg 8: NOT_RUN (POSIX lets a file another process "
           "holds open be renamed and removed, so the staging file cannot be stranded)\n");
#endif
    /* 9. The staging file's file number cannot be read, so the keep cannot tell whether the
       file it would publish is the one it wrote: nothing is published, both earlier logs
       stay, and no staging file is left. */
    write_file(events, run_b);
    static const char *const identity_modes[] = {"identity-first", "identity-second", "identity-both"};
    for (size_t i = 0; i < sizeof(identity_modes) / sizeof(identity_modes[0]); i++) {
        NkProcessHandle reader;
        run_log_start_child(self, identity_modes[i], events, log_dir, marker, child_log, &reader);
        assert(nk_platform_wait_process(&reader, 60000) == 1);
        nk_platform_close_process(&reader);
        assert(read_small_file(child_log, report, sizeof(report)) >= 0);
        assert(strstr(report, "RUN_LOG_STAGE_UNKNOWN:") != NULL);
        assert(run_log_file_is(last, run_a));
        assert(run_log_file_is(prev, earlier_log));
        assert(!nk_platform_file_exists(part));
        printf("[LAUNCH_TEST] %s: RUN_LOG_STAGE_UNKNOWN and both earlier logs kept\n", identity_modes[i]);
    }

    /* 10. A folder at -last beside a real -prev is not a keep stopped part way: the keep
       (in a process of its own, to read what it says) refuses to replace the folder, says
       nothing of putting logs back, and -prev keeps its bytes. */
    {
        char inside[900];
        NkProcessHandle runner;
        assert(nk_remove_utf8(last) == 0);
        assert(nk_platform_mkdir_p(last));
        snprintf(inside, sizeof(inside), "%s%cinside", last, sep);
        write_file(inside, "not a log\n");
        write_file(other_events, run_b);
        run_log_start_child(self, "run", other_events, log_dir, marker, child_log, &runner);
        assert(nk_platform_wait_process(&runner, 60000) == 1);
        nk_platform_close_process(&runner);
        assert(read_small_file(child_log, report, sizeof(report)) >= 0);
        assert(strstr(report, "RUN_LOG_NOT_RESTORED") == NULL);
        assert(run_log_file_is(prev, earlier_log));
        assert(nk_platform_dir_exists(last));
        assert(!nk_platform_file_exists(part));
        assert(!nk_platform_file_exists(held));
        assert(nk_remove_utf8(inside) == 0);
        assert(test_rmdir(last) == 0);
        write_file(last, run_a);
        remove(child_log);
    }
#if !defined(_WIN32) && !defined(_WIN64)
    {
        /* The kept log has the permissions any log made in the folder has (the umask's). */
        struct stat kept_st;
        struct stat plain_st;
        char plain[800];
        snprintf(plain, sizeof(plain), "%s%cplain-file", log_dir, sep);
        write_file(plain, "plain\n");
        assert(stat(last, &kept_st) == 0 && stat(plain, &plain_st) == 0);
        assert((kept_st.st_mode & 0777) == (plain_st.st_mode & 0777));
        assert(nk_remove_utf8(plain) == 0);
    }
#endif
    assert(nk_remove_utf8(last) == 0);
    assert(nk_remove_utf8(prev) == 0);
    assert(nk_remove_utf8(lock_file) == 0);
    assert(test_rmdir(log_dir) == 0);  /* no staging or set-aside file is left */
    remove(marker);
    remove(events);
    remove(other_events);
#else
    (void)self;
    (void)base;
    (void)sep;
    printf("[LAUNCH_TEST] Subtest 22b: NOT_RUN (built without NK_LAUNCH_TEST_SEAMS)\n");
#endif
}

/* 23. The runtime opens its window on its own display that contains the centre of
 * SR_LAUNCHER_DISPLAY_BOUNDS (sr_parse_display_bounds, sr_pick_display in recomp.h).
 * -1 is the primary display: a missing, malformed or off-screen value lands there. */
static void test_launcher_display_choice(void) {
    printf("[LAUNCH_TEST] Subtest 23: game window display from SR_LAUNCHER_DISPLAY_BOUNDS\n");
    fflush(stdout);
    /* Two displays: the primary, then a larger one to its right whose top edge is higher. */
    static const int two[] = { 0, 0, 1920, 1080,   1920, -200, 2560, 1440 };
    int b[4];

    assert(sr_parse_display_bounds("1920,-200,2560,1440", b));
    assert(b[0] == 1920 && b[1] == -200 && b[2] == 2560 && b[3] == 1440);
    assert(sr_pick_display(b, two, 2) == 1);
    assert(sr_parse_display_bounds("0,0,1920,1080", b));
    assert(sr_pick_display(b, two, 2) == 0);
    /* The same layout enumerated the other way round: the match follows the bounds. */
    {
        static const int swapped[] = { 1920, -200, 2560, 1440,   0, 0, 1920, 1080 };
        assert(sr_parse_display_bounds("1920,-200,2560,1440", b));
        assert(sr_pick_display(b, swapped, 2) == 0);
        assert(sr_parse_display_bounds("0,0,1920,1080", b));
        assert(sr_pick_display(b, swapped, 2) == 1);
    }
    /* The other process may see slightly different bounds (scaling, a taskbar): only the
     * centre matters. A display left of the primary has negative coordinates. */
    assert(sr_parse_display_bounds("1900,-180,2600,1400", b));
    assert(sr_pick_display(b, two, 2) == 1);
    {
        static const int left[] = { 0, 0, 1920, 1080,   -1280, 0, 1280, 1024 };
        assert(sr_parse_display_bounds("-1280,0,1280,1024", b));
        assert(sr_pick_display(b, left, 2) == 1);
    }
    /* Right and bottom edges are exclusive: a centre on x = 1920 is the second display's. */
    assert(sr_parse_display_bounds("1820,0,200,100", b));
    assert(sr_pick_display(b, two, 2) == 1);

    /* Missing or malformed values do not parse; the runtime reports them and uses the primary. */
    static const char *const malformed[] = {
        "", "1920", "1920,0,2560", "1920,0,2560,1440,5", "1920,0,2560,1440,",
        "a,b,c,d", "1920, 0,2560,1440", " 1920,0,2560,1440", "1920,0,2560,1440 ",
        "+1920,0,2560,1440", "1920,0,0,1440", "1920,0,2560,0", "1920,0,-2560,1440",
        "-,0,1,1", "1,,1,1", "1234567890,0,1,1", "1920;0;2560;1440", "0x10,0,1,1",
    };
    assert(!sr_parse_display_bounds(NULL, b));
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        if (sr_parse_display_bounds(malformed[i], b)) {
            fprintf(stderr, "[LAUNCH_TEST] accepted malformed bounds '%s'\n", malformed[i]);
            assert(0);
        }
    }
    assert(!sr_parse_display_bounds("1,1,1,1", NULL));

    /* Off-screen: no display contains the centre (a display since unplugged). */
    assert(sr_parse_display_bounds("5000,5000,1920,1080", b));
    assert(sr_pick_display(b, two, 2) == -1);
    assert(sr_parse_display_bounds("-3000,0,1920,1080", b));
    assert(sr_pick_display(b, two, 2) == -1);
    /* No displays, or a display whose bounds could not be read (left zero), never match. */
    assert(sr_parse_display_bounds("0,0,1920,1080", b));
    assert(sr_pick_display(b, two, 0) == -1);
    assert(sr_pick_display(b, NULL, 2) == -1);
    assert(sr_pick_display(NULL, two, 2) == -1);
    {
        static const int unread[] = { 0, 0, 0, 0,   0, 0, 1920, 1080 };
        assert(sr_pick_display(b, unread, 2) == 1);
    }
}

/* F-5eb8ea69: the program's Memory Stick folder is named as picked, not after a
   link's target. Failing before (POSIX): the picked path went through realpath, so
   a folder Cool linked to cool-v2 was named cool-v2, and a linked EBOOT.PBP named
   the folder its target sits in. Windows (a junction) named it Cool already. */
static void test_homebrew_folder_named_as_picked(const char *base) {
    printf("[LAUNCH_TEST] Homebrew folder named as picked through a link\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    char game[700], target[700], link_path[800], pbp[900], name[128], problem[512];
    snprintf(game, sizeof(game), "%s%chb-picked%cGAME", base, sep, sep);
    snprintf(target, sizeof(target), "%s%chb-picked%ccool-v2", base, sep, sep);
    snprintf(link_path, sizeof(link_path), "%s%cCool", game, sep);
    assert(nk_platform_mkdir_p(game));
    assert(nk_platform_mkdir_p(target));
    snprintf(pbp, sizeof(pbp), "%s%cEBOOT.PBP", target, sep);
    write_file(pbp, "PBP program");
    if (!nk_platform_dir_exists(link_path) && !make_folder_link(link_path, target)) {
        printf("SKIP: this host cannot make a folder link\n");
        return;
    }
    snprintf(pbp, sizeof(pbp), "%s%cEBOOT.PBP", link_path, sep);
    assert(nk_pbp_homebrew_folder_name(pbp, name, sizeof(name), problem, sizeof(problem)));
    assert(strcmp(name, "Cool") == 0);
    {
        /* A pick relative to the working folder keeps the name too. */
        char saved_cwd[1024];
        char relative[64];
        test_get_cwd(saved_cwd, sizeof(saved_cwd));
        test_set_cwd(game);
        snprintf(relative, sizeof(relative), "Cool%cEBOOT.PBP", sep);
        const bool named = nk_pbp_homebrew_folder_name(relative, name, sizeof(name), problem,
                                                       sizeof(problem));
        test_set_cwd(saved_cwd);
        assert(named);
        assert(strcmp(name, "Cool") == 0);
    }
#if !defined(_WIN32) && !defined(_WIN64)
    /* An EBOOT.PBP that is itself a link names the folder it was picked in. */
    char linked_folder[800], linked_pbp[900];
    snprintf(linked_folder, sizeof(linked_folder), "%s%cLinked", game, sep);
    assert(nk_platform_mkdir_p(linked_folder));
    snprintf(linked_pbp, sizeof(linked_pbp), "%s%cEBOOT.PBP", linked_folder, sep);
    snprintf(pbp, sizeof(pbp), "%s%cEBOOT.PBP", target, sep);
    if (!nk_platform_file_exists(linked_pbp)) assert(symlink(pbp, linked_pbp) == 0);
    assert(nk_pbp_homebrew_folder_name(linked_pbp, name, sizeof(name), problem,
                                       sizeof(problem)));
    assert(strcmp(name, "Linked") == 0);
#endif
}

/* The record text nk_memstick_layout_format writes for memstick_layout_sample (#2744). The exact
 * bytes are pinned: a later player reads them, and a version-1 reader must too. */
static const char k_memstick_sample_record[] =
    "{\n"
    "  \"schema_version\": 1,\n"
    "  \"layout\": \"shared-memory-stick\",\n"
    "  \"stick\": \"Memory Stick\",\n"
    "  \"state\": \"moving\",\n"
    "  \"written_by\": \"0.1.0\",\n"
    "  \"sources\": [\n"
    "    {\"slot\": \"ULUS99999\", \"status\": \"moved\", \"record\": "
    "\".nakagawa-migration/ULUS99999.json\"},\n"
    "    {\"slot\": \"XABC12345\", \"status\": \"pending\", \"reason\": "
    "\"MIGRATION_SOURCE_UNREADABLE\"},\n"
    "    {\"slot\": \"ULUS99999-backup-20261121\", \"status\": \"not-a-slot\"}\n"
    "  ]\n"
    "}\n";

/* A folder name in katakana (U+30BB U+30FC U+30D6), as UTF-8. */
static const char k_memstick_kana_slot[] = "\xe3\x82\xbb\xe3\x83\xbc\xe3\x83\x96";

static void memstick_layout_sample(NkMemstickLayout *layout) {
    char err[512];
    assert(nk_memstick_layout_init(layout, NK_MEMSTICK_STATE_MOVING, "0.1.0"));
    assert(nk_memstick_layout_put_source(layout, "ULUS99999", NK_MEMSTICK_SOURCE_MOVED,
                                         ".nakagawa-migration/ULUS99999.json", NULL,
                                         err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    assert(nk_memstick_layout_put_source(layout, "XABC12345", NK_MEMSTICK_SOURCE_PENDING, NULL,
                                         "MIGRATION_SOURCE_UNREADABLE", err, sizeof(err)) ==
           NK_MEMSTICK_LAYOUT_OK);
    assert(nk_memstick_layout_put_source(layout, "ULUS99999-backup-20261121",
                                         NK_MEMSTICK_SOURCE_NOT_A_SLOT, "", "", err,
                                         sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
}

/* Parse `text` and expect `want`, with `code` in the message. */
static void memstick_expect_parse(const char *text, NkMemstickLayoutResult want) {
    NkMemstickLayout layout;
    char err[512] = "";
    NkMemstickLayoutResult got = nk_memstick_layout_parse(text, strlen(text), &layout, err,
                                                          sizeof(err));
    if (got != want) {
        fprintf(stderr, "memstick parse: want %s, got %s (%s) for:\n%s\n",
                nk_memstick_layout_result_code(want), nk_memstick_layout_result_code(got), err,
                text);
    }
    assert(got == want);
    if (want != NK_MEMSTICK_LAYOUT_OK) {
        assert(err[0]);
        assert(layout.source_count == 0u && layout.sources == NULL);
        assert(layout.schema_version == 0);
    }
    nk_memstick_layout_free(&layout);
}

/* The write refuses `want` over the record `text`, naming `detail` when it is not NULL, and
   leaves its bytes, and no temporary file. */
static void memstick_expect_write_refused_because(const NkMemstickPaths *paths, const char *text,
                                                  NkMemstickLayoutResult want,
                                                  const char *detail) {
    write_file_utf8(paths->record, text);
    NkMemstickLayout layout;
    memstick_layout_sample(&layout);
    char err[1024] = "";
    NkMemstickLayoutResult got = nk_memstick_layout_write(paths->saves, &layout, err,
                                                          sizeof(err));
    nk_memstick_layout_free(&layout);
    if (got != want || (detail && !strstr(err, detail))) {
        fprintf(stderr, "memstick write: want %s (%s), got %s (%s)\n",
                nk_memstick_layout_result_code(want), detail ? detail : "-",
                nk_memstick_layout_result_code(got), err);
    }
    assert(got == want);
    assert(!detail || strstr(err, detail) != NULL);
    assert(strstr(err, nk_memstick_layout_result_code(want)) != NULL);
    assert(strstr(err, "kept and not replaced") != NULL);
    assert_file_text(paths->record, text);
    assert(!nk_platform_file_exists(paths->record_temp));
    NkMemstickLayout read_back;
    assert(nk_memstick_layout_read(paths->saves, &read_back, err, sizeof(err)) == want);
    nk_memstick_layout_free(&read_back);
}

static void memstick_expect_write_refused(const NkMemstickPaths *paths, const char *text,
                                          NkMemstickLayoutResult want) {
    memstick_expect_write_refused_because(paths, text, want, NULL);
}

/* `count` copies of `ch` after `first` (when it is not NUL), as a string the caller frees. */
static char *memstick_repeat(char first, char ch, size_t count) {
    char *text = (char *)malloc(count + 1u);
    assert(text);
    memset(text, ch, count);
    if (count && first) text[0] = first;
    text[count] = '\0';
    return text;
}

/* A version-1 record whose written_by is `written_by_bytes` digits and whose one source is a
   pending slot of `slot_bytes` letters with a reason of `reason_bytes` capitals: the bounds of
   the record's names. */
static char *memstick_bound_record(size_t slot_bytes, size_t reason_bytes,
                                   size_t written_by_bytes) {
    char *slot = memstick_repeat('\0', 'a', slot_bytes);
    char *reason = memstick_repeat('R', 'B', reason_bytes);
    char *written_by = memstick_repeat('\0', '9', written_by_bytes);
    size_t size = slot_bytes + reason_bytes + written_by_bytes + 512u;
    char *text = (char *)malloc(size);
    assert(text);
    snprintf(text, size, "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
             "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"%s\", \"sources\": "
             "[{\"slot\": \"%s\", \"status\": \"pending\", \"reason\": \"%s\"}]}\n",
             written_by, slot, reason);
    free(slot);
    free(reason);
    free(written_by);
    return text;
}

/* A version-1 record listing `count` not-a-slot sources S00000, S00001, ... */
static char *memstick_many_sources_record(size_t count) {
    static const char head[] = "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", "
                               "\"stick\": \"Memory Stick\", \"state\": \"ready\", "
                               "\"written_by\": \"0.1.0\", \"sources\": [";
    size_t size = sizeof(head) + count * 48u + 8u;
    char *text = (char *)malloc(size);
    assert(text);
    size_t used = (size_t)snprintf(text, size, "%s", head);
    for (size_t i = 0; i < count; ++i) {
        used += (size_t)snprintf(text + used, size - used,
                                 "%s{\"slot\": \"S%05u\", \"status\": \"not-a-slot\"}",
                                 i ? ", " : "", (unsigned)i);
        assert(used < size);
    }
    snprintf(text + used, size - used, "]}\n");
    return text;
}

/* The record `text` on the disk at `paths` reads as a layout into *out. */
static void memstick_expect_read_ok(const NkMemstickPaths *paths, const char *text,
                                    NkMemstickLayout *out) {
    write_file_utf8(paths->record, text);
    char err[1024] = "";
    NkMemstickLayoutResult got = nk_memstick_layout_read(paths->saves, out, err, sizeof(err));
    if (got != NK_MEMSTICK_LAYOUT_OK) fprintf(stderr, "memstick read: %s\n", err);
    assert(got == NK_MEMSTICK_LAYOUT_OK);
}

static void memstick_fixture_path(char out[NK_MAX_PATH], const char *root, const char *relative) {
    int length = snprintf(out, NK_MAX_PATH, "%s%c%s", root, nk_platform_path_separator(), relative);
    assert(length > 0 && length < NK_MAX_PATH);
}

/* Whether root/relative ('/' between names) fits this host as a folder made in place or as a
   file: under NK_MAX_PATH and within the platform's own limit. Built here from the documented
   layout, never asked of the code under test. *length, when given, is its length. */
static bool memstick_relative_fits(const char *root, const char *relative, bool folder,
                                   size_t *length) {
    const char sep = nk_platform_path_separator();
    char path[NK_MAX_PATH * 2];
    int written = snprintf(path, sizeof(path), "%s%c%s", root, sep, relative);
    assert(written > 0 && (size_t)written < sizeof(path));
    for (char *at = path + strlen(root); *at; ++at)
        if (*at == '/') *at = sep;
    if (length) *length = (size_t)written;
    return (size_t)written < NK_MAX_PATH && !nk_platform_path_exceeds_limit(path, folder);
}

/* Whether the whole-save collision leg fits this host's path limit, computed here from the
   documented layout rather than asked of the code under test. The binding paths are the
   winner's deepest published file, Memory Stick.moving/PSP/SAVEDATA/TEST00001A/JOURNAL/
   .pending (the saves folder plus 61 characters), and the JOURNAL folder made in place in
   its scratch copy, .nakagawa-migration/unit-<16 hex>/JOURNAL (plus 50). The kept loser,
   Kept copies/TEST00002/PSP/SAVEDATA/test00001a/ICON0.PNG, is shorter. *deepest is the
   deepest file. */
static bool memstick_collision_fits(const NkMemstickPaths *paths, size_t *deepest) {
    const char sep = nk_platform_path_separator();
    char published[NK_MAX_PATH * 2], scratch[NK_MAX_PATH * 2], kept[NK_MAX_PATH * 2];
    int a = snprintf(published, sizeof(published), "%s%cPSP%cSAVEDATA%cTEST00001A%cJOURNAL%c.pending",
                     paths->staging, sep, sep, sep, sep, sep);
    int b = snprintf(scratch, sizeof(scratch), "%s%cunit-0000000000000000%cJOURNAL",
                     paths->migration, sep, sep);
    int c = snprintf(kept, sizeof(kept), "%s%cTEST00002%cPSP%cSAVEDATA%ctest00001a%cICON0.PNG",
                     paths->kept_copies, sep, sep, sep, sep, sep);
    assert(a > 0 && (size_t)a < sizeof(published) && b > 0 && (size_t)b < sizeof(scratch) &&
           c > 0 && (size_t)c < sizeof(kept));
    *deepest = strlen(published);
    return strlen(published) < NK_MAX_PATH && strlen(kept) < NK_MAX_PATH &&
           !nk_platform_path_exceeds_limit(published, false) &&
           !nk_platform_path_exceeds_limit(kept, false) &&
           !nk_platform_path_exceeds_limit(scratch, true);
}

/* The leg's own legacy saves: TEST00001/PSP/SAVEDATA/TEST00001A/JOURNAL/.pending (the saves
   folder plus 51 characters) is the deepest. */
static bool memstick_collision_sources_fit(const char *saves, size_t *deepest) {
    const char sep = nk_platform_path_separator();
    char source[NK_MAX_PATH * 2];
    int a = snprintf(source, sizeof(source),
                     "%s%cTEST00001%cPSP%cSAVEDATA%cTEST00001A%cJOURNAL%c.pending", saves, sep,
                     sep, sep, sep, sep, sep);
    assert(a > 0 && (size_t)a < sizeof(source));
    *deepest = strlen(source);
    return strlen(source) < NK_MAX_PATH && !nk_platform_path_exceeds_limit(source, false);
}

/* The two colliding legacy saves of the whole-save collision leg. */
static void memstick_collision_write_sources(const char *saves) {
    char path[NK_MAX_PATH];
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001A/JOURNAL");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001A/JOURNAL/.pending");
    write_file_utf8(path, "winner journal");
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001A/DATA.BIN");
    write_file_utf8(path, "winner data");

    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001a");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001a/data.bin");
    write_file_utf8(path, "loser data!");
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001a/ICON0.PNG");
    write_file_utf8(path, "loser icon");
}

/* The collision would pass the path limit: it is named before anything is written, and
   nothing of either output, nor a scratch copy, appears. */
static void memstick_collision_expect_too_long(const char *saves, const NkMemstickPaths *paths) {
    NkMemstickCollisionResult got = nk_memstick_copy_save_collision(saves, "TEST00001",
                                                                    "TEST00001A", "TEST00002",
                                                                    "test00001a");
    if (got != NK_MEMSTICK_COLLISION_PATH_TOO_LONG)
        fprintf(stderr, "whole-save collision with a %lu-character saves folder: result %d, "
                "expected NK_MEMSTICK_COLLISION_PATH_TOO_LONG (%d)\n",
                (unsigned long)strlen(saves), (int)got, (int)NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
    assert(got == NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
    assert(nk_platform_path_missing(paths->staging));
    assert(nk_platform_path_missing(paths->kept_copies));
    assert(nk_platform_path_missing(paths->migration));
}

static void test_memstick_save_collision(const char *base) {
    puts("[LAUNCH_TEST] Shared Memory Stick whole-save collision and retry");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH];
    memstick_fixture_path(saves, base, "memstick-collision");
    assert(nk_platform_mkdir_p(saves));
    NkMemstickPaths layout;
    assert(nk_memstick_layout_paths(saves, &layout));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, layout.lock, 0));
    assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001A",
                                           "TEST00002", "test00001a") ==
           NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED);
    assert(nk_platform_path_missing(layout.staging));
    NkMemstickLayout record;
    assert(nk_memstick_layout_init(&record, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(saves, &record, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&record);

    size_t deepest;
    if (!memstick_collision_sources_fit(saves, &deepest)) {
        nk_platform_file_lock_release(&lock);
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP memstick-collision: its legacy saves need a %lu-character path, "
               "past this host's file-path limit, so the leg cannot be built here. Rerun with a "
               "shorter TEMP or TMPDIR to run it\n", (unsigned long)deepest);
        return;
    }
    memstick_collision_write_sources(saves);

    /* This first-migration primitive cannot operate over a live shared stick. */
    assert(nk_platform_mkdir_p(layout.stick));
    memstick_fixture_path(path, layout.stick, "ACTIVE");
    write_file_utf8(path, "active player data");
    assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001A",
                                           "TEST00002", "test00001a") ==
           NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED);
    assert_file_text(path, "active player data");
    assert(nk_platform_path_missing(layout.staging));
    assert(nk_platform_path_missing(layout.kept_copies));
    memstick_fixture_path(path, saves, "fixture-active");
    assert(nk_rename_noreplace_utf8(layout.stick, path) == 0);

    if (!memstick_collision_fits(&layout, &deepest)) {
        memstick_collision_expect_too_long(saves, &layout);
        nk_platform_file_lock_release(&lock);
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP memstick-collision: its collision publishes a %lu-character "
               "path, past this host's file-path limit; the copy returned PATH_TOO_LONG and "
               "wrote nothing. Rerun with a shorter TEMP or TMPDIR to run it\n",
               (unsigned long)deepest);
        return;
    }

    /* A differing old output blocks the primary promotion. The completed alternate
       and both legacy folders must survive the failed attempt. */
    char primary[NK_MAX_PATH], alternate[NK_MAX_PATH], blocked[NK_MAX_PATH];
    memstick_fixture_path(primary, layout.staging, "PSP/SAVEDATA/TEST00001A");
    memstick_fixture_path(alternate, layout.kept_copies, "TEST00002/PSP/SAVEDATA/test00001a");
    assert(nk_platform_mkdir_p(primary));
    memstick_fixture_path(blocked, primary, "DATA.BIN");
    write_file_utf8(blocked, "preexisting copy");
    assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001A",
                                           "TEST00002", "test00001a") ==
           NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT);
    assert_file_text(blocked, "preexisting copy");
    memstick_fixture_path(path, alternate, "data.bin");
    assert_file_text(path, "loser data!");
    memstick_fixture_path(path, alternate, "ICON0.PNG");
    assert_file_text(path, "loser icon");
    memstick_fixture_path(path, alternate, "JOURNAL");
    assert(nk_platform_path_missing(path));

    /* Move the occupied synthetic destination to let a retry resume after the
       kept copy was committed. The retry reuses that copy and completes the stick. */
    memstick_fixture_path(path, saves, "fixture-occupied");
    assert(nk_rename_noreplace_utf8(primary, path) == 0);
    for (int attempt = 0; attempt < 2; ++attempt) {
        assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001A",
                                               "TEST00002", "test00001a") ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert_file_text(blocked, "winner data");
        memstick_fixture_path(path, primary, "JOURNAL/.pending");
        assert_file_text(path, "winner journal");
        memstick_fixture_path(path, primary, "ICON0.PNG");
        assert(nk_platform_path_missing(path));
        memstick_fixture_path(path, alternate, "data.bin");
        assert_file_text(path, "loser data!");
    }
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001A/DATA.BIN");
    assert_file_text(path, "winner data");
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001a/data.bin");
    assert_file_text(path, "loser data!");
    assert(nk_platform_path_missing(layout.stick));

    /* Another save has identical structure and bytes despite spelling and insertion order. */
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001B/EMPTY");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001B/DATA.BIN");
    write_file_utf8(path, "same bytes");
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001b");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001b/data.bin");
    write_file_utf8(path, "same bytes");
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001b/empty");
    assert(nk_platform_mkdir_p(path));
    for (int attempt = 0; attempt < 2; ++attempt) {
        assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001B",
                                               "TEST00002", "test00001b") ==
               NK_MEMSTICK_COLLISION_IDENTICAL);
        memstick_fixture_path(path, layout.staging, "PSP/SAVEDATA/TEST00001B/DATA.BIN");
        assert_file_text(path, "same bytes");
        memstick_fixture_path(path, layout.staging, "PSP/SAVEDATA/TEST00001B/EMPTY");
        assert(nk_platform_dir_exists(path));
        memstick_fixture_path(path, layout.kept_copies, "TEST00002/PSP/SAVEDATA/test00001b");
        assert(nk_platform_path_missing(path));
    }

    /* Tree shape and file size match, but the bytes differ. */
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001C");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001C/DATA.BIN");
    write_file_utf8(path, "one");
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001c");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001c/data.bin");
    write_file_utf8(path, "two");
    assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001C",
                                           "TEST00002", "test00001c") ==
           NK_MEMSTICK_COLLISION_COPIED);
    memstick_fixture_path(path, layout.staging, "PSP/SAVEDATA/TEST00001C/DATA.BIN");
    assert_file_text(path, "one");
    memstick_fixture_path(path, layout.kept_copies, "TEST00002/PSP/SAVEDATA/test00001c/data.bin");
    assert_file_text(path, "two");

#if !defined(_WIN32) && !defined(_WIN64)
    /* An unreadable entry invalidates only its own source unit. A link in the
       legacy tree can never leak its target into a published copy. */
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001c/link");
    assert(symlink("data.bin", path) == 0);
    assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001C",
                                           "TEST00002", "test00001c") ==
           NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE);
    memstick_fixture_path(path, layout.kept_copies, "TEST00002/PSP/SAVEDATA/test00001c/link");
    assert(nk_platform_path_missing(path));
#endif
    nk_platform_file_lock_release(&lock);
}

/* A whole-save collision with the saves folder padded to `length` characters either copies
   both saves, whose deepest files read back, or names the limit before writing anything.
   Failing before: the loser was kept and the winner published past the limit (COPIED on
   Linux, with a tree no later check could read), or the copy stopped part-way with a
   DESTINATION_CONFLICT or IO (Windows without long paths). */
static void memstick_collision_at_length(const char *base, const char *name, size_t length,
                                         bool fits) {
    const char sep = nk_platform_path_separator();
    char saves[NK_MAX_PATH], path[NK_MAX_PATH];
    memstick_fixture_path(saves, base, name);
    size_t used = strlen(saves);
    if (used + 2u > length) {
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP %s: the test folder is already %lu characters, so a "
               "%lu-character saves folder cannot be built here. Rerun with a shorter TEMP or "
               "TMPDIR\n", name, (unsigned long)used, (unsigned long)length);
        return;
    }
    /* Pad with folders of at most 50 characters until the saves folder is `length` long. */
    while (length - used > 61u) {
        saves[used++] = sep;
        memset(saves + used, 'p', 50u);
        used += 50u;
        saves[used] = '\0';
    }
    saves[used++] = sep;
    memset(saves + used, 'q', length - used);
    used = length;
    saves[used] = '\0';
    assert(strlen(saves) == length);
    assert(nk_platform_mkdir_p(saves));

    NkMemstickPaths paths;
    NkMemstickLayout record;
    NkFileLock lock;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_layout_init(&record, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(saves, &record, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&record);
    memstick_collision_write_sources(saves);

    if (!fits) {
        memstick_collision_expect_too_long(saves, &paths);
    } else {
        NkMemstickCollisionResult got = nk_memstick_copy_save_collision(saves, "TEST00001",
                                                                        "TEST00001A", "TEST00002",
                                                                        "test00001a");
        if (got != NK_MEMSTICK_COLLISION_COPIED)
            fprintf(stderr, "whole-save collision with a %lu-character saves folder: result %d, "
                    "expected COPIED\n", (unsigned long)length, (int)got);
        assert(got == NK_MEMSTICK_COLLISION_COPIED);
        /* The deepest files read back: the limit is the host's, not one of ours. */
        memstick_fixture_path(path, paths.staging, "PSP/SAVEDATA/TEST00001A/JOURNAL/.pending");
        assert(strlen(path) == length + 61u);
        assert_file_text(path, "winner journal");
        memstick_fixture_path(path, paths.kept_copies,
                              "TEST00002/PSP/SAVEDATA/test00001a/ICON0.PNG");
        assert_file_text(path, "loser icon");
        /* A retry verifies and reuses both complete outputs. */
        assert(nk_memstick_copy_save_collision(saves, "TEST00001", "TEST00001A", "TEST00002",
                                               "test00001a") == NK_MEMSTICK_COLLISION_COPIED);
    }
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001A/JOURNAL/.pending");
    assert_file_text(path, "winner journal");
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001a/data.bin");
    assert_file_text(path, "loser data!");
    nk_platform_file_lock_release(&lock);
}

static void test_memstick_save_collision_names_a_too_long_path(const char *base) {
    puts("[LAUNCH_TEST] Whole-save collision names an output past the path limit before writing");
    char probe[301];
    memset(probe, 'a', 300u);
    probe[300] = '\0';
    if (nk_platform_path_exceeds_limit(probe, false)) {
        /* Windows without long paths. A folder made in place holds at most 247 characters:
           the scratch copy's JOURNAL folder is the saves folder plus 50. */
        memstick_collision_at_length(base, "ms-coll-fit", 197u, true);
        memstick_collision_at_length(base, "ms-coll-over", 198u, false);
        /* The published .pending (plus 61) is past the 259-character file limit too. */
        memstick_collision_at_length(base, "ms-coll-far", 205u, false);
    } else {
        /* Every path here is held to NK_MAX_PATH, 511 characters: .pending is plus 61. */
        memstick_collision_at_length(base, "ms-coll-fit", NK_MAX_PATH - 62u, true);
        memstick_collision_at_length(base, "ms-coll-over", NK_MAX_PATH - 61u, false);
    }
}

/* The first move's legacy saves. TEST06001/PSP/SAVEDATA/MOVESAVE holds one file; in a deep leg
   it has a 40-character name and TEST06002/psp/savedata/movesave holds an older, different file
   of the same name, so the move stages the newer first and keeps the second under its own
   folder name. */
#define MEMSTICK_MOVE_DEEP_FILE "MOVE-LONG-NAME-0123456789ABCDEFGHIJK.BIN"
static void memstick_write_aged_file(const char *path, const char *bytes, uint32_t seconds);
static void memstick_move_write_sources(const char *saves, bool deep) {
    char folder[NK_MAX_PATH], path[NK_MAX_PATH];
    const char *file = deep ? MEMSTICK_MOVE_DEEP_FILE : "DATA.BIN";
    assert(strlen(MEMSTICK_MOVE_DEEP_FILE) == 40u);
    memstick_fixture_path(folder, saves, "TEST06001/PSP/SAVEDATA/MOVESAVE");
    assert(nk_platform_mkdir_p(folder));
    memstick_fixture_path(path, folder, file);
    write_file_utf8(path, "staged save");
    if (!deep) return;
    memstick_fixture_path(folder, saves, "TEST06002/psp/savedata/movesave");
    assert(nk_platform_mkdir_p(folder));
    memstick_fixture_path(path, folder, file);
    memstick_write_aged_file(path, "kept save!!", 1000000000u);
}

/* Whether the first move of memstick_move_write_sources fits this host's path limit, computed
   here from the documented layout rather than asked of the code under test. A shallow leg is
   bound by the move's own journal: each record is written through a scratch folder made in
   place, .nakagawa-migration/psp-savedata/unit-<16 hex> (the saves folder plus 55), as its
   file `record` (plus 62). A deep leg is bound by its kept copy, Kept copies/TEST06002/PSP/
   SAVEDATA/movesave/<40 characters> (plus 85); its staged copy and the scratch copy of either
   are plus 83. *deepest is the deepest file. */
static bool memstick_move_fits(const NkMemstickPaths *paths, bool deep, size_t *deepest) {
    const char sep = nk_platform_path_separator();
    char folder[NK_MAX_PATH * 2], record[NK_MAX_PATH * 2], kept[NK_MAX_PATH * 2];
    char staged[NK_MAX_PATH * 2], scratch[NK_MAX_PATH * 2];
    int a = snprintf(folder, sizeof(folder), "%s%cpsp-savedata%cunit-0000000000000000",
                     paths->migration, sep, sep);
    int b = snprintf(record, sizeof(record), "%s%crecord", folder, sep);
    int c = snprintf(kept, sizeof(kept), "%s%cTEST06002%cPSP%cSAVEDATA%cmovesave%c%s",
                     paths->kept_copies, sep, sep, sep, sep, sep, MEMSTICK_MOVE_DEEP_FILE);
    int d = snprintf(staged, sizeof(staged), "%s%cPSP%cSAVEDATA%cMOVESAVE%c%s", paths->staging,
                     sep, sep, sep, sep, deep ? MEMSTICK_MOVE_DEEP_FILE : "DATA.BIN");
    int e = snprintf(scratch, sizeof(scratch), "%s%cunit-0000000000000000%c%s", paths->migration,
                     sep, sep, deep ? MEMSTICK_MOVE_DEEP_FILE : "DATA.BIN");
    assert(a > 0 && (size_t)a < sizeof(folder) && b > 0 && (size_t)b < sizeof(record) &&
           c > 0 && (size_t)c < sizeof(kept) && d > 0 && (size_t)d < sizeof(staged) &&
           e > 0 && (size_t)e < sizeof(scratch));
    *deepest = deep ? strlen(kept) : strlen(record);
    bool fits = strlen(record) < NK_MAX_PATH && strlen(staged) < NK_MAX_PATH &&
                strlen(scratch) < NK_MAX_PATH &&
                !nk_platform_path_exceeds_limit(folder, true) &&
                !nk_platform_path_exceeds_limit(record, false) &&
                !nk_platform_path_exceeds_limit(staged, false) &&
                !nk_platform_path_exceeds_limit(scratch, false);
    if (deep)
        fits = fits && strlen(kept) < NK_MAX_PATH && !nk_platform_path_exceeds_limit(kept, false);
    return fits;
}

/* The first move with the saves folder padded to `length` characters either moves every save,
   whose deepest files read back, or names the limit, SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG,
   before it writes anything: no layout record, journal, staged or kept copy. Replaying a group
   names it the same way. Failing before: a shallow leg wrote the record and part of the journal
   and stopped with MIGRATION_PLAN_IO; a deep leg finished (READY) with a kept copy past
   NK_MAX_PATH that no later check could open (Linux), or stopped part-way with a
   DESTINATION_CONFLICT or IO (Windows without long paths). */
static void memstick_move_at_length(const char *base, const char *name, size_t length, bool deep,
                                    bool fits) {
    const char sep = nk_platform_path_separator();
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, name);
    size_t used = strlen(saves);
    if (used + 2u > length) {
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP %s: the test folder is already %lu characters, so a "
               "%lu-character saves folder cannot be built here. Rerun with a shorter TEMP or "
               "TMPDIR\n", name, (unsigned long)used, (unsigned long)length);
        return;
    }
    /* Pad with folders of at most 50 characters until the saves folder is `length` long. */
    while (length - used > 61u) {
        saves[used++] = sep;
        memset(saves + used, 'p', 50u);
        used += 50u;
        saves[used] = '\0';
    }
    saves[used++] = sep;
    memset(saves + used, 'q', length - used);
    used = length;
    saves[used] = '\0';
    assert(strlen(saves) == length);
    assert(nk_platform_mkdir_p(saves));
    memstick_move_write_sources(saves, deep);

    NkMemstickPaths paths;
    NkMemstickSavePlan plan;
    NkFileLock lock;
    size_t deepest;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(memstick_move_fits(&paths, deep, &deepest) == fits);
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.unit_count == (deep ? 2u : 1u) && plan.complete_legacy_scope);
    assert(plan.units[0].decision == NK_MEMSTICK_PLAN_STAGE);
    if (deep)
        assert(plan.units[1].decision == NK_MEMSTICK_PLAN_KEEP &&
               strcmp(plan.units[0].slot, "TEST06001") == 0 &&
               strcmp(plan.units[1].slot, "TEST06002") == 0);
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));

    if (!fits) {
        /* The launch's own route: open the move step-wise, then the one-call form. */
        for (int step = 0; step < 2; ++step) {
            snprintf(error, sizeof(error), "unset");
            NkMemstickSharedResult got = step
                ? nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error))
                : nk_memstick_open_shared(saves, &plan, "test", error, sizeof(error));
            if (got != NK_MEMSTICK_SHARED_REFUSED ||
                strcmp(error, "SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG") != 0)
                fprintf(stderr, "first move with a %lu-character saves folder (%lu-character "
                        "deepest path): result %d, \"%s\", expected REFUSED, SAVES_NOT_MOVED: "
                        "MIGRATION_PATH_TOO_LONG\n", (unsigned long)length,
                        (unsigned long)deepest, (int)got, error);
            assert(got == NK_MEMSTICK_SHARED_REFUSED);
            assert(strcmp(error, "SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG") == 0);
            assert(nk_platform_path_missing(paths.record) &&
                   nk_platform_path_missing(paths.record_temp) &&
                   nk_platform_path_missing(paths.migration) &&
                   nk_platform_path_missing(paths.staging) &&
                   nk_platform_path_missing(paths.kept_copies) &&
                   nk_platform_path_missing(paths.stick));
        }
        /* Under a moving record, begin and the replay of the group name the limit too. */
        NkMemstickLayout record;
        assert(nk_memstick_layout_init(&record, NK_MEMSTICK_STATE_MOVING, "test"));
        assert(nk_memstick_layout_write(saves, &record, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
        nk_memstick_layout_free(&record);
        assert(nk_memstick_savedata_move_begin(saves, &plan) ==
               NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
        assert(nk_platform_path_missing(paths.migration));
        if (deep) {
            assert(nk_memstick_replay_savedata(saves, &plan, 0u) ==
                   NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
            assert(nk_platform_path_missing(paths.migration) &&
                   nk_platform_path_missing(paths.staging) &&
                   nk_platform_path_missing(paths.kept_copies));
        }
    } else {
        snprintf(error, sizeof(error), "unset");
        NkMemstickSharedResult got = nk_memstick_prepare_shared(saves, &plan, "test", error,
                                                                sizeof(error));
        if (got != NK_MEMSTICK_SHARED_READY)
            fprintf(stderr, "first move with a %lu-character saves folder: result %d, \"%s\", "
                    "expected READY\n", (unsigned long)length, (int)got, error);
        assert(got == NK_MEMSTICK_SHARED_READY);
        /* The deepest files read back: the limit is the host's, not one of ours. */
        memstick_fixture_path(path, paths.stick, deep ? "PSP/SAVEDATA/MOVESAVE/" MEMSTICK_MOVE_DEEP_FILE
                                                      : "PSP/SAVEDATA/MOVESAVE/DATA.BIN");
        assert_file_text(path, "staged save");
        if (deep) {
            memstick_fixture_path(path, paths.kept_copies,
                                  "TEST06002/PSP/SAVEDATA/movesave/" MEMSTICK_MOVE_DEEP_FILE);
            assert(strlen(path) == deepest);
            assert_file_text(path, "kept save!!");
        }
    }
    memstick_fixture_path(path, saves, deep ? "TEST06001/PSP/SAVEDATA/MOVESAVE/"
                                              MEMSTICK_MOVE_DEEP_FILE
                                            : "TEST06001/PSP/SAVEDATA/MOVESAVE/DATA.BIN");
    assert_file_text(path, "staged save");
    if (deep) {
        memstick_fixture_path(path, saves,
                              "TEST06002/psp/savedata/movesave/" MEMSTICK_MOVE_DEEP_FILE);
        assert_file_text(path, "kept save!!");
    }
    nk_platform_file_lock_release(&lock);
    nk_memstick_save_plan_free(&plan);
}

/* A source whose slot name is long: the move writes a record for it at
   .nakagawa-migration/<slot>.json (the saves folder plus 20 + 1 + the slot + 5), which is
   deeper than the journal's own record (plus 62) once the slot has more than 36 characters, so
   only the per-source record check can refuse it. The save itself is the shallowest one a plan
   reads, <slot>/PSP/SAVEDATA/A/B (the saves folder plus 1 + the slot + 17), so it exists
   wherever its record would not fit. The names are measured here from that layout, not asked
   of the code under test. */
#define MEMSTICK_MOVE_LONG_SLOT "SLOT-NAME-IS-LONG-0123456789-0123456789-0123456789-ABCDEFGHI"
static void memstick_move_long_slot_at_length(const char *base, const char *name, size_t length,
                                              bool fits) {
    const char sep = nk_platform_path_separator();
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], error[512];
    assert(strlen(MEMSTICK_MOVE_LONG_SLOT) == 60u);
    memstick_fixture_path(saves, base, name);
    size_t used = strlen(saves);
    if (used + 2u > length) {
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP %s: the test folder is already %lu characters, so a "
               "%lu-character saves folder cannot be built here. Rerun with a shorter TEMP or "
               "TMPDIR\n", name, (unsigned long)used, (unsigned long)length);
        return;
    }
    while (length - used > 61u) {
        saves[used++] = sep;
        memset(saves + used, 'p', 50u);
        used += 50u;
        saves[used] = '\0';
    }
    saves[used++] = sep;
    memset(saves + used, 'q', length - used);
    used = length;
    saves[used] = '\0';
    assert(nk_platform_mkdir_p(saves));
    memstick_fixture_path(path, saves, MEMSTICK_MOVE_LONG_SLOT "/PSP/SAVEDATA/A");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, saves, MEMSTICK_MOVE_LONG_SLOT "/PSP/SAVEDATA/A/B");
    write_file_utf8(path, "long slot save");

    NkMemstickPaths paths;
    NkMemstickSavePlan plan;
    NkFileLock lock;
    char record[NK_MAX_PATH * 2];
    assert(nk_memstick_layout_paths(saves, &paths));
    int n = snprintf(record, sizeof(record), "%s%c%s.json", paths.migration, sep,
                     MEMSTICK_MOVE_LONG_SLOT);
    assert(n > 0 && (size_t)n < sizeof(record));
    const bool record_fits = (size_t)n < NK_MAX_PATH && !nk_platform_path_exceeds_limit(record, false);
    assert(record_fits == fits);
    /* A slot of this length is not a stock name the folder listing finds: name it as an input. */
    const NkMemstickPlanInput inputs[] = {{MEMSTICK_MOVE_LONG_SLOT, NULL}};
    assert(nk_memstick_plan_stock_legacy(saves, inputs, 1u, NULL, 0u, &plan));
    assert(plan.unit_count == 1u && plan.complete_legacy_scope &&
           !strcmp(plan.units[0].slot, MEMSTICK_MOVE_LONG_SLOT));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    snprintf(error, sizeof(error), "unset");
    NkMemstickSharedResult got = nk_memstick_prepare_shared(saves, &plan, "test", error,
                                                            sizeof(error));
    if (fits) {
        if (got != NK_MEMSTICK_SHARED_READY)
            fprintf(stderr, "long-slot first move at %lu characters: result %d, \"%s\"\n",
                    (unsigned long)length, (int)got, error);
        assert(got == NK_MEMSTICK_SHARED_READY);
    } else {
        if (got != NK_MEMSTICK_SHARED_REFUSED ||
            strcmp(error, "SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG") != 0)
            fprintf(stderr, "long-slot first move at %lu characters: result %d, \"%s\", expected "
                    "REFUSED, SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG\n",
                    (unsigned long)length, (int)got, error);
        assert(got == NK_MEMSTICK_SHARED_REFUSED);
        assert(strcmp(error, "SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG") == 0);
        assert(nk_platform_path_missing(paths.record) && nk_platform_path_missing(paths.migration) &&
               nk_platform_path_missing(paths.staging) && nk_platform_path_missing(paths.stick));
    }
    memstick_fixture_path(path, saves, MEMSTICK_MOVE_LONG_SLOT "/PSP/SAVEDATA/A/B");
    assert_file_text(path, "long slot save");
    nk_platform_file_lock_release(&lock);
    nk_memstick_save_plan_free(&plan);
}

/* A loose file at a slot's root, as a full legacy move finds it: <slot>/<name> is staged as
   Memory Stick.moving/<name>, the saves folder plus 21 + the name, which is ten characters
   deeper than its source <slot>/<name> (plus 11 + the name) for a nine-character slot. So a
   source the host can still read can name a staged file past its file-path limit, and only
   the loose file's own destination check can refuse it before the move writes anything. Every
   other path the move names (its scratch copy, plus 50; the journal's record, plus 62) stays
   inside the limit at these lengths. `length` is the staged file's length. */
#define MEMSTICK_LOOSE_NAME_LENGTH 100u
static void memstick_loose_file_at_length(const char *base, const char *name, size_t length,
                                          bool fits) {
    const char sep = nk_platform_path_separator();
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], loose[MEMSTICK_LOOSE_NAME_LENGTH + 1u];
    char source[NK_MAX_PATH], error[512];
    memset(loose, 'L', MEMSTICK_LOOSE_NAME_LENGTH - 4u);
    memcpy(loose + MEMSTICK_LOOSE_NAME_LENGTH - 4u, ".BIN", 5u);
    const size_t saves_length = length - 21u - MEMSTICK_LOOSE_NAME_LENGTH;
    memstick_fixture_path(saves, base, name);
    size_t used = strlen(saves);
    if (used + 2u > saves_length) {
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP %s: the test folder is already %lu characters, so a "
               "%lu-character saves folder cannot be built here. Rerun with a shorter TEMP or "
               "TMPDIR\n", name, (unsigned long)used, (unsigned long)saves_length);
        return;
    }
    while (saves_length - used > 61u) {
        saves[used++] = sep;
        memset(saves + used, 'p', 50u);
        used += 50u;
        saves[used] = '\0';
    }
    saves[used++] = sep;
    memset(saves + used, 'q', saves_length - used);
    saves[saves_length] = '\0';
    assert(nk_platform_mkdir_p(saves));
    memstick_fixture_path(path, saves, "TEST06001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(source, path, loose);
    assert(!nk_platform_path_exceeds_limit(source, false));
    write_file_utf8(source, "loose save");

    NkMemstickPaths paths;
    NkMemstickSavePlan plan;
    NkFileLock lock;
    size_t staged = 0u;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(memstick_relative_fits(paths.staging, loose, false, &staged) == fits);
    assert(staged == length);
    assert(strlen(source) + 10u == staged);
    assert(memstick_relative_fits(paths.migration, "psp-savedata/unit-0000000000000000/record",
                                  false, NULL) &&
           memstick_relative_fits(paths.migration, "unit-0000000000000000/contents", false, NULL));
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.unit_count == 1u && plan.complete_legacy_scope &&
           plan.units[0].kind == NK_MEMSTICK_UNIT_FILE &&
           plan.units[0].decision == NK_MEMSTICK_PLAN_STAGE &&
           strcmp(plan.units[0].name, loose) == 0);
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    snprintf(error, sizeof(error), "unset");
    NkMemstickSharedResult got = nk_memstick_prepare_shared(saves, &plan, "test", error,
                                                            sizeof(error));
    if (fits) {
        if (got != NK_MEMSTICK_SHARED_READY)
            fprintf(stderr, "loose file staged at %lu characters: result %d, \"%s\"\n",
                    (unsigned long)length, (int)got, error);
        assert(got == NK_MEMSTICK_SHARED_READY);
        memstick_fixture_path(path, paths.stick, loose);
        assert_file_text(path, "loose save");
    } else {
        if (got != NK_MEMSTICK_SHARED_REFUSED ||
            strcmp(error, "SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG") != 0)
            fprintf(stderr, "loose file staged at %lu characters: result %d, \"%s\", expected "
                    "REFUSED, SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG (layout absent: %d)\n",
                    (unsigned long)length, (int)got, error, nk_platform_path_missing(paths.record));
        assert(got == NK_MEMSTICK_SHARED_REFUSED);
        assert(strcmp(error, "SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG") == 0);
        assert(nk_platform_path_missing(paths.record) && nk_platform_path_missing(paths.migration) &&
               nk_platform_path_missing(paths.staging) && nk_platform_path_missing(paths.stick));
        assert(nk_platform_path_missing(paths.record_temp) &&
               nk_platform_path_missing(paths.kept_copies));
    }
    assert_file_text(source, "loose save");
    nk_platform_file_lock_release(&lock);
    nk_memstick_save_plan_free(&plan);
}

static void test_memstick_first_move_names_a_too_long_path(const char *base) {
    puts("[LAUNCH_TEST] First move names a journal or copy past the path limit before writing");
    char probe[301];
    memset(probe, 'a', 300u);
    probe[300] = '\0';
    if (nk_platform_path_exceeds_limit(probe, false)) {
        /* Windows without long paths: a folder made in place holds at most 247 characters
           (the journal's scratch folder is plus 55), a file at most 259 (a deep kept copy is
           plus 85). */
        memstick_move_at_length(base, "ms-move-fit", 192u, false, true);
        memstick_move_at_length(base, "ms-move-over", 193u, false, false);
        memstick_move_at_length(base, "ms-move-deep-fit", 174u, true, true);
        memstick_move_at_length(base, "ms-move-deep-over", 175u, true, false);
        /* A loose file staged at exactly 259 characters, then at 260 from a 250-character
           source. */
        memstick_loose_file_at_length(base, "ms-loose-fit", 259u, true);
        memstick_loose_file_at_length(base, "ms-loose-over", 260u, false);
        /* No leg for a long slot here: its save folder, <slot>/PSP/SAVEDATA/A (the saves folder
           plus 76), reaches the 247-character folder limit before the slot's record
           <slot>.json (plus 86) reaches the 259-character file limit, so the save could not be
           made where the record would not fit. */
    } else {
        /* Every path here is held to NK_MAX_PATH, 511 characters. */
        memstick_move_at_length(base, "ms-move-fit", NK_MAX_PATH - 63u, false, true);
        memstick_move_at_length(base, "ms-move-over", NK_MAX_PATH - 62u, false, false);
        memstick_move_at_length(base, "ms-move-deep-fit", NK_MAX_PATH - 86u, true, true);
        memstick_move_at_length(base, "ms-move-deep-over", NK_MAX_PATH - 85u, true, false);
        memstick_move_long_slot_at_length(base, "ms-move-slot-fit", NK_MAX_PATH - 87u, true);
        memstick_move_long_slot_at_length(base, "ms-move-slot-over", NK_MAX_PATH - 86u, false);
        memstick_loose_file_at_length(base, "ms-loose-fit", NK_MAX_PATH - 1u, true);
        memstick_loose_file_at_length(base, "ms-loose-over", NK_MAX_PATH, false);
    }
}

static void memstick_write_aged_file(const char *path, const char *bytes, uint32_t seconds) {
    write_file_utf8(path, bytes);
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NK_MAX_PATH + 8];
    assert(nk_win32_path(path, wide, sizeof(wide) / sizeof(wide[0])));
    HANDLE file = CreateFileW(wide, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(file != INVALID_HANDLE_VALUE);
    const uint64_t ticks = (UINT64_C(11644473600) + seconds) * 10000000u;
    FILETIME modified = {(DWORD)ticks, (DWORD)(ticks >> 32)};
    assert(SetFileTime(file, NULL, NULL, &modified));
    assert(CloseHandle(file));
#else
    struct utimbuf times = {(time_t)seconds, (time_t)seconds};
    assert(utime(path, &times) == 0);
#endif
}

#if !defined(_WIN32) && !defined(_WIN64)
typedef struct {
    const char *fixture;
    const char *ordinary;
    const char *skipped;
    const char *unrelated;
    const char *link_target;
} MemstickSkippedNameCase;

static void test_memstick_skipped_name_case(const char *base, const MemstickSkippedNameCase *fixture) {
    if (nk_platform_paths_fold_case()) {
        printf("[LAUNCH_TEST] SKIP case-folded skipped-name check in %s (host filesystem folds case)\n",
               fixture->fixture);
        return;
    }
    printf("[LAUNCH_TEST] Shared Memory Stick rejects a case-folded skipped name in %s\n", fixture->fixture);
    const NkMemstickPlanInput inputs[] = {{"test00001", NULL}, {"usable-slot", NULL}};
    char saves[NK_MAX_PATH], target[NK_MAX_PATH], path[NK_MAX_PATH], data[NK_MAX_PATH];
    char skipped[NK_MAX_PATH], immutable[NK_MAX_PATH], checkpoint[NK_MAX_PATH];
    memstick_fixture_path(saves, base, fixture->fixture);
    memstick_fixture_path(target, saves, "Usable-Slot");
    memstick_fixture_path(path, target, "PSP/SAVEDATA/SAVE");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(data, path, "DATA.BIN");
    write_file_utf8(data, "synthetic legacy save");
    if (fixture->ordinary) {
        memstick_fixture_path(path, saves, fixture->ordinary);
        assert(nk_platform_mkdir_p(path));
    }
    memstick_fixture_path(target, saves, fixture->link_target);
    memstick_fixture_path(path, saves, fixture->unrelated);
    assert(symlink(target, path) == 0);
    memstick_fixture_path(skipped, saves, fixture->skipped);

    NkMemstickPaths layout;
    NkMemstickSavePlan initial, current;
    assert(nk_memstick_layout_paths(saves, &layout));
    assert(nk_memstick_plan_savedata(saves, inputs, 2u, &initial));
    assert(initial.source_count == 2u && initial.unit_count == 1u);
    assert(initial.sources[0].status == (fixture->ordinary ? NK_MEMSTICK_PLAN_SOURCE_READABLE
                                                          : NK_MEMSTICK_PLAN_SOURCE_ABSENT));
    assert(initial.sources[1].status == NK_MEMSTICK_PLAN_SOURCE_READABLE);
    assert(!strcmp(initial.sources[1].slot, "Usable-Slot"));

    NkFileLock lock;
    NkMemstickLayout moving;
    assert(nk_platform_file_lock_acquire(&lock, layout.lock, 0));
    assert(nk_memstick_layout_init(&moving, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(saves, &moving, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&moving);
    memstick_fixture_path(immutable, layout.migration, "psp-savedata/plan.json");
    memstick_fixture_path(checkpoint, layout.migration, "psp-savedata/progress.json");

    assert(symlink(target, skipped) == 0);
    assert(nk_memstick_plan_savedata(saves, inputs, 2u, &current));
    assert(current.source_count == 2u);
    const int slot_status = current.sources[0].status;
    assert(current.sources[1].status == NK_MEMSTICK_PLAN_SOURCE_READABLE && current.unit_count == 1u);
    nk_memstick_save_plan_free(&current);
    const NkMemstickCollisionResult begin = nk_memstick_savedata_move_begin(saves, &initial);
    const bool wrote_plan = !nk_platform_path_missing(immutable);
    assert(unlink(skipped) == 0);

    /* The move writes each journal record through .nakagawa-migration/psp-savedata/
       unit-<16 hex>/record, the saves folder plus 62 characters. Past the limit the move
       names it before writing (#4106), and the rest of this leg cannot run. */
    size_t record_length = 0u;
    const bool record_fits = memstick_relative_fits(
        layout.migration, "psp-savedata/unit-0000000000000000/record", false, &record_length);
    if (!record_fits ||
        !memstick_relative_fits(layout.migration, "psp-savedata/unit-0000000000000000", true,
                                NULL)) {
        assert(nk_memstick_savedata_move_begin(saves, &initial) ==
               NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
        assert(nk_platform_path_missing(immutable) && nk_platform_path_missing(layout.staging));
        assert_file_text(data, "synthetic legacy save");
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP %s: its move writes a %lu-character journal record, past this "
               "host's file-path limit; the move returned PATH_TOO_LONG and wrote nothing "
               "(#4106). Rerun with a shorter TEMP or TMPDIR to run it\n", fixture->fixture,
               (unsigned long)record_length);
        nk_memstick_save_plan_free(&initial);
        nk_platform_file_lock_release(&lock);
        return;
    }
    assert(nk_memstick_savedata_move_begin(saves, &initial) == NK_MEMSTICK_COLLISION_COPIED);
    assert(symlink(target, skipped) == 0);
    bool complete = true;
    const NkMemstickCollisionResult resumed = nk_memstick_savedata_move_resume(saves, 0u, &complete);
    const bool wrote_progress = !nk_platform_path_missing(checkpoint);
    const bool wrote_staging = !nk_platform_path_missing(layout.staging);
    assert_file_text(data, "synthetic legacy save");
    if (slot_status != NK_MEMSTICK_PLAN_SOURCE_UNREADABLE ||
        begin != NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE ||
        resumed != NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE || complete) {
        fprintf(stderr, "Skipped case-folded %s: status=%d begin=%d resume=%d complete=%d\n",
                fixture->fixture, slot_status, (int)begin, (int)resumed, (int)complete);
    }
    assert(slot_status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE);
    assert(begin == NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE && !wrote_plan);
    assert(resumed == NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE && !complete);
    assert(!wrote_progress && !wrote_staging);
    assert(unlink(skipped) == 0);
    assert(nk_memstick_savedata_move_resume(saves, 0u, &complete) == NK_MEMSTICK_COLLISION_COPIED && complete);
    memstick_fixture_path(path, layout.staging, "PSP/SAVEDATA/SAVE/DATA.BIN");
    assert_file_text(path, "synthetic legacy save");

    /* Check the same lookup when a completed output gains a skipped alias. */
    if (fixture->ordinary) {
        char output_alias[NK_MAX_PATH];
        memstick_fixture_path(output_alias, layout.staging, "PSP/SAVEDATA/save");
        assert(symlink(target, output_alias) == 0);
        char *progress = read_text_file(checkpoint);
        assert(progress);
        assert(nk_memstick_savedata_move_resume(saves, 0u, &complete) ==
               NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT);
        assert(!complete);
        assert_file_text(checkpoint, progress);
        assert_file_text(path, "synthetic legacy save");
        assert_file_text(data, "synthetic legacy save");
        assert(unlink(output_alias) == 0);
        assert(nk_memstick_savedata_move_resume(saves, 0u, &complete) == NK_MEMSTICK_COLLISION_COPIED && complete);
        assert_file_text(checkpoint, progress);
        free(progress);
    }

    nk_memstick_save_plan_free(&initial);
    nk_platform_file_lock_release(&lock);
}

static void test_memstick_skipped_slot(const char *base) {
    static const MemstickSkippedNameCase cases[] = {
        {"memstick-skipped-slot", NULL, "TEST00001", "unrelated-link", "Usable-Slot"},
        {"memstick-skipped-psp", "test00001/PSP", "test00001/psp", "test00001/unrelated-link",
         "Usable-Slot/PSP"},
        {"memstick-skipped-savedata", "test00001/PSP/SAVEDATA", "test00001/PSP/savedata",
         "test00001/PSP/unrelated-link", "Usable-Slot/PSP/SAVEDATA"},
    };
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i)
        test_memstick_skipped_name_case(base, &cases[i]);
}
#endif

static void test_memstick_save_planner(const char *base) {
    puts("[LAUNCH_TEST] Shared Memory Stick legacy election and replay");
    static const struct {
        const char *folder;
        const char *bytes;
        uint32_t seconds;
    } fixtures[] = {
        {"TEST00001/PSP/SAVEDATA/TEST00001P", "prefix owner", 1700000000u},
        {"TITLE-B/psp/savedata/test00001p", "alternate B!", 1700002000u},
        {"test00003/PSP/SAVEDATA/TEST00001p", "alternate C!", 1700002000u},
        {"TEST00001/PSP/SAVEDATA/SHARED", "duplicate C", 1700000000u},
        {"TITLE-B/psp/savedata/shared", "newest to win", 1700002001u},
        {"test00003/PSP/SAVEDATA/Shared", "duplicate C", 1700002000u},
        {"TEST00001/PSP/SAVEDATA/LATE", "older slot A", 1700000000u},
        {"test00003/PSP/SAVEDATA/late", "newer slot C", 1700003000u},
        {"RESTORE-BACKUP/PSP/SAVEDATA/TEST00001P", "unrelated backup", 1700009000u},
    };
    const NkMemstickPlanInput inputs[] = {
        {"TEST00003", "TEST00003"}, {"TEST00001", "TEST00001"},
        {"TITLE-B", "TEST00002"}, {"Z-ABSENT", NULL},
    };
    const NkMemstickPlanInput reverse_inputs[] = {
        {"Z-ABSENT", NULL}, {"TITLE-B", "TEST00002"},
        {"TEST00001", "TEST00001"}, {"TEST00003", "TEST00003"},
    };
    char roots[2][NK_MAX_PATH], path[NK_MAX_PATH], parent[NK_MAX_PATH];
    NkMemstickSavePlan plans[2];
    NkMemstickPaths layouts[2];
    const size_t fixture_count = sizeof(fixtures) / sizeof(fixtures[0]);
    for (size_t run = 0; run < 2u; ++run) {
        memstick_fixture_path(roots[run], base, run ? "planner-reverse" : "planner-forward");
        assert(nk_platform_mkdir_p(roots[run]));
        assert(nk_memstick_layout_paths(roots[run], &layouts[run]));
        for (size_t n = 0; n < fixture_count; ++n) {
            size_t i = run ? fixture_count - n - 1u : n;
            memstick_fixture_path(parent, roots[run], fixtures[i].folder);
            assert(nk_platform_mkdir_p(parent));
            memstick_fixture_path(path, parent, "DATA.BIN");
            memstick_write_aged_file(path, fixtures[i].bytes, fixtures[i].seconds);
        }
        if (run == 0u) {
            memstick_fixture_path(parent, layouts[run].stick, "PSP/SAVEDATA/TEST00001P");
            assert(nk_platform_mkdir_p(parent));
            memstick_fixture_path(path, parent, "DATA.BIN");
            write_file_utf8(path, "active stick");
        }
        assert(nk_memstick_plan_savedata(roots[run], run ? reverse_inputs : inputs, 4u, &plans[run]));
        assert(plans[run].active_stick_present == (run == 0u));
        assert(plans[run].source_count == 4u && plans[run].unit_count == 8u);
        assert(!strcmp(plans[run].sources[1].slot, "test00003"));
        assert(plans[run].sources[3].status == NK_MEMSTICK_PLAN_SOURCE_ABSENT);
        assert(nk_platform_path_missing(layouts[run].record));
        assert(nk_platform_path_missing(layouts[run].staging));
        assert(nk_platform_path_missing(layouts[run].kept_copies));
    }
    for (size_t i = 0; i < plans[0].unit_count; ++i) {
        const NkMemstickPlanUnit *a = &plans[0].units[i], *b = &plans[1].units[i];
        assert(strcmp(a->slot, b->slot) == 0 && strcmp(a->name, b->name) == 0);
        assert(memcmp(a->digest, b->digest, sizeof(a->digest)) == 0);
        assert(a->decision == b->decision && a->copy_of == b->copy_of);
    }
    const NkMemstickSavePlan *plan = &plans[0];
    const NkMemstickPlanUnit *rows = plan->units;
    assert(!strcmp(rows[0].slot, "test00003") && !strcmp(rows[0].name, "late"));
    assert(rows[0].decision == NK_MEMSTICK_PLAN_STAGE && rows[1].decision == NK_MEMSTICK_PLAN_KEEP);
    assert(!strcmp(rows[2].slot, "TITLE-B") && !strcmp(rows[2].name, "shared"));
    assert(rows[2].decision == NK_MEMSTICK_PLAN_STAGE);
    assert(!strcmp(rows[3].slot, "test00003") && rows[3].decision == NK_MEMSTICK_PLAN_KEEP);
    assert(!strcmp(rows[4].slot, "TEST00001") && rows[4].decision == NK_MEMSTICK_PLAN_DEDUPLICATE);
    assert(rows[4].copy_of == 3u);
    assert(!strcmp(rows[5].slot, "TEST00001") && !strcmp(rows[5].name, "TEST00001P"));
    assert(rows[5].decision == NK_MEMSTICK_PLAN_STAGE);
    assert(!strcmp(rows[6].slot, "test00003") && rows[6].decision == NK_MEMSTICK_PLAN_KEEP);
    assert(!strcmp(rows[7].slot, "TITLE-B") && rows[7].decision == NK_MEMSTICK_PLAN_KEEP);

    const NkMemstickPaths *layout = &layouts[0];
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, layout->lock, 0));
    NkMemstickLayout moving;
    assert(nk_memstick_layout_init(&moving, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(roots[0], &moving, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&moving);
    assert(nk_memstick_replay_savedata(roots[0], plan, 5u) == NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED);
    memstick_fixture_path(path, layout->stick, "PSP/SAVEDATA/TEST00001P/DATA.BIN");
    assert_file_text(path, "active stick");
    assert(nk_platform_path_missing(layout->staging));
    memstick_fixture_path(path, roots[0], "fixture-active-store");
    assert(nk_rename_noreplace_utf8(layout->stick, path) == 0);

    memstick_fixture_path(parent, roots[0], fixtures[2].folder);
    memstick_fixture_path(path, parent, "DATA.BIN");
    memstick_write_aged_file(path, "edited bytes", fixtures[2].seconds);
    assert(nk_memstick_replay_savedata(roots[0], plan, 5u) == NK_MEMSTICK_COLLISION_SOURCE_CHANGING);
    assert(nk_platform_path_missing(layout->staging));
    assert(nk_platform_path_missing(layout->kept_copies));
    memstick_write_aged_file(path, fixtures[2].bytes, fixtures[2].seconds);
    /* The deepest copy is a kept alternate, Kept copies/test00003/PSP/SAVEDATA/TEST00001p/
       DATA.BIN (the saves folder plus 55 characters), deeper than its winner in Memory
       Stick.moving (plus 53); each goes through a scratch folder made in place,
       .nakagawa-migration/unit-<16 hex> (plus 42). Past the limit the replay names it before
       writing (#4106), and the rest of this leg cannot run. */
    size_t kept_length = 0u;
    const bool kept_fits = memstick_relative_fits(
        layout->kept_copies, "test00003/PSP/SAVEDATA/TEST00001p/DATA.BIN", false, &kept_length);
    if (!kept_fits ||
        !memstick_relative_fits(layout->migration, "unit-0000000000000000", true, NULL)) {
        assert(nk_memstick_replay_savedata(roots[0], plan, 5u) ==
               NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
        assert(nk_platform_path_missing(layout->staging) &&
               nk_platform_path_missing(layout->kept_copies));
        for (size_t i = 0; i < fixture_count; ++i) {
            memstick_fixture_path(parent, roots[0], fixtures[i].folder);
            memstick_fixture_path(path, parent, "DATA.BIN");
            assert_file_text(path, fixtures[i].bytes);
        }
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP planner-forward: its replay keeps a %lu-character copy, past "
               "this host's file-path limit; the replay returned PATH_TOO_LONG and wrote nothing "
               "(#4106). Rerun with a shorter TEMP or TMPDIR to run it\n",
               (unsigned long)kept_length);
        nk_platform_file_lock_release(&lock);
        for (size_t i = 0; i < 2u; ++i) nk_memstick_save_plan_free(&plans[i]);
        return;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        assert(nk_memstick_replay_savedata(roots[0], plan, 2u) == NK_MEMSTICK_COLLISION_COPIED);
        assert(nk_memstick_replay_savedata(roots[0], plan, 5u) == NK_MEMSTICK_COLLISION_COPIED);
    }
    memstick_fixture_path(path, layout->staging, "PSP/SAVEDATA/TEST00001P/DATA.BIN");
    assert_file_text(path, "prefix owner");
    memstick_fixture_path(path, layout->kept_copies, "TITLE-B/PSP/SAVEDATA/test00001p/DATA.BIN");
    assert_file_text(path, "alternate B!");
    memstick_fixture_path(path, layout->kept_copies, "test00003/PSP/SAVEDATA/TEST00001p/DATA.BIN");
    assert_file_text(path, "alternate C!");
    memstick_fixture_path(path, layout->staging, "PSP/SAVEDATA/shared/DATA.BIN");
    assert_file_text(path, "newest to win");
    memstick_fixture_path(path, layout->kept_copies, "test00003/PSP/SAVEDATA/Shared/DATA.BIN");
    assert_file_text(path, "duplicate C");
    memstick_fixture_path(path, layout->kept_copies, "TEST00001/PSP/SAVEDATA/SHARED");
    assert(nk_platform_path_missing(path));
    memstick_fixture_path(path, roots[0], "fixture-active-store/PSP/SAVEDATA/TEST00001P/DATA.BIN");
    assert_file_text(path, "active stick");

    /* A candidate slot that is a file is explicit and never treated as moved. */
    const NkMemstickPlanInput with_refusal[] = {{"TEST00001", "TEST00001"}, {"Z-BLOCKED", NULL}};
    memstick_fixture_path(path, roots[0], "Z-BLOCKED");
    write_file_utf8(path, "not a save directory");
    NkMemstickSavePlan refused;
    assert(nk_memstick_plan_savedata(roots[0], with_refusal, 2u, &refused));
    assert(refused.source_count == 2u && refused.unit_count == 3u);
    assert(refused.sources[1].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE);
    assert(nk_memstick_replay_savedata(roots[0], &refused, 0u) ==
           NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE);
    assert_file_text(path, "not a save directory");
    nk_memstick_save_plan_free(&refused);
    nk_platform_file_lock_release(&lock);
    for (size_t i = 0; i < 2u; ++i) nk_memstick_save_plan_free(&plans[i]);
}

static int memstick_journal_probe(const char *phase, const char *saves) {
    if (!strcmp(phase, "bring-in-resume")) {
        NkMemstickPlanUnit offer;
        assert(nk_memstick_savedata_bring_in_offer(saves, "TEST00001", &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!strcmp(offer.name, "A-BOTH") && offer.decision == NK_MEMSTICK_PLAN_KEEP);
        assert(nk_memstick_savedata_bring_in(saves, "TEST00001", &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        return 0;
    }
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0));
    if (!strcmp(phase, "interrupt")) {
        NkMemstickLayout moving;
        assert(nk_memstick_layout_init(&moving, NK_MEMSTICK_STATE_MOVING, "test"));
        assert(nk_memstick_layout_write(saves, &moving, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
        nk_memstick_layout_free(&moving);
        const NkMemstickPlanInput inputs[] = {
            {"TEST00001", "TEST00001"}, {"TEST00002", "TEST00002"}, {"Z-ABSENT", NULL},
        };
        NkMemstickSavePlan plan;
        assert(nk_memstick_plan_savedata(saves, inputs, 3u, &plan));
        assert(plan.unit_count == 3u && plan.units[1].decision == NK_MEMSTICK_PLAN_KEEP);
        assert(nk_memstick_savedata_move_begin(saves, &plan) == NK_MEMSTICK_COLLISION_COPIED);
        assert(nk_memstick_savedata_move_begin(saves, &plan) == NK_MEMSTICK_COLLISION_COPIED);
        const NkMemstickPlanInput without_ownership[] = {
            {"TEST00001", NULL}, {"TEST00002", NULL}, {"Z-ABSENT", NULL},
        };
        NkMemstickSavePlan different;
        assert(nk_memstick_plan_savedata(saves, without_ownership, 3u, &different));
        assert(!strcmp(different.units[0].slot, "TEST00002"));
        assert(nk_memstick_savedata_move_begin(saves, &different) ==
               NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT);
        nk_memstick_save_plan_free(&different);
        /* Leave a genuine committed copy with no checkpoint and no process
           state or graceful unwind for the next invocation to depend on. */
        assert(nk_memstick_replay_savedata(saves, &plan, 0u) == NK_MEMSTICK_COLLISION_COPIED);
        _Exit(84);
    }
    if (!strcmp(phase, "promoted")) {
        char error[512];
        if (nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) !=
            NK_MEMSTICK_SHARED_READY) {
            fprintf(stderr, "%s\n", error);
            assert(false);
        }
        nk_platform_file_lock_release(&lock);
        return 0;
    }
    bool complete = true;
    NkMemstickCollisionResult result = nk_memstick_savedata_move_resume(
        saves, !strcmp(phase, "partial") ? 1u : 0u, &complete);
    if (!strcmp(phase, "partial")) {
        assert(result == NK_MEMSTICK_COLLISION_COPIED && !complete);
    } else if (!strcmp(phase, "source-changed")) {
        assert(result == NK_MEMSTICK_COLLISION_SOURCE_CHANGING && !complete);
    } else if (!strcmp(phase, "target-changed")) {
        assert(result == NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT && !complete);
    } else if (!strcmp(phase, "checkpoint-invalid")) {
        assert(result == NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED && !complete);
    } else if (!strcmp(phase, "active-stick")) {
        assert(result == NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED && !complete);
    } else {
        assert(!strcmp(phase, "complete"));
        assert(result == NK_MEMSTICK_COLLISION_COPIED && complete);
    }
    nk_platform_file_lock_release(&lock);
    return 0;
}

static void memstick_start_journal_probe(const char *saves, const char *phase, int expected);

static void test_memstick_full_legacy(const char *base) {
    puts("[LAUNCH_TEST] Full legacy stick, owned program and interrupted promotion");
    char saves[NK_MAX_PATH], source[NK_MAX_PATH], pbp[NK_MAX_PATH], iso[NK_MAX_PATH];
    char view[NK_MAX_PATH], path[NK_MAX_PATH], slot[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-full");
    memstick_fixture_path(slot, saves, "XABC12345");
    assert(nk_platform_mkdir_p(slot));
    memstick_fixture_path(source, base, "program-source/COOL");
    assert(nk_platform_mkdir_p(source));
    memstick_fixture_path(pbp, source, "EBOOT.PBP");
    write_file_utf8(pbp, "owned program");
    memstick_fixture_path(path, source, "LEVEL.TXT");
    write_file_utf8(path, "bundled level");
    memstick_fixture_path(iso, base, "owned.iso");
    memstick_fixture_path(view, base, "owned.ms0");
    assert(nk_pbp_homebrew_write_view(pbp, view, NULL, error, sizeof(error)));
    assert(nk_pbp_homebrew_seed_memstick(iso, "COOL", slot, error, sizeof(error)));
    assert(nk_pbp_homebrew_stick_owner(iso, "COOL", slot) == NK_PBP_HB_STICK_SEEDED);
    memstick_fixture_path(path, slot, "PSP/GAME/COOL/USER.INI");
    write_file_utf8(path, "the program's save");
    memstick_fixture_path(path, slot, "readme.bin");
    memstick_write_aged_file(path, "root file A", 1700000000u);
    memstick_fixture_path(path, slot, "extra/deep");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(source, path, "USER.BIN");
    write_file_utf8(source, "loose nested file");

    memstick_fixture_path(source, saves, "TEST00001/PSP/GAME/cool");
    assert(nk_platform_mkdir_p(source));
    memstick_fixture_path(path, source, "EBOOT.PBP");
    memstick_write_aged_file(path, "other program", 2000000000u);
    memstick_fixture_path(path, saves, "TEST00001");
    assert(nk_pbp_homebrew_stick_owner(iso, "COOL", path) == NK_PBP_HB_STICK_OTHER_PROGRAM);
    memstick_fixture_path(path, saves, "TEST00001/README.BIN");
    memstick_write_aged_file(path, "root file B", 1700001000u);
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001A");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(source, path, "DATA.BIN");
    write_file_utf8(source, "normal savedata");

    const NkMemstickPlanInput inputs[] = {{"TEST00001", "TEST00001"}, {"XABC12345", NULL}};
    const NkMemstickHomebrewOwner owners[] = {{"XABC12345", "COOL"}};
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_legacy(saves, inputs, 2u, owners, 1u, &plan));
    assert(plan.complete_legacy_scope && plan.unit_count == 6u);
    assert(plan.units[0].kind == NK_MEMSTICK_UNIT_FILE &&
           !strcmp(plan.units[0].slot, "TEST00001") && !strcmp(plan.units[0].name, "README.BIN"));
    assert(!strcmp(plan.units[3].parent, "PSP/GAME") &&
           plan.units[3].seeded_homebrew && plan.units[3].decision == NK_MEMSTICK_PLAN_STAGE);

    NkMemstickPaths layout;
    assert(nk_memstick_layout_paths(saves, &layout));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, layout.lock, 0));
    assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_NEEDS_PLAN);
    assert(nk_platform_mkdir_p(layout.migration));
    /* The rename commits, then the occupied source-record path blocks READY. */
    char occupied[NK_MAX_PATH];
    memstick_fixture_path(occupied, layout.migration, "TEST00001.json");
    write_file_utf8(occupied, "existing unrelated record");
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "MIGRATION_SOURCE_RECORD_IO"));
    assert(nk_platform_path_missing(layout.staging) && nk_platform_dir_exists(layout.stick));
    assert_file_text(occupied, "existing unrelated record");
    NkMemstickLayout state;
    assert(nk_memstick_layout_read(saves, &state, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(state.state == NK_MEMSTICK_STATE_MOVING);
    nk_memstick_layout_free(&state);
    memstick_fixture_path(path, saves, "fixture-prior-record");
    assert(nk_rename_noreplace_utf8(occupied, path) == 0);
    nk_platform_file_lock_release(&lock);
    nk_memstick_save_plan_free(&plan);

    memstick_start_journal_probe(saves, "promoted", 0);
    assert(nk_memstick_layout_read(saves, &state, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(state.state == NK_MEMSTICK_STATE_READY && state.source_count == 2u);
    nk_memstick_layout_free(&state);
    memstick_fixture_path(path, layout.stick, "README.BIN");
    assert_file_text(path, "root file B");
    memstick_fixture_path(path, layout.kept_copies, "XABC12345/readme.bin");
    assert_file_text(path, "root file A");
    memstick_fixture_path(path, layout.stick, "extra/deep/USER.BIN");
    assert_file_text(path, "loose nested file");
    memstick_fixture_path(path, layout.stick, "PSP/GAME/COOL/USER.INI");
    assert_file_text(path, "the program's save");
    assert(nk_pbp_homebrew_stick_owner(iso, "COOL", layout.stick) ==
           NK_PBP_HB_STICK_SAME_PROGRAM);
    memstick_fixture_path(path, layout.kept_copies, "TEST00001/PSP/GAME/cool/EBOOT.PBP");
    assert_file_text(path, "other program");
    memstick_fixture_path(path, slot, "PSP/GAME/COOL/USER.INI");
    assert_file_text(path, "the program's save");

    /* Opening READY again accepts the runtime's own write and leaves it intact. */
    memstick_fixture_path(path, layout.stick, "USER.BIN");
    write_file_utf8(path, "new active data");
    memstick_start_journal_probe(saves, "promoted", 0);
    assert_file_text(path, "new active data");
}

/* The disc image, view and source record the import keeps for the program in source_folder,
   under key in the data folder's discs/. */
static void homebrew_import(const char *key, const char *source_folder, char iso[NK_MAX_PATH]) {
    char data[NK_MAX_PATH], discs[NK_MAX_PATH], dir[NK_MAX_PATH], name[64];
    char pbp[NK_MAX_PATH], view[NK_MAX_PATH], problem[512];
    assert(nk_platform_get_app_data_dir(data, sizeof(data)));
    memstick_fixture_path(discs, data, "discs");
    memstick_fixture_path(dir, discs, key);
    assert(nk_platform_mkdir_p(dir));
    snprintf(name, sizeof(name), "%s.iso", key);
    memstick_fixture_path(iso, dir, name);
    snprintf(name, sizeof(name), "%s.ms0", key);
    memstick_fixture_path(view, dir, name);
    write_homebrew_image(iso, true);
    memstick_fixture_path(pbp, source_folder, "EBOOT.PBP");
    assert(nk_pbp_homebrew_write_view(pbp, view, NULL, problem, sizeof(problem)));
}

static void sha256_text(const char *text, char hex[65]) {
    uint8_t digest[32];
    NkSha256 sha;
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, (const uint8_t *)text, strlen(text));
    nk_sha256_finish(&sha, digest);
    for (int i = 0; i < 32; ++i) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
}

/* What v0.0.4 left after a start on an old per-game Memory Stick: the program's EBOOT.PBP and
   DATA.TXT in <saves>/<key>/PSP/GAME/COOL, and the record of them beside the image. */
static void homebrew_old_start(const char *saves, const char *key, const char *iso,
                               const char *program, const char *data) {
    char slot[NK_MAX_PATH], folder[NK_MAX_PATH], real[NK_MAX_PATH], path[NK_MAX_PATH];
    char seeded[NK_MAX_PATH], hex[65], program_hex[65], data_hex[65], text[NK_MAX_PATH + 512];
    memstick_fixture_path(slot, saves, key);
    memstick_fixture_path(folder, slot, "PSP/GAME/COOL");
    assert(nk_platform_mkdir_p(folder));
    memstick_fixture_path(path, folder, "EBOOT.PBP");
    write_file_utf8(path, program);
    memstick_fixture_path(path, folder, "DATA.TXT");
    write_file_utf8(path, data);
    assert(nk_platform_real_path(folder, real, sizeof(real)));
    snprintf(seeded, sizeof(seeded), "%.*s.seeded", (int)strlen(iso) - 4, iso);
    assert(nk_platform_mkdir_p(seeded));
    sha256_text(real, hex);
    hex[32] = '\0';
    memstick_fixture_path(path, seeded, hex);
    sha256_text(program, program_hex);
    sha256_text(data, data_hex);
    snprintf(text, sizeof(text), "nakagawa-homebrew-seeded 2\nstick %s\n%s DATA.TXT\n"
             "%s EBOOT.PBP\n", real, data_hex, program_hex);
    write_file_utf8(path, text);
}

static void homebrew_release(const char *source, const char *program, const char *data) {
    char path[NK_MAX_PATH];
    assert(nk_platform_mkdir_p(source));
    memstick_fixture_path(path, source, "EBOOT.PBP");
    write_file_utf8(path, program);
    memstick_fixture_path(path, source, "DATA.TXT");
    write_file_utf8(path, data);
}

static void homebrew_start_on(const char *iso, const char *stick, NkPbpHomebrewStickOwner owner) {
    char problem[512];
    assert(nk_pbp_homebrew_stick_owner(iso, "COOL", stick) == owner);
    assert(nk_pbp_homebrew_seed_memstick(iso, "COOL", stick, problem, sizeof(problem)));
}

/* #5947: the launch plans the first move from two old folders of one name. The one whose program
   changed its own EBOOT.PBP there is still that program's, so it goes on the shared stick before
   a newer one no program has. Failing before: the newer one took the place, and the start was
   refused as HOMEBREW_FOLDER_TAKEN. */
static void homebrew_first_move_launch(NkLaunchSession *session, const char *root,
                                       const char *report_path, char *observed,
                                       size_t observed_cap) {
    static const char other[] = "ULUS59470";
    char source[NK_MAX_PATH], saves[NK_MAX_PATH], iso[NK_MAX_PATH], path[NK_MAX_PATH];
    char folder[NK_MAX_PATH], problem[512];
    char saved_iso[sizeof(session->iso_path)];
    char saved_stick[sizeof(session->memstick_root)];
    char saved_saves[sizeof(session->shared_stick_saves)];
    NkMemstickPaths layout;
    copy_field(saved_iso, sizeof(saved_iso), session->iso_path);
    copy_field(saved_stick, sizeof(saved_stick), session->memstick_root);
    copy_field(saved_saves, sizeof(saved_saves), session->shared_stick_saves);
    memstick_fixture_path(source, root, "hb-first-source/COOL");
    memstick_fixture_path(saves, root, "hb-first-saves");
    homebrew_release(source, "the program", "its data");
    homebrew_import("XHBT00003", source, iso);
    homebrew_old_start(saves, session->disc_id, iso, "the program", "its data");
    memstick_fixture_path(folder, saves, session->disc_id);
    memstick_fixture_path(path, folder, "PSP/GAME/COOL/EBOOT.PBP");
    write_file_utf8(path, "changed by the program");
    memstick_fixture_path(folder, saves, other);
    memstick_fixture_path(path, folder, "PSP/GAME/COOL");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, folder, "PSP/GAME/COOL/EBOOT.PBP");
    memstick_write_aged_file(path, "no program's", 4000000000u);

    assert(nk_memstick_layout_paths(saves, &layout));
    copy_field(session->iso_path, sizeof(session->iso_path), iso);
    copy_field(session->shared_stick_saves, sizeof(session->shared_stick_saves), saves);
    copy_field(session->memstick_root, sizeof(session->memstick_root), layout.stick);
    run_probe(session, report_path, observed, observed_cap);
    assert(strstr(observed, "SR_BOOT_PATH=ms0:/PSP/GAME/COOL/EBOOT.PBP\n") != NULL);
    memstick_fixture_path(path, layout.stick, "PSP/GAME/COOL/EBOOT.PBP");
    assert_file_text(path, "changed by the program");
    memstick_fixture_path(path, layout.stick, "PSP/GAME/COOL/DATA.TXT");
    assert_file_text(path, "its data");

    assert(nk_pbp_homebrew_delete_import(iso, problem, sizeof(problem)));
    copy_field(session->iso_path, sizeof(session->iso_path), saved_iso);
    copy_field(session->memstick_root, sizeof(session->memstick_root), saved_stick);
    copy_field(session->shared_stick_saves, sizeof(session->shared_stick_saves), saved_saves);
}

/* #5947: what the records of another program say never makes its files or its folder this
   program's. */
static void test_homebrew_other_records_give_nothing(const char *base) {
    puts("[LAUNCH_TEST] Another homebrew program's records give this one nothing");
    char mine[NK_MAX_PATH], theirs[NK_MAX_PATH], stick[NK_MAX_PATH], saves[NK_MAX_PATH];
    char iso[NK_MAX_PATH], other[NK_MAX_PATH], path[NK_MAX_PATH], data[NK_MAX_PATH];
    char problem[512];
    memstick_fixture_path(mine, base, "hb-mine/COOL");
    memstick_fixture_path(theirs, base, "hb-theirs/COOL");
    homebrew_release(mine, "my program", "my data");
    homebrew_release(theirs, "their program", "their data");
    homebrew_import("XHBX00001", mine, iso);
    homebrew_import("XHBX00002", theirs, other);

    /* The folder record is the other program's, whose EBOOT.PBP is gone: the start goes on, and
       a file that was put there for the other program is not replaced. */
    memstick_fixture_path(stick, base, "hb-other-record/Memory Stick");
    homebrew_start_on(other, stick, NK_PBP_HB_STICK_EMPTY);
    memstick_fixture_path(path, stick, "PSP/GAME/COOL/EBOOT.PBP");
    memstick_fixture_path(data, stick, "PSP/GAME/COOL/DATA.TXT");
    assert(nk_remove_utf8(path) == 0);
    homebrew_start_on(iso, stick, NK_PBP_HB_STICK_EMPTY);
    assert_file_text(path, "my program");
    assert_file_text(data, "their data");

    /* Records up to v0.0.4 only. Both programs were put in this folder, and no import has the
       bytes there now: it is neither one's. */
    memstick_fixture_path(saves, base, "hb-both-saves");
    memstick_fixture_path(stick, saves, "SLOT");
    homebrew_old_start(saves, "SLOT", iso, "my program", "my data");
    memstick_fixture_path(path, stick, "PSP/GAME/COOL/EBOOT.PBP");
    write_file_utf8(path, "bytes no import has");
    assert(nk_pbp_homebrew_stick_owner(iso, "COOL", stick) == NK_PBP_HB_STICK_SAME_PROGRAM);
    homebrew_old_start(saves, "SLOT", other, "their program", "their data");
    write_file_utf8(path, "bytes no import has");
    assert(nk_pbp_homebrew_stick_owner(iso, "COOL", stick) == NK_PBP_HB_STICK_OTHER_PROGRAM);
    assert(nk_pbp_homebrew_stick_owner(other, "COOL", stick) == NK_PBP_HB_STICK_OTHER_PROGRAM);

    /* Each program had an old folder of its own, and changed its EBOOT.PBP there. The one on the
       shared stick is the one whose old folder holds the same EBOOT.PBP. */
    memstick_fixture_path(saves, base, "hb-each-saves");
    homebrew_old_start(saves, "XHBX00001", iso, "my program", "my data");
    homebrew_old_start(saves, "XHBX00002", other, "their program", "their data");
    memstick_fixture_path(path, saves, "XHBX00001/PSP/GAME/COOL/EBOOT.PBP");
    write_file_utf8(path, "changed by mine");
    memstick_fixture_path(path, saves, "XHBX00002/PSP/GAME/COOL/EBOOT.PBP");
    write_file_utf8(path, "changed by theirs");
    memstick_fixture_path(stick, saves, "Memory Stick");
    memstick_fixture_path(path, stick, "PSP/GAME/COOL");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, stick, "PSP/GAME/COOL/EBOOT.PBP");
    write_file_utf8(path, "changed by theirs");
    assert(nk_pbp_homebrew_stick_owner(iso, "COOL", stick) == NK_PBP_HB_STICK_OTHER_PROGRAM);
    assert(nk_pbp_homebrew_stick_owner(other, "COOL", stick) == NK_PBP_HB_STICK_SAME_PROGRAM);

    assert(nk_pbp_homebrew_delete_import(iso, problem, sizeof(problem)));
    assert(nk_pbp_homebrew_delete_import(other, problem, sizeof(problem)));
}

/* #5947: a program is known by its contents, so version 2 copied over version 1 is another
   title that wants the same PSP/GAME folder. Failing before: OTHER_PROGRAM, so no start. */
static void test_homebrew_new_version_takes_the_folder(const char *base) {
    puts("[LAUNCH_TEST] A homebrew program's new version takes its PSP/GAME folder over");
    char source[NK_MAX_PATH], other[NK_MAX_PATH], stick[NK_MAX_PATH], folder[NK_MAX_PATH];
    char iso1[NK_MAX_PATH], iso2[NK_MAX_PATH], iso3[NK_MAX_PATH], stranger[NK_MAX_PATH];
    char boot[NK_MAX_PATH], data[NK_MAX_PATH], save[NK_MAX_PATH], settings[NK_MAX_PATH];
    char path[NK_MAX_PATH], problem[512];
    memstick_fixture_path(source, base, "hb-versions/COOL");
    memstick_fixture_path(other, base, "hb-stranger/COOL");
    memstick_fixture_path(stick, base, "hb-versions-saves/Memory Stick");
    memstick_fixture_path(folder, stick, "PSP/GAME/COOL");
    memstick_fixture_path(boot, folder, "EBOOT.PBP");
    memstick_fixture_path(data, folder, "DATA.TXT");
    memstick_fixture_path(save, folder, "PROGRESS.SAV");
    memstick_fixture_path(settings, folder, "SETTINGS.INI");

    homebrew_release(source, "version 1", "data 1");
    memstick_fixture_path(path, source, "SETTINGS.INI");
    write_file_utf8(path, "settings 1");
    homebrew_import("XHBV00001", source, iso1);
    homebrew_start_on(iso1, stick, NK_PBP_HB_STICK_EMPTY);
    assert(nk_pbp_homebrew_stick_owner(iso1, "COOL", stick) == NK_PBP_HB_STICK_SEEDED);
    write_file_utf8(save, "the save of version 1");
    write_file_utf8(settings, "the player's settings");

    homebrew_release(source, "version 2", "data 2");
    write_file_utf8(path, "settings 2");
    homebrew_import("XHBV00002", source, iso2);
    homebrew_start_on(iso2, stick, NK_PBP_HB_STICK_SAME_PROGRAM);
    assert(nk_pbp_homebrew_stick_owner(iso2, "COOL", stick) == NK_PBP_HB_STICK_SEEDED);
    assert_file_text(boot, "version 2");
    assert_file_text(data, "data 2");
    assert_file_text(save, "the save of version 1");
    assert_file_text(settings, "the player's settings");

    /* Version 1 is still in the library: it takes the folder back the same way. */
    homebrew_start_on(iso1, stick, NK_PBP_HB_STICK_SAME_PROGRAM);
    assert_file_text(boot, "version 1");
    assert_file_text(data, "data 1");
    assert_file_text(save, "the save of version 1");

    /* A real stranger: the same folder name, picked from another place. */
    homebrew_release(other, "a stranger", "a stranger's data");
    homebrew_import("XHBV00009", other, stranger);
    assert(nk_pbp_homebrew_stick_owner(stranger, "COOL", stick) == NK_PBP_HB_STICK_OTHER_PROGRAM);

    /* The program changed its own EBOOT.PBP: it and its next version still start, those bytes
       are the program's own and stay, and the stranger is still refused. */
    write_file_utf8(boot, "changed by the program");
    assert(nk_pbp_homebrew_stick_owner(stranger, "COOL", stick) == NK_PBP_HB_STICK_OTHER_PROGRAM);
    homebrew_start_on(iso1, stick, NK_PBP_HB_STICK_SAME_PROGRAM);
    homebrew_start_on(iso2, stick, NK_PBP_HB_STICK_SAME_PROGRAM);
    assert_file_text(boot, "changed by the program");
    assert_file_text(data, "data 2");

    /* The stranger's own EBOOT.PBP in the folder is the stranger's, whatever the record says. */
    write_file_utf8(boot, "a stranger");
    assert(nk_pbp_homebrew_stick_owner(iso2, "COOL", stick) == NK_PBP_HB_STICK_OTHER_PROGRAM);
    write_file_utf8(boot, "version 2");

    /* Version 3 starts for the first time after the others have left the library. */
    homebrew_release(source, "version 3", "data 3");
    homebrew_import("XHBV00003", source, iso3);
    assert(nk_pbp_homebrew_delete_import(iso1, problem, sizeof(problem)));
    assert(nk_pbp_homebrew_delete_import(iso2, problem, sizeof(problem)));
    homebrew_start_on(iso3, stick, NK_PBP_HB_STICK_SAME_PROGRAM);
    assert_file_text(data, "data 3");
    assert_file_text(save, "the save of version 1");
    assert_file_text(settings, "the player's settings");
    assert(nk_pbp_homebrew_stick_owner(stranger, "COOL", stick) == NK_PBP_HB_STICK_OTHER_PROGRAM);
}

/* #5947: the first move to the shared Memory Stick copies a program's folder, but its record
   names the old one. Failing before: a data file changed before the first start there stayed
   the old one, and the version whose folder was not the one moved was refused. */
static void test_homebrew_old_records_follow_the_move(const char *base) {
    puts("[LAUNCH_TEST] Homebrew files put on an old Memory Stick are known after the move");
    char source[NK_MAX_PATH], saves[NK_MAX_PATH], iso1[NK_MAX_PATH], iso2[NK_MAX_PATH];
    char folder[NK_MAX_PATH], boot[NK_MAX_PATH], data[NK_MAX_PATH], path[NK_MAX_PATH];
    char error[512];
    for (int leg = 0; leg < 3; ++leg) {
        const bool two_versions = leg == 1, own_change = leg == 2;
        char name[64];
        snprintf(name, sizeof(name), "hb-old-source-%d/COOL", leg);
        memstick_fixture_path(source, base, name);
        snprintf(name, sizeof(name), "hb-old-saves-%d", leg);
        memstick_fixture_path(saves, base, name);
        homebrew_release(source, "old version 1", "old data 1");
        homebrew_import("XHBW00001", source, iso1);
        homebrew_old_start(saves, "XHBW00001", iso1, "old version 1", "old data 1");
        memstick_fixture_path(path, saves, "XHBW00001/PSP/GAME/COOL/PROGRESS.SAV");
        write_file_utf8(path, "the old save");
        if (own_change) {
            memstick_fixture_path(path, saves, "XHBW00001/PSP/GAME/COOL/EBOOT.PBP");
            write_file_utf8(path, "changed by the program");
            /* The move's plan still counts the folder as the program's. */
            memstick_fixture_path(path, saves, "XHBW00001");
            assert(nk_pbp_homebrew_stick_owner(iso1, "COOL", path) ==
                   NK_PBP_HB_STICK_SAME_PROGRAM);
        }
        /* The newest version of one folder name is the one moved: version 1's. */
        NkMemstickPlanInput inputs[] = {{"XHBW00001", NULL}, {"XHBW00002", NULL}};
        NkMemstickHomebrewOwner owners[] = {{"XHBW00001", "COOL"}, {"XHBW00002", "COOL"}};
        size_t games = 1u;
        if (two_versions) {
            homebrew_release(source, "old version 2", "old data 2");
            homebrew_import("XHBW00002", source, iso2);
            homebrew_old_start(saves, "XHBW00002", iso2, "old version 2", "old data 2");
            memstick_fixture_path(path, saves, "XHBW00001/PSP/GAME/COOL/PROGRESS.SAV");
            memstick_write_aged_file(path, "the old save", 4000000000u);
            games = 2u;
        }
        NkMemstickPaths layout;
        NkMemstickSavePlan plan;
        NkFileLock lock;
        assert(nk_memstick_layout_paths(saves, &layout));
        assert(nk_memstick_plan_legacy(saves, inputs, games, owners, games, &plan));
        assert(nk_platform_file_lock_acquire(&lock, layout.lock, 0));
        assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
               NK_MEMSTICK_SHARED_READY);
        nk_platform_file_lock_release(&lock);
        nk_memstick_save_plan_free(&plan);
        memstick_fixture_path(folder, layout.stick, "PSP/GAME/COOL");
        memstick_fixture_path(boot, folder, "EBOOT.PBP");
        memstick_fixture_path(data, folder, "DATA.TXT");
        assert_file_text(data, "old data 1");

        if (two_versions) {
            homebrew_start_on(iso2, layout.stick, NK_PBP_HB_STICK_SAME_PROGRAM);
            assert_file_text(boot, "old version 2");
            assert_file_text(data, "old data 2");
        } else {
            homebrew_release(source, "old version 1", "new data");
            homebrew_import("XHBW00001", source, iso1);
            homebrew_start_on(iso1, layout.stick, NK_PBP_HB_STICK_SAME_PROGRAM);
            assert_file_text(boot, own_change ? "changed by the program" : "old version 1");
            assert_file_text(data, "new data");
        }
        memstick_fixture_path(path, folder, "PROGRESS.SAV");
        assert_file_text(path, "the old save");
        assert(nk_pbp_homebrew_delete_import(iso1, error, sizeof(error)));
        if (two_versions) assert(nk_pbp_homebrew_delete_import(iso2, error, sizeof(error)));
    }
}

static void memstick_start_journal_probe(const char *saves, const char *phase, int expected) {
    char exe[NK_MAX_PATH], log[NK_MAX_PATH];
    assert(nk_platform_get_executable_path(exe, sizeof(exe)));
    memstick_fixture_path(log, saves, "fixture-process.log");
    const char *args[] = {exe, "--memstick-journal-probe", phase, saves, NULL};
    NkProcessHandle process;
    assert(nk_platform_spawn_process(exe, args, NULL, NULL, log, &process));
    int code = nk_platform_wait_process(&process, -1);
    nk_platform_close_process(&process);
    if (code != expected) {
        char *detail = read_text_file(log);
        fprintf(stderr, "journal probe %s: exit %d expected %d\n%s", phase, code, expected,
                detail ? detail : "");
        free(detail);
    }
    assert(code == expected);
}

static void memstick_set_read_only(const char *path, bool on) {
#ifdef _WIN32
    wchar_t wide[NK_MAX_PATH];
    assert(MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, NK_MAX_PATH) > 0);
    assert(SetFileAttributesW(wide, on ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL));
#else
    assert(chmod(path, on ? 0444 : 0644) == 0);
#endif
}

/* #2744: a save can hold a read-only file, such as one copied from a disc or an old backup. It
   moves like any other, the original stays as it was, and the game can write its own copy. The
   saves of a run without a disc ID move in the same go. */
static void test_memstick_moves_a_read_only_file(const char *base) {
    puts("[LAUNCH_TEST] First move with a read-only file and a save without a disc ID");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], source[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-read-only");
    memstick_fixture_path(path, saves, "TEST02744/PSP/SAVEDATA/TEST02744A");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(source, path, "DATA.BIN");
    write_file_utf8(source, "read-only save");
    memstick_set_read_only(source, true);
    /* A run without a disc ID kept its saves in a folder of this name. */
    char nameless[NK_MAX_PATH];
    memstick_fixture_path(path, saves, "unidentified/PSP/SAVEDATA/NODISC0001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(nameless, path, "DATA.BIN");
    write_file_utf8(nameless, "save without a disc ID");

    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    NkMemstickSharedResult result = nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error));
    nk_memstick_save_plan_free(&plan);
    if (result != NK_MEMSTICK_SHARED_READY) fprintf(stderr, "read-only move: %d %s\n", (int)result, error);
    assert(result == NK_MEMSTICK_SHARED_READY);
    nk_platform_file_lock_release(&lock);

    assert_file_text(source, "read-only save");
    FILE *file = nk_fopen_utf8(source, "r+b");
#ifdef _WIN32
    assert(file == NULL);
#else
    assert(file == NULL || geteuid() == 0); /* root writes read-only files too */
#endif
    if (file) fclose(file);

    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/TEST02744A/DATA.BIN");
    assert_file_text(path, "read-only save");
    file = nk_fopen_utf8(path, "r+b");
    assert(file && fputs("changed", file) >= 0 && fclose(file) == 0);
    assert_file_text(path, "changedly save");
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/NODISC0001/DATA.BIN");
    assert_file_text(path, "save without a disc ID");
    assert_file_text(nameless, "save without a disc ID");
    memstick_set_read_only(source, false);
}

static void test_memstick_loose_occupant_blocks_resume(const char *base) {
    puts("[LAUNCH_TEST] Unfinished loose-file copy refuses a differing staged occupant");
    const char *legacy_bytes = "NK-G2-LEGACY-PAYLOAD";
    const char *occupied_bytes = "NK-G2-STAGED-PAYLOAD";
    const uint32_t mtime = 1700005000u;
    assert(strlen(legacy_bytes) == strlen(occupied_bytes));

    char saves[NK_MAX_PATH], slot[NK_MAX_PATH], old_first[NK_MAX_PATH], old_next[NK_MAX_PATH];
    memstick_fixture_path(saves, base, "memstick-loose-occupant");
    memstick_fixture_path(slot, saves, "TEST01001");
    assert(nk_platform_mkdir_p(slot));
    memstick_fixture_path(old_first, slot, "alpha.bin");
    memstick_fixture_path(old_next, slot, "zeta.bin");
    memstick_write_aged_file(old_first, "first loose file", mtime);
    memstick_write_aged_file(old_next, legacy_bytes, mtime);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickLayout layout;
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.unit_count == 2u && plan.units[1].kind == NK_MEMSTICK_UNIT_FILE);
    assert(nk_memstick_savedata_move_begin(saves, &plan) == NK_MEMSTICK_COLLISION_COPIED);
    nk_memstick_save_plan_free(&plan);
    bool complete = true;
    assert(nk_memstick_savedata_move_resume(saves, 1u, &complete) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!complete);

    char first[NK_MAX_PATH], next[NK_MAX_PATH], checkpoint[NK_MAX_PATH], kept[NK_MAX_PATH];
    memstick_fixture_path(first, paths.staging, "alpha.bin");
    memstick_fixture_path(next, paths.staging, "zeta.bin");
    memstick_fixture_path(checkpoint, paths.migration, "psp-savedata/progress.json");
    memstick_fixture_path(kept, saves, "fixture-occupied.bin");
    assert_file_text(first, "first loose file");
    assert(nk_platform_path_missing(next));
    memstick_write_aged_file(next, occupied_bytes, mtime);
    FILE *old = nk_platform_open_regular_file(old_next), *occupied = nk_platform_open_regular_file(next);
    NkFileWriteTime old_time, occupied_time;
    assert(old && occupied);
    assert(nk_platform_file_write_time(old, &old_time) &&
           nk_platform_file_write_time(occupied, &occupied_time));
    assert(old_time.seconds == occupied_time.seconds &&
           old_time.nanoseconds == occupied_time.nanoseconds);
    assert(fclose(old) == 0 && fclose(occupied) == 0);
    char *progress = read_text_file(checkpoint);
    assert(progress && strstr(progress, "\"next_unit\":1"));
    nk_platform_file_lock_release(&lock);

    memstick_start_journal_probe(saves, "target-changed", 0);
    assert_file_text(checkpoint, progress);
    assert_file_text(next, occupied_bytes);
    assert_file_text(first, "first loose file");
    assert_file_text(old_first, "first loose file");
    assert_file_text(old_next, legacy_bytes);
    assert(nk_platform_path_missing(paths.stick));
    free(progress);

    assert(nk_rename_noreplace_utf8(next, kept) == 0);
    memstick_start_journal_probe(saves, "complete", 0);
    assert_file_text(next, legacy_bytes);
    assert_file_text(old_next, legacy_bytes);
    assert_file_text(kept, occupied_bytes);
    assert(nk_platform_path_missing(paths.stick));
}

static void test_memstick_journal_restart(const char *base) {
    puts("[LAUNCH_TEST] Shared Memory Stick durable plan and fresh-process restart");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], legacy[NK_MAX_PATH], kept[NK_MAX_PATH];
    char checkpoint[NK_MAX_PATH], immutable[NK_MAX_PATH], pending[NK_MAX_PATH];
    char slot_record[NK_MAX_PATH];
    memstick_fixture_path(saves, base, "memstick-journal");
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/TEST00001A");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(legacy, path, "DATA.BIN");
    memstick_write_aged_file(legacy, "winner-01", 1700000000u);
    memstick_fixture_path(path, saves, "TEST00002/psp/savedata/test00001a");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(legacy, path, "DATA.BIN");
    memstick_write_aged_file(legacy, "archive-a", 1700003000u);
    memstick_fixture_path(path, saves, "TEST00001/PSP/SAVEDATA/ZZZ");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(legacy, path, "DATA.BIN");
    memstick_write_aged_file(legacy, "remaining", 1700001000u);

    NkMemstickPaths layout;
    assert(nk_memstick_layout_paths(saves, &layout));
    assert(nk_platform_mkdir_p(layout.migration));
    memstick_fixture_path(slot_record, layout.migration, "psp-savedata-plan.json");
    write_file_utf8(slot_record, "unchanged per-slot record");
    memstick_fixture_path(checkpoint, layout.migration, "psp-savedata/progress.json");
    memstick_fixture_path(immutable, layout.migration, "psp-savedata/plan.json");
    memstick_fixture_path(kept, layout.kept_copies, "TEST00002/PSP/SAVEDATA/test00001a/DATA.BIN");
    memstick_fixture_path(pending, layout.staging, "PSP/SAVEDATA/ZZZ");
    memstick_start_journal_probe(saves, "interrupt", 84);
    assert(nk_platform_path_missing(checkpoint));
    assert(nk_platform_path_missing(pending));
    assert_file_text(kept, "archive-a");
    char *frozen = read_text_file(immutable);
    assert(frozen && strstr(frozen, "TEST00001A"));

    memstick_start_journal_probe(saves, "partial", 0);
    assert(nk_platform_path_missing(pending));
    char *progress = read_text_file(checkpoint);
    assert(progress && strstr(progress, "\"next_unit\":2"));

    /* An older player changed a source from the already checkpointed group. */
    memstick_fixture_path(legacy, saves, "TEST00001/PSP/SAVEDATA/TEST00001A/DATA.BIN");
    memstick_write_aged_file(legacy, "winner-02", 1700000000u);
    memstick_start_journal_probe(saves, "source-changed", 0);
    assert(nk_platform_path_missing(pending));
    assert_file_text(legacy, "winner-02");
    assert_file_text(checkpoint, progress);
    memstick_write_aged_file(legacy, "winner-01", 1700000000u);

    /* A known absent slot appeared while the old player had control. */
    memstick_fixture_path(path, saves, "Z-ABSENT");
    assert(nk_platform_mkdir_p(path));
    memstick_start_journal_probe(saves, "source-changed", 0);
    assert(nk_platform_remove_empty_dir(path));
    assert_file_text(checkpoint, progress);
    assert(nk_platform_path_missing(pending));

    /* An edited kept copy with identical length and timestamp is still user data. */
    memstick_write_aged_file(kept, "archive-a", 1700004000u);
    memstick_write_aged_file(kept, "archive-b", 1700004000u);
    memstick_start_journal_probe(saves, "target-changed", 0);
    assert_file_text(kept, "archive-b");
    assert_file_text(checkpoint, progress);
    assert(nk_platform_path_missing(pending));
    memstick_write_aged_file(kept, "archive-a", 1700004000u);

    const char *foreign = "{\"schema_version\":1,\"plan_sha256\":\""
                          "0000000000000000000000000000000000000000000000000000000000000000"
                          "\",\"next_unit\":2}\n";
    write_file_utf8(checkpoint, foreign);
    memstick_start_journal_probe(saves, "checkpoint-invalid", 0);
    assert_file_text(checkpoint, foreign);
    assert_file_text(immutable, frozen);
    assert_file_text(slot_record, "unchanged per-slot record");
    write_file_utf8(checkpoint, progress);

    assert(nk_platform_mkdir_p(layout.stick));
    memstick_fixture_path(path, layout.stick, "USER.BIN");
    write_file_utf8(path, "active original");
    memstick_start_journal_probe(saves, "active-stick", 0);
    assert_file_text(path, "active original");
    memstick_fixture_path(path, saves, "fixture-active");
    assert(nk_rename_noreplace_utf8(layout.stick, path) == 0);

    memstick_start_journal_probe(saves, "complete", 0);
    char *done = read_text_file(checkpoint);
    assert(done && strstr(done, "\"next_unit\":3"));
    uint64_t done_identity[3], repeated_identity[3];
    nk_platform_file_change_identity(checkpoint, &done_identity[0], &done_identity[1],
                                      &done_identity[2]);
    assert(done_identity[1] || done_identity[2]);
    memstick_start_journal_probe(saves, "complete", 0);
    nk_platform_file_change_identity(checkpoint, &repeated_identity[0], &repeated_identity[1],
                                      &repeated_identity[2]);
    assert(memcmp(done_identity, repeated_identity, sizeof(done_identity)) == 0);
    assert_file_text(checkpoint, done);
    assert_file_text(immutable, frozen);
    assert_file_text(legacy, "winner-01");
    assert_file_text(kept, "archive-a");
    memstick_fixture_path(path, pending, "DATA.BIN");
    assert_file_text(path, "remaining");
    memstick_fixture_path(path, saves, "fixture-active/USER.BIN");
    assert_file_text(path, "active original");
    NkMemstickLayout moving;
    assert(nk_memstick_layout_read(saves, &moving, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(moving.state == NK_MEMSTICK_STATE_MOVING);
    nk_memstick_layout_free(&moving);
    free(done);
    free(progress);
    free(frozen);
}

/* #2744: the shared Memory Stick is <saves>/Memory Stick on every platform and in every override,
 * and its layout record <saves>/nakagawa-saves.json is schema_version 1, with a newer one refused
 * by name (SAVES_LAYOUT_NEWER) and a damaged or unreadable one kept, never replaced. Synthetic
 * folders only. */
static void memstick_bring_test_write(const char *root, const char *side, const char *name,
                                      const char *data, const char *metadata) {
    char relative[NK_MAX_PATH], folder[NK_MAX_PATH], file[NK_MAX_PATH];
    int length = snprintf(relative, sizeof(relative), "%s/PSP/SAVEDATA/%s", side, name);
    assert(length > 0 && (size_t)length < sizeof(relative));
    memstick_fixture_path(folder, root, relative);
    assert(nk_platform_mkdir_p(folder));
    memstick_fixture_path(file, folder, "DATA.BIN");
    write_file_utf8(file, data);
    memstick_fixture_path(file, folder, "PARAM.SFO");
    write_file_utf8(file, metadata);
}

typedef struct {
    char first[NK_MAX_PATH];
    size_t count;
} BringInReceipts;

static bool memstick_bring_test_receipt(const char *name, bool is_dir, void *opaque) {
    BringInReceipts *receipts = opaque;
    if (!is_dir && strlen(name) == 69u && !strcmp(name + 64u, ".json")) {
        if (!receipts->count) memcpy(receipts->first, name, 70u);
        ++receipts->count;
    }
    return true;
}

/* Whether a Bring In of the save `name` from `slot` fits this host's path limit, computed
   here from the documented layout rather than asked of the code under test. The binding
   paths are the deepest published file, <name>/<file>, at its destination (KEEP: Kept
   copies/<slot>/Bring In/<64-hex generation>/PSP/SAVEDATA; otherwise the stick's
   PSP/SAVEDATA) and the completion receipt <journal>/bring-in/<slot>/<64-hex>.json. Every
   other path Bring In makes for these fixtures is shorter, and a folder it makes in place
   sits at least 12 characters above the deepest file. *deepest is the longer of the two. */
static bool memstick_bring_in_fits(const NkMemstickPaths *paths, const char *slot,
                                   const char *name, const char *file, bool keep,
                                   size_t *deepest) {
    static const char generation[] =
        "0000000000000000000000000000000000000000000000000000000000000000";
    const char sep = nk_platform_path_separator();
    char folded[64], published[NK_MAX_PATH * 2], receipt[NK_MAX_PATH * 2];
    size_t length = strlen(slot);
    assert(length < sizeof(folded));
    for (size_t i = 0; i <= length; ++i)
        folded[i] = (char)tolower((unsigned char)slot[i]);
    int a = keep
        ? snprintf(published, sizeof(published), "%s%c%s%cBring In%c%s%cPSP%cSAVEDATA%c%s%c%s",
                   paths->kept_copies, sep, slot, sep, sep, generation, sep, sep, sep, name,
                   sep, file)
        : snprintf(published, sizeof(published), "%s%cPSP%cSAVEDATA%c%s%c%s", paths->stick,
                   sep, sep, sep, name, sep, file);
    int b = snprintf(receipt, sizeof(receipt), "%s%cbring-in%c%s%c%s.json", paths->migration,
                     sep, sep, folded, sep, generation);
    assert(a > 0 && (size_t)a < sizeof(published) && b > 0 && (size_t)b < sizeof(receipt));
    *deepest = strlen(published) > strlen(receipt) ? strlen(published) : strlen(receipt);
    return strlen(published) < NK_MAX_PATH && strlen(receipt) < NK_MAX_PATH &&
           !nk_platform_path_exceeds_limit(published, false) &&
           !nk_platform_path_exceeds_limit(receipt, false);
}

/* The leg cannot run here: Bring In must name the limit, write nothing, and the run ends in
   SKIP. `offer` is the offer the leg was about to bring in. */
static void memstick_bring_in_skip_leg(const char *leg, const char *root, const char *slot,
                                       const NkMemstickPaths *paths,
                                       const NkMemstickPlanUnit *offer, size_t deepest) {
    char journal[NK_MAX_PATH], folded[64], kept[NK_MAX_PATH], relative[NK_MAX_PATH];
    size_t length = strlen(slot);
    assert(length < sizeof(folded));
    for (size_t i = 0; i <= length; ++i)
        folded[i] = (char)tolower((unsigned char)slot[i]);
    int written = snprintf(relative, sizeof(relative), "bring-in%c%s",
                           nk_platform_path_separator(), folded);
    assert(written > 0 && (size_t)written < sizeof(relative));
    memstick_fixture_path(journal, paths->migration, relative);
    written = snprintf(relative, sizeof(relative), "%s%cBring In", slot,
                       nk_platform_path_separator());
    assert(written > 0 && (size_t)written < sizeof(relative));
    memstick_fixture_path(kept, paths->kept_copies, relative);
    bool journal_before = nk_platform_path_missing(journal);
    bool kept_before = nk_platform_path_missing(kept);
    NkMemstickCollisionResult got = nk_memstick_savedata_bring_in(root, slot, offer);
    assert(got == NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
    assert(!strcmp(nk_memstick_bring_in_result_code(got), "BRING_IN_PATH_TOO_LONG"));
    assert(nk_platform_path_missing(journal) == journal_before);
    assert(nk_platform_path_missing(kept) == kept_before);
    ++s_path_limit_legs_not_run;
    printf("[LAUNCH_TEST] SKIP %s: its Bring In publishes a %lu-character path, past this "
           "host's file-path limit; Bring In returned BRING_IN_PATH_TOO_LONG and wrote nothing "
           "(#3854). Rerun with a shorter TEMP or TMPDIR to run it\n", leg,
           (unsigned long)deepest);
}

/* Setting a copy's time flushes it, and a flush that fails (a full disk) empties the buffer: the
   sync after it succeeded, and a cut-off save would have counted as copied. Only the one write
   fails here; everything after it would succeed. */
static void test_sync_reports_a_write_lost_before(const char *base) {
    puts("[LAUNCH_TEST] A write lost while the time was set fails the sync");
    const NkFileWriteTime when = {1600000000, 0u};
    char path[NK_MAX_PATH];
    memstick_fixture_path(path, base, "lost-write.bin");
    FILE *lost = nk_fopen_utf8(path, "wb");
    assert(lost && fputc('x', lost) == 'x');
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NK_MAX_PATH];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, NK_MAX_PATH) > 0);
    HANDLE other = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(other != INVALID_HANDLE_VALUE && LockFile(other, 0, 0, 16, 0));
    assert(!nk_platform_set_file_write_time(lost, when));
    assert(UnlockFile(other, 0, 0, 16, 0) && CloseHandle(other));
#else
    struct rlimit before, none;
    assert(getrlimit(RLIMIT_FSIZE, &before) == 0);
    none = before;
    none.rlim_cur = 0;
    void (*handler)(int) = signal(SIGXFSZ, SIG_IGN);
    assert(setrlimit(RLIMIT_FSIZE, &none) == 0);
    const bool set = nk_platform_set_file_write_time(lost, when);
    assert(setrlimit(RLIMIT_FSIZE, &before) == 0);
    (void)signal(SIGXFSZ, handler);
    assert(!set);
#endif
    assert(!nk_platform_sync_file(lost));
    (void)fclose(lost);
}

static int64_t memstick_save_seconds(const char *stick, const char *save) {
    char relative[NK_MAX_PATH], path[NK_MAX_PATH];
    NkFileWriteTime when = {0};
    snprintf(relative, sizeof(relative), "PSP/SAVEDATA/%s/PARAM.SFO", save);
    memstick_fixture_path(path, stick, relative);
    FILE *file = nk_platform_open_regular_file(path);
    assert(file && nk_platform_file_write_time(file, &when));
    fclose(file);
    return when.seconds;
}

/* #5559: a game shows the write time of a save's PARAM.SFO as its date and opens the list on the
   newest one. The copies of the first move and of Bring In got the time of the copy. */
static void test_memstick_copies_keep_the_date(const char *base) {
    puts("[LAUNCH_TEST] The first move and Bring In keep each save's date");
    const char *slot = "TEST00001";
    char root[NK_MAX_PATH], path[NK_MAX_PATH];
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickSavePlan plan;
    NkMemstickPlanUnit offer;
    NkFileLock lock;
    memstick_fixture_path(root, base, "memstick-dates");
    assert(nk_memstick_layout_paths(root, &paths));
    memstick_bring_test_write(root, slot, "A-NEWER", "A000", "AM00");
    memstick_fixture_path(path, root, "TEST00001/PSP/SAVEDATA/A-NEWER/PARAM.SFO");
    memstick_write_aged_file(path, "AM00", 1700000500u);
    memstick_bring_test_write(root, slot, "B-OLDER", "B000", "BM00");
    memstick_fixture_path(path, root, "TEST00001/PSP/SAVEDATA/B-OLDER/PARAM.SFO");
    memstick_write_aged_file(path, "BM00", 1600000000u);
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    const NkMemstickPlanInput input = {slot, slot};
    assert(nk_memstick_plan_savedata(root, &input, 1u, &plan));
    assert(nk_memstick_savedata_move_begin(root, &plan) == NK_MEMSTICK_COLLISION_COPIED);
    bool complete = false;
    assert(nk_memstick_savedata_move_resume(root, 0u, &complete) == NK_MEMSTICK_COLLISION_COPIED);
    assert(complete);
    nk_memstick_save_plan_free(&plan);
    printf("   dates after the move: %lld and %lld\n",
           (long long)memstick_save_seconds(paths.staging, "A-NEWER"),
           (long long)memstick_save_seconds(paths.staging, "B-OLDER"));
    assert(memstick_save_seconds(paths.staging, "A-NEWER") == 1700000500);
    assert(memstick_save_seconds(paths.staging, "B-OLDER") == 1600000000);

    /* Set up the fixture's READY stick, as the Bring In test does. */
    assert(nk_rename_noreplace_utf8(paths.staging, paths.stick) == 0);
    layout.state = NK_MEMSTICK_STATE_READY;
    assert(nk_memstick_layout_put_source(&layout, slot, NK_MEMSTICK_SOURCE_MOVED,
                                         ".nakagawa-migration/psp-savedata/plan.json", NULL,
                                         NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    nk_platform_file_lock_release(&lock);
    memstick_bring_test_write(root, slot, "C-LATER", "C000", "CM00");
    memstick_fixture_path(path, root, "TEST00001/PSP/SAVEDATA/C-LATER/PARAM.SFO");
    memstick_write_aged_file(path, "CM00", 1650000000u);
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "C-LATER"));
    assert(nk_memstick_savedata_bring_in(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(memstick_save_seconds(paths.stick, "C-LATER") == 1650000000);
    assert(memstick_save_seconds(paths.stick, "A-NEWER") == 1700000500);
}

static void test_memstick_bring_in(const char *base) {
    puts("[LAUNCH_TEST] READY Memory Stick Bring In preserves active progress and resumes");
    char root[NK_MAX_PATH], path[NK_MAX_PATH], journal[NK_MAX_PATH], receipt[NK_MAX_PATH];
    char kept[NK_MAX_PATH], bucket[NK_MAX_PATH], relative[NK_MAX_PATH];
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkFileLock lock;
    NkMemstickPlanUnit offer, stale;
    const char *slot = "TEST00001";
    memstick_fixture_path(root, base, "memstick-bring-in");
    assert(nk_memstick_layout_paths(root, &paths));
    memstick_bring_test_write(root, slot, "A-BOTH", "A000", "AM00");
    memstick_bring_test_write(root, slot, "B-OLD", "B000", "BM00");
    memstick_bring_test_write(root, slot, "C-SHARED", "C000", "CM00");
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) ==
           NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED);
    const NkMemstickPlanInput input = {slot, slot};
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_savedata(root, &input, 1u, &plan));
    assert(nk_memstick_savedata_move_begin(root, &plan) == NK_MEMSTICK_COLLISION_COPIED);
    bool complete = false;
    assert(nk_memstick_savedata_move_resume(root, 0u, &complete) == NK_MEMSTICK_COLLISION_COPIED);
    assert(complete);
    nk_memstick_save_plan_free(&plan);
    /* Set up the fixture's READY stick. Promotion is a separate operation. */
    assert(nk_rename_noreplace_utf8(paths.staging, paths.stick) == 0);
    layout.state = NK_MEMSTICK_STATE_READY;
    assert(nk_memstick_layout_put_source(&layout, slot, NK_MEMSTICK_SOURCE_MOVED,
                                         ".nakagawa-migration/psp-savedata/plan.json", NULL,
                                         NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    nk_platform_file_lock_release(&lock);
    char *ready = read_text_file(paths.record);
    assert(ready);

    memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, "C-SHARED", "CNEW", "CM02");
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!offer.name[0]);  /* shared-only progress is no offer */
    memstick_fixture_path(path, root, "TEST00001/PSP/SAVEDATA/B-OLD/DATA.BIN");
    memstick_write_aged_file(path, "B000", 1700000000u);
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!offer.name[0]);  /* a timestamp-only legacy edit is no offer */

    memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, "A-BOTH", "ANEW", "AM02");
    memstick_bring_test_write(root, slot, "A-BOTH", "AOLD", "AM01");
    memstick_bring_test_write(root, slot, "B-OLD", "BOLD", "BM01");
    memstick_bring_test_write(paths.kept_copies, slot, "A-BOTH", "prior kept", "prior metadata");
    memstick_fixture_path(journal, paths.migration, "bring-in/test00001");
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &stale) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(stale.name, "A-BOTH") && stale.decision == NK_MEMSTICK_PLAN_KEEP);
    assert(nk_platform_path_missing(journal));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_savedata_bring_in(root, slot, &stale) == NK_MEMSTICK_COLLISION_STICK_IN_USE);
    nk_platform_file_lock_release(&lock);
    assert(nk_platform_path_missing(journal));
    memstick_bring_test_write(root, slot, "A-BOTH", "ALTR", "AM01");
    assert(nk_memstick_savedata_bring_in(root, slot, &stale) == NK_MEMSTICK_COLLISION_SOURCE_CHANGING);
    assert(nk_platform_path_missing(journal));
    memstick_bring_test_write(root, slot, "A-BOTH", "AOLD", "AM01");
    size_t deepest;
    if (!memstick_bring_in_fits(&paths, slot, "A-BOTH", "PARAM.SFO", true, &deepest)) {
        memstick_bring_in_skip_leg("memstick-bring-in", root, slot, &paths, &stale, deepest);
        free(ready);
        return;
    }
    assert(nk_memstick_savedata_bring_in(root, slot, &stale) == NK_MEMSTICK_COLLISION_COPIED);

    BringInReceipts found = {0};
    assert(nk_platform_list_dir(journal, memstick_bring_test_receipt, &found));
    assert(found.count == 1u);
    memstick_fixture_path(receipt, journal, found.first);
    char *completed = read_text_file(receipt);
    assert(completed && strstr(completed, "\"unit\":\"A-BOTH\""));
    memstick_fixture_path(bucket, paths.kept_copies, "TEST00001/Bring In");
    int length = snprintf(relative, sizeof(relative), "%.64s/PSP/SAVEDATA/A-BOTH", found.first);
    assert(length > 0 && (size_t)length < sizeof(relative));
    memstick_fixture_path(kept, bucket, relative);
    memstick_fixture_path(path, kept, "DATA.BIN");
    assert_file_text(path, "AOLD");
    memstick_fixture_path(path, kept, "PARAM.SFO");
    assert_file_text(path, "AM01");
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/A-BOTH/DATA.BIN");
    assert_file_text(path, "ANEW");
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/A-BOTH/PARAM.SFO");
    assert_file_text(path, "AM02");
    memstick_fixture_path(path, paths.kept_copies, "TEST00001/PSP/SAVEDATA/A-BOTH/DATA.BIN");
    assert_file_text(path, "prior kept");
    memstick_fixture_path(path, root, "TEST00001/PSP/SAVEDATA/A-BOTH/DATA.BIN");
    assert_file_text(path, "AOLD");

    /* Model a process exit after whole-unit publication and before the receipt.
       The next process must verify the retained output before recording completion. */
    assert(nk_remove_utf8(receipt) == 0);
    memstick_fixture_path(path, kept, "PARAM.SFO");
    write_file_utf8(path, "BAD!");
    assert(nk_memstick_savedata_bring_in(root, slot, &stale) ==
           NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT);
    assert(nk_platform_path_missing(receipt));
    write_file_utf8(path, "AM01");
    /* The retained output, once published, can prove the prior version even
       if the older player has edited its source again. */
    memstick_bring_test_write(root, slot, "A-BOTH", "AEXT", "AM03");
    memstick_start_journal_probe(root, "bring-in-resume", 0);
    assert_file_text(receipt, completed);
    memstick_bring_test_write(root, slot, "A-BOTH", "AOLD", "AM01");
    assert(nk_memstick_savedata_bring_in(root, slot, &stale) == NK_MEMSTICK_COLLISION_COPIED);
    assert_file_text(receipt, completed);
    free(completed);
    memset(&found, 0, sizeof(found));
    assert(nk_platform_list_dir(journal, memstick_bring_test_receipt, &found) && found.count == 1u);

    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "B-OLD") && offer.decision == NK_MEMSTICK_PLAN_KEEP);
    assert(nk_memstick_savedata_bring_in(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/B-OLD/DATA.BIN");
    assert_file_text(path, "B000");
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/C-SHARED/DATA.BIN");
    assert_file_text(path, "CNEW");
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!offer.name[0]);
    memstick_bring_test_write(root, slot, "D-NEW", "DOLD", "DM01");
    memstick_bring_test_write(root, slot, "E-SAME", "ESAM", "EM00");
    memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, "e-same", "ESAM", "EM00");
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "D-NEW") && offer.decision == NK_MEMSTICK_PLAN_STAGE);
    assert(nk_memstick_savedata_bring_in(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/D-NEW/DATA.BIN");
    assert_file_text(path, "DOLD");
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "E-SAME") && offer.decision == NK_MEMSTICK_PLAN_DEDUPLICATE);
    assert(nk_memstick_savedata_bring_in(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!offer.name[0]);
    assert_file_text(paths.record, ready);
    free(ready);
}

/* #3854: a Bring In whose retained copy would pass this host's file-path limit is refused by
   name, BRING_IN_PATH_TOO_LONG, before anything is written. It used to stop part-way with
   BRING_IN_DESTINATION_CONFLICT when a folder of Kept copies/<slot>/Bring In/<generation>
   could not be made, or to publish a copy whose files no later read could open. One
   character shorter, the same Bring In completes. The saves folder is padded to a chosen
   length; the limit is MAX_PATH on Windows without long paths and NK_MAX_PATH elsewhere.
   A KEEP leg (the slot's save collides with the stick's copy) is bound by its retained file,
   saves + 126 characters; a STAGE leg (no stick copy of that save; another save on the stick)
   publishes to the stick and is bound by its completion receipt, saves + 109. A wide STAGE
   leg adds two files to the save: 60 two-byte characters (120 UTF-8 bytes, 60 UTF-16 units)
   and 70 ASCII characters. Windows counts UTF-16 units, so the ASCII file binds: in the unit's
   scratch copy it is saves + 113. */
/* Everything below `folder`, one line each with what the file holds, in the order of the names. */
typedef struct {
    char *lines[128];
    size_t count;
    char folder[NK_MAX_PATH];
} BringTree;

static bool bring_tree_add(const char *name, bool is_dir, void *context) {
    BringTree *tree = context;
    char path[NK_MAX_PATH], outer[NK_MAX_PATH];
    if (!strcmp(name, ".nakagawa-stick.lock")) return true;
    memstick_fixture_path(path, tree->folder, name);
    char *text = is_dir ? NULL : read_text_file(path);
    const size_t room = strlen(path) + (text ? strlen(text) : 0u) + 4u;
    assert(tree->count < sizeof(tree->lines) / sizeof(tree->lines[0]) && (is_dir || text));
    char *line = malloc(room);
    assert(line);
    snprintf(line, room, "%s%s%s", path, is_dir ? "/" : "=", text ? text : "");
    free(text);
    tree->lines[tree->count++] = line;
    if (is_dir) {
        memcpy(outer, tree->folder, sizeof(outer));
        memcpy(tree->folder, path, sizeof(tree->folder));
        assert(nk_platform_list_dir(path, bring_tree_add, tree));
        memcpy(tree->folder, outer, sizeof(tree->folder));
    }
    return true;
}

static int bring_tree_order(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

static void bring_tree_read(const char *folder, BringTree *tree) {
    memset(tree, 0, sizeof(*tree));
    snprintf(tree->folder, sizeof(tree->folder), "%s", folder);
    assert(nk_platform_list_dir(folder, bring_tree_add, tree));
    qsort(tree->lines, tree->count, sizeof(tree->lines[0]), bring_tree_order);
}

static void bring_tree_free(BringTree *tree) {
    for (size_t i = 0u; i < tree->count; ++i) free(tree->lines[i]);
    tree->count = 0u;
}

/* The saves folder is as it was, and what was read of it is freed. */
static void bring_tree_unchanged(const char *folder, const BringTree *before) {
    BringTree after;
    bring_tree_read(folder, &after);
    for (size_t i = 0u; i < after.count && i < before->count; ++i) {
        if (strcmp(after.lines[i], before->lines[i]) != 0)
            fprintf(stderr, "[LAUNCH_TEST] was %.300s\n              is %.300s\n", before->lines[i], after.lines[i]);
        assert(!strcmp(after.lines[i], before->lines[i]));
    }
    if (after.count > before->count)
        fprintf(stderr, "[LAUNCH_TEST] left behind: %.300s\n", after.lines[before->count]);
    assert(after.count == before->count);
    bring_tree_free(&after);
}

typedef enum { BRING_STEP_STOP, BRING_STEP_CHANGE_SOURCE, BRING_STEP_TAKE_SOURCE } BringStepAction;

typedef struct {
    BringStepAction action;
    unsigned at, calls;     /* acts on call number `at`, from 1, or on the first after it that can */
    unsigned looking;       /* calls before the copy began */
    bool acted;
    uint64_t done, total;   /* as last told */
    bool backwards;
    char source[NK_MAX_PATH], away[NK_MAX_PATH], file[NK_MAX_PATH];
} BringStep;

static bool bring_step(void *context, uint64_t done, uint64_t total) {
    BringStep *step = context;
    if (total && (done < step->done || done > total)) step->backwards = true;
    step->done = total ? done : 0u;
    step->total = total;
    if (!total) ++step->looking;
    assert(!(step->acted && step->action == BRING_STEP_STOP)); /* asked no more once it said no */
    if (++step->calls < step->at || step->at == 0u || step->acted) return true;
    if (step->action == BRING_STEP_STOP) {
        step->acted = true;
        return false;
    }
    /* Windows moves no folder that is being listed, and lets nobody write to a file that Bring In
       reads: there the change comes at the next question that allows it. */
    if (step->action == BRING_STEP_TAKE_SOURCE) {
        step->acted = nk_rename_utf8(step->source, step->away) == 0;
    } else {
        FILE *file = nk_fopen_utf8(step->file, "wb");
        if (file) {
            assert(fputs("saved by the older player meanwhile", file) >= 0);
            assert(fclose(file) == 0);
            step->acted = true;
        }
    }
#if !defined(_WIN32) && !defined(_WIN64)
    assert(step->acted);
#endif
    return true;
}

static bool bring_first_folder(const char *name, bool is_dir, void *context) {
    assert(is_dir);
    snprintf(context, NK_MAX_PATH, "%s", name);
    return false;
}

/* A Bring In on a worker (nk_memstick_savedata_bring_in_watched), stopped, or with its old folder
 * gone or changed, at each of its steps in turn: the save comes whole, or everything is as it was. */
static void test_memstick_bring_in_whole_or_nothing(const char *base) {
    puts("[LAUNCH_TEST] Bring In is whole or leaves nothing: stopped, source gone or changed, full disk");
    static const char *const slot = "TEST00001";
    char big[40001];
    memset(big, 'b', sizeof(big) - 1u);
    big[sizeof(big) - 1u] = '\0';
    /* A new save, one whose name the stick has, one that is already there, and a stick without PSP,
       and one whose PSP/SAVEDATA is empty and stays. */
    enum { WHOLE_NEW, WHOLE_KEEP, WHOLE_SAME, WHOLE_NO_PSP, WHOLE_EMPTY, WHOLE_CASES };
    static const char *const folders[WHOLE_CASES] = {"bring-whole", "bring-whole-keep",
                                                     "bring-whole-same", "bring-whole-bare",
                                                     "bring-whole-empty"};
    static const NkMemstickPlanDecision decisions[WHOLE_CASES] = {
        NK_MEMSTICK_PLAN_STAGE, NK_MEMSTICK_PLAN_KEEP, NK_MEMSTICK_PLAN_DEDUPLICATE,
        NK_MEMSTICK_PLAN_STAGE, NK_MEMSTICK_PLAN_STAGE};
    for (int which = 0; which < WHOLE_CASES; ++which) {
        const bool keep = which == WHOLE_KEEP, same = which == WHOLE_SAME;
        char root[NK_MAX_PATH], path[NK_MAX_PATH], unit[NK_MAX_PATH], whole[NK_MAX_PATH];
        NkMemstickPaths paths;
        NkMemstickLayout layout;
        NkMemstickPlanUnit offer;
        BringTree before;
        BringStep step;
        memstick_fixture_path(root, base, folders[which]);
        assert(nk_memstick_layout_paths(root, &paths));
        for (int side = same ? 1 : 0; side >= 0; --side) {
            memstick_fixture_path(unit, root, side ? "Memory Stick/PSP/SAVEDATA/A-SAVE"
                                                   : "TEST00001/PSP/SAVEDATA/A-SAVE");
            memstick_fixture_path(path, unit, "PICS");
            assert(nk_platform_mkdir_p(path));
            memstick_fixture_path(path, unit, "DATA.BIN");
            write_file_utf8(path, big);
            memstick_fixture_path(path, unit, "PICS/ICON0.PNG");
            write_file_utf8(path, big + 20000);
            memstick_fixture_path(path, unit, "PARAM.SFO");
            write_file_utf8(path, "metadata");
        }
        memstick_fixture_path(path, root, "Memory Stick/PSP/SAVEDATA");
        if (which == WHOLE_NO_PSP) assert(nk_platform_mkdir_p(paths.stick));
        else if (which == WHOLE_EMPTY) assert(nk_platform_mkdir_p(path));
        else memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, keep ? "A-SAVE" : "OTHER", "here", "HM00");
        assert(nk_platform_mkdir_p(paths.migration));
        assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
        assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
        nk_memstick_layout_free(&layout);
        size_t deepest;
        assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
        assert(!strcmp(offer.name, "A-SAVE") &&
               offer.decision == decisions[which]);
        if (!memstick_bring_in_fits(&paths, slot, "A-SAVE", "PICS/ICON0.PNG", keep, &deepest)) {
            memstick_bring_in_skip_leg(folders[which], root, slot, &paths, &offer, deepest);
            continue;
        }
        bring_tree_read(root, &before);
        const NkMemstickBringWatch watch = {bring_step, &step};

#if !defined(_WIN32) && !defined(_WIN64)
        /* A disk that takes 20,000 bytes of a file and no more. */
        struct rlimit limit, small;
        assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
        small = limit;
        small.rlim_cur = 20000;
        void (*handler)(int) = signal(SIGXFSZ, SIG_IGN);
        assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
        NkMemstickCollisionResult full = nk_memstick_savedata_bring_in(root, slot, &offer);
        assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
        (void)signal(SIGXFSZ, handler);
        assert(full == (same ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_IO));
        if (same) { /* nothing big to write: it only takes note of the save */
            memstick_fixture_path(path, paths.migration, "bring-in");
            assert(nk_platform_remove_tree(path, NULL));
        }
        bring_tree_unchanged(root, &before);
#endif

        for (int action = BRING_STEP_TAKE_SOURCE; action >= BRING_STEP_STOP; --action) {
            unsigned refused = 0u;
            for (unsigned at = 1u;; ++at) {
                memset(&step, 0, sizeof(step));
                step.action = (BringStepAction)action;
                step.at = at;
                memcpy(step.source, unit, sizeof(step.source));
                memstick_fixture_path(step.away, base, "bring-source-away");
                memstick_fixture_path(step.file, unit, "PARAM.SFO");
                NkMemstickCollisionResult got =
                    nk_memstick_savedata_bring_in_watched(root, slot, &offer, &watch);
                assert(!step.backwards);
                if (step.acted && action == BRING_STEP_TAKE_SOURCE)
                    assert(nk_rename_utf8(step.away, unit) == 0);
                if (action == BRING_STEP_CHANGE_SOURCE) write_file_utf8(step.file, "metadata");
                /* A run without the change tests nothing, on Windows too. */
                assert(step.acted || (action == BRING_STEP_STOP && got == NK_MEMSTICK_COLLISION_COPIED));
                if (got == NK_MEMSTICK_COLLISION_COPIED) break;
                assert(action == BRING_STEP_STOP
                           ? got == NK_MEMSTICK_COLLISION_STOPPED
                           : got == NK_MEMSTICK_COLLISION_SOURCE_CHANGING ||
                                 got == NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE);
                bring_tree_unchanged(root, &before);
                ++refused;
            }
            assert(refused > (same ? 4u : 20u));
            if (action != BRING_STEP_STOP) {
                /* It ended whole with the old folder gone or changed after its last read. For the next
                   round the copy goes: this fixture's own stick, not the player's. */
                assert(step.acted);
                if (keep) assert(nk_platform_remove_tree(paths.kept_copies, NULL));
                else if (!same) {
                    memstick_fixture_path(path, paths.stick,
                                          which == WHOLE_NO_PSP ? "PSP" : "PSP/SAVEDATA/A-SAVE");
                    assert(nk_platform_remove_tree(path, NULL));
                }
                memstick_fixture_path(path, paths.migration, "bring-in");
                assert(nk_platform_remove_tree(path, NULL));
                bring_tree_unchanged(root, &before);
            }
        }
        assert(!step.acted && (same ? step.total == 0u : step.total > 0u && step.done == step.total));
        bring_tree_free(&before);
        if (keep) {
            char generation[NK_MAX_PATH], name[NK_MAX_PATH] = "";
            memstick_fixture_path(path, paths.kept_copies, "TEST00001/Bring In");
            (void)nk_platform_list_dir(path, bring_first_folder, name);
            assert(name[0]);
            memstick_fixture_path(generation, path, name);
            memstick_fixture_path(whole, generation, "PSP/SAVEDATA/A-SAVE");
        } else {
            memstick_fixture_path(whole, paths.stick, "PSP/SAVEDATA/A-SAVE");
        }
        memstick_fixture_path(path, whole, "DATA.BIN");
        assert_file_text(path, big);
        memstick_fixture_path(path, whole, "PICS/ICON0.PNG");
        assert_file_text(path, big + 20000);
        memstick_fixture_path(path, whole, "PARAM.SFO");
        assert_file_text(path, "metadata");
        assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
        assert(!offer.name[0]);
    }
}

/* On a slow drive each question lets Cancel through: one for every file at least, in each of the
 * four walks over the old save before the copy begins (its entries, its blocks, the lengths of the
 * new paths, the sizes). */
static void test_memstick_bring_in_asks_at_every_file(const char *base) {
    puts("[LAUNCH_TEST] Bring In asks whether to stop at every file of a save with many");
    enum { FILES = 60 };
    char root[NK_MAX_PATH], unit[NK_MAX_PATH], path[NK_MAX_PATH], name[32];
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickPlanUnit offer;
    BringStep step;
    size_t deepest;
    memstick_fixture_path(root, base, "bring-asks");
    assert(nk_memstick_layout_paths(root, &paths));
    memstick_fixture_path(unit, root, "TEST00001/PSP/SAVEDATA/MANY");
    assert(nk_platform_mkdir_p(unit) && nk_platform_mkdir_p(paths.stick));
    for (int i = 0; i < FILES; ++i) {
        snprintf(name, sizeof(name), "PART%02d.BIN", i);
        memstick_fixture_path(path, unit, name);
        write_file_utf8(path, "x");
    }
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    assert(nk_memstick_savedata_bring_in_offer(root, "TEST00001", &offer) == NK_MEMSTICK_COLLISION_COPIED);
    if (!memstick_bring_in_fits(&paths, "TEST00001", "MANY", "PART00.BIN", false, &deepest)) {
        memstick_bring_in_skip_leg("bring-asks", root, "TEST00001", &paths, &offer, deepest);
        return;
    }
    memset(&step, 0, sizeof(step));
    const NkMemstickBringWatch watch = {bring_step, &step};
    assert(nk_memstick_savedata_bring_in_watched(root, "TEST00001", &offer, &watch) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(step.looking >= 4u * FILES);
}

typedef struct { unsigned calls; } AskedLook;
static bool asked_look_stop(void *context) { ++((AskedLook *)context)->calls; return false; }

/* Telling whose the stick's saves are asks for each receipt of Bring In: once in the list of them and
   once before it is read, beside the save that it brought to the stick. */
static void test_memstick_reading_owners_asks_at_every_receipt(const char *base) {
    puts("[LAUNCH_TEST] Reading whose a save is asks whether to stop at every receipt");
    enum { SAVES = 12 };
    char root[NK_MAX_PATH], name[32], error[256];
    NkMemstickPaths paths;
    NkMemstickSavePlan plan;
    NkFileLock lock;
    memstick_fixture_path(root, base, "owners-ask");
    memstick_bring_test_write(root, "TEST00001", "MOVED", "moved", "HM00");
    assert(nk_memstick_layout_paths(root, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_plan_stock_legacy(root, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_prepare_shared(root, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    for (int i = 0; i < SAVES; ++i) {
        snprintf(name, sizeof(name), "MINE%05d", i);
        memstick_bring_test_write(root, "TEST00001", name, "mine", "HM00");
    }
    const char *const slots[] = {"TEST00001"};
    NkMemstickOwnerGame game;
    memset(&game, 0, sizeof(game));
    game.disc_id = game.claims_id = slots[0];
    game.slots = slots;
    game.slot_count = 1u;
    unsigned asked[2];
    for (int brought = 0; brought < 2; ++brought) {
        for (int i = 0; brought && i < SAVES; ++i) {
            NkMemstickPlanUnit offer;
            size_t deepest;
            assert(nk_memstick_savedata_bring_in_offer(root, slots[0], &offer) == NK_MEMSTICK_COLLISION_COPIED);
            if (!memstick_bring_in_fits(&paths, slots[0], offer.name, "DATA.BIN", false, &deepest)) {
                memstick_bring_in_skip_leg("owners-ask", root, slots[0], &paths, &offer, deepest);
                return;
            }
            assert(nk_memstick_savedata_bring_in(root, slots[0], &offer) == NK_MEMSTICK_COLLISION_COPIED);
        }
        AskedLook counter = {0u};
        const NkMemstickChangedLook look = {NULL, asked_look_stop, &counter, NULL};
        NkMemstickGameUnits units;
        assert(nk_memstick_look_game_units(root, &game, 1u, 0u, &look, &units, error, sizeof(error)) ==
               NK_MEMSTICK_OWNERSHIP_OK);
        assert(units.unit_count == (brought ? SAVES + 1u : 1u));
        nk_memstick_game_units_free(&units);
        asked[brought] = counter.calls;
    }
    assert(asked[1] >= asked[0] + 3u * SAVES);
}

/* #6085: the Saves page's look finds the offer and both dates, changes nothing, can be stopped at
   every question, and then holds no answer. */
static void test_memstick_bring_in_look(const char *base) {
    puts("[LAUNCH_TEST] The look for a save to bring in can be stopped anywhere and only reads");
    char root[NK_MAX_PATH], unit[NK_MAX_PATH], path[NK_MAX_PATH];
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickPlanUnit offer;
    NkMemstickBringLook look;
    BringTree before;
    int64_t offered_at, stick_at;
    memstick_fixture_path(root, base, "bring-look");
    assert(nk_memstick_layout_paths(root, &paths));
    for (int side = 0; side < 2; ++side) {
        memstick_fixture_path(unit, root, side ? "Memory Stick/PSP/SAVEDATA/A-SAVE"
                                               : "TEST00001/PSP/SAVEDATA/A-SAVE");
        assert(nk_platform_mkdir_p(unit));
        memstick_fixture_path(path, unit, "DATA.BIN");
        memstick_write_aged_file(path, side ? "the stick's" : "the older one",
                                 side ? 1765000000u : 1765800000u);
    }
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    bring_tree_read(root, &before);
    BringStep step;
    unsigned at = 1u;
    for (;; ++at) {
        memset(&step, 0, sizeof(step));
        step.at = at;
        const NkMemstickBringWatch watch = {bring_step, &step};
        const NkMemstickCollisionResult result =
            nk_memstick_bring_in_look(root, "TEST00001", &watch, &look);
        bring_tree_unchanged(root, &before);
        assert(look.result == result);
        if (result != NK_MEMSTICK_COLLISION_STOPPED) break;
        assert(!look.offer.name[0] && !look.dated);
    }
    assert(at > 4u && look.result == NK_MEMSTICK_COLLISION_COPIED && look.dated);
    assert(!strcmp(look.offer.name, "A-SAVE") && look.offer.decision == NK_MEMSTICK_PLAN_KEEP);
    assert(look.offered_at == 1765800000 && look.stick_at == 1765000000);
    assert(nk_memstick_savedata_bring_in_offer(root, "TEST00001", &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!memcmp(offer.digest, look.offer.digest, sizeof(offer.digest)));
    offer.has_written = false; /* as an interrupted Bring In's record gives it */
    assert(nk_memstick_bring_in_times(root, &offer, &offered_at, &stick_at) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(offered_at == look.offered_at && stick_at == look.stick_at);
    bring_tree_free(&before);
}

static void memstick_bring_in_at_length(const char *base, const char *name, size_t length,
                                        bool keep, bool wide, bool fits) {
    const char sep = nk_platform_path_separator();
    char root[NK_MAX_PATH], path[NK_MAX_PATH];
    /* Bring In measures the saves folder's real path (nk_platform_real_path resolves a
       symlink, or a short 8.3 name on Windows), so the padding starts from that one (#3929). */
    memstick_fixture_path(path, base, name);
    assert(nk_platform_mkdir_p(path));
    assert(nk_platform_real_path(path, root, sizeof(root)));
    size_t used = strlen(root);
    if (used + 2u > length) {
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP %s: the test folder is already %lu characters, so a %lu-character "
               "saves folder cannot be built here (#3854). Rerun with a shorter TEMP or TMPDIR\n",
               name, (unsigned long)used, (unsigned long)length);
        return;
    }
    /* Pad with folders of at most 50 characters until the saves folder is `length` long. */
    while (length - used > 61u) {
        root[used++] = sep;
        memset(root + used, 'p', 50u);
        used += 50u;
        root[used] = '\0';
    }
    root[used++] = sep;
    memset(root + used, 'q', length - used);
    used = length;
    root[used] = '\0';
    assert(strlen(root) == length);
    assert(nk_platform_mkdir_p(root));

    const char *slot = "TEST00003";
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickPlanUnit offer;
    int written;
    assert(nk_memstick_layout_paths(root, &paths));
    /* The save brought in, and the stick's own save beside it. */
    const char *unit = keep ? "A-BOTH" : "B-STAGE";
    const char *other = keep ? "A-BOTH" : "A-OTHER";
    memstick_bring_test_write(root, slot, unit, "AOLD", "AM01");
    memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, other, "ANEW", "AM02");
    char ascii[71], accented[121];
    memset(ascii, 'F', 70u);
    ascii[70] = '\0';
    for (size_t i = 0; i < 60u; ++i) memcpy(accented + 2u * i, "\xc3\xa9", 2u);
    accented[120] = '\0';
    if (wide) {
        char folder[NK_MAX_PATH], file[NK_MAX_PATH];
        written = snprintf(file, sizeof(file), "%s/PSP/SAVEDATA/%s", slot, unit);
        assert(written > 0 && (size_t)written < sizeof(file));
        memstick_fixture_path(folder, root, file);
        memstick_fixture_path(file, folder, ascii);
        write_file_utf8(file, "FFFF");
        memstick_fixture_path(file, folder, accented);
        write_file_utf8(file, "EEEE");
    }
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    /* The legs from NK_MAX_PATH - 109 up (#3862): the receipt (saves + 109), and further out
       the intent (saves + 51), cannot be named at all, so the offer itself reports PATH_TOO_LONG
       and writes nothing; no Bring In runs. These legs run only where the host limit is
       NK_MAX_PATH (the probe above chose it). */
    NkMemstickCollisionResult offer_got =
        nk_memstick_savedata_bring_in_offer(root, slot, &offer);
    if (!fits && length + 109u >= NK_MAX_PATH) {
        if (offer_got != NK_MEMSTICK_COLLISION_PATH_TOO_LONG)
            fprintf(stderr,
                    "offer with a %lu-character saves folder: %s, expected "
                    "BRING_IN_PATH_TOO_LONG\n",
                    (unsigned long)length, nk_memstick_bring_in_result_code(offer_got));
        assert(offer_got == NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
        assert(!strcmp(nk_memstick_bring_in_result_code(offer_got), "BRING_IN_PATH_TOO_LONG"));
        char source[NK_MAX_PATH];
        written = snprintf(source, sizeof(source), "TEST00003/PSP/SAVEDATA/%s/DATA.BIN", unit);
        assert(written > 0 && (size_t)written < sizeof(source));
        memstick_fixture_path(path, root, source);
        assert_file_text(path, "AOLD");
        return;
    }
    assert(offer_got == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, unit) &&
           offer.decision == (keep ? NK_MEMSTICK_PLAN_KEEP : NK_MEMSTICK_PLAN_STAGE));
    char published[NK_MAX_PATH];
    written = snprintf(published, sizeof(published), "%s%cPSP%cSAVEDATA%c%s", paths.stick, sep,
                       sep, sep, unit);
    assert(written > 0 && (size_t)written < sizeof(published));

    NkMemstickCollisionResult got = nk_memstick_savedata_bring_in(root, slot, &offer);
    if (!fits) {
        if (got != NK_MEMSTICK_COLLISION_PATH_TOO_LONG)
            fprintf(stderr, "Bring In with a %lu-character saves folder: %s, expected "
                    "BRING_IN_PATH_TOO_LONG\n", (unsigned long)length,
                    nk_memstick_bring_in_result_code(got));
        assert(got == NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
        assert(!strcmp(nk_memstick_bring_in_result_code(got), "BRING_IN_PATH_TOO_LONG"));
        assert(nk_platform_path_missing(paths.kept_copies));
        memstick_fixture_path(path, paths.migration, "bring-in");
        assert(nk_platform_path_missing(path));
        if (!keep) assert(nk_platform_path_missing(published));
    } else {
        if (got != NK_MEMSTICK_COLLISION_COPIED)
            fprintf(stderr, "Bring In with a %lu-character saves folder: %s, expected %s\n",
                    (unsigned long)length, nk_memstick_bring_in_result_code(got),
                    nk_memstick_bring_in_result_code(NK_MEMSTICK_COLLISION_COPIED));
        assert(got == NK_MEMSTICK_COLLISION_COPIED);
        /* The deepest retained file reads back: the limit is the host's, not one of ours. */
        char journal[NK_MAX_PATH], relative[NK_MAX_PATH];
        BringInReceipts found = {0};
        memstick_fixture_path(journal, paths.migration, "bring-in/test00003");
        assert(nk_platform_list_dir(journal, memstick_bring_test_receipt, &found));
        assert(found.count == 1u);
        if (keep) {
            written = snprintf(relative, sizeof(relative),
                               "TEST00003/Bring In/%.64s/PSP/SAVEDATA/A-BOTH/PARAM.SFO",
                               found.first);
            assert(written > 0 && (size_t)written < sizeof(relative));
            memstick_fixture_path(path, paths.kept_copies, relative);
            assert(strlen(path) == length + 126u);
        } else {
            /* The receipt is the deepest path; the copy is published to the stick. */
            memstick_fixture_path(path, journal, found.first);
            assert(strlen(path) == length + 109u);
            assert(nk_platform_path_missing(paths.kept_copies));
            if (wide) {
                memstick_fixture_path(path, published, ascii);
                assert_file_text(path, "FFFF");
                /* read_text_file opens narrow names only; Bring In verified its bytes. */
                memstick_fixture_path(path, published, accented);
                assert(!nk_platform_path_missing(path));
            }
            memstick_fixture_path(path, published, "PARAM.SFO");
        }
        assert_file_text(path, "AM01");
        assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!offer.name[0]);
    }
    char source[NK_MAX_PATH];
    written = snprintf(source, sizeof(source), "TEST00003/PSP/SAVEDATA/%s/DATA.BIN", unit);
    assert(written > 0 && (size_t)written < sizeof(source));
    memstick_fixture_path(path, root, source);
    assert_file_text(path, "AOLD");
    written = snprintf(path, sizeof(path), "%s%cPSP%cSAVEDATA%c%s%cDATA.BIN", paths.stick,
                       sep, sep, sep, other, sep);
    assert(written > 0 && (size_t)written < sizeof(path));
    assert_file_text(path, "ANEW");
}

/* #3862: a Bring In journal folder that can be named but is not a plain folder is damage, not a
   path past the limit. A regular file where bring-in/<slot> belongs makes the offer, and a
   Bring In of an offer made before it, report BRING_IN_JOURNAL_DAMAGED on every host, so the
   offer's PATH_TOO_LONG answer above is held to names that do not fit. */
static void test_memstick_bring_in_damaged_journal_is_not_a_long_path(const char *base) {
    puts("[LAUNCH_TEST] Bring In names a journal folder that is a file as damaged, not too long (#3862)");
    char root[NK_MAX_PATH], path[NK_MAX_PATH];
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickPlanUnit offer;
    const char *slot = "TEST00004";
    memstick_fixture_path(root, base, "ms-damaged-journal");
    assert(nk_memstick_layout_paths(root, &paths));
    memstick_bring_test_write(root, slot, "B-STAGE", "AOLD", "AM01");
    memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, "A-OTHER", "ANEW", "AM02");
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "B-STAGE"));
    const NkMemstickPlanUnit made = offer;
    memstick_fixture_path(path, paths.migration, "bring-in");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(path, paths.migration, "bring-in/test00004");
    write_file_utf8(path, "not a folder");
    NkMemstickCollisionResult got = nk_memstick_savedata_bring_in_offer(root, slot, &offer);
    if (got != NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED)
        fprintf(stderr, "offer over a journal that is a file: %s, expected BRING_IN_JOURNAL_DAMAGED\n",
                nk_memstick_bring_in_result_code(got));
    assert(got == NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED);
    assert(nk_memstick_savedata_bring_in(root, slot, &made) == NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED);
    assert_file_text(path, "not a folder");
}

static void test_memstick_bring_in_names_a_too_long_path(const char *base) {
    puts("[LAUNCH_TEST] Bring In names a retained copy past the path limit before writing (#3854)");
    char probe[301];
    memset(probe, 'a', 300u);
    probe[300] = '\0';
    /* The retained file <saves>/Kept copies/TEST00003/Bring In/<64>/PSP/SAVEDATA/A-BOTH/
       PARAM.SFO is the saves folder plus 126 characters. */
    if (nk_platform_path_exceeds_limit(probe, false)) {
        /* Windows without long paths: a file path of at most 259 characters. */
        memstick_bring_in_at_length(base, "ms-limit-fit", 133u, true, false, true);
        memstick_bring_in_at_length(base, "ms-limit-over", 134u, true, false, false);
        /* Past the folder creation limit too: this is the BRING_IN_DESTINATION_CONFLICT of
           #3854. */
        memstick_bring_in_at_length(base, "ms-limit-far", 145u, true, false, false);
        /* A STAGE unit: the receipt, saves + 109, binds at 259 characters. */
        memstick_bring_in_at_length(base, "ms-stage-fit", 150u, false, false, true);
        memstick_bring_in_at_length(base, "ms-stage-over", 151u, false, false, false);
        /* The deepest file is the longest in UTF-16 units, not in UTF-8 bytes. */
        memstick_bring_in_at_length(base, "ms-wide-fit", 146u, false, true, true);
        memstick_bring_in_at_length(base, "ms-wide-over", 147u, false, true, false);
        /* The offer's own name boundary (#3862) needs a saves folder of NK_MAX_PATH - 109
           characters, far past this host's file-path limit: no saves folder that long can
           exist here, so the boundary cannot be reached and there is no leg to run. It is not
           a NOT_RUN. Here a receipt that does not fit the host is named by Bring In's own
           check (the ms-stage-over leg above), and the boundary itself is run by the hosts
           whose limit is NK_MAX_PATH. */
    } else {
        /* Every path here is held to NK_MAX_PATH, 511 characters. */
        memstick_bring_in_at_length(base, "ms-limit-fit", NK_MAX_PATH - 127u, true, false, true);
        memstick_bring_in_at_length(base, "ms-limit-over", NK_MAX_PATH - 126u, true, false,
                                    false);
        /* A STAGE unit's receipt, saves + 109, is the longest path that still fits. One
           character longer, the receipt cannot be named at all (#3862): the offer itself
           must report BRING_IN_PATH_TOO_LONG and write nothing. */
        memstick_bring_in_at_length(base, "ms-stage-fit", NK_MAX_PATH - 110u, false, false, true);
        memstick_bring_in_at_length(base, "ms-stage-over", NK_MAX_PATH - 109u, false, false,
                                    false);
        /* Further out, the intent (saves + 51) cannot be named either: the offer reports the
           same code, not a damaged journal. A KEEP unit's receipt is as long as a STAGE unit's,
           so the same holds for it. */
        memstick_bring_in_at_length(base, "ms-limit-far", NK_MAX_PATH - 90u, true, false, false);
        memstick_bring_in_at_length(base, "ms-intent-over", NK_MAX_PATH - 51u, false, false,
                                    false);
    }
}

/* #3929: Bring In checks every folder of a unit, at every depth, before it writes. The unit
   B-STAGE holds DATA.BIN, PARAM.SFO and a folder n with one short file, N.BIN, and a chain of
   folders below n. The deepest folder's path in the unit's scratch copy,
   <saves>/.nakagawa-migration/unit-<16>/n/.../<deepest>, is saves + 43 + the chain's length,
   longer than its published path, so it binds. It holds no file: on POSIX a file below a
   folder is held to the same limit and would cross first, and the test is that the folder
   check, not a file check, refuses it. The limit is 247 characters for a new folder on
   Windows without long paths and NK_MAX_PATH - 1, 511, elsewhere. At the limit the same
   Bring In completes and publishes the folder; one character past it, Bring In names
   BRING_IN_PATH_TOO_LONG and writes nothing. */
static void memstick_bring_in_nested_at_length(const char *base, const char *name,
                                               size_t deepest, bool fits) {
    const char sep = nk_platform_path_separator();
    char root[NK_MAX_PATH], path[NK_MAX_PATH], chain[NK_MAX_PATH], folder[NK_MAX_PATH];
    memstick_fixture_path(path, base, name);
    assert(nk_platform_mkdir_p(path));
    assert(nk_platform_real_path(path, root, sizeof(root)));
    size_t used = strlen(root) + 43u;
    /* The chain is n, then folders of at most 200 characters; it needs n and one more. */
    if (used + 3u > deepest) {
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP %s: the test folder is already %lu characters, so a %lu-character "
               "nested folder cannot be built below it (#3929). Rerun with a shorter TEMP or "
               "TMPDIR\n", name, (unsigned long)strlen(root), (unsigned long)deepest);
        return;
    }
    size_t length = 0u;
    chain[length++] = 'n';
    while (used + length < deepest) {
        size_t run = deepest - used - length - 1u;
        if (run > 200u) run = 200u;
        /* Leave the last folder at least one character. */
        if (deepest - used - length - 1u - run == 1u) --run;
        chain[length++] = sep;
        memset(chain + length, 'd', run);
        length += run;
    }
    chain[length] = '\0';
    assert(used + length == deepest);

    const char *slot = "TEST00003";
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickPlanUnit offer;
    assert(nk_memstick_layout_paths(root, &paths));
    memstick_bring_test_write(root, slot, "B-STAGE", "AOLD", "AM01");
    memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, "A-OTHER", "ANEW", "AM02");
    char unit[NK_MAX_PATH];
    memstick_fixture_path(unit, root, "TEST00003/PSP/SAVEDATA/B-STAGE");
    memstick_fixture_path(folder, unit, "n");
    assert(nk_platform_mkdir_p(folder));
    memstick_fixture_path(path, folder, "N.BIN");
    write_file_utf8(path, "NNNN");
    memstick_fixture_path(folder, unit, chain);
    assert(nk_platform_mkdir_p(folder));
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "B-STAGE") && offer.decision == NK_MEMSTICK_PLAN_STAGE);
    char published[NK_MAX_PATH];
    int written = snprintf(published, sizeof(published), "%s%cPSP%cSAVEDATA%cB-STAGE",
                           paths.stick, sep, sep, sep);
    assert(written > 0 && (size_t)written < sizeof(published));

    NkMemstickCollisionResult got = nk_memstick_savedata_bring_in(root, slot, &offer);
    if (got != (fits ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_PATH_TOO_LONG))
        fprintf(stderr, "Bring In with a %lu-character nested folder: %s, expected %s\n",
                (unsigned long)deepest, nk_memstick_bring_in_result_code(got),
                fits ? "BRING_IN_COPIED" : "BRING_IN_PATH_TOO_LONG");
    if (!fits) {
        assert(got == NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
        assert(!strcmp(nk_memstick_bring_in_result_code(got), "BRING_IN_PATH_TOO_LONG"));
        assert(nk_platform_path_missing(paths.kept_copies));
        memstick_fixture_path(path, paths.migration, "bring-in");
        assert(nk_platform_path_missing(path));
        assert(nk_platform_path_missing(published));
    } else {
        assert(got == NK_MEMSTICK_COLLISION_COPIED);
        memstick_fixture_path(folder, published, "n");
        memstick_fixture_path(path, folder, "N.BIN");
        assert_file_text(path, "NNNN");
        memstick_fixture_path(path, published, chain);
        assert(nk_platform_dir_exists(path));
        assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!offer.name[0]);
    }
    memstick_fixture_path(path, unit, "DATA.BIN");
    assert_file_text(path, "AOLD");
}

static void test_memstick_bring_in_checks_nested_folders(const char *base) {
    puts("[LAUNCH_TEST] Bring In checks a nested folder's own length before writing (#3929)");
    char probe[301];
    memset(probe, 'a', 300u);
    probe[300] = '\0';
    const size_t deepest = nk_platform_path_exceeds_limit(probe, true) ? 247u : NK_MAX_PATH - 1u;
    memstick_bring_in_nested_at_length(base, "ms-nested-fit", deepest, true);
    memstick_bring_in_nested_at_length(base, "ms-nested-over", deepest + 1u, false);
}

static void test_memstick_bring_in_supersedes_unpublished(const char *base) {
    puts("[LAUNCH_TEST] Bring In supersedes an unpublished version after the legacy source changes");
    char root[NK_MAX_PATH], journal[NK_MAX_PATH], receipt[NK_MAX_PATH], path[NK_MAX_PATH];
    char keep_root[NK_MAX_PATH], relative[NK_MAX_PATH];
    const char *slot = "TEST00002";
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickPlanUnit obsolete, offer;
    /* The retained generation adds a 64-character component. Keep the
       synthetic path within the test reader's Windows CRT limit. */
    memstick_fixture_path(root, base, "ms-retry");
    assert(nk_memstick_layout_paths(root, &paths));
    memstick_bring_test_write(root, slot, "A-OLDER", "OLD1", "META1");
    memstick_bring_test_write(root, slot, "Z-NEXT", "NEXT", "MNEXT");
    memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, "A-OLDER", "LIVE", "MLIVE");
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
    assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    write_file_utf8(paths.kept_copies, "occupied fixture path");

    assert(nk_memstick_savedata_bring_in_offer(root, slot, &obsolete) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(obsolete.name, "A-OLDER") && obsolete.decision == NK_MEMSTICK_PLAN_KEEP);
    size_t deepest;
    if (!memstick_bring_in_fits(&paths, slot, "A-OLDER", "PARAM.SFO", true, &deepest)) {
        memstick_bring_in_skip_leg("ms-retry", root, slot, &paths, &obsolete, deepest);
        return;
    }
    assert(nk_memstick_savedata_bring_in(root, slot, &obsolete) ==
           NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT);
    memstick_fixture_path(journal, paths.migration, "bring-in/test00002");
    memstick_fixture_path(path, journal, "intent.json");
    char *first = read_text_file(path);
    assert(first);
    BringInReceipts found = {0};
    assert(nk_platform_list_dir(journal, memstick_bring_test_receipt, &found) && !found.count);
    assert_file_text(paths.kept_copies, "occupied fixture path");

    assert(nk_remove_utf8(paths.kept_copies) == 0);
    memstick_bring_test_write(root, slot, "A-OLDER", "OLD2", "META2");
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, obsolete.name) && offer.decision == NK_MEMSTICK_PLAN_KEEP);
    assert(memcmp(offer.digest, obsolete.digest, sizeof(offer.digest)) != 0);
    assert_file_text(path, first);
    assert(nk_platform_path_missing(paths.kept_copies));
    assert(nk_memstick_savedata_bring_in(root, slot, &obsolete) ==
           NK_MEMSTICK_COLLISION_SOURCE_CHANGING);
    assert_file_text(path, first);
    assert(nk_memstick_savedata_bring_in(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    char *second = read_text_file(path);
    assert(second && strcmp(first, second) != 0);
    free(first);
    assert(nk_platform_list_dir(journal, memstick_bring_test_receipt, &found) && found.count == 1u);
    memstick_fixture_path(receipt, journal, found.first);
    assert_file_text(receipt, second);
    free(second);
    memstick_fixture_path(keep_root, paths.kept_copies, "TEST00002/Bring In");
    int length = snprintf(relative, sizeof(relative), "%.64s/PSP/SAVEDATA/A-OLDER/PARAM.SFO",
                          found.first);
    assert(length > 0 && (size_t)length < sizeof(relative));
    memstick_fixture_path(path, keep_root, relative);
    assert_file_text(path, "META2");
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/A-OLDER/DATA.BIN");
    assert_file_text(path, "LIVE");
    memstick_fixture_path(path, root, "TEST00002/PSP/SAVEDATA/A-OLDER/DATA.BIN");
    assert_file_text(path, "OLD2");
    assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "Z-NEXT") && offer.decision == NK_MEMSTICK_PLAN_STAGE);
}

/* #5946: Bring In stopped after the save was in place and before its receipt; then the old folder
   is deleted. The save already in place, on the stick or in Kept copies, is enough to finish. Other
   bytes there are refused as before, and a lock file that cannot be opened is no running game. */
static void test_memstick_bring_in_finishes_without_its_source(const char *base) {
    puts("[LAUNCH_TEST] Bring In finishes a save that is in place when its old folder is gone");
    const char *slot = "TEST00007";
    for (int keep = 0; keep < 2; ++keep) {
        char root[NK_MAX_PATH], journal[NK_MAX_PATH], receipt[NK_MAX_PATH], path[NK_MAX_PATH];
        char target[NK_MAX_PATH], relative[NK_MAX_PATH];
        NkMemstickPaths paths;
        NkMemstickLayout layout;
        NkMemstickPlanUnit offer, again;
        memstick_fixture_path(root, base, keep ? "ms-done-keep" : "ms-done");
        assert(nk_memstick_layout_paths(root, &paths));
        memstick_bring_test_write(root, slot, "A-SAVE", "OLD1", "META");
        memstick_bring_test_write(root, slot, "B-NEXT", "NEXT", "META");
        memstick_bring_test_write(root, NK_MEMSTICK_STICK_NAME, keep ? "A-SAVE" : "OTHER", "LIVE",
                                  "MLIV");
        assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "test"));
        assert(nk_memstick_layout_write(root, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
        nk_memstick_layout_free(&layout);
        assert(nk_memstick_savedata_bring_in_offer(root, slot, &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!strcmp(offer.name, "A-SAVE") &&
               offer.decision == (keep ? NK_MEMSTICK_PLAN_KEEP : NK_MEMSTICK_PLAN_STAGE));

        /* A folder in the lock file's place: the reason a start gives, and nothing is written. */
        assert(nk_platform_path_missing(paths.lock) && nk_platform_mkdir_p(paths.lock));
        assert(!strcmp(nk_memstick_bring_in_result_code(
                           nk_memstick_savedata_bring_in(root, slot, &offer)),
                       "SAVES_LAYOUT_IO"));
        assert(nk_platform_path_missing(paths.migration));
        assert(nk_platform_remove_tree(paths.lock, NULL));
#if !defined(_WIN32) && !defined(_WIN64)
        /* A link there is not followed: the same reason, and its target stays as it is. */
        memstick_fixture_path(path, root, "linked-lock");
        write_file_utf8(path, "another file");
        assert(symlink(path, paths.lock) == 0);
        assert(!strcmp(nk_memstick_bring_in_result_code(
                           nk_memstick_savedata_bring_in(root, slot, &offer)),
                       "SAVES_LAYOUT_IO"));
        assert(nk_platform_path_missing(paths.migration));
        assert_file_text(path, "another file");
        assert(unlink(paths.lock) == 0);
        /* A named pipe can be opened and locked, but is no lock file either. */
        assert(mkfifo(paths.lock, 0600) == 0);
        assert(!strcmp(nk_memstick_bring_in_result_code(
                           nk_memstick_savedata_bring_in(root, slot, &offer)),
                       "SAVES_LAYOUT_IO"));
        assert(nk_platform_path_missing(paths.migration));
        assert(unlink(paths.lock) == 0);
#else
        puts("[LAUNCH_TEST] NOT_RUN: a link or a pipe in the lock file's place needs a POSIX host");
#endif

        size_t deepest;
        if (!memstick_bring_in_fits(&paths, slot, "A-SAVE", "PARAM.SFO", keep != 0, &deepest)) {
            memstick_bring_in_skip_leg("ms-done", root, slot, &paths, &offer, deepest);
            continue;
        }
        assert(nk_memstick_savedata_bring_in(root, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
        BringInReceipts found = {0};
        memstick_fixture_path(journal, paths.migration, "bring-in/test00007");
        assert(nk_platform_list_dir(journal, memstick_bring_test_receipt, &found) &&
               found.count == 1u);
        memstick_fixture_path(receipt, journal, found.first);
        char *completed = read_text_file(receipt);
        assert(completed && nk_remove_utf8(receipt) == 0);
        memstick_fixture_path(path, root, "TEST00007/PSP/SAVEDATA/A-SAVE");
        assert(nk_platform_remove_tree(path, NULL));
        if (keep) {
            int length = snprintf(relative, sizeof(relative),
                                  "TEST00007/Bring In/%.64s/PSP/SAVEDATA/A-SAVE/DATA.BIN",
                                  found.first);
            assert(length > 0 && (size_t)length < sizeof(relative));
            memstick_fixture_path(target, paths.kept_copies, relative);
        } else {
            memstick_fixture_path(target, paths.stick, "PSP/SAVEDATA/A-SAVE/DATA.BIN");
        }
        assert_file_text(target, "OLD1");

        /* Not the recorded bytes: refused, with no receipt and the file as it is. */
        write_file_utf8(target, "ELSE");
        assert(nk_memstick_savedata_bring_in(root, slot, &offer) != NK_MEMSTICK_COLLISION_COPIED);
        assert(nk_platform_path_missing(receipt));
        assert_file_text(target, "ELSE");
        write_file_utf8(target, "OLD1");

        assert(nk_memstick_savedata_bring_in_offer(root, slot, &again) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!strcmp(again.name, "A-SAVE") && again.decision == offer.decision);
        assert(nk_memstick_savedata_bring_in(root, slot, &again) == NK_MEMSTICK_COLLISION_COPIED);
        assert_file_text(receipt, completed);
        free(completed);
        assert_file_text(target, "OLD1");
        /* The game's next save is no longer held up. */
        assert(nk_memstick_savedata_bring_in_offer(root, slot, &again) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!strcmp(again.name, "B-NEXT"));
        assert(nk_memstick_savedata_bring_in(root, slot, &again) == NK_MEMSTICK_COLLISION_COPIED);
    }
}

/* Bring In (#3097) reads the frozen plan of the first move. A whole-stick plan orders its rows
   by parent before name, so the loose file here sorts after the save it follows by name. */
static void test_memstick_bring_in_after_full_move(const char *base) {
    puts("[LAUNCH_TEST] Bring In after a whole-stick move offers only what the move did not take");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], file[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-bring-in-full");
    memstick_fixture_path(path, saves, "TEST02001/PSP/SAVEDATA/ALPHA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    write_file_utf8(file, "moved save");
    memstick_fixture_path(file, saves, "TEST02001/ZETA.BIN");
    write_file_utf8(file, "loose file");

    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.complete_legacy_scope && plan.includes_stock_discovery && plan.unit_count == 2u);
    assert(!strcmp(plan.units[0].name, "ZETA.BIN") && !plan.units[0].parent[0] &&
           plan.units[0].kind == NK_MEMSTICK_UNIT_FILE);
    assert(!strcmp(plan.units[1].name, "ALPHA00001") &&
           !strcmp(plan.units[1].parent, "PSP/SAVEDATA") &&
           plan.units[1].kind == NK_MEMSTICK_UNIT_TREE);

    /* The record names the player that wrote it. A first move without that name is
       refused before anything is written. */
    assert(nk_memstick_prepare_shared(saves, &plan, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "SAVES_LAYOUT_INVALID"));
    assert(nk_platform_path_missing(paths.record) && nk_platform_path_missing(paths.migration) &&
           nk_platform_path_missing(paths.staging) && nk_platform_path_missing(paths.stick));
    assert(nk_memstick_prepare_shared(saves, &plan, "test-player 1.2.3", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    NkMemstickLayout layout;
    assert(nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(layout.state == NK_MEMSTICK_STATE_READY &&
           !strcmp(layout.written_by, "test-player 1.2.3"));
    nk_memstick_layout_free(&layout);

    NkMemstickPlanUnit offer;
    assert(nk_memstick_savedata_bring_in_offer(saves, "TEST02001", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(!offer.name[0]);

    /* A save the older player writes afterwards is the only offer, and it is brought in. */
    memstick_fixture_path(path, saves, "TEST02001/PSP/SAVEDATA/BETA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    write_file_utf8(file, "later save");
    /* The receipt is this STAGE leg's deepest path. The offer must name it even before
       Bring In checks whether the host can publish it (#4227). */
    size_t deepest;
    const bool fits = memstick_bring_in_fits(&paths, "TEST02001", "BETA00001", "DATA.BIN",
                                            false, &deepest);
    const NkMemstickCollisionResult offered =
        nk_memstick_savedata_bring_in_offer(saves, "TEST02001", &offer);
    if (deepest >= NK_MAX_PATH) {
        assert(offered == NK_MEMSTICK_COLLISION_PATH_TOO_LONG);
        assert(!strcmp(nk_memstick_bring_in_result_code(offered), "BRING_IN_PATH_TOO_LONG"));
        assert_file_text(file, "later save");
        memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/BETA00001");
        assert(nk_platform_path_missing(path));
        memstick_fixture_path(path, paths.migration, "bring-in/test02001");
        assert(nk_platform_path_missing(path));
        ++s_path_limit_legs_not_run;
        printf("[LAUNCH_TEST] SKIP memstick-bring-in-full: the offer returned BRING_IN_PATH_TOO_LONG "
               "for a %lu-character receipt (#4227). Rerun with a shorter TEMP or TMPDIR\n",
               (unsigned long)deepest);
        return;
    }
    assert(offered == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "BETA00001") && offer.decision == NK_MEMSTICK_PLAN_STAGE &&
           offer.kind == NK_MEMSTICK_UNIT_TREE && !strcmp(offer.parent, "PSP/SAVEDATA"));
    if (!fits) {
        memstick_bring_in_skip_leg("memstick-bring-in-full", saves, "TEST02001", &paths, &offer,
                                   deepest);
        return;
    }
    assert(nk_memstick_savedata_bring_in(saves, "TEST02001", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    memstick_fixture_path(file, paths.stick, "PSP/SAVEDATA/BETA00001/DATA.BIN");
    assert_file_text(file, "later save");
    memstick_fixture_path(file, paths.stick, "PSP/SAVEDATA/ALPHA00001/DATA.BIN");
    assert_file_text(file, "moved save");
    memstick_fixture_path(file, paths.stick, "ZETA.BIN");
    assert_file_text(file, "loose file");
    memstick_fixture_path(file, saves, "TEST02001/PSP/SAVEDATA/ALPHA00001/DATA.BIN");
    assert_file_text(file, "moved save");
    memstick_fixture_path(file, saves, "TEST02001/ZETA.BIN");
    assert_file_text(file, "loose file");
    assert(nk_memstick_savedata_bring_in_offer(saves, "TEST02001", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(!offer.name[0]);
}

/* The source's status in the layout record, which must hold it. */
static NkMemstickSourceStatus memstick_changed_status(const char *saves, const char *slot,
                                                      char record[NK_MAX_PATH]) {
    NkMemstickLayout layout;
    assert(nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    const NkMemstickSource *source = nk_memstick_layout_find_source(&layout, slot);
    assert(source && source->record[0] && strlen(source->record) < NK_MAX_PATH);
    if (record) memcpy(record, source->record, strlen(source->record) + 1u);
    NkMemstickSourceStatus status = source->status;
    nk_memstick_layout_free(&layout);
    return status;
}

/* What nk_memstick_find_changed_after_move finds now: COPIED with at most one folder, whose
   entry goes to *entry. Returns how many it found and sets *current. */
static size_t memstick_changed_find(const char *saves, NkMemstickChangedSource *entry,
                                    bool *current) {
    NkMemstickChangedSource *found = NULL;
    size_t count = 99u;
    assert(nk_memstick_find_changed_after_move(saves, &found, &count, current) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(count <= 1u && (count == 0u) == (found == NULL));
    memset(entry, 0, sizeof(*entry));
    if (count) *entry = found[0];
    free(found);
    return count;
}

static void memstick_changed_mark(const char *saves, const NkMemstickPaths *paths) {
    NkMemstickChangedSource *found = NULL;
    size_t count = 0u;
    char error[256];
    NkFileLock lock;
    assert(nk_memstick_find_changed_after_move(saves, &found, &count, NULL) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(nk_platform_file_lock_acquire(&lock, paths->lock, 0u));
    assert(nk_memstick_mark_changed_after_move(saves, found, count, error, sizeof(error)) ==
           NK_MEMSTICK_LAYOUT_OK);
    nk_platform_file_lock_release(&lock);
    free(found);
}

/* #5572: the move stopped between the stick's rename and its record, and an older Nakagawa saved
   before the next start. That start finishes the move, the stick keeps the moved save, and the
   later one is found for Bring In. A stick that differs from the plan is still refused. */
static void memstick_stopped_promotion(const char *base, const char *folder, bool also_new_folder) {
    const uint32_t saved = 1764000000u, promoted = 1765000000u, later = 1765800000u;
    const char *slot = "TEST02151";
    char saves[NK_MAX_PATH], old_file[NK_MAX_PATH], path[NK_MAX_PATH], error[512];
    char occupied[NK_MAX_PATH], marker[NK_MAX_PATH], stick_file[NK_MAX_PATH], aside[NK_MAX_PATH];
    memstick_fixture_path(saves, base, folder);
    memstick_fixture_path(path, saves, "TEST02151/PSP/SAVEDATA/ALPHA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(old_file, path, "DATA.BIN");
    memstick_write_aged_file(old_file, "moved save", saved);
    memstick_fixture_path(path, saves, "TEST02152/PSP/SAVEDATA/BETA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(aside, path, "DATA.BIN");
    memstick_write_aged_file(aside, "second game", saved);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    memstick_fixture_path(occupied, paths.migration, "TEST02151.json");
    memstick_fixture_path(marker, paths.migration, "psp-savedata/promotion.json");
    memstick_fixture_path(stick_file, paths.stick, "PSP/SAVEDATA/ALPHA00001/DATA.BIN");
    memstick_fixture_path(aside, saves, "fixture-prior-record");

    NkFileLock lock;
    NkMemstickSavePlan plan;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_platform_mkdir_p(paths.migration));
    write_file_utf8(occupied, "in the record's place");
    assert(nk_memstick_prepare_shared(saves, &plan, "test-player 1.2.3", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "MIGRATION_SOURCE_RECORD_IO") && nk_platform_dir_exists(paths.stick));
    nk_memstick_save_plan_free(&plan);
    assert(nk_rename_noreplace_utf8(occupied, aside) == 0);

    char *marker_text = read_text_file(marker);
    assert(marker_text);
    memstick_write_aged_file(marker, marker_text, promoted);
    free(marker_text);
    memstick_write_aged_file(old_file, "older player's progress", later);

    write_file_utf8(stick_file, "not what was moved");
    assert(nk_memstick_open_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "MIGRATION_DESTINATION_CONFLICT"));
    write_file_utf8(stick_file, "moved save");
    if (also_new_folder) {
        /* A game the older player saved for the first time since: Bring In offers it later. */
        memstick_fixture_path(path, saves, "TEST02150/PSP/SAVEDATA/GAMMA00001");
        assert(nk_platform_mkdir_p(path));
        memstick_fixture_path(aside, path, "DATA.BIN");
        memstick_write_aged_file(aside, "first save of another game", later);
    }
    /* That new folder does not hide one that can't be read: a file where a folder was. */
    memstick_fixture_path(path, saves, "TEST02152");
    memstick_fixture_path(aside, saves, "fixture-second-folder");
    assert(nk_rename_noreplace_utf8(path, aside) == 0);
    write_file_utf8(path, "not a folder");
    assert(nk_memstick_open_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "MIGRATION_SOURCE_UNREADABLE"));
    assert(nk_remove_utf8(path) == 0 && nk_rename_noreplace_utf8(aside, path) == 0);
    if (nk_memstick_open_shared(saves, NULL, NULL, error, sizeof(error)) != NK_MEMSTICK_SHARED_READY) {
        fprintf(stderr, "stopped promotion: %s\n", error);
        assert(false);
    }
    nk_platform_file_lock_release(&lock);
    assert_file_text(stick_file, "moved save");
    assert_file_text(old_file, "older player's progress");

    /* Both later saves are found, the one in a folder that is new since included (#5946). */
    NkMemstickChangedSource *found = NULL;
    size_t found_count = 0u;
    bool current = true;
    assert(nk_memstick_find_changed_after_move(saves, &found, &found_count, &current) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(found_count == (also_new_folder ? 2u : 1u) && !current);
    assert(!strcmp(found[0].slot, slot) && !strcmp(found[0].name, "ALPHA00001") &&
           found[0].saved_at == (int64_t)later && found[0].count == 1u);
    if (also_new_folder)
        assert(!strcmp(found[1].slot, "TEST02150") && !strcmp(found[1].name, "GAMMA00001") &&
               found[1].saved_at == (int64_t)later && found[1].count == 1u);
    free(found);
    /* Bring In offers each later save, one in a folder that is new since included. */
    NkMemstickPlanUnit offer;
    assert(nk_memstick_savedata_bring_in_offer(saves, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "ALPHA00001"));
    if (!also_new_folder) return;
    assert(nk_memstick_savedata_bring_in_offer(saves, "TEST02150", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "GAMMA00001"));
}

static void test_memstick_stopped_promotion_with_a_later_save(const char *base) {
    puts("[LAUNCH_TEST] A move stopped after the rename finishes, with a later save in the old folder");
    /* Alone, as in #5572: only the bytes of a save it moved differ, no folder is new. */
    memstick_stopped_promotion(base, "memstick-stopped-promotion-changed", false);
    memstick_stopped_promotion(base, "memstick-stopped-promotion", true);
}

/* #4585: an older Nakagawa (v0.0.4) still saves into the game's old folder after the move. The
   finding names that folder, its latest such save and when it was written, by the bytes the
   move copied and the time of the move's record; the status "changed-after-move" is written
   from it and goes back to "moved" once Bring In took the save. No save moves. */
static void test_memstick_changed_after_move(const char *base) {
    puts("[LAUNCH_TEST] A save an older Nakagawa wrote after the move is found and recorded");
    const uint32_t moved = 1765000000u;   /* 2025-12-06 05:46:40 UTC */
    const uint32_t before = 1764000000u;  /* earlier than the move */
    const uint32_t later = 1765800000u;   /* 2025-12-15 12:00:00 UTC */
    const uint32_t latest = 1765900000u;
    const char *slot = "TEST02101";
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], file[NK_MAX_PATH], error[512];
    char record_name[NK_MAX_PATH], record[NK_MAX_PATH];
    memstick_fixture_path(saves, base, "memstick-changed-after-move");
    memstick_fixture_path(path, saves, "TEST02101/PSP/SAVEDATA/ALPHA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    memstick_write_aged_file(file, "moved save", before);

    NkMemstickPaths paths;
    NkMemstickChangedSource entry;
    bool current = false;
    assert(nk_memstick_layout_paths(saves, &paths));
    /* No stick yet: nothing to find, and nothing is made. */
    NkMemstickChangedSource *none = NULL;
    size_t none_count = 7u;
    assert(nk_memstick_find_changed_after_move(saves, &none, &none_count, NULL) ==
           NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED);
    assert(!none && !none_count && nk_platform_path_missing(paths.record));

    NkFileLock lock;
    NkMemstickSavePlan plan;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_prepare_shared(saves, &plan, "test-player 1.2.3", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    assert(memstick_changed_status(saves, slot, record_name) == NK_MEMSTICK_SOURCE_MOVED);
    /* The move's own record of this folder, written once at the promotion: its time is the
       time of the move. */
    assert(!strncmp(record_name, NK_MEMSTICK_MIGRATION_NAME "/", sizeof(NK_MEMSTICK_MIGRATION_NAME)));
    memstick_fixture_path(record, paths.migration, record_name + sizeof(NK_MEMSTICK_MIGRATION_NAME));
    char *record_text = read_text_file(record);
    assert(record_text);
    memstick_write_aged_file(record, record_text, moved);
    free(record_text);
    assert(memstick_changed_find(saves, &entry, &current) == 0u && current);

    /* The moved save with a later time and the same bytes was not saved again. */
    memstick_write_aged_file(file, "moved save", later);
    assert(memstick_changed_find(saves, &entry, &current) == 0u && current);
    /* Other bytes with a time before the move are no later save (Bring In still offers them). */
    memstick_fixture_path(path, saves, "TEST02101/PSP/SAVEDATA/GAMMA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    memstick_write_aged_file(file, "restored copy", before);
    assert(memstick_changed_find(saves, &entry, &current) == 0u && current);
    char *layout_before = read_text_file(paths.record);
    assert(layout_before);
    memstick_changed_mark(saves, &paths);
    assert_file_text(paths.record, layout_before);
    free(layout_before);

    /* The older Nakagawa saves twice after the move, into its own save and a new one. */
    memstick_fixture_path(file, saves, "TEST02101/PSP/SAVEDATA/ALPHA00001/DATA.BIN");
    memstick_write_aged_file(file, "older player's progress", later);
    memstick_fixture_path(path, saves, "TEST02101/PSP/SAVEDATA/BETA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    memstick_write_aged_file(file, "older player's new save", latest);
    assert(memstick_changed_find(saves, &entry, &current) == 1u && !current);
    assert(!strcmp(entry.slot, slot) && !strcmp(entry.name, "BETA00001") &&
           entry.saved_at == (int64_t)latest && entry.count == 2u);
    memstick_changed_mark(saves, &paths);
    char kept_record[NK_MAX_PATH];
    assert(memstick_changed_status(saves, slot, kept_record) ==
           NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE);
    assert(!strcmp(kept_record, record_name));
    assert(memstick_changed_find(saves, &entry, &current) == 1u && current);
    char *layout_marked = read_text_file(paths.record);
    assert(layout_marked && strstr(layout_marked, "\"changed-after-move\""));
    memstick_changed_mark(saves, &paths);
    assert_file_text(paths.record, layout_marked);
    free(layout_marked);
    /* Neither the mark nor the finding moved or changed a save. */
    assert_file_text(file, "older player's new save");
    memstick_fixture_path(file, paths.stick, "PSP/SAVEDATA/ALPHA00001/DATA.BIN");
    assert_file_text(file, "moved save");
    memstick_fixture_path(file, paths.stick, "PSP/SAVEDATA/BETA00001");
    assert(nk_platform_path_missing(file));

    /* A count with no list is refused before anything is read. */
    assert(nk_memstick_mark_changed_after_move(saves, NULL, 1u, error, sizeof(error)) ==
           NK_MEMSTICK_LAYOUT_INVALID);

    /* Bring In takes both; then nothing is left, and the status goes back to "moved". */
    NkMemstickPlanUnit offer;
    for (int taken = 0; taken < 2; ++taken) {
        assert(nk_memstick_savedata_bring_in_offer(saves, slot, &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        size_t deepest;
        if (!memstick_bring_in_fits(&paths, slot, offer.name, "DATA.BIN",
                                    offer.decision == NK_MEMSTICK_PLAN_KEEP, &deepest)) {
            memstick_bring_in_skip_leg("memstick-changed-after-move", saves, slot, &paths, &offer,
                                       deepest);
            return;
        }
        int64_t offered_at = 0, stick_at = 0;
        assert(nk_memstick_bring_in_times(saves, &offer, &offered_at, &stick_at) ==
               NK_MEMSTICK_COLLISION_COPIED);
        if (!strcmp(offer.name, "ALPHA00001")) {
            /* The older player's copy is the later one; the stick's is the moved one. */
            assert(offer.decision == NK_MEMSTICK_PLAN_KEEP && offered_at == (int64_t)later &&
                   stick_at > 0 && stick_at != (int64_t)later);
        } else {
            assert(!strcmp(offer.name, "BETA00001") && offer.decision == NK_MEMSTICK_PLAN_STAGE &&
                   offered_at == (int64_t)latest && stick_at == 0);
        }
        assert(nk_memstick_savedata_bring_in(saves, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    }
    /* GAMMA, the copy with the earlier time, is still offered, and still no later save. */
    assert(nk_memstick_savedata_bring_in_offer(saves, slot, &offer) == NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "GAMMA00001"));
    assert(memstick_changed_find(saves, &entry, &current) == 0u && !current);
    memstick_changed_mark(saves, &paths);
    assert(memstick_changed_status(saves, slot, kept_record) == NK_MEMSTICK_SOURCE_MOVED);
    assert(!strcmp(kept_record, record_name));
    assert(memstick_changed_find(saves, &entry, &current) == 0u && current);
}

/* #5946: a game first played in an older Nakagawa after the move. Its old folder is in no plan and
   not in the layout record, and is found all the same: beside a moved folder, and on a stick whose
   move had no folder to copy. */
static void test_memstick_changed_new_folder(const char *base) {
    puts("[LAUNCH_TEST] An old folder made after the move is found like one that was moved");
    const uint32_t moved = 1765000000u, before = 1764000000u, later = 1765800000u;
    for (int with_old = 0; with_old < 2; ++with_old) {
        char saves[NK_MAX_PATH], path[NK_MAX_PATH], file[NK_MAX_PATH], error[512];
        memstick_fixture_path(saves, base, with_old ? "ms-new-folder" : "ms-new-only");
        assert(nk_platform_mkdir_p(saves));
        if (with_old) memstick_bring_test_write(saves, "TEST02201", "OLD00001", "moved", "PSF");
        NkMemstickPaths paths;
        NkFileLock lock;
        NkMemstickSavePlan plan;
        assert(nk_memstick_layout_paths(saves, &paths));
        assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
        assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
        assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
               NK_MEMSTICK_SHARED_READY);
        nk_memstick_save_plan_free(&plan);
        nk_platform_file_lock_release(&lock);
        /* The move's time for a folder it never saw. */
        memstick_fixture_path(path, paths.migration, "psp-savedata/promotion.json");
        char *marker = read_text_file(path);
        assert(marker);
        memstick_write_aged_file(path, marker, moved);
        free(marker);
        char *layout_before = read_text_file(paths.record);
        assert(layout_before);

        NkMemstickChangedSource entry;
        bool current = false;
        assert(memstick_changed_find(saves, &entry, &current) == 0u && current);
        /* No old folder of a game: another name, and a file with a game's name. */
        memstick_bring_test_write(saves, "My backup", "NEW00001", "a copy", "PSF");
        memstick_fixture_path(file, saves, "TEST02203");
        write_file_utf8(file, "not a folder");
        /* A save from before the move was not made after it (Bring In still offers it). */
        memstick_fixture_path(path, saves, "TEST02202/PSP/SAVEDATA/COPIED01");
        assert(nk_platform_mkdir_p(path));
        memstick_fixture_path(file, path, "DATA.BIN");
        memstick_write_aged_file(file, "restored copy", before);
        assert(memstick_changed_find(saves, &entry, &current) == 0u && current);

        memstick_fixture_path(path, saves, "TEST02202/PSP/SAVEDATA/ANEW0001");
        assert(nk_platform_mkdir_p(path));
        memstick_fixture_path(file, path, "DATA.BIN");
        memstick_write_aged_file(file, "new game's save", later);
        assert(memstick_changed_find(saves, &entry, &current) == 1u && current);
        assert(!strcmp(entry.slot, "TEST02202") && !strcmp(entry.name, "ANEW0001") &&
               entry.saved_at == (int64_t)later && entry.count == 1u);
        /* The record lists only what the move saw, so there is nothing to mark. */
        memstick_changed_mark(saves, &paths);
        assert_file_text(paths.record, layout_before);
        free(layout_before);
        assert_file_text(file, "new game's save");

        NkMemstickPlanUnit offer;
        assert(nk_memstick_savedata_bring_in_offer(saves, "TEST02202", &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!strcmp(offer.name, "ANEW0001") && offer.decision == NK_MEMSTICK_PLAN_STAGE);
        size_t deepest;
        if (!memstick_bring_in_fits(&paths, "TEST02202", offer.name, "DATA.BIN", false, &deepest)) {
            memstick_bring_in_skip_leg("ms-new-folder", saves, "TEST02202", &paths, &offer, deepest);
            continue;
        }
        assert(nk_memstick_savedata_bring_in(saves, "TEST02202", &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(memstick_changed_find(saves, &entry, &current) == 0u && current);
    }
}

/* An old folder made after the move that cannot be read is named and passed over: the later saves
   of a moved folder and of another new one beside it are still found (#5946). */
static void test_memstick_changed_unreadable_new_folder(const char *base) {
    puts("[LAUNCH_TEST] An unreadable old folder made after the move hides no other game's save");
    const uint32_t moved = 1765000000u, later = 1765800000u;
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], file[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "ms-new-unreadable");
    assert(nk_platform_mkdir_p(saves));
    memstick_bring_test_write(saves, "TEST02301", "OLD00001", "moved", "PSF");
    NkMemstickPaths paths;
    NkFileLock lock;
    NkMemstickSavePlan plan;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    memstick_fixture_path(path, paths.migration, "psp-savedata/promotion.json");
    char *marker = read_text_file(path);
    assert(marker);
    memstick_write_aged_file(path, marker, moved);
    free(marker);

    static const char *const saved[] = {"TEST02301", "TEST02309"};
    for (size_t i = 0u; i < 2u; ++i) {
        char relative[96];
        snprintf(relative, sizeof(relative), "%s/PSP/SAVEDATA/LATER001", saved[i]);
        memstick_fixture_path(path, saves, relative);
        assert(nk_platform_mkdir_p(path));
        memstick_fixture_path(file, path, "DATA.BIN");
        memstick_write_aged_file(file, "later save", later);
    }
    /* A file where the game's PSP folder belongs. */
    memstick_fixture_path(path, saves, "TEST02302");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "PSP");
    write_file_utf8(file, "not a folder");
    /* A file where this folder's Bring In journal belongs: not the save folder, but no less
       unreadable. */
    memstick_bring_test_write(saves, "TEST02303", "LATER001", "later save", "PSF");
    memstick_fixture_path(path, paths.migration, "bring-in");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "test02303");
    write_file_utf8(file, "not a folder");
#if !defined(_WIN32) && !defined(_WIN64)
    /* A link among the saves. */
    memstick_fixture_path(path, saves, "TEST02304/PSP/SAVEDATA");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "LINKED01");
    assert(symlink(saves, file) == 0);
#endif

    NkMemstickChangedSource *found = NULL;
    size_t count = 0u;
    bool current = true;
    assert(nk_memstick_find_changed_after_move(saves, &found, &count, &current) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(count == 2u && !current);
    for (size_t i = 0u; i < count; ++i)
        assert(!strcmp(found[i].slot, saved[i]) && !strcmp(found[i].name, "LATER001") &&
               found[i].saved_at == (int64_t)later && found[i].count == 1u);
    free(found);

    /* A moved folder was readable once, so one that is not still stops the look by name. */
    memstick_fixture_path(path, saves, "TEST02301");
    assert(nk_platform_remove_tree(path, NULL) && nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "PSP");
    write_file_utf8(file, "not a folder");
    assert(nk_memstick_find_changed_after_move(saves, &found, &count, NULL) ==
           NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE);
    assert(!found && count == 0u);
}

/* A claims record's text with `count` generated entries in one list (#2744). */
static char *claims_fixture_text(const char *game_names, const char *paths) {
    size_t length = strlen(game_names) + strlen(paths) + 128u;
    char *text = malloc(length);
    assert(text);
    snprintf(text, length, "{\"schema_version\": 1, \"disc_id\": \"ULUS90001\", "
             "\"game_names\": [%s], \"paths\": [%s]}", game_names, paths);
    return text;
}

static char *claims_fixture_list(size_t count, const char *format) {
    size_t capacity = count * 32u + 1u, used = 0u;
    char *list = malloc(capacity);
    assert(list);
    list[0] = '\0';
    for (size_t i = 0; i < count; ++i) {
        /* Each piece must fit whole: a cut list is not the fixture the test names. */
        int n = snprintf(list + used, capacity - used, i ? ",\"" : "\"");
        if (n < 0 || (size_t)n >= capacity - used) abort();
        used += (size_t)n;
        n = snprintf(list + used, capacity - used, format, (unsigned)i);
        if (n < 0 || (size_t)n >= capacity - used) abort();
        used += (size_t)n;
        n = snprintf(list + used, capacity - used, "\"");
        if (n < 0 || (size_t)n >= capacity - used) abort();
        used += (size_t)n;
    }
    return list;
}

static NkMemstickClaimsResult claims_fixture_parse(const char *text) {
    NkMemstickClaims claims;
    char err[256];
    NkMemstickClaimsResult result = nk_memstick_claims_parse(text, strlen(text), &claims, err,
                                                             sizeof(err));
    if (result == NK_MEMSTICK_CLAIMS_OK) nk_memstick_claims_free(&claims);
    else assert(claims.game_name_count == 0u && claims.path_count == 0u && !claims.disc_id[0]);
    return result;
}

static NkMemstickClaimsResult claims_fixture_lists(const char *game_names, const char *paths) {
    char *text = claims_fixture_text(game_names, paths);
    NkMemstickClaimsResult result = claims_fixture_parse(text);
    free(text);
    return result;
}

/* The claims record's reader against hostile text, and its writer's refusal to replace a
   record it cannot read (#2744). */
/* #2744 "Start without these saves": an old folder the user left out stays out of the first
   move while it is unchanged, comes back into the plan when it changes, is never touched, and
   Bring In offers its saves once the stick is READY. Failing before: nothing could record the
   choice, so one unreadable folder refused every plan; and the stock planner and a frozen
   plan's rescans would disagree about a left-out folder. */
static void test_memstick_leave_out_by_choice(const char *base) {
    puts("[LAUNCH_TEST] Start without these saves: left-by-choice folders and Bring In");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], file[NK_MAX_PATH], left[NK_MAX_PATH];
    char error[512];
    memstick_fixture_path(saves, base, "memstick-leave-out");
    memstick_fixture_path(path, saves, "TEST02101/PSP/SAVEDATA/ALPHA00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    write_file_utf8(file, "moved save");
    /* A plain file where an old stick folder would be: the plan cannot read it as one. */
    memstick_fixture_path(left, saves, "TEST09999");
    write_file_utf8(left, "not a folder");

    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    bool named = false;
    for (size_t i = 0; i < plan.source_count; ++i) {
        if (!strcmp(plan.sources[i].slot, "TEST09999"))
            named = plan.sources[i].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE;
    }
    assert(named);
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "SAVES_NOT_MOVED: MIGRATION_SOURCE_UNREADABLE"));
    nk_memstick_save_plan_free(&plan);

    /* The choice is recorded with the folder's fingerprint; the folder is not touched. */
    const char *const slots[] = {"TEST09999"};
    assert(nk_memstick_leave_out_sources(saves, slots, 1u, "MIGRATION_SOURCE_UNREADABLE", "test",
                                         error, sizeof(error)) == NK_MEMSTICK_LAYOUT_OK);
    NkMemstickLayout layout;
    assert(nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    const NkMemstickSource *source = nk_memstick_layout_find_source(&layout, "TEST09999");
    assert(layout.state == NK_MEMSTICK_STATE_MOVING && source &&
           source->status == NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE &&
           !strcmp(source->record, ".nakagawa-migration/left-by-choice/TEST09999.json") &&
           !strcmp(source->reason, "MIGRATION_SOURCE_UNREADABLE"));
    nk_memstick_layout_free(&layout);
    assert_file_text(left, "not a folder");

    /* Unchanged, it is left out of the next plan: no question again. */
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    for (size_t i = 0; i < plan.source_count; ++i)
        assert(strcmp(plan.sources[i].slot, "TEST09999") != 0);
    nk_memstick_save_plan_free(&plan);

    /* Changed, it is planned again, and refused again while it still cannot be read. */
    write_file_utf8(left, "not a folder, and longer now");
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    named = false;
    for (size_t i = 0; i < plan.source_count; ++i) {
        if (!strcmp(plan.sources[i].slot, "TEST09999"))
            named = plan.sources[i].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE;
    }
    assert(named);
    nk_memstick_save_plan_free(&plan);
    assert(nk_memstick_leave_out_sources(saves, slots, 1u, "MIGRATION_SOURCE_UNREADABLE", "test",
                                         error, sizeof(error)) == NK_MEMSTICK_LAYOUT_OK);

    /* The move runs without it, in steps, and the stick is READY with the choice kept. */
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_open_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_MOVING);
    nk_memstick_save_plan_free(&plan);
    size_t done = 9u, total = 9u;
    assert(nk_memstick_savedata_move_progress(saves, &done, &total) ==
           NK_MEMSTICK_COLLISION_COPIED && done == 0u && total == 1u);
    /* A frozen plan's choice cannot change. */
    assert(nk_memstick_leave_out_sources(saves, slots, 1u, "MIGRATION_SOURCE_UNREADABLE", "test",
                                         error, sizeof(error)) == NK_MEMSTICK_LAYOUT_INVALID);
    /* Its rescans still leave the folder out, even after it changes again. */
    write_file_utf8(left, "changed while the move runs");
    bool complete = false;
    assert(nk_memstick_savedata_move_resume(saves, 1u, &complete) == NK_MEMSTICK_COLLISION_COPIED &&
           complete);
    assert(nk_memstick_savedata_move_progress(saves, &done, &total) ==
           NK_MEMSTICK_COLLISION_COPIED && done == 1u && total == 1u);
    assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_platform_file_lock_release(&lock);
    assert(nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    source = nk_memstick_layout_find_source(&layout, "TEST09999");
    assert(layout.state == NK_MEMSTICK_STATE_READY && source &&
           source->status == NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE);
    assert(nk_memstick_layout_find_source(&layout, "TEST02101")->status ==
           NK_MEMSTICK_SOURCE_MOVED);
    nk_memstick_layout_free(&layout);
    assert_file_text(left, "changed while the move runs");

    /* Reversible: once the folder holds a save that can be read, Bring In offers it. */
    assert(nk_remove_utf8(left) == 0);
    memstick_fixture_path(path, left, "PSP/SAVEDATA/LEFT00001");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    write_file_utf8(file, "left out, then brought in");
    NkMemstickPlanUnit offer;
    assert(nk_memstick_savedata_bring_in_offer(saves, "TEST09999", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "LEFT00001") && offer.decision == NK_MEMSTICK_PLAN_STAGE);
    assert(nk_memstick_savedata_bring_in(saves, "TEST09999", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/LEFT00001/DATA.BIN");
    assert_file_text(path, "left out, then brought in");
    assert_file_text(file, "left out, then brought in");
}

static void test_memstick_claims_record(const char *base) {
    puts("[LAUNCH_TEST] The saves claims record refuses hostile text and keeps what it cannot read");
    /* A valid record round-trips; members a version-1 reader does not know are skipped. */
    NkMemstickClaims claims;
    bool added = false;
    assert(nk_memstick_claims_init(&claims, "ULUS90001"));
    assert(nk_memstick_claims_add_game_name(&claims, "NKSAVE", &added) == NK_MEMSTICK_CLAIMS_OK &&
           added);
    assert(nk_memstick_claims_add_game_name(&claims, "nksave", &added) == NK_MEMSTICK_CLAIMS_OK &&
           !added);
    assert(nk_memstick_claims_add_path(&claims, "PSP/COMMON/a \"b\".bin", &added) ==
           NK_MEMSTICK_CLAIMS_OK && added);
    char *text = NULL;
    size_t length = 0u;
    assert(nk_memstick_claims_format(&claims, &text, &length) == NK_MEMSTICK_CLAIMS_OK);
    NkMemstickClaims back;
    assert(nk_memstick_claims_parse(text, length, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_OK);
    assert(!strcmp(back.disc_id, "ULUS90001") && back.game_name_count == 1u &&
           !strcmp(back.game_names[0], "NKSAVE") && back.path_count == 1u &&
           !strcmp(back.paths[0], "PSP/COMMON/a \"b\".bin"));
    nk_memstick_claims_free(&back);
    /* A record without save folders says nothing of them, as before the list (#5918). */
    assert(!strstr(text, "save_folders"));
    free(text);
    assert(nk_memstick_claims_add_save_folder(&claims, "SLOT1", &added) == NK_MEMSTICK_CLAIMS_OK &&
           added);
    assert(nk_memstick_claims_add_save_folder(&claims, "slot1", &added) == NK_MEMSTICK_CLAIMS_OK &&
           !added);
    assert(nk_memstick_claims_add_save_folder(&claims, "a/b", &added) == NK_MEMSTICK_CLAIMS_INVALID &&
           !added);
    assert(nk_memstick_claims_format(&claims, &text, &length) == NK_MEMSTICK_CLAIMS_OK);
    assert(nk_memstick_claims_parse(text, length, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_OK);
    assert(back.game_name_count == 1u && back.path_count == 1u && back.save_folder_count == 1u &&
           !strcmp(back.save_folders[0], "SLOT1"));
    nk_memstick_claims_free(&back);
    free(text);
#define CLAIMS_WITH_SAVE_FOLDERS(value) \
    "{\"schema_version\": 1, \"disc_id\": \"ULUS90001\", \"game_names\": [], \"paths\": [], " \
    "\"save_folders\": " value "}"
    assert(claims_fixture_parse(CLAIMS_WITH_SAVE_FOLDERS("[\"SLOT1\", \"SLOT10\"]")) ==
           NK_MEMSTICK_CLAIMS_OK);
    assert(claims_fixture_parse(CLAIMS_WITH_SAVE_FOLDERS("[\"SLOT1\", \"slot1\"]")) ==
           NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse(CLAIMS_WITH_SAVE_FOLDERS("[\"..\"]")) == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse(CLAIMS_WITH_SAVE_FOLDERS("\"SLOT1\"")) == NK_MEMSTICK_CLAIMS_DAMAGED);
#undef CLAIMS_WITH_SAVE_FOLDERS
    assert(claims_fixture_parse("{\"schema_version\": 1, \"disc_id\": \"ULUS90001\", "
                                "\"game_names\": [], \"paths\": [], \"later\": {\"x\": 1}}") ==
           NK_MEMSTICK_CLAIMS_OK);

    /* Names the record never holds: refused on the way in, and damage in a record. */
    static const char *const bad_names[] = {"", "a/b", "a\\b", "ms0:x", ".", "..", "\x01x",
                                            "caf\xc3\xa9",
                                            "0123456789012345678901234567890123456789012345678901234567890123"};
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); ++i) {
        assert(nk_memstick_claims_add_game_name(&claims, bad_names[i], &added) ==
               NK_MEMSTICK_CLAIMS_INVALID && !added);
    }
    static const char *const bad_paths[] = {"", "/PSP/x", "PSP//x", "PSP/./x", "PSP/../x",
                                            "PSP/x/", "a\\b", "C:/x", "PSP/SAVEDATA/NK/DATA.BIN",
                                            "psp/savedata/NK", "\x7f"};
    for (size_t i = 0; i < sizeof(bad_paths) / sizeof(bad_paths[0]); ++i) {
        assert(nk_memstick_claims_add_path(&claims, bad_paths[i], &added) ==
               NK_MEMSTICK_CLAIMS_INVALID && !added);
    }
    assert(claims_fixture_lists("\"a/b\"", "") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_lists("\"..\"", "") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_lists("\"\\u0001x\"", "") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_lists("\"NK\\u0000HIDDEN\"", "") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_lists("\"NKSAVE\", \"nksave\"", "") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_lists("1", "") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_lists("", "\"PSP/../x\"") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_lists("", "\"PSP/SAVEDATA/NK/DATA.BIN\"") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse("{\"schema_version\": 1, \"disc_id\": \"..\", "
                                "\"game_names\": [], \"paths\": []}") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse("{\"schema_version\": 1, \"disc_id\": \"ULUS90001\", "
                                "\"game_names\": []}") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse("{\"schema_version\": 1, \"schema_version\": 1, \"disc_id\": "
                                "\"ULUS90001\", \"game_names\": [], \"paths\": []}") ==
           NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse("{\"schema_version\": 0, \"disc_id\": \"ULUS90001\", "
                                "\"game_names\": [], \"paths\": []}") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse("[]") == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(claims_fixture_parse("not json") == NK_MEMSTICK_CLAIMS_DAMAGED);

    /* Too many entries: one past each bound is damage, the bound itself is a record. */
    char *names = claims_fixture_list(NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES, "NK%04u");
    assert(claims_fixture_lists(names, "") == NK_MEMSTICK_CLAIMS_OK);
    assert(nk_memstick_claims_parse(NULL, 0u, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_DAMAGED);
    free(names);
    names = claims_fixture_list(NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES + 1u, "NK%04u");
    assert(claims_fixture_lists(names, "") == NK_MEMSTICK_CLAIMS_DAMAGED);
    free(names);
    char *paths = claims_fixture_list(NK_MEMSTICK_CLAIMS_MAX_PATHS + 1u, "PSP/COMMON/F%04u");
    assert(claims_fixture_lists("", paths) == NK_MEMSTICK_CLAIMS_DAMAGED);
    free(paths);
    for (unsigned i = (unsigned)claims.game_name_count; i < NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "NK%04u", i);
        assert(nk_memstick_claims_add_game_name(&claims, name, &added) == NK_MEMSTICK_CLAIMS_OK);
    }
    assert(nk_memstick_claims_add_game_name(&claims, "ONEMORE", &added) == NK_MEMSTICK_CLAIMS_FULL &&
           !added);
    nk_memstick_claims_free(&claims);

    /* Oversize: one byte past the bound is damage, whatever it holds. */
    size_t oversize = NK_MEMSTICK_CLAIMS_MAX_BYTES + 1u;
    char *big = malloc(oversize + 1u);
    assert(big);
    memset(big, ' ', oversize);
    big[oversize] = '\0';
    static const char head[] = "{\"schema_version\": 1, \"disc_id\": \"ULUS90001\", "
                               "\"game_names\": [], \"paths\": []}";
    memcpy(big, head, sizeof(head) - 1u);
    assert(nk_memstick_claims_parse(big, oversize, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert(nk_memstick_claims_parse(big, oversize - 1u, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_OK);
    nk_memstick_claims_free(&back);
    free(big);

    /* A newer schema is NEWER whatever the rest holds. */
    assert(claims_fixture_parse("{\"schema_version\": 2}") == NK_MEMSTICK_CLAIMS_NEWER);
    assert(claims_fixture_parse("{\"schema_version\": 7, \"disc_id\": 3, \"paths\": \"x\"}") ==
           NK_MEMSTICK_CLAIMS_NEWER);

    /* The file: its name is its disc ID, and the writer replaces only a record it can read. */
    char saves[NK_MAX_PATH], file[NK_MAX_PATH], other[NK_MAX_PATH], folder[NK_MAX_PATH];
    memstick_fixture_path(saves, base, "memstick-claims-record");
    (void)nk_platform_remove_tree(saves, NULL);
    assert(nk_platform_mkdir_p(saves));
    assert(nk_memstick_claims_file(saves, "ULUS90001", file));
    assert(!nk_memstick_claims_file(saves, "../x", other));
    assert(nk_memstick_claims_read_file(file, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_ABSENT);
    assert(nk_memstick_claims_init(&claims, "ULUS90001"));
    assert(nk_memstick_claims_add_game_name(&claims, "NKSAVE", &added) == NK_MEMSTICK_CLAIMS_OK);
    int os_error = -1;
    assert(nk_memstick_claims_write_file(file, &claims, &os_error) == NK_MEMSTICK_CLAIMS_OK);
    assert(nk_memstick_claims_read_file(file, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_OK &&
           back.game_name_count == 1u);
    nk_memstick_claims_free(&back);
    assert(nk_memstick_claims_file(saves, "ULES90002", other));
    assert(nk_memstick_claims_write_file(other, &claims, &os_error) == NK_MEMSTICK_CLAIMS_INVALID);
    write_file_utf8(other, "{\"schema_version\": 1, \"disc_id\": \"ULUS90001\", "
                           "\"game_names\": [], \"paths\": []}");
    assert(nk_memstick_claims_read_file(other, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_DAMAGED);
    static const char damaged[] = "{\"schema_version\": 1, \"disc_id\"";
    write_file_utf8(file, damaged);
    assert(nk_memstick_claims_write_file(file, &claims, &os_error) == NK_MEMSTICK_CLAIMS_DAMAGED);
    assert_file_text(file, damaged);
    static const char newer[] = "{\"schema_version\": 2, \"future\": true}";
    write_file_utf8(file, newer);
    assert(nk_memstick_claims_write_file(file, &claims, &os_error) == NK_MEMSTICK_CLAIMS_NEWER);
    assert_file_text(file, newer);
    assert(nk_remove_utf8(file) == 0);
    assert(nk_platform_mkdir_p(file));
    assert(nk_memstick_claims_read_file(file, &back, NULL, 0u) == NK_MEMSTICK_CLAIMS_DAMAGED);
    /* The folder that holds the record is made only below an existing folder. */
    memstick_fixture_path(folder, saves, "missing/deeper/ULUS90001.json");
    os_error = 0;
    assert(nk_memstick_claims_write_file(folder, &claims, &os_error) == NK_MEMSTICK_CLAIMS_IO &&
           os_error != 0);
    memstick_fixture_path(folder, saves, "missing");
    assert(nk_platform_path_missing(folder));
    nk_memstick_claims_free(&claims);
}

/* A record holding `paths` ('|' between them) after a rename of `from` to `to` (#5891): it lists
   `want`, says whether it changed, and still is a record. */
static void claims_fixture_rename(const char *paths, const char *from, const char *to,
                                  const char *want, NkMemstickClaimsResult want_result) {
    NkMemstickClaims claims;
    char list[2048], got[2048] = "";
    bool changed = false;
    assert(nk_memstick_claims_init(&claims, "ULUS90001"));
    snprintf(list, sizeof(list), "%s", paths);
    for (char *part = strtok(list, "|"); part; part = strtok(NULL, "|"))
        assert(nk_memstick_claims_add_path(&claims, part, NULL) == NK_MEMSTICK_CLAIMS_OK);
    assert(nk_memstick_claims_rename_path(&claims, from, to, &changed) == want_result);
    for (size_t i = 0; i < claims.path_count; ++i) {
        size_t used = strlen(got);
        snprintf(got + used, sizeof(got) - used, "%s%s", i ? "|" : "", claims.paths[i]);
    }
    if (strcmp(got, want) != 0) fprintf(stderr, "%s to %s: got %s, want %s\n", from, to, got, want);
    assert(strcmp(got, want) == 0 && changed == (strcmp(paths, want) != 0));
    char *text = NULL;
    size_t length = 0u;
    assert(nk_memstick_claims_format(&claims, &text, &length) == NK_MEMSTICK_CLAIMS_OK);
    free(text);
    nk_memstick_claims_free(&claims);
}

static void test_memstick_claims_rename(void) {
    puts("[LAUNCH_TEST] The saves claims record follows a renamed file or folder");
    const NkMemstickClaimsResult ok = NK_MEMSTICK_CLAIMS_OK;
    claims_fixture_rename("A/S.TMP|B", "A/S.TMP", "A/S.DAT", "A/S.DAT|B", ok);
    claims_fixture_rename("A/S.TMP|B", "a/s.tmp", "A/S.DAT", "A/S.DAT|B", ok);
    /* Not listed: nothing is added, and a name that is listed stays. */
    claims_fixture_rename("A/S.DAT", "A/OTHER", "A/NEW", "A/S.DAT", ok);
    claims_fixture_rename("A/S.DAT", "A/OTHER", "A/S.DAT", "A/S.DAT", ok);
    /* Onto a listed name: once in the list. */
    claims_fixture_rename("A/S.DAT|A/S.TMP|B", "A/S.TMP", "A/S.DAT", "A/S.DAT|B", ok);
    /* Onto itself, and to other letter case. */
    claims_fixture_rename("A/S.DAT", "A/S.DAT", "A/S.DAT", "A/S.DAT", ok);
    claims_fixture_rename("A/S.DAT", "A/S.DAT", "A/s.dat", "A/s.dat", ok);
    /* A folder takes what is listed below it, and no name that only begins like it. */
    claims_fixture_rename("D/X|DX|D/E/Y|F", "D", "G/H", "G/H/X|DX|G/H/E/Y|F", ok);
    /* Into PSP/SAVEDATA it belongs to a save; a name the record cannot hold is refused. */
    claims_fixture_rename("A|B", "A", "PSP/SAVEDATA/NK/A", "B", ok);
    claims_fixture_rename("A|B", "A", "caf\xc3\xa9", "B", NK_MEMSTICK_CLAIMS_INVALID);
    claims_fixture_rename("A|B", "A", "", "B", NK_MEMSTICK_CLAIMS_INVALID);
    claims_fixture_rename("A|B", "", "C", "A|B", ok);
}

/* Find `path` among a reader's units. */
static const NkMemstickOwnedUnit *owner_fixture_find(const NkMemstickOwnedUnit *units,
                                                     size_t count, const char *path) {
    for (size_t i = 0; i < count; ++i) {
        if (!strcmp(units[i].path, path)) return &units[i];
    }
    return NULL;
}

static void owner_fixture_file(const char *root, const char *relative, const char *text) {
    char path[NK_MAX_PATH], folder[NK_MAX_PATH];
    memstick_fixture_path(path, root, relative);
    snprintf(folder, sizeof(folder), "%s", path);
    /* The relative part keeps its '/' on every host, so cut at the last separator of either kind. */
    char *cut = strrchr(folder, '/');
    char *native = strrchr(folder, nk_platform_path_separator());
    if (!cut || (native && native > cut)) cut = native;
    assert(cut);
    *cut = '\0';
    assert(nk_platform_mkdir_p(folder));
    write_file_utf8(path, text);
}

/* The live-stick ownership reader (#2744) on a synthetic READY stick: each rule alone, a unit
   two games share, an unclaimed unit, and the refusals that keep a damaged claims record or an
   unreadable plan from turning into "no owner". */
static void test_memstick_ownership(const char *base) {
    puts("[LAUNCH_TEST] The ownership reader classifies a READY stick's units by rules a to d");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], error[512], plan_path[NK_MAX_PATH];
    memstick_fixture_path(saves, base, "memstick-ownership");
    (void)nk_platform_remove_tree(saves, NULL);
    /* Old per-game folders: one save only Alpha had, and one both had with the same bytes. */
    owner_fixture_file(saves, "ULUS90001/PSP/SAVEDATA/OLDSAVE1/DATA.BIN", "alpha's old save");
    owner_fixture_file(saves, "ULUS90001/PSP/SAVEDATA/SHARED01/DATA.BIN", "the same save");
    owner_fixture_file(saves, "ULES90002/PSP/SAVEDATA/SHARED01/DATA.BIN", "the same save");
    const NkMemstickPlanInput inputs[] = {{"ULES90002", "ULES90002"}, {"ULUS90001", "ULUS90001"}};
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_legacy(saves, inputs, 2u, NULL, 0u, &plan));
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_platform_file_lock_release(&lock);
    nk_memstick_save_plan_free(&plan);

    /* Units the games made on the shared stick after the move. */
    owner_fixture_file(paths.stick, "PSP/SAVEDATA/ULUS90001DATA00/DATA.BIN", "alpha's new save");
    owner_fixture_file(paths.stick, "PSP/SAVEDATA/NKNAMEXYZ01/DATA.BIN", "beta's named save");
    owner_fixture_file(paths.stick, "PSP/COMMON/BETA.CFG", "beta's settings");
    owner_fixture_file(paths.stick, "PSP/GAME/HBGAME/EBOOT.PBP", "the homebrew program");
    owner_fixture_file(paths.stick, "PSP/SAVEDATA/STRAY00001/DATA.BIN", "nobody's save");
    owner_fixture_file(paths.stick, "ROOTFILE.BIN", "nobody's file");
    NkMemstickClaims claims;
    bool added;
    char file[NK_MAX_PATH];
    assert(nk_memstick_claims_init(&claims, "ULES90002"));
    assert(nk_memstick_claims_add_game_name(&claims, "NKNAMEXYZ", &added) == NK_MEMSTICK_CLAIMS_OK);
    assert(nk_memstick_claims_add_path(&claims, "psp/common/beta.cfg", &added) ==
           NK_MEMSTICK_CLAIMS_OK);
    assert(nk_memstick_claims_file(saves, "ULES90002", file));
    assert(nk_memstick_claims_write_file(file, &claims, NULL) == NK_MEMSTICK_CLAIMS_OK);
    nk_memstick_claims_free(&claims);

    const char *const alpha_slots[] = {"ULUS90001"};
    const char *const beta_slots[] = {"ULES90002"};
    const char *const homebrew_slots[] = {"XHBW00001"};
    const char *const homebrew_folders[] = {"HBGAME"};
    const NkMemstickOwnerGame games[] = {
        {"ULUS90001", "ULUS90001", alpha_slots, 1u, NULL, 0u},
        {"ULES90002", "ULES90002", beta_slots, 1u, NULL, 0u},
        {"XHBW00001", NULL, homebrew_slots, 1u, homebrew_folders, 1u},
    };
    NkMemstickGameUnits units;
    const NkMemstickOwnedUnit *unit;
    assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    assert(units.unit_count == 3u);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/OLDSAVE1");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_OWN && unit->rules == NK_MEMSTICK_RULE_PLAN &&
           unit->kind == NK_MEMSTICK_UNIT_TREE);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/SHARED01");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_SHARED && unit->rules == NK_MEMSTICK_RULE_PLAN);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/ULUS90001DATA00");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_OWN &&
           unit->rules == NK_MEMSTICK_RULE_DISC_PREFIX);
    assert(units.unclaimed_count == 2u);
    unit = owner_fixture_find(units.unclaimed, units.unclaimed_count, "PSP/SAVEDATA/STRAY00001");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_UNCLAIMED && unit->rules == 0u);
    unit = owner_fixture_find(units.unclaimed, units.unclaimed_count, "ROOTFILE.BIN");
    assert(unit && unit->kind == NK_MEMSTICK_UNIT_FILE);
    assert(units.name_count == 1u && !strcmp(units.names[0], "ULUS90001"));
    nk_memstick_game_units_free(&units);

    assert(nk_memstick_read_game_units(saves, games, 3u, 1u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    assert(units.unit_count == 3u);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/SHARED01");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_SHARED);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/NKNAMEXYZ01");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_OWN && unit->rules == NK_MEMSTICK_RULE_CLAIMS);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/COMMON/BETA.CFG");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_OWN && unit->rules == NK_MEMSTICK_RULE_CLAIMS &&
           unit->kind == NK_MEMSTICK_UNIT_FILE);
    assert(units.name_count == 2u && !strcmp(units.names[0], "ULES90002") &&
           !strcmp(units.names[1], "NKNAMEXYZ"));
    nk_memstick_game_units_free(&units);

    assert(nk_memstick_read_game_units(saves, games, 3u, 2u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    assert(units.unit_count == 1u && !strcmp(units.units[0].path, "PSP/GAME/HBGAME") &&
           units.units[0].owner == NK_MEMSTICK_OWNER_OWN &&
           units.units[0].rules == NK_MEMSTICK_RULE_HOMEBREW && units.name_count == 0u);
    nk_memstick_game_units_free(&units);

    /* Another game's damaged or newer claims record refuses the whole reading: it could hide
       that game's claim on a unit this one would then call its own. */
    char homebrew_file[NK_MAX_PATH];
    assert(nk_memstick_claims_file(saves, "XHBW00001", homebrew_file));
    write_file_utf8(homebrew_file, "{\"schema_version\": 1, \"disc_id\": \"XHBW00001\"");
    assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_CLAIMS_DAMAGED);
    assert(strstr(error, "SAVES_CLAIMS_DAMAGED") && strstr(error, "XHBW00001") &&
           units.unit_count == 0u && !units.units && units.unclaimed_count == 0u);
    write_file_utf8(homebrew_file, "{\"schema_version\": 9}");
    assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_CLAIMS_NEWER);
    assert(nk_remove_utf8(homebrew_file) == 0);

    /* An unreadable or missing plan is named, never read as "no plan, so no owner". */
    memstick_fixture_path(plan_path, paths.migration, "psp-savedata/plan.json");
    char *plan_text = read_text_file(plan_path);
    assert(plan_text);
    write_file_utf8(plan_path, "{\"schema_version\":2}");
    assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE);
    assert(strstr(error, "MIGRATION_PLAN_UNREADABLE") && units.unit_count == 0u);
    assert(nk_remove_utf8(plan_path) == 0);
    assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE);
    write_file_utf8(plan_path, plan_text);
    free(plan_text);
    assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    nk_memstick_game_units_free(&units);

    /* Rule a counts Bring In too: a save the older player wrote after the move, brought in
       from Alpha's old folder, is Alpha's by its receipt, though its name is no game's. */
    owner_fixture_file(saves, "ULUS90001/PSP/SAVEDATA/LATER001/DATA.BIN", "alpha's later save");
    NkMemstickPlanUnit offer;
    assert(nk_memstick_savedata_bring_in_offer(saves, "ULUS90001", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(!strcmp(offer.name, "LATER001") && offer.decision == NK_MEMSTICK_PLAN_STAGE);
    assert(nk_memstick_savedata_bring_in(saves, "ULUS90001", &offer) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/LATER001");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_OWN && unit->rules == NK_MEMSTICK_RULE_PLAN);
    assert(!owner_fixture_find(units.unclaimed, units.unclaimed_count, "PSP/SAVEDATA/LATER001"));
    nk_memstick_game_units_free(&units);
    assert(nk_memstick_read_game_units(saves, games, 3u, 1u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    assert(!owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/LATER001"));
    nk_memstick_game_units_free(&units);

    /* #5945: a save brought in for Alpha that Beta already has there with the same bytes is used
       by both. One that no game claims is only Alpha's to use, never to delete. */
    static const char *const same[] = {"NKNAMEXYZ01", "STRAY00001"};
    static const char *const same_text[] = {"beta's named save", "nobody's save"};
    for (size_t i = 0; i < 2u; ++i) {
        char relative[96], stick_unit[64];
        snprintf(relative, sizeof(relative), "ULUS90001/PSP/SAVEDATA/%s/DATA.BIN", same[i]);
        snprintf(stick_unit, sizeof(stick_unit), "PSP/SAVEDATA/%s", same[i]);
        owner_fixture_file(saves, relative, same_text[i]);
        assert(nk_memstick_savedata_bring_in_offer(saves, "ULUS90001", &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(!strcmp(offer.name, same[i]) && offer.decision == NK_MEMSTICK_PLAN_DEDUPLICATE);
        assert(nk_memstick_savedata_bring_in(saves, "ULUS90001", &offer) ==
               NK_MEMSTICK_COLLISION_COPIED);
        assert(nk_memstick_read_game_units(saves, games, 3u, 0u, &units, error, sizeof(error)) ==
               NK_MEMSTICK_OWNERSHIP_OK);
        unit = owner_fixture_find(units.units, units.unit_count, stick_unit);
        assert(unit && unit->rules == NK_MEMSTICK_RULE_SAME &&
               unit->owner == (i == 0u ? NK_MEMSTICK_OWNER_SHARED : NK_MEMSTICK_OWNER_USED));
        nk_memstick_game_units_free(&units);
    }
    assert(nk_memstick_read_game_units(saves, games, 3u, 1u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    unit = owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/NKNAMEXYZ01");
    assert(unit && unit->owner == NK_MEMSTICK_OWNER_SHARED);
    assert(units.names_recorded && units.left_out_count == 0u);
    nk_memstick_game_units_free(&units);

    /* A stick that is not READY, and input the reader refuses. */
    memstick_fixture_path(path, base, "memstick-ownership-none");
    assert(nk_platform_mkdir_p(path));
    assert(nk_memstick_read_game_units(path, games, 3u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_NOT_READY);
    assert(nk_memstick_read_game_units(saves, games, 3u, 3u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_INVALID);
    const char *const bad_slots[] = {"../ULUS90001"};
    const NkMemstickOwnerGame bad[] = {{"ULUS90001", "ULUS90001", bad_slots, 1u, NULL, 0u}};
    assert(nk_memstick_read_game_units(saves, bad, 1u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_INVALID);
}

#if !defined(_WIN32) && !defined(_WIN64)
/* #5945: one odd entry does not hide every game's saves. It is left out by name, and it counts as
   a game's when the rules say so; only an odd PSP/SAVEDATA still refuses the stick. */
static void test_memstick_ownership_leaves_odd_entries_out(const char *base) {
    puts("[LAUNCH_TEST] The ownership reader leaves odd entries out by name and reads the rest");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], to[NK_MAX_PATH], error[512], file[NK_MAX_PATH];
    memstick_fixture_path(saves, base, "memstick-ownership-odd");
    (void)nk_platform_remove_tree(saves, NULL);
    owner_fixture_file(saves, "ULUS90001/PSP/SAVEDATA/ULUS90001A/DATA.BIN", "alpha");
    owner_fixture_file(saves, "ULES90002/PSP/SAVEDATA/ULES90002A/DATA.BIN", "beta");
    owner_fixture_file(saves, "ULUS90001/PSP/MUSIC/A/B/OWN.CFG", "only the plan knows whose");
    const NkMemstickPlanInput inputs[] = {{"ULES90002", "ULES90002"}, {"ULUS90001", "ULUS90001"}};
    NkMemstickSavePlan plan;
    NkMemstickPaths paths;
    NkFileLock lock;
    assert(nk_memstick_plan_legacy(saves, inputs, 2u, NULL, 0u, &plan));
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_platform_file_lock_release(&lock);
    nk_memstick_save_plan_free(&plan);

    owner_fixture_file(paths.stick, "notes.", "a name with a dot at its end");
    owner_fixture_file(paths.stick, "bad\x01\xff.txt", "a name no screen can show");
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/LINKED01");
    assert(symlink(saves, path) == 0);
    /* Two spellings of Beta's save, and a claimed file in a folder that is there twice. */
    owner_fixture_file(paths.stick, "PSP/SAVEDATA/ULES90002B/DATA.BIN", "one");
    owner_fixture_file(paths.stick, "PSP/SAVEDATA/ules90002b/DATA.BIN", "two");
    owner_fixture_file(paths.stick, "PSP/COMMON/BETA.CFG", "one");
    owner_fixture_file(paths.stick, "PSP/common/OTHER.CFG", "two");
    NkMemstickClaims claims;
    bool added;
    assert(nk_memstick_claims_init(&claims, "ULES90002"));
    assert(nk_memstick_claims_add_path(&claims, "PSP/COMMON/BETA.CFG", &added) ==
           NK_MEMSTICK_CLAIMS_OK);
    assert(nk_memstick_claims_file(saves, "ULES90002", file));
    assert(nk_memstick_claims_write_file(file, &claims, NULL) == NK_MEMSTICK_CLAIMS_OK);
    nk_memstick_claims_free(&claims);

    const char *const alpha_slots[] = {"ULUS90001"};
    const char *const beta_slots[] = {"ULES90002"};
    const NkMemstickOwnerGame games[] = {
        {"ULUS90001", "ULUS90001", alpha_slots, 1u, NULL, 0u},
        {"ULES90002", "ULES90002", beta_slots, 1u, NULL, 0u},
    };
    NkMemstickGameUnits units;
    assert(nk_memstick_read_game_units(saves, games, 2u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    assert(units.unit_count == 2u &&
           owner_fixture_find(units.units, units.unit_count, "PSP/SAVEDATA/ULUS90001A") &&
           owner_fixture_find(units.units, units.unit_count, "PSP/MUSIC/A/B/OWN.CFG") &&
           units.unclaimed_count == 0u && !units.names_recorded);
    /* Alpha hears of the three no game owns, and not of Beta's. */
    assert(units.left_out && units.left_out_count == 3u);
    static const char *const nobodys[] = {"notes.", "bad??.txt", "PSP/SAVEDATA/LINKED01"};
    for (size_t i = 0; i < 3u; ++i) {
        const NkMemstickOwnedUnit *odd =
            owner_fixture_find(units.left_out, units.left_out_count, nobodys[i]);
        assert(odd && odd->rules == 0u && odd->owner == NK_MEMSTICK_OWNER_UNCLAIMED);
    }
    nk_memstick_game_units_free(&units);

    assert(nk_memstick_read_game_units(saves, games, 2u, 1u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_OK);
    assert(units.unit_count == 1u && !strcmp(units.units[0].path, "PSP/SAVEDATA/ULES90002A"));
    assert(units.left_out && units.left_out_count == 7u);
    static const char *const betas[] = {"PSP/SAVEDATA/ULES90002B", "PSP/SAVEDATA/ules90002b",
                                        "PSP/COMMON", "PSP/common"};
    for (size_t i = 0; i < 4u; ++i) {
        const NkMemstickOwnedUnit *odd =
            owner_fixture_find(units.left_out, units.left_out_count, betas[i]);
        assert(odd && odd->rules != 0u);
    }
    nk_memstick_game_units_free(&units);

    /* A file only the first move's plan knows, in a folder that turns odd: by a link, or by a second
       spelling, right above it or higher up. The folder is then Alpha's, and not Beta's. */
    static const char *const above[] = {"PSP/MUSIC", "PSP/MUSIC/A/B"};
    static const char *const twice[] = {"PSP/music/OTHER.CFG", "PSP/MUSIC/A/b/OTHER.CFG"};
    for (size_t i = 0; i < 4u; ++i) {
        const char *folder = above[i % 2u];
        memstick_fixture_path(path, paths.stick, folder);
        memstick_fixture_path(to, saves, "moved-folder");
        if (i < 2u) assert(rename(path, to) == 0 && symlink(to, path) == 0);
        else owner_fixture_file(paths.stick, twice[i % 2u], "another spelling");
        for (size_t g = 0; g < 2u; ++g) {
            assert(nk_memstick_read_game_units(saves, games, 2u, g, &units, error,
                                               sizeof(error)) == NK_MEMSTICK_OWNERSHIP_OK);
            assert(units.left_out);
            const NkMemstickOwnedUnit *odd =
                owner_fixture_find(units.left_out, units.left_out_count, folder);
            assert(g == 0u ? odd && odd->rules == NK_MEMSTICK_RULE_PLAN &&
                                 odd->owner == NK_MEMSTICK_OWNER_OWN
                           : !odd);
            nk_memstick_game_units_free(&units);
        }
        if (i < 2u) {
            assert(unlink(path) == 0 && rename(to, path) == 0);
        } else {
            memstick_fixture_path(to, paths.stick, i == 2u ? "PSP/music" : "PSP/MUSIC/A/b");
            assert(nk_platform_remove_tree(to, NULL));
        }
    }

    /* PSP/SAVEDATA itself behind a link hides every save: still a refusal, and it names it. */
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA");
    memstick_fixture_path(to, saves, "moved-away");
    assert(rename(path, to) == 0 && symlink(to, path) == 0);
    assert(nk_memstick_read_game_units(saves, games, 2u, 0u, &units, error, sizeof(error)) ==
           NK_MEMSTICK_OWNERSHIP_STICK_UNREADABLE);
    assert(strstr(error, "SAVES_STICK_UNREADABLE") && strstr(error, "PSP/SAVEDATA") &&
           units.unit_count == 0u && units.left_out_count == 0u);
    assert(unlink(path) == 0);
}

/* A stock-form folder name that is a link is not read, and it is not left out without
   a word either: the plan names it unreadable and the move does not begin. */
static void test_memstick_stock_discovery_reports_a_linked_slot(const char *base) {
    puts("[LAUNCH_TEST] Stock discovery reports a linked legacy slot as unreadable");
    char saves[NK_MAX_PATH], target[NK_MAX_PATH], path[NK_MAX_PATH], file[NK_MAX_PATH];
    char link_path[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-stock-linked");
    memstick_fixture_path(path, saves, "TEST03001/PSP/SAVEDATA/SAVE");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    write_file_utf8(file, "ordinary legacy save");
    memstick_fixture_path(target, base, "memstick-stock-linked-target");
    memstick_fixture_path(path, target, "PSP/SAVEDATA/ELSEWHERE");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    write_file_utf8(file, "save kept on another drive");
    memstick_fixture_path(link_path, saves, "ULUS03002");
    assert(symlink(target, link_path) == 0);

    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.source_count == 3u && plan.unit_count == 1u);
    assert(!strcmp(plan.sources[0].slot, "TEST03001") &&
           plan.sources[0].status == NK_MEMSTICK_PLAN_SOURCE_READABLE);
    assert(!strcmp(plan.sources[1].slot, "ULUS03002") &&
           plan.sources[1].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE);
    assert(!strcmp(plan.sources[2].slot, "unidentified") &&
           plan.sources[2].status == NK_MEMSTICK_PLAN_SOURCE_ABSENT);
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "MIGRATION_SOURCE_UNREADABLE"));
    assert(nk_platform_path_missing(paths.record) && nk_platform_path_missing(paths.migration) &&
           nk_platform_path_missing(paths.staging) && nk_platform_path_missing(paths.stick));
    nk_memstick_save_plan_free(&plan);

    /* Without the link the same folder moves. */
    assert(unlink(link_path) == 0);
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.source_count == 2u && plan.unit_count == 1u);
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    memstick_fixture_path(file, paths.stick, "PSP/SAVEDATA/SAVE/DATA.BIN");
    assert_file_text(file, "ordinary legacy save");
    memstick_fixture_path(file, target, "PSP/SAVEDATA/ELSEWHERE/DATA.BIN");
    assert_file_text(file, "save kept on another drive");
}
#endif

static int memstick_record_state(const char *saves) {
    NkMemstickLayout layout;
    int state = -1;
    if (nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK)
        state = (int)layout.state;
    nk_memstick_layout_free(&layout);
    return state;
}

typedef struct {
    const char *migration;
    const char *relative;
    const char *text;
    size_t found;
} MemstickAside;

static bool memstick_aside_entry(const char *name, bool is_dir, void *ctx) {
    MemstickAside *aside = ctx;
    char folder[NK_MAX_PATH], path[NK_MAX_PATH];
    if (!is_dir || strncmp(name, "set-aside-", 10u) != 0) return true;
    memstick_fixture_path(folder, aside->migration, name);
    memstick_fixture_path(path, folder, aside->relative);
    if (nk_platform_path_missing(path)) return true;
    assert_file_text(path, aside->text);
    ++aside->found;
    return true;
}

/* Exactly one set-aside folder holds `relative`, with these bytes. */
static void memstick_find_aside(const NkMemstickPaths *paths, const char *relative,
                                const char *text) {
    MemstickAside aside = {paths->migration, relative, text, 0u};
    assert(nk_platform_list_dir(paths->migration, memstick_aside_entry, &aside));
    if (aside.found != 1u) fprintf(stderr, "%s: set aside %u times\n", relative,
                                   (unsigned)aside.found);
    assert(aside.found == 1u);
}

static void memstick_one_legacy_save(const char *saves, const char *slot, const char *bytes,
                                     char file[NK_MAX_PATH]) {
    char folder[NK_MAX_PATH], path[NK_MAX_PATH];
    memstick_fixture_path(folder, saves, slot);
    memstick_fixture_path(path, folder, "PSP/SAVEDATA/SAVE");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(file, path, "DATA.BIN");
    write_file_utf8(file, bytes);
}

/* A stick without its record, or a staging folder that no journal accounts for, is refused
   before the first record is written, with or without a plan. */
static void test_memstick_first_move_refuses_an_unjournalled_stick(const char *base) {
    puts("[LAUNCH_TEST] First move refuses an unjournalled stick or staging folder, writing no record");
    for (int staging = 0; staging < 2; ++staging) {
        char saves[NK_MAX_PATH], file[NK_MAX_PATH], found[NK_MAX_PATH], error[512];
        memstick_fixture_path(saves, base, staging ? "memstick-unjournalled-staging"
                                                   : "memstick-unjournalled-stick");
        memstick_one_legacy_save(saves, "TEST05001", "legacy save", file);
        NkMemstickPaths paths;
        assert(nk_memstick_layout_paths(saves, &paths));
        NkMemstickSavePlan plan;
        assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
        assert(plan.unit_count == 1u);
        const char *occupied = staging ? paths.staging : paths.stick;
        assert(nk_platform_mkdir_p(occupied));
        memstick_fixture_path(found, occupied, "FOUND.BIN");
        write_file_utf8(found, "somebody else's file");
        NkFileLock lock;
        assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
        for (int with_plan = 1; with_plan >= 0; --with_plan) {
            snprintf(error, sizeof(error), "unset");
            assert(nk_memstick_prepare_shared(saves, with_plan ? &plan : NULL,
                                              with_plan ? "test" : NULL, error, sizeof(error)) ==
                   NK_MEMSTICK_SHARED_REFUSED);
            const char *want = staging ? "MIGRATION_DESTINATION_CONFLICT"
                                       : "SAVES_LAYOUT_RECORD_MISSING: ";
            const size_t compared = staging ? strlen(want) + 1u : strlen(want);
            if (strncmp(error, want, compared) != 0)
                fprintf(stderr, "unjournalled %s: %s\n", staging ? "staging" : "stick", error);
            assert(strncmp(error, want, compared) == 0);
            assert(nk_platform_path_missing(paths.record) &&
                   nk_platform_path_missing(paths.record_temp) &&
                   nk_platform_path_missing(paths.migration) &&
                   nk_platform_path_missing(paths.kept_copies));
            assert(nk_platform_path_missing(staging ? paths.stick : paths.staging));
            assert_file_text(found, "somebody else's file");
            assert_file_text(file, "legacy save");
        }
        nk_platform_file_lock_release(&lock);
        nk_memstick_save_plan_free(&plan);
    }
}

/* With no record yet, a refusal carries its own name and never the reader's note that the
   record is absent; asking without a plan leaves the message empty. */
static void test_memstick_first_move_names_a_damaged_journal(const char *base) {
    puts("[LAUNCH_TEST] First move names a journal it cannot read, not the absent record");
    static const char earlier_schema[] = "{\"schema_version\":1,\"sources\":[],\"units\":[]}\n";
    char saves[NK_MAX_PATH], file[NK_MAX_PATH], journal[NK_MAX_PATH], frozen[NK_MAX_PATH];
    char error[512];
    memstick_fixture_path(saves, base, "memstick-absent-record-journal");
    memstick_one_legacy_save(saves, "TEST05002", "legacy save", file);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    snprintf(error, sizeof(error), "unset");
    assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_NEEDS_PLAN);
    assert(error[0] == '\0');
    assert(nk_platform_path_missing(paths.record));

    memstick_fixture_path(journal, paths.migration, "psp-savedata");
    assert(nk_platform_mkdir_p(journal));
    memstick_fixture_path(frozen, journal, "plan.json");
    write_file_utf8(frozen, earlier_schema);
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    for (int with_plan = 0; with_plan < 2; ++with_plan) {
        snprintf(error, sizeof(error), "unset");
        assert(nk_memstick_prepare_shared(saves, with_plan ? &plan : NULL,
                                          with_plan ? "test" : NULL, error, sizeof(error)) ==
               NK_MEMSTICK_SHARED_REFUSED);
        if (strcmp(error, "MIGRATION_JOURNAL_DAMAGED") != 0)
            fprintf(stderr, "damaged journal, no record: %s\n", error);
        assert(strcmp(error, "MIGRATION_JOURNAL_DAMAGED") == 0);
        assert(nk_platform_path_missing(paths.record) && nk_platform_path_missing(paths.staging) &&
               nk_platform_path_missing(paths.stick));
        assert_file_text(frozen, earlier_schema);
    }
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    assert_file_text(file, "legacy save");
}

static NkMemstickSharedResult memstick_start_move(const char *saves, char *error, size_t size) {
    NkMemstickSavePlan plan;
    NkMemstickSharedResult result = nk_memstick_prepare_shared(saves, NULL, NULL, error, size);
    if (result != NK_MEMSTICK_SHARED_NEEDS_PLAN) return result;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    result = nk_memstick_prepare_shared(saves, &plan, "test", error, size);
    nk_memstick_save_plan_free(&plan);
    return result;
}

/* A move that stopped with one of two folders recorded. Finishing it leaves that record as it is
   (its write time says when the folder moved). When the stick no longer matches instead, the
   by-hand steps of docs/FAILURE_CODES.md, MIGRATION_DESTINATION_CONFLICT, move the stick and its
   journal away but not that record, and a save changed since gives the next move another plan:
   it replaces the record and ends READY. Failing before: every start ended with
   MIGRATION_SOURCE_RECORD_IO. A record of another slot is still refused. */
static void test_memstick_move_again_after_the_by_hand_steps(const char *base) {
    puts("[LAUNCH_TEST] A move started again by hand replaces the earlier move's folder records");
    for (int by_hand = 0; by_hand < 2; ++by_hand) {
        char saves[NK_MAX_PATH], file[NK_MAX_PATH], other[NK_MAX_PATH], path[NK_MAX_PATH];
        char first[NK_MAX_PATH], second[NK_MAX_PATH], aside[NK_MAX_PATH], error[512];
        memstick_fixture_path(saves, base, by_hand ? "memstick-by-hand" : "memstick-recorded");
        memstick_one_legacy_save(saves, "TEST05101", "first save", file);
        memstick_one_legacy_save(saves, "TEST05102", "second save", other);
        memstick_fixture_path(path, saves, "TEST05102/PSP/SAVEDATA/SAVE");
        memstick_fixture_path(aside, saves, "TEST05102/PSP/SAVEDATA/SAVE2");
        assert(nk_rename_noreplace_utf8(path, aside) == 0);
        NkMemstickPaths paths;
        assert(nk_memstick_layout_paths(saves, &paths));
        NkFileLock lock;
        assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
        assert(nk_platform_mkdir_p(paths.migration));
        memstick_fixture_path(first, paths.migration, "TEST05101.json");
        memstick_fixture_path(second, paths.migration, "TEST05102.json");
        write_file_utf8(second, "existing unrelated record");
        assert(memstick_start_move(saves, error, sizeof(error)) == NK_MEMSTICK_SHARED_REFUSED);
        assert(strstr(error, "MIGRATION_SOURCE_RECORD_IO"));
        memstick_fixture_path(aside, saves, "fixture-prior-record");
        assert(nk_rename_noreplace_utf8(second, aside) == 0);
        char *recorded = read_text_file(first);
        assert(recorded && strstr(recorded, "\"slot\":\"TEST05101\""));
        memstick_write_aged_file(first, recorded, 1600000000u);

        if (by_hand) {
            memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/SAVE/DATA.BIN");
            write_file_utf8(path, "changed since");
            assert(memstick_start_move(saves, error, sizeof(error)) == NK_MEMSTICK_SHARED_REFUSED);
            assert(strcmp(error, "MIGRATION_DESTINATION_CONFLICT") == 0);
            char hand[NK_MAX_PATH], journal[NK_MAX_PATH];
            memstick_fixture_path(hand, paths.migration, "moved-by-hand");
            assert(nk_platform_mkdir_p(hand));
            memstick_fixture_path(path, hand, "Memory Stick");
            assert(nk_rename_noreplace_utf8(paths.stick, path) == 0);
            memstick_fixture_path(journal, paths.migration, "psp-savedata");
            memstick_fixture_path(path, hand, "psp-savedata");
            assert(nk_rename_noreplace_utf8(journal, path) == 0);
            assert(nk_platform_path_missing(paths.staging) &&
                   nk_platform_path_missing(paths.kept_copies));
            write_file_utf8(file, "first save, played on");

            char *foreign = read_text_file(first);
            assert(foreign);
            char *slot = strstr(foreign, "TEST05101");
            assert(slot);
            slot[8] = '9';
            write_file_utf8(first, foreign);
            assert(memstick_start_move(saves, error, sizeof(error)) == NK_MEMSTICK_SHARED_REFUSED);
            assert(strstr(error, "MIGRATION_SOURCE_RECORD_IO"));
            assert_file_text(first, foreign);
            free(foreign);
            memstick_write_aged_file(first, recorded, 1600000000u);
        }

        snprintf(error, sizeof(error), "unset");
        const NkMemstickSharedResult result = memstick_start_move(saves, error, sizeof(error));
        if (result != NK_MEMSTICK_SHARED_READY) fprintf(stderr, "started again: %s\n", error);
        assert(result == NK_MEMSTICK_SHARED_READY);
        assert(memstick_record_state(saves) == (int)NK_MEMSTICK_STATE_READY);
        nk_platform_file_lock_release(&lock);
        char *now = read_text_file(first);
        assert(now && strlen(now) == strlen(recorded) &&
               (strcmp(now, recorded) == 0) == !by_hand);
        free(now);
        free(recorded);
        FILE *stream = nk_platform_open_regular_file(first);
        NkFileWriteTime when = {0};
        assert(stream && nk_platform_file_write_time(stream, &when));
        assert(fclose(stream) == 0);
        assert((when.seconds == 1600000000) == !by_hand);
        memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/SAVE/DATA.BIN");
        assert_file_text(path, by_hand ? "first save, played on" : "first save");
        memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/SAVE2/DATA.BIN");
        assert_file_text(path, "second save");
    }
}

/* The whole staged stick is compared with the plan before the rename, and the promoted stick
   again when a call finds the rename done and READY not yet written. */
static void test_memstick_promotion_verifies_the_whole_stick(const char *base) {
    puts("[LAUNCH_TEST] Promotion refuses a staged or promoted stick that differs from the plan");
    char saves[NK_MAX_PATH], file[NK_MAX_PATH], note[NK_MAX_PATH], path[NK_MAX_PATH];
    char extra[NK_MAX_PATH], aside[NK_MAX_PATH], seal[NK_MAX_PATH], record[NK_MAX_PATH];
    char error[512];
    memstick_fixture_path(saves, base, "memstick-verify-store");
    memstick_one_legacy_save(saves, "TEST05003", "legacy save", file);
    memstick_fixture_path(note, saves, "TEST05003/NOTE.BIN");
    write_file_utf8(note, "loose note");
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickLayout moving;
    assert(nk_memstick_layout_init(&moving, NK_MEMSTICK_STATE_MOVING, "test"));
    assert(nk_memstick_layout_write(saves, &moving, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&moving);
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.unit_count == 2u);
    assert(nk_memstick_savedata_move_begin(saves, &plan) == NK_MEMSTICK_COLLISION_COPIED);
    nk_memstick_save_plan_free(&plan);

    /* The frozen plan says which schema its rows are, and the earlier number is not read. */
    memstick_fixture_path(path, paths.migration, "psp-savedata/plan.json");
    char *frozen = read_text_file(path);
    static const char schema[] = "{\"schema_version\":2,";
    assert(frozen && strncmp(frozen, schema, sizeof(schema) - 1u) == 0);
    bool complete = true;
    frozen[sizeof(schema) - 3u] = '1';
    write_file_utf8(path, frozen);
    assert(nk_memstick_savedata_move_resume(saves, 0u, &complete) ==
           NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED);
    assert(!complete && nk_platform_path_missing(paths.staging));
    frozen[sizeof(schema) - 3u] = '2';
    write_file_utf8(path, frozen);
    free(frozen);
    assert(nk_memstick_savedata_move_resume(saves, 0u, &complete) == NK_MEMSTICK_COLLISION_COPIED);
    assert(complete);

    /* Before the rename: a file the plan names holds other bytes. An entry it doesn't name
       doesn't hide that. */
    memstick_fixture_path(extra, paths.staging, "EXTRA.BIN");
    write_file_utf8(extra, "not in the plan");
    memstick_fixture_path(path, paths.staging, "NOTE.BIN");
    write_file_utf8(path, "other bytes");
    memstick_fixture_path(seal, paths.migration, "psp-savedata/promotion.json");
    for (int start = 0; start < 2; ++start) {
        snprintf(error, sizeof(error), "unset");
        assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
               NK_MEMSTICK_SHARED_REFUSED);
        if (strcmp(error, "MIGRATION_DESTINATION_CONFLICT") != 0)
            fprintf(stderr, "staged stick with a differing file: %s\n", error);
        assert(strcmp(error, "MIGRATION_DESTINATION_CONFLICT") == 0);
        assert(nk_platform_path_missing(paths.stick) && nk_platform_dir_exists(paths.staging) &&
               nk_platform_path_missing(seal));
        assert(memstick_record_state(saves) == (int)NK_MEMSTICK_STATE_MOVING);
        assert_file_text(path, "other bytes");
    }
    /* The entry it doesn't name is set aside, whole (#5944). */
    assert(nk_platform_path_missing(extra));
    memstick_find_aside(&paths, "Memory Stick.moving/EXTRA.BIN", "not in the plan");
    write_file_utf8(path, "loose note");

    /* The rename commits; an occupied source-record path holds READY back. */
    memstick_fixture_path(record, paths.migration, "TEST05003.json");
    write_file_utf8(record, "existing unrelated record");
    assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "MIGRATION_SOURCE_RECORD_IO"));
    assert(nk_platform_path_missing(paths.staging) && nk_platform_dir_exists(paths.stick));
    memstick_fixture_path(aside, saves, "fixture-prior-record");
    assert(nk_rename_noreplace_utf8(record, aside) == 0);

    /* After the rename: a promoted file no longer holds the planned bytes. */
    memstick_fixture_path(path, paths.stick, "NOTE.BIN");
    assert_file_text(path, "loose note");
    write_file_utf8(path, "changed since");
    snprintf(error, sizeof(error), "unset");
    assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    if (strcmp(error, "MIGRATION_DESTINATION_CONFLICT") != 0)
        fprintf(stderr, "promoted stick with a changed file: %s\n", error);
    assert(strcmp(error, "MIGRATION_DESTINATION_CONFLICT") == 0);
    assert(memstick_record_state(saves) == (int)NK_MEMSTICK_STATE_MOVING);
    assert(nk_platform_path_missing(record));
    assert_file_text(path, "changed since");

    /* With the planned bytes back, the same call finishes the move. */
    write_file_utf8(path, "loose note");
    assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    assert(memstick_record_state(saves) == (int)NK_MEMSTICK_STATE_READY);
    nk_platform_file_lock_release(&lock);
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/SAVE/DATA.BIN");
    assert_file_text(path, "legacy save");
    assert_file_text(file, "legacy save");
    assert_file_text(note, "loose note");
}

/* A plan made before a legacy folder changed cannot begin. The refusal names the change; the
   MOVING record this call wrote stays, with no journal and nothing staged, and a fresh plan
   moves the folder. */
static void test_memstick_first_move_names_a_stale_plan(const char *base) {
    puts("[LAUNCH_TEST] First move names a legacy folder that changed after the plan");
    char saves[NK_MAX_PATH], file[NK_MAX_PATH], path[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-stale-plan");
    memstick_one_legacy_save(saves, "TEST05004", "planned bytes", file);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    write_file_utf8(file, "changed after the plan");
    snprintf(error, sizeof(error), "unset");
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_REFUSED);
    if (strcmp(error, "SAVES_NOT_MOVED: MIGRATION_SOURCE_CHANGING") != 0)
        fprintf(stderr, "stale plan: %s\n", error);
    assert(strcmp(error, "SAVES_NOT_MOVED: MIGRATION_SOURCE_CHANGING") == 0);
    nk_memstick_save_plan_free(&plan);
    assert(memstick_record_state(saves) == (int)NK_MEMSTICK_STATE_MOVING);
    assert(nk_platform_path_missing(paths.migration) && nk_platform_path_missing(paths.staging) &&
           nk_platform_path_missing(paths.stick));
    assert_file_text(file, "changed after the plan");

    assert(nk_memstick_prepare_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_NEEDS_PLAN);
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/SAVE/DATA.BIN");
    assert_file_text(path, "changed after the plan");
}

typedef struct {
    const char *here;
    const char *there;
    size_t files;
} MemstickSameTree;

static bool memstick_same_entry(const char *name, bool is_dir, void *ctx) {
    MemstickSameTree *tree = ctx;
    char here[NK_MAX_PATH], there[NK_MAX_PATH];
    memstick_fixture_path(here, tree->here, name);
    memstick_fixture_path(there, tree->there, name);
    if (is_dir) {
        MemstickSameTree below = {here, there, 0u};
        assert(nk_platform_dir_exists(there));
        assert(nk_platform_list_dir(here, memstick_same_entry, &below));
        tree->files += below.files;
        return true;
    }
    size_t here_size = 0u, there_size = 0u;
    char *a = NULL, *b = NULL;
    FILE *one = nk_platform_open_regular_file(here), *two = nk_platform_open_regular_file(there);
    if (!one || !two) fprintf(stderr, "not in both: %s and %s\n", here, there);
    assert(one && two);
    a = malloc(65536u);
    b = malloc(65536u);
    assert(a && b);
    here_size = fread(a, 1u, 65536u, one);
    there_size = fread(b, 1u, 65536u, two);
    assert(here_size < 65536u && here_size == there_size && !memcmp(a, b, here_size));
    assert(fclose(one) == 0 && fclose(two) == 0);
    free(a);
    free(b);
    ++tree->files;
    return true;
}

/* Every file of either folder is in the other with the same bytes. */
static void assert_same_tree(const char *here, const char *there, size_t files) {
    MemstickSameTree one = {here, there, 0u}, two = {there, here, 0u};
    assert(nk_platform_list_dir(here, memstick_same_entry, &one));
    assert(nk_platform_list_dir(there, memstick_same_entry, &two));
    assert(one.files == files && two.files == files);
}

static void memstick_old_save(const char *saves, const char *relative, const char *bytes,
                              uint32_t written) {
    char path[NK_MAX_PATH], folder[NK_MAX_PATH];
    const char sep = nk_platform_path_separator();
    memstick_fixture_path(path, saves, relative);
    for (char *at = path + strlen(saves) + 1u; *at; ++at) {
        if (*at == '/') *at = sep;
    }
    snprintf(folder, sizeof(folder), "%s", path);
    char *cut = strrchr(folder, sep);
    assert(cut);
    *cut = '\0';
    assert(nk_platform_mkdir_p(folder));
    memstick_write_aged_file(path, bytes, written);
}

/* One start's part in the first move, as nk_launch_start runs it: open, plan when there is none,
   copy up to `groups` groups (0: all of them, then the promotion). */
static NkMemstickSharedResult memstick_start(const char *saves, size_t groups, char error[512]) {
    NkMemstickPaths paths;
    NkFileLock lock;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    snprintf(error, 512u, "unset");
    NkMemstickSharedResult result = nk_memstick_open_shared(saves, NULL, NULL, error, 512u);
    if (result == NK_MEMSTICK_SHARED_NEEDS_PLAN) {
        NkMemstickSavePlan plan;
        assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
        result = nk_memstick_open_shared(saves, &plan, "test", error, 512u);
        nk_memstick_save_plan_free(&plan);
    }
    if (result == NK_MEMSTICK_SHARED_MOVING) {
        bool complete = false;
        NkMemstickCollisionResult copied = nk_memstick_savedata_move_resume(saves, groups,
                                                                            &complete);
        if (copied != NK_MEMSTICK_COLLISION_COPIED) {
            snprintf(error, 512u, "copy: %d", (int)copied);
            result = NK_MEMSTICK_SHARED_REFUSED;
        } else if (!groups) {
            assert(complete);
            result = nk_memstick_prepare_shared(saves, NULL, "test", error, 512u);
        }
    }
    nk_platform_file_lock_release(&lock);
    return result;
}

static void memstick_start_ready(const char *saves, const char *what) {
    char error[512];
    for (int start = 0; start < 2; ++start) {
        NkMemstickSharedResult result = memstick_start(saves, 0u, error);
        if (result != NK_MEMSTICK_SHARED_READY)
            fprintf(stderr, "%s, start %d: %s\n", what, start + 1, error);
        assert(result == NK_MEMSTICK_SHARED_READY);
        assert(memstick_record_state(saves) == (int)NK_MEMSTICK_STATE_READY);
    }
}

/* #5944: what a file manager leaves in the unfinished copy is set aside, at the top, between the
   saves and inside one, and the move goes on. Failing before: each of them was refused at every
   start, as a copy that differs from the plan. A planned file that differs is still refused. */
static void test_memstick_first_move_sets_strays_aside(const char *base) {
    puts("[LAUNCH_TEST] First move: a stray file in the unfinished copy is set aside");
    static const char *const strays[] = {
        "Memory Stick.moving/desktop.ini",
        "Memory Stick.moving/PSP/.directory",
        "Memory Stick.moving/PSP/SAVEDATA/.DS_Store",
        "Memory Stick.moving/PSP/SAVEDATA/New folder/NOTES.TXT",
        "Memory Stick.moving/PSP/SAVEDATA/ALPHA/.DS_Store",
        "Memory Stick.moving/PSP/SAVEDATA/ALPHA/SUB/desktop.ini",
        "Kept copies/TEST05101/PSP/SAVEDATA/ALPHA/.DS_Store",
    };
    /* All together, then each alone, first with the copy whole and then part way. */
    const size_t count = sizeof(strays) / sizeof(strays[0]);
    for (size_t round = 0; round <= 2u * count; ++round) {
        char saves[NK_MAX_PATH], here[NK_MAX_PATH], there[NK_MAX_PATH], name[64], error[512];
        snprintf(name, sizeof(name), "memstick-stray-%u", (unsigned)round);
        memstick_fixture_path(saves, base, name);
        memstick_old_save(saves, "TEST05101/PSP/SAVEDATA/ALPHA/DATA.BIN", "older", 1700000000u);
        memstick_old_save(saves, "TEST05102/PSP/SAVEDATA/ALPHA/DATA.BIN", "newer", 1700005000u);
        memstick_old_save(saves, "TEST05102/PSP/SAVEDATA/ALPHA/SUB/ICON.BIN", "icon", 1700005000u);
        memstick_old_save(saves, "TEST05102/PSP/SAVEDATA/BETA/DATA.BIN", "beta", 1700005000u);
        memstick_old_save(saves, "TEST05102/NOTE.BIN", "loose", 1700005000u);
        NkMemstickPaths paths;
        assert(nk_memstick_layout_paths(saves, &paths));
        /* The loose file is the first group and ALPHA the second. */
        assert(memstick_start(saves, round > count ? 2u : 3u, error) == NK_MEMSTICK_SHARED_MOVING);
        for (size_t i = 0; i < count; ++i) {
            if (round == 0u || (round - 1u) % count == i)
                memstick_old_save(saves, strays[i], strays[i], 1700009000u);
        }
        memstick_fixture_path(there, paths.staging, "PSP/SAVEDATA/ALPHA/DATA.BIN");
        if (round == 0u) {
            write_file_utf8(there, "NEWER");
            for (int start = 0; start < 2; ++start) {
                assert(memstick_start(saves, 0u, error) == NK_MEMSTICK_SHARED_REFUSED);
                assert_file_text(there, "NEWER");
                assert(nk_platform_path_missing(paths.stick));
            }
            write_file_utf8(there, "newer");
        }
        memstick_start_ready(saves, "strays");
        for (size_t i = 0; i < count; ++i) {
            if (round == 0u || (round - 1u) % count == i)
                memstick_find_aside(&paths, strays[i], strays[i]);
        }
        /* The stick is the second folder, which has the newer ALPHA; the older is kept. */
        memstick_fixture_path(here, saves, "TEST05102");
        assert_same_tree(here, paths.stick, 4u);
        memstick_fixture_path(here, saves, "TEST05101");
        memstick_fixture_path(there, paths.kept_copies, "TEST05101");
        assert_same_tree(here, there, 1u);
        assert(nk_platform_remove_tree(saves, NULL));
    }
}

/* An old save that changed since the plan no longer says what belongs to its copy: nothing in the
   copy is set aside then, and the move goes on when the old save is back. */
static void test_memstick_changed_save_sets_nothing_aside(const char *base) {
    puts("[LAUNCH_TEST] First move: a changed old save doesn't make its copy look stray");
    char saves[NK_MAX_PATH], old[NK_MAX_PATH], copied[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-changed-save");
    memstick_old_save(saves, "TEST05111/PSP/SAVEDATA/ALPHA/DATA.BIN", "data", 1700000000u);
    memstick_old_save(saves, "TEST05111/PSP/SAVEDATA/ALPHA/ICON.BIN", "icon", 1700000000u);
    memstick_old_save(saves, "TEST05111/PSP/SAVEDATA/BETA/DATA.BIN", "beta", 1700000000u);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(memstick_start(saves, 1u, error) == NK_MEMSTICK_SHARED_MOVING);
    memstick_fixture_path(old, saves, "TEST05111/PSP/SAVEDATA/ALPHA/ICON.BIN");
    memstick_fixture_path(copied, paths.staging, "PSP/SAVEDATA/ALPHA/ICON.BIN");
    assert_file_text(copied, "icon");
    assert(nk_remove_utf8(old) == 0);
    for (int start = 0; start < 2; ++start) {
        assert(memstick_start(saves, 0u, error) == NK_MEMSTICK_SHARED_REFUSED);
        if (nk_platform_path_missing(copied)) fprintf(stderr, "a copied file was set aside\n");
        assert_file_text(copied, "icon");
    }
    memstick_old_save(saves, "TEST05111/PSP/SAVEDATA/ALPHA/ICON.BIN", "icon", 1700000000u);
    memstick_start_ready(saves, "the old save is back");
    memstick_fixture_path(old, saves, "TEST05111");
    assert_same_tree(old, paths.stick, 3u);
}

/* #5944: a file in one game's old folder and a folder of that name in another's. The folder goes
   on the stick and the file to Kept copies. Failing before: both were planned for the stick, and
   the second could never be copied. */
static void test_memstick_first_move_keeps_a_clashing_file(const char *base) {
    puts("[LAUNCH_TEST] First move: a file and a folder of one name both survive");
    char saves[NK_MAX_PATH], here[NK_MAX_PATH], there[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-clash");
    memstick_old_save(saves, "TEST05201/Common", "a file", 1700009000u);
    memstick_old_save(saves, "TEST05201/PSP/SAVEDATA/ONE/DATA.BIN", "one", 1700000000u);
    memstick_old_save(saves, "TEST05202/COMMON/DEEP", "a deeper file", 1700000000u);
    memstick_old_save(saves, "TEST05202/COMMON-2/X.BIN", "sorts between", 1700000000u);
    memstick_old_save(saves, "TEST05203/COMMON/DEEP/DATA.BIN", "deepest", 1700000000u);
    /* A whole PSP folder in one game, and a file called PSP in others, twice the same. */
    memstick_old_save(saves, "TEST05204/PSP", "not a folder", 1700009000u);
    memstick_old_save(saves, "TEST05205/PSP", "not a folder", 1700009000u);
    memstick_old_save(saves, "TEST05206/PSP", "another", 1700009000u);
    /* The same path as a save folder in one game and a newer file in another: the save stays. */
    memstick_old_save(saves, "TEST05203/PSP/SAVEDATA/ONE", "file for a save", 1700009000u);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    /* Stopped after every group, so each checkpoint is read back too. */
    for (size_t steps = 0u; steps < 4u; ++steps)
        assert(memstick_start(saves, 1u, error) == NK_MEMSTICK_SHARED_MOVING);
    memstick_start_ready(saves, "file and folder of one name");

    static const char *const on_stick[][2] = {
        {"TEST05203/COMMON", "COMMON"}, {"TEST05202/COMMON-2", "COMMON-2"},
        {"TEST05201/PSP/SAVEDATA/ONE", "PSP/SAVEDATA/ONE"}};
    for (size_t i = 0; i < sizeof(on_stick) / sizeof(on_stick[0]); ++i) {
        memstick_fixture_path(here, saves, on_stick[i][0]);
        memstick_fixture_path(there, paths.stick, on_stick[i][1]);
        assert_same_tree(here, there, 1u);
    }
    static const char *const kept[][2] = {
        {"TEST05201/Common", "a file"}, {"TEST05202/COMMON/DEEP", "a deeper file"},
        {"TEST05204/PSP", "not a folder"}, {"TEST05206/PSP", "another"},
        {"TEST05203/PSP/SAVEDATA/ONE", "file for a save"}};
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); ++i) {
        memstick_fixture_path(here, saves, kept[i][0]);
        assert_file_text(here, kept[i][1]);
        memstick_fixture_path(there, paths.kept_copies, kept[i][0]);
        assert_file_text(there, kept[i][1]);
    }
    /* Each kept file is named with the folder whose copy the stick has there. */
    NkMemstickKeptCopy *copies = NULL;
    size_t count = 0u;
    assert(nk_memstick_first_move_kept(saves, &copies, &count) == NK_MEMSTICK_COLLISION_COPIED);
    assert(count == 6u);
    for (size_t i = 0; i < count; ++i) {
        const char *slot = !strcmp(copies[i].path, "Common") ||
                           !strcmp(copies[i].path, "COMMON/DEEP") ? "TEST05203" : "TEST05201";
        assert(!strcmp(copies[i].stick_slot, slot));
        /* The file two games had alike was kept once, and each of the two is told of it (#5946). */
        assert(!strcmp(copies[i].store_slot, !strcmp(copies[i].kept_slot, "TEST05205")
                                                 ? "TEST05204" : copies[i].kept_slot));
    }
    free(copies);
}

/* A damaged plan.json that puts nothing on the stick for a path is refused by name, unless that
   path is a file where the stick has a folder. Otherwise the move would finish without that save. */
static void test_memstick_plan_that_leaves_a_save_off_is_refused(const char *base) {
    puts("[LAUNCH_TEST] First move: a plan that leaves a save off the stick is refused");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], there[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-plan-off-stick");
    memstick_old_save(saves, "TEST05211/COMMON", "a file", 1700000000u);
    memstick_old_save(saves, "TEST05212/COMMON/X.BIN", "in a folder", 1700000000u);
    memstick_old_save(saves, "TEST05212/PSP/SAVEDATA/ONE/DATA.BIN", "one", 1700000000u);
    NkMemstickPaths paths;
    NkFileLock lock;
    NkMemstickSavePlan plan;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(plan.unit_count == 3u && plan.units[0].decision == NK_MEMSTICK_PLAN_KEEP);
    assert(nk_memstick_open_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_MOVING);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);

    /* A row ends with its kind, homebrew mark, decision and own index. */
    memstick_fixture_path(path, paths.migration, "psp-savedata/plan.json");
    char *frozen = read_text_file(path);
    assert(frozen);
    for (unsigned row = 1u; row < 3u; ++row) {
        char staged[32];
        snprintf(staged, sizeof(staged), ",false,%d,%u]", (int)NK_MEMSTICK_PLAN_STAGE, row);
        char *at = strstr(frozen, staged);
        assert(at);
        at += strlen(",false,");
        *at = (char)('0' + (int)NK_MEMSTICK_PLAN_KEEP);
        write_file_utf8(path, frozen);
        NkMemstickSharedResult result = memstick_start(saves, 0u, error);
        if (result != NK_MEMSTICK_SHARED_REFUSED)
            fprintf(stderr, "row %u kept off the stick was accepted\n", row);
        assert(result == NK_MEMSTICK_SHARED_REFUSED);
        assert(strcmp(error, "MIGRATION_JOURNAL_DAMAGED") == 0);
        assert(nk_platform_path_missing(paths.staging) && nk_platform_path_missing(paths.stick));
        *at = (char)('0' + (int)NK_MEMSTICK_PLAN_STAGE);
    }
    write_file_utf8(path, frozen);
    free(frozen);
    memstick_start_ready(saves, "the plan as it was written");
    memstick_fixture_path(path, saves, "TEST05212");
    assert_same_tree(path, paths.stick, 2u);
    memstick_fixture_path(there, paths.kept_copies, "TEST05211/COMMON");
    assert_file_text(there, "a file");
}

/* #5944: the first try made its folder and could not write its plan (a full disk). Start without
   these saves still works then. Failing before: it was refused, as if the move had begun. */
static void test_memstick_leave_out_after_an_unwritten_plan(const char *base) {
    puts("[LAUNCH_TEST] Start without these saves: a first try that wrote no plan");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], left[NK_MAX_PATH], there[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-unwritten-plan");
    memstick_old_save(saves, "TEST05301/PSP/SAVEDATA/SAVE/DATA.BIN", "save", 1700000000u);
    memstick_old_save(saves, "TEST05302", "not a folder", 1700000000u);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    memstick_fixture_path(path, paths.migration, "psp-savedata/unit-0123456789abcdef");
    assert(nk_platform_mkdir_p(path));
    assert(memstick_start(saves, 0u, error) == NK_MEMSTICK_SHARED_REFUSED);
    assert(strstr(error, "MIGRATION_SOURCE_UNREADABLE"));

    const char *const slots[] = {"TEST05302"};
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickLayoutResult left_out = nk_memstick_leave_out_sources(
        saves, slots, 1u, "MIGRATION_SOURCE_UNREADABLE", "test", error, sizeof(error));
    nk_platform_file_lock_release(&lock);
    if (left_out != NK_MEMSTICK_LAYOUT_OK) fprintf(stderr, "leave out: %s\n", error);
    assert(left_out == NK_MEMSTICK_LAYOUT_OK);
    memstick_start_ready(saves, "after an unwritten plan");
    memstick_fixture_path(path, saves, "TEST05301");
    assert_same_tree(path, paths.stick, 1u);
    memstick_fixture_path(left, saves, "TEST05302");
    assert_file_text(left, "not a folder");
    memstick_fixture_path(there, paths.stick, "TEST05302");
    assert(nk_platform_path_missing(there));
}

/* #5944: a folder left out as ULUS10041 is there later as ulus10041, on a file system that tells
   them apart too. Failing before: the stick was in place and its record refused the new spelling,
   at every start. */
static void test_memstick_left_out_folder_in_another_case(const char *base) {
    puts("[LAUNCH_TEST] First move: a left-out folder that comes back in another case");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], left[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-left-out-case");
    memstick_old_save(saves, "ULUS10041", "not a folder", 1700000000u);
    const char *const slots[] = {"ULUS10041"};
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_leave_out_sources(saves, slots, 1u, "MIGRATION_SOURCE_UNREADABLE", "test",
                                         error, sizeof(error)) == NK_MEMSTICK_LAYOUT_OK);
    nk_platform_file_lock_release(&lock);
    memstick_fixture_path(left, saves, "ULUS10041");
    assert(nk_remove_utf8(left) == 0);
    memstick_old_save(saves, "ulus10041/PSP/SAVEDATA/ULUS10041A/DATA.BIN", "back", 1700000000u);
    memstick_start_ready(saves, "left out in another case");
    memstick_fixture_path(path, saves, "ulus10041");
    assert_same_tree(path, paths.stick, 1u);
    NkMemstickLayout layout;
    assert(nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(layout.source_count == 1u && !strcmp(layout.sources[0].slot, "ulus10041") &&
           layout.sources[0].status == NK_MEMSTICK_SOURCE_MOVED);
    nk_memstick_layout_free(&layout);
}

/* #5944: the PC goes off in the middle of a copy. The part it left in .nakagawa-migration goes at
   the next start, unless it holds something no old folder has. Failing before: it stayed. */
static void test_memstick_first_move_clears_a_cut_off_copy(const char *base) {
    puts("[LAUNCH_TEST] First move: what a cut-off copy left is cleared, and only that");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-cut-off");
    memstick_old_save(saves, "TEST05401/PSP/SAVEDATA/SAVE/DATA.BIN", "a whole save", 1700000000u);
    memstick_old_save(saves, "TEST05401/PSP/SAVEDATA/SAVE/SUB/ICON.BIN", "icon", 1700000000u);
    memstick_old_save(saves, "TEST05401/LOOSE.BIN", "a loose file", 1700000000u);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(memstick_start(saves, 1u, error) == NK_MEMSTICK_SHARED_MOVING);
    static const struct {
        const char *file;
        const char *text;
        bool stays;
    } parts[] = {
        {"unit-0000000000000001/DATA.BIN", "a whole", false},
        {"unit-0000000000000001/SUB/ICON.BIN", "", false},
        {"unit-0000000000000002/contents", "a loose", false},
        {"unit-0000000000000003/DATA.BIN", "a later save", true},
        {"unit-0000000000000004/DATA.BIN", "a whole save, and more", true},
        {"unit-0000000000000005/contents", "somebody's file", true},
        {"unit-0000000000000006/OTHER.BIN", "a whole", true},
        {"unit-7/DATA.BIN", "a whole", true},
        {"elsewhere/DATA.BIN", "a whole", true},
    };
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i)
        memstick_old_save(paths.migration, parts[i].file, parts[i].text, 1700000000u);
    memstick_fixture_path(path, paths.migration, "unit-0000000000000008");
    assert(nk_platform_mkdir_p(path));
    memstick_start_ready(saves, "after a cut-off copy");
    assert(nk_platform_path_missing(path));
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        memstick_fixture_path(path, paths.migration, parts[i].file);
        if (parts[i].stays) assert_file_text(path, parts[i].text);
        else assert(nk_platform_path_missing(path));
    }
    memstick_fixture_path(path, paths.migration, "unit-0000000000000001");
    assert(nk_platform_path_missing(path));
    memstick_fixture_path(path, saves, "TEST05401");
    assert_same_tree(path, paths.stick, 3u);
}

/* A stock plan may name as many sources as a layout record may, NK_MEMSTICK_LAYOUT_MAX_SOURCES,
   and a plan that can be made can be resumed: its rescan passes every source back in. */
static void test_memstick_stock_plan_source_limit(const char *base) {
    puts("[LAUNCH_TEST] A stock plan at the source limit is made, resumed and promoted");
    const size_t most = NK_MEMSTICK_LAYOUT_MAX_SOURCES;
    char (*names)[16] = calloc(most + 1u, sizeof(*names));
    NkMemstickPlanInput *inputs = calloc(most + 1u, sizeof(*inputs));
    assert(names && inputs);
    for (size_t i = 0; i <= most; ++i) {
        snprintf(names[i], sizeof(names[i]), "LIMIT%05u", (unsigned)i);
        inputs[i].slot = names[i];
    }
    char saves[NK_MAX_PATH], file[NK_MAX_PATH], path[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "memstick-source-limit");
    memstick_one_legacy_save(saves, names[0], "legacy save", file);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkMemstickSavePlan plan;

    /* One more than the limit, either given or by adding "unidentified", is refused. */
    assert(!nk_memstick_plan_stock_legacy(saves, inputs, most + 1u, NULL, 0u, &plan));
    assert(!nk_memstick_plan_stock_legacy(saves, inputs, most, NULL, 0u, &plan));
    /* Exactly the limit when the inputs already name "unidentified". */
    snprintf(names[most - 1u], sizeof(names[most - 1u]), "unidentified");
    assert(nk_memstick_plan_stock_legacy(saves, inputs, most, NULL, 0u, &plan));
    assert(plan.source_count == most && plan.unit_count == 1u);
    nk_memstick_save_plan_free(&plan);
    /* Exactly the limit when "unidentified" is the one added. */
    assert(nk_memstick_plan_stock_legacy(saves, inputs, most - 1u, NULL, 0u, &plan));
    assert(plan.source_count == most && plan.unit_count == 1u);

    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    NkMemstickSharedResult moved = nk_memstick_prepare_shared(saves, &plan, "test", error,
                                                              sizeof(error));
    if (moved != NK_MEMSTICK_SHARED_READY) fprintf(stderr, "source limit: %s\n", error);
    assert(moved == NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    assert(memstick_record_state(saves) == (int)NK_MEMSTICK_STATE_READY);
    memstick_fixture_path(path, paths.stick, "PSP/SAVEDATA/SAVE/DATA.BIN");
    assert_file_text(path, "legacy save");
    assert_file_text(file, "legacy save");
    free(inputs);
    free(names);
}

static void test_memstick_layout(const char *base, char sep) {
    printf("[LAUNCH_TEST] Shared Memory Stick layout and record\n");
    fflush(stdout);
    char saves[700], expected[900], err[1024];

    /* Every name of the layout is built in the saves folder. */
    snprintf(saves, sizeof(saves), "%s%cmemstick-layout%csaves", base, sep, sep);
    assert(nk_platform_mkdir_p(saves));
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(strcmp(paths.saves, saves) == 0);
    snprintf(expected, sizeof(expected), "%s%cMemory Stick", saves, sep);
    assert(strcmp(paths.stick, expected) == 0);
    snprintf(expected, sizeof(expected), "%s%cMemory Stick.moving", saves, sep);
    assert(strcmp(paths.staging, expected) == 0);
    snprintf(expected, sizeof(expected), "%s%cnakagawa-saves.json", saves, sep);
    assert(strcmp(paths.record, expected) == 0);
    snprintf(expected, sizeof(expected), "%s%cnakagawa-saves.json.tmp", saves, sep);
    assert(strcmp(paths.record_temp, expected) == 0);
    snprintf(expected, sizeof(expected), "%s%c.nakagawa-migration", saves, sep);
    assert(strcmp(paths.migration, expected) == 0);
    snprintf(expected, sizeof(expected), "%s%cKept copies", saves, sep);
    assert(strcmp(paths.kept_copies, expected) == 0);
    snprintf(expected, sizeof(expected), "%s%c.nakagawa-stick.lock", saves, sep);
    assert(strcmp(paths.lock, expected) == 0);
    snprintf(expected, sizeof(expected), "%s%c.nakagawa-claims", saves, sep);
    assert(strcmp(paths.claims, expected) == 0);
    NkMemstickPaths refused;
    assert(!nk_memstick_layout_paths("", &refused) && refused.stick[0] == '\0');
    assert(!nk_memstick_layout_paths(NULL, &refused));
    {
        char long_root[NK_MAX_PATH];
        memset(long_root, 'a', sizeof(long_root) - 16u);
        long_root[sizeof(long_root) - 16u] = '\0';
        assert(!nk_memstick_layout_paths(long_root, &refused) && refused.saves[0] == '\0');
    }

    /* The layout's own names are never an old per-game folder, in any case. */
    assert(nk_memstick_layout_is_reserved_name("Memory Stick"));
    assert(nk_memstick_layout_is_reserved_name("memory stick"));
    assert(nk_memstick_layout_is_reserved_name("MEMORY STICK.MOVING"));
    assert(nk_memstick_layout_is_reserved_name("Nakagawa-Saves.json"));
    assert(nk_memstick_layout_is_reserved_name("nakagawa-saves.json.tmp"));
    assert(nk_memstick_layout_is_reserved_name(".nakagawa-migration"));
    assert(nk_memstick_layout_is_reserved_name("kept copies"));
    assert(nk_memstick_layout_is_reserved_name(".nakagawa-stick.lock"));
    assert(nk_memstick_layout_is_reserved_name(".nakagawa-claims"));
    assert(!nk_memstick_layout_is_reserved_name("ULUS99999"));
    assert(!nk_memstick_layout_is_reserved_name("XABC12345"));
    assert(!nk_memstick_layout_is_reserved_name("unidentified"));
    assert(!nk_memstick_layout_is_reserved_name("Memory Stick2"));
    assert(!nk_memstick_layout_is_reserved_name(NULL));

    /* The stick follows NK_PATH_SAVES: the platform's folder, and a data-root override's
       (portable mode, --user-data-root). */
    {
        char platform_saves[NK_MAX_PATH];
        assert(nk_platform_resolve_path(NK_PATH_SAVES, platform_saves, sizeof(platform_saves)));
        NkMemstickPaths resolved;
        assert(nk_memstick_layout_resolve_paths(&resolved));
        assert(strcmp(resolved.saves, platform_saves) == 0);
        snprintf(expected, sizeof(expected), "%s%cMemory Stick", platform_saves, sep);
        assert(strcmp(resolved.stick, expected) == 0);
#if defined(_WIN32) || defined(_WIN64)
        /* Windows: %LOCALAPPDATA%\Nakagawa\saves\Memory Stick (the isolation sets it). */
        const char *local = getenv("LOCALAPPDATA");
        assert(local && local[0]);
        snprintf(expected, sizeof(expected), "%s\\Nakagawa\\saves\\Memory Stick", local);
        assert(strcmp(resolved.stick, expected) == 0);
#elif defined(__ANDROID__)
        const char *android = getenv("NK_ANDROID_DATA_DIR");
        assert(android && android[0]);
        snprintf(expected, sizeof(expected), "%s/saves/Memory Stick", android);
        assert(strcmp(resolved.stick, expected) == 0);
#endif
        char portable[700];
        snprintf(portable, sizeof(portable), "%s%cportable%cdata", base, sep, sep);
        assert(nk_platform_set_app_data_dir_override(portable));
        assert(nk_memstick_layout_resolve_paths(&resolved));
        assert(nk_platform_set_app_data_dir_override(NULL));
        snprintf(expected, sizeof(expected), "%s%csaves%cMemory Stick", portable, sep, sep);
        assert(strcmp(resolved.stick, expected) == 0);
        snprintf(expected, sizeof(expected), "%s%csaves%cnakagawa-saves.json", portable, sep,
                 sep);
        assert(strcmp(resolved.record, expected) == 0);
        /* Resolving creates nothing. */
        assert(!nk_platform_dir_exists(portable));
    }

    /* No record yet: the move has never run. */
    NkMemstickLayout layout;
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_ABSENT);
    assert(strstr(err, "SAVES_LAYOUT_ABSENT") != NULL);
    assert(layout.sources == NULL && layout.schema_version == 0);
    /* A stick without its record (#5943) is not "the move has never run". */
    assert(nk_platform_mkdir_p(paths.stick));
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) ==
           NK_MEMSTICK_LAYOUT_RECORD_MISSING);
    assert(strstr(err, "SAVES_LAYOUT_RECORD_MISSING") != NULL && layout.sources == NULL);
#if !defined(_WIN32) && !defined(_WIN64)
    /* A record that is there but can't be followed or read is not missing. */
    assert(symlink("nowhere", paths.record) == 0);
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_IO);
    assert(unlink(paths.record) == 0);
#endif
    assert(nk_platform_remove_empty_dir(paths.stick));
    /* Nor is a folder that has lost both, once the first move put a stick in place (#5943). A
       journal that never got that far says nothing of one. */
    {
        char journal[NK_MAX_PATH], file[NK_MAX_PATH];
        memstick_fixture_path(journal, paths.migration, "psp-savedata");
        assert(nk_platform_mkdir_p(journal));
        memstick_fixture_path(file, journal, "plan.json");
        write_file_utf8(file, "{}");
        assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_ABSENT);
        memstick_fixture_path(file, journal, "promotion.json");
        write_file_utf8(file, "{}");
        assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_RECORD_MISSING);
        assert(strstr(err, "SAVES_LAYOUT_RECORD_MISSING") != NULL && strstr(err, file) != NULL);
        assert(nk_platform_remove_tree(paths.migration, NULL));
    }
    /* A record that says "ready" needs its stick; the record itself may still be replaced. */
    assert(nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_READY, "0.1.0"));
    assert(nk_memstick_layout_write(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    assert(nk_memstick_layout_write(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) ==
           NK_MEMSTICK_LAYOUT_STICK_MISSING);
    assert(strstr(err, "SAVES_LAYOUT_STICK_MISSING") != NULL && strstr(err, paths.stick) != NULL);
    assert(layout.sources == NULL && layout.schema_version == 0);
    assert(nk_platform_mkdir_p(paths.stick));
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    assert(layout.state == NK_MEMSTICK_STATE_READY);
    nk_memstick_layout_free(&layout);
    assert(nk_platform_remove_empty_dir(paths.stick) && nk_remove_utf8(paths.record) == 0);

    /* A record round-trips byte for byte, through a temporary sibling that does not stay. */
    memstick_layout_sample(&layout);
    assert(nk_memstick_layout_write(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    assert(layout.sources == NULL && layout.source_count == 0u);
    assert_file_text(paths.record, k_memstick_sample_record);
    assert(!nk_platform_file_exists(paths.record_temp));
    assert(!nk_platform_dir_exists(paths.stick));  /* the record makes no stick */
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    assert(layout.schema_version == 1 && layout.state == NK_MEMSTICK_STATE_MOVING);
    assert(strcmp(layout.written_by, "0.1.0") == 0);
    assert(layout.source_count == 3u);
    assert(strcmp(layout.sources[0].slot, "ULUS99999") == 0);
    assert(layout.sources[0].status == NK_MEMSTICK_SOURCE_MOVED);
    assert(strcmp(layout.sources[0].record, ".nakagawa-migration/ULUS99999.json") == 0);
    assert(layout.sources[0].reason[0] == '\0');
    const NkMemstickSource *pending = nk_memstick_layout_find_source(&layout, "XABC12345");
    assert(pending && pending->status == NK_MEMSTICK_SOURCE_PENDING);
    assert(strcmp(pending->reason, "MIGRATION_SOURCE_UNREADABLE") == 0 && !pending->record[0]);
    assert(!nk_memstick_layout_find_source(&layout, "xabc12345"));

    /* A source replaced in place keeps its position; the state moves to ready, as the first move
       has it once the stick is in place. */
    assert(nk_platform_mkdir_p(paths.stick));
    assert(nk_memstick_layout_put_source(&layout, "XABC12345", NK_MEMSTICK_SOURCE_MOVED,
                                         ".nakagawa-migration/XABC12345.json", NULL, err,
                                         sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    layout.state = NK_MEMSTICK_STATE_READY;
    assert(layout.source_count == 3u && strcmp(layout.sources[1].slot, "XABC12345") == 0);
    assert(nk_memstick_layout_write(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    nk_memstick_layout_free(&layout);
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    assert(layout.state == NK_MEMSTICK_STATE_READY);
    assert(layout.sources[1].status == NK_MEMSTICK_SOURCE_MOVED);
    assert(strcmp(layout.sources[1].record, ".nakagawa-migration/XABC12345.json") == 0);

    /* What a source must hold; a refusal leaves the layout as it was. */
    {
        static const struct {
            const char *slot;
            NkMemstickSourceStatus status;
            const char *record;
            const char *reason;
        } refused_sources[] = {
            {"ULJS00001", NK_MEMSTICK_SOURCE_MOVED, NULL, NULL},
            {"ULJS00001", NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE, "", NULL},
            {"ULJS00001", NK_MEMSTICK_SOURCE_PENDING, NULL, ""},
            {"ULJS00001", NK_MEMSTICK_SOURCE_PENDING, NULL, "not a code"},
            {"ULJS00001", NK_MEMSTICK_SOURCE_NOT_A_SLOT, ".nakagawa-migration/x.json", NULL},
            {"ULJS00001", NK_MEMSTICK_SOURCE_MOVED, "../escape.json", NULL},
            {"ULJS00001", NK_MEMSTICK_SOURCE_MOVED, ".nakagawa-migration/../escape.json", NULL},
            {"ULJS00001", NK_MEMSTICK_SOURCE_MOVED, ".nakagawa-migration/", NULL},
            {"ULJS00001", NK_MEMSTICK_SOURCE_MOVED, ".nakagawa-migration\\x.json", NULL},
            {"", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"..", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"a/b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"a\\b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"tab\there", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"\xff\xfe", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"Memory Stick", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"KEPT COPIES", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"ULJS00001", (NkMemstickSourceStatus)99, NULL, NULL},
            /* Names Windows cannot make, refused on every platform so a record stays portable:
               a forbidden character, a control byte, a trailing dot or space, a device name. */
            {"a:b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"a<b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"a>b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"a|b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"a?b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"a*b", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"my \"saves\"", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"\x01start", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"end\x1f", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"del\x7f", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"ULUS99999.", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"ULUS99999 ", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {".", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"CON", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"prn", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"Aux", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"nul.txt", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"NUL .tar.gz", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"COM1", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"com9.log", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"LPT1", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
            {"lpt9.dat", NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL},
        };
        for (size_t i = 0; i < sizeof(refused_sources) / sizeof(refused_sources[0]); ++i) {
            err[0] = '\0';
            assert(nk_memstick_layout_put_source(&layout, refused_sources[i].slot,
                                                 refused_sources[i].status,
                                                 refused_sources[i].record,
                                                 refused_sources[i].reason, err, sizeof(err)) ==
                   NK_MEMSTICK_LAYOUT_INVALID);
            assert(err[0]);
            assert(layout.source_count == 3u);
        }
        assert(!nk_memstick_layout_find_source(&layout, "ULJS00001"));
        /* Names near those classes are folders on every platform. */
        static const char *const portable_slots[] = {
            "CONSOLE", "COM10", "COM0", "LPT", "NULL.txt", "a.b", ".hidden", " lead", "x-con"};
        for (size_t i = 0; i < sizeof(portable_slots) / sizeof(portable_slots[0]); ++i) {
            NkMemstickLayout one;
            assert(nk_memstick_layout_init(&one, NK_MEMSTICK_STATE_READY, "0.1.0"));
            assert(nk_memstick_layout_put_source(&one, portable_slots[i],
                                                 NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL, err,
                                                 sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
            nk_memstick_layout_free(&one);
        }
        /* A slot in another ASCII case is the same folder on NTFS and APFS: refused by name, and
           the layout keeps its own. */
        err[0] = '\0';
        assert(nk_memstick_layout_put_source(&layout, "ulus99999", NK_MEMSTICK_SOURCE_NOT_A_SLOT,
                                             NULL, NULL, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_INVALID);
        assert(strstr(err, "ulus99999") && strstr(err, "ULUS99999") &&
               strstr(err, "another case"));
        assert(layout.source_count == 3u && strcmp(layout.sources[0].slot, "ULUS99999") == 0 &&
               layout.sources[0].status == NK_MEMSTICK_SOURCE_MOVED);
        /* A layout that holds both anyway is refused when it is formatted or written. */
        {
            NkMemstickLayout twice;
            memstick_layout_sample(&twice);
            strcpy(twice.sources[2].slot, "ulus99999");
            char *text = NULL;
            err[0] = '\0';
            assert(nk_memstick_layout_format(&twice, &text, NULL, err, sizeof(err)) ==
                   NK_MEMSTICK_LAYOUT_INVALID && text == NULL);
            assert(strstr(err, "ulus99999 is listed twice") != NULL);
            nk_memstick_layout_free(&twice);
        }
        NkMemstickLayout bad;
        assert(!nk_memstick_layout_init(&bad, NK_MEMSTICK_STATE_READY, ""));
        assert(!nk_memstick_layout_init(&bad, NK_MEMSTICK_STATE_READY, "0.1.0\n"));
        assert(!nk_memstick_layout_init(&bad, (NkMemstickState)7, "0.1.0"));
        assert(bad.schema_version == 0 && bad.sources == NULL);
    }
    /* A quote or a backslash in written_by is escaped and reads back as itself; a name that is
       not ASCII is kept as its UTF-8 bytes. */
    snprintf(layout.written_by, sizeof(layout.written_by), "0.1.0 \"dev\" \\");
    assert(nk_memstick_layout_put_source(&layout, k_memstick_kana_slot,
                                         NK_MEMSTICK_SOURCE_NOT_A_SLOT, NULL, NULL, err,
                                         sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    {
        char *text = NULL;
        size_t length = 0u;
        assert(nk_memstick_layout_format(&layout, &text, &length, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_OK);
        assert(text && length == strlen(text));
        assert(strstr(text, "\"written_by\": \"0.1.0 \\\"dev\\\" \\\\\",\n"));
        NkMemstickLayout again;
        assert(nk_memstick_layout_parse(text, length, &again, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_OK);
        assert(again.source_count == 4u);
        assert(strcmp(again.written_by, "0.1.0 \"dev\" \\") == 0);
        assert(nk_memstick_layout_find_source(&again, k_memstick_kana_slot));
        nk_memstick_layout_free(&again);
        free(text);
    }
    nk_memstick_layout_free(&layout);

    /* An empty layout formats as an empty list and reads back. */
    {
        NkMemstickLayout empty;
        assert(nk_memstick_layout_init(&empty, NK_MEMSTICK_STATE_READY, "0.1.0-dev"));
        char *text = NULL;
        assert(nk_memstick_layout_format(&empty, &text, NULL, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_OK);
        assert(strstr(text, "\"sources\": []\n}\n") != NULL);
        memstick_expect_parse(text, NK_MEMSTICK_LAYOUT_OK);
        free(text);
        nk_memstick_layout_free(&empty);
        empty.schema_version = 2;
        assert(nk_memstick_layout_format(&empty, &text, NULL, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_INVALID && text == NULL);
        assert(nk_memstick_layout_write(saves, &empty, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_INVALID);
        assert(strstr(err, "SAVES_LAYOUT_INVALID") != NULL);
    }

    /* A newer record is SAVES_LAYOUT_NEWER whatever else it holds. */
    memstick_expect_parse("{\"schema_version\": 2}", NK_MEMSTICK_LAYOUT_NEWER);
    memstick_expect_parse("{\"schema_version\": 2, \"layout\": \"per-volume\", \"stick\": 7}",
                          NK_MEMSTICK_LAYOUT_NEWER);
    memstick_expect_parse("{\"schema_version\": 9223372036854775807}", NK_MEMSTICK_LAYOUT_NEWER);
    /* Members a version-1 reader does not know are skipped. */
    memstick_expect_parse("{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", "
                          "\"stick\": \"Memory Stick\", \"state\": \"ready\", "
                          "\"written_by\": \"0.1.1\", \"note\": {\"a\": [1]}, \"sources\": "
                          "[{\"slot\": \"ULUS99999\", \"status\": \"moved\", \"record\": "
                          "\".nakagawa-migration/ULUS99999.json\", \"bytes\": 12}]}",
                          NK_MEMSTICK_LAYOUT_OK);
    /* Anything else that is not a version-1 record is damaged. */
    {
        static const char *const damaged[] = {
            "",
            "not json",
            "[1]",
            "{}",
            "{\"schema_version\": \"1\"}",
            "{\"schema_version\": 1.5}",
            "{\"schema_version\": 0}",
            "{\"schema_version\": -3}",
            "{\"schema_version\": 1, \"schema_version\": 2}",
            "{\"schema_version\": 1}",
            "{\"schema_version\": 1, \"layout\": \"per-game\", \"stick\": \"Memory Stick\", "
            "\"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": []}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": \"ms0\", "
            "\"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": []}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"done\", \"written_by\": \"0.1.0\", \"sources\": []}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"\", \"sources\": []}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\"}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"state\": \"moving\", \"written_by\": "
            "\"0.1.0\", \"sources\": []}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": {}}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[\"ULUS99999\"]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"XABC12345\", \"status\": \"pending\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"XABC12345\", \"status\": \"gone\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"A\", \"status\": \"not-a-slot\"}, "
            "{\"slot\": \"A\", \"status\": \"not-a-slot\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"ulus99999\", \"status\": \"not-a-slot\"}, "
            "{\"slot\": \"ULUS99999\", \"status\": \"not-a-slot\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"COM1\", \"status\": \"not-a-slot\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"../up\", \"status\": \"not-a-slot\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"Memory Stick\", \"status\": \"not-a-slot\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"ULUS99999\", \"status\": \"moved\", \"record\": \"../x.json\"}]}",
            "{\"schema_version\": 1, \"layout\": \"shared-memory-stick\", \"stick\": "
            "\"Memory Stick\", \"state\": \"ready\", \"written_by\": \"0.1.0\", \"sources\": "
            "[{\"slot\": \"ULUS99999\", \"status\": \"moved\", \"record\": 3}]}",
        };
        for (size_t i = 0; i < sizeof(damaged) / sizeof(damaged[0]); ++i) {
            memstick_expect_parse(damaged[i], NK_MEMSTICK_LAYOUT_DAMAGED);
        }
    }

    /* A newer or damaged record on the disk stops the write, and nothing changes. */
    memstick_expect_write_refused(&paths, "{\"schema_version\": 2, \"layout\": \"next\"}\n",
                                  NK_MEMSTICK_LAYOUT_NEWER);
    memstick_expect_write_refused(&paths, "{\"schema_version\": 1, \"layout\": \"shared-",
                                  NK_MEMSTICK_LAYOUT_DAMAGED);
    memstick_expect_write_refused(&paths, "", NK_MEMSTICK_LAYOUT_DAMAGED);

    /* Every length bound of the record: the largest value reads; one more is refused by name as
       damaged, and the record is kept byte for byte. */
    {
        NkMemstickLayout bound;
        char *text = memstick_bound_record(NK_MEMSTICK_SLOT_MAX_BYTES,
                                           NK_MEMSTICK_REASON_MAX_BYTES,
                                           NK_MEMSTICK_WRITTEN_BY_MAX_BYTES);
        memstick_expect_read_ok(&paths, text, &bound);
        assert(bound.source_count == 1u);
        assert(strlen(bound.sources[0].slot) == NK_MEMSTICK_SLOT_MAX_BYTES);
        assert(strlen(bound.sources[0].reason) == NK_MEMSTICK_REASON_MAX_BYTES);
        assert(strlen(bound.written_by) == NK_MEMSTICK_WRITTEN_BY_MAX_BYTES);
        nk_memstick_layout_free(&bound);
        free(text);

        text = memstick_bound_record(NK_MEMSTICK_SLOT_MAX_BYTES + 1u,
                                     NK_MEMSTICK_REASON_MAX_BYTES,
                                     NK_MEMSTICK_WRITTEN_BY_MAX_BYTES);
        memstick_expect_write_refused_because(&paths, text, NK_MEMSTICK_LAYOUT_DAMAGED,
                                              "slot is not a folder name the record can hold");
        free(text);
        text = memstick_bound_record(9u, NK_MEMSTICK_REASON_MAX_BYTES + 1u,
                                     NK_MEMSTICK_WRITTEN_BY_MAX_BYTES);
        memstick_expect_write_refused_because(&paths, text, NK_MEMSTICK_LAYOUT_DAMAGED,
                                              "has a reason that is not a named code");
        free(text);
        text = memstick_bound_record(9u, NK_MEMSTICK_REASON_MAX_BYTES,
                                     NK_MEMSTICK_WRITTEN_BY_MAX_BYTES + 1u);
        memstick_expect_write_refused_because(&paths, text, NK_MEMSTICK_LAYOUT_DAMAGED,
                                              "written_by is not 1 to 63 printable ASCII");
        free(text);

        text = memstick_many_sources_record(NK_MEMSTICK_LAYOUT_MAX_SOURCES);
        memstick_expect_read_ok(&paths, text, &bound);
        assert(bound.source_count == NK_MEMSTICK_LAYOUT_MAX_SOURCES);
        nk_memstick_layout_free(&bound);
        free(text);
        text = memstick_many_sources_record(NK_MEMSTICK_LAYOUT_MAX_SOURCES + 1u);
        memstick_expect_write_refused_because(&paths, text, NK_MEMSTICK_LAYOUT_DAMAGED,
                                              "it lists more than 16384 sources");
        free(text);

        /* The pinned record, padded with spaces to the byte bound, and one byte past it. */
        size_t sample = strlen(k_memstick_sample_record);
        text = (char *)malloc(NK_MEMSTICK_LAYOUT_MAX_BYTES + 2u);
        assert(text);
        memcpy(text, k_memstick_sample_record, sample);
        memset(text + sample, ' ', NK_MEMSTICK_LAYOUT_MAX_BYTES - sample);
        text[NK_MEMSTICK_LAYOUT_MAX_BYTES] = '\0';
        memstick_expect_read_ok(&paths, text, &bound);
        assert(bound.source_count == 3u);
        nk_memstick_layout_free(&bound);
        text[NK_MEMSTICK_LAYOUT_MAX_BYTES] = ' ';
        text[NK_MEMSTICK_LAYOUT_MAX_BYTES + 1u] = '\0';
        memstick_expect_write_refused_because(&paths, text, NK_MEMSTICK_LAYOUT_DAMAGED,
                                              "it is larger than 16777216 bytes");
        free(text);
    }

    /* A folder where the record belongs is damaged, and kept. */
    assert(nk_remove_utf8(paths.record) == 0);
    assert(nk_platform_mkdir_p(paths.record));
    assert(nk_memstick_layout_read(saves, &layout, err, sizeof(err)) ==
           NK_MEMSTICK_LAYOUT_DAMAGED);
    memstick_layout_sample(&layout);
    assert(nk_memstick_layout_write(saves, &layout, err, sizeof(err)) ==
           NK_MEMSTICK_LAYOUT_DAMAGED);
    assert(nk_platform_dir_exists(paths.record));
    assert(nk_platform_remove_empty_dir(paths.record));

    /* A write that cannot make its temporary file leaves the record as it was. */
    assert(nk_memstick_layout_write(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_OK);
    assert(nk_platform_mkdir_p(paths.record_temp));
    assert(nk_memstick_layout_put_source(&layout, "ULJS00002", NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE,
                                         NULL, "MIGRATION_SOURCE_CHANGING", err, sizeof(err)) ==
           NK_MEMSTICK_LAYOUT_OK);
    assert(nk_memstick_layout_write(saves, &layout, err, sizeof(err)) == NK_MEMSTICK_LAYOUT_IO);
    assert(strstr(err, "SAVES_LAYOUT_IO") != NULL);
    assert_file_text(paths.record, k_memstick_sample_record);
    assert(nk_platform_remove_empty_dir(paths.record_temp));
    nk_memstick_layout_free(&layout);

    /* A missing saves folder cannot be written to. */
    {
        char missing[800];
        snprintf(missing, sizeof(missing), "%s%cno-such-saves", saves, sep);
        memstick_layout_sample(&layout);
        assert(nk_memstick_layout_write(missing, &layout, err, sizeof(err)) ==
               NK_MEMSTICK_LAYOUT_IO);
        assert(!nk_platform_dir_exists(missing));
        nk_memstick_layout_free(&layout);
    }
    assert(nk_memstick_layout_read(NULL, &layout, err, sizeof(err)) ==
           NK_MEMSTICK_LAYOUT_INVALID);
    assert(strcmp(nk_memstick_layout_result_code((NkMemstickLayoutResult)42),
                  "SAVES_LAYOUT_INVALID") == 0);
    nk_memstick_layout_free(NULL);
}

static void test_developer_executable_path_fit(const char *base, const char *iso_path) {
    static NkLaunchSession session;
    NkGameEntry game;
    char absolute_base[NK_MAX_PATH], container[NK_MAX_PATH], root[NK_MAX_PATH];
    char build_directory[NK_MAX_PATH + 20], fitting_path[NK_MAX_PATH + 40];
    char overlong_path[NK_MAX_PATH + 48];
    const char sep = nk_platform_path_separator();
    const char name[] = "synthetic";
    char build_suffix[32];
    int suffix_length = snprintf(build_suffix, sizeof(build_suffix), "%cbuild%c%s", sep, sep, name);
    assert(suffix_length > 0 && (size_t)suffix_length < sizeof(build_suffix));
    const size_t relative_length = (size_t)suffix_length + 1u + strlen(name);
    const size_t root_length = sizeof(session.executable_path) - 1u - relative_length;

    printf("[LAUNCH_TEST] Developer executable at the path capacity\n");
    fflush(stdout);
    assert(nk_platform_absolute_path(base, absolute_base, sizeof(absolute_base)));
#if defined(_WIN32) || defined(_WIN64)
    /* Use the Windows extended-length spelling for the real long-path files. */
    const char *prefix = "\\\\?\\";
#else
    const char *prefix = "";
#endif
    int written = snprintf(container, sizeof(container), "%s%s%cexe-path-fit",
                           prefix, absolute_base, sep);
    assert(written > 0 && (size_t)written + 2u <= root_length);
    size_t used = (size_t)written;
    memcpy(root, container, used + 1u);
    while (used < root_length) {
        size_t component = root_length - used - 1u;
        if (component > 200u) component = 150u;
        root[used++] = sep;
        memset(root + used, 'r', component);
        used += component;
        root[used] = '\0';
    }

    assert(used + (size_t)suffix_length < sizeof(build_directory));
    memcpy(build_directory, root, used);
    memcpy(build_directory + used, build_suffix, (size_t)suffix_length + 1u);
    snprintf(fitting_path, sizeof(fitting_path), "%s%c%s", build_directory, sep, name);
    snprintf(overlong_path, sizeof(overlong_path), "%s.exe", fitting_path);
    assert(strlen(fitting_path) == sizeof(session.executable_path) - 1u);
    assert(strlen(overlong_path) >= sizeof(session.executable_path));
    assert(nk_platform_mkdir_p(build_directory));
    write_file_utf8(overlong_path, "synthetic overlong runtime");
    assert(nk_platform_file_exists(overlong_path));

    make_game(&game, iso_path);
    assert(!nk_launch_runtime_available(root, game.title_id));
    assert(nk_launch_prepare_session(&session, &game, root) == NK_ERROR_FILE_NOT_FOUND);
    assert(strstr(session.last_error, "Runtime binary not found") != NULL);
    assert(session.executable_path[0] == '\0');

    write_file_utf8(fitting_path, "synthetic fitting runtime");
    assert(nk_platform_file_exists(fitting_path));
    assert(nk_launch_runtime_available(root, game.title_id));
    /* The image is deliberately absent. Preparation must get as far as that
       check, with the complete alternate executable path already saved. */
    assert(nk_launch_prepare_session(&session, &game, root) == NK_ERROR_FILE_NOT_FOUND);
    assert(strstr(session.last_error, "Runtime image not found") != NULL);
    assert(strcmp(session.executable_path, fitting_path) == 0);
    assert(nk_platform_remove_tree(container, NULL));
}

static bool memstick_set_aside_entry(const char *name, bool is_dir, void *ctx) {
    size_t *count = ctx;
    if (is_dir && strncmp(name, "set-aside-", 10) == 0) ++*count;
    return true;
}

/* #2744: an unfinished first move is set aside whole, by renames, and the next plan starts
   from the old folders; the frozen plan's rescan names a changed folder; and the first move's
   kept copies are named from its plan, after promotion too. Synthetic folders only. */
static void test_memstick_set_aside_unfinished_move(const char *base) {
    puts("[LAUNCH_TEST] An unfinished first move is set aside and planned again");
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], own[NK_MAX_PATH], other[NK_MAX_PATH];
    char name[64], again[64], error[512];
    memstick_fixture_path(saves, base, "memstick-set-aside");
    memstick_fixture_path(path, saves, "TEST06001/PSP/SAVEDATA/COMMON01");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(own, path, "DATA.BIN");
    memstick_write_aged_file(own, "older copy", 1700000000u);
    memstick_fixture_path(path, saves, "TEST06002/PSP/SAVEDATA/COMMON01");
    assert(nk_platform_mkdir_p(path));
    memstick_fixture_path(other, path, "DATA.BIN");
    memstick_write_aged_file(other, "newer copy", 1700005000u);
    memstick_fixture_path(path, saves, "TEST06001/PSP/SAVEDATA/TEST06001ZZ");
    assert(nk_platform_mkdir_p(path));
    char second[NK_MAX_PATH];
    memstick_fixture_path(second, path, "DATA.BIN");
    memstick_write_aged_file(second, "second group", 1700001000u);
    NkMemstickPaths paths;
    assert(nk_memstick_layout_paths(saves, &paths));
    NkFileLock lock;
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));

    /* Nothing to set aside yet, and no record: refused by name. */
    assert(nk_memstick_savedata_move_set_aside(saves, name, sizeof(name), error,
                                               sizeof(error)) == NK_MEMSTICK_LAYOUT_ABSENT);
    NkMemstickSavePlan plan;
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_open_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_MOVING);
    nk_memstick_save_plan_free(&plan);
    bool complete = true;
    assert(nk_memstick_savedata_move_resume(saves, 1u, &complete) ==
           NK_MEMSTICK_COLLISION_COPIED && !complete);

    /* The kept copy is named from the frozen plan: the newer copy is on the stick. */
    NkMemstickKeptCopy *kept = NULL;
    size_t kept_count = 0u;
    assert(nk_memstick_first_move_kept(saves, &kept, &kept_count) ==
           NK_MEMSTICK_COLLISION_COPIED && kept_count == 1u);
    assert(!strcmp(kept[0].path, "PSP/SAVEDATA/COMMON01") &&
           !strcmp(kept[0].stick_slot, "TEST06002") && !strcmp(kept[0].kept_slot, "TEST06001"));
    free(kept);
    memstick_fixture_path(path, paths.kept_copies, "TEST06001/PSP/SAVEDATA/COMMON01/DATA.BIN");
    assert_file_text(path, "older copy");

    /* The rescan names the folder that changed since the plan, and only it. */
    memstick_write_aged_file(own, "older copy, edited", 1700000000u);
    NkMemstickSavePlan frozen, now;
    assert(nk_memstick_savedata_move_rescan(saves, &frozen, &now) ==
           NK_MEMSTICK_COLLISION_COPIED);
    assert(frozen.source_count == now.source_count && frozen.unit_count == now.unit_count);
    size_t differ = 0u;
    for (size_t i = 0; i < frozen.unit_count; ++i) {
        for (size_t j = 0; j < now.unit_count; ++j) {
            if (!strcmp(frozen.units[i].slot, now.units[j].slot) &&
                !strcmp(frozen.units[i].name, now.units[j].name) &&
                memcmp(frozen.units[i].digest, now.units[j].digest, 32u) != 0) {
                assert(!strcmp(frozen.units[i].slot, "TEST06001"));
                ++differ;
            }
        }
    }
    assert(differ == 1u);
    nk_memstick_save_plan_free(&frozen);
    nk_memstick_save_plan_free(&now);
    assert(nk_memstick_savedata_move_resume(saves, 1u, &complete) ==
           NK_MEMSTICK_COLLISION_SOURCE_CHANGING);

    /* Set aside: the staged stick, the journal and the kept copies move whole into one folder,
       by renames; the record stays MOVING and the old folders are untouched. */
    assert(nk_memstick_savedata_move_set_aside(saves, name, sizeof(name), error,
                                               sizeof(error)) == NK_MEMSTICK_LAYOUT_OK);
    assert(!strncmp(name, "set-aside-", 10));
    assert(nk_platform_path_missing(paths.staging) && nk_platform_path_missing(paths.kept_copies));
    memstick_fixture_path(path, paths.migration, "psp-savedata");
    assert(nk_platform_path_missing(path));
    char aside[NK_MAX_PATH], inside[NK_MAX_PATH];
    memstick_fixture_path(aside, paths.migration, name);
    memstick_fixture_path(inside, aside, "Memory Stick.moving/PSP/SAVEDATA/COMMON01/DATA.BIN");
    assert_file_text(inside, "newer copy");
    memstick_fixture_path(inside, aside, "Kept copies/TEST06001/PSP/SAVEDATA/COMMON01/DATA.BIN");
    assert_file_text(inside, "older copy");
    memstick_fixture_path(inside, aside, "psp-savedata/plan.json");
    assert(!nk_platform_path_missing(inside));
    NkMemstickLayout layout;
    assert(nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK);
    assert(layout.state == NK_MEMSTICK_STATE_MOVING);
    nk_memstick_layout_free(&layout);
    assert_file_text(own, "older copy, edited");
    assert_file_text(other, "newer copy");

    /* With nothing left of the attempt, setting aside does nothing, and the stick needs a plan
       again: the next plan starts from the old folders as they are now. */
    assert(nk_memstick_savedata_move_set_aside(saves, again, sizeof(again), error,
                                               sizeof(error)) == NK_MEMSTICK_LAYOUT_OK &&
           !again[0]);
    assert(nk_memstick_open_shared(saves, NULL, NULL, error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_NEEDS_PLAN);
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_open_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_MOVING);
    nk_memstick_save_plan_free(&plan);
    assert(nk_memstick_savedata_move_resume(saves, 1u, &complete) ==
           NK_MEMSTICK_COLLISION_COPIED);

    /* A second attempt set aside in the same second gets its own folder. */
    assert(nk_memstick_savedata_move_set_aside(saves, again, sizeof(again), error,
                                               sizeof(error)) == NK_MEMSTICK_LAYOUT_OK);
    assert(again[0] && strcmp(again, name) != 0);
    size_t folders = 0u;
    assert(nk_platform_list_dir(paths.migration, memstick_set_aside_entry, &folders));
    assert(folders == 2u);

    /* Finished, the move is promoted, the kept copies are still named, and nothing is set
       aside any more: the stick is the saves now. */
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_open_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_MOVING);
    nk_memstick_save_plan_free(&plan);
    assert(nk_memstick_savedata_move_resume(saves, 0u, &complete) ==
           NK_MEMSTICK_COLLISION_COPIED && complete);
    assert(nk_memstick_prepare_shared(saves, NULL, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    assert(nk_memstick_first_move_kept(saves, &kept, &kept_count) ==
           NK_MEMSTICK_COLLISION_COPIED && kept_count == 1u);
    free(kept);
    assert(nk_memstick_savedata_move_set_aside(saves, again, sizeof(again), error,
                                               sizeof(error)) == NK_MEMSTICK_LAYOUT_INVALID);
    assert(strstr(error, "SAVES_LAYOUT_INVALID"));
    nk_platform_file_lock_release(&lock);
}

/* #5946: three old folders with one save. Two hold the same version and lose to the third: both
   are told, and the one copy kept for them is named for each. A folder whose version is the one on
   the stick is not. */
static void test_memstick_kept_copy_for_two_folders(const char *base) {
    puts("[LAUNCH_TEST] Two old folders with one losing version are both told of its kept copy");
    static const struct { const char *slot, *text; uint32_t time; } old[] = {
        {"TEST06101", "losing copy", 1700000000u}, {"TEST06102", "winning copy", 1700005000u},
        {"TEST06103", "losing copy", 1700001000u}, {"TEST06104", "winning copy", 1700000500u}};
    char saves[NK_MAX_PATH], path[NK_MAX_PATH], file[NK_MAX_PATH], error[512];
    memstick_fixture_path(saves, base, "ms-kept-twice");
    for (size_t i = 0u; i < sizeof(old) / sizeof(old[0]); ++i) {
        char relative[96];
        snprintf(relative, sizeof(relative), "%s/PSP/SAVEDATA/COMMON01", old[i].slot);
        memstick_fixture_path(path, saves, relative);
        assert(nk_platform_mkdir_p(path));
        memstick_fixture_path(file, path, "DATA.BIN");
        memstick_write_aged_file(file, old[i].text, old[i].time);
    }
    NkMemstickPaths paths;
    NkFileLock lock;
    NkMemstickSavePlan plan;
    assert(nk_memstick_layout_paths(saves, &paths));
    assert(nk_platform_file_lock_acquire(&lock, paths.lock, 0u));
    assert(nk_memstick_plan_stock_legacy(saves, NULL, 0u, NULL, 0u, &plan));
    assert(nk_memstick_prepare_shared(saves, &plan, "test", error, sizeof(error)) ==
           NK_MEMSTICK_SHARED_READY);
    nk_memstick_save_plan_free(&plan);
    nk_platform_file_lock_release(&lock);
    memstick_fixture_path(file, paths.stick, "PSP/SAVEDATA/COMMON01/DATA.BIN");
    assert_file_text(file, "winning copy");

    NkMemstickKeptCopy *kept = NULL;
    size_t count = 0u;
    assert(nk_memstick_first_move_kept(saves, &kept, &count) == NK_MEMSTICK_COLLISION_COPIED);
    assert(count == 2u);
    /* The newer of the two equal copies is the one that was kept. */
    assert(!strcmp(kept[0].kept_slot, "TEST06103") && !strcmp(kept[1].kept_slot, "TEST06101"));
    for (size_t i = 0u; i < count; ++i) {
        assert(!strcmp(kept[i].path, "PSP/SAVEDATA/COMMON01") &&
               !strcmp(kept[i].stick_slot, "TEST06102") &&
               !strcmp(kept[i].store_slot, "TEST06103"));
    }
    free(kept);
    memstick_fixture_path(file, paths.kept_copies, "TEST06103/PSP/SAVEDATA/COMMON01/DATA.BIN");
    assert_file_text(file, "losing copy");
    memstick_fixture_path(path, paths.kept_copies, "TEST06101");
    assert(nk_platform_path_missing(path));
}

/* UTF-8 spellings of the superscript digits 1, 2, 3 and of an acute accent, kept out of
 * the path literals so each literal reads as a path. */
#define UTF8_SUP1 "\xC2\xB9"
#define UTF8_SUP2 "\xC2\xB2"
#define UTF8_SUP3 "\xC2\xB3"
#define UTF8_ACUTE "\xC2\xB4"

typedef struct {
    const char *path;
    bool expected;
    const char *label;
} PathPredicateCase;

static void test_platform_path_is_absolute_table(void) {
    printf("[LAUNCH_TEST] Path predicate table: nk_platform_path_is_absolute\n");
    fflush(stdout);
#if defined(_WIN32) || defined(_WIN64)
    /* Pins the syntactic Win32 contract of nk_platform_path_is_absolute (drive letter +
     * ':' + separator, or two leading separators, including UNC, \\.\ and \\?\ prefixes).
     * Device refusal is handled separately by nk_platform_path_is_device so callers such
     * as sr_texdump_folder_problem can distinguish relative paths from device paths. */
    static const PathPredicateCase cases[] = {
        /* 1-2: null and empty */
        { NULL, false, "NULL" },
        { "", false, "empty" },
        /* 3-7: drive-absolute */
        { "C:\\", true, "drive root backslash" },
        { "C:\\x", true, "drive-absolute backslash" },
        { "c:\\dir\\file", true, "lowercase drive-absolute" },
        { "C:/x", true, "drive-absolute forward slash" },
        { "Z:/dir/sub", true, "Z drive-absolute forward slash" },
        /* 8-13: non-letter drive and drive-relative */
        { "1:\\x", false, "digit drive" },
        { ":\\x", false, "missing drive letter" },
        { "C:", false, "bare drive-relative" },
        { "C:x", false, "drive-relative" },
        { "c:dir\\file", false, "lowercase drive-relative" },
        { "C:dir/file", false, "forward-slash drive-relative" },
        /* 14-20: rooted (current-drive-relative) and relative */
        { "\\", false, "single backslash" },
        { "\\x", false, "rooted backslash" },
        { "/", false, "single forward slash" },
        { "/x", false, "rooted forward slash" },
        { "x", false, "bare relative" },
        { ".\\x", false, "dot relative" },
        { "..\\x", false, "parent relative" },
        /* 21-24: valid UNC */
        { "\\\\server\\share\\x", true, "UNC file" },
        { "\\\\server\\share", true, "UNC share root" },
        { "\\\\server\\share\\", true, "UNC share root trailing slash" },
        { "//server/share/x", true, "forward-slash UNC" },
        /* 25-30: two leading separators (syntactically accepted by current contract) */
        { "\\\\", true, "bare double backslash" },
        { "//", true, "bare double forward slash" },
        { "\\\\\\share", true, "triple backslash" },
        { "\\\\server", true, "UNC server only" },
        { "\\\\server\\", true, "UNC server trailing backslash" },
        { "\\\\server\\\\share", true, "UNC double slash before share" },
        /* 31-37: Win32 device namespace (absolute by current contract; device via is_device) */
        { "\\\\.\\COM1", true, "device namespace COM1" },
        { "\\\\.\\PhysicalDrive0", true, "device namespace PhysicalDrive0" },
        { "\\\\.\\C:\\data", true, "device namespace drive" },
        { "\\\\.\\NUL", true, "device namespace NUL" },
        { "\\\\.\\pipe\\foo", true, "device namespace pipe" },
        { "//./COM1", true, "forward-slash device namespace" },
        { "\\/.\\COM1", true, "mixed-slash device namespace" },
        /* 38-44: extended-length prefix (absolute by current contract; device via is_device) */
        { "\\\\?\\C:\\x", true, "extended-length drive" },
        { "\\\\?\\UNC\\server\\share\\x", true, "extended-length UNC" },
        { "\\\\?\\COM1", true, "extended-length COM1" },
        { "\\\\?\\PhysicalDrive0", true, "extended-length PhysicalDrive0" },
        { "\\\\?\\Volume{0}\\x", true, "extended-length volume GUID" },
        { "\\\\?\\GLOBALROOT\\Device\\Harddisk0", true, "extended-length GLOBALROOT" },
        { "//?/C:/data", true, "forward-slash extended prefix" },
        /* 45-46: bare reserved DOS device names (relative) */
        { "NUL", false, "bare NUL" },
        { "CON", false, "bare CON" },
        { "PRN", false, "bare PRN" },
        { "AUX", false, "bare AUX" },
        { "COM1", false, "bare COM1" },
        { "LPT1", false, "bare LPT1" },
        { "NUL:", false, "bare NUL colon" },
        { "CON:", false, "bare CON colon" },
        { "COM1:", false, "bare COM1 colon" },
        { "LPT1:", false, "bare LPT1 colon" },
        /* 47-67: drive/UNC paths containing reserved DOS device names */
        { "C:\\NUL", true, "drive root NUL" },
        { "C:\\dir\\CON", true, "drive dir CON" },
        { "C:\\dir\\PRN", true, "drive dir PRN" },
        { "C:\\dir\\AUX", true, "drive dir AUX" },
        { "C:\\dir\\COM1", true, "drive dir COM1" },
        { "C:\\dir\\com9", true, "drive dir com9" },
        { "C:\\dir\\LPT1", true, "drive dir LPT1" },
        { "C:\\dir\\lpt9", true, "drive dir lpt9" },
        { "C:\\dir\\NUL.txt", true, "drive dir NUL.txt" },
        { "C:\\dir\\COM1.tar.gz", true, "drive dir COM1.tar.gz" },
        { "C:\\dir\\LPT1.", true, "drive dir LPT1." },
        { "C:\\dir\\CON .txt", true, "drive dir CON .txt" },
        { "C:\\dir\\NUL   ", true, "drive dir NUL spaces" },
        { "C:\\dir\\CON:", true, "drive dir CON:" },
        { "C:\\dir\\COM1:", true, "drive dir COM1:" },
        { "C:\\dir\\LPT1:", true, "drive dir LPT1:" },
        { "C:\\dir\\NUL:stream", true, "drive dir NUL:stream" },
        { "C:\\CON\\sub", true, "drive intermediate CON" },
        { "C:/dir/nul.txt", true, "forward-slash nul.txt" },
        { "\\\\server\\share\\NUL", true, "UNC NUL" },
        { "\\\\server\\share\\dir\\COM1.bin", true, "UNC COM1.bin" },
        /* 68-75: ordinary names sharing a reserved prefix */
        { "C:\\CONSOLE\\x", true, "ordinary CONSOLE" },
        { "C:\\NULL\\x", true, "ordinary NULL" },
        { "C:\\COM0\\x", true, "ordinary COM0" },
        { "C:\\COM10\\x", true, "ordinary COM10" },
        { "C:\\LPT0\\x", true, "ordinary LPT0" },
        { "C:\\LPT10\\x", true, "ordinary LPT10" },
        { "C:\\AUXILIARY\\x", true, "ordinary AUXILIARY" },
        { "C:\\PRN1\\x", true, "ordinary PRN1" }
    };
#else
    static const PathPredicateCase cases[] = {
        { NULL, false, "NULL" },
        { "", false, "empty" },
        { "/", true, "POSIX root" },
        { "/x", true, "POSIX absolute" },
        { "//server/share", true, "POSIX leading double slash" },
        { "//./COM1", true, "POSIX leading slash device text" },
        { "//?/C:/data", true, "POSIX leading slash extended text" },
        { "C:\\x", false, "Win32 drive on POSIX" },
        { "\\x", false, "backslash on POSIX" },
        { "x", false, "relative" },
        { "./x", false, "dot relative" }
    };
#endif
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        bool actual = nk_platform_path_is_absolute(cases[i].path);
        if (actual != cases[i].expected) {
            fprintf(stderr,
                    "[LAUNCH_TEST] nk_platform_path_is_absolute mismatch at row %zu (%s): "
                    "expected=%d actual=%d\n",
                    i, cases[i].label, cases[i].expected ? 1 : 0, actual ? 1 : 0);
            assert(actual == cases[i].expected);
        }
    }
}

static void test_platform_path_is_device_table(void) {
    printf("[LAUNCH_TEST] Path predicate table: nk_platform_path_is_device\n");
    fflush(stdout);
#if defined(_WIN32) || defined(_WIN64)
    static const PathPredicateCase cases[] = {
        /* Null, empty, ordinary absolute, relative, and UNC paths */
        { NULL, false, "NULL" },
        { "", false, "empty" },
        { "C:\\", false, "drive root" },
        { "C:\\x", false, "drive-absolute" },
        { "c:\\dir\\file", false, "lowercase drive-absolute" },
        { "C:/x", false, "forward-slash drive-absolute" },
        { "Z:/dir/sub", false, "Z drive-absolute" },
        { "1:\\x", false, "digit drive" },
        { ":\\x", false, "missing drive letter" },
        { "C:", false, "bare drive-relative" },
        { "C:x", false, "drive-relative" },
        { "\\", false, "single backslash" },
        { "\\x", false, "rooted backslash" },
        { "/", false, "single forward slash" },
        { "/x", false, "rooted forward slash" },
        { "x", false, "relative" },
        { ".\\x", false, "dot relative" },
        { "..\\x", false, "parent relative" },
        { "\\\\server\\share\\x", false, "UNC file" },
        { "\\\\server\\share", false, "UNC share root" },
        { "\\\\server\\share\\", false, "UNC share root trailing slash" },
        { "//server/share/x", false, "forward-slash UNC" },
        { "\\\\", false, "bare double backslash" },
        { "//", false, "bare double forward slash" },
        { "\\\\..", false, "double dot prefix is not device namespace" },
        /* Win32 device namespace in all 8 slash mixes + common targets */
        { "\\\\.\\COM1", true, "device \\\\.\\COM1" },
        { "//./COM1", true, "device //./COM1" },
        { "\\/.\\COM1", true, "device \\/.\\COM1" },
        { "/\\.\\COM1", true, "device /\\.\\COM1" },
        { "\\\\./COM1", true, "device \\\\./COM1" },
        { "//.\\COM1", true, "device //.\\COM1" },
        { "\\/./COM1", true, "device \\/./COM1" },
        { "/\\./COM1", true, "device /\\./COM1" },
        { "\\\\.\\PhysicalDrive0", true, "device PhysicalDrive0" },
        { "\\\\.\\C:\\data", true, "device drive" },
        { "\\\\.\\NUL", true, "device NUL" },
        { "\\\\.\\pipe\\foo", true, "device pipe" },
        { "\\\\.", true, "bare device namespace root" },
        { "//.", true, "bare forward-slash device root" },
        /* Extended-length drive and share paths are files, in all 8 slash mixes */
        { "\\\\?\\C:\\x", false, "extended \\\\?\\C:\\x" },
        { "//?/C:/data", false, "extended //?/C:/data" },
        { "\\/?\\C:\\x", false, "extended \\/?\\C:\\x" },
        { "/\\?\\C:\\x", false, "extended /\\?\\C:\\x" },
        { "\\\\?/C:/x", false, "extended \\\\?/C:/x" },
        { "//?\\C:\\x", false, "extended //?\\C:\\x" },
        { "\\/?/C:/x", false, "extended \\/?/C:/x" },
        { "/\\?/C:/x", false, "extended /\\?/C:/x" },
        { "\\\\?\\c:\\games\\game.iso", false, "extended lowercase drive file" },
        { "\\\\?\\C:\\", false, "extended drive root" },
        { "\\\\?\\UNC\\server\\share\\x", false, "extended UNC" },
        { "\\\\?\\unc\\server\\share", false, "extended lowercase unc share root" },
        /* ... but their last component is still checked, and other targets are devices */
        { "\\\\?\\C:\\dir\\NUL", true, "extended drive final NUL" },
        { "\\\\?\\UNC\\server\\share\\COM1.bin", true, "extended UNC final COM1.bin" },
        { "\\\\?\\C:", true, "extended volume C: without separator" },
        { "\\\\?\\C", true, "extended bare letter" },
        { "\\\\?\\UNC", true, "extended UNC without server" },
        { "\\\\?\\UNC\\", true, "extended UNC trailing separator only" },
        { "\\\\?\\UNC\\\\share", true, "extended UNC empty server" },
        { "\\\\?\\UNCX\\server", true, "extended UNCX is not the share form" },
        { "\\\\?\\COM1", true, "extended COM1" },
        { "\\\\?\\PhysicalDrive0", true, "extended PhysicalDrive0" },
        { "\\\\?\\Volume{0}\\x", true, "extended volume GUID" },
        { "\\\\?\\GLOBALROOT\\Device\\Harddisk0", true, "extended GLOBALROOT" },
        { "\\\\?", true, "bare extended prefix" },
        { "//?", true, "bare forward-slash extended prefix" },
        /* The object-manager prefix Win32 passes through unchanged */
        { "\\??\\C:\\game.iso", true, "object-manager drive" },
        { "\\??\\PhysicalDrive0", true, "object-manager PhysicalDrive0" },
        { "\\??\\", true, "bare object-manager prefix" },
        { "\\??x", false, "rooted name starting with ?? is not the prefix" },
        /* Reserved DOS device names as final component (all names, cases, suffixes) */
        { "CONIN$", true, "bare CONIN$" },
        { "C:\\dir\\conout$", true, "lowercase conout$" },
        { "C:\\dir\\CONIN$.txt", true, "CONIN$ with extension" },
        { "C:\\dir\\COM" UTF8_SUP1, true, "COM superscript one" },
        { "C:\\dir\\lpt" UTF8_SUP2 ".iso", true, "lpt superscript two with extension" },
        { "C:\\dir\\COM" UTF8_SUP3 ":", true, "COM superscript three with colon" },
        { "CON", true, "bare CON" },
        { "PRN", true, "bare PRN" },
        { "AUX", true, "bare AUX" },
        { "NUL", true, "bare NUL" },
        { "COM1", true, "bare COM1" },
        { "COM2", true, "bare COM2" },
        { "COM3", true, "bare COM3" },
        { "COM4", true, "bare COM4" },
        { "COM5", true, "bare COM5" },
        { "COM6", true, "bare COM6" },
        { "COM7", true, "bare COM7" },
        { "COM8", true, "bare COM8" },
        { "COM9", true, "bare COM9" },
        { "LPT1", true, "bare LPT1" },
        { "LPT2", true, "bare LPT2" },
        { "LPT3", true, "bare LPT3" },
        { "LPT4", true, "bare LPT4" },
        { "LPT5", true, "bare LPT5" },
        { "LPT6", true, "bare LPT6" },
        { "LPT7", true, "bare LPT7" },
        { "LPT8", true, "bare LPT8" },
        { "LPT9", true, "bare LPT9" },
        { "NUL:", true, "bare NUL:" },
        { "CON:", true, "bare CON:" },
        { "COM1:", true, "bare COM1:" },
        { "LPT1:", true, "bare LPT1:" },
        { "C:\\NUL", true, "drive root NUL" },
        { "C:\\dir\\CON", true, "drive dir CON" },
        { "C:\\dir\\PRN", true, "drive dir PRN" },
        { "C:\\dir\\AUX", true, "drive dir AUX" },
        { "C:\\dir\\COM1", true, "drive dir COM1" },
        { "C:\\dir\\com9", true, "lowercase com9" },
        { "C:\\dir\\LPT1", true, "drive dir LPT1" },
        { "C:\\dir\\lpt9", true, "lowercase lpt9" },
        { "C:\\dir\\CoN", true, "mixed-case CoN" },
        { "C:\\dir\\PrN.log", true, "mixed-case PrN.log" },
        { "C:\\dir\\aUx:", true, "mixed-case aUx:" },
        { "C:\\dir\\NUL.txt", true, "NUL with extension" },
        { "C:\\dir\\COM1.tar.gz", true, "COM1 with compound extension" },
        { "C:\\dir\\LPT1.", true, "LPT1 with trailing dot" },
        { "C:\\dir\\LPT1.. . ", true, "LPT1 with trailing dots and spaces" },
        { "C:\\dir\\CON .txt", true, "CON with trailing space before dot" },
        { "C:\\dir\\NUL   ", true, "NUL with trailing spaces" },
        { "C:\\dir\\CON:", true, "CON with trailing colon" },
        { "C:\\dir\\COM1:", true, "COM1 with trailing colon" },
        { "C:\\dir\\LPT1:", true, "LPT1 with trailing colon" },
        { "C:\\dir\\NUL:stream", true, "NUL with ADS stream" },
        { "C:\\dir\\CON :stream", true, "CON space before colon" },
        { "C:\\dir\\NUL.txt:stream", true, "NUL extension and ADS" },
        { "C:NUL", true, "drive-relative NUL" },
        { "c:com1.txt", true, "drive-relative lowercase com1.txt" },
        { "C:dir\\LPT9", true, "drive-relative subpath LPT9" },
        { "C:\\dir\\NUL\\", true, "trailing backslash after NUL" },
        { "C:/dir/CON/", true, "trailing forward slash after CON" },
        { "C:/dir/nul.txt", true, "forward-slash nul.txt" },
        { "\\\\server\\share\\NUL", true, "UNC final NUL" },
        { "\\\\server\\share\\dir\\COM1.bin", true, "UNC final COM1.bin" },
        /* A reserved name in any component, not only the last (#3631) */
        { "C:\\CON\\sub", true, "middle CON after a drive" },
        { "C:\\games\\NUL\\disc.iso", true, "middle NUL" },
        { "NUL\\disc.iso", true, "first component NUL" },
        { "aux/disc.iso", true, "first component lowercase aux, forward slash" },
        { "\\PRN\\disc.iso", true, "rooted first component PRN" },
        { "C:NUL\\disc.iso", true, "drive-relative first component NUL" },
        { "C:/games\\aux.txt/disc.iso", true, "middle aux.txt, mixed separators" },
        { "C:\\games\\LPT1. \\disc.iso", true, "middle LPT1 with trailing dot and space" },
        { "C:\\games\\COM9  \\disc.iso", true, "middle COM9 with trailing spaces" },
        { "C:\\games\\CON .tar.gz\\disc.iso", true, "middle CON with space and extension" },
        { "C:\\games\\CONIN$\\disc.iso", true, "middle CONIN$" },
        { "C:\\games\\lpt" UTF8_SUP3 "\\disc.iso", true, "middle lpt superscript three" },
        { "C:\\games\\\\NUL\\\\disc.iso", true, "middle NUL between doubled separators" },
        { "C:\\games\\NUL\\disc.iso:stream", true, "middle NUL, stream colon on the last" },
        { "C:\\a\\b\\c\\COM1\\d\\e\\disc.iso", true, "deep middle COM1" },
        { "\\\\?\\C:\\NUL\\disc.iso", true, "extended drive middle NUL" },
        { "//?/C:/games/con/disc.iso", true, "forward-slash extended middle con" },
        { "\\\\?\\UNC\\server\\share\\CON\\disc.iso", true, "extended UNC middle CON" },
        { "\\\\server\\share\\COM1\\disc.iso", true, "UNC middle COM1" },
        { "\\\\server\\AUX\\disc.iso", true, "UNC share named AUX" },
        { "\\\\NUL\\share\\disc.iso", true, "UNC server named NUL" },
        /* ... while names that only contain or resemble one stay ordinary in any position */
        { "C:\\CONSOLE\\COM10\\aux_data\\disc.iso", false, "middle look-alikes" },
        { "C:\\nulled\\LPT0\\.aux\\CON foo\\disc.iso", false, "more middle look-alikes" },
        { "CONSOLE\\disc.iso", false, "first component CONSOLE" },
        { "C:COM10\\disc.iso", false, "drive-relative first component COM10" },
        { "\\\\?\\C:\\aux_data\\disc.iso", false, "extended drive middle aux_data" },
        { "\\\\server\\share\\COM10\\disc.iso", false, "UNC middle COM10" },
        { "\\\\nulserver\\conshare\\disc.iso", false, "UNC server and share look-alikes" },
        /* Ordinary names sharing prefix, leading dot/space, or space-separated */
        { "C:\\CONSOLE\\x", false, "ordinary CONSOLE dir" },
        { "C:\\NULL\\x", false, "ordinary NULL dir" },
        { "C:\\COM0\\x", false, "ordinary COM0 dir" },
        { "C:\\COM10\\x", false, "ordinary COM10 dir" },
        { "C:\\LPT0\\x", false, "ordinary LPT0 dir" },
        { "C:\\LPT10\\x", false, "ordinary LPT10 dir" },
        { "C:\\AUXILIARY\\x", false, "ordinary AUXILIARY dir" },
        { "C:\\PRN1\\x", false, "ordinary PRN1 dir" },
        { "C:\\dir\\CONSOLE", false, "ordinary final CONSOLE" },
        { "C:\\dir\\NULL", false, "ordinary final NULL" },
        { "C:\\dir\\COM0", false, "ordinary final COM0" },
        { "C:\\dir\\COM10", false, "ordinary final COM10" },
        { "C:\\dir\\LPT0", false, "ordinary final LPT0" },
        { "C:\\dir\\LPT10", false, "ordinary final LPT10" },
        { "C:\\dir\\AUXILIARY", false, "ordinary final AUXILIARY" },
        { "C:\\dir\\PRN1", false, "ordinary final PRN1" },
        { "C:\\dir\\COM", false, "ordinary final COM" },
        { "C:\\dir\\LPT", false, "ordinary final LPT" },
        { "C:\\dir\\.NUL", false, "leading dot .NUL" },
        { "C:\\dir\\ CON", false, "leading space CON" },
        { "C:\\dir\\CON foo", false, "space-separated CON foo" },
        { "C:\\dir\\CON foo.txt", false, "space-separated CON foo.txt" },
        { "C:\\dir\\CONIN", false, "ordinary final CONIN" },
        { "C:\\dir\\CONOUT", false, "ordinary final CONOUT" },
        { "C:\\dir\\COM" UTF8_ACUTE, false, "COM with an acute accent is ordinary" },
        { "C:\\dir\\COM" UTF8_SUP1 "1", false, "COM superscript one then a digit is ordinary" },
        /* Paths a user may legitimately give: drive roots, folders, files, shares */
        { "D:\\", false, "drive root D" },
        { "D:/", false, "forward-slash drive root D" },
        { "C:\\Games\\PSP\\game.iso", false, "drive file" },
        { "C:/Games/PSP/Saves", false, "forward-slash folder" },
        { "\\\\nas\\psp\\game.iso", false, "UNC share file" },
        { "\\\\nas\\psp\\", false, "UNC share root" },
        { "//nas/psp/saves", false, "forward-slash UNC share folder" },
        { "games\\game.iso", false, "relative file" }
    };
#else
    static const PathPredicateCase cases[] = {
        { NULL, false, "NULL" },
        { "", false, "empty" },
        { "\\\\.\\COM1", false, "POSIX returns false for Win32 device namespace" },
        { "//./COM1", false, "POSIX returns false for forward-slash device namespace" },
        { "\\\\?\\C:\\x", false, "POSIX returns false for extended prefix" },
        { "//?/C:/data", false, "POSIX returns false for forward-slash extended prefix" },
        { "CON", false, "POSIX returns false for CON" },
        { "NUL", false, "POSIX returns false for NUL" },
        { "/dev/null", false, "POSIX returns false for /dev/null" },
        { "/dir/NUL", false, "POSIX returns false for /dir/NUL" },
        { "/dir/CON/disc.iso", false, "POSIX returns false for a middle CON" },
        { "NUL/disc.iso", false, "POSIX returns false for a first-component NUL" }
    };
#endif
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        bool actual = nk_platform_path_is_device(cases[i].path);
        if (actual != cases[i].expected) {
            fprintf(stderr,
                    "[LAUNCH_TEST] nk_platform_path_is_device mismatch at row %zu (%s): "
                    "expected=%d actual=%d\n",
                    i, cases[i].label, cases[i].expected ? 1 : 0, actual ? 1 : 0);
            assert(actual == cases[i].expected);
        }
    }
}

/* Launches with an SR_MEMSTICK value, restoring the inherited one afterwards. */
static NkResult prepare_with_memstick(NkLaunchSession *session, const NkGameEntry *game,
                                      const char *root, const char *memstick) {
    const char *prev = getenv("SR_MEMSTICK");
    char prev_copy[1024] = "";
    bool had = prev != NULL;
    if (had) snprintf(prev_copy, sizeof(prev_copy), "%s", prev);
    set_environment_value("SR_MEMSTICK", memstick);
    memset(session, 0, sizeof(*session));
    NkResult result = nk_launch_prepare_session(session, game, root);
    restore_environment_value("SR_MEMSTICK", prev_copy, had);
    return result;
}

#if defined(_WIN32) || defined(_WIN64)
/* Writes `prefix` then `path` into out and asserts that the result fits. */
static void prefix_path(char *out, size_t out_size, const char *prefix, const char *path) {
    int written = snprintf(out, out_size, "%s%s", prefix, path);
    assert(written > 0 && (size_t)written < out_size);
}

static void test_launch_refuses_device_paths(const char *root1, const char *good_iso) {
    printf("[LAUNCH_TEST] Launch path refuses Windows device paths\n");
    fflush(stdout);
    static const char *const device_isos[] = {
        "C:\\NUL",
        "\\\\.\\NUL",
        "\\\\.\\COM1",
        "//./COM1",
        "\\\\.\\C:\\game.iso",
        "\\\\.\\PhysicalDrive0",
        "\\\\?\\COM1",
        "\\\\?\\GLOBALROOT\\Device\\Null",
        "\\\\?\\C:",
        "\\??\\C:\\game.iso",
        "\\\\?\\C:\\dir\\NUL.iso",
        "C:\\dir\\CON.txt",
        "C:\\dir\\CONOUT$",
        "C:\\dir\\COM" UTF8_SUP1 ".iso",
        "\\\\nas\\psp\\LPT1.iso"
    };
    NkGameEntry game;
    static NkLaunchSession session;
    char reason[512];

    for (size_t i = 0; i < sizeof(device_isos) / sizeof(device_isos[0]); i++) {
        make_game(&game, device_isos[i]);
        reason[0] = '\0';
        assert(nk_launch_validate_runtime_package(root1, &game, NULL, reason, sizeof(reason)) ==
               NK_RUNTIME_PACKAGE_INCOMPATIBLE);
        assert(strstr(reason, "names a Windows device") != NULL);

        memset(&session, 0, sizeof(session));
        assert(nk_launch_prepare_session(&session, &game, root1) == NK_ERROR_INVALID_ISO);
        assert(strstr(session.last_error, "names a Windows device") != NULL);
        assert(session.iso_path[0] == '\0');
    }

    /* Paths a user may give stay launchable: the fixture's own drive path, its
     * forward-slash spelling, its extended-length spelling, and a file whose name only
     * starts like a device name. (A UNC share is covered by the predicate table: a test
     * never reaches the network.) */
    char absolute_iso[NK_MAX_PATH];
    assert(nk_platform_absolute_path(good_iso, absolute_iso, sizeof(absolute_iso)));
    char forward_iso[NK_MAX_PATH];
    copy_field(forward_iso, sizeof(forward_iso), absolute_iso);
    for (char *p = forward_iso; *p; p++) if (*p == '\\') *p = '/';
    char extended_iso[NK_MAX_PATH];
    prefix_path(extended_iso, sizeof(extended_iso), "\\\\?\\", absolute_iso);
    char console_iso[NK_MAX_PATH];
    char iso_dir[NK_MAX_PATH];
    copy_field(iso_dir, sizeof(iso_dir), absolute_iso);
    char *last_separator = strrchr(iso_dir, '\\');
    assert(last_separator != NULL);
    *last_separator = '\0';
    launch_join_path(console_iso, sizeof(console_iso), iso_dir, '\\', "CONSOLE.iso");
    write_file(console_iso, "NOT-A-REAL-ISO");
    const char *const allowed_isos[] = { absolute_iso, forward_iso, extended_iso, console_iso };
    for (size_t i = 0; i < sizeof(allowed_isos) / sizeof(allowed_isos[0]); i++) {
        make_game(&game, allowed_isos[i]);
        reason[0] = '\0';
        (void)nk_launch_validate_runtime_package(root1, &game, NULL, reason, sizeof(reason));
        assert(strstr(reason, "Windows device") == NULL);
        memset(&session, 0, sizeof(session));
        assert(nk_launch_prepare_session(&session, &game, root1) == NK_OK);
        assert(strcmp(session.iso_path, allowed_isos[i]) == 0);
    }

    /* A field with no terminator is refused by name before the path is read. */
    make_game(&game, good_iso);
    memset(game.iso_path, 'a', sizeof(game.iso_path));
    reason[0] = '\0';
    assert(nk_launch_validate_runtime_package(root1, &game, NULL, reason, sizeof(reason)) ==
           NK_RUNTIME_PACKAGE_INCOMPATIBLE);
    assert(strstr(reason, "NUL-terminated") != NULL);
    memset(&session, 0, sizeof(session));
    assert(nk_launch_prepare_session(&session, &game, root1) == NK_ERROR_INVALID_ISO);
    assert(strstr(session.last_error, "NUL-terminated") != NULL);

    /* A hand-assembled session whose iso_path names a device is also refused by
     * nk_launch_start before any homebrew/ISO open or child spawn. */
    make_game(&game, good_iso);
    assert(nk_launch_prepare_session(&session, &game, root1) == NK_OK);
    copy_field(session.iso_path, sizeof(session.iso_path), "C:\\NUL");
    session.last_error[0] = '\0';
    assert(nk_launch_start(&session) == NK_ERROR_INVALID_ISO);
    assert(strstr(session.last_error, "names a Windows device") != NULL);
    memset(session.iso_path, 'a', sizeof(session.iso_path));
    assert(nk_launch_start(&session) == NK_ERROR_INVALID_ISO);
    assert(strstr(session.last_error, "NUL-terminated") != NULL);

    /* An inherited SR_MEMSTICK naming a device is refused by name before any probe file
     * is written through it. The folder forms sit under the fixture root, so nothing is
     * created elsewhere even when the refusal is missing. */
    char absolute_root[NK_MAX_PATH];
    assert(nk_platform_absolute_path(root1, absolute_root, sizeof(absolute_root)));
    char device_sticks[4][NK_MAX_PATH + 32];
    copy_field(device_sticks[0], sizeof(device_sticks[0]), "\\\\.\\NUL");
    launch_join_path(device_sticks[1], sizeof(device_sticks[1]), absolute_root, '\\', "NUL");
    launch_join_path(device_sticks[2], sizeof(device_sticks[2]), absolute_root, '\\',
                     "COM1.saves");
    copy_field(device_sticks[3], sizeof(device_sticks[3]), "\\\\?\\GLOBALROOT\\Device\\Null");
    for (size_t i = 0; i < 4u; i++) {
        assert(prepare_with_memstick(&session, &game, root1, device_sticks[i]) == NK_ERROR_IO);
        assert(strstr(session.last_error, "SR_MEMSTICK names a Windows device") != NULL);
        assert(session.memstick_root[0] == '\0');
    }

    /* Ordinary, forward-slash and extended-length folders stay usable as SR_MEMSTICK. */
    char allowed_sticks[3][NK_MAX_PATH + 32];
    char extended_root[NK_MAX_PATH + 8];
    launch_join_path(allowed_sticks[0], sizeof(allowed_sticks[0]), absolute_root, '\\',
                     "CONSOLE_saves");
    launch_join_path(allowed_sticks[1], sizeof(allowed_sticks[1]), absolute_root, '/',
                     "forward_saves");
    for (char *p = allowed_sticks[1]; *p; p++) if (*p == '\\') *p = '/';
    prefix_path(extended_root, sizeof(extended_root), "\\\\?\\", absolute_root);
    launch_join_path(allowed_sticks[2], sizeof(allowed_sticks[2]), extended_root, '\\',
                     "extended_saves");
    for (size_t i = 0; i < 3u; i++) {
        assert(prepare_with_memstick(&session, &game, root1, allowed_sticks[i]) == NK_OK);
        assert(session.memstick_root[0] != '\0');
        assert(nk_platform_dir_exists(session.memstick_root));
    }
}
#else
/* POSIX has no device namespace or reserved names: files and folders named like Windows
 * devices launch as ordinary paths. */
static void test_launch_allows_windows_device_names_on_posix(const char *root1,
                                                            const char *good_iso) {
    printf("[LAUNCH_TEST] Launch path allows Windows device names on POSIX\n");
    fflush(stdout);
    char iso_dir[NK_MAX_PATH];
    copy_field(iso_dir, sizeof(iso_dir), good_iso);
    char *last_separator = strrchr(iso_dir, '/');
    assert(last_separator != NULL);
    *last_separator = '\0';
    /* NK_MAX_PATH: each one must fit the library entry's iso_path field. */
    char nul_iso[NK_MAX_PATH];
    char con_iso[NK_MAX_PATH];
    launch_join_path(nul_iso, sizeof(nul_iso), iso_dir, '/', "NUL");
    launch_join_path(con_iso, sizeof(con_iso), iso_dir, '/', "CON.iso");
    write_file(nul_iso, "NOT-A-REAL-ISO");
    write_file(con_iso, "NOT-A-REAL-ISO");
    NkGameEntry game;
    static NkLaunchSession session;
    const char *const isos[] = { nul_iso, con_iso };
    for (size_t i = 0; i < 2u; i++) {
        make_game(&game, isos[i]);
        memset(&session, 0, sizeof(session));
        assert(nk_launch_prepare_session(&session, &game, root1) == NK_OK);
        assert(strcmp(session.iso_path, isos[i]) == 0);
    }
    char stick[NK_MAX_PATH + 16];
    launch_join_path(stick, sizeof(stick), root1, '/', "NUL");
    make_game(&game, good_iso);
    assert(prepare_with_memstick(&session, &game, root1, stick) == NK_OK);
    assert(nk_platform_dir_exists(session.memstick_root));
}
#endif

/* #3739: which Memory Stick roots a launch may use. A volume's top folder is refused from any
 * origin; an explicit SR_MEMSTICK is refused on a removable, network or other volume and when it
 * cannot be resolved; Nakagawa's own derived folders stay usable on any volume, so a portable
 * copy run from a USB stick keeps its saves. */
static void test_memstick_root_verdict_table(void) {
    printf("[LAUNCH_TEST] Memory Stick root verdicts\n");
    fflush(stdout);
    static const struct {
        NkMemstickRootOrigin origin;
        bool resolved;
        NkVolumeKind kind;
        bool is_root;
        NkMemstickRootVerdict expected;
        const char *label;
    } cases[] = {
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_FIXED, false, NK_MEMSTICK_ROOT_ALLOWED,
          "SR_MEMSTICK: a folder on this computer's disk" },
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_REMOVABLE, false,
          NK_MEMSTICK_ROOT_REFUSED_REMOVABLE, "SR_MEMSTICK: a folder on a card or USB stick" },
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_REMOTE, false,
          NK_MEMSTICK_ROOT_REFUSED_REMOTE, "SR_MEMSTICK: a folder on a network share" },
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_OTHER, false,
          NK_MEMSTICK_ROOT_REFUSED_OTHER_VOLUME, "SR_MEMSTICK: a CD or an unknown drive" },
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_FIXED, true,
          NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT, "SR_MEMSTICK: a fixed drive's top folder" },
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_REMOVABLE, true,
          NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT, "SR_MEMSTICK: a card's top folder" },
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_NOT_CHECKED, false, NK_MEMSTICK_ROOT_ALLOWED,
          "SR_MEMSTICK on POSIX: a folder below a mount point" },
        { NK_MEMSTICK_ROOT_EXPLICIT, true, NK_VOLUME_NOT_CHECKED, true,
          NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT, "SR_MEMSTICK on POSIX: / or a mount point" },
        { NK_MEMSTICK_ROOT_EXPLICIT, false, NK_VOLUME_FIXED, false,
          NK_MEMSTICK_ROOT_REFUSED_UNRESOLVED, "SR_MEMSTICK: nothing on the path resolves" },
        { NK_MEMSTICK_ROOT_DERIVED, true, NK_VOLUME_FIXED, false, NK_MEMSTICK_ROOT_ALLOWED,
          "default: the per-user data folder" },
        { NK_MEMSTICK_ROOT_DERIVED, true, NK_VOLUME_REMOVABLE, false, NK_MEMSTICK_ROOT_ALLOWED,
          "default: a portable copy run from a USB stick" },
        { NK_MEMSTICK_ROOT_DERIVED, true, NK_VOLUME_REMOTE, false, NK_MEMSTICK_ROOT_ALLOWED,
          "default: a data folder on a network share" },
        { NK_MEMSTICK_ROOT_DERIVED, true, NK_VOLUME_REMOVABLE, true,
          NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT, "default: a derived folder that is a drive root" },
        { NK_MEMSTICK_ROOT_DERIVED, false, NK_VOLUME_OTHER, false, NK_MEMSTICK_ROOT_ALLOWED,
          "default: the writability check decides an unresolved derived folder" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        NkMemstickRootVerdict actual = nk_launch_memstick_root_verdict(
            cases[i].origin, cases[i].resolved, cases[i].kind, cases[i].is_root);
        if (actual != cases[i].expected) {
            printf("[LAUNCH_TEST] verdict %zu (%s): expected %d, got %d\n", i, cases[i].label,
                   (int)cases[i].expected, (int)actual);
        }
        assert(actual == cases[i].expected);
    }
#if defined(_WIN32) || defined(_WIN64)
    /* The drive types GetDriveTypeW reports, as the drive scan reads them. */
    assert(nk_platform_volume_kind_from_drive_type(DRIVE_FIXED) == NK_VOLUME_FIXED);
    assert(nk_platform_volume_kind_from_drive_type(DRIVE_RAMDISK) == NK_VOLUME_FIXED);
    assert(nk_platform_volume_kind_from_drive_type(DRIVE_REMOVABLE) == NK_VOLUME_REMOVABLE);
    assert(nk_platform_volume_kind_from_drive_type(DRIVE_REMOTE) == NK_VOLUME_REMOTE);
    assert(nk_platform_volume_kind_from_drive_type(DRIVE_CDROM) == NK_VOLUME_OTHER);
    assert(nk_platform_volume_kind_from_drive_type(DRIVE_UNKNOWN) == NK_VOLUME_OTHER);
    assert(nk_platform_volume_kind_from_drive_type(DRIVE_NO_ROOT_DIR) == NK_VOLUME_OTHER);
#endif
}

/* Removes a folder link made by make_folder_link as itself, never what it leads to. */
static void remove_folder_link(const char *link_path) {
#if defined(_WIN32) || defined(_WIN64)
    assert(test_rmdir(link_path) == 0);
#else
    assert(unlink(link_path) == 0);
#endif
}

#if defined(NK_LAUNCH_TEST_SEAMS)
static void expect_derived_memstick_refused(const char *name, const NkLaunchSession *ready,
                                          const NkGameEntry *game, const char *root) {
    char selected[NK_MAX_PATH * 2];
    static NkLaunchSession refused;
    assert(nk_platform_absolute_path(ready->memstick_root, selected, sizeof(selected)));
    nk_launch_test_set_memstick_volume_root(selected);
    NkResult result = nk_launch_prepare_session(&refused, game, root);
    nk_launch_test_set_memstick_volume_root(NULL);
    assert(result == NK_ERROR_MEMSTICK_ROOT_REFUSED);
    assert(refused.memstick_root[0] == '\0');
    assert(strstr(refused.last_error, "top folder of a whole drive") != NULL);
    printf("[LAUNCH_TEST] %s: derived Memory Stick root refused\n", name);
}
#endif

/* #3739 on the launch path: an SR_MEMSTICK that is, or links to, the top folder of the fixture's
 * own drive is refused by name before any folder or probe file is made through it, and a link to
 * an ordinary folder is judged by where it leads. A removable or network drive cannot be made by
 * a test; the verdict table above covers those kinds, and this leg shows the kind and the top
 * folder are read from the link's target, not from the link. */
static void test_memstick_root_guard(const char *root1, const char *good_iso) {
    printf("[LAUNCH_TEST] Memory Stick root guard on the launch path\n");
    fflush(stdout);
    char sep = nk_platform_path_separator();
    NkGameEntry game;
    static NkLaunchSession session;
    make_game(&game, good_iso);
    char absolute_root[NK_MAX_PATH];
    assert(nk_platform_absolute_path(root1, absolute_root, sizeof(absolute_root)));

    /* The top folder of the fixture's volume, as the host spells it. */
    char volume_top[NK_MAX_PATH];
#if defined(_WIN32) || defined(_WIN64)
    if (!(absolute_root[1] == ':' && (absolute_root[2] == '\\' || absolute_root[2] == '/'))) {
        printf("[LAUNCH_TEST] NOT_RUN: the fixture is not on a drive letter (%s)\n",
               absolute_root);
        s_link_legs_not_run++;
        return;
    }
    snprintf(volume_top, sizeof(volume_top), "%c:\\", absolute_root[0]);
#else
    snprintf(volume_top, sizeof(volume_top), "/");
#endif
    NkVolumeKind kind = NK_VOLUME_OTHER;
    bool is_root = false;
    char resolved[NK_MAX_PATH * 2];
    assert(nk_platform_volume_info(volume_top, &kind, &is_root, resolved, sizeof(resolved)));
    assert(is_root);
    assert(nk_platform_volume_info(absolute_root, &kind, &is_root, resolved, sizeof(resolved)));
    assert(!is_root);
#if defined(_WIN32) || defined(_WIN64)
    assert(kind == NK_VOLUME_FIXED);
#else
    assert(kind == NK_VOLUME_NOT_CHECKED);
#endif

    /* The drive's top folder named directly is refused before a probe file is written. */
    char probe[NK_MAX_PATH * 2];
    assert(prepare_with_memstick(&session, &game, root1, volume_top) == NK_ERROR_MEMSTICK_ROOT_REFUSED);
    printf("[LAUNCH_TEST] top folder refused: %s\n", session.last_error);
    assert(strstr(session.last_error, "Emulated Memory Stick folder refused") != NULL);
    assert(strstr(session.last_error, "top folder of a whole drive") != NULL);
    assert(strstr(session.last_error, "Unset SR_MEMSTICK") != NULL);
    assert(session.memstick_root[0] == '\0');
#if defined(_WIN32) || defined(_WIN64)
    /* Its extended-length spelling is the same folder. */
    char extended_top[NK_MAX_PATH + 8];
    prefix_path(extended_top, sizeof(extended_top), "\\\\?\\", volume_top);
    assert(prepare_with_memstick(&session, &game, root1, extended_top) == NK_ERROR_MEMSTICK_ROOT_REFUSED);
    assert(strstr(session.last_error, "top folder of a whole drive") != NULL);
#endif

    /* A link to the drive's top folder is followed: refused, and nothing is made through it. */
    char top_link[NK_MAX_PATH + 32];
    launch_join_path(top_link, sizeof(top_link), root1, sep, "stick-to-top");
    if (!make_folder_link(top_link, volume_top)) {
        printf("[LAUNCH_TEST] NOT_RUN: this host cannot make a folder link\n");
        s_link_legs_not_run++;
        return;
    }
    assert(nk_platform_volume_info(top_link, &kind, &is_root, resolved, sizeof(resolved)));
    assert(is_root);
    assert(prepare_with_memstick(&session, &game, root1, top_link) == NK_ERROR_MEMSTICK_ROOT_REFUSED);
    assert(strstr(session.last_error, "top folder of a whole drive") != NULL);
    assert(strstr(session.last_error, "stick-to-top") != NULL);
    assert(session.memstick_root[0] == '\0');
    launch_join_path(probe, sizeof(probe), top_link, sep, ".nk_write_probe");
    assert(!nk_platform_file_exists(probe));
    remove_folder_link(top_link);

    /* A link to an ordinary folder on this computer's disk is judged by its target, and used. */
    char target[NK_MAX_PATH + 32];
    char folder_link[NK_MAX_PATH + 32];
    launch_join_path(target, sizeof(target), root1, sep, "stick-target");
    launch_join_path(folder_link, sizeof(folder_link), root1, sep, "stick-link");
    assert(nk_platform_mkdir_p(target));
    assert(make_folder_link(folder_link, target));
    char target_real[NK_MAX_PATH * 2];
    assert(nk_platform_real_path(target, target_real, sizeof(target_real)));
    assert(nk_platform_volume_info(folder_link, &kind, &is_root, resolved, sizeof(resolved)));
    assert(!is_root);
    assert(strcmp(resolved, target_real) == 0);
    assert(prepare_with_memstick(&session, &game, root1, folder_link) == NK_OK);
    assert(session.memstick_root[0] != '\0');
    /* A folder still to be made below the link is judged by the link's target and made. */
    char new_child[NK_MAX_PATH + 64];
    launch_join_path(new_child, sizeof(new_child), folder_link, sep, "new-stick");
    assert(prepare_with_memstick(&session, &game, root1, new_child) == NK_OK);
    assert(nk_platform_dir_exists(session.memstick_root));
    remove_folder_link(folder_link);
}

/* `length` characters of a folder path under `base`, in components of at most 50 characters,
   so no single component passes a host's name limit. The only caller keeps it inside
   NATIVE_TEST_PATH_MAX - 64, so the test helpers can walk and remove what it makes. */
static void path_padded_to(const char *base, size_t length, char *out, size_t cap) {
    const char sep = nk_platform_path_separator();
    size_t used = strlen(base);
    assert(cap > length + 1u && length > used + 1u);
    memcpy(out, base, used);
    while (length - used > 61u) {
        out[used++] = sep;
        memset(out + used, 'p', 50u);
        used += 50u;
    }
    out[used++] = sep;
    memset(out + used, 'q', length - used);
    out[length] = '\0';
}

/* #3859: the fixture gate in main() asks nk_platform_path_exceeds_limit whether the deepest
   scratch path it predicts can be made. Pin that answer to the host itself: the longest
   folder path the predicate accepts is one the host really makes, and the first one it
   refuses is one the host really refuses. A predicate with an off-by-one boundary, or one
   that always answers the same way, fails here, so the gate can neither skip a leg that
   fits nor run a leg this host cannot.

   The boundary is measured, not spelled: its length is MAX_PATH on Windows without the
   long-path opt-in and PATH_MAX on POSIX. The physical half stays inside the range the
   test helpers can walk: on POSIX nk_platform_mkdir_p copies the path into a 1024-byte
   buffer and native_test_remove_tree walks one of NATIVE_TEST_PATH_MAX (1024) bytes, so a
   host whose own limit is above that range cannot be measured by making a path at it. */
static void test_fixture_path_limit_is_real(const char *base) {
    const size_t reach = NATIVE_TEST_PATH_MAX - 64u;
    char path[8200 + 16];
    size_t low = strlen(base) + 2u, high = reach;
    assert(high > low);
    path_padded_to(base, low, path, sizeof(path));
    /* The gate in main() has already stopped the run, before this base was made, if the host
       refuses a path this deep under it, so a base that is almost at the limit is not here. */
    assert(!nk_platform_path_exceeds_limit(path, true));
    path_padded_to(base, high, path, sizeof(path));
    if (!nk_platform_path_exceeds_limit(path, true)) {
        /* The host's limit is past the longest path this check may make. Make that one, so a
           predicate that refuses a length the host really takes is still caught, and say
           which length was not measured. */
        assert(nk_platform_mkdir_p(path));
        assert(native_test_remove_tree(path));
        printf("[LAUNCH_TEST] READY the path-limit check: this host accepts a %lu-character "
               "folder path past the longest this check may make, and makes it; its own limit "
               "is longer than the fixture helpers can walk (#3859)\n",
               (unsigned long)high);
        return;
    }
    while (low + 1u < high) {
        const size_t mid = low + (high - low) / 2u;
        path_padded_to(base, mid, path, sizeof(path));
        if (nk_platform_path_exceeds_limit(path, true)) high = mid;
        else low = mid;
    }
    path_padded_to(base, low, path, sizeof(path));
    if (nk_platform_path_exceeds_limit(path, true) || !nk_platform_mkdir_p(path)) {
        fprintf(stderr, "the path limit at %lu characters: the predicate or the host refused "
                "the last path it accepts\n", (unsigned long)low);
        assert(0);
    }
    assert(native_test_remove_tree(path));
    path_padded_to(base, high, path, sizeof(path));
    if (!nk_platform_path_exceeds_limit(path, true) || nk_platform_mkdir_p(path)) {
        fprintf(stderr, "the path limit at %lu characters: the predicate or the host accepted "
                "the first path it refuses\n", (unsigned long)high);
        assert(0);
    }
    printf("[LAUNCH_TEST] READY the path-limit check: %lu characters is the longest folder "
           "path this host makes, and %lu the first it refuses (#3859)\n",
           (unsigned long)low, (unsigned long)high);
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--memstick-journal-probe") == 0) {
        return memstick_journal_probe(argv[2], argv[3]);
    }
    if (argc > 1 && strcmp(argv[1], "--image") == 0) {
        return write_launch_environment_probe();
    }
#if defined(_WIN32) || defined(_WIN64)
    /* The process relay_test_leave_holder leaves behind: it holds the output pipe it
       inherited until it is ended. */
    if (argc > 1 && strcmp(argv[1], "--output-holder") == 0) {
        Sleep(30000);
        return 0;
    }
#endif
#if defined(NK_LAUNCH_TEST_SEAMS)
    if (argc == 6 && strcmp(argv[1], "--keep-run-log-child") == 0) {
        return keep_run_log_child(argv[2], argv[3], argv[4], argv[5]);
    }
#endif

    native_test_create_root("launch-resolution");
    native_test_isolate_user_data_roots();
    native_test_assert_cache_root_isolated();
    native_test_assert_config_root_isolated();

#if defined(_WIN32) || defined(_WIN64)
    test_windows_data_directory_candidate_order();
#else
    test_posix_data_directory_rule();
#endif

    char cache_dir[512];
    assert(nk_platform_get_path(NK_PATH_CACHE, cache_dir, sizeof(cache_dir)));

    char sep = nk_platform_path_separator();
    char base[600];
    snprintf(base, sizeof(base), "%s%claunch_resolution_tests", cache_dir, sep);
    /* Fixture path gate (#3859): the legs below build scratch trees under `base` and drive the
       production move and Bring In code under saves folders there. A Bring In leg that has a
       named SKIP of its own (memstick_bring_in_skip_leg, #3854) is not counted here: it
       reports itself and the run ends in exit 77. What this gate predicts is the deepest path
       of a leg that has none, and so asserts on a scratch folder where the host refuses it:
       the completion receipt of the left-by-choice fixture, "memstick-leave-out" (19
       characters), saves + ".nakagawa-migration/bring-in/test09999/" + 64 hex characters +
       ".json" (saves + 109, so base + 128). The whole-save collision journal (70 characters
       under base) and the planner's fixture file (54 under its root) are shorter, and every
       folder here is shorter than the file in it, so the file is what a host's limit reaches
       first. If the host refuses it, do not assert on a scratch folder: name the SKIP and stop
       before any fixture, base itself included: a base the host cannot make is the same
       refusal, named before it is asserted on. Counting a leg that skips itself would skip a
       suite this host runs. */
    {
        static const char k_deepest_suffix[] =
            "/memstick-leave-out/.nakagawa-migration/bring-in/test09999/"
            "0000000000000000000000000000000000000000000000000000000000000000.json";
        char deepest[NK_MAX_PATH * 2];
        const int written = snprintf(deepest, sizeof(deepest), "%s%s", base, k_deepest_suffix);
        const bool named = written > 0 && (size_t)written < sizeof(deepest) &&
                           (size_t)written < NK_MAX_PATH;
        if (!named || nk_platform_path_exceeds_limit(deepest, false)) {
            ++s_fixture_path_legs_not_run;
            printf("[LAUNCH_TEST] SKIP launch-resolution fixture legs: the deepest scratch "
                   "path they need is the file %lu characters (%s), and this host's file-path "
                   "limit refuses it (#3859). Rerun with a shorter TEMP or TMPDIR to run "
                   "them\n",
                   (unsigned long)strlen(deepest), deepest);
            native_test_assert_real_config_untouched();
            printf("SKIP launch_resolution_test (exit 77): %d fixture leg group(s) were "
                   "NOT_RUN because their paths pass this host's file-path limit; each is "
                   "named above (#3859)\n",
                   s_fixture_path_legs_not_run);
            return 77;
        }
    }
    assert(nk_platform_mkdir_p(base));
    test_fixture_open(base, sep);
    test_fixture_path_limit_is_real(base);
    test_homebrew_folder_named_as_picked(base);
    test_project_font_root(base, sep);
    test_memstick_layout(base, sep);
    test_memstick_save_collision(base);
    test_memstick_save_collision_names_a_too_long_path(base);
    test_memstick_first_move_names_a_too_long_path(base);
#if !defined(_WIN32) && !defined(_WIN64)
    test_memstick_skipped_slot(base);
#endif
    test_memstick_save_planner(base);
    test_memstick_journal_restart(base);
    test_sync_reports_a_write_lost_before(base);
    test_memstick_copies_keep_the_date(base);
    test_memstick_bring_in(base);
    test_memstick_bring_in_whole_or_nothing(base);
    test_memstick_bring_in_asks_at_every_file(base);
    test_memstick_bring_in_look(base);
    test_memstick_reading_owners_asks_at_every_receipt(base);
    test_memstick_bring_in_supersedes_unpublished(base);
    test_memstick_bring_in_finishes_without_its_source(base);
    test_memstick_bring_in_names_a_too_long_path(base);
    test_memstick_bring_in_damaged_journal_is_not_a_long_path(base);
    test_memstick_bring_in_checks_nested_folders(base);
    test_memstick_full_legacy(base);
    test_homebrew_new_version_takes_the_folder(base);
    test_homebrew_old_records_follow_the_move(base);
    test_homebrew_other_records_give_nothing(base);
    test_memstick_moves_a_read_only_file(base);
    test_memstick_loose_occupant_blocks_resume(base);
    test_memstick_bring_in_after_full_move(base);
    test_memstick_changed_after_move(base);
    test_memstick_changed_new_folder(base);
    test_memstick_changed_unreadable_new_folder(base);
    test_memstick_leave_out_by_choice(base);
    test_memstick_claims_record(base);
    test_memstick_claims_rename();
    test_memstick_ownership(base);
    test_memstick_first_move_refuses_an_unjournalled_stick(base);
    test_memstick_first_move_names_a_damaged_journal(base);
    test_memstick_move_again_after_the_by_hand_steps(base);
    test_memstick_promotion_verifies_the_whole_stick(base);
    test_memstick_stopped_promotion_with_a_later_save(base);
    test_memstick_first_move_names_a_stale_plan(base);
    test_memstick_set_aside_unfinished_move(base);
    test_memstick_first_move_sets_strays_aside(base);
    test_memstick_changed_save_sets_nothing_aside(base);
    test_memstick_first_move_keeps_a_clashing_file(base);
    test_memstick_plan_that_leaves_a_save_off_is_refused(base);
    test_memstick_leave_out_after_an_unwritten_plan(base);
    test_memstick_left_out_folder_in_another_case(base);
    test_memstick_first_move_clears_a_cut_off_copy(base);
    test_memstick_kept_copy_for_two_folders(base);
    test_memstick_stock_plan_source_limit(base);
#if !defined(_WIN32) && !defined(_WIN64)
    test_memstick_ownership_leaves_odd_entries_out(base);
    test_memstick_stock_discovery_reports_a_linked_slot(base);
#endif

    char iso_path[700];
    snprintf(iso_path, sizeof(iso_path), "%s%cgame.iso", base, sep);
    write_file(iso_path, "NOT-A-REAL-ISO");
    test_developer_executable_path_fit(base, iso_path);

    NkGameEntry game;
    NkLaunchSession session;

    /* 1. Extensionless executable: <executable>_image.bin must be found.
     *
     * The runtime binary normally has no extension on POSIX, so the sibling
     * image probe must fire for the extensionless spelling of the selected
     * title's own build product, and src/rt/driver.c must never be started
     * without --image. The fixture lives under the title-owned build layout.
     */
    printf("[LAUNCH_TEST] Subtest 1: extensionless executable sibling image\n");
    fflush(stdout);
    char root1[700];
    char exe_noext[800];
    char img_noext[900];
    snprintf(root1, sizeof(root1), "%s%croot1", base, sep);
    snprintf(exe_noext, sizeof(exe_noext), "%s%cbuild%csynthetic%csynthetic",
             root1, sep, sep, sep);
    snprintf(img_noext, sizeof(img_noext), "%s%cbuild%csynthetic%csynthetic_image.bin",
             root1, sep, sep, sep);
    assert(nk_platform_mkdir_p(root1));
    {
        char exe_parent[800];
        snprintf(exe_parent, sizeof(exe_parent), "%s%cbuild%csynthetic",
                 root1, sep, sep);
        assert(nk_platform_mkdir_p(exe_parent));
    }
    write_file(exe_noext, "binary");
    write_file(img_noext, "image");

    make_game(&game, iso_path);
    make_catalog_data_root(root1, game.title_id);
    assert(nk_launch_prepare_session(&session, &game, root1) == NK_OK);
    assert(ends_with(session.executable_path, "synthetic"));
    assert(ends_with(session.image_path, "synthetic_image.bin"));

    test_platform_path_is_absolute_table();
    test_platform_path_is_device_table();
#if defined(_WIN32) || defined(_WIN64)
    test_launch_refuses_device_paths(root1, iso_path);
#else
    test_launch_allows_windows_device_names_on_posix(root1, iso_path);
#endif
    test_memstick_root_verdict_table();
    test_memstick_root_guard(root1, iso_path);

    /* 2. A writable, title-specific memory stick root must be resolved.
     *
     * The literal relative "saves" is what the hard-coded value used to be;
     * anything that still equals it means the resolution did not run. */
    printf("[LAUNCH_TEST] Subtest 2: writable memory stick root\n");
    fflush(stdout);
    assert(session.memstick_root[0] != 0);
    assert(strcmp(session.memstick_root, "saves") != 0);
    assert(nk_platform_dir_exists(session.memstick_root));

    /* 2b. An inherited SR_MEMSTICK is honoured, so a wrapper can redirect a launched title. */
    {
        const char *prev = getenv("SR_MEMSTICK");
        char prev_copy[1024] = "";
        char forced[900];
        static NkLaunchSession forced_session;
        bool had = prev != NULL;
        if (had) snprintf(prev_copy, sizeof(prev_copy), "%s", prev);
        snprintf(forced, sizeof(forced), "%s%cforced-ms", root1, sep);
        set_environment_value("SR_MEMSTICK", forced);
        assert(nk_launch_prepare_session(&forced_session, &game, root1) == NK_OK);
        assert(strstr(forced_session.memstick_root, "forced-ms") != NULL);
        assert(nk_platform_dir_exists(forced_session.memstick_root));
        /* An unusable SR_MEMSTICK refuses the launch instead of using the real stick. */
        snprintf(forced, sizeof(forced), "%s%cms-blocker", root1, sep);
        write_file(forced, "not a directory");
        snprintf(forced, sizeof(forced), "%s%cms-blocker%csub", root1, sep, sep);
        set_environment_value("SR_MEMSTICK", forced);
        memset(&forced_session, 0, sizeof(forced_session));
        assert(nk_launch_prepare_session(&forced_session, &game, root1) == NK_ERROR_IO);
        assert(strstr(forced_session.last_error, "SR_MEMSTICK") != NULL);
        assert(forced_session.memstick_root[0] == 0);
        restore_environment_value("SR_MEMSTICK", prev_copy, had);
    }

    /* 2c. Audit 2026-11-17 (F-acb0b625, F-53be42f7): the prepared_root/disc/game.iso fallback
     * is formed by the checked join. A prepared root whose fallback does not fit the session's
     * ISO path is refused by name: it used to pass the existence check at full length and then
     * be stored cut, so PSP_ISO named another file. An empty prepared root has no fallback: it
     * used to probe <filesystem root>/disc/game.iso. */
    {
        static NkLaunchSession fallback_session;
        NkGameEntry fallback_game;
        char missing_iso[800];
        char long_container[800];
        char long_root[NK_MAX_PATH];
        char long_disc[NK_MAX_PATH + 16];
        char long_iso[NK_MAX_PATH + 32];
        char absolute_root1[NK_MAX_PATH];
        snprintf(missing_iso, sizeof(missing_iso), "%s%cmissing-source.iso", root1, sep);
        assert(!nk_platform_file_exists(missing_iso));

        make_game(&fallback_game, missing_iso);
        assert(nk_launch_prepare_session(&fallback_session, &fallback_game, root1) ==
               NK_ERROR_FILE_NOT_FOUND);
        assert(strstr(fallback_session.last_error, "Game source ISO not found") != NULL);

        /* A prepared root 505 bytes long: "<root>/disc/game.iso" is 519, past the 511 the
         * session holds. The Windows extended-length form lets the fixture exist on a host
         * without long-path support. */
        assert(nk_platform_absolute_path(root1, absolute_root1, sizeof(absolute_root1)));
#if defined(_WIN32) || defined(_WIN64)
        snprintf(long_container, sizeof(long_container), "\\\\?\\%s%clong-prepared",
                 absolute_root1, sep);
#else
        snprintf(long_container, sizeof(long_container), "%s%clong-prepared", absolute_root1,
                 sep);
#endif
        size_t long_length = strlen(long_container);
        assert(long_length + 2u < 505u);
        memcpy(long_root, long_container, long_length + 1u);
        while (long_length < 505u) {
            size_t component = 505u - long_length - 1u;
            if (component > 200u) component = 200u;
            if (component == 0u) {
                long_root[long_length++] = 'x';
                long_root[long_length] = '\0';
                break;
            }
            long_root[long_length++] = sep;
            memset(long_root + long_length, 'p', component);
            long_length += component;
            long_root[long_length] = '\0';
        }
        assert(strlen(long_root) == 505u);
        snprintf(long_disc, sizeof(long_disc), "%s%cdisc", long_root, sep);
        snprintf(long_iso, sizeof(long_iso), "%s%cgame.iso", long_disc, sep);
        assert(nk_platform_mkdir_p(long_disc));
        write_file_utf8(long_iso, "NOT-A-REAL-ISO");
        assert(nk_platform_file_exists(long_iso));
        memcpy(fallback_game.prepared_root, long_root, strlen(long_root) + 1u);
        NkResult long_result =
            nk_launch_prepare_session(&fallback_session, &fallback_game, root1);
        assert(long_result == NK_ERROR_PATH_TOO_LONG);
        assert(strstr(fallback_session.last_error, "too long") != NULL);
        assert(nk_platform_remove_tree(long_container, NULL));
    }

    /* 3. A .exe name still has its extension replaced, not appended to. */
    printf("[LAUNCH_TEST] Subtest 3: .exe extension is replaced\n");
    fflush(stdout);
    char root2[700];
    char exe_dot[800];
    char img_dot[900];
    snprintf(root2, sizeof(root2), "%s%croot2", base, sep);
    snprintf(exe_dot, sizeof(exe_dot), "%s%cbuild%csynthetic%csynthetic.exe",
             root2, sep, sep, sep);
    snprintf(img_dot, sizeof(img_dot), "%s%cbuild%csynthetic%csynthetic_image.bin",
             root2, sep, sep, sep);
    {
        char exe_parent[800];
        snprintf(exe_parent, sizeof(exe_parent), "%s%cbuild%csynthetic",
                 root2, sep, sep);
        assert(nk_platform_mkdir_p(exe_parent));
    }
    write_file(exe_dot, "binary");
    write_file(img_dot, "image");

    make_game(&game, iso_path);
    make_catalog_data_root(root2, game.title_id);
    assert(nk_launch_prepare_session(&session, &game, root2) == NK_OK);
    assert(ends_with(session.executable_path, "synthetic.exe"));
    assert(ends_with(session.image_path, "synthetic_image.bin"));

    /* 4. A dot in a DIRECTORY component is not an extension.
     *
     * A root such as <base>/nested.d/build/<title>/<title> must probe
     * <title>_image.bin beside the executable, not <root>_image.bin. Scanning
     * the whole path for the last '.' gets this wrong; scanning only the final
     * component gets it right. */
    printf("[LAUNCH_TEST] Subtest 4: dotted directory is not an extension\n");
    fflush(stdout);
    char dotted_dir[700];
    snprintf(dotted_dir, sizeof(dotted_dir), "%s%cnested.d", base, sep);
    assert(nk_platform_mkdir_p(dotted_dir));

    char exe_nested[800];
    char img_nested[900];
    snprintf(exe_nested, sizeof(exe_nested), "%s%cbuild%csynthetic%csynthetic",
             dotted_dir, sep, sep, sep);
    snprintf(img_nested, sizeof(img_nested), "%s%cbuild%csynthetic%csynthetic_image.bin",
             dotted_dir, sep, sep, sep);
    {
        char exe_parent[800];
        snprintf(exe_parent, sizeof(exe_parent), "%s%cbuild%csynthetic",
                 dotted_dir, sep, sep);
        assert(nk_platform_mkdir_p(exe_parent));
    }
    write_file(exe_nested, "binary");
    write_file(img_nested, "image");

    make_game(&game, iso_path);
    make_catalog_data_root(dotted_dir, game.title_id);
    assert(nk_launch_prepare_session(&session, &game, dotted_dir) == NK_OK);
    assert(ends_with(session.image_path, "synthetic_image.bin"));

    /* 5. The catalog build-layout convention.
     *
     * src/core/nk_launch.c resolves a runtime by probing
     * build/<title_id>/<title_id>[.exe] and its sibling <...>_image.bin, and it
     * takes the load addresses from the generated title catalog. Nothing in the
     * tree used to be BUILT under that layout, so the whole path was unreachable:
     * every fixture built as build/<other-name>/<other_stem>.exe and no launch
     * could resolve. The display-smoke fixture is built as its own title id
     * precisely so this path is exercised, and this subtest pins the convention
     * on both hosts -- the extensionless spelling is used deliberately so the
     * POSIX shape is covered on Windows too. */
    printf("[LAUNCH_TEST] Subtest 5: catalog build-layout convention\n");
    fflush(stdout);
    char build_dir[800];
    snprintf(build_dir, sizeof(build_dir), "%s%cbuild%cdisplay-smoke-v1", base, sep, sep);
    assert(nk_platform_mkdir_p(build_dir));

    char exe_catalog[900];
    char img_catalog[1000];
    snprintf(exe_catalog, sizeof(exe_catalog), "%s%cdisplay-smoke-v1", build_dir, sep);
    snprintf(img_catalog, sizeof(img_catalog), "%s%cdisplay-smoke-v1_image.bin", build_dir, sep);
    write_file(exe_catalog, "binary");
    write_file(img_catalog, "image");

    char data_dir[900];
    char expected_data_dir[900];
    snprintf(data_dir, sizeof(data_dir), "%s%ctests%cfixtures%cdisplay_smoke", base, sep, sep, sep);
    assert(nk_platform_mkdir_p(data_dir));
    assert(nk_platform_absolute_path(data_dir, expected_data_dir, sizeof(expected_data_dir)));

    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00006");
    snprintf(game.title_id, sizeof(game.title_id), "display-smoke-v1");
    snprintf(game.title_name, sizeof(game.title_name), "Nakagawa Display Smoke Fixture");

    assert(nk_launch_prepare_session(&session, &game, base) == NK_OK);
    assert(nk_launch_runtime_available(base, "display-smoke-v1"));
    assert(ends_with(session.executable_path, "display-smoke-v1"));
    assert(ends_with(session.image_path, "display-smoke-v1_image.bin"));
    assert(strcmp(session.dataroot_path, expected_data_dir) == 0);
    /* The addresses must come from the catalog, not from a constant. */
    assert(session.base_address == 0x08810000u);
    assert(session.entry_point == 0x08810000u);
    NkTitleEntrySnapshot display_snapshot = {0};
    assert(lookup_title_snapshot("display-smoke-v1", &display_snapshot));
    assert(strcmp(display_snapshot.entry.game_name, "display-smoke") == 0);
    nk_title_catalog_snapshot_release(&display_snapshot);

    /* 6. A manifest may choose a build name that is different from its
     * versioned title id. The parser must retain it and launch discovery must
     * probe the manager's build/<game_name>/<game_name> layout. */
    printf("[LAUNCH_TEST] Subtest 6: manifest-selected game name\n");
    fflush(stdout);
    char custom_manifest[900];
    char custom_build_dir[900];
    char custom_exe[1000];
    char custom_img[1100];
    char custom_data[1000];
    char custom_ms[1000];
    char custom_root_a[1000];
    char custom_root_b[1000];
    snprintf(custom_manifest, sizeof(custom_manifest), "%s%claunch-name-test.json", base, sep);
    snprintf(custom_build_dir, sizeof(custom_build_dir), "%s%cbuild%ccustom-launch", base, sep, sep);
    snprintf(custom_exe, sizeof(custom_exe), "%s%ccustom-launch", custom_build_dir, sep);
    snprintf(custom_img, sizeof(custom_img), "%s%ccustom-launch_image.bin", custom_build_dir, sep);
    snprintf(custom_data, sizeof(custom_data), "%s%ccustom-data", base, sep);
    snprintf(custom_ms, sizeof(custom_ms), "%s%ccustom-ms", base, sep);
    snprintf(custom_root_a, sizeof(custom_root_a), "%s%ccustom-root-a", base, sep);
    snprintf(custom_root_b, sizeof(custom_root_b), "%s%ccustom-root-b", base, sep);
    const char *custom_manifest_json =
        "{\"schema_version\":1,\"id\":\"launch-name-test-v1\","
        "\"game_name\":\"custom-launch\",\"display_name\":\"Launch Name Test\","
        "\"kind\":\"synthetic\","
        "\"executable\":{\"base\":142737408,\"entry\":142737408,"
        "\"bss_metadata_source\":\"elf\",\"extra_executable_spans\":[]},"
        "\"modules\":[],\"filesystem\":{\"data_root\":\"custom-data\","
        "\"memory_stick_root\":\"custom-ms\",\"device_prefixes\":[\"host0:\"],"
        "\"loose_content_roots\":["
        "{\"root\":\"custom-root-a\",\"mount\":\"data\",\"precedence\":10},"
        "{\"root\":\"custom-root-b\",\"mount\":\"data\",\"precedence\":20}]},"
        "\"hle_profile\":\"standard\",\"feature_requirements\":[\"allegrex\"],"
        "\"verification_profile\":\"smoke\"}";
    write_file(custom_manifest, custom_manifest_json);
    assert(nk_platform_mkdir_p(custom_build_dir));
    assert(nk_platform_mkdir_p(custom_data));
    assert(nk_platform_mkdir_p(custom_ms));
    assert(nk_platform_mkdir_p(custom_root_a));
    assert(nk_platform_mkdir_p(custom_root_b));
    write_file(custom_exe, "binary");
    write_file(custom_img, "image");

    char custom_error[512];
    assert(nk_title_manifest_load_overlay_ext(custom_manifest, false,
                                              custom_error, sizeof(custom_error)));
    NkTitleEntrySnapshot custom_snapshot = {0};
    const NkTitleEntry *custom_entry = lookup_title_snapshot(
        "launch-name-test-v1", &custom_snapshot);
    assert(custom_entry != NULL);
    assert(strcmp(custom_entry->game_name, "custom-launch") == 0);
    make_game(&game, iso_path);
    game.disc_id[0] = '\0';
    snprintf(game.title_id, sizeof(game.title_id), "launch-name-test-v1");
    assert(nk_launch_prepare_session(&session, &game, base) == NK_OK);
    assert(nk_launch_runtime_available(base, "launch-name-test-v1"));
    assert(ends_with(session.executable_path, "custom-launch"));
    assert(ends_with(session.image_path, "custom-launch_image.bin"));
    assert(strstr(session.dataroot_path, "custom-data") != NULL);
    assert(strstr(session.memstick_root, "custom-ms") != NULL);
    assert(strstr(session.loose_content_roots, "custom-root-a\tdata\t10\t0\t0\n") != NULL);
    assert(strstr(session.loose_content_roots, "custom-root-b\tdata\t20\t0\t0\n") != NULL);
    /* Audit 2026-11-17 (F-1c5f0ea0): from a relative root the catalog's memory_stick_root is
     * stored absolute. The child starts in the session's working directory, so a relative
     * SR_MEMSTICK named <root>/<root>/custom-ms there, not the folder checked writable here. */
    {
        char saved_cwd[1024];
        char expected_ms[NK_MAX_PATH];
        static NkLaunchSession relative_session;
        assert(nk_platform_absolute_path(custom_ms, expected_ms, sizeof(expected_ms)));
        test_get_cwd(saved_cwd, sizeof(saved_cwd));
        test_set_cwd(base);
        NkResult relative_result = nk_launch_prepare_session(&relative_session, &game, ".");
        test_set_cwd(saved_cwd);
        assert(relative_result == NK_OK);
        assert(nk_platform_path_is_absolute(relative_session.memstick_root));
        assert(strcmp(relative_session.memstick_root, expected_ms) == 0);
    }
    nk_title_catalog_clear_overlay();
    nk_title_catalog_snapshot_release(&custom_snapshot);
    remove(custom_exe);
    remove(custom_img);
    remove(custom_manifest);
    test_rmdir(custom_build_dir);
    test_rmdir(custom_data);
    test_rmdir(custom_ms);
    test_rmdir(custom_root_a);
    test_rmdir(custom_root_b);

    /* 7. A promoted staging root is the source-side launch contract: the
     * staged EBOOT is checked, decoded XB data is preferred over the catalog's
     * repository-relative data root, and saves are scoped below the game. */
    printf("[LAUNCH_TEST] Subtest 7: staged EBOOT and VFS roots\n");
    fflush(stdout);
    char staged_root[800];
    char staged_eboot[900];
    char staged_data_root[900];
    char staged_data_relative[NK_MAX_PATH];
    snprintf(staged_root, sizeof(staged_root), "%s%cstaged-game", base, sep);
    snprintf(staged_eboot, sizeof(staged_eboot), "%s%cEBOOT.BIN", staged_root, sep);
    NkTitleEntrySnapshot staged_snapshot = {0};
    const NkTitleEntry *staged_entry = lookup_title_snapshot(
        "display-smoke-v1", &staged_snapshot);
    assert(staged_entry != NULL && staged_entry->data_root != NULL);
    assert(strlen(staged_entry->data_root) < sizeof(staged_data_relative));
    snprintf(staged_data_relative, sizeof(staged_data_relative), "%s",
             staged_entry->data_root);
    for (size_t i = 0; staged_data_relative[i]; i++) {
        if (staged_data_relative[i] == '/') staged_data_relative[i] = sep;
    }
    int staged_data_written = snprintf(staged_data_root, sizeof(staged_data_root),
                                       "%s%c%s", staged_root, sep,
                                       staged_data_relative);
    assert(staged_data_written > 0 &&
           (size_t)staged_data_written < sizeof(staged_data_root));
    assert(nk_platform_mkdir_p(staged_data_root));
    write_valid_elf(staged_eboot, 0x08810000u, 0x08810000u);
    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00006");
    snprintf(game.title_id, sizeof(game.title_id), "display-smoke-v1");
    assert(strlen(staged_root) < sizeof(game.prepared_root));
    memcpy(game.prepared_root, staged_root, strlen(staged_root) + 1);
    game.assets_staged = true;
    NkLaunchExecutableInfo staged_info;
    char staged_error[256];
    assert(nk_launch_validate_staged_executable(&game,
                                                staged_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) == NK_OK);
    assert(staged_info.is_elf == true);
    assert(staged_info.has_bss == true);
    assert(staged_info.load_base == 0x08810000u);
    assert(staged_info.entry_in_executable_segment == true);
    assert(staged_info.bss_start == 0x08810010u);
    assert(staged_info.bss_end == 0x08810020u);
    assert(nk_launch_prepare_session(&session, &game, base) == NK_OK);
    assert(session.staged_executable_checked == true);
    assert(session.staged_executable_info.is_elf == true);
    assert(ends_with(session.staged_executable_path, "EBOOT.BIN"));
    printf("[LAUNCH_TEST] staged data_root=%s memstick=%s\n",
           session.dataroot_path, session.memstick_root);
    fflush(stdout);
    assert(strstr(session.dataroot_path, "staged-game") != NULL);
    assert(strstr(session.dataroot_path, staged_data_relative) != NULL);
    assert(strstr(session.memstick_root, "staged-game") != NULL);
    assert(strstr(session.memstick_root, "memstick") != NULL);
#if defined(NK_LAUNCH_TEST_SEAMS)
    expect_derived_memstick_refused("staged copy", &session, &game, base);
#else
    printf("[LAUNCH_TEST] staged copy refusal: NOT_RUN (built without NK_LAUNCH_TEST_SEAMS)\n");
#endif

    write_valid_elf(staged_eboot, 0x08811000u, 0x08811000u);
    assert(nk_launch_validate_staged_executable(&game,
                                                staged_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) != NK_OK);

    /* A manifest with base 0 must fail closed when the staged ELF load base is non-zero. */
    NkTitleEntry base0_entry = *staged_entry;
    base0_entry.executable_base = 0;
    base0_entry.has_executable_base = true;
    write_valid_elf(staged_eboot, 0x08810000u, staged_entry->executable_entry);
    assert(nk_launch_validate_staged_executable(&game,
                                                &base0_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) != NK_OK);
    assert(strstr(staged_error, "load base does not match") != NULL);

    /* A manifest with base 0 and entry 0 succeeds when the staged ELF matches. */
    base0_entry.executable_entry = 0;
    base0_entry.has_executable_entry = true;
    write_valid_elf(staged_eboot, 0, 0);
    assert(nk_launch_validate_staged_executable(&game,
                                                &base0_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) == NK_OK);
    assert(staged_info.load_base == 0);

    /* A manifest with entry 0 must fail closed when the staged ELF entry does not match. */
    NkTitleEntry entry0 = *staged_entry;
    entry0.executable_entry = 0;
    entry0.has_executable_entry = true;
    write_valid_elf(staged_eboot, staged_entry->executable_base, staged_entry->executable_base);
    assert(nk_launch_validate_staged_executable(&game,
                                                &entry0,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) != NK_OK);
    assert(strstr(staged_error, "entry point does not match") != NULL);

    /* e_entry 0 with a module_start export: the PSP starts the image at module_start. */
    NkTitleEntry start_entry = *staged_entry;
    start_entry.executable_entry = staged_entry->executable_base + 4u;
    start_entry.has_executable_entry = true;
    write_module_start_elf(staged_eboot, staged_entry->executable_base, 0);
    assert(nk_launch_validate_staged_executable(&game,
                                                &start_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) == NK_OK);
    assert(staged_info.entry_in_executable_segment == true);
    start_entry.executable_entry = 0;
    assert(nk_launch_validate_staged_executable(&game,
                                                &start_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) != NK_OK);
    assert(strstr(staged_error, "entry point does not match") != NULL);


    write_file(staged_eboot, "not-an-executable");
    assert(nk_launch_validate_staged_executable(&game,
                                                staged_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) != NK_OK);

    /* A retail-shaped ~PSP container is a recognized source boundary, but it
     * is not reported as an ELF validation result. */
    write_psp_container(staged_eboot);
    assert(nk_launch_validate_staged_executable(&game,
                                                staged_entry,
                                                &staged_info, staged_error,
                                                sizeof(staged_error)) == NK_OK);
    assert(staged_info.is_psp_container == true);
    assert(staged_info.is_elf == false);
    nk_title_catalog_snapshot_release(&staged_snapshot);
    remove(staged_eboot);
    /* `memstick` may have been created by preparation. */
    {
        char memstick[900];
        snprintf(memstick, sizeof(memstick), "%s%cmemstick", staged_root, sep);
        test_rmdir(memstick);
    }
    test_rmdir(staged_data_root);
    {
        char parent[900];
        size_t root_length = strlen(staged_root);
        snprintf(parent, sizeof(parent), "%s", staged_data_root);
        for (;;) {
            char *last_separator = strrchr(parent, sep);
            if (!last_separator || (size_t)(last_separator - parent) <= root_length) break;
            *last_separator = '\0';
            test_rmdir(parent);
        }
    }
    test_rmdir(staged_root);

    /* 8. A title the catalog does not describe is refused, not launched at a
     * guessed address. */
    printf("[LAUNCH_TEST] Subtest 8: unknown title fails closed\n");
    fflush(stdout);
    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "ZZZZ99999");
    snprintf(game.title_id, sizeof(game.title_id), "not-a-catalog-title");
    /* The catalog refuses it by name, before any runtime is looked for: a runtime
     * missing under `base` must not be what makes this subtest pass. */
    assert(nk_launch_prepare_session(&session, &game, base) == NK_ERROR_UNSUPPORTED_TITLE);
    assert(strstr(session.last_error, "No catalog entry describes this title") != NULL);
    assert(strstr(session.last_error, "not-a-catalog-title") != NULL);

    /* 9. A stale retail-shaped build must not satisfy a second title (#366).
     *
     * The legacy generic candidates probed build/<retail> BEFORE the
     * manifest-selected build/<game_name> and build/<title_id> layouts, so a
     * stale sibling-title binary in the workspace won executable discovery
     * for an unrelated selected title. The stale artifacts below are
     * source-owned synthetic stand-ins, not retail bytes. */
    printf("[LAUNCH_TEST] Subtest 9: stale retail build cannot satisfy second title\n");
    fflush(stdout);
    char root9[700];
    char stale_dir[800];
    char stale_exe[900];
    snprintf(root9, sizeof(root9), "%s%croot9", base, sep);
    snprintf(stale_dir, sizeof(stale_dir), "%s%cbuild%chst", root9, sep, sep);
    assert(nk_platform_mkdir_p(stale_dir));
    snprintf(stale_exe, sizeof(stale_exe), "%s%chst.exe", stale_dir, sep);
    write_file(stale_exe, "MZfake");
    snprintf(stale_exe, sizeof(stale_exe), "%s%chst", stale_dir, sep);
    write_file(stale_exe, "binary");
    snprintf(stale_exe, sizeof(stale_exe), "%s%chst_image.bin", stale_dir, sep);
    write_file(stale_exe, "image");
    snprintf(stale_exe, sizeof(stale_exe), "%s%chst.exe", root9, sep);
    write_file(stale_exe, "MZfake");
    snprintf(stale_exe, sizeof(stale_exe), "%s%chst", root9, sep);
    write_file(stale_exe, "binary");
    snprintf(stale_exe, sizeof(stale_exe), "%s%chst_image.bin", root9, sep);
    write_file(stale_exe, "image");
    {
        char runtime_dir[800];
        snprintf(runtime_dir, sizeof(runtime_dir), "%s%cruntime", root9, sep);
        assert(nk_platform_mkdir_p(runtime_dir));
        snprintf(stale_exe, sizeof(stale_exe), "%s%cruntime%chst_image.bin",
                 root9, sep, sep);
        write_file(stale_exe, "image");
    }

    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005");
    snprintf(game.title_id, sizeof(game.title_id), "pspdev-phase5-v1");
    make_catalog_data_root(root9, game.title_id);
    assert(nk_launch_prepare_session(&session, &game, root9) != NK_OK);
    assert(strstr(session.last_error, "Runtime binary not found") != NULL);
    assert(strstr(session.last_error, "hst") == NULL);
    assert(nk_launch_runtime_available(root9, "pspdev-phase5-v1") == false);

    /* The second title's OWN runtime (its catalog game_name layout) satisfies
     * it, even while every stale artifact above still exists. */
    {
        NkTitleEntrySnapshot t2_snapshot = {0};
        const NkTitleEntry *t2 = lookup_title_snapshot(
            "pspdev-phase5-v1", &t2_snapshot);
        char t2_dir[800];
        char t2_exe[900];
        char t2_img[900];
        assert(t2 != NULL && t2->game_name != NULL);
        snprintf(t2_dir, sizeof(t2_dir), "%s%cbuild%c%s", root9, sep, sep,
                 t2->game_name);
        assert(nk_platform_mkdir_p(t2_dir));
        snprintf(t2_exe, sizeof(t2_exe), "%s%c%s", t2_dir, sep, t2->game_name);
        snprintf(t2_img, sizeof(t2_img), "%s%c%s_image.bin", t2_dir, sep,
                 t2->game_name);
        write_file(t2_exe, "binary");
        write_file(t2_img, "image");
        assert(nk_launch_prepare_session(&session, &game, root9) == NK_OK);
        assert(strstr(session.executable_path, t2->game_name) != NULL);
        assert(strstr(session.executable_path, "build") != NULL);
        assert(strstr(session.image_path, "hst") == NULL);
        assert(strstr(session.image_path, "_image.bin") != NULL);
        assert(nk_launch_runtime_available(root9, "pspdev-phase5-v1") == true);
        remove(t2_exe);
        remove(t2_img);
        nk_title_catalog_snapshot_release(&t2_snapshot);
    }

    /* 10. A root-level retail-shaped binary cannot satisfy any other title,
     * and the generic API accepts only a root DIRECTORY: handing it the exact
     * retail file path does not create an explicit-legacy escape. */
    printf("[LAUNCH_TEST] Subtest 10: root retail binary and file-root escape rejected\n");
    fflush(stdout);
    char root10[700];
    char root10_file[800];
    snprintf(root10, sizeof(root10), "%s%croot10", base, sep);
    assert(nk_platform_mkdir_p(root10));
    snprintf(root10_file, sizeof(root10_file), "%s%chst.exe", root10, sep);
    write_file(root10_file, "MZfake");
    snprintf(root10_file, sizeof(root10_file), "%s%chst", root10, sep);
    write_file(root10_file, "binary");
    snprintf(root10_file, sizeof(root10_file), "%s%chst_image.bin", root10, sep);
    write_file(root10_file, "image");
    snprintf(root10_file, sizeof(root10_file), "%s%chst.exe", root10, sep);

    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005");
    snprintf(game.title_id, sizeof(game.title_id), "pspdev-phase5-v1");
    assert(nk_launch_prepare_session(&session, &game, root10) != NK_OK);
    assert(strstr(session.last_error, "Runtime binary not found") != NULL);
    assert(strstr(session.last_error, "hst") == NULL);
    assert(nk_launch_runtime_available(root10, "pspdev-phase5-v1") == false);
    /* Explicit file path handed to the generic API: refused, not launched. */
    assert(nk_launch_prepare_session(&session, &game, root10_file) != NK_OK);
    assert(strstr(session.last_error, "Runtime binary not found") != NULL);

    /* 11. Retail-specific image candidates cannot satisfy another title. */
    printf("[LAUNCH_TEST] Subtest 11: retail image cannot satisfy second title\n");
    fflush(stdout);
    char root11[700];
    char t2_dir11[800];
    char t2_exe11[900];
    char plant[900];
    snprintf(root11, sizeof(root11), "%s%croot11", base, sep);
    assert(nk_platform_mkdir_p(root11));
    {
        NkTitleEntrySnapshot t2_snapshot = {0};
        const NkTitleEntry *t2 = lookup_title_snapshot(
            "pspdev-phase5-v1", &t2_snapshot);
        assert(t2 != NULL && t2->game_name != NULL);
        snprintf(t2_dir11, sizeof(t2_dir11), "%s%cbuild%c%s", root11, sep, sep,
                 t2->game_name);
        assert(nk_platform_mkdir_p(t2_dir11));
        snprintf(t2_exe11, sizeof(t2_exe11), "%s%c%s.exe", t2_dir11, sep,
                 t2->game_name);
        write_file(t2_exe11, "MZfake");
        nk_title_catalog_snapshot_release(&t2_snapshot);
    }
    snprintf(plant, sizeof(plant), "%s%chst_image.bin", t2_dir11, sep);
    write_file(plant, "image");
    snprintf(plant, sizeof(plant), "%s%chst_image.bin", root11, sep);
    write_file(plant, "image");
    {
        char runtime_dir[800];
        snprintf(runtime_dir, sizeof(runtime_dir), "%s%cruntime", root11, sep);
        assert(nk_platform_mkdir_p(runtime_dir));
        snprintf(plant, sizeof(plant), "%s%cruntime%chst_image.bin", root11,
                 sep, sep);
        write_file(plant, "image");
    }
    {
        char build_hst[800];
        snprintf(build_hst, sizeof(build_hst), "%s%cbuild%chst", root11, sep, sep);
        assert(nk_platform_mkdir_p(build_hst));
        snprintf(plant, sizeof(plant), "%s%chst_image.bin", build_hst, sep);
        write_file(plant, "image");
    }

    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005");
    snprintf(game.title_id, sizeof(game.title_id), "pspdev-phase5-v1");
    assert(nk_launch_prepare_session(&session, &game, root11) != NK_OK);
    assert(strstr(session.last_error, "Runtime image not found") != NULL);
    assert(strstr(session.last_error, "hst") == NULL);

    /* 12. A session whose disc and title identities disagree is rejected
     * before spawn, even when a runtime exists for either identity. */
    printf("[LAUNCH_TEST] Subtest 12: wrong-title session identity rejected\n");
    fflush(stdout);
    char root12[700];
    snprintf(root12, sizeof(root12), "%s%croot12", base, sep);
    {
        NkTitleEntrySnapshot t2_snapshot = {0};
        const NkTitleEntry *t2 = lookup_title_snapshot(
            "pspdev-phase5-v1", &t2_snapshot);
        char dir[800];
        char exe[900];
        char img[900];
        assert(t2 != NULL && t2->game_name != NULL);
        snprintf(dir, sizeof(dir), "%s%cbuild%c%s", root12, sep, sep, t2->game_name);
        assert(nk_platform_mkdir_p(dir));
        snprintf(exe, sizeof(exe), "%s%c%s.exe", dir, sep, t2->game_name);
        snprintf(img, sizeof(img), "%s%c%s_image.bin", dir, sep, t2->game_name);
        write_file(exe, "MZfake");
        write_file(img, "image");
        nk_title_catalog_snapshot_release(&t2_snapshot);
    }
    {
        char dir[800];
        char exe[900];
        char img[900];
        snprintf(dir, sizeof(dir), "%s%cbuild%csynthetic", root12, sep, sep);
        assert(nk_platform_mkdir_p(dir));
        snprintf(exe, sizeof(exe), "%s%csynthetic.exe", dir, sep);
        snprintf(img, sizeof(img), "%s%csynthetic_image.bin", dir, sep);
        write_file(exe, "MZfake");
        write_file(img, "image");
    }

    make_game(&game, iso_path); /* TEST00001 + synthetic-allegrex-v1 */
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005"); /* title2 disc */
    assert(nk_launch_prepare_session(&session, &game, root12) != NK_OK);
    assert(strstr(session.last_error, "identity") != NULL);
    assert(strstr(session.last_error, "pspdev-phase5-v1") != NULL);
    assert(strstr(session.last_error, "synthetic-allegrex-v1") != NULL);

    /* Half of the identity pair is not a validation: a disc that resolves
     * beside a title id that does not is still a disagreement. */
    snprintf(game.title_id, sizeof(game.title_id), "not-a-real-title");
    assert(nk_launch_prepare_session(&session, &game, root12) != NK_OK);
    assert(strstr(session.last_error, "identity") != NULL);

    /* 13. Ambiguous valid candidates follow the explicit contract order:
     * manager game_name before title id, .exe before the extensionless
     * spelling within one name. */
    printf("[LAUNCH_TEST] Subtest 13: ambiguous candidates are deterministic\n");
    fflush(stdout);
    char root13[700];
    char amb_dir[800];
    char amb_exe[900];
    char amb_img[900];
    char amb_expected[900];
    snprintf(root13, sizeof(root13), "%s%croot13", base, sep);
    snprintf(amb_dir, sizeof(amb_dir), "%s%cbuild%cdisplay-smoke", root13, sep, sep);
    assert(nk_platform_mkdir_p(amb_dir));
    snprintf(amb_exe, sizeof(amb_exe), "%s%cdisplay-smoke.exe", amb_dir, sep);
    snprintf(amb_img, sizeof(amb_img), "%s%cdisplay-smoke_image.bin", amb_dir, sep);
    write_file(amb_exe, "MZfake");
    write_file(amb_img, "image");
    {
        char plain[940];
        char plain_dir[900];
        snprintf(plain, sizeof(plain), "%s%cbuild%cdisplay-smoke%cdisplay-smoke",
                 root13, sep, sep, sep);
        write_file(plain, "binary");
        snprintf(plain_dir, sizeof(plain_dir), "%s%cbuild%cdisplay-smoke-v1",
                 root13, sep, sep);
        assert(nk_platform_mkdir_p(plain_dir));
        snprintf(plain, sizeof(plain), "%s%cdisplay-smoke-v1.exe", plain_dir, sep);
        write_file(plain, "MZfake");
    }
    snprintf(amb_expected, sizeof(amb_expected),
             "display-smoke%cdisplay-smoke.exe", sep);
    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00006");
    snprintf(game.title_id, sizeof(game.title_id), "display-smoke-v1");
    make_catalog_data_root(root13, game.title_id);
    assert(nk_launch_prepare_session(&session, &game, root13) == NK_OK);
    assert(ends_with(session.executable_path, amb_expected));

    /* 14. Moving the repository root never changes the selected identity or
     * its addresses; a root without the title's runtime reports exactly that. */
    printf("[LAUNCH_TEST] Subtest 14: moved root does not alter identity\n");
    fflush(stdout);
    char root14a[700];
    char root14b[700];
    snprintf(root14a, sizeof(root14a), "%s%croot14 a", base, sep);
    snprintf(root14b, sizeof(root14b), "%s%croot14-b", base, sep);
    assert(nk_platform_mkdir_p(root14a));
    assert(nk_platform_mkdir_p(root14b));
    {
        NkTitleEntrySnapshot t2_snapshot = {0};
        const NkTitleEntry *t2 = lookup_title_snapshot(
            "pspdev-phase5-v1", &t2_snapshot);
        char dir[800];
        char exe[900];
        char img[900];
        assert(t2 != NULL && t2->game_name != NULL);
        snprintf(dir, sizeof(dir), "%s%cbuild%c%s", root14a, sep, sep, t2->game_name);
        assert(nk_platform_mkdir_p(dir));
        snprintf(exe, sizeof(exe), "%s%c%s", dir, sep, t2->game_name);
        snprintf(img, sizeof(img), "%s%c%s_image.bin", dir, sep, t2->game_name);
        write_file(exe, "binary");
        write_file(img, "image");
        nk_title_catalog_snapshot_release(&t2_snapshot);
    }
    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005");
    snprintf(game.title_id, sizeof(game.title_id), "pspdev-phase5-v1");
    make_catalog_data_root(root14a, game.title_id);
    {
        NkLaunchSession session_a;
        NkLaunchSession session_b;
        uint32_t base_a, entry_a;
        assert(nk_launch_prepare_session(&session_a, &game, root14a) == NK_OK);
        base_a = session_a.base_address;
        entry_a = session_a.entry_point;
        /* Same identity, different (empty) root: identical addresses, and a
         * controlled missing-runtime error rather than a different identity. */
        assert(nk_launch_prepare_session(&session_b, &game, root14b) != NK_OK);
        assert(strstr(session_b.last_error, "Runtime binary not found") != NULL);
        assert(strstr(session_b.last_error, "hst") == NULL);
        assert(nk_launch_runtime_available(root14b, "pspdev-phase5-v1") == false);
        /* Re-root the same session: identity fields and addresses hold. */
        assert(nk_launch_prepare_session(&session, &game, root14a) == NK_OK);
        assert(session.base_address == base_a);
        assert(session.entry_point == entry_a);
        assert(strcmp(session.title_id, "pspdev-phase5-v1") == 0);
        assert(strcmp(session.disc_id, "TEST00005") == 0);
    }

    /* 15. Paths with spaces keep working through the generic route. */
    printf("[LAUNCH_TEST] Subtest 15: spaced repository root\n");
    fflush(stdout);
    char root15[700];
    snprintf(root15, sizeof(root15), "%s%croot with spaces", base, sep);
    {
        NkTitleEntrySnapshot t2_snapshot = {0};
        const NkTitleEntry *t2 = lookup_title_snapshot(
            "pspdev-phase5-v1", &t2_snapshot);
        char dir[800];
        char exe[900];
        char img[900];
        assert(t2 != NULL && t2->game_name != NULL);
        snprintf(dir, sizeof(dir), "%s%cbuild%c%s", root15, sep, sep, t2->game_name);
        assert(nk_platform_mkdir_p(dir));
        snprintf(exe, sizeof(exe), "%s%c%s", dir, sep, t2->game_name);
        snprintf(img, sizeof(img), "%s%c%s_image.bin", dir, sep, t2->game_name);
        write_file(exe, "binary");
        write_file(img, "image");
        nk_title_catalog_snapshot_release(&t2_snapshot);
    }
    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005");
    snprintf(game.title_id, sizeof(game.title_id), "pspdev-phase5-v1");
    make_catalog_data_root(root15, game.title_id);
    assert(nk_launch_prepare_session(&session, &game, root15) == NK_OK);
    assert(strchr(session.executable_path, ' ') != NULL);

    /* 16. Identity binding is re-checked immediately before spawn: a session
     * whose executable or title identity was swapped after preparation is
     * rejected before any process is created. */
    printf("[LAUNCH_TEST] Subtest 16: pre-spawn identity gate\n");
    fflush(stdout);
    {
        char tampered[720];
        snprintf(tampered, sizeof(tampered), "%s%chst.exe", root15, sep);
        write_file(tampered, "MZfake");

        /* Untampered: passes the identity gate (spawn of a fake fixture may
         * still fail for its own reason, never for identity). */
        make_game(&game, iso_path);
        snprintf(game.disc_id, sizeof(game.disc_id), "TEST00005");
        snprintf(game.title_id, sizeof(game.title_id), "pspdev-phase5-v1");
        assert(nk_launch_prepare_session(&session, &game, root15) == NK_OK);
        (void)nk_launch_start(&session);
        nk_launch_stop(&session);
        assert(strstr(session.last_error, "does not match the selected title") == NULL);
        assert(strstr(session.last_error, "No catalog entry") == NULL);

        /* Tampered executable: rejected before spawn. */
        assert(nk_launch_prepare_session(&session, &game, root15) == NK_OK);
        assert(strlen(tampered) < sizeof(session.executable_path));
        memcpy(session.executable_path, tampered, strlen(tampered) + 1);
        assert(nk_launch_start(&session) != NK_OK);
        assert(session.is_running == false);
        assert(strstr(session.last_error, "does not match the selected title") != NULL);
        nk_launch_stop(&session);

        /* Tampered title identity: rejected before spawn. */
        assert(nk_launch_prepare_session(&session, &game, root15) == NK_OK);
        snprintf(session.title_id, sizeof(session.title_id), "%s",
                 "not-a-catalog-title");
        session.disc_id[0] = '\0';
        assert(nk_launch_start(&session) != NK_OK);
        assert(session.is_running == false);
        assert(strstr(session.last_error, "No catalog entry") != NULL);
        nk_launch_stop(&session);
    }

    /* 17. An explicitly retail-identified title keeps working through the
     * generic route because its OWN validated manifest identifies it: the
     * manifest declares the legacy build name, zero base/entry are its
     * declared launch values, and no generic fallback is involved. Without
     * that validated identity the same session fails closed. */
    printf("[LAUNCH_TEST] Subtest 17: legacy retail-identified route via own identity\n");
    fflush(stdout);
    char root17[700];
    char legacy_manifest[900];
    char legacy_dir[800];
    char legacy_exe[900];
    char legacy_img[900];
    char legacy_error[512];
    snprintf(root17, sizeof(root17), "%s%croot17", base, sep);
    assert(nk_platform_mkdir_p(root17));
    snprintf(legacy_manifest, sizeof(legacy_manifest), "%s%clegacy-retail.json",
             root17, sep);
    const char *legacy_manifest_json =
        "{\"schema_version\":1,\"id\":\"legacy-retail-fixture-v1\","
        "\"game_name\":\"hst\","
        "\"display_name\":\"Legacy Retail Fixture\",\"kind\":\"retail\","
        "\"disc\":{\"id\":\"UCES01402\",\"region\":\"EU\","
        "\"revision_policy\":\"exact-disc-id\"},"
        "\"executable\":{\"base\":0,\"entry\":0,"
        "\"bss_metadata_source\":\"elf\",\"extra_executable_spans\":[]},"
        "\"modules\":[],\"filesystem\":{\"data_root\":\"legacy-data\","
        "\"memory_stick_root\":\"legacy-ms\",\"device_prefixes\":[\"host0:\"]},"
        "\"hle_profile\":\"standard\",\"feature_requirements\":[\"allegrex\"],"
        "\"verification_profile\":\"smoke\"}";
    write_file(legacy_manifest, legacy_manifest_json);
    snprintf(legacy_dir, sizeof(legacy_dir), "%s%cbuild%chst", root17, sep, sep);
    assert(nk_platform_mkdir_p(legacy_dir));
    snprintf(legacy_exe, sizeof(legacy_exe), "%s%chst.exe", legacy_dir, sep);
    snprintf(legacy_img, sizeof(legacy_img), "%s%chst_image.bin", legacy_dir, sep);
    write_file(legacy_exe, "MZfake");
    write_file(legacy_img, "image");

    make_game(&game, iso_path);
    snprintf(game.disc_id, sizeof(game.disc_id), "UCES01402");
    snprintf(game.title_id, sizeof(game.title_id), "legacy-retail-fixture-v1");

    /* Without the validated overlay: fail closed, never by default. */
    assert(nk_launch_prepare_session(&session, &game, root17) != NK_OK);
    assert(strstr(session.last_error, "No catalog entry") != NULL);

    /* With its own validated manifest loaded: resolves its own declared
     * layout at its own declared addresses (zero base/entry are the
     * manifest's values, not unknown-address guesses). */
    if (!nk_title_manifest_load_overlay_ext(legacy_manifest, false,
                                            legacy_error, sizeof(legacy_error))) {
        printf("[LAUNCH_TEST] legacy manifest rejected: %s\n", legacy_error);
        fflush(stdout);
        assert(!"legacy fixture manifest must validate");
    }
    make_catalog_data_root(root17, game.title_id);
    assert(nk_launch_prepare_session(&session, &game, root17) == NK_OK);
    assert(session.base_address == 0u);
    assert(session.entry_point == 0u);
    assert(ends_with(session.executable_path, "hst.exe"));
    assert(ends_with(session.image_path, "hst_image.bin"));
    assert(nk_launch_runtime_available(root17, "legacy-retail-fixture-v1") == true);
#if defined(NK_LAUNCH_TEST_SEAMS)
    assert(ends_with(session.memstick_root, "legacy-ms"));
    expect_derived_memstick_refused("catalog folder", &session, &game, root17);
#else
    printf("[LAUNCH_TEST] catalog folder refusal: NOT_RUN (built without NK_LAUNCH_TEST_SEAMS)\n");
#endif
    nk_title_catalog_clear_overlay();
    remove(legacy_exe);
    remove(legacy_img);
    remove(legacy_manifest);
    {
        char legacy_ms[900];
        snprintf(legacy_ms, sizeof(legacy_ms), "%s%clegacy-ms", root17, sep);
        test_rmdir(legacy_ms);
    }
    test_rmdir(legacy_dir);
    test_rmdir(root17);

    /* 18. A staged session without an ISO must clear an inherited PSP_ISO
     * when the runtime is actually spawned. The sentinel verifies that the
     * child still receives unrelated parent environment values. */
#if defined(__ANDROID__)
    /* Subtests 18 and 21 start the runtime as a child process. On Android a title starts in
     * its own process through TitleActivity, over JNI, which a program run from adb shell has
     * no Java VM for; nk_launch_start fails closed there (tests/native/test_posix_process.c).
     * They run inside the app instead, and are reported as skipped below. */
    printf("[LAUNCH_TEST] Subtest 18: skipped on Android (needs the app's TitleActivity)\n");
#else
    test_no_iso_child_environment(argv[0], base, sep);
#endif

    /* 19. A non-ASCII user profile must not break any user-data open. */
    test_non_ascii_user_data_root(base, sep);
    test_game_data_root_status(base, sep);

    /* 21. nk_launch_stop state changes and process termination. */
#if defined(__ANDROID__)
    printf("[LAUNCH_TEST] Subtest 21: skipped on Android (needs the app's TitleActivity)\n");
#else
    test_launch_stop_functionality(argv[0], base, sep);
    test_bounded_game_output(argv[0], base, sep);
#endif

    test_keep_run_log(base, sep);
    test_keep_run_log_marks(base, sep);
    test_keep_run_log_publish_safety(argv[0], base, sep);

    test_launcher_display_choice();
    test_build_identity_run_entry(base, sep);
    test_null_root_probes_user_data_dir(base, sep, iso_path);

#if defined(__ANDROID__)
    (void)test_no_iso_child_environment;
    (void)test_launch_stop_functionality;
    (void)s_link_legs_not_run;
    native_test_assert_real_config_untouched();
    printf("SKIP launch_resolution_test subtests 18 and 21 (exit 77): they spawn the runtime, "
           "which Android does through TitleActivity; every other subtest passed\n");
    return 77;
#else
    if (s_link_legs_not_run > 0 || s_path_limit_legs_not_run > 0) {
        native_test_assert_real_config_untouched();
        if (s_link_legs_not_run > 0)
            printf("SKIP launch_resolution_test (exit 77): %d link-escape leg(s) of the review "
                   "of #2426 (N2/m1) were NOT_RUN because this host cannot make a folder link\n",
                   s_link_legs_not_run);
        if (s_path_limit_legs_not_run > 0)
            printf("SKIP launch_resolution_test (exit 77): %d Memory Stick path-limit leg(s) "
                   "were NOT_RUN because their paths pass this host's file-path limit; each is "
                   "named above (#3854)\n", s_path_limit_legs_not_run);
        printf("SKIP launch_resolution_test (exit 77): every other subtest passed\n");
        return 77;
    }
    printf("[LAUNCH_TEST] ALL LAUNCH RESOLUTION TESTS PASSED!\n");
    native_test_assert_real_config_untouched();
    return 0;
#endif
}
