/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * The launcher's state, kept apart from drawing: the game library and which
 * card is selected or focused, the user's settings and where they are saved,
 * the user-data folders (runtime packages, fonts, saves), and a cache of each
 * title's runtime-package status, so the library does not re-check every
 * package on every frame. main.c and the screens read and change it through
 * the player_app_* functions.
 *
 * It also holds the compatibility preflight that checks a title before it is
 * built (player_build_compatibility_preflight_for_game), which decrypts an
 * encrypted EBOOT.BIN from the user's own disc (player_decrypt_disc_eboot).
 */


#include "player_state.h"
#include "setup_staging.h"
#include "../ui/nk_ui_text.h"
#include "ace.h"
#include "texrepl.h"
#include "nk_font.h"
#include "nk_json.h"
#include "nk_platform.h"
#include "nk_data_migrate.h"
#include "nk_shared_helpers.h"
#include "nk_psp_container.h"
#include "nk_psp_keystore.h"
#include "nk_psp_npumdimg.h"
#include "nk_pbp_homebrew.h"
#include "iso_reader.h"
#include "nk_title_manifest.h"
#include "nk_user_data_schema.h"
#include "nk_zip.h"
#include "nk_portable.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <time.h>


#ifdef NK_PLAYER_UI_REGRESSION_TEST
static uint64_t s_player_ui_validation_calls;

uint64_t player_app_ui_test_validation_calls(void) {
    return s_player_ui_validation_calls;
}
#endif

static const char *player_runtime_root(const PlayerApp *app) {
    return (app && app->runtime_root[0]) ? app->runtime_root : NULL;
}

bool player_app_data_root(const PlayerApp *app, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (app && app->runtime_root[0]) {
        int n = snprintf(out, out_size, "%s", app->runtime_root);
        return n > 0 && (size_t)n < out_size;
    }
    return nk_platform_get_app_data_dir(out, out_size);
}

/* The one font root: the per-user data directory, which honours --user-data-root. The import, the
 * removal, the status and the preflight read and write <this>/fonts/v2, and the launcher names the
 * same root to the runtime (SR_USER_DATA_ROOT), so a runtime root does not move the fonts.
 * player_app_data_root is not used for fonts because prerequisites share it. */
static bool player_app_font_root(char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    return nk_platform_get_app_data_dir(out, out_size);
}

/* The root whose font folder the font status reads the project fonts from: the one a launch from
 * `data_root` names as SR_FONTDIR (nk_launch_project_font_root), so the status and the runtime
 * name the same fonts. On Android that is the app's bundled <files>/font (#4012). `data_root`
 * itself when neither holds a font folder; the status then names those fonts missing. */
static void player_project_font_root(const char *data_root, char *out, size_t out_size) {
    char bundled_root[NK_MAX_PATH];
    if (!out || out_size == 0) return;
    if (!nk_platform_get_bundled_files_dir(bundled_root, sizeof(bundled_root))) {
        bundled_root[0] = '\0';
    }
    if (!nk_launch_project_font_root(data_root, bundled_root, out, out_size)) {
        snprintf(out, out_size, "%s", data_root ? data_root : "");
    }
}

bool player_game_is_showcase(const GameRecord *game) {
    return game && strncmp(game->title_id, "showcase-", 9) == 0;
}

/* `disc_id` as the settings file keys it (ULUS12345); false when it is not a PSP
   disc ID. */
static bool player_disc_id_key(const char *disc_id, char key[PLAYER_DISC_ID_KEY_LEN]) {
    return nk_title_manifest_package_dir_name(disc_id, NULL, key, PLAYER_DISC_ID_KEY_LEN);
}


static const char *player_package_root(const PlayerApp *app, const GameRecord *game) {
    if (app && game && player_game_is_showcase(game) && app->showcase_root[0]) {
        return app->showcase_root;
    }
    return player_runtime_root(app);
}

const char *player_app_package_root(const PlayerApp *app, const GameRecord *game) {
    return player_package_root(app, game);
}

bool player_runtime_available(NkRuntimePackageStatus status, const GameRecord *game,
                              const char *package_root) {
    if (!game) return false;
    if (status == NK_RUNTIME_PACKAGE_OK) return true;
    /* A developer layout can stand in for a missing authentic package, never for an
       experimental title or the enhanced build. */
    return status == NK_RUNTIME_PACKAGE_MISSING && !game->is_experimental &&
           !game->enhancement_package_id[0] &&
           nk_launch_runtime_available(package_root, game->title_id);
}

bool player_app_title_profile_refusal_for_disc(
    const PlayerApp *app,
    const char *disc_id,
    char *reason,
    size_t reason_size
) {
    if (reason && reason_size) reason[0] = '\0';
    if (!app || !disc_id || !disc_id[0]) return false;
    const char *line = app->title_manifest_report;
    const char marker[] = " (disc ";
    while (line && *line) {
        const char *end = strchr(line, '\n');
        size_t line_len = end ? (size_t)(end - line) : strlen(line);
        const char *id_start = NULL;
        for (size_t i = 0; i + sizeof(marker) - 1u < line_len; i++) {
            if (memcmp(line + i, marker, sizeof(marker) - 1u) == 0) {
                id_start = line + i + sizeof(marker) - 1u;
                break;
            }
        }
        if (id_start) {
            const char *id_end = memchr(id_start, ')',
                                        (size_t)(line + line_len - id_start));
            if (id_end && (size_t)(id_end - id_start) == strlen(disc_id) &&
                memcmp(id_start, disc_id, strlen(disc_id)) == 0 &&
                (size_t)(id_end - line + 2u) < line_len && id_end[1] == ':' &&
                id_end[2] == ' ') {
                if (reason && reason_size) {
                    size_t detail_len = line_len - (size_t)(id_end + 3 - line);
                    if (detail_len >= reason_size) detail_len = reason_size - 1u;
                    memcpy(reason, id_end + 3, detail_len);
                    reason[detail_len] = '\0';
                }
                return true;
            }
        }
        line = end ? end + 1 : NULL;
    }
    return false;
}

NkLaunchDataRootStatus player_app_game_data_root_status(
    const PlayerApp *app,
    const GameRecord *game,
    char *resolved_path,
    size_t resolved_path_size,
    char *reason,
    size_t reason_size
) {
    const char *root = player_package_root(app, game);
    return nk_launch_game_data_root_status(root, game, resolved_path,
                                           resolved_path_size, reason,
                                           reason_size);
}

static bool player_join_path(char *out, size_t out_size, const char *root,
                             const char *relative) {
    if (!out || !out_size || !root || !root[0] || !relative || !relative[0]) return false;
    return nk_shared_path_join(out, out_size, root, relative,
                               nk_platform_path_separator(), NK_SHARED_PATH_JOIN_ALWAYS,
                               NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH);
}

void player_app_note_library_load(PlayerApp *app, NkResult load_result) {
    if (!app) return;
    app->library_notice[0] = '\0';
    if (load_result != NK_ERROR_NEWER_SCHEMA) return;
    long version = app->library.newer_schema_version;
    snprintf(app->library_notice, sizeof(app->library_notice),
             "Your library was saved by a newer Nakagawa (format %ld; this one reads %d). "
             "It is kept as it is: update Nakagawa to see your games.",
             version > 999 ? 999L : version, NK_LIBRARY_SCHEMA_VERSION);
    printf("[PLAYER] %s\n", app->library_notice);
}

void player_app_init(PlayerApp *app) {
    if (!app) return;
    memset(app, 0, sizeof(*app));
    app->active_view = VIEW_LIBRARY;
    app->selected_game_index = -1;
    app->window_width = 1280;
    app->window_height = 720;
    app->should_quit = false;
    snprintf(app->cover_art_cache_size_label, sizeof(app->cover_art_cache_size_label), "0 KB");

    /* Defaults first; player_app_load_settings then applies settings.json over
       them when the file reads. */
    player_app_settings_init_default(&app->settings);
    player_app_load_settings(app, NULL);
    app->achievements_store_available = nk_platform_credential_store_available();
    snprintf(app->achievements_status, sizeof(app->achievements_status), "%s",
             app->achievements_store_available
                 ? "Sign in to connect."
                 : "Sign-in needs Windows Credential Manager, which this platform does not "
                   "provide.");

    nk_library_init(&app->library);
    NkResult lib_res = nk_library_load(&app->library, NULL);
    if (lib_res == NK_OK && app->library.count > 0) {
        player_app_sync_library(app);
    }
    player_app_note_library_load(app, lib_res);
    if (lib_res == NK_OK && !player_stage_recover_imports(app->library.library_path)) {
        snprintf(app->library_notice, sizeof(app->library_notice),
                 "An interrupted disc import could not be recovered.");
        fprintf(stderr, "[PLAYER] DISC_IMPORT_FAILED: %s\n", app->library_notice);
    }

    /* Initialize controller input settings (#357) */
    input_settings_init(&app->input_settings);
    input_settings_load(&app->input_settings, NULL);
}

void player_app_set_runtime_root(PlayerApp *app, const char *root) {
    if (!app) return;
    if (!root) {
        app->runtime_root[0] = '\0';
        player_app_runtime_package_cache_invalidate(app);
        return;
    }
    snprintf(app->runtime_root, sizeof(app->runtime_root), "%s", root);
    player_app_runtime_package_cache_invalidate(app);
}

void player_app_set_install_root(PlayerApp *app, const char *root) {
    if (!app) return;
    snprintf(app->install_root, sizeof(app->install_root), "%s", root ? root : "");
    /* player_app_init has already synchronized the library with no install root, so a title
       whose only package is a shipped one was read as having none unless NK_INSTALL_ROOT or
       the working directory named the source tree. Which package a title launches can change
       here, so the cached package results go too, as in a library synchronization. */
    player_app_refresh_title_enhancements(app);
    player_app_runtime_package_cache_invalidate(app);
}

void player_app_runtime_package_cache_invalidate(PlayerApp *app) {
    if (!app) return;
    memset(app->runtime_package_cache, 0,
           sizeof(app->runtime_package_cache));
    app->runtime_package_cache_generation++;
}

static size_t player_package_key_length(const char *text, size_t capacity) {
    const char *end = memchr(text, '\0', capacity);
    return end ? (size_t)(end - text) : capacity;
}

static void player_copy_package_key_field(char *dst, size_t dst_capacity,
                                          const char *src, size_t src_capacity) {
    /* Cache slots can be wider than the source field, notably selected_executable. */
    size_t limit = dst_capacity - 1;
    if (src_capacity < limit) limit = src_capacity;
    size_t length = player_package_key_length(src, limit);
    memmove(dst, src, length);
    dst[length] = '\0';
}

/* The four fields that name one package of a title (its variant): a GameRecord, a cache entry
   and a worker-failure record all carry them under these names, so one comparison and one copy
   serve each; a fifth field goes here once. */
#define PLAYER_PACKAGE_KEY_EQUAL(a, b)                                          \
    (strcmp((a)->disc_id, (b)->disc_id) == 0 &&                                 \
     strcmp((a)->title_id, (b)->title_id) == 0 &&                               \
     strcmp((a)->selected_executable, (b)->selected_executable) == 0 &&         \
     strcmp((a)->enhancement_package_id, (b)->enhancement_package_id) == 0)
#define PLAYER_PACKAGE_KEY_COPY_FIELD(dst, src, field)                           \
    player_copy_package_key_field((dst)->field, sizeof((dst)->field),            \
                                  (src)->field, sizeof((src)->field))
#define PLAYER_PACKAGE_KEY_COPY(dst, src)                                        \
    do {                                                                         \
        PLAYER_PACKAGE_KEY_COPY_FIELD(dst, src, disc_id);                        \
        PLAYER_PACKAGE_KEY_COPY_FIELD(dst, src, title_id);                       \
        PLAYER_PACKAGE_KEY_COPY_FIELD(dst, src, selected_executable);            \
        PLAYER_PACKAGE_KEY_COPY_FIELD(dst, src, enhancement_package_id);         \
    } while (0)

static bool player_runtime_worker_failure_matches(
    const PlayerRuntimePackageWorkerFailure *failure,
    const GameRecord *game) {
    return failure && failure->valid && game && PLAYER_PACKAGE_KEY_EQUAL(failure, game);
}

/* The table keeps its valid records first, so a lookup stops at the first
   free slot instead of reading all MAX_LIBRARY_GAMES slots for every title on
   every frame. */
static int player_runtime_worker_failure_index(
    const PlayerApp *app, const GameRecord *game) {
    if (!app || !game) return -1;
    for (int i = 0; i < MAX_LIBRARY_GAMES &&
                    app->runtime_package_worker_failures[i].valid; i++) {
        if (player_runtime_worker_failure_matches(
                &app->runtime_package_worker_failures[i], game)) {
            return i;
        }
    }
    return -1;
}

/* Frees one record, moving the last valid record into its slot so the valid
   records stay first. */
static void player_runtime_worker_failure_remove(PlayerApp *app, int index) {
    int last = index;
    while (last + 1 < MAX_LIBRARY_GAMES &&
           app->runtime_package_worker_failures[last + 1].valid) {
        last++;
    }
    if (last != index) {
        app->runtime_package_worker_failures[index] =
            app->runtime_package_worker_failures[last];
    }
    memset(&app->runtime_package_worker_failures[last], 0,
           sizeof(app->runtime_package_worker_failures[last]));
}

static void player_app_prune_runtime_worker_failures(PlayerApp *app) {
    if (!app) return;
    int i = 0;
    while (i < MAX_LIBRARY_GAMES && app->runtime_package_worker_failures[i].valid) {
        PlayerRuntimePackageWorkerFailure *failure =
            &app->runtime_package_worker_failures[i];
        bool still_present = false;
        for (int j = 0; j < app->game_count; j++) {
            if (player_runtime_worker_failure_matches(failure,
                                                       &app->games[j])) {
                still_present = true;
                break;
            }
        }
        if (still_present) {
            i++;
        } else {
            /* Another record moves into this slot: look at it next. */
            player_runtime_worker_failure_remove(app, i);
        }
    }
}

bool player_app_runtime_package_worker_start_failed(
    const PlayerApp *app, const GameRecord *game) {
    return player_runtime_worker_failure_index(app, game) >= 0;
}

bool player_app_runtime_package_worker_start_failed_retry_due(
    const PlayerApp *app, const GameRecord *game, uint64_t now_ms) {
    int index = player_runtime_worker_failure_index(app, game);
    return index >= 0 &&
        now_ms >= app->runtime_package_worker_failures[index].retry_after_ms;
}

void player_app_runtime_package_worker_start_failed_record(
    PlayerApp *app, const GameRecord *game, uint64_t now_ms) {
    if (!app || !game) return;
    int slot = player_runtime_worker_failure_index(app, game);
    if (slot < 0) {
        for (int i = 0; i < MAX_LIBRARY_GAMES; i++) {
            if (!app->runtime_package_worker_failures[i].valid) {
                slot = i;
                break;
            }
        }
    }
    /* The side table is bounded to the maximum library size. A full table can
       only mean the caller has not synchronized after removing a title; do
       not evict another unresolved title to make room. */
    if (slot < 0) return;
    PlayerRuntimePackageWorkerFailure *failure =
        &app->runtime_package_worker_failures[slot];
    if (!failure->valid) {
        memset(failure, 0, sizeof(*failure));
        failure->valid = true;
        PLAYER_PACKAGE_KEY_COPY(failure, game);
    }
    if (failure->failure_count < 5) failure->failure_count++;
    uint64_t delay_ms = 5000;
    for (uint32_t i = 1; i < failure->failure_count && delay_ms < 60000; i++) {
        delay_ms *= 2;
    }
    if (delay_ms > 60000) delay_ms = 60000;
    failure->retry_after_ms = now_ms > UINT64_MAX - delay_ms
        ? UINT64_MAX : now_ms + delay_ms;
}

void player_app_runtime_package_worker_start_failed_clear(
    PlayerApp *app, const GameRecord *game) {
    if (!app || !game) return;
    int index = player_runtime_worker_failure_index(app, game);
    if (index >= 0) player_runtime_worker_failure_remove(app, index);
}

static void player_runtime_cache_set_game_key(
    PlayerRuntimePackageCacheEntry *entry, const GameRecord *game) {
    if (!entry || !game) return;
    PLAYER_PACKAGE_KEY_COPY(entry, game);
}

bool player_runtime_package_cache_entry_is_for(
    const PlayerRuntimePackageCacheEntry *entry, const GameRecord *game) {
    return entry && game && PLAYER_PACKAGE_KEY_EQUAL(entry, game);
}

bool player_game_same_package(const GameRecord *a, const GameRecord *b) {
    return a && b && PLAYER_PACKAGE_KEY_EQUAL(a, b);
}

/* The cache entry of games[game_index], emptied and keyed to the game when it held another
   package; NULL for an index outside the library. */
static PlayerRuntimePackageCacheEntry *player_runtime_cache_entry_for_game(PlayerApp *app,
                                                                         int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return NULL;
    PlayerRuntimePackageCacheEntry *entry = &app->runtime_package_cache[game_index];
    const GameRecord *game = &app->games[game_index];
    if (!player_runtime_package_cache_entry_is_for(entry, game)) {
        memset(entry, 0, sizeof(*entry));
        player_runtime_cache_set_game_key(entry, game);
    }
    return entry;
}

void player_app_runtime_package_cache_mark_pending(PlayerApp *app,
                                                    int game_index) {
    PlayerRuntimePackageCacheEntry *entry = player_runtime_cache_entry_for_game(app, game_index);
    if (!entry) return;
    entry->validation_pending = true;
    entry->validation_failed = false;
}

void player_app_runtime_package_cache_mark_explicit_retry(PlayerApp *app,
                                                          int game_index) {
    PlayerRuntimePackageCacheEntry *entry = player_runtime_cache_entry_for_game(app, game_index);
    if (!entry) return;
    entry->explicit_retry_pending = true;
}

void player_app_runtime_package_cache_mark_failed(PlayerApp *app,
                                                   int game_index,
                                                   uint64_t now_ms) {
    if (!app || game_index < 0 || game_index >= app->game_count) return;
    PlayerRuntimePackageCacheEntry *entry =
        &app->runtime_package_cache[game_index];
    entry->status_valid = false;
    entry->identity_valid = false;
    entry->validation_pending = false;
    entry->validation_failed = true;
    entry->runtime_available = false;
    entry->package_identity[0] = '\0';
    entry->last_checked_ms = 0;
    player_app_runtime_package_worker_start_failed_record(
        app, &app->games[game_index], now_ms);
}

void player_app_runtime_package_cache_store(
    PlayerApp *app, int game_index, const GameRecord *game,
    bool identity_valid, const char *package_identity,
    NkRuntimePackageStatus status, bool runtime_available,
    uint64_t checked_ms) {
    if (!app || !game || game_index < 0 || game_index >= app->game_count) return;
    PlayerRuntimePackageCacheEntry *entry =
        &app->runtime_package_cache[game_index];
    /* A stored reason survives a store for the same title; a warm cache hit
     * stores no new reason, and the earlier one still describes the package. */
    char prior_reason[sizeof(entry->reason)] = "";
    char prior_runtime_source[sizeof(entry->runtime_source)] = "";
    if (player_runtime_package_cache_entry_is_for(entry, game)) {
        snprintf(prior_reason, sizeof(prior_reason), "%s", entry->reason);
        snprintf(prior_runtime_source, sizeof(prior_runtime_source), "%s",
                 entry->runtime_source);
    }
    memset(entry, 0, sizeof(*entry));
    player_runtime_cache_set_game_key(entry, game);
    snprintf(entry->reason, sizeof(entry->reason), "%s", prior_reason);
    snprintf(entry->runtime_source, sizeof(entry->runtime_source), "%s",
             prior_runtime_source);
    entry->status_valid = true;
    entry->identity_valid = identity_valid;
    entry->runtime_available = runtime_available;
    entry->status = status;
    entry->last_checked_ms = checked_ms;
    if (package_identity) {
        snprintf(entry->package_identity, sizeof(entry->package_identity), "%s",
                 package_identity);
    }
}

static const PlayerRuntimePackageCacheEntry *player_runtime_cache_for_game(
    const PlayerApp *app, const GameRecord *game);

void player_app_runtime_package_cache_set_reason(PlayerApp *app, int game_index,
                                                 const char *reason) {
    if (!app || !reason || !reason[0] || game_index < 0 ||
        game_index >= app->game_count) return;
    snprintf(app->runtime_package_cache[game_index].reason,
             sizeof(app->runtime_package_cache[game_index].reason), "%s", reason);
}

NkRuntimePackageStatus player_runtime_package_status_check(
    const char *user_data_root, const GameRecord *game,
    const NkLaunchEnhancementSources *sources, NkRuntimePackageInfo *info,
    char *reason, size_t reason_size
) {
    return nk_launch_validate_runtime_package_for_launch(
        user_data_root, game, sources, info, reason, reason_size);
}

/* The report's Runtime source line for a package's record (#2875): "" when the package
 * predates the record (an empty origin). */
static void player_runtime_source_text(const char *commit, const char *origin,
                                       const char *reason, char *out, size_t cap) {
    out[0] = '\0';
    if (!origin || !origin[0]) return;
    if (commit && commit[0]) {
        snprintf(out, cap, "%s (%s)", commit,
                 strcmp(origin, "install-record") == 0 ? "install record" :
                 strcmp(origin, "git") == 0 ? "git checkout" : origin);
    } else {
        snprintf(out, cap, "unknown (%s)", reason && reason[0] ? reason : "not recorded");
    }
    /* One report line: the validator refuses control characters; a caller's string is
     * kept to one line here too. */
    for (char *c = out; *c; c++) {
        if ((unsigned char)*c < 0x20u || (unsigned char)*c == 0x7fu) *c = ' ';
    }
}

void player_app_runtime_package_cache_set_runtime_source(PlayerApp *app, int game_index,
                                                         const char *commit,
                                                         const char *origin,
                                                         const char *reason) {
    if (!app || game_index < 0 || game_index >= app->game_count) return;
    player_runtime_source_text(commit, origin, reason,
                               app->runtime_package_cache[game_index].runtime_source,
                               sizeof(app->runtime_package_cache[game_index].runtime_source));
}

const char *player_app_runtime_package_reason(const PlayerApp *app,
                                              const GameRecord *game) {
    const PlayerRuntimePackageCacheEntry *entry =
        player_runtime_cache_for_game(app, game);
    return entry && entry->reason[0] ? entry->reason : NULL;
}

size_t player_library_status_text(bool has_runtime, bool checking, bool check_failed,
                                  bool assets_staged, uint32_t staged_asset_count,
                                  const char *reason, char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    /* The validator's first sentence is the reason a card can afford: the rest
     * is detail for the logs. */
    char first[256] = "";
    if (reason) {
        size_t n = 0;
        while (reason[n] && reason[n] != '.' && n + 1 < sizeof(first)) {
            first[n] = reason[n];
            n++;
        }
        first[n] = '\0';
    }
    int written = 0;
    if (has_runtime) {
        written = snprintf(out, out_size, "Status: Prepared");
    } else if (checking) {
        written = snprintf(out, out_size, "Status: Checking package…");
    } else if (check_failed) {
        written = snprintf(out, out_size, "Check failed: %s",
                           first[0] ? first : "the package could not be checked");
    } else if (assets_staged) {
        written = first[0]
            ? snprintf(out, out_size, "Game files copied: %u. %s",
                       (unsigned)staged_asset_count, first)
            : snprintf(out, out_size, "Game files copied: %u",
                       (unsigned)staged_asset_count);
    } else if (first[0]) {
        written = snprintf(out, out_size, "Not prepared: %s", first);
    } else {
        written = snprintf(out, out_size, "Status: Not prepared");
    }
    if (written < 0) return 0;
    return (size_t)written < out_size ? (size_t)written : out_size - 1;
}

size_t player_incompatible_reason_line(const char *reason, char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    /* Only a whole sentence is a reason worth showing. A parser message or the
     * ABI note arrives without one, ahead of the validator's cache boilerplate
     * (package_rebuild_reason), so those get the plain line; the log keeps the
     * detail. */
    char first[200] = "";
    const char *boiler = reason ? strstr(reason, " Cache component/epoch mismatch") : NULL;
    const char *dot = reason ? strchr(reason, '.') : NULL;
    if (dot != NULL && boiler != NULL && dot > boiler) dot = NULL;
    if (dot != NULL && (size_t)(dot - reason) < sizeof(first)) {
        memcpy(first, reason, (size_t)(dot - reason));
        first[dot - reason] = '\0';
    }
    int written = first[0]
        ? snprintf(out, out_size, "No longer fits this player: %s.", first)
        : snprintf(out, out_size,
                   "Built for another player version, or its package file is unreadable.");
    if (written < 0) return 0;
    return (size_t)written < out_size ? (size_t)written : out_size - 1;
}

/* The reason package discovery stops with no data folder, in this host's words
   (player_data_dir_unavailable_text): a Linux, macOS or Android user is not told to
   set Windows variables (audit 2026-11-17). */
static void player_package_discovery_unavailable(char *reason, size_t reason_size) {
    if (!reason || reason_size == 0) return;
    snprintf(reason, reason_size, "DATA_DIR_UNAVAILABLE: %s; package discovery cannot run.",
             player_data_dir_unavailable_text(nk_platform_host_kind()));
}

NkRuntimePackageStatus player_app_validate_runtime_package(
    const PlayerApp *app,
    const GameRecord *game,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    s_player_ui_validation_calls++;
#endif
    char default_root[NK_MAX_PATH];
    const char *root = player_package_root(app, game);
    if (!root) {
        if (!nk_platform_get_app_data_dir(default_root, sizeof(default_root))) {
            player_package_discovery_unavailable(reason, reason_size);
            return NK_RUNTIME_PACKAGE_MISSING;
        }
        root = default_root;
    }
    NkLaunchEnhancementSources sources = {0};
    if (game && game->enhancement_package_id[0]) player_app_enhancement_sources(app, &sources);
    return nk_launch_validate_runtime_package_for_launch(
        root, game, &sources, out_info, reason, reason_size);
}

static bool player_runtime_cache_entry_matches(const PlayerApp *app, int index,
                                               const GameRecord *game) {
    const PlayerRuntimePackageCacheEntry *entry = &app->runtime_package_cache[index];
    return strcmp(app->games[index].disc_id, game->disc_id) == 0 &&
           strcmp(app->games[index].title_id, game->title_id) == 0 &&
           player_runtime_package_cache_entry_is_for(entry, game);
}

static const PlayerRuntimePackageCacheEntry *player_runtime_cache_for_game(
    const PlayerApp *app, const GameRecord *game) {
    if (!app || !game) return NULL;
    /* The launcher asks about every title on every frame, nearly always with
       the title's own record in app->games. Its cache entry has the same
       index (the package check fills runtime_package_cache[i] for games[i]),
       so that entry answers at once and a large library's frame stays linear
       in its size; the scan below serves copies of a record. */
    if (game >= app->games && game < app->games + app->game_count) {
        int own = (int)(game - app->games);
        if (player_runtime_cache_entry_matches(app, own, game)) {
            return &app->runtime_package_cache[own];
        }
    }
    for (int i = 0; i < app->game_count; i++) {
        if (player_runtime_cache_entry_matches(app, i, game)) {
            return &app->runtime_package_cache[i];
        }
    }
    return NULL;
}

NkRuntimePackageStatus player_app_cached_runtime_package_status(
    const PlayerApp *app, const GameRecord *game) {
    /* This record survives cache invalidation and distinguishes a worker
       infrastructure failure from a validator result of MISSING. */
    if (player_app_runtime_package_worker_start_failed(app, game)) {
        return NK_RUNTIME_PACKAGE_UNKNOWN;
    }
    const PlayerRuntimePackageCacheEntry *entry =
        player_runtime_cache_for_game(app, game);
    if (entry && entry->status_valid) return entry->status;
    /* A failed worker start produced no package result; do not turn that
       infrastructure failure into a validated MISSING status. */
    if (entry && entry->validation_failed) return NK_RUNTIME_PACKAGE_UNKNOWN;
    return game && game->title_id[0] == '\0'
        ? NK_RUNTIME_PACKAGE_INCOMPATIBLE : NK_RUNTIME_PACKAGE_MISSING;
}

bool player_app_runtime_package_check_pending(const PlayerApp *app,
                                               const GameRecord *game) {
    const PlayerRuntimePackageCacheEntry *entry =
        player_runtime_cache_for_game(app, game);
    return entry && entry->validation_pending;
}

bool player_app_runtime_package_check_failed(const PlayerApp *app,
                                              const GameRecord *game) {
    /* A retry has claimed this title again. Keep the title-keyed worker
       failure record until a result arrives, but let the renderer show the
       in-flight check instead of a stale failure badge. A second worker-start
       failure clears validation_pending before returning here and restores
       the actionable failure state. */
    const PlayerRuntimePackageCacheEntry *entry =
        player_runtime_cache_for_game(app, game);
    if (entry && entry->validation_pending) return false;
    if (player_app_runtime_package_worker_start_failed(app, game)) return true;
    return entry && entry->validation_failed;
}

bool player_app_cached_game_has_runtime(const PlayerApp *app,
                                        const GameRecord *game) {
    const PlayerRuntimePackageCacheEntry *entry =
        player_runtime_cache_for_game(app, game);
    return entry && entry->status_valid && entry->runtime_available;
}

bool player_app_game_has_runtime(const PlayerApp *app, const GameRecord *game) {
    if (!game) return false;
    NkLaunchDataRootStatus data_status = player_app_game_data_root_status(
        app, game, NULL, 0, NULL, 0);
    if (data_status != NK_LAUNCH_DATA_ROOT_READY &&
        data_status != NK_LAUNCH_DATA_ROOT_NOT_REQUIRED) return false;
    NkRuntimePackageStatus status = player_app_validate_runtime_package(
        app, game, NULL, NULL, 0);
    return player_runtime_available(status, game, player_package_root(app, game));
}

void player_app_sync_library(PlayerApp *app) {
    if (!app) return;
    player_app_runtime_package_cache_invalidate(app);
    memset(app->cover_art_state, 0, sizeof(app->cover_art_state));
    app->game_count = 0;
    for (int i = 0; i < app->library.count && i < MAX_LIBRARY_GAMES; i++) {
        app->games[i] = app->library.entries[i];
        app->game_count++;
    }
    for (int i = 0; i < app->showcase_count && app->game_count < MAX_LIBRARY_GAMES; i++) {
        bool already_present = false;
        for (int j = 0; j < app->game_count; j++) {
            if (strcmp(app->games[j].disc_id, app->showcase_games[i].disc_id) == 0) {
                already_present = true;
                break;
            }
        }
        if (!already_present) app->games[app->game_count++] = app->showcase_games[i];
    }
    if (app->game_count <= 0) {
        app->selected_game_index = -1;
    } else {
        if (app->selected_game_index < 0) app->selected_game_index = 0;
        if (app->selected_game_index >= app->game_count) {
            app->selected_game_index = app->game_count - 1;
        }
    }
    /* Each title's package variant follows its enhancement setting before any
       check or launch reads the entries. */
    player_app_refresh_title_enhancements(app);
    /* Library synchronization intentionally invalidates the result cache, but
       a title-keyed worker-start failure remains actionable while that title
       is still present. Removal drops it; re-adding then starts clean. */
    player_app_prune_runtime_worker_failures(app);
    /* A game added, removed, re-added with its disc or rebuilt: which games an
       older Nakagawa built is read again (package.json only; the player's own
       identity is kept for the session). */
    app->outdated.scan_requested = true;
    /* A title's Settings > Enhanced holds its game by disc: the game gone, the page closes. */
    player_app_close_enhanced_page_if_title_gone(app);
}

bool player_merge_readded_game(const GameRecord *existing, GameRecord *incoming) {
    if (!existing || !incoming) return false;
    if (strcmp(existing->disc_id, incoming->disc_id) != 0 ||
        strcmp(existing->disc_version, incoming->disc_version) != 0 ||
        existing->iso_size_bytes != incoming->iso_size_bytes) return false;
    bool merged = false;
    if (existing->assets_staged && !incoming->assets_staged && existing->prepared_root[0]) {
        incoming->assets_staged = true;
        incoming->is_prepared = existing->is_prepared;
        snprintf(incoming->prepared_root, sizeof(incoming->prepared_root), "%s",
                 existing->prepared_root);
        incoming->extracted_asset_count = existing->extracted_asset_count;
        incoming->extracted_audio_count = existing->extracted_audio_count;
        incoming->extracted_visual_count = existing->extracted_visual_count;
        incoming->extracted_layout_count = existing->extracted_layout_count;
        merged = true;
    }
    if (!incoming->last_played[0] && existing->last_played[0]) {
        snprintf(incoming->last_played, sizeof(incoming->last_played), "%s",
                 existing->last_played);
        merged = true;
    }
    return merged;
}

static const char *player_showcase_package_status_word(NkRuntimePackageStatus status) {
    switch (status) {
        case NK_RUNTIME_PACKAGE_OK: return "OK";
        case NK_RUNTIME_PACKAGE_MISSING: return "MISSING";
        case NK_RUNTIME_PACKAGE_INCOMPATIBLE: return "INCOMPATIBLE";
        case NK_RUNTIME_PACKAGE_STALE: return "STALE";
        case NK_RUNTIME_PACKAGE_UNKNOWN:
        default: return "UNKNOWN";
    }
}

/* A bundled demo the library leaves out says why, in the player log and the
   developer log, so a hidden demo can be diagnosed from the user's logs. */
static void player_showcase_skipped(PlayerApp *app, const NkTitleEntry *title,
                                    const char *reason) {
    const char *why = reason && reason[0] ? reason : "no reason was given";
    fprintf(stderr, "[PLAYER] Showcase %s (%s) skipped: %s\n", title->primary_disc_id,
            title->id, why);
    player_dev_log_add(app, "showcase", "%s (%s) skipped: %s", title->primary_disc_id,
                       title->id, why);
}

bool player_app_discover_showcase(PlayerApp *app, const char *executable_directory) {
    if (!app || !executable_directory || !executable_directory[0]) return false;
    int written = snprintf(app->showcase_root, sizeof(app->showcase_root),
                           "%sdemos", executable_directory);
    if (written <= 0 || (size_t)written >= sizeof(app->showcase_root)) {
        app->showcase_root[0] = '\0';
        return false;
    }

    app->showcase_count = 0;
    for (int i = 0; i < nk_title_catalog_count && app->showcase_count < MAX_SHOWCASE_GAMES; i++) {
        const NkTitleEntry *title = &nk_title_catalog_entries[i];
        if (!title->id || strncmp(title->id, "showcase-", 9) != 0 ||
            !title->primary_disc_id || !title->display_name) continue;
        GameRecord game;
        memset(&game, 0, sizeof(game));
        game.is_sample = true;
        game.is_showcase_package = true;
        snprintf(game.disc_id, sizeof(game.disc_id), "%s", title->primary_disc_id);
        snprintf(game.title_name, sizeof(game.title_name), "%s", title->display_name);
        snprintf(game.title_id, sizeof(game.title_id), "%s", title->id);
        snprintf(game.disc_version, sizeof(game.disc_version), "1.00");
        snprintf(game.selected_executable, sizeof(game.selected_executable), "EBOOT.BIN");
        if (!player_join_path(game.iso_path, sizeof(game.iso_path), app->showcase_root,
                              "images")) {
            player_showcase_skipped(app, title, "the demos folder path is too long");
            continue;
        }
        size_t image_root_len = strlen(game.iso_path);
        int image_written = snprintf(game.iso_path + image_root_len,
            sizeof(game.iso_path) - image_root_len, "%c%s.iso",
            nk_platform_path_separator(), title->primary_disc_id);
        if (image_written <= 0 ||
            (size_t)image_written >= sizeof(game.iso_path) - image_root_len) {
            player_showcase_skipped(app, title, "the demo's disc image path is too long");
            continue;
        }
        if (!nk_platform_file_exists(game.iso_path)) {
            player_showcase_skipped(app, title,
                                    "its disc image is not in the demos images folder");
            continue;
        }
        snprintf(game.prepared_root, sizeof(game.prepared_root), "%s", app->showcase_root);
        game.iso_size_bytes = (uint64_t)nk_platform_get_file_size(game.iso_path);
        char data_root_reason[512] = "";
        NkLaunchDataRootStatus data_root_status = player_app_game_data_root_status(
            app, &game, NULL, 0, data_root_reason, sizeof(data_root_reason));
        char package_reason[1024] = "";
        NkRuntimePackageStatus package_status = nk_launch_validate_runtime_package(
            app->showcase_root, &game, NULL, package_reason, sizeof(package_reason));
        bool data_root_ready = data_root_status == NK_LAUNCH_DATA_ROOT_READY ||
                               data_root_status == NK_LAUNCH_DATA_ROOT_NOT_REQUIRED;
        game.is_prepared = package_status == NK_RUNTIME_PACKAGE_OK && data_root_ready;
        if (package_status != NK_RUNTIME_PACKAGE_OK) {
            char why[1200];
            snprintf(why, sizeof(why), "package %s: %s",
                     player_showcase_package_status_word(package_status),
                     package_reason[0] ? package_reason : "no reason was given");
            player_showcase_skipped(app, title, why);
            continue;
        }
        if (!data_root_ready) {
            char why[600];
            snprintf(why, sizeof(why), "data folder %s: %s",
                     data_root_status == NK_LAUNCH_DATA_ROOT_MISSING ? "missing" : "invalid",
                     data_root_reason[0] ? data_root_reason : "no reason was given");
            player_showcase_skipped(app, title, why);
            continue;
        }
        game.status = NK_STATUS_PREPARED;
        snprintf(game.last_played, sizeof(game.last_played), "Never");
        app->showcase_games[app->showcase_count++] = game;
    }
    player_app_sync_library(app);
    return app->showcase_count > 0;
}

/* Profile-folder matching follows the host's file-name rules (nk_platform.h). */
static bool player_display_path_char_equal(char a, char b) {
    return nk_platform_path_chars_equal(a, b);
}
static bool player_display_is_separator(char c) {
    return nk_platform_is_path_separator(c);
}

/* The profile folder without trailing separators; 0 when it is empty. */
static size_t player_display_home_length(const char *home) {
    size_t n = strlen(home);
    while (n > 0 && player_display_is_separator(home[n - 1])) n--;
    return n;
}

/* True when the profile folder occurs at `at` as whole path components: what
 * follows it ends the text, or is a separator, white space, quote or bracket. */
static bool player_display_home_matches(const char *at, const char *home, size_t home_len) {
    for (size_t i = 0; i < home_len; i++) {
        if (at[i] == '\0' || !player_display_path_char_equal(at[i], home[i])) return false;
    }
    char next = at[home_len];
    return next == '\0' || player_display_is_separator(next) ||
           isspace((unsigned char)next) || next == '"' || next == '\'' ||
           next == ')' || next == ']' || next == ',';
}

size_t player_display_text_with_home(const char *in, const char *home,
                                     char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    if (!in) return 0;
    size_t home_len = home ? player_display_home_length(home) : 0;
    size_t used = 0;
    const char *p = in;
    while (*p) {
        bool hit = false;
        if (home_len > 0) {
            /* A match must start a path component, not continue a name. */
            bool at_boundary = p == in ||
                !(isalnum((unsigned char)p[-1]) || p[-1] == '_' ||
                  p[-1] == '.' || p[-1] == '-');
            hit = at_boundary && player_display_home_matches(p, home, home_len);
        }
        if (hit) {
            if (used + 2 > out_size) break;
            out[used++] = '~';
            p += home_len;
            continue;
        }
        if (used + 2 > out_size) break;
        out[used++] = *p++;
    }
    out[used] = '\0';
    return used;
}

/* The user's profile folder (`home`) or account name in UTF-8, the encoding of every path
   the player shows, logs and reports; "" when unset or too long. On Windows the narrow
   getenv behind nk_platform_env_home_dir gives ANSI code-page bytes, which never match the
   UTF-8 path of a profile or name outside ASCII, so the wide environment is read
   (nk_platform_env_utf8; audit 2026-11-17). The names are nk_platform_env_home_dir's. */
static void player_user_env_utf8(bool home, char *out, size_t out_size) {
    bool windows = nk_platform_host_kind() == NK_HOST_WINDOWS;
    const char *name = home ? (windows ? "USERPROFILE" : "HOME")
                            : (windows ? "USERNAME" : "USER");
    if (nk_platform_env_utf8(name, out, out_size) != 1) out[0] = '\0';
}

size_t player_display_text(const char *in, char *out, size_t out_size) {
    char home[MAX_PATH_LEN];
    player_user_env_utf8(true, home, sizeof(home));
    return player_display_text_with_home(in, home, out, out_size);
}

/* Puts the library back as it was before a change library.json did not take. A
   newer file the commit found is still noted (nk_library_commit_fresh). */
static void player_library_restore(NkLibrary *lib, const NkLibrary *before) {
    long newer_schema_version = lib->newer_schema_version;
    memcpy(lib, before, sizeof(*lib));
    lib->newer_schema_version = newer_schema_version;
}

bool player_app_add_game(PlayerApp *app, const GameRecord *game) {
    if (!app || !game || game->disc_id[0] == '\0') return false;
    /* A sample is shown, never added to the user's library. */
    if (game->is_sample) return false;

    /* What a re-added disc keeps comes from the record this one replaces, the
       same image's: another image can share the disc ID (a fan translation
       of the same size) and must not lend it its staged files. */
    GameRecord merged = *game;
    const GameRecord *replaced = nk_library_find_replaced(&app->library, game);
    if (replaced) player_merge_readded_game(replaced, &merged);
    game = &merged;

    /* Both the insert and the write report their result: a rejected insert
       (the 64-entry limit) or an unwritable or full user-data directory must
       not report success, or the entry vanishes on the next start, never
       having been persisted. */
    /* A fresh add: the record's earlier hashes and tier go until the check below
       ends, since the file may hold other bytes now. */
    /* The add changes the library in memory before the file. When the file
       cannot be written, the library goes back to what it was, so no card shows
       a title library.json does not hold (audit 2026-11-17). */
    NkLibrary *before = (NkLibrary *)malloc(sizeof(*before));
    if (!before) return false;
    memcpy(before, &app->library, sizeof(*before));
    NkResult add_res = nk_library_add_fresh(&app->library, game);
    if (add_res != NK_OK) {
        free(before);
        player_app_sync_library(app);
        return false;
    }

    /* Written under the library lock from what the file holds now, so a title
       another writer (a bring-up building into this data folder) added since the
       library was loaded is kept (#1768). */
    NkResult save_res = nk_library_commit_fresh(&app->library, game, NULL);
    if (save_res != NK_OK) player_library_restore(&app->library, before);
    free(before);
    player_app_sync_library(app);
    /* Its image is hashed after the add, on main.c's worker, every time it is
       added: a file can change in place. So is any other image of its disc ID
       not hashed yet (one added before this check existed), so the two cards
       get their tiers and a copy of the same image is found to be one. */
    if (save_res == NK_OK) {
        if (player_app_content_import_matches(app, game->iso_path) ||
            player_app_content_import_matches(app, game->source_image_path)) {
            player_app_finish_content_import(app, true);
        }
        (void)player_app_disc_check_queue(app, game);
        for (int i = 0; i < app->library.count; i++) {
            const GameRecord *other = &app->library.entries[i];
            if (strcmp(other->disc_id, game->disc_id) == 0 && !other->content_sha1[0]) {
                (void)player_app_disc_check_queue(app, other);
            }
        }
    }
    return save_res == NK_OK;
}

int player_app_find_game_by_disc_id(const PlayerApp *app, const char *disc_id) {
    if (!app || !disc_id || disc_id[0] == 0) return -1;
    for (int i = 0; i < app->game_count; i++) {
        if (strcmp(app->games[i].disc_id, disc_id) == 0) {
            return i;
        }
    }
    return -1;
}

int player_app_find_game_by_image(const PlayerApp *app, const char *disc_id,
                                  const char *iso_path) {
    if (!app || !disc_id || !iso_path) return -1;
    for (int i = 0; i < app->game_count; i++) {
        if (strcmp(app->games[i].disc_id, disc_id) == 0 &&
            strcmp(app->games[i].iso_path, iso_path) == 0) {
            return i;
        }
    }
    return -1;
}

int player_app_count_games_with_disc_id(const PlayerApp *app, const char *disc_id) {
    int count = 0;
    for (int i = 0; app && disc_id && i < app->game_count; i++) {
        count += strcmp(app->games[i].disc_id, disc_id) == 0;
    }
    return count;
}

int player_app_find_built_game(const PlayerApp *app, const char *disc_id,
                               const char *iso_path) {
    int index = iso_path && iso_path[0]
        ? player_app_find_game_by_image(app, disc_id, iso_path) : -1;
    if (index < 0 && player_app_count_games_with_disc_id(app, disc_id) == 1) {
        index = player_app_find_game_by_disc_id(app, disc_id);
    }
    return index;
}

int player_app_error_subject_index(const PlayerApp *app, const ErrorState *error) {
    if (!app || !error || !error->subject_disc_id[0]) return -1;
    return player_app_find_built_game(app, error->subject_disc_id, error->subject_iso_path);
}

int player_app_find_package_card(const PlayerApp *app, const GameRecord *game) {
    int first = -1;
    for (int i = 0; app && game && i < app->game_count; i++) {
        if (!player_game_same_package(&app->games[i], game)) continue;
        if (strcmp(app->games[i].iso_path, game->iso_path) == 0) return i;
        if (first < 0) first = i;
    }
    return first;
}

int player_app_find_added_game(const PlayerApp *app, const GameRecord *game) {
    return game ? player_app_find_game_by_image(app, game->disc_id, game->iso_path) : -1;
}

/* ---- disc verification (PlayerDiscCheckState) ---- */

/* The library record of one image: its disc ID and file. */
static int player_library_index_of_image(const PlayerApp *app, const char *disc_id,
                                         const char *iso_path) {
    for (int i = 0; i < app->library.count; i++) {
        if (strcmp(app->library.entries[i].disc_id, disc_id) == 0 &&
            strcmp(app->library.entries[i].iso_path, iso_path) == 0) {
            return i;
        }
    }
    return -1;
}

bool player_app_disc_check_queue(PlayerApp *app, const GameRecord *game) {
    if (!app || !game || !game->disc_id[0] || !game->iso_path[0]) return false;
    if (game->is_sample || player_game_is_showcase(game)) return false;
    if (player_library_index_of_image(app, game->disc_id, game->iso_path) < 0) return false;
    PlayerDiscCheckState *check = &app->disc_check;
    for (int i = 0; i < check->count; i++) {
        if (strcmp(check->queue[i].disc_id, game->disc_id) == 0 &&
            strcmp(check->queue[i].iso_path, game->iso_path) == 0) {
            return false;
        }
    }
    if (check->count >= PLAYER_DISC_CHECK_QUEUE) {
        player_dev_log_add(app, "disc check", "%s not checked: %d images are waiting already",
                           game->disc_id, check->count);
        snprintf(check->note, sizeof(check->note), "Some disc images were not checked");
        return false;
    }
    PlayerDiscCheckItem *item = &check->queue[check->count++];
    snprintf(item->disc_id, sizeof(item->disc_id), "%s", game->disc_id);
    snprintf(item->iso_path, sizeof(item->iso_path), "%s", game->iso_path);
    return true;
}

bool player_app_disc_check_take(PlayerApp *app, PlayerDiscCheckItem *out,
                                bool *verified_elsewhere) {
    if (!app || !out) return false;
    PlayerDiscCheckState *check = &app->disc_check;
    if (check->running || check->count == 0) return false;
    if (app->is_game_running || app->launch_pending || app->build_session.is_building) {
        return false;
    }
    *out = check->queue[0];
    if (verified_elsewhere) {
        *verified_elsewhere = nk_library_has_verified_disc_id(&app->library, out->disc_id);
    }
    check->running = true;
    check->cancel_requested = false;
    check->percent = 0;
    return true;
}

void player_app_disc_check_progress(PlayerApp *app, int percent) {
    if (!app || !app->disc_check.running) return;
    app->disc_check.percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
}

/* Put a hashed image's hashes and tier into its record. */
static void player_disc_check_record(PlayerApp *app, const PlayerDiscCheckItem *item,
                                     const NkDiscVerification *result) {
    int index = player_library_index_of_image(app, item->disc_id, item->iso_path);
    if (index < 0) {
        player_dev_log_add(app, "disc check", "%s left the library before its check ended",
                           item->disc_id);
        return;
    }
    GameRecord updated = app->library.entries[index];
    nk_disc_verification_to_entry(result, &updated);
    /* The same image may have a record of another file (it moved, then was
       added again): that record now names this file, so it keeps what a
       re-added disc keeps. */
    const GameRecord *same = nk_library_find_by_key(&app->library, updated.disc_id,
                                                    updated.content_sha1);
    if (same && strcmp(same->iso_path, updated.iso_path) != 0) {
        (void)player_merge_readded_game(same, &updated);
    }
    NkResult res = nk_library_add_or_update(&app->library, &updated);
    /* Under the library lock, from what the file holds now (#1768). */
    if (res == NK_OK) res = nk_library_commit_entry(&app->library, &updated, NULL);
    player_app_sync_library(app);
    if (res != NK_OK) {
        player_dev_log_add(app, "disc check", "%s: the result could not be saved to the library",
                           item->disc_id);
        snprintf(app->disc_check.note, sizeof(app->disc_check.note),
                 "A disc check could not be saved");
        return;
    }
    player_dev_log_add(app, "disc check", "%s: %s", item->disc_id,
                       nk_disc_tier_name((NkDiscTier)updated.disc_verification));
}

void player_app_disc_check_finish(PlayerApp *app, const NkDiscVerification *result) {
    if (!app || !result || !app->disc_check.running) return;
    PlayerDiscCheckState *check = &app->disc_check;
    PlayerDiscCheckItem item = check->queue[0];
    bool cancelled = check->cancel_requested;
    memmove(&check->queue[0], &check->queue[1],
            (size_t)(check->count - 1) * sizeof(check->queue[0]));
    check->count--;
    memset(&check->queue[check->count], 0, sizeof(check->queue[0]));
    check->running = false;
    check->cancel_requested = false;
    check->percent = 0;
    if (result->reason[0]) {
        player_dev_log_add(app, "disc check", "%s: %s", item.disc_id, result->reason);
    }
    static const char *const results[] = {"HASHED", "CANCELLED", "READ_FAILED", "LIST_UNUSABLE"};
    /* Which Redump list the image was compared with (NkDiscListSource). */
    static const char *const lists[] = {"none", "imported", "bundled"};
    printf("[PLAYER] DISC_CHECK disc=%s result=%s tier=%s list=%s\n", item.disc_id,
           (size_t)result->result < sizeof(results) / sizeof(results[0])
               ? results[result->result] : "UNKNOWN",
           nk_disc_tier_name(result->tier),
           (size_t)result->list < sizeof(lists) / sizeof(lists[0]) ? lists[result->list] : "none");
    if (cancelled) {
        /* The library's Cancel: the checks waiting end too, even when the
           running one finished first. */
        memset(check->queue, 0, sizeof(check->queue));
        check->count = 0;
    }
    if (result->result == NK_DISC_VERIFY_HASHED || result->result == NK_DISC_VERIFY_LIST_UNUSABLE) {
        player_disc_check_record(app, &item, result);
        if (result->result == NK_DISC_VERIFY_LIST_UNUSABLE) {
            snprintf(check->note, sizeof(check->note), "The disc list could not be read");
        }
    } else if (!cancelled) {
        snprintf(check->note, sizeof(check->note), "A disc image could not be checked");
    }
}

void player_app_disc_check_cancel(PlayerApp *app) {
    if (!app) return;
    if (app->disc_check.running) {
        app->disc_check.cancel_requested = true;
    } else {
        memset(app->disc_check.queue, 0, sizeof(app->disc_check.queue));
        app->disc_check.count = 0;
    }
}

void player_app_disc_check_hide_note(PlayerApp *app) {
    if (app) app->disc_check.note[0] = '\0';
}

bool player_app_disc_check_line(const PlayerApp *app, char *out, size_t out_size,
                                bool *offers_cancel) {
    if (offers_cancel) *offers_cancel = false;
    if (!app || !out || out_size == 0) return false;
    out[0] = '\0';
    const PlayerDiscCheckState *check = &app->disc_check;
    if (check->running) {
        /* While it stops, Cancel stays (asking again does nothing more). */
        if (offers_cancel) *offers_cancel = true;
        if (check->cancel_requested) {
            snprintf(out, out_size, "Stopping the disc check");
        } else if (check->count > 1) {
            snprintf(out, out_size, "Checking disc images: %d%%, %d more", check->percent,
                     check->count - 1);
        } else {
            snprintf(out, out_size, "Checking disc image: %d%%", check->percent);
        }
        return true;
    }
    if (check->note[0]) {
        snprintf(out, out_size, "%s", check->note);
        return true;
    }
    return false;
}

const char *player_disc_tier_badge(uint32_t tier) {
    switch ((NkDiscTier)tier) {
        case NK_DISC_TIER_VERIFIED_RETAIL: return "Verified retail";
        case NK_DISC_TIER_MODIFIED: return "Modified disc";
        case NK_DISC_TIER_UNKNOWN: return "Unknown dump";
        case NK_DISC_TIER_NOT_CHECKED:
        default: return NULL;
    }
}

const char *player_disc_tier_note(uint32_t tier) {
    switch ((NkDiscTier)tier) {
        case NK_DISC_TIER_VERIFIED_RETAIL:
            return "Disc check: this image matches a retail disc in Redump's disc list.";
        case NK_DISC_TIER_MODIFIED:
            return "Disc check: its disc ID is a retail disc's, but its contents match no "
                   "dump of it in the disc list. A damaged dump does that as well as a changed "
                   "copy; dump the disc again and check it to tell which.";
        case NK_DISC_TIER_UNKNOWN:
            return "Disc check: not in the disc list. That doesn't mean it's bad: it is "
                   "only not shown to be retail, and its disc ID isn't one the list names.";
        case NK_DISC_TIER_NOT_CHECKED:
        default: return NULL;
    }
}

const char *player_app_selected_disc_id(const PlayerApp *app) {
    if (!app) return NULL;
    if (app->selected_game_index < 0 || app->selected_game_index >= app->game_count) return NULL;
    if (!app->games[app->selected_game_index].disc_id[0]) return NULL;
    return app->games[app->selected_game_index].disc_id;
}

/* ---- The play modes' parts (#2055) ----
   One row per part of Enhanced (PlayerEnhancedPart). Reading, saving, the launch line and both
   settings pages walk this table, so a new part is one more row. */
static const int k_part_af_values[] = {16, 8, 4, 2, 0};
static const char *const k_part_af_labels[] = {"16x", "8x", "4x", "2x", "Off"};
static const char *const k_part_af_words[] = {"16", "8", "4", "2", "0"};
static const int k_part_switch_values[] = {1, 0};
static const char *const k_part_switch_labels[] = {"On", "Off"};
static const char *const k_part_switch_words[] = {"on", "off"};
static const char *const k_part_smooth_words[] = {"x2", "off"};
static const char *const k_part_sas_words[] = {"sinc", "off"};
static const int k_part_tess_values[] = {2, 3, 4, 0};
static const char *const k_part_tess_labels[] = {"2x", "3x", "4x", "Off"};
static const char *const k_part_tess_words[] = {"2", "3", "4", "off"};
static const char *const k_part_wide_words[] = {"fill", "off"};
static const int k_part_load_values[] = {ACE_LOAD_AUTO, ACE_LOAD_FAST, ACE_LOAD_OFF};
static const char *const k_part_load_labels[] = {
    NK_UI_STR(ADAPTER_LOADING_AUTOMATIC), NK_UI_STR(ADAPTER_LOADING_SHORT_WAITS),
    NK_UI_STR(SETTINGS_OFF)
};
static const char *const k_part_load_words[] = {"auto", "fast", "off"};
/* 4x anyway follows 4x, so a row that steps to 4x and shows the warning steps next to the choice
   that keeps it (player_ssaa_factor). A file with "4" and no "4-anyway" is plain 4x. */
static const int k_part_ssaa_values[] = {2, 4, PLAYER_SSAA_4_ANYWAY, 0};
static const char *const k_part_ssaa_labels[] = {"2x", "4x", "4x anyway", "Off"};
static const char *const k_part_ssaa_words[] = {"2", "4", "4-anyway", "off"};
static const char *const k_part_pad_words[] = {"late", "off"};
static const char *const k_part_shadow_words[] = {"soft", "off"};
static const char *const k_part_peak_words[] = {"limit", "off"};
static const char *const k_part_upscale_labels[] = {"FSR 1", "Off"};
static const char *const k_part_upscale_words[] = {"fsr1", "off"};
static const int k_part_texscale_values[] = {2, 3, 4, 5, 6, 0};
static const char *const k_part_texscale_labels[] = {"2x", "3x", "4x", "5x", "6x", "Off"};
static const char *const k_part_texscale_words[] = {"2", "3", "4", "5", "6", "off"};
static const char *const k_part_depth_words[] = {"32", "off"};

static const PlayerEnhancedPartInfo k_enhanced_parts[PLAYER_PART_COUNT] = {
    {"af", "Texture filtering",
     "Keeps slanted surfaces sharp. Save pictures keep the filtering.",
     5, k_part_af_values, k_part_af_labels, k_part_af_words, 16, false},
    {"text", "Crisp system text",
     "Draws the on-screen keyboard at your screen's resolution.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 1, false},
    {"readout", "Speed readout",
     "The game's speed and frame rate in a corner, over its HUD.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 0, false},
    {"notice", "Game badge",
     "Names the mode for a few seconds when a game starts.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 1, false},
    /* Host-only (contract 10.8): what a game reads is unchanged. Objects a game skips as off
       screen are missing from the sides until that title has its own culling item. */
    {"wide", "Widescreen",
     "Shows more 3D space; the HUD keeps its shape. Some objects pop in. Smooth motion disables "
     "it.",
     2, k_part_switch_values, k_part_switch_labels, k_part_wide_words, 0, false},
    {"smooth", "Smooth motion",
     "Smooths steady 30 FPS scenes only where it can follow the motion. Adds about 17 ms of delay.",
     2, k_part_switch_values, k_part_switch_labels, k_part_smooth_words, 0, false},
    /* A guest-visible item (contract 11.3.1): off by default until its "nothing worse" runs
       exist (11.2 item 4), with its own off switch in the library and each title (item 2). */
    {"sas", "Clean pitched sound",
     "Sounds played at a changed pitch come out cleaner. The game reads the changed sound too.",
     2, k_part_switch_values, k_part_switch_labels, k_part_sas_words, 0, false},
    /* A guest-visible item (contract 11.3.7) that alters GE timing (SR_GE_TIMING): off by default
       and in no preset, with its own off switch in the library and each title. */
    {"tess", "Finer patches",
     "Rounder curved surfaces. Slower. Save pictures show it too.",
     4, k_part_tess_values, k_part_tess_labels, k_part_tess_words, 0, false},
    /* A guest-visible item (contract 11.3.6): off by default; it matters only for a title whose own
       package carries the culling hook, and only with Widescreen on. */
    {"cull", "Wider culling",
     "Ace only, with Widescreen, in games that have a culling build. The game's memory changes.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 0, true},
    /* Presentation only (contract section 2.2): the window and its recording, never the guest. */
    {"upscale", "Sharper enlarging",
     "AMD FSR 1 sharpens what you see and record. Screenshots and save pictures don't change.",
     2, k_part_switch_values, k_part_upscale_labels, k_part_upscale_words, 0, false},
    /* A guest-visible item (contract 11.3.11): off by default; it acts only for a title whose
       catalog entry declares the stick dead zone the game ignores. */
    {"stick", "Stick dead zone",
     "Ace only, in games that ignore part of the stick. Small pushes count; the feel changes.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 0, true},
    /* The legacy fast value still selects the declared waits of an Ace package. Auto
       has no package dependency. Both values change guest timing and stay out of presets. */
    {"load", NK_UI_STR(ADAPTER_LOADING_SPEED), NK_UI_STR(ADAPTER_LOADING_DESCRIPTION),
     3, k_part_load_values, k_part_load_labels, k_part_load_words, ACE_LOAD_OFF, false},
    {"twin", "Full 32-bit colour",
     "Shows 16-bit games in full colour, without dither. Uses more memory.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 0, false},
    /* Host presentation only (contract 10.21): the picture the window shows, never guest memory.
       Off by default and in every preset: it multiplies the GPU's work by 4 or 16. At a render
       scale of 3x or 4x the row warns and plain 4x runs at 2x (player_ssaa_sentence). */
    {"ssaa", "Supersampling",
     "Smooths jagged edges. 2x takes 4 times the GPU work, 4x 16 times.",
     4, k_part_ssaa_values, k_part_ssaa_labels, k_part_ssaa_words, 0, false},
    /* A guest-visible item (contract 11.3.8): every present commits the smoothed frame to guest VRAM,
       as texture filtering does. Off by default until its "nothing worse" runs exist (11.2 item 4),
       with its own off switch in the library and each title (item 2). */
    {"mips", "Smooth far textures",
     "Slightly less shimmer on far textures. Uses CPU; may stutter on new textures.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 0, false},
    /* A guest-visible item (contract 11.3.4): off by default, in no preset, and in effect only for
       a title with a pack of the player's own chosen on its page. */
    {"texpack", "Texture pack",
     "Draws the texture pack chosen on a game's page. Save pictures show it too.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 0, false},
    /* A guest-visible item (contract 11.3.9): it moves when each logic update starts, so it is off
       by default, in no preset, and matters only for a title running its 60 FPS game logic package. */
    {"pad", "Late pad sampling",
     "Ace only, with 60 FPS logic. Reads the pad later in each frame; the game's timing changes.",
     2, k_part_switch_values, k_part_switch_labels, k_part_pad_words, 0, true},
    /* A guest-visible item (contract 11.3.13): off by default and in no preset; it matters only for a
       title whose own package declares its shadow textures, and only in Ace. The softened shadows
       reach the frame the game reads. */
    {"shadow", "Soft shadows",
     "Ace only, in games whose package names their shadows. Softens shadow edges. Save pictures "
     "show it too.",
     2, k_part_switch_values, k_part_switch_labels, k_part_shadow_words, 0, true},
    /* Host sound only (contract 10.22, #2137): the guest's SAS buffer keeps the PSP's saturated
       bytes. Off by default and in every preset; the limiter's output is 71 frames (1.6 ms) late. */
    {"peak", "Unclipped sound",
     "Softens loud sound that the PSP clips. Changes only what you hear; sound plays 1.6 ms later.",
     2, k_part_switch_values, k_part_switch_labels, k_part_peak_words, 0, false},
    /* Guest-visible items (contract 10.10 and 11.3.3): every present commits the frame, scaled copies
       and nearest 2D draws included, to guest VRAM. Off by default and in no preset until their
       "nothing worse" runs exist (11.2 item 4), each with its own off switch in the library and each
       title (item 2). Smart 2D makes anti-aliased glyph text blocky, which its sentence says. Each
       sentence fits two lines beside its button at the design text size: a third line would move
       every row's sentence under its button (scr_wizard_column). */
    {"texscale", "Texture scaling",
     "Redraws textures with xBRZ. Uses GPU memory. Save pictures show it too.",
     6, k_part_texscale_values, k_part_texscale_labels, k_part_texscale_words, 0, false},
    {"smart2d", "Smart 2D filter",
     "Sharp HUD art above 1x, but soft text turns blocky. Save pictures show it too.",
     2, k_part_switch_values, k_part_switch_labels, k_part_switch_words, 0, false},
    /* A guest-visible item (contract 11.3.12): every present commits the frame, whose colour
       changes where two surfaces lie within one 16-bit depth step, to guest VRAM; the depth bytes
       stay the PSP's. Off by default and in no preset until its "nothing worse" runs exist (11.2
       item 4), with its own off switch in the library and each title (item 2). On, the line
       carries depth=32 (10.20). */
    {"depth", "32-bit depth",
     "Far surfaces flicker less, but decals can speckle. Uses more GPU memory. Save pictures show "
     "it too.",
     2, k_part_switch_values, k_part_switch_labels, k_part_depth_words, 0, false},
};

const PlayerEnhancedPartInfo *player_enhanced_part(int part) {
    return part >= 0 && part < PLAYER_PART_COUNT ? &k_enhanced_parts[part] : NULL;
}

/* The index of `value` in the part's list, or -1. */
static int enhanced_part_value_index(int part, int value) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    for (int i = 0; info && i < info->value_count; i++) {
        if (info->values[i] == value) return i;
    }
    return -1;
}

/* The value a word names for a part, or -1 when the part has no such word. */
static int enhanced_part_value_from_word(int part, const char *word) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    for (int i = 0; info && word && i < info->value_count; i++) {
        if (strcmp(info->words[i], word) == 0) return info->values[i];
    }
    return -1;
}

/* A part's value as the launch line and the settings file write it; a value the part does
   not have is written as off. */
static const char *enhanced_part_word(int part, int value) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    int index = enhanced_part_value_index(part, value);
    if (index < 0) index = enhanced_part_value_index(part, 0);
    return info && index >= 0 ? info->words[index] : "off";
}

const char *player_enhanced_part_label(int part, int value) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    int index = enhanced_part_value_index(part, value);
    if (index < 0) index = enhanced_part_value_index(part, 0);
    return info && index >= 0 ? info->labels[index] : "Off";
}

const char *player_enhanced_part_unavailable_label(int part, int value, int smooth) {
    if (part == PLAYER_PART_WIDE &&
        ace_wide_fill_blocked_by_smooth(value != 0, smooth != 0)) {
        return "Off";
    }
    return NULL;
}

const char *player_play_mode_name(PlayerPlayMode mode) {
    switch (mode) {
        case PLAYER_PLAY_AUTHENTIC: return "Authentic";
        case PLAYER_PLAY_ENHANCED: return "Enhanced";
        case PLAYER_PLAY_ACE: return "Ace";
        default: return "Library default";
    }
}

static void player_enhanced_defaults(PlayerEnhancedSettings *enhanced) {
    enhanced->library = PLAYER_PLAY_AUTHENTIC;
    for (int p = 0; p < PLAYER_PART_COUNT; p++) enhanced->part[p] = k_enhanced_parts[p].fresh;
}

void player_app_settings_init_default(PlayerSettings *settings) {
    if (!settings) return;
    settings->resolution_scale = 1; /* native 480x272: the verified path; upscaling is opt-in */
    settings->present_scaling = NK_PRESENT_SCALING_SHARP;
    settings->fullscreen = false;
    settings->launcher_fullscreen = false;
    settings->vsync = true;
    settings->graphics_preset = PLAYER_PRESET_CUSTOM;
    settings->fps_cap = -1;
    settings->master_volume = 80;
    settings->reduce_motion_choice = PLAYER_SYSTEM_CHOICE_AUTO;
    settings->high_contrast_choice = PLAYER_SYSTEM_CHOICE_AUTO;
    settings->interface_size_pct = 0;
    settings->text_size_pct = 100;
    settings->ui_sounds = false;
    settings->launcher_music = false;
    settings->launcher_music_volume = 80;
    settings->save_backup_keep = 5;
    settings->launcher_game_music = true;
    settings->launcher_theme[0] = '\0';
    memset(settings->theme_unlocks, 0, sizeof(settings->theme_unlocks));
    settings->theme_unlock_count = 0;
    settings->library_sort = PLAYER_LIBRARY_SORT_PLAYED;
    settings->launcher_window_maximized = false;
    settings->launcher_window_position_valid = false;
    settings->launcher_window_x = 0;
    settings->launcher_window_y = 0;
    settings->launcher_window_width = 1280;
    settings->launcher_window_height = 720;
    settings->controller_name[0] = '\0';
    settings->controller_connected = false;
    settings->network_mode = NK_NETWORK_MODE_OFFLINE;
    settings->online_mode = false;
    settings->online_news = true;
    settings->online_reports = true;
    settings->share_system_libraries = true;
    settings->build_speed = PACKAGE_BUILD_SPEED_BALANCED;
    settings->check_updates_at_start = false;
    settings->discord_presence = false;
    settings->achievements_enabled = false;
    settings->download_cover_art = false;
    settings->cheats = false;
    settings->picker_folder[0] = '\0';
    settings->rebuild_prompt_version[0] = '\0';
    settings->developer_mode = false;
    settings->online_play = false;
    snprintf(settings->online_play_server, sizeof(settings->online_play_server), "%s",
             NK_ADHOC_DEFAULT_SERVER);
    settings->online_play_consent[0] = '\0';
    settings->online_play_port_offset = NK_RELAY_PORT_OFFSET;
    snprintf(settings->nickname, sizeof(settings->nickname), "%s", NK_NICKNAME_DEFAULT);
    settings->nickname_asked = false;
    /* Authentic until the player chooses Enhanced; the parts keep their values while it
       is not chosen. */
    player_enhanced_defaults(&settings->enhanced);
    memset(settings->title_play, 0, sizeof(settings->title_play));
    settings->title_play_count = 0;
    memset(settings->title_packs, 0, sizeof(settings->title_packs));
    settings->title_pack_count = 0;
    memset(settings->font_note_hidden, 0, sizeof(settings->font_note_hidden));
    settings->font_note_hidden_count = 0;
}

static bool resolution_scale_valid(int scale) {
    /* The GPU rasterizer supports at most 4x (ge_gpu MAX_SCALE); 8x was never
       honoured by any consumer, so a persisted 8 falls back to the default
       instead of pretending. */
    return scale == 1 || scale == 2 || scale == 3 || scale == 4;
}

static bool fps_cap_valid(int cap) {
    return cap == -1 || cap == 0;
}

/* Persisted by name, so the file reads plainly and a renumbering cannot change a choice. */
static const char *const kPresentScalingNames[] = { "sharp", "integer", "bilinear" };

static bool interface_size_valid(int64_t pct) {
    return pct == 0 || pct == 100 || pct == 125 || pct == 150 || pct == 200;
}

/* The launcher's text sizes (NkUiViewport.text_size_pct). */
static bool text_size_valid(int64_t pct) {
    return pct == 100 || pct == 125 || pct == 150;
}

/* A title entry that follows the library everywhere. */
static void title_play_blank(PlayerTitlePlay *entry) {
    memset(entry->key, 0, sizeof(entry->key));
    entry->mode = PLAYER_PLAY_LIBRARY;
    for (int p = 0; p < PLAYER_PART_COUNT; p++) entry->part[p] = -1;
    entry->logic_60 = -1;
}

static bool title_play_differs(const PlayerTitlePlay *t) {
    if (t->mode != PLAYER_PLAY_LIBRARY || t->logic_60 >= 0) return true;
    for (int p = 0; p < PLAYER_PART_COUNT; p++) {
        if (t->part[p] >= 0) return true;
    }
    return false;
}

static int title_play_index(const PlayerSettings *settings, const char *key) {
    for (int i = 0; settings && key && i < settings->title_play_count; i++) {
        if (strcmp(settings->title_play[i].key, key) == 0) return i;
    }
    return -1;
}

static void title_play_remove_at(PlayerSettings *settings, int index) {
    int last = --settings->title_play_count;
    if (index != last) settings->title_play[index] = settings->title_play[last];
    memset(&settings->title_play[last], 0, sizeof(settings->title_play[last]));
}

/* Saves `entry` (its key already normalised): replaced, added, or removed when it no longer
   differs from the library. False when it is a new entry and the table is full: nothing
   changed. */
static bool title_play_store(PlayerSettings *settings, const PlayerTitlePlay *entry) {
    int index = title_play_index(settings, entry->key);
    if (!title_play_differs(entry)) {
        if (index >= 0) title_play_remove_at(settings, index);
        return true;
    }
    if (index >= 0) {
        settings->title_play[index] = *entry;
    } else if (settings->title_play_count < MAX_LIBRARY_GAMES) {
        settings->title_play[settings->title_play_count++] = *entry;
    } else {
        return false;
    }
    return true;
}

/* The title's entry to change: the saved one, or a blank one for its disc. False for a disc ID
   that is not a PSP disc ID. */
static bool title_play_entry(const PlayerApp *app, int game_index, PlayerTitlePlay *entry) {
    const PlayerTitlePlay *saved =
        player_settings_title_play(&app->settings, app->games[game_index].disc_id);
    if (saved) {
        *entry = *saved;
        return true;
    }
    title_play_blank(entry);
    return player_disc_id_key(app->games[game_index].disc_id, entry->key);
}

/* Saves a library title's choice (title_play_store). Entries outlive a disc's removal, so a
   full table makes room by dropping the choices of discs no longer in the library: every
   library title then has room, as the table holds as many entries as the library holds
   titles. A choice that still does not fit is refused visibly and nothing is saved
   (audit 2026-11-17). */
static bool player_app_title_play_store(PlayerApp *app, const PlayerTitlePlay *entry) {
    if (title_play_store(&app->settings, entry)) return true;
    int dropped = 0;
    for (int i = app->settings.title_play_count - 1; i >= 0; i--) {
        bool in_library = false;
        for (int g = 0; g < app->game_count && !in_library; g++) {
            char key[PLAYER_DISC_ID_KEY_LEN];
            in_library = player_disc_id_key(app->games[g].disc_id, key) &&
                         strcmp(key, app->settings.title_play[i].key) == 0;
        }
        if (!in_library) {
            title_play_remove_at(&app->settings, i);
            dropped++;
        }
    }
    if (dropped > 0) {
        player_dev_log_add(app, "settings",
                           "%d saved play choices of discs no longer in the library were "
                           "dropped to make room", dropped);
    }
    if (title_play_store(&app->settings, entry)) return true;
    player_app_set_error(app, "INTERNAL_ERROR", "Setting not saved",
                         "Nakagawa could not keep this game's play setting: its table of "
                         "per-game settings is full. Nothing was changed.",
                         "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY
                                                                : app->active_view);
    return false;
}

static PlayerPlayMode play_mode_from_word(const char *word) {
    if (!word) return PLAYER_PLAY_LIBRARY;
    if (strcmp(word, "authentic") == 0) return PLAYER_PLAY_AUTHENTIC;
    if (strcmp(word, "enhanced") == 0) return PLAYER_PLAY_ENHANCED;
    if (strcmp(word, "ace") == 0) return PLAYER_PLAY_ACE;
    return PLAYER_PLAY_LIBRARY;
}

static const char *play_mode_word(PlayerPlayMode mode) {
    switch (mode) {
        case PLAYER_PLAY_AUTHENTIC: return "authentic";
        case PLAYER_PLAY_ENHANCED: return "enhanced";
        case PLAYER_PLAY_ACE: return "ace";
        default: return "library";
    }
}

/* Reads "enhanced" and "title_play" (#2055). A part's word this build does not know reads as
   off, as does a part missing from a library block that exists, so a part a later build adds
   stays off for an existing file until the player turns it on; a library default other than
   "enhanced" is Authentic; a title mode this build does not know follows the library. */
static void play_settings_read_titles(PlayerSettings *settings, const NkJsonNode *titles);

static void play_settings_read(PlayerSettings *settings, const NkJsonNode *enhanced,
                               const NkJsonNode *titles) {
    const char *library = nk_json_get_string(nk_json_obj_get(enhanced, "default"));
    settings->enhanced.library = library && strcmp(library, "enhanced") == 0
        ? PLAYER_PLAY_ENHANCED : PLAYER_PLAY_AUTHENTIC;
    for (int p = 0; p < PLAYER_PART_COUNT; p++) {
        int value = enhanced_part_value_from_word(
            p, nk_json_get_string(nk_json_obj_get(enhanced, k_enhanced_parts[p].key)));
        settings->enhanced.part[p] = value >= 0 ? value : 0;
    }
    play_settings_read_titles(settings, titles);
}

/* Reads the "title_play" map, with or without an "enhanced" block: a file that names a title's
   mode but not the library's keeps the library's fresh defaults and still honours the title's
   choice (a launcher that writes only "title_play/<ID>/mode" relies on it). */
static void play_settings_read_titles(PlayerSettings *settings, const NkJsonNode *titles) {
    if (!titles || !nk_json_is_object(titles)) return;
    for (size_t i = 0; i < titles->u.obj.count; i++) {
        const NkJsonMember *member = &titles->u.obj.members[i];
        PlayerTitlePlay entry;
        title_play_blank(&entry);
        if (!member->key || !nk_json_is_object(member->val) ||
            !player_disc_id_key(member->key, entry.key)) {
            continue;
        }
        entry.mode = play_mode_from_word(nk_json_get_string(nk_json_obj_get(member->val, "mode")));
        for (int p = 0; p < PLAYER_PART_COUNT; p++) {
            const NkJsonNode *node = nk_json_obj_get(member->val, k_enhanced_parts[p].key);
            if (!node) continue;
            int value = enhanced_part_value_from_word(p, nk_json_get_string(node));
            entry.part[p] = value >= 0 ? value : 0;
        }
        {
            const NkJsonNode *node = nk_json_obj_get(member->val, "logic_60");
            const char *word = nk_json_get_string(node);
            if (node) entry.logic_60 = word && strcmp(word, "on") == 0 ? -1 : 0;
        }
        (void)title_play_store(settings, &entry);
    }
}

/* The development builds' "Ace Mode" settings (before #2055), mapped onto the play modes as
   docs/ENHANCEMENT_CONTRACT.md section 10.9 says:
   - "ace" {"enabled": true} is an Enhanced library default, false Authentic; its feature
     values carry over (a value this build does not know keeps the fresh default, as those
     builds did);
   - an "ace_titles" mode "ace" is Enhanced, "authentic" Authentic, and its feature values
     carry over;
   - a disc in "enhancement_60hz_discs" becomes plain Ace (owner, 2026-11-04): every Enhanced
     part as the library has it, the title's own values kept, plus its 60 FPS game logic. A
     title chosen Authentic stays Authentic: its 60 FPS game logic was not in effect. */
static void play_settings_read_legacy(PlayerSettings *settings, const NkJsonNode *root) {
    const NkJsonNode *ace = nk_json_obj_get(root, "ace");
    if (ace && nk_json_is_object(ace)) {
        bool b = false;
        int64_t af = 0;
        if (nk_json_get_bool(nk_json_obj_get(ace, "enabled"), &b)) {
            settings->enhanced.library = b ? PLAYER_PLAY_ENHANCED : PLAYER_PLAY_AUTHENTIC;
        }
        /* Range-checked before the cast, so 2^32 + 16 is refused, not read as 16. */
        if (nk_json_get_int64(nk_json_obj_get(ace, "af"), &af) && af >= INT_MIN &&
            af <= INT_MAX && enhanced_part_value_index(PLAYER_PART_FILTERING, (int)af) >= 0) {
            settings->enhanced.part[PLAYER_PART_FILTERING] = (int)af;
        }
        if (nk_json_get_bool(nk_json_obj_get(ace, "text"), &b))
            settings->enhanced.part[PLAYER_PART_TEXT] = b;
        if (nk_json_get_bool(nk_json_obj_get(ace, "readout"), &b))
            settings->enhanced.part[PLAYER_PART_READOUT] = b;
        if (nk_json_get_bool(nk_json_obj_get(ace, "notice"), &b))
            settings->enhanced.part[PLAYER_PART_NOTICE] = b;
        int smooth = enhanced_part_value_from_word(
            PLAYER_PART_SMOOTH, nk_json_get_string(nk_json_obj_get(ace, "smooth")));
        if (smooth >= 0) settings->enhanced.part[PLAYER_PART_SMOOTH] = smooth;
    }
    const NkJsonNode *titles = nk_json_obj_get(root, "ace_titles");
    if (titles && nk_json_is_object(titles)) {
        for (size_t i = 0; i < titles->u.obj.count; i++) {
            const NkJsonMember *member = &titles->u.obj.members[i];
            const NkJsonNode *obj = member->val;
            PlayerTitlePlay entry;
            title_play_blank(&entry);
            if (!member->key || !nk_json_is_object(obj) ||
                !player_disc_id_key(member->key, entry.key)) {
                continue;
            }
            const char *mode = nk_json_get_string(nk_json_obj_get(obj, "mode"));
            entry.mode = mode && strcmp(mode, "ace") == 0 ? PLAYER_PLAY_ENHANCED
                       : mode && strcmp(mode, "authentic") == 0 ? PLAYER_PLAY_AUTHENTIC
                       : PLAYER_PLAY_LIBRARY;
            int64_t af = -1;
            bool b = false;
            if (nk_json_get_int64(nk_json_obj_get(obj, "af"), &af) && af >= INT_MIN &&
                af <= INT_MAX && enhanced_part_value_index(PLAYER_PART_FILTERING, (int)af) >= 0) {
                entry.part[PLAYER_PART_FILTERING] = (int)af;
            }
            if (nk_json_get_bool(nk_json_obj_get(obj, "text"), &b)) entry.part[PLAYER_PART_TEXT] = b;
            if (nk_json_get_bool(nk_json_obj_get(obj, "readout"), &b)) entry.part[PLAYER_PART_READOUT] = b;
            if (nk_json_get_bool(nk_json_obj_get(obj, "notice"), &b)) entry.part[PLAYER_PART_NOTICE] = b;
            entry.part[PLAYER_PART_SMOOTH] = enhanced_part_value_from_word(
                PLAYER_PART_SMOOTH, nk_json_get_string(nk_json_obj_get(obj, "smooth")));
            (void)title_play_store(settings, &entry);
        }
    }
    const NkJsonNode *discs = nk_json_obj_get(root, "enhancement_60hz_discs");
    size_t count = discs && nk_json_is_array(discs) ? nk_json_array_count(discs) : 0;
    for (size_t i = 0; i < count; i++) {
        const char *disc = nk_json_get_string(nk_json_array_get(discs, i));
        char key[PLAYER_DISC_ID_KEY_LEN];
        PlayerTitlePlay entry;
        if (!disc || !player_disc_id_key(disc, key)) continue;
        const PlayerTitlePlay *saved = player_settings_title_play(settings, key);
        if (saved) {
            entry = *saved;
        } else {
            title_play_blank(&entry);
            memcpy(entry.key, key, sizeof(entry.key));
        }
        if (entry.mode == PLAYER_PLAY_AUTHENTIC) continue;
        entry.mode = PLAYER_PLAY_ACE;
        entry.logic_60 = -1;
        (void)title_play_store(settings, &entry);
    }
}

/* Writes `src` as a JSON string, every control character escaped, streamed so nothing is cut. */
static void settings_write_json_string(FILE *f, const char *src) {
    fputc('"', f);
    for (size_t i = 0; src && src[i]; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            fputc('\\', f);
            fputc((int)c, f);
        } else if (c < 0x20) {
            fprintf(f, "\\u%04x", (unsigned)c);
        } else {
            fputc((int)c, f);
        }
    }
    fputc('"', f);
}

static int title_pack_index(const PlayerSettings *settings, const char *key) {
    for (int i = 0; settings && key && i < settings->title_pack_count; i++) {
        if (strcmp(settings->title_packs[i].key, key) == 0) return i;
    }
    return -1;
}

/* Stores `path` as the pack of the title `key` (already normalised), or forgets it for an empty
   path. False only when a new title would pass PLAYER_MAX_TITLE_PACKS or the path does not fit. */
static bool title_pack_store(PlayerSettings *settings, const char *key, const char *path) {
    int index = title_pack_index(settings, key);
    if (!path || !path[0]) {
        if (index >= 0) {
            int last = --settings->title_pack_count;
            if (index != last) settings->title_packs[index] = settings->title_packs[last];
            memset(&settings->title_packs[last], 0, sizeof(settings->title_packs[last]));
        }
        return true;
    }
    if (strlen(path) >= sizeof(settings->title_packs[0].path)) return false;
    if (index < 0) {
        if (settings->title_pack_count >= PLAYER_MAX_TITLE_PACKS) return false;
        index = settings->title_pack_count++;
        memcpy(settings->title_packs[index].key, key, sizeof(settings->title_packs[index].key));
    }
    snprintf(settings->title_packs[index].path, sizeof(settings->title_packs[index].path), "%s",
             path);
    return true;
}

/* Strict UTF-8: no overlong form, surrogate or code point past U+10FFFF. */
static bool texpack_utf8_valid(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    size_t left = strlen(s);
    while (left > 0u) {
        size_t len = nk_utf8_char_len(p, left, 0u);
        if (len == 0u) return false;
        p += len;
        left -= len;
    }
    return true;
}

/* Cuts `s` back so it does not end inside a UTF-8 sequence (a fixed buffer filled by snprintf
   can stop mid-character), so a page never shows half a glyph. */
static void texpack_utf8_trim(char *s) {
    size_t n = strlen(s), start = n;
    while (start > 0 && ((unsigned char)s[start - 1] & 0xC0u) == 0x80u) start--;
    if (start == 0) return;
    const unsigned char lead = (unsigned char)s[start - 1];
    const size_t want = (lead & 0xE0u) == 0xC0u ? 2u : (lead & 0xF0u) == 0xE0u ? 3u
                      : (lead & 0xF8u) == 0xF0u ? 4u : 1u;
    if (lead >= 0x80u && n - (start - 1) < want) s[start - 1] = '\0';
}

/* Why a folder cannot be kept as a texture pack, or NULL when it can: settings.json holds UTF-8
   only (a file the loader refuses would lose every setting), the folder must be a full filesystem
   path rather than a Windows device, and it must fit PlayerTitlePack.path. */
static const char *texpack_path_problem(const char *path) {
    if (!path || !path[0]) return "no folder was chosen";
    if (!texpack_utf8_valid(path)) return "the folder's path is not valid UTF-8";
    if (nk_platform_path_is_device(path)) return "the folder's path names a Windows device";
    /* A full path on this host (Win32: a drive letter, ':' and a separator, or two separators;
       POSIX: a leading '/'): a relative one would be read against the game's working folder,
       not the player's, and so could name another folder. */
    if (!nk_platform_path_is_absolute(path)) return "the folder's path is not a full path";
    if (strlen(path) >= sizeof(((PlayerTitlePack *)0)->path))
        return "the folder's path is 512 characters or longer";
    return NULL;
}

/* Reads "texture_packs": {"<disc ID>": "<folder>"}. A member that is not a disc ID and a usable
   folder (texpack_path_problem) is not kept; the return says how many, so the player is told. */
static int texture_packs_read(PlayerSettings *settings, const NkJsonNode *packs) {
    int dropped = 0;
    if (!packs || !nk_json_is_object(packs)) return 0;
    for (size_t i = 0; i < packs->u.obj.count; i++) {
        const NkJsonMember *member = &packs->u.obj.members[i];
        char key[PLAYER_DISC_ID_KEY_LEN];
        const char *path = nk_json_get_string(member->val);
        if (!member->key || !player_disc_id_key(member->key, key) || texpack_path_problem(path) ||
            !title_pack_store(settings, key, path)) {
            dropped++;
        }
    }
    return dropped;
}

static int font_note_hidden_index(const PlayerSettings *settings, const char *key) {
    for (int i = 0; settings && key && i < settings->font_note_hidden_count; i++) {
        if (strcmp(settings->font_note_hidden[i], key) == 0) return i;
    }
    return -1;
}

/* Adds the game `key` (already normalised) to the games whose page hides the font note. False
   only when MAX_LIBRARY_GAMES games are listed already. */
static bool font_note_hidden_store(PlayerSettings *settings, const char *key) {
    if (font_note_hidden_index(settings, key) >= 0) return true;
    if (settings->font_note_hidden_count >= MAX_LIBRARY_GAMES) return false;
    memcpy(settings->font_note_hidden[settings->font_note_hidden_count++], key,
           PLAYER_DISC_ID_KEY_LEN);
    return true;
}

static bool theme_unlock_store(PlayerSettings *settings, const char *unlock);

/* Reads "font_note_hidden": ["<disc ID>", ...]. A member that is not a disc ID is not kept; the
   return says how many, so the player is told. */
static int font_note_hidden_read(PlayerSettings *settings, const NkJsonNode *list) {
    int dropped = 0;
    if (!list || !nk_json_is_array(list)) return 0;
    for (size_t i = 0; i < nk_json_array_count(list); i++) {
        char key[PLAYER_DISC_ID_KEY_LEN];
        const char *disc = nk_json_get_string(nk_json_array_get(list, i));
        if (!disc || !player_disc_id_key(disc, key) || !font_note_hidden_store(settings, key)) {
            dropped++;
        }
    }
    return dropped;
}

static void play_settings_write(FILE *f, const PlayerSettings *settings) {
    fprintf(f, "  \"enhanced\": {\"default\": \"%s\"",
            settings->enhanced.library == PLAYER_PLAY_ENHANCED ? "enhanced" : "authentic");
    for (int p = 0; p < PLAYER_PART_COUNT; p++) {
        fprintf(f, ", \"%s\": \"%s\"", k_enhanced_parts[p].key,
                enhanced_part_word(p, settings->enhanced.part[p]));
    }
    fprintf(f, "},\n");
    fprintf(f, "  \"title_play\": {");
    for (int i = 0; i < settings->title_play_count; i++) {
        const PlayerTitlePlay *t = &settings->title_play[i];
        fprintf(f, "%s\"%s\": {\"mode\": \"%s\"", i ? ", " : "", t->key, play_mode_word(t->mode));
        for (int p = 0; p < PLAYER_PART_COUNT; p++) {
            if (t->part[p] >= 0) {
                fprintf(f, ", \"%s\": \"%s\"", k_enhanced_parts[p].key,
                        enhanced_part_word(p, t->part[p]));
            }
        }
        if (t->logic_60 >= 0) fprintf(f, ", \"logic_60\": \"off\"");
        fprintf(f, "}");
    }
    fprintf(f, "},\n");
    fprintf(f, "  \"texture_packs\": {");
    for (int i = 0; i < settings->title_pack_count; i++) {
        fprintf(f, "%s\"%s\": ", i ? ", " : "", settings->title_packs[i].key);
        settings_write_json_string(f, settings->title_packs[i].path);
    }
    fprintf(f, "},\n");
    fprintf(f, "  \"font_note_hidden\": [");
    for (int i = 0; i < settings->font_note_hidden_count; i++) {
        fprintf(f, "%s\"%s\"", i ? ", " : "", settings->font_note_hidden[i]);
    }
    fprintf(f, "],\n");
}

static const char *player_system_choice_key(PlayerSystemChoice choice) {
    switch (choice) {
        case PLAYER_SYSTEM_CHOICE_ON: return "on";
        case PLAYER_SYSTEM_CHOICE_OFF: return "off";
        default: return "auto";
    }
}

/* A saved "auto", "on" or "off"; false, leaving *out alone, for anything else. */
static bool player_system_choice_parse(const char *key, PlayerSystemChoice *out) {
    if (!key) return false;
    if (strcmp(key, "auto") == 0) {
        *out = PLAYER_SYSTEM_CHOICE_AUTO;
    } else if (strcmp(key, "on") == 0) {
        *out = PLAYER_SYSTEM_CHOICE_ON;
    } else if (strcmp(key, "off") == 0) {
        *out = PLAYER_SYSTEM_CHOICE_OFF;
    } else {
        return false;
    }
    return true;
}

/* The saved names of the library sorts, in PlayerLibrarySort order. */
static const char *const kLibrarySortKeys[PLAYER_LIBRARY_SORT_COUNT] = {"played", "name",
                                                                        "added"};

static bool present_scaling_valid(int scaling) {
    return scaling == NK_PRESENT_SCALING_SHARP || scaling == NK_PRESENT_SCALING_INTEGER ||
           scaling == NK_PRESENT_SCALING_BILINEAR;
}

/* settings.json is read at its own version and then carried forward one step at
 * a time: kSettingsMigrations[n - 1] takes what a version-n file meant to what
 * version n + 1 means, and runs on the values already read. Version 1 predates
 * v0.0.1; v0.0.1 wrote version 2. The file itself is rewritten only by the next
 * save, which keeps the original as settings.json.v<n>.bak first. */
typedef void (*PlayerSettingsMigration)(PlayerSettings *settings, const NkJsonNode *root);

/* The largest settings.json the reader accepts. */
#define PLAYER_SETTINGS_MAX_BYTES (1024 * 1024)

static void settings_migrate_v1_to_v2(PlayerSettings *settings, const NkJsonNode *root) {
    /* Version 1's fps_cap 30 and 60 capped host presentation and could hide a
       game's native cadence (60 was its default). Version 2 has no host cap, so
       both become the PSP scanout path; an explicit 0 (uncapped) is kept. */
    int64_t fps = 0;
    if (nk_json_get_int64(nk_json_obj_get(root, "fps_cap"), &fps) && (fps == 30 || fps == 60)) {
        settings->fps_cap = -1;
    }
}

static const PlayerSettingsMigration kSettingsMigrations[NK_PLAYER_SETTINGS_SCHEMA_VERSION - 1] = {
    settings_migrate_v1_to_v2,
};

/* The settings file load and save use: file_path, else the one already in use, else
   settings.json in the per-user config folder (built in `resolved`). NULL when that folder
   cannot be named. */
static const char *player_settings_target(const PlayerApp *app, const char *file_path,
                                          char *resolved, size_t resolved_size) {
    if (file_path && file_path[0]) return file_path;
    if (app->settings_path[0]) return app->settings_path;
    char config_dir[MAX_PATH_LEN];
    if (!nk_platform_get_path(NK_PATH_CONFIG, config_dir, sizeof(config_dir))) return NULL;
    size_t dlen = strlen(config_dir);
    if (dlen + 16 >= resolved_size) return NULL;
    memcpy(resolved, config_dir, dlen);
    resolved[dlen] = nk_platform_path_separator();
    memcpy(resolved + dlen + 1, "settings.json", 14);
    return resolved;
}

NkResult player_app_load_settings(PlayerApp *app, const char *file_path) {
    if (!app) return NK_ERROR_GENERIC;
    app->settings_newer_schema = false;
    app->settings_unreadable = false;
    int packs_dropped = 0;   /* "texture_packs" members not kept (texture_packs_read) */
    int font_notes_dropped = 0; /* "font_note_hidden" members not kept (font_note_hidden_read) */

    char resolved_path[MAX_PATH_LEN];
    const char *target = player_settings_target(app, file_path, resolved_path,
                                                sizeof(resolved_path));
    if (!target) {
        player_app_settings_init_default(&app->settings);
        return NK_ERROR_IO;
    }
    snprintf(app->settings_path, sizeof(app->settings_path), "%s", target);

    if (!nk_platform_file_exists(target)) {
        player_app_settings_init_default(&app->settings);
        app->settings_notice[0] = '\0';
        return NK_OK;
    }

    /* Settings, decrypted-module and font paths all come from the
     * per-user data directory, which is UTF-8 and may hold non-ASCII
     * characters; the narrow CRT would misread them on Windows. */
    /* A file that is there but cannot be opened or read in full is not a corrupt
       one: it is kept, and this session does not save over it (settings_unreadable). */
    FILE *f = nk_fopen_utf8(target, "rb");
    if (!f) {
        player_app_settings_init_default(&app->settings);
        app->settings_unreadable = true;
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Could not open the settings file; this session uses the defaults, and "
                 "changes here are not saved.");
        return NK_ERROR_IO;
    }

    long sz = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        player_app_settings_init_default(&app->settings);
        app->settings_unreadable = true;
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Could not read the settings file; this session uses the defaults, and "
                 "changes here are not saved.");
        return NK_ERROR_IO;
    }

    if (sz == 0 || sz > PLAYER_SETTINGS_MAX_BYTES) {
        fclose(f);
        player_app_settings_init_default(&app->settings);
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Settings file has invalid size; defaults restored.");
        return NK_ERROR_GENERIC;
    }

    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        player_app_settings_init_default(&app->settings);
        return NK_ERROR_OUT_OF_MEMORY;
    }

    size_t got = fread(buf, 1, (size_t)sz, f);
    bool read_failed = got != (size_t)sz || ferror(f);
    fclose(f);
    if (read_failed) {
        free(buf);
        player_app_settings_init_default(&app->settings);
        app->settings_unreadable = true;
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Could not read the settings file; this session uses the defaults, and "
                 "changes here are not saved.");
        return NK_ERROR_IO;
    }
    buf[got] = '\0';

    char err_buf[256] = {0};
    NkJsonNode *root = nk_json_parse(buf, got, err_buf, sizeof(err_buf));
    free(buf);

    if (!root || !nk_json_is_object(root)) {
        if (root) nk_json_free(root);
        player_app_settings_init_default(&app->settings);
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Settings file is corrupt; defaults restored.");
        return NK_ERROR_GENERIC;
    }

    NkJsonNode *sv_node = nk_json_obj_get(root, "schema_version");
    int64_t sv = 0;
    if (sv_node && nk_json_get_int64(sv_node, &sv) &&
        sv > NK_PLAYER_SETTINGS_SCHEMA_VERSION) {
        /* A newer player wrote this file. It is left exactly as it is: this
           session runs on the defaults, and player_app_save_settings refuses to
           replace the file (nk_user_data_schema.h). */
        nk_json_free(root);
        player_app_settings_init_default(&app->settings);
        app->settings_newer_schema = true;
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Settings are from a newer Nakagawa (format %d); they are kept as they are, "
                 "and changes here are not saved.", (int)(sv > 999 ? 999 : sv));
        return NK_ERROR_NEWER_SCHEMA;
    }
    if (!sv_node || !nk_json_get_int64(sv_node, &sv) || sv < 1) {
        nk_json_free(root);
        player_app_settings_init_default(&app->settings);
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Unsupported settings schema version; defaults restored.");
        return NK_ERROR_GENERIC;
    }

    player_app_settings_init_default(&app->settings);

    NkJsonNode *scale_node = nk_json_obj_get(root, "resolution_scale");
    int64_t scale_val = 0;
    if (scale_node && nk_json_get_int64(scale_node, &scale_val) && resolution_scale_valid((int)scale_val)) {
        app->settings.resolution_scale = (int)scale_val;
    }

    NkJsonNode *scaling_node = nk_json_obj_get(root, "present_scaling");
    const char *scaling_name = scaling_node ? nk_json_get_string(scaling_node) : NULL;
    for (int i = 0; scaling_name && i < 3; i++) {
        if (strcmp(scaling_name, kPresentScalingNames[i]) == 0) app->settings.present_scaling = i;
    }

    NkJsonNode *preset_node = nk_json_obj_get(root, "graphics_preset");
    const char *preset_name = preset_node ? nk_json_get_string(preset_node) : NULL;
    /* A file without the key, or with a word this build does not know, is Custom. */
    app->settings.graphics_preset = PLAYER_PRESET_CUSTOM;
    for (int i = PLAYER_PRESET_LOW; preset_name && i < PLAYER_PRESET_COUNT; i++) {
        if (strcmp(preset_name, player_graphics_preset_row(i)->word) == 0) {
            app->settings.graphics_preset = i;
        }
    }

    NkJsonNode *fps_node = nk_json_obj_get(root, "fps_cap");
    int64_t fps_val = 0;
    if (fps_node && nk_json_get_int64(fps_node, &fps_val) && (fps_val == -1 || fps_val == 0)) {
        app->settings.fps_cap = (int)fps_val;
    }

    NkJsonNode *vsync_node = nk_json_obj_get(root, "vsync");
    bool vsync_val = false;
    if (vsync_node && nk_json_get_bool(vsync_node, &vsync_val)) {
        app->settings.vsync = vsync_val;
    }

    NkJsonNode *fs_node = nk_json_obj_get(root, "fullscreen");
    bool fs_val = false;
    if (fs_node && nk_json_get_bool(fs_node, &fs_val)) {
        app->settings.fullscreen = fs_val;
    }

    NkJsonNode *launcher_fs_node = nk_json_obj_get(root, "launcher_fullscreen");
    bool launcher_fs_val = false;
    if (launcher_fs_node && nk_json_get_bool(launcher_fs_node, &launcher_fs_val)) {
        app->settings.launcher_fullscreen = launcher_fs_val;
    }

    NkJsonNode *launcher_max_node = nk_json_obj_get(root, "launcher_window_maximized");
    bool launcher_max_val = false;
    if (launcher_max_node && nk_json_get_bool(launcher_max_node, &launcher_max_val)) {
        app->settings.launcher_window_maximized = launcher_max_val;
    }

    NkJsonNode *window_x_node = nk_json_obj_get(root, "launcher_window_x");
    NkJsonNode *window_y_node = nk_json_obj_get(root, "launcher_window_y");
    NkJsonNode *window_w_node = nk_json_obj_get(root, "launcher_window_width");
    NkJsonNode *window_h_node = nk_json_obj_get(root, "launcher_window_height");
    NkJsonNode *window_position_valid_node =
        nk_json_obj_get(root, "launcher_window_position_valid");
    bool window_position_valid = false;
    int64_t window_x = 0;
    int64_t window_y = 0;
    int64_t window_w = 0;
    int64_t window_h = 0;
    if (window_position_valid_node &&
        nk_json_get_bool(window_position_valid_node, &window_position_valid) &&
        window_position_valid && window_x_node && window_y_node &&
        nk_json_get_int64(window_x_node, &window_x) &&
        nk_json_get_int64(window_y_node, &window_y) &&
        window_x >= -131072 && window_x <= 131072 &&
        window_y >= -131072 && window_y <= 131072) {
        app->settings.launcher_window_x = (int)window_x;
        app->settings.launcher_window_y = (int)window_y;
        app->settings.launcher_window_position_valid = true;
    }
    if (window_w_node && nk_json_get_int64(window_w_node, &window_w) &&
        window_w >= 320 && window_w <= 16384) {
        app->settings.launcher_window_width = (int)window_w;
    }
    if (window_h_node && nk_json_get_int64(window_h_node, &window_h) &&
        window_h >= 240 && window_h <= 16384) {
        app->settings.launcher_window_height = (int)window_h;
    }

    /* network_mode is not read: "offline" is the only mode this build accepts, so
       any stored value, known or not, stays at the offline default. The online
       and developer switches are the user's choices, read as booleans; a value
       of another type keeps the default (off, or on for the online parts). */
    {
        static const char *const keys[4] = {"online_mode", "online_news", "online_reports",
                                            "developer_mode"};
        bool *fields[4] = {&app->settings.online_mode, &app->settings.online_news,
                           &app->settings.online_reports, &app->settings.developer_mode};
        for (int k = 0; k < 4; ++k) {
            NkJsonNode *node = nk_json_obj_get(root, keys[k]);
            bool value = false;
            if (node && nk_json_get_bool(node, &value)) *fields[k] = value;
        }
    }

    /* The play modes (#2055): "enhanced" and "title_play". Without "enhanced" the library
       keeps the fresh defaults, the development builds' "ace", "ace_titles" and
       "enhancement_60hz_discs" are mapped, and "title_play" is read after them, so its choice
       for a title wins. A present but malformed "enhanced" keeps the fresh defaults and still
       honours "title_play", but suppresses the legacy mapping: contract 10.9 migrates only a
       file with no "enhanced" member (#3666). Nothing but a title's Ace turns its 60 FPS game
       logic on: the global "experimental_60hz" switch of earlier builds is not read. */
    {
        NkJsonNode *enhanced = nk_json_obj_get(root, "enhanced");
        if (enhanced) {
            if (nk_json_is_object(enhanced)) {
                play_settings_read(&app->settings, enhanced, nk_json_obj_get(root, "title_play"));
            } else {
                play_settings_read_titles(&app->settings, nk_json_obj_get(root, "title_play"));
            }
        } else {
            play_settings_read_legacy(&app->settings, root);
            play_settings_read_titles(&app->settings, nk_json_obj_get(root, "title_play"));
        }
        packs_dropped = texture_packs_read(&app->settings, nk_json_obj_get(root, "texture_packs"));
        font_notes_dropped = font_note_hidden_read(&app->settings,
                                                   nk_json_obj_get(root, "font_note_hidden"));
    }

    /* Reduce motion was a plain switch, saved as "reduce_motion", until it could
       follow the system. A file without "reduce_motion_choice" comes from such a
       player: its true was the user's choice, and its false was the default, so
       it follows the system now. The switch is still written for those players. */
    if (!player_system_choice_parse(
            nk_json_get_string(nk_json_obj_get(root, "reduce_motion_choice")),
            &app->settings.reduce_motion_choice)) {
        bool rm_val = false;
        if (nk_json_get_bool(nk_json_obj_get(root, "reduce_motion"), &rm_val) && rm_val) {
            app->settings.reduce_motion_choice = PLAYER_SYSTEM_CHOICE_ON;
        }
    }
    (void)player_system_choice_parse(
        nk_json_get_string(nk_json_obj_get(root, "high_contrast_focus")),
        &app->settings.high_contrast_choice);
    {
        int64_t size_val = 0;
        if (nk_json_get_int64(nk_json_obj_get(root, "interface_size"), &size_val) &&
            interface_size_valid(size_val)) {
            app->settings.interface_size_pct = (int)size_val;
        }
        /* A file from before the text size, or with a size this build does not
           know, keeps Standard. Like interface_size, the key is an addition to
           schema version 2: an older player reads the file and ignores it. */
        if (nk_json_get_int64(nk_json_obj_get(root, "text_size"), &size_val) &&
            text_size_valid(size_val)) {
            app->settings.text_size_pct = (int)size_val;
        }
    }

    NkJsonNode *share_node = nk_json_obj_get(root, "share_system_libraries");
    bool share_val = true;
    if (share_node && nk_json_get_bool(share_node, &share_val)) {
        app->settings.share_system_libraries = share_val;
    }

    /* A speed this build does not know keeps the default, Balanced. */
    (void)package_build_speed_from_key(
        nk_json_get_string(nk_json_obj_get(root, "build_speed")), &app->settings.build_speed);

    /* Off unless the file says true: a missing or non-boolean value keeps the
       check at start off. */
    NkJsonNode *update_node = nk_json_obj_get(root, "check_updates_at_start");
    bool update_val = false;
    if (update_node && nk_json_get_bool(update_node, &update_val)) {
        app->settings.check_updates_at_start = update_val;
    }

    /* Discord status: off unless the file says true. A build without a Discord application
       ID keeps the stored choice but never acts on it (player_app_discord_tick). */
    NkJsonNode *discord_node = nk_json_obj_get(root, "discord_presence");
    bool discord_val = false;
    if (discord_node && nk_json_get_bool(discord_node, &discord_val)) {
        app->settings.discord_presence = discord_val;
    }

    /* Ad hoc online play (#1139): off unless explicitly true with a valid server. Missing or
       malformed fields fail closed without inheriting network_mode. */
    {
        NkJsonNode *adhoc_node = nk_json_obj_get(root, "online_play");
        bool adhoc_val = false;
        if (adhoc_node && nk_json_get_bool(adhoc_node, &adhoc_val)) {
            app->settings.online_play = adhoc_val;
        }
        NkJsonNode *srv_node = nk_json_obj_get(root, "online_play_server");
        if (srv_node != NULL) {
            const char *srv = nk_json_get_string(srv_node);
            if (srv && strlen(srv) < sizeof(app->settings.online_play_server) &&
                nk_adhoc_relay_parse_server(srv, NULL, 0u, NULL, NULL)) {
                snprintf(app->settings.online_play_server,
                         sizeof(app->settings.online_play_server), "%s", srv);
            } else {
                app->settings.online_play = false;
                snprintf(app->settings.online_play_server,
                         sizeof(app->settings.online_play_server), "%s", NK_ADHOC_DEFAULT_SERVER);
            }
        }
        /* The consent card's server: Online play stays on only for the server the player
           chose TURN ON for (a file from before the card has none, so it reads off). */
        NkJsonNode *consent_node = nk_json_obj_get(root, "online_play_consent");
        const char *consent = consent_node ? nk_json_get_string(consent_node) : NULL;
        if (consent && consent[0] && strlen(consent) < sizeof(app->settings.online_play_consent) &&
            nk_adhoc_relay_parse_server(consent, NULL, 0u, NULL, NULL)) {
            snprintf(app->settings.online_play_consent,
                     sizeof(app->settings.online_play_consent), "%s", consent);
        } else {
            app->settings.online_play_consent[0] = '\0';
        }
        if (app->settings.online_play && !player_app_online_play_consented(&app->settings)) {
            app->settings.online_play = false;
            app->settings.online_play_consent[0] = '\0';
            player_dev_log_add(app, "settings",
                               "online play read as off: the consent card was not answered for %s",
                               app->settings.online_play_server);
        }
        NkJsonNode *offset_node = nk_json_obj_get(root, "online_play_port_offset");
        int64_t offset_val = 0;
        if (offset_node && nk_json_get_int64(offset_node, &offset_val) && offset_val >= 0 &&
            offset_val <= 65535) {
            app->settings.online_play_port_offset = (uint32_t)offset_val;
        } else if (offset_node) {
            app->settings.online_play_port_offset = NK_RELAY_PORT_OFFSET;
            player_dev_log_add(app, "settings",
                               "online play port offset is not 0 to 65535; using %u",
                               (unsigned)NK_RELAY_PORT_OFFSET);
        }
    }

    /* RetroAchievements is independent of the reserved network_mode switch and is off unless
       the file explicitly stores true. */
    NkJsonNode *achievements_node = nk_json_obj_get(root, "achievements_enabled");
    bool achievements_val = false;
    if (achievements_node && nk_json_get_bool(achievements_node, &achievements_val)) {
        app->settings.achievements_enabled = achievements_val;
    }

    /* Opt-in cover art (#2632): off unless the file says true. */
    NkJsonNode *cover_art_node = nk_json_obj_get(root, "download_cover_art");
    bool cover_art_val = false;
    if (cover_art_node && nk_json_get_bool(cover_art_node, &cover_art_val)) {
        app->settings.download_cover_art = cover_art_val;
    }

    /* Cheats (#2639): off unless the file says true. */
    NkJsonNode *cheats_node = nk_json_obj_get(root, "cheats");
    bool cheats_val = false;
    if (cheats_node && nk_json_get_bool(cheats_node, &cheats_val)) {
        app->settings.cheats = cheats_val;
    }

    /* A folder that no longer fits is dropped, not cut short. */
    const char *picker_folder = nk_json_get_string(nk_json_obj_get(root, "picker_folder"));
    if (picker_folder && strlen(picker_folder) < sizeof(app->settings.picker_folder)) {
        snprintf(app->settings.picker_folder, sizeof(app->settings.picker_folder), "%s",
                 picker_folder);
    }

    {
        /* A sort this build does not know keeps the default. */
        const char *sort = nk_json_get_string(nk_json_obj_get(root, "library_sort"));
        for (int i = 0; sort && i < PLAYER_LIBRARY_SORT_COUNT; ++i) {
            if (strcmp(sort, kLibrarySortKeys[i]) == 0) {
                app->settings.library_sort = (PlayerLibrarySort)i;
            }
        }
    }

    /* Optional: a file without it (every one before v0.0.2) has never shown the
       rebuild prompt. A value that does not fit is dropped, like the folder. */
    const char *prompt_version =
        nk_json_get_string(nk_json_obj_get(root, "rebuild_prompt_version"));
    if (prompt_version &&
        strlen(prompt_version) < sizeof(app->settings.rebuild_prompt_version)) {
        snprintf(app->settings.rebuild_prompt_version,
                 sizeof(app->settings.rebuild_prompt_version), "%s", prompt_version);
    }

    /* Optional (#2197): a file without them keeps the neutral nickname and has
       not answered the first-launch prompt. A nickname that breaks the rule is
       dropped, not cut short. */
    const char *nickname = nk_json_get_string(nk_json_obj_get(root, "nickname"));
    if (nk_nickname_valid(nickname)) {
        snprintf(app->settings.nickname, sizeof(app->settings.nickname), "%s", nickname);
    }
    NkJsonNode *asked_node = nk_json_obj_get(root, "nickname_asked");
    bool asked_val = false;
    if (asked_node && nk_json_get_bool(asked_node, &asked_val)) {
        app->settings.nickname_asked = asked_val;
    }

    NkJsonNode *sounds_node = nk_json_obj_get(root, "ui_sounds");
    bool sounds_val = false;
    if (sounds_node && nk_json_get_bool(sounds_node, &sounds_val)) {
        app->settings.ui_sounds = sounds_val;
    }

    NkJsonNode *music_node = nk_json_obj_get(root, "launcher_music");
    bool music_val = false;
    if (music_node && nk_json_get_bool(music_node, &music_val)) {
        app->settings.launcher_music = music_val;
    }
    NkJsonNode *music_vol_node = nk_json_obj_get(root, "launcher_music_volume");
    int64_t music_vol_val = 0;
    if (music_vol_node && nk_json_get_int64(music_vol_node, &music_vol_val)) {
        if (music_vol_val < 0) music_vol_val = 0;
        if (music_vol_val > 100) music_vol_val = 100;
        app->settings.launcher_music_volume = (int)music_vol_val;
    }
    int64_t backup_keep;
    if (nk_json_get_int64(nk_json_obj_get(root, "save_backup_keep"), &backup_keep) &&
        backup_keep >= 0) {
        if (backup_keep > PLAYER_SAVE_BACKUP_KEEP_MAX) backup_keep = PLAYER_SAVE_BACKUP_KEEP_MAX;
        app->settings.save_backup_keep = (int)backup_keep;
    }
    NkJsonNode *game_music_node = nk_json_obj_get(root, "launcher_game_music");
    bool game_music_val = true;
    if (game_music_node && nk_json_get_bool(game_music_node, &game_music_val)) {
        app->settings.launcher_game_music = game_music_val;
    }
    /* The launcher theme: an id that is not one is left out, as if never written. */
    const char *theme_id = nk_json_get_string(nk_json_obj_get(root, "launcher_theme"));
    if (theme_id && player_theme_id_valid(theme_id)) {
        snprintf(app->settings.launcher_theme, sizeof(app->settings.launcher_theme), "%s",
                 theme_id);
    }
    const NkJsonNode *unlock_list = nk_json_obj_get(root, "theme_unlocks");
    if (unlock_list && nk_json_is_array(unlock_list)) {
        for (size_t i = 0; i < nk_json_array_count(unlock_list); i++) {
            const char *unlock = nk_json_get_string(nk_json_array_get(unlock_list, i));
            if (unlock) (void)theme_unlock_store(&app->settings, unlock);
        }
    }

    NkJsonNode *vol_node = nk_json_obj_get(root, "master_volume");
    int64_t vol_val = 0;
    if (vol_node && nk_json_get_int64(vol_node, &vol_val)) {
        if (vol_val < 0) vol_val = 0;
        if (vol_val > 100) vol_val = 100;
        app->settings.master_volume = (int)vol_val;
    }

    for (int64_t version = sv; version < NK_PLAYER_SETTINGS_SCHEMA_VERSION; ++version) {
        kSettingsMigrations[version - 1](&app->settings, root);
    }

    nk_json_free(root);
    app->settings_notice[0] = '\0';
    if (packs_dropped > 0) {
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "%d texture pack choice%s in settings.json could not be kept. Choose %s again.",
                 packs_dropped, packs_dropped == 1 ? "" : "s", packs_dropped == 1 ? "it" : "them");
        player_dev_log_add(app, "settings", "texture_packs: %d entr%s not kept (not a disc ID, "
                           "or a folder that is not a full UTF-8 path under 512 bytes)",
                           packs_dropped, packs_dropped == 1 ? "y" : "ies");
    }
    if (font_notes_dropped > 0) {
        /* Nothing is lost but a hidden note, which shows again on that game's page. */
        player_dev_log_add(app, "settings", "font_note_hidden: %d entr%s not kept (not a disc ID)",
                           font_notes_dropped, font_notes_dropped == 1 ? "y" : "ies");
    }
    return NK_OK;
}

/* Writes `"key": "value",` with the value escaped for JSON, as the library
 * file does: a Windows folder is full of backslashes. */
static void player_settings_write_string(FILE *f, const char *key, const char *value) {
    fprintf(f, "  \"%s\": ", key);
    settings_write_json_string(f, value);
    fputs(",\n", f);
}

bool player_app_picker_start_folder(const PlayerApp *app, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (app && app->settings.picker_folder[0] &&
        nk_platform_dir_exists(app->settings.picker_folder) &&
        strlen(app->settings.picker_folder) < out_size) {
        snprintf(out, out_size, "%s", app->settings.picker_folder);
        return true;
    }
    return nk_platform_get_desktop_dir(out, out_size);
}

bool player_path_parent_folder(const char *path, char *out, size_t out_size) {
    if (!out || out_size < 4) return false;
    out[0] = '\0';
    if (!path || !path[0]) return false;
    size_t length = strlen(path);
    while (length > 0 && path[length - 1] != '/' && path[length - 1] != '\\') --length;
    if (length == 0) return false;
    /* Keep the root's separator: "/" stays "/", and "C:\" stays "C:\" because
       "C:" alone is the drive's current folder, not its root. */
    size_t keep = length - 1u;
    if (keep == 0 || (keep == 2 && path[1] == ':')) keep = length;
    if (keep >= out_size) return false;
    memcpy(out, path, keep);
    out[keep] = '\0';
    return true;
}

bool player_file_url(const char *path, char *out, size_t out_size) {
    static const char prefix[] = "file://";
    size_t used = sizeof(prefix) - 1u;
    if (path == NULL || path[0] != '/' || out == NULL ||
        out_size <= used) {
        return false;
    }
    memcpy(out, prefix, used);
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
        unsigned char c = *p;
        bool safe = isalnum(c) || c == '/' || c == '-' || c == '_' ||
                    c == '.' || c == '~' || c == ':';
        if (safe) {
            if (used + 1u >= out_size) return false;
            out[used++] = (char)c;
        } else {
            if (used + 3u >= out_size) return false;
            static const char hex[] = "0123456789ABCDEF";
            out[used++] = '%';
            out[used++] = hex[c >> 4];
            out[used++] = hex[c & 15u];
        }
    }
    out[used] = '\0';
    return true;
}

void player_app_remember_picker_folder(PlayerApp *app, const char *picked, bool is_folder) {
    if (!app || !picked || !picked[0]) return;
    char folder[sizeof(app->settings.picker_folder)];
    if (is_folder) {
        if (strlen(picked) >= sizeof(folder)) return;
        snprintf(folder, sizeof(folder), "%s", picked);
    } else if (!player_path_parent_folder(picked, folder, sizeof(folder))) {
        return;
    }
    if (strcmp(folder, app->settings.picker_folder) == 0) return;
    snprintf(app->settings.picker_folder, sizeof(app->settings.picker_folder), "%s", folder);
    (void)player_app_save_settings(app, NULL);
}

NkResult player_app_save_settings(const PlayerApp *app, const char *file_path) {
    if (!app) return NK_ERROR_GENERIC;

    char resolved_path[MAX_PATH_LEN];
    const char *target = player_settings_target(app, file_path, resolved_path,
                                                sizeof(resolved_path));
    if (!target) return NK_ERROR_IO;

    /* The settings file this session could not read is never replaced by the
       defaults it fell back to (settings_unreadable). */
    if (app->settings_unreadable && strcmp(target, app->settings_path) == 0) {
        return NK_ERROR_IO;
    }

    /* Settings a newer player wrote are never replaced, and an older file is kept
       as settings.json.v<n>.bak before this one replaces it. */
    NkResult guard = nk_user_data_prepare_replace(target, NK_PLAYER_SETTINGS_SCHEMA_VERSION,
                                                  PLAYER_SETTINGS_MAX_BYTES, NULL);
    if (guard != NK_OK) return guard;

    char tmp_path[MAX_PATH_LEN + 16];
    size_t tlen = strlen(target);
    if (tlen + 8 >= sizeof(tmp_path)) return NK_ERROR_IO;
    memcpy(tmp_path, target, tlen);
    memcpy(tmp_path + tlen, ".tmp", 5);

    char parent[MAX_PATH_LEN];
    snprintf(parent, sizeof(parent), "%s", target);
    char *slash = strrchr(parent, '/');
    char *bslash = strrchr(parent, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (slash && slash != parent) {
        *slash = '\0';
        if (!nk_platform_dir_exists(parent)) nk_platform_mkdir_p(parent);
    }

    FILE *f = nk_fopen_utf8(tmp_path, "wb");
    if (!f) return NK_ERROR_IO;

    fprintf(f, "{\n");
    fprintf(f, "  \"schema_version\": %d,\n", NK_PLAYER_SETTINGS_SCHEMA_VERSION);
    fprintf(f, "  \"resolution_scale\": %d,\n", app->settings.resolution_scale);
    fprintf(f, "  \"present_scaling\": \"%s\",\n",
            kPresentScalingNames[present_scaling_valid(app->settings.present_scaling)
                                 ? app->settings.present_scaling : NK_PRESENT_SCALING_SHARP]);
    {
        const PlayerGraphicsPresetRow *preset =
            player_graphics_preset_row(player_app_graphics_preset(app));
        fprintf(f, "  \"graphics_preset\": \"%s\",\n", preset ? preset->word : "custom");
    }
    fprintf(f, "  \"fps_cap\": %d,\n", app->settings.fps_cap);
    fprintf(f, "  \"vsync\": %s,\n", app->settings.vsync ? "true" : "false");
    fprintf(f, "  \"fullscreen\": %s,\n", app->settings.fullscreen ? "true" : "false");
    fprintf(f, "  \"launcher_fullscreen\": %s,\n",
            app->settings.launcher_fullscreen ? "true" : "false");
    fprintf(f, "  \"launcher_window_maximized\": %s,\n",
            app->settings.launcher_window_maximized ? "true" : "false");
    fprintf(f, "  \"launcher_window_position_valid\": %s,\n",
            app->settings.launcher_window_position_valid ? "true" : "false");
    fprintf(f, "  \"launcher_window_x\": %d,\n", app->settings.launcher_window_x);
    fprintf(f, "  \"launcher_window_y\": %d,\n", app->settings.launcher_window_y);
    fprintf(f, "  \"launcher_window_width\": %d,\n", app->settings.launcher_window_width);
    fprintf(f, "  \"launcher_window_height\": %d,\n", app->settings.launcher_window_height);
    fprintf(f, "  \"network_mode\": \"offline\",\n");
    fprintf(f, "  \"online_mode\": %s,\n", app->settings.online_mode ? "true" : "false");
    fprintf(f, "  \"online_news\": %s,\n", app->settings.online_news ? "true" : "false");
    fprintf(f, "  \"online_reports\": %s,\n", app->settings.online_reports ? "true" : "false");
    fprintf(f, "  \"developer_mode\": %s,\n", app->settings.developer_mode ? "true" : "false");
    fprintf(f, "  \"online_play\": %s,\n", app->settings.online_play ? "true" : "false");
    player_settings_write_string(f, "online_play_server", app->settings.online_play_server);
    player_settings_write_string(f, "online_play_consent", app->settings.online_play_consent);
    fprintf(f, "  \"online_play_port_offset\": %u,\n",
            (unsigned)app->settings.online_play_port_offset);
    play_settings_write(f, &app->settings);
    fprintf(f, "  \"reduce_motion\": %s,\n",
            app->settings.reduce_motion_choice == PLAYER_SYSTEM_CHOICE_ON ? "true" : "false");
    fprintf(f, "  \"reduce_motion_choice\": \"%s\",\n",
            player_system_choice_key(app->settings.reduce_motion_choice));
    fprintf(f, "  \"high_contrast_focus\": \"%s\",\n",
            player_system_choice_key(app->settings.high_contrast_choice));
    fprintf(f, "  \"interface_size\": %d,\n",
            interface_size_valid(app->settings.interface_size_pct)
                ? app->settings.interface_size_pct : 0);
    fprintf(f, "  \"text_size\": %d,\n",
            text_size_valid(app->settings.text_size_pct) ? app->settings.text_size_pct : 100);
    fprintf(f, "  \"ui_sounds\": %s,\n", app->settings.ui_sounds ? "true" : "false");
    fprintf(f, "  \"launcher_music\": %s,\n", app->settings.launcher_music ? "true" : "false");
    fprintf(f, "  \"launcher_music_volume\": %d,\n", app->settings.launcher_music_volume);
    fprintf(f, "  \"save_backup_keep\": %d,\n", app->settings.save_backup_keep);
    fprintf(f, "  \"launcher_game_music\": %s,\n",
            app->settings.launcher_game_music ? "true" : "false");
    fprintf(f, "  \"launcher_theme\": \"%s\",\n",
            player_theme_id_valid(app->settings.launcher_theme) ? app->settings.launcher_theme
                                                                : "");
    fprintf(f, "  \"theme_unlocks\": [");
    for (int i = 0; i < app->settings.theme_unlock_count; i++) {
        fprintf(f, "%s\"%s\"", i ? ", " : "", app->settings.theme_unlocks[i]);
    }
    fprintf(f, "],\n");
    fprintf(f, "  \"library_sort\": \"%s\",\n",
            kLibrarySortKeys[(int)app->settings.library_sort >= 0 &&
                                     app->settings.library_sort < PLAYER_LIBRARY_SORT_COUNT
                                 ? app->settings.library_sort : PLAYER_LIBRARY_SORT_PLAYED]);
    fprintf(f, "  \"share_system_libraries\": %s,\n",
            app->settings.share_system_libraries ? "true" : "false");
    fprintf(f, "  \"build_speed\": \"%s\",\n",
            package_build_speed_key(app->settings.build_speed));
    fprintf(f, "  \"check_updates_at_start\": %s,\n",
            app->settings.check_updates_at_start ? "true" : "false");
    fprintf(f, "  \"discord_presence\": %s,\n",
            app->settings.discord_presence ? "true" : "false");
    fprintf(f, "  \"achievements_enabled\": %s,\n",
            app->settings.achievements_enabled ? "true" : "false");
    fprintf(f, "  \"download_cover_art\": %s,\n",
            app->settings.download_cover_art ? "true" : "false");
    fprintf(f, "  \"cheats\": %s,\n", app->settings.cheats ? "true" : "false");
    player_settings_write_string(f, "picker_folder", app->settings.picker_folder);
    player_settings_write_string(f, "rebuild_prompt_version",
                                 app->settings.rebuild_prompt_version);
    player_settings_write_string(f, "nickname", app->settings.nickname);
    fprintf(f, "  \"nickname_asked\": %s,\n", app->settings.nickname_asked ? "true" : "false");
    fprintf(f, "  \"master_volume\": %d\n", app->settings.master_volume);
    fprintf(f, "}\n");

    /* The durable replace is nk_platform's: the bytes put on the disk, then the file moved
       over settings.json (nk_platform_sync_file, nk_rename_utf8). A write, sync or close
       that failed leaves settings.json as it was: a short or unsynced temporary file is
       never renamed over it (audit 2026-11-17). */
    bool written = !ferror(f) && fflush(f) == 0;
    if (written) written = nk_platform_sync_file(f);
    if (fclose(f) != 0) written = false;
    if (!written) {
        nk_remove_utf8(tmp_path);
        return NK_ERROR_IO;
    }

    if (nk_rename_utf8(tmp_path, target) != 0) {
        nk_remove_utf8(tmp_path);
        return NK_ERROR_IO;
    }

    return NK_OK;
}

static void maybe_persist_settings(PlayerApp *app) {
    if (app && app->settings_path[0]) {
        player_app_save_settings(app, app->settings_path);
    }
}

static void graphics_preset_row_edited(PlayerApp *app);

void player_app_set_resolution_scale(PlayerApp *app, int scale) {
    if (!app || !resolution_scale_valid(scale)) return;
    app->settings.resolution_scale = scale;
    graphics_preset_row_edited(app);
    maybe_persist_settings(app);
}

void player_app_cycle_resolution_scale(PlayerApp *app, int direction) {
    if (!app) return;
    /* UI offers 1/2/4: the GPU rasterizer caps at 4x (ge_gpu MAX_SCALE), so
     * scale 8 is not selectable. Scale 3 stays accepted for forward compatibility
     * (resolution_label knows it) but is skipped by the stepper. */
    static const int kOrder[] = { 1, 2, 4 };
    int current = app->settings.resolution_scale;
    int at = 0;
    for (int i = 0; i < 3; i++) {
        if (kOrder[i] == current) {
            at = i;
            break;
        }
        if (kOrder[i] < current) at = i;
    }
    if (direction < 0) {
        at = (at + 2) % 3;
    } else {
        at = (at + 1) % 3;
    }
    app->settings.resolution_scale = kOrder[at];
    graphics_preset_row_edited(app);
    maybe_persist_settings(app);
}

void player_app_set_present_scaling(PlayerApp *app, int scaling) {
    if (!app || !present_scaling_valid(scaling)) return;
    app->settings.present_scaling = scaling;
    graphics_preset_row_edited(app);
    maybe_persist_settings(app);
}

void player_app_cycle_present_scaling(PlayerApp *app, int direction) {
    if (!app) return;
    int current = present_scaling_valid(app->settings.present_scaling)
        ? app->settings.present_scaling : NK_PRESENT_SCALING_SHARP;
    app->settings.present_scaling = (current + (direction < 0 ? 2 : 1)) % 3;
    graphics_preset_row_edited(app);
    maybe_persist_settings(app);
}

/* The graphics presets (#2150), one row each. The values are the project's choice, and
   only FSR 1's cost is measured (an RTX 3080, docs/SETUP.md). Low draws at the PSP's own
   480x272, Medium and Handheld at 2x, High and Ultra at 4x (the GPU renderer's largest
   scale). Handheld keeps a battery-friendly 2x and starts games fullscreen.

   A row also sets the Enhanced parts that suit it, and only presentation parts, which never
   reach the guest (docs/ENHANCEMENT_CONTRACT.md 2.2): Crisp system text is on in every
   preset (it draws only while the on-screen keyboard is up), and Sharper enlarging (the
   FSR 1 upscaler, #2122) is on in Medium, Ultra and Handheld. FSR 1 runs only where the
   window enlarges the frame on both axes, and AMD's quality modes for it span 1.3x (Ultra
   Quality) to 2x (Performance) per axis: Medium's and Handheld's 2x frame on a 1080p or
   handheld screen, and Ultra's 4x frame on a screen above 1080p, each for well under a
   millisecond (fsr1-selftest's cost cell). Low turns it off:
   its 1x frame is enlarged about 4x or more on any screen of 1080p or more, past that range, on
   the weakest GPUs (Medium's and Handheld's frame passes it too on 1440p and 4K); High
   turns it off as Ultra without it, the plain 4x picture. Full 32-bit colour (the host twin,
   section 10.11, #2280) is on in Ultra and left to the library in every other preset. No row
   sets frame pacing, Smooth motion, Widescreen, texture filtering, sound, the readout, the
   badge, Finer patches (which changes GE timing, section 11.3.7), Short loads (which changes
   guest timing, section 11.3.10), a texture pack (the title's own, 11.3.4), Soft shadows
   (the title's own declared shadows, 11.3.13), Texture scaling or the Smart 2D filter (both
   reach the guest and stay off by default, 11.3.3) or 32-bit depth (it reaches the guest and
   stays off by default, 11.3.12): those stay the library's and each game's own
   (sound covers Clean pitched sound and Unclipped sound, 10.22).
   docs/PLAYER_UI_DESIGN.md lists the same values, and test_graphics_presets checks that every
   other part is -1, so a new part needs a choice. */
#define PRESET_PART_LIST(X, text, upscale, twin)                                          \
    X(FILTERING, -1) X(TEXT, (text)) X(READOUT, -1) X(NOTICE, -1) X(WIDE, -1) X(SMOOTH, -1) \
    X(SAS, -1) X(TESS, -1) X(CULL, -1) X(UPSCALE, (upscale)) X(STICK, -1) X(LOAD, -1)    \
    X(TWIN, (twin)) X(SSAA, -1) X(MIPS, -1) X(TEXPACK, -1)                                \
    X(PAD, -1) X(SHADOW, -1) X(PEAK, -1) X(TEXSCALE, -1) X(SMART2D, -1) X(DEPTH, -1)
#define PRESET_PART_SET(part, value) [PLAYER_PART_##part] = value,
#define PRESET_PART_ONE(part, value) + 1
#define PRESET_PARTS(text, upscale, twin) {PRESET_PART_LIST(PRESET_PART_SET, text, upscale, twin)}
static const PlayerGraphicsPresetRow k_graphics_presets[PLAYER_PRESET_COUNT] = {
    [PLAYER_PRESET_LOW] = {"low", "Low", "Low", 1, NK_PRESENT_SCALING_SHARP, true, -1,
                           PRESET_PARTS(1, 0, -1)},
    [PLAYER_PRESET_MEDIUM] = {"medium", "Medium", "Medium", 2, NK_PRESENT_SCALING_SHARP, true,
                              -1, PRESET_PARTS(1, 1, -1)},
    [PLAYER_PRESET_HIGH] = {"high", "High", "High", 4, NK_PRESENT_SCALING_SHARP, true, -1,
                            PRESET_PARTS(1, 0, -1)},
    [PLAYER_PRESET_ULTRA] = {"ultra", "Ultra", "Ultra", 4, NK_PRESENT_SCALING_SHARP, true, -1,
                             PRESET_PARTS(1, 1, 1)},
    [PLAYER_PRESET_HANDHELD] = {"handheld", "Handheld", "Handheld", 2,
                                NK_PRESENT_SCALING_SHARP, true, 1, PRESET_PARTS(1, 1, -1)},
};
#undef PRESET_PARTS
/* A new PLAYER_PART_* fails to compile here ("size of array is negative") until
   PRESET_PART_LIST gives it a value under each preset (-1 leaves it the library's): the list's
   length is checked against the enum. A part the list leaves out would read 0 (off), which
   test_graphics_presets also catches by requiring -1 for every part it does not set. */
typedef char k_graphics_presets_name_every_part[
    (0 PRESET_PART_LIST(PRESET_PART_ONE, 0, 0, 0)) == PLAYER_PART_COUNT ? 1 : -1];
#undef PRESET_PART_ONE
#undef PRESET_PART_SET
#undef PRESET_PART_LIST

const PlayerGraphicsPresetRow *player_graphics_preset_row(int preset) {
    if (preset <= PLAYER_PRESET_CUSTOM || preset >= PLAYER_PRESET_COUNT) return NULL;
    return &k_graphics_presets[preset];
}

int player_app_graphics_preset(const PlayerApp *app) {
    if (!app || !player_graphics_preset_row(app->settings.graphics_preset)) {
        return PLAYER_PRESET_CUSTOM;
    }
    return app->settings.graphics_preset;
}

const char *player_app_graphics_preset_label(const PlayerApp *app) {
    const PlayerGraphicsPresetRow *row = player_graphics_preset_row(player_app_graphics_preset(app));
    return row ? row->value : "Custom";
}

bool player_app_graphics_preset_note(const PlayerApp *app, char *out, size_t cap) {
    const PlayerGraphicsPresetRow *row = player_graphics_preset_row(player_app_graphics_preset(app));
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!row) return false;
    if (row->part[PLAYER_PART_UPSCALE] == 1 &&
        app->fsr1_session_preset == player_app_graphics_preset(app) &&
        app->fsr1_session_refusal != NK_FSR1_REFUSAL_NONE) {
        const char *format;
        switch (app->fsr1_session_refusal) {
        case NK_FSR1_REFUSAL_QUEUE_NO_COMPUTE:
            format = NK_UI_STR(SETTINGS_PRESET_FSR1_QUEUE_REFUSED);
            break;
        case NK_FSR1_REFUSAL_STARTUP:
            format = NK_UI_STR(SETTINGS_PRESET_FSR1_STARTUP_REFUSED);
            break;
        case NK_FSR1_REFUSAL_IMAGE_LIMIT:
            format = NK_UI_STR(SETTINGS_PRESET_FSR1_SIZE_REFUSED);
            break;
        case NK_FSR1_REFUSAL_IMAGE_ALLOCATION:
            format = NK_UI_STR(SETTINGS_PRESET_FSR1_ALLOCATION_REFUSED);
            break;
        default:
            format = NK_UI_STR(SETTINGS_PRESET_FSR1_UNKNOWN_REFUSED);
            break;
        }
        const int n = snprintf(out, cap, format, row->label);
        if (n <= 0 || (size_t)n >= cap) {
            out[0] = '\0';
            return false;
        }
    }
    if (row->part[PLAYER_PART_TWIN] == 1 &&
        app->twin_session_preset == player_app_graphics_preset(app) &&
        app->twin_session_refusal != NK_TWIN_REFUSAL_NONE) {
        const char *detail =
            app->twin_session_refusal == NK_TWIN_REFUSAL_FORMAT_BLIT
                ? NK_UI_STR(SETTINGS_PRESET_TWIN_FORMAT_REFUSED)
                : app->twin_session_refusal == NK_TWIN_REFUSAL_STARTUP
                    ? NK_UI_STR(SETTINGS_PRESET_TWIN_STARTUP_REFUSED)
                    : app->twin_session_refusal == NK_TWIN_REFUSAL_ALLOCATION
                        ? NK_UI_STR(SETTINGS_PRESET_TWIN_ALLOCATION_REFUSED)
                        : NK_UI_STR(SETTINGS_PRESET_TWIN_UNKNOWN_REFUSED);
        size_t used = strlen(out);
        const int n = used
            ? snprintf(out + used, cap - used, "\n\n%s", detail)
            : snprintf(out, cap, NK_UI_STR(SETTINGS_PRESET_TWIN_REFUSED), row->label, detail);
        if (n <= 0 || (size_t)n >= cap - used) {
            out[0] = '\0';
            return false;
        }
    }
    if (out[0]) return true;
    /* The parts it sets, "with A, B and C on" or "with A on and B off", in short words (crisp
       text, FSR 1, full 32-bit colour): the line must stay one line, so the page fits 960 x 540
       and 853 x 480 (test_player_screens.c). */
    const char *words[2][PLAYER_PART_COUNT]; /* [0] parts it turns on, [1] those it turns off */
    int counts[2] = {0, 0};
    for (int p = 0; p < PLAYER_PART_COUNT; p++) {
        if (row->part[p] < 0) continue;
        int bucket = row->part[p] != 0 ? 0 : 1;
        const char *word = p == PLAYER_PART_TEXT      ? "crisp text"
                         : p == PLAYER_PART_UPSCALE ? "FSR 1"
                         : p == PLAYER_PART_TWIN    ? "full 32-bit colour"
                                                    : player_enhanced_part(p)->name;
        words[bucket][counts[bucket]++] = word;
    }
    char list[2][96] = {"", ""};
    for (int b = 0; b < 2; b++) {
        size_t used = 0;
        for (int i = 0; i < counts[b]; i++) {
            const char *sep = i == 0 ? "" : i + 1 == counts[b] ? " and " : ", ";
            int w = snprintf(list[b] + used, sizeof(list[b]) - used, "%s%s", sep, words[b][i]);
            if (w <= 0 || (size_t)w >= sizeof(list[b]) - used) return false;
            used += (size_t)w;
        }
    }
    char with[224] = "";
    if (list[0][0] && list[1][0]) {
        snprintf(with, sizeof(with), ", with %s on and %s off", list[0], list[1]);
    } else if (list[0][0] || list[1][0]) {
        snprintf(with, sizeof(with), ", with %s %s", list[0][0] ? list[0] : list[1],
                 list[0][0] ? "on" : "off");
    }
    int n = snprintf(out, cap, "%s is used in Enhanced and Ace%s. Authentic uses your settings.",
                     row->label, with);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* An edit to a row the chosen preset sets: the rows now apply everywhere, so the preset is
   Custom. Each such setter calls this; nothing derives Custom from the values. Custom keeps
   what the pages showed: the display rows were always the user's own, and the Enhanced parts
   the preset set (shown as "On (Ultra)") become the library's values, so an edit to one row
   never turns another part off or on. The parts are not guest-visible in Authentic, which
   resolves every part off, so writing them is safe where writing the rows is not. */
static void graphics_preset_row_edited(PlayerApp *app) {
    const PlayerGraphicsPresetRow *row = player_graphics_preset_row(app->settings.graphics_preset);
    for (int p = 0; row && p < PLAYER_PART_COUNT; p++) {
        if (row->part[p] >= 0) app->settings.enhanced.part[p] = row->part[p];
    }
    app->settings.graphics_preset = PLAYER_PRESET_CUSTOM;
}

void player_app_apply_graphics_preset(PlayerApp *app, int preset) {
    if (!app || !player_graphics_preset_row(preset)) return;
    app->settings.graphics_preset = preset;
    maybe_persist_settings(app);
}

void player_app_cycle_graphics_preset(PlayerApp *app, int direction) {
    if (!app) return;
    int current = player_app_graphics_preset(app);
    int next;
    if (current == PLAYER_PRESET_CUSTOM) {
        next = direction < 0 ? PLAYER_PRESET_COUNT - 1 : PLAYER_PRESET_LOW;
    } else if (direction < 0) {
        next = current == PLAYER_PRESET_LOW ? PLAYER_PRESET_COUNT - 1 : current - 1;
    } else {
        next = current + 1 >= PLAYER_PRESET_COUNT ? PLAYER_PRESET_LOW : current + 1;
    }
    player_app_apply_graphics_preset(app, next);
}

void player_session_apply_graphics_preset(const PlayerSettings *settings, bool enhanced,
                                          NkRuntimeConfig *config) {
    const PlayerGraphicsPresetRow *row =
        settings ? player_graphics_preset_row(settings->graphics_preset) : NULL;
    if (!config || !enhanced || !row) return;
    config->resolution_scale = row->resolution_scale;
    config->present_scaling = row->present_scaling;
    config->vsync = row->vsync;
    if (row->fullscreen >= 0) config->fullscreen = row->fullscreen != 0;
    /* The parts a row sets reach the session through player_play_resolve. */
}

int player_settings_library_part(const PlayerSettings *settings, int part) {
    if (!settings || part < 0 || part >= PLAYER_PART_COUNT) return 0;
    const PlayerGraphicsPresetRow *row = player_graphics_preset_row(settings->graphics_preset);
    return row && row->part[part] >= 0 ? row->part[part] : settings->enhanced.part[part];
}

const char *player_present_scaling_label(int scaling) {
    switch (scaling) {
        case NK_PRESENT_SCALING_INTEGER: return "Integer";
        case NK_PRESENT_SCALING_BILINEAR: return "Bilinear";
        default: return "Sharp";
    }
}

void player_app_set_fps_cap(PlayerApp *app, int cap) {
    if (!app || !fps_cap_valid(cap)) return;
    app->settings.fps_cap = cap;
    maybe_persist_settings(app);
}

void player_app_cycle_fps_cap(PlayerApp *app, int direction) {
    if (!app) return;
    (void)direction; /* With two choices, either direction selects the other. */
    app->settings.fps_cap = app->settings.fps_cap == -1 ? 0 : -1;
    maybe_persist_settings(app);
}

void player_app_toggle_fullscreen(PlayerApp *app) {
    if (!app) return;
    app->settings.fullscreen = !app->settings.fullscreen;
    /* Only a preset that sets fullscreen (Handheld) turns Custom: under the others the row is
       the user's own in every session, so the preset still holds. */
    {
        const PlayerGraphicsPresetRow *row =
            player_graphics_preset_row(player_app_graphics_preset(app));
        if (row && row->fullscreen >= 0) graphics_preset_row_edited(app);
    }
    maybe_persist_settings(app);
}

void player_app_toggle_launcher_fullscreen(PlayerApp *app) {
    if (!app) return;
    app->settings.launcher_fullscreen = !app->settings.launcher_fullscreen;
    maybe_persist_settings(app);
}

PlayerCloseDecision player_app_close_decision(const PlayerApp *app,
                                              bool user_confirmed) {
    if (app && app->is_game_running && !user_confirmed) {
        return PLAYER_CLOSE_CONFIRM_REQUIRED;
    }
    return PLAYER_CLOSE_QUIT;
}

bool player_app_close_request_batch_claim(bool *close_request_handled) {
    if (!close_request_handled || *close_request_handled) return false;
    *close_request_handled = true;
    return true;
}

void player_app_note_close_confirmation_failure(PlayerApp *app) {
    if (!app) return;
    app->close_confirmation_pending = true;
}

bool player_app_take_close_confirmation_fallback(PlayerApp *app) {
    if (!app || !app->close_confirmation_pending) return false;
    app->close_confirmation_pending = false;
    return true;
}

bool player_app_quit_confirmation_message(const PlayerApp *app, char *out,
                                          size_t out_size) {
    if (!out || out_size == 0) return false;
    /* A disc title may carry line breaks or tabs; the box shows the name on
       one line, with each run of them folded to a single space. */
    char name[NK_MAX_TITLE_LEN];
    size_t length = 0;
    if (app) {
        const char *title = app->launch_session.game_title;
        bool pending_space = false;
        for (size_t i = 0; i < sizeof(app->launch_session.game_title) && title[i]; ++i) {
            unsigned char ch = (unsigned char)title[i];
            if (ch <= 0x20 || ch == 0x7F) {
                pending_space = length > 0;
                continue;
            }
            if (pending_space && length + 1 < sizeof(name)) name[length++] = ' ';
            pending_space = false;
            if (length + 1 < sizeof(name)) name[length++] = (char)ch;
        }
    }
    name[length] = '\0';
    /* Two lines: on one, the box grows as wide as the sentence. */
    snprintf(out, out_size,
             "%s is still running.\nQuitting closes it, and anything since the "
             "game's last save is lost.",
             length > 0 ? name : "A game");
    return true;
}

bool player_app_boot_event_is_window_ready(const char *line) {
    return line && (strstr(line, "BOOT_EVENT phase=window_ready") != NULL ||
                    strstr(line, "BOOT_EVENT phase=first_frame") != NULL);
}

static void player_read_boot_events(PlayerApp *app, bool live);

/* The runtime writes this at the first guest frame or the first GPU present
   (src/rt/gui.c), after guest code has run; window_ready comes from gui_init
   before the guest starts and proves no game ran. */
static bool player_boot_event_is_first_frame(const char *line) {
    return line && strstr(line, "BOOT_EVENT phase=first_frame") != NULL;
}

bool player_app_child_window_ready(PlayerApp *app) {
    if (!app || app->child_window_ready || !app->boot_event_file_path[0]) {
        return app && app->child_window_ready;
    }
    /* The runtime's own output shares the session file and can come first, so
       the marker is looked for in every line the incremental reader takes, not
       only in the file's first few kilobytes (audit 2026-11-17). */
    player_read_boot_events(app, true);
    return app->child_window_ready;
}

/* True once the session file holds a line that starts with "BOOT_EVENT ".
 * The runtime writes its first one at the top of main (driver.c, phase=init);
 * its ordinary stdout and stderr share the file and do not count. */
static bool player_session_has_boot_event(const char *path) {
    static const char prefix[] = "BOOT_EVENT ";
    if (!path || !path[0]) return false;
    FILE *events = nk_fopen_utf8(path, "rb");
    if (!events) return false;
    char chunk[512];
    bool at_line_start = true;
    bool found = false;
    while (!found && fgets(chunk, sizeof(chunk), events)) {
        if (at_line_start && strncmp(chunk, prefix, sizeof(prefix) - 1u) == 0) {
            found = true;
        }
        size_t len = strlen(chunk);
        at_line_start = len > 0 && chunk[len - 1] == '\n';
    }
    fclose(events);
    return found;
}

/* A running child that never writes a boot event never started: a process
 * whose first thread did not run, or one stuck before the runtime's main. It is
 * stopped and reported, not kept as a running session with nothing on screen
 * (#1290). Returns true when this tick stopped the child and raised the card. */
static bool player_monitor_game_start(PlayerApp *app, uint64_t now_ms) {
    uint64_t elapsed_ms = now_ms >= app->launch_time_ms
        ? (now_ms - app->launch_time_ms) : 0;
    if (!app->launch_running_check_logged) {
        app->launch_running_check_logged = true;
        player_dev_log_add(app, "runtime", "game process %d is running (first check, %llu ms)",
                           app->launch_session.process.process_id,
                           (unsigned long long)elapsed_ms);
    }
    if (app->child_boot_event_seen) return false;
    if (player_session_has_boot_event(app->boot_event_file_path)) {
        app->child_boot_event_seen = true;
        player_dev_log_add(app, "runtime", "first boot event seen after %llu ms",
                           (unsigned long long)elapsed_ms);
        return false;
    }
    if (elapsed_ms >= PLAYER_GAME_START_NOTE_MS && !app->child_boot_wait_noted) {
        app->child_boot_wait_noted = true;
        player_dev_log_add(app, "runtime",
                           "no boot event from game process %d after %llu ms; still waiting",
                           app->launch_session.process.process_id,
                           (unsigned long long)elapsed_ms);
    }
    if (elapsed_ms < PLAYER_GAME_START_TIMEOUT_MS) return false;

    char disc_id[sizeof(app->last_error.subject_disc_id)];
    snprintf(disc_id, sizeof(disc_id), "%s", app->launch_session.disc_id);
    player_dev_log_add(app, "runtime",
                       "no boot event from game process %d after %llu ms; stopping it",
                       app->launch_session.process.process_id,
                       (unsigned long long)elapsed_ms);
    printf("[PLAYER] Game process %d wrote no boot event in %llu ms; stopping it\n",
           app->launch_session.process.process_id, (unsigned long long)elapsed_ms);
    nk_launch_stop(&app->launch_session);
    player_read_boot_events(app, false);
    app->is_game_running = false;
    app->close_confirmation_pending = false;
    app->child_window_ready = false;
    app->child_first_frame = false;
    char kept_log[NK_MAX_PATH] = "";
    if (app->boot_event_file_path[0]) {
        /* The run's output stays in the logs folder (#1303). */
        if (nk_launch_keep_run_log(app->boot_event_file_path, disc_id,
                                   kept_log, sizeof(kept_log))) {
            player_dev_log_add(app, "runtime", "game output kept in %s", kept_log);
            (void)nk_remove_utf8(app->boot_event_file_path);
        } else {
            player_dev_log_add(app, "runtime", "game output could not be kept in the logs folder");
        }
    }
    player_app_set_game_stop_error(app, "RUNTIME_START_TIMEOUT", NULL, 0, 0, elapsed_ms,
                                   disc_id,
                                   kept_log[0] ? kept_log : app->boot_event_file_path);
    return true;
}

bool player_window_fit_to_display(PlayerWindowRect requested,
                                  PlayerWindowRect usable,
                                  PlayerWindowFrame frame,
                                  bool requested_position_valid,
                                  PlayerWindowRect *out) {
    if (!out || usable.width <= 0 || usable.height <= 0) return false;

    int left = frame.left > 0 ? frame.left : 0;
    int right = frame.right > 0 ? frame.right : 0;
    int top = frame.top > 0 ? frame.top : 0;
    int bottom = frame.bottom > 0 ? frame.bottom : 0;

    /* The fitted rectangle is a CLIENT rectangle: SDL_SetWindowSize and
       SDL_SetWindowPosition both address the client area, and the geometry the
       launcher persists (SDL_GetWindowSize/SDL_GetWindowPosition) is a client
       rectangle too, so a saved rect round-trips without a frame conversion.
       Clamping therefore happens against the display's client area -- the
       usable bounds reduced by the window frame. Clamping against the raw
       usable bounds instead placed the frame outside the display: on a real
       3840x2160 display a saved window at (0,0) was measured at a Win32 outer
       rect of (-11,-45), putting the title bar off-screen. */
    int64_t min_x = (int64_t)usable.x + left;
    int64_t min_y = (int64_t)usable.y + top;
    int64_t area_width = (int64_t)usable.width - left - right;
    int64_t area_height = (int64_t)usable.height - top - bottom;
    if (area_width <= 0 || area_height <= 0) return false;

    int requested_width = requested.width > 0 ? requested.width : 1280;
    int requested_height = requested.height > 0 ? requested.height : 720;
    double scale = 1.0;
    if ((double)area_width / requested_width < scale) {
        scale = (double)area_width / requested_width;
    }
    if ((double)area_height / requested_height < scale) {
        scale = (double)area_height / requested_height;
    }

    int width = (int)(requested_width * scale);
    int height = (int)(requested_height * scale);
    if (width < 1 || height < 1) return false;
    /* Rounding must never produce a client rectangle larger than the area. */
    if ((int64_t)width > area_width) width = (int)area_width;
    if ((int64_t)height > area_height) height = (int)area_height;

    int64_t max_x = min_x + area_width - width;
    int64_t max_y = min_y + area_height - height;
    int64_t x = requested.x;
    int64_t y = requested.y;

    bool intersects = requested_position_valid &&
        x < min_x + area_width &&
        x + width > min_x &&
        y < min_y + area_height &&
        y + height > min_y;
    if (!intersects) {
        x = min_x + (area_width - width) / 2;
        y = min_y + (area_height - height) / 2;
    } else {
        if (x < min_x) x = min_x;
        if (x > max_x) x = max_x;
        if (y < min_y) y = min_y;
        if (y > max_y) y = max_y;
    }

    if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX) return false;
    out->x = (int)x;
    out->y = (int)y;
    out->width = width;
    out->height = height;
    return true;
}

void player_app_toggle_vsync(PlayerApp *app) {
    if (!app) return;
    app->settings.vsync = !app->settings.vsync;
    graphics_preset_row_edited(app);
    maybe_persist_settings(app);
}

static PlayerSystemChoice player_system_choice_next(PlayerSystemChoice choice) {
    switch (choice) {
        case PLAYER_SYSTEM_CHOICE_AUTO: return PLAYER_SYSTEM_CHOICE_ON;
        case PLAYER_SYSTEM_CHOICE_ON: return PLAYER_SYSTEM_CHOICE_OFF;
        default: return PLAYER_SYSTEM_CHOICE_AUTO;
    }
}

void player_app_cycle_reduce_motion(PlayerApp *app) {
    if (!app) return;
    app->settings.reduce_motion_choice =
        player_system_choice_next(app->settings.reduce_motion_choice);
    maybe_persist_settings(app);
}

void player_app_cycle_high_contrast_focus(PlayerApp *app) {
    if (!app) return;
    app->settings.high_contrast_choice =
        player_system_choice_next(app->settings.high_contrast_choice);
    maybe_persist_settings(app);
}

void player_app_cycle_interface_size(PlayerApp *app) {
    static const int sizes[] = {0, 100, 125, 150, 200};
    const size_t count = sizeof(sizes) / sizeof(sizes[0]);
    size_t next = 0u;
    if (!app) return;
    for (size_t i = 0u; i < count; ++i) {
        if (sizes[i] == app->settings.interface_size_pct) next = (i + 1u) % count;
    }
    app->settings.interface_size_pct = sizes[next];
    maybe_persist_settings(app);
}

void player_app_cycle_text_size(PlayerApp *app) {
    static const int sizes[] = {100, 125, 150};
    const size_t count = sizeof(sizes) / sizeof(sizes[0]);
    size_t next = 0u;
    if (!app) return;
    for (size_t i = 0u; i < count; ++i) {
        if (sizes[i] == app->settings.text_size_pct) next = (i + 1u) % count;
    }
    app->settings.text_size_pct = sizes[next];
    maybe_persist_settings(app);
}

const char *player_text_size_label(int text_size_pct) {
    switch (text_size_pct) {
        case 125: return "Large";
        case 150: return "Larger";
        default: return "Standard";
    }
}

const char *player_system_choice_label(PlayerSystemChoice choice) {
    switch (choice) {
        case PLAYER_SYSTEM_CHOICE_ON: return "On";
        case PLAYER_SYSTEM_CHOICE_OFF: return "Off";
        default: return "Automatic";
    }
}

void player_app_read_system_preferences(PlayerApp *app) {
    if (!app) return;
    app->system_reduced_motion = nk_platform_prefers_reduced_motion();
    app->system_high_contrast = nk_platform_high_contrast();
}

static bool player_system_choice_resolve(PlayerSystemChoice choice, bool system) {
    switch (choice) {
        case PLAYER_SYSTEM_CHOICE_ON: return true;
        case PLAYER_SYSTEM_CHOICE_OFF: return false;
        default: return system;
    }
}

bool player_app_reduce_motion(const PlayerApp *app) {
    return app && player_system_choice_resolve(app->settings.reduce_motion_choice,
                                               app->system_reduced_motion);
}

bool player_app_high_contrast_focus(const PlayerApp *app) {
    return app && player_system_choice_resolve(app->settings.high_contrast_choice,
                                               app->system_high_contrast);
}

void player_app_cycle_library_sort(PlayerApp *app) {
    if (!app) return;
    app->settings.library_sort =
        (PlayerLibrarySort)(((int)app->settings.library_sort + 1) % PLAYER_LIBRARY_SORT_COUNT);
    maybe_persist_settings(app);
}

const char *player_library_sort_label(PlayerLibrarySort sort) {
    switch (sort) {
        case PLAYER_LIBRARY_SORT_NAME: return "Name A to Z";
        case PLAYER_LIBRARY_SORT_ADDED: return "Recently added";
        default: return "Recently played";
    }
}

void player_app_toggle_ui_sounds(PlayerApp *app) {
    if (!app) return;
    app->settings.ui_sounds = !app->settings.ui_sounds;
    maybe_persist_settings(app);
}

void player_app_toggle_launcher_music(PlayerApp *app) {
    if (!app) return;
    app->settings.launcher_music = !app->settings.launcher_music;
    maybe_persist_settings(app);
}

void player_app_toggle_launcher_game_music(PlayerApp *app) {
    if (!app) return;
    app->settings.launcher_game_music = !app->settings.launcher_game_music;
    maybe_persist_settings(app);
}

bool player_theme_id_valid(const char *id) {
    size_t length = 0;
    if (!id || !id[0]) return false;
    for (; id[length]; length++) {
        char c = id[length];
        if (length + 1 >= PLAYER_THEME_ID_MAX) return false;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return true;
}

static bool theme_unlock_kept(const PlayerSettings *settings, const char *unlock) {
    for (int i = 0; i < settings->theme_unlock_count; i++) {
        if (strcmp(settings->theme_unlocks[i], unlock) == 0) return true;
    }
    return false;
}

static bool theme_unlock_store(PlayerSettings *settings, const char *unlock) {
    if (!player_theme_id_valid(unlock) || theme_unlock_kept(settings, unlock) ||
        settings->theme_unlock_count >= PLAYER_THEME_UNLOCK_MAX) {
        return false;
    }
    snprintf(settings->theme_unlocks[settings->theme_unlock_count++], PLAYER_THEME_ID_MAX, "%s",
             unlock);
    return true;
}

bool player_app_has_theme_unlock(const PlayerApp *app, const char *unlock) {
    return app && unlock && theme_unlock_kept(&app->settings, unlock);
}

bool player_app_record_theme_unlock(PlayerApp *app, const char *unlock) {
    if (!app || !theme_unlock_store(&app->settings, unlock)) return false;
    maybe_persist_settings(app);
    return true;
}

bool player_app_set_launcher_theme(PlayerApp *app, const char *id) {
    if (!app || (id && id[0] && !player_theme_id_valid(id))) return false;
    snprintf(app->settings.launcher_theme, sizeof(app->settings.launcher_theme), "%s",
             id ? id : "");
    maybe_persist_settings(app);
    return true;
}

bool player_app_shipped_enhancements_root(const PlayerApp *app, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    /* The tree whose tools/nk_cli.py builds packages ships them: the same root a build uses. */
    char source[NK_MAX_PATH];
    char assets[NK_MAX_PATH];
    return player_app_build_source_root(app, source, sizeof(source)) &&
           player_join_path(assets, sizeof(assets), source, "assets") &&
           player_join_path(out, out_size, assets, "enhancements");
}

void player_app_enhancement_sources(const PlayerApp *app, NkLaunchEnhancementSources *out) {
    memset(out, 0, sizeof(*out));
    (void)player_app_data_root(app, out->user_root, sizeof(out->user_root));
    (void)player_app_shipped_enhancements_root(app, out->shipped_root, sizeof(out->shipped_root));
}

/* One of a title's package files, <key>-<suffix>.json, from the user's enhancements folder,
   else the shipped one: its id into `id`, or why it cannot be used into `problem`. `noun`
   names the file in that sentence; a non-NULL `category` must be the package's own. A
   non-NULL `experimental_out` is cleared only for a usable shipped package that declares
   "experimental": false (section 9.10). */
static bool player_read_title_package_file(const char *user_root, const char *shipped_root,
                                           const GameRecord *game, bool code_hook,
                                           const char *noun,
                                           const char *category, char *id_out, size_t id_cap,
                                           bool *shipped_out, bool *experimental_out,
                                           char *problem, size_t problem_cap) {
    char path[MAX_PATH_LEN];
    if (!nk_title_manifest_enhancement_declaration_path(
            user_root, shipped_root, game->disc_id, code_hook, path, sizeof(path),
            shipped_out)) return false;
    FILE *f = nk_fopen_utf8(path, "rb");
    if (!f) {
        snprintf(problem, problem_cap, "Its %s can't be read.", noun);
        return false;
    }
    char *text = NULL;
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
    if (size > 0 && (unsigned long)size <= NK_ACE_DECLARATION_MAX_BYTES &&
        fseek(f, 0, SEEK_SET) == 0) {
        text = (char *)malloc((size_t)size + 1u);
    }
    size_t got = text ? fread(text, 1, (size_t)size, f) : 0;
    fclose(f);
    if (!text || got != (size_t)size) {
        free(text);
        snprintf(problem, problem_cap, "Its %s can't be read or is too large.", noun);
        return false;
    }
    text[got] = '\0';
    char error[128] = "";
    NkJsonNode *package = nk_json_parse_number_limit(text, got, NK_ACE_DECLARATION_MAX_BYTES,
                                                     error, sizeof(error));
    free(text);
    const char *id = package && nk_json_is_object(package)
        ? nk_json_get_string(nk_json_obj_get(package, "id")) : NULL;
    const char *target = package && nk_json_is_object(package)
        ? nk_json_get_string(nk_json_obj_get(package, "target_title_id")) : NULL;
    const char *own_category = package && nk_json_is_object(package)
        ? nk_json_get_string(nk_json_obj_get(package, "category")) : NULL;
    bool usable = false;
    if (!package || !nk_json_is_object(package)) {
        snprintf(problem, problem_cap, "Its %s is not valid JSON.", noun);
    } else if (!id || !nk_title_manifest_enhancement_id_valid(id)) {
        snprintf(problem, problem_cap, "Its %s has no valid id.", noun);
    } else if (!target || strcmp(target, game->title_id) != 0) {
        snprintf(problem, problem_cap, "Its %s is for another game.", noun);
    } else if (nk_json_obj_get(package, "status")) {
        snprintf(problem, problem_cap, "Its %s declares a status. The Experimental lane cannot be enabled here.",
                 noun);
    } else if (category && (!own_category || strcmp(own_category, category) != 0)) {
        snprintf(problem, problem_cap, "Its %s is not a %s package.", noun, category);
    } else {
        snprintf(id_out, id_cap, "%s", id);
        usable = true;
        /* Only the shipped package's explicit false releases it (section 9.10): the maintainer
           releases a shipped package, so a file in the user's data folder stays experimental
           whatever it declares, and a missing or non-boolean value stays experimental. */
        bool experimental = true;
        if (experimental_out && *shipped_out &&
            nk_json_get_bool(nk_json_obj_get(package, "experimental"), &experimental) &&
            !experimental) {
            *experimental_out = false;
        }
    }
    if (package) nk_json_free(package);
    return usable;
}

bool player_read_title_enhancement(const char *user_root, const char *shipped_root,
                                   const GameRecord *game, PlayerTitleEnhancement *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->experimental = true;
    if (!game || game->is_sample || game->is_showcase_package || !game->title_id[0]) {
        return false;
    }
    out->available = player_read_title_package_file(
        user_root, shipped_root, game, false, "enhancement package", NULL,
        out->package_id, sizeof(out->package_id), &out->shipped, &out->experimental,
        out->problem, sizeof(out->problem));
    /* The culling package (section 11.3.6) is read on its own: a title may have either. Its
       build beside the timing package is named <timing id>+<hook id>, so the two ids differ
       and the joined name fits a variant (nk_title_manifest_enhancement_variant_valid). */
    out->cull_available = player_read_title_package_file(
        user_root, shipped_root, game, true, "culling package", "guest_memory_code_hook",
        out->cull_package_id, sizeof(out->cull_package_id), &out->cull_shipped, NULL,
        out->cull_problem, sizeof(out->cull_problem));
    if (out->cull_available && out->available) {
        char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID + 1];
        int n = snprintf(variant, sizeof(variant), "%s+%s", out->package_id, out->cull_package_id);
        if (strcmp(out->package_id, out->cull_package_id) == 0) {
            snprintf(out->cull_problem, sizeof(out->cull_problem),
                     "Its culling package has the enhancement package's own id.");
            out->cull_available = false;
        } else if (n < 0 || !nk_title_manifest_enhancement_variant_valid(variant)) {
            snprintf(out->cull_problem, sizeof(out->cull_problem),
                     "Its culling and enhancement package ids are too long together.");
            out->cull_available = false;
        }
        if (!out->cull_available) out->cull_package_id[0] = '\0';
    }
    return out->available;
}

/* Section 11.2 item 5 of docs/ENHANCEMENT_CONTRACT.md, a per-title off switch carried in a
   game's package, is not read here: the player reads only a package's id, target title and
   experimental flag (player_read_title_enhancement), and no section 11 item is admitted yet.
   The first section 11.3 item lands that switch with it. */
bool player_app_title_60hz_saved(const PlayerApp *app, const char *disc_id) {
    const PlayerTitlePlay *title = app ? player_settings_title_play(&app->settings, disc_id) : NULL;
    return title && title->mode == PLAYER_PLAY_ACE && title->logic_60 != 0;
}

/* player_app_title_60hz_on for the title's play already resolved (player_play_resolve), so a
   caller that needs the play too resolves it once. */
static bool player_app_title_60hz_on_play(const PlayerApp *app, int game_index,
                                          const PlayerPlayResolved *play) {
    /* Authentic is the game as released: no 60 FPS game logic while the title resolves to it,
       by its own choice or the library's, not even from the session flag. */
    if (play->mode == PLAYER_PLAY_AUTHENTIC) return false;
    return player_app_title_60hz_saved(app, app->games[game_index].disc_id) ||
           (app->experimental_60hz_session &&
            app->title_enhancements[game_index].available);
}

bool player_app_title_60hz_on(const PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    PlayerPlayResolved play;
    player_play_resolve(&app->settings, app->games[game_index].disc_id, &play);
    return player_app_title_60hz_on_play(app, game_index, &play);
}

bool player_app_title_60hz_blocked(const PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    return player_app_title_60hz_saved(app, app->games[game_index].disc_id) &&
           !app->title_enhancements[game_index].available;
}

bool player_app_title_60hz_released(const PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    const PlayerTitleEnhancement *enhancement = &app->title_enhancements[game_index];
    return enhancement->available && enhancement->shipped && !enhancement->experimental;
}

/* player_app_title_cull_on for the resolved play and its 60 FPS answer
   (player_app_title_60hz_on_play); `play` is changed as the launch changes it. */
static bool player_app_title_cull_on_play(const PlayerApp *app, int game_index,
                                          PlayerPlayResolved *play, bool logic_60_on) {
    player_play_apply_logic_60(play, app->title_enhancements[game_index].available &&
                                         logic_60_on);
    return play->on && play->mode == PLAYER_PLAY_ACE && play->part[PLAYER_PART_CULL] == 1;
}

bool player_app_title_cull_on(const PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    /* Exactly when the launch line carries cull=on (player_play_config_session): Ace with the
       part on, including a title on Enhanced that the session's 60 FPS switch runs as Ace
       (player_play_apply_logic_60). Authentic and Enhanced never build or launch the culling
       package. */
    PlayerPlayResolved play;
    player_play_resolve(&app->settings, app->games[game_index].disc_id, &play);
    return player_app_title_cull_on_play(app, game_index, &play,
                                         player_app_title_60hz_on_play(app, game_index, &play));
}

bool player_game_has_timing_package(const GameRecord *game) {
    return game && game->enhancement_package_id[0] && !game->enhancement_hook_only;
}

const char *player_app_title_cull_problem(const PlayerApp *app, int game_index) {
    if (!player_app_title_cull_on(app, game_index)) return "";
    const PlayerTitleEnhancement *enhancement = &app->title_enhancements[game_index];
    return enhancement->cull_available ? "" : enhancement->cull_problem;
}

/* The variant the title launches: its enhanced build when its 60 FPS game logic is on and its
   package is usable, with its culling package beside it (<timing id>+<hook id>) when an Ace
   launch has Wider culling on and that package is usable too; the culling package alone when
   only Wider culling asks for a build; else the authentic package. */
static void player_app_choose_package_variant(GameRecord *game,
                                              const PlayerTitleEnhancement *enhancement,
                                              bool logic_60, bool cull);
static void player_outdated_remove(PlayerApp *app, const char *disc_id);

static void player_app_select_package_variant(PlayerApp *app, int game_index) {
    GameRecord *game = &app->games[game_index];
    const PlayerTitleEnhancement *enhancement = &app->title_enhancements[game_index];
    /* One resolve answers both (player_app_title_60hz_on, player_app_title_cull_on). */
    PlayerPlayResolved play;
    player_play_resolve(&app->settings, game->disc_id, &play);
    bool logic_60_on = player_app_title_60hz_on_play(app, game_index, &play);
    bool logic_60 = enhancement->available && logic_60_on;
    bool cull = enhancement->cull_available &&
                player_app_title_cull_on_play(app, game_index, &play, logic_60_on);
    char before[sizeof(game->enhancement_package_id)];
    memcpy(before, game->enhancement_package_id, sizeof(before));
    player_app_choose_package_variant(game, enhancement, logic_60, cull);
    /* Another package of the game is the one PLAY starts now, and it has its
       own age: which games an older Nakagawa built is read again (#4325). */
    if (strncmp(before, game->enhancement_package_id, sizeof(before)) != 0) {
        player_outdated_remove(app, game->disc_id);
        app->outdated.scan_requested = true;
    }
}

static void player_app_choose_package_variant(GameRecord *game,
                                              const PlayerTitleEnhancement *enhancement,
                                              bool logic_60, bool cull) {
    game->enhancement_hook_only = false;
    if (logic_60) {
        if (cull) {
            size_t timing_length = player_package_key_length(
                enhancement->package_id, sizeof(enhancement->package_id));
            size_t cull_length = player_package_key_length(
                enhancement->cull_package_id, sizeof(enhancement->cull_package_id));
            /* Keep the timing build if the pair cannot be written as a complete variant. */
            char variant[sizeof(game->enhancement_package_id)];
            size_t variant_size = timing_length + cull_length + 2;
            if (timing_length < sizeof(enhancement->package_id) &&
                cull_length < sizeof(enhancement->cull_package_id) &&
                variant_size <= sizeof(variant)) {
                memcpy(variant, enhancement->package_id, timing_length);
                variant[timing_length] = '+';
                memcpy(variant + timing_length + 1, enhancement->cull_package_id, cull_length + 1);
                memcpy(game->enhancement_package_id, variant, variant_size);
                return;
            }
        }
        player_copy_package_key_field(game->enhancement_package_id,
                                     sizeof(game->enhancement_package_id),
                                     enhancement->package_id, sizeof(enhancement->package_id));
    } else if (cull) {
        player_copy_package_key_field(game->enhancement_package_id,
                                     sizeof(game->enhancement_package_id),
                                     enhancement->cull_package_id,
                                     sizeof(enhancement->cull_package_id));
        game->enhancement_hook_only = true;
    } else {
        game->enhancement_package_id[0] = '\0';
    }
}

/* A change to a part or a mode at the library's level can change what every title builds. */
static void player_app_select_package_variants(PlayerApp *app) {
    for (int i = 0; i < app->game_count && i < MAX_LIBRARY_GAMES; i++) {
        player_app_select_package_variant(app, i);
    }
}

void player_app_refresh_title_enhancements(PlayerApp *app) {
    if (!app) return;
    char user_root[NK_MAX_PATH];
    char shipped[NK_MAX_PATH];
    bool have_root = player_app_data_root(app, user_root, sizeof(user_root));
    bool have_shipped = player_app_shipped_enhancements_root(app, shipped, sizeof(shipped));
    for (int i = 0; i < app->game_count && i < MAX_LIBRARY_GAMES; i++) {
        (void)player_read_title_enhancement(have_root ? user_root : NULL,
                                            have_shipped ? shipped : NULL, &app->games[i],
                                            &app->title_enhancements[i]);
        player_app_select_package_variant(app, i);
    }
}

/* After a change to what a title plays: read its package again (the title page is where a
   user who just added or fixed it looks), re-select its variant, and have the other variant's
   package checked. */
static void player_app_title_play_changed(PlayerApp *app, int game_index) {
    char user_root[NK_MAX_PATH];
    char shipped[NK_MAX_PATH];
    bool have_root = player_app_data_root(app, user_root, sizeof(user_root));
    bool have_shipped = player_app_shipped_enhancements_root(app, shipped, sizeof(shipped));
    (void)player_read_title_enhancement(have_root ? user_root : NULL,
                                        have_shipped ? shipped : NULL,
                                        &app->games[game_index],
                                        &app->title_enhancements[game_index]);
    player_app_select_package_variant(app, game_index);
    if (game_index == app->selected_game_index) app->request_package_status_retry = true;
}

void player_app_set_title_60hz(PlayerApp *app, int game_index, bool on) {
    if (!app || game_index < 0 || game_index >= app->game_count) return;
    PlayerTitlePlay entry;
    if (!title_play_entry(app, game_index, &entry)) return;
    /* On is Ace with its 60 FPS game logic; off keeps Ace and turns that part off. */
    if (on) entry.mode = PLAYER_PLAY_ACE;
    entry.logic_60 = on ? -1 : 0;
    if (!player_app_title_play_store(app, &entry)) return;
    player_dev_log_add(app, "settings",
                       "60 FPS game logic for %s %s (the original game when off)", entry.key,
                       on ? "on" : "off");
    maybe_persist_settings(app);
    player_app_title_play_changed(app, game_index);
}

bool player_app_set_cheats_session(PlayerApp *app, const char *file) {
    char absolute[MAX_PATH_LEN] = "";
    if (!app) return false;
    /* A named file has to be there, on every host: only then can it be made absolute
       (nk_platform_absolute_path), and a mistyped name is said at start, not after a launch. */
    if (file && file[0] &&
        (!nk_platform_file_exists(file) ||
         !nk_platform_absolute_path(file, absolute, sizeof(absolute)))) {
        return false;
    }
    app->cheats_session = true;
    snprintf(app->cheats_session_file, sizeof(app->cheats_session_file), "%s", absolute);
    player_dev_log_add(app, "settings", "cheats on for this session, from %s",
                       absolute[0] ? "the file named on the command line"
                                   : "each game's file in the cheats folder");
    return true;
}

void player_app_set_experimental_60hz_session(PlayerApp *app, bool on) {
    if (!app) return;
    app->experimental_60hz_session = on;
    player_dev_log_add(app, "settings",
                       "60 FPS game logic %s for this session, for every game with an "
                       "enhancement package", on ? "on" : "off");
    player_app_select_package_variants(app);
}

/* ---- The play modes (#2055; src/rt/ace.h) ---- */

const PlayerTitlePlay *player_settings_title_play(const PlayerSettings *settings,
                                                 const char *disc_id) {
    char key[PLAYER_DISC_ID_KEY_LEN];
    if (!settings || !disc_id || !player_disc_id_key(disc_id, key)) return NULL;
    int index = title_play_index(settings, key);
    return index >= 0 ? &settings->title_play[index] : NULL;
}

int player_settings_enhanced_render_scale(const PlayerSettings *settings) {
    if (!settings) return 1;
    const PlayerGraphicsPresetRow *row = player_graphics_preset_row(settings->graphics_preset);
    return row ? row->resolution_scale : settings->resolution_scale;
}

int player_ssaa_factor(int value, int render_scale) {
    if (value == PLAYER_SSAA_4_ANYWAY) return 4;
    if (value == 4) return render_scale >= PLAYER_SSAA_GUARD_SCALE ? 2 : 4;
    return value == 2 ? 2 : 0;
}

const char *player_ssaa_sentence(int value, int render_scale) {
    if (render_scale >= PLAYER_SSAA_GUARD_SCALE && value == 4) return PLAYER_SSAA_WARNING;
    if (render_scale >= PLAYER_SSAA_GUARD_SCALE && value == PLAYER_SSAA_4_ANYWAY)
        return PLAYER_SSAA_ANYWAY_SENTENCE;
    return k_enhanced_parts[PLAYER_PART_SSAA].sentence;
}

void player_play_resolve(const PlayerSettings *settings, const char *disc_id,
                         PlayerPlayResolved *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->mode = PLAYER_PLAY_AUTHENTIC;
    if (!settings) return;
    const PlayerTitlePlay *title = player_settings_title_play(settings, disc_id);
    out->chosen = title ? title->mode : PLAYER_PLAY_LIBRARY;
    out->mode = out->chosen != PLAYER_PLAY_LIBRARY ? out->chosen
              : settings->enhanced.library == PLAYER_PLAY_ENHANCED ? PLAYER_PLAY_ENHANCED
              : PLAYER_PLAY_AUTHENTIC;
    if (out->mode != PLAYER_PLAY_ENHANCED && out->mode != PLAYER_PLAY_ACE) {
        out->mode = PLAYER_PLAY_AUTHENTIC;
        return;
    }
    out->on = true;
    for (int p = 0; p < PLAYER_PART_COUNT; p++) {
        /* A game's own value, else the preset's where it sets the part, else the library's. */
        int value = title && title->part[p] >= 0 ? title->part[p]
                                                 : player_settings_library_part(settings, p);
        out->part[p] = enhanced_part_value_index(p, value) >= 0 ? value : 0;
    }
    /* Supersampling's guard (owner, 2026-11-15): the factor the launch uses at the render scale
       the session runs at. Here, once, so the launch line, the pages and the log agree. */
    out->render_scale = player_settings_enhanced_render_scale(settings);
    {
        const int chosen = out->part[PLAYER_PART_SSAA];
        out->part[PLAYER_PART_SSAA] = player_ssaa_factor(chosen, out->render_scale);
        out->ssaa_lowered = chosen == 4 && out->part[PLAYER_PART_SSAA] == 2;
    }
    /* A texture pack is the title's own: the part does nothing for a title with none. */
    if (!player_settings_title_pack(settings, disc_id)) out->part[PLAYER_PART_TEXPACK] = 0;
    out->logic_60 = out->mode == PLAYER_PLAY_ACE && (!title || title->logic_60 != 0);
    /* The stick dead zone is the title's own data, never a value in this file: the input block
       of the entry found for the disc, a loaded overlay manifest's own or else the public
       manifest's (carried into the generated catalog). Nothing is merged between the two. */
    if (disc_id && disc_id[0]) {
        nk_title_catalog_lock();
        const NkTitleEntry *entry = nk_title_catalog_find_by_disc_id_locked(disc_id);
        out->stick_counts = entry ? entry->analog_dead_zone_counts : 0;
        nk_title_catalog_unlock();
    }
}

void player_play_apply_logic_60(PlayerPlayResolved *play, bool logic_60) {
    if (!play || !logic_60 || !play->on) return;
    /* A run with its 60 FPS game logic is Ace, also when the session flag turned it on for a
       title on Enhanced. Smooth motion is off for it: the two may be stacked by contract
       (docs/ENHANCEMENT_CONTRACT.md 10.5), but this build interpolates only a 30 Hz source. */
    play->mode = PLAYER_PLAY_ACE;
    play->logic_60 = true;
    play->part[PLAYER_PART_SMOOTH] = 0;
}

/* Appends to the launch line at `*used`; a line that does not fit is cleared and false. */
static bool launch_line_append(char *out, size_t cap, size_t *used, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(out + *used, cap - *used, fmt, args);
    va_end(args);
    if (n <= 0 || (size_t)n >= cap - *used) {
        out[0] = '\0';
        return false;
    }
    *used += (size_t)n;
    return true;
}

/* The common form: a part that is on, as ";<key>=<its word for on>". */
static bool launch_line_append_on(char *out, size_t cap, size_t *used, int part) {
    return launch_line_append(out, cap, used, ";%s=%s", k_enhanced_parts[part].key,
                              enhanced_part_word(part, 1));
}

bool player_play_launch_line(const PlayerPlayResolved *play, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    size_t used = 0;
    if (!play || !play->on) {
        int n = snprintf(out, cap, "off");
        return n > 0 && (size_t)n < cap;
    }
    if (!launch_line_append(out, cap, &used, "v1;tier=%s",
                            play->mode == PLAYER_PLAY_ACE ? "ace" : "enhanced")) {
        return false;
    }
    for (int p = 0; p < PLAYER_PART_COUNT; p++) {
        /* The upscaler travels as SR_PRESENT_UPSCALE (player_play_present_upscale), which the
           launcher exports for every session; the runtime's SR_ACE line has no such key. Stick,
           load, depth, ssaa, peak, texpack, pad, shadow, texscale, smart2d and cull come last, in
           the Ace line's own order (src/rt/ace.c), whatever the enum's. */
        if (p == PLAYER_PART_UPSCALE || p == PLAYER_PART_STICK || p == PLAYER_PART_LOAD ||
            p == PLAYER_PART_DEPTH || p == PLAYER_PART_SSAA || p == PLAYER_PART_TEXPACK ||
            p == PLAYER_PART_SHADOW || p == PLAYER_PART_TEXSCALE || p == PLAYER_PART_SMART2D ||
            p == PLAYER_PART_CULL) continue;
        /* Unclipped sound comes after ssaa, before texpack, below. */
        if (p == PLAYER_PART_PEAK) continue;
        /* A missing mips is off (contract 11.3.8): the key is written only when the part is on,
           right after twin. */
        if (p == PLAYER_PART_MIPS && play->part[p] != 1) continue;
        /* Late pad sampling comes after texpack, before cull, below. */
        if (p == PLAYER_PART_PAD) continue;
        if (!launch_line_append(out, cap, &used, ";%s=%s", k_enhanced_parts[p].key,
                                enhanced_part_word(p, play->part[p]))) {
            return false;
        }
    }
    /* A missing stick, shadow or cull is off (contract 11.2 item 2): the line carries each key only
       when it is on in an Ace launch. Stick also needs the title's declared dead zone: its value is
       that count, not the part's word. */
    if (play->mode == PLAYER_PLAY_ACE && play->part[PLAYER_PART_STICK] == 1 && play->stick_counts >= 1 &&
        play->stick_counts <= ACE_STICK_COUNTS_MAX) {
        if (!launch_line_append(out, cap, &used, ";stick=%d", play->stick_counts)) return false;
    }
    /* The two loading modes share one slot. Fast is still for Ace's package-declared waits. */
    const int load = play->part[PLAYER_PART_LOAD];
    if ((load == ACE_LOAD_AUTO && (play->mode == PLAYER_PLAY_ENHANCED || play->mode == PLAYER_PLAY_ACE)) ||
        (load == ACE_LOAD_FAST && play->mode == PLAYER_PLAY_ACE)) {
        if (!launch_line_append(out, cap, &used, ";load=%s", enhanced_part_word(PLAYER_PART_LOAD, load))) {
            return false;
        }
    }
    /* 32-bit depth is an Enhanced part (contract 10.20, 11.3.12): a missing depth is the PSP's 16
       bits, so either tier carries depth=32 only when the part is on, after load and before ssaa,
       as ace_format writes it. */
    if (play->part[PLAYER_PART_DEPTH] == 1) {
        if (!launch_line_append_on(out, cap, &used, PLAYER_PART_DEPTH)) return false;
    }
    /* Supersampling is an Enhanced part (contract 10.21): Enhanced and Ace carry it when it is on. */
    if (play->part[PLAYER_PART_SSAA] == 2 || play->part[PLAYER_PART_SSAA] == 4) {
        if (!launch_line_append(out, cap, &used, ";%s=%d", k_enhanced_parts[PLAYER_PART_SSAA].key,
                                play->part[PLAYER_PART_SSAA])) {
            return false;
        }
    }
    /* Unclipped sound is an Enhanced part (contract 10.22): a missing peak is off, so either tier
       carries peak=limit only when the part is on, after ssaa and before texpack, as ace_format
       writes it. */
    if (play->part[PLAYER_PART_PEAK] == 1) {
        if (!launch_line_append_on(out, cap, &used, PLAYER_PART_PEAK)) return false;
    }
    /* The texture pack is an Enhanced part (contract 11.3.4): either tier carries texpack=on when
       it is on, after ssaa and before cull, as ace_format writes it. player_play_resolve leaves it
       on only for a title with a pack chosen. */
    if (play->part[PLAYER_PART_TEXPACK] == 1) {
        if (!launch_line_append_on(out, cap, &used, PLAYER_PART_TEXPACK)) return false;
    }
    /* Late pad sampling is an Ace item (contract 11.3.9): a missing pad is off, so the line
       carries pad=late only for an Ace launch with the part on, after texpack and before cull. */
    if (play->mode == PLAYER_PLAY_ACE && play->part[PLAYER_PART_PAD] == 1) {
        if (!launch_line_append_on(out, cap, &used, PLAYER_PART_PAD)) return false;
    }
    /* Soft shadows are an Ace item (contract 11.3.13): shadow=soft after pad, before cull. */
    if (play->mode == PLAYER_PLAY_ACE && play->part[PLAYER_PART_SHADOW] == 1) {
        if (!launch_line_append_on(out, cap, &used, PLAYER_PART_SHADOW)) return false;
    }
    /* Texture scaling and the smart 2D filter are Enhanced parts (contract 10.10, 11.3.3): either
       tier carries texscale=<factor> and smart2d=on, each only when on, after shadow and before
       cull, as ace_format writes them. A missing key is off, so a line with both off is the line
       from before the parts. */
    if (play->part[PLAYER_PART_TEXSCALE] >= 2 && play->part[PLAYER_PART_TEXSCALE] <= ACE_TEXSCALE_MAX) {
        if (!launch_line_append(out, cap, &used, ";%s=%d",
                                k_enhanced_parts[PLAYER_PART_TEXSCALE].key,
                                play->part[PLAYER_PART_TEXSCALE])) {
            return false;
        }
    }
    if (play->part[PLAYER_PART_SMART2D] == 1) {
        if (!launch_line_append_on(out, cap, &used, PLAYER_PART_SMART2D)) return false;
    }
    if (play->mode == PLAYER_PLAY_ACE && play->part[PLAYER_PART_CULL] == 1) {
        if (!launch_line_append_on(out, cap, &used, PLAYER_PART_CULL)) return false;
    }
    return true;
}

int player_play_present_upscale(const PlayerPlayResolved *play) {
    return play && play->on && play->part[PLAYER_PART_UPSCALE] == 1 ? NK_PRESENT_UPSCALE_FSR1
                                                                     : NK_PRESENT_UPSCALE_OFF;
}

/* The launcher's copy of the line holds every line the runtime accepts and no more: one size,
   ACE_SPEC_MAX, checked here in the C99 form because the core cannot include src/rt/ace.h. */
typedef char player_ace_spec_is_ace_spec_max_check
    [(sizeof(((NkRuntimeConfig *)0)->ace_spec) == ACE_SPEC_MAX) ? 1 : -1];

void player_play_config_session(const PlayerSettings *settings, const char *disc_id,
                                bool logic_60_package, bool acceptance, NkRuntimeConfig *config,
                                PlayerPlayResolved *out) {
    PlayerPlayResolved play;
    player_play_resolve(settings, disc_id, &play);
    /* This build interpolates only a 30 Hz source, so the enhanced 60 FPS build runs
       without smooth motion (contract section 10.5). */
    player_play_apply_logic_60(&play, logic_60_package);
    if (acceptance) play.on = false;
    if (!player_play_launch_line(&play, config->ace_spec, sizeof(config->ace_spec))) {
        snprintf(config->ace_spec, sizeof(config->ace_spec), "off");
        play.on = false;
    }
    /* Sharper enlarging (#2122): nk_launch exports it as SR_PRESENT_UPSCALE. */
    config->present_upscale = player_play_present_upscale(&play);
    /* The texture pack (11.3.4): its folder, which nk_launch exports as SR_TEX_REPLACE only while
       the line carries texpack=on. */
    {
        const char *pack = play.on && play.part[PLAYER_PART_TEXPACK] == 1
            ? player_settings_title_pack(settings, disc_id) : NULL;
        snprintf(config->texpack_dir, sizeof(config->texpack_dir), "%s", pack ? pack : "");
    }
    if (out) *out = play;
}

const char *player_settings_title_pack(const PlayerSettings *settings, const char *disc_id) {
    char key[PLAYER_DISC_ID_KEY_LEN];
    if (!settings || !disc_id || !player_disc_id_key(disc_id, key)) return NULL;
    int index = title_pack_index(settings, key);
    return index >= 0 && settings->title_packs[index].path[0] ? settings->title_packs[index].path
                                                              : NULL;
}

bool player_texture_pack_inspect(const char *path, const char *disc_id,
                                 PlayerTexturePackInfo *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!path || !path[0]) {
        snprintf(out->error, sizeof(out->error), "no folder was chosen");
        return false;
    }
    /* The folder's own name, which is how packs are told apart where they are shared. */
    size_t end = strlen(path);
    while (end > 0 && (path[end - 1] == '/' || path[end - 1] == '\\')) end--;
    size_t start = end;
    while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\') start--;
    snprintf(out->name, sizeof(out->name), "%.*s", (int)(end - start), path + start);
    if (!out->name[0]) snprintf(out->name, sizeof(out->name), "%s", path);
    texpack_utf8_trim(out->name);
    const char *problem = texpack_path_problem(path);
    if (problem) {
        if (!texpack_utf8_valid(out->name)) snprintf(out->name, sizeof(out->name), "?");
        snprintf(out->error, sizeof(out->error), "%s", problem);
        return false;
    }
    /* Read as the runtime reads it (texrepl.h): the same refusals, and no image decoded. */
    NkTexRepl *pack = nk_texrepl_open(path, 0, out->error, sizeof(out->error));
    if (!pack) {
        if (!out->error[0]) snprintf(out->error, sizeof(out->error), "the pack could not be read");
        texpack_utf8_trim(out->error);
        return false;
    }
    /* A pack names the games it is made for in [games] (PPSSPP's list). One that names other
       games only is made for another game, whose textures would be drawn in this one wherever the
       two share a texture's address and data: refused, naming the first game it lists. A pack that
       names no game does not say, and is read. */
    if (disc_id && nk_texrepl_names_game(pack, disc_id) == 0) {
        const size_t count = nk_texrepl_game_count(pack);
        snprintf(out->other_game, sizeof(out->other_game), "%s", nk_texrepl_game(pack, 0));
        snprintf(out->error, sizeof(out->error),
                 "it is made for %s%s, not this game (its textures.ini lists %s in [games])",
                 out->other_game, count > 1 ? " and other games" : "",
                 count > 1 ? "those games" : "that game only");
        nk_texrepl_close(pack);
        return false;
    }
    out->textures = nk_texrepl_entry_count(pack);
    out->notes = nk_texrepl_diag_count(pack);
    nk_texrepl_close(pack);
    out->ok = true;
    return true;
}

/* Reads the pack of the title `key` into the page's cache. */
static void player_app_refresh_pack_page(PlayerApp *app, const char *key) {
    const int index = title_pack_index(&app->settings, key);
    memcpy(app->texpack_page_key, key, sizeof(app->texpack_page_key));
    if (index < 0) {
        app->texpack_page_path[0] = '\0';
        memset(&app->texpack_page_info, 0, sizeof(app->texpack_page_info));
        return;
    }
    snprintf(app->texpack_page_path, sizeof(app->texpack_page_path), "%s",
             app->settings.title_packs[index].path);
    (void)player_texture_pack_inspect(app->texpack_page_path, key, &app->texpack_page_info);
}

/* After a title's pack changes: refreshes the page's cache when it holds that title or none, and
   leaves it alone while another title's page shows its own (a pick that completes after its page
   closed must not replace the open page's pack with a "Refused"). */
static void player_app_refresh_pack_page_if_shown(PlayerApp *app, const char *key) {
    if (!app->texpack_page_key[0] || strcmp(app->texpack_page_key, key) == 0)
        player_app_refresh_pack_page(app, key);
}

const PlayerTexturePackInfo *player_app_title_pack_info(const PlayerApp *app, int game_index) {
    char key[PLAYER_DISC_ID_KEY_LEN];
    if (!app || game_index < 0 || game_index >= app->game_count ||
        !player_disc_id_key(app->games[game_index].disc_id, key) ||
        strcmp(key, app->texpack_page_key) != 0 || !app->texpack_page_path[0]) {
        return NULL;
    }
    const char *now = player_settings_title_pack(&app->settings, key);
    return now && strcmp(now, app->texpack_page_path) == 0 ? &app->texpack_page_info : NULL;
}

bool player_app_set_title_pack(PlayerApp *app, int game_index, const char *path) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    PlayerTitlePlay entry;
    if (!title_play_entry(app, game_index, &entry)) return false;
    PlayerTexturePackInfo info;
    char message[512];
    if (!player_texture_pack_inspect(path, entry.key, &info)) {
        snprintf(message, sizeof(message),
                 "Nakagawa read the folder you chose as a texture pack and refused it: %s. Nothing "
                 "was changed. Choose the folder that holds the pack's textures.ini or its PNG "
                 "files.", info.error);
        player_app_set_error(app, "TEXTURE_PACK_REFUSED", "Texture pack not used", message,
                             "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY
                                                                    : app->active_view);
        return false;
    }
    if (!title_pack_store(&app->settings, entry.key, path)) {
        player_app_set_error(app, "TEXTURE_PACK_REFUSED", "Texture pack not used",
                             "Nakagawa keeps a texture pack for up to 256 games, and the folder "
                             "path must be shorter than 512 characters. Remove a pack from "
                             "another game, or move this one to a shorter path.",
                             "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY
                                                                    : app->active_view);
        return false;
    }
    /* Choosing a pack is the player turning it on for this game. */
    entry.part[PLAYER_PART_TEXPACK] = 1;
    if (!player_app_title_play_store(app, &entry)) return false;
    player_dev_log_add(app, "settings", "texture pack for %s: %s (%llu textures)", entry.key,
                       info.name, (unsigned long long)info.textures);
    maybe_persist_settings(app);
    player_app_refresh_pack_page_if_shown(app, entry.key);
    return true;
}

void player_app_clear_title_pack(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return;
    PlayerTitlePlay entry;
    if (!title_play_entry(app, game_index, &entry)) return;
    (void)title_pack_store(&app->settings, entry.key, NULL);
    entry.part[PLAYER_PART_TEXPACK] = -1;
    if (!player_app_title_play_store(app, &entry)) return;
    player_dev_log_add(app, "settings", "texture pack for %s removed", entry.key);
    maybe_persist_settings(app);
    player_app_refresh_pack_page_if_shown(app, entry.key);
}

bool player_ace_report_path(const char *user_root, const char *disc_id, char *out, size_t cap) {
    char key[PLAYER_DISC_ID_KEY_LEN];
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!user_root || !user_root[0] || !disc_id || !player_disc_id_key(disc_id, key)) return false;
    char sep = nk_platform_path_separator();
    int n = snprintf(out, cap, "%s%cace%c%s.json", user_root, sep, sep, key);
    if (n <= 0 || (size_t)n >= cap) { out[0] = '\0'; return false; }
    return true;
}

bool player_ace_last_session_line(const char *user_root, const char *disc_id, char *out,
                                  size_t cap) {
    char path[NK_MAX_PATH];
    char text[ACE_REPORT_MAX + 1u];
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!player_ace_report_path(user_root, disc_id, path, sizeof(path))) return false;
    /* The path is UTF-8, as every user-data path is (the narrow CRT misreads it). */
    FILE *f = nk_fopen_utf8(path, "rb");
    if (!f) return false;
    size_t len = fread(text, 1, sizeof(text) - 1u, f);
    fclose(f);
    /* The runtime writes fewer than ACE_REPORT_MAX bytes: a longer file is not its report. */
    if (len >= ACE_REPORT_MAX) return false;
    text[len] = '\0';
    NkJsonNode *root = nk_json_parse(text, len, NULL, 0);
    if (!root) return false;
    int64_t schema = 0, af = 0;
    bool ok = nk_json_get_int64(nk_json_obj_get(root, "schema"), &schema) && schema == 1;
    NkJsonNode *eff = nk_json_obj_get(root, "effective");
    NkJsonNode *rate = nk_json_obj_get(root, "rate");
    const char *dominant = rate ? nk_json_get_string(nk_json_obj_get(rate, "dominant")) : NULL;
    bool crisp = false;
    if (ok && eff) {
        (void)nk_json_get_int64(nk_json_obj_get(eff, "af"), &af);
        (void)nk_json_get_bool(nk_json_obj_get(eff, "text"), &crisp);
        char features[96] = "";
        if (af > 0) snprintf(features, sizeof(features), "%dx filtering", (int)af);
        if (crisp) {
            size_t used = strlen(features);
            snprintf(features + used, sizeof(features) - used, "%scrisp keyboard",
                     used ? ", " : "");
        }
        bool rated = dominant && (strcmp(dominant, "60 Hz") == 0 || strcmp(dominant, "30 Hz") == 0 ||
                                  strcmp(dominant, "20 Hz") == 0 || strcmp(dominant, "15 Hz") == 0);
        if (features[0] && rated) {
            snprintf(out, cap, "Last session: %s; the game ran at %s.", features, dominant);
        } else if (features[0]) {
            snprintf(out, cap, "Last session: %s.", features);
        } else if (rated) {
            snprintf(out, cap, "Last session: the game ran at %s.", dominant);
        }
    }
    nk_json_free(root);
    return out[0] != '\0';
}

void player_app_toggle_library_play_mode(PlayerApp *app) {
    if (!app) return;
    app->settings.enhanced.library = app->settings.enhanced.library == PLAYER_PLAY_ENHANCED
        ? PLAYER_PLAY_AUTHENTIC : PLAYER_PLAY_ENHANCED;
    player_dev_log_add(app, "settings", "library default: %s",
                       player_play_mode_name(app->settings.enhanced.library));
    maybe_persist_settings(app);
    player_app_select_package_variants(app);
}

void player_app_cycle_enhanced_part(PlayerApp *app, int part) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    if (!app || !info) return;
    /* The step starts from the value the page shows, the preset's where it sets the part.
       Editing such a part makes the preset Custom, as for a display row it sets, and Custom
       keeps the preset's other parts (graphics_preset_row_edited); a part no preset sets
       leaves the preset as it is. */
    const PlayerGraphicsPresetRow *row = player_graphics_preset_row(app->settings.graphics_preset);
    int index = enhanced_part_value_index(part, player_settings_library_part(&app->settings, part));
    int next = index < 0 ? 0 : (index + 1) % info->value_count;
    if (row && row->part[part] >= 0) graphics_preset_row_edited(app);
    app->settings.enhanced.part[part] = info->values[next];
    player_dev_log_add(app, "settings", "Enhanced %s for the library: %s", info->key,
                       info->words[next]);
    maybe_persist_settings(app);
    /* Wider culling selects the culling build for every title on Ace that follows it. */
    if (part == PLAYER_PART_CULL) player_app_select_package_variants(app);
}

bool player_app_ace_last_session(const PlayerApp *app, int game_index, char *out, size_t cap) {
    char user_root[NK_MAX_PATH];
    if (out && cap) out[0] = '\0';
    if (!app || game_index < 0 || game_index >= app->game_count ||
        !player_app_data_root(app, user_root, sizeof(user_root))) {
        return false;
    }
    return player_ace_last_session_line(user_root, app->games[game_index].disc_id, out, cap);
}

PlayerPlayMode player_app_title_play_mode(const PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return PLAYER_PLAY_LIBRARY;
    const PlayerTitlePlay *title =
        player_settings_title_play(&app->settings, app->games[game_index].disc_id);
    return title ? title->mode : PLAYER_PLAY_LIBRARY;
}

void player_app_cycle_title_play_mode(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return;
    PlayerTitlePlay entry;
    if (!title_play_entry(app, game_index, &entry)) return;
    /* Ace is offered only for a title with a usable package; a saved Ace whose package has
       gone is stepped past like the others. */
    bool ace = app->title_enhancements[game_index].available;
    entry.mode = entry.mode == PLAYER_PLAY_LIBRARY ? PLAYER_PLAY_AUTHENTIC
               : entry.mode == PLAYER_PLAY_AUTHENTIC ? PLAYER_PLAY_ENHANCED
               : entry.mode == PLAYER_PLAY_ENHANCED && ace ? PLAYER_PLAY_ACE
               : PLAYER_PLAY_LIBRARY;
    if (!player_app_title_play_store(app, &entry)) return;
    player_dev_log_add(app, "settings", "play mode for %s: %s", entry.key,
                       player_play_mode_name(entry.mode));
    maybe_persist_settings(app);
    /* Ace and Authentic turn 60 FPS game logic on and off, which selects the other variant. */
    player_app_title_play_changed(app, game_index);
}

int player_app_title_part(const PlayerApp *app, int game_index, int part) {
    if (!app || game_index < 0 || game_index >= app->game_count ||
        part < 0 || part >= PLAYER_PART_COUNT) {
        return -1;
    }
    const PlayerTitlePlay *title =
        player_settings_title_play(&app->settings, app->games[game_index].disc_id);
    return title ? title->part[part] : -1;
}

bool player_app_title_can_choose_short_waits(const PlayerApp *app, int game_index) {
    return app && game_index >= 0 && game_index < app->game_count &&
           player_app_title_play_mode(app, game_index) == PLAYER_PLAY_ACE &&
           app->title_enhancements[game_index].available;
}

void player_app_cycle_title_part(PlayerApp *app, int game_index, int part) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    if (!app || !info || game_index < 0 || game_index >= app->game_count) return;
    PlayerTitlePlay entry;
    if (!title_play_entry(app, game_index, &entry)) return;
    /* Library default, then each of the part's values in order, then the library's again. */
    int index = entry.part[part] < 0 ? -1 : enhanced_part_value_index(part, entry.part[part]);
    int next = index + 1;
    if (part == PLAYER_PART_LOAD && next < info->value_count &&
        info->values[next] == ACE_LOAD_FAST && !player_app_title_can_choose_short_waits(app, game_index)) {
        ++next;
    }
    entry.part[part] = next < info->value_count ? info->values[next] : -1;
    if (!player_app_title_play_store(app, &entry)) return;
    player_dev_log_add(app, "settings", "Enhanced %s for %s: %s", info->key, entry.key,
                       entry.part[part] < 0 ? "library default"
                                            : enhanced_part_word(part, entry.part[part]));
    /* A game's own value wins over the preset (player_play_resolve), so the preset stays. */
    maybe_persist_settings(app);
    if (part == PLAYER_PART_CULL) player_app_title_play_changed(app, game_index);
}

static bool player_app_enhanced_page_is_title(const PlayerApp *app);

void player_app_enhanced_page_set_part(PlayerApp *app, int part, int value_index) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    int title = player_app_enhanced_page_title(app);
    if (!app || !info || value_index < -1 || value_index >= info->value_count) return;
    if (title >= 0) {
        PlayerTitlePlay entry;
        int value = value_index < 0 ? -1 : info->values[value_index];
        if (part == PLAYER_PART_LOAD && value == ACE_LOAD_FAST &&
            !player_app_title_can_choose_short_waits(app, title)) return;
        if (!title_play_entry(app, title, &entry) || entry.part[part] == value) return;
        entry.part[part] = value;
        title_play_store(&app->settings, &entry);
        player_dev_log_add(app, "settings", "Enhanced %s for %s: %s", info->key, entry.key,
                           value_index < 0 ? "library default" : info->words[value_index]);
        maybe_persist_settings(app);
        if (part == PLAYER_PART_CULL) player_app_title_play_changed(app, title);
    } else if (player_app_enhanced_page_is_title(app)) {
        player_app_close_enhanced_page(app);
    } else {
        const PlayerGraphicsPresetRow *preset =
            player_graphics_preset_row(app->settings.graphics_preset);
        if (value_index < 0) return;
        int value = info->values[value_index];
        int effective_value = player_settings_library_part(&app->settings, part);
        if (effective_value == value) return;
        if (preset && preset->part[part] >= 0) graphics_preset_row_edited(app);
        app->settings.enhanced.part[part] = value;
        player_dev_log_add(app, "settings", "Enhanced %s for the library: %s", info->key,
                           info->words[value_index]);
        maybe_persist_settings(app);
        if (part == PLAYER_PART_CULL) player_app_select_package_variants(app);
    }
}

void player_app_open_title_enhanced(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return;
    /* The page holds the game by its disc, not by its place in the list. */
    char key[PLAYER_DISC_ID_KEY_LEN];
    if (!player_disc_id_key(app->games[game_index].disc_id, key)) return;
    player_app_set_view(app, VIEW_ACE_SETTINGS);
    memcpy(app->enhanced_page_disc, key, sizeof(key));
    player_app_refresh_pack_page(app, key);
}

/* The page is a title's (whether or not its game is still listed). */
static bool player_app_enhanced_page_is_title(const PlayerApp *app) {
    return app && app->active_view == VIEW_ACE_SETTINGS && app->enhanced_page_disc[0] != '\0';
}

int player_app_enhanced_page_title(const PlayerApp *app) {
    if (!player_app_enhanced_page_is_title(app)) return -1;
    for (int i = 0; i < app->game_count; i++) {
        char key[PLAYER_DISC_ID_KEY_LEN];
        if (player_disc_id_key(app->games[i].disc_id, key) &&
            strcmp(key, app->enhanced_page_disc) == 0) {
            return i;
        }
    }
    return -1;
}

void player_app_close_enhanced_page(PlayerApp *app) {
    if (!app) return;
    /* The title page is still the library's screen under Settings: the library view shows it
       again, with the Enhanced options button focused. */
    player_app_set_view(app, player_app_enhanced_page_is_title(app) ? VIEW_LIBRARY
                                                                    : VIEW_SETTINGS);
}

void player_app_close_enhanced_page_if_title_gone(PlayerApp *app) {
    if (player_app_enhanced_page_is_title(app) && player_app_enhanced_page_title(app) < 0) {
        player_app_close_enhanced_page(app);
    }
}

/* A title's page whose game is gone changes nothing: it closes, back to the library, and the
   press reaches neither another game nor the library's defaults. */
void player_app_enhanced_page_cycle_mode(PlayerApp *app) {
    int title = player_app_enhanced_page_title(app);
    if (title >= 0) player_app_cycle_title_play_mode(app, title);
    else if (player_app_enhanced_page_is_title(app)) player_app_close_enhanced_page(app);
    else player_app_toggle_library_play_mode(app);
}

void player_app_enhanced_page_set_mode(PlayerApp *app, int choice_index) {
    int title = player_app_enhanced_page_title(app);
    if (!app) return;
    if (title >= 0) {
        static const PlayerPlayMode modes[] = {
            PLAYER_PLAY_LIBRARY, PLAYER_PLAY_AUTHENTIC, PLAYER_PLAY_ENHANCED, PLAYER_PLAY_ACE
        };
        PlayerTitlePlay entry;
        if (choice_index < 0 || choice_index >= (int)(sizeof(modes) / sizeof(modes[0])) ||
            (modes[choice_index] == PLAYER_PLAY_ACE &&
             !app->title_enhancements[title].available) ||
            !title_play_entry(app, title, &entry) || entry.mode == modes[choice_index]) return;
        entry.mode = modes[choice_index];
        title_play_store(&app->settings, &entry);
        player_dev_log_add(app, "settings", "play mode for %s: %s", entry.key,
                           player_play_mode_name(entry.mode));
        maybe_persist_settings(app);
        player_app_title_play_changed(app, title);
    } else if (player_app_enhanced_page_is_title(app)) {
        player_app_close_enhanced_page(app);
    } else if (choice_index == 0 || choice_index == 1) {
        PlayerPlayMode mode = choice_index == 0 ? PLAYER_PLAY_AUTHENTIC : PLAYER_PLAY_ENHANCED;
        if (app->settings.enhanced.library == mode) return;
        app->settings.enhanced.library = mode;
        player_dev_log_add(app, "settings", "library default: %s", player_play_mode_name(mode));
        maybe_persist_settings(app);
        player_app_select_package_variants(app);
    }
}

bool player_app_set_enhanced_page_pack(PlayerApp *app, const char *path) {
    int title = player_app_enhanced_page_title(app);
    return title >= 0 && player_app_set_title_pack(app, title, path);
}

void player_app_begin_texpack_pick(PlayerApp *app) {
    int title = player_app_enhanced_page_title(app);
    if (title < 0) return;
    /* One dialog at a time: a second CHOOSE while one is open would retarget the first's pick. */
    if (app->texpack_pick_disc[0]) {
        player_dev_log_add(app, "settings", "texture pack folder dialog already open for %s",
                           app->texpack_pick_disc);
        return;
    }
    memcpy(app->texpack_pick_disc, app->enhanced_page_disc, sizeof(app->texpack_pick_disc));
    app->request_texpack_folder_picker = true;
}

bool player_app_take_texpack_pick(PlayerApp *app, const char *path) {
    if (!app || !app->texpack_pick_disc[0]) return false;
    int title = -1;
    for (int i = 0; i < app->game_count && title < 0; i++) {
        char key[PLAYER_DISC_ID_KEY_LEN];
        if (player_disc_id_key(app->games[i].disc_id, key) && strcmp(key, app->texpack_pick_disc) == 0)
            title = i;
    }
    if (title < 0) {
        player_dev_log_add(app, "settings", "texture pack picked for %s, which is no longer in the "
                           "library: not kept", app->texpack_pick_disc);
        app->texpack_pick_disc[0] = '\0';
        return false;
    }
    app->texpack_pick_disc[0] = '\0';
    return player_app_set_title_pack(app, title, path);
}

void player_app_cancel_texpack_pick(PlayerApp *app) {
    if (app) app->texpack_pick_disc[0] = '\0';
}

void player_app_clear_enhanced_page_pack(PlayerApp *app) {
    int title = player_app_enhanced_page_title(app);
    if (title >= 0) player_app_clear_title_pack(app, title);
}

void player_app_enhanced_page_cycle_part(PlayerApp *app, int part) {
    int title = player_app_enhanced_page_title(app);
    if (title >= 0) player_app_cycle_title_part(app, title, part);
    else if (player_app_enhanced_page_is_title(app)) player_app_close_enhanced_page(app);
    else player_app_cycle_enhanced_part(app, part);
}

void player_app_toggle_update_check_at_start(PlayerApp *app) {
    if (!app) return;
    app->settings.check_updates_at_start = !app->settings.check_updates_at_start;
    player_dev_log_add(app, "settings", "check for updates at start %s",
                       app->settings.check_updates_at_start ? "on" : "off");
    maybe_persist_settings(app);
}

void player_app_toggle_discord_presence(PlayerApp *app) {
    if (!app) return;
    /* Fail closed: without an application ID (or local pipes) the switch cannot turn on. */
    if (!app->settings.discord_presence && !nk_discord_available()) return;
    app->settings.discord_presence = !app->settings.discord_presence;
    player_dev_log_add(app, "settings", "Discord status %s",
                       app->settings.discord_presence ? "on" : "off");
    maybe_persist_settings(app);
}

void player_app_set_achievements_enabled(PlayerApp *app, bool enabled) {
    if (!app) return;
    if (enabled && !app->achievements_store_available) {
        snprintf(app->achievements_status, sizeof(app->achievements_status),
                 "Sign-in needs Windows Credential Manager, which this platform does not provide.");
        return;
    }
    if (app->settings.achievements_enabled == enabled) return;
    app->settings.achievements_enabled = enabled;
    snprintf(app->achievements_status, sizeof(app->achievements_status), "%s",
             enabled ? "Sign in to connect."
                     : "RetroAchievements is off.");
    player_dev_log_add(app, "settings", "RetroAchievements %s", enabled ? "on" : "off");
    maybe_persist_settings(app);
}

bool player_app_open_achievements_card(PlayerApp *app) {
    if (!app) return false;
    if (!app->achievements_store_available) {
        snprintf(app->achievements_status, sizeof(app->achievements_status),
                 "Sign-in needs Windows Credential Manager, which this platform does not provide.");
        return false;
    }
    if (app->settings.achievements_enabled) return false;
    player_dev_log_add(app, "settings", "RetroAchievements consent card opened");
    player_app_set_view(app, VIEW_ACHIEVEMENTS_CARD);
    return true;
}

bool player_app_achievements_card_agree(PlayerApp *app) {
    if (!app || app->active_view != VIEW_ACHIEVEMENTS_CARD) return false;
    player_app_set_view(app, VIEW_ONLINE_SETTINGS);
    app->achievements_preview = false;
    player_app_set_achievements_enabled(app, true);
    player_dev_log_add(app, "settings", "RetroAchievements consent card: AGREE AND TURN ON");
    return app->settings.achievements_enabled;
}

void player_app_achievements_card_not_now(PlayerApp *app) {
    if (!app) return;
    if (app->active_view == VIEW_ACHIEVEMENTS_CARD) {
        snprintf(app->achievements_status, sizeof(app->achievements_status),
                 "RetroAchievements was not turned on.");
        player_dev_log_add(app, "settings", "RetroAchievements consent card: NOT NOW");
    }
    player_app_set_view(app, VIEW_ONLINE_SETTINGS);
}

bool player_app_open_achievements_sign_in(PlayerApp *app) {
    if (!app) return false;
    if ((!app->settings.achievements_enabled && !app->achievements_preview) ||
        !app->achievements_store_available) {
        snprintf(app->achievements_status, sizeof(app->achievements_status),
                 "Turn RetroAchievements on first. Sign-in also needs Windows Credential "
                 "Manager.");
        return false;
    }
    player_app_set_view(app, VIEW_ACHIEVEMENTS_SIGN_IN);
    return true;
}

void player_app_close_achievements_sign_in(PlayerApp *app) {
    if (!app) return;
    if (app->active_view != VIEW_ACHIEVEMENTS_SIGN_IN) return;
    if (app->achievements_sign_in_pending) app->achievements_sign_in_abandoned = true;
    player_app_set_view(app, VIEW_ONLINE_SETTINGS);
}

static const char *achievements_block_reason(bool cheats, bool timing_package) {
    if (cheats)
        return "Cheats are on, and a changed game earns nothing.";
    if (timing_package)
        return "60 FPS game logic changes the game's speed, so it earns nothing.";
    return NULL;
}

const char *player_app_achievements_block(const PlayerApp *app, int game_index) {
    if (!app) return NULL;
    const bool timing = game_index >= 0 && game_index < app->game_count &&
                        player_game_has_timing_package(&app->games[game_index]);
    return achievements_block_reason(app->settings.cheats || app->cheats_session, timing);
}

const char *player_launch_achievements_block(const PlayerLaunchWork *work) {
    if (!work) return NULL;
    return achievements_block_reason(work->settings.cheats || work->cheats_session,
                                     player_game_has_timing_package(&work->game));
}

/* ---- RetroAchievements badge pictures (#1316) ------------------------------------------- */

size_t player_ach_badge_find(const PlayerAchBadgeSlot *slots, size_t slot_count,
                             const char *name, bool locked) {
    for (size_t i = 0u; slots && name && i < slot_count; i++) {
        if (slots[i].state != PLAYER_ACH_BADGE_FREE && slots[i].locked == locked &&
            strcmp(slots[i].name, name) == 0)
            return i;
    }
    return slot_count;
}

bool player_ach_badge_in_use(const PlayerAchievementRow *rows, size_t row_count,
                             const char *name, bool locked) {
    for (size_t i = 0u; rows && name && name[0] && i < row_count; i++) {
        if (strcmp(rows[i].badge_name, name) != 0) continue;
        /* A locked row uses both of its pictures; an unlocked row only its unlocked one. */
        if (!locked || !rows[i].unlocked) return true;
    }
    return false;
}

size_t player_ach_badges_release_unused(PlayerAchBadgeSlot *slots, size_t slot_count,
                                        const PlayerAchievementRow *rows, size_t row_count,
                                        bool *released) {
    size_t freed = 0u;
    for (size_t i = 0u; slots && i < slot_count; i++) {
        if (released) released[i] = false;
        if (slots[i].state == PLAYER_ACH_BADGE_FREE ||
            player_ach_badge_in_use(rows, row_count, slots[i].name, slots[i].locked))
            continue;
        memset(&slots[i], 0, sizeof slots[i]);
        if (released) released[i] = true;
        freed++;
    }
    return freed;
}

bool player_ach_badge_next(const PlayerAchievementRow *rows, size_t row_count,
                           const PlayerAchBadgeSlot *slots, size_t slot_count,
                           size_t *out_row, bool *out_locked) {
    for (int pass = 0; rows && pass < 2; pass++) {
        for (size_t i = 0u; i < row_count; i++) {
            const PlayerAchievementRow *row = &rows[i];
            const bool locked = pass == 0 ? !row->unlocked : false;
            if (!row->badge_name[0] || (pass == 1 && row->unlocked) ||
                player_ach_badge_find(slots, slot_count, row->badge_name, locked) < slot_count)
                continue;
            if (out_row) *out_row = i;
            if (out_locked) *out_locked = locked;
            return true;
        }
    }
    return false;
}

size_t player_ach_badge_free_slot(const PlayerAchBadgeSlot *slots, size_t slot_count) {
    for (size_t i = 0u; slots && i < slot_count; i++)
        if (slots[i].state == PLAYER_ACH_BADGE_FREE) return i;
    return slot_count;
}

static bool ach_badge_cache_join(char *out, size_t out_size, const char *dir, const char *file,
                                 const char *suffix) {
    const int n = snprintf(out, out_size, "%s%c%s%s", dir, nk_platform_path_separator(), file,
                           suffix);
    return n > 0 && (size_t)n < out_size;
}

static bool ach_badge_part_name(const char *name) {
    const size_t length = strlen(name);
    return length > 5u && strcmp(name + length - 5u, ".part") == 0;
}

typedef struct {
    const char *dir;
    size_t removed;
} AchBadgeCacheSweep;

static bool ach_badge_cache_sweep_file(const char *name, void *context) {
    AchBadgeCacheSweep *sweep = (AchBadgeCacheSweep *)context;
    char path[NK_MAX_PATH];
    if (ach_badge_part_name(name) && ach_badge_cache_join(path, sizeof path, sweep->dir, name, "") &&
        nk_remove_utf8(path) == 0)
        sweep->removed++;
    return true;
}

size_t player_ach_badge_cache_open(const char *dir) {
    AchBadgeCacheSweep sweep = {dir, 0u};
    if (!dir || !dir[0]) return 0u;
    (void)nk_platform_list_files(dir, ach_badge_cache_sweep_file, &sweep);
    return sweep.removed;
}

PlayerAchBadgeCacheRead player_ach_badge_cache_read(const char *dir, const char *file,
                                                    size_t max_bytes, PlayerAchBadgeCheck check,
                                                    void *context, uint8_t **out,
                                                    size_t *out_size) {
    char path[NK_MAX_PATH];
    if (out) *out = NULL;
    if (out_size) *out_size = 0u;
    if (!dir || !dir[0] || !file || !file[0] || !check || !out || !out_size || max_bytes == 0u ||
        !ach_badge_cache_join(path, sizeof path, dir, file, ""))
        return PLAYER_ACH_BADGE_CACHE_MISSING;
    FILE *stream = nk_fopen_utf8(path, "rb");
    if (!stream) return PLAYER_ACH_BADGE_CACHE_MISSING;
    uint8_t *bytes = (uint8_t *)malloc(max_bytes + 1u);
    const size_t size = bytes ? fread(bytes, 1u, max_bytes + 1u, stream) : 0u;
    const bool read_failed = !bytes || ferror(stream);
    fclose(stream);
    if (read_failed) {
        free(bytes);
        return PLAYER_ACH_BADGE_CACHE_MISSING;
    }
    if (size == 0u || size > max_bytes || !check(bytes, size, context)) {
        /* Cut short or damaged (a bad answer kept, or a write the power cut): it goes, and the
           picture is asked for again. */
        free(bytes);
        (void)nk_remove_utf8(path);
        return PLAYER_ACH_BADGE_CACHE_REMOVED;
    }
    *out = bytes;
    *out_size = size;
    return PLAYER_ACH_BADGE_CACHE_HIT;
}

static bool ach_badge_count_file(const char *name, void *context) {
    (void)name;
    ++*(size_t *)context;
    return true;
}

bool player_ach_badge_cache_write(const char *dir, const char *file, const uint8_t *bytes,
                                  size_t size, size_t max_files) {
    char path[NK_MAX_PATH];
    char temporary[NK_MAX_PATH];
    size_t files = 0u;
    if (!dir || !dir[0] || !file || !file[0] || !bytes || size == 0u ||
        !ach_badge_cache_join(path, sizeof path, dir, file, "") ||
        !ach_badge_cache_join(temporary, sizeof temporary, dir, file, ".part") ||
        !nk_platform_mkdir_p_private(dir) ||
        !nk_platform_list_files(dir, ach_badge_count_file, &files) || files >= max_files)
        return false;
    FILE *stream = nk_platform_fopen_private(temporary, "wb");
    if (!stream) return false;
    bool ok = fwrite(bytes, 1u, size, stream) == size;
    /* On the disk before the rename, so a power cut leaves the old file or the whole new one. */
    if (ok) ok = nk_platform_sync_file(stream);
    if (fclose(stream) != 0) ok = false;
    if (ok) ok = nk_rename_utf8(temporary, path) == 0;
    if (!ok) (void)nk_remove_utf8(temporary);
    return ok;
}

bool player_app_discord_activity(const PlayerApp *app, NkDiscordActivity *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!app || !out || !app->is_game_running) return false;
    PlayerPlayMode mode = app->running_play_mode == PLAYER_PLAY_ENHANCED ||
                                  app->running_play_mode == PLAYER_PLAY_ACE
                              ? app->running_play_mode
                              : PLAYER_PLAY_AUTHENTIC;
    return nk_discord_activity_make(out, app->running_title, player_play_mode_name(mode),
                                    app->running_start_ms);
}

void player_app_discord_tick(PlayerApp *app, uint64_t now_ms) {
    if (!app) return;
    if (!app->settings.discord_presence || !nk_discord_available()) {
        player_app_discord_shutdown(app);
        return;
    }
    if (!app->discord_ready) {
        nk_discord_client_init(&app->discord, NK_DISCORD_APPLICATION_ID, NULL, NULL);
        app->discord_ready = true;
    }
    NkDiscordActivity activity;
    bool show = player_app_discord_activity(app, &activity);
    nk_discord_client_update(&app->discord, show ? &activity : NULL, now_ms);
}

void player_app_discord_shutdown(PlayerApp *app) {
    if (!app || !app->discord_ready) return;
    nk_discord_client_shutdown(&app->discord);
}

void player_app_toggle_share_system_libraries(PlayerApp *app) {
    if (!app) return;
    app->settings.share_system_libraries = !app->settings.share_system_libraries;
    maybe_persist_settings(app);
}

void player_app_cycle_build_speed(PlayerApp *app) {
    if (!app) return;
    app->settings.build_speed = package_build_speed_next(app->settings.build_speed);
    player_dev_log_add(app, "settings", "build speed %s",
                       package_build_speed_key(app->settings.build_speed));
    maybe_persist_settings(app);
}

void player_app_set_online_mode(PlayerApp *app, bool on) {
    if (!app) return;
    app->settings.online_mode = on;
    player_dev_log_add(app, "settings", "online mode %s (this build makes no connection)",
                       on ? "on" : "off");
    maybe_persist_settings(app);
}

void player_app_toggle_online_feature(PlayerApp *app, int feature) {
    bool *field;
    if (!app) return;
    field = feature == 0 ? &app->settings.online_news
          : feature == 1 ? &app->settings.online_reports : NULL;
    if (!field) return;
    *field = !*field;
    maybe_persist_settings(app);
}

/* Online play (#1139). The consent card is the only way to turn it on: the settings are on
   only while online_play_consent names online_play_server, and only TURN ON on the card for
   that exact server writes it. */
bool player_app_online_play_consented(const PlayerSettings *settings) {
    return settings != NULL && settings->online_play && settings->online_play_consent[0] != '\0' &&
           strcmp(settings->online_play_consent, settings->online_play_server) == 0 &&
           nk_adhoc_relay_parse_server(settings->online_play_server, NULL, 0u, NULL, NULL);
}

/* While a game runs, turning Online play off creates the file the runtime watches
   (SR_ADHOC_OFF_FILE, nk_launch_adhoc_off_path): every relay connection ends. A file that
   cannot be made is said on the page, as the connection then lasts until the game ends. */
static bool player_online_play_end_running(PlayerApp *app) {
    char off_path[MAX_PATH_LEN + 32u];
    FILE *f;
    if (!nk_launch_adhoc_off_path(app->boot_event_file_path, off_path, sizeof(off_path))) {
        return false;
    }
    f = nk_platform_fopen_private(off_path, "wb");
    if (!f) return false;
    if (fputs("online play turned off in the launcher\n", f) < 0) {
        (void)fclose(f);
        return false;
    }
    return fclose(f) == 0;
}

/* A turn-off file left from an earlier run with the same boot event path would end the
   next run's connection: it is removed before each launch. One that cannot be removed leaves
   that run's Online play off, which is said in the developer log. */
static void player_online_play_clear_off_file(PlayerApp *app) {
    char off_path[MAX_PATH_LEN + 32u];
    if (!app || !nk_launch_adhoc_off_path(app->boot_event_file_path, off_path, sizeof(off_path))) {
        return;
    }
    if (nk_remove_utf8(off_path) != 0 && !nk_platform_path_missing(off_path)) {
        player_dev_log_add(app, "settings", "online play turn-off file could not be removed: %s",
                           off_path);
    }
}

void player_app_set_online_play(PlayerApp *app, bool on) {
    if (!app) return;
    if (on) {
        /* The switch never turns Online play on by itself: it opens the card. */
        (void)player_app_open_online_play_card(app, app->settings.online_play_server);
        return;
    }
    app->settings.online_play = false;
    app->settings.online_play_consent[0] = '\0';
    app->online_play_card_server[0] = '\0';
    if (app->is_game_running) {
        if (player_online_play_end_running(app)) {
            snprintf(app->online_play_notice, sizeof(app->online_play_notice), "%s",
                     "Online play is off. The running game's connection has ended.");
        } else {
            snprintf(app->online_play_notice, sizeof(app->online_play_notice), "%s",
                     "Online play is off from the next game. The running game could not be told, "
                     "so its connection lasts until it closes.");
        }
    } else {
        snprintf(app->online_play_notice, sizeof(app->online_play_notice), "%s",
                 "Online play is off. Nothing connects.");
    }
    player_dev_log_add(app, "settings", "online play off (%s)", app->online_play_notice);
    maybe_persist_settings(app);
}

bool player_app_open_online_play_card(PlayerApp *app, const char *server) {
    if (!app) return false;
    if (!server || !server[0] || strlen(server) >= sizeof(app->online_play_card_server) ||
        !nk_adhoc_relay_parse_server(server, NULL, 0u, NULL, NULL)) {
        /* Refused by name; the server in use and its consent stay as they were. */
        const char *why = nk_adhoc_relay_server_problem(server);
        snprintf(app->online_play_notice, sizeof(app->online_play_notice),
                 "That server address was not used: %s. Online play was not changed.",
                 why ? why : "it is not host, host:lobby_port or host:lobby_port,data_port");
        player_dev_log_add(app, "settings", "online play card refused a server address: %s",
                           why ? why : "invalid");
        return false;
    }
    snprintf(app->online_play_card_server, sizeof(app->online_play_card_server), "%s", server);
    player_dev_log_add(app, "settings", "online play consent card opened for %s", server);
    player_app_set_view(app, VIEW_ONLINE_PLAY_CARD);
    return true;
}

bool player_app_online_play_turn_on(PlayerApp *app) {
    if (!app || !app->online_play_card_server[0] ||
        !nk_adhoc_relay_parse_server(app->online_play_card_server, NULL, 0u, NULL, NULL)) {
        return false;
    }
    snprintf(app->settings.online_play_server, sizeof(app->settings.online_play_server), "%s",
             app->online_play_card_server);
    snprintf(app->settings.online_play_consent, sizeof(app->settings.online_play_consent), "%s",
             app->online_play_card_server);
    app->settings.online_play = true;
    app->online_play_card_server[0] = '\0';
    snprintf(app->online_play_notice, sizeof(app->online_play_notice),
             app->is_game_running ? "Online play is on with %s from the next game you start."
                                  : "Online play is on with %s. It connects when a game uses "
                                    "ad hoc play.",
             app->settings.online_play_server);
    player_dev_log_add(app, "settings", "online play on: TURN ON for %s",
                       app->settings.online_play_server);
    maybe_persist_settings(app);
    player_app_set_view(app, VIEW_ONLINE_PLAY_SETTINGS);
    return true;
}

void player_app_online_play_not_now(PlayerApp *app) {
    if (!app) return;
    app->online_play_card_server[0] = '\0';
    player_dev_log_add(app, "settings", "online play consent card: NOT NOW");
    player_app_set_view(app, VIEW_ONLINE_PLAY_SETTINGS);
}

bool player_app_set_online_play_port_offset(PlayerApp *app, const char *text) {
    uint32_t value = 0u;
    size_t len;
    if (!app || !text) return false;
    len = strlen(text);
    if (len == 0u || len > 5u) goto refused;
    for (size_t i = 0u; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9') goto refused;
        value = value * 10u + (uint32_t)(text[i] - '0');
    }
    if (value > 65535u) goto refused;
    app->settings.online_play_port_offset = value;
    snprintf(app->online_play_notice, sizeof(app->online_play_notice),
             "Port offset %u from the next game you start.", (unsigned)value);
    player_dev_log_add(app, "settings", "online play port offset %u", (unsigned)value);
    maybe_persist_settings(app);
    return true;
refused:
    player_dev_log_add(app, "settings", "online play port offset refused: not 0 to 65535");
    return false;
}

void player_app_set_developer_mode(PlayerApp *app, bool on) {
    if (!app) return;
    app->settings.developer_mode = on;
    if (!on) app->dev_log.inspect_layout = false;
    player_dev_log_add(app, "settings", "developer mode %s", on ? "on" : "off");
    if (!on && app->active_view == VIEW_DEVELOPER_LOG) player_app_close_developer_log(app);
    maybe_persist_settings(app);
}

/* ---- Developer log ---------------------------------------------------------------- */

static bool player_dev_log_char_eq(char a, char b) {
    return nk_platform_path_chars_equal(a, b);
}

static size_t player_dev_log_match(const char *at, const char *needle) {
    size_t n = 0;
    while (needle[n] != '\0') {
        if (at[n] == '\0' || !player_dev_log_char_eq(at[n], needle[n])) return 0;
        ++n;
    }
    return n;
}

static bool player_dev_log_word_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.';
}

bool player_dev_log_redact(const char *in, const char *profile, const char *user,
                           char *out, size_t out_size) {
    size_t used = 0;
    bool fits = true;
    size_t profile_len = profile ? strlen(profile) : 0;
    size_t user_len = user ? strlen(user) : 0;
    const char *p = in ? in : "";
    if (!out || out_size == 0) return false;
    /* A trailing separator on the profile path would stop a match at the end
       of a line; trim it. */
    while (profile_len > 0 && (profile[profile_len - 1] == '\\' || profile[profile_len - 1] == '/')) {
        --profile_len;
    }
    while (*p != '\0') {
        const char *put = NULL;
        size_t skip = 0;
        /* The profile folder as whole path components only: a profile that is the start
           of another folder's name (a profile folder "Al" beside a folder "Alice") is not it
           (player_display_home_matches; audit 2026-11-17). */
        if (profile_len >= 3 && player_display_home_matches(p, profile, profile_len)) {
            skip = profile_len;
            put = "%USERPROFILE%";
        }
        /* A name of two letters or more is replaced as a whole word: text meant for a public
           report must not show it (AGENTS.md section 5). A single letter is left, so the
           words "a" and "I" stay. */
        if (put == NULL && user_len >= 2 &&
            (p == (in ? in : "") || !player_dev_log_word_char(p[-1]))) {
            skip = player_dev_log_match(p, user);
            if (skip > 0 && !player_dev_log_word_char(p[skip])) {
                put = "<user>";
            } else {
                skip = 0;
            }
        }
        if (put != NULL) {
            size_t len = strlen(put);
            if (used + len >= out_size) { fits = false; break; }
            memcpy(out + used, put, len);
            used += len;
            p += skip;
        } else {
            if (used + 1 >= out_size) { fits = false; break; }
            out[used++] = *p++;
        }
    }
    out[used] = '\0';
    return fits;
}

/* The profile folder and user name the redaction takes out, read in UTF-8 as the text it
   searches is (player_user_env_utf8), into the caller's buffers; NULL for one unset. */
typedef struct {
    char profile[MAX_PATH_LEN];
    char user[256];
} PlayerUserIdentity;

static void player_dev_log_identity(PlayerUserIdentity *identity, const char **profile,
                                    const char **user) {
    player_user_env_utf8(true, identity->profile, sizeof(identity->profile));
    player_user_env_utf8(false, identity->user, sizeof(identity->user));
    *profile = identity->profile[0] ? identity->profile : NULL;
    *user = identity->user[0] ? identity->user : NULL;
}

void player_dev_log_add(PlayerApp *app, const char *source, const char *fmt, ...) {
    char raw[PLAYER_DEV_LOG_LINE_MAX * 2];
    char text[PLAYER_DEV_LOG_LINE_MAX * 2];
    const char *profile = NULL;
    const char *user = NULL;
    size_t slot;
    int written;
    va_list args;
    if (!app || !fmt) return;
    if (app->dev_log.head >= PLAYER_DEV_LOG_LINES || app->dev_log.count > PLAYER_DEV_LOG_LINES) {
        app->dev_log.head = 0;
        app->dev_log.count = 0;
    }
    written = snprintf(raw, sizeof(raw), "[%s] ", source && source[0] ? source : "player");
    if (written < 0 || (size_t)written >= sizeof(raw)) return;
    va_start(args, fmt);
    (void)vsnprintf(raw + written, sizeof(raw) - (size_t)written, fmt, args);
    va_end(args);
    for (char *c = raw; *c; ++c) {
        if (*c == '\r' || *c == '\n' || *c == '\t') *c = ' ';
    }
    PlayerUserIdentity identity;
    player_dev_log_identity(&identity, &profile, &user);
    (void)player_dev_log_redact(raw, profile, user, text, sizeof(text));
    if (app->dev_log.count < PLAYER_DEV_LOG_LINES) {
        slot = (app->dev_log.head + app->dev_log.count) % PLAYER_DEV_LOG_LINES;
        ++app->dev_log.count;
    } else {
        slot = app->dev_log.head;
        app->dev_log.head = (app->dev_log.head + 1u) % PLAYER_DEV_LOG_LINES;
    }
    {
        /* Truncate on a character boundary, never inside a UTF-8 sequence. */
        size_t len = strlen(text);
        if (len >= PLAYER_DEV_LOG_LINE_MAX) {
            len = PLAYER_DEV_LOG_LINE_MAX - 1u;
            while (len > 0 && ((unsigned char)text[len] & 0xC0u) == 0x80u) --len;
        }
        memcpy(app->dev_log.lines[slot], text, len);
        app->dev_log.lines[slot][len] = 0;
    }
}

size_t player_dev_log_count(const PlayerApp *app) {
    return app ? app->dev_log.count : 0u;
}

const char *player_dev_log_line(const PlayerApp *app, size_t index) {
    if (!app || index >= app->dev_log.count) return "";
    return app->dev_log.lines[(app->dev_log.head + index) % PLAYER_DEV_LOG_LINES];
}

size_t player_dev_log_text(const PlayerApp *app, char *out, size_t out_size) {
    size_t used = 0;
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    for (size_t i = 0; app && i < app->dev_log.count; ++i) {
        const char *line = player_dev_log_line(app, i);
        size_t len = strlen(line);
        if (used + len + 2 > out_size) break;
        memcpy(out + used, line, len);
        used += len;
        out[used++] = '\n';
        out[used] = '\0';
    }
    return used;
}

bool player_dev_log_save(PlayerApp *app) {
    static char text[PLAYER_DEV_LOG_LINES * PLAYER_DEV_LOG_LINE_MAX + 1];
    char dir[MAX_PATH_LEN];
    char path[MAX_PATH_LEN];
    const char *profile = NULL;
    const char *user = NULL;
    FILE *file;
    size_t used;
    bool ok;
    if (!app) return false;
    if (!nk_platform_get_path(NK_PATH_LOGS, dir, sizeof(dir)) || !nk_platform_mkdir_p(dir) ||
        snprintf(path, sizeof(path), "%s%cdeveloper-log.txt", dir,
                 nk_platform_path_separator()) >= (int)sizeof(path)) {
        snprintf(app->dev_log.notice, sizeof(app->dev_log.notice),
                 "The logs folder could not be opened.");
        return false;
    }
    used = player_dev_log_text(app, text, sizeof(text));
    file = nk_fopen_utf8(path, "wb");
    ok = file != NULL && fwrite(text, 1, used, file) == used;
    if (file && fclose(file) != 0) ok = false;
    if (ok) {
        char shown[sizeof(app->dev_log.notice)];
        PlayerUserIdentity identity;
        player_dev_log_identity(&identity, &profile, &user);
        (void)player_dev_log_redact(path, profile, user, shown, sizeof(shown));
        snprintf(app->dev_log.notice, sizeof(app->dev_log.notice), "Saved to %.200s", shown);
    } else {
        snprintf(app->dev_log.notice, sizeof(app->dev_log.notice),
                 "The developer log could not be saved.");
    }
    return ok;
}

bool player_app_open_developer_log(PlayerApp *app) {
    if (!app || !app->settings.developer_mode) return false;
    if (app->active_view != VIEW_DEVELOPER_LOG) {
        app->dev_log.return_view = app->active_view;
        app->dev_log.notice[0] = '\0';
        app->active_view = VIEW_DEVELOPER_LOG;
    }
    return true;
}

void player_app_close_developer_log(PlayerApp *app) {
    if (!app || app->active_view != VIEW_DEVELOPER_LOG) return;
    app->active_view = app->dev_log.return_view == VIEW_DEVELOPER_LOG ? VIEW_LIBRARY
                                                                       : app->dev_log.return_view;
}

void player_app_adjust_volume(PlayerApp *app, int delta) {
    if (!app) return;
    int volume = app->settings.master_volume + delta;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    app->settings.master_volume = volume;
    maybe_persist_settings(app);
}

void player_app_adjust_save_backup_keep(PlayerApp *app, int delta) {
    if (!app) return;
    int keep = app->settings.save_backup_keep + delta;
    if (keep < 0 || keep > PLAYER_SAVE_BACKUP_KEEP_MAX) return;
    app->settings.save_backup_keep = keep;
    maybe_persist_settings(app);
}

void player_app_adjust_launcher_music_volume(PlayerApp *app, int delta) {
    if (!app) return;
    int volume = app->settings.launcher_music_volume + delta;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    app->settings.launcher_music_volume = volume;
    maybe_persist_settings(app);
}

static bool player_library_uses_import(const PlayerApp *app, const char *path,
                                       const GameRecord *except) {
    for (int i = 0; i < app->library.count; ++i) {
        const NkGameEntry *entry = &app->library.entries[i];
        if (except && strcmp(except->disc_id, entry->disc_id) == 0 &&
            strcmp(except->iso_path, entry->iso_path) == 0) continue;
        if (player_stage_same_import_path(path, entry->iso_path) ||
            player_stage_same_import_path(path, entry->source_image_path)) return true;
    }
    return false;
}

static void player_remove_unused_import(PlayerApp *app, const char *path) {
    if (!player_stage_path_is_imported_disc(path) || player_library_uses_import(app, path, NULL)) return;
    if (!player_stage_remove_imported_disc(path)) {
        player_dev_log_add(app, "import", "The imported disc copy could not be deleted.");
    }
}

bool player_app_remove_game(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    const char *disc_id = app->games[game_index].disc_id;
    if (!disc_id || disc_id[0] == '\0') return false;
    if (player_game_is_showcase(&app->games[game_index])) return false;
    /* The card's own image: two images can share a disc ID, and the disc ID
     * alone could take the other. Its hash names it when it has one, wherever
     * it is now; an unhashed card is named by its file (one file holds one
     * image), even beside another image not hashed yet. */
    char sha1[sizeof(app->games[game_index].content_sha1)];
    char iso[sizeof(app->games[game_index].iso_path)];
    snprintf(sha1, sizeof(sha1), "%s", app->games[game_index].content_sha1);
    snprintf(iso, sizeof(iso), "%s", app->games[game_index].iso_path);
    char source[sizeof(app->games[game_index].source_image_path)];
    snprintf(source, sizeof(source), "%s", app->games[game_index].source_image_path);
    /* Delete only our import, and only after the library accepts removal. */
    bool by_file = !sha1[0] && iso[0];
    /* As for an add: a removal the file did not take is undone in memory too,
       so the card stays while library.json keeps the title (audit 2026-11-17). */
    NkLibrary *before = (NkLibrary *)malloc(sizeof(*before));
    if (!before) return false;
    memcpy(before, &app->library, sizeof(*before));
    NkResult removed = by_file ? nk_library_remove_by_file(&app->library, disc_id, iso)
                               : nk_library_remove_by_key(&app->library, disc_id, sha1);
    if (removed != NK_OK) {
        free(before);
        return false;
    }
    /* Under the library lock, from what the file holds now (#1768). */
    NkResult committed = by_file
        ? nk_library_commit_remove_by_file(&app->library, disc_id, iso, NULL)
        : nk_library_commit_remove_by_key(&app->library, disc_id, sha1, NULL);
    if (committed != NK_OK) {
        player_library_restore(&app->library, before);
        free(before);
        player_app_sync_library(app);
        return false;
    }
    free(before);
    player_remove_unused_import(app, iso);
    if (!player_stage_same_import_path(iso, source)) player_remove_unused_import(app, source);
    player_app_sync_library(app);
    if (app->game_count <= 0) {
        app->selected_game_index = -1;
    } else {
        if (app->selected_game_index >= app->game_count) {
            app->selected_game_index = app->game_count - 1;
        }
    }
    return true;
}

/* The first length bytes of disc_id as a disc ID that fits the ID buffer: ASCII letters,
   digits, '-' and '_' only, so it can never name a parent, a separator or a drive. The one
   rule for removal, the rebuild queue and the launch title value (audit 2026-11-17). */
static bool player_disc_id_text_ok(const char *disc_id, size_t length) {
    if (!disc_id || length == 0u || length >= NK_MAX_DISC_ID_LEN) return false;
    for (size_t i = 0u; i < length; ++i) {
        char c = disc_id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

/* A disc ID used as a folder name. */
static bool player_removal_disc_id_ok(const char *disc_id) {
    return disc_id && player_disc_id_text_ok(disc_id, strlen(disc_id));
}

bool player_app_logs_dir(char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    return nk_platform_get_path(NK_PATH_LOGS, out, out_size) && nk_platform_mkdir_p(out);
}

const char *player_app_removal_blocker(const PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return "The game is not in the library.";
    const GameRecord *game = &app->games[game_index];
    if (player_game_is_showcase(game)) return "Showcase demos come with Nakagawa and stay in the library.";
    if (!player_removal_disc_id_ok(game->disc_id)) return "This game's disc ID cannot name a folder.";
    if (app->is_game_running || app->launch_pending) return "Stop the game first.";
    if (app->build_session.is_building) return "Wait for the package build to finish first.";
    if (app->wizard.is_extracting) return "Wait for the disc copy to finish first.";
    return NULL;
}

/* Which opt-in group a removal path belongs to: none (it always goes), the saves, or the
   disc copy and decrypted files. */
typedef enum {
    PLAYER_REMOVAL_ALWAYS = 0,
    PLAYER_REMOVAL_SAVES,
    PLAYER_REMOVAL_DISC_COPY
} PlayerRemovalGroup;

static bool player_removal_add(PlayerRemovalPlan *plan, PlayerRemovalKind kind,
                               PlayerRemovalGroup group, const char *keep_child,
                               const char *root, const char *a, const char *b, const char *c) {
    bool saves = group == PLAYER_REMOVAL_SAVES;
    if (plan->path_count >= PLAYER_REMOVAL_PATH_CAP || !root || !root[0]) return false;
    PlayerRemovalPath *entry = &plan->paths[plan->path_count];
    char sep = nk_platform_path_separator();
    int n;
    if (c) {
        n = snprintf(entry->path, sizeof(entry->path), "%s%c%s%c%s%c%s", root, sep, a, sep, b,
                     sep, c);
    } else if (b) {
        n = snprintf(entry->path, sizeof(entry->path), "%s%c%s%c%s", root, sep, a, sep, b);
    } else {
        n = snprintf(entry->path, sizeof(entry->path), "%s%c%s", root, sep, a);
    }
    if (n <= 0 || (size_t)n >= sizeof(entry->path)) return false;
    if (nk_platform_path_missing(entry->path)) return true;
    snprintf(entry->keep_child, sizeof(entry->keep_child), "%s", keep_child ? keep_child : "");
    entry->kind = kind;
    entry->saves = saves;
    entry->disc_copy = group == PLAYER_REMOVAL_DISC_COPY;
    entry->bytes = 0;
    if (!nk_platform_tree_size(entry->path, keep_child, &entry->bytes)) entry->bytes = 0;
    plan->path_count++;
    if (saves) {
        plan->has_saves = true;
        plan->saves_bytes += entry->bytes;
    } else if (entry->disc_copy) {
        plan->has_disc_copy = true;
        plan->disc_copy_bytes += entry->bytes;
    } else {
        plan->kind_present[kind] = true;
        plan->kind_bytes[kind] += entry->bytes;
    }
    return true;
}

/* Lists packages/ for one title's enhanced builds: the folders named prefix
   ("<DISC>-enhanced-") and a valid variant. */
typedef struct {
    PlayerRemovalPlan *plan;
    const char *build_root;
    char prefix[NK_MAX_DISC_ID_LEN + 16];
    size_t prefix_length;
    bool ok;
} PlayerRemovalVariantScan;

static bool player_removal_variant_entry(const char *name, bool is_dir, void *ctx) {
    PlayerRemovalVariantScan *scan = (PlayerRemovalVariantScan *)ctx;
    if (!is_dir || strncmp(name, scan->prefix, scan->prefix_length) != 0 ||
        !nk_title_manifest_enhancement_variant_valid(name + scan->prefix_length)) {
        return true;
    }
    scan->ok = player_removal_add(scan->plan, PLAYER_REMOVAL_PACKAGE, PLAYER_REMOVAL_ALWAYS,
                                  NULL, scan->build_root, "packages", name, NULL) && scan->ok;
    return true;
}

bool player_app_plan_game_removal(const PlayerApp *app, int game_index,
                                  PlayerRemovalPlan *plan) {
    if (!plan) return false;
    memset(plan, 0, sizeof(*plan));
    if (player_app_removal_blocker(app, game_index) != NULL) return false;
    const char *disc = app->games[game_index].disc_id;
    snprintf(plan->disc_id, sizeof(plan->disc_id), "%s", disc);
    const GameRecord *game = &app->games[game_index];
    const char *imports[] = { game->iso_path, game->source_image_path };
    for (size_t i = 0; i < sizeof(imports) / sizeof(imports[0]); i++) {
        if (i > 0 && player_stage_same_import_path(imports[0], imports[i])) continue;
        if (player_stage_path_is_imported_disc(imports[i]) &&
            !player_library_uses_import(app, imports[i], game)) {
            snprintf(plan->imported_discs[i], sizeof(plan->imported_discs[i]), "%s", imports[i]);
        }
    }
    /* Every folder below is the disc ID's. Another image with it (a retail
       disc beside its fan translation) uses them and the saves, so they stay. */
    for (int i = 0; i < app->game_count; i++) {
        if (i != game_index && strcmp(app->games[i].disc_id, disc) == 0) {
            plan->files_shared = true;
            return true;
        }
    }
    /* The build writes under the runtime root when one is set; disc copies
       and saves always live in the per-user directories. */
    char build_root[NK_MAX_PATH];
    char data_root[NK_MAX_PATH];
    char saves_root[NK_MAX_PATH];
    bool have_build = player_app_data_root(app, build_root, sizeof(build_root));
    bool have_data = nk_platform_get_app_data_dir(data_root, sizeof(data_root));
    bool have_saves = nk_platform_get_path(NK_PATH_SAVES, saves_root, sizeof(saves_root));
    bool ok = true;
    if (have_build) {
        ok = player_removal_add(plan, PLAYER_REMOVAL_PACKAGE, PLAYER_REMOVAL_ALWAYS, NULL,
                                build_root, "packages", disc, NULL) && ok;
        /* Every enhanced build of the title: the timing, culling and timing+culling
           variants, and one left from a package since removed or replaced. Each is a
           packages/<DISC>-enhanced-<variant> folder (nk_title_manifest_package_dir_name),
           so the folder is listed rather than the variants the title offers now, which
           left the culling builds behind (audit 2026-11-17). */
        /* A disc ID that is not a PSP one (a homebrew key) has no enhanced build. */
        char packages_dir[NK_MAX_PATH];
        PlayerRemovalVariantScan scan = {plan, build_root, "", 0u, true};
        int n = snprintf(packages_dir, sizeof(packages_dir), "%s%cpackages", build_root,
                         nk_platform_path_separator());
        if (n <= 0 || (size_t)n >= sizeof(packages_dir)) {
            ok = false;
        } else if (nk_title_manifest_package_dir_name(disc, NULL, scan.prefix,
                                                      sizeof(scan.prefix))) {
            size_t used = strlen(scan.prefix);
            snprintf(scan.prefix + used, sizeof(scan.prefix) - used, "-enhanced-");
            scan.prefix_length = strlen(scan.prefix);
            if (nk_platform_dir_exists(packages_dir) &&
                !nk_platform_list_dir(packages_dir, player_removal_variant_entry, &scan)) {
                ok = false;
            }
            ok = scan.ok && ok;
        }
        ok = player_removal_add(plan, PLAYER_REMOVAL_BUILD_CACHE, PLAYER_REMOVAL_ALWAYS, NULL,
                                build_root, "cache", "packages", disc) && ok;
        ok = player_removal_add(plan, PLAYER_REMOVAL_BUILD_CACHE, PLAYER_REMOVAL_ALWAYS, NULL,
                                build_root, "cache", "bringup", disc) && ok;
        ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_ALWAYS, NULL,
                                build_root, "experimental", disc, NULL) && ok;
        /* Opt-in (#2003): the decrypted files the disc check wrote, in the folder where a
           user may also put their own (docs/SETUP.md, per-title decrypted input folder). */
        ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_DISC_COPY, NULL,
                                build_root, "titles", disc, "decrypted") && ok;
    }
    if (have_data) {
        /* The extracted disc files keep their Memory Stick folder, the saves
           of a game started from them, unless the saves go too. */
        ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_ALWAYS,
                                "memstick", data_root, "games", disc, NULL) && ok;
        ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_SAVES, NULL,
                                data_root, "games", disc, "memstick") && ok;
        /* Opt-in (#2003): the disc image Nakagawa expanded from a compressed image or
           converted from a PSN download (nk_disc_expand.c, <data>/discs/<ID>). The shared
           discs/expanded references only point at it; a missing image is expanded again. */
        ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_DISC_COPY, NULL,
                                data_root, "discs", disc, NULL) && ok;
        /* A disc copy that stopped part way leaves these beside it. */
        char staging[NK_MAX_DISC_ID_LEN + 24];
        snprintf(staging, sizeof(staging), ".staging_%s", disc);
        ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_ALWAYS, NULL,
                                data_root, "games", staging, NULL) && ok;
        snprintf(staging, sizeof(staging), ".staging_%s.retired", disc);
        ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_ALWAYS, NULL,
                                data_root, "games", staging, NULL) && ok;
    }
    if (have_saves) {
        PlayerSaveUnitSummary units;
        (void)player_app_list_save_units(app, game_index, NULL, 0u, &units);
        if (units.place == PLAYER_SAVES_SHARED_STICK) {
            /* On a READY shared stick (#2744) the old per-game folder is only read and stays;
               the saves that go are the game's own units on the stick. A stick whose units
               cannot be read offers none: its saves stay. */
            if (units.unit_count > 0u && !units.problem[0]) {
                plan->has_saves = true;
                plan->saves_bytes += units.own_bytes;
            }
        } else {
            ok = player_removal_add(plan, PLAYER_REMOVAL_EXTRACTED, PLAYER_REMOVAL_SAVES, NULL,
                                    saves_root, disc, NULL, NULL) && ok;
        }
    }
    return ok;
}

/* The library file this library writes (nk_library_commit_entry's rule). */
static bool player_library_file_path(const PlayerApp *app, char *out, size_t out_size) {
    if (app->library.library_path[0]) {
        return snprintf(out, out_size, "%s", app->library.library_path) < (int)out_size;
    }
    char data[NK_MAX_PATH];
    if (!nk_platform_get_path(NK_PATH_DATA, data, sizeof(data))) return false;
    int written = snprintf(out, out_size, "%s%clibrary.json", data, nk_platform_path_separator());
    return written > 0 && (size_t)written < out_size;
}

typedef enum {
    PLAYER_LIBRARY_FILE_NO_OTHER_IMAGE = 0,
    PLAYER_LIBRARY_FILE_OTHER_IMAGE,     /* the folders are its too */
    PLAYER_LIBRARY_FILE_UNREADABLE,      /* can't tell: nothing may be deleted */
    PLAYER_LIBRARY_FILE_NEW_GAME         /* a game this window does not list (#2744) */
} PlayerLibraryFileImages;

static bool player_app_lists_disc_id(const PlayerApp *app, const char *disc_id) {
    if (!app) return true; /* the caller asks about the card's disc ID only */
    for (int i = 0; i < app->game_count; i++) {
        if (strcmp(app->games[i].disc_id, disc_id) == 0) return true;
    }
    return false;
}

/* Whether the library file holds an image of the card's disc ID other than the
   card's own: another player or a bring-up may have added one since this
   library was read, or hashed the card's file in place to other bytes. A file
   that can't be read (damaged, or a newer player's) can't say. Failing that,
   whether it holds a game of another disc ID that this window does not list:
   the shared stick's owners were worked out without it (NEW_GAME; app NULL skips
   this). */
static PlayerLibraryFileImages player_library_file_other_image(const PlayerApp *app,
                                                               const GameRecord *game,
                                                               const char *path) {
    NkLibrary *disk = (NkLibrary *)malloc(sizeof(*disk));
    if (!disk) return PLAYER_LIBRARY_FILE_UNREADABLE;
    PlayerLibraryFileImages found = PLAYER_LIBRARY_FILE_NO_OTHER_IMAGE;
    if (nk_library_load(disk, path) != NK_OK) {
        found = PLAYER_LIBRARY_FILE_UNREADABLE;
    } else {
        for (int i = 0; i < disk->count; i++) {
            const NkGameEntry *record = &disk->entries[i];
            if (strcmp(record->disc_id, game->disc_id) != 0) {
                if (!player_app_lists_disc_id(app, record->disc_id))
                    found = PLAYER_LIBRARY_FILE_NEW_GAME;
                continue;
            }
            /* The card's own record names its file and the same bytes: both
               unhashed or both one hash. A record hashed while the card isn't
               (or the other way) may be other bytes, so its folders stay. */
            bool same_file = strcmp(record->iso_path, game->iso_path) == 0;
            bool same_bytes = strcmp(record->content_sha1, game->content_sha1) == 0;
            if (!same_file || !same_bytes) {
                found = PLAYER_LIBRARY_FILE_OTHER_IMAGE;
                break;
            }
        }
    }
    free(disk);
    return found;
}

/* Backs up one saves folder of the title before it is deleted (#1883); defined with the
   other saves code below. */
static PlayerSavesResult player_saves_zip(PlayerApp *app, const GameRecord *game,
                                          const char *folder, const char *stamp,
                                          PlayerSaveBackupKind kind, unsigned first_sequence,
                                          char *out_path, size_t out_size, char *error, size_t error_size);
/* Remove with saves on a READY shared stick (#2744), defined with the saves code below: open
   the stick under its lock and back up the title's units, then delete its own units, then
   close. */
struct PlayerStick;
static struct PlayerStick *player_saves_remove_stick_open(PlayerApp *app, int game_index,
                                                          const char *stamp, char *error,
                                                          size_t error_size);
static bool player_saves_remove_stick_delete(PlayerApp *app, struct PlayerStick *stick,
                                             size_t *deleted, size_t *stayed_shared,
                                             size_t *stayed_unclaimed, char *error,
                                             size_t error_size);
static void player_saves_remove_stick_close(struct PlayerStick *stick);
static void player_saves_place_refusal(PlayerSavesPlace place, const char *code,
                                       const char *tail, char *error, size_t error_size);

bool player_app_remove_game_and_data(PlayerApp *app, int game_index, unsigned also,
                                     char *error, size_t error_size) {
    bool delete_saves = (also & PLAYER_REMOVE_ALSO_SAVES) != 0u;
    bool delete_disc_copy = (also & PLAYER_REMOVE_ALSO_DISC_COPY) != 0u;
    if (error && error_size) error[0] = '\0';
    PlayerRemovalPlan plan;
    const char *blocker = player_app_removal_blocker(app, game_index);
    if (blocker) {
        if (error && error_size) snprintf(error, error_size, "%s", blocker);
        return false;
    }
    if (!player_app_plan_game_removal(app, game_index, &plan)) {
        if (error && error_size) {
            snprintf(error, error_size, "The folders for this game could not be listed.");
        }
        return false;
    }
    /* Saves on the shared stick (#2744): a removal with them waits for a READY stick, whose
       game units go instead of the old per-game folder. Another image with this disc ID uses
       the same saves, so they stay with it. */
    bool on_stick = false;
    if (delete_saves) {
        const char *code = NULL;
        PlayerSavesPlace place = player_app_saves_place(&code);
        if (place == PLAYER_SAVES_MOVING || place == PLAYER_SAVES_REFUSED) {
            player_saves_place_refusal(place, code, "Nothing was removed.", error, error_size);
            return false;
        }
        on_stick = place == PLAYER_SAVES_SHARED_STICK && !plan.files_shared;
    }
    /* The folders are the disc ID's. Another image of it may have reached the
       library file since this library was read (another player, a bring-up):
       the file is read again under the library lock, which stays held while
       the folders are deleted, and with such an image they stay. */
    char library_path[NK_MAX_PATH];
    NkFileLock lock;
    bool locked = false;
    struct PlayerStick *stick = NULL;
    size_t stayed_shared = 0u;
    size_t stayed_unclaimed = 0u;
    if (plan.path_count > 0 || on_stick) {
        /* A library file that cannot be named cannot be read again either: as with
           one that cannot be read, nothing is deleted (audit 2026-11-17). */
        if (!player_library_file_path(app, library_path, sizeof(library_path))) {
            if (error && error_size) {
                snprintf(error, error_size, "The library file could not be read, so nothing "
                         "was removed or deleted.");
            }
            return false;
        }
        if (nk_library_lock_acquire(&lock, library_path, NK_LIBRARY_LOCK_TIMEOUT_MS) != NK_OK) {
            if (error && error_size) {
                snprintf(error, error_size, "The library is in use by another program. "
                         "Try again in a moment.");
            }
            return false;
        }
        locked = true;
        PlayerLibraryFileImages images =
            player_library_file_other_image(app, &app->games[game_index], library_path);
        if (images == PLAYER_LIBRARY_FILE_UNREADABLE) {
            nk_platform_file_lock_release(&lock);
            if (error && error_size) {
                snprintf(error, error_size, "The library file could not be read, so nothing "
                         "was removed or deleted.");
            }
            return false;
        }
        if (images == PLAYER_LIBRARY_FILE_OTHER_IMAGE) {
            plan.path_count = 0;
            plan.files_shared = true;
            on_stick = false;
        }
        /* A game added in another window may own units on the shared stick that this window
           would count as the title's own: nothing is removed until the library is read again. */
        if (images == PLAYER_LIBRARY_FILE_NEW_GAME && on_stick) {
            nk_platform_file_lock_release(&lock);
            if (error && error_size) {
                snprintf(error, error_size, "Another Nakagawa window added a game to the "
                         "library, and its saves on the shared Memory Stick could be this "
                         "game's too. Nothing was removed. Restart Nakagawa and try again.");
            }
            return false;
        }
    }
    char stamp[24];
    player_app_save_stamp_now(stamp, sizeof(stamp));
    /* The stick's units are backed up first under the stick lock, which stays held until
       they are deleted. */
    if (on_stick) {
        stick = player_saves_remove_stick_open(app, game_index, stamp, error, error_size);
        if (!stick) {
            if (locked) nk_platform_file_lock_release(&lock);
            return false;
        }
    }
    /* Saves that go are backed up first (#1883), into the title's backup folder, which a
       removal leaves alone: adding the game again lists them under Saves. Without a backup
       nothing is deleted. */
    if (delete_saves && plan.path_count > 0) {
        char reason[PLAYER_ERROR_DETAILS_MAX];
        for (size_t i = 0; i < plan.path_count; ++i) {
            if (!plan.paths[i].saves) continue;
            if (player_saves_zip(app, &app->games[game_index], plan.paths[i].path, stamp,
                                 PLAYER_SAVE_BACKUP_BEFORE_REMOVE, 1u, NULL, 0, reason,
                                 sizeof(reason)) == PLAYER_SAVES_FAILED) {
                if (error && error_size) {
                    snprintf(error, error_size, "Your saves could not be backed up first, so "
                             "nothing was removed. %s", reason);
                }
                player_saves_remove_stick_close(stick);
                if (locked) nk_platform_file_lock_release(&lock);
                return false;
            }
        }
    }
    /* Saves first when they go, so a kept Memory Stick folder never holds up
       the extracted files around it. On the shared stick only the game's own units go. */
    size_t deleted = 0;
    /* Copy saves out (#4495): from here the saves are being deleted, so a copy of them made
       before is out of date, even if a later step fails and the card stays. */
    char removed_disc[sizeof(app->games[0].disc_id)];
    snprintf(removed_disc, sizeof(removed_disc), "%s", app->games[game_index].disc_id);
    bool noted = false;
    if (stick) {
        player_app_note_save_change(app, removed_disc);
        noted = true;
        bool gone = player_saves_remove_stick_delete(app, stick, &deleted, &stayed_shared,
                                                     &stayed_unclaimed, error, error_size);
        player_saves_remove_stick_close(stick);
        stick = NULL;
        if (!gone) {
            if (locked) nk_platform_file_lock_release(&lock);
            return false;
        }
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < plan.path_count; ++i) {
            const PlayerRemovalPath *entry = &plan.paths[i];
            if (entry->saves != (pass == 0)) continue;
            if (entry->saves && !delete_saves) continue;
            if (entry->disc_copy && !delete_disc_copy) continue;
            const char *keep = entry->keep_child[0] && !delete_saves ? entry->keep_child : NULL;
            /* A saves folder, or a folder whose saves child goes with it. */
            if ((entry->saves || (entry->keep_child[0] && delete_saves)) && !noted) {
                player_app_note_save_change(app, removed_disc);
                noted = true;
            }
            if (!nk_platform_remove_tree(entry->path, keep)) {
                if (error && error_size) {
                    snprintf(error, error_size, "%s could not be deleted. Close any program "
                             "using it and try again.", entry->path);
                }
                if (locked) nk_platform_file_lock_release(&lock);
                return false;
            }
            ++deleted;
        }
    }
    if (locked) nk_platform_file_lock_release(&lock);
    /* A card the library file then does not let go of (read-only, locked or a
       full disk) says so, and says whether its folders are already gone, instead
       of a failure with no reason that reads as if nothing was removed
       (audit 2026-11-17). */
    if (!player_app_remove_game(app, game_index)) {
        if (error && error_size) {
            snprintf(error, error_size, "%s the game could not be taken out of the library "
                     "because the library file could not be updated. Try Remove again.",
                     deleted > 0 ? "The game's files were deleted, but" : "Nothing was deleted, and");
        }
        return false;
    }
    if (on_stick) {
        if (stayed_shared == 0u && stayed_unclaimed == 0u) {
            snprintf(app->library_notice, sizeof(app->library_notice), "%s",
                     NK_UI_STR(REMOVE_SAVES_STICK_DONE));
        } else {
            snprintf(app->library_notice, sizeof(app->library_notice),
                     NK_UI_STR(REMOVE_SAVES_STICK_STAYED), (unsigned long)stayed_shared,
                     (unsigned long)stayed_unclaimed);
        }
        if (error && error_size) snprintf(error, error_size, "%s", app->library_notice);
    }
    return true;
}

void player_app_set_view(PlayerApp *app, PlayerView view) {
    if (!app) return;
    if (app->active_view == VIEW_LIBRARY && view != VIEW_LIBRARY && app->request_launch)
        player_app_discard_launch_request(app);
    if (app->active_view != view) app->content_flow_serial++;
    /* The summary of dropped files is for the library, once: it goes when the library is
       left after showing it, and not while more dropped images still wait to open. */
    if (app->active_view == VIEW_LIBRARY && view != VIEW_LIBRARY &&
        app->drop_notice_visible) {
        app->drop_notice[0] = '\0';
        app->drop_notice_visible = false;
    }
    if (view == VIEW_LIBRARY && app->drop_notice[0] && app->drop_next >= app->drop_count) {
        app->drop_notice_visible = true;
    }
    /* The first move's kept copies are named once too. */
    if (app->active_view == VIEW_LIBRARY && view != VIEW_LIBRARY &&
        app->kept_copies_notice_visible) {
        app->kept_copies_notice[0] = '\0';
        app->kept_copies_notice_visible = false;
    }
    if (view == VIEW_LIBRARY && app->kept_copies_notice[0]) app->kept_copies_notice_visible = true;
    if (view != VIEW_ACE_SETTINGS) app->enhanced_page_disc[0] = '\0';
    if (view != VIEW_PSP_FONTS) app->fonts_page_from_title = false;
    if (view == VIEW_BUILD_CACHE) player_app_refresh_cover_art_cache_size(app);
    app->active_view = view;
}

/* ---- Files dropped together (#2007) ---- */

bool player_path_looks_like_disc_image(const char *path) {
    size_t length;
    if (!path || !path[0]) return false;
    length = strlen(path);
    /* A plain disc image has no magic, so it is known by its name; a compressed
       image or a PSN package by what is inside it, as the picker's path decides. */
    if (length > 4u) {
        const char *tail = path + length - 4u;
        if (tail[0] == '.' && (tail[1] | 0x20) == 'i' && (tail[2] | 0x20) == 's' &&
            (tail[3] | 0x20) == 'o') {
            return true;
        }
    }
    return player_path_is_pbp_package(path) || nk_disc_image_format(path) != NK_DISC_FORMAT_NONE;
}

void player_app_drop_begin(PlayerApp *app) {
    if (!app) return;
    app->drop_count = 0;
    app->drop_next = 0;
    app->drop_seen = 0;
    app->drop_active = true;
    app->drop_notice[0] = '\0';
    app->drop_notice_visible = false;
}

/* Files past the queue's limit are counted in drop_seen but not kept. */
void player_app_drop_add(PlayerApp *app, const char *path) {
    if (!app || !path || !path[0]) return;
    if (!app->drop_active) player_app_drop_begin(app);
    app->drop_seen++;
    if (app->drop_count < PLAYER_DROP_QUEUE_MAX &&
        snprintf(app->drop_paths[app->drop_count], sizeof(app->drop_paths[0]), "%s", path) <
            (int)sizeof(app->drop_paths[0])) {
        app->drop_count++;
    }
}

static const char *player_path_base_name(const char *path) {
    const char *name = path;
    for (const char *p = path; p && *p; p++) {
        if (*p == '/' || *p == '\\') name = p + 1;
    }
    return name;
}

void player_app_drop_finish(PlayerApp *app) {
    size_t kept = 0;
    size_t skipped;
    size_t not_taken;
    char first_skipped[96] = "";
    if (!app || !app->drop_active) return;
    app->drop_active = false;
    if (app->drop_seen <= 1u) return; /* a lone file takes the path it always has */
    /* Keep the disc images in drop order; name the first file that is not one. */
    for (size_t i = 0; i < app->drop_count; i++) {
        if (player_path_looks_like_disc_image(app->drop_paths[i])) {
            if (kept != i) {
                memcpy(app->drop_paths[kept], app->drop_paths[i], sizeof(app->drop_paths[0]));
            }
            kept++;
        } else if (!first_skipped[0]) {
            snprintf(first_skipped, sizeof(first_skipped), "%s",
                     player_path_base_name(app->drop_paths[i]));
        }
    }
    not_taken = app->drop_seen - app->drop_count; /* past the queue's limit */
    skipped = app->drop_count - kept;
    app->drop_count = kept;
    app->drop_next = 0;
    {
        char *out = app->drop_notice;
        const size_t cap = sizeof(app->drop_notice);
        size_t used = 0;
        used += (size_t)snprintf(out, cap, "%zu files were dropped.", app->drop_seen);
        if (kept == 0) {
            used += (size_t)snprintf(out + used, cap - used,
                                     " None is a disc image (.iso, .cso, .zso, .chd or .pbp), "
                                     "so nothing was opened.");
        } else if (kept == 1) {
            used += (size_t)snprintf(out + used, cap - used, " The disc image opens now.");
        } else {
            used += (size_t)snprintf(out + used, cap - used,
                                     " The %zu disc images open one at a time: add each "
                                     "game, then the next one opens.", kept);
        }
        if (skipped > 0 && used < cap) {
            used += (size_t)snprintf(out + used, cap - used,
                                     " Skipped %zu file%s that %s not a disc image (%s%s).",
                                     skipped, skipped == 1 ? "" : "s",
                                     skipped == 1 ? "is" : "are", first_skipped,
                                     skipped > 1 ? " and more" : "");
        }
        if (not_taken > 0 && used < cap) {
            (void)snprintf(out + used, cap - used,
                           " Only the first %u were looked at; drop the other %zu again.",
                           (unsigned)PLAYER_DROP_QUEUE_MAX, not_taken);
        }
    }
    /* Nothing to open: the summary shows where the user already is. */
    app->drop_notice_visible = kept == 0 && app->active_view == VIEW_LIBRARY;
}

void player_app_drop_discard(PlayerApp *app, const char *reason) {
    if (!app) return;
    if (app->drop_seen > 0) {
        player_dev_log_add(app, "drop", "%llu dropped file%s ignored: %s",
                           (unsigned long long)app->drop_seen, app->drop_seen == 1 ? "" : "s",
                           reason ? reason : "not taken");
    }
    bool on_library = app->active_view == VIEW_LIBRARY && app->drop_seen > 0;
    app->drop_count = 0;
    app->drop_next = 0;
    app->drop_seen = 0;
    app->drop_active = false;
    app->drop_notice[0] = '\0';
    app->drop_notice_visible = false;
    if (on_library) {
        /* The one place a person drops files: say why nothing opened. */
        snprintf(app->drop_notice, sizeof(app->drop_notice),
                 "A game is being set up. Drop the file again when it has finished.");
        app->drop_notice_visible = true;
    }
}

bool player_app_drop_take(PlayerApp *app, char *out, size_t out_size) {
    if (!app || !out || out_size == 0 || app->drop_next >= app->drop_count) return false;
    snprintf(out, out_size, "%s", app->drop_paths[app->drop_next]);
    app->drop_next++;
    return true;
}

void player_app_set_error(PlayerApp *app, const char *code, const char *title, const char *msg, const char *recovery_label, PlayerView return_view) {
    if (!app) return;
    player_app_discard_launch_request(app);
    snprintf(app->last_error.error_code, sizeof(app->last_error.error_code), "%s", code ? code : "ERROR_UNKNOWN");
    snprintf(app->last_error.title, sizeof(app->last_error.title), "%s", title ? title : "Operation failed");
    snprintf(app->last_error.message, sizeof(app->last_error.message), "%s", msg ? msg : "An unexpected error occurred.");
    app->last_error.details[0] = '\0';
    snprintf(app->last_error.recovery_action_label, sizeof(app->last_error.recovery_action_label), "%s", recovery_label ? recovery_label : "Back to library");
    app->last_error.return_view = return_view;
    app->last_error.failed_stage[0] = '\0';
    app->last_error.boundary_text[0] = '\0';
    app->last_error.log_file_path[0] = '\0';
    app->last_error.subject_disc_id[0] = '\0';
    app->last_error.subject_iso_path[0] = '\0';
    app->last_error.retry = PLAYER_ERROR_RETRY_NONE;
    app->last_error.details_copied = false;
    app->last_error.stop_boundary[0] = '\0';
    app->last_error.stop_exit_code = 0;
    app->last_error.stop_has_exit_code = false;
    app->last_error.about_launch = false;
    app->last_error.launch_package[0] = '\0';
    app->last_error.launch_runtime_source[0] = '\0';
    app->last_error.leave_out_saves[0] = '\0';
    app->active_view = VIEW_ERROR;
    player_dev_log_add(app, "error", "%s: %s", app->last_error.error_code,
                       app->last_error.title);
}

void player_app_set_error_with_details(PlayerApp *app, const char *code, const char *title,
                                       const char *msg, const char *details,
                                       const char *recovery_label, PlayerView return_view) {
    if (!app) return;
    player_app_set_error(app, code, title, msg, recovery_label, return_view);
    snprintf(app->last_error.details, sizeof(app->last_error.details), "%s",
             details ? details : "");
}

void player_app_set_cli_not_found_error(PlayerApp *app,
                                        const char *recovery_label,
                                        PlayerView return_view) {
    if (!app) return;
    player_app_set_error(
        app, "CLI_NOT_FOUND", "Build tools not found",
        "Nakagawa Recomp's build tools were not found next to the app. "
        "Reinstall Nakagawa Recomp and keep its folder together.",
        recovery_label, return_view);
    /* After set_error, which resets last_error, so the details survive. */
    package_builder_describe_cli_not_found(app->install_root,
                                           app->last_error.details,
                                           sizeof(app->last_error.details));
    fprintf(stderr, "[PLAYER] CLI_NOT_FOUND details: %s\n",
            app->last_error.details);
}

const char *player_folder_open_failure_hint(NkHostKind host) {
    if (host == NK_HOST_WINDOWS) return "Windows could not open it.";
    /* SDL opens folders through xdg-open (xdg-utils), which a minimal
       install or a WSL distribution can lack. */
    return "Nakagawa asks xdg-open (from xdg-utils) to show folders, and that "
           "did not work here.";
}

const char *player_data_dir_unavailable_text(NkHostKind host) {
    switch (host) {
        case NK_HOST_WINDOWS:
            return "Windows could not find your Local AppData folder. "
                   "Set LOCALAPPDATA or APPDATA";
        case NK_HOST_MACOS:
            return "Nakagawa could not find your per-user data folder. "
                   "Set HOME";
        case NK_HOST_ANDROID:
            /* nk_platform_get_app_data_dir reads only NK_ANDROID_DATA_DIR there, which the
               app's activity sets (NakagawaHost.prepare); HOME and XDG are not used. */
            return "Nakagawa could not find the app's data folder, which Android names in "
                   "NK_ANDROID_DATA_DIR when the app starts. Start Nakagawa from its app icon";
        case NK_HOST_LINUX:
        case NK_HOST_OTHER_POSIX:
        default:
            return "Nakagawa could not find your per-user data folder. "
                   "Set XDG_DATA_HOME or HOME";
    }
}

void player_app_set_folder_open_error(PlayerApp *app, const char *path, const char *reason) {
    char message[512];
    PlayerView back;
    if (!app) return;
    back = app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view;
    const char *how = player_folder_open_failure_hint(nk_platform_host_kind());
    (void)snprintf(message, sizeof(message),
                   "Nakagawa couldn't show this folder in a file manager. %s Open it "
                   "yourself; its path is in the details.", how);
    player_app_set_error(app, "FOLDER_OPEN_FAILED", "Couldn't open the folder", message,
                         "Back", back);
    (void)snprintf(app->last_error.details, sizeof(app->last_error.details), "%s%s%s%s",
                   path ? path : "", reason && reason[0] ? " (" : "",
                   reason && reason[0] ? reason : "", reason && reason[0] ? ")" : "");
}

void player_app_set_library_write_error(PlayerApp *app) {
    player_app_set_error(app, "LIBRARY_WRITE_FAILED", "Could not save to library",
                         "The game could not be saved to your library. Free some disk "
                         "space and check that your user data folder can be written to, "
                         "then try again.",
                         "Back to library", VIEW_LIBRARY);
}

void player_app_set_link_open_error(PlayerApp *app, const char *url, const char *reason) {
    PlayerView back;
    if (!app) return;
    back = app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view;
    player_app_set_error_with_details(
        app, "LINK_OPEN_FAILED", "Couldn't open the link",
        "Nakagawa couldn't open your web browser. Copy the address in the details "
        "into a browser yourself.",
        url ? url : "", "Back", back);
    if (reason && reason[0]) {
        (void)snprintf(app->last_error.boundary_text, sizeof(app->last_error.boundary_text),
                       "%s", reason);
    }
}

void player_launcher_unavailable_message(const char *reason, bool built_without_launcher,
                                         char *out, size_t out_size) {
    player_launcher_unavailable_message_for_host(nk_platform_host_kind(), reason,
                                                 built_without_launcher, out, out_size);
}

void player_launcher_unavailable_message_for_host(NkHostKind host, const char *reason,
                                                  bool built_without_launcher,
                                                  char *out, size_t out_size) {
    const char *fix;
    if (!out || out_size == 0u) return;
    if (!reason || !reason[0]) reason = "it could not initialize";
    if (built_without_launcher) {
        /* Reinstalling cannot help: the support is missing from the binary. */
        fix = "This build of the player was compiled without the SDL_Renderer and "
              "SDL3_ttf support its launcher needs. Install the SDL3_ttf development "
              "files (sdl3-ttf for pkg-config on Linux, mingw-w64-ucrt-x86_64-SDL3_ttf "
              "in MSYS2 UCRT64 on Windows) and build the player again.";
    } else if (host == NK_HOST_WINDOWS) {
        fix = "Some of its files are missing. Extract the ZIP again, keeping "
              "every folder, and start nakagawa_player.exe from the extracted "
              "folder.";
    } else {
        fix = "Some of the files it needs are missing: the SDL3_ttf library, or the "
              "assets folder installed beside the player. Install SDL3_ttf, then "
              "install the player again with tools/stage_install.py "
              "(docs/LINUX_DEVELOPMENT.md).";
    }
    /* The launcher's own errors are sentences; add the full stop only when missing. */
    size_t reason_length = strlen(reason);
    (void)snprintf(out, out_size, "Nakagawa Recomp can't open its launcher: %s%s\n\n%s",
                   reason, reason[reason_length - 1u] == '.' ? "" : ".", fix);
}

const char *player_disc_refusal_title(const char *boundary_code) {
    if (!boundary_code) return "Not a disc image";
    if (strcmp(boundary_code, "DISC_NOT_PSP") == 0) return "Not a PSP disc image";
    /* Compressed disc images (nk_disc_expand.h): the kinds not read yet, then
       the ones that could not be expanded or are damaged. */
    if (strcmp(boundary_code, NK_DISC_CHD_CD_UNSUPPORTED) == 0) return "CD-Type CHD Image";
    if (strcmp(boundary_code, NK_DISC_CHD_UNSUPPORTED) == 0 ||
        strcmp(boundary_code, NK_DISC_CHD_UNAVAILABLE) == 0) {
        return "CHD image not supported";
    }
    if (strcmp(boundary_code, NK_DISC_VERSION_UNSUPPORTED) == 0) return "Disc image not supported";
    if (strcmp(boundary_code, NK_DISC_ID_MISSING) == 0) return "No disc ID";
    if (strcmp(boundary_code, NK_DISC_WRITE_FAILED) == 0 ||
        strcmp(boundary_code, NK_DISC_READ_FAILED) == 0) {
        return "Disc image not expanded";
    }
    if (strncmp(boundary_code, "DISC_IMAGE_", 11) == 0) return "Damaged disc image";
    return "Not a disc image";
}

/* One badge for every code the player raises, so no card falls back to a bare
   "Problem" (#2007). The code itself stays in the developer log and in Copy
   details. A code that is not here, and no family below, is a new one worth a
   report and keeps the plain badge. */
static const struct { const char *code; const char *badge; } k_error_badges[] = {
    {"RUNTIME_SEMANTIC_BOUNDARY", "Game stopped"},
    {"RUNTIME_NO_NEW_FRAMES", "Game stopped"},
    {"RUNTIME_NO_PICTURE", "Game stopped"},
    {"RUNTIME_PREMATURE_EXIT", "Game didn't start"},
    {"RUNTIME_ERROR_EXIT", "Game closed"},
    {"RUNTIME_START_TIMEOUT", "Game didn't start"},
    {"TITLE_DATA_MISSING", "Game data needed"},
    {"RUNTIME_PACKAGE_NOT_READY", "Game not ready"},
    {"TITLE_PROFILE_INVALID", "Title settings needed"},
    {"PACKAGE_REVALIDATION_FAILED", "Package check"},
    {"PACKAGE_BUILD_FAILED", "Build stopped"},
    {"PACKAGE_BUILD_REFUSED", "Build not started"},
    {"STICK_IN_USE", "Memory Stick in use"},
    {"HOMEBREW_FOLDER_TAKEN", "Homebrew folder in use"},
    {"SAVES_NOT_MOVED", "Saves not moved"},
    {"PACKAGE_BUILD_IN_PROGRESS", "Build running"},
    {"PACKAGE_DISK_FULL", "Disk full"},
    {"WINDOWS_BLOCKED_START", "Blocked by Windows"},
    {"WINDOWS_DEFENDER_THREAT", "Blocked by Windows"},
    {"WINDOWS_POLICY_BLOCKED", "Blocked by Windows"},
    {"SPAWN_FAILED", "Build not started"},
    {"PROCESS_SPAWN_FAILED", "Build not started"},
    {"DATA_DIR_UNAVAILABLE", "Data folder needed"},
    {"PYTHON_NOT_FOUND", "Build tools needed"},
    {"CLI_NOT_FOUND", "Build tools needed"},
    {"BUILD_TOOLCHAIN_MISSING", "Build tools needed"},
    {"PREREQUISITE_MANIFEST_INVALID", "Build tools damaged"},
    {"PREREQUISITE_BUNDLE_INVALID", "Build tools damaged"},
    /* The tools are fine; the game they were downloaded for is gone. */
    {"PREREQUISITE_TITLE_GONE", "Game not in library"},
    {"TOOLS_IN_USE", "Build tools busy"},
    {"TOOLS_REMOVE_FAILED", "Not removed"},
    /* Removing the downloaded tools names it when <data root>/prerequisites does not fit
       (package_builder_remove_downloaded_tools). */
    {"PATH_TOO_LONG", "Path too long"},
    {"REMOVE_FAILED", "Not removed"},
    {"SAVES_ADD_FAILED", "Save not added"},
    {"SAVES_BACKUP_FAILED", "Not backed up"},
    {"SAVES_PICKER_FAILED", "Picker not shown"},
    {"SAVES_RESTORE_FAILED", "Not restored"},
    {"TEXTURE_PACK_PICKER_FAILED", "Picker not shown"},
    {"ANDROID_APK_PICKER_FAILED", "Picker not shown"},
    {"LAUNCH_DETAILS_UNAVAILABLE", "Game not started"},
    {"ENHANCEMENT_UNAVAILABLE", "Enhancement unavailable"},
    {"TEXTURE_PACK_REFUSED", "Texture pack refused"},
    {"PACKAGE_REBUILD_NOT_INCOMPATIBLE", "Rebuild not needed"},
    {"LIBRARY_WRITE_FAILED", "Library not saved"},
    {"FOLDER_OPEN_FAILED", "Folder not opened"},
    {"LINK_OPEN_FAILED", "Link not opened"},
    {"ISO_CORRUPT", "Disc image problem"},
    {"SOURCE_NOT_FOUND", "Disc image missing"},
    {"GAME_FILES_NOT_READY", "Game files needed"},
    {"EXPERIMENTAL_LAUNCH_UNAVAILABLE", "Not playable yet"},
    {"EXPERIMENTAL_PROFILE_FAILED", "Not saved"},
    {"HOMEBREW_ALREADY_ADDED", "Already added"},
    {"HOMEBREW_KEPT_COPY_NOT_DELETED", "Not deleted"},
    {"FACTORY_RESET_BUSY", "Reset waiting"},
    {"FACTORY_RESET_FAILED", "Reset stopped"},
    {"FACTORY_RESET_UNVERIFIED_ROOT", "Reset refused"},
    /* A defect in the player (docs/FAILURE_CODES.md), such as a full per-game play
       table: whichever operation raised it, the badge does not guess its subject. */
    {"INTERNAL_ERROR", "Player problem"},
    /* The build tools download's own codes (tools/nk_core/prereq_fetcher.py). */
    {"DISK_FULL", "Disk full"},
    {"OFFLINE_OR_NETWORK_ERROR", "Download failed"},
    {"HASH_MISMATCH", "Download failed"},
    {"SIZE_MISMATCH", "Download failed"},
};

static const struct { const char *prefix; const char *badge; } k_error_badge_families[] = {
    {"DISC_", "Disc image problem"},
    {"PBP_", "Package not supported"},
    {"PREREQUISITE_", "Build tools problem"},
    {"PYTHON_", "Build tools problem"},
    {"FACTORY_RESET_", "Reset stopped"},
    {"EXPERIMENTAL_", "Not playable yet"},
};

const char *player_error_badge(const ErrorState *error) {
    if (!error) return "Problem";
    for (size_t i = 0; i < sizeof(k_error_badges) / sizeof(k_error_badges[0]); i++) {
        if (strcmp(error->error_code, k_error_badges[i].code) == 0) {
            return k_error_badges[i].badge;
        }
    }
    for (size_t i = 0; i < sizeof(k_error_badge_families) / sizeof(k_error_badge_families[0]);
         i++) {
        if (strncmp(error->error_code, k_error_badge_families[i].prefix,
                    strlen(k_error_badge_families[i].prefix)) == 0) {
            return k_error_badge_families[i].badge;
        }
    }
    /* A failed build tools download carries whatever code the downloader named. */
    if (error->return_view == VIEW_PREREQ_CONSENT) return "Download failed";
    /* The code itself goes to the developer log and the copied details. */
    return "Problem";
}

/* A card that leads with its plain sentence, the technical boundary going to
   the details: every code the player knows by name. */
bool player_error_leads_with_message(const ErrorState *error) {
    if (!error) return false;
    return strcmp(player_error_badge(error), "Problem") != 0;
}

const char *player_error_retry_label(const ErrorState *error) {
    if (!error || !error->subject_disc_id[0]) return NULL;
    switch (error->retry) {
        case PLAYER_ERROR_RETRY_RESTART_GAME: return "Restart game";
        case PLAYER_ERROR_RETRY_BUILD: return "Try again";
        case PLAYER_ERROR_RETRY_DELETE_KEPT: return "Delete kept copy";
        case PLAYER_ERROR_RETRY_WITHOUT_PACK: return "Play without the pack";
        case PLAYER_ERROR_RETRY_WITHOUT_SAVES:
            return error->leave_out_saves[0] ? NK_UI_STR(ERROR_SAVES_START_WITHOUT) : NULL;
        case PLAYER_ERROR_RETRY_NONE:
        default: return NULL;
    }
}

static bool player_app_delete_kept_from_error(PlayerApp *app);

bool player_app_retry_from_error(PlayerApp *app) {
    if (!app || !player_error_retry_label(&app->last_error)) return false;
    if (app->last_error.retry == PLAYER_ERROR_RETRY_DELETE_KEPT) {
        return player_app_delete_kept_from_error(app);
    }
    /* The card's own image: by the disc ID alone a retry could start the other
       image of it (audit 2026-11-17). */
    int index = player_app_error_subject_index(app, &app->last_error);
    if (index < 0) return false;
    PlayerErrorRetry retry = app->last_error.retry;
    player_dev_log_add(app, "error", "%s: %s for %s", app->last_error.error_code,
                       retry == PLAYER_ERROR_RETRY_RESTART_GAME    ? "restart"
                       : retry == PLAYER_ERROR_RETRY_WITHOUT_PACK  ? "play without the texture pack"
                       : retry == PLAYER_ERROR_RETRY_WITHOUT_SAVES ? "start without the named saves"
                                                                   : "build again",
                       app->last_error.subject_disc_id);
    app->selected_game_index = index;
    player_app_set_view(app, VIEW_LIBRARY);
    if (retry == PLAYER_ERROR_RETRY_WITHOUT_PACK) {
        /* This one launch leaves the pack out; the stored choice stays for the next. It is armed
           only once the launch is asked for, so a request refused here (its package rebuilding)
           leaves nothing behind for a later launch. */
        char key[PLAYER_DISC_ID_KEY_LEN];
        if (!player_disc_id_key(app->games[index].disc_id, key)) return false;
        player_app_request_launch(app, index);
        if (app->request_launch && app->request_launch_index == index)
            memcpy(app->launch_without_pack, key, sizeof(app->launch_without_pack));
        return true;
    }
    if (retry == PLAYER_ERROR_RETRY_WITHOUT_SAVES) {
        /* The user chose it on the card that named the folders: this launch records exactly
           those as left-by-choice before it plans the first move again (#2744). */
        char key[PLAYER_DISC_ID_KEY_LEN];
        if (!player_disc_id_key(app->games[index].disc_id, key)) return false;
        const bool unreadable = app->last_error.leave_out_unreadable;
        char folders[sizeof(app->launch_leave_out_saves)];
        snprintf(folders, sizeof(folders), "%s", app->last_error.leave_out_saves);
        player_app_request_launch(app, index);
        if (app->request_launch && app->request_launch_index == index) {
            memcpy(app->launch_leave_out_key, key, sizeof(app->launch_leave_out_key));
            app->launch_leave_out_unreadable = unreadable;
            snprintf(app->launch_leave_out_saves, sizeof(app->launch_leave_out_saves), "%s",
                     folders);
        }
        return true;
    }
    if (retry == PLAYER_ERROR_RETRY_RESTART_GAME) {
        /* The same launch PLAY runs, on the event loop's launch worker. */
        player_app_request_launch(app, index);
        return true;
    }
    return player_app_start_package_build(app, index);
}

/* The runtime's last-resort reporter's header (src/rt/driver.c, sr_crash_filter). A
   problem report says the runtime reported a native crash only for this complete line at
   a line boundary in the run's own log. */
static const char k_player_native_crash_header[] = "=== PSP RECOMPILER CRASH REPORT ===";

static void player_report_append(char *out, size_t out_size, size_t *used,
                                 const char *label, const char *value) {
    if (!value || !value[0] || *used + 1u >= out_size) return;
    int written = snprintf(out + *used, out_size - *used, "%s%s\n", label, value);
    if (written < 0) return;
    size_t room = out_size - *used - 1u;
    *used += (size_t)written < room ? (size_t)written : room;
}

/* Copy details and the report link share one redaction: the profile folder as
   "~" (the display rewrite the Settings paths use), then the user name, as a
   whole word anywhere else, as "<user>" (the developer log's rewrite). */
static void player_report_redact(const char *in, const char *profile, const char *user,
                                 char *out, size_t out_size) {
    char *homed = malloc(out_size);
    if (!homed) {
        if (out_size) out[0] = '\0';
        return;
    }
    (void)player_display_text_with_home(in, profile, homed, out_size);
    (void)player_dev_log_redact(homed, NULL, user, out, out_size);
    free(homed);
}

static const char *player_package_status_word(NkRuntimePackageStatus status) {
    switch (status) {
        case NK_RUNTIME_PACKAGE_OK: return "ready";
        case NK_RUNTIME_PACKAGE_MISSING: return "missing";
        case NK_RUNTIME_PACKAGE_INCOMPATIBLE: return "incompatible";
        case NK_RUNTIME_PACKAGE_STALE: return "out of date";
        case NK_RUNTIME_PACKAGE_UNKNOWN:
        default: return "not checked";
    }
}

/* The report's Package line: the package's status and the start of its cache key. */
static void player_package_report_line(NkRuntimePackageStatus status, const char *identity,
                                       char *out, size_t out_size) {
    snprintf(out, out_size, "%s%s%.12s", player_package_status_word(status),
             identity && identity[0] ? ", identity " : "", identity ? identity : "");
}

size_t player_app_format_error_report(const PlayerApp *app, const char *version,
                                      char *out, size_t out_size) {
    const char *profile = NULL;
    const char *user = NULL;
    PlayerUserIdentity identity;
    player_dev_log_identity(&identity, &profile, &user);
    return player_app_format_error_report_for(app, version, profile, user, out, out_size);
}

size_t player_app_format_error_report_for(const PlayerApp *app, const char *version,
                                          const char *profile, const char *user,
                                          char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    if (!app) return 0;
    const ErrorState *error = &app->last_error;
    char raw[PLAYER_ERROR_DETAILS_MAX + 4096];
    size_t used = 0;
    raw[0] = '\0';
    player_report_append(raw, sizeof(raw), &used, "", "Nakagawa Recomp problem report");
    player_report_append(raw, sizeof(raw), &used, "Nakagawa Recomp ",
                         version && version[0] ? version : "(unknown version)");
    player_report_append(raw, sizeof(raw), &used, "System: ", player_platform_name());
    player_report_append(raw, sizeof(raw), &used, "Problem: ", error->title);
    player_report_append(raw, sizeof(raw), &used, "Code: ", error->error_code);
    int index = player_app_error_subject_index(app, error);
    if (index >= 0) {
        player_report_append(raw, sizeof(raw), &used, "Game: ", app->games[index].title_name);
    }
    player_report_append(raw, sizeof(raw), &used, "Disc ID: ", error->subject_disc_id);
    if (index >= 0) {
        player_report_append(raw, sizeof(raw), &used, "Disc version: ",
                             app->games[index].disc_version);
    }
    /* Beside the player's own commit on the version line (#2875). A card about a
       launch names the package that launch spawned, as it recorded it then (#2998);
       the library's stored status may be another build's by now. */
    if (error->about_launch) {
        player_report_append(raw, sizeof(raw), &used, "Package: ", error->launch_package);
        player_report_append(raw, sizeof(raw), &used, "Runtime source: ",
                             error->launch_runtime_source);
    } else if (index >= 0) {
        const PlayerRuntimePackageCacheEntry *package =
            player_runtime_cache_for_game(app, &app->games[index]);
        if (package && package->status_valid) {
            char line[128];
            player_package_report_line(package->status, package->package_identity, line,
                                       sizeof(line));
            player_report_append(raw, sizeof(raw), &used, "Package: ", line);
            player_report_append(raw, sizeof(raw), &used, "Runtime source: ",
                                 package->runtime_source);
        }
    }
    player_report_append(raw, sizeof(raw), &used, "Boundary: ", error->stop_boundary);
    {
        unsigned int issue = player_error_known_issue(error);
        if (issue != 0) {
            char line[16];
            snprintf(line, sizeof(line), "#%u", issue);
            player_report_append(raw, sizeof(raw), &used, "Known issue: ", line);
        }
    }
    player_report_append(raw, sizeof(raw), &used, "Stage: ", error->failed_stage);
    player_report_append(raw, sizeof(raw), &used, "Reason: ", error->boundary_text);
    player_report_append(raw, sizeof(raw), &used, "Details: ", error->details);
    /* The launch card summarizes long lists. Copy the same stock IDs the retry would use. */
    player_report_append(raw, sizeof(raw), &used, "Save folders: ", error->leave_out_saves);
    player_report_append(raw, sizeof(raw), &used, "Log file: ", error->log_file_path);
    /* The last few boot events say how far the game got. They come from this
       error's own run log (logs/game-<disc>-last.txt, #1303), never from the
       developer log: that log spans every launch of the session and holds only
       the first lines of each run, so a run whose events came later showed the
       previous game's events instead. */
    char events[8][PLAYER_DEV_LOG_LINE_MAX];
    size_t event_count = 0;
    size_t event_next = 0;
    char renderer[32] = "";
    bool native_crash_reported = false;
    FILE *run_log = error->log_file_path[0]
        ? nk_fopen_utf8(error->log_file_path, "rb") : NULL;
    if (run_log) {
        static const char event_prefix[] = "BOOT_EVENT ";
        static const char window_prefix[] = "BOOT_EVENT phase=window_ready backend=";
        char chunk[PLAYER_DEV_LOG_LINE_MAX];
        bool at_line_start = true;
        while (fgets(chunk, sizeof(chunk), run_log)) {
            size_t len = strlen(chunk);
            bool line_ends = len > 0 && chunk[len - 1] == '\n';
            if (at_line_start) {
                /* The runtime's last-resort reporter (src/rt/driver.c, sr_crash_filter)
                   writes this exact header before its fault and register lines. Only a
                   complete line is its record: the same words inside a longer line, a
                   bare nonzero exit or an exception-looking status are not one. */
                size_t header_len = len;
                while (header_len > 0 && (chunk[header_len - 1] == '\n' ||
                                          chunk[header_len - 1] == '\r'))
                    header_len--;
                if (header_len == sizeof(k_player_native_crash_header) - 1u &&
                    memcmp(chunk, k_player_native_crash_header, header_len) == 0)
                    native_crash_reported = true;
            }
            if (at_line_start && strncmp(chunk, event_prefix, sizeof(event_prefix) - 1u) == 0) {
                while (len > 0 && (chunk[len - 1] == '\n' || chunk[len - 1] == '\r')) {
                    chunk[--len] = '\0';
                }
                /* The game window's renderer: vulkan, gdi or offscreen. */
                if (strncmp(chunk, window_prefix, sizeof(window_prefix) - 1u) == 0) {
                    const char *name = chunk + sizeof(window_prefix) - 1u;
                    size_t n = strcspn(name, " ");
                    if (n > 0 && n < sizeof(renderer)) {
                        memcpy(renderer, name, n);
                        renderer[n] = '\0';
                    }
                }
                /* Keep the last eight: a ring, read back oldest first. */
                memcpy(events[event_next], chunk, len + 1u);
                event_next = (event_next + 1u) % 8u;
                if (event_count < 8u) ++event_count;
            }
            at_line_start = line_ends;
        }
        fclose(run_log);
    }
    if (native_crash_reported)
        player_report_append(raw, sizeof(raw), &used, "Runtime: ", "reported a native crash");
    player_report_append(raw, sizeof(raw), &used, "Renderer: ", renderer);
    if (event_count > 0) {
        player_report_append(raw, sizeof(raw), &used, "", "Last boot events:");
        for (size_t i = 0; i < event_count; ++i) {
            player_report_append(raw, sizeof(raw), &used, "  ",
                                 events[(event_next + 8u - event_count + i) % 8u]);
        }
    }
    player_report_redact(raw, profile, user, out, out_size);
    return strlen(out);
}

/* ---- Report this game -------------------------------------------------------
   Links the user opens in their own browser: a new discussion in Compatibility
   reports, the reports already there for a disc, and the issue behind a known
   cause. The player sends nothing itself. */

const char *player_platform_name(void) {
    static char name[48];
    const char *os;
    switch (nk_platform_host_kind()) {
        case NK_HOST_WINDOWS: os = "Windows"; break;
        case NK_HOST_LINUX: os = "Linux"; break;
        case NK_HOST_MACOS: os = "macOS"; break;
        case NK_HOST_ANDROID: os = "Android"; break;
        default: os = "another system"; break;
    }
#if defined(__x86_64__) || defined(_M_X64)
    snprintf(name, sizeof(name), "%s (x86-64)", os);
#elif defined(__aarch64__) || defined(_M_ARM64)
    snprintf(name, sizeof(name), "%s (arm64)", os);
#else
    snprintf(name, sizeof(name), "%s", os);
#endif
    return name;
}

/* The known causes: a stop boundary the runtime names (BOOT_EVENT phase=stop
   ... boundary=<name>) and the open issue that tracks lifting it. A card whose
   boundary is here says "This is a known issue" and links the issue. Only open
   issues belong here (checked with gh issue view): host-fiber-stack-* (#855)
   and libfont-startup-unavailable (#299) are left out because those issues are
   closed, so such a stop is a new problem worth a report. */
static const struct {
    const char *boundary;
    bool prefix;            /* every boundary that starts with it */
    unsigned int issue;
} k_known_causes[] = {
    /* An import with no handler (hle_record_unsupported_import_stop, src/rt/hle.c), by the
       issue hle_import_stop_issue there gives it: ad hoc play, then the other network
       imports (#4317), before the catch-all. */
    {"unsupported-import-scenetadhoc", true, 1139u},
    {"unsupported-import-scenet", true, 4323u},
    {"unsupported-import-scehttp", true, 4323u},
    {"unsupported-import-scessl", true, 4323u},
    {"unsupported-import-", true, 308u},
    /* The dispatcher's and interpreter's boundaries (dispatch_semantic_boundary_name,
       src/rt/recomp.c), which the runtime files under #308. */
    {"target-not-executable", false, 308u},
    {"misaligned-control-target", false, 308u},
    {"incomplete-executable-span", false, 308u},
    {"unsupported-interpreter-form", false, 308u},
    {"invalid-guest-memory-access", false, 308u},
    {"misaligned-guest-memory-access", false, 308u},
    {"invalid-control-flow", false, 308u},
    {"interpreter-rejection", false, 308u},
};

unsigned int player_known_issue_for_boundary(const char *boundary) {
    if (!boundary || !boundary[0]) return 0;
    for (size_t i = 0; i < sizeof(k_known_causes) / sizeof(k_known_causes[0]); i++) {
        const char *known = k_known_causes[i].boundary;
        if (k_known_causes[i].prefix ? strncmp(boundary, known, strlen(known)) == 0
                                     : strcmp(boundary, known) == 0) {
            return k_known_causes[i].issue;
        }
    }
    return 0;
}

unsigned int player_error_known_issue(const ErrorState *error) {
    if (!error || strcmp(error->error_code, "RUNTIME_SEMANTIC_BOUNDARY") != 0) return 0;
    return player_known_issue_for_boundary(error->stop_boundary);
}

bool player_error_offers_report(const ErrorState *error) {
    /* The cards player_app_set_game_stop_error raises: stopped early, closed
       unexpectedly, or did not start. */
    static const char *const codes[] = {
        "RUNTIME_SEMANTIC_BOUNDARY", "RUNTIME_NO_NEW_FRAMES", "RUNTIME_NO_PICTURE",
        "RUNTIME_PREMATURE_EXIT", "RUNTIME_ERROR_EXIT", "RUNTIME_START_TIMEOUT",
    };
    if (!error || !error->subject_disc_id[0]) return false;
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        if (strcmp(error->error_code, codes[i]) == 0) return true;
    }
    return false;
}

size_t player_error_report_problem(const ErrorState *error, char *out, size_t out_size) {
    int written;
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    if (!error || !error->error_code[0]) return 0;
    if (error->stop_boundary[0]) {
        written = snprintf(out, out_size, "stopped at %s", error->stop_boundary);
    } else if (error->stop_has_exit_code) {
        /* A Windows crash code (an NTSTATUS such as 0xC0000005) reads in hex. */
        if (error->stop_exit_code < 0 || error->stop_exit_code > 255) {
            written = snprintf(out, out_size, "%s, exit code 0x%08X", error->error_code,
                               (unsigned int)error->stop_exit_code);
        } else {
            written = snprintf(out, out_size, "%s, exit code %d", error->error_code,
                               error->stop_exit_code);
        }
    } else {
        written = snprintf(out, out_size, "%s", error->error_code);
    }
    if (written < 0) {
        out[0] = '\0';
        return 0;
    }
    return strlen(out);
}

bool player_url_encode_append(const char *in, char *out, size_t out_size, size_t *used,
                              size_t limit) {
    static const char hex[] = "0123456789ABCDEF";
    const unsigned char *p = (const unsigned char *)(in ? in : "");
    if (!out || !used || out_size == 0 || *used >= out_size) return false;
    if (limit > out_size - 1u) limit = out_size - 1u;
    while (*p) {
        /* One whole character at a time: a UTF-8 lead byte and its
           continuation bytes are encoded together or not at all. */
        size_t bytes = 1;
        while (p[bytes] && (p[bytes] & 0xC0u) == 0x80u && bytes < 4u) bytes++;
        size_t need = 0;
        for (size_t i = 0; i < bytes; i++) {
            unsigned char c = p[i];
            bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                              (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                              c == '_' || c == '~';
            need += unreserved ? 1u : 3u;
        }
        if (*used + need > limit) {
            out[*used] = '\0';
            return false;
        }
        for (size_t i = 0; i < bytes; i++) {
            unsigned char c = p[i];
            bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                              (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                              c == '_' || c == '~';
            if (unreserved) {
                out[(*used)++] = (char)c;
            } else {
                out[(*used)++] = '%';
                out[(*used)++] = hex[c >> 4];
                out[(*used)++] = hex[c & 15u];
            }
        }
        p += bytes;
    }
    out[*used] = '\0';
    return true;
}

/* Copies at most max_bytes of text, never cutting a UTF-8 sequence. */
static void player_report_copy_text(char *out, size_t out_size, const char *in,
                                    size_t max_bytes) {
    size_t n = in ? strlen(in) : 0;
    if (out_size == 0) return;
    if (max_bytes > out_size - 1u) max_bytes = out_size - 1u;
    if (n > max_bytes) {
        n = max_bytes;
        while (n > 0 && ((unsigned char)in[n] & 0xC0u) == 0x80u) n--;
    }
    if (n) memcpy(out, in, n);
    out[n] = '\0';
}

/* The redacted text, then at most max_bytes of it: a user name or profile path cut at the
   limit would no longer match the redaction and would reach the link (audit 2026-11-17).
   A replacement is at most five times what it replaces ("<user>" for a two-letter name). */
static void player_report_redacted_text(char *out, size_t out_size, const char *in,
                                        const char *profile, const char *user,
                                        size_t max_bytes) {
    size_t n = in ? strlen(in) : 0u;
    char *scratch;
    size_t scratch_size;
    if (out_size == 0) return;
    out[0] = '\0';
    if (n > (SIZE_MAX - 64u) / 5u) return;
    scratch_size = n * 5u + 64u;
    scratch = (char *)malloc(scratch_size);
    if (!scratch) return;
    player_report_redact(in ? in : "", profile, user, scratch, scratch_size);
    player_report_copy_text(out, out_size, scratch, max_bytes);
    free(scratch);
}

bool player_report_discussion_url(const PlayerReportFacts *facts, const char *profile,
                                  const char *user, char *out, size_t out_size) {
    /* The free text each field may take; with these the whole link stays near
       1500 characters even when every byte of the title needs an escape, so
       the final cap below only matters for text this table did not foresee. */
    char name[100];
    char problem[100];
    char disc_id[32];
    char disc_version[24];
    char version[64];
    char platform[48];
    char raw[1024];
    char title[sizeof(raw)];
    char body[sizeof(raw)];
    size_t used = 0;
    if (!facts || !out || out_size == 0) return false;
    out[0] = '\0';
    player_report_redacted_text(name, sizeof(name), facts->title_name, profile, user, 96u);
    player_report_redacted_text(problem, sizeof(problem), facts->problem, profile, user, 96u);
    player_report_copy_text(disc_id, sizeof(disc_id), facts->disc_id, 31u);
    player_report_copy_text(disc_version, sizeof(disc_version), facts->disc_version, 23u);
    player_report_copy_text(version, sizeof(version), facts->version, 63u);
    player_report_copy_text(platform, sizeof(platform), facts->platform, 47u);
    if (!disc_id[0]) return false;

    /* "<game title> (<DISC_ID>): <boundary or crash>". */
    snprintf(raw, sizeof(raw), "%s (%s)%s%s", name[0] ? name : "Unknown game", disc_id,
             problem[0] ? ": " : "", problem);
    player_report_redact(raw, profile, user, title, sizeof(title));
    /* The facts, then the two parts the reporter writes. GitHub renders the
       body as Markdown. A .github/DISCUSSION_TEMPLATE/compatibility-reports.yml
       form, when one is added, takes its fields by id instead of body
       (&disc_id=...&what_i_did=...); this one body is for the plain form. */
    snprintf(raw, sizeof(raw),
             "- Game: %s\n"
             "- Disc ID: %s\n"
             "- Disc version: %s\n"
             "- Nakagawa: %s\n"
             "- System: %s\n"
             "%s%s%s"
             "\n### What I did\n\n\n"
             "### What I saw\n\n",
             name[0] ? name : "Unknown game", disc_id,
             disc_version[0] ? disc_version : "unknown",
             version[0] ? version : "unknown", platform[0] ? platform : "unknown",
             problem[0] ? "- Problem: " : "", problem, problem[0] ? "\n" : "");
    player_report_redact(raw, profile, user, body, sizeof(body));

    size_t limit = PLAYER_REPORT_URL_MAX < out_size - 1u ? PLAYER_REPORT_URL_MAX : out_size - 1u;
    static const char base[] = PLAYER_REPORT_REPO_URL "/discussions/new?category="
                               PLAYER_REPORT_CATEGORY "&title=";
    if (sizeof(base) - 1u >= limit) return false;
    memcpy(out, base, sizeof(base));
    used = sizeof(base) - 1u;
    /* The title takes at most a third of what is left, so the body's facts
       and its two headings always follow it. */
    (void)player_url_encode_append(title, out, out_size, &used,
                                   used + (limit - used) / 3u);
    if (used + 6u > limit) return false;
    memcpy(out + used, "&body=", 7u);
    used += 6u;
    (void)player_url_encode_append(body, out, out_size, &used, limit);
    return true;
}

bool player_report_search_url(const char *disc_id, char *out, size_t out_size) {
    static const char base[] = PLAYER_REPORT_REPO_URL "/discussions/categories/"
                               PLAYER_REPORT_CATEGORY "?discussions_q=";
    size_t used = sizeof(base) - 1u;
    if (!disc_id || !disc_id[0] || !out || out_size <= used) return false;
    memcpy(out, base, sizeof(base));
    return player_url_encode_append(disc_id, out, out_size, &used, out_size - 1u);
}

bool player_report_issue_url(unsigned int issue, char *out, size_t out_size) {
    if (issue == 0 || !out || out_size == 0) return false;
    int written = snprintf(out, out_size, "%s/issues/%u", PLAYER_REPORT_REPO_URL, issue);
    return written > 0 && (size_t)written < out_size;
}

bool player_app_report_url(const PlayerApp *app, int game_index, const ErrorState *error,
                           const char *version, char *out, size_t out_size) {
    char problem[128] = "";
    const char *profile = NULL;
    const char *user = NULL;
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    const GameRecord *game = &app->games[game_index];
    if (error) (void)player_error_report_problem(error, problem, sizeof(problem));
    PlayerReportFacts facts = {
        game->title_name, game->disc_id, game->disc_version, version,
        player_platform_name(), problem
    };
    PlayerUserIdentity identity;
    player_dev_log_identity(&identity, &profile, &user);
    return player_report_discussion_url(&facts, profile, user, out, out_size);
}

const char *player_plain_reason(const char *text) {
    if (!text) return "";
    const char *p = text;
    bool bracket = *p == '[';
    if (bracket) p++;
    const char *start = p;
    while ((*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') p++;
    if (p - start < 4) return text;
    if (bracket ? (p[0] == ']' && p[1] == ' ') : (p[0] == ':' && p[1] == ' ')) {
        return p + 2;
    }
    return text;
}

const char *player_runtime_stop_feature(const char *boundary) {
    /* By import-name prefix; scenetadhoc before scenet. */
    static const struct { const char *prefix; const char *feature; } imports[] = {
        {"scenetadhoc", "ad hoc wireless play"},
        {"sceatrac", "a sound feature"},
        {"scesas", "a sound feature"},
        {"scemp3", "a sound feature"},
        {"sceaudio", "a sound feature"},
        {"scempeg", "video playback"},
        {"scepsmf", "video playback"},
        {"sceutility", "a system dialog"},
        {"scenet", "online features"},
        {"scehttp", "online features"},
    };
    /* The dispatcher and interpreter boundaries (dispatch_semantic_boundary_name
       in src/rt/recomp.c), and the AOT linked-call return check there. */
    static const char *const processor[] = {
        "target-not-executable", "misaligned-control-target", "incomplete-executable-span",
        "unsupported-interpreter-form", "invalid-guest-memory-access",
        "misaligned-guest-memory-access", "invalid-control-flow", "interpreter-rejection",
        "null-code-pointer", "null-data-pointer", "aot-return-target-mismatch",
    };
    static const char import_prefix[] = "unsupported-import-";
    if (!boundary) return "a system feature";
    if (strncmp(boundary, import_prefix, sizeof(import_prefix) - 1u) == 0) {
        const char *name = boundary + sizeof(import_prefix) - 1u;
        for (size_t i = 0; i < sizeof(imports) / sizeof(imports[0]); i++) {
            if (strncmp(name, imports[i].prefix, strlen(imports[i].prefix)) == 0) {
                return imports[i].feature;
            }
        }
        return "a system feature";
    }
    if (strncmp(boundary, "host-fiber-stack-", 17) == 0) return "a processor feature";
    for (size_t i = 0; i < sizeof(processor) / sizeof(processor[0]); i++) {
        if (strcmp(boundary, processor[i]) == 0) return "a processor feature";
    }
    return "a system feature";
}

void player_app_set_game_stop_error(PlayerApp *app, const char *code,
                                    const char *boundary, unsigned int issue,
                                    int exit_code, uint64_t elapsed_ms,
                                    const char *disc_id, const char *log_file_path) {
    if (!app || !code) return;
    static const char progress[] =
        "Anything since your last in-game save is lost; saves the game finished writing are kept.";
    const char *where = boundary && boundary[0] ? boundary : "an unnamed boundary";
    char message[512];
    if (strcmp(code, "RUNTIME_SEMANTIC_BOUNDARY") == 0 && boundary != NULL &&
        strcmp(boundary, "graphics-device-lost") == 0) {
        /* The runtime's renderer turned terminal (#3741, gui.c gui_renderer_lost_check): the
           graphics device was lost, not a feature the game needed. */
        snprintf(message, sizeof(message),
                 "The graphics device stopped working while the game was running (the graphics "
                 "driver may have reset), so the game was stopped. %s Press Restart game to "
                 "play again.",
                 progress);
        player_app_set_error(app, code, "Graphics device lost", message,
                             "Back to library", VIEW_LIBRARY);
        snprintf(app->last_error.boundary_text, sizeof(app->last_error.boundary_text),
                 "Stopped at %s: the renderer could show no more frames.", where);
    } else if (strcmp(code, "RUNTIME_SEMANTIC_BOUNDARY") == 0) {
        if (boundary != NULL && strcmp(boundary, "target-not-executable") == 0 &&
            nk_disc_id_is_non_retail_key(disc_id)) {
            /* A homebrew program or unofficial disc jumped outside the code the analyzer found.
               Usually that is code the program generated while it ran, as an emulator's JIT
               does (#2145), but a wild pointer or an analyzer gap stops the same way, so the
               card says "usually". Only code found ahead of time runs (the interpreter floor,
               AGENTS.md Section 7). */
            snprintf(message, sizeof(message),
                     "The program jumped to code that Nakagawa did not find before it started. "
                     "This is usually code a program generates while it runs, as an emulator's "
                     "dynamic recompiler does. Nakagawa only runs code it found ahead of time, "
                     "so it was stopped. %s", progress);
        } else {
            snprintf(message, sizeof(message),
                     "The game needed %s that this version of Nakagawa can't run yet, so it was "
                     "stopped. %s",
                     player_runtime_stop_feature(boundary), progress);
        }
        player_app_set_error(app, code, "Game stopped early", message,
                             "Back to library", VIEW_LIBRARY);
        if (boundary != NULL && strcmp(boundary, "target-not-executable") == 0 &&
            nk_disc_id_is_non_retail_key(disc_id)) {
            snprintf(app->last_error.boundary_text, sizeof(app->last_error.boundary_text),
                     "Stopped at %s: a jump outside the code Nakagawa found before the run "
                     "started. Tracked in issue %u.", where, issue != 0 ? issue : 308u);
        } else if (issue != 0) {
            /* An older package gave every import stop issue=308 (#4442); the issue its
               boundary maps to now is the one Copy details names as the known issue. */
            unsigned int known = player_known_issue_for_boundary(boundary);
            snprintf(app->last_error.boundary_text, sizeof(app->last_error.boundary_text),
                     "Stopped at %s (not supported yet). A known gap, tracked in issue %u.",
                     where, issue == 308u && known != 0u ? known : issue);
        } else {
            snprintf(app->last_error.boundary_text, sizeof(app->last_error.boundary_text),
                     "Stopped at %s (not supported yet).", where);
        }
    } else if (strcmp(code, "RUNTIME_NO_NEW_FRAMES") == 0) {
        snprintf(message, sizeof(message),
                 "The game stopped drawing new frames. %s Press Restart game to try again.",
                 progress);
        player_app_set_error(app, code, "Game stopped early", message,
                             "Back to library", VIEW_LIBRARY);
        snprintf(app->last_error.details, sizeof(app->last_error.details), "%s",
                 where);
    } else if (strcmp(code, "RUNTIME_NO_PICTURE") == 0) {
        snprintf(message, sizeof(message),
                 "The game kept running but showed only a black screen. %s Press Restart game "
                 "to try again.",
                 progress);
        player_app_set_error(app, code, "Game stopped early", message,
                             "Back to library", VIEW_LIBRARY);
        snprintf(app->last_error.details, sizeof(app->last_error.details), "%s",
                 where);
    } else if (strcmp(code, "RUNTIME_PREMATURE_EXIT") == 0) {
        player_app_set_error(app, code, "Game couldn't start",
                             "The game closed while it was starting. Press Restart game to try "
                             "again. If it keeps happening, use Copy details and include the "
                             "report when you ask for help.",
                             "Back to library", VIEW_LIBRARY);
        snprintf(app->last_error.details, sizeof(app->last_error.details),
                 "Exit code %d after %llu ms.", exit_code, (unsigned long long)elapsed_ms);
    } else if (strcmp(code, "RUNTIME_START_TIMEOUT") == 0) {
        player_app_set_error(app, code, "Game couldn't start",
                             "The game didn't start, so it was stopped. Press Restart game to "
                             "try again. If it keeps happening, use Copy details and include "
                             "the report when you ask for help.",
                             "Back to library", VIEW_LIBRARY);
        snprintf(app->last_error.details, sizeof(app->last_error.details),
                 "No boot event from the game process after %llu ms.",
                 (unsigned long long)elapsed_ms);
    } else {
        snprintf(message, sizeof(message),
                 "The game stopped running on its own. %s Press Restart game to play again.",
                 progress);
        player_app_set_error(app, code, "Game closed unexpectedly", message,
                             "Back to library", VIEW_LIBRARY);
        snprintf(app->last_error.details, sizeof(app->last_error.details),
                 "Exit code %d after %llu ms.", exit_code, (unsigned long long)elapsed_ms);
    }
    if (log_file_path) {
        snprintf(app->last_error.log_file_path, sizeof(app->last_error.log_file_path),
                 "%s", log_file_path);
    }
    app->last_error.about_launch = true;
    if (disc_id && disc_id[0]) {
        snprintf(app->last_error.subject_disc_id, sizeof(app->last_error.subject_disc_id),
                 "%s", disc_id);
        /* The image that ran, and the package the launch spawned for it (#2998), when
           this stop is the running game's. */
        if (strcmp(disc_id, app->launch_session.disc_id) == 0) {
            snprintf(app->last_error.subject_iso_path, sizeof(app->last_error.subject_iso_path),
                     "%s", app->running_iso_path);
            if (app->launch_session.package_launch) {
                player_package_report_line(NK_RUNTIME_PACKAGE_OK,
                                           app->launch_session.package_identity,
                                           app->last_error.launch_package,
                                           sizeof(app->last_error.launch_package));
                player_runtime_source_text(app->launch_session.runtime_source_commit,
                                           app->launch_session.runtime_source_origin,
                                           app->launch_session.runtime_source_reason,
                                           app->last_error.launch_runtime_source,
                                           sizeof(app->last_error.launch_runtime_source));
            }
        }
        app->last_error.retry = PLAYER_ERROR_RETRY_RESTART_GAME;
    }
    /* What Report this game names: the boundary only in the alphabet the
       boot-event parser accepts, so it can never carry a path. */
    if (strcmp(code, "RUNTIME_SEMANTIC_BOUNDARY") == 0 && boundary) {
        size_t n = 0;
        while (boundary[n] && n + 1u < sizeof(app->last_error.stop_boundary) &&
               ((boundary[n] >= 'a' && boundary[n] <= 'z') ||
                (boundary[n] >= '0' && boundary[n] <= '9') || boundary[n] == '-')) {
            n++;
        }
        if (boundary[n] == '\0') {
            memcpy(app->last_error.stop_boundary, boundary, n);
            app->last_error.stop_boundary[n] = '\0';
        }
    }
    if (strcmp(code, "RUNTIME_PREMATURE_EXIT") == 0 || strcmp(code, "RUNTIME_ERROR_EXIT") == 0) {
        app->last_error.stop_exit_code = exit_code;
        app->last_error.stop_has_exit_code = true;
    }
    player_dev_log_add(app, "runtime", "%s: %s", code,
                       app->last_error.boundary_text[0] ? app->last_error.boundary_text
                                                        : app->last_error.details);
}

void player_app_populate_sample_games(PlayerApp *app) {
    if (!app) return;
    if (app->game_count > 0) return; /* Don't overwrite loaded library */

    /* Sample fixture for UI demonstration: marks as IDENTIFIED but NOT verified or
     * prepared. No verification or preparation pipeline has run in this build, so
     * the status must not claim otherwise. */
    GameRecord p5;
    memset(&p5, 0, sizeof(p5));
    p5.is_sample = true;
    snprintf(p5.disc_id, sizeof(p5.disc_id), "TEST00005");
    snprintf(p5.title_name, sizeof(p5.title_name), "Nakagawa Test Program");
    snprintf(p5.disc_version, sizeof(p5.disc_version), "1.00");
    snprintf(p5.iso_path, sizeof(p5.iso_path), "tests/fixtures/pspdev_phase5/disc/game.iso");
    snprintf(p5.prepared_root, sizeof(p5.prepared_root), "tests/fixtures/pspdev_phase5");
    snprintf(p5.title_id, sizeof(p5.title_id), "pspdev-phase5-v1");
    p5.iso_size_bytes = 2097152ULL;
    p5.status = NK_STATUS_IDENTIFIED;
    p5.is_prepared = false;
    snprintf(p5.last_played, sizeof(p5.last_played), "Never");

    /* In memory only. This went through player_app_add_game, which saves, so a
       demo or screenshot run wrote a fixture the user does not own into their
       real library.json and left it there. A fixture is for looking at, not
       for keeping. */
    if (nk_library_add_or_update(&app->library, &p5) == NK_OK) {
        player_app_sync_library(app);
    }

    /* The display fixture's generator is not source media. Even when its
       runtime artifacts exist, the package cannot be reported ready without
       the exact ISO revision required by launch validation. Keep the demo card
       truthful until the fixture has a source ISO and matching private identity. */
    GameRecord disp;
    memset(&disp, 0, sizeof(disp));
    disp.is_sample = true;
    snprintf(disp.disc_id, sizeof(disp.disc_id), "TEST00006");
    snprintf(disp.title_name, sizeof(disp.title_name), "Nakagawa Display Smoke Fixture");
    snprintf(disp.disc_version, sizeof(disp.disc_version), "1.00");
    snprintf(disp.iso_path, sizeof(disp.iso_path), "tests/fixtures/display_smoke/generate.py");
    snprintf(disp.prepared_root, sizeof(disp.prepared_root), "tests/fixtures/display_smoke");
    snprintf(disp.title_id, sizeof(disp.title_id), "display-smoke-v1");
    disp.iso_size_bytes = 0ULL;
    disp.is_prepared = player_app_game_has_runtime(app, &disp);
    disp.status = disp.is_prepared ? NK_STATUS_PREPARED : NK_STATUS_IDENTIFIED;
    snprintf(disp.last_played, sizeof(disp.last_played), "Never");

    if (nk_library_add_or_update(&app->library, &disp) == NK_OK) {
        player_app_sync_library(app);
    }
}

/* One formatter for the per-process boot-event marker pathname. The launch
 * sequence is process state, so the pathname is derived from a shared helper
 * rather than rebuilt by each caller. */
static int player_format_boot_event_path(char *out, size_t out_size,
                                         unsigned int sequence) {
    if (!out || out_size == 0) return 0;

    char cache_dir[MAX_PATH_LEN];
    if (!nk_platform_get_path(NK_PATH_CACHE, cache_dir, sizeof(cache_dir))) {
        out[0] = '\0';
        return 0;
    }

    unsigned long process_id = nk_platform_process_id();
    return nk_shared_boot_event_format_path(out, out_size, cache_dir,
                                            nk_platform_path_separator(),
                                            process_id, sequence);
}

/* Per-process launch sequence for the boot-event marker pathname. Single
 * shared state: the next-pathname query must predict the sequence the next
 * launch really consumes. */
static unsigned int player_boot_event_sequence;

static void player_clear_stalled_game_notice(PlayerApp *app, bool restore_game_window) {
    if (!app) return;
    if (restore_game_window &&
        (app->stalled_game_notice_visible ||
         app->stalled_game_notice_raise_requested)) {
        app->stalled_game_restore_game_front_requested = true;
    }
    app->stalled_game_notice_visible = false;
    app->stalled_game_notice_dismissed = false;
    app->stalled_game_notice_raise_requested = false;
    app->stalled_game_no_frame_vblanks = 0;
    app->stalled_game_dark_picture = false;
    app->stalled_game_seconds = 0;
    app->stalled_game_ready = 0;
    app->stalled_game_delay = 0;
    app->stalled_game_wait = 0;
    app->stalled_game_spin = 0;
    app->stalled_game_running_known = false;
    app->stalled_game_running = 0;
    app->stalled_game_busy_known = false;
    app->stalled_game_busy_uid = 0;
    app->stalled_game_busy_priority = 0;
    app->stalled_game_busy_import[0] = '\0';
    app->stalled_game_busy_import_ret = 0;
    app->stalled_game_busy_repeats = 0;
}

void player_app_next_boot_event_path(char *out, size_t out_size) {
    if (!out || out_size == 0) return;

    if (!player_format_boot_event_path(out, out_size,
                                       player_boot_event_sequence + 1u)) {
        out[0] = '\0';
    }
}

static bool player_prepare_boot_event_file(PlayerApp *app) {
    if (!app) return false;

    app->boot_event_read_offset = 0;
    player_clear_stalled_game_notice(app, false);
    app->stalled_game_restore_game_front_requested = false;
    app->render_path_known = false;
    app->render_path.missing_features = 0u;
    app->render_features_text[0] = '\0';
    app->render_notice_with_features[0] = '\0';
    app->render_card_text[0] = '\0';
    app->fsr1_session_preset = PLAYER_PRESET_CUSTOM;
    app->fsr1_session_refusal = NK_FSR1_REFUSAL_NONE;
    app->twin_session_preset = PLAYER_PRESET_CUSTOM;
    app->twin_session_refusal = NK_TWIN_REFUSAL_NONE;
    app->render_path_disc[0] = '\0';
    app->render_effects = 0u;
    app->render_effects_text[0] = '\0';

    ++player_boot_event_sequence;
    if (!player_format_boot_event_path(app->boot_event_file_path,
                                       sizeof(app->boot_event_file_path),
                                       player_boot_event_sequence)) {
        app->boot_event_file_path[0] = '\0';
        return false;
    }

    /* An Online play turn-off file from an earlier run with this path must not end this
       run's connection (#1139). */
    player_online_play_clear_off_file(app);

    /* The path is UTF-8 under the cache folder: the narrow remove() misreads a
       folder name outside the ANSI code page on Windows (audit 2026-11-17). */
    int removal_result = nk_remove_utf8(app->boot_event_file_path);
    /* An absent marker is the only expected removal failure. Any other
       filesystem error leaves the handoff path unproven and must not let a
       stale readable marker authorize launcher minimization. Recheck both
       regular-file and directory paths so a concurrent replacement also
       fails closed. */
    if ((removal_result != 0 && !nk_platform_path_missing(app->boot_event_file_path)) ||
        nk_platform_file_exists(app->boot_event_file_path) ||
        nk_platform_dir_exists(app->boot_event_file_path)) {
        app->boot_event_file_path[0] = '\0';
        return false;
    }
    return true;
}

bool player_app_should_attempt_window_handoff(bool interactive_window,
                                              bool game_running,
                                              bool handoff_attempted,
                                              bool child_window_ready) {
    /* The handoff is attempted at most once per launch. A real
     * SDL_MinimizeWindow failure leaves the launcher visible, which is the
     * intended fail-closed result, but the attempt must not be retried every
     * frame: each retry would rewrite the launcher's settings. */
    return interactive_window && game_running && !handoff_attempted &&
           child_window_ready;
}

PlayerLauncherPace player_launcher_pace(bool interactive_window, bool window_seen,
                                        bool window_focused, bool game_running,
                                        uint32_t ui_wait_ms) {
    PlayerLauncherPace pace = { true, ui_wait_ms };
    if (!interactive_window) return pace;
    if (!window_seen) pace.draw = false;
    if (!window_seen || (game_running && !window_focused)) {
        if (pace.wait_ms < PLAYER_LAUNCHER_AWAY_WAIT_MS) pace.wait_ms = PLAYER_LAUNCHER_AWAY_WAIT_MS;
    }
    return pace;
}

bool player_launcher_present_due(const PlayerLauncherShown *shown, bool requested,
                                 uint64_t key, uint64_t now_ms) {
    if (shown == NULL || !shown->presented || requested || key != shown->key) return true;
    return now_ms < shown->at_ms || now_ms - shown->at_ms >= PLAYER_LAUNCHER_HEARTBEAT_MS;
}

void player_launcher_note_presented(PlayerLauncherShown *shown, uint64_t key, uint64_t now_ms) {
    if (shown == NULL) return;
    shown->presented = true;
    shown->key = key;
    shown->at_ms = now_ms;
}

/* Copies a boundary reason into the error card. A reason longer than the
 * card's buffer is shortened there and written whole to stderr, so it is
 * never silently lost. */
static void player_set_boundary_text(PlayerApp *app, const char *reason) {
    int n = snprintf(app->last_error.boundary_text,
                     sizeof(app->last_error.boundary_text), "%s", reason);
    if (n >= (int)sizeof(app->last_error.boundary_text)) {
        fprintf(stderr, "[PLAYER] full boundary reason: %s\n", reason);
    }
}

static NkResult player_resolve_input_profile(PlayerApp *app, const GameRecord *game,
                                             char *out, size_t out_size);

void player_app_select_launch_game(const PlayerApp *app, const GameRecord *game,
                                   GameRecord *launch_game) {
    *launch_game = *game;
    if (app->headless_accept_presented_frames > 0u) {
        /* The Authentic checkpoint needs the stock executable as well as Ace off. */
        launch_game->enhancement_package_id[0] = '\0';
        launch_game->enhancement_hook_only = false;
    }
}

/* The library as the shared stick's ownership reader takes it; defined with the Saves page's
   shared-stick code below. */
static struct PlayerStickLibraryGame *player_stick_library_copy(const PlayerApp *app,
                                                                size_t *count);
/* Copy saves out (#4495), defined with its code below: a launch that passed its refusals. */
static void player_save_export_launch_begin(PlayerApp *app, const char *disc_id);

bool player_app_launch_begin(PlayerApp *app, int game_index, PlayerLaunchWork *work) {
    if (!app || !work || game_index < 0 || game_index >= app->game_count) return false;
    const GameRecord *game = &app->games[game_index];
    const char *root = player_package_root(app, game);
    memset(work, 0, sizeof(*work));
    app->close_confirmation_pending = false;
    /* An Android export worker reads only its staged snapshot. If Play wins before staging,
       player_app_save_export_prepare checks launch_pending/is_game_running before any read.
       Play stays allowed (a stuck provider must not block it), so the copy's words say it is
       older than this game's newest progress: marked only once no refusal below stops the
       launch (player_save_export_launch_begin, at the end). */
    /* "Play without the pack" covers this launch only, so it is taken now, whatever follows. */
    char game_key[PLAYER_DISC_ID_KEY_LEN];
    const bool have_key = player_disc_id_key(game->disc_id, game_key);
    const bool without_pack = have_key && app->launch_without_pack[0] &&
                              strcmp(app->launch_without_pack, game_key) == 0;
    /* "Start without these saves" also covers this launch only. */
    if (have_key && app->launch_leave_out_key[0] &&
        strcmp(app->launch_leave_out_key, game_key) == 0) {
        work->stick_leave_out_unreadable = app->launch_leave_out_unreadable;
        snprintf(work->stick_leave_out, sizeof(work->stick_leave_out), "%s",
                 app->launch_leave_out_saves);
    }
    player_app_discard_launch_request(app);
    snprintf(work->stick_written_by, sizeof(work->stick_written_by), "%s", app->player_version);
    if (app->headless_accept_presented_frames == 0u &&
        player_app_title_60hz_blocked(app, game_index)) {
        /* 60 FPS game logic is on and its package is gone: the original game
           is not started in its place. */
        player_app_set_error(
            app, "ENHANCEMENT_UNAVAILABLE", "60 FPS enhancement unavailable",
            "60 FPS game logic is on for this game, but its enhancement package is missing "
            "or not valid. Turn the enhancement off on the game's page to play the original "
            "game, or put the package back.",
            "Back to library", VIEW_LIBRARY);
        return false;
    }
    /* The texture pack is read now, as the runtime will read it: a pack that has gone or no
       longer reads is never used, whole or in part (contract section 6). The card says why and
       offers "Play without the pack", which starts this run with the pack left out and keeps the
       stored choice. The acceptance checkpoint runs authentic, so it has no pack. */
    if (app->headless_accept_presented_frames == 0u && !without_pack) {
        PlayerPlayResolved play;
        player_play_resolve(&app->settings, game->disc_id, &play);
        const char *pack = play.on && play.part[PLAYER_PART_TEXPACK] == 1
            ? player_settings_title_pack(&app->settings, game->disc_id) : NULL;
        PlayerTexturePackInfo info;
        if (pack && !player_texture_pack_inspect(pack, game->disc_id, &info)) {
            char message[640];
            snprintf(message, sizeof(message),
                     "The texture pack chosen for this game cannot be used: %s. Play without the "
                     "pack starts the game without it this time and keeps your choice. Fix the "
                     "pack where it is, or choose another, remove it or turn Texture pack off "
                     "on the game's Enhanced page.", info.error);
            player_app_set_error(app, "TEXTURE_PACK_REFUSED", "Texture pack not used", message,
                                 "Back to library", VIEW_LIBRARY);
            /* No child started: Copy details names no package for it (#2998). */
            app->last_error.about_launch = true;
            if (have_key) {
                snprintf(app->last_error.subject_disc_id, sizeof(app->last_error.subject_disc_id),
                         "%s", game->disc_id);
                snprintf(app->last_error.subject_iso_path,
                         sizeof(app->last_error.subject_iso_path), "%s", game->iso_path);
                app->last_error.retry = PLAYER_ERROR_RETRY_WITHOUT_PACK;
            }
            return false;
        }
    }
    /* A launch initiated by the player requests a GUI child by default, even if
       package preflight rejects it before launch-session preparation. */
    app->launch_session.config.gui_mode = !app->launch_headless;
    work->game_index = game_index;
    player_app_select_launch_game(app, game, &work->game);
    if (work->game.enhancement_package_id[0]) {
        player_app_enhancement_sources(app, &work->enhancement_sources);
    }
    if (root) {
        snprintf(work->package_root, sizeof(work->package_root), "%s", root);
        work->has_package_root = true;
    }
    work->settings = app->settings;
    if (work->settings.save_backup_keep > 0) {
        player_app_save_stamp_now(work->save_backup_stamp, sizeof(work->save_backup_stamp));
    }
    if (without_pack && player_settings_title_pack(&work->settings, game->disc_id)) {
        /* Only this launch's copy forgets the pack, so the runtime gets no folder and texpack is
           off on its line; the stored choice is unchanged. */
        (void)title_pack_store(&work->settings, game_key, NULL);
        player_dev_log_add(app, "launch", "%s: started without its texture pack, which cannot be used",
                           game_key);
    }
    work->launch_headless = app->launch_headless;
    work->headless_accept_presented_frames = app->headless_accept_presented_frames;
    work->cheats_session = app->cheats_session;
    snprintf(work->cheats_file, sizeof(work->cheats_file), "%s", app->cheats_session_file);
    /* The runtime's pause overlay draws with the UI fonts in the player's folder. */
    snprintf(work->ui_root, sizeof(work->ui_root), "%s", app->install_root);
    memcpy(work->launcher_display_bounds, app->launcher_display_bounds,
           sizeof(work->launcher_display_bounds));
    /* The boot-event marker and the input mapping are written here, on the
       thread that owns the app; the work only reads the resulting paths. */
    app->child_window_ready = false;
    app->child_first_frame = false;
    app->launch_running_check_logged = false;
    app->child_boot_event_seen = false;
    app->child_boot_wait_noted = false;
    app->launch_session.boot_event_file_path[0] = '\0';
    if (!player_prepare_boot_event_file(app)) {
        player_app_set_error(
            app,
            "LAUNCH_DETAILS_UNAVAILABLE",
            "Launch details unavailable",
            "Nakagawa couldn't save the game's launch details, so the game was not started. Check the app's cache folder and try again.",
            "Back to library",
            VIEW_LIBRARY
        );
        return false;
    }
    snprintf(work->boot_event_file_path, sizeof(work->boot_event_file_path), "%s",
             app->boot_event_file_path);
    snprintf(app->render_path_disc, sizeof(app->render_path_disc), "%s", game->disc_id);
    (void)player_resolve_input_profile(app, game, work->input_profile_path,
                                       sizeof(work->input_profile_path));
    /* Last, so no earlier refusal leaves it to free. NULL when the copy could not be made:
       a backup on the shared stick then fails visibly (player_save_backup_before_launch). */
    work->save_backup_library = NULL;
    work->save_backup_library_count = 0u;
    if (work->settings.save_backup_keep > 0) {
        work->save_backup_library =
            player_stick_library_copy(app, &work->save_backup_library_count);
    }
    /* Every refusal above is past: the running copy is marked out of date now, before the game
       can write, and the mark is taken back if the start then fails
       (player_app_save_export_launch_settled, from player_app_launch_finish). */
    player_save_export_launch_begin(app, game->disc_id);
    return true;
}

void player_launch_work_release(PlayerLaunchWork *work) {
    if (!work) return;
    free(work->save_backup_library);
    work->save_backup_library = NULL;
    work->save_backup_library_count = 0u;
}

static void player_save_backup_before_launch(PlayerLaunchWork *work);
static const char save_backup_redirected[] =
    "This launch uses a different save folder from the game's Saves page.";

static const char *player_android_package_inbox(const char *root, const GameRecord *game) {
    if (!root || !game ||
        game->is_sample || player_game_is_showcase(game) || !game->iso_path[0] ||
        game->enhancement_package_id[0]) return NULL;
    const char *inbox = nk_platform_android_package_inbox();
    char disc[PLAYER_DISC_ID_KEY_LEN], relative[64], path[NK_MAX_PATH];
    if (!inbox || !player_disc_id_key(game->disc_id, disc)) return NULL;
    snprintf(relative, sizeof(relative), "packages/%s", disc);
    if (!player_join_path(path, sizeof(path), root, relative) ||
        !nk_platform_path_missing(path)) return NULL;
    snprintf(relative, sizeof(relative), "packages/%s/%s", disc, NK_AOT_COMPLETION_MANIFEST);
    if (!player_join_path(path, sizeof(path), inbox, relative) ||
        !nk_platform_file_exists(path)) return NULL;
    return inbox;
}

bool player_app_android_package_available(const PlayerApp *app, const GameRecord *game) {
    char root[NK_MAX_PATH];
    return nk_platform_android_package_inbox() && app && !app->build_session.is_building &&
           player_app_data_root(app, root, sizeof(root)) &&
           player_android_package_inbox(root, game) != NULL;
}

void player_launch_work_run(PlayerLaunchWork *work) {
    if (!work) return;
    const GameRecord *game = &work->game;
    const char *root = work->has_package_root ? work->package_root : NULL;
    char default_root[NK_MAX_PATH];
    const char *package_root = root;
    work->installed_android_package = false;
    work->failed_step = PLAYER_LAUNCH_STEP_NONE;
    work->result = NK_OK;
    work->save_backup_error[0] = '\0';
    work->save_backup_redirected = false;
    if (!package_root) {
        if (nk_platform_get_app_data_dir(default_root, sizeof(default_root))) {
            package_root = default_root;
        } else {
            player_package_discovery_unavailable(work->package_error,
                                                 sizeof(work->package_error));
        }
    }
    const char *inbox = player_android_package_inbox(package_root, game);
    if (inbox) {
        if (!nk_launch_import_android_package(
                inbox, package_root, game, work->package_error, sizeof(work->package_error))) {
            work->failed_step = PLAYER_LAUNCH_STEP_PACKAGE;
            return;
        }
        work->installed_android_package = true;
    }
    NkRuntimePackageStatus package_status = package_root
        ? nk_launch_validate_runtime_package_for_launch(
            package_root, game, &work->enhancement_sources, NULL, work->package_error,
            sizeof(work->package_error))
        : NK_RUNTIME_PACKAGE_MISSING;
    /* An enhanced build has no developer-layout stand-in: it is valid or the
       launch stops here. */
    if (!player_runtime_available(package_status, game, root)) {
        work->failed_step = PLAYER_LAUNCH_STEP_PACKAGE;
        return;
    }
    char data_root_path[NK_MAX_PATH] = "";
    work->data_root_status = nk_launch_game_data_root_status(
        root, game, data_root_path, sizeof(data_root_path), work->data_root_reason,
        sizeof(work->data_root_reason));
    if (work->data_root_status != NK_LAUNCH_DATA_ROOT_READY &&
        work->data_root_status != NK_LAUNCH_DATA_ROOT_NOT_REQUIRED) {
        work->failed_step = PLAYER_LAUNCH_STEP_DATA_ROOT;
        return;
    }
    printf("[PLAYER] Preparing launch session for %s (%s)...\n", game->disc_id, game->title_name);

    NkLaunchSession *session = &work->session;
    work->result = nk_launch_prepare_session_with_declarations(
        session, game, root, &work->enhancement_sources);
    /* nk_launch defaults gui_mode to false for headless harnesses. */
    session->config.gui_mode = !work->launch_headless;
    snprintf(session->ui_root, sizeof(session->ui_root), "%s", work->ui_root);
    if (work->result != NK_OK) {
        printf("[PLAYER] Launch preparation failed: %s\n", session->last_error);
        work->failed_step = PLAYER_LAUNCH_STEP_PREPARE;
        return;
    }
    if (!memchr(work->guest_memory_channel, '\0', sizeof work->guest_memory_channel)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "The guest-memory channel name is not terminated.");
        work->failed_step = PLAYER_LAUNCH_STEP_PREPARE;
        work->result = NK_ERROR_GENERIC;
        return;
    }
    snprintf(session->config.guest_memory_channel,
             sizeof session->config.guest_memory_channel, "%s", work->guest_memory_channel);

    /* Apply user settings via typed runtime configuration */
    player_app_apply_settings_to_session(&work->settings, &session->config);
    if (work->input_profile_path[0]) {
        snprintf(session->config.input_profile_path,
                 sizeof(session->config.input_profile_path), "%s",
                 work->input_profile_path);
    }
    session->config.headless_accept_presented_frames =
        work->headless_accept_presented_frames;
    /* Cheats (#2639): the stored switch, or this session's --cheats, with the file
       --cheats-file named. The acceptance checkpoint is evidence of the game as it is, so it
       runs without them, and says so. */
    if (work->cheats_session) {
        session->config.cheats = true;
        snprintf(session->config.cheats_file, sizeof(session->config.cheats_file), "%s",
                 work->cheats_file);
    }
    if (session->config.cheats && work->headless_accept_presented_frames > 0u) {
        printf("[PLAYER] Cheats are off for this launch: the acceptance checkpoint needs a run "
               "without them\n");
        session->config.cheats = false;
        session->config.cheats_file[0] = '\0';
    }
    /* The play mode (#2055, src/rt/ace.h): this title's SR_ACE line, and in Enhanced or Ace the
       folder of the runtime's per-run report. The acceptance checkpoint is evidence, so it runs
       authentic. */
    {
        PlayerPlayResolved ace;
        player_play_config_session(&work->settings, game->disc_id,
                                   player_game_has_timing_package(game),
                                   work->headless_accept_presented_frames > 0u, &session->config,
                                   &ace);
        work->play_mode = ace.on ? ace.mode : PLAYER_PLAY_AUTHENTIC;
        if (ace.on && ace.ssaa_lowered) {
            printf("[PLAYER] Supersampling 4x runs at 2x at render scale %dx: 4x anyway is not "
                   "chosen\n", ace.render_scale);
        }
        /* The graphics preset (#2150) overlays the display rows for Enhanced and Ace only:
           an Authentic run keeps the user's own rows, since a render scale above 1x reaches
           guest VRAM (docs/ENHANCEMENT_CONTRACT.md 10.3). */
        player_session_apply_graphics_preset(&work->settings, ace.on, &session->config);
        session->config.ace_report_path[0] = '\0';
        if (ace.on && player_ace_report_path(session->user_data_root, game->disc_id,
                                             session->config.ace_report_path,
                                             sizeof(session->config.ace_report_path))) {
            char ace_dir[NK_MAX_PATH];
            int n = snprintf(ace_dir, sizeof(ace_dir), "%s%cace", session->user_data_root,
                             nk_platform_path_separator());
            /* Without the folder the runtime names the unwritten report and plays on. */
            if (n > 0 && (size_t)n < sizeof(ace_dir)) (void)nk_platform_mkdir_p(ace_dir);
        }
    }
    memcpy(session->config.launcher_display_bounds, work->launcher_display_bounds,
           sizeof(session->config.launcher_display_bounds));
    session->config.gui_mode = !work->launch_headless ||
        work->headless_accept_presented_frames > 0u;
    if (work->boot_event_file_path[0]) {
        snprintf(session->boot_event_file_path,
                 sizeof(session->boot_event_file_path), "%s",
                 work->boot_event_file_path);
    }

    player_save_backup_before_launch(work);
    if (work->save_backup_error[0]) {
        fprintf(stderr, "[PLAYER] SAVE_BACKUP_FAILED: %s: %s\n",
                game->disc_id, work->save_backup_error);
    } else if (work->save_backup_redirected) {
        fprintf(stderr, "[PLAYER] SAVE_BACKUP_SKIPPED: %s: %s\n",
                game->disc_id, save_backup_redirected);
    }

    printf("[PLAYER] Spawning runtime: %s (ISO: %s)\n", session->executable_path, session->iso_path);

    /* The shared stick's first move runs inside the start, on this worker (#2744). */
    snprintf(session->stick_written_by, sizeof(session->stick_written_by), "%s",
             work->stick_written_by);
    session->stick_leave_out_unreadable = work->stick_leave_out_unreadable;
    snprintf(session->stick_leave_out, sizeof(session->stick_leave_out), "%s",
             work->stick_leave_out);
    session->stick_move_step = work->stick_move_step;
    session->stick_move_context = work->stick_move_context;
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (!session->stick_move_step) session->stick_move_step = g_player_state_test_stick_move_step;
#endif
    work->result = nk_launch_start(session);
    session->stick_move_step = NULL;
    session->stick_move_context = NULL;
    if (work->result != NK_OK) {
        printf("[PLAYER] Runtime process spawn failed: %s\n", session->last_error);
        work->failed_step = PLAYER_LAUNCH_STEP_START;
    }
}

void player_app_library_notices_join(const PlayerApp *app, char *out, size_t out_size) {
    if (!out || out_size == 0u) return;
    out[0] = '\0';
    if (!app) return;
    const char *notices[] = {app->content_import_notice,
                             app->save_backup_failed ? NK_UI_STR(ADAPTER_SAVE_BACKUP_FAILED) : "",
                             app->data_folder_notice, app->library_notice, app->drop_notice,
                             app->cli_notice, app->kept_copies_notice};
    for (size_t i = 0u; i < sizeof(notices) / sizeof(notices[0]); ++i) {
        if (notices[i][0] == '\0') continue;
        size_t used = strlen(out);
        snprintf(out + used, out_size - used, "%s%s", used ? " " : "", notices[i]);
    }
}

/* The first move's kept copies (#2744), named once on the library: at most three saves, then
   how many more. Names only: the old folders and the save's place on the stick, never a path
   on this computer. */
#define PLAYER_KEPT_NOTICE_LINES 3u
static void player_app_set_kept_copies_notice(PlayerApp *app, const NkLaunchSession *session) {
    if (!session->stick_kept_count) return;
    char *notice = app->kept_copies_notice;
    const size_t size = sizeof(app->kept_copies_notice);
    size_t shown = 0u;
    snprintf(notice, size, "%s", NK_UI_STR(STICK_KEPT_NOTICE_LEAD));
    for (const char *line = session->stick_kept; *line && shown < PLAYER_KEPT_NOTICE_LINES;) {
        char row[sizeof(session->stick_kept)];
        size_t span = strcspn(line, "\n");
        if (span >= sizeof(row)) break;
        memcpy(row, line, span);
        row[span] = '\0';
        line += span + (line[span] ? 1u : 0u);
        char *stick = strchr(row, '\t');
        char *kept = stick ? strchr(stick + 1, '\t') : NULL;
        if (!kept) break;
        *stick++ = '\0';
        *kept++ = '\0';
        size_t used = strlen(notice);
        char text[sizeof(app->kept_copies_notice)];
        int n = snprintf(text, sizeof(text), NK_UI_STR(STICK_KEPT_NOTICE_LINE_FORMAT), row, stick,
                         kept, kept, row);
        if (n < 0 || (size_t)n + 1u >= size - used) break;
        snprintf(notice + used, size - used, " %s", text);
        ++shown;
    }
    if (session->stick_kept_count > shown) {
        size_t used = strlen(notice);
        char more[96];
        snprintf(more, sizeof(more), NK_UI_STR(STICK_KEPT_NOTICE_MORE_FORMAT),
                 (unsigned long)(session->stick_kept_count - shown));
        if (strlen(more) + 1u < size - used) snprintf(notice + used, size - used, " %s", more);
    }
    app->kept_copies_notice_visible = app->active_view == VIEW_LIBRARY;
    printf("[PLAYER] STICK_KEPT_COPIES: %lu saves of the first move are kept beside the shared "
           "Memory Stick\n", (unsigned long)session->stick_kept_count);
}

static bool player_launch_code_is(const char *reason, const char *code) {
    size_t length = strlen(code);
    return strncmp(reason, code, length) == 0 && (reason[length] == '\0' || reason[length] == ':');
}

/* True when one of a stick refusal's codes ("SAVES_NOT_MOVED: MIGRATION_NO_SPACE", reduced to
   its codes by the launch) is exactly code: a longer code that begins with it does not match. */
static bool player_stick_reason_names(const char *reason, const char *code) {
    for (const char *at = reason; *at;) {
        if (player_launch_code_is(at, code)) return true;
        const char *next = strstr(at, ": ");
        if (!next) break;
        at = next + 2;
    }
    return false;
}

/* The shared stick's refusals of a start (#2744), each on its own card, with the code and the
   named reason in the details. None names a path: saves paths stay out of the card, stdout
   and stderr. Cancel of the first move goes back to the library with no card. */
static bool player_app_stick_start_failure(PlayerApp *app, const PlayerLaunchWork *work) {
    const char *reason = app->launch_session.last_error;
    if (player_launch_code_is(reason, "SAVES_MOVE_CANCELLED")) {
        player_dev_log_add(app, "launch", "%s: the first move of the saves was cancelled; the "
                           "next start carries on", work->game.disc_id);
        player_app_set_view(app, VIEW_LIBRARY);
        return true;
    }
    if (player_launch_code_is(reason, "STICK_IN_USE")) {
        char message[512];
        const char *holder = reason[sizeof("STICK_IN_USE") - 1u] == ':'
            ? reason + sizeof("STICK_IN_USE: ") - 1u : "";
        if (holder[0]) {
            snprintf(message, sizeof(message), NK_UI_STR(ERROR_STICK_IN_USE_MESSAGE_FORMAT),
                     holder);
        } else {
            snprintf(message, sizeof(message), "%s", NK_UI_STR(ERROR_STICK_IN_USE_MESSAGE));
        }
        player_app_set_error(app, "STICK_IN_USE", NK_UI_STR(ERROR_STICK_IN_USE_TITLE), message,
                             "Back to library", VIEW_LIBRARY);
        player_set_boundary_text(app, "STICK_IN_USE");
        return true;
    }
    if (player_launch_code_is(reason, "HOMEBREW_FOLDER_TAKEN")) {
        player_app_set_error(app, "HOMEBREW_FOLDER_TAKEN",
                             NK_UI_STR(ERROR_HOMEBREW_FOLDER_TAKEN_TITLE),
                             NK_UI_STR(ERROR_HOMEBREW_FOLDER_TAKEN_MESSAGE), "Back to library",
                             VIEW_LIBRARY);
        player_set_boundary_text(app, reason);
        return true;
    }
    if (!player_launch_code_is(reason, "SAVES_NOT_MOVED") &&
        strncmp(reason, "SAVES_LAYOUT_", sizeof("SAVES_LAYOUT_") - 1u) != 0 &&
        strncmp(reason, "MIGRATION_", sizeof("MIGRATION_") - 1u) != 0) return false;
    const char *folders = app->launch_session.stick_move_folders;
    char message[1536];
    if (folders[0]) {
        /* Do not let a long list push the consequences of Start without off the card.
           Show whole names or a count, never a subset of the folders the retry will skip. */
        char named[64] = "";
        size_t used = 0u;
        unsigned count = 0u;
        for (const char *line = folders; *line;) {
            size_t span = strcspn(line, "\n");
            ++count;
            if (used < sizeof(named)) {
                int n = snprintf(named + used, sizeof(named) - used, "%s%.*s",
                                 used ? ", " : "", (int)span, line);
                used = n < 0 ? sizeof(named) : used + (size_t)n;
            }
            line += span;
            if (*line) ++line;
        }
        if (used >= sizeof(named))
            snprintf(named, sizeof(named), NK_UI_STR(ERROR_SAVES_FOLDER_COUNT_FORMAT), count);
        snprintf(message, sizeof(message),
                 player_stick_reason_names(reason, "MIGRATION_SOURCE_CHANGING")
                     ? NK_UI_STR(ERROR_SAVES_CHANGING_FORMAT)
                     : NK_UI_STR(ERROR_SAVES_UNREADABLE_FORMAT), named);
    }
    /* With no folder to name, the card follows the reason's codes, matched whole: a newer or
       damaged record, too little space, a damaged journal, a taken destination or a saves folder
       too deep for the move each name what helps; any other code gets the generic card, which
       promises nothing about what changed. */
    const char *title = NK_UI_STR(ERROR_SAVES_NOT_MOVED_TITLE);
    if (!folders[0]) {
        const char *text = NK_UI_STR(ERROR_SAVES_NOT_MOVED_MESSAGE);
        if (player_stick_reason_names(reason, "SAVES_LAYOUT_NEWER")) {
            title = NK_UI_STR(ERROR_SAVES_LAYOUT_NEWER_TITLE);
            text = NK_UI_STR(ERROR_SAVES_LAYOUT_NEWER_MESSAGE);
        } else if (player_stick_reason_names(reason, "SAVES_LAYOUT_DAMAGED")) {
            title = NK_UI_STR(ERROR_SAVES_LAYOUT_DAMAGED_TITLE);
            text = NK_UI_STR(ERROR_SAVES_LAYOUT_DAMAGED_MESSAGE);
        } else if (player_stick_reason_names(reason, "MIGRATION_NO_SPACE")) {
            title = NK_UI_STR(ERROR_SAVES_NO_SPACE_TITLE);
            text = NK_UI_STR(ERROR_SAVES_NO_SPACE_MESSAGE);
        } else if (player_stick_reason_names(reason, "MIGRATION_JOURNAL_DAMAGED")) {
            title = NK_UI_STR(ERROR_SAVES_JOURNAL_DAMAGED_TITLE);
            text = NK_UI_STR(ERROR_SAVES_JOURNAL_DAMAGED_MESSAGE);
        } else if (player_stick_reason_names(reason, "MIGRATION_DESTINATION_CONFLICT")) {
            title = NK_UI_STR(ERROR_SAVES_CONFLICT_TITLE);
            text = NK_UI_STR(ERROR_SAVES_CONFLICT_MESSAGE);
        } else if (player_stick_reason_names(reason, "MIGRATION_PATH_TOO_LONG")) {
            /* Every route that names it writes only Nakagawa's own records and copies, never an
               old save folder; the first check runs before any record is written. */
            title = NK_UI_STR(ERROR_SAVES_PATH_TOO_LONG_TITLE);
            text = NK_UI_STR(ERROR_SAVES_PATH_TOO_LONG_MESSAGE);
        } else if (!player_launch_code_is(reason, "SAVES_NOT_MOVED")) {
            /* A layout or move code of its own, not named with SAVES_NOT_MOVED: the saves
               were not being moved, so the title does not say so. */
            title = NK_UI_STR(ERROR_SAVES_NOT_READY_TITLE);
        }
        snprintf(message, sizeof(message), "%s", text);
    }
    player_app_set_error(app, "SAVES_NOT_MOVED", title, message, "Back to library", VIEW_LIBRARY);
    player_set_boundary_text(app, reason);
    app->last_error.about_launch = true;
    char key[PLAYER_DISC_ID_KEY_LEN];
    if (folders[0] && player_disc_id_key(work->game.disc_id, key)) {
        snprintf(app->last_error.subject_disc_id, sizeof(app->last_error.subject_disc_id), "%s",
                 work->game.disc_id);
        snprintf(app->last_error.subject_iso_path, sizeof(app->last_error.subject_iso_path), "%s",
                 work->game.iso_path);
        snprintf(app->last_error.leave_out_saves, sizeof(app->last_error.leave_out_saves), "%s",
                 folders);
        app->last_error.leave_out_unreadable =
            player_stick_reason_names(reason, "MIGRATION_SOURCE_UNREADABLE");
        app->last_error.retry = PLAYER_ERROR_RETRY_WITHOUT_SAVES;
    }
    return true;
}

static bool player_app_launch_finish_steps(PlayerApp *app, PlayerLaunchWork *work);

bool player_app_launch_finish(PlayerApp *app, PlayerLaunchWork *work) {
    if (!app || !work) return false;
    bool started = player_app_launch_finish_steps(app, work);
    /* Copy saves out (#4495): only a game that started can have changed a copy's saves. */
    player_app_save_export_launch_settled(app, work->game.disc_id, started);
    return started;
}

static bool player_app_launch_finish_steps(PlayerApp *app, PlayerLaunchWork *work) {
    player_launch_work_release(work);
    if (work->installed_android_package) player_app_runtime_package_cache_invalidate(app);
    int game_index = work->game_index;
    app->save_backup_failed = work->save_backup_error[0] != '\0';
    if (app->save_backup_failed) {
        player_dev_log_add(app, "saves", "SAVE_BACKUP_FAILED: %s: %s",
                           work->game.disc_id, work->save_backup_error);
    } else if (work->save_backup_redirected) {
        player_dev_log_add(app, "saves", "SAVE_BACKUP_SKIPPED: %s: %s",
                           work->game.disc_id, save_backup_redirected);
    }
    if (work->failed_step == PLAYER_LAUNCH_STEP_PACKAGE) {
        player_app_set_error(app, "RUNTIME_PACKAGE_NOT_READY", "Game not ready",
                             "This game isn't ready to start yet. Build or repair its game files, then try again.",
                             "Back to library", VIEW_LIBRARY);
        player_set_boundary_text(app, work->package_error[0] ? work->package_error :
                                     "Runtime package is missing or incompatible.");
        return false;
    }
    if (work->failed_step == PLAYER_LAUNCH_STEP_DATA_ROOT) {
        NkLaunchDataRootStatus data_root_status = work->data_root_status;
        player_app_set_error(app,
                             data_root_status == NK_LAUNCH_DATA_ROOT_MISSING
                                 ? "TITLE_DATA_MISSING" : "TITLE_PROFILE_INVALID",
                             data_root_status == NK_LAUNCH_DATA_ROOT_MISSING
                                 ? "Game data missing" : "Game settings unavailable",
                             data_root_status == NK_LAUNCH_DATA_ROOT_MISSING
                                 ? "This game needs its data files before it can start. Add the missing files, then try again."
                                 : "This game's title settings could not be checked. Review the details and try again.",
                             "Back to library", VIEW_LIBRARY);
        player_set_boundary_text(app, work->data_root_reason[0] ? work->data_root_reason :
                                     "The title data folder could not be resolved.");
        return false;
    }
    /* From here the prepared session is the app's, started or not, as it was
       when the launch prepared app->launch_session in place. */
    app->launch_session = work->session;
    /* The app's copy holds the stick lock now; the work's is never released. */
    memset(&work->session.shared_stick_lock, 0, sizeof(work->session.shared_stick_lock));
    app->stick_move_active = false;
    app->stick_move_cancel_requested = false;
    if (work->failed_step == PLAYER_LAUNCH_STEP_PREPARE) {
        if (app->boot_event_file_path[0]) (void)nk_remove_utf8(app->boot_event_file_path);
        const char *err_code = "RUNTIME_NOT_FOUND";
        const char *err_title = "Recompiled game not available";
        if (work->result == NK_ERROR_INVALID_EXECUTABLE) {
            err_code = "STAGED_EXECUTABLE_INVALID";
            err_title = "Prepared game file is invalid";
        } else if (strstr(app->launch_session.last_error, "manifest") != NULL ||
            strstr(app->launch_session.last_error, "profile") != NULL ||
            strstr(app->launch_session.last_error, "catalogue") != NULL ||
            strstr(app->launch_session.last_error, "catalog") != NULL) {
            err_code = "MANIFEST_MISMATCH";
            err_title = "Game manifest mismatch";
        }
        player_app_set_error(
            app,
            err_code,
            err_title,
            app->launch_session.last_error[0] ? app->launch_session.last_error : "The recompiled game binary or configuration could not be found.",
            "Back to library",
            VIEW_LIBRARY
        );
        return false;
    }
    if (work->failed_step == PLAYER_LAUNCH_STEP_START) {
        if (app->boot_event_file_path[0]) (void)nk_remove_utf8(app->boot_event_file_path);
        if (player_app_stick_start_failure(app, work)) return false;
        /* Windows Security or a policy refused the game's program: say so, and
           name what Windows reported, instead of a generic launch failure. */
        NkSpawnBlockReport block;
        if (nk_launch_describe_spawn_block(app->launch_session.process.spawn_error,
                                           "the game", "game",
                                           app->launch_session.executable_path, &block)) {
            player_app_set_error(app, block.code, block.title, block.message,
                                 "Back to library", VIEW_LIBRARY);
            player_set_boundary_text(app, block.details);
            fprintf(stderr, "[PLAYER] %s: %s\n", block.code, block.details);
            return false;
        }
        player_app_set_error(
            app,
            "PROCESS_SPAWN_FAILED",
            "Couldn't launch the game",
            app->launch_session.last_error[0] ? app->launch_session.last_error : "The operating system could not start the game's program.",
            "Back to library",
            VIEW_LIBRARY
        );
        return false;
    }

    app->is_game_running = true;
    app->launch_time_ms = 0;
    /* What Discord status shows while it runs (#2259): the title from the disc's own
       metadata, the play mode and the start time; nothing else about the game or the PC. */
    snprintf(app->running_title, sizeof(app->running_title), "%s", work->game.title_name);
    snprintf(app->running_iso_path, sizeof(app->running_iso_path), "%s", work->game.iso_path);
    app->running_play_mode = work->play_mode;
    if (work->play_mode != PLAYER_PLAY_AUTHENTIC &&
        app->launch_session.config.present_upscale == NK_PRESENT_UPSCALE_FSR1) {
        app->fsr1_session_preset = work->settings.graphics_preset;
    }
    const PlayerGraphicsPresetRow *preset = player_graphics_preset_row(work->settings.graphics_preset);
    if (work->play_mode != PLAYER_PLAY_AUTHENTIC && preset && preset->part[PLAYER_PART_TWIN] == 1) {
        PlayerPlayResolved requested;
        player_play_resolve(&work->settings, work->game.disc_id, &requested);
        if (requested.on && requested.part[PLAYER_PART_TWIN] == 1)
            app->twin_session_preset = work->settings.graphics_preset;
    }
    app->running_start_ms = (int64_t)time(NULL) * 1000;
    /* The library may have changed while the work ran: find the game again. */
    if (game_index < 0 || game_index >= app->game_count ||
        strcmp(app->games[game_index].disc_id, work->game.disc_id) != 0 ||
        strcmp(app->games[game_index].iso_path, work->game.iso_path) != 0) {
        /* Its own image: another card can have the same disc ID (audit 2026-11-17). */
        game_index = player_app_find_built_game(app, work->game.disc_id, work->game.iso_path);
    }
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    if (tm_info && game_index >= 0) {
        strftime(app->games[game_index].last_played, sizeof(app->games[game_index].last_played),
                 "%Y-%m-%d %H:%M", tm_info);
        /* A bundled demo or sample that ran is not a library title: its last-played
         * time stays in memory and the library file is left as the user made it. */
        if (app->library.library_path[0] && !app->games[game_index].is_sample) {
            /* A last-played time the library file did not take is said in the
               developer log, not dropped (audit 2026-11-17). */
            NkResult saved = nk_library_add_or_update(&app->library, &app->games[game_index]);
            if (saved == NK_OK) {
                saved = nk_library_commit_entry(&app->library, &app->games[game_index],
                                                app->library.library_path);
            }
            if (saved != NK_OK) {
                player_dev_log_add(app, "library",
                                   "%s: the last-played time could not be saved to the "
                                   "library file (%d)", work->game.disc_id, (int)saved);
            }
        }
    }
    player_app_set_kept_copies_notice(app, &app->launch_session);
    printf("[PLAYER] Game started successfully (PID: %d)!\n", app->launch_session.process.process_id);
    player_dev_log_add(app, "launch", "started %s (%s)", work->game.disc_id,
                       work->game.title_name);
    return true;
}

bool player_app_launch_game(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    PlayerLaunchWork *work = (PlayerLaunchWork *)malloc(sizeof(*work));
    if (!work) return false;
    bool started = player_app_launch_begin(app, game_index, work);
    if (started) {
        player_launch_work_run(work);
        started = player_app_launch_finish(app, work);
    }
    free(work);
    return started;
}

void player_app_discard_launch_request(PlayerApp *app) {
    app->request_launch = false;
    app->launch_without_pack[0] = '\0';
    app->launch_leave_out_key[0] = '\0';
    app->launch_leave_out_saves[0] = '\0';
    app->launch_leave_out_unreadable = false;
}

int player_app_take_launch_request(PlayerApp *app, bool launch_job_outstanding) {
    if (!app->request_launch) return -1;
    int index = app->request_launch_index;
    app->request_launch = false;
    if (launch_job_outstanding || app->launch_pending || app->is_game_running ||
        index < 0 || index >= app->game_count) {
        player_app_discard_launch_request(app);
        return -1;
    }
    /* Leave the choices for launch_begin to copy into the work. */
    return index;
}

void player_app_request_launch(PlayerApp *app, int game_index) {
    if (!app) return;
    /* Only a refusal card arms choices, after it has queued its own retry. */
    player_app_discard_launch_request(app);
    if (game_index < 0 || game_index >= app->game_count) return;
    /* A package that is being rebuilt is about to be replaced: its game waits
       until the rebuild ends (its card says so). */
    if (app->build_session.is_building &&
        strcmp(app->build_session.disc_id, app->games[game_index].disc_id) == 0) {
        player_dev_log_add(app, "launch", "%s: not started while its package rebuilds",
                           app->games[game_index].disc_id);
        return;
    }
    app->request_launch = true;
    app->request_launch_index = game_index;
}

static bool player_copy_bounded_text(char *destination, size_t destination_size,
                                     const char *source) {
    return nk_shared_text_copy(destination, destination_size, source,
                               NK_SHARED_TEXT_COPY_REQUIRE_FIT);
}

static bool player_plan_take_entry(PlayerStagePlan *plan, const NkTitleEntry *entry) {
    if (!entry || entry->loose_content_root_count < 0 ||
        entry->loose_content_root_count > NK_TITLE_MAX_LOOSE_CONTENT_ROOTS ||
        (entry->loose_content_root_count != 0 && !entry->loose_content_roots)) return false;
    if (entry->data_root &&
        !player_copy_bounded_text(plan->data_root, sizeof(plan->data_root), entry->data_root)) {
        return false;
    }
    for (int i = 0; i < entry->loose_content_root_count; i++) {
        const NkLooseContentRoot *binding = &entry->loose_content_roots[i];
        if (!binding->root ||
            !player_copy_bounded_text(plan->root_storage[i], sizeof(plan->root_storage[i]),
                               binding->root)) return false;
        plan->roots[i] = plan->root_storage[i];
        plan->request.loose_content_root_count++;
    }
    return true;
}

bool player_app_build_stage_plan(const PlayerApp *app, const GameRecord *game,
                                 PlayerStagePlan *plan) {
    if (!game || !plan) return false;
    memset(plan, 0, sizeof(*plan));
    if (!player_copy_bounded_text(plan->iso_path, sizeof(plan->iso_path), game->iso_path) ||
        !player_copy_bounded_text(plan->disc_id, sizeof(plan->disc_id), game->disc_id) ||
        !player_copy_bounded_text(plan->disc_version, sizeof(plan->disc_version),
                           game->disc_version) ||
        !nk_platform_get_app_data_dir(plan->user_data_root,
                                      sizeof(plan->user_data_root))) return false;
    plan->request.iso_path = plan->iso_path;
    plan->request.user_data_root = plan->user_data_root;
    plan->request.disc_id = plan->disc_id;
    plan->request.disc_version = plan->disc_version;
    plan->request.loose_content_roots = plan->roots;
    plan->request.data_root = plan->data_root;

    bool valid;
    if (game->is_experimental) {
        char profile_hash[65];
        char error[256];
        /* The profile lives where the import wrote it and the build reads it: the
           runtime root when one is set. The staged files stay in the per-user root. */
        char profile_root[NK_MAX_PATH];
        NkTitleEntrySnapshot snapshot = {0};
        valid = player_app_data_root(app, profile_root, sizeof(profile_root)) &&
                nk_title_manifest_read_experimental_profile(
                    profile_root, game->disc_id, game->title_id,
                    game->selected_executable, &snapshot, profile_hash, error,
                    sizeof(error)) &&
                snapshot.entry.id && strcmp(snapshot.entry.id, game->title_id) == 0 &&
                snapshot.entry.primary_disc_id &&
                strcmp(snapshot.entry.primary_disc_id, game->disc_id) == 0 &&
                player_plan_take_entry(plan, &snapshot.entry);
        nk_title_catalog_snapshot_release(&snapshot);
    } else {
        nk_title_catalog_lock();
        const NkTitleEntry *by_disc = game->disc_id[0]
            ? nk_title_catalog_find_by_disc_id_locked(game->disc_id) : NULL;
        const NkTitleEntry *by_id = game->title_id[0]
            ? nk_title_catalog_find_by_id_locked(game->title_id) : NULL;
        if (!by_disc) {
            /* Not catalogued by disc: only the executable is staged. */
            valid = true;
        } else if (game->title_id[0] && (!by_id || strcmp(by_disc->id, by_id->id) != 0)) {
            valid = false;
        } else {
            valid = player_plan_take_entry(plan, by_disc);
        }
        nk_title_catalog_unlock();
    }
    if (!valid) {
        plan->request.loose_content_root_count = 0;
        plan->data_root[0] = '\0';
    }
    return valid;
}

bool player_app_inspected_game_needs_staging(const PlayerApp *app) {
    if (!app || !app->inspecting_game.disc_id[0]) return false;
    /* A disc already in the library keeps its staged files: judge the record
       ADD TO LIBRARY will actually save. */
    GameRecord merged = app->inspecting_game;
    const GameRecord *replaced = nk_library_find_replaced(&app->library, &merged);
    if (replaced) (void)player_merge_readded_game(replaced, &merged);
    PlayerStagePlan *plan = (PlayerStagePlan *)calloc(1, sizeof(*plan));
    bool takes_data_from_disc = plan && player_app_build_stage_plan(app, &merged, plan) &&
                                player_stage_title_takes_data_from_disc(&plan->request);
    free(plan);
    if (!takes_data_from_disc) return false;
    return player_app_game_data_root_status(app, &merged, NULL, 0, NULL, 0) !=
           NK_LAUNCH_DATA_ROOT_READY;
}

bool player_app_add_inspected_game(PlayerApp *app) {
    if (!app) return false;
    if (player_app_inspected_game_needs_staging(app)) {
        player_app_start_setup_wizard(app);
        player_app_wizard_begin_extraction(app);
        return true;
    }
    if (!player_app_add_game(app, &app->inspecting_game)) return false;
    player_app_set_view(app, VIEW_LIBRARY);
    return true;
}

bool player_app_register_staged_game(PlayerApp *app) {
    if (!app || !app->inspecting_game.disc_id[0] ||
        !app->inspecting_game.assets_staged ||
        !app->inspecting_game.prepared_root[0]) return false;

    if (!player_app_add_game(app, &app->inspecting_game)) return false;
    int index = player_app_find_added_game(app, &app->inspecting_game);
    if (index < 0) return false;
    app->selected_game_index = index;
    app->wizard.step = WIZARD_STEP_READY_LAUNCH;
    app->active_view = PLAYER_VIEW_READY_LIBRARY;
    return true;
}

void player_app_stop_game(PlayerApp *app) {
    player_app_stop_game_with_log(app, NULL, 0);
}

void player_app_stop_game_with_log(PlayerApp *app, char *path, size_t size) {
    if (path && size) path[0] = '\0';
    if (!app) return;
    if (!app->is_game_running) {
        app->close_confirmation_pending = false;
        player_clear_stalled_game_notice(app, true);
        return;
    }
    printf("[PLAYER] Stopping active game session...\n");
    nk_launch_stop(&app->launch_session);
    player_read_boot_events(app, false);
    app->is_game_running = false;
    app->close_confirmation_pending = false;
    app->child_window_ready = false;
    app->child_first_frame = false;
    player_clear_stalled_game_notice(app, true);
    if (app->boot_event_file_path[0]) {
        /* The run's output stays in the logs folder (#1303). */
        char kept_log[NK_MAX_PATH];
        if (nk_launch_keep_run_log(app->boot_event_file_path, app->launch_session.disc_id,
                                   kept_log, sizeof(kept_log))) {
            player_dev_log_add(app, "runtime", "game output kept in %s", kept_log);
            (void)nk_remove_utf8(app->boot_event_file_path);
            if (path && size) snprintf(path, size, "%s", kept_log);
        } else {
            /* The cache file is then the run's only output: it stays, as on the
               other stop paths (audit 2026-11-17). */
            player_dev_log_add(app, "runtime",
                               "game output could not be kept in the logs folder");
        }
    }
}

/* The problem report's Details for a stopped stall. The original fields keep their order; a
   runtime that reports its RUNNING thread (#2875) adds the count and, when one is running, the
   busy thread: a thread that never blocks starves the ones listed before it. */
static void player_format_stall_details(const PlayerApp *app, char *out, size_t out_size) {
    int n = snprintf(out, out_size,
                     "%s=%u seconds=%u; scheduler summary: "
                     "ready=%u delay=%u wait=%u spin=%u",
                     app->stalled_game_dark_picture ? "dark_vblanks" : "no_frame_vblanks",
                     app->stalled_game_no_frame_vblanks, app->stalled_game_seconds,
                     app->stalled_game_ready, app->stalled_game_delay,
                     app->stalled_game_wait, app->stalled_game_spin);
    if (n < 0 || (size_t)n >= out_size || !app->stalled_game_running_known) return;
    int m = snprintf(out + n, out_size - (size_t)n, " running=%u", app->stalled_game_running);
    if (m < 0 || (size_t)(n + m) >= out_size || !app->stalled_game_busy_known) return;
    n += m;
    (void)snprintf(out + n, out_size - (size_t)n,
                   "; busy thread uid=0x%x priority=%d last import %s -> 0x%08x x%u",
                   app->stalled_game_busy_uid, (int)app->stalled_game_busy_priority,
                   app->stalled_game_busy_import[0] ? app->stalled_game_busy_import : "-",
                   app->stalled_game_busy_import_ret, app->stalled_game_busy_repeats);
}

void player_app_stop_stalled_game(PlayerApp *app) {
    if (!app || !app->is_game_running || !app->stalled_game_notice_visible) return;

    char disc_id[sizeof(app->launch_session.disc_id)];
    snprintf(disc_id, sizeof(disc_id), "%s", app->launch_session.disc_id);
    char stall_details[384];
    player_format_stall_details(app, stall_details, sizeof(stall_details));

    printf("[PLAYER] Stopping stalled game session...\n");
    nk_launch_stop(&app->launch_session);
    player_read_boot_events(app, false);
    app->is_game_running = false;
    app->close_confirmation_pending = false;
    app->child_window_ready = false;
    app->child_first_frame = false;

    char kept_log[NK_MAX_PATH] = "";
    if (app->boot_event_file_path[0]) {
        if (nk_launch_keep_run_log(app->boot_event_file_path, disc_id,
                                   kept_log, sizeof(kept_log))) {
            player_dev_log_add(app, "runtime", "game output kept in %s", kept_log);
            (void)nk_remove_utf8(app->boot_event_file_path);
        } else {
            player_dev_log_add(app, "runtime",
                               "game output could not be kept in the logs folder");
        }
    }
    const char *run_log = kept_log[0] ? kept_log : app->boot_event_file_path;
    player_app_set_game_stop_error(app,
                                   app->stalled_game_dark_picture ? "RUNTIME_NO_PICTURE"
                                                                  : "RUNTIME_NO_NEW_FRAMES",
                                   stall_details,
                                   0u, 0, 0u, disc_id, run_log);
    player_clear_stalled_game_notice(app, true);
}

void player_app_keep_waiting_for_stalled_game(PlayerApp *app) {
    if (!app || !app->is_game_running || !app->stalled_game_notice_visible) return;
    app->stalled_game_notice_visible = false;
    app->stalled_game_notice_dismissed = true;
    app->stalled_game_restore_game_front_requested = true;
}

void player_app_apply_settings_to_session(const PlayerSettings *settings,
                                          NkRuntimeConfig *config) {
    if (!settings || !config) return;
    config->resolution_scale = settings->resolution_scale;
    config->present_scaling = settings->present_scaling;
    config->fps_cap = settings->fps_cap;
    config->vsync = settings->vsync;
    config->fullscreen = settings->fullscreen;
    config->master_volume = settings->master_volume;
    config->developer_mode = settings->developer_mode;
    /* Only the server the consent card named connects (#1139). */
    config->online_play = player_app_online_play_consented(settings);
    config->online_play_port_offset = settings->online_play_port_offset <= 65535u
        ? settings->online_play_port_offset : NK_RELAY_PORT_OFFSET;
    if (config->online_play) {
        snprintf(config->online_play_server, sizeof(config->online_play_server), "%s",
                 settings->online_play_server);
    } else {
        config->online_play_server[0] = '\0';
    }
    config->cheats = settings->cheats;
    snprintf(config->nickname, sizeof(config->nickname), "%s", settings->nickname);
    config->reduce_motion = settings->reduce_motion_choice == PLAYER_SYSTEM_CHOICE_ON
        ? NK_REDUCE_MOTION_ON
        : settings->reduce_motion_choice == PLAYER_SYSTEM_CHOICE_OFF ? NK_REDUCE_MOTION_OFF
                                                                     : NK_REDUCE_MOTION_SYSTEM;
}

/* The NK_INPUT_PROFILE path `game` launches with, written to `out`; `out` is
 * left as it was when there is no path to hand over. */
static NkResult player_resolve_input_profile(PlayerApp *app, const GameRecord *game,
                                             char *out, size_t out_size) {
    if (!app) return NK_ERROR_GENERIC;
    app->input_profile_notice[0] = '\0';
    if (!game || !game->disc_id[0] || !out || out_size == 0) return NK_ERROR_GENERIC;

    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
    if (!input_settings_has_title_mapping(&app->input_settings, game->disc_id)) {
        /* No per-title entry: the disc runs the global mapping, which is the
         * file the player already owns and the runtime already resolves. */
        if (app->input_settings.profile_path[0]) {
            snprintf(out, out_size, "%s", app->input_settings.profile_path);
        }
        return NK_OK;
    }

    char path[NK_MAX_PATH] = {0};
    char reason[96] = {0};
    NkResult res = input_settings_write_disc_profile(&app->input_settings, game->disc_id,
                                                     path, sizeof(path), diag, sizeof(diag));
    if (res != NK_OK) {
        snprintf(reason, sizeof(reason), "%.95s", diag);
        snprintf(app->input_profile_notice, sizeof(app->input_profile_notice),
                 "Mapping for %s could not be handed to the game (%.48s); it starts on the global mapping.",
                 game->disc_id, reason[0] ? reason : "unknown reason");
        printf("[PLAYER] %s\n", app->input_profile_notice);
        return res;
    }

    snprintf(out, out_size, "%s", path);
    return NK_OK;
}

NkResult player_app_apply_input_profile_to_session(PlayerApp *app, const GameRecord *game) {
    if (!app) return NK_ERROR_GENERIC;
    return player_resolve_input_profile(app, game, app->launch_session.config.input_profile_path,
                                        sizeof(app->launch_session.config.input_profile_path));
}

static bool player_read_semantic_stop(const char *path, char *boundary,
                                     size_t boundary_size,
                                     unsigned int *issue_number) {
    static const char prefix[] =
        "BOOT_EVENT phase=stop reason=semantic-boundary boundary=";
    if (boundary && boundary_size) boundary[0] = '\0';
    if (issue_number) *issue_number = 0;
    if (!path || !path[0] || !boundary || boundary_size == 0 || !issue_number) {
        return false;
    }
    FILE *events = nk_fopen_utf8(path, "rb");
    if (!events) return false;
    char line[512];
    bool found = false;
    /* Only a line's start is read as an event: the guest's and the runtime's own
       output share the file, and a later chunk of a long line is not a line
       (audit 2026-11-17). */
    bool at_line_start = true;
    while (fgets(line, sizeof(line), events)) {
        size_t chunk_len = strlen(line);
        bool chunk_at_start = at_line_start;
        at_line_start = chunk_len > 0 && line[chunk_len - 1u] == '\n';
        if (!chunk_at_start) continue;
        if (strncmp(line, prefix, sizeof(prefix) - 1u) != 0) continue;
        const char *start = line + sizeof(prefix) - 1u;
        const char *separator = strchr(start, ' ');
        const char *line_end = strpbrk(start, "\r\n");
        const char *issue = separator ? strstr(separator, " issue=") : NULL;
        if (separator && !issue) continue;
        const char *name_end = separator ? separator : line_end;
        if (!name_end || name_end <= start) continue;
        size_t name_len = (size_t)(name_end - start);
        if (name_len == 0 || name_len >= boundary_size || name_len >= 96u) continue;
        bool valid_name = true;
        for (size_t i = 0; i < name_len; i++) {
            unsigned char ch = (unsigned char)start[i];
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-')) {
                valid_name = false;
                break;
            }
        }
        if (!valid_name) continue;
        unsigned long parsed = 0;
        if (issue) {
            const char *digits = issue + 7;
            char *digits_end = NULL;
            parsed = strtoul(digits, &digits_end, 10);
            if (digits_end == digits || parsed == 0 || parsed > 9999ul ||
                (*digits_end != '\n' && *digits_end != '\r' && *digits_end != '\0')) {
                continue;
            }
        }
        memcpy(boundary, start, name_len);
        boundary[name_len] = '\0';
        *issue_number = (unsigned int)parsed;
        found = true;
    }
    fclose(events);
    return found;
}

#define PLAYER_STALLED_NOTICE_SECONDS 30u
#define PLAYER_BOOT_EVENT_LINE_MAX 1024u

/* ---- Render notice (#2151) --------------------------------------------------
   The runtime reports how it draws the picture (nk_render_path_event_format); a slower
   path than the one it asked for is named on the game's page, as a fact with what may fix
   it, never as a failure. */

bool player_render_notice_text(NkRenderFallback fallback, const char **heading,
                               const char **text) {
    const char *h = NULL;
    const char *t = NULL;
    switch (fallback) {
        case NK_RENDER_FALLBACK_GDI_PRESENTER:
            h = "Drawn in software";
            t = "Vulkan did not start on this PC, so this game is drawn in software and shown "
                "in a basic Windows window. The Internal resolution setting has no effect, and "
                "the game may run slower. Updating the graphics driver may help.";
            break;
        case NK_RENDER_FALLBACK_SOFTWARE_GE:
            h = "Drawn in software";
            t = "The GPU renderer did not start on this PC, so this game is drawn in software. "
                "The Internal resolution setting has no effect, and the game may run slower. "
                "Updating the graphics driver may help.";
            break;
        case NK_RENDER_FALLBACK_VULKAN_CPU:
            h = "Drawn in software";
            t = "Vulkan is running on the CPU, so the game may run slower. Selecting a graphics card "
                "or updating its driver may help.";
            break;
        case NK_RENDER_FALLBACK_NONE:
        case NK_RENDER_FALLBACK_COUNT:
        default:
            break;
    }
    if (heading) *heading = h;
    if (text) *text = t;
    return h != NULL;
}

/* The effects in words, in NkRenderEffect order. */
static const char *const player_render_effect_words[NK_RENDER_EFFECT_COUNT] = {
    "stencil effects", "colour-test effects", "logic operations", "partial colour writes",
    "pictures drawn in main memory", "wide frame buffers", "mipmapped textures", "lines",
    "points"
};

bool player_render_effects_text(uint16_t effects, char *out, size_t out_capacity) {
    int total = 0;
    int done = 0;
    size_t used = 0u;
    if (!out || out_capacity == 0u) return false;
    out[0] = '\0';
    for (int i = 0; i < NK_RENDER_EFFECT_COUNT; ++i) total += (effects >> i) & 1u;
    if (total == 0) return false;
    int n = snprintf(out, out_capacity,
                     "Some of this game's drawing is done in software because the GPU renderer "
                     "cannot draw it: ");
    if (n < 0 || (size_t)n >= out_capacity) {
        out[0] = '\0';
        return false;
    }
    used = (size_t)n;
    for (int i = 0; i < NK_RENDER_EFFECT_COUNT; ++i) {
        if (!((effects >> i) & 1u)) continue;
        const char *sep = done == 0 ? "" : done == total - 1 ? " and " : ", ";
        n = snprintf(out + used, out_capacity - used, "%s%s", sep, player_render_effect_words[i]);
        if (n < 0 || used + (size_t)n >= out_capacity) {
            out[0] = '\0';
            return false;
        }
        used += (size_t)n;
        done++;
    }
    n = snprintf(out + used, out_capacity - used, ". The game may run slower.");
    if (n < 0 || used + (size_t)n >= out_capacity) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static bool player_app_render_base_notice(const PlayerApp *app, const char *disc_id,
                                          const char **heading, const char **text) {
    if (heading) *heading = NULL;
    if (text) *text = NULL;
    if (!app || !disc_id || !disc_id[0] || !app->render_path_known ||
        strcmp(app->render_path_disc, disc_id) != 0 ||
        (unsigned)app->render_path.fallback >= NK_RENDER_FALLBACK_COUNT) {
        return false;
    }
    if (app->render_path.fallback != NK_RENDER_FALLBACK_NONE) {
        if (app->render_notice_hidden[app->render_path.fallback]) return false;
        return player_render_notice_text(app->render_path.fallback, heading, text);
    }
    /* Hidden only when this game hid every effect it reports now. */
    const uint16_t hidden =
        strcmp(app->render_effects_hidden_disc, disc_id) == 0 ? app->render_effects_hidden : 0u;
    if (!app->render_path.gpu_ge || (app->render_effects & (uint16_t)~hidden) == 0u ||
        !app->render_effects_text[0]) {
        return false;
    }
    if (heading) *heading = "Partly drawn in software";
    if (text) *text = app->render_effects_text;
    return true;
}

static int player_render_feature_dismissal_index(const PlayerApp *app) {
    for (int i = 0; i < app->render_feature_dismissal_count; ++i) {
        if (strcmp(app->render_feature_dismissals[i].disc_id, app->render_path_disc) == 0)
            return i;
    }
    return -1;
}

static uint32_t player_render_features_visible(const PlayerApp *app) {
    if (!app->render_path_known || !app->render_path.missing_features) return 0u;
    const int index = player_render_feature_dismissal_index(app);
    const uint32_t hidden = index >= 0 ? app->render_feature_dismissals[index].features : 0u;
    return app->render_path.missing_features & ~hidden;
}

static bool player_render_features_text(uint32_t features, char *out, size_t capacity) {
    static const char *const words[NK_RENDER_FEATURE_COUNT] = {
        NK_UI_STR(RENDER_FEATURE_ANISOTROPY), NK_UI_STR(RENDER_FEATURE_ANISOTROPY_LEVEL),
        NK_UI_STR(RENDER_FEATURE_FLOAT_CONTROLS), NK_UI_STR(RENDER_FEATURE_DENORM),
        NK_UI_STR(RENDER_FEATURE_INTERLOCK), NK_UI_STR(RENDER_FEATURE_PIXEL_INTERLOCK),
        NK_UI_STR(RENDER_FEATURE_FRAGMENT_STORES), NK_UI_STR(RENDER_FEATURE_RGBA8_STORAGE)
    };
    char list[512];
    size_t used = 0u;
    if (!out || capacity == 0u) return false;
    out[0] = '\0';
    list[0] = '\0';
    for (int i = 0; i < NK_RENDER_FEATURE_COUNT; ++i) {
        if (!(features & (1u << i))) continue;
        int n = snprintf(list + used, sizeof(list) - used, "%s%s", used ? ", " : "", words[i]);
        if (n < 0 || (size_t)n >= sizeof(list) - used) return false;
        used += (size_t)n;
    }
    if (!used) return false;
    int n = snprintf(out, capacity, NK_UI_STR(RENDER_FEATURES_FORMAT), list);
    if (n < 0 || (size_t)n >= capacity) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* Refresh only when a boot event or Hide changes the facts, never while drawing a card. */
static void player_update_render_notice(PlayerApp *app) {
    const char *heading = NULL;
    const char *base = NULL;
    const char *short_base = "";
    bool has_base = player_app_render_base_notice(app, app->render_path_disc, &heading, &base);
    app->render_features_text[0] = '\0';
    app->render_notice_with_features[0] = '\0';
    app->render_card_text[0] = '\0';
    if (has_base) {
        switch (app->render_path.fallback) {
            case NK_RENDER_FALLBACK_VULKAN_CPU: short_base = NK_UI_STR(RENDER_CARD_VULKAN_CPU); break;
            case NK_RENDER_FALLBACK_GDI_PRESENTER: short_base = NK_UI_STR(RENDER_CARD_GDI); break;
            case NK_RENDER_FALLBACK_SOFTWARE_GE: short_base = NK_UI_STR(RENDER_CARD_SOFTWARE_GE); break;
            default: short_base = NK_UI_STR(RENDER_CARD_EFFECTS); break;
        }
    }
    const uint32_t visible_features = player_render_features_visible(app);
    if (visible_features) {
        if (!player_render_features_text(visible_features,
                                         app->render_features_text, sizeof(app->render_features_text))) {
            snprintf(app->render_features_text, sizeof(app->render_features_text), "%s",
                     NK_UI_STR(RENDER_FEATURES_GENERIC));
            player_dev_log_add(app, "runtime", "missing-feature notice did not fit; status is retained");
        }
        int n = snprintf(app->render_notice_with_features, sizeof(app->render_notice_with_features),
                         "%s%s%s", has_base ? base : "", has_base ? " " : "", app->render_features_text);
        if (n < 0 || (size_t)n >= sizeof(app->render_notice_with_features))
            player_dev_log_add(app, "runtime", "combined render notice did not fit; status is retained");
    }
    int n = snprintf(app->render_card_text, sizeof(app->render_card_text), "%s%s%s", short_base,
                     short_base[0] && app->render_features_text[0] ? " " : "", app->render_features_text);
    if (n < 0 || (size_t)n >= sizeof(app->render_card_text))
        player_dev_log_add(app, "runtime", "library render notice did not fit; status is retained");
}

bool player_app_render_notice(const PlayerApp *app, const char *disc_id, const char **heading,
                              const char **text) {
    bool base = player_app_render_base_notice(app, disc_id, heading, text);
    if (!app || !disc_id || !disc_id[0] || !app->render_path_known ||
        strcmp(app->render_path_disc, disc_id) != 0 || !app->render_features_text[0]) {
        return base;
    }
    if (!base && heading) *heading = NK_UI_STR(RENDER_FEATURES_HEADING);
    if (text) *text = app->render_notice_with_features;
    return true;
}

const char *player_app_render_card_notice(const PlayerApp *app, const char *disc_id) {
    return player_app_render_notice(app, disc_id, NULL, NULL) && app->render_card_text[0]
        ? app->render_card_text : NULL;
}

const char *player_app_font_note(const PlayerApp *app, int game_index) {
    char key[PLAYER_DISC_ID_KEY_LEN];
    PlayerPlayResolved play;
    if (!app || game_index < 0 || game_index >= app->game_count) return NULL;
    /* The font status has not been read yet: nothing is claimed. */
    if (app->wizard.font_slot_detail[NK_FONT_SLOT_JAPANESE][0] == '\0') return NULL;
    if (app->wizard.font_own_count >= NK_FONT_PSP_FONT_COUNT) return NULL;
    player_play_resolve(&app->settings, app->games[game_index].disc_id, &play);
    if (play.mode != PLAYER_PLAY_AUTHENTIC) return NULL;
    if (player_disc_id_key(app->games[game_index].disc_id, key) &&
        font_note_hidden_index(&app->settings, key) >= 0) {
        return NULL;
    }
    return PLAYER_FONT_NOTE_TEXT;
}

void player_app_hide_font_note(PlayerApp *app, int game_index) {
    char key[PLAYER_DISC_ID_KEY_LEN];
    if (!app || game_index < 0 || game_index >= app->game_count ||
        !player_disc_id_key(app->games[game_index].disc_id, key)) {
        return;
    }
    if (!font_note_hidden_store(&app->settings, key)) {
        player_dev_log_add(app, "settings", "font note for %s not hidden: %d games already hide it",
                           key, MAX_LIBRARY_GAMES);
        return;
    }
    player_dev_log_add(app, "settings", "font note hidden for %s", key);
    maybe_persist_settings(app);
}

void player_app_font_note_open_fonts(PlayerApp *app) {
    if (!app) return;
    player_app_refresh_font_status(app);
    player_app_set_view(app, VIEW_PSP_FONTS);
    app->fonts_page_from_title = true;
}

void player_app_close_fonts_page(PlayerApp *app) {
    if (!app) return;
    /* The title page is still the library's screen under Settings, as for the Enhanced page. */
    player_app_set_view(app, app->fonts_page_from_title ? VIEW_LIBRARY : VIEW_SETTINGS);
}

void player_app_hide_render_notice(PlayerApp *app) {
    if (!app || !app->render_path_known ||
        (unsigned)app->render_path.fallback >= NK_RENDER_FALLBACK_COUNT) {
        return;
    }
    if (app->render_features_text[0] && app->render_path_disc[0]) {
        int index = player_render_feature_dismissal_index(app);
        if (index < 0 && app->render_feature_dismissal_count < MAX_LIBRARY_GAMES) {
            index = app->render_feature_dismissal_count++;
            memcpy(app->render_feature_dismissals[index].disc_id, app->render_path_disc,
                   sizeof(app->render_feature_dismissals[index].disc_id));
        }
        if (index >= 0) {
            app->render_feature_dismissals[index].features |= app->render_path.missing_features;
            player_dev_log_add(app, "runtime", "missing-feature notice hidden for this session on %s",
                               app->render_path_disc);
        } else {
            player_dev_log_add(app, "runtime", "missing-feature notice still shown: %d games already hide it",
                               MAX_LIBRARY_GAMES);
        }
    }
    if (app->render_path.fallback == NK_RENDER_FALLBACK_NONE) {
        if (app->render_effects == 0u || !app->render_path_disc[0]) {
            player_update_render_notice(app);
            return;
        }
        if (strcmp(app->render_effects_hidden_disc, app->render_path_disc) != 0) {
            snprintf(app->render_effects_hidden_disc, sizeof(app->render_effects_hidden_disc),
                     "%s", app->render_path_disc);
            app->render_effects_hidden = 0u;
        }
        app->render_effects_hidden |= app->render_effects;
        player_dev_log_add(app, "runtime",
                           "render notice hidden for this session: effects drawn in software "
                           "on %s", app->render_path_disc);
        player_update_render_notice(app);
        return;
    }
    app->render_notice_hidden[app->render_path.fallback] = true;
    player_dev_log_add(app, "runtime", "render notice hidden for this session: %s",
                       nk_render_fallback_name(app->render_path.fallback));
    player_update_render_notice(app);
}

void player_app_consume_render_path_line(PlayerApp *app, const char *line) {
    NkRenderPath path;
    NkRenderFallbackEvent fallback;
    if (!app) return;
    NkFsr1Refusal refusal = nk_fsr1_refusal_event_parse(line);
    if (refusal != NK_FSR1_REFUSAL_NONE) {
        if (app->fsr1_session_preset != PLAYER_PRESET_CUSTOM &&
            app->fsr1_session_refusal == NK_FSR1_REFUSAL_NONE) {
            app->fsr1_session_refusal = refusal;
        }
        return;
    }
    NkTwinRefusal twin_refusal = nk_twin_refusal_event_parse(line);
    if (twin_refusal != NK_TWIN_REFUSAL_NONE) {
        if (app->twin_session_preset != PLAYER_PRESET_CUSTOM &&
            app->twin_session_refusal == NK_TWIN_REFUSAL_NONE) {
            app->twin_session_refusal = twin_refusal;
        }
        return;
    }
    if (nk_render_fallback_event_parse(line, &fallback)) {
        const uint16_t bit = (uint16_t)(1u << fallback.reason);
        if (app->render_effects & bit) return;
        app->render_effects |= bit;
        (void)player_render_effects_text(app->render_effects, app->render_effects_text,
                                         sizeof(app->render_effects_text));
        player_update_render_notice(app);
        player_dev_log_add(app, "runtime",
                           "render fallback: reason=%s frames=%lu sw_prims=%llu gpu_prims=%llu "
                           "readbacks=%llu share_pm=%lu",
                           nk_render_effect_name(fallback.reason),
                           (unsigned long)fallback.frames,
                           (unsigned long long)fallback.sw_prims,
                           (unsigned long long)fallback.gpu_prims,
                           (unsigned long long)fallback.readbacks,
                           (unsigned long)fallback.share_pm);
        return;
    }
    if (app->render_path_known || !nk_render_path_event_parse(line, &path)) return;
    app->render_path = path;
    app->render_path_known = true;
    player_update_render_notice(app);
    char features[384];
    (void)nk_render_features_format(path.missing_features, features, sizeof(features));
    player_dev_log_add(app, "runtime", "render path: presenter=%s ge=%s fallback=%s missing_features=%s",
                       path.vulkan ? "vulkan" : "gdi", path.gpu_ge ? "gpu" : "software",
                       nk_render_fallback_name(path.fallback), features);
}

static void player_consume_stall_event_line(PlayerApp *app, const char *line) {
    static const char stalled_prefix[] =
        "BOOT_EVENT phase=stalled observation=no_new_flip ";
    static const char resumed_prefix[] =
        "BOOT_EVENT phase=resumed observation=frame_present";
    /* The runtime's dark-picture watch (src/rt/fbcap.h): frames keep coming,
       but none of them shows anything. */
    static const char dark_prefix[] =
        "BOOT_EVENT phase=stalled observation=dark_picture ";
    static const char picture_prefix[] =
        "BOOT_EVENT phase=resumed observation=picture";
    if (!app || !line) return;
    bool dark = false;
    if (strncmp(line, resumed_prefix, sizeof(resumed_prefix) - 1u) == 0) {
        if (!app->stalled_game_dark_picture) player_clear_stalled_game_notice(app, true);
        return;
    }
    if (strncmp(line, picture_prefix, sizeof(picture_prefix) - 1u) == 0) {
        if (app->stalled_game_dark_picture) player_clear_stalled_game_notice(app, true);
        return;
    }
    const char *fields = NULL;
    if (strncmp(line, stalled_prefix, sizeof(stalled_prefix) - 1u) == 0) {
        fields = line + sizeof(stalled_prefix) - 1u;
    } else if (strncmp(line, dark_prefix, sizeof(dark_prefix) - 1u) == 0) {
        fields = line + sizeof(dark_prefix) - 1u;
        dark = true;
    } else {
        return;
    }

    unsigned int no_frame_vblanks = 0u, seconds = 0u;
    unsigned int ready = 0u, delay = 0u, wait = 0u, spin = 0u;
    if (sscanf(fields,
               dark ? "dark_vblanks=%u seconds=%u ready=%u delay=%u wait=%u spin=%u"
                    : "no_frame_vblanks=%u seconds=%u ready=%u delay=%u wait=%u spin=%u",
               &no_frame_vblanks, &seconds, &ready, &delay, &wait, &spin) != 6) {
        return;
    }
    /* One notice at a time: an open notice keeps the observation that raised it. */
    if (app->stalled_game_notice_visible && app->stalled_game_dark_picture != dark) return;
    app->stalled_game_dark_picture = dark;
    app->stalled_game_no_frame_vblanks = (uint32_t)no_frame_vblanks;
    app->stalled_game_seconds = (uint32_t)seconds;
    app->stalled_game_ready = (uint32_t)ready;
    app->stalled_game_delay = (uint32_t)delay;
    app->stalled_game_wait = (uint32_t)wait;
    app->stalled_game_spin = (uint32_t)spin;
    /* Fields a runtime from #2875 on adds after spin; absent from older runtimes. */
    app->stalled_game_running_known = false;
    app->stalled_game_busy_known = false;
    {
        const char *running_field = strstr(fields, " running=");
        unsigned int running = 0u;
        if (running_field && sscanf(running_field, " running=%u", &running) == 1) {
            app->stalled_game_running_known = true;
            app->stalled_game_running = (uint32_t)running;
            unsigned int uid = 0u, ret = 0u, repeats = 0u;
            int priority = 0;
            char import_name[sizeof(app->stalled_game_busy_import)];
            const char *busy_field = strstr(running_field, " busy_uid=");
            if (busy_field &&
                sscanf(busy_field, " busy_uid=0x%x busy_pri=%d busy_import=%47s "
                                   "busy_import_ret=0x%x busy_repeats=%u",
                       &uid, &priority, import_name, &ret, &repeats) == 5) {
                app->stalled_game_busy_known = true;
                app->stalled_game_busy_uid = (uint32_t)uid;
                app->stalled_game_busy_priority = (int32_t)priority;
                snprintf(app->stalled_game_busy_import, sizeof(app->stalled_game_busy_import),
                         "%s", import_name);
                app->stalled_game_busy_import_ret = (uint32_t)ret;
                app->stalled_game_busy_repeats = (uint32_t)repeats;
            }
        }
    }
    if (app->stalled_game_seconds >= PLAYER_STALLED_NOTICE_SECONDS &&
        !app->stalled_game_notice_dismissed &&
        !app->stalled_game_notice_visible) {
        app->stalled_game_notice_visible = true;
        app->stalled_game_notice_raise_requested = true;
        player_dev_log_add(app, "runtime",
                           "%s for %u seconds; scheduler ready=%u delay=%u "
                           "wait=%u spin=%u",
                           dark ? "only dark frames" : "no new frame",
                           app->stalled_game_seconds, app->stalled_game_ready,
                           app->stalled_game_delay, app->stalled_game_wait,
                           app->stalled_game_spin);
    }
}

/* Runtime stderr is appended to this session file. Read only complete lines
 * added since the previous frame, instead of rescanning the growing log. */
static void player_read_boot_events(PlayerApp *app, bool live) {
    if (!app || !app->boot_event_file_path[0]) return;
    /* On stop, drain only the file attached to the child that just ended.
       Its renderer facts remain useful on the game's Picture card. */
    if (!live && strcmp(app->boot_event_file_path, app->launch_session.boot_event_file_path) != 0) {
        return;
    }
    FILE *events = nk_fopen_utf8(app->boot_event_file_path, "rb");
    if (!events) return;
    /* 64-bit offsets: a long run's session file passes 2 GiB, beyond a Windows
       long (audit 2026-11-17). */
    if (nk_fseek64(events, 0, SEEK_END) != 0) {
        fclose(events);
        return;
    }
    int64_t file_end = nk_ftell64(events);
    if (file_end < 0) {
        fclose(events);
        return;
    }
    if (app->boot_event_read_offset > (uint64_t)file_end) {
        app->boot_event_read_offset = 0;
    }
    if (nk_fseek64(events, (int64_t)app->boot_event_read_offset, SEEK_SET) != 0) {
        fclose(events);
        return;
    }

    uint64_t offset = app->boot_event_read_offset;
    const uint64_t snapshot_end = (uint64_t)file_end;
    char line[PLAYER_BOOT_EVENT_LINE_MAX];
    size_t used = 0u;
    bool overflow = false;
    while (offset < snapshot_end) {
        int ch = fgetc(events);
        if (ch == EOF) break;
        offset++;
        if (ch == '\n') {
            if (!overflow) {
                line[used] = '\0';
                if (live) player_consume_stall_event_line(app, line);
                player_app_consume_render_path_line(app, line);
                if (live && player_app_boot_event_is_window_ready(line)) {
                    app->child_window_ready = true;
                }
                /* Also on the final drain: a child that presented its first
                   frame and exited between two reads still ran the game. */
                if (player_boot_event_is_first_frame(line)) {
                    app->child_first_frame = true;
                }
            }
            app->boot_event_read_offset = offset;
            used = 0u;
            overflow = false;
        } else if (ch != '\r') {
            if (used + 1u < sizeof(line)) line[used++] = (char)ch;
            else overflow = true;
        }
    }
    fclose(events);
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
void (*g_player_state_test_after_live_read)(PlayerApp *app) = NULL;
bool (*g_player_state_test_stick_move_step)(void *context, size_t done, size_t total) = NULL;
#endif

bool player_app_monitor_game_session(PlayerApp *app, uint64_t now_ms) {
    if (!app || !app->is_game_running) return false;
    if (app->launch_time_ms == 0) {
        app->launch_time_ms = now_ms;
    }
    player_read_boot_events(app, true);
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (g_player_state_test_after_live_read) g_player_state_test_after_live_read(app);
#endif
    if (nk_launch_is_running(&app->launch_session)) {
        return player_monitor_game_start(app, now_ms);
    }
    uint64_t elapsed_ms = now_ms >= app->launch_time_ms
        ? (now_ms - app->launch_time_ms) : 0;
    int code = nk_launch_wait(&app->launch_session, 0);
    /* The child could append its last event after the live read took its snapshot. */
    player_read_boot_events(app, false);
    char stopped_boundary[96] = "";
    unsigned int stopped_issue = 0;
    bool has_semantic_stop = player_read_semantic_stop(
        app->boot_event_file_path, stopped_boundary, sizeof(stopped_boundary),
        &stopped_issue);
    /* An exit inside 500 ms closed the game while it was starting when the
       code is non-zero or the game never presented its first frame. A clean
       exit 0 after the first frame is a short but successful run (#306).
       window_ready alone is not that: it is written before guest code runs. */
    bool premature_exit = elapsed_ms < 500 && (code != 0 || !app->child_first_frame);
    bool runtime_failed = premature_exit || code != 0 || has_semantic_stop;
    /* Restart game on the card relaunches this one. */
    char stopped_disc_id[sizeof(app->last_error.subject_disc_id)];
    snprintf(stopped_disc_id, sizeof(stopped_disc_id), "%s",
             app->launch_session.disc_id);
    /* Copy saves out (#4495): a title that never started changed no save. */
    player_app_save_export_run_ended(app, code, app->child_window_ready);
    app->is_game_running = false;
    app->close_confirmation_pending = false;
    player_clear_stalled_game_notice(app, true);
    /* The child has exited and been reaped: release its process and job
       handles before the session is reused. The natural-exit path used to
       drop them on the floor; the next launch's nk_launch_prepare_session
       memset silently discarded the stale handle, leaking one process and
       one job handle per finished game in the long-lived player (#511). */
    nk_launch_stop(&app->launch_session);
    app->child_window_ready = false;
    app->child_first_frame = false;
    player_dev_log_add(app, "runtime", "game exited with code %d after %llu ms", code,
                       (unsigned long long)elapsed_ms);
    if (app->boot_event_file_path[0]) {
        /* Runtime stdout/stderr share this session log with boot events. At
           most 48 lines are copied into the in-memory developer log. */
        FILE *events = nk_fopen_utf8(app->boot_event_file_path, "rb");
        char event_line[PLAYER_DEV_LOG_LINE_MAX];
        int shown = 0;
        while (events && shown < 48 && fgets(event_line, sizeof(event_line), events)) {
            size_t len = strlen(event_line);
            while (len > 0 && (event_line[len - 1] == '\n' || event_line[len - 1] == '\r')) {
                event_line[--len] = '\0';
            }
            if (len == 0) continue;
            player_dev_log_add(app, "runtime", "%s", event_line);
            ++shown;
        }
        if (events) fclose(events);
    }
    /* The whole run's output stays in the logs folder as game-<disc>-last.txt
       (#1303); the error card and Copy details name that file. Without it, a
       failed run keeps its cache file as before. */
    char kept_log[NK_MAX_PATH] = "";
    if (app->boot_event_file_path[0]) {
        if (nk_launch_keep_run_log(app->boot_event_file_path, stopped_disc_id,
                                   kept_log, sizeof(kept_log))) {
            player_dev_log_add(app, "runtime", "game output kept in %s", kept_log);
        } else {
            player_dev_log_add(app, "runtime", "game output could not be kept in the logs folder");
        }
    }
    if (app->boot_event_file_path[0] && (kept_log[0] || !runtime_failed)) {
        (void)nk_remove_utf8(app->boot_event_file_path);
    }
    const char *run_log = kept_log[0] ? kept_log : app->boot_event_file_path;
    printf("[PLAYER] Game process exited with code %d (ran for %llu ms)\n", code,
           (unsigned long long)elapsed_ms);

    if (has_semantic_stop) {
        player_app_set_game_stop_error(app, "RUNTIME_SEMANTIC_BOUNDARY", stopped_boundary,
                                       stopped_issue, code, elapsed_ms, stopped_disc_id,
                                       run_log);
    } else if (premature_exit) {
        player_app_set_game_stop_error(app, "RUNTIME_PREMATURE_EXIT", NULL, 0, code,
                                       elapsed_ms, stopped_disc_id, run_log);
    } else if (code != 0) {
        player_app_set_game_stop_error(app, "RUNTIME_ERROR_EXIT", NULL, 0, code, elapsed_ms,
                                       stopped_disc_id, run_log);
    }
    return true;
}

/* BUILD PACKAGE shows the build card; a Rebuild all build (show_build_view
   false) runs behind whatever the user looks at. A build that needs the tool
   download still opens its consent card: only the user can agree to it. */
static bool player_app_start_package_build_view(PlayerApp *app, int game_index,
                                                bool show_build_view,
                                                const char *android_apk) {
    if (!app) return false;
    if (app->build_session.is_building) {
        player_app_set_error(
            app, "PACKAGE_BUILD_IN_PROGRESS", "Package build already running",
            "A package build is already running. Wait for it to finish before starting another.",
            "Back to build", VIEW_BUILDING_PACKAGE);
        return false;
    }
    if (game_index < 0 || game_index >= app->game_count) return false;
    /* A build for Android is the stock package, so the entry's enhancement has no say. */
    if (!android_apk && player_app_title_60hz_blocked(app, game_index)) {
        player_app_set_error(
            app, "ENHANCEMENT_UNAVAILABLE", "60 FPS enhancement unavailable",
            "60 FPS game logic is on for this game, but its enhancement package is missing "
            "or not valid. Turn the enhancement off on the game's page to build the "
            "original game, or put the package back.",
            "Back to library", VIEW_LIBRARY);
        return false;
    }
    if (!player_app_build_package_preflight(app, game_index, true)) {
        const PlayerPreflightCheck *blocker =
            player_app_package_build_preflight_blocker(app, game_index);
        if (blocker) {
            player_app_set_build_error(app, "preflight", blocker->message, "");
            nk_shared_text_copy(app->last_error.message, sizeof(app->last_error.message),
                                player_preflight_plain_message(blocker),
                                NK_SHARED_TEXT_COPY_TRUNCATE);
        }
        return false;
    }
    const GameRecord *game = &app->games[game_index];

    package_builder_init_session(&app->build_session, game->disc_id, game->title_name);
    snprintf(app->build_session.enhancement_package_id,
             sizeof(app->build_session.enhancement_package_id), "%s",
             game->enhancement_package_id);
    app->build_session.enhancement_hook_only = game->enhancement_hook_only;
    /* This card's own image: another one can have the same disc ID. */
    snprintf(app->build_session.iso_path, sizeof(app->build_session.iso_path), "%s",
             game->iso_path);
    if (android_apk) {
        app->build_session.enhancement_package_id[0] = '\0';
        app->build_session.enhancement_hook_only = false;
        snprintf(app->build_session.android_apk_path,
                 sizeof(app->build_session.android_apk_path), "%s", android_apk);
    }

    char cli_path[NK_MAX_PATH];
    if (!package_builder_find_cli(app->install_root, cli_path, sizeof(cli_path))) {
        player_app_set_cli_not_found_error(app, "Back to library",
                                           VIEW_LIBRARY);
        return false;
    }

    /* Keep downloaded tools and packages under the same app-data root, while
       still allowing a caller to supply an isolated user-data root. */
    char user_data_root[NK_MAX_PATH];
    if (app->runtime_root[0]) {
        snprintf(user_data_root, sizeof(user_data_root), "%s", app->runtime_root);
    } else if (!nk_platform_get_app_data_dir(user_data_root, sizeof(user_data_root))) {
        char unavailable[256];
        snprintf(unavailable, sizeof(unavailable),
                 "%s before building the package or installing tools.",
                 player_data_dir_unavailable_text(nk_platform_host_kind()));
        player_app_set_error(app, "DATA_DIR_UNAVAILABLE", "Data folder not found",
                             unavailable, "Back to library", VIEW_LIBRARY);
        return false;
    }

    /* Toolchain preflight: fail here with the missing tool named instead of
     * deep inside the build when gcc or make (mingw32-make on Windows) is not
     * on PATH. */
    char gcc_path[NK_MAX_PATH];
    char make_path[NK_MAX_PATH];
    char python_path[NK_MAX_PATH];
    /* A release zip's verified prereqs/ tree (#1285) is the pinned toolchain:
       it outranks PATH and the per-user download, needs no consent card and
       no network, and a damaged one is refused by name rather than replaced. */
    PackageBundledTools bundled;
    PackageBundleStatus bundle_status =
        package_builder_resolve_bundled_tools(app->install_root, cli_path, &bundled);
    if (bundle_status == PACKAGE_BUNDLE_INVALID) {
        player_app_set_error_with_details(
            app, "PREREQUISITE_BUNDLE_INVALID", "Bundled build tools are damaged",
            "The build tools that came with Nakagawa Recomp are damaged or incomplete. "
            "Extract the download again, keeping every folder, then start the player "
            "from the extracted folder.",
            bundled.error, "Back to library", VIEW_LIBRARY);
        return false;
    }
    bool have_python;
    bool have_gcc;
    bool have_make;
    if (bundle_status == PACKAGE_BUNDLE_VALID) {
        snprintf(python_path, sizeof(python_path), "%s", bundled.python_path);
        snprintf(gcc_path, sizeof(gcc_path), "%s", bundled.gcc_path);
        snprintf(make_path, sizeof(make_path), "%s", bundled.make_path);
        snprintf(app->build_session.prerequisites_root,
                 sizeof(app->build_session.prerequisites_root), "%s", bundled.root);
        have_python = have_gcc = have_make = true;
    } else {
        have_python = package_builder_find_python_in_root(app->install_root, user_data_root,
                                                          python_path, sizeof(python_path));
        have_gcc = package_builder_find_tool_in_root("gcc", user_data_root,
                                                     gcc_path, sizeof(gcc_path));
        have_make = package_builder_find_tool_in_root(package_builder_make_tool_name(),
                                                      user_data_root,
                                                      make_path, sizeof(make_path));
    }
    bool missing_toolchain = !have_gcc || !have_make;
    if (!missing_toolchain && bundle_status != PACKAGE_BUNDLE_VALID &&
        package_builder_toolchain_download_available() &&
        package_builder_per_user_prerequisites_incomplete(cli_path, user_data_root)) {
        missing_toolchain = true;
    }
    if ((!have_python || missing_toolchain) && !package_builder_toolchain_download_available()) {
        /* No download exists off Windows: the build runs the system's python,
           gcc and make, so the card names the first one missing and the
           package that provides it. */
        char missing_tool[32];
        char missing_message[1024];
        (void)package_builder_toolchain_missing(have_python, have_gcc, have_make,
                                                missing_tool, sizeof(missing_tool),
                                                missing_message, sizeof(missing_message));
        player_app_set_error(app, "BUILD_TOOLCHAIN_MISSING", "Build tools not found",
                             missing_message, "Back to library", VIEW_LIBRARY);
        return false;
    }
    if (!have_python || missing_toolchain) {
        PackagePrerequisiteList list;
        char manifest_error[512];
        if (!package_builder_load_prerequisites(cli_path, &list,
                                                manifest_error, sizeof(manifest_error))) {
            player_app_set_error_with_details(
                app, "PREREQUISITE_MANIFEST_INVALID", "Build tools could not be loaded",
                "Nakagawa Recomp couldn't read its list of build tools. Install it again, "
                "keeping its folder together.",
                manifest_error, "Back to library", VIEW_LIBRARY);
            return false;
        }
        if (!player_app_prereq_begin(app, game_index, !have_python,
                                     missing_toolchain)) return false;
        app->android_export.resume_after_tools = android_apk != NULL;
        app->prerequisites.items = list;
        app->prerequisites.item_count = (int)list.count;
        app->prerequisites.total_bytes = list.total_bytes;
        app->prerequisites.bootstrap_python = !have_python;
        return true;
    }

    if (!have_python) {
        player_app_set_error(app, "PYTHON_NOT_FOUND", "Python not found",
                             "Nakagawa needs Python 3.14 or 3.15 to build a game and couldn't find "
                             "one or fetch its own copy. Install Python 3.15 from python.org, "
                             "then try again.",
                             "Back to library", VIEW_LIBRARY);
        return false;
    }

    /* Build into the same per-user root that package validation reads; the build log goes
       to the one logs folder with the player's and the games' (#2003). */
    char log_dir[NK_MAX_PATH];
    if (!player_app_logs_dir(log_dir, sizeof(log_dir))) {
        player_app_set_error(app, "DATA_DIR_UNAVAILABLE", "The logs folder could not be made",
                             "Nakagawa could not create its logs folder, so the build did not "
                             "start. Free some disk space or check the folder's permissions, "
                             "then try again.",
                             "Back to library", VIEW_LIBRARY);
        return false;
    }

    app->build_session.no_shared_libraries = !app->settings.share_system_libraries;
    app->build_session.build_speed = app->settings.build_speed;
    NkResult res = package_builder_start(&app->build_session, python_path, cli_path, user_data_root, log_dir);
    if (res != NK_OK) {
        if (res == NK_ERROR_ALREADY_EXISTS) {
            player_app_set_error(
                app, "PACKAGE_BUILD_IN_PROGRESS", "Package build already running",
                "A package build is already running. Wait for it to finish before starting another.",
                "Back to build", VIEW_BUILDING_PACKAGE);
            return false;
        }
        NkSpawnBlockReport block;
        if (nk_launch_describe_spawn_block(app->build_session.process.spawn_error,
                                           "the package builder", "package builder",
                                           python_path, &block)) {
            player_app_set_error(app, block.code, block.title, block.message,
                                 "Back to library", VIEW_LIBRARY);
            player_set_boundary_text(app, block.details);
            fprintf(stderr, "[PLAYER] %s: %s\n", block.code, block.details);
            return false;
        }
        player_app_set_error(app, "SPAWN_FAILED", "Couldn't start the package builder",
                             "Nakagawa couldn't start the program that builds the game. "
                             "Close other programs, then try again. If it keeps happening, "
                             "copy the details and report it.",
                             "Back to library", VIEW_LIBRARY);
        return false;
    }

    if (show_build_view) player_app_set_view(app, VIEW_BUILDING_PACKAGE);
    return true;
}

bool player_app_start_package_build(PlayerApp *app, int game_index) {
    return player_app_start_package_build_view(app, game_index, true, NULL);
}

bool player_app_can_build_for_android_on(const PlayerApp *app, int game_index,
                                         NkHostKind host) {
    char value[PLAYER_LAUNCH_TITLE_VALUE_MAX];
    return app && host != NK_HOST_ANDROID &&
           player_app_launch_title_value(app, game_index, value, sizeof(value));
}

bool player_app_can_build_for_android(const PlayerApp *app, int game_index) {
    return player_app_can_build_for_android_on(app, game_index, nk_platform_host_kind());
}

/* Whether android_export is games[game_index]'s: its disc ID and its image, so another
   image with the same disc ID is not taken for it. */
static bool player_android_export_is_for(const PlayerApp *app, int game_index) {
    const PlayerAndroidExport *export_state = &app->android_export;
    return game_index >= 0 && game_index < app->game_count && export_state->disc_id[0] &&
           player_app_find_built_game(app, export_state->disc_id, export_state->iso_path) ==
               game_index;
}

PlayerAndroidExportState player_app_android_export_state_for(const PlayerApp *app,
                                                             int game_index) {
    if (!app || !player_android_export_is_for(app, game_index)) {
        return PLAYER_ANDROID_EXPORT_IDLE;
    }
    if (app->android_export.state == PLAYER_ANDROID_EXPORT_BUILDING) {
        /* A build the player no longer runs (stopped and not yet recorded) builds nothing. */
        return player_app_build_session_is_android_export(app) && app->build_session.is_building
            ? PLAYER_ANDROID_EXPORT_BUILDING : PLAYER_ANDROID_EXPORT_IDLE;
    }
    return app->android_export.state;
}

bool player_app_android_export_replaces_other_image(const PlayerApp *app, int game_index) {
    return app && game_index >= 0 && game_index < app->game_count &&
           app->android_export.state == PLAYER_ANDROID_EXPORT_READY &&
           strcmp(app->android_export.disc_id, app->games[game_index].disc_id) == 0 &&
           !player_android_export_is_for(app, game_index);
}

bool player_app_android_export_blocked(const PlayerApp *app, int game_index) {
    return app && app->build_session.is_building &&
           player_app_android_export_state_for(app, game_index) != PLAYER_ANDROID_EXPORT_BUILDING;
}

void player_app_android_export_leave_ndk(PlayerApp *app) {
    if (app && app->android_export.state == PLAYER_ANDROID_EXPORT_NDK_MISSING) {
        app->android_export.state = PLAYER_ANDROID_EXPORT_IDLE;
    }
}

bool player_app_start_android_export(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count ||
        !app->android_export.apk_path[0] || app->build_session.is_building ||
        !player_app_can_build_for_android(app, game_index)) {
        return false;
    }
    PlayerAndroidExport *export_state = &app->android_export;
    const GameRecord *game = &app->games[game_index];
    snprintf(export_state->disc_id, sizeof(export_state->disc_id), "%s", game->disc_id);
    snprintf(export_state->iso_path, sizeof(export_state->iso_path), "%s", game->iso_path);
    export_state->state = PLAYER_ANDROID_EXPORT_IDLE;
    export_state->folder[0] = '\0';
    export_state->failure_code[0] = '\0';
    export_state->failure_message[0] = '\0';
    export_state->log_file_path[0] = '\0';
    export_state->resume_after_tools = false;
    /* The dialog shows the build, so the build card does not open. */
    if (!player_app_start_package_build_view(app, game_index, false, export_state->apk_path) ||
        !app->build_session.is_building) {
        return false;
    }
    export_state->state = PLAYER_ANDROID_EXPORT_BUILDING;
    export_state->session_generation = app->build_session.session_generation;
    snprintf(export_state->log_file_path, sizeof(export_state->log_file_path), "%s",
             app->build_session.log_file_path);
    return true;
}

bool player_app_build_session_is_android_export(const PlayerApp *app) {
    return app && app->build_session.android_apk_path[0] != '\0' &&
           !player_app_build_session_is_prerequisite_fetch(app);
}

/* The codes nk_cli.py starts a build for Android's refusal with (tools/nk_cli.py). */
static const char *const k_android_export_codes[] = {
    "ANDROID_NDK_MISSING", "ANDROID_NDK_UNUSABLE", "ANDROID_APK_REQUIRED",
    "ANDROID_APK_UNUSABLE", "ANDROID_APK_UNREADABLE", "ANDROID_SDL3_HEADERS_MISSING",
    "ANDROID_EXPORT_STOCK_ONLY"
};

const char *player_android_export_code(const char *message, const char **rest) {
    if (rest) *rest = message ? message : "";
    if (!message) return NULL;
    for (size_t i = 0; i < sizeof(k_android_export_codes) / sizeof(k_android_export_codes[0]);
         ++i) {
        size_t length = strlen(k_android_export_codes[i]);
        if (strncmp(message, k_android_export_codes[i], length) == 0 && message[length] == ':') {
            const char *after = message + length + 1u;
            while (*after == ' ') after++;
            if (rest) *rest = after;
            return k_android_export_codes[i];
        }
    }
    return NULL;
}

bool player_app_apply_android_export_outcome(PlayerApp *app) {
    if (!player_app_build_session_is_android_export(app)) return false;
    const PackageBuildSession *session = &app->build_session;
    if (session->is_building ||
        !(session->is_complete || session->is_failed || session->is_cancelled) ||
        session->session_generation == 0 ||
        session->session_generation == app->build_outcome_handled_generation) {
        return false;
    }
    app->build_outcome_handled_generation = session->session_generation;
    PlayerAndroidExport *export_state = &app->android_export;
    snprintf(export_state->disc_id, sizeof(export_state->disc_id), "%s", session->disc_id);
    snprintf(export_state->iso_path, sizeof(export_state->iso_path), "%s", session->iso_path);
    export_state->session_generation = session->session_generation;
    snprintf(export_state->log_file_path, sizeof(export_state->log_file_path), "%s",
             session->log_file_path);
    export_state->folder[0] = '\0';
    export_state->failure_code[0] = '\0';
    export_state->failure_message[0] = '\0';
    if (session->is_complete && !session->is_failed && !session->is_cancelled) {
        char root[NK_MAX_PATH];
        const char separator = nk_platform_path_separator();
        int written = -1;
        if (player_app_data_root(app, root, sizeof(root))) {
            written = snprintf(export_state->folder, sizeof(export_state->folder),
                               "%s%cexports%candroid%c%s", root, separator, separator,
                               separator, session->disc_id);
        }
        if (written < 0 || (size_t)written >= sizeof(export_state->folder)) {
            export_state->folder[0] = '\0';
        }
        export_state->state = PLAYER_ANDROID_EXPORT_READY;
        player_dev_log_add(app, "build", "%s: Android package written to %s", session->disc_id,
                           export_state->folder[0] ? export_state->folder : "the exports folder");
        return true;
    }
    if (session->is_cancelled) {
        export_state->state = PLAYER_ANDROID_EXPORT_IDLE;
        return true;
    }
    const char *rest = NULL;
    const char *code = player_android_export_code(session->failure_boundary, &rest);
    snprintf(export_state->failure_code, sizeof(export_state->failure_code), "%s",
             code ? code : "");
    snprintf(export_state->failure_message, sizeof(export_state->failure_message), "%s",
             rest && rest[0] ? rest : "The build for Android stopped.");
    export_state->state = code && (strcmp(code, "ANDROID_NDK_MISSING") == 0 ||
                                   strcmp(code, "ANDROID_NDK_UNUSABLE") == 0)
        ? PLAYER_ANDROID_EXPORT_NDK_MISSING : PLAYER_ANDROID_EXPORT_FAILED;
    player_dev_log_add(app, "build", "%s: the build for Android stopped: %s", session->disc_id,
                       session->failure_boundary[0] ? session->failure_boundary : "no message");
    return true;
}

bool player_app_rebuild_package(PlayerApp *app, int game_index) {
    if (!app) return false;
    if (app->build_session.is_building) {
        return player_app_start_package_build(app, game_index);
    }
    if (game_index < 0 || game_index >= app->game_count) return false;

    char reason[2048] = "";
    NkRuntimePackageStatus status = player_app_validate_runtime_package(
        app, &app->games[game_index], NULL, reason, sizeof(reason));
    /* An older Nakagawa's package validates: it is rebuilt because it is old,
       not because it is broken. */
    if (status == NK_RUNTIME_PACKAGE_OK &&
        player_app_game_is_outdated(app, &app->games[game_index])) {
        return player_app_start_package_build(app, game_index);
    }
    if (status != NK_RUNTIME_PACKAGE_INCOMPATIBLE) {
        player_app_set_error(
            app, "PACKAGE_REBUILD_NOT_INCOMPATIBLE", "Package can't be rebuilt",
            reason[0] ? reason : "Rebuild is available only when the package is incompatible.",
            "Back to library", VIEW_LIBRARY);
        return false;
    }

    return player_app_start_package_build(app, game_index);
}

void player_app_poll_package_build(PlayerApp *app, uint64_t current_time_ms) {
    if (!app) return;
    package_builder_poll(&app->build_session, current_time_ms);
}

void player_app_cancel_package_build(PlayerApp *app) {
    if (!app) return;
    package_builder_cancel(&app->build_session);
}

bool player_app_prereq_begin(PlayerApp *app, int game_index,
                             bool python_missing, bool toolchain_missing) {
    if (!app || game_index < 0 || game_index >= app->game_count ||
        (!python_missing && !toolchain_missing)) return false;
    memset(&app->prerequisites, 0, sizeof(app->prerequisites));
    app->prerequisites.phase = PLAYER_PREREQ_CONSENT;
    snprintf(app->prerequisites.disc_id, sizeof(app->prerequisites.disc_id), "%s",
             app->games[game_index].disc_id);
    snprintf(app->prerequisites.iso_path, sizeof(app->prerequisites.iso_path), "%s",
             app->games[game_index].iso_path);
    app->prerequisites.bootstrap_python = python_missing;
    app->prerequisite_job_started = false;
    app->prerequisite_fetcher_started = false;
    app->prerequisite_bootstrap_ready = false;
    app->prerequisite_cancel_sent = false;
    app->active_view = VIEW_PREREQ_CONSENT;
    return true;
}

void player_app_prereq_accept(PlayerApp *app, bool bootstrap_python) {
    if (!app || app->prerequisites.phase != PLAYER_PREREQ_CONSENT) return;
    app->prerequisite_cancel_sent = false;
    app->prerequisites.phase = bootstrap_python
        ? PLAYER_PREREQ_BOOTSTRAP : PLAYER_PREREQ_DOWNLOAD;
    app->active_view = VIEW_PREREQ_PROGRESS;
}

void player_app_prereq_update_progress(PlayerApp *app, const char *item,
                                       uint64_t item_received,
                                       uint64_t item_total,
                                       uint64_t total_received,
                                       uint64_t total_bytes) {
    if (!app || (app->prerequisites.phase != PLAYER_PREREQ_BOOTSTRAP &&
                 app->prerequisites.phase != PLAYER_PREREQ_DOWNLOAD)) return;
    snprintf(app->prerequisites.current_item, sizeof(app->prerequisites.current_item),
             "%s", item ? item : "");
    app->prerequisites.item_total_bytes = item_total;
    app->prerequisites.item_received_bytes = item_received > item_total
        ? item_total : item_received;
    app->prerequisites.total_bytes = total_bytes;
    app->prerequisites.total_received_bytes = total_received > total_bytes
        ? total_bytes : total_received;
}

void player_app_prereq_complete(PlayerApp *app) {
    if (!app || (app->prerequisites.phase != PLAYER_PREREQ_BOOTSTRAP &&
                 app->prerequisites.phase != PLAYER_PREREQ_DOWNLOAD)) return;
    app->prerequisites.phase = PLAYER_PREREQ_INSTALLED;
    app->prerequisites.resume_build_pending = true;
    app->prerequisite_job_started = false;
    app->prerequisite_fetcher_started = false;
    app->prerequisite_bootstrap_ready = false;
    app->prerequisite_cancel_sent = false;
    app->active_view = VIEW_LIBRARY;
}

void player_app_prereq_fail(PlayerApp *app, const char *code,
                            const char *message) {
    if (!app) return;
    snprintf(app->prerequisites.error_code, sizeof(app->prerequisites.error_code),
             "%s", code && code[0] ? code : "PREREQUISITE_INSTALL_FAILED");
    snprintf(app->prerequisites.error_message, sizeof(app->prerequisites.error_message),
             "%s", message && message[0] ? message :
             "The build tools could not be installed. Check your internet connection and free "
             "disk space, then try again.");
    app->prerequisites.phase = PLAYER_PREREQ_FAILED;
    if (strcmp(app->prerequisites.error_code, "CLI_NOT_FOUND") == 0) {
        player_app_set_cli_not_found_error(app, "Retry download",
                                           VIEW_PREREQ_CONSENT);
    } else {
        player_app_set_error(app, app->prerequisites.error_code,
                             "Build tools could not be installed",
                             app->prerequisites.error_message,
                             "Retry download", VIEW_PREREQ_CONSENT);
    }
}

static void player_rebuild_queue_retry_tools(PlayerApp *app);

void player_app_prereq_retry(PlayerApp *app) {
    if (!app || app->prerequisites.phase != PLAYER_PREREQ_FAILED ||
        app->last_error.return_view != VIEW_PREREQ_CONSENT) return;
    app->prerequisites.phase = PLAYER_PREREQ_CONSENT;
    app->prerequisites.cancel_requested = false;
    app->prerequisite_cancel_sent = false;
    if (app->prerequisites.queue_retry) {
        app->prerequisites.queue_retry = false;
        player_rebuild_queue_retry_tools(app);
    }
    player_app_set_view(app, VIEW_PREREQ_CONSENT);
}

void player_app_prereq_cancel(PlayerApp *app) {
    if (!app) return;
    app->prerequisites.cancel_requested = true;
    app->prerequisites.resume_build_pending = false;
    if (app->prerequisites.phase == PLAYER_PREREQ_CONSENT) {
        player_app_prereq_finish_cancel(app);
    }
}

void player_app_prereq_finish_cancel(PlayerApp *app) {
    if (!app) return;
    app->prerequisites.cancel_requested = false;
    app->prerequisites.resume_build_pending = false;
    app->prerequisites.phase = PLAYER_PREREQ_CANCELLED;
    app->prerequisite_job_started = false;
    app->prerequisite_fetcher_started = false;
    app->prerequisite_bootstrap_ready = false;
    app->prerequisite_cancel_sent = false;
    app->active_view = VIEW_LIBRARY;
}

bool player_app_prereq_take_resume(PlayerApp *app) {
    if (!app || !app->prerequisites.resume_build_pending) return false;
    app->prerequisites.resume_build_pending = false;
    return true;
}

int player_app_prereq_resume_game(const PlayerApp *app) {
    if (!app || !app->prerequisites.disc_id[0]) return -1;
    return player_app_find_built_game(app, app->prerequisites.disc_id,
                                      app->prerequisites.iso_path);
}

bool player_app_prereq_resume_build(PlayerApp *app) {
    if (!app) return false;
    int game_index = player_app_prereq_resume_game(app);
    if (game_index < 0) {
        char message[256];
        snprintf(message, sizeof(message),
                 "The build tools are installed, but %s is no longer in your library, so "
                 "nothing was built. Add the game again to build it.",
                 app->prerequisites.disc_id[0] ? app->prerequisites.disc_id
                                               : "the game they were for");
        player_app_set_error(app, "PREREQUISITE_TITLE_GONE", "Game not in the library",
                             message, "Back to library", VIEW_LIBRARY);
        return false;
    }
    /* The download was for a build for Android: that build starts, not the PC's. */
    if (app->android_export.resume_after_tools) {
        app->android_export.resume_after_tools = false;
        /* Back to the Build for Android dialog, which shows the build; a refusal has
           already opened its card. */
        if (app->active_view == VIEW_PREREQ_PROGRESS || app->active_view == VIEW_PREREQ_CONSENT) {
            app->active_view = VIEW_LIBRARY;
        }
        return player_app_start_android_export(app, game_index);
    }
    /* The queue's build when its entry waits on this fetch with no build yet. A pending
       entry for the same game can still be built from its own page, and stays the person's. */
    const PlayerRebuildEntry *entry = player_app_rebuild_entry(app, &app->games[game_index]);
    bool queued = app->rebuild_queue.active && entry && entry->state == PLAYER_REBUILD_ACTIVE &&
                  app->rebuild_queue.build_generation == 0 &&
                  player_app_build_session_is_prerequisite_fetch(app);
    bool started = player_app_start_package_build_view(app, game_index, !queued, NULL);
    /* As the queue's own start does: the build is the queue's from here, so one that ends
       before the queue's next step still reaches the queue, not an error card. */
    if (started && queued && app->build_session.is_building) {
        app->rebuild_queue.build_generation = app->build_session.session_generation;
    }
    return started;
}

bool player_app_build_session_is_prerequisite_fetch(const PlayerApp *app) {
    return app && app->build_session.session_generation ==
                      app->prerequisite_session_generation;
}

bool player_app_open_prerequisite_about(PlayerApp *app) {
    if (!app) return false;
    char data_root[NK_MAX_PATH];
    char cli_path[NK_MAX_PATH];
    char error[512];
    PackagePrerequisiteList list;
    if (!player_app_data_root(app, data_root, sizeof(data_root))) {
        char unavailable[256];
        snprintf(unavailable, sizeof(unavailable), "%s before inspecting installed tools.",
                 player_data_dir_unavailable_text(nk_platform_host_kind()));
        player_app_set_error(app, "DATA_DIR_UNAVAILABLE", "Data folder not found",
                             unavailable, "Back to settings", VIEW_SETTINGS);
        return false;
    }
    if (!package_builder_find_cli(app->install_root, cli_path, sizeof(cli_path))) {
        player_app_set_cli_not_found_error(app, "Back to settings",
                                           VIEW_SETTINGS);
        return false;
    }
    if (!package_builder_load_prerequisites(cli_path, &list, error, sizeof(error))) {
        player_app_set_error_with_details(
            app, "PREREQUISITE_MANIFEST_INVALID", "Build tools could not be loaded",
            "Nakagawa Recomp couldn't read its list of build tools. Install it again, "
            "keeping its folder together.",
            error, "Back to settings", VIEW_SETTINGS);
        return false;
    }
    /* A verified release bundle (#1285) is what BUILD PACKAGE uses, so list it
       and its notices; otherwise list the per-user download. */
    char bundle_root[NK_MAX_PATH];
    if (package_builder_bundled_prerequisites_root(app->install_root, bundle_root,
                                                   sizeof(bundle_root)) &&
        package_builder_check_bundled_prerequisites(bundle_root, &list, error, sizeof(error)) ==
            PACKAGE_BUNDLE_VALID) {
        package_builder_mark_prerequisites_installed_at(&list, bundle_root);
    } else {
        bundle_root[0] = '\0';
        package_builder_mark_prerequisites_installed(&list, data_root);
    }
    app->prerequisites.items = list;
    snprintf(app->prerequisites.bundle_root, sizeof(app->prerequisites.bundle_root), "%s",
             bundle_root);
    app->prerequisites.item_count = 0;
    for (size_t i = 0; i < list.count; i++) {
        if (list.items[i].installed) app->prerequisites.item_count++;
    }
    app->requested_open_path[0] = '\0';
    player_app_set_view(app, VIEW_PREREQ_ABOUT);
    return true;
}

bool player_app_request_open_folder(PlayerApp *app, const char *path) {
    int n;
    if (!app) return false;
    app->request_open_folder = false;
    app->requested_open_path[0] = '\0';
    if (!path || !path[0]) return false;
    n = snprintf(app->requested_open_path, sizeof(app->requested_open_path), "%s", path);
    app->request_open_folder = n > 0 && (size_t)n < sizeof(app->requested_open_path);
    return app->request_open_folder;
}

bool player_app_request_license_folder(PlayerApp *app) {
    char data_root[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    int n;
    if (!app) return false;
    app->request_open_folder = false;
    if (app->prerequisites.bundle_root[0]) {
        n = snprintf(path, sizeof(path), "%s%cnotices", app->prerequisites.bundle_root,
                     nk_platform_path_separator());
        if (n < 0 || (size_t)n >= sizeof(path)) return false;
        return player_app_request_open_folder(app, path);
    }
    if (!player_app_data_root(app, data_root, sizeof(data_root)) || !data_root[0]) return false;
    n = snprintf(path, sizeof(path),
                 "%s%cprerequisites%cnotices", data_root,
                 nk_platform_path_separator(), nk_platform_path_separator());
    if (n < 0 || (size_t)n >= sizeof(path)) return false;
    return player_app_request_open_folder(app, path);
}

bool player_app_request_user_folder(PlayerApp *app, NkPathType kind) {
    char path[NK_MAX_PATH];
    if (!app || (kind != NK_PATH_DATA && kind != NK_PATH_LOGS)) return false;
    if (!nk_platform_get_path(kind, path, sizeof(path)) || !path[0] ||
        !nk_platform_mkdir_p(path)) {
        char unavailable[256];
        (void)snprintf(unavailable, sizeof(unavailable), "%s before showing this folder.",
                       player_data_dir_unavailable_text(nk_platform_host_kind()));
        player_app_set_error(app, "DATA_DIR_UNAVAILABLE", "Data folder not found",
                             unavailable, "Back to settings", VIEW_SETTINGS);
        return false;
    }
    return player_app_request_open_folder(app, path);
}

void player_app_remove_prerequisites(PlayerApp *app) {
    if (!app) return;
    /* The download comes first: it runs in the build session, so is_building is
       set while it downloads too (#4457). */
    if (app->prerequisite_job_started || app->prerequisite_fetcher_started ||
        app->prerequisites.phase == PLAYER_PREREQ_BOOTSTRAP ||
        app->prerequisites.phase == PLAYER_PREREQ_DOWNLOAD) {
        player_app_set_error(app, "TOOLS_IN_USE", "Build tools are in use",
                             "The build tools are being downloaded or installed. Wait for that to "
                             "finish, or cancel it, then remove them.",
                             "Back to settings", VIEW_SETTINGS);
        return;
    }
    /* Rebuild all can be running behind the confirmation card. */
    if (app->build_session.is_building) {
        player_app_set_error(app, "TOOLS_IN_USE", "Build tools are in use",
                             "Wait for the package build to finish, then remove the build tools.",
                             "Back to settings", VIEW_SETTINGS);
        return;
    }
    char data_root[NK_MAX_PATH];
    char code[48];
    char message[512];
    if (!player_app_data_root(app, data_root, sizeof(data_root))) {
        snprintf(code, sizeof(code), "DATA_DIR_UNAVAILABLE");
        snprintf(message, sizeof(message), "%s. No files were removed.",
                 player_data_dir_unavailable_text(nk_platform_host_kind()));
    } else if (package_builder_remove_downloaded_tools(data_root, code, sizeof(code),
                                                       message, sizeof(message))) {
        for (size_t i = 0; i < app->prerequisites.items.count; i++)
            app->prerequisites.items.items[i].installed = false;
        app->prerequisites.item_count = 0;
        app->prerequisites.phase = PLAYER_PREREQ_IDLE;
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "The downloaded build tools were removed.");
        player_app_set_view(app, VIEW_SETTINGS);
        return;
    }
    player_app_set_error(app, code[0] ? code : "TOOLS_REMOVE_FAILED",
                         "Downloaded build tools could not be removed",
                         message[0] ? message : "Close any program that is using the tools, then try again.",
                         "Back to settings", VIEW_SETTINGS);
}

/* True when `path` is `root` or lies inside it. */
static bool player_path_within(const char *path, const char *root) {
    size_t n = strlen(root);
    while (n > 0 && (root[n - 1] == '/' || root[n - 1] == '\\')) --n;
    if (n == 0 || strlen(path) < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = path[i];
        char b = root[i];
        if (!nk_platform_path_chars_equal(a, b)) return false;
    }
    return path[n] == '\0' || path[n] == '/' || path[n] == '\\';
}

/* The folders a reset may move that exist now, resolved and never created (looking does
   not make a folder to move). */
static size_t player_factory_reset_candidates(char found[][NK_MAX_PATH]) {
    static const NkPathType types[] = {
        NK_PATH_CONFIG, NK_PATH_DATA, NK_PATH_CACHE, NK_PATH_SAVES
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        if (nk_platform_resolve_path(types[i], found[count], NK_MAX_PATH) &&
            nk_platform_dir_exists(found[count])) {
            ++count;
        }
    }
    return count;
}

/* The move plan is built from the folders' names: one named inside another goes with it,
   and the rest move one by one. That holds only when each pair of folders nests on disk
   exactly as their names do. A link or junction in a folder or one of its parents can put a
   folder inside another under an unrelated name, or make two names one folder; a reset
   would then move a folder again inside an earlier move. False then, or when a folder's
   place on disk cannot be read. */
static bool player_factory_reset_nesting_matches_disk(void) {
    char found[PLAYER_FACTORY_RESET_FOLDERS][NK_MAX_PATH];
    char real[PLAYER_FACTORY_RESET_FOLDERS][NK_MAX_PATH];
    size_t count = player_factory_reset_candidates(found);
    for (size_t i = 0; i < count; ++i) {
        if (!nk_platform_real_path(found[i], real[i], sizeof(real[i]))) return false;
    }
    for (size_t i = 0; i < count; ++i) {
        for (size_t j = 0; j < count; ++j) {
            if (i != j && player_path_within(found[i], found[j]) !=
                              player_path_within(real[i], real[j]))
                return false;
        }
    }
    return true;
}

static bool player_factory_reset_known_layout(void) {
    char data[NK_MAX_PATH];
    char config[NK_MAX_PATH];
    if (!nk_platform_resolve_path(NK_PATH_DATA, data, sizeof(data)) ||
        !nk_platform_resolve_path(NK_PATH_CONFIG, config, sizeof(config)) ||
        strcmp(data, "/") == 0 || strcmp(config, "/") == 0) return false;
    if (!player_factory_reset_nesting_matches_disk()) return false;
    if (!player_path_within(config, data) && !player_path_within(data, config)) return true;
    if (strcmp(data, config) != 0) return false;

    /* Collocated legacy Linux XDG defaults still name a platform-derived Nakagawa
       directory. An override, a portable root or Android cannot report that layout. */
    NkUserDataLayout layout;
    char real_data[NK_MAX_PATH];
    return nk_platform_user_data_layout(&layout) && layout.old_in_use &&
           strcmp(data, layout.old_layout.path[NK_PATH_DATA]) == 0 &&
           strcmp(config, layout.old_layout.path[NK_PATH_CONFIG]) == 0 &&
           nk_platform_dir_exists(data) && nk_platform_real_path(data, real_data, sizeof(real_data)) &&
           strcmp(data, real_data) == 0;
}

static bool player_factory_reset_check_root(PlayerApp *app) {
    if (player_factory_reset_known_layout()) return true;
    player_app_set_error(app, "FACTORY_RESET_UNVERIFIED_ROOT", "Factory reset can't verify this data folder",
                         "Nakagawa cannot verify that it can safely move the folders in use here. Nothing was moved.",
                         "Back to settings", VIEW_SETTINGS);
    return false;
}

void player_app_open_factory_reset(PlayerApp *app) {
    if (app && player_factory_reset_check_root(app)) {
        player_app_set_view(app, VIEW_CONFIRM_FACTORY_RESET);
    }
}

size_t player_app_factory_reset_folders(const PlayerApp *app, char out[][NK_MAX_PATH],
                                        size_t cap) {
    if (!player_factory_reset_known_layout()) return 0;
    char found[PLAYER_FACTORY_RESET_FOLDERS][NK_MAX_PATH];
    size_t count = player_factory_reset_candidates(found);
    /* A runtime root (--runtime-root) is not one of them: it can be a checkout or an
       install folder, whose own files a reset must never move. One inside these
       folders goes with them (audit 2026-11-17). */
    (void)app;
    /* Only the outermost folders move: a folder inside another (saves inside
       data on Linux) goes with it. */
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
        bool inner = false;
        for (size_t j = 0; j < count && !inner; ++j) {
            if (i == j) continue;
            bool same = player_path_within(found[i], found[j]) &&
                        player_path_within(found[j], found[i]);
            inner = same ? j < i : player_path_within(found[i], found[j]);
        }
        if (inner) continue;
        if (out && kept < cap) snprintf(out[kept], NK_MAX_PATH, "%s", found[i]);
        ++kept;
    }
    return kept < cap ? kept : cap;
}

bool player_app_factory_reset(PlayerApp *app, const char *stamp) {
    if (!app || !stamp || !stamp[0]) return false;
    /* A problem report reads and writes in the user data, and a package age scan reads
       the packages there: either would run on into the moved or the fresh folders. */
    if (app->is_game_running || app->launch_pending || app->build_session.is_building ||
        app->prerequisite_job_started || app->prerequisite_fetcher_started ||
        app->update.phase == PLAYER_UPDATE_CHECKING ||
        app->update.phase == PLAYER_UPDATE_DOWNLOADING ||
        app->update.phase == PLAYER_UPDATE_INSTALLING ||
        app->report.phase == PLAYER_REPORT_PREVIEWING ||
        app->report.phase == PLAYER_REPORT_CREATING || app->outdated.scan_running) {
        player_app_set_error(app, "FACTORY_RESET_BUSY", "Factory reset has to wait",
                             "Stop the game, and let any build, tool download, update or "
                             "problem report finish, then reset again. Nothing was moved.",
                             "Back to settings", VIEW_SETTINGS);
        return false;
    }
    if (!player_factory_reset_check_root(app)) return false;
    char folders[PLAYER_FACTORY_RESET_FOLDERS][NK_MAX_PATH];
    char moved[PLAYER_FACTORY_RESET_FOLDERS][NK_MAX_PATH + 64];
    size_t count = player_app_factory_reset_folders(app, folders, PLAYER_FACTORY_RESET_FOLDERS);
    for (size_t i = 0; i < count; ++i) {
        /* A backup from an earlier reset in the same second keeps its name. */
        int written = snprintf(moved[i], sizeof(moved[i]), "%s-backup-%s", folders[i], stamp);
        for (int n = 2; written > 0 && (size_t)written < sizeof(moved[i]) && n < 100 &&
                        (nk_platform_dir_exists(moved[i]) || nk_platform_file_exists(moved[i]));
             ++n) {
            written = snprintf(moved[i], sizeof(moved[i]), "%s-backup-%s-%d", folders[i],
                               stamp, n);
        }
        bool renamed = written > 0 && (size_t)written < sizeof(moved[i]) &&
                       !nk_platform_dir_exists(moved[i]) &&
                       nk_rename_utf8(folders[i], moved[i]) == 0;
        if (!renamed) {
            int os_error = nk_platform_last_os_error();
            char reason[160] = "";
            (void)nk_platform_describe_os_error(os_error, reason, sizeof(reason));
            /* Put back what already moved, newest first. */
            bool restored = true;
            for (size_t j = i; j > 0; --j) {
                if (nk_rename_utf8(moved[j - 1], folders[j - 1]) != 0) restored = false;
            }
            char message[PLAYER_ERROR_DETAILS_MAX];
            snprintf(message, sizeof(message),
                     "%s could not be moved aside%s%s. A program may be using a file in it: "
                     "close it and reset again. %s",
                     folders[i], reason[0] ? ": " : "", reason,
                     restored ? "Nothing was moved."
                              : "Some folders could not be put back; their names end in "
                                "\"-backup-\" and the date.");
            player_dev_log_add(app, "settings", "factory reset stopped at %s (%s)", folders[i],
                               reason[0] ? reason : "rename failed");
            player_app_set_error(app, "FACTORY_RESET_FAILED", "Factory reset didn't finish",
                                 message, "Back to settings", VIEW_SETTINGS);
            return false;
        }
        printf("[PLAYER] Factory reset: moved %s to %s\n", folders[i], moved[i]);
    }
    /* Logs stay where they are. If they were inside a folder that moved, put them back.
       If that fails, the logs are in the backup and both stderr and the developer log say so. */
    char logs[NK_MAX_PATH];
    if (nk_platform_resolve_path(NK_PATH_LOGS, logs, sizeof(logs))) {
        for (size_t i = 0; i < count; ++i) {
            if (!player_path_within(logs, folders[i]) || player_path_within(folders[i], logs))
                continue;
            size_t n = strlen(folders[i]);
            while (n > 0 && (folders[i][n - 1] == '/' || folders[i][n - 1] == '\\')) --n;
            char moved_logs[NK_MAX_PATH + 64 + NK_MAX_PATH];
            char parent[NK_MAX_PATH];
            int w = snprintf(moved_logs, sizeof(moved_logs), "%s%s", moved[i], logs + n);
            if (w <= 0 || (size_t)w >= sizeof(moved_logs) || !nk_platform_dir_exists(moved_logs))
                break;
            if (player_path_parent_folder(logs, parent, sizeof(parent)) &&
                nk_platform_mkdir_p(parent) && nk_rename_utf8(moved_logs, logs) == 0) {
                printf("[PLAYER] Factory reset: kept the logs at %s\n", logs);
            } else {
                player_dev_log_add(app, "settings", "factory reset: the logs stayed in %s",
                                   moved_logs);
                /* The player quits after a reset, so the developer log goes with it. */
                fprintf(stderr, "[PLAYER] Factory reset: the logs stayed in %s\n", moved_logs);
            }
            break;
        }
    }
    app->factory_reset_done = true;
    app->should_quit = true;
    return true;
}

/* ---- Saves: back up, restore, add a save (#1883; player_state.h) ---- */

static const char *const k_save_backup_suffix[PLAYER_SAVE_BACKUP_KIND_COUNT] = {
    "", "-before-restore", "-before-add", "-before-remove", "-before-launch"
};

static void player_saves_error(char *error, size_t error_size, const char *format, ...) {
    va_list args;
    if (!error || error_size == 0) return;
    va_start(args, format);
    (void)vsnprintf(error, error_size, format, args);
    va_end(args);
}

/* "<lead> <what nk_zip refused> The file: <name>." */
static void player_saves_zip_error(char *error, size_t error_size, const char *lead,
                                   const NkZipError *zerr) {
    if (zerr->entry[0]) {
        player_saves_error(error, error_size, "%s %s The file: %s.", lead,
                           nk_zip_status_message(zerr->status), zerr->entry);
    } else {
        player_saves_error(error, error_size, "%s %s", lead, nk_zip_status_message(zerr->status));
    }
}

/* Every rename and folder sync the saves code makes, through the test seams. */
#if defined(NK_SAVES_TEST_SEAMS)
static unsigned s_saves_rename_calls;
static unsigned s_saves_rename_fail_at;
static bool s_saves_rename_fail_after;

void player_saves_test_fail_rename(unsigned nth) {
    s_saves_rename_fail_at = nth;
    s_saves_rename_fail_after = false;
    s_saves_rename_calls = 0;
}

void player_saves_test_fail_renames_from(unsigned nth) {
    player_saves_test_fail_rename(nth);
    s_saves_rename_fail_after = nth != 0u;
}

static int player_saves_rename(const char *from, const char *to) {
    if (s_saves_rename_fail_at != 0u) {
        ++s_saves_rename_calls;
        if (s_saves_rename_calls == s_saves_rename_fail_at ||
            (s_saves_rename_fail_after && s_saves_rename_calls > s_saves_rename_fail_at)) {
            return -1;
        }
    }
    return nk_rename_utf8(from, to);
}

static unsigned s_saves_sync_dir_calls;
static unsigned s_saves_sync_dir_fail_at;

void player_saves_test_fail_sync_dir(unsigned nth) {
    s_saves_sync_dir_fail_at = nth;
    s_saves_sync_dir_calls = 0;
}

static bool player_saves_sync_dir(const char *path) {
    if (s_saves_sync_dir_fail_at != 0u && ++s_saves_sync_dir_calls == s_saves_sync_dir_fail_at) {
        return false;
    }
    return nk_platform_sync_dir(path);
}
#else
#define player_saves_rename nk_rename_utf8
#define player_saves_sync_dir nk_platform_sync_dir
#endif

/* The Saves page on a READY shared stick (#2744), defined with Add a save below. */
static void player_saves_place_refusal(PlayerSavesPlace place, const char *code,
                                       const char *tail, char *error, size_t error_size);
static PlayerSavesResult player_saves_back_up_stick(PlayerApp *app, int game_index,
                                                    const char *stamp, PlayerSaveBackupKind kind,
                                                    char *out_path, size_t out_size, char *error,
                                                    size_t error_size);
static PlayerSavesResult player_saves_restore_stick(PlayerApp *app, int game_index,
                                                    NkZipReader *reader, const char *name,
                                                    const char *stamp, char *kept,
                                                    size_t kept_size, char *error,
                                                    size_t error_size);

bool player_app_save_folder(const GameRecord *game, char *out, size_t out_size) {
    char saves_root[NK_MAX_PATH];
    const char *slot;
    int written;
    if (!game || !out || out_size == 0) return false;
    out[0] = '\0';
    if (!nk_platform_get_path(NK_PATH_SAVES, saves_root, sizeof(saves_root))) return false;
    slot = game->disc_id[0] ? game->disc_id
         : (game->title_id[0] ? game->title_id : "unidentified");
    written = snprintf(out, out_size, "%s%c%s", saves_root, nk_platform_path_separator(), slot);
    if (written <= 0 || (size_t)written >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool player_app_save_folder_has_saves(const GameRecord *game, uint64_t *bytes) {
    char folder[NK_MAX_PATH];
    uint64_t size = 0u;
    if (bytes) *bytes = 0u;
    if (!player_app_save_folder(game, folder, sizeof(folder)) || nk_platform_path_missing(folder))
        return false;
    bool sized = nk_platform_tree_size(folder, NULL, &size);
    if (bytes && sized) *bytes = size;
    return (sized && size > 0u) || nk_zip_folder_state(folder) == NK_ZIP_FOLDER_HAS_ENTRIES;
}

bool player_app_save_backup_folder(const GameRecord *game, char *out, size_t out_size) {
    char data[NK_MAX_PATH];
    char sep = nk_platform_path_separator();
    int written;
    if (!game || !out || out_size == 0) return false;
    out[0] = '\0';
    if (!player_removal_disc_id_ok(game->disc_id) ||
        !nk_platform_get_path(NK_PATH_DATA, data, sizeof(data))) {
        return false;
    }
    written = snprintf(out, out_size, "%s%ctitles%c%s%csave-backups", data, sep, sep,
                       game->disc_id, sep);
    if (written <= 0 || (size_t)written >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

const char *player_app_saves_blocker(const PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) {
        return "The game is not in the library.";
    }
    if (!player_removal_disc_id_ok(app->games[game_index].disc_id)) {
        return "This game's disc ID cannot name a folder.";
    }
    if (app->is_game_running || app->launch_pending) {
        return "Stop the game first: it uses its save folder while it runs.";
    }
    return NULL;
}

NkMemstickCollisionResult player_app_bring_in_offer(const PlayerApp *app, int game_index,
                                                    NkMemstickPlanUnit *offer) {
    if (!offer) return NK_MEMSTICK_COLLISION_INVALID;
    memset(offer, 0, sizeof(*offer));
    char root[NK_MAX_PATH];
    if (!app || game_index < 0 || game_index >= app->game_count ||
        !player_removal_disc_id_ok(app->games[game_index].disc_id))
        return NK_MEMSTICK_COLLISION_INVALID;
    if (!nk_platform_get_path(NK_PATH_SAVES, root, sizeof(root)))
        return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    return nk_memstick_savedata_bring_in_offer(root, app->games[game_index].disc_id, offer);
}

NkMemstickCollisionResult player_app_bring_in(const PlayerApp *app, int game_index,
                                              const NkMemstickPlanUnit *offer) {
    if (!app || game_index < 0 || game_index >= app->game_count ||
        !player_removal_disc_id_ok(app->games[game_index].disc_id))
        return NK_MEMSTICK_COLLISION_INVALID;
    if (app->is_game_running || app->launch_pending) return NK_MEMSTICK_COLLISION_STICK_IN_USE;
    char root[NK_MAX_PATH];
    if (!nk_platform_get_path(NK_PATH_SAVES, root, sizeof(root)))
        return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    return nk_memstick_savedata_bring_in(root, app->games[game_index].disc_id, offer);
}

void player_app_save_stamp_now(char *out, size_t out_size) {
    time_t now = time(NULL);
    struct tm *local = localtime(&now);
    if (!out || out_size == 0) return;
    if (!local || strftime(out, out_size, "%Y%m%d-%H%M%S", local) == 0) {
        snprintf(out, out_size, "19800101-000000");
    }
}

static bool player_saves_stamp_ok(const char *stamp) {
    if (!stamp || strlen(stamp) != 15u || stamp[8] != '-') return false;
    for (size_t i = 0; i < 15u; ++i) {
        if (i != 8u && (stamp[i] < '0' || stamp[i] > '9')) return false;
    }
    return true;
}

static int player_saves_digits(const char *s, size_t count) {
    int value = 0;
    for (size_t i = 0; i < count; ++i) value = value * 10 + (s[i] - '0');
    return value;
}

/* The last number an automatic snapshot's name takes within one stamp. */
#define PLAYER_SAVES_LAUNCH_SEQUENCE_LAST 999u

/* The stamp one second after `stamp` (a valid stamp, player_saves_stamp_ok), into
   out[16]. A stamp that is not a calendar time gets the next stamp in name order.
   False past 99991231-235959. */
static bool player_saves_stamp_after(const char *stamp, char out[16]) {
    int year = player_saves_digits(stamp, 4);
    int month = player_saves_digits(stamp + 4, 2);
    int day = player_saves_digits(stamp + 6, 2);
    int hour = player_saves_digits(stamp + 9, 2);
    int minute = player_saves_digits(stamp + 11, 2);
    int second = player_saves_digits(stamp + 13, 2);
    static const int month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    int days = month >= 1 && month <= 12 ? month_days[month - 1] + (month == 2 && leap) : 0;
    if (days == 0 || day < 1 || day > days || hour > 23 || minute > 59 || second > 59) {
        snprintf(out, 16u, "%.15s", stamp);
        for (int i = 14; i >= 0; --i) {
            if (i == 8) continue;
            if (out[i] < '9') {
                ++out[i];
                return true;
            }
            out[i] = '0';
        }
        return false;
    }
    if (++second > 59) {
        second = 0;
        if (++minute > 59) {
            minute = 0;
            if (++hour > 23) {
                hour = 0;
                if (++day > days) {
                    day = 1;
                    if (++month > 12) {
                        month = 1;
                        ++year;
                    }
                }
            }
        }
    }
    /* Formatted wide first (-Wformat-truncation cannot see the ranges); past year 9999 the stamp
       is longer than 15 characters, so no name is left. */
    char text[72];
    int written = snprintf(text, sizeof(text), "%04d%02d%02d-%02d%02d%02d", year, month, day, hour,
                           minute, second);
    if (written != 15) return false;
    memcpy(out, text, 16u);
    return true;
}

/* The stamp as an MS-DOS date and time, for every entry of the backup. */
static void player_saves_dos_time(const char *stamp, uint16_t *dos_date, uint16_t *dos_time) {
    int year = player_saves_digits(stamp, 4);
    int month = player_saves_digits(stamp + 4, 2);
    int day = player_saves_digits(stamp + 6, 2);
    int hour = player_saves_digits(stamp + 9, 2);
    int minute = player_saves_digits(stamp + 11, 2);
    int second = player_saves_digits(stamp + 13, 2);
    if (year < 1980 || year > 2107 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 59) {
        *dos_date = (uint16_t)((1 << 5) | 1);   /* 1980-01-01 */
        *dos_time = 0;
        return;
    }
    *dos_date = (uint16_t)(((year - 1980) << 9) | (month << 5) | day);
    *dos_time = (uint16_t)((hour << 11) | (minute << 5) | (second / 2));
}

/* A backup's file name for this disc, read back into its parts. */
static bool player_saves_parse_backup(const char *disc_id, const char *name,
                                      PlayerSaveBackup *out) {
    size_t disc_length = strlen(disc_id);
    size_t length = strlen(name);
    const char *at;
    const char *end;
    PlayerSaveBackupKind kind = PLAYER_SAVE_BACKUP_MANUAL;
    unsigned sequence = 1;
    if (length < disc_length + 7u + 15u + 4u || length >= sizeof(out->name) ||
        strcmp(name + length - 4, ".zip") != 0 ||
        strncmp(name, disc_id, disc_length) != 0 ||
        strncmp(name + disc_length, "-saves-", 7) != 0) {
        return false;
    }
    at = name + disc_length + 7;
    end = name + length - 4;
    if (end - at < 15) return false;
    memcpy(out->stamp, at, 15);
    out->stamp[15] = '\0';
    if (!player_saves_stamp_ok(out->stamp)) return false;
    at += 15;
    for (int k = 1; k < PLAYER_SAVE_BACKUP_KIND_COUNT; ++k) {
        size_t n = strlen(k_save_backup_suffix[k]);
        if ((size_t)(end - at) >= n && strncmp(at, k_save_backup_suffix[k], n) == 0) {
            kind = (PlayerSaveBackupKind)k;
            at += n;
            break;
        }
    }
    if (at < end) {
        if (*at != '-' || end - at < 2) return false;
        sequence = 0;
        for (++at; at < end; ++at) {
            if (*at < '0' || *at > '9' || sequence > 99u) return false;
            sequence = sequence * 10u + (unsigned)(*at - '0');
        }
        if (sequence < 2u) return false;
    }
    snprintf(out->name, sizeof(out->name), "%s", name);
    out->kind = kind;
    out->sequence = sequence;
    return true;
}

/* Newest first: the later stamp, then the later of one second's backups. */
static int player_saves_backup_newer(const PlayerSaveBackup *a, const PlayerSaveBackup *b) {
    int by_stamp = strcmp(a->stamp, b->stamp);
    if (by_stamp != 0) return by_stamp;
    if (a->sequence != b->sequence) return a->sequence > b->sequence ? 1 : -1;
    return strcmp(a->name, b->name);
}

typedef struct {
    const char *disc_id;
    const char *folder;
    PlayerSaveBackup *out;
    size_t cap;
    size_t count;
    size_t total;
    bool automatic_only;
} PlayerSavesListing;

static bool player_saves_list_one(const char *name, void *ctx) {
    PlayerSavesListing *list = (PlayerSavesListing *)ctx;
    PlayerSaveBackup found;
    size_t at;
    memset(&found, 0, sizeof(found));
    if (!player_saves_parse_backup(list->disc_id, name, &found) ||
        (list->automatic_only && found.kind != PLAYER_SAVE_BACKUP_BEFORE_LAUNCH)) return true;
    list->total++;
    if (list->cap == 0) return true;
    /* Keep the `cap` newest, in order. */
    if (list->count == list->cap &&
        player_saves_backup_newer(&found, &list->out[list->count - 1]) <= 0) {
        return true;
    }
    if (list->count < list->cap) list->count++;
    at = list->count - 1;
    while (at > 0 && player_saves_backup_newer(&found, &list->out[at - 1]) > 0) {
        list->out[at] = list->out[at - 1];
        --at;
    }
    if (snprintf(found.path, sizeof(found.path), "%s%c%s", list->folder,
                 nk_platform_path_separator(), name) >= (int)sizeof(found.path)) {
        found.path[0] = '\0';
    }
    {
        int64_t bytes = nk_platform_get_file_size(found.path);
        found.bytes = bytes > 0 ? (uint64_t)bytes : 0u;
    }
    list->out[at] = found;
    return true;
}

size_t player_app_list_save_backups(const PlayerApp *app, int game_index, PlayerSaveBackup *out,
                                    size_t cap, size_t *out_total) {
    char folder[NK_MAX_PATH];
    PlayerSavesListing list;
    if (out_total) *out_total = 0;
    if (!app || game_index < 0 || game_index >= app->game_count ||
        !player_app_save_backup_folder(&app->games[game_index], folder, sizeof(folder)) ||
        !nk_platform_dir_exists(folder)) {
        return 0;
    }
    memset(&list, 0, sizeof(list));
    list.disc_id = app->games[game_index].disc_id;
    list.folder = folder;
    list.out = out;
    list.cap = out ? cap : 0;
    (void)nk_platform_list_files(folder, player_saves_list_one, &list);
    if (out_total) *out_total = list.total;
    return list.count;
}

/* Whether the folder may hold anything: true unless it lists whole with nothing in it.
   A folder that cannot be listed, or that holds only entries a backup would leave out
   (a link, a cloud placeholder), is not empty: it is backed up first, and that backup
   fails visibly, before anything replaces or deletes it. */
static bool player_saves_folder_has_entries(const char *folder) {
    return nk_zip_folder_state(folder) != NK_ZIP_FOLDER_EMPTY;
}

/* base + ext, or base-2 + ext and on, whichever is free. */
static bool player_saves_free_path(char *out, size_t out_size, const char *base,
                                   const char *ext, unsigned first, unsigned last) {
    for (unsigned n = first; n <= last; ++n) {
        int written = n == 1u ? snprintf(out, out_size, "%s%s", base, ext)
                              : snprintf(out, out_size, "%s-%u%s", base, n, ext);
        if (written <= 0 || (size_t)written >= out_size) return false;
        if (nk_platform_path_missing(out)) return true;
    }
    return false;
}

/* Backs up `folder` (the title's save folder, or the Memory Stick folder of its copied disc
   files) into the title's backup folder: the whole folder when paths is NULL, otherwise only
   those `path_count` entries of it (a game's units on the shared stick, #2744), each named
   relative to the folder as a whole-folder backup names it. */
static PlayerSavesResult player_saves_zip_into(PlayerApp *app, const GameRecord *game,
                                               const char *folder, const char *const *paths,
                                               size_t path_count, const char *stamp,
                                               PlayerSaveBackupKind kind, unsigned first_sequence,
                                               char *out_path, size_t out_size, char *error,
                                               size_t error_size);

static PlayerSavesResult player_saves_zip(PlayerApp *app, const GameRecord *game,
                                          const char *folder, const char *stamp,
                                          PlayerSaveBackupKind kind, unsigned first_sequence,
                                          char *out_path, size_t out_size, char *error, size_t error_size) {
    return player_saves_zip_into(app, game, folder, NULL, 0u, stamp, kind, first_sequence,
                                 out_path, out_size, error, error_size);
}

static PlayerSavesResult player_saves_zip_into(PlayerApp *app, const GameRecord *game,
                                               const char *folder, const char *const *paths,
                                               size_t path_count, const char *stamp,
                                               PlayerSaveBackupKind kind, unsigned first_sequence,
                                               char *out_path, size_t out_size, char *error,
                                               size_t error_size) {
    char backups[NK_MAX_PATH];
    char base[NK_MAX_PATH + 96];
    char path[NK_MAX_PATH + 128];
    char part[NK_MAX_PATH + 160];
    NkZipError zerr;
    NkZipReader *check = NULL;
    NkZipStatus status;
    uint16_t dos_date = 0;
    uint16_t dos_time = 0;
    size_t entries = 0;
    uint64_t bytes = 0;
    if (out_path && out_size) out_path[0] = '\0';
    if (!nk_platform_dir_exists(folder) ||
        (paths ? path_count == 0u : !player_saves_folder_has_entries(folder))) {
        return PLAYER_SAVES_NOTHING;
    }
    if (!player_app_save_backup_folder(game, backups, sizeof(backups)) ||
        !nk_platform_mkdir_p_private(backups)) {
        player_saves_error(error, error_size, "The backup folder %s could not be made.",
                           backups[0] ? backups : "for this game");
        return PLAYER_SAVES_FAILED;
    }
    snprintf(base, sizeof(base), "%s%c%s-saves-%s%s", backups, nk_platform_path_separator(),
             game->disc_id, stamp, k_save_backup_suffix[kind]);
    unsigned last_sequence = kind == PLAYER_SAVE_BACKUP_BEFORE_LAUNCH ? PLAYER_SAVES_LAUNCH_SEQUENCE_LAST : 99u;
    if (!player_saves_free_path(path, sizeof(path), base, ".zip", first_sequence, last_sequence)) {
        player_saves_error(error, error_size, "No free name for a backup in %s.", backups);
        return PLAYER_SAVES_FAILED;
    }
    if (kind == PLAYER_SAVE_BACKUP_BEFORE_LAUNCH) {
        /* The launch lock serializes this staging name. A retry can remove a
           partial copy left by a process that stopped before publishing. */
        snprintf(part, sizeof(part), "%s%c.before-launch.zip.part", backups,
                 nk_platform_path_separator());
    } else {
        snprintf(part, sizeof(part), "%s.part", path);
    }
    (void)nk_remove_utf8(part);
    player_saves_dos_time(stamp, &dos_date, &dos_time);
    status = paths ? nk_zip_write_paths(folder, paths, path_count, part, dos_date, dos_time,
                                        &entries, &bytes, &zerr)
                   : nk_zip_write_folder(folder, part, dos_date, dos_time, &entries, &bytes, &zerr);
    if (status != NK_ZIP_OK) {
        player_saves_zip_error(error, error_size, "The saves could not be backed up.", &zerr);
        player_dev_log_add(app, "saves", "backup of %s refused: %s %s", folder,
                           nk_zip_status_code(status), zerr.entry);
        return PLAYER_SAVES_FAILED;
    }
    /* Read back whole: a backup that is kept is one that restores. */
    status = nk_zip_reader_open_file(&check, part, &zerr);
    if (status == NK_ZIP_OK) {
        status = nk_zip_reader_verify(check, &zerr);
        nk_zip_reader_close(check);
    }
    if (status != NK_ZIP_OK) {
        (void)nk_remove_utf8(part);
        player_saves_zip_error(error, error_size, "The backup did not read back whole.", &zerr);
        return PLAYER_SAVES_FAILED;
    }
    if (player_saves_rename(part, path) != 0) {
        (void)nk_remove_utf8(part);
        player_saves_error(error, error_size, "The backup could not be saved as %s.", path);
        return PLAYER_SAVES_FAILED;
    }
    /* The archive's bytes are on the disk (nk_zip_write_folder); so is its name before
       anything that trusts the backup deletes or replaces the saves. */
    if (!player_saves_sync_dir(backups)) {
        player_saves_error(error, error_size,
                           "The backup %s was written, but could not be confirmed on the disk.",
                           path);
        player_dev_log_add(app, "saves", "backup %s: folder sync failed", path);
        return PLAYER_SAVES_FAILED;
    }
    player_dev_log_add(app, "saves", "backed up %s to %s (%lu entries, %llu bytes)", folder, path,
                       (unsigned long)entries, (unsigned long long)bytes);
    if (out_path && out_size) snprintf(out_path, out_size, "%s", path);
    return PLAYER_SAVES_DONE;
}

/* Automatic snapshots share the restore list. Only files parsed as this
   title's before-launch snapshots are candidates for deduplication or pruning. */
static bool player_saves_list_automatic(const char *name, bool is_dir, void *ctx) {
    return is_dir || player_saves_list_one(name, ctx);
}

typedef struct {
    const char *disc_id;
    const char *folder;
    const PlayerSaveBackup *cutoff;
    bool failed;
} PlayerSavesRotation;

static bool player_saves_prune_automatic(const char *name, bool is_dir, void *ctx) {
    PlayerSavesRotation *rotation = (PlayerSavesRotation *)ctx;
    PlayerSaveBackup found;
    if (is_dir || !player_saves_parse_backup(rotation->disc_id, name, &found) ||
        found.kind != PLAYER_SAVE_BACKUP_BEFORE_LAUNCH ||
        player_saves_backup_newer(&found, rotation->cutoff) >= 0) return true;
    int written = snprintf(found.path, sizeof(found.path), "%s%c%s", rotation->folder,
                           nk_platform_path_separator(), name);
    if (written <= 0 || (size_t)written >= sizeof(found.path) ||
        nk_remove_utf8(found.path) != 0) rotation->failed = true;
    return true;
}

/* One automatic snapshot of `folder` (the whole folder when paths is NULL, otherwise those
   `path_count` entries of it, a title's units on the shared stick), unless it matches the newest
   one, then the rotation. Runs under the before-launch lock. */
static void player_saves_snapshot_locked(const GameRecord *game, const char *folder,
                                         const char *const *paths, size_t path_count,
                                         const char *backups, const char *stamp, size_t keep,
                                         char *error, size_t error_size) {
    PlayerSaveBackup saved[PLAYER_SAVE_BACKUP_KEEP_MAX];
    PlayerSavesListing list = {0};
    list.disc_id = game->disc_id;
    list.folder = backups;
    list.out = saved;
    list.cap = keep;
    list.automatic_only = true;
    if (!nk_platform_list_dir_counted(backups, player_saves_list_automatic, &list, NULL)) {
        player_saves_error(error, error_size, "The save backups could not be listed.");
        return;
    }
    bool unchanged = false;
    if (list.count > 0u) {
        uint8_t source[32], previous[32];
        NkZipError zerr;
        NkZipStatus status = paths ? nk_zip_paths_digest(folder, paths, path_count, source, &zerr)
                                   : nk_zip_folder_digest(folder, source, &zerr);
        if (status != NK_ZIP_OK) {
            player_saves_zip_error(error, error_size, "The saves could not be read.", &zerr);
            return;
        }
        NkZipReader *reader = NULL;
        if (nk_zip_reader_open_file(&reader, saved[0].path, &zerr) == NK_ZIP_OK) {
            unchanged = nk_zip_reader_digest(reader, previous, &zerr) == NK_ZIP_OK &&
                        memcmp(source, previous, sizeof(source)) == 0;
            nk_zip_reader_close(reader);
        }
        /* An unreadable archive cannot establish equality. Try a fresh backup. */
    }
    if (!unchanged) {
        unsigned sequence = 1u;
        char next_stamp[16];
        if (list.count > 0u && strcmp(stamp, saved[0].stamp) <= 0) {
            stamp = saved[0].stamp;
            sequence = saved[0].sequence + 1u;
            if (sequence > PLAYER_SAVES_LAUNCH_SEQUENCE_LAST) {
                /* The newest snapshot's stamp is at or ahead of the clock (a clock set
                   back) and has no number left: name this one a second after it, so it
                   still sorts newest and the rotation below keeps it. */
                if (!player_saves_stamp_after(saved[0].stamp, next_stamp)) {
                    player_saves_error(error, error_size, "No free name for an automatic save backup.");
                    return;
                }
                stamp = next_stamp;
                sequence = 1u;
            }
        }
        PlayerSavesResult result = player_saves_zip_into(
            NULL, game, folder, paths, path_count, stamp, PLAYER_SAVE_BACKUP_BEFORE_LAUNCH,
            sequence, NULL, 0, error, error_size);
        if (result == PLAYER_SAVES_FAILED) return;
        if (result == PLAYER_SAVES_NOTHING) {
            player_saves_error(error, error_size, "The save folder changed while it was being backed up.");
            return;
        }
        list.count = 0u;
        list.total = 0u;
        if (!nk_platform_list_dir_counted(backups, player_saves_list_automatic, &list, NULL)) {
            player_saves_error(error, error_size, "The save backups could not be listed.");
            return;
        }
    }
    if (list.total > keep) {
        PlayerSavesRotation rotation = {game->disc_id, backups, &saved[keep - 1u], false};
        if (!nk_platform_list_dir_counted(backups, player_saves_prune_automatic, &rotation, NULL) ||
            rotation.failed || !nk_platform_sync_dir(backups)) {
            player_saves_error(error, error_size, "Older automatic save backups could not be removed.");
        }
    }
}

/* The snapshot under the before-launch lock in the title's backup folder. */
static void player_save_backup_snapshot(PlayerLaunchWork *work, const char *folder,
                                        const char *const *paths, size_t path_count) {
    char backups[NK_MAX_PATH];
    char *error = work->save_backup_error;
    const size_t error_size = sizeof(work->save_backup_error);
    if (!player_app_save_backup_folder(&work->game, backups, sizeof(backups)) ||
        !nk_platform_mkdir_p_private(backups)) {
        player_saves_error(error, error_size, "The save backup folder could not be created.");
        return;
    }
    char lock_path[NK_MAX_PATH + 32];
    snprintf(lock_path, sizeof(lock_path), "%s%c.before-launch.lock", backups,
             nk_platform_path_separator());
    NkFileLock lock;
    if (!nk_platform_file_lock_acquire(&lock, lock_path, 0u)) {
        player_saves_error(error, error_size, "The automatic save backup lock could not be acquired.");
        return;
    }
    player_saves_snapshot_locked(&work->game, folder, paths, path_count, backups,
                                 work->save_backup_stamp,
                                 (size_t)work->settings.save_backup_keep, error, error_size);
    nk_platform_file_lock_release(&lock);
}

/* On a READY shared stick: the title's units; defined with the shared-stick code below. */
static void player_save_backup_before_launch_stick(PlayerLaunchWork *work);

static void player_save_backup_before_launch(PlayerLaunchWork *work) {
    int keep = work->settings.save_backup_keep;
    if (keep <= 0 || keep > PLAYER_SAVE_BACKUP_KEEP_MAX) return;
    char *error = work->save_backup_error;
    const size_t error_size = sizeof(work->save_backup_error);
    if (work->session.shared_stick_saves[0]) {
        /* The launch uses the shared Memory Stick (#2744, #3951): the saves are where the Saves
           page's Back up takes them. Until the stick is READY that is still the title's old
           folder, which the first move only reads. */
        const char *code = NULL;
        char old[NK_MAX_PATH];
        PlayerSavesPlace place = player_app_saves_place(&code);
        if (place == PLAYER_SAVES_SHARED_STICK) {
            player_save_backup_before_launch_stick(work);
            return;
        }
        if (place == PLAYER_SAVES_REFUSED) {
            player_saves_place_refusal(place, code, "Nothing was backed up.", error, error_size);
            return;
        }
        if (!player_app_save_folder(&work->game, old, sizeof(old))) {
            player_saves_error(error, error_size, "The save folder could not be resolved.");
            return;
        }
        if (nk_platform_path_missing(old) || nk_zip_folder_state(old) == NK_ZIP_FOLDER_EMPTY) {
            return;
        }
        player_save_backup_snapshot(work, old, NULL, 0u);
        return;
    }
    const char *folder = work->session.memstick_root;
    if (nk_zip_folder_state(folder) == NK_ZIP_FOLDER_EMPTY) return;

    char managed[NK_MAX_PATH], expected[NK_MAX_PATH], actual[NK_MAX_PATH];
    /* Developer layouts and SR_MEMSTICK may be shared or disposable. The title's
       restore action swaps the managed slot, so only archive saves from that slot. */
    if (!player_app_save_folder(&work->game, managed, sizeof(managed)) ||
        !nk_platform_real_path(folder, actual, sizeof(actual))) {
        player_saves_error(error, error_size, "The save folder could not be resolved.");
        return;
    }
    bool managed_resolved = nk_platform_real_path(managed, expected, sizeof(expected));
    if (!managed_resolved && !nk_platform_path_missing(managed)) {
        player_saves_error(error, error_size, "The managed save folder could not be resolved.");
        return;
    }
    if (!managed_resolved || strcmp(actual, expected) != 0) {
        work->save_backup_redirected = true;
        return;
    }
    player_save_backup_snapshot(work, folder, NULL, 0u);
}

PlayerSavesResult player_app_back_up_saves(PlayerApp *app, int game_index, const char *stamp,
                                           PlayerSaveBackupKind kind, char *out_path,
                                           size_t out_path_size, char *error,
                                           size_t error_size) {
    char folder[NK_MAX_PATH];
    const char *blocker = player_app_saves_blocker(app, game_index);
    if (error && error_size) error[0] = '\0';
    if (out_path && out_path_size) out_path[0] = '\0';
    if (blocker) {
        player_saves_error(error, error_size, "%s", blocker);
        return PLAYER_SAVES_FAILED;
    }
    if (!player_saves_stamp_ok(stamp) || (int)kind < 0 ||
        kind >= PLAYER_SAVE_BACKUP_BEFORE_LAUNCH) {
        player_saves_error(error, error_size, "The backup could not be named.");
        return PLAYER_SAVES_FAILED;
    }
    {
        /* While the first move runs, the old folder is only read, so it is backed up as before. */
        const char *code = NULL;
        PlayerSavesPlace place = player_app_saves_place(&code);
        if (place == PLAYER_SAVES_SHARED_STICK) {
            return player_saves_back_up_stick(app, game_index, stamp, kind, out_path,
                                              out_path_size, error, error_size);
        }
        if (place == PLAYER_SAVES_REFUSED) {
            player_saves_place_refusal(place, code, "Nothing was backed up.", error, error_size);
            return PLAYER_SAVES_FAILED;
        }
    }
    if (!player_app_save_folder(&app->games[game_index], folder, sizeof(folder))) {
        player_saves_error(error, error_size, "The save folder could not be found.");
        return PLAYER_SAVES_FAILED;
    }
    return player_saves_zip(app, &app->games[game_index], folder, stamp, kind, 1u, out_path,
                            out_path_size, error, error_size);
}

static PlayerSavesResult player_saves_restore_held(PlayerApp *app, int game_index,
                                                   const char *backup_path, const char *stamp,
                                                   char *kept, size_t kept_size, char *error,
                                                   size_t error_size) {
    char backups[NK_MAX_PATH];
    char folder[NK_MAX_PATH];
    char parent[NK_MAX_PATH];
    char base[NK_MAX_PATH + 96];
    char temp[NK_MAX_PATH + 128];
    char aside[NK_MAX_PATH + 128];
    char sub[PLAYER_ERROR_DETAILS_MAX];
    char reason[160] = "";
    PlayerSaveBackup parsed;
    NkZipReader *reader = NULL;
    NkZipError zerr;
    NkZipStatus status;
    const GameRecord *game;
    const char *blocker = player_app_saves_blocker(app, game_index);
    const char *name;
    const char *code = NULL;
    PlayerSavesPlace place;
    bool had;
    bool full;
    if (error && error_size) error[0] = '\0';
    if (kept && kept_size) kept[0] = '\0';
    if (blocker) {
        player_saves_error(error, error_size, "%s Nothing was restored.", blocker);
        return PLAYER_SAVES_FAILED;
    }
    if (!player_saves_stamp_ok(stamp)) {
        player_saves_error(error, error_size, "The restore could not be named. Nothing was restored.");
        return PLAYER_SAVES_FAILED;
    }
    place = player_app_saves_place(&code);
    if (place == PLAYER_SAVES_MOVING || place == PLAYER_SAVES_REFUSED) {
        player_saves_place_refusal(place, code, "Nothing was restored.", error, error_size);
        return PLAYER_SAVES_FAILED;
    }
    game = &app->games[game_index];
    /* Only a backup of this title, straight from its backup folder. */
    name = backup_path ? backup_path + strlen(backup_path) : NULL;
    while (name && name > backup_path && name[-1] != '/' && name[-1] != '\\') --name;
    memset(&parsed, 0, sizeof(parsed));
    if (!backup_path || !player_app_save_backup_folder(game, backups, sizeof(backups)) ||
        !player_path_within(backup_path, backups) ||
        (size_t)(name - backup_path) != strlen(backups) + 1u ||
        !player_saves_parse_backup(game->disc_id, name, &parsed)) {
        player_saves_error(error, error_size,
                           "That file is not one of this game's backups. Nothing was restored.");
        return PLAYER_SAVES_FAILED;
    }
    if (!nk_platform_file_exists(backup_path)) {
        player_saves_error(error, error_size, "The backup %s is gone. Nothing was restored.", name);
        return PLAYER_SAVES_FAILED;
    }
    /* The whole archive is checked before anything moves. */
    status = nk_zip_reader_open_file(&reader, backup_path, &zerr);
    if (status == NK_ZIP_OK) status = nk_zip_reader_verify(reader, &zerr);
    if (status != NK_ZIP_OK) {
        nk_zip_reader_close(reader);
        snprintf(sub, sizeof(sub), "Nothing was restored: the backup %s was refused.", name);
        player_saves_zip_error(error, error_size, sub, &zerr);
        player_dev_log_add(app, "saves", "restore of %s refused: %s %s", backup_path,
                           nk_zip_status_code(status), zerr.entry);
        return PLAYER_SAVES_FAILED;
    }
    if (place == PLAYER_SAVES_SHARED_STICK) {
        return player_saves_restore_stick(app, game_index, reader, name, stamp, kept, kept_size,
                                          error, error_size);
    }
    if (!player_app_save_folder(game, folder, sizeof(folder)) ||
        !player_path_parent_folder(folder, parent, sizeof(parent))) {
        nk_zip_reader_close(reader);
        player_saves_error(error, error_size,
                           "The save folder could not be found. Nothing was restored.");
        return PLAYER_SAVES_FAILED;
    }
    had = nk_platform_dir_exists(folder);
    full = had && player_saves_folder_has_entries(folder);
    if (full &&
        player_saves_zip(app, game, folder, stamp, PLAYER_SAVE_BACKUP_BEFORE_RESTORE, 1u, NULL, 0,
                         sub, sizeof(sub)) == PLAYER_SAVES_FAILED) {
        nk_zip_reader_close(reader);
        player_saves_error(error, error_size,
                           "Your saves could not be backed up first, so nothing was restored. %s",
                           sub);
        return PLAYER_SAVES_FAILED;
    }
    /* A new folder beside the save folder, on the same disk, so the swap is two renames. */
    snprintf(base, sizeof(base), "%s%c.%s-restore-%s", parent, nk_platform_path_separator(),
             game->disc_id, stamp);
    if (!player_saves_free_path(temp, sizeof(temp), base, "", 1u, 99u) || !nk_platform_mkdir_p(temp)) {
        nk_zip_reader_close(reader);
        player_saves_error(error, error_size,
                           "A folder for the restore could not be made in %s. Nothing was "
                           "restored.", parent);
        return PLAYER_SAVES_FAILED;
    }
    status = nk_zip_reader_extract(reader, temp, &zerr);
    nk_zip_reader_close(reader);
    if (status != NK_ZIP_OK) {
        (void)nk_platform_remove_tree(temp, NULL);
        snprintf(sub, sizeof(sub), "Nothing was restored: the backup %s could not be unpacked.",
                 name);
        player_saves_zip_error(error, error_size, sub, &zerr);
        return PLAYER_SAVES_FAILED;
    }
    aside[0] = '\0';
    if (had && !full) {
        /* An empty save folder holds nothing to keep. */
        if (!nk_platform_remove_tree(folder, NULL)) {
            (void)nk_platform_remove_tree(temp, NULL);
            player_saves_error(error, error_size,
                               "The empty save folder %s could not be replaced. Nothing was "
                               "restored.", folder);
            return PLAYER_SAVES_FAILED;
        }
        had = false;
    }
    if (had) {
        snprintf(base, sizeof(base), "%s-backup-%s", folder, stamp);
        if (!player_saves_free_path(aside, sizeof(aside), base, "", 1u, 99u) ||
            player_saves_rename(folder, aside) != 0) {
            (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason,
                                                sizeof(reason));
            (void)nk_platform_remove_tree(temp, NULL);
            player_saves_error(error, error_size,
                               "Your save folder could not be moved aside%s%s. A program may be "
                               "using a file in it: close it and try again. Nothing was restored.",
                               reason[0] ? ": " : "", reason);
            return PLAYER_SAVES_FAILED;
        }
    }
    if (player_saves_rename(temp, folder) != 0) {
        bool back;
        (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason, sizeof(reason));
        back = !had || player_saves_rename(aside, folder) == 0;
        (void)nk_platform_remove_tree(temp, NULL);
        if (back) {
            player_saves_error(error, error_size,
                               "The restored saves could not be put in place%s%s. Your saves "
                               "are as they were.", reason[0] ? ": " : "", reason);
        } else {
            /* The save folder is gone from its place: the active saves changed (#4495). */
            player_app_note_save_change(app, game->disc_id);
            player_saves_error(error, error_size,
                               "The restored saves could not be put in place%s%s, and your "
                               "saves could not be moved back: they are in %s.",
                               reason[0] ? ": " : "", reason, aside);
        }
        player_dev_log_add(app, "saves", "restore swap failed for %s (%s)", folder,
                           back ? "put back" : "left aside");
        return PLAYER_SAVES_FAILED;
    }
    /* The restored saves are the active ones now; a copy made before is out of date (#4495). */
    player_app_note_save_change(app, game->disc_id);
    /* The restored files are on the disk (nk_zip_reader_extract); so is the swap. A swap that
       cannot be confirmed is still done (the saves are restored, and the old ones kept aside),
       and the user is told. */
    if (!player_saves_sync_dir(parent)) {
        player_saves_error(error, error_size,
                           "The change could not be confirmed on the disk%s.",
                           had ? ", so keep the folder of your saves from before" : "");
        player_dev_log_add(app, "saves", "restore of %s: folder sync failed", folder);
    }
    if (kept && kept_size && had) snprintf(kept, kept_size, "%s", aside);
    player_dev_log_add(app, "saves", "restored %s into %s%s%s", backup_path, folder,
                       had ? "; the old saves are in " : "", had ? aside : "");
    return PLAYER_SAVES_DONE;
}

/* A PSP save folder's name: the game's ID and the save's name, letters, digits, '_' and '-'. */
static bool player_saves_folder_name_ok(const char *name) {
    size_t length = strlen(name);
    if (length == 0 || length > 64u) return false;
    for (size_t i = 0; i < length; ++i) {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

typedef struct {
    char *name;
    bool folder;
} PlayerSavesListed;

typedef struct {
    PlayerSavesListed *items;
    size_t count;
    size_t capacity;
    bool failed;
} PlayerSavesFolderList;

static bool player_saves_list_add(const char *name, bool is_dir, void *ctx) {
    PlayerSavesFolderList *list = (PlayerSavesFolderList *)ctx;
    size_t size = strlen(name) + 1u;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2u : 16u;
        PlayerSavesListed *grown =
            (PlayerSavesListed *)realloc(list->items, capacity * sizeof(*grown));
        if (!grown) {
            list->failed = true;
            return false;
        }
        list->items = grown;
        list->capacity = capacity;
    }
    list->items[list->count].name = (char *)malloc(size);
    if (!list->items[list->count].name) {
        list->failed = true;
        return false;
    }
    memcpy(list->items[list->count].name, name, size);
    list->items[list->count].folder = is_dir;
    list->count++;
    return true;
}

typedef struct {
    size_t entries;
    uint64_t bytes;
    char problem[NK_MAX_PATH + 320];  /* a target path (NK_MAX_PATH + 256) and words */
} PlayerSavesCopy;

static bool player_saves_copy_file(const char *from, const char *to, PlayerSavesCopy *copy) {
    unsigned char buffer[16384];
    FILE *in = nk_fopen_utf8(from, "rb");
    FILE *out;
    bool ok = true;
    if (!in) {
        snprintf(copy->problem, sizeof(copy->problem), "%s could not be read.", from);
        return false;
    }
    out = nk_fopen_utf8(to, "wb");
    if (!out) {
        fclose(in);
        snprintf(copy->problem, sizeof(copy->problem), "%s could not be written.", to);
        return false;
    }
    for (;;) {
        size_t got = fread(buffer, 1, sizeof(buffer), in);
        if (got == 0) break;
        copy->bytes += got;
        if (copy->bytes > NK_ZIP_MAX_TOTAL_BYTES) {
            snprintf(copy->problem, sizeof(copy->problem),
                     "The save is larger than 512 MiB, more than a save can be.");
            ok = false;
            break;
        }
        if (fwrite(buffer, 1, got, out) != got) {
            snprintf(copy->problem, sizeof(copy->problem), "%s could not be written.", to);
            ok = false;
            break;
        }
    }
    if (ok && ferror(in)) {
        snprintf(copy->problem, sizeof(copy->problem), "%s could not be read.", from);
        ok = false;
    }
    if (ok && !nk_platform_sync_file(out)) {
        snprintf(copy->problem, sizeof(copy->problem), "%s could not be written to the disk.", to);
        ok = false;
    }
    fclose(in);
    if (fclose(out) != 0 && ok) {
        snprintf(copy->problem, sizeof(copy->problem), "%s could not be written.", to);
        ok = false;
    }
    return ok;
}

/* Copies a picked save folder's files and folders within the backup caps, each on the disk
   before the copy is put in place. A save holding an entry the copy would leave out (a link,
   a junction, a cloud file that is not on this computer) is refused, not copied in part. */
static bool player_saves_copy_tree(const char *from, const char *to, unsigned depth,
                                   PlayerSavesCopy *copy) {
    PlayerSavesFolderList list;
    bool ok = true;
    char sep = nk_platform_path_separator();
    memset(&list, 0, sizeof(list));
    if (depth > NK_ZIP_MAX_DEPTH) {
        snprintf(copy->problem, sizeof(copy->problem), "The save has too many folders inside "
                 "folders.");
        return false;
    }
    size_t skipped = 0;
    if (!nk_platform_list_dir_counted(from, player_saves_list_add, &list, &skipped) ||
        list.failed) {
        snprintf(copy->problem, sizeof(copy->problem), "%s could not be read.", from);
        ok = false;
    } else if (skipped > 0u) {
        snprintf(copy->problem, sizeof(copy->problem),
                 "%s holds a link, a junction or a cloud file that is not on this computer, "
                 "which a save copy would leave out.", from);
        ok = false;
    }
    for (size_t i = 0; ok && i < list.count; ++i) {
        char source[NK_MAX_PATH + 256];
        char target[NK_MAX_PATH + 256];
        int a = snprintf(source, sizeof(source), "%s%c%s", from, sep, list.items[i].name);
        int b = snprintf(target, sizeof(target), "%s%c%s", to, sep, list.items[i].name);
        if (a <= 0 || (size_t)a >= sizeof(source) || b <= 0 || (size_t)b >= sizeof(target)) {
            snprintf(copy->problem, sizeof(copy->problem), "A path in the save is too long.");
            ok = false;
        } else if (++copy->entries > NK_ZIP_MAX_ENTRIES) {
            snprintf(copy->problem, sizeof(copy->problem),
                     "The save holds more than 4096 files and folders.");
            ok = false;
        } else if (list.items[i].folder) {
            ok = nk_platform_mkdir_p(target);
            if (!ok) {
                snprintf(copy->problem, sizeof(copy->problem), "%s could not be made.", target);
            } else {
                ok = player_saves_copy_tree(source, target, depth + 1u, copy);
            }
        } else {
            ok = player_saves_copy_file(source, target, copy);
        }
    }
    if (ok && !player_saves_sync_dir(to)) {
        snprintf(copy->problem, sizeof(copy->problem), "%s could not be written to the disk.", to);
        ok = false;
    }
    for (size_t i = 0; i < list.count; ++i) free(list.items[i].name);
    free(list.items);
    return ok;
}

/* ---- The Saves page on the shared Memory Stick (#2744; player_state.h, PlayerSavesPlace) ---- */

PlayerSavesPlace player_app_saves_place(const char **code) {
    char saves[NK_MAX_PATH];
    NkMemstickLayout layout;
    NkMemstickLayoutResult read;
    PlayerSavesPlace place;
    if (code) *code = NULL;
    if (!nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves))) {
        if (code) *code = nk_memstick_layout_result_code(NK_MEMSTICK_LAYOUT_IO);
        return PLAYER_SAVES_REFUSED;
    }
    read = nk_memstick_layout_read(saves, &layout, NULL, 0u);
    if (read == NK_MEMSTICK_LAYOUT_ABSENT) return PLAYER_SAVES_OLD_FOLDER;
    if (read != NK_MEMSTICK_LAYOUT_OK) {
        if (code) *code = nk_memstick_layout_result_code(read);
        return PLAYER_SAVES_REFUSED;
    }
    place = layout.state == NK_MEMSTICK_STATE_READY ? PLAYER_SAVES_SHARED_STICK
                                                    : PLAYER_SAVES_MOVING;
    nk_memstick_layout_free(&layout);
    return place;
}

/* Why a Saves action cannot run in this place, ending in `tail` ("Nothing was restored."). */
static void player_saves_place_refusal(PlayerSavesPlace place, const char *code,
                                       const char *tail, char *error, size_t error_size) {
    const char *why = "the record of the shared Memory Stick (nakagawa-saves.json) could not be "
                      "read";
    if (place == PLAYER_SAVES_MOVING) {
        player_saves_error(error, error_size,
                           "SAVES_NOT_MOVED: the saves are being moved to the shared Memory Stick. "
                           "Try again when the move is done. %s", tail);
        return;
    }
    if (code && strcmp(code, nk_memstick_layout_result_code(NK_MEMSTICK_LAYOUT_NEWER)) == 0) {
        why = "a newer version of Nakagawa set up the shared Memory Stick, so use that version";
    } else if (code &&
               strcmp(code, nk_memstick_layout_result_code(NK_MEMSTICK_LAYOUT_DAMAGED)) == 0) {
        why = "the record of the shared Memory Stick (nakagawa-saves.json) is damaged";
    }
    player_saves_error(error, error_size, "%s: %s. %s",
                       code ? code : nk_memstick_layout_result_code(NK_MEMSTICK_LAYOUT_IO), why,
                       tail);
}

static bool player_homebrew_key_valid(const char *key);

/* What the ownership reader reads of one library game: its disc ID, title ID and disc image.
   A copy, so a launch's worker can read the stick's units off the UI thread (#3951). */
typedef struct PlayerStickLibraryGame {
    char disc_id[sizeof(((GameRecord *)0)->disc_id)];
    char title_id[sizeof(((GameRecord *)0)->title_id)];
    char iso_path[sizeof(((GameRecord *)0)->iso_path)];
} PlayerStickLibraryGame;

static struct PlayerStickLibraryGame *player_stick_library_copy(const PlayerApp *app,
                                                                size_t *count) {
    PlayerStickLibraryGame *games;
    *count = 0u;
    if (!app || app->game_count <= 0) return NULL;
    games = (PlayerStickLibraryGame *)calloc((size_t)app->game_count, sizeof(*games));
    if (!games) return NULL;
    for (int i = 0; i < app->game_count; ++i) {
        memcpy(games[i].disc_id, app->games[i].disc_id, sizeof(games[i].disc_id));
        memcpy(games[i].title_id, app->games[i].title_id, sizeof(games[i].title_id));
        memcpy(games[i].iso_path, app->games[i].iso_path, sizeof(games[i].iso_path));
    }
    *count = (size_t)app->game_count;
    return games;
}

/* One library game as the ownership reader takes it, with the storage its lists point at. */
typedef struct {
    const PlayerStickLibraryGame *record;
    const char *slots[2];
    const char *homebrew_folders[1];
    char homebrew[NK_PBP_HOMEBREW_FOLDER_NAME_MAX + 1u];
} PlayerStickOwner;

/* A READY stick opened for one title: its paths, the stick lock when taken, and the title's
   units and the unclaimed ones as the reader gave them. */
typedef struct PlayerStick {
    NkMemstickPaths paths;
    NkMemstickGameUnits units;
    NkFileLock lock;
    bool locked;
    /* The disc IDs of the other library games that also claim one of the title's units, one
       per line ("ABCD12345\n"), or NULL when there are none or one of them has no disc ID
       that can be written down (sharers_known false). */
    char *sharers;
    bool sharers_known;
} PlayerStick;

static void player_stick_close(PlayerStick *stick) {
    if (stick->locked) nk_platform_file_lock_release(&stick->lock);
    stick->locked = false;
    nk_memstick_game_units_free(&stick->units);
    free(stick->sharers);
    stick->sharers = NULL;
    stick->sharers_known = false;
}

/* The stick lock, tried once (no wait): false while a game or another Nakagawa holds it. A lock
   file that cannot even be opened is held too, as Bring In takes it. */
static bool player_stick_take_lock(const NkMemstickPaths *paths, NkFileLock *lock, bool *io) {
    *io = false;
    if (!nk_platform_path_missing(paths->lock)) {
        FILE *file = nk_platform_open_regular_file(paths->lock);
        if (!file) {
            /* On Windows a lock file a holder has open refuses this read-only open too, so only
               a folder in its place is an I/O failure here; anything else is a busy stick. */
            *io = nk_platform_dir_exists(paths->lock);
            return false;
        }
        (void)fclose(file);
    }
    if (nk_platform_file_lock_acquire(lock, paths->lock, 0u)) return true;
    *io = lock->failure != NK_FILE_LOCK_HELD;
    return false;
}

/* The refusal when the stick's lock was not taken: held by a game or another window, or a lock
   file that cannot be opened or locked (the code Launch gives, SAVES_LAYOUT_IO). */
static void player_stick_lock_refusal(bool io, const char *tail, char *error,
                                      size_t error_size) {
    if (io) {
        player_saves_error(error, error_size,
                           "SAVES_LAYOUT_IO: the lock file of the shared Memory Stick could not "
                           "be opened. %s", tail);
        return;
    }
    player_saves_error(error, error_size,
                       "STICK_IN_USE: the shared Memory Stick is in use by a game or by another "
                       "Nakagawa window. Stop the game and try again.%s%s", tail[0] ? " " : "",
                       tail);
}

/* Every library game once (two images of one disc ID, a retail disc and its fan translation,
   are one owner: they use the same saves), with its disc ID (rule b), its claims record
   (rule c), its old folders (rule a: the disc ID and a different title ID) and, for an imported
   homebrew program whose seed record claims the stick's copy, its PSP/GAME folder (rule d). */
static NkMemstickOwnershipResult player_stick_read_units(const PlayerStickLibraryGame *library,
                                                         size_t library_count, size_t game_index,
                                                         PlayerStick *stick, char *detail,
                                                         size_t detail_size) {
    size_t count = library_count > 0u ? library_count : 1u;
    size_t used = 0u;
    size_t queried = 0u;
    NkMemstickOwnerGame *games = (NkMemstickOwnerGame *)calloc(count, sizeof(*games));
    PlayerStickOwner *owners = (PlayerStickOwner *)calloc(count, sizeof(*owners));
    NkMemstickOwnershipResult result;
    if (!games || !owners) {
        free(games);
        free(owners);
        snprintf(detail, detail_size, "SAVES_OWNERSHIP_IO: out of memory");
        return NK_MEMSTICK_OWNERSHIP_IO;
    }
    for (size_t i = 0; i < library_count; ++i) {
        const PlayerStickLibraryGame *game = &library[i];
        size_t at = used;
        for (size_t j = 0; game->disc_id[0] && j < used; ++j) {
            if (nk_ascii_casecmp(owners[j].record->disc_id, game->disc_id) == 0) {
                at = j;
                break;
            }
        }
        if (at < used) {
            if (i == game_index) queried = at;
            continue;
        }
        PlayerStickOwner *owner = &owners[used];
        NkMemstickOwnerGame *entry = &games[used];
        size_t slots = 0u;
        owner->record = game;
        if (player_removal_disc_id_ok(game->disc_id)) {
            entry->disc_id = game->disc_id;
            owner->slots[slots++] = game->disc_id;
            if (nk_memstick_claims_disc_id_valid(game->disc_id)) entry->claims_id = game->disc_id;
        }
        if (game->title_id[0] && player_removal_disc_id_ok(game->title_id) &&
            nk_ascii_casecmp(game->title_id, game->disc_id) != 0) {
            owner->slots[slots++] = game->title_id;
        }
        entry->slots = owner->slots;
        entry->slot_count = slots;
        if (game->iso_path[0] && player_homebrew_key_valid(game->disc_id) &&
            nk_pbp_homebrew_find_view(game->iso_path, owner->homebrew, sizeof(owner->homebrew)) ==
                NK_PBP_HB_VIEW_FOUND &&
            nk_pbp_homebrew_stick_owner(game->iso_path, owner->homebrew, stick->paths.stick) ==
                NK_PBP_HB_STICK_SEEDED) {
            owner->homebrew_folders[0] = owner->homebrew;
            entry->homebrew_folders = owner->homebrew_folders;
            entry->homebrew_folder_count = 1u;
        }
        if (i == game_index) queried = used;
        ++used;
    }
    result = nk_memstick_read_game_units(stick->paths.saves, games, used, queried, &stick->units,
                                         detail, detail_size);
    /* Copy saves out (#4495): which other games share the title's units, by disc ID, read now
       under the stick lock so a later start of one of them (and only of them) can mark a copy
       of these saves out of date. */
    stick->sharers_known = result == NK_MEMSTICK_OWNERSHIP_OK &&
                           stick->units.sharing_count == used;
    for (size_t j = 0; stick->sharers_known && j < used; ++j) {
        if (j == queried || !stick->units.sharing[j]) continue;
        const char *disc = owners[j].record->disc_id;
        size_t have = stick->sharers ? strlen(stick->sharers) : 0u;
        size_t length = strlen(disc);
        char *grown = player_disc_id_text_ok(disc, length)
                          ? (char *)realloc(stick->sharers, have + length + 2u) : NULL;
        if (!grown) {
            stick->sharers_known = false;
            break;
        }
        memcpy(grown + have, disc, length);
        grown[have + length] = '\n';
        grown[have + length + 1u] = '\0';
        stick->sharers = grown;
    }
    if (!stick->sharers_known) {
        free(stick->sharers);
        stick->sharers = NULL;
    }
    free(games);
    free(owners);
    return result;
}

/* The READY stick for the title: its paths, the stick lock when `lock` (no wait), and the
   title's units, read under that lock. False with a sentence in error ending in `tail`, and the
   refusal's code in *code_out when given. log_app, when given, gets the reader's detail. */
static bool player_stick_open_library(PlayerApp *log_app, const PlayerStickLibraryGame *library,
                                      size_t library_count, size_t game_index, bool lock,
                                      PlayerStick *stick, const char *tail,
                                      const char **code_out, char *error, size_t error_size) {
    char saves[NK_MAX_PATH];
    char real[NK_MAX_PATH];
    char detail[512];
    NkMemstickOwnershipResult read;
    memset(stick, 0, sizeof(*stick));
    if (code_out) *code_out = NULL;
    if (!nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) ||
        !nk_platform_real_path(saves, real, sizeof(real)) ||
        !nk_memstick_layout_paths(real, &stick->paths)) {
        if (code_out) *code_out = nk_memstick_ownership_result_code(NK_MEMSTICK_OWNERSHIP_NOT_READY);
        player_saves_error(error, error_size,
                           "SAVES_STICK_NOT_READY: the shared Memory Stick could not be found. %s",
                           tail);
        return false;
    }
    if (lock) {
        bool io = false;
        if (!player_stick_take_lock(&stick->paths, &stick->lock, &io)) {
            if (code_out) {
                *code_out = io ? nk_memstick_layout_result_code(NK_MEMSTICK_LAYOUT_IO)
                               : nk_memstick_bring_in_result_code(
                                     NK_MEMSTICK_COLLISION_STICK_IN_USE);
            }
            player_stick_lock_refusal(io, tail, error, error_size);
            return false;
        }
        stick->locked = true;
    }
    detail[0] = '\0';
    read = player_stick_read_units(library, library_count, game_index, stick, detail,
                                   sizeof(detail));
    if (read != NK_MEMSTICK_OWNERSHIP_OK) {
        if (log_app) {
            player_dev_log_add(log_app, "saves", "the shared stick's units were not read: %s",
                               detail);
        }
        if (code_out) *code_out = nk_memstick_ownership_result_code(read);
        player_saves_error(error, error_size,
                           "%s: Nakagawa could not tell which saves on the shared Memory Stick are "
                           "this game's. %s", nk_memstick_ownership_result_code(read), tail);
        player_stick_close(stick);
        return false;
    }
    return true;
}

/* player_stick_open_library over the app's library as it is now. */
static bool player_stick_open(PlayerApp *log_app, const PlayerApp *app, int game_index, bool lock,
                              PlayerStick *stick, const char *tail, const char **code_out,
                              char *error, size_t error_size) {
    size_t count = 0u;
    PlayerStickLibraryGame *library = player_stick_library_copy(app, &count);
    bool opened;
    if (!library && app->game_count > 0) {
        memset(stick, 0, sizeof(*stick));
        if (code_out) *code_out = nk_memstick_ownership_result_code(NK_MEMSTICK_OWNERSHIP_IO);
        player_saves_error(error, error_size,
                           "SAVES_OWNERSHIP_IO: there was not enough memory to tell which saves "
                           "on the shared Memory Stick are this game's. %s", tail);
        return false;
    }
    opened = player_stick_open_library(log_app, library, count,
                                       game_index >= 0 ? (size_t)game_index : count, lock, stick,
                                       tail, code_out, error, error_size);
    free(library);
    return opened;
}

/* root, then `relative` ('/' between its parts) with the host's separators. */
static bool player_stick_join(const char *root, const char *relative, char *out, size_t out_size) {
    char sep = nk_platform_path_separator();
    size_t length = strlen(relative);
    int n = snprintf(out, out_size, "%s%c%s", root, sep, relative);
    if (n <= 0 || (size_t)n >= out_size) {
        if (out_size) out[0] = '\0';
        return false;
    }
    for (char *c = out + ((size_t)n - length); *c; ++c) {
        if (*c == '/') *c = sep;
    }
    return true;
}

static const NkMemstickOwnedUnit *player_stick_find(const NkMemstickOwnedUnit *units, size_t count,
                                                    const char *relative) {
    for (size_t i = 0; i < count; ++i) {
        if (nk_ascii_casecmp(units[i].path, relative) == 0) return &units[i];
    }
    return NULL;
}

static uint64_t player_stick_unit_bytes(const char *stick, const NkMemstickOwnedUnit *unit) {
    char host[NK_MAX_PATH * 2];
    uint64_t bytes = 0u;
    if (!player_stick_join(stick, unit->path, host, sizeof(host))) return 0u;
    if (unit->kind == NK_MEMSTICK_UNIT_FILE) {
        int64_t size = nk_platform_get_file_size(host);
        return size > 0 ? (uint64_t)size : 0u;
    }
    return nk_platform_tree_size(host, NULL, &bytes) ? bytes : 0u;
}

typedef struct {
    const char *name;
    char spelling[NK_MAX_PATH];
    bool is_dir;
    unsigned found;
} PlayerStickLookup;

static bool player_stick_lookup_entry(const char *name, bool is_dir, void *ctx) {
    PlayerStickLookup *lookup = (PlayerStickLookup *)ctx;
    if (nk_ascii_casecmp(name, lookup->name) != 0) return true;
    if (++lookup->found == 1u) {
        snprintf(lookup->spelling, sizeof(lookup->spelling), "%s", name);
        lookup->is_dir = is_dir;
    }
    return true;
}

/* `relative` under the stick as the stick spells each part that is there (ASCII case aside, as
   FAT compares names), the rest as given, in out. *exists and *is_dir say what its last part is.
   False when a part above the last is a file, a folder holds the name twice or an entry it cannot
   account for (a link), or a folder cannot be listed. */
static bool player_stick_resolve(const char *stick, const char *relative, char *out,
                                 size_t out_size, bool *exists, bool *is_dir) {
    char host[NK_MAX_PATH * 2];
    const char *at = relative;
    size_t used = 0u;
    bool present = true;
    char sep = nk_platform_path_separator();
    *exists = false;
    *is_dir = false;
    if (out_size == 0u) return false;
    out[0] = '\0';
    if (snprintf(host, sizeof(host), "%s", stick) >= (int)sizeof(host)) return false;
    while (*at) {
        char part[NK_MAX_PATH];
        PlayerStickLookup lookup;
        size_t length = strcspn(at, "/");
        bool last;
        bool found = false;
        const char *spelled = part;
        if (length == 0u || length >= sizeof(part)) return false;
        memcpy(part, at, length);
        part[length] = '\0';
        at += length;
        last = *at == '\0';
        if (!last) ++at;
        memset(&lookup, 0, sizeof(lookup));
        lookup.name = part;
        if (present) {
            size_t skipped = 0u;
            if (!nk_platform_list_dir_counted(host, player_stick_lookup_entry, &lookup, &skipped) ||
                skipped != 0u || lookup.found > 1u) {
                return false;
            }
            if (lookup.found == 1u) {
                found = true;
                spelled = lookup.spelling;
            }
        }
        int n = snprintf(out + used, out_size - used, "%s%s", used ? "/" : "", spelled);
        if (n <= 0 || (size_t)n >= out_size - used) return false;
        used += (size_t)n;
        size_t host_length = strlen(host);
        n = snprintf(host + host_length, sizeof(host) - host_length, "%c%s", sep, spelled);
        if (n <= 0 || (size_t)n >= sizeof(host) - host_length) return false;
        if (last) {
            *exists = found;
            *is_dir = found && lookup.is_dir;
        } else if (found && !lookup.is_dir) {
            return false;
        } else {
            present = found;
        }
    }
    return used > 0u;
}

/* Whether the save's name begins, ASCII case aside, with one of the game's names (its disc ID,
   then the game names its claims record lists). */
static bool player_saves_name_is_games(const char *name, const NkMemstickGameUnits *units) {
    size_t length = strlen(name);
    for (size_t i = 0; i < units->name_count; ++i) {
        size_t prefix = strlen(units->names[i]);
        bool same = prefix > 0u && prefix <= length;
        for (size_t c = 0; same && c < prefix; ++c) {
            same = nk_ascii_lower((unsigned char)name[c]) ==
                   nk_ascii_lower((unsigned char)units->names[i][c]);
        }
        if (same) return true;
    }
    return false;
}

static const char **player_saves_stick_paths(const PlayerStick *stick) {
    size_t count = stick->units.unit_count;
    if (count == 0u || count > SIZE_MAX / sizeof(const char *)) return NULL;
    const char **paths = malloc(count * sizeof(*paths));
    if (paths) {
        for (size_t i = 0; i < count; ++i) paths[i] = stick->units.units[i].path;
    }
    return paths;
}

/* A backup of the title's units on the stick (NOTHING when it has none). */
static PlayerSavesResult player_saves_zip_stick(PlayerApp *app, const GameRecord *game,
                                                const PlayerStick *stick, const char *stamp,
                                                PlayerSaveBackupKind kind, char *out_path,
                                                size_t out_size, char *error, size_t error_size) {
    size_t count = stick->units.unit_count;
    const char **paths;
    PlayerSavesResult result;
    if (out_path && out_size) out_path[0] = '\0';
    if (count == 0u) return PLAYER_SAVES_NOTHING;
    if (!(paths = player_saves_stick_paths(stick))) {
        player_saves_error(error, error_size, "There was not enough memory to back up the saves.");
        return PLAYER_SAVES_FAILED;
    }
    result = player_saves_zip_into(app, game, stick->paths.stick, paths, count, stamp, kind, 1u,
                                   out_path, out_size, error, error_size);
    free(paths);
    return result;
}

/* Back up on a READY stick: the title's units, read under the stick lock so a game that starts
   meanwhile cannot change them half way through the archive. */
static PlayerSavesResult player_saves_back_up_stick(PlayerApp *app, int game_index,
                                                    const char *stamp, PlayerSaveBackupKind kind,
                                                    char *out_path, size_t out_size, char *error,
                                                    size_t error_size) {
    PlayerStick stick;
    PlayerSavesResult result;
    if (!player_stick_open(app, app, game_index, true, &stick, "Nothing was backed up.", NULL,
                           error, error_size)) {
        return PLAYER_SAVES_FAILED;
    }
    result = player_saves_zip_stick(app, &app->games[game_index], &stick, stamp, kind, out_path,
                                    out_size, error, error_size);
    player_stick_close(&stick);
    return result;
}

/* The automatic backup before Play on a READY stick (#3951): the title's units, as Back up on
   the Saves page takes them, read and archived under the stick lock, which is given back before
   the launch takes it for the game. Other games' saves on the stick are never in it, so only a
   change to this title's own units makes a new snapshot. */
static void player_save_backup_before_launch_stick(PlayerLaunchWork *work) {
    char *error = work->save_backup_error;
    const size_t error_size = sizeof(work->save_backup_error);
    PlayerStick stick;
    const char **paths;
    size_t count;
    if (!work->save_backup_library) {
        player_saves_error(error, error_size,
                           "There was not enough memory to tell which saves on the shared Memory "
                           "Stick are this game's. Nothing was backed up.");
        return;
    }
    if (!player_stick_open_library(NULL, work->save_backup_library,
                                   work->save_backup_library_count,
                                   work->game_index >= 0 ? (size_t)work->game_index
                                                         : work->save_backup_library_count,
                                   true, &stick, "Nothing was backed up.", NULL, error,
                                   error_size)) {
        return;
    }
    count = stick.units.unit_count;
    if (count > 0u) {
        if (count > SIZE_MAX / sizeof(*paths) ||
            !(paths = (const char **)malloc(count * sizeof(*paths)))) {
            player_saves_error(error, error_size,
                               "There was not enough memory to back up the saves.");
        } else {
            for (size_t i = 0; i < count; ++i) paths[i] = stick.units.units[i].path;
            player_save_backup_snapshot(work, stick.paths.stick, paths, count);
            free(paths);
        }
    }
    player_stick_close(&stick);
}

static struct PlayerStick *player_saves_remove_stick_open(PlayerApp *app, int game_index,
                                                          const char *stamp, char *error,
                                                          size_t error_size) {
    char sub[PLAYER_ERROR_DETAILS_MAX];
    PlayerStick *stick = (PlayerStick *)calloc(1u, sizeof(*stick));
    if (!stick) {
        player_saves_error(error, error_size, "There was not enough memory to remove the game.");
        return NULL;
    }
    if (!player_stick_open(app, app, game_index, true, stick, "Nothing was removed.", NULL, error,
                           error_size)) {
        free(stick);
        return NULL;
    }
    if (player_saves_zip_stick(app, &app->games[game_index], stick, stamp,
                               PLAYER_SAVE_BACKUP_BEFORE_REMOVE, NULL, 0u, sub, sizeof(sub)) ==
        PLAYER_SAVES_FAILED) {
        player_saves_error(error, error_size, "Your saves could not be backed up first, so "
                           "nothing was removed. %s", sub);
        player_stick_close(stick);
        free(stick);
        return NULL;
    }
    return stick;
}

/* Only the title's own units go; its shared ones and the unclaimed ones stay. */
static bool player_saves_remove_stick_delete(PlayerApp *app, struct PlayerStick *stick,
                                             size_t *deleted, size_t *stayed_shared,
                                             size_t *stayed_unclaimed, char *error,
                                             size_t error_size) {
    *stayed_shared = 0u;
    *stayed_unclaimed = stick->units.unclaimed_count;
    for (size_t i = 0; i < stick->units.unit_count; ++i) {
        const NkMemstickOwnedUnit *unit = &stick->units.units[i];
        char host[NK_MAX_PATH * 2];
        if (unit->owner != NK_MEMSTICK_OWNER_OWN) {
            ++*stayed_shared;
            continue;
        }
        if (!player_stick_join(stick->paths.stick, unit->path, host, sizeof(host)) ||
            !nk_platform_remove_tree(host, NULL)) {
            player_saves_error(error, error_size, "%s on the shared Memory Stick could not be "
                               "deleted. Close any program using it and try again.", unit->path);
            return false;
        }
        ++*deleted;
    }
    player_dev_log_add(app, "saves", "removed the game's own units from the shared stick; %lu "
                       "shared and %lu unclaimed stayed", (unsigned long)*stayed_shared,
                       (unsigned long)*stayed_unclaimed);
    return true;
}

static void player_saves_remove_stick_close(struct PlayerStick *stick) {
    if (!stick) return;
    player_stick_close(stick);
    free(stick);
}

bool player_app_shared_save_folder(char *out, size_t out_size) {
    char saves[NK_MAX_PATH];
    NkMemstickPaths paths;
    if (!out || out_size == 0u) return false;
    out[0] = '\0';
    return nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) &&
           nk_memstick_layout_paths(saves, &paths) &&
           player_stick_join(paths.stick, "PSP/SAVEDATA", out, out_size);
}

bool player_app_open_save_folder_path(const PlayerApp *app, int game_index, char *out,
                                      size_t out_size, char *error, size_t error_size) {
    const char *code = NULL;
    PlayerSavesPlace place;
    if (out && out_size) out[0] = '\0';
    if (error && error_size) error[0] = '\0';
    if (!app || !out || out_size == 0u || game_index < 0 || game_index >= app->game_count) {
        player_saves_error(error, error_size, "The game is not in the library.");
        return false;
    }
    place = player_app_saves_place(&code);
    if (place == PLAYER_SAVES_REFUSED) {
        player_saves_place_refusal(place, code, "The save folder was not opened.", error,
                                   error_size);
        return false;
    }
    if (place == PLAYER_SAVES_SHARED_STICK) {
        char saves[NK_MAX_PATH];
        NkMemstickPaths paths;
        NkFileLock lock;
        bool made;
        if (!player_app_shared_save_folder(out, out_size) ||
            !nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) ||
            !nk_memstick_layout_paths(saves, &paths)) {
            player_saves_error(error, error_size, "The shared Memory Stick could not be found.");
            return false;
        }
        if (nk_platform_dir_exists(out)) return true;
        /* Making the folder is a write on the stick: it holds the lock. */
        bool io = false;
        if (!player_stick_take_lock(&paths, &lock, &io)) {
            player_stick_lock_refusal(io, "", error, error_size);
            out[0] = '\0';
            return false;
        }
        made = nk_platform_mkdir_p(out);
        nk_platform_file_lock_release(&lock);
        if (!made) {
            player_saves_error(error, error_size,
                               "The shared Memory Stick's PSP/SAVEDATA folder could not be made.");
            out[0] = '\0';
        }
        return made;
    }
    if (!player_app_save_folder(&app->games[game_index], out, out_size)) {
        player_saves_error(error, error_size, "The save folder could not be found.");
        return false;
    }
    /* While the move runs, making a folder there would change what it planned to copy. */
    if (place == PLAYER_SAVES_MOVING && !nk_platform_dir_exists(out)) {
        player_saves_place_refusal(place, code, "The save folder was not opened.", error,
                                   error_size);
        out[0] = '\0';
        return false;
    }
    if (!nk_platform_mkdir_p(out)) {
        player_saves_error(error, error_size, "The save folder could not be made.");
        out[0] = '\0';
        return false;
    }
    return true;
}

size_t player_app_list_save_units(const PlayerApp *app, int game_index, PlayerSaveUnit *out,
                                  size_t cap, PlayerSaveUnitSummary *summary) {
    PlayerSaveUnitSummary local;
    PlayerStick stick;
    const char *code = NULL;
    char error[256];
    size_t written = 0u;
    if (!summary) summary = &local;
    memset(summary, 0, sizeof(*summary));
    summary->place = player_app_saves_place(&code);
    if (summary->place == PLAYER_SAVES_REFUSED) {
        snprintf(summary->problem, sizeof(summary->problem), "%s", code ? code : "");
        return 0u;
    }
    if (summary->place != PLAYER_SAVES_SHARED_STICK || !app || game_index < 0 ||
        game_index >= app->game_count) {
        return 0u;
    }
    if (!player_stick_open(NULL, app, game_index, false, &stick, "", &code, error,
                           sizeof(error))) {
        snprintf(summary->problem, sizeof(summary->problem), "%s", code ? code : "");
        return 0u;
    }
    for (size_t i = 0; i < stick.units.unit_count; ++i) {
        const NkMemstickOwnedUnit *unit = &stick.units.units[i];
        uint64_t bytes = player_stick_unit_bytes(stick.paths.stick, unit);
        bool shared = unit->owner == NK_MEMSTICK_OWNER_SHARED;
        summary->bytes += bytes;
        if (shared) summary->shared_count++;
        else summary->own_bytes += bytes;
        if (out && written < cap) {
            snprintf(out[written].path, sizeof(out[written].path), "%s", unit->path);
            out[written].bytes = bytes;
            out[written].shared = shared;
            ++written;
        }
    }
    summary->unit_count = stick.units.unit_count;
    summary->unclaimed_count = stick.units.unclaimed_count;
    player_stick_close(&stick);
    return written;
}

static bool player_kept_slot_is(const char *slot, const char *name) {
    if (!name || !name[0]) return false;
    while (*slot && nk_ascii_lower((unsigned char)*slot) == nk_ascii_lower((unsigned char)*name)) {
        ++slot;
        ++name;
    }
    return *slot == '\0' && *name == '\0';
}

size_t player_app_list_kept_copies(const PlayerApp *app, int game_index,
                                   char (*out)[NK_MAX_PATH], size_t cap, size_t *total) {
    size_t written = 0u, found = 0u;
    char saves[NK_MAX_PATH];
    NkMemstickKeptCopy *kept = NULL;
    size_t count = 0u;
    if (total) *total = 0u;
    if (!app || game_index < 0 || game_index >= app->game_count ||
        player_app_saves_place(NULL) != PLAYER_SAVES_SHARED_STICK ||
        !nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) ||
        nk_memstick_first_move_kept(saves, &kept, &count) != NK_MEMSTICK_COLLISION_COPIED)
        return 0u;
    const GameRecord *game = &app->games[game_index];
    const char sep = nk_platform_path_separator();
    for (size_t i = 0; i < count; ++i) {
        /* This game's old folders, as the first move named them: its disc ID and title ID. */
        if (!player_kept_slot_is(kept[i].kept_slot, game->disc_id) &&
            !player_kept_slot_is(kept[i].kept_slot, game->title_id)) continue;
        char relative[NK_MAX_PATH], path[NK_MAX_PATH * 2];
        int n = snprintf(relative, sizeof(relative), "%s/%s/%s", NK_MEMSTICK_KEPT_COPIES_NAME,
                         kept[i].kept_slot, kept[i].path);
        if (n < 0 || (size_t)n >= sizeof(relative)) continue;
        snprintf(path, sizeof(path), "%s%c%s", saves, sep, relative);
        for (char *at = path + strlen(saves) + 1u; *at; ++at) {
            if (*at == '/') *at = sep;
        }
        /* Only a copy that is still there. */
        if (nk_platform_path_missing(path)) continue;
        ++found;
        if (out && written < cap) memcpy(out[written++], relative, (size_t)n + 1u);
    }
    free(kept);
    if (total) *total = found;
    return written;
}

/* The unit an archive entry belongs to, by the first move's rule: PSP/SAVEDATA/<name> and
   PSP/GAME/<folder> whole, any other file as itself. False for a folder entry above every unit
   ("PSP/", "PSP/SAVEDATA/", "PSP/COMMON/"), which is no unit. */
static bool player_restore_unit_of(const char *entry, bool is_folder, char *out, size_t out_size) {
    size_t length = strlen(entry);
    size_t first;
    size_t second;
    if (is_folder && length > 0u && entry[length - 1u] == '/') --length;
    if (length == 0u || length >= out_size) return false;
    memcpy(out, entry, length);
    out[length] = '\0';
    first = strcspn(out, "/");
    if (first == 3u && out[first] == '/' && nk_ascii_lower((unsigned char)out[0]) == 'p' &&
        nk_ascii_lower((unsigned char)out[1]) == 's' && nk_ascii_lower((unsigned char)out[2]) == 'p') {
        const char *rest = out + first + 1u;
        char folder[16];
        second = strcspn(rest, "/");
        if (second < sizeof(folder)) {
            memcpy(folder, rest, second);
            folder[second] = '\0';
            if (rest[second] == '/' && (nk_ascii_casecmp(folder, "savedata") == 0 ||
                                        nk_ascii_casecmp(folder, "game") == 0)) {
                const char *unit = rest + second + 1u;
                out[(size_t)(unit - out) + strcspn(unit, "/")] = '\0';
                return true;
            }
        }
    }
    return !is_folder;
}

/* Whether `relative` is a PSP/SAVEDATA/<name> or PSP/GAME/<folder> unit path. */
static bool player_restore_listed_unit_path(const char *relative) {
    char probe[NK_MAX_PATH];
    char unit[NK_MAX_PATH];
    int n = snprintf(probe, sizeof(probe), "%s/x", relative);
    return n > 0 && (size_t)n < sizeof(probe) && player_restore_unit_of(probe, false, unit, sizeof(unit)) &&
           strcmp(unit, relative) == 0;
}

typedef struct {
    char path[NK_MAX_PATH];        /* as the archive spells it */
    char stick_path[NK_MAX_PATH];  /* as the stick spells it */
    bool write;                    /* false: another game's or a shared unit, not written */
    bool replace;                  /* the stick has it: it moves to Kept copies first */
} PlayerRestoreUnit;

/* "A, B and 3 more" into a bounded note. */
static void player_saves_name_note(char *note, size_t note_size, size_t *named, const char *name) {
    size_t used = strlen(note);
    if (*named < 6u) {
        (void)snprintf(note + used, note_size - used, "%s%s", *named ? ", " : "", name);
    }
    ++*named;
}

static void player_saves_name_note_end(char *note, size_t note_size, size_t named) {
    size_t used = strlen(note);
    if (named > 6u) {
        (void)snprintf(note + used, note_size - used, " and %lu more", (unsigned long)(named - 6u));
    }
}

/* Copy saves out (#4495): a unit the title claims on the shared stick changed. A unit that was
   not on the stick before (new_unit) may be claimed by another game too, so it reaches the
   copies a start of the title would (the title's own, and each copy whose listed sharers
   include it). A unit that only the title claimed, or no game did, is in no other game's copy:
   it reaches the title's own copies only (#4495 round 7, Medium 3). */
static void player_saves_note_stick_change(PlayerApp *app, const char *disc_id, bool new_unit) {
    if (new_unit) player_app_note_game_started(app, disc_id);
    else player_app_note_save_change(app, disc_id);
}

/* Restore on a READY stick (player_state.h). Takes the verified reader and closes it. */
static PlayerSavesResult player_saves_restore_stick(PlayerApp *app, int game_index,
                                                    NkZipReader *reader, const char *name,
                                                    const char *stamp, char *kept,
                                                    size_t kept_size, char *error,
                                                    size_t error_size) {
    const GameRecord *game = &app->games[game_index];
    const char sep = nk_platform_path_separator();
    PlayerStick stick;
    PlayerRestoreUnit *units = NULL;
    size_t count = 0u;
    size_t capacity = 0u;
    size_t to_write = 0u;
    size_t written = 0u;
    size_t skipped = 0u;
    bool noted_replaced = false;
    bool noted_new = false;
    char skipped_note[400] = "";
    char base[NK_MAX_PATH + 96];
    char staging[NK_MAX_PATH + 128];
    char kept_dir[NK_MAX_PATH + 128];
    char sub[PLAYER_ERROR_DETAILS_MAX];
    char reason[160] = "";
    bool moved_any = false;
    bool sync_failed = false;
    PlayerSavesResult result = PLAYER_SAVES_FAILED;
    NkZipError zerr;
    NkZipStatus status;
    if (!player_stick_open(app, app, game_index, true, &stick, "Nothing was restored.", NULL,
                           error, error_size)) {
        nk_zip_reader_close(reader);
        return PLAYER_SAVES_FAILED;
    }
    /* The archive's units, by the same rule as the stick's. An old whole-folder backup is named
       relative to its Memory Stick too, so it restores the same way. */
    for (size_t i = 0; i < nk_zip_reader_count(reader); ++i) {
        NkZipEntryInfo info;
        char unit[NK_MAX_PATH];
        size_t at;
        if (!nk_zip_reader_entry(reader, i, &info)) {
            player_saves_error(error, error_size, "The backup %s could not be read. Nothing was "
                               "restored.", name);
            goto done;
        }
        if (!player_restore_unit_of(info.name, info.is_folder, unit, sizeof(unit))) continue;
        for (at = 0u; at < count && nk_ascii_casecmp(units[at].path, unit) != 0; ++at) {
        }
        if (at < count) {
            if (strcmp(units[at].path, unit) != 0) {
                player_saves_error(error, error_size, "The backup %s spells %s two ways. Nothing "
                                   "was restored.", name, unit);
                goto done;
            }
            continue;
        }
        if (count == capacity) {
            size_t grown_capacity = capacity ? capacity * 2u : 16u;
            PlayerRestoreUnit *grown = grown_capacity > NK_ZIP_MAX_ENTRIES
                ? NULL : (PlayerRestoreUnit *)realloc(units, grown_capacity * sizeof(*units));
            if (!grown) {
                player_saves_error(error, error_size, "There was not enough memory to restore the "
                                   "backup. Nothing was restored.");
                goto done;
            }
            units = grown;
            capacity = grown_capacity;
        }
        memset(&units[count], 0, sizeof(units[count]));
        memcpy(units[count].path, unit, strlen(unit) + 1u);
        ++count;
    }
    /* What each unit meets on the stick: nothing (written), the title's own or an unclaimed unit
       (replaced, the old one to Kept copies), or another game's or a shared one (not written). */
    for (size_t i = 0; i < count; ++i) {
        PlayerRestoreUnit *unit = &units[i];
        const NkMemstickOwnedUnit *mine;
        bool exists;
        bool is_dir;
        if (!player_stick_resolve(stick.paths.stick, unit->path, unit->stick_path,
                                  sizeof(unit->stick_path), &exists, &is_dir)) {
            player_saves_error(error, error_size, "The backup's %s does not fit the shared Memory "
                               "Stick: a file is where its folder would go, or a folder there "
                               "could not be read. Nothing was restored.", unit->path);
            goto done;
        }
        if (!exists) {
            unit->write = true;
            ++to_write;
            continue;
        }
        mine = player_stick_find(stick.units.units, stick.units.unit_count, unit->stick_path);
        if ((mine && mine->owner == NK_MEMSTICK_OWNER_OWN) ||
            (!mine && player_stick_find(stick.units.unclaimed, stick.units.unclaimed_count,
                                        unit->stick_path))) {
            unit->write = unit->replace = true;
            ++to_write;
            continue;
        }
        if (!mine && is_dir && !player_restore_listed_unit_path(unit->stick_path)) {
            /* A folder the stick holds other units in, where the backup has a file. */
            player_saves_error(error, error_size, "The backup's %s does not fit the shared Memory "
                               "Stick: a folder is there. Nothing was restored.", unit->path);
            goto done;
        }
        player_saves_name_note(skipped_note, sizeof(skipped_note), &skipped, unit->path);
    }
    player_saves_name_note_end(skipped_note, sizeof(skipped_note), skipped);
    if (to_write == 0u) {
        if (skipped > 0u) {
            player_saves_error(error, error_size, "Nothing was restored: every save in the backup "
                               "is another game's or shared with one (%s).", skipped_note);
        } else {
            player_saves_error(error, error_size, "The backup %s holds no saves, so nothing was "
                               "restored.", name);
        }
        goto done;
    }
    if (player_saves_zip_stick(app, game, &stick, stamp, PLAYER_SAVE_BACKUP_BEFORE_RESTORE, NULL,
                               0u, sub, sizeof(sub)) == PLAYER_SAVES_FAILED) {
        player_saves_error(error, error_size,
                           "Your saves could not be backed up first, so nothing was restored. %s",
                           sub);
        goto done;
    }
    /* The archive unpacks outside the stick, where no game lists it, on the same disk, so each
       unit goes in by a rename. */
    snprintf(base, sizeof(base), "%s%c.%s-restore-%s", stick.paths.saves, sep, game->disc_id,
             stamp);
    if (!player_saves_free_path(staging, sizeof(staging), base, "", 1u, 99u) ||
        !nk_platform_mkdir_p(staging)) {
        player_saves_error(error, error_size, "A folder for the restore could not be made in the "
                           "saves folder. Nothing was restored.");
        goto done;
    }
    status = nk_zip_reader_extract(reader, staging, &zerr);
    nk_zip_reader_close(reader);
    reader = NULL;
    if (status != NK_ZIP_OK) {
        (void)nk_platform_remove_tree(staging, NULL);
        snprintf(sub, sizeof(sub), "Nothing was restored: the backup %s could not be unpacked.",
                 name);
        player_saves_zip_error(error, error_size, sub, &zerr);
        goto done;
    }
    snprintf(base, sizeof(base), "%s%c%s-restore-%s", stick.paths.kept_copies, sep, game->disc_id,
             stamp);
    if (!player_saves_free_path(kept_dir, sizeof(kept_dir), base, "", 1u, 99u)) {
        (void)nk_platform_remove_tree(staging, NULL);
        player_saves_error(error, error_size, "No free name for the kept copies of this restore. "
                           "Nothing was restored.");
        goto done;
    }
    for (size_t i = 0; i < count; ++i) {
        PlayerRestoreUnit *unit = &units[i];
        char from[NK_MAX_PATH * 2];
        char to[NK_MAX_PATH * 2];
        char aside[NK_MAX_PATH * 2];
        char parent[NK_MAX_PATH * 2];
        if (!unit->write) continue;
        aside[0] = '\0';
        if (!player_stick_join(staging, unit->path, from, sizeof(from)) ||
            !player_stick_join(stick.paths.stick, unit->stick_path, to, sizeof(to)) ||
            nk_platform_path_missing(from) ||
            !player_path_parent_folder(to, parent, sizeof(parent)) ||
            !nk_platform_mkdir_p(parent) ||
            (unit->replace &&
             (!player_stick_join(kept_dir, unit->stick_path, aside, sizeof(aside)) ||
              !player_path_parent_folder(aside, parent, sizeof(parent)) ||
              !nk_platform_mkdir_p(parent)))) {
            player_saves_error(error, error_size, "A folder for %s could not be made, so the "
                               "restore stopped. %lu of its %lu saves were restored before it; "
                               "your saves from before are the newest backup.", unit->path,
                               (unsigned long)written, (unsigned long)to_write);
            break;
        }
        if (unit->replace) {
            if (player_saves_rename(to, aside) != 0) {
                (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason,
                                                    sizeof(reason));
                player_saves_error(error, error_size,
                                   "The save %s could not be moved to Kept copies%s%s, so the "
                                   "restore stopped; it is as it was. %lu of the backup's %lu "
                                   "saves were restored before it; your saves from before are "
                                   "the newest backup.", unit->stick_path, reason[0] ? ": " : "",
                                   reason, (unsigned long)written, (unsigned long)to_write);
                break;
            }
            moved_any = true;
            if (!player_path_parent_folder(aside, parent, sizeof(parent)) ||
                !player_saves_sync_dir(parent)) {
                sync_failed = true;
            }
        }
        /* A crash here, between the two renames, leaves the unit this one replaces whole in
           Kept copies, and in the BEFORE_RESTORE backup just taken, and the backup's copy in the
           staging folder under <saves>: none is lost, and the stick only lacks the unit until one
           of them is put back. */
        if (player_saves_rename(from, to) != 0) {
            bool back;
            (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason,
                                                sizeof(reason));
            back = !unit->replace || player_saves_rename(aside, to) == 0;
            if (back) {
                player_saves_error(error, error_size,
                                   "The save %s could not be put in place%s%s, so the restore "
                                   "stopped; it is as it was. %lu of the backup's %lu saves were "
                                   "restored before it; your saves from before are the newest "
                                   "backup.", unit->stick_path, reason[0] ? ": " : "", reason,
                                   (unsigned long)written, (unsigned long)to_write);
            } else {
                /* That unit is gone from the stick: the active saves changed (#4495). It was
                   the title's own or no game's (only those are replaced). */
                player_saves_note_stick_change(app, game->disc_id, false);
                player_saves_error(error, error_size,
                                   "The save %s could not be put in place%s%s, and the save it "
                                   "replaces could not be moved back: it is in %s, and in the "
                                   "newest backup. %lu of the backup's %lu saves were restored "
                                   "before it.", unit->stick_path, reason[0] ? ": " : "", reason,
                                   aside, (unsigned long)written, (unsigned long)to_write);
            }
            player_dev_log_add(app, "saves", "restore onto the shared stick stopped at %s (%s)",
                               unit->stick_path, back ? "put back" : "left in Kept copies");
            break;
        }
        ++written;
        /* Each unit in place changed the active saves, whatever the units after it do: a
           copy made before is out of date even when this restore stops part way (#4495). */
        if (unit->replace ? !noted_replaced : !noted_new) {
            /* A replaced unit was the title's own or no game's; a new one may be shared. */
            player_saves_note_stick_change(app, game->disc_id, !unit->replace);
            if (unit->replace) noted_replaced = true;
            else noted_new = noted_replaced = true;
        }
        if (!player_path_parent_folder(to, parent, sizeof(parent)) ||
            !player_saves_sync_dir(parent)) {
            sync_failed = true;
        }
    }
    (void)nk_platform_remove_tree(staging, NULL);
    if (kept && kept_size && moved_any) snprintf(kept, kept_size, "%s", kept_dir);
    if (written < to_write) goto done;
    if (error && error_size) error[0] = '\0';
    if (skipped > 0u) {
        player_saves_error(error, error_size, "Not restored, because another game uses them or "
                           "they are shared: %s.", skipped_note);
    }
    if (sync_failed && error && error_size) {
        size_t used = strlen(error);
        player_saves_error(error + used, error_size - used,
                           "%sThe change could not be confirmed on the disk, so keep the saves "
                           "in Kept copies.", used ? " " : "");
    }
    player_dev_log_add(app, "saves", "restored %s onto the shared stick: %lu written, %lu not "
                       "written%s%s", name, (unsigned long)written, (unsigned long)skipped,
                       moved_any ? "; the replaced ones are in " : "", moved_any ? kept_dir : "");
    result = PLAYER_SAVES_DONE;
done:
    if (reader) nk_zip_reader_close(reader);
    free(units);
    player_stick_close(&stick);
    return result;
}

/* Copy saves out (#4495): a save put on the stick by Add changed the title's saves, and the
   saves of each other library game whose disc ID begins its name (that is that game's save by
   the stick's rule b, whichever game's Saves page added it). */
static void player_saves_note_added(PlayerApp *app, int game_index, const char *name) {
    player_saves_note_stick_change(app, app->games[game_index].disc_id, true);
    for (int i = 0; i < app->game_count; ++i) {
        const char *disc = app->games[i].disc_id;
        size_t length = strlen(disc);
        if (i == game_index || length == 0u || strlen(name) < length) continue;
        bool prefix = true;
        for (size_t j = 0; prefix && j < length; ++j) {
            prefix = tolower((unsigned char)name[j]) == tolower((unsigned char)disc[j]);
        }
        if (prefix) player_app_note_save_change(app, disc);
    }
}

/* Add a save on a READY stick (player_state.h). picked is the folder, name its last part. */
static PlayerSavesResult player_saves_add_stick(PlayerApp *app, int game_index, const char *picked,
                                                const char *name, bool replace, bool other_name,
                                                const char *stamp, char *error,
                                                size_t error_size) {
    const GameRecord *game = &app->games[game_index];
    const char sep = nk_platform_path_separator();
    PlayerStick stick;
    PlayerSavesCopy copy;
    PlayerSavesResult result = PLAYER_SAVES_FAILED;
    char relative[NK_MAX_PATH];
    char stick_relative[NK_MAX_PATH];
    char target[NK_MAX_PATH * 2];
    char savedata[NK_MAX_PATH * 2];
    char base[NK_MAX_PATH + 160];
    char temp[NK_MAX_PATH + 192];
    char kept_dir[NK_MAX_PATH + 192];
    char aside[NK_MAX_PATH * 2 + 192];
    char parent[NK_MAX_PATH * 2 + 192];
    char sub[PLAYER_ERROR_DETAILS_MAX];
    char reason[160] = "";
    bool exists;
    bool is_dir;
    if (!player_stick_open(app, app, game_index, true, &stick, "No save was added.", NULL, error,
                           error_size)) {
        return PLAYER_SAVES_FAILED;
    }
    if (player_path_within(picked, stick.paths.stick)) {
        player_saves_error(error, error_size, "\"%s\" is already on the shared Memory Stick.",
                           name);
        goto done;
    }
    snprintf(relative, sizeof(relative), "PSP/SAVEDATA/%s", name);
    if (!player_stick_resolve(stick.paths.stick, relative, stick_relative, sizeof(stick_relative),
                              &exists, &is_dir)) {
        player_saves_error(error, error_size, "The shared Memory Stick's PSP/SAVEDATA folder could "
                           "not be read. No save was added.");
        goto done;
    }
    if (exists) {
        const NkMemstickOwnedUnit *mine =
            player_stick_find(stick.units.units, stick.units.unit_count, stick_relative);
        if (mine && mine->owner == NK_MEMSTICK_OWNER_SHARED) {
            player_saves_error(error, error_size, "The save \"%s\" on the shared Memory Stick is "
                               "shared with another game, so it was not replaced.", name);
            goto done;
        }
        if (!mine && !player_stick_find(stick.units.unclaimed, stick.units.unclaimed_count,
                                        stick_relative)) {
            player_saves_error(error, error_size, "The save \"%s\" on the shared Memory Stick is "
                               "another game's, so it was not replaced.", name);
            goto done;
        }
    }
    if (!other_name && !player_saves_name_is_games(name, &stick.units)) {
        result = PLAYER_SAVES_ASK_NAME;
        goto done;
    }
    if (exists && !replace) {
        result = PLAYER_SAVES_EXISTS;
        goto done;
    }
    if (!player_stick_join(stick.paths.stick, stick_relative, target, sizeof(target)) ||
        !player_path_parent_folder(target, savedata, sizeof(savedata)) ||
        !nk_platform_mkdir_p(savedata)) {
        player_saves_error(error, error_size, "The shared Memory Stick's PSP/SAVEDATA folder could "
                           "not be made. No save was added.");
        goto done;
    }
    if (exists &&
        player_saves_zip_stick(app, game, &stick, stamp, PLAYER_SAVE_BACKUP_BEFORE_ADD, NULL, 0u,
                               sub, sizeof(sub)) == PLAYER_SAVES_FAILED) {
        player_saves_error(error, error_size, "Your saves could not be backed up first, so \"%s\" "
                           "was not replaced. %s", name, sub);
        goto done;
    }
    /* The copy is made outside the stick, where no game lists it, and goes in by a rename. */
    snprintf(base, sizeof(base), "%s%c.%s-add-%s", stick.paths.saves, sep, name, stamp);
    if (!player_saves_free_path(temp, sizeof(temp), base, "", 1u, 99u) || !nk_platform_mkdir_p(temp)) {
        player_saves_error(error, error_size, "A folder for the copy could not be made in the "
                           "saves folder. No save was added.");
        goto done;
    }
    memset(&copy, 0, sizeof(copy));
    if (!player_saves_copy_tree(picked, temp, 1u, &copy)) {
        (void)nk_platform_remove_tree(temp, NULL);
        player_saves_error(error, error_size, "\"%s\" could not be copied: %s No save was added.",
                           name, copy.problem);
        goto done;
    }
    aside[0] = '\0';
    if (exists) {
        snprintf(base, sizeof(base), "%s%c%s-add-%s", stick.paths.kept_copies, sep, game->disc_id,
                 stamp);
        if (!player_saves_free_path(kept_dir, sizeof(kept_dir), base, "", 1u, 99u) ||
            !player_stick_join(kept_dir, stick_relative, aside, sizeof(aside)) ||
            !player_path_parent_folder(aside, parent, sizeof(parent)) ||
            !nk_platform_mkdir_p(parent) || player_saves_rename(target, aside) != 0) {
            (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason,
                                                sizeof(reason));
            (void)nk_platform_remove_tree(temp, NULL);
            player_saves_error(error, error_size,
                               "The save \"%s\" already there could not be moved to Kept "
                               "copies%s%s. Nothing was changed.", name, reason[0] ? ": " : "",
                               reason);
            goto done;
        }
    }
    /* A crash between the two renames leaves the save this one replaces whole in Kept copies and
       in the BEFORE_ADD backup, and the copy in its folder under <saves>: none is lost. */
    if (player_saves_rename(temp, target) != 0) {
        bool back;
        (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason, sizeof(reason));
        back = !exists || player_saves_rename(aside, target) == 0;
        (void)nk_platform_remove_tree(temp, NULL);
        /* A save that could not go back left the active saves changed (#4495). */
        if (!back) player_saves_note_added(app, game_index, name);
        player_saves_error(error, error_size,
                           back ? "\"%s\" could not be put in place%s%s. Nothing was changed."
                                : "\"%s\" could not be put in place%s%s, and the save there "
                                  "could not be moved back: it is in %s.",
                           name, reason[0] ? ": " : "", reason, aside);
        goto done;
    }
    player_saves_note_added(app, game_index, name);
    if (!player_saves_sync_dir(savedata) ||
        (exists && (!player_path_parent_folder(aside, parent, sizeof(parent)) ||
                    !player_saves_sync_dir(parent)))) {
        player_saves_error(error, error_size, "\"%s\" is in place, but the change could not be "
                           "confirmed on the disk.%s%s", name,
                           exists ? " The save it replaced is in " : "", exists ? aside : "");
    }
    player_dev_log_add(app, "saves", "added save %s to the shared stick from %s (%lu entries, "
                       "%llu bytes)%s%s", name, picked, (unsigned long)copy.entries,
                       (unsigned long long)copy.bytes, exists ? "; the one it replaced is in " : "",
                       exists ? aside : "");
    result = PLAYER_SAVES_DONE;
done:
    player_stick_close(&stick);
    return result;
}

static PlayerSavesResult player_saves_add_held(PlayerApp *app, int game_index,
                                               const char *picked_folder, bool replace,
                                               bool other_name, const char *stamp, char *added,
                                               size_t added_size, char *error,
                                               size_t error_size) {
    char picked[NK_MAX_PATH];
    char folder[NK_MAX_PATH];
    char savedata[NK_MAX_PATH + 32];
    char target[NK_MAX_PATH + 128];
    char param[NK_MAX_PATH + 32];
    char base[NK_MAX_PATH + 160];
    char temp[NK_MAX_PATH + 192];
    char old[NK_MAX_PATH + 192];
    char sub[PLAYER_ERROR_DETAILS_MAX];
    char reason[160] = "";
    const char *blocker = player_app_saves_blocker(app, game_index);
    const GameRecord *game;
    const char *name;
    char sep = nk_platform_path_separator();
    size_t length;
    bool exists;
    PlayerSavesCopy copy;
    if (error && error_size) error[0] = '\0';
    if (added && added_size) added[0] = '\0';
    if (blocker) {
        player_saves_error(error, error_size, "%s No save was added.", blocker);
        return PLAYER_SAVES_FAILED;
    }
    if (!player_saves_stamp_ok(stamp)) {
        player_saves_error(error, error_size, "The save could not be added.");
        return PLAYER_SAVES_FAILED;
    }
    game = &app->games[game_index];
    if (!picked_folder || !picked_folder[0] || strlen(picked_folder) >= sizeof(picked) ||
        !nk_platform_dir_exists(picked_folder)) {
        player_saves_error(error, error_size, "The folder you picked could not be read. No "
                           "save was added.");
        return PLAYER_SAVES_FAILED;
    }
    snprintf(picked, sizeof(picked), "%s", picked_folder);
    length = strlen(picked);
    while (length > 1 && (picked[length - 1] == '/' || picked[length - 1] == '\\')) {
        picked[--length] = '\0';
    }
    name = picked + length;
    while (name > picked && name[-1] != '/' && name[-1] != '\\') --name;
    if (added && added_size) snprintf(added, added_size, "%s", name);
    if (!player_saves_folder_name_ok(name)) {
        player_saves_error(error, error_size,
                           "Pick one save's own folder inside a SAVEDATA folder. Its name is a "
                           "game ID and a save name, such as ULUS10000SAVE00; \"%s\" is not.",
                           name);
        return PLAYER_SAVES_FAILED;
    }
    snprintf(param, sizeof(param), "%s%cPARAM.SFO", picked, sep);
    if (!nk_platform_file_exists(param)) {
        player_saves_error(error, error_size,
                           "\"%s\" has no PARAM.SFO, so it is not a PSP save. Pick a save's own "
                           "folder inside SAVEDATA.", name);
        return PLAYER_SAVES_FAILED;
    }
    {
        const char *code = NULL;
        PlayerSavesPlace place = player_app_saves_place(&code);
        if (place == PLAYER_SAVES_SHARED_STICK) {
            return player_saves_add_stick(app, game_index, picked, name, replace, other_name,
                                          stamp, error, error_size);
        }
        if (place != PLAYER_SAVES_OLD_FOLDER) {
            player_saves_place_refusal(place, code, "No save was added.", error, error_size);
            return PLAYER_SAVES_FAILED;
        }
    }
    if (!player_app_save_folder(game, folder, sizeof(folder))) {
        player_saves_error(error, error_size, "The save folder could not be found. No save was "
                           "added.");
        return PLAYER_SAVES_FAILED;
    }
    if (player_path_within(picked, folder)) {
        player_saves_error(error, error_size, "\"%s\" is already in this game's save folder.",
                           name);
        return PLAYER_SAVES_FAILED;
    }
    snprintf(savedata, sizeof(savedata), "%s%cPSP%cSAVEDATA", folder, sep, sep);
    snprintf(target, sizeof(target), "%s%c%s", savedata, sep, name);
    exists = !nk_platform_path_missing(target);
    if (exists && !replace) return PLAYER_SAVES_EXISTS;
    if (!nk_platform_mkdir_p(savedata)) {
        player_saves_error(error, error_size, "%s could not be made. No save was added.",
                           savedata);
        return PLAYER_SAVES_FAILED;
    }
    if (exists &&
        player_saves_zip(app, game, folder, stamp, PLAYER_SAVE_BACKUP_BEFORE_ADD, 1u, NULL, 0, sub,
                         sizeof(sub)) == PLAYER_SAVES_FAILED) {
        player_saves_error(error, error_size,
                           "Your saves could not be backed up first, so \"%s\" was not "
                           "replaced. %s", name, sub);
        return PLAYER_SAVES_FAILED;
    }
    snprintf(base, sizeof(base), "%s%c.%s-add-%s", savedata, sep, name, stamp);
    if (!player_saves_free_path(temp, sizeof(temp), base, "", 1u, 99u) || !nk_platform_mkdir_p(temp)) {
        player_saves_error(error, error_size, "A folder for the copy could not be made in %s. "
                           "No save was added.", savedata);
        return PLAYER_SAVES_FAILED;
    }
    memset(&copy, 0, sizeof(copy));
    if (!player_saves_copy_tree(picked, temp, 1u, &copy)) {
        (void)nk_platform_remove_tree(temp, NULL);
        player_saves_error(error, error_size, "\"%s\" could not be copied: %s No save was added.",
                           name, copy.problem);
        return PLAYER_SAVES_FAILED;
    }
    old[0] = '\0';
    if (exists) {
        snprintf(base, sizeof(base), "%s%c.%s-replaced-%s", savedata, sep, name, stamp);
        if (!player_saves_free_path(old, sizeof(old), base, "", 1u, 99u) ||
            player_saves_rename(target, old) != 0) {
            (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason,
                                                sizeof(reason));
            (void)nk_platform_remove_tree(temp, NULL);
            player_saves_error(error, error_size,
                               "The save \"%s\" already there could not be moved aside%s%s. "
                               "Nothing was changed.", name, reason[0] ? ": " : "", reason);
            return PLAYER_SAVES_FAILED;
        }
    }
    if (player_saves_rename(temp, target) != 0) {
        bool back;
        (void)nk_platform_describe_os_error(nk_platform_last_os_error(), reason, sizeof(reason));
        back = !exists || player_saves_rename(old, target) == 0;
        (void)nk_platform_remove_tree(temp, NULL);
        /* A save that could not go back left the active saves changed (#4495). */
        if (!back) player_app_note_save_change(app, game->disc_id);
        player_saves_error(error, error_size,
                           back ? "\"%s\" could not be put in place%s%s. Nothing was changed."
                                : "\"%s\" could not be put in place%s%s, and the save there "
                                  "could not be moved back: it is in %s.",
                           name, reason[0] ? ": " : "", reason, old);
        return PLAYER_SAVES_FAILED;
    }
    player_app_note_save_change(app, game->disc_id);
    /* The swap on the disk before the copy it replaced goes. */
    if (exists && !player_saves_sync_dir(savedata)) {
        player_saves_error(error, error_size,
                           "\"%s\" is in place, but the change could not be confirmed on the "
                           "disk, so the copy it replaced was kept: it is in %s.", name, old);
    } else if (exists && !nk_platform_remove_tree(old, NULL)) {
        /* The save is in place; the copy it replaced is also in the backup taken first. */
        player_saves_error(error, error_size,
                           "The old copy of \"%s\" could not be deleted: it is in %s.", name, old);
    }
    player_dev_log_add(app, "saves", "added save %s from %s (%lu entries, %llu bytes)%s", name,
                       picked, (unsigned long)copy.entries, (unsigned long long)copy.bytes,
                       exists ? ", replacing the one there" : "");
    return PLAYER_SAVES_DONE;
}

/* The first move to the shared stick runs under the stick lock (#2744). A write to the old
   per-game folder holds the same lock from choosing the place to the end of the write, so a
   first move in another window cannot retire the folder under it. True with *held when the
   lock is held for an old-folder write; true without it when the place is no longer the old
   folder (the action then uses the stick or refuses by its place); false with the refusal in
   error. */
static bool player_saves_hold_old_folder(NkFileLock *lock, bool *held, const char *tail,
                                         char *error, size_t error_size) {
    char saves[NK_MAX_PATH];
    char real[NK_MAX_PATH];
    NkMemstickPaths paths;
    bool io = false;
    *held = false;
    if (player_app_saves_place(NULL) != PLAYER_SAVES_OLD_FOLDER) return true;
    if (!nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) ||
        !nk_platform_mkdir_p(saves) || !nk_platform_real_path(saves, real, sizeof(real)) ||
        !nk_memstick_layout_paths(real, &paths)) {
        player_saves_error(error, error_size, "The save folder could not be found. %s", tail);
        return false;
    }
    if (!player_stick_take_lock(&paths, lock, &io)) {
        player_stick_lock_refusal(io, tail, error, error_size);
        return false;
    }
    *held = true;
    if (player_app_saves_place(NULL) != PLAYER_SAVES_OLD_FOLDER) {
        nk_platform_file_lock_release(lock);
        *held = false;
    }
    return true;
}

PlayerSavesResult player_app_restore_saves(PlayerApp *app, int game_index,
                                           const char *backup_path, const char *stamp,
                                           char *kept, size_t kept_size, char *error,
                                           size_t error_size) {
    NkFileLock lock;
    bool held = false;
    if (error && error_size) error[0] = '\0';
    if (kept && kept_size) kept[0] = '\0';
    if (!player_saves_hold_old_folder(&lock, &held, "Nothing was restored.", error, error_size))
        return PLAYER_SAVES_FAILED;
    PlayerSavesResult result = player_saves_restore_held(app, game_index, backup_path, stamp,
                                                         kept, kept_size, error, error_size);
    if (held) nk_platform_file_lock_release(&lock);
    /* Copy saves out (#4495): each step that changed the active saves noted it as it took
       effect, including a restore that stopped part way (player_saves_restore_*). */
    return result;
}

PlayerSavesResult player_app_add_save(PlayerApp *app, int game_index, const char *picked_folder,
                                      bool replace, bool other_name, const char *stamp,
                                      char *added, size_t added_size, char *error,
                                      size_t error_size) {
    NkFileLock lock;
    bool held = false;
    if (error && error_size) error[0] = '\0';
    if (added && added_size) added[0] = '\0';
    if (!player_saves_hold_old_folder(&lock, &held, "No save was added.", error, error_size))
        return PLAYER_SAVES_FAILED;
    PlayerSavesResult result = player_saves_add_held(app, game_index, picked_folder, replace,
                                                     other_name, stamp, added, added_size, error,
                                                     error_size);
    if (held) nk_platform_file_lock_release(&lock);
    /* Copy saves out (#4495): noted where the save went in (player_saves_add_*). */
    return result;
}

/* ---- Copy saves out (#4495; player_state.h, player_app_save_export_prepare) ---- */

/* "<snapshot><suffix>", a private file beside a snapshot in the app's save-export root. */
static bool player_save_export_side(const char *snapshot, const char *suffix, char *out,
                                    size_t size) {
    int n = snapshot && snapshot[0] ? snprintf(out, size, "%s%s", snapshot, suffix) : -1;
    return n > 0 && (size_t)n < size;
}

#if defined(NK_SAVES_TEST_SEAMS)
static bool s_save_export_touch_fails;
static bool s_save_export_listing_fails;

void player_saves_test_fail_export_marks(bool fail) {
    s_save_export_touch_fails = fail;
}

void player_saves_test_fail_export_listing(bool fail) {
    s_save_export_listing_fails = fail;
}
#endif

/* An empty private file made now; false when it is not there afterwards. */
static bool player_save_export_touch(const char *path) {
#if defined(NK_SAVES_TEST_SEAMS)
    if (s_save_export_touch_fails) return false;  /* a full disk: no new file */
#endif
    FILE *file = nk_platform_fopen_private(path, "wbx");
    if (file && fclose(file) == 0) return true;
    return nk_platform_file_exists(path);
}

/* #4495 round 8 (High 2): a snapshot counts as up to date only while it proves so: its
   "<snapshot>.fresh" file, made when it was reserved, is there and no "<snapshot>.stale" file
   is. Marking it removes the first and makes the second, so a full disk (where no file can be
   made) or a failed write still leaves it out of date, and a look that fails counts as out of
   date. fresh_removed and stale_created say what this call changed. */
static bool player_save_export_snapshot_mark(const char *snapshot, bool *fresh_removed,
                                             bool *stale_created) {
    char path[NK_MAX_PATH + 16];
    bool marked = false;
    *fresh_removed = false;
    *stale_created = false;
    if (player_save_export_side(snapshot, ".fresh", path, sizeof(path))) {
        if (nk_platform_path_missing(path)) {
            marked = true;
        } else if (nk_remove_utf8(path) == 0) {
            *fresh_removed = true;
            marked = true;
        }
    }
    if (player_save_export_side(snapshot, ".stale", path, sizeof(path))) {
        if (!nk_platform_path_missing(path)) {
            marked = true;
        } else if (player_save_export_touch(path)) {
            *stale_created = true;
            marked = true;
        }
    }
    if (!marked) {
        fprintf(stderr, "SAVES_EXPORT: the copy %s could not be marked out of date on disk\n",
                snapshot);
    }
    return marked;
}

static bool player_save_export_missed_covers(const char *snapshot);

/* Round 9 (High 3): a copy that may have missed its mark (player_save_export_missed_covers)
   is out of date too, whatever is beside it. */
static bool player_save_export_snapshot_stale(const char *snapshot) {
    char path[NK_MAX_PATH + 16];
    if (!player_save_export_side(snapshot, ".stale", path, sizeof(path)) ||
        !nk_platform_path_missing(path)) {
        return true;
    }
    return !player_save_export_side(snapshot, ".fresh", path, sizeof(path)) ||
           !nk_platform_file_exists(path) || player_save_export_missed_covers(snapshot);
}

/* Takes back what player_save_export_snapshot_mark changed, while the snapshot is the running
   one or its reservation is still there (so nothing is put beside a snapshot already gone);
   false when the snapshot stays out of date. */
static bool player_save_export_snapshot_unmark(const char *snapshot, bool running,
                                               bool fresh_removed, bool stale_created) {
    char path[NK_MAX_PATH + 16];
    bool ok = true;
    if (!running && (!player_save_export_side(snapshot, ".reserve", path, sizeof(path)) ||
                     !nk_platform_file_exists(path))) {
        return false;
    }
    if (stale_created) {
        ok = player_save_export_side(snapshot, ".stale", path, sizeof(path)) &&
             (nk_platform_path_missing(path) || nk_remove_utf8(path) == 0);
    }
    if (ok && fresh_removed) {
        ok = player_save_export_side(snapshot, ".fresh", path, sizeof(path)) &&
             player_save_export_touch(path);
    }
    return ok && !player_save_export_snapshot_stale(snapshot);
}

/* Marks the running copy out of date, in memory and (N3) on disk beside the host's commit
   receipt in the app's private save-export root, so a start after an abrupt stop can still say
   so. Never a file in the player's chosen folder. */
static void player_save_export_mark_stale(PlayerApp *app) {
    bool fresh_removed, stale_created;
    app->save_export_stale = true;
    if (app->save_export_snapshot[0]) {
        (void)player_save_export_snapshot_mark(app->save_export_snapshot, &fresh_removed,
                                               &stale_created);
    }
}

static bool player_save_export_root(char *out, size_t out_size, bool make);

/* A copy's snapshot name, "<disc>-<YYYYMMDD-HHMMSS>-<16 lowercase hex>"
   (player_app_save_export_prepare): its disc ID and stamp, or false for any other name. */
static bool player_save_export_base_parse(const char *base, char *disc, size_t disc_size,
                                          char stamp[16]) {
    const size_t tail = 1u + 15u + 1u + 16u;
    size_t n = base ? strlen(base) : 0u;
    if (n <= tail || n - tail >= disc_size) return false;
    size_t d = n - tail;
    memcpy(disc, base, d);
    disc[d] = '\0';
    memcpy(stamp, base + d + 1u, 15u);
    stamp[15] = '\0';
    if (base[d] != '-' || base[d + 16u] != '-' || !player_removal_disc_id_ok(disc) ||
        !player_saves_stamp_ok(stamp)) {
        return false;
    }
    for (size_t i = d + 17u; i < n; ++i) {
        if (!((base[i] >= '0' && base[i] <= '9') || (base[i] >= 'a' && base[i] <= 'f')))
            return false;
    }
    return true;
}

/* Which games' starts can change a copy (N2): only its own game's, or also those of the other
   games that claim one of its shared saves, listed while the snapshot was taken under the
   stick lock. A list that could not be made or read counts every game. */
typedef enum {
    PLAYER_SAVE_EXPORT_SHARE_OWN = 0,
    PLAYER_SAVE_EXPORT_SHARE_LISTED,
    PLAYER_SAVE_EXPORT_SHARE_UNKNOWN
} PlayerSaveExportShare;

/* The last copy of a game's saves the host confirmed, one per disc, kept in the app's private
   <data>/save-export/copies/<disc>.last until a newer copy is confirmed (never by a failed,
   cancelled or unknown attempt), so its time and whether it is out of date outlive the
   request, its notice and a restart. */
typedef struct {
    char base[NK_MAX_DISC_ID_LEN + 40];
    bool stale;
    /* #4495 round 8 (Medium 1): the order its snapshot was reserved in, from a private counter
       (player_save_export_order_take), not the local clock; 0 when not known. */
    unsigned long long order;
    PlayerSaveExportShare share;
    char *sharers;  /* LISTED: "DISC\n" for each other game */
} PlayerSaveExportCopy;

#define PLAYER_SAVE_EXPORT_RECORD_MAX 65536u
#define PLAYER_SAVE_EXPORT_SHARERS_MAX 4096u
static const char s_save_export_record_header[] = "nakagawa-save-export-copy 1\n";

/* A small private file whole, or NULL (missing, larger than max, unreadable, or a NUL). */
static char *player_save_export_read_small(const char *path, size_t max) {
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) return NULL;
    char *text = (char *)malloc(max + 1u);
    size_t n = text ? fread(text, 1u, max + 1u, file) : 0u;
    bool ok = text && !ferror(file) && n <= max;
    fclose(file);
    if (ok) {
        text[n] = '\0';
        ok = strlen(text) == n;
    }
    if (!ok) {
        free(text);
        return NULL;
    }
    return text;
}

/* "own\n", "shared-unknown\n", or "shared\n" and one disc ID line per other game. */
static bool player_save_export_share_parse(const char *text, PlayerSaveExportCopy *copy) {
    copy->sharers = NULL;
    if (strcmp(text, "own\n") == 0) {
        copy->share = PLAYER_SAVE_EXPORT_SHARE_OWN;
        return true;
    }
    if (strcmp(text, "shared-unknown\n") == 0) {
        copy->share = PLAYER_SAVE_EXPORT_SHARE_UNKNOWN;
        return true;
    }
    if (strncmp(text, "shared\n", 7u) != 0 || !text[7]) return false;
    size_t lines = 0u;
    for (const char *at = text + 7u; *at;) {
        const char *end = strchr(at, '\n');
        if (!end || !player_disc_id_text_ok(at, (size_t)(end - at)) ||
            ++lines > PLAYER_SAVE_EXPORT_SHARERS_MAX) {
            return false;
        }
        at = end + 1;
    }
    size_t length = strlen(text + 7u);
    copy->sharers = (char *)malloc(length + 1u);
    if (!copy->sharers) return false;
    memcpy(copy->sharers, text + 7u, length + 1u);
    copy->share = PLAYER_SAVE_EXPORT_SHARE_LISTED;
    return true;
}

static bool player_save_export_share_write(FILE *file, PlayerSaveExportShare share,
                                           const char *sharers) {
    if (share == PLAYER_SAVE_EXPORT_SHARE_OWN) return fputs("own\n", file) >= 0;
    if (share == PLAYER_SAVE_EXPORT_SHARE_LISTED && sharers && sharers[0]) {
        return fputs("shared\n", file) >= 0 && fputs(sharers, file) >= 0;
    }
    return fputs("shared-unknown\n", file) >= 0;
}

static bool player_save_export_listed(const char *sharers, const char *disc_id) {
    for (const char *at = sharers; at && *at;) {
        const char *end = strchr(at, '\n');
        char line[NK_MAX_DISC_ID_LEN];
        if (!end) return false;
        if ((size_t)(end - at) < sizeof(line)) {
            memcpy(line, at, (size_t)(end - at));
            line[end - at] = '\0';
            if (nk_ascii_casecmp(line, disc_id) == 0) return true;
        }
        at = end + 1;
    }
    return false;
}

/* Whether a start of disc_id can change the copy, besides a start of its own game. */
static bool player_save_export_shares(const PlayerSaveExportCopy *copy, const char *disc_id) {
    return copy->share == PLAYER_SAVE_EXPORT_SHARE_UNKNOWN ||
           (copy->share == PLAYER_SAVE_EXPORT_SHARE_LISTED &&
            player_save_export_listed(copy->sharers, disc_id));
}

/* The "<snapshot>.sharers" list player_app_save_export_prepare wrote beside a snapshot of
   shared saves: false when there is none or it cannot be read. */
static bool player_save_export_sharers_read(const char *snapshot, PlayerSaveExportCopy *copy) {
    char path[NK_MAX_PATH + 16];
    memset(copy, 0, sizeof(*copy));
    int n = snapshot && snapshot[0] ? snprintf(path, sizeof(path), "%s.sharers", snapshot) : -1;
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    char *text = player_save_export_read_small(path, PLAYER_SAVE_EXPORT_RECORD_MAX);
    bool ok = text && player_save_export_share_parse(text, copy);
    free(text);
    return ok;
}

static bool player_save_export_copies_folder(bool make, char *out, size_t size) {
    char root[NK_MAX_PATH];
    if (!player_save_export_root(root, sizeof(root), make)) return false;
    int n = snprintf(out, size, "%s%ccopies", root, nk_platform_path_separator());
    if (n <= 0 || (size_t)n >= size) return false;
    return make ? nk_platform_mkdir_p_private(out) : nk_platform_dir_exists(out);
}

/* #4495 round 8 (High 3): whether the folder of the records is known to be absent (its
   save-export root or copies folder is not there), as opposed to a look at it that failed.
   Round 9: a root that is there but not a folder Nakagawa can look into is not an absent one
   (a name under a file reads as missing). */
static bool player_save_export_copies_absent(void) {
    char data[NK_MAX_PATH];
    char path[NK_MAX_PATH + 32];
    char sep = nk_platform_path_separator();
    if (!nk_platform_get_path(NK_PATH_DATA, data, sizeof(data))) return false;
    int n = snprintf(path, sizeof(path), "%s%csave-export", data, sep);
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    if (nk_platform_path_missing(path)) return true;
    if (!nk_platform_dir_exists(path)) return false;
    n = snprintf(path, sizeof(path), "%s%csave-export%ccopies", data, sep, sep);
    return n > 0 && (size_t)n < sizeof(path) && nk_platform_path_missing(path);
}

/* A decimal order number and a newline, or 0. */
static unsigned long long player_save_export_order_parse(const char *text, const char **end) {
    unsigned long long value = 0u;
    const char *at = text;
    if (end) *end = text;
    if (!at || *at < '1' || *at > '9') return 0u;
    for (; *at >= '0' && *at <= '9'; ++at) {
        unsigned digit = (unsigned)(*at - '0');
        if (value > (ULLONG_MAX - digit) / 10u) return 0u;
        value = value * 10u + digit;
    }
    if (*at != '\n') return 0u;
    if (end) *end = at + 1;
    return value;
}

/* "<snapshot>.order", or 0 when it is not there or not an order. */
static unsigned long long player_save_export_order_read(const char *snapshot) {
    char path[NK_MAX_PATH + 16];
    if (!player_save_export_side(snapshot, ".order", path, sizeof(path))) return 0u;
    char *text = player_save_export_read_small(path, 32u);
    const char *end = NULL;
    unsigned long long order = text ? player_save_export_order_parse(text, &end) : 0u;
    if (order && *end) order = 0u;
    free(text);
    return order;
}

/* Gives a new snapshot the next number of the private counter "<root>/order", in
   "<snapshot>.order", so which of two copies was reserved later never depends on the local
   clock. Any failure leaves the snapshot without an order, and a copy without one never
   replaces another's record at the next start (player_save_export_recover_one). */
static void player_save_export_order_take(const char *root, const char *snapshot) {
    char counter[NK_MAX_PATH + 16];
    char temporary[NK_MAX_PATH + 24];
    char own[NK_MAX_PATH + 16];
    unsigned long long next = 0u;
    int n = snprintf(counter, sizeof(counter), "%s%corder", root, nk_platform_path_separator());
    int t = snprintf(temporary, sizeof(temporary), "%s.tmp", counter);
    if (n <= 0 || (size_t)n >= sizeof(counter) || t <= 0 || (size_t)t >= sizeof(temporary) ||
        !player_save_export_side(snapshot, ".order", own, sizeof(own))) {
        return;
    }
    if (nk_platform_path_missing(counter)) {
        next = 1u;
    } else {
        char *text = player_save_export_read_small(counter, 32u);
        const char *end = NULL;
        unsigned long long last = text ? player_save_export_order_parse(text, &end) : 0u;
        if (last && !*end && last < ULLONG_MAX) next = last + 1u;
        free(text);
    }
    if (!next) {
        fprintf(stderr, "SAVES_EXPORT: the order of copies could not be read\n");
        return;
    }
    FILE *file = nk_platform_fopen_private(temporary, "wb");
    bool ok = file && fprintf(file, "%llu\n", next) > 0;
    if (file) ok = fclose(file) == 0 && ok;
    ok = ok && nk_rename_utf8(temporary, counter) == 0;
    if (!ok) {
        (void)nk_remove_utf8(temporary);
        return;
    }
    file = nk_platform_fopen_private(own, "wbx");
    ok = file && fprintf(file, "%llu\n", next) > 0;
    if (file) ok = fclose(file) == 0 && ok;
    if (!ok && !nk_platform_path_missing(own)) (void)nk_remove_utf8(own);
}

static bool player_save_export_record_path(const char *disc_id, bool make, char *out,
                                           size_t size) {
    char copies[NK_MAX_PATH + 16];
    if (!player_removal_disc_id_ok(disc_id) ||
        !player_save_export_copies_folder(make, copies, sizeof(copies))) {
        return false;
    }
    int n = snprintf(out, size, "%s%c%s.last", copies, nk_platform_path_separator(), disc_id);
    return n > 0 && (size_t)n < size;
}

/* What a look at disc_id's record found: none there, a record this code writes for that disc,
   or something there that is not one or could not be read (#4495 round 7: an unreadable record
   is not a missing one). */
typedef enum {
    PLAYER_SAVE_EXPORT_RECORD_NONE = 0,
    PLAYER_SAVE_EXPORT_RECORD_OK,
    PLAYER_SAVE_EXPORT_RECORD_BAD
} PlayerSaveExportRecordState;

/* The record as written, without the "<disc>.changed" mark beside it. */
static PlayerSaveExportRecordState player_save_export_record_load(const char *disc_id,
                                                                  PlayerSaveExportCopy *copy) {
    char path[NK_MAX_PATH + 64];
    char disc[NK_MAX_DISC_ID_LEN];
    char stamp[16];
    bool ok = false;
    memset(copy, 0, sizeof(*copy));
    if (!player_removal_disc_id_ok(disc_id)) return PLAYER_SAVE_EXPORT_RECORD_NONE;
    if (!player_save_export_record_path(disc_id, false, path, sizeof(path))) {
        /* #4495 round 8 (High 3): a folder that could not be looked at may still hold the
           record, so only a folder known to be absent means there is none. */
        return player_save_export_copies_absent() ? PLAYER_SAVE_EXPORT_RECORD_NONE
                                                  : PLAYER_SAVE_EXPORT_RECORD_BAD;
    }
    if (nk_platform_path_missing(path)) return PLAYER_SAVE_EXPORT_RECORD_NONE;
    char *text = player_save_export_read_small(path, PLAYER_SAVE_EXPORT_RECORD_MAX);
    const size_t header = sizeof(s_save_export_record_header) - 1u;
    if (text && strncmp(text, s_save_export_record_header, header) == 0) {
        const char *at = text + header;
        const char *end = strchr(at, '\n');
        if (end && (size_t)(end - at) < sizeof(copy->base)) {
            memcpy(copy->base, at, (size_t)(end - at));
            copy->base[end - at] = '\0';
            at = end + 1;
            if (player_save_export_base_parse(copy->base, disc, sizeof(disc), stamp) &&
                nk_ascii_casecmp(disc, disc_id) == 0 &&
                (strncmp(at, "fresh\n", 6u) == 0 || strncmp(at, "stale\n", 6u) == 0)) {
                copy->stale = at[0] == 's';
                at += 6u;
                if (strncmp(at, "order ", 6u) == 0) {
                    copy->order = player_save_export_order_parse(at + 6u, &at);
                    ok = copy->order != 0u;
                } else {
                    ok = true;
                }
                ok = ok && player_save_export_share_parse(at, copy);
            }
        }
    }
    free(text);
    if (!ok) memset(copy, 0, sizeof(*copy));
    return ok ? PLAYER_SAVE_EXPORT_RECORD_OK : PLAYER_SAVE_EXPORT_RECORD_BAD;
}

/* "<copies>/<disc>.changed" (#4495 round 7): a change of disc's saves, or a start that can
   change them, that its record may not show, because the record could not be read or
   rewritten, or because a launch marked it before its game could write. It needs no read of
   the record, so a record that cannot be read for a moment still ends up out of date. A record
   with this mark beside it is out of date whatever it says; only the record of a newer
   confirmed copy takes the mark away (player_save_export_record_replace). */
static bool player_save_export_changed_path(const char *disc_id, bool make, char *out,
                                            size_t size) {
    char copies[NK_MAX_PATH + 16];
    if (!player_removal_disc_id_ok(disc_id) ||
        !player_save_export_copies_folder(make, copies, sizeof(copies))) {
        return false;
    }
    int n = snprintf(out, size, "%s%c%s.changed", copies, nk_platform_path_separator(), disc_id);
    return n > 0 && (size_t)n < size;
}

static bool player_save_export_changed(const char *disc_id) {
    char path[NK_MAX_PATH + 64];
    /* Anything there, or a look that failed, counts: the mark only ever says "out of date". */
    return player_save_export_changed_path(disc_id, false, path, sizeof(path)) &&
           !nk_platform_path_missing(path);
}

/* Puts the mark; *created says whether this call made it. False when it is not there. */
static bool player_save_export_changed_put(const char *disc_id, bool *created) {
    char path[NK_MAX_PATH + 64];
    *created = false;
    if (!player_save_export_changed_path(disc_id, true, path, sizeof(path))) return false;
    if (!nk_platform_path_missing(path)) return true;
    FILE *file = nk_platform_fopen_private(path, "wbx");
    if (file) {
        *created = fclose(file) == 0;
        if (*created) return true;
    }
    return !nk_platform_path_missing(path);
}

static bool player_save_export_changed_clear(const char *disc_id) {
    char path[NK_MAX_PATH + 64];
    if (!player_save_export_changed_path(disc_id, false, path, sizeof(path)) ||
        nk_platform_path_missing(path)) {
        return true;
    }
    return nk_remove_utf8(path) == 0;
}

/* The record of disc_id's last confirmed copy, out of date also when its mark says so: false
   when there is none, or it is not exactly a record this code writes for that disc (then it
   says nothing). */
static bool player_save_export_record_read(const char *disc_id, PlayerSaveExportCopy *copy) {
    if (player_save_export_record_load(disc_id, copy) != PLAYER_SAVE_EXPORT_RECORD_OK) return false;
    if (player_save_export_changed(disc_id)) copy->stale = true;
    return true;
}

/* Writes the record whole beside itself, then renames it over the old one. */
static bool player_save_export_record_write(const char *disc_id, const PlayerSaveExportCopy *copy) {
    char path[NK_MAX_PATH + 64];
    char temporary[NK_MAX_PATH + 72];
    if (!player_save_export_record_path(disc_id, true, path, sizeof(path))) return false;
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    FILE *file = nk_platform_fopen_private(temporary, "wb");
    if (!file) return false;
    bool ok = fputs(s_save_export_record_header, file) >= 0 &&
              fprintf(file, "%s\n%s\n", copy->base, copy->stale ? "stale" : "fresh") > 0 &&
              (!copy->order || fprintf(file, "order %llu\n", copy->order) > 0) &&
              player_save_export_share_write(file, copy->share, copy->sharers);
    ok = fflush(file) == 0 && ok;
    ok = fclose(file) == 0 && ok;
    if (ok && nk_rename_utf8(temporary, path) == 0) return true;
    (void)nk_remove_utf8(temporary);
    return false;
}

/* The record of a newer confirmed copy, whose own mark (copy->stale) covers every change after
   its snapshot: the older copy's "changed" mark goes with the older record. A mark that cannot
   be taken away leaves the new record out of date, which is never wrong in the safe way. */
static void player_save_export_unmarked_forget(PlayerApp *app, const char *disc_id);

static bool player_save_export_record_replace(PlayerApp *app, const char *disc_id,
                                              const PlayerSaveExportCopy *copy) {
    if (!player_save_export_record_write(disc_id, copy)) return false;
    if (!player_save_export_changed_clear(disc_id)) {
        fprintf(stderr, "SAVES_EXPORT: an older out-of-date mark of %s could not be removed, so "
                        "the newer copy is called out of date\n", disc_id);
    }
    /* Round 9 (High 2): so does a mark the older record could not take. */
    player_save_export_unmarked_forget(app, disc_id);
    return true;
}

/* What a launch marked on one disc's last confirmed copy, so a launch whose game never started
   can take it back: the record it turned from up to date to out of date (base), and whether it
   made the "changed" mark. */
typedef struct PlayerSaveExportLaunchMark {
    char disc[NK_MAX_DISC_ID_LEN];
    char base[NK_MAX_DISC_ID_LEN + 40];
    bool created;
    /* #4495 round 8 (Medium 2): a copy not noted yet (base names its snapshot), and what the
       launch changed beside it (player_save_export_snapshot_mark). */
    bool reservation, fresh_removed, stale_created;
} PlayerSaveExportLaunchMark;

static PlayerSaveExportLaunchMark *player_save_export_launch_slot(PlayerApp *app,
                                                                  const char *disc_id) {
    size_t count = app->save_export_launch_mark_count;
    PlayerSaveExportLaunchMark *grown =
        count < PLAYER_SAVE_EXPORT_SHARERS_MAX
            ? realloc(app->save_export_launch_marks, (count + 1u) * sizeof(*grown)) : NULL;
    if (!grown) {
        /* Not taken back if the game never starts: an out-of-date warning too many. */
        fprintf(stderr, "SAVES_EXPORT: the launch's mark on %s could not be noted\n", disc_id);
        return NULL;
    }
    app->save_export_launch_marks = grown;
    memset(&grown[count], 0, sizeof(grown[count]));
    snprintf(grown[count].disc, sizeof(grown[count].disc), "%s", disc_id);
    app->save_export_launch_mark_count = count + 1u;
    return &grown[count];
}

static void player_save_export_launch_note_reservation(PlayerApp *app, const char *disc_id,
                                                       const char *base, bool fresh_removed,
                                                       bool stale_created) {
    if (!fresh_removed && !stale_created) return;
    PlayerSaveExportLaunchMark *mark = player_save_export_launch_slot(app, disc_id);
    if (!mark) return;
    snprintf(mark->base, sizeof(mark->base), "%s", base);
    mark->reservation = true;
    mark->fresh_removed = fresh_removed;
    mark->stale_created = stale_created;
}

static void player_save_export_launch_note(PlayerApp *app, const char *disc_id, const char *base,
                                           bool created) {
    PlayerSaveExportLaunchMark *mark = player_save_export_launch_slot(app, disc_id);
    if (!mark) return;
    snprintf(mark->base, sizeof(mark->base), "%s", base ? base : "");
    mark->created = created;
}

/* Marks disc_id's last confirmed copy out of date (state and copy from
   player_save_export_record_load): the mark beside the record first, then the record itself.
   A record that neither can say so is removed: no record claims nothing, while one left as it
   is would claim a copy that is not up to date. A launch (launch non-NULL) notes what it did. */
static bool player_save_export_record_mark(PlayerApp *launch, const char *disc_id,
                                           PlayerSaveExportRecordState state,
                                           PlayerSaveExportCopy *copy) {
    char path[NK_MAX_PATH + 64];
    bool created = false;
    bool flipped = false;
    bool marked = player_save_export_changed_put(disc_id, &created);
    if (state == PLAYER_SAVE_EXPORT_RECORD_OK && !copy->stale) {
        copy->stale = true;
        flipped = player_save_export_record_write(disc_id, copy);
        marked = marked || flipped;
    } else if (state == PLAYER_SAVE_EXPORT_RECORD_OK) {
        marked = true;  /* it already says so */
    }
    if (!marked) {
        if (player_save_export_record_path(disc_id, false, path, sizeof(path)) &&
            nk_remove_utf8(path) == 0) {
            fprintf(stderr, "SAVES_EXPORT: the note of the last copy of %s could not be marked "
                            "out of date, so it was removed\n", disc_id);
            marked = true;
        } else {
            fprintf(stderr, "SAVES_EXPORT: the note of the last copy of %s could not be marked "
                            "out of date or removed\n", disc_id);
        }
    }
    if (launch && (created || flipped)) {
        player_save_export_launch_note(launch, disc_id, flipped ? copy->base : "", created);
    }
    return marked;
}

/* Names listed from a folder: each "<x><suffix>" file's x. A name the list could not take (its
   cap, or no memory) sets incomplete, and the listing stops there: a list that is not whole is
   never taken for one that is (#4495 round 9). */
typedef struct {
    char (*names)[NK_MAX_DISC_ID_LEN + 48];
    size_t count, cap;
    const char *suffix;
    bool incomplete;
} PlayerSaveExportRecords;

static bool player_save_export_records_add(PlayerSaveExportRecords *records, const char *name,
                                           size_t n) {
    if (n >= sizeof(records->names[0])) return true;
    if (records->count == records->cap) {
        size_t cap = records->cap ? records->cap * 2u : 16u;
        void *grown = cap > PLAYER_SAVE_EXPORT_SHARERS_MAX
                          ? NULL : realloc(records->names, cap * sizeof(records->names[0]));
        if (!grown) {
            records->incomplete = true;
            return false;
        }
        records->names = grown;
        records->cap = cap;
    }
    memcpy(records->names[records->count], name, n);
    records->names[records->count][n] = '\0';
    ++records->count;
    return true;
}

/* A file named "<x><suffix>": x, into the list. */
static bool player_save_export_record_name(const char *name, bool folder, void *opaque) {
    PlayerSaveExportRecords *records = opaque;
    size_t n = strlen(name);
    size_t s = strlen(records->suffix);
    if (folder || n <= s || strcmp(name + n - s, records->suffix) != 0) return true;
    return player_save_export_records_add(records, name, n - s);
}

/* #4495 round 9 (High 2 and High 3): "<data>/save-export-owed", beside the save-export root and
   apart from it and its copies folder, holds what a change could not mark there, across
   restarts, until the mark is made: "<disc>.owed" for a game whose last checked copy a change
   made out of date while its record could not be marked or removed, and "reservations.missed"
   (player_save_export_missed_note) when the copies not noted yet could not all be listed. */
static bool player_save_export_owed_path(const char *name, bool make, char *out, size_t size) {
    char data[NK_MAX_PATH];
    char folder[NK_MAX_PATH + 32];
    char sep = nk_platform_path_separator();
    if (!nk_platform_get_path(NK_PATH_DATA, data, sizeof(data))) return false;
    int n = snprintf(folder, sizeof(folder), "%s%csave-export-owed", data, sep);
    if (n <= 0 || (size_t)n >= sizeof(folder)) return false;
    if (make && !nk_platform_mkdir_p_private(folder)) return false;
    n = name ? snprintf(out, size, "%s%c%s", folder, sep, name) : snprintf(out, size, "%s", folder);
    return n > 0 && (size_t)n < size;
}

static bool player_save_export_owed_disc_path(const char *disc_id, bool make, char *out,
                                              size_t size) {
    char name[NK_MAX_DISC_ID_LEN + 8];
    if (!player_removal_disc_id_ok(disc_id)) return false;
    int n = snprintf(name, sizeof(name), "%s.owed", disc_id);
    return n > 0 && (size_t)n < sizeof(name) &&
           player_save_export_owed_path(name, make, out, size);
}

/* #4495 round 8 (High 3): the games whose last checked copy a change made out of date but
   whose record could not be marked or removed (its folder could not be looked at): their copy
   reads out of date, and each later change, and the next start, tries again. Round 9 (High 2):
   kept in memory and on disk ("<disc>.owed"), so a restart before the mark is made, with no
   change after it, still reads the copy out of date; a look at that file that fails counts. */
static bool player_save_export_unmarked(const PlayerApp *app, const char *disc_id) {
    char path[NK_MAX_PATH + 64];
    for (size_t i = 0; app && i < app->save_export_unmarked_count; ++i) {
        if (nk_ascii_casecmp(app->save_export_unmarked[i], disc_id) == 0) return true;
    }
    return player_save_export_owed_disc_path(disc_id, false, path, sizeof(path)) &&
           !nk_platform_path_missing(path);
}

static void player_save_export_unmarked_add(PlayerApp *app, const char *disc_id) {
    char path[NK_MAX_PATH + 64];
    bool kept = player_save_export_owed_disc_path(disc_id, true, path, sizeof(path)) &&
                player_save_export_touch(path);
    if (!kept) {
        fprintf(stderr, "SAVES_EXPORT: the copy of %s is out of date only until Nakagawa "
                        "closes\n", disc_id);
    }
    for (size_t i = 0; i < app->save_export_unmarked_count; ++i) {
        if (nk_ascii_casecmp(app->save_export_unmarked[i], disc_id) == 0) return;
    }
    size_t count = app->save_export_unmarked_count;
    char (*grown)[NK_MAX_DISC_ID_LEN] =
        count < PLAYER_SAVE_EXPORT_SHARERS_MAX
            ? realloc(app->save_export_unmarked, (count + 1u) * sizeof(*grown)) : NULL;
    if (!grown) {
        if (!kept) {
            fprintf(stderr, "SAVES_EXPORT: the copy of %s could not be kept out of date\n",
                    disc_id);
        }
        return;
    }
    app->save_export_unmarked = grown;
    snprintf(grown[count], sizeof(grown[count]), "%s", disc_id);
    app->save_export_unmarked_count = count + 1u;
}

/* The mark is made (or there is no record to mark): the game leaves both lists. False when
   the file that kept it cannot be removed, so the copy goes on reading out of date. */
static bool player_save_export_unmarked_clear(const char *disc_id) {
    char path[NK_MAX_PATH + 64];
    if (!player_save_export_owed_disc_path(disc_id, false, path, sizeof(path))) return true;
    return nk_platform_path_missing(path) || nk_remove_utf8(path) == 0;
}

/* A newer confirmed copy's record replaced the one the mark was owed to. */
static void player_save_export_unmarked_forget(PlayerApp *app, const char *disc_id) {
    if (!player_save_export_unmarked_clear(disc_id)) {
        fprintf(stderr, "SAVES_EXPORT: an older out-of-date mark of %s could not be removed, so "
                        "the newer copy is called out of date\n", disc_id);
        return;
    }
    size_t kept = 0u;
    for (size_t i = 0; app && i < app->save_export_unmarked_count; ++i) {
        if (nk_ascii_casecmp(app->save_export_unmarked[i], disc_id) == 0) continue;
        if (kept != i) {
            memcpy(app->save_export_unmarked[kept], app->save_export_unmarked[i],
                   sizeof(app->save_export_unmarked[kept]));
        }
        ++kept;
    }
    if (app) app->save_export_unmarked_count = kept;
}

/* Tries the marks that could not be made again, those of this run and those kept on disk by an
   earlier one; a game whose record is now marked, or known to be absent, leaves the list. */
static void player_save_export_unmarked_retry(PlayerApp *app) {
    char owed[NK_MAX_PATH + 32];
    PlayerSaveExportRecords kept_on_disk = {NULL, 0u, 0u, ".owed", false};
    if (player_save_export_owed_path(NULL, false, owed, sizeof(owed)) &&
        nk_platform_dir_exists(owed)) {
        (void)nk_platform_list_dir(owed, player_save_export_record_name, &kept_on_disk);
    }
    for (size_t i = 0; i < kept_on_disk.count; ++i) {
        bool listed = !player_removal_disc_id_ok(kept_on_disk.names[i]);  /* not one of ours */
        for (size_t j = 0; j < app->save_export_unmarked_count && !listed; ++j) {
            listed = nk_ascii_casecmp(app->save_export_unmarked[j], kept_on_disk.names[i]) == 0;
        }
        if (!listed) player_save_export_unmarked_add(app, kept_on_disk.names[i]);
    }
    free(kept_on_disk.names);
    size_t kept = 0u;
    for (size_t i = 0; i < app->save_export_unmarked_count; ++i) {
        PlayerSaveExportCopy copy;
        PlayerSaveExportRecordState state =
            player_save_export_record_load(app->save_export_unmarked[i], &copy);
        bool done = state == PLAYER_SAVE_EXPORT_RECORD_NONE ||
                    player_save_export_record_mark(NULL, app->save_export_unmarked[i], state,
                                                   &copy);
        free(copy.sharers);
        done = done && player_save_export_unmarked_clear(app->save_export_unmarked[i]);
        if (!done) {
            if (kept != i) {
                memcpy(app->save_export_unmarked[kept], app->save_export_unmarked[i],
                       sizeof(app->save_export_unmarked[kept]));
            }
            ++kept;
        }
    }
    app->save_export_unmarked_count = kept;
}

/* #4495 round 9 (High 3): the copies not noted yet (their reservations under the save-export
   root) could not all be listed when a change came, so some may have missed their mark.
   "reservations.missed" keeps the last order number given out then (player_save_export_order_take,
   "0" when none was): each copy reserved up to it, or with no order, counts as out of date
   (player_save_export_snapshot_stale) until a whole listing marks each one beside it
   (player_save_export_missed_settle). A counter that cannot be read covers every copy, and so
   does a mark that cannot be read. */
static bool player_save_export_missed_path(bool make, char *out, size_t size) {
    return player_save_export_owed_path("reservations.missed", make, out, size);
}

/* The order up to which copies missed a mark, and *present whether any did. */
static unsigned long long player_save_export_missed_order(bool *present) {
    char path[NK_MAX_PATH + 48];
    *present = false;
    if (!player_save_export_missed_path(false, path, sizeof(path)) ||
        nk_platform_path_missing(path)) {
        return 0u;
    }
    *present = true;
    char *text = player_save_export_read_small(path, 32u);
    const char *end = NULL;
    unsigned long long order = text ? player_save_export_order_parse(text, &end) : 0u;
    bool none = text && strcmp(text, "0\n") == 0;
    bool whole = order != 0u && end && *end == '\0';
    free(text);
    if (none) return 0u;
    return whole ? order : ULLONG_MAX;
}

static bool player_save_export_missed_covers(const char *snapshot) {
    bool present;
    unsigned long long missed = player_save_export_missed_order(&present);
    if (!present) return false;
    unsigned long long order = player_save_export_order_read(snapshot);
    return order == 0u || order <= missed;
}

/* A listing of the reservations under root (NULL: the root itself could not be looked at)
   failed: every copy reserved so far counts as out of date. */
static void player_save_export_missed_note(const char *root) {
    char counter[NK_MAX_PATH + 16];
    char path[NK_MAX_PATH + 48];
    char temporary[NK_MAX_PATH + 56];
    unsigned long long last = ULLONG_MAX;
    bool present;
    int n = root ? snprintf(counter, sizeof(counter), "%s%corder", root,
                            nk_platform_path_separator()) : -1;
    if (n > 0 && (size_t)n < sizeof(counter)) {
        if (nk_platform_path_missing(counter)) {
            last = 0u;
        } else {
            char *text = player_save_export_read_small(counter, 32u);
            const char *end = NULL;
            unsigned long long value = text ? player_save_export_order_parse(text, &end) : 0u;
            if (value && end && *end == '\0') last = value;
            free(text);
        }
    }
    unsigned long long kept = player_save_export_missed_order(&present);
    if (present && kept >= last) return;
    bool ok = player_save_export_missed_path(true, path, sizeof(path));
    n = snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    ok = ok && n > 0 && (size_t)n < sizeof(temporary);
    FILE *file = ok ? nk_platform_fopen_private(temporary, "wb") : NULL;
    ok = file && fprintf(file, "%llu\n", last) > 0;
    if (file) ok = fclose(file) == 0 && ok;
    ok = ok && nk_rename_utf8(temporary, path) == 0;
    if (!ok) {
        if (file) (void)nk_remove_utf8(temporary);
        fprintf(stderr, "SAVES_EXPORT: the copies Nakagawa has not finished noting may not say "
                        "they are out of date after it closes\n");
    }
}

/* With a whole listing of the reservations under root: each copy the missed mark covers, other
   than the running one (whose mark is the app's), is marked beside it, and once every one is,
   the missed mark goes. */
static void player_save_export_missed_settle(const PlayerApp *app, const char *root) {
    char path[NK_MAX_PATH + 48];
    bool present;
    size_t skipped = 0u;
    unsigned long long missed = player_save_export_missed_order(&present);
    if (!present) return;
    PlayerSaveExportRecords reserved = {NULL, 0u, 0u, ".reserve", false};
    const char *running = strrchr(app->save_export_snapshot, nk_platform_path_separator());
    running = running ? running + 1 : app->save_export_snapshot;
    bool settled = nk_platform_list_dir_counted(root, player_save_export_record_name, &reserved,
                                                &skipped) && !reserved.incomplete;
    for (size_t i = 0; settled && i < reserved.count; ++i) {
        char snapshot[NK_MAX_PATH + 64];
        bool fresh_removed, stale_created;
        int n = snprintf(snapshot, sizeof(snapshot), "%s%c%s", root, nk_platform_path_separator(),
                         reserved.names[i]);
        if (n <= 0 || (size_t)n >= sizeof(snapshot)) {
            settled = false;
            break;
        }
        if (running[0] && strcmp(reserved.names[i], running) == 0) continue;
        unsigned long long order = player_save_export_order_read(snapshot);
        if (order != 0u && order > missed) continue;
        settled = player_save_export_snapshot_mark(snapshot, &fresh_removed, &stale_created);
    }
    free(reserved.names);
    if (settled && player_save_export_missed_path(false, path, sizeof(path)) &&
        !nk_platform_path_missing(path)) {
        (void)nk_remove_utf8(path);
    }
}

/* player_save_export_record_read, and out of date too while its mark is still owed. */
static bool player_save_export_record_read_app(const PlayerApp *app, const char *disc_id,
                                               PlayerSaveExportCopy *copy) {
    if (!player_save_export_record_read(disc_id, copy)) return false;
    if (player_save_export_unmarked(app, disc_id)) copy->stale = true;
    return true;
}

static void player_save_export_mark_notices(PlayerApp *app, const char *disc_id, bool started,
                                            bool by_launch);
static void player_save_export_notices_settle_launch(PlayerApp *app, bool take_back);

/* Marks out of date each copy that has not become a last confirmed copy yet: a snapshot whose
   reservation is still under <data>/save-export (one the next start finds committed becomes
   the last copy with this mark, player_save_export_recover_one), other than the running one,
   whose mark is the app's. Its own game's change or start, or the start of a game its listed
   sharers name (a list that cannot be read counts every game), reaches it. */
static void player_save_export_mark_reservations(const PlayerApp *app, const char *disc_id,
                                                 bool started, PlayerApp *launch) {
    char root[NK_MAX_PATH];
    size_t skipped = 0u;
    PlayerSaveExportRecords reserved = {NULL, 0u, 0u, ".reserve", false};
    const char *running = strrchr(app->save_export_snapshot, nk_platform_path_separator());
    running = running ? running + 1 : app->save_export_snapshot;
    if (!player_save_export_root(root, sizeof(root), false)) {
        /* #4495 round 9 (High 3): a root that could not be looked at is not an absent one. */
        char data[NK_MAX_PATH];
        char path[NK_MAX_PATH + 16];
        int n = nk_platform_get_path(NK_PATH_DATA, data, sizeof(data))
                    ? snprintf(path, sizeof(path), "%s%csave-export", data,
                               nk_platform_path_separator()) : -1;
        if (n <= 0 || (size_t)n >= sizeof(path) || !nk_platform_path_missing(path)) {
            player_save_export_missed_note(NULL);
        }
        return;
    }
    bool listed = nk_platform_list_dir_counted(root, player_save_export_record_name, &reserved,
                                               &skipped) && !reserved.incomplete;
#if defined(NK_SAVES_TEST_SEAMS)
    if (s_save_export_listing_fails) {
        listed = false;  /* as a read error before the first name */
        reserved.count = 0u;
    }
#endif
    if (!listed) {
        /* #4495 round 9 (High 3): the copies this listing did not reach are kept out of date. */
        fprintf(stderr, "SAVES_EXPORT: the copies Nakagawa has not finished noting could not all "
                        "be read, so they are kept out of date\n");
        player_save_export_missed_note(root);
    } else {
        player_save_export_missed_settle(app, root);
    }
    for (size_t i = 0; i < reserved.count; ++i) {
        char disc[NK_MAX_DISC_ID_LEN];
        char stamp[16];
        char snapshot[NK_MAX_PATH + 64];
        char file[NK_MAX_PATH + 80];
        const char *base = reserved.names[i];
        int n = snprintf(snapshot, sizeof(snapshot), "%s%c%s", root, nk_platform_path_separator(),
                         base);
        if (!player_save_export_base_parse(base, disc, sizeof(disc), stamp) || n <= 0 ||
            (size_t)n >= sizeof(snapshot) || (running[0] && strcmp(base, running) == 0)) {
            continue;
        }
        bool hit = nk_ascii_casecmp(disc, disc_id) == 0;
        if (!hit && started) {
            PlayerSaveExportCopy listed;
            snprintf(file, sizeof(file), "%s.sharers", snapshot);
            if (!nk_platform_path_missing(file)) {
                hit = !player_save_export_sharers_read(snapshot, &listed) ||
                      player_save_export_shares(&listed, disc_id);
                free(listed.sharers);
            }
        }
        if (!hit) continue;
        bool fresh_removed, stale_created;
        (void)player_save_export_snapshot_mark(snapshot, &fresh_removed, &stale_created);
        if (launch) {
            player_save_export_launch_note_reservation(launch, disc, base, fresh_removed,
                                                       stale_created);
        }
    }
    free(reserved.names);
}

/* Marks out of date each copy that a change of disc_id's saves (or, when `started`, a start of
   that game) makes old: that game's own last confirmed copy, and on a start also each one whose
   shared saves that game claims (a record that cannot be read counts as one); the copies not
   noted yet; and, with `notices`, the results still waiting to be shown of copies Nakagawa
   could not note. A launch (launch non-NULL) notes what it marked. When the records cannot be
   listed, the game's own record, and on a start every library game's, is marked by name. */
static void player_save_export_mark_copies(PlayerApp *app, const char *disc_id, bool started,
                                           PlayerApp *launch, bool notices) {
    char copies[NK_MAX_PATH + 16];
    PlayerSaveExportRecords records = {NULL, 0u, 0u, ".last", false};
    player_save_export_unmarked_retry(app);
    /* The game's own record by name first, so one the listing cannot show as a file is still
       marked. */
    (void)player_save_export_records_add(&records, disc_id, strlen(disc_id));
    /* #4495 round 8 (High 3): a records folder that could not be looked at is not an empty
       one. */
    bool found = player_save_export_copies_folder(false, copies, sizeof(copies));
    if ((found && (!nk_platform_list_dir(copies, player_save_export_record_name, &records) ||
                   records.incomplete)) ||
        (!found && !player_save_export_copies_absent())) {
        fprintf(stderr, "SAVES_EXPORT: the notes of earlier copies could not all be read, so "
                        "they are marked by game\n");
        bool added = true;
        for (int g = 0; added && started && g < app->game_count; ++g) {
            added = player_save_export_records_add(&records, app->games[g].disc_id,
                                                   strlen(app->games[g].disc_id));
        }
    }
    for (size_t i = 0; i < records.count; ++i) {
        PlayerSaveExportCopy copy;
        bool own = nk_ascii_casecmp(records.names[i], disc_id) == 0;
        if (!own && !started) continue;
        if (i > 0u && strcmp(records.names[i], disc_id) == 0) continue;  /* marked above */
        PlayerSaveExportRecordState state = player_save_export_record_load(records.names[i], &copy);
        /* An unreadable record cannot say which games share it: a start of any game counts. */
        if (state == PLAYER_SAVE_EXPORT_RECORD_BAD ||
            (state == PLAYER_SAVE_EXPORT_RECORD_OK &&
             (own || player_save_export_shares(&copy, disc_id)))) {
            if (!player_save_export_record_mark(launch, records.names[i], state, &copy)) {
                player_save_export_unmarked_add(app, records.names[i]);
            }
        }
        free(copy.sharers);
    }
    free(records.names);
    player_save_export_mark_reservations(app, disc_id, started, launch);
    if (notices) player_save_export_mark_notices(app, disc_id, started, false);
}

/* Whether a start of disc_id can change the running copy. */
static bool player_save_export_running_shares(const PlayerApp *app, const char *disc_id) {
    PlayerSaveExportCopy copy;
    if (!app->save_export_started[0]) return false;
    if (nk_ascii_casecmp(app->save_export_disc, disc_id) == 0) return true;
    if (!app->save_export_shared) return false;
    bool hit = !player_save_export_sharers_read(app->save_export_snapshot, &copy) ||
               copy.share == PLAYER_SAVE_EXPORT_SHARE_OWN || player_save_export_shares(&copy, disc_id);
    free(copy.sharers);
    return hit;
}

void player_app_note_save_change(PlayerApp *app, const char *disc_id) {
    if (!app || !disc_id || !disc_id[0]) return;
    if (app->save_export_started[0] && nk_ascii_casecmp(app->save_export_disc, disc_id) == 0) {
        player_save_export_mark_stale(app);
    }
    player_save_export_mark_copies(app, disc_id, false, NULL, true);
}

/* A start of disc_id; by_launch when it is the pending launch's, whose marks on waiting
   results it can take back (#4495 round 9, Medium 1). */
static void player_save_export_note_started(PlayerApp *app, const char *disc_id, bool by_launch) {
    /* N2: a copy holding shared saves can be changed by a start of a game that claims one of
       them; which games those are was listed with the snapshot, under the stick lock. */
    if (player_save_export_running_shares(app, disc_id)) player_save_export_mark_stale(app);
    player_save_export_mark_copies(app, disc_id, true, NULL, false);
    player_save_export_mark_notices(app, disc_id, true, by_launch);
}

void player_app_note_game_started(PlayerApp *app, const char *disc_id) {
    if (!app || !disc_id || !disc_id[0]) return;
    player_save_export_note_started(app, disc_id, false);
}

/* Forgets what the last launch marked, keeping every mark. */
static void player_save_export_launch_forget(PlayerApp *app) {
    player_save_export_notices_settle_launch(app, false);
    free(app->save_export_launch_marks);
    app->save_export_launch_marks = NULL;
    app->save_export_launch_mark_count = 0u;
    app->save_export_launch_marked = false;
    app->save_export_launch_fresh_removed = false;
    app->save_export_launch_stale_created = false;
    app->save_export_launch_snapshot[0] = '\0';
}

/* #4495 round 7 (High 1): every refusal is past and the game is about to be started. Its
   process can write saves before the launch's result comes back (on Android it runs apart, and
   may outlive this one), so the running copy, the last confirmed copies a start of this game
   makes old, and the copies not noted yet are marked now, on disk. A launch that then never
   starts takes the marks back (player_save_export_launch_take_back); one that is cut short
   leaves them, so a copy is never called up to date after a game may have changed it. */
static void player_save_export_launch_begin(PlayerApp *app, const char *disc_id) {
    player_save_export_launch_forget(app);
    if (!disc_id || !disc_id[0]) return;
    player_save_export_mark_copies(app, disc_id, true, app, false);
    if (app->save_export_stale || !player_save_export_running_shares(app, disc_id)) return;
    bool fresh_removed = false, stale_created = false;
    app->save_export_stale = true;
    if (app->save_export_snapshot[0]) {
        (void)player_save_export_snapshot_mark(app->save_export_snapshot, &fresh_removed,
                                               &stale_created);
    }
    app->save_export_launch_marked = true;
    app->save_export_launch_fresh_removed = fresh_removed;
    app->save_export_launch_stale_created = stale_created;
    snprintf(app->save_export_launch_snapshot, sizeof(app->save_export_launch_snapshot), "%s",
             app->save_export_snapshot);
}

/* No game started: each mark the launch put on is taken back. Nothing else can mark a copy
   meanwhile, since every save change waits for the launch and for its game. */
static void player_save_export_launch_take_back(PlayerApp *app) {
    bool marked = app->save_export_launch_marked;
    const char *snapshot = app->save_export_launch_snapshot;
    for (size_t i = 0; i < app->save_export_launch_mark_count; ++i) {
        const PlayerSaveExportLaunchMark *mark = &app->save_export_launch_marks[i];
        PlayerSaveExportCopy copy;
        if (mark->reservation) {
            /* #4495 round 8 (Medium 2): a copy not noted yet gets back what it had. */
            char root[NK_MAX_PATH];
            char reserved[NK_MAX_PATH + 64];
            int n = player_save_export_root(root, sizeof(root), false)
                        ? snprintf(reserved, sizeof(reserved), "%s%c%s", root,
                                   nk_platform_path_separator(), mark->base) : -1;
            if (n <= 0 || (size_t)n >= sizeof(reserved) ||
                !player_save_export_snapshot_unmark(reserved, false, mark->fresh_removed,
                                                    mark->stale_created)) {
                fprintf(stderr, "SAVES_EXPORT: the unfinished copy %s keeps a launch's mark\n",
                        mark->base);
            }
            continue;
        }
        if (mark->created && !player_save_export_changed_clear(mark->disc)) continue;
        if (mark->base[0] &&
            player_save_export_record_load(mark->disc, &copy) == PLAYER_SAVE_EXPORT_RECORD_OK &&
            copy.stale && strcmp(copy.base, mark->base) == 0) {
            copy.stale = false;
            if (!player_save_export_record_write(mark->disc, &copy)) {
                /* It stays out of date: a warning too many, never one too few. */
                fprintf(stderr, "SAVES_EXPORT: the note of the last copy of %s keeps a launch's "
                                "mark\n", mark->disc);
            }
        }
        if (mark->base[0]) free(copy.sharers);
    }
    if (marked && app->save_export_started[0] &&
        strcmp(app->save_export_snapshot, snapshot) == 0) {
        /* A private mark that cannot be taken back stays, and the copy stays marked. */
        app->save_export_stale =
            snapshot[0] && !player_save_export_snapshot_unmark(
                               snapshot, true, app->save_export_launch_fresh_removed,
                               app->save_export_launch_stale_created);
    } else if (marked && snapshot[0]) {
        /* The copy was confirmed while the launch ran, and its record took the mark. */
        const char *base = strrchr(snapshot, nk_platform_path_separator());
        char disc[NK_MAX_DISC_ID_LEN];
        char stamp[16];
        PlayerSaveExportCopy copy;
        base = base ? base + 1 : snapshot;
        if (player_save_export_base_parse(base, disc, sizeof(disc), stamp) &&
            player_save_export_record_load(disc, &copy) == PLAYER_SAVE_EXPORT_RECORD_OK) {
            if (copy.stale && strcmp(copy.base, base) == 0) {
                copy.stale = false;
                (void)player_save_export_record_write(disc, &copy);  /* else it stays marked */
            }
            free(copy.sharers);
        }
    }
    /* #4495 round 9 (Medium 1): and the waiting results the launch marked, a result that came
       in while the launch ran with the running copy's launch mark among them. A result that was
       out of date before the launch stays so. */
    player_save_export_notices_settle_launch(app, true);
    player_save_export_launch_forget(app);
}

void player_app_save_export_launch_settled(PlayerApp *app, const char *disc_id, bool started) {
    if (!app) return;
    if (started) {
        /* The marks stay, and the run's end decides (player_app_save_export_run_ended). */
        if (disc_id && disc_id[0]) player_save_export_note_started(app, disc_id, true);
        return;
    }
    player_save_export_launch_take_back(app);
}

void player_app_save_export_run_ended(PlayerApp *app, int exit_code, bool window_ready) {
    if (!app) return;
    /* #4495 round 7 (Medium 2): Android's launcher answers once the title activity is asked
       for, and the activity can still refuse the library (126) or fail to load or enter it
       (127) before any guest code runs. Such a run never said its window was ready. */
    if ((exit_code == 126 || exit_code == 127) && !window_ready) {
        player_save_export_launch_take_back(app);
    } else {
        player_save_export_launch_forget(app);
    }
}

/* Bring In wrote the save onto the active stick (PSP/SAVEDATA/<name>). */
static bool player_bring_in_on_stick(const NkMemstickPlanUnit *unit) {
    char saves[NK_MAX_PATH];
    char real[NK_MAX_PATH];
    char target[NK_MAX_PATH * 2];
    NkMemstickPaths paths;
    char sep = nk_platform_path_separator();
    if (!memchr(unit->name, '\0', sizeof(unit->name)) || !unit->name[0] ||
        strchr(unit->name, '/') || strchr(unit->name, '\\') || strcmp(unit->name, ".") == 0 ||
        strcmp(unit->name, "..") == 0 || !nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) ||
        !nk_platform_real_path(saves, real, sizeof(real)) || !nk_memstick_layout_paths(real, &paths)) {
        return false;
    }
    int n = snprintf(target, sizeof(target), "%s%cPSP%cSAVEDATA%c%s", paths.stick, sep, sep, sep,
                     unit->name);
    return n > 0 && (size_t)n < sizeof(target) && !nk_platform_path_missing(target);
}

void player_app_note_bring_in(PlayerApp *app, int game_index, NkMemstickCollisionResult result,
                              const NkMemstickPlanUnit *unit) {
    /* N1: a brought-in save that became the active one changed this game's saves. A kept copy
       (Kept copies is not in the export) or an identical one changed nothing the copy holds. */
    if (!app || game_index < 0 || game_index >= app->game_count || !unit ||
        unit->decision == NK_MEMSTICK_PLAN_KEEP || unit->decision == NK_MEMSTICK_PLAN_DEDUPLICATE) {
        return;
    }
    /* A Bring In that failed after it put the save in place (the folder sync or its receipt
       could not be written: an I/O failure, nk_memstick_savedata_bring_in) still changed the
       active saves. A refusal before that (a conflict, a stick in use, a changed source) put
       nothing there, even when a save of that name is already on the stick. */
    if (result != NK_MEMSTICK_COLLISION_COPIED &&
        (result != NK_MEMSTICK_COLLISION_IO || !player_bring_in_on_stick(unit))) {
        return;
    }
    player_saves_note_stick_change(app, app->games[game_index].disc_id, true);
}

/* The copy's folder name and time from its snapshot name. */
static void player_save_export_copy_names(const char *base, char *folder, size_t folder_size,
                                          char *when, size_t when_size) {
    char disc[NK_MAX_DISC_ID_LEN];
    char stamp[16];
    if (!player_save_export_base_parse(base, disc, sizeof(disc), stamp)) {
        snprintf(folder, folder_size, "%s", base);
        snprintf(when, when_size, "the time of that copy");
        return;
    }
    snprintf(folder, folder_size, "%s saves %s", disc, base + strlen(disc) + 1u);
    if (!player_save_export_stamp_text(stamp, when, when_size)) snprintf(when, when_size, "%s", stamp);
}

PlayerSaveExportNote player_app_save_export_last_text(const PlayerApp *app, const char *disc_id,
                                                      char *out, size_t size) {
    PlayerSaveExportCopy copy;
    char folder[96];
    char when[24];
    if (out && size) out[0] = '\0';
    if (!app || !disc_id || !out || size == 0u || !player_save_export_record_read_app(app, disc_id, &copy)) {
        return PLAYER_SAVE_EXPORT_NOTE_NONE;
    }
    free(copy.sharers);
    player_save_export_copy_names(copy.base, folder, sizeof(folder), when, sizeof(when));
    snprintf(out, size,
             copy.stale ? NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_STALE_FORMAT)
                        : NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_FORMAT), folder, when);
    return copy.stale ? PLAYER_SAVE_EXPORT_NOTE_WARNING : PLAYER_SAVE_EXPORT_NOTE_NEUTRAL;
}

const char *player_app_save_export_status(const PlayerApp *app, const char *disc_id, char *out,
                                          size_t size) {
    if (!app || !disc_id || !out || size == 0u || app->save_export_phase == PLAYER_SAVE_EXPORT_IDLE ||
        nk_ascii_casecmp(app->save_export_disc, disc_id) != 0) {
        return NULL;
    }
    if (app->save_export_phase == PLAYER_SAVE_EXPORT_PICKING) {
        snprintf(out, size, "%s", NK_UI_STR(ADAPTER_SAVES_EXPORT_PICKING));
    } else if (app->save_export_phase == PLAYER_SAVE_EXPORT_COPYING) {
        snprintf(out, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_COPYING_FORMAT),
                 app->save_export_started[0] ? app->save_export_started : "the start of the copy");
    } else {
        snprintf(out, size, "%s", NK_UI_STR(ADAPTER_SAVES_EXPORT_PREPARING));
    }
    return out;
}

bool player_app_save_export_other(const PlayerApp *app, const char *disc_id, char *out,
                                  size_t size) {
    if (out && size) out[0] = '\0';
    if (!app || !disc_id || !out || size == 0u || app->save_export_phase == PLAYER_SAVE_EXPORT_IDLE ||
        nk_ascii_casecmp(app->save_export_disc, disc_id) == 0) {
        return false;
    }
    int other = player_app_find_game_by_disc_id(app, app->save_export_disc);
    snprintf(out, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_OTHER_FORMAT),
             other >= 0 && app->games[other].title_name[0] ? app->games[other].title_name
                                                           : app->save_export_disc);
    return true;
}

void player_app_save_export_page_closed(PlayerApp *app, const char *disc_id) {
    /* Only an export that has not started its snapshot can be dropped here; one that is
       picking or copying is the host's and ends with its own result. */
    if (app && disc_id && app->save_export_phase == PLAYER_SAVE_EXPORT_PREPARING &&
        nk_ascii_casecmp(app->save_export_disc, disc_id) == 0) {
        app->save_export_phase = PLAYER_SAVE_EXPORT_IDLE;
    }
}

bool player_save_export_stamp_text(const char *stamp, char *out, size_t size) {
    if (!out || size == 0u) return false;
    out[0] = '\0';
    if (!player_saves_stamp_ok(stamp)) return false;
    int n = snprintf(out, size, "%.4s-%.2s-%.2s %.2s:%.2s", stamp, stamp + 4, stamp + 6,
                     stamp + 9, stamp + 11);
    return n > 0 && (size_t)n < size;
}

#if defined(NK_SAVES_TEST_SEAMS)
static void (*s_save_export_test_hook)(void *ctx);
static void *s_save_export_test_ctx;

void player_saves_test_export_hook(void (*hook)(void *ctx), void *ctx) {
    s_save_export_test_hook = hook;
    s_save_export_test_ctx = ctx;
}
#endif

/* <data>/save-export as the system resolves it, so no link lies on the way to a snapshot. */
static bool player_save_export_root(char *out, size_t out_size, bool make) {
    char data[NK_MAX_PATH];
    char real_data[NK_MAX_PATH];
    char root[NK_MAX_PATH + 16];
    int n;
    if (out_size) out[0] = '\0';
    if (!nk_platform_get_path(NK_PATH_DATA, data, sizeof(data))) return false;
    if (!nk_platform_real_path(data, real_data, sizeof(real_data))) return false;
    n = snprintf(root, sizeof(root), "%s%csave-export", real_data, nk_platform_path_separator());
    if (n <= 0 || (size_t)n >= sizeof(root)) return false;
    if (make && !nk_platform_mkdir_p_private(root)) return false;
    return nk_platform_dir_exists(root) && nk_platform_real_path(root, out, out_size) &&
           strcmp(root, out) == 0;
}

static bool player_save_export_file_digest(const char *path, uint8_t out[32]) {
    unsigned char buffer[8192];
    FILE *file = nk_platform_open_regular_file(path);
    NkSha256 hash;
    size_t n;
    if (!file) return false;
    nk_sha256_init(&hash);
    while ((n = fread(buffer, 1, sizeof(buffer), file)) != 0u) {
        nk_sha256_update(&hash, buffer, n);
    }
    bool ok = !ferror(file);
    fclose(file);
    nk_sha256_finish(&hash, out);
    return ok;
}

/* These digests use the same traversal as the corresponding Back up saves ZIP writer. */
static bool player_save_export_digest(const char *path, bool folder, const char *const *paths,
                                      size_t count, uint8_t out[32]) {
    NkZipError error;
    if (paths) return nk_zip_paths_digest(path, paths, count, out, &error) == NK_ZIP_OK;
    if (folder) return nk_zip_folder_digest(path, out, &error) == NK_ZIP_OK;
    return player_save_export_file_digest(path, out);
}

static bool player_save_export_matches(const char *source, const char *copy, bool folder,
                                       const char *const *paths, size_t count,
                                       const uint8_t before[32]) {
    uint8_t a[32], b[32];
    return player_save_export_digest(source, folder, paths, count, a) &&
           player_save_export_digest(copy, folder, paths, count, b) &&
           memcmp(a, before, sizeof(a)) == 0 && memcmp(b, before, sizeof(b)) == 0;
}

/* One file or folder of the export from `from` to `to`, then compared with the live source
   again. `shown` names it in a refusal. */
static bool player_save_export_copy(const char *from, const char *to, bool folder, bool verify,
                                    const char *shown, char *error, size_t error_size) {
    char parent[NK_MAX_PATH * 2 + 128];
    uint8_t before[32];
    PlayerSavesCopy copy;
    char *cut;
    bool ok;
    memset(&copy, 0, sizeof(copy));
    if (verify && !player_save_export_digest(from, folder, NULL, 0u, before)) {
        player_saves_error(error, error_size, "Nakagawa could not read all of \"%s\". "
                           "No items were exported. Try Copy saves out again.", shown);
        return false;
    }
    snprintf(parent, sizeof(parent), "%s", to);
    cut = strrchr(parent, nk_platform_path_separator());
    if (cut) *cut = '\0';
    if (folder) {
        ok = nk_platform_mkdir_p(to) && player_saves_copy_tree(from, to, 1u, &copy);
    } else {
        ok = cut != NULL && nk_platform_mkdir_p(parent) &&
             player_saves_copy_file(from, to, &copy);
    }
    if (!ok) {
        player_saves_error(error, error_size, "\"%s\" could not be read: %s Nothing was copied "
                           "out.", shown,
                           copy.problem[0] ? copy.problem : "its copy could not be made.");
        return false;
    }
#if defined(NK_SAVES_TEST_SEAMS)
    if (s_save_export_test_hook) s_save_export_test_hook(s_save_export_test_ctx);
#endif
    if (verify && !player_save_export_matches(from, to, folder, NULL, 0u, before)) {
        player_saves_error(error, error_size, "Nakagawa could not confirm that the copy of \"%s\" "
                           "matched its source. It may have changed while copying. No items were "
                           "exported. Try Copy saves out again.", shown);
        return false;
    }
    return true;
}

/* The title's units on the READY stick, exactly the ones Back up takes (player_saves_zip_stick),
   read under the stick lock, at their paths on the stick. */
static int player_save_export_stick(PlayerApp *app, int game_index, const char *saves,
                                    bool *shared, char **sharers, bool *sharers_known,
                                    char *error, size_t error_size) {
    PlayerStick stick;
    const char **paths;
    uint8_t before[32];
    int status = 0;
    if (!player_stick_open(app, app, game_index, true, &stick, "Nothing was copied out.", NULL,
                           error, error_size)) {
        return -1;
    }
    paths = player_saves_stick_paths(&stick);
    if (stick.units.unit_count && !paths) {
        player_saves_error(error, error_size, "There was not enough memory to list the saves. "
                           "No items were exported.");
        status = -1;
    } else if (paths && !player_save_export_digest(stick.paths.stick, true, paths,
                                                    stick.units.unit_count, before)) {
        player_saves_error(error, error_size, "Nakagawa could not read all %zu save items on the "
                           "shared Memory Stick. No items were exported. Try Copy saves out again.",
                           stick.units.unit_count);
        status = -1;
    }
    for (size_t i = 0; status == 0 && i < stick.units.unit_count; ++i) {
        const NkMemstickOwnedUnit *unit = &stick.units.units[i];
        char from[NK_MAX_PATH * 2];
        char to[NK_MAX_PATH * 2];
        if (unit->owner != NK_MEMSTICK_OWNER_OWN) *shared = true;
        if (!player_stick_join(stick.paths.stick, paths[i], from, sizeof(from)) ||
            !player_stick_join(saves, paths[i], to, sizeof(to))) {
            player_saves_error(error, error_size, "The path of %s is too long. Nothing was "
                               "copied out.", unit->path);
            status = -1;
        } else if (!player_save_export_copy(from, to, unit->kind != NK_MEMSTICK_UNIT_FILE, false,
                                            unit->path, error, error_size)) {
            status = -1;
        }
    }
    if (status == 0 && paths) {
        if (player_save_export_matches(stick.paths.stick, saves, true, paths,
                                       stick.units.unit_count, before)) {
            status = 1;
        } else {
            player_saves_error(error, error_size, "Nakagawa could not confirm the copy matched "
                               "all %zu save items on the shared Memory Stick. They may have "
                               "changed while copying. No items were exported. Try Copy saves "
                               "out again.", stick.units.unit_count);
            status = -1;
        }
    }
    free(paths);
    /* N2: the other games that claim one of these units, listed now under the stick lock. */
    if (status > 0 && *shared) {
        *sharers = stick.sharers_known ? stick.sharers : NULL;
        if (stick.sharers_known) stick.sharers = NULL;
        *sharers_known = stick.sharers_known && *sharers != NULL;
    }
    player_stick_close(&stick);
    return status;
}

static bool player_save_export_backup_entry(const char *name, bool folder, void *ctx) {
    return folder || player_saves_list_one(name, ctx);
}

/* The title's backup ZIPs use the Saves page's name filter, but an incomplete listing
   must fail an export, even if the Saves page already displayed some backups. */
static int player_save_export_backups(const PlayerApp *app, int game_index, const char *backups,
                                      unsigned *count, char *error, size_t error_size) {
    char folder[NK_MAX_PATH];
    PlayerSavesListing list = {0};
    size_t skipped = 0u;
    int status = 0;
    if (!player_app_save_backup_folder(&app->games[game_index], folder, sizeof(folder))) {
        player_saves_error(error, error_size, "The game's backup folder could not be found. "
                           "No items were exported.");
        return -1;
    }
    if (nk_platform_path_missing(folder)) return 0;
    list.disc_id = app->games[game_index].disc_id;
    list.folder = folder;
    if (!nk_platform_list_dir_counted(folder, player_save_export_backup_entry, &list, &skipped) ||
        skipped != 0u) {
        player_saves_error(error, error_size, "Nakagawa could not list the backups in full. "
                           "No items were exported. Try Copy saves out again.");
        return -1;
    }
    if (list.total == 0u) return 0;
    if (list.total > SIZE_MAX / sizeof(*list.out) ||
        !(list.out = calloc(list.total, sizeof(*list.out)))) {
        player_saves_error(error, error_size, "There was not enough memory to list the backups. "
                           "Nothing was copied out.");
        return -1;
    }
    list.cap = list.total;
    list.total = 0u;
    if (!nk_platform_list_dir_counted(folder, player_save_export_backup_entry, &list, &skipped) ||
        skipped != 0u || list.total != list.cap || list.total != list.count) {
        player_saves_error(error, error_size, "The backups changed while Nakagawa listed them. "
                           "Nothing was copied out. Try Copy saves out again.");
        status = -1;
    }
    for (size_t i = 0; status == 0 && i < list.count; ++i) {
        char to[NK_MAX_PATH * 2];
        int n = snprintf(to, sizeof(to), "%s%c%s", backups, nk_platform_path_separator(),
                         list.out[i].name);
        if (n <= 0 || (size_t)n >= sizeof(to)) {
            player_saves_error(error, error_size, "The path of %s is too long. Nothing was copied "
                               "out.", list.out[i].name);
            status = -1;
        } else if (!player_save_export_copy(list.out[i].path, to, false, true, list.out[i].name,
                                            error, error_size)) {
            status = -1;
        } else {
            ++*count;
        }
    }
    free(list.out);
    return status < 0 ? -1 : (*count > 0u ? 1 : 0);
}

static unsigned player_save_export_count_folders(const char *saves) {
    char savedata[NK_MAX_PATH * 2];
    PlayerSavesFolderList list;
    size_t skipped = 0u;
    unsigned count = 0u;
    char sep = nk_platform_path_separator();
    snprintf(savedata, sizeof(savedata), "%s%cPSP%cSAVEDATA", saves, sep, sep);
    memset(&list, 0, sizeof(list));
    if (nk_platform_dir_exists(savedata) &&
        nk_platform_list_dir_counted(savedata, player_saves_list_add, &list, &skipped)) {
        for (size_t i = 0; i < list.count; ++i) count += list.items[i].folder ? 1u : 0u;
    }
    for (size_t i = 0; i < list.count; ++i) free(list.items[i].name);
    free(list.items);
    return count;
}

PlayerSavesResult player_app_save_export_prepare(PlayerApp *app, int game_index,
                                                 const char *stamp, char *snapshot,
                                                 size_t snapshot_size, char *name,
                                                 size_t name_size, PlayerSaveExportCounts *counts,
                                                 char *error, size_t error_size) {
    char root[NK_MAX_PATH];
    char reservation[NK_MAX_PATH + 16];
    char saves[NK_MAX_PATH + 96];
    char backups[NK_MAX_PATH + 96];
    char sep = nk_platform_path_separator();
    const char *blocker = player_app_saves_blocker(app, game_index);
    const char *code = NULL;
    PlayerSavesPlace place;
    const GameRecord *game;
    unsigned backup_count = 0u;
    bool shared = false;
    char *sharers = NULL;
    bool sharers_known = false;
    unsigned char nonce[8];
    char suffix[sizeof(nonce) * 2u + 1u];
    int got_saves;
    int got_backups;
    int n;
    if (error && error_size) error[0] = '\0';
    if (snapshot && snapshot_size) snapshot[0] = '\0';
    if (name && name_size) name[0] = '\0';
    if (counts) memset(counts, 0, sizeof(*counts));
    if (!snapshot || !snapshot_size || !name || !name_size) {
        player_saves_error(error, error_size, "Nothing was copied out.");
        return PLAYER_SAVES_FAILED;
    }
    if (blocker) {
        player_saves_error(error, error_size, "%s Nothing was copied out.", blocker);
        return PLAYER_SAVES_FAILED;
    }
    game = &app->games[game_index];
    if (!player_saves_stamp_ok(stamp) || !nk_platform_random_bytes(nonce, sizeof(nonce)) ||
        !player_save_export_root(root, sizeof(root), true)) {
        player_saves_error(error, error_size, "Couldn't make a temporary copy on this device. "
                           "No saves were exported.");
        return PLAYER_SAVES_FAILED;
    }
    place = player_app_saves_place(&code);
    if (place != PLAYER_SAVES_OLD_FOLDER && place != PLAYER_SAVES_SHARED_STICK) {
        player_saves_place_refusal(place, code, "Nothing was copied out.", error, error_size);
        return PLAYER_SAVES_FAILED;
    }
    for (size_t i = 0; i < sizeof(nonce); ++i) {
        snprintf(suffix + i * 2u, 3u, "%02x", (unsigned)nonce[i]);
    }
    /* Reserve the per-request name exclusively before creating the directory. Never sweep
       the staging root: another request may still be reading its own snapshot. */
    n = snprintf(snapshot, snapshot_size, "%s%c%s-%s-%s", root, sep, game->disc_id, stamp, suffix);
    int r = n > 0 && (size_t)n < snapshot_size
                ? snprintf(reservation, sizeof(reservation), "%s.reserve", snapshot) : -1;
    FILE *reserved = r > 0 && (size_t)r < sizeof(reservation)
                         ? nk_platform_fopen_private(reservation, "wbx") : NULL;
    bool made = false;
    if (reserved) {
        fclose(reserved);
        made = nk_platform_path_missing(snapshot) && nk_platform_mkdir_p_private(snapshot);
        if (!made) (void)nk_remove_utf8(reservation);
    }
    if (!made) {
        snapshot[0] = '\0';
        player_saves_error(error, error_size, "Couldn't make a temporary copy on this device. "
                           "No saves were exported.");
        return PLAYER_SAVES_FAILED;
    }
    /* #4495 round 8: its place in the order of copies, and its proof of being up to date,
       before the snapshot is taken. Without the proof, a start after an abrupt stop calls the
       copy out of date. */
    player_save_export_order_take(root, snapshot);
    {
        char fresh[NK_MAX_PATH + 16];
        if (!player_save_export_side(snapshot, ".fresh", fresh, sizeof(fresh)) ||
            !player_save_export_touch(fresh)) {
            fprintf(stderr, "SAVES_EXPORT: %s could not be marked up to date\n", snapshot);
        }
    }
    snprintf(saves, sizeof(saves), "%s%cSaves", snapshot, sep);
    snprintf(backups, sizeof(backups), "%s%cBackups", snapshot, sep);
    if (place == PLAYER_SAVES_SHARED_STICK) {
        got_saves = player_save_export_stick(app, game_index, saves, &shared, &sharers,
                                             &sharers_known, error, error_size);
    } else {
        /* Back up takes the whole save folder (player_saves_zip); so does the copy. */
        char folder[NK_MAX_PATH];
        if (!player_app_save_folder(game, folder, sizeof(folder))) {
            player_saves_error(error, error_size, "The save folder could not be found. Nothing "
                               "was copied out.");
            got_saves = -1;
        } else if (nk_platform_path_missing(folder)) {
            got_saves = 0;
        } else if (!nk_platform_dir_exists(folder)) {
            player_saves_error(error, error_size, "Couldn't inspect this game's save folder. "
                               "No saves or backups were exported.");
            got_saves = -1;
        } else if (!player_saves_folder_has_entries(folder)) {
            got_saves = 0;
        } else {
            got_saves = player_save_export_copy(folder, saves, true, true, game->disc_id, error,
                                                error_size) ? 1 : -1;
        }
    }
    got_backups = got_saves < 0 ? 0 : player_save_export_backups(app, game_index, backups,
                                                                 &backup_count, error,
                                                                 error_size);
    if (got_saves < 0 || got_backups < 0 || (got_saves == 0 && got_backups == 0)) {
        free(sharers);
        (void)player_app_save_export_discard(snapshot);
        snapshot[0] = '\0';
        return got_saves < 0 || got_backups < 0 ? PLAYER_SAVES_FAILED : PLAYER_SAVES_NOTHING;
    }
    /* N2: beside the snapshot (never in it: the host copies the snapshot's children), the
       other games that claim one of its shared saves, so only their starts mark it. */
    bool sharers_written = true;
    if (got_saves > 0 && shared) {
        char path[NK_MAX_PATH + 16];
        int p = snprintf(path, sizeof(path), "%s.sharers", snapshot);
        FILE *file = p > 0 && (size_t)p < sizeof(path) ? nk_platform_fopen_private(path, "wbx")
                                                       : NULL;
        sharers_written = file != NULL &&
                          player_save_export_share_write(file, sharers_known
                                                                   ? PLAYER_SAVE_EXPORT_SHARE_LISTED
                                                                   : PLAYER_SAVE_EXPORT_SHARE_UNKNOWN,
                                                         sharers);
        if (file) sharers_written = fclose(file) == 0 && sharers_written;
    }
    free(sharers);
    n = snprintf(name, name_size, "%s saves %s-%s", game->disc_id, stamp, suffix);
    if (!sharers_written || n <= 0 || (size_t)n >= name_size) {
        (void)player_app_save_export_discard(snapshot);
        snapshot[0] = '\0';
        name[0] = '\0';
        player_saves_error(error, error_size,
                           sharers_written ? "Nothing was copied out."
                                           : "Couldn't make a temporary copy on this device. No "
                                             "saves were exported.");
        return PLAYER_SAVES_FAILED;
    }
    if (counts) {
        counts->saves = got_saves > 0 ? player_save_export_count_folders(saves) : 0u;
        counts->backups = backup_count;
        counts->has_saves = got_saves > 0;
        counts->shared = got_saves > 0 && shared;
    }
    player_dev_log_add(app, "saves", "made %s for an export", snapshot);
    return PLAYER_SAVES_DONE;
}

bool player_app_save_export_discard(const char *snapshot) {
    char root[NK_MAX_PATH];
    char real[NK_MAX_PATH];
    char reservation[NK_MAX_PATH + 16];
    const char *last;
    size_t length;
    size_t root_length;
    if (!snapshot || !snapshot[0] || !player_save_export_root(root, sizeof(root), false)) {
        return false;
    }
    length = strlen(snapshot);
    root_length = strlen(root);
    /* Exactly one new name under the resolved root, with no trailing separator... */
    if (snapshot[length - 1] == '/' || snapshot[length - 1] == '\\' ||
        length <= root_length + 1u || !player_path_within(snapshot, root)) {
        return false;
    }
    last = snapshot + root_length + 1u;
    if (strchr(last, '/') || strchr(last, '\\') || strcmp(last, ".") == 0 ||
        strcmp(last, "..") == 0) {
        return false;
    }
    /* ...that resolves to itself, so no component is a link or a junction. */
    if (!nk_platform_dir_exists(snapshot) || !nk_platform_real_path(snapshot, real, sizeof(real)) ||
        strlen(real) != length) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        if (!nk_platform_path_chars_equal(real[i], snapshot[i])) return false;
    }
    int n = snprintf(reservation, sizeof(reservation), "%s.reserve", snapshot);
    FILE *reserved = n > 0 && (size_t)n < sizeof(reservation)
                         ? nk_platform_open_regular_file(reservation) : NULL;
    if (!reserved) return false;
    fclose(reserved);
    if (!nk_platform_remove_tree(snapshot, NULL)) return false;
    /* The host's commit receipt beside the snapshot, when it wrote one, then the snapshot's
       own marks, the proof of being up to date before the out-of-date mark. */
    char committed[NK_MAX_PATH + 16];
    static const char *const sides[] = {".committed", ".fresh", ".stale", ".sharers", ".order"};
    for (size_t i = 0; i < sizeof(sides) / sizeof(sides[0]); ++i) {
        n = snprintf(committed, sizeof(committed), "%s%s", snapshot, sides[i]);
        if (n > 0 && (size_t)n < sizeof(committed) && nk_platform_file_exists(committed) &&
            nk_remove_utf8(committed) != 0) {
            return false;
        }
    }
    return nk_remove_utf8(reservation) == 0;
}

/* How a notice is worded when its game's Saves page shows it. A confirmed copy, and the last
   one an attempt leaves in place, are described as their record says then, so a start or a
   change after the result came in still shows (#4495 round 6). */
typedef enum {
    PLAYER_SAVE_EXPORT_NOTICE_TEXT = 0,  /* the text as it was given */
    PLAYER_SAVE_EXPORT_NOTICE_RESULT,    /* an attempt's result, then the last checked copy */
    PLAYER_SAVE_EXPORT_NOTICE_DONE,      /* this request's confirmed copy */
    PLAYER_SAVE_EXPORT_NOTICE_RECOVERED  /* a copy confirmed before Nakagawa closed */
} PlayerSaveExportNoticeForm;

typedef struct PlayerSaveExportNotice {
    struct PlayerSaveExportNotice *next;
    char disc_id[NK_MAX_DISC_ID_LEN];
    char text[PLAYER_SAVE_EXPORT_REPLY_MAX + 512];
    PlayerSaveExportNote kind;
    PlayerSaveExportNoticeForm form;
    /* DONE and RECOVERED: the copy, whether its record was kept, and whether it was out of
       date when the result came in. */
    char base[NK_MAX_DISC_ID_LEN + 40];
    bool recorded;
    bool stale;
    /* #4495 round 9 (Medium 1): stale only because of the launch now pending, which takes it
       back if its game never starts (player_save_export_launch_take_back). */
    bool launch_marked;
    /* Round 9 (Low 1): RECOVERED, not noted because the copy noted already is known newer. */
    bool older;
    bool shared;  /* it holds shared saves: any game's start can make it old (not recorded) */
    unsigned files;
    char where[256];
    char started[24];
} PlayerSaveExportNotice;

/* #4495 round 7 (Medium 1): a confirmed copy Nakagawa could not note has no record to mark, so
   its waiting result is marked here when a change or start makes it old. */
static void player_save_export_mark_notices(PlayerApp *app, const char *disc_id, bool started,
                                            bool by_launch) {
    for (PlayerSaveExportNotice *notice = app->save_export_notices; notice; notice = notice->next) {
        if (notice->form != PLAYER_SAVE_EXPORT_NOTICE_DONE &&
            notice->form != PLAYER_SAVE_EXPORT_NOTICE_RECOVERED) {
            continue;
        }
        /* #4495 round 8 (High 3): a recorded copy of the changed game is marked here too, so
           its result is out of date even when its record could not be found or marked. Its
           record alone decides for the other games that share its saves. */
        if (nk_ascii_casecmp(notice->disc_id, disc_id) == 0 ||
            (!notice->recorded && started && notice->shared)) {
            /* Round 9 (Medium 1): what a launch turned, it can take back. */
            if (by_launch && !notice->stale) notice->launch_marked = true;
            notice->stale = true;
        }
    }
}

/* A launch is over or takes its marks back: no notice is the launch's any more. */
static void player_save_export_notices_settle_launch(PlayerApp *app, bool take_back) {
    for (PlayerSaveExportNotice *notice = app->save_export_notices; notice; notice = notice->next) {
        if (notice->launch_marked && take_back) notice->stale = false;
        notice->launch_marked = false;
    }
}

static PlayerSaveExportNotice **player_save_export_notice_slot(PlayerApp *app, const char *disc_id) {
    PlayerSaveExportNotice **slot = &app->save_export_notices;
    while (*slot && nk_ascii_casecmp((*slot)->disc_id, disc_id) != 0) slot = &(*slot)->next;
    return slot;
}

/* disc_id's notice, emptied (a later one for the same disc replaces it), or NULL. */
static PlayerSaveExportNotice *player_save_export_notice_put(PlayerApp *app, const char *disc_id) {
    PlayerSaveExportNotice **slot = player_save_export_notice_slot(app, disc_id);
    if (!*slot) *slot = calloc(1u, sizeof(**slot));
    PlayerSaveExportNotice *notice = *slot;
    if (!notice) return NULL;
    PlayerSaveExportNotice *next = notice->next;
    memset(notice, 0, sizeof(*notice));
    notice->next = next;
    snprintf(notice->disc_id, sizeof(notice->disc_id), "%s", disc_id);
    return notice;
}

void player_app_save_export_notice(PlayerApp *app, const char *disc_id,
                                   PlayerSaveExportNote kind, const char *text) {
    if (!app || !disc_id || !disc_id[0] || !text || !text[0]) return;
    PlayerSaveExportNotice *notice = player_save_export_notice_put(app, disc_id);
    if (!notice) {
        fprintf(stderr, "SAVES_EXPORT: could not keep the notice for %s: %s\n", disc_id, text);
        return;
    }
    snprintf(notice->text, sizeof(notice->text), "%s", text);
    notice->kind = kind;
}

void player_app_save_export_failed(PlayerApp *app, const char *disc_id, PlayerSaveExportNote kind,
                                   const char *text) {
    if (!app || !disc_id || !disc_id[0] || !text || !text[0]) return;
    PlayerSaveExportNotice *notice = player_save_export_notice_put(app, disc_id);
    if (!notice) {
        fprintf(stderr, "SAVES_EXPORT: could not keep the notice for %s: %s\n", disc_id, text);
        return;
    }
    /* #4495 round 7 (Low 2): worded like a host's failed result, with the last checked copy. */
    notice->form = PLAYER_SAVE_EXPORT_NOTICE_RESULT;
    snprintf(notice->text, sizeof(notice->text), "%s", text);
    notice->kind = kind;
}

/* Whether a confirmed copy is out of date now: as its record says. A copy whose record is gone
   or was replaced (a record that could not take a mark is removed) counts as out of date; one
   that was never recorded keeps what was known when its result came in. */
static bool player_save_export_copy_stale(const PlayerApp *app,
                                          const PlayerSaveExportNotice *notice) {
    PlayerSaveExportCopy copy;
    if (!notice->recorded || notice->stale) return notice->stale;
    if (!player_save_export_record_read_app(app, notice->disc_id, &copy)) return true;
    bool stale = strcmp(copy.base, notice->base) != 0 || copy.stale;
    free(copy.sharers);
    return stale;
}

/* The notice's words now, in out (size bytes), and its kind. */
static PlayerSaveExportNote player_save_export_notice_words(const PlayerApp *app,
                                                            const PlayerSaveExportNotice *notice,
                                                            char *out, size_t size) {
    char folder[96];
    char when[24];
    PlayerSaveExportNote kind = notice->kind;
    size_t used;
    out[0] = '\0';
    switch (notice->form) {
    case PLAYER_SAVE_EXPORT_NOTICE_DONE: {
        bool stale = player_save_export_copy_stale(app, notice);
        char unchanged[160];
        /* #4495 round 7 (Medium 1): with no record, nothing later can say whether the original
           saves are still there, so the text says only what the copy itself did. */
        snprintf(unchanged, sizeof(unchanged), " %s", NK_UI_STR(ADAPTER_SAVES_EXPORT_UNCHANGED));
        snprintf(out, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_DONE_FORMAT), notice->files,
                 notice->files == 1u ? "" : "s", notice->where,
                 notice->started[0] ? notice->started : "the start of the copy",
                 stale ? NK_UI_STR(ADAPTER_SAVES_EXPORT_DONE_STALE)
                       : notice->recorded ? NK_UI_STR(ADAPTER_SAVES_EXPORT_DONE_FRESH) : unchanged);
        kind = PLAYER_SAVE_EXPORT_NOTE_DONE;
        /* A copy with no note cannot be marked later. Out of date already, its text says to
           copy again; up to date, it says that no later warning will come. */
        if (!notice->recorded && !stale) {
            used = strlen(out);
            if (used < size) {
                snprintf(out + used, size - used, "%s",
                         NK_UI_STR(ADAPTER_SAVES_EXPORT_NOT_RECORDED));
            }
            kind = PLAYER_SAVE_EXPORT_NOTE_WARNING;
        }
        return kind;
    }
    case PLAYER_SAVE_EXPORT_NOTICE_RECOVERED: {
        PlayerSaveExportCopy last;
        bool stale = player_save_export_copy_stale(app, notice);
        memset(&last, 0, sizeof(last));
        player_save_export_copy_names(notice->base, folder, sizeof(folder), when, sizeof(when));
        /* #4495 round 8 (Low 3): a copy found at the start that did not become the last
           checked copy (another one is noted, or the note could not be read) is never called
           the last one: both are named, and this one is treated as out of date. */
        if (notice->recorded && !player_save_export_record_read_app(app, notice->disc_id, &last)) {
            snprintf(out, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_COMMITTED_OTHER_FORMAT), folder,
                     when);
            used = strlen(out);
            if (used < size) {
                snprintf(out + used, size - used, "%s",
                         NK_UI_STR(ADAPTER_SAVES_EXPORT_COMMITTED_UNREADABLE));
            }
            return PLAYER_SAVE_EXPORT_NOTE_WARNING;
        }
        if (notice->recorded && strcmp(last.base, notice->base) != 0) {
            char last_folder[96], last_when[24];
            free(last.sharers);
            player_save_export_copy_names(last.base, last_folder, sizeof(last_folder), last_when,
                                          sizeof(last_when));
            /* Round 9 (Low 1): "could not tell" only when the order was not known. */
            snprintf(out, size,
                     notice->older ? NK_UI_STR(ADAPTER_SAVES_EXPORT_COMMITTED_OLDER_FORMAT)
                                   : NK_UI_STR(ADAPTER_SAVES_EXPORT_COMMITTED_OTHER_FORMAT),
                     folder, when);
            used = strlen(out);
            if (used < size) {
                snprintf(out + used, size - used,
                         last.stale ? NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_SHORT_STALE_FORMAT)
                                    : NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_SHORT_FORMAT),
                         last_when);
            }
            return PLAYER_SAVE_EXPORT_NOTE_WARNING;
        }
        if (notice->recorded) free(last.sharers);
        snprintf(out, size,
                 stale ? NK_UI_STR(ADAPTER_SAVES_EXPORT_COMMITTED_STALE_FORMAT)
                       : NK_UI_STR(ADAPTER_SAVES_EXPORT_COMMITTED_FORMAT), folder, when);
        if (!notice->recorded && !stale) {
            /* As for a result: a copy with no note cannot be marked later. */
            used = strlen(out);
            if (used < size) {
                snprintf(out + used, size - used, "%s",
                         NK_UI_STR(ADAPTER_SAVES_EXPORT_NOT_RECORDED));
            }
            return PLAYER_SAVE_EXPORT_NOTE_WARNING;
        }
        /* Its text already says to copy again if anything was played since then. */
        return stale ? PLAYER_SAVE_EXPORT_NOTE_WARNING : PLAYER_SAVE_EXPORT_NOTE_DONE;
    }
    case PLAYER_SAVE_EXPORT_NOTICE_RESULT: {
        PlayerSaveExportCopy copy;
        snprintf(out, size, "%s", notice->text);
        if (!player_save_export_record_read_app(app, notice->disc_id, &copy)) {
            return out[0] ? kind : PLAYER_SAVE_EXPORT_NOTE_NONE;
        }
        free(copy.sharers);
        player_save_export_copy_names(copy.base, folder, sizeof(folder), when, sizeof(when));
        used = strlen(out);
        if (used == 0u) {
            /* Cancelled: nothing but the copy the player already has. */
            snprintf(out, size,
                     copy.stale ? NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_STALE_FORMAT)
                                : NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_FORMAT), folder, when);
            kind = copy.stale ? PLAYER_SAVE_EXPORT_NOTE_WARNING : PLAYER_SAVE_EXPORT_NOTE_NEUTRAL;
        } else if (used < size) {
            /* After the attempt's own words, kept short: the copy by its time. */
            snprintf(out + used, size - used,
                     copy.stale ? NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_SHORT_STALE_FORMAT)
                                : NK_UI_STR(ADAPTER_SAVES_EXPORT_LAST_SHORT_FORMAT), when);
        }
        return out[0] ? kind : PLAYER_SAVE_EXPORT_NOTE_NONE;
    }
    case PLAYER_SAVE_EXPORT_NOTICE_TEXT:
    default:
        break;
    }
    snprintf(out, size, "%s", notice->text);
    return kind;
}

PlayerSaveExportNote player_app_take_save_export_notice(PlayerApp *app, const char *disc_id,
                                                        char *text, size_t size) {
    PlayerSaveExportNote kind;
    char words[2048];
    if (text && size) text[0] = '\0';
    if (!app || !disc_id || !disc_id[0]) return PLAYER_SAVE_EXPORT_NOTE_NONE;
    PlayerSaveExportNotice **slot = player_save_export_notice_slot(app, disc_id);
    PlayerSaveExportNotice *notice = *slot;
    if (!notice) return PLAYER_SAVE_EXPORT_NOTE_NONE;
    kind = player_save_export_notice_words(app, notice, words, sizeof(words));
    if (text && size) snprintf(text, size, "%s", words);
    *slot = notice->next;
    free(notice);
    return kind;
}

/* The running copy becomes disc_id's last confirmed copy. A copy that cannot be recorded
   leaves no record behind: an older one would describe a copy that is no longer the last. */
static bool player_save_export_promote(PlayerApp *app, const char *disc_id, char *base_out,
                                       size_t base_size) {
    PlayerSaveExportCopy copy;
    PlayerSaveExportCopy listed;
    char disc[NK_MAX_DISC_ID_LEN];
    char stamp[16];
    char path[NK_MAX_PATH + 64];
    const char *snapshot = app->save_export_snapshot;
    const char *base = strrchr(snapshot, nk_platform_path_separator());
    bool ok = false;
    base = base ? base + 1 : snapshot;
    memset(&copy, 0, sizeof(copy));
    if (base_size) base_out[0] = '\0';
    if (strlen(base) < sizeof(copy.base) &&
        player_save_export_base_parse(base, disc, sizeof(disc), stamp) &&
        nk_ascii_casecmp(disc, disc_id) == 0) {
        memcpy(copy.base, base, strlen(base) + 1u);
        snprintf(base_out, base_size, "%s", copy.base);
        copy.stale = app->save_export_stale;
        copy.order = player_save_export_order_read(snapshot);
        copy.share = PLAYER_SAVE_EXPORT_SHARE_OWN;
        if (app->save_export_shared) {
            copy.share = PLAYER_SAVE_EXPORT_SHARE_UNKNOWN;
            if (player_save_export_sharers_read(snapshot, &listed) &&
                listed.share != PLAYER_SAVE_EXPORT_SHARE_OWN) {
                copy.share = listed.share;
                copy.sharers = listed.sharers;
            } else {
                free(listed.sharers);
            }
        }
        ok = player_save_export_record_replace(app, disc_id, &copy);
        free(copy.sharers);
    }
    if (!ok && player_save_export_record_path(disc_id, false, path, sizeof(path)) &&
        !nk_platform_path_missing(path) && nk_remove_utf8(path) != 0) {
        fprintf(stderr, "SAVES_EXPORT: the note of an older copy of %s could not be removed\n",
                disc_id);
    }
    return ok;
}

void player_app_save_export_finish(PlayerApp *app, const char *disc_id,
                                   const PlayerSaveExportReport *result) {
    PlayerSaveExportReport report;
    PlayerSaveExportCopy copy;
    PlayerSaveExportNotice *notice = NULL;
    bool wanted = true;
    char text[PLAYER_SAVE_EXPORT_REPLY_MAX + 512];
    char words[2048];
    if (!app || !disc_id || !disc_id[0] || !result) return;
    report = *result;
    report.stale = app->save_export_stale;
    if (report.outcome == PLAYER_SAVE_EXPORT_DONE) {
        char base[NK_MAX_DISC_ID_LEN + 40];
        bool recorded = player_save_export_promote(app, disc_id, base, sizeof(base));
        notice = player_save_export_notice_put(app, disc_id);
        if (notice) {
            notice->form = PLAYER_SAVE_EXPORT_NOTICE_DONE;
            notice->kind = PLAYER_SAVE_EXPORT_NOTE_DONE;
            snprintf(notice->base, sizeof(notice->base), "%s", base);
            notice->recorded = recorded;
            notice->stale = report.stale;
            /* #4495 round 9 (Medium 1): out of date only by the pending launch's mark on the
               running copy, which that launch takes back if its game never starts. */
            notice->launch_marked = report.stale && app->save_export_launch_marked &&
                                    strcmp(app->save_export_launch_snapshot,
                                           app->save_export_snapshot) == 0;
            notice->shared = app->save_export_shared;
            notice->files = report.files;
            snprintf(notice->where, sizeof(notice->where), "%s", report.where);
            snprintf(notice->started, sizeof(notice->started), "%s", report.started);
        }
    } else {
        PlayerSaveExportNote kind = player_save_export_message(&report, text, sizeof(text));
        bool last = player_save_export_record_read(disc_id, &copy);
        free(copy.sharers);
        /* A cancelled picker says nothing unless there is a last copy to describe. */
        wanted = text[0] || last;
        notice = wanted ? player_save_export_notice_put(app, disc_id) : NULL;
        if (notice) {
            notice->form = PLAYER_SAVE_EXPORT_NOTICE_RESULT;
            notice->kind = kind;
            snprintf(notice->text, sizeof(notice->text), "%s", text);
        }
    }
    if (notice && player_save_export_notice_words(app, notice, words, sizeof(words)) !=
                      PLAYER_SAVE_EXPORT_NOTE_NONE) {
        fprintf(stderr, "SAVES_EXPORT %s: %s\n", disc_id, words);
    } else if (!notice && wanted) {
        fprintf(stderr, "SAVES_EXPORT: could not keep the result for %s\n", disc_id);
    }
    app->save_export_started[0] = '\0';
    app->save_export_stale = false;
    app->save_export_shared = false;
    app->save_export_snapshot[0] = '\0';
}

void player_app_clear_save_export_notices(PlayerApp *app) {
    /* At shutdown also what the last launch marked: its marks stay. */
    free(app->save_export_launch_marks);
    app->save_export_launch_marks = NULL;
    app->save_export_launch_mark_count = 0u;
    free(app->save_export_unmarked);
    app->save_export_unmarked = NULL;
    app->save_export_unmarked_count = 0u;
    while (app->save_export_notices) {
        PlayerSaveExportNotice *notice = app->save_export_notices;
        app->save_export_notices = notice->next;
        free(notice);
    }
}

typedef struct {
    PlayerApp *app;
    const char *root;
    unsigned inspected, attempts;
} PlayerSaveExportRecovery;

static bool player_save_export_recover_one(const char *name, bool folder, void *opaque) {
    static const char suffix[] = ".reserve";
    PlayerSaveExportRecovery *recovery = opaque;
    char disc[NK_MAX_DISC_ID_LEN], stamp[16];
    char snapshot[NK_MAX_PATH], reservation[NK_MAX_PATH + 16];
    size_t n = strlen(name);
    const size_t tail = 1u + 15u + 1u + 16u + sizeof(suffix) - 1u;
    char sep = nk_platform_path_separator();
    int a, b;

    /* Limit work at startup; only the app's reserved names are candidates. An ordinary
       launch never scans or deletes anything in the chosen destination. */
    if (recovery->inspected++ >= 64u || recovery->attempts >= 8u) return false;
    if (folder || n <= tail || n - tail >= sizeof(disc) ||
        strcmp(name + n - (sizeof(suffix) - 1u), suffix) != 0) return true;
    size_t disc_len = n - tail;
    memcpy(disc, name, disc_len);
    disc[disc_len] = '\0';
    memcpy(stamp, name + disc_len + 1u, sizeof(stamp) - 1u);
    stamp[sizeof(stamp) - 1u] = '\0';
    if (name[disc_len] != '-' || name[disc_len + 16u] != '-' ||
        !player_removal_disc_id_ok(disc) || !player_saves_stamp_ok(stamp)) return true;
    for (size_t i = disc_len + 17u; i < disc_len + 33u; ++i) {
        if (!strchr("0123456789abcdef", name[i])) return true;
    }
    a = snprintf(snapshot, sizeof(snapshot), "%s%c%.*s", recovery->root, sep,
                 (int)(n - (sizeof(suffix) - 1u)), name);
    b = snprintf(reservation, sizeof(reservation), "%s%c%s", recovery->root, sep, name);
    if (a <= 0 || (size_t)a >= sizeof(snapshot) || b <= 0 || (size_t)b >= sizeof(reservation)) return true;
    FILE *file = nk_platform_open_regular_file(reservation);
    if (!file) return true;
    bool empty = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!empty) return true;

    ++recovery->attempts;
    /* The export folder's own name: "<disc> saves <stamp>-<hex>" (player_app_save_export_prepare). */
    char export_folder[96], committed[NK_MAX_PATH + 16], stale_mark[NK_MAX_PATH + 16], note[640];
    snprintf(export_folder, sizeof(export_folder), "%s saves %.*s", disc, 32, name + disc_len + 1u);
    int c = snprintf(committed, sizeof(committed), "%s.committed", snapshot);
    /* The host writes this only after the marker was removed and the final listing checked. */
    bool was_committed = c > 0 && (size_t)c < sizeof(committed) &&
                         nk_platform_file_exists(committed);
    /* N3: the out-of-date mark the player wrote while this copy ran, beside the receipt, or
       (#4495 round 8, High 2) a missing proof of being up to date: a mark that could not be
       written still removed that proof, so a failed write never reads as no change. */
    bool was_stale = player_save_export_snapshot_stale(snapshot);
    /* A committed copy is a confirmed one: it becomes the disc's last copy, with its mark and
       the list of games that share its saves, before the files beside it go. */
    bool recorded = false;
    bool shared = false;
    bool older = false;
    if (was_committed) {
        PlayerSaveExportCopy copy;
        char sharers[NK_MAX_PATH + 16];
        int l = snprintf(sharers, sizeof(sharers), "%s.sharers", snapshot);
        memset(&copy, 0, sizeof(copy));
        if (l > 0 && (size_t)l < sizeof(sharers) && nk_platform_path_missing(sharers)) {
            copy.share = PLAYER_SAVE_EXPORT_SHARE_OWN;
        } else if (!player_save_export_sharers_read(snapshot, &copy)) {
            copy.share = PLAYER_SAVE_EXPORT_SHARE_UNKNOWN;
        }
        copy.stale = was_stale;
        copy.order = player_save_export_order_read(snapshot);
        snprintf(copy.base, sizeof(copy.base), "%.*s", (int)(n - (sizeof(suffix) - 1u)), name);
        shared = copy.share != PLAYER_SAVE_EXPORT_SHARE_OWN;
        /* #4495 rounds 7 and 8 (High 3, Medium 1): only a copy known to be newer than the
           disc's last confirmed one replaces it, so a copy found late never hides a newer one
           or its mark. Newer is the private order the snapshots were reserved in, never the
           local clock, which can be set back. A record whose order is not known, or that
           cannot be read, stays as it is: both copies are kept, and this copy's notice says
           another copy is noted as the last one. Changes after this copy's snapshot marked it
           while it waited (player_save_export_mark_reservations). */
        PlayerSaveExportCopy last;
        PlayerSaveExportRecordState state = player_save_export_record_load(disc, &last);
        if (state == PLAYER_SAVE_EXPORT_RECORD_OK && strcmp(last.base, copy.base) == 0) {
            /* This same copy again: it keeps every mark either has. */
            copy.stale = copy.stale || last.stale;
            if (!copy.order) copy.order = last.order;
            recorded = player_save_export_record_write(disc, &copy);
        } else if (state == PLAYER_SAVE_EXPORT_RECORD_NONE ||
                   (state == PLAYER_SAVE_EXPORT_RECORD_OK && copy.order && last.order &&
                    copy.order > last.order)) {
            recorded = player_save_export_record_replace(recovery->app, disc, &copy);
        } else {
            /* The notice reads the record and finds another copy there; round 9 (Low 1): it
               says whether that one is known to be newer or Nakagawa could not tell. */
            recorded = true;
            older = state == PLAYER_SAVE_EXPORT_RECORD_OK && copy.order && last.order &&
                    copy.order < last.order;
        }
        free(last.sharers);
        free(copy.sharers);
    }
    bool cleared = nk_platform_path_missing(snapshot) ? nk_remove_utf8(reservation) == 0
                                                      : player_app_save_export_discard(snapshot);
    if (was_committed && !nk_platform_path_missing(committed)) (void)nk_remove_utf8(committed);
    {
        static const char *const sides[] = {".fresh", ".stale", ".sharers", ".order"};
        for (size_t i = 0; i < sizeof(sides) / sizeof(sides[0]); ++i) {
            if (player_save_export_side(snapshot, sides[i], stale_mark, sizeof(stale_mark)) &&
                !nk_platform_path_missing(stale_mark)) {
                (void)nk_remove_utf8(stale_mark);
            }
        }
    }
    if (!cleared) fprintf(stderr, "SAVES_EXPORT: interrupted snapshot could not be removed for %s\n", disc);
    if (!was_committed) {
        snprintf(note, sizeof(note), NK_UI_STR(ADAPTER_SAVES_EXPORT_INTERRUPTED_FORMAT), export_folder);
        player_app_save_export_notice(recovery->app, disc, PLAYER_SAVE_EXPORT_NOTE_WARNING, note);
    } else {
        PlayerSaveExportNotice *notice = player_save_export_notice_put(recovery->app, disc);
        if (notice) {
            notice->form = PLAYER_SAVE_EXPORT_NOTICE_RECOVERED;
            notice->kind = was_stale ? PLAYER_SAVE_EXPORT_NOTE_WARNING : PLAYER_SAVE_EXPORT_NOTE_DONE;
            snprintf(notice->base, sizeof(notice->base), "%.*s",
                     (int)(n - (sizeof(suffix) - 1u)), name);
            notice->recorded = recorded;
            notice->stale = was_stale;
            notice->older = older;
            notice->shared = shared;
        }
    }
    /* Once in the library too, through its existing notice line, if that line is free. */
    if (!recovery->app->library_notice[0]) {
        snprintf(recovery->app->library_notice, sizeof(recovery->app->library_notice),
                 NK_UI_STR(ADAPTER_SAVES_EXPORT_LIBRARY_FORMAT), disc);
    }
    return true;
}

void player_app_recover_save_exports(PlayerApp *app) {
    char root[NK_MAX_PATH];
    if (!app || app->save_export_phase != PLAYER_SAVE_EXPORT_IDLE) return;
    /* #4495 round 9 (High 2): a mark an earlier run could not make is made now if it can. */
    player_save_export_unmarked_retry(app);
    if (!player_save_export_root(root, sizeof(root), false)) return;
    /* Round 9 (High 3): copies that may have missed a mark get it before any is noted. */
    player_save_export_missed_settle(app, root);
    PlayerSaveExportRecovery recovery = {app, root, 0u, 0u};
    (void)nk_platform_list_dir_counted(root, player_save_export_recover_one, &recovery, NULL);
}

#define PLAYER_SAVE_EXPORT_FIELD_MAX 256u

static bool player_save_export_digits(const char *text, unsigned *out) {
    unsigned long value = 0u;
    size_t length = strlen(text);
    if (length == 0u || length > 6u || (length > 1u && text[0] == '0')) return false;
    for (size_t i = 0; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        value = value * 10u + (unsigned long)(text[i] - '0');
    }
    *out = (unsigned)value;
    return true;
}

static bool player_save_export_name_field(const char *field, char *out, size_t size) {
    if (strcmp(field, "unnamed") == 0) return true;
    if (strncmp(field, "name:", 5u) != 0 || !field[5]) return false;
    snprintf(out, size, "%s", field + 5u);
    return true;
}

bool player_save_export_parse(const char *answer, PlayerSaveExportReport *out) {
    char fields[3][PLAYER_SAVE_EXPORT_FIELD_MAX + 5u];
    size_t count = 0u;
    const char *at = answer;
    bool ok = false;
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->outcome = PLAYER_SAVE_EXPORT_UNKNOWN;
    if (!answer || strlen(answer) >= PLAYER_SAVE_EXPORT_REPLY_MAX) return false;
    for (;;) {
        size_t length = strcspn(at, "\t");
        if (count == 3u || length >= (strncmp(at, "name:", 5u) == 0
                                         ? sizeof(fields[0]) : PLAYER_SAVE_EXPORT_FIELD_MAX)) {
            return false;
        }
        for (size_t i = 0; i < length; ++i) {
            if ((unsigned char)at[i] < 0x20u || at[i] == 0x7f) return false;
        }
        memcpy(fields[count], at, length);
        fields[count][length] = '\0';
        ++count;
        at += length;
        if (*at == '\0') break;
        if (*++at == '\0') return false;
    }
    if (strcmp(fields[0], "cancelled") == 0) {
        ok = count == 1u;
        out->outcome = PLAYER_SAVE_EXPORT_CANCELLED;
    } else if (strcmp(fields[0], "unavailable") == 0) {
        ok = count == 1u;
        out->outcome = PLAYER_SAVE_EXPORT_UNAVAILABLE;
    } else if (strcmp(fields[0], "taken") == 0) {
        ok = count == 2u && fields[1][0] && strlen(fields[1]) < sizeof(out->where);
        out->outcome = PLAYER_SAVE_EXPORT_TAKEN;
    } else if (strcmp(fields[0], "notnew") == 0) {
        ok = count == 2u && player_save_export_name_field(fields[1], out->where, sizeof(out->where));
        out->outcome = PLAYER_SAVE_EXPORT_NOT_NEW;
    } else if (strcmp(fields[0], "done") == 0) {
        ok = count == 3u && fields[2][0] && strlen(fields[2]) < sizeof(out->where) &&
             player_save_export_digits(fields[1], &out->files);
        out->outcome = PLAYER_SAVE_EXPORT_DONE;
    } else if (strcmp(fields[0], "failed") == 0) {
        ok = count == 3u && strlen(fields[1]) < sizeof(out->item) && fields[2][0] &&
             strlen(fields[2]) < sizeof(out->where);
        out->outcome = PLAYER_SAVE_EXPORT_FAILED;
        if (ok) memcpy(out->item, fields[1], strlen(fields[1]) + 1u);
    }
    if (!ok) {
        memset(out, 0, sizeof(*out));
        out->outcome = PLAYER_SAVE_EXPORT_UNKNOWN;
        return false;
    }
    if (out->outcome == PLAYER_SAVE_EXPORT_TAKEN) {
        memcpy(out->where, fields[1], strlen(fields[1]) + 1u);
    } else if (out->outcome == PLAYER_SAVE_EXPORT_DONE || out->outcome == PLAYER_SAVE_EXPORT_FAILED) {
        memcpy(out->where, fields[2], strlen(fields[2]) + 1u);
    }
    return true;
}

PlayerSaveExportNote player_save_export_message(const PlayerSaveExportReport *report,
                                                char *text, size_t size) {
    const char *unchanged = NK_UI_STR(ADAPTER_SAVES_EXPORT_UNCHANGED);
    if (!text || size == 0u) return PLAYER_SAVE_EXPORT_NOTE_NONE;
    text[0] = '\0';
    if (!report) return PLAYER_SAVE_EXPORT_NOTE_NONE;
    switch (report->outcome) {
    case PLAYER_SAVE_EXPORT_DONE:
        snprintf(text, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_DONE_FORMAT), report->files,
                 report->files == 1u ? "" : "s", report->where,
                 report->started[0] ? report->started : "the start of the copy",
                 report->stale ? NK_UI_STR(ADAPTER_SAVES_EXPORT_DONE_STALE)
                               : NK_UI_STR(ADAPTER_SAVES_EXPORT_DONE_FRESH));
        return PLAYER_SAVE_EXPORT_NOTE_DONE;
    case PLAYER_SAVE_EXPORT_CANCELLED:
        return PLAYER_SAVE_EXPORT_NOTE_NONE;
    case PLAYER_SAVE_EXPORT_TAKEN:
        snprintf(text, size, "Something named \"%s\" is already there. Pick another folder.", report->where);
        return PLAYER_SAVE_EXPORT_NOTE_WARNING;
    case PLAYER_SAVE_EXPORT_NOT_NEW:
        if (report->where[0]) {
            snprintf(text, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_NOT_NEW_FORMAT), report->requested,
                     report->where, unchanged);
        } else {
            snprintf(text, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_NOT_NEW_UNNAMED_FORMAT),
                     report->requested, unchanged);
        }
        return PLAYER_SAVE_EXPORT_NOTE_WARNING;
    case PLAYER_SAVE_EXPORT_FAILED:
        snprintf(text, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_FAILED_FORMAT), report->where,
                 report->item[0] ? " Last item: \"" : "", report->item,
                 report->item[0] ? "\"." : "");
        return PLAYER_SAVE_EXPORT_NOTE_WARNING;
    case PLAYER_SAVE_EXPORT_UNAVAILABLE:
        snprintf(text, size, "Couldn't start Copy saves out. Try again.");
        return PLAYER_SAVE_EXPORT_NOTE_WARNING;
    case PLAYER_SAVE_EXPORT_UNKNOWN:
    default:
        snprintf(text, size, NK_UI_STR(ADAPTER_SAVES_EXPORT_UNKNOWN_FORMAT), report->requested,
                 unchanged);
        return PLAYER_SAVE_EXPORT_NOTE_WARNING;
    }
}

void player_app_clear_shared_library_cache(PlayerApp *app) {
    if (!app) return;
    if (app->build_session.is_building) {
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "A package is building. Clear the shared library cache when it finishes.");
        return;
    }
    char data_root[NK_MAX_PATH];
    char code[48];
    if (!player_app_data_root(app, data_root, sizeof(data_root))) {
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "The app-data folder is unavailable. Nothing was removed.");
    } else if (package_builder_clear_shared_library_cache(data_root, code, sizeof(code),
                                                          app->settings_notice,
                                                          sizeof(app->settings_notice))) {
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Shared library cache cleared. The next build compiles its libraries again.");
    }
}

void player_app_toggle_cheats(PlayerApp *app) {
    if (!app) return;
    app->settings.cheats = !app->settings.cheats;
    player_dev_log_add(app, "settings", "cheats %s", app->settings.cheats ? "on" : "off");
    maybe_persist_settings(app);
}

void player_app_toggle_download_cover_art(PlayerApp *app) {
    if (!app) return;
    app->settings.download_cover_art = !app->settings.download_cover_art;
    if (app->settings.download_cover_art) {
        memset(app->cover_art_state, 0, sizeof(app->cover_art_state));
    }
    player_dev_log_add(app, "settings", "download cover art %s",
                       app->settings.download_cover_art ? "on" : "off");
    maybe_persist_settings(app);
}

void player_app_refresh_cover_art_cache_size(PlayerApp *app) {
    char data_root[NK_MAX_PATH];
    uint64_t bytes = 0u;
    if (!app) return;
    if (nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root))) {
        (void)nk_cover_art_cache_size(data_root, &bytes);
    }
    app->cover_art_cache_bytes = bytes;
    nk_cover_art_format_size(bytes, app->cover_art_cache_size_label,
                             sizeof(app->cover_art_cache_size_label));
    app->cover_art_cache_size_known = true;
}

void player_app_refresh_cover_art_cache(PlayerApp *app) {
    char data_root[NK_MAX_PATH];
    char code[48];
    if (!app) return;
    if (!nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root))) {
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "The app-data folder is unavailable. No cover art was removed.");
        return;
    }
    if (!nk_cover_art_clear_cache(data_root, code, sizeof(code),
                                  app->settings_notice, sizeof(app->settings_notice))) {
        return;
    }
    memset(app->cover_art_state, 0, sizeof(app->cover_art_state));
    nk_cover_art_misses_clear(&app->cover_art_misses);
    app->cover_art_generation++;
    app->cover_art_cache_bytes = 0u;
    nk_cover_art_format_size(0u, app->cover_art_cache_size_label,
                             sizeof(app->cover_art_cache_size_label));
    app->cover_art_cache_size_known = true;
    snprintf(app->settings_notice, sizeof(app->settings_notice), "%s",
             app->settings.download_cover_art
                 ? "Cover art cache cleared. Covers for every verified disc download again now."
                 : "Cover art cache cleared.");
    player_dev_log_add(app, "settings", "cover art cache cleared");
}

void player_app_set_build_error(
    PlayerApp *app,
    const char *failed_stage,
    const char *boundary_text,
    const char *log_file_path
) {
    if (!app) return;
    const char *reason = boundary_text && boundary_text[0] ? boundary_text : NULL;
    /* A preflight refusal is not a failed build: the build never started and
       the reason says what the user needs to do (#1286). */
    bool refused = failed_stage && strcmp(failed_stage, "preflight") == 0;
    bool disk_full = reason && strstr(reason, "PACKAGE_DISK_FULL:") != NULL;
    bool compile_disk_full = reason &&
        (strstr(reason, "No space left") != NULL || strstr(reason, "[Errno 28]") != NULL ||
         strstr(reason, "[WinError 112]") != NULL ||
         strstr(reason, "not enough space on the disk") != NULL);
    char msg[512];
    if (refused) {
        snprintf(msg, sizeof(msg), "%.400s The build did not start.",
                 reason ? player_plain_reason(reason) : "The build was refused before it started.");
        player_app_set_error(app, "PACKAGE_BUILD_REFUSED", "Build not started",
                             msg, "Back to library", VIEW_LIBRARY);
    } else if (disk_full) {
        const char *disk_detail = reason ? strstr(reason, "PACKAGE_DISK_FULL: ") : NULL;
        if (disk_detail) {
            disk_detail += strlen("PACKAGE_DISK_FULL: ");
            snprintf(msg, sizeof(msg), "%.300s Free space on the drive that holds Nakagawa's "
                     "data folder, then press Try again.", disk_detail);
        } else {
            snprintf(msg, sizeof(msg), "The build ran out of disk space. Free some space on "
                     "the drive that holds Nakagawa's data folder, then press Try again.");
        }
        player_app_set_error(app, "PACKAGE_DISK_FULL", "Not enough disk space",
                             msg, "Back to library", VIEW_LIBRARY);
    } else {
        if (compile_disk_full) {
            snprintf(msg, sizeof(msg), "Compilation ran out of disk space before the package "
                     "size could be measured. Free space, then press Try again. If it stops "
                     "again, use Copy details and include the report when you ask for help.");
        } else {
            snprintf(msg, sizeof(msg), "The build stopped before the game was ready. Press Try "
                     "again. If it stops again, use Copy details and include the report when "
                     "you ask for help.");
        }
        player_app_set_error(app, "PACKAGE_BUILD_FAILED", "Couldn't finish building",
                             msg, "Back to library", VIEW_LIBRARY);
    }
    player_dev_log_add(app, "build", "%s at %s: %s", app->last_error.error_code,
                       failed_stage && failed_stage[0] ? failed_stage : "build",
                       reason ? reason : "no reason recorded");
    if (app->build_session.disc_id[0]) {
        snprintf(app->last_error.subject_disc_id, sizeof(app->last_error.subject_disc_id),
                 "%s", app->build_session.disc_id);
        snprintf(app->last_error.subject_iso_path, sizeof(app->last_error.subject_iso_path),
                 "%s", app->build_session.iso_path);
        app->last_error.retry = PLAYER_ERROR_RETRY_BUILD;
    }
    if (failed_stage) {
        snprintf(app->last_error.failed_stage, sizeof(app->last_error.failed_stage), "%s", failed_stage);
    }
    if (boundary_text) {
        snprintf(app->last_error.boundary_text, sizeof(app->last_error.boundary_text), "%s", boundary_text);
    }
    if (refused) {
        /* The message already carries the reason; the details name the step. */
        snprintf(app->last_error.details, sizeof(app->last_error.details), "%s",
                 "Refused by the check that runs before a build.");
    }
    if (log_file_path) {
        snprintf(app->last_error.log_file_path, sizeof(app->last_error.log_file_path), "%s", log_file_path);
    }
}

void player_app_set_package_revalidation_error(PlayerApp *app, const char *reason,
                                               const char *log_file_path) {
    if (!app) return;
    const char *detail = reason && reason[0]
        ? reason : "The new package could not be checked.";
    player_app_set_error(app, "PACKAGE_REVALIDATION_FAILED", "Package check failed",
                         "The game was built, but the check after the build did not pass, so "
                         "it is not marked ready. Press Try again to build it again. If it "
                         "happens again, use Copy details and include the report when you ask "
                         "for help.",
                         "Back to library", VIEW_LIBRARY);
    snprintf(app->last_error.boundary_text, sizeof(app->last_error.boundary_text), "%s", detail);
    player_dev_log_add(app, "build", "PACKAGE_REVALIDATION_FAILED: %s", detail);
    if (app->build_session.disc_id[0]) {
        snprintf(app->last_error.subject_disc_id, sizeof(app->last_error.subject_disc_id),
                 "%s", app->build_session.disc_id);
        snprintf(app->last_error.subject_iso_path, sizeof(app->last_error.subject_iso_path),
                 "%s", app->build_session.iso_path);
        app->last_error.retry = PLAYER_ERROR_RETRY_BUILD;
    }
    if (log_file_path) {
        snprintf(app->last_error.log_file_path, sizeof(app->last_error.log_file_path),
                 "%s", log_file_path);
    }
}

bool player_app_apply_build_outcome(PlayerApp *app) {
    if (!app) return false;
    const PackageBuildSession *session = &app->build_session;
    if (!session->is_failed && !session->is_cancelled) return false;
    /* A build for Android reports in its own dialog (player_app_apply_android_export_outcome). */
    if (player_app_build_session_is_android_export(app)) return false;
    if (session->session_generation == 0 ||
        session->session_generation == app->build_outcome_handled_generation) {
        return false;
    }
    app->build_outcome_handled_generation = session->session_generation;
    /* The prerequisite fetcher reuses the session; its own card already
       reported the outcome. */
    if (player_app_build_session_is_prerequisite_fetch(app)) {
        return false;
    }
    /* A Rebuild all build that failed or was cancelled: the old package is
       still in place and still plays. The queue notes it on the game's card
       and moves on; no error card stops the rest of the queue. */
    if (player_app_rebuild_queue_owns_build(app)) {
        player_app_rebuild_queue_build_checked(app, false);
        if (app->active_view == VIEW_BUILDING_PACKAGE) {
            player_app_set_view(app, VIEW_LIBRARY);
            return true;
        }
        return false;
    }
    if (session->is_failed) {
        player_app_set_build_error(
            app,
            session->current_stage_name[0] ? session->current_stage_name : "build",
            session->failure_boundary[0] ? session->failure_boundary
                                         : "Package build failed.",
            session->log_file_path);
    } else {
        player_app_set_view(app, VIEW_LIBRARY);
    }
    return true;
}

bool player_app_adopt_profile_executable(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    GameRecord *game = &app->games[game_index];
    if (!game->is_experimental || game->selected_executable[0] || game->is_sample) {
        return false;
    }
    char root[NK_MAX_PATH];
    const char *package_root = player_package_root(app, game);
    if (package_root) {
        snprintf(root, sizeof(root), "%s", package_root);
    } else if (!nk_platform_resolve_app_data_dir(root, sizeof(root))) {
        /* Resolve only: this runs for every such title at start, and making
           the folder each time cost about 2 ms a title. Reading a profile
           needs no folder made. */
        return false;
    }
    char leaf[sizeof(game->selected_executable)];
    if (!nk_title_manifest_experimental_profile_executable(
            root, game->disc_id, game->title_id, leaf, sizeof(leaf))) {
        return false;
    }
    snprintf(game->selected_executable, sizeof(game->selected_executable), "%s", leaf);
    player_dev_log_add(app, "library", "%s: selected executable %s taken from its profile",
                       game->disc_id, leaf);
    if (nk_library_add_or_update(&app->library, game) == NK_OK &&
        app->library.library_path[0]) {
        (void)nk_library_commit_entry(&app->library, game, app->library.library_path);
    }
    return true;
}

void player_app_start_setup_wizard(PlayerApp *app) {
    if (!app) return;
    app->content_flow_serial++;
    memset(&app->wizard, 0, sizeof(app->wizard));
    app->wizard.step = WIZARD_STEP_WELCOME;
    app->wizard.extraction_result = NK_OK;
    app->wizard.iso_selected = (app->inspecting_game.iso_path[0] != '\0');
    /* The status line stays empty until something happens: the Game step
       draws it as the reason no disc is chosen. */
    app->active_view = VIEW_SETUP_WIZARD;
}

void player_app_wizard_next(PlayerApp *app) {
    if (!app) return;
    switch (app->wizard.step) {
        case WIZARD_STEP_WELCOME:
            app->wizard.step = WIZARD_STEP_ONLINE_OPTIONS;
            break;
        case WIZARD_STEP_ONLINE_OPTIONS:
            app->wizard.step = WIZARD_STEP_SELECT_GAME;
            break;
        case WIZARD_STEP_SELECT_GAME:
            if (app->inspecting_game.iso_path[0] != '\0') {
                app->wizard.iso_selected = true;
                app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
            } else {
                app->request_file_picker = true;
            }
            break;
        case WIZARD_STEP_INSPECT_VERIFY:
            if (app->wizard.extraction_complete) {
                app->wizard.step = WIZARD_STEP_SYSTEM_FONTS;
            } else if (app->inspecting_game.status == NK_STATUS_VERIFIED &&
                       !app->wizard.is_extracting) {
                player_app_wizard_begin_extraction(app);
            } else if (app->wizard.is_extracting) {
                /* The only action exposed while the worker is active is
                   cancellation; ignore an accidental second activation. */
                break;
            } else {
                app->wizard.step = WIZARD_STEP_SELECT_GAME;
                app->request_file_picker = true;
            }
            break;
        case WIZARD_STEP_SYSTEM_FONTS:
            app->wizard.font_confirmed = true;
            app->wizard.step = WIZARD_STEP_READY_LAUNCH;
            break;
        case WIZARD_STEP_READY_LAUNCH:
            if (app->inspecting_game.disc_id[0] != '\0') {
                /* A title library.json did not take is not shown as added: the
                   library-write card says so and the wizard stays on this step
                   (audit 2026-11-17). */
                if (!player_app_add_game(app, &app->inspecting_game)) {
                    player_app_set_library_write_error(app);
                    break;
                }
                int idx = player_app_find_added_game(app, &app->inspecting_game);
                if (idx >= 0) {
                    app->selected_game_index = idx;
                }
            }
            app->active_view = VIEW_LIBRARY;
            break;
        default:
            break;
    }
}

void player_app_wizard_begin_extraction(PlayerApp *app) {
    if (!app) return;
    app->wizard.iso_selected = true;
    app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
    app->wizard.is_extracting = true;
    app->wizard.extraction_requested = true;
    app->wizard.extraction_cancel_requested = false;
    app->wizard.extraction_complete = false;
    app->wizard.extraction_failed = false;
    app->wizard.extraction_result = NK_OK;
    app->wizard.extraction_percent = 0;
    app->wizard.files_extracted = 0;
    app->wizard.total_files = 0;
    app->wizard.extraction_current_file[0] = '\0';
    app->wizard.extraction_error[0] = '\0';
    snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
             "Copying the game's files into Nakagawa's data folder…");
}

bool player_app_content_flow_current(const PlayerApp *app, PlayerView view,
                                     WizardStep step, unsigned serial) {
    return app->content_flow_serial == serial && app->active_view == view &&
           (view != VIEW_SETUP_WIZARD || app->wizard.step == step);
}

void player_app_content_import_progress(PlayerApp *app, bool font, int percent) {
    char *status = app->content_import_notice;
    size_t size = sizeof(app->content_import_notice);
    if (font) {
        status = app->wizard.font_message;
        size = sizeof(app->wizard.font_message);
        app->wizard.font_message_kind = PLAYER_NOTE_NEUTRAL;
    } else if (app->active_view == VIEW_SETUP_WIZARD) {
        status = app->wizard.status_message;
        size = sizeof(app->wizard.status_message);
    }
    if (percent == 100) snprintf(status, size, "Checking the copied file...");
    else if (percent >= 0) snprintf(status, size, "Copying the picked file (%d%%)...", percent);
    else snprintf(status, size, "Copying the picked file...");
}

bool player_app_content_import_matches(const PlayerApp *app, const char *path) {
    return app->pending_content_import &&
           player_stage_same_import_path(app->pending_content_path, path);
}

void player_app_finish_content_import(PlayerApp *app, bool committed) {
    if (!app->pending_content_import) return;
    if (!committed &&
        (player_app_content_import_matches(app, app->inspecting_game.iso_path) ||
         player_app_content_import_matches(app, app->inspecting_game.source_image_path))) {
        memset(&app->inspecting_game, 0, sizeof(app->inspecting_game));
        player_app_wizard_reset_extraction(app);
        app->wizard.iso_selected = false;
    }
    if (!player_stage_finish_import(app->pending_content_import, committed)) {
        snprintf(app->library_notice, sizeof(app->library_notice),
                 "The imported disc's write record could not be finalized. Restart to recover it.");
        fprintf(stderr, "[PLAYER] DISC_IMPORT_FAILED: %s\n", app->library_notice);
    }
    app->pending_content_import = NULL;
    app->pending_content_path[0] = '\0';
}

void player_app_content_import_inspected(PlayerApp *app) {
    if (!app->pending_content_import || app->psn_conversion_active) return;
    if (app->active_view == VIEW_SUPPORTED_TITLE || app->active_view == VIEW_EXPERIMENTAL_TITLE ||
        app->active_view == VIEW_UNSUPPORTED_TITLE ||
        (app->active_view == VIEW_SETUP_WIZARD && app->wizard.iso_selected)) {
        if (player_app_content_import_matches(app, app->inspecting_game.iso_path) ||
            player_app_content_import_matches(app, app->inspecting_game.source_image_path)) return;
    }
    player_app_finish_content_import(app, false);
}

void player_app_wizard_back(PlayerApp *app) {
    if (!app) return;
    app->content_flow_serial++;
    switch (app->wizard.step) {
        case WIZARD_STEP_WELCOME:
            player_app_wizard_cancel(app);
            break;
        case WIZARD_STEP_ONLINE_OPTIONS:
            app->wizard.step = WIZARD_STEP_WELCOME;
            break;
        case WIZARD_STEP_SELECT_GAME:
            app->wizard.step = WIZARD_STEP_ONLINE_OPTIONS;
            break;
        case WIZARD_STEP_INSPECT_VERIFY:
            if (app->wizard.is_extracting) {
                app->wizard.extraction_cancel_requested = true;
                snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                         "%s", app->psn_conversion_active
                                   ? "Cancelling the conversion…"
                                   : "Cancelling the copy…");
                break;
            }
            player_app_finish_content_import(app, false);
            app->wizard.step = WIZARD_STEP_SELECT_GAME;
            break;
        case WIZARD_STEP_SYSTEM_FONTS:
            app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
            break;
        case WIZARD_STEP_READY_LAUNCH:
            app->wizard.step = WIZARD_STEP_SYSTEM_FONTS;
            app->active_view = VIEW_SETUP_WIZARD;
            break;
        default:
            break;
    }
}

void player_app_wizard_skip_options(PlayerApp *app) {
    if (!app || app->wizard.step != WIZARD_STEP_ONLINE_OPTIONS) return;
    if (app->settings.online_mode) player_app_set_online_mode(app, false);
    if (app->settings.developer_mode) player_app_set_developer_mode(app, false);
    app->wizard.step = WIZARD_STEP_SELECT_GAME;
}

void player_app_wizard_cancel(PlayerApp *app) {
    if (!app) return;
    app->content_flow_serial++;
    if (app->wizard.is_extracting) {
        app->wizard.extraction_cancel_requested = true;
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "%s", app->psn_conversion_active ? "Cancelling the conversion…"
                                                  : "Cancelling the copy…");
        return;
    }
    player_app_finish_content_import(app, false);
    player_app_set_view(app, VIEW_LIBRARY);
}

void player_app_wizard_reset_extraction(PlayerApp *app) {
    if (!app) return;
    app->inspecting_game.assets_staged = false;
    app->inspecting_game.extracted_asset_count = 0;
    app->inspecting_game.extracted_audio_count = 0;
    app->inspecting_game.extracted_visual_count = 0;
    app->inspecting_game.extracted_layout_count = 0;
    app->wizard.extraction_percent = 0;
    app->wizard.files_extracted = 0;
    app->wizard.total_files = 0;
    app->wizard.is_extracting = false;
    app->wizard.extraction_complete = false;
    app->wizard.extraction_failed = false;
    app->wizard.extraction_requested = false;
    app->wizard.extraction_cancel_requested = false;
    app->wizard.extraction_result = NK_OK;
    app->wizard.extraction_current_file[0] = '\0';
    app->wizard.extraction_error[0] = '\0';
    app->wizard.staging_root[0] = '\0';
}

bool player_app_wizard_take_extraction_request(PlayerApp *app) {
    if (!app || !app->wizard.extraction_requested) return false;
    app->wizard.extraction_requested = false;
    return true;
}

bool player_app_wizard_cancel_requested(const PlayerApp *app) {
    return app && app->wizard.extraction_cancel_requested;
}

void player_app_wizard_set_extraction_progress(PlayerApp *app, int percent,
                                               int files_extracted, int total_files,
                                               const char *current_file) {
    if (!app) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (files_extracted < 0) files_extracted = 0;
    if (total_files < 0) total_files = 0;
    app->wizard.extraction_percent = percent;
    app->wizard.files_extracted = files_extracted;
    app->wizard.total_files = total_files;
    if (current_file) {
        snprintf(app->wizard.extraction_current_file,
                 sizeof(app->wizard.extraction_current_file), "%s", current_file);
    }
}

void player_app_wizard_finish_extraction(PlayerApp *app, NkResult result,
                                         const char *error_message) {
    if (!app) return;
    app->wizard.is_extracting = false;
    app->wizard.extraction_result = result;
    app->wizard.extraction_requested = false;
    app->wizard.extraction_cancel_requested = false;
    if (result == NK_OK) {
        app->wizard.extraction_complete = true;
        app->wizard.extraction_failed = false;
        app->wizard.extraction_percent = 100;
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "The game's files are copied.");
        /* A worker completion that already carries a promoted staging root is
         * the end of the first-run transaction. The caller registers the
         * record before reaching here, so the next rendered frame is the
         * actionable library card rather than a wizard step that forgets the
         * newly installed title. Keep the old Fonts step for state-only
         * callers that have not supplied a staged root. */
        if (app->inspecting_game.assets_staged &&
            app->inspecting_game.prepared_root[0]) {
            app->wizard.step = WIZARD_STEP_READY_LAUNCH;
            app->active_view = PLAYER_VIEW_READY_LIBRARY;
        } else {
            app->wizard.step = WIZARD_STEP_SYSTEM_FONTS;
        }
    } else {
        app->wizard.extraction_complete = false;
        app->wizard.extraction_failed = true;
        snprintf(app->wizard.extraction_error, sizeof(app->wizard.extraction_error),
                 "%s", error_message && error_message[0] ? error_message : "The game's files could not be copied.");
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "%s", app->wizard.extraction_error);
    }
}

const char *player_preflight_label(const PlayerPreflightCheck *check) {
    static const struct { const char *code; const char *label; } labels[] = {
        {"EXPERIMENTAL", "Compatibility"}, {"DISC_SFO", "Disc"},
        {"EXECUTABLE", "Game program"}, {"GUEST_MODULES", "Game modules"},
        {"TITLE_PROFILE", "Title settings"}, {"GAME_BUILD", "Program version"},
        {"RUNTIME_PACKAGE", "Game build"}, {"DATA_ROOT", "Game data"},
        {"SYSTEM_FONTS", "Fonts"}, {"AUDIO_OUTPUT", "Sound"},
        {"DATA_DIR_UNAVAILABLE", "Data folder"},
    };
    if (!check) return "Check";
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        if (strcmp(check->code, labels[i].code) == 0) return labels[i].label;
    }
    return "Check";
}

const char *player_input_class_name(PlayerInputClass input_class) {
    switch (input_class) {
        case PLAYER_INPUT_PLAIN_ELF: return "plain-elf";
        case PLAYER_INPUT_HOMEBREW: return "homebrew";
        case PLAYER_INPUT_DECRYPTED_RETAIL: return "decrypted-retail";
        case PLAYER_INPUT_ENCRYPTED_RETAIL: return "encrypted-retail";
        case PLAYER_INPUT_UNSUPPORTED: return "unsupported";
        case PLAYER_INPUT_UNCHECKED:
        default: return "unchecked";
    }
}

/* One more file the user still has to supply (or replace) in the title's
   folder. The first PLAYER_INPUT_FILES_MAX are named; every one is counted. */
static void player_input_note_file(PlayerInputReport *input, const char *name,
                                   const char *source, PlayerInputFileState state) {
    if (!input) return;
    input->files_needed++;
    if (input->file_count >= PLAYER_INPUT_FILES_MAX) return;
    PlayerInputFile *file = &input->files[input->file_count++];
    snprintf(file->name, sizeof(file->name), "%s", name ? name : "");
    snprintf(file->source, sizeof(file->source), "%s", source ? source : "");
    file->state = state;
}

bool player_preflight_check_blocks(const PlayerPreflightCheck *check) {
    return check && check->status == PREFLIGHT_UNSUPPORTED &&
           (strcmp(check->code, "DATA_DIR_UNAVAILABLE") == 0 ||
            strcmp(check->code, "EXECUTABLE") == 0 ||
            strcmp(check->code, "DISC_SFO") == 0 ||
            strcmp(check->code, "GAME_BUILD") == 0);
}

const char *player_preflight_status_word(const PlayerPreflightCheck *check) {
    if (!check) return "Unknown";
    if (check->status == PREFLIGHT_OK) return "Ready";
    if (player_preflight_check_blocks(check)) return "Can't use";
    if (strcmp(check->code, "RUNTIME_PACKAGE") == 0) {
        switch (check->status) {
            case PREFLIGHT_MISSING: return "Not built yet";
            case PREFLIGHT_STALE:
            case PREFLIGHT_INCOMPATIBLE: return "Build again";
            default: return "Not yet";
        }
    }
    if (strcmp(check->code, "GAME_BUILD") == 0) {
        return "Not recorded"; /* a known-bad build blocks, so it reads "Can't use" above */
    }
    if (strcmp(check->code, "DATA_ROOT") == 0) return "Checked later";
    if (strcmp(check->code, "SYSTEM_FONTS") == 0) {
        if (check->status == PREFLIGHT_INVALID) return "Can't read";
        return check->status == PREFLIGHT_SYNTHETIC ? "Synthetic" : "Some missing";
    }
    switch (check->status) {
        case PREFLIGHT_MISSING: return "Needed";
        case PREFLIGHT_INCOMPATIBLE: return "Build again";
        case PREFLIGHT_STALE: return "Out of date";
        case PREFLIGHT_IN_PROGRESS: return "Untested";
        case PREFLIGHT_UNSUPPORTED:
        case PREFLIGHT_INVALID:
        default: return "Not yet";
    }
}

const char *player_preflight_plain_message(const PlayerPreflightCheck *check) {
    if (!check) return "";
    if (check->plain[0]) return check->plain;
    /* The checks speak in file, cache and profile terms for the developer log;
       the card says what each one means for the player (#1302). */
    bool ok = check->status == PREFLIGHT_OK;
    if (strcmp(check->code, "EXPERIMENTAL") == 0) {
        return "Not tested with this game yet. You can add it and try.";
    } else if (strcmp(check->code, "DATA_DIR_UNAVAILABLE") == 0) {
        if (ok) return "Nakagawa's data folder is available.";
        return "Nakagawa couldn't find its data folder, so it did not check or decrypt the "
               "game's program.";
    } else if (strcmp(check->code, "DISC_SFO") == 0) {
        if (ok) return "Nakagawa read the disc and knows which game it is.";
        if (check->status == PREFLIGHT_MISSING) {
            return "The disc's game information is missing, so Nakagawa can't tell which "
                   "game it is.";
        }
        return "Nakagawa couldn't read this disc image. Check that it's a complete copy of "
               "your disc.";
    } else if (strcmp(check->code, "EXECUTABLE") == 0) {
        return ok ? "Found the game's program."
                  : "Nakagawa can't use the game's program on this disc.";
    } else if (strcmp(check->code, "TITLE_PROFILE") == 0) {
        return ok ? "The title settings match this disc."
                  : "The title settings for this disc are missing or out of date. Add the disc again.";
    } else if (strcmp(check->code, "GUEST_MODULES") == 0) {
        return ok ? "Found the game's other program files."
                  : "Some of the game's program files are encrypted, and Nakagawa couldn't "
                    "decrypt them.";
    } else if (strcmp(check->code, "RUNTIME_PACKAGE") == 0) {
        switch (check->status) {
            case PREFLIGHT_OK: return "Built and ready to play.";
            case PREFLIGHT_MISSING:
                return "Not built yet. After you add the game, build it from the Library.";
            case PREFLIGHT_STALE:
            case PREFLIGHT_INCOMPATIBLE:
                return "Built by an older version of Nakagawa. Build it again from the Library.";
            default:
                return "Nakagawa can't build this game yet.";
        }
    } else if (strcmp(check->code, "DATA_ROOT") == 0) {
        if (ok) return "The game's files are ready.";
        return "Nakagawa checks the game's files again after you build it.";
    } else if (strcmp(check->code, "SYSTEM_FONTS") == 0) {
        if (ok) return "PSP system fonts found.";
        if (check->status == PREFLIGHT_INVALID) {
            return "Your imported PSP fonts can't be read. You can import them again in "
                   "Settings, PSP fonts.";
        }
        if (check->status == PREFLIGHT_SYNTHETIC) {
            return "Every PSP system font has a stand-in, but some are not your PSP's own, so "
                   "some text may look different. You can import your PSP's own fonts in "
                   "Settings, PSP fonts.";
        }
        return "Some PSP system fonts were not found, so some text may look different. "
               "You can import your PSP's own fonts in Settings, PSP fonts.";
    } else if (strcmp(check->code, "AUDIO_OUTPUT") == 0) {
        return "Sound plays through your default audio device. With no device, the game "
               "runs silently.";
    }
    return ok ? "Ready." : "Nakagawa checks this again before the game plays.";
}

const PlayerPreflightCheck *player_preflight_blocking_check(
    const PlayerCompatibilityPreflight *preflight) {
    if (!preflight) return NULL;
    for (size_t i = 0; i < preflight->count; i++) {
        if (player_preflight_check_blocks(&preflight->checks[i])) return &preflight->checks[i];
    }
    return NULL;
}

bool player_preflight_fonts_pointer(const PlayerCompatibilityPreflight *preflight) {
    if (!preflight) return false;
    for (size_t i = 0; i < preflight->count; i++) {
        if (strcmp(preflight->checks[i].code, "SYSTEM_FONTS") == 0) {
            return preflight->checks[i].status != PREFLIGHT_OK;
        }
    }
    return false;
}

static void player_preflight_add(PlayerCompatibilityPreflight *preflight,
                                 const char *code, PlayerPreflightStatus status,
                                 const char *message, const unsigned int *issues,
                                 size_t issue_count) {
    if (!preflight || preflight->count >= sizeof(preflight->checks) /
                                      sizeof(preflight->checks[0])) return;
    PlayerPreflightCheck *check = &preflight->checks[preflight->count++];
    memset(check, 0, sizeof(*check));
    snprintf(check->code, sizeof(check->code), "%s", code ? code : "");
    check->status = status;
    snprintf(check->message, sizeof(check->message), "%s", message ? message : "");
    if (issues) {
        if (issue_count > sizeof(check->issue_numbers) / sizeof(check->issue_numbers[0])) {
            issue_count = sizeof(check->issue_numbers) / sizeof(check->issue_numbers[0]);
        }
        memcpy(check->issue_numbers, issues, issue_count * sizeof(issues[0]));
        check->issue_count = issue_count;
    }
}

/* The player sentence for the check added last, when it names this check's own
   facts. */
static void player_preflight_set_plain(PlayerCompatibilityPreflight *preflight,
                                       const char *format, ...) {
    va_list args;
    if (!preflight || preflight->count == 0 || !format) return;
    PlayerPreflightCheck *check = &preflight->checks[preflight->count - 1u];
    va_start(args, format);
    vsnprintf(check->plain, sizeof(check->plain), format, args);
    va_end(args);
}

static bool player_title_profile_is_valid(const GameRecord *game,
                                          const char *runtime_root,
                                          const NkIsoExecutableReport *executables,
                                          char *reason, size_t reason_size) {
    if (reason && reason_size) reason[0] = '\0';
    if (!game || !runtime_root || !runtime_root[0] || !game->disc_id[0] ||
        !game->title_id[0]) {
        if (reason && reason_size) {
            snprintf(reason, reason_size,
                     "TITLE_PROFILE_MISSING: library identity has no title manifest.");
        }
        return false;
    }
    if (game->is_experimental) {
        NkTitleEntrySnapshot snapshot = {0};
        char executable_sha256[65] = "";
        char error[512] = "";
        const char *selected = game->selected_executable;
        bool valid = false;
        if (!selected[0] && executables &&
            executables->selected != NK_ISO_EXEC_SELECTION_NONE) {
            selected = executables->selected_path;
        } else if (!selected[0] && executables &&
                   (executables->eboot.kind == NK_ISO_EXEC_PSP_ENCRYPTED ||
                    executables->eboot.kind == NK_ISO_EXEC_SCE_WRAPPER ||
                    executables->eboot.kind == NK_ISO_EXEC_PBP)) {
            selected = "EBOOT.BIN";
        }
        if (selected[0]) {
            valid = nk_title_manifest_read_experimental_profile(
                runtime_root, game->disc_id, game->title_id, selected,
                &snapshot, executable_sha256, error, sizeof(error));
            if (!valid && !game->selected_executable[0]) {
                error[0] = '\0';
                valid = nk_title_manifest_read_unbound_experimental_profile(
                    runtime_root, game->disc_id, game->title_id, &snapshot,
                    error, sizeof(error));
            }
        } else {
            valid = nk_title_manifest_read_unbound_experimental_profile(
                runtime_root, game->disc_id, game->title_id, &snapshot,
                error, sizeof(error));
        }
        if (valid) {
            valid = snapshot.entry.id && snapshot.entry.primary_disc_id &&
                    strcmp(snapshot.entry.id, game->title_id) == 0 &&
                    strcmp(snapshot.entry.primary_disc_id, game->disc_id) == 0;
        }
        nk_title_catalog_snapshot_release(&snapshot);
        if (!valid && reason && reason_size) {
            snprintf(reason, reason_size, "TITLE_PROFILE_INVALID: %.430s",
                     error[0] ? error : "experimental profile identity does not match the library entry");
        }
        return valid;
    }

    NkTitleEntrySnapshot snapshot = {0};
    bool valid = nk_title_catalog_find_by_id(game->title_id, &snapshot);
    if (valid) {
        valid = snapshot.entry.id &&
                strcmp(snapshot.entry.id, game->title_id) == 0;
    }
    nk_title_catalog_snapshot_release(&snapshot);
    if (!valid && reason && reason_size) {
        snprintf(reason, reason_size,
                 "TITLE_PROFILE_MISSING: no title manifest matches library identity %.96s.",
                 game->title_id);
    }
    return valid;
}

typedef enum {
    PLAYER_DECRYPTED_EBOOT_MISSING = 0,
    PLAYER_DECRYPTED_EBOOT_INVALID,
    PLAYER_DECRYPTED_EBOOT_VALID,
    PLAYER_DECRYPTED_EBOOT_PATH_INVALID
} PlayerDecryptedEbootState;

static uint32_t player_read_le32(const unsigned char *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static bool player_decrypted_eboot_paths(const char *runtime_root,
                                         const char *disc_id,
                                         char *directory, size_t directory_size,
                                         char *elf_path, size_t elf_path_size) {
    char canonical_id[10];
    if (!runtime_root || !disc_id || !directory || !elf_path ||
        directory_size == 0 || elf_path_size == 0 || strlen(disc_id) != 9) {
        return false;
    }
    for (size_t i = 0; i < 9; i++) {
        unsigned char ch = (unsigned char)disc_id[i];
        if (i < 4) {
            if (!isalpha(ch) || ch > 0x7f) return false;
            canonical_id[i] = (char)toupper(ch);
        } else {
            if (!isdigit(ch)) return false;
            canonical_id[i] = (char)ch;
        }
    }
    canonical_id[9] = '\0';
    int written = snprintf(directory, directory_size, "%s%ctitles%c%s%cdecrypted",
                           runtime_root, nk_platform_path_separator(),
                           nk_platform_path_separator(), canonical_id,
                           nk_platform_path_separator());
    if (written < 0 || (size_t)written >= directory_size) return false;
    written = snprintf(elf_path, elf_path_size, "%s%cEBOOT.elf", directory,
                       nk_platform_path_separator());
    return written >= 0 && (size_t)written < elf_path_size;
}

/* The shared PSP ELF32/MIPS layout rule (nk_iso.c) read from a file. */
static bool player_file_image_read(void *context, uint64_t offset, void *dst,
                                   uint32_t bytes) {
    FILE *file = (FILE *)context;
    if (offset > (uint64_t)LONG_MAX ||
        fseek(file, (long)offset, SEEK_SET) != 0) {
        return false;
    }
    return fread(dst, 1, bytes, file) == bytes;
}

static bool player_is_usable_mips_elf32(const char *path, bool module) {
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) return false;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    long file_size = ftell(file);
    if (file_size < 0 || file_size > 512L * 1024L * 1024L) {
        fclose(file);
        return false;
    }
    bool usable = nk_elf32_mips_layout_violation(
                      player_file_image_read, file, (uint64_t)file_size, module) == NULL;
    fclose(file);
    return usable;
}

/* Built-in game decryption (#295). The largest
   program file the boundary takes from a disc, as in the module scan. */
#define PLAYER_DECRYPT_MAX_INPUT (64u * 1024u * 1024u)

/* One encrypted program file from the user's own disc, decrypted with the
   built-in game tables into the title's private folder. A file already at the
   destination is the user's and is never replaced. The result is written
   beside it, checked against the shared PSP ELF32/MIPS layout rule, and only
   then renamed into place, so a failed or interrupted run leaves nothing.
   The boundary's firmware refusal runs before any key is read. The boundary reads the
   file out of the image itself, by its path inside it (member_path), so it knows the
   bytes came from the user's disc: that is what lets it open a library module the game
   ships under PSP_GAME/USRDIR and still refuse the same bytes from anywhere else (#3235).
   Returns the named result (nk_psp_status_name, or VALIDATION_FAILURE, OUTPUT_EXISTS,
   RESOURCE_LIMIT); "VALIDATED_DECRYPTED" means the file is in place. shared_keys, when
   not NULL, is a keystore already holding the built-in tables (player_disc_keys_load), so
   a module check loads them once rather than once per module (audit 2026-11-17); else the
   call loads its own. */
bool player_disc_keys_load(NkKeystore *keys, bool module, char *error, size_t error_size) {
    if (nk_keystore_load_builtin(keys, error, error_size) != NK_PSP_OK) return false;
    /* The disc route's library-module recipes: a guest module can need them, the
       executable never does. */
    return !module ||
           nk_keystore_load_builtin_disc_libraries(keys, error, error_size) == NK_PSP_OK;
}

static const char *player_decrypt_disc_file(const char *iso_path, const char *member_path,
                                            uint32_t size, const char *directory,
                                            const char *destination, bool module,
                                            const NkKeystore *shared_keys,
                                            char *detail, size_t detail_size) {
    char staged[NK_MAX_PATH * 2 + 340];
    char key_error[160];
    uint8_t *plain = NULL;
    size_t plain_size = 0;
    NkKeystore *keys = NULL;
    NkPspCtx ctx;
    FILE *out;
    int rc;
    if (detail && detail_size) detail[0] = '\0';
    if (size == 0 || size > PLAYER_DECRYPT_MAX_INPUT) {
        if (detail && detail_size) {
            snprintf(detail, detail_size, "the file on the disc is %u bytes", (unsigned)size);
        }
        return "RESOURCE_LIMIT";
    }
    int written = snprintf(staged, sizeof(staged), "%s.decrypting", destination);
    if (written < 0 || (size_t)written >= sizeof(staged)) return "IO_FAILURE";
    if (shared_keys == NULL) {
        key_error[0] = '\0';
        keys = nk_keystore_create();
        if (keys == NULL || !player_disc_keys_load(keys, module, key_error, sizeof(key_error))) {
            if (detail && detail_size) snprintf(detail, detail_size, "%s", keys ? key_error : "out of memory");
            nk_keystore_free(keys);
            return "INTERNAL_ERROR";
        }
    }
    nk_psp_ctx_init(&ctx, shared_keys ? shared_keys : keys);
    rc = nk_container_decrypt_disc_member_file(&ctx, iso_path, member_path, &plain, &plain_size);
    nk_keystore_free(keys);
    if (rc != NK_PSP_OK) {
        if (detail && detail_size) snprintf(detail, detail_size, "%.300s", ctx.message);
        return nk_psp_status_name(rc);
    }
    if (!nk_platform_mkdir_p_private(directory)) {
        free(plain);
        if (detail && detail_size) snprintf(detail, detail_size, "the title's folder could not be made");
        return "IO_FAILURE";
    }
    (void)nk_remove_utf8(staged);
    out = nk_fopen_utf8(staged, "wb");
    if (out == NULL || fwrite(plain, 1, plain_size, out) != plain_size) {
        if (out) fclose(out);
        free(plain);
        (void)nk_remove_utf8(staged);
        if (detail && detail_size) snprintf(detail, detail_size, "the decrypted file could not be written");
        return "IO_FAILURE";
    }
    free(plain);
    if (fclose(out) != 0) {
        (void)nk_remove_utf8(staged);
        if (detail && detail_size) snprintf(detail, detail_size, "the decrypted file could not be written");
        return "IO_FAILURE";
    }
    if (!player_is_usable_mips_elf32(staged, module)) {
        (void)nk_remove_utf8(staged);
        if (detail && detail_size) {
            snprintf(detail, detail_size, "the decrypted file is not a usable MIPS ELF32 %s",
                     module ? "module" : "program");
        }
        return "VALIDATION_FAILURE";
    }
    if (!nk_platform_path_missing(destination)) {
        (void)nk_remove_utf8(staged);
        return "OUTPUT_EXISTS";
    }
    if (nk_rename_utf8(staged, destination) != 0) {
        (void)nk_remove_utf8(staged);
        if (detail && detail_size) snprintf(detail, detail_size, "the decrypted file could not be moved into place");
        return "IO_FAILURE";
    }
    return "VALIDATED_DECRYPTED";
}

/* What a decryption result means, in the cards' plain words. */
static const char *player_decrypt_plain_reason(const char *status) {
    if (strcmp(status, "KEY_REQUIRED") == 0 || strcmp(status, "UNSUPPORTED_SCHEME") == 0) {
        return "it uses an encryption Nakagawa doesn't cover yet";
    }
    if (strcmp(status, "FIRMWARE_OUT_OF_SCOPE") == 0) {
        /* The library modules a game ships in its own folder on the disc are opened
           (#3235); what stops here is system software, or a file signed as it that is
           not one of those. */
        return "it is PSP system software, or signed like it, which Nakagawa refuses";
    }
    if (strcmp(status, "MALFORMED_INPUT") == 0 || strcmp(status, "INTEGRITY_FAILURE") == 0 ||
        strcmp(status, "DECOMPRESS_FAILURE") == 0) {
        return "the file on the disc looks damaged or changed";
    }
    if (strcmp(status, "VALIDATION_FAILURE") == 0) {
        return "the result didn't check out, so nothing was kept";
    }
    if (strcmp(status, "IO_FAILURE") == 0 || strcmp(status, "RESOURCE_LIMIT") == 0) {
        return "a file couldn't be read or written";
    }
    return "something went wrong inside Nakagawa";
}

/* The disc's EBOOT.BIN, decrypted into the title's folder as EBOOT.elf. */
static const char *player_decrypt_disc_eboot(const char *iso_path, const char *directory,
                                             const char *elf_path,
                                             char *detail, size_t detail_size) {
    uint32_t lba = 0, size = 0;
    bool is_dir = false;
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    int found = reader ? nk_iso_reader_lookup(reader, "PSP_GAME/SYSDIR/EBOOT.BIN",
                                              &lba, &size, &is_dir) : -1;
    if (reader) nk_iso_reader_close(reader);
    if (found != 0 || is_dir) {
        if (detail && detail_size) snprintf(detail, detail_size, "EBOOT.BIN could not be found on the disc");
        return "IO_FAILURE";
    }
    return player_decrypt_disc_file(iso_path, "PSP_GAME/SYSDIR/EBOOT.BIN", size, directory,
                                    elf_path, false, NULL, detail, detail_size);
}

/* ---- PSN releases of UMD games (#295 phase 2) ------------------------------
 * A PSN EBOOT.PBP whose DATA.PSAR is an NPUMDIMG image holds the game's disc
 * image. It is converted once into a private ISO under the per-user data root
 * (<data>/discs/<DISC_ID>/<DISC_ID>.iso) and that ISO is then imported exactly
 * as a picked disc, so the disc route above runs unchanged. PSOne Classics,
 * updaters and other packages keep a named refusal. */

bool player_path_is_pbp_package(const char *path) {
    unsigned char magic[4];
    FILE *file;
    bool pbp;
    if (path == NULL || path[0] == '\0') return false;
    /* A path that names a Windows device is not opened to look (#3337): it is no package,
       and the disc inspector refuses it by name (DISC_PATH_IS_DEVICE). */
    if (nk_platform_path_is_device(path)) return false;
    file = nk_fopen_utf8(path, "rb");
    if (file == NULL) return false;
    pbp = fread(magic, 1, sizeof(magic), file) == sizeof(magic) &&
          memcmp(magic, "\0PBP", 4) == 0;
    fclose(file);
    return pbp;
}

/* Four letters and five digits: the form a disc ID takes, and the only one
   used as a folder name under the data root. */
static bool player_psn_disc_id_valid(const char *disc_id) {
    if (disc_id == NULL || strlen(disc_id) != 9) return false;
    for (size_t i = 0; i < 9; i++) {
        unsigned char ch = (unsigned char)disc_id[i];
        if (i < 4 ? !(ch >= 'A' && ch <= 'Z') : !(ch >= '0' && ch <= '9')) return false;
    }
    return true;
}

static void player_psn_label(const NkPbpInfo *info, char *out, size_t out_size) {
    if (info->title[0] != '\0' && info->disc_id[0] != '\0') {
        snprintf(out, out_size, "%.120s (%.15s)", info->title, info->disc_id);
    } else if (info->disc_id[0] != '\0') {
        snprintf(out, out_size, "The package %.15s", info->disc_id);
    } else {
        snprintf(out, out_size, "This package");
    }
}

static void player_psn_result(char *code, size_t code_size, const char *name,
                              char *message, size_t message_size,
                              const char *fmt, ...) {
    va_list args;
    if (code != NULL && code_size > 0) snprintf(code, code_size, "%s", name);
    if (message != NULL && message_size > 0) {
        va_start(args, fmt);
        vsnprintf(message, message_size, fmt, args);
        va_end(args);
    }
}

/* A package of unencrypted homebrew (#2143): the package is not refused but turned into a
   private disc image holding its program, under the library key that image will have, and a
   copy of the folder it was picked from, the program's ms0:/PSP/GAME/<folder>/
   (nk_pbp_homebrew.h). An image without that folder, as an older import made it, or whose
   folder no longer matches the one picked (a newer release copied over it), is made
   again. */
static bool player_homebrew_iso_ready(const char *iso_path, const char *key,
                                      const char *identity, const char *folder,
                                      const char *pbp_path, const char *view_root) {
    NkIsoMetadata *meta;
    bool ready;
    char found[NK_PBP_HOMEBREW_FOLDER_NAME_MAX + 1u];
    if (nk_platform_path_missing(iso_path)) return false;
    if (nk_pbp_homebrew_find_view(iso_path, found, sizeof(found)) != NK_PBP_HB_VIEW_FOUND ||
        strcmp(found, folder) != 0 || !nk_pbp_homebrew_view_current(pbp_path, view_root))
        return false;
    meta = (NkIsoMetadata *)calloc(1, sizeof(*meta));
    if (meta == NULL) return false;
    ready = nk_iso_inspect(iso_path, meta) == NK_OK && meta->non_retail &&
            strcmp(meta->disc_id, key) == 0 && strcmp(meta->identity_sha256, identity) == 0;
    free(meta);
    return ready;
}

/* Whether the key's place is free for this program (review of #2426, S3). The key keeps
   about 31 bits of the program's digest, so another program can have it: an image already
   under it must be this program's by its full digest, or the import stops by name and
   replaces nothing (not the image, its folder copy, nor the Memory Stick its title runs
   on). An image that cannot be read as a disc is not taken for this program's either. */
static bool player_homebrew_key_free(const char *iso_path, const char *identity) {
    NkIsoMetadata *meta;
    bool same;
    if (nk_platform_path_missing(iso_path)) return true;
    meta = (NkIsoMetadata *)calloc(1, sizeof(*meta));
    if (meta == NULL) return false;
    same = nk_iso_inspect(iso_path, meta) == NK_OK && meta->non_retail &&
           strcmp(meta->identity_sha256, identity) == 0;
    free(meta);
    return same;
}

static void player_homebrew_key_taken(const char *key, const char *iso_path, char *code,
                                      size_t code_size, char *message, size_t message_size) {
    player_psn_result(code, code_size, "HOMEBREW_KEY_TAKEN", message, message_size,
                      "Another program already has the library key %s that this one would "
                      "get, so this one can't be added beside it (its disc image is %.300s). "
                      "Nothing was changed.", key, iso_path);
}

/* One program in two folders (review of #2426, M1): the key comes from the EBOOT.PBP alone,
   so a second folder holding the same file would replace the first folder's copy, and both
   would run on one Memory Stick. The import stops by name; from its own folder it goes on. */
static void player_homebrew_already_added(const char *title, const char *key, const char *other,
                                          char *code, size_t code_size, char *message,
                                          size_t message_size) {
    char shown[MAX_PATH_LEN];
    (void)player_display_text(other, shown, sizeof(shown));
    /* The player shows the stop with what clears it (player_app_refuse_homebrew_elsewhere). */
    player_psn_result(code, code_size, "HOMEBREW_ALREADY_ADDED", message, message_size,
                      "%.120s (%s) was added before from %s%.300s%s. A program is added from "
                      "one folder. Nothing was changed.", title, key,
                      shown[0] ? "the folder \"" : "another folder", shown, shown[0] ? "\"" : "");
}

static bool player_psn_disc_iso_path(char *out, size_t out_size, const char *data_root,
                                     const char *disc_id) {
    char relative[64];
    char separator = nk_platform_path_separator();
    int written;
    if (!out || out_size == 0u || !data_root || !disc_id) return false;
    written = snprintf(relative, sizeof(relative), "discs%c%s%c%s.iso", separator,
                       disc_id, separator, disc_id);
    if (written < 0 || (size_t)written >= sizeof(relative)) return false;
    return nk_shared_path_join(out, out_size, data_root, relative, separator,
                               NK_SHARED_PATH_JOIN_ALWAYS,
                               NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH);
}

/* A converted PSN image is named by its disc ID only, so another package with that ID (a
   re-release, another version, a fixed download) would find it in place. Beside it,
   <ID>.iso.source records "sha256:<identity> <image size>": the identity of the package it
   was made from (nk_disc_file_identity, the SHA-256 of all of the package's bytes) and the
   image's size. The image is reused only for a package with that identity, computed again on
   every add, while the image still has that size (F-f6233fe0). A record without the
   "sha256:" mark was written by the sampled rule (the package's size, write time and first
   64 KiB) and is never trusted: that package is converted again. */
static bool player_psn_source_path(char *out, size_t out_size, const char *iso_path) {
    int n = snprintf(out, out_size, "%s.source", iso_path ? iso_path : "");
    return iso_path && iso_path[0] && n > 0 && (size_t)n < out_size;
}

static bool player_psn_source_line(const char *identity, int64_t iso_bytes, char *out,
                                   size_t out_size) {
    int n;
    if (iso_bytes <= 0 || identity == NULL || strlen(identity) != NK_DISC_IDENTITY_CHARS) {
        return false;
    }
    n = snprintf(out, out_size, "sha256:%s %lld", identity, (long long)iso_bytes);
    return n > 0 && (size_t)n < out_size;
}

static bool player_psn_iso_from_package(const char *iso_path, const char *identity) {
    char sidecar[NK_MAX_PATH + 16];
    char expected[NK_DISC_IDENTITY_CHARS + 48];
    char recorded[NK_DISC_IDENTITY_CHARS + 48];
    size_t got;
    FILE *f;
    if (!player_psn_source_path(sidecar, sizeof(sidecar), iso_path) ||
        !player_psn_source_line(identity, nk_platform_get_file_size(iso_path), expected,
                                sizeof(expected))) {
        return false;
    }
    f = nk_fopen_utf8(sidecar, "rb");
    if (!f) return false;
    got = fread(recorded, 1, sizeof(recorded) - 1u, f);
    fclose(f);
    recorded[got] = '\0';
    while (got > 0 && (recorded[got - 1u] == '\n' || recorded[got - 1u] == '\r')) {
        recorded[--got] = '\0';
    }
    return strcmp(recorded, expected) == 0;
}

static bool player_psn_record_package(const char *iso_path, const char *identity) {
    char sidecar[NK_MAX_PATH + 16];
    char tmp[NK_MAX_PATH + 24];
    char line[NK_DISC_IDENTITY_CHARS + 48];
    FILE *f;
    bool ok;
    int n;
    if (!player_psn_source_path(sidecar, sizeof(sidecar), iso_path) ||
        !player_psn_source_line(identity, nk_platform_get_file_size(iso_path), line,
                                sizeof(line))) {
        return false;
    }
    n = snprintf(tmp, sizeof(tmp), "%s.tmp", sidecar);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return false;
    f = nk_platform_fopen_private(tmp, "wb");
    if (!f) return false;
    ok = fprintf(f, "%s\n", line) > 0;
    ok = fclose(f) == 0 && ok;
    if (ok) ok = nk_rename_utf8(tmp, sidecar) == 0;
    if (!ok) (void)nk_remove_utf8(tmp);
    return ok;
}

/* A key the import gives a program: X, three capital letters, five digits (nk_non_retail_disc_key). */
static bool player_homebrew_key_valid(const char *key) {
    if (!key || strlen(key) != 9u || key[0] != NK_NON_RETAIL_KEY_PREFIX) return false;
    for (size_t i = 1; i < 4u; ++i) {
        if (key[i] < 'A' || key[i] > 'Z') return false;
    }
    for (size_t i = 4; i < 9u; ++i) {
        if (key[i] < '0' || key[i] > '9') return false;
    }
    return true;
}

/* What clears the stop comes before the path, which comes last, so a long path can never cut
   the instruction off (cold read of #2426, finding 1). */
static void player_homebrew_elsewhere_text(char *out, size_t out_size, bool in_library,
                                           const char *title, const char *key,
                                           const char *shown) {
    int used;
    if (in_library) {
        used = snprintf(out, out_size,
                        "%.60s (%s) is in the library, added from another folder. A program is "
                        "added from one folder: to add it from this one, remove %.60s from the "
                        "library with \"Also delete the decrypted files and disc copy\" ticked. "
                        "Nothing was changed.", title, key, title);
    } else {
        used = snprintf(out, out_size,
                        "%.60s (%s) has left the library, but Nakagawa still keeps its copy of "
                        "the folder it was added from. A program is added from one folder: to "
                        "add it from this one, choose Delete kept copy, then add it again. The "
                        "files it wrote on its Memory Stick stay. Nothing was changed.",
                        title, key);
    }
    if (shown[0] && used > 0 && (size_t)used < out_size) {
        snprintf(out + used, out_size - (size_t)used, " It was added from the folder \"%.160s\".",
                 shown);
    }
}

void player_app_refuse_homebrew_elsewhere(PlayerApp *app, const PlayerPsnPackage *package,
                                          char *log_line, size_t log_line_size) {
    char other[MAX_PATH_LEN];
    char shown[MAX_PATH_LEN];
    char message[sizeof(app->last_error.message)];
    const char *title;
    PlayerView back = VIEW_LIBRARY;
    bool in_library;
    if (!app || !package) return;
    title = package->title[0] ? package->title : "Homebrew";
    other[0] = '\0';
    shown[0] = '\0';
    /* Asked again: what is beside the image now is what the card's action deletes. */
    (void)nk_pbp_homebrew_other_source(package->pbp_path, package->iso_path, other,
                                       sizeof(other));
    if (other[0]) (void)player_display_text(other, shown, sizeof(shown));
    in_library = player_app_find_game_by_disc_id(app, package->disc_id) >= 0;
    player_homebrew_elsewhere_text(message, sizeof(message), in_library, title,
                                   package->disc_id, shown);
    /* The log line names the title and what clears the stop, not the folder: stderr can be
       player-output.txt, which a problem report collects (review of #2426's fixes, S2). */
    if (log_line && log_line_size) {
        player_homebrew_elsewhere_text(log_line, log_line_size, in_library, title,
                                       package->disc_id, "");
    }
    if (app->active_view == VIEW_SETUP_WIZARD) {
        player_app_wizard_reset_extraction(app);
        app->wizard.iso_selected = false;
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "HOMEBREW_ALREADY_ADDED: %.120s was added before from another folder.", title);
        back = VIEW_SETUP_WIZARD;
    }
    player_app_set_error(app, "HOMEBREW_ALREADY_ADDED", "Program added from another folder",
                         message, "Choose another disc", back);
    if (!in_library && player_homebrew_key_valid(package->disc_id)) {
        snprintf(app->last_error.subject_disc_id, sizeof(app->last_error.subject_disc_id), "%s",
                 package->disc_id);
        app->last_error.retry = PLAYER_ERROR_RETRY_DELETE_KEPT;
    }
}

bool player_app_delete_kept_homebrew(PlayerApp *app, const char *key, char *error,
                                     size_t error_size) {
    char data_root[NK_MAX_PATH];
    char iso_path[MAX_PATH_LEN];
    char library_path[NK_MAX_PATH];
    char problem[512];
    NkFileLock lock;
    bool locked = false;
    bool ok;
    if (error && error_size) error[0] = '\0';
    if (!app || !player_homebrew_key_valid(key)) {
        if (error && error_size) snprintf(error, error_size, "That is not a program's key.");
        return false;
    }
    if (player_app_find_game_by_disc_id(app, key) >= 0) {
        if (error && error_size) {
            snprintf(error, error_size, "%s is in the library. Remove it there with \"Also "
                     "delete the decrypted files and disc copy\" ticked.", key);
        }
        return false;
    }
    if (!nk_platform_get_app_data_dir(data_root, sizeof(data_root)) ||
        !player_psn_disc_iso_path(iso_path, sizeof(iso_path), data_root, key)) {
        if (error && error_size) {
            snprintf(error, error_size, "Nakagawa's data folder could not be found.");
        }
        return false;
    }
    /* Another player may have added the title since this library was read: the file is read
       again under the library lock, held while the files are deleted. The lock is taken even
       while there is no library file yet, since another player can make one with this title
       in it (audit 2026-11-17). */
    if (player_library_file_path(app, library_path, sizeof(library_path))) {
        GameRecord *probe = (GameRecord *)calloc(1, sizeof(*probe));
        PlayerLibraryFileImages images = PLAYER_LIBRARY_FILE_UNREADABLE;
        if (nk_library_lock_acquire(&lock, library_path, NK_LIBRARY_LOCK_TIMEOUT_MS) != NK_OK) {
            free(probe);
            if (error && error_size) {
                snprintf(error, error_size, "The library is in use by another program. "
                         "Try again in a moment.");
            }
            return false;
        }
        locked = true;
        if (probe) {
            snprintf(probe->disc_id, sizeof(probe->disc_id), "%s", key);
            images = nk_platform_path_missing(library_path)
                ? PLAYER_LIBRARY_FILE_NO_OTHER_IMAGE
                : player_library_file_other_image(NULL, probe, library_path);
            free(probe);
        }
        if (images != PLAYER_LIBRARY_FILE_NO_OTHER_IMAGE) {
            nk_platform_file_lock_release(&lock);
            if (error && error_size) {
                snprintf(error, error_size, images == PLAYER_LIBRARY_FILE_OTHER_IMAGE
                         ? "%s is in the library again. Remove it there with \"Also delete the "
                           "decrypted files and disc copy\" ticked."
                         : "The library file could not be read, so nothing was deleted (%s).",
                         key);
            }
            return false;
        }
    }
    ok = nk_pbp_homebrew_delete_import(iso_path, problem, sizeof(problem));
    if (locked) nk_platform_file_lock_release(&lock);
    if (!ok && error && error_size) snprintf(error, error_size, "%s", problem);
    return ok;
}

/* The card's "Delete kept copy": on success, back where the program was picked, saying so. */
static bool player_app_delete_kept_from_error(PlayerApp *app) {
    char key[sizeof(app->last_error.subject_disc_id)];
    char error[PLAYER_ERROR_DETAILS_MAX];
    PlayerView back = app->last_error.return_view;
    snprintf(key, sizeof(key), "%s", app->last_error.subject_disc_id);
    player_dev_log_add(app, "error", "%s: delete the kept copy of %s",
                       app->last_error.error_code, key);
    if (!player_app_delete_kept_homebrew(app, key, error, sizeof(error))) {
        player_app_set_error(app, "HOMEBREW_KEPT_COPY_NOT_DELETED", "Kept copy not deleted",
                             error, "Back", back);
        return true;
    }
    player_app_set_view(app, back);
    if (back == VIEW_SETUP_WIZARD) {
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "The kept copy of %s was deleted. Add the program's EBOOT.PBP again.", key);
    } else {
        snprintf(app->library_notice, sizeof(app->library_notice),
                 "The kept copy of %s was deleted. Add the program's EBOOT.PBP again.", key);
    }
    return true;
}

static bool player_homebrew_package_inspect(const char *pbp_path, const NkPbpInfo *info,
                                            PlayerPsnPackage *package,
                                            char *code, size_t code_size,
                                            char *message, size_t message_size) {
    NkPspCtx ctx;
    NkPbpHomebrew program;
    char label[160];
    char data_root[NK_MAX_PATH];
    char view_root[MAX_PATH_LEN];
    char folder[NK_PBP_HOMEBREW_FOLDER_NAME_MAX + 1u];
    char problem[512];
    char other[MAX_PATH_LEN];
    int rc;
    snprintf(label, sizeof(label), "%.120s", info->title[0] ? info->title : "This package");
    nk_psp_ctx_init(&ctx, NULL);
    rc = nk_pbp_homebrew_inspect_file(&ctx, pbp_path, info, &program);
    if (rc == NK_PSP_ERR_UNSUPPORTED && program.kind == NK_PBP_HB_ENCRYPTED) {
        player_psn_result(code, code_size, "PBP_ENCRYPTED_EXECUTABLE_UNSUPPORTED", message,
                          message_size,
                          "%s holds an encrypted program. Only unencrypted homebrew is imported "
                          "from a package; add a disc image (.iso) of a game instead.", label);
        return false;
    }
    if (rc == NK_PSP_ERR_UNSUPPORTED && program.kind == NK_PBP_HB_KERNEL_MODE) {
        player_psn_result(code, code_size, "HOMEBREW_KERNEL_MODE_UNSUPPORTED", message,
                          message_size,
                          "%s is kernel-mode homebrew or a custom-firmware plugin. It needs the "
                          "PSP's kernel and firmware, which Nakagawa deliberately doesn't "
                          "emulate or carry.", label);
        return false;
    }
    if (rc == NK_PSP_ERR_INPUT) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The package could not be read. Check that the file is complete "
                          "and try again.");
        return false;
    }
    if (rc != NK_PSP_OK) {
        player_psn_result(code, code_size, "PBP_PACKAGE_UNSUPPORTED", message, message_size,
                          "%s is a PSP package Nakagawa can't open. Only unencrypted homebrew "
                          "and PSN releases of UMD games are added from a package.", label);
        return false;
    }
    if (!nk_platform_get_app_data_dir(data_root, sizeof(data_root))) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "Nakagawa's data folder could not be found.");
        return false;
    }
    if (!player_psn_disc_iso_path(package->iso_path, sizeof(package->iso_path), data_root,
                                  program.key) ||
        strlen(pbp_path) >= sizeof(package->pbp_path)) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The path to Nakagawa's data folder is too long.");
        return false;
    }
    /* The folder the package is in comes with it, as the program's Memory Stick folder. */
    if (!nk_pbp_homebrew_view_root(package->iso_path, view_root, sizeof(view_root))) {
        package->iso_path[0] = '\0';
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The path to Nakagawa's data folder is too long.");
        return false;
    }
    if (!nk_pbp_homebrew_check_folder(pbp_path, view_root, problem, sizeof(problem)) ||
        !nk_pbp_homebrew_folder_name(pbp_path, folder, sizeof(folder), problem,
                                     sizeof(problem)) ||
        !nk_pbp_homebrew_program_named(pbp_path, problem, sizeof(problem))) {
        package->iso_path[0] = '\0';
        player_psn_result(code, code_size, "HOMEBREW_FOLDER_UNSUPPORTED", message, message_size,
                          "%s", problem);
        return false;
    }
    if (!player_homebrew_key_free(package->iso_path, program.identity_sha256)) {
        player_homebrew_key_taken(program.key, package->iso_path, code, code_size, message,
                                  message_size);
        package->iso_path[0] = '\0';
        return false;
    }
    if (nk_pbp_homebrew_other_source(pbp_path, package->iso_path, other, sizeof(other))) {
        player_homebrew_already_added(info->title[0] ? info->title : "Homebrew", program.key,
                                      other, code, code_size, message, message_size);
        /* The package names the program, so the player can say what clears the stop. */
        snprintf(package->pbp_path, sizeof(package->pbp_path), "%s", pbp_path);
        snprintf(package->disc_id, sizeof(package->disc_id), "%s", program.key);
        snprintf(package->title, sizeof(package->title), "%s",
                 info->title[0] ? info->title : "Homebrew");
        package->homebrew = true;
        return false;
    }
    snprintf(package->pbp_path, sizeof(package->pbp_path), "%s", pbp_path);
    snprintf(package->disc_id, sizeof(package->disc_id), "%s", program.key);
    snprintf(package->identity_sha256, sizeof(package->identity_sha256), "%s",
             program.identity_sha256);
    snprintf(package->title, sizeof(package->title), "%s",
             info->title[0] ? info->title : "Homebrew");
    package->homebrew = true;
    package->iso_ready = player_homebrew_iso_ready(package->iso_path, program.key,
                                                   program.identity_sha256, folder, pbp_path,
                                                   view_root);
    return true;
}

bool player_psn_package_inspect(const char *pbp_path, PlayerPsnPackage *package,
                                char *code, size_t code_size,
                                char *message, size_t message_size) {
    NkPspCtx ctx;
    NkPbpInfo info;
    char label[160];
    char data_root[NK_MAX_PATH];
    int rc;
    if (code != NULL && code_size > 0) code[0] = '\0';
    if (message != NULL && message_size > 0) message[0] = '\0';
    if (package == NULL || pbp_path == NULL) return false;
    memset(package, 0, sizeof(*package));
    nk_psp_ctx_init(&ctx, NULL);
    rc = nk_pbp_identify_file(&ctx, pbp_path, &info);
    player_psn_label(&info, label, sizeof(label));
    switch (rc) {
    case NK_PSP_OK:
        break;
    case NK_PSP_ERR_PSONE:
        player_psn_result(code, code_size, "PSONE_CLASSIC_UNSUPPORTED", message, message_size,
                          "%s is a PSOne Classic: a PlayStation game for the PSP's PS1 "
                          "emulator. Nakagawa recompiles PSP games only, so it can't add "
                          "this package.", label);
        return false;
    case NK_PSP_ERR_FIRMWARE:
        player_psn_result(code, code_size, "FIRMWARE_OUT_OF_SCOPE", message, message_size,
                          "This package is PSP system software (a firmware update). "
                          "Nakagawa refuses it as firmware.");
        return false;
    case NK_PSP_ERR_UNSUPPORTED:
        if (info.payload == NK_PBP_PAYLOAD_OTHER) {
            return player_homebrew_package_inspect(pbp_path, &info, package, code, code_size,
                                                   message, message_size);
        }
        player_psn_result(code, code_size, "PBP_PACKAGE_UNSUPPORTED", message, message_size,
                          "%s is a PSP package Nakagawa can't open yet. Only PSN releases "
                          "of UMD games are converted; add a disc image (.iso) of the game "
                          "instead.", label);
        return false;
    case NK_PSP_ERR_INPUT:
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The package could not be read. Check that the file is complete "
                          "and try again.");
        return false;
    default:
        player_psn_result(code, code_size, "PBP_PACKAGE_UNSUPPORTED", message, message_size,
                          "The file is not a PSP package Nakagawa can read: %.200s",
                          ctx.message);
        return false;
    }
    if (!player_psn_disc_id_valid(info.disc_id)) {
        player_psn_result(code, code_size, "PBP_PACKAGE_UNSUPPORTED", message, message_size,
                          "%s does not name a valid disc ID, so Nakagawa can't keep its "
                          "disc image apart from other games.", label);
        return false;
    }
    if (!nk_platform_get_app_data_dir(data_root, sizeof(data_root))) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "Nakagawa's data folder could not be found.");
        return false;
    }
    if (!player_psn_disc_iso_path(package->iso_path, sizeof(package->iso_path), data_root,
                                  info.disc_id) ||
        strlen(pbp_path) >= sizeof(package->pbp_path)) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The path to Nakagawa's data folder is too long.");
        return false;
    }
    snprintf(package->pbp_path, sizeof(package->pbp_path), "%s", pbp_path);
    snprintf(package->disc_id, sizeof(package->disc_id), "%s", info.disc_id);
    snprintf(package->title, sizeof(package->title), "%s", info.title);
    /* iso_ready stays false: whether a conversion in place is this package's needs the
       package's identity, read whole on the conversion worker (player_psn_package_convert),
       never here on the UI thread. */
    return true;
}

typedef struct {
    const PlayerPsnConvertCallbacks *callbacks;
} PlayerPsnBridge;

static void player_psn_bridge_progress(void *user, uint64_t done, uint64_t total) {
    const PlayerPsnBridge *bridge = (const PlayerPsnBridge *)user;
    if (bridge->callbacks != NULL && bridge->callbacks->on_progress != NULL) {
        bridge->callbacks->on_progress(done, total, bridge->callbacks->userdata);
    }
}

static int player_psn_bridge_cancelled(void *user) {
    const PlayerPsnBridge *bridge = (const PlayerPsnBridge *)user;
    return bridge->callbacks != NULL && bridge->callbacks->is_cancelled != NULL &&
           bridge->callbacks->is_cancelled(bridge->callbacks->userdata);
}

static bool player_disc_bridge_cancelled(void *user) {
    return player_psn_bridge_cancelled(user) != 0;
}

static void player_disc_bridge_progress(uint64_t done, uint64_t total, void *user) {
    player_psn_bridge_progress(user, done, total);
}

/* The homebrew half of the conversion (#2143): the package is read again, so a file changed
   since it was inspected is refused rather than converted under the wrong key. */
static bool player_homebrew_package_convert(const PlayerPsnPackage *package,
                                            const PlayerPsnConvertCallbacks *callbacks,
                                            char *code, size_t code_size,
                                            char *message, size_t message_size) {
    NkPspCtx ctx;
    NkPbpInfo info;
    NkPbpHomebrew program;
    PlayerPsnBridge bridge;
    NkNpumdimgCallbacks hooks;
    bool had_image = false;
    bool fresh = false;
    int rc;
    bridge.callbacks = callbacks;
    hooks.on_progress = player_psn_bridge_progress;
    hooks.is_cancelled = player_psn_bridge_cancelled;
    hooks.user = &bridge;
    nk_psp_ctx_init(&ctx, NULL);
    rc = nk_pbp_identify_file(&ctx, package->pbp_path, &info);
    if (rc != NK_PSP_ERR_UNSUPPORTED || info.payload != NK_PBP_PAYLOAD_OTHER) {
        player_psn_result(code, code_size, "PBP_PACKAGE_UNSUPPORTED", message, message_size,
                          "The package changed after it was checked. Add it again.");
        return false;
    }
    /* The folder first, then the image: an image is never left without its folder, and a
       launch refuses one that is (NK_PBP_HB_VIEW_MISSING). */
    {
        char view_root[MAX_PATH_LEN];
        char problem[512];
        char other[MAX_PATH_LEN];
        had_image = !nk_platform_path_missing(package->iso_path);
        /* Only an attempt that found nothing of an earlier import may take everything away
           when it fails: one that found its record, view, staging copy or seed records
           leaves them, so the first folder's stop holds (review of #2426's fixes, S1). */
        fresh = !had_image && !nk_pbp_homebrew_import_present(package->iso_path);
        problem[0] = '\0';
        /* Checked again here, before anything is written: another program's image may
           have arrived under the key since the inspection, or this one from another
           folder. */
        if (!player_homebrew_key_free(package->iso_path, package->identity_sha256)) {
            player_homebrew_key_taken(package->disc_id, package->iso_path, code, code_size,
                                      message, message_size);
            return false;
        }
        if (nk_pbp_homebrew_other_source(package->pbp_path, package->iso_path, other,
                                         sizeof(other))) {
            player_homebrew_already_added(package->title, package->disc_id, other, code,
                                          code_size, message, message_size);
            return false;
        }
        if (!nk_pbp_homebrew_view_root(package->iso_path, view_root, sizeof(view_root)) ||
            !nk_pbp_homebrew_write_view(package->pbp_path, view_root, &hooks, problem,
                                        sizeof(problem))) {
            bool cancelled = callbacks != NULL && callbacks->is_cancelled != NULL &&
                             callbacks->is_cancelled(callbacks->userdata);
            if (cancelled) {
                player_psn_result(code, code_size, "CANCELLED", message, message_size,
                                  "The import was cancelled, and nothing was kept.");
            } else {
                fprintf(stderr, "[PLAYER] homebrew folder copy stopped: %s\n", problem);
                player_psn_result(code, code_size, "HOMEBREW_FOLDER_UNSUPPORTED", message,
                                  message_size, "The package's folder could not be copied: "
                                  "%.300s Nothing was kept.", problem);
            }
            return false;
        }
        rc = nk_pbp_homebrew_convert_file(&ctx, package->pbp_path, &info, package->iso_path,
                                          &hooks, &program);
        if (rc == NK_PSP_OK && (strcmp(program.key, package->disc_id) != 0 ||
                                strcmp(program.identity_sha256, package->identity_sha256) != 0)) {
            if (had_image) {
                (void)nk_remove_utf8(package->iso_path);
                (void)nk_platform_remove_tree(view_root, NULL);
            } else if (fresh) {
                (void)nk_pbp_homebrew_delete_import(package->iso_path, NULL, 0u);
            } else {
                (void)nk_remove_utf8(package->iso_path);
            }
            player_psn_result(code, code_size, "PBP_PACKAGE_UNSUPPORTED", message, message_size,
                              "The package changed after it was checked. Add it again.");
            return false;
        }
        if (rc == NK_PSP_OK) return true;
        /* A first import keeps nothing, its source record included (cold read of #2426,
           finding 2); an earlier image of the same program (the same key) keeps the new
           folder, which belongs to it; and an earlier import whose image has gone keeps its
           record and folder copy. */
        if (fresh) (void)nk_pbp_homebrew_delete_import(package->iso_path, NULL, 0u);
    }
    /* With an earlier image, the new folder copy stays with it (review of #2426, N5). */
    if (rc == NK_PSP_ERR_CANCELLED) {
        player_psn_result(code, code_size, nk_psp_status_name(rc), message, message_size,
                          "The conversion was cancelled, and the partial disc image was "
                          "removed.%s", had_image ? " The earlier disc image stays, with the "
                          "new copy of the program's folder."
                          : fresh ? "" : " The copy of the program's folder and the record of "
                          "where it was added from stay.");
        return false;
    }
    fprintf(stderr, "[PLAYER] homebrew package conversion stopped: %s: %s\n",
            nk_psp_status_name(rc), ctx.message);
    player_psn_result(code, code_size, nk_psp_status_name(rc), message, message_size,
                      "The package could not be turned into a disc image: %.200s. %s",
                      ctx.message, had_image ? "The earlier disc image stays, with the new "
                      "copy of the program's folder."
                      : fresh ? "Nothing was kept." : "The copy of the program's folder and "
                      "the record of where it was added from stay.");
    return false;
}

/* A failed identity read (the first or the second) as the conversion's result. */
static void player_psn_identity_failed(const NkDiscExpandStatus *status, bool image_removed,
                                       char *code, size_t code_size,
                                       char *message, size_t message_size) {
    if (strcmp(status->code, NK_DISC_CANCELLED) == 0) {
        player_psn_result(code, code_size, "CANCELLED", message, message_size,
                          image_removed ? "The conversion was cancelled, and the disc image it "
                                          "made was removed."
                                        : "The conversion was cancelled before anything was "
                                          "written.");
        return;
    }
    fprintf(stderr, "[PLAYER] PSN package could not be read: %s: %s\n", status->code,
            status->message);
    player_psn_result(code, code_size, status->code, message, message_size, "%s",
                      status->message);
}

/* The retail conversion while the caller holds the package open with writes denied. Its
   stamp is taken before anything reads it; its identity is read whole on the worker on
   every add, and the image in place is used only when its record names this identity
   (F-f6233fe0). A new image is recorded only when the package still has its stamp and,
   read a second time, the same identity: a package rewritten during the conversion is
   refused and its image removed. */
static bool player_psn_retail_convert(const PlayerPsnPackage *package,
                                      const PlayerPsnConvertCallbacks *callbacks,
                                      char *code, size_t code_size,
                                      char *message, size_t message_size) {
    char key_error[160];
    char label[160];
    char identity[NK_DISC_IDENTITY_CHARS + 1];
    const char *status;
    NkKeystore *keys;
    NkPspCtx ctx;
    NkPbpInfo info;
    PlayerPsnBridge bridge;
    NkNpumdimgCallbacks hooks;
    NkDiscSourceStamp stamp;
    NkDiscExpandStatus identity_status;
    NkDiscExpandCallbacks identity_hooks = { player_disc_bridge_progress,
                                             player_disc_bridge_cancelled, &bridge };
    int rc;
    bridge.callbacks = callbacks;
    if (!nk_disc_source_stamp(package->pbp_path, &stamp)) {
        player_psn_result(code, code_size, NK_DISC_READ_FAILED, message, message_size,
                          "The package could not be read. Check that the drive it is on is "
                          "connected, then add it again.");
        return false;
    }
    if (!nk_disc_file_identity(package->pbp_path, &identity_hooks, identity, NULL,
                               &identity_status) ||
        !nk_disc_source_unchanged(package->pbp_path, &stamp, &identity_status)) {
        player_psn_identity_failed(&identity_status, false, code, code_size, message,
                                   message_size);
        return false;
    }
    if (!nk_platform_path_missing(package->iso_path) &&
        player_psn_iso_from_package(package->iso_path, identity)) {
        nk_psp_ctx_init(&ctx, NULL);
        if (nk_npumdimg_check_iso_file(&ctx, package->iso_path, package->disc_id) == NK_PSP_OK) {
            return true;
        }
    }
    keys = nk_keystore_create();
    if (keys == NULL ||
        nk_keystore_load_builtin(keys, key_error, sizeof(key_error)) != NK_PSP_OK) {
        nk_keystore_free(keys);
        player_psn_result(code, code_size, "INTERNAL_ERROR", message, message_size,
                          "%s", keys ? key_error : "Out of memory.");
        return false;
    }
    hooks.on_progress = player_psn_bridge_progress;
    hooks.is_cancelled = player_psn_bridge_cancelled;
    hooks.user = &bridge;
    nk_psp_ctx_init(&ctx, keys);
    /* The record of the earlier package goes first, so an image this conversion does not
       finish is never taken for this package's or the earlier one's. */
    {
        char sidecar[NK_MAX_PATH + 16];
        if (!player_psn_source_path(sidecar, sizeof(sidecar), package->iso_path)) {
            nk_keystore_free(keys);
            player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                              "The path to Nakagawa's data folder is too long.");
            return false;
        }
        (void)nk_remove_utf8(sidecar);
    }
    rc = nk_npumdimg_convert_file(&ctx, package->pbp_path, package->iso_path, &hooks, &info);
    nk_keystore_free(keys);
    if (rc == NK_PSP_OK) {
        /* The bytes recorded are the bytes converted. */
        if (!nk_disc_source_unchanged(package->pbp_path, &stamp, &identity_status) ||
            !nk_disc_identity_unchanged(package->pbp_path, &identity_hooks, identity,
                                        &identity_status)) {
            (void)nk_remove_utf8(package->iso_path);
            player_psn_identity_failed(&identity_status, true, code, code_size, message,
                                       message_size);
            return false;
        }
        if (player_psn_record_package(package->iso_path, identity)) return true;
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The disc image was made, but the record of the package it came from "
                          "could not be written beside it in Nakagawa's data folder, so the "
                          "package is converted again the next time it is picked.");
        return false;
    }
    status = nk_psp_status_name(rc);
    if (rc == NK_PSP_ERR_CANCELLED) {
        player_psn_result(code, code_size, status, message, message_size,
                          "The conversion was cancelled, and the partial disc image was "
                          "removed.");
        return false;
    }
    fprintf(stderr, "[PLAYER] PSN package conversion stopped: %s: %s\n", status, ctx.message);
    player_psn_label(&info, label, sizeof(label));
    player_psn_result(code, code_size, status, message, message_size,
                      "%s could not be turned into a disc image: %s. Nothing was kept.",
                      label, rc == NK_PSP_ERR_CONTEXT
                          ? "it is tied to the PSP that downloaded it"
                          : player_decrypt_plain_reason(status));
    return false;
}

bool player_psn_package_convert(const PlayerPsnPackage *package,
                                const PlayerPsnConvertCallbacks *callbacks,
                                char *code, size_t code_size,
                                char *message, size_t message_size) {
    char directory[NK_MAX_PATH];
    const char *slash;
    FILE *held;
    size_t length;
    bool shared = false;
    bool ok;
    if (code != NULL && code_size > 0) code[0] = '\0';
    if (message != NULL && message_size > 0) message[0] = '\0';
    if (package == NULL || package->iso_path[0] == '\0' || package->pbp_path[0] == '\0') {
        player_psn_result(code, code_size, "INTERNAL_ERROR", message, message_size,
                          "The package was not inspected first.");
        return false;
    }
    slash = strrchr(package->iso_path, nk_platform_path_separator());
    length = slash != NULL ? (size_t)(slash - package->iso_path) : 0u;
    if (length == 0u || length >= sizeof(directory)) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The disc image's folder could not be named.");
        return false;
    }
    memcpy(directory, package->iso_path, length);
    directory[length] = '\0';
    if (!nk_platform_mkdir_p_private(directory)) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "The disc image's folder could not be made in Nakagawa's data "
                          "folder.");
        return false;
    }
    if (package->homebrew) {
        return player_homebrew_package_convert(package, callbacks, code, code_size, message,
                                               message_size);
    }
    /* Held until the conversion ends: on Windows (a local volume, or a server that enforces
       share modes) nothing can write to, replace or delete the package meanwhile. Elsewhere,
       or when another program already has it open for writing, a writer is not stopped; the
       stamp and the second identity find any change. */
    errno = 0;
    held = nk_platform_open_read_deny_writes(package->pbp_path, &shared);
    if (held == NULL) {
        player_psn_result(code, code_size, NK_DISC_READ_FAILED, message, message_size,
                          errno == EACCES
                              ? "Access to the package was denied, so it could not be read. "
                                "Check that your account may read the file (its permissions), "
                                "then add it again."
                              : "The package could not be opened for reading. Check that the "
                                "drive it is on is connected, then add it again.");
        return false;
    }
    if (shared) {
        fprintf(stderr, "[PLAYER] The package is open in another program, so it is read twice "
                        "to check that it does not change while it is converted.\n");
    }
    ok = player_psn_retail_convert(package, callbacks, code, code_size, message, message_size);
    fclose(held);
    return ok;
}

bool player_disc_image_inspect(const char *image_path, PlayerPsnPackage *package,
                               char *code, size_t code_size,
                               char *message, size_t message_size) {
    char data_root[NK_MAX_PATH];
    NkDiscImport probe;
    NkDiscExpandStatus status;
    if (code != NULL && code_size > 0) code[0] = '\0';
    if (message != NULL && message_size > 0) message[0] = '\0';
    if (package == NULL || image_path == NULL) return false;
    memset(package, 0, sizeof(*package));
    if (strlen(image_path) >= sizeof(package->pbp_path)) {
        player_psn_result(code, code_size, NK_DISC_READ_FAILED, message, message_size,
                          "The path to the disc image is too long.");
        return false;
    }
    if (!nk_platform_get_app_data_dir(data_root, sizeof(data_root))) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "Nakagawa's data folder could not be found.");
        return false;
    }
    if (!nk_disc_import_probe(image_path, data_root, &probe, &status)) {
        player_psn_result(code, code_size, status.code, message, message_size, "%s",
                          status.message);
        return false;
    }
    snprintf(package->pbp_path, sizeof(package->pbp_path), "%s", image_path);
    package->disc_format = probe.format;
    return true;
}

bool player_disc_image_expand(PlayerPsnPackage *package,
                              const PlayerPsnConvertCallbacks *callbacks,
                              char *code, size_t code_size,
                              char *message, size_t message_size) {
    char data_root[NK_MAX_PATH];
    NkDiscImport result;
    NkDiscExpandStatus status;
    PlayerPsnBridge bridge;
    NkDiscExpandCallbacks hooks;
    if (code != NULL && code_size > 0) code[0] = '\0';
    if (message != NULL && message_size > 0) message[0] = '\0';
    if (package == NULL || package->pbp_path[0] == '\0' ||
        package->disc_format == NK_DISC_FORMAT_NONE) {
        player_psn_result(code, code_size, "INTERNAL_ERROR", message, message_size,
                          "The disc image was not checked first.");
        return false;
    }
    if (!nk_platform_get_app_data_dir(data_root, sizeof(data_root))) {
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "Nakagawa's data folder could not be found.");
        return false;
    }
    /* The library as saved now: a prototype disc whose entry holds its v1 key is
       expanded into that key's folder, the one the entry's checks and removal use. */
    NkLibrary *library = (NkLibrary *)malloc(sizeof(*library));
    if (library == NULL) {
        player_psn_result(code, code_size, "INTERNAL_ERROR", message, message_size,
                          "Out of memory reading the library.");
        return false;
    }
    nk_library_init(library);
    if (nk_library_load(library, package->library_path[0] ? package->library_path : NULL) !=
        NK_OK) {
        free(library);
        player_psn_result(code, code_size, "IO_FAILURE", message, message_size,
                          "Nakagawa's library could not be read, so the folder this disc image "
                          "belongs in can't be chosen. Nothing was changed.");
        return false;
    }
    bridge.callbacks = callbacks;
    hooks.on_progress = player_disc_bridge_progress;
    hooks.is_cancelled = player_disc_bridge_cancelled;
    hooks.user = &bridge;
    bool imported = nk_disc_import_expecting(package->pbp_path, data_root, library->entries,
                                             library->count, package->expect_disc, &hooks,
                                             &result, &status);
    free(library);
    if (!imported) {
        if (strcmp(status.code, NK_DISC_CANCELLED) != 0) {
            fprintf(stderr, "[PLAYER] Disc image expansion stopped: %s: %s\n", status.code,
                    status.message);
        }
        player_psn_result(code, code_size, status.code, message, message_size, "%s",
                          status.message);
        return false;
    }
    snprintf(package->iso_path, sizeof(package->iso_path), "%s", result.iso_path);
    snprintf(package->disc_id, sizeof(package->disc_id), "%s", result.disc_id);
    package->iso_ready = true;
    package->reused = result.reused;
    return true;
}

void player_app_psn_conversion_begin(PlayerApp *app, const PlayerPsnPackage *package) {
    if (app == NULL || package == NULL) return;
    app->psn_package = *package;
    app->psn_conversion_return_view = app->active_view;
    app->psn_conversion_active = true;
    app->psn_conversion_requested = true;
    player_app_wizard_reset_extraction(app);
    memset(&app->inspecting_game, 0, sizeof(app->inspecting_game));
    snprintf(app->inspecting_game.disc_id, sizeof(app->inspecting_game.disc_id), "%s",
             package->disc_id);
    snprintf(app->inspecting_game.title_name, sizeof(app->inspecting_game.title_name), "%s",
             package->title);
    snprintf(app->inspecting_game.iso_path, sizeof(app->inspecting_game.iso_path), "%s",
             package->pbp_path);
    app->active_view = VIEW_SETUP_WIZARD;
    app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
    app->wizard.iso_selected = false;
    app->wizard.is_extracting = true;
    app->wizard.total_files = 1;
    if (package->disc_format != NK_DISC_FORMAT_NONE) {
        const char *name = player_path_base_name(package->pbp_path);
        snprintf(app->wizard.extraction_current_file,
                 sizeof(app->wizard.extraction_current_file), "%.200s", name);
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "Reading %.100s, then expanding it into a plain disc image on this PC "
                 "unless it was added before. That needs as much free space as the game's "
                 ".iso.", name);
    } else if (package->homebrew) {
        snprintf(app->wizard.extraction_current_file,
                 sizeof(app->wizard.extraction_current_file), "%s.iso", package->disc_id);
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "Adding %.120s from its package as a disc image on this PC…",
                 package->title[0] ? package->title : "the homebrew");
    } else {
        snprintf(app->wizard.extraction_current_file,
                 sizeof(app->wizard.extraction_current_file), "%s.iso", package->disc_id);
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                 "Converting %.120s (%s) from its PSN package into a disc image on this PC…",
                 package->title[0] ? package->title : "the game", package->disc_id);
    }
}

bool player_app_psn_conversion_take_request(PlayerApp *app) {
    if (app == NULL || !app->psn_conversion_requested) return false;
    app->psn_conversion_requested = false;
    return true;
}

void player_app_psn_conversion_progress(PlayerApp *app, uint64_t done_bytes,
                                        uint64_t total_bytes) {
    int percent;
    if (app == NULL || !app->psn_conversion_active) return;
    percent = total_bytes > 0u ? (int)((done_bytes * 100u) / total_bytes) : 0;
    player_app_wizard_set_extraction_progress(app, percent,
                                              done_bytes >= total_bytes ? 1 : 0, 1, NULL);
}

void player_app_psn_conversion_finish(PlayerApp *app) {
    if (app == NULL) return;
    app->psn_conversion_active = false;
    app->psn_conversion_requested = false;
    player_app_wizard_reset_extraction(app);
    app->wizard.status_message[0] = '\0';
    app->active_view = app->psn_conversion_return_view;
    if (app->active_view == VIEW_SETUP_WIZARD) {
        app->wizard.step = WIZARD_STEP_SELECT_GAME;
        app->wizard.iso_selected = false;
    }
}

static PlayerDecryptedEbootState player_find_decrypted_eboot(
    const char *runtime_root, const char *disc_id, char *directory,
    size_t directory_size, char *elf_path, size_t elf_path_size) {
    if (!player_decrypted_eboot_paths(runtime_root, disc_id, directory,
                                      directory_size, elf_path, elf_path_size)) {
        return PLAYER_DECRYPTED_EBOOT_PATH_INVALID;
    }
    FILE *file = nk_fopen_utf8(elf_path, "rb");
    if (!file) return PLAYER_DECRYPTED_EBOOT_MISSING;
    fclose(file);
    return player_is_usable_mips_elf32(elf_path, false)
        ? PLAYER_DECRYPTED_EBOOT_VALID : PLAYER_DECRYPTED_EBOOT_INVALID;
}

/* Issue #308 guest-module readiness: the disc's own PRX modules are resolved
   through the same per-title folder as the executable, one module at a time
   and fail closed per module.  An encrypted module with no copy there is
   decrypted from the disc with the built-in game tables (#295); a plain copy
   the user put there always wins.  CFW patch-module exclusion stays the
   intake route's named job. */
/* Disc surveys found 35+ PRXs in one folder; 256 covers that count with a
   fixed upper bound for malformed images. */
#define PLAYER_MAX_GUEST_MODULES 256

typedef struct {
    char name[256];       /* host name: keys the copy in the per-title folder */
    char disc_name[256];  /* the file's own name on the disc */
    char rel_path[NK_ISO_MODULE_TREE_MAX_PATH_BYTES];  /* identity: its disc path */
    uint32_t lba;
    uint32_t size;
    bool encrypted;
    bool shared_name;     /* another file in the module tree carries disc_name */
} PlayerModuleCandidate;

typedef enum {
    PLAYER_MODULE_SCAN_OK = 0,
    PLAYER_MODULE_SCAN_CANDIDATE_LIMIT,
    PLAYER_MODULE_SCAN_DUPLICATE_NAME,
    PLAYER_MODULE_SCAN_DIRECTORY_LIMIT,
    PLAYER_MODULE_SCAN_PATH_LIMIT,
    PLAYER_MODULE_SCAN_INVALID_TREE,
    PLAYER_MODULE_SCAN_OPEN_FAILED,
    PLAYER_MODULE_SCAN_INVALID_ARGUMENT,
    PLAYER_MODULE_SCAN_CALLBACK_STOPPED
} PlayerModuleScanStatus;

static bool player_name_equals_ignore_case(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == *b;
}

static bool player_name_has_suffix_ignore_case(const char *name,
                                               const char *suffix) {
    size_t name_len = strlen(name);
    size_t suffix_len = strlen(suffix);
    return name_len >= suffix_len &&
           player_name_equals_ignore_case(name + (name_len - suffix_len), suffix);
}

/* A disc directory entry names a file looked up under the private per-title
 * folder, and a crafted image controls those bytes. Accept only the
 * rule the tooling applies (tools/title_manifest.py FILENAME_RE and
 * WINDOWS_RESERVED): an alphanumeric first character, then [A-Za-z0-9._-],
 * at most 128 characters, no trailing dot, no reserved Windows device name. So
 * "..\\x.prx", "a/b.prx" or "CON.prx" can never leave or alias that folder. */
bool player_module_name_is_safe(const char *name) {
    static const char *const reserved[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    size_t len = strlen(name);
    if (len == 0 || len > 128 || name[len - 1] == '.') return false;
    if (!isalnum((unsigned char)name[0])) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    size_t base_len = strcspn(name, ".");
    for (size_t r = 0; r < sizeof(reserved) / sizeof(reserved[0]); r++) {
        if (strlen(reserved[r]) != base_len) continue;
        size_t k = 0;
        while (k < base_len &&
               toupper((unsigned char)name[k]) == (unsigned char)reserved[r][k]) k++;
        if (k == base_len) return false;
    }
    return true;
}

static bool player_module_name_is_executable(const char *name,
                                             const char *selected_name) {
    return player_name_equals_ignore_case(name, "EBOOT.BIN") ||
           player_name_equals_ignore_case(name, "BOOT.BIN") ||
           player_name_equals_ignore_case(name, "EBOOT.OLD") ||
           (selected_name != NULL && selected_name[0] != '\0' &&
            player_name_equals_ignore_case(name, selected_name));
}

/* One to four segments, each and all together within 64 MiB, at least one not
 * empty. A segment may be empty: small user libraries declare a data segment of
 * size 0 when they have no data. Mirrors _prx_container_header_supported in
 * tools/nk_core/iso_inspect.py. */
static bool player_prx_header_supported(const unsigned char *header,
                                        uint32_t header_size) {
    if (header_size < 0x64 || header[0x27] < 1 || header[0x27] > 4) return false;
    uint32_t total = 0;
    for (uint32_t i = 0; i < header[0x27]; i++) {
        uint32_t value = player_read_le32(header + 0x54 + i * 4);
        if (value > 64u * 1024u * 1024u) return false;
        total += value;
    }
    return total > 0 && total <= 64u * 1024u * 1024u;
}

/* The shared PSP ELF32/MIPS layout rule (nk_iso.c) for a module still inside the ISO. */
static bool player_iso_elf32_mips_usable(NkIsoReader *reader, uint32_t lba,
                                         uint32_t size, bool module) {
    return nk_iso_elf32_mips_layout_usable(reader, lba, size, module);
}

typedef struct {
    NkIsoReader *reader;
    const char *selected_name;
    PlayerModuleCandidate *modules;
    size_t max_modules;
    size_t count;
    PlayerModuleScanStatus status;
    char *boundary_message;
    size_t boundary_message_size;
} PlayerModuleScanContext;

static bool player_scan_module_entry(const char *member_path,
                                     const NkIsoDirEntry *entry,
                                     void *userdata) {
    PlayerModuleScanContext *context = (PlayerModuleScanContext *)userdata;
    unsigned char header[0x64] = {0};
    uint32_t header_size;
    bool encrypted = false;
    if (entry->multi_extent || !player_module_name_is_safe(entry->name)) return true;
    if (!player_name_has_suffix_ignore_case(entry->name, ".prx") &&
        !player_name_has_suffix_ignore_case(entry->name, ".elf")) return true;
    if (player_module_name_is_executable(entry->name, context->selected_name)) {
        return true;
    }
    if (entry->size < 4u || entry->size > 64u * 1024u * 1024u) return true;
    header_size = entry->size < (uint32_t)sizeof(header)
                      ? entry->size : (uint32_t)sizeof(header);
    if (nk_iso_reader_read(context->reader, entry->lba, 0, header, header_size) !=
        (int)header_size) {
        return true;
    }
    if (memcmp(header, "\x7f" "ELF", 4) == 0) {
        if (!player_iso_elf32_mips_usable(context->reader, entry->lba,
                                         entry->size, true)) {
            return true;
        }
    } else if (memcmp(header, "~PSP", 4) == 0) {
        if (!player_prx_header_supported(header, header_size)) return true;
        encrypted = true;
    } else if (memcmp(header, "~SCE", 4) == 0) {
        encrypted = true;
    } else {
        return true;
    }

    if (context->count >= context->max_modules) {
        context->status = PLAYER_MODULE_SCAN_CANDIDATE_LIMIT;
        snprintf(context->boundary_message, context->boundary_message_size,
                 "DISC_MODULE_CANDIDATE_LIMIT: ISO contains more than %u "
                 "guest-module candidates; larger module sets aren't supported yet.",
                 PLAYER_MAX_GUEST_MODULES);
        return false;
    }
    memset(&context->modules[context->count], 0,
           sizeof(context->modules[context->count]));
    snprintf(context->modules[context->count].name,
             sizeof(context->modules[context->count].name), "%s", entry->name);
    snprintf(context->modules[context->count].disc_name,
             sizeof(context->modules[context->count].disc_name), "%s", entry->name);
    snprintf(context->modules[context->count].rel_path,
             sizeof(context->modules[context->count].rel_path), "%s", member_path);
    context->modules[context->count].lba = entry->lba;
    context->modules[context->count].size = entry->size;
    context->modules[context->count].encrypted = encrypted;
    context->count++;
    return true;
}

/* Second pass over the module tree: a candidate whose file name another walked
 * file also carries (ASCII case-insensitively, any folder, any contents) is
 * marked shared. tools/nk_core/iso_inspect.py disc_module_host_names applies
 * the same rule. */
typedef struct {
    PlayerModuleCandidate *modules;
    size_t count;
} PlayerModuleNameShareContext;

static bool player_mark_shared_module_names(const char *member_path,
                                            const NkIsoDirEntry *entry,
                                            void *userdata) {
    PlayerModuleNameShareContext *context = (PlayerModuleNameShareContext *)userdata;
    for (size_t i = 0; i < context->count; i++) {
        PlayerModuleCandidate *module = &context->modules[i];
        if (module->shared_name || strcmp(module->rel_path, member_path) == 0) continue;
        if (player_name_equals_ignore_case(module->disc_name, entry->name)) {
            module->shared_name = true;
        }
    }
    return true;
}

static uint32_t player_fnv1a32_upper(const char *text) {
    uint32_t value = 0x811c9dc5u;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        unsigned char c = *p;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
        value = (value ^ c) * 0x01000193u;
    }
    return value;
}

/* The path-qualified host name of a module whose file name another disc file
 * shares: "<stem>.<FNV-1a 32 of the upper-cased disc path, 8 hex>.<suffix>".
 * Mirrors disc_module_qualified_name in tools/nk_core/iso_inspect.py. Returns false
 * when it does not fit `out`. */
bool player_module_qualified_name(const char *rel_path, const char *disc_name,
                            char *out, size_t out_size) {
    const char *dot = strrchr(disc_name, '.');
    uint32_t digest = player_fnv1a32_upper(rel_path);
    int written;
    if (dot == NULL || dot == disc_name) {
        written = snprintf(out, out_size, "%s.%08x", disc_name, (unsigned)digest);
    } else {
        written = snprintf(out, out_size, "%.*s.%08x%s", (int)(dot - disc_name),
                           disc_name, (unsigned)digest, dot);
    }
    return written > 0 && (size_t)written < out_size;
}

/* Give every candidate its host name and keep the ones that can name a host
 * file: a module keeps its own name unless another file in the walked tree
 * carries it, so two disc folders holding one file name never meet in the
 * per-title folder. Returns false (with the boundary message) when the tree
 * cannot be walked again or two host names would still coincide. */
static bool player_assign_module_host_names(NkIsoReader *reader,
                                            PlayerModuleCandidate *modules,
                                            size_t *count, bool *duplicate,
                                            char *boundary_message,
                                            size_t boundary_message_size) {
    PlayerModuleNameShareContext share;
    size_t kept = 0;
    *duplicate = false;
    share.modules = modules;
    share.count = *count;
    if (nk_iso_reader_walk_module_tree(reader, player_mark_shared_module_names,
                                       &share) != NK_ISO_MODULE_WALK_OK) {
        if (boundary_message && boundary_message_size) {
            snprintf(boundary_message, boundary_message_size,
                     "DISC_MODULE_TREE_INVALID: ISO module directories could "
                     "not be listed safely.");
        }
        return false;
    }
    for (size_t i = 0; i < *count; i++) {
        PlayerModuleCandidate *module = &modules[i];
        if (module->shared_name &&
            (!player_module_qualified_name(module->rel_path, module->disc_name,
                                     module->name, sizeof(module->name)) ||
             !player_module_name_is_safe(module->name))) {
            continue;  /* like an unusable disc name: not a candidate */
        }
        for (size_t j = 0; j < kept; j++) {
            if (player_name_equals_ignore_case(modules[j].name, module->name)) {
                *duplicate = true;
                if (boundary_message && boundary_message_size) {
                    static const char format[] =
                        "DUPLICATE_DISC_MODULE_BASENAME: module host name "
                        "%.200s stands for both %.900s and %.900s; their "
                        "copies would share one file in the per-title folder.";
                    char diagnostic[sizeof(format) + 200 + 900 + 900];
                    snprintf(diagnostic, sizeof(diagnostic), format,
                             module->name, modules[j].rel_path, module->rel_path);
                    nk_shared_text_copy(boundary_message, boundary_message_size, diagnostic,
                                        NK_SHARED_TEXT_COPY_TRUNCATE);
                }
                return false;
            }
        }
        if (kept != i) modules[kept] = *module;
        kept++;
    }
    *count = kept;
    return true;
}

static PlayerModuleScanStatus player_scan_disc_modules(
    const char *iso_path, const char *selected_name,
    PlayerModuleCandidate *modules, size_t max_modules, size_t *out_count,
    char *boundary_message, size_t boundary_message_size) {
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    PlayerModuleScanContext context;
    NkIsoModuleWalkStatus walk_status;
    if (out_count) *out_count = 0;
    if (boundary_message && boundary_message_size) boundary_message[0] = '\0';
    if (reader == NULL) {
        if (boundary_message && boundary_message_size) {
            snprintf(boundary_message, boundary_message_size,
                     "DISC_MODULE_TREE_OPEN_FAILED: ISO could not be opened.");
        }
        return PLAYER_MODULE_SCAN_OPEN_FAILED;
    }
    memset(&context, 0, sizeof(context));
    context.reader = reader;
    context.selected_name = selected_name;
    context.modules = modules;
    context.max_modules = max_modules;
    context.status = PLAYER_MODULE_SCAN_OK;
    context.boundary_message = boundary_message;
    context.boundary_message_size = boundary_message_size;
    walk_status = nk_iso_reader_walk_module_tree(
        reader, player_scan_module_entry, &context);
    if (context.status == PLAYER_MODULE_SCAN_OK &&
        walk_status == NK_ISO_MODULE_WALK_OK) {
        bool duplicate = false;
        if (!player_assign_module_host_names(reader, modules, &context.count,
                                             &duplicate, boundary_message,
                                             boundary_message_size)) {
            context.status = duplicate ? PLAYER_MODULE_SCAN_DUPLICATE_NAME
                                       : PLAYER_MODULE_SCAN_INVALID_TREE;
        }
    }
    nk_iso_reader_close(reader);
    if (out_count) *out_count = context.count;
    if (context.status != PLAYER_MODULE_SCAN_OK) return context.status;
    switch (walk_status) {
    case NK_ISO_MODULE_WALK_OK:
        return PLAYER_MODULE_SCAN_OK;
    case NK_ISO_MODULE_WALK_DIRECTORY_LIMIT:
        if (boundary_message && boundary_message_size) {
            snprintf(boundary_message, boundary_message_size,
                     "DISC_MODULE_DIRECTORY_LIMIT: ISO module discovery exceeds "
                     "%u directories; more directories aren't supported yet.",
                     NK_ISO_MODULE_TREE_MAX_DIRECTORIES);
        }
        return PLAYER_MODULE_SCAN_DIRECTORY_LIMIT;
    case NK_ISO_MODULE_WALK_PATH_LIMIT:
        if (boundary_message && boundary_message_size) {
            snprintf(boundary_message, boundary_message_size,
                     "DISC_MODULE_PATH_LIMIT: ISO member path exceeds %u bytes; "
                     "longer paths aren't supported yet.",
                     NK_ISO_MODULE_TREE_MAX_PATH_BYTES);
        }
        return PLAYER_MODULE_SCAN_PATH_LIMIT;
    case NK_ISO_MODULE_WALK_INVALID_TREE:
        if (boundary_message && boundary_message_size) {
            snprintf(boundary_message, boundary_message_size,
                     "DISC_MODULE_TREE_INVALID: ISO module directories could "
                     "not be listed safely.");
        }
        return PLAYER_MODULE_SCAN_INVALID_TREE;
    case NK_ISO_MODULE_WALK_INVALID_ARGUMENT:
        if (boundary_message && boundary_message_size) {
            snprintf(boundary_message, boundary_message_size,
                     "DISC_MODULE_SCAN_INVALID_ARGUMENT: ISO module scan "
                     "received invalid reader state.");
        }
        return PLAYER_MODULE_SCAN_INVALID_ARGUMENT;
    case NK_ISO_MODULE_WALK_CALLBACK_STOPPED:
        if (boundary_message && boundary_message_size) {
            snprintf(boundary_message, boundary_message_size,
                     "DISC_MODULE_SCAN_CALLBACK_STOPPED: ISO module scan "
                     "stopped without a candidate boundary.");
        }
        return PLAYER_MODULE_SCAN_CALLBACK_STOPPED;
    }
    if (boundary_message && boundary_message_size) {
        snprintf(boundary_message, boundary_message_size,
                 "DISC_MODULE_SCAN_STATUS_UNKNOWN: ISO module scan returned "
                 "an unknown status.");
    }
    return PLAYER_MODULE_SCAN_INVALID_TREE;
}

/* Returns false when the disc's modules could not be listed, which makes the
   disc's program input unsupported in this version. Each encrypted module and
   each unusable user copy is recorded in preflight->input. */
static bool player_check_guest_modules(const GameRecord *game,
                                       PlayerCompatibilityPreflight *preflight,
                                       const char *runtime_root) {
    PlayerInputReport *input = &preflight->input;
    PlayerModuleCandidate *modules = NULL;
    char decrypted_dir[NK_MAX_PATH * 2];
    char decrypted_elf[NK_MAX_PATH * 2];
    char first_name[256];
    char first_detail[320];
    char message[2048];
    char discovery_message[2048];
    char more[40];
    size_t total = 0, ready = 0, not_ready = 0, decrypted = 0;
    bool first_encrypted = false;
    const char *first_status = "";
    PlayerModuleScanStatus scan_status;
    bool listed = true;
    NkKeystore *module_keys = NULL;
    bool module_keys_tried = false;
    if (!game || !game->iso_path[0] || !game->disc_id[0]) {
        return true;
    }
    if (!player_decrypted_eboot_paths(runtime_root, game->disc_id,
                                      decrypted_dir, sizeof(decrypted_dir),
                                      decrypted_elf, sizeof(decrypted_elf))) {
        return true;
    }
    modules = (PlayerModuleCandidate *)calloc(PLAYER_MAX_GUEST_MODULES,
                                               sizeof(*modules));
    if (modules == NULL) {
        static const unsigned int issues[] = { 308 };
        player_preflight_add(preflight, "GUEST_MODULES", PREFLIGHT_UNSUPPORTED,
                             "DISC_MODULE_SCAN_ALLOCATION_FAILED: module discovery "
                             "could not allocate its bounded scan table.",
                             issues, 1);
        return false;
    }
    scan_status = player_scan_disc_modules(
        game->iso_path, game->selected_executable,
        modules, PLAYER_MAX_GUEST_MODULES, &total, discovery_message,
        sizeof(discovery_message));
    if (scan_status != PLAYER_MODULE_SCAN_OK) {
        static const unsigned int issues[] = { 308 };
        player_preflight_add(preflight, "GUEST_MODULES", PREFLIGHT_UNSUPPORTED,
                             discovery_message[0] ? discovery_message :
                                 "DISC_MODULE_SCAN_FAILED: module discovery failed "
                                 "closed.",
                             issues, 1);
        free(modules);
        return false;
    }
    if (total == 0) {
        free(modules);
        return true;
    }
    first_name[0] = '\0';
    first_detail[0] = '\0';
    for (size_t i = 0; i < total; i++) {
        PlayerModuleCandidate *module = &modules[i];
        char module_path[NK_MAX_PATH * 2 + 320];
        int written = snprintf(module_path, sizeof(module_path), "%s%c%s",
                               decrypted_dir, nk_platform_path_separator(),
                               module->name);
        FILE *existing;
        if (written < 0 || (size_t)written >= sizeof(module_path)) {
            /* No file could be put there under this name. */
            listed = false;
            not_ready++;
            if (first_name[0] == '\0') {
                snprintf(first_name, sizeof(first_name), "%.200s", module->name);
                snprintf(first_detail, sizeof(first_detail),
                         "the module path is too long");
            }
            continue;
        }
        /* A user-supplied plain module always wins and is never overwritten. */
        existing = nk_fopen_utf8(module_path, "rb");
        if (module->encrypted) input->encrypted_total++;
        if (existing != NULL) {
            fclose(existing);
            if (player_is_usable_mips_elf32(module_path, true)) {
                if (module->encrypted) input->encrypted_ready++;
                ready++;
                continue;
            }
            /* A copy is there but can't be used: the user replaces it, whether
               the disc's own module is encrypted or plain. */
            player_input_note_file(input, module->name, module->rel_path,
                                   PLAYER_INPUT_FILE_UNUSABLE);
            not_ready++;
            if (first_name[0] == '\0') {
                snprintf(first_name, sizeof(first_name), "%.200s", module->name);
                snprintf(first_detail, sizeof(first_detail),
                         "the supplied copy is not a usable plain module");
            }
            continue;
        }
        if (!module->encrypted) {
            ready++;
            continue;
        }
        /* Encrypted on the disc and no plain copy supplied: decrypt it with
         * the built-in tables. It stays not ready only when that stops. */
        {
            char decrypt_detail[320];
            /* The built-in tables, loaded on the first module that needs them. One
               that cannot be loaded leaves each call to load (and report) its own. */
            if (!module_keys_tried) {
                char key_error[160];
                module_keys_tried = true;
                module_keys = nk_keystore_create();
                if (module_keys != NULL &&
                    !player_disc_keys_load(module_keys, true, key_error, sizeof(key_error))) {
                    nk_keystore_free(module_keys);
                    module_keys = NULL;
                }
            }
            const char *status = player_decrypt_disc_file(
                game->iso_path, module->rel_path, module->size, decrypted_dir,
                module_path, true, module_keys, decrypt_detail, sizeof(decrypt_detail));
            if (strcmp(status, "VALIDATED_DECRYPTED") == 0) {
                input->encrypted_ready++;
                ready++;
                decrypted++;
                continue;
            }
            /* Decryption stopped: the user can still supply a plain copy. */
            player_input_note_file(input, module->name, module->rel_path,
                                   PLAYER_INPUT_FILE_NEEDED);
            not_ready++;
            if (first_name[0] == '\0') {
                snprintf(first_name, sizeof(first_name), "%.200s", module->name);
                snprintf(first_detail, sizeof(first_detail), "%.300s", decrypt_detail);
                first_status = status;
                first_encrypted = true;
            }
        }
    }
    nk_keystore_free(module_keys);
    if (not_ready == 0) {
        if (decrypted > 0) {
            snprintf(message, sizeof(message),
                     "Guest modules: %u of %u ready; %u decrypted from the disc with "
                     "the built-in tables.",
                     (unsigned)ready, (unsigned)total, (unsigned)decrypted);
        } else {
            snprintf(message, sizeof(message),
                     "Guest modules: %u of %u ready.",
                     (unsigned)ready, (unsigned)total);
        }
        player_preflight_add(preflight, "GUEST_MODULES", PREFLIGHT_OK, message,
                             NULL, 0);
        free(modules);
        return true;
    }
    more[0] = '\0';
    if (not_ready > 1) {
        snprintf(more, sizeof(more), " (%u more not ready)",
                 (unsigned)(not_ready - 1));
    }
    {
        static const unsigned int issues[] = { 308 };
        if (first_encrypted) {
            snprintf(message, sizeof(message),
                     "Guest modules: %u of %u ready; ENCRYPTED_MODULE: %.200s "
                     "is encrypted and built-in decryption stopped: %s (%.300s)%s. "
                     "Place a decrypted %.200s from your own copy in %.900s.",
                     (unsigned)ready, (unsigned)total, first_name, first_status,
                     first_detail, more, first_name, decrypted_dir);
            player_preflight_add(preflight, "GUEST_MODULES", PREFLIGHT_MISSING,
                                 message, issues, 1);
            player_preflight_set_plain(preflight,
                "Nakagawa couldn't decrypt one of the game's program files (%.120s): %s. "
                "You can put a decrypted copy from your own disc in %.300s.",
                first_name, player_decrypt_plain_reason(first_status), decrypted_dir);
        } else {
            snprintf(message, sizeof(message),
                     "Guest modules: %u of %u ready; %.200s is not ready "
                     "(%.190s)%s. Supply decrypted modules at %.220s.",
                     (unsigned)ready, (unsigned)total, first_name, first_detail,
                     more, decrypted_dir);
            player_preflight_add(preflight, "GUEST_MODULES", PREFLIGHT_UNSUPPORTED,
                                 message, issues, 1);
            player_preflight_set_plain(preflight,
                "One of the game's program files (%.120s) can't be used yet. Put a "
                "working decrypted copy from your own disc in %.300s.",
                first_name, decrypted_dir);
        }
    }
    free(modules);
    return listed;
}

/* Append text to a bounded buffer, never past its end. */
static void player_font_append(char *out, size_t out_len, const char *text) {
    size_t used;
    size_t room;
    if (!out || out_len == 0 || !text) return;
    used = strlen(out);
    if (used >= out_len - 1u) return;
    room = out_len - 1u - used;
    strncpy(out + used, text, room);
    out[used + room] = '\0';
}

/* The PSP system fonts in registry order: Japanese, the 16 Latin indices, Korean. */
#define PLAYER_PSP_FONT_COUNT (NK_FONT_LATIN_INDEX_COUNT + 2)

/* The fonts flagged in `wanted`, in plain words: "the Japanese font, 10 of the 16 Latin fonts and
   the Korean font". The player's rows never show file names (#1302); the check's developer
   message keeps the exact file and fallback for every font. */
static void player_font_append_names(char *out, size_t out_len,
                                     const bool wanted[PLAYER_PSP_FONT_COUNT]) {
    char items[3][48];
    size_t count = 0;
    int latin = 0;
    for (int font = 1; font <= NK_FONT_LATIN_INDEX_COUNT; font++) {
        if (wanted[font]) latin++;
    }
    if (wanted[0]) snprintf(items[count++], sizeof(items[0]), "the Japanese font");
    if (latin == NK_FONT_LATIN_INDEX_COUNT) {
        snprintf(items[count++], sizeof(items[0]), "all %d Latin fonts", NK_FONT_LATIN_INDEX_COUNT);
    } else if (latin == 1) {
        snprintf(items[count++], sizeof(items[0]), "one of the %d Latin fonts",
                 NK_FONT_LATIN_INDEX_COUNT);
    } else if (latin > 1) {
        snprintf(items[count++], sizeof(items[0]), "%d of the %d Latin fonts", latin,
                 NK_FONT_LATIN_INDEX_COUNT);
    }
    if (wanted[PLAYER_PSP_FONT_COUNT - 1]) snprintf(items[count++], sizeof(items[0]), "the Korean font");
    for (size_t i = 0; i < count; i++) {
        if (i > 0) player_font_append(out, out_len, i + 1 == count ? " and " : ", ");
        player_font_append(out, out_len, items[i]);
    }
}

/* The Fonts check's player sentence when a PSP system font is not imported (#1300). A game that
   asks for one gets a stand-in from another file (a nearby imported size, the older single Latin
   import, or the project's font), whose face differs from the PSP's, or no font when nothing
   stands in. An imported replacement font (nk_font_is_replacement) is named apart, as a
   replacement that looks different. Empty when every font is the user's own import. */
static void player_font_missing_sentence(char *out, size_t out_len,
                                         const NkFontSlotState states[NK_FONT_SLOT_COUNT],
                                         const NkFontLatinIndexState latin[NK_FONT_LATIN_INDEX_COUNT]) {
    bool missing[PLAYER_PSP_FONT_COUNT] = { false };
    bool unserved[PLAYER_PSP_FONT_COUNT] = { false };
    bool replaced[PLAYER_PSP_FONT_COUNT] = { false };
    size_t missing_count = 0;
    size_t unserved_count = 0;
    size_t replaced_count = 0;
    if (!out || out_len == 0) return;
    out[0] = '\0';
    for (int font = 0; font < PLAYER_PSP_FONT_COUNT; font++) {
        NkFontSource source;
        bool exact;
        bool replacement;
        if (font == 0 || font == PLAYER_PSP_FONT_COUNT - 1) {
            const NkFontSlotState *state =
                &states[font == 0 ? NK_FONT_SLOT_JAPANESE : NK_FONT_SLOT_KOREAN];
            source = state->source;
            exact = source == NK_FONT_SOURCE_USER;
            replacement = state->replacement;
        } else {
            source = latin[font - 1].source;
            exact = source == NK_FONT_SOURCE_USER && latin[font - 1].served_index == font - 1;
            replacement = latin[font - 1].replacement;
        }
        /* The exact file is imported, but it is a replacement font, not the PSP's own. */
        if (exact && replacement) {
            replaced[font] = true;
            replaced_count++;
            continue;
        }
        if (exact) continue;
        missing[font] = true;
        missing_count++;
        if (source == NK_FONT_SOURCE_NONE) {
            unserved[font] = true;
            unserved_count++;
        }
    }
    if (missing_count == 0 && replaced_count == 0) return;
    if (missing_count > 0) {
        bool one = missing_count == 1;
        player_font_append(out, out_len, one ? "This PSP system font was not found: "
                                             : "These PSP system fonts were not found: ");
        player_font_append_names(out, out_len, missing);
        player_font_append(out, out_len, one ? ". Games that ask for it get "
                                             : ". Games that ask for them get ");
        if (unserved_count == missing_count) {
            player_font_append(out, out_len, "no font at all. ");
        } else {
            player_font_append(out, out_len, "a stand-in font that looks different");
            if (unserved_count > 0) {
                player_font_append(out, out_len, "; for ");
                player_font_append_names(out, out_len, unserved);
                player_font_append(out, out_len, " they get no font at all");
            }
            player_font_append(out, out_len, ". ");
        }
    }
    if (replaced_count > 0) {
        player_font_append(out, out_len, replaced_count == 1
            ? "This PSP system font is a replacement font that looks different, not your PSP's own: "
            : "These PSP system fonts are replacement fonts that look different, not your PSP's own: ");
        player_font_append_names(out, out_len, replaced);
        player_font_append(out, out_len, ". ");
    }
    player_font_append(out, out_len, missing_count + replaced_count == 1 ? "Import it" : "Import them");
    player_font_append(out, out_len, " from your own PSP in Settings, PSP fonts.");
}

void player_app_refresh_font_status(PlayerApp *app) {
    NkFontSlotState states[NK_FONT_SLOT_COUNT];
    NkFontLatinIndexState latin_states[NK_FONT_LATIN_INDEX_COUNT];
    char root[NK_MAX_PATH];
    char data_root[NK_MAX_PATH];
    char project_root[NK_MAX_PATH];
    char project_font_dir[NK_MAX_PATH * 2];
    if (!app) return;
    /* The user's imports come from the per-user font root, the same root the import, the removal
       and the preflight use; empty when none resolves, and the nk_font calls then report that the
       cache location is unavailable. The project fonts come from the folder a launch names as
       SR_FONTDIR, as the preflight reads them, so the two surfaces and the runtime name the same
       font. */
    if (!player_app_font_root(root, sizeof(root))) root[0] = '\0';
    if (!player_app_data_root(app, data_root, sizeof(data_root))) {
        snprintf(data_root, sizeof(data_root), "%s", ".");
    }
    player_project_font_root(data_root, project_root, sizeof(project_root));
    nk_font_slot_states(root, project_root, states);
    snprintf(project_font_dir, sizeof(project_font_dir), "%s%c%s", project_root,
             nk_platform_path_separator(), NK_FONT_PROJECT_SUBDIR);
    nk_font_latin_index_states(root, project_font_dir, latin_states);
    for (int slot = 0; slot < NK_FONT_SLOT_COUNT; slot++) {
        snprintf(app->wizard.font_slot_detail[slot], sizeof(app->wizard.font_slot_detail[slot]),
                 "%s", states[slot].detail);
    }
    for (int index = 0; index < NK_FONT_LATIN_INDEX_COUNT; index++) {
        snprintf(app->wizard.font_latin_index_detail[index],
                 sizeof(app->wizard.font_latin_index_detail[index]), "%s",
                 latin_states[index].detail);
    }
    app->wizard.font_own_count = nk_font_own_font_count_from_states(states, latin_states);
    if (app->wizard.font_own_count >= NK_FONT_PSP_FONT_COUNT) {
        snprintf(app->wizard.font_summary, sizeof(app->wizard.font_summary),
                 "All %d PSP fonts are your PSP's originals.", NK_FONT_PSP_FONT_COUNT);
    } else if (app->wizard.font_own_count == 0) {
        snprintf(app->wizard.font_summary, sizeof(app->wizard.font_summary),
                 "None of the %d PSP fonts is your PSP's original yet, so games show a "
                 "stand-in that looks different.", NK_FONT_PSP_FONT_COUNT);
    } else {
        snprintf(app->wizard.font_summary, sizeof(app->wizard.font_summary),
                 "%d of the %d PSP fonts are your PSP's originals; the rest show a stand-in "
                 "that looks different.", app->wizard.font_own_count, NK_FONT_PSP_FONT_COUNT);
    }
}

bool player_app_fonts_import_folder(PlayerApp *app, const char *folder) {
    NkFontImportResult result;
    char error[NK_FONT_DETAIL_MAX] = "";
    char root[NK_MAX_PATH];
    if (!app) return false;
    if (!folder || !*folder) {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message), "No folder was chosen.");
        app->wizard.font_message_kind = PLAYER_NOTE_NEUTRAL;
        return false;
    }
    if (!player_app_font_root(root, sizeof(root))) root[0] = '\0';
    bool ok = nk_font_import_folder(root, folder, NULL, &result, error, sizeof(error));
    return player_app_note_font_import(app, ok ? &result : NULL, error);
}

/* How many bytes of text fit in max without cutting a UTF-8 character in two. */
static int player_font_utf8_fit(const char *text, size_t max) {
    size_t len = strlen(text);
    if (len <= max) return (int)len;
    len = max;
    while (len > 0u && ((unsigned char)text[len] & 0xC0u) == 0x80u) len--;
    return (int)len;
}

/* Room a list keeps for player_font_list_close's count. */
#define PLAYER_FONT_LIST_MORE_ROOM 24u

/* Add one entry to a "; " list, only whole. An entry that does not fit is counted in
   left_out, and so is every entry after it, so the list stays in the import's order. */
static void player_font_list_add(char *list, size_t list_size, const char *entry, int *left_out) {
    size_t used = strlen(list);
    size_t need = strlen(entry) + (used > 0u ? 2u : 0u);
    if (*left_out > 0 || used + need + PLAYER_FONT_LIST_MORE_ROOM >= list_size) {
        (*left_out)++;
        return;
    }
    if (used > 0u) player_font_append(list, list_size, "; ");
    player_font_append(list, list_size, entry);
}

/* Say how many entries the list left out. */
static void player_font_list_close(char *list, size_t list_size, int left_out) {
    char more[PLAYER_FONT_LIST_MORE_ROOM];
    if (left_out <= 0) return;
    snprintf(more, sizeof(more), "%sand %d more", list[0] != '\0' ? "; " : "", left_out);
    player_font_append(list, list_size, more);
}

bool player_app_note_font_import(PlayerApp *app, const NkFontImportResult *result, const char *error) {
    if (!app) return false;
    if (!result) {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "Import stopped: %s.", error);
        app->wizard.font_message_kind = PLAYER_NOTE_ERROR;
        player_app_refresh_font_status(app);
        return false;
    }
    /* Every file the import considered and did not import is named on one stderr line and in
       the message, after the counts: the screen shows two lines of it, so the counts lead. A
       file that should have been imported is a failure, with its reason. A file left out by
       design (not_game_font) is none, and is only named, unless nothing at all was imported.
       The lists are sized so that the whole message fits font_message: nothing is cut. */
    char failed_list[600] = "";
    char unneeded_list[200] = "";
    int failed = 0;
    int failed_left_out = 0;
    int unneeded = 0;
    int unneeded_left_out = 0;
    const bool none = result->imported_count == 0;
    for (int i = 0; i < result->file_count && i < NK_FONT_IMPORT_MAX_FILES; i++) {
        const NkFontFileOutcome *file = &result->files[i];
        const char *why = file->detail[0] != '\0' ? file->detail : "not imported";
        const char *name = file->name[0] != '\0' ? file->name : "a file";
        char entry[320];
        if (file->imported) continue;
        if (file->not_game_font) {
            fprintf(stderr, "[PLAYER] Font file left out, not a PSP game font: %s (%s)\n", name, why);
        } else {
            fprintf(stderr, "[PLAYER] FONT_NOT_IMPORTED: %s: %s\n", name, why);
        }
        if (file->not_game_font && !none) {
            snprintf(entry, sizeof(entry), "%.*s", player_font_utf8_fit(name, 100u), name);
            player_font_list_add(unneeded_list, sizeof(unneeded_list), entry, &unneeded_left_out);
            unneeded++;
            continue;
        }
        if (strncmp(why, "not imported: ", 14) == 0) why += 14;
        snprintf(entry, sizeof(entry), "%.*s (%.*s)", player_font_utf8_fit(name, 100u), name,
                 player_font_utf8_fit(why, 200u), why);
        player_font_list_add(failed_list, sizeof(failed_list), entry, &failed_left_out);
        failed++;
    }
    if (failed + unneeded > 0) fflush(stderr);
    player_font_list_close(failed_list, sizeof(failed_list), failed_left_out);
    player_font_list_close(unneeded_list, sizeof(unneeded_list), unneeded_left_out);
    if (none && result->file_count > 0) {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "No font was imported from %d font file%s. Not imported: %s.",
                 result->file_count, result->file_count == 1 ? "" : "s", failed_list);
        app->wizard.font_message_kind = PLAYER_NOTE_WARNING;
    } else if (none) {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "No font was imported: no .pgf file names a PSP font slot.");
        app->wizard.font_message_kind = PLAYER_NOTE_WARNING;
    } else if (failed > 0) {
        char replacements[96] = "";
        if (result->replacement_count > 0) {
            snprintf(replacements, sizeof(replacements), " (%d %s, not your PSP's own)",
                     result->replacement_count,
                     result->replacement_count == 1 ? "is a replacement font" : "are replacement fonts");
        }
        /* The count is of the files that should have been imported. */
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "Imported %d of %d font files into the player's font cache%s. Not imported: %s.",
                 result->imported_count, result->imported_count + failed, replacements, failed_list);
        app->wizard.font_message_kind = PLAYER_NOTE_WARNING;
    } else if (result->replacement_count > 0) {
        /* A replacement font is imported, but it is not the PSP's own, so the message does
           not call it one and says what it changes. */
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "Imported %d font file(s) into the player's font cache. %d of them %s, not your "
                 "PSP's own, so text still looks different.",
                 result->imported_count, result->replacement_count,
                 result->replacement_count == 1 ? "is a replacement font" : "are replacement fonts");
        app->wizard.font_message_kind = PLAYER_NOTE_WARNING;
    } else {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "Imported %d PSP font file(s) into the player's font cache.", result->imported_count);
        app->wizard.font_message_kind = PLAYER_NOTE_DONE;
    }
    if (unneeded > 0) {
        /* Named, and no warning: the import is as complete as it was without them. */
        player_font_append(app->wizard.font_message, sizeof(app->wizard.font_message),
                           " Left out, not a PSP game font: ");
        player_font_append(app->wizard.font_message, sizeof(app->wizard.font_message), unneeded_list);
        player_font_append(app->wizard.font_message, sizeof(app->wizard.font_message), ".");
    }
    player_app_refresh_font_status(app);
    return result->imported_count > 0;
}

PlayerFontPick *player_font_pick_from_list(const char *const *filelist) {
    size_t bytes = sizeof(PlayerFontPick);
    int picked = 0;
    PlayerFontPick *pick;
    char *text;
    if (!filelist || !filelist[0]) return NULL;
    while (filelist[picked]) {
        if (picked < NK_FONT_IMPORT_MAX_FILES) bytes += strlen(filelist[picked]) + 1u;
        if (picked == INT_MAX - 1) break;
        picked++;
    }
    pick = (PlayerFontPick *)calloc(1, bytes);
    if (!pick) return NULL;
    pick->picked = picked;
    pick->count = picked < NK_FONT_IMPORT_MAX_FILES ? picked : NK_FONT_IMPORT_MAX_FILES;
    text = (char *)(pick + 1);
    for (int i = 0; i < pick->count; i++) {
        size_t size = strlen(filelist[i]) + 1u;
        memcpy(text, filelist[i], size);
        pick->paths[i] = text;
        text += size;
    }
    return pick;
}

void player_font_pick_free(PlayerFontPick *pick) {
    free(pick);
}

/* Copy document i of the pick and check or import it. True when the reader gave its outcome
   (out is that outcome, one the whole result). False when the document could not be copied,
   checked or imported: out then names it and says why. */
static bool player_font_document_run(const PlayerFontPick *pick, int i, int step, int steps,
                                     bool check_only, const NkFontFileOutcome *checked,
                                     PlayerFontDocumentImportFn import_one,
                                     void *ctx, NkFontImportResult *one, NkFontFileOutcome *out) {
    char reason[NK_FONT_DETAIL_MAX] = "";
    char name[sizeof(out->name)] = "";
    char ignored[256];
    memset(one, 0, sizeof(*one));
    if (import_one(ctx, step, steps, pick->paths[i], check_only, checked, one, name, sizeof(name),
                   reason, sizeof(reason)) && one->file_count > 0) {
        *out = one->files[0];
        return true;
    }
    name[sizeof(name) - 1u] = '\0';
    memset(out, 0, sizeof(*out));
    if (name[0] != '\0') {
        snprintf(out->name, sizeof(out->name), "%s", name);
    } else if (!player_stage_content_uri_font_filename(pick->paths[i], out->name, sizeof(out->name),
                                                       ignored, sizeof(ignored))) {
        snprintf(out->name, sizeof(out->name), "file %d of %d", i + 1, pick->count);
    }
    out->slot = -1;
    out->latin_index = -1;
    snprintf(out->detail, sizeof(out->detail), "not imported: %.900s",
             reason[0] != '\0' ? reason : "the file could not be read");
    return false;
}

/* True when two checked documents would be imported as the same cache file: the same Latin
   index, or the same generic slot (font_import in nk_font.c keeps the two apart). */
static bool player_font_same_target(const NkFontFileOutcome *a, const NkFontFileOutcome *b) {
    if (a->latin_index >= 0 || b->latin_index >= 0) return a->latin_index == b->latin_index;
    return a->slot == b->slot;
}

bool player_font_import_documents(const PlayerFontPick *pick, PlayerFontDocumentImportFn import_one,
                                  bool (*cancelled)(void *ctx), void *ctx,
                                  NkFontImportResult *merged, char *error, size_t error_size) {
    static const char *const kFontSlotRole[NK_FONT_SLOT_COUNT] = { "Japanese", "Latin", "Korean" };
    NkFontImportResult *one;
    bool settled[NK_FONT_IMPORT_MAX_FILES] = { false };
    int same[NK_FONT_IMPORT_MAX_FILES] = { 0 };
    bool stopped = false;
    /* A pick of several documents copies each one twice at most: to check it, then to import it. */
    const int steps = pick && pick->count > 1 ? pick->count * 2 : 1;
    if (error && error_size) error[0] = '\0';
    if (!merged) return false;
    memset(merged, 0, sizeof(*merged));
    if (!pick || pick->count <= 0 || !import_one) {
        if (error && error_size) snprintf(error, error_size, "no font file was picked");
        return false;
    }
    if (pick->picked > NK_FONT_IMPORT_MAX_FILES) {
        if (error && error_size) {
            snprintf(error, error_size, "%d files were picked, and one import takes at most %d; "
                     "choose fewer at a time", pick->picked, NK_FONT_IMPORT_MAX_FILES);
        }
        return false;
    }
    one = (NkFontImportResult *)malloc(sizeof(*one));
    if (!one) {
        if (error && error_size) snprintf(error, error_size, "out of memory while importing the fonts");
        return false;
    }
    /* merged->files[i] is document i's outcome throughout. settled[i]: that outcome is final
       and the document is not imported (it failed its check, names no slot, or shares its
       slot with another picked document). */
    if (pick->count > 1) {
        /* Check every document before any is imported, so that several documents for one
           slot are refused together, as a folder holding them is, instead of each
           overwriting the one before it. */
        for (int i = 0; i < pick->count && !stopped; i++) {
            if (cancelled && cancelled(ctx)) {
                stopped = true;
            } else if (!player_font_document_run(pick, i, i, steps, true, NULL, import_one, ctx,
                                                 one, &merged->files[i]) ||
                       merged->files[i].slot < 0) {
                settled[i] = true;
            }
        }
        for (int i = 0; i < pick->count && !stopped; i++) {
            if (settled[i]) continue;
            for (int j = 0; j < pick->count; j++) {
                if (!settled[j] && player_font_same_target(&merged->files[i], &merged->files[j])) {
                    same[i]++;
                }
            }
        }
        for (int i = 0; i < pick->count && !stopped; i++) {
            NkFontFileOutcome *file = &merged->files[i];
            if (same[i] < 2) continue;
            settled[i] = true;
            if (file->latin_index >= 0) {
                snprintf(file->detail, sizeof(file->detail),
                         "not imported: %d picked files name Latin index %d; pick only one of them",
                         same[i], file->latin_index + 1);
            } else {
                snprintf(file->detail, sizeof(file->detail),
                         "not imported: %d picked files name the %s slot; pick only one of them",
                         same[i], kFontSlotRole[file->slot]);
            }
        }
    }
    for (int i = 0; i < pick->count && !stopped; i++) {
        /* The check's outcome of this document. The import copies the document again, and the
           provider may hand over other bytes or another name: it is imported only as what
           the check found, which no other document of the pick names. */
        NkFontFileOutcome checked;
        const bool was_checked = pick->count > 1;
        if (settled[i]) continue;
        checked = merged->files[i];
        if (cancelled && cancelled(ctx)) {
            stopped = true;
        } else if (player_font_document_run(pick, i, was_checked ? pick->count + i : 0, steps,
                                            false, was_checked ? &checked : NULL, import_one,
                                            ctx, one, &merged->files[i])) {
            for (int slot = 0; slot < NK_FONT_SLOT_COUNT; slot++) {
                if (one->slot_imported[slot]) merged->slot_imported[slot] = true;
            }
            for (int index = 0; index < NK_FONT_LATIN_INDEX_COUNT; index++) {
                if (one->latin_index_imported[index]) merged->latin_index_imported[index] = true;
            }
            merged->imported_count += one->imported_count;
            merged->replacement_count += one->replacement_count;
        }
        /* Its check chose a slot for it: when it was not imported after all, the font the user
           picked for that slot is missing, a failure whatever its second copy turned out to be. */
        if (was_checked && !merged->files[i].imported) merged->files[i].not_game_font = false;
    }
    free(one);
    if (stopped) {
        memset(merged, 0, sizeof(*merged));
        if (error && error_size) snprintf(error, error_size, "the import was cancelled");
        return false;
    }
    merged->file_count = pick->count;
    return true;
}

bool player_app_fonts_import_from_psp(PlayerApp *app) {
    return player_app_fonts_import_from_psp_roots(app, NULL, 0);
}

static bool psp_font_path_separator(char c) { return c == '/' || c == '\\'; }

static bool psp_font_name_equal(const char *text, const char *name, size_t length) {
    for (size_t i = 0u; i < length; i++) {
        if (tolower((unsigned char)text[i]) != tolower((unsigned char)name[i])) return false;
    }
    return true;
}

/* True when path ends with <separator>a[<separator>b], in any case. *root_len is the length
   of what comes before that separator. */
static bool psp_font_folder_ends_with(const char *path, const char *a, const char *b,
                                      size_t *root_len) {
    size_t length = strlen(path);
    size_t a_len = strlen(a);
    size_t b_len = b ? strlen(b) : 0u;
    size_t tail = 1u + a_len + (b ? 1u + b_len : 0u);
    const char *at;
    if (length <= tail) return false;
    at = path + length - tail;
    if (!psp_font_path_separator(at[0]) || !psp_font_name_equal(at + 1, a, a_len)) {
        return false;
    }
    if (b && (!psp_font_path_separator(at[1 + a_len]) ||
              !psp_font_name_equal(at + 2 + a_len, b, b_len))) {
        return false;
    }
    *root_len = length - tail;
    return true;
}

/* Which PSP storage a found font folder is on, in words for the screen: "your PSP's Memory
   Stick (E:)" or "your PSP's system storage (E:)". Only the drive's own name is shown (its
   letter, or the last part of its mount point), never the rest of the path, which can hold
   the user's name on Linux (/media/<user>/<drive>). */
static void psp_font_source_words(const char *folder, char *out, size_t out_size) {
    size_t root_len = 0u;
    const char *kind = "your PSP";
    const char *label;
    char root[NK_MAX_PATH];
    if (psp_font_folder_ends_with(folder, NK_FONT_PSP_COPY_PARENT, NK_FONT_PSP_COPY_FOLDER,
                                  &root_len)) {
        kind = "your PSP's Memory Stick";
    } else if (psp_font_folder_ends_with(folder, NK_FONT_PSP_SYSTEM_FOLDER, NULL, &root_len)) {
        kind = "your PSP's system storage";
    }
    if (root_len >= sizeof(root)) root_len = 0u;
    memcpy(root, folder, root_len);
    root[root_len] = '\0';
    while (root_len > 0u && psp_font_path_separator(root[root_len - 1u])) root[--root_len] = '\0';
    label = root;
    for (size_t i = 0u; i < root_len; i++) {
        if (psp_font_path_separator(root[i])) label = root + i + 1u;
    }
    if (label[0] != '\0') {
        snprintf(out, out_size, "%s (%.64s)", kind, label);
    } else {
        snprintf(out, out_size, "%s", kind);
    }
}

const char *player_psp_fonts_not_found_text(NkHostKind host) {
    if (host == NK_HOST_ANDROID) {
        return "No PSP fonts were found on this device. Copy the .pgf files from flash0:/font "
               "on your PSP to this device as docs/SETUP.md, \"Copying the fonts from your "
               "PSP\", describes, then pick them with Choose font files.";
    }
    return "No PSP fonts were found on this PC's drives. Connect your PSP by USB as "
           "docs/SETUP.md, \"Copying the fonts from your PSP\", describes, then try again.";
}

bool player_app_fonts_import_from_psp_roots(PlayerApp *app, const char *const *roots,
                                            int root_count) {
    char folder[NK_MAX_PATH];
    char source[128];
    char outcome[NK_FONT_TEXT_MAX];
    int found;
    bool imported;
    if (!app) return false;
    found = roots != NULL ? nk_font_find_psp_folder_in(roots, root_count, folder, sizeof(folder))
                          : nk_font_find_psp_folder(folder, sizeof(folder));
    if (found <= 0) {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message), "%s",
                 player_psp_fonts_not_found_text(nk_platform_host_kind()));
        app->wizard.font_message_kind = PLAYER_NOTE_WARNING;
        player_app_refresh_font_status(app);
        return false;
    }
    imported = player_app_fonts_import_folder(app, folder);
    psp_font_source_words(folder, source, sizeof(source));
    snprintf(outcome, sizeof(outcome), "%s", app->wizard.font_message);
    snprintf(app->wizard.font_message, sizeof(app->wizard.font_message), "From %s%s: %.400s",
             source, found > 1 ? ", the first of several drives with PSP fonts" : "", outcome);
    return imported;
}

bool player_app_fonts_remove_imports(PlayerApp *app) {
    bool remove[NK_FONT_SLOT_COUNT];
    char error[NK_FONT_DETAIL_MAX] = "";
    char root[NK_MAX_PATH];
    int removed;
    if (!app) return false;
    for (int slot = 0; slot < NK_FONT_SLOT_COUNT; slot++) remove[slot] = true;
    if (!player_app_font_root(root, sizeof(root))) root[0] = '\0';
    removed = nk_font_remove_imports(root, remove, error, sizeof(error));
    if (removed < 0) {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "Could not remove the imported fonts: %s.", error);
        app->wizard.font_message_kind = PLAYER_NOTE_ERROR;
    } else if (removed == 0) {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "No imported PSP font to remove.");
        app->wizard.font_message_kind = PLAYER_NOTE_NEUTRAL;
    } else {
        snprintf(app->wizard.font_message, sizeof(app->wizard.font_message),
                 "Removed %d imported PSP font file(s). Project fonts, if any, are unchanged.", removed);
        app->wizard.font_message_kind = PLAYER_NOTE_DONE;
    }
    player_app_refresh_font_status(app);
    return removed >= 0;
}

/* The disc's program input class from the counts the EXECUTABLE and
   GUEST_MODULES checks recorded (#308). A plain program of a title the
   catalogue lists as homebrew or project-made reads as homebrew. The folder is
   named whenever the disc has an encrypted program file or a file is still to
   be supplied there. */
static void player_classify_input(const GameRecord *game, const char *runtime_root,
                                  PlayerInputReport *input, bool unsupported) {
    char folder[NK_MAX_PATH * 2];
    char elf[NK_MAX_PATH * 2];
    if (!game || !input) return;
    if ((input->encrypted_total > 0 || input->files_needed > 0) &&
        player_decrypted_eboot_paths(runtime_root, game->disc_id, folder, sizeof(folder),
                                     elf, sizeof(elf))) {
        snprintf(input->folder, sizeof(input->folder), "%s", folder);
    }
    if (unsupported) {
        input->input_class = PLAYER_INPUT_UNSUPPORTED;
    } else if (input->encrypted_total == 0) {
        NkTitleEntrySnapshot snapshot = {0};
        bool homebrew = false;
        if (!game->is_experimental && game->title_id[0] &&
            nk_title_catalog_find_by_id(game->title_id, &snapshot)) {
            homebrew = snapshot.entry.kind == NK_TITLE_KIND_HOMEBREW ||
                       snapshot.entry.kind == NK_TITLE_KIND_SYNTHETIC;
            nk_title_catalog_snapshot_release(&snapshot);
        }
        input->input_class = homebrew ? PLAYER_INPUT_HOMEBREW : PLAYER_INPUT_PLAIN_ELF;
    } else if (input->encrypted_ready == input->encrypted_total) {
        input->input_class = PLAYER_INPUT_DECRYPTED_RETAIL;
    } else {
        input->input_class = PLAYER_INPUT_ENCRYPTED_RETAIL;
    }
}

static void player_build_compatibility_preflight_for_game(
    PlayerApp *app, const GameRecord *game,
    PlayerCompatibilityPreflight *preflight, bool disc_readable,
    bool param_sfo_parsed, const NkIsoExecutableReport *executables) {
    if (!app || !game || !preflight) return;
    memset(preflight, 0, sizeof(*preflight));
    char runtime_root[NK_MAX_PATH];
    if (!player_app_data_root(app, runtime_root, sizeof(runtime_root))) {
        /* Decrypted program files go only to the private per-title folder (AGENTS.md
           section 5), never the working directory: with no data folder nothing is
           decrypted or checked, and the step names why (audit 2026-11-17). */
        player_preflight_add(preflight, "DATA_DIR_UNAVAILABLE", PREFLIGHT_UNSUPPORTED,
                             "DATA_DIR_UNAVAILABLE: the per-user data folder could not be "
                             "resolved, so the disc's program was not decrypted or checked.",
                             NULL, 0);
        player_preflight_set_plain(preflight, "%s before adding this game.",
                                   player_data_dir_unavailable_text(nk_platform_host_kind()));
        return;
    }
    /* The Fonts step reads the user's imports from the per-user font root; the project fonts
     * come from the folder the launch names as SR_FONTDIR: under the runtime root, else the
     * app's bundled files (player_project_font_root). */
    char font_root[NK_MAX_PATH];
    if (!player_app_font_root(font_root, sizeof(font_root))) font_root[0] = '\0';
    /* What the disc's program input is (#308): counted below, as the EXECUTABLE
       and GUEST_MODULES checks look at each program file. */
    PlayerInputReport *input = &preflight->input;
    /* A disc image path that names a Windows device is never read (#3337): nothing below
       opens it (the build identity, the decryption of the disc's EBOOT.BIN, the module
       scan), and the disc step names why. */
    const bool device_path = nk_platform_path_is_device(game->iso_path);
    if (device_path) disc_readable = false;
    bool input_unsupported = !disc_readable;

    if (game->is_experimental) {
        static const unsigned int issues[] = { 308 };
        player_preflight_add(preflight, "EXPERIMENTAL", PREFLIGHT_IN_PROGRESS,
                             "Experimental: this game has not been verified. Compatibility is unknown. Verifying other games and starting any disc image aren't supported yet.",
                             issues, 1);
    }

    if (device_path) {
        player_preflight_add(preflight, "DISC_SFO", PREFLIGHT_UNSUPPORTED,
                             "DISC_PATH_IS_DEVICE: the disc image path names a Windows device, "
                             "not a file, so the disc was not read.",
                             NULL, 0);
        player_preflight_set_plain(preflight,
            "This game's disc image path names a Windows device, not a file. Add the "
            "disc again from its .iso file.");
    } else if (!disc_readable) {
        player_preflight_add(preflight, "DISC_SFO", PREFLIGHT_UNSUPPORTED,
                             "Disc metadata could not be read safely; PARAM.SFO and executables were not trusted.",
                             NULL, 0);
    } else if (param_sfo_parsed) {
        player_preflight_add(preflight, "DISC_SFO", PREFLIGHT_OK,
                             "Disc image is readable and PARAM.SFO was parsed.", NULL, 0);
    } else {
        player_preflight_add(preflight, "DISC_SFO", PREFLIGHT_MISSING,
                             "Disc image is readable, but PSP_GAME/PARAM.SFO is missing or could not be parsed.",
                             NULL, 0);
    }

    NkIsoExecutableKind eboot = executables ? executables->eboot.kind : NK_ISO_EXEC_UNKNOWN;
    bool boot_fallback = executables && executables->selected == NK_ISO_EXEC_SELECTION_BOOT &&
                         executables->boot_fallback;
    if (executables && executables->selected == NK_ISO_EXEC_SELECTION_EBOOT) {
        player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_OK,
                             "EBOOT.BIN is a plain MIPS ELF32 and selected for analysis.", NULL, 0);
    } else if (boot_fallback) {
        player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_OK,
                             "BOOT.BIN selected for analysis because EBOOT.BIN is encrypted.", NULL, 0);
    } else if (eboot == NK_ISO_EXEC_PSP_ENCRYPTED ||
               eboot == NK_ISO_EXEC_SCE_WRAPPER || eboot == NK_ISO_EXEC_PBP) {
        static const unsigned int issues[] = { 308 };
        char decrypted_dir[NK_MAX_PATH * 2];
        char decrypted_elf[NK_MAX_PATH * 2];
        PlayerDecryptedEbootState decrypted_state = player_find_decrypted_eboot(
            runtime_root, game->disc_id, decrypted_dir,
            sizeof(decrypted_dir), decrypted_elf, sizeof(decrypted_elf));
        const char *decrypt_status = "";
        char decrypt_detail[320] = "";
        if (decrypted_state == PLAYER_DECRYPTED_EBOOT_MISSING && device_path) {
            /* Never opened (#3337): the result of a disc that cannot be read, with why. */
            decrypt_status = "IO_FAILURE";
            (void)nk_shared_text_copy(decrypt_detail, sizeof(decrypt_detail),
                                      "DISC_PATH_IS_DEVICE: the disc image path names a "
                                      "Windows device, not a file",
                                      NK_SHARED_TEXT_COPY_TRUNCATE);
        } else if (decrypted_state == PLAYER_DECRYPTED_EBOOT_MISSING && disc_readable &&
                   game->iso_path[0]) {
            /* No EBOOT.elf yet: decrypt the disc's own with the built-in
             * tables (#295). A copy the user put there is never replaced. */
            decrypt_status = player_decrypt_disc_eboot(game->iso_path, decrypted_dir,
                                                       decrypted_elf, decrypt_detail,
                                                       sizeof(decrypt_detail));
            if (strcmp(decrypt_status, "VALIDATED_DECRYPTED") == 0) {
                decrypted_state = PLAYER_DECRYPTED_EBOOT_VALID;
                player_dev_log_add(app, "disc", "%.16s EBOOT.BIN decrypted with the built-in tables",
                                   game->disc_id);
            } else {
                player_dev_log_add(app, "disc", "%.16s EBOOT.BIN not decrypted: %s",
                                   game->disc_id, decrypt_status);
            }
        }
        input->encrypted_total++;
        if (decrypted_state == PLAYER_DECRYPTED_EBOOT_VALID) {
            input->encrypted_ready++;
        } else {
            player_input_note_file(input, "EBOOT.elf", "PSP_GAME/SYSDIR/EBOOT.BIN",
                                   decrypted_state == PLAYER_DECRYPTED_EBOOT_INVALID
                                       ? PLAYER_INPUT_FILE_UNUSABLE
                                       : PLAYER_INPUT_FILE_NEEDED);
        }
        if (decrypted_state == PLAYER_DECRYPTED_EBOOT_VALID &&
            strcmp(decrypt_status, "VALIDATED_DECRYPTED") == 0) {
            player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_OK,
                "EBOOT.BIN was decrypted from the disc with the built-in tables; the "
                "decrypted EBOOT.elf is a valid MIPS ELF32 and selected for analysis.",
                NULL, 0);
        } else if (decrypted_state == PLAYER_DECRYPTED_EBOOT_VALID) {
            player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_OK,
                "The decrypted EBOOT.elf in the title's folder is a valid MIPS ELF32 and "
                "selected for analysis.",
                NULL, 0);
        } else if (decrypted_state == PLAYER_DECRYPTED_EBOOT_INVALID) {
            char message[512];
            snprintf(message, sizeof(message),
                "Encrypted executable: EBOOT.elf is not a usable MIPS ELF32; "
                "replace it with a valid decrypted EBOOT.elf at %.300s.",
                decrypted_dir);
            player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_UNSUPPORTED,
                                 message, NULL, 0);
            player_preflight_set_plain(preflight,
                "The EBOOT.elf you added isn't a working game program. Replace it with a "
                "decrypted EBOOT.elf from your own copy in %.300s.", decrypted_dir);
        } else if (decrypted_state == PLAYER_DECRYPTED_EBOOT_MISSING) {
            /* Built-in decryption stopped with a named result: the user may
             * still put a decrypted EBOOT.elf from their own copy there. */
            char message[1024];
            if (!decrypt_status[0]) decrypt_status = "IO_FAILURE";
            snprintf(message, sizeof(message),
                "ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and built-in decryption "
                "stopped: %s (%.300s). Place a decrypted EBOOT.elf from your own copy in "
                "%.300s.",
                decrypt_status, decrypt_detail, decrypted_dir);
            player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_UNSUPPORTED,
                                 message, issues, 1);
            player_preflight_set_plain(preflight,
                "Nakagawa couldn't decrypt the game's program: %s. You can put a "
                "decrypted EBOOT.elf from your own copy in %.300s.",
                player_decrypt_plain_reason(decrypt_status), decrypted_dir);
        } else {
            static const unsigned int path_issues[] = { 308 };
            char message[512];
            snprintf(message, sizeof(message),
                "Encrypted executable: the per-title decrypted-data path could "
                "not be resolved safely. Correct the user-data path and retry; "
                "starting games straight from an ISO isn't supported yet.");
            player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_UNSUPPORTED,
                                 message, path_issues, 1);
            player_preflight_set_plain(preflight,
                "Nakagawa couldn't find a safe folder for this game's files. Check that "
                "your user folder can be written to.");
        }
    } else if (eboot == NK_ISO_EXEC_EMPTY_OR_ZERO) {
        input_unsupported = true;
        player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_UNSUPPORTED,
                             "EBOOT.BIN is empty or zero-filled and cannot be analyzed.", NULL, 0);
        player_preflight_set_plain(preflight,
                                   "The game's program on this disc is empty, so the disc "
                                   "image may be damaged.");
    } else {
        static const unsigned int issues[] = { 308 };
        input_unsupported = true;
        player_preflight_add(preflight, "EXECUTABLE", PREFLIGHT_UNSUPPORTED,
                             "Unknown or malformed executable; this game isn't supported yet.",
                             issues, 1);
        player_preflight_set_plain(preflight,
                                   "Nakagawa doesn't recognise the game's program on this "
                                   "disc.");
    }

    {
        static const unsigned int issues[] = { 308 };
        char profile_reason[512] = "";
        bool profile_valid = player_title_profile_is_valid(
            game, runtime_root, executables, profile_reason,
            sizeof(profile_reason));
        PlayerPreflightStatus profile_status = profile_valid ? PREFLIGHT_OK
            : (strncmp(profile_reason, "TITLE_PROFILE_MISSING", 21) == 0
                   ? PREFLIGHT_MISSING : PREFLIGHT_UNSUPPORTED);
        player_preflight_add(preflight, "TITLE_PROFILE",
                             profile_status,
                             profile_valid
                                 ? "The current title manifest matches the library identity."
                                 : (profile_reason[0] ? profile_reason
                                     : "TITLE_PROFILE_INVALID: title manifest validation failed."),
                             profile_valid ? NULL : issues,
                             profile_valid ? 0u : 1u);
        if (!profile_valid) {
            player_preflight_set_plain(preflight,
                "The title settings for this disc are missing or out of date. Add the disc again.");
        }
    }

    /* Which build of the executable this disc holds, against the builds the title's manifest
       records (#2140). A title that records none gets no row, so its card is unchanged. */
    if (disc_readable && game->title_id[0] && game->iso_path[0]) {
        NkBuildIdentity build;
        const char *build_executable =
            executables && executables->selected == NK_ISO_EXEC_SELECTION_BOOT ? "BOOT.BIN"
                                                                                : "EBOOT.BIN";
        char build_text[512];
        if (nk_title_manifest_identify_build(game->disc_id, game->iso_path, build_executable,
                                             &build) &&
            build.status != NK_BUILD_UNTRACKED) {
            static const unsigned int issues[] = { 2140 };
            PlayerPreflightStatus build_status =
                build.status == NK_BUILD_KNOWN_BAD ? PREFLIGHT_UNSUPPORTED
                : build.status == NK_BUILD_UNLISTED ? PREFLIGHT_IN_PROGRESS
                                                    : PREFLIGHT_OK;
            nk_title_manifest_describe_build(&build, build_text, sizeof(build_text));
            player_preflight_add(preflight, "GAME_BUILD", build_status, build_text,
                                 build_status == PREFLIGHT_OK ? NULL : issues,
                                 build_status == PREFLIGHT_OK ? 0u : 1u);
            player_preflight_set_plain(preflight, "%s", build_text);
        }
    }

    if (disc_readable && !player_check_guest_modules(game, preflight, runtime_root)) {
        input_unsupported = true;
    }
    player_classify_input(game, runtime_root, input, input_unsupported);

    if (!game->title_id[0]) {
        static const unsigned int issues[] = { 308 };
        player_preflight_add(preflight, "RUNTIME_PACKAGE", PREFLIGHT_UNSUPPORTED,
                             "This game isn't in Nakagawa's list of supported games yet.",
                             issues, 1);
    } else {
        char package_reason[2048] = "";
        NkRuntimePackageStatus package_status = player_app_validate_runtime_package(
            app, game, NULL, package_reason,
            sizeof(package_reason));
        static const unsigned int issues[] = { 308 };
        PlayerPreflightStatus status = PREFLIGHT_MISSING;
        if (package_status == NK_RUNTIME_PACKAGE_OK) status = PREFLIGHT_OK;
        else if (package_status == NK_RUNTIME_PACKAGE_INCOMPATIBLE) status = PREFLIGHT_INCOMPATIBLE;
        else if (package_status == NK_RUNTIME_PACKAGE_STALE) status = PREFLIGHT_STALE;
        player_preflight_add(preflight, "RUNTIME_PACKAGE", status,
            package_reason[0] ? package_reason : "Runtime package validation did not complete.",
            status == PREFLIGHT_OK ? NULL : issues,
            status == PREFLIGHT_OK ? 0 : 1);
    }

    if (game->title_id[0]) {
        char data_root_path[NK_MAX_PATH] = "";
        char data_root_reason[1024] = "";
        NkLaunchDataRootStatus data_root_status = player_app_game_data_root_status(
            app, game, data_root_path, sizeof(data_root_path),
            data_root_reason, sizeof(data_root_reason));
        static const unsigned int issues[] = { 308 };
        if (data_root_status == NK_LAUNCH_DATA_ROOT_READY ||
            data_root_status == NK_LAUNCH_DATA_ROOT_NOT_REQUIRED) {
            player_preflight_add(preflight, "DATA_ROOT", PREFLIGHT_OK,
                data_root_status == NK_LAUNCH_DATA_ROOT_NOT_REQUIRED
                    ? "This game does not need a separate data folder."
                    : "This game's data folder is available.",
                NULL, 0);
        } else {
            player_preflight_add(preflight, "DATA_ROOT",
                data_root_status == NK_LAUNCH_DATA_ROOT_MISSING
                    ? PREFLIGHT_MISSING : PREFLIGHT_UNSUPPORTED,
                data_root_reason[0] ? data_root_reason
                    : "This game's data folder could not be checked.",
                issues, 1);
        }
    }

    static const unsigned int font_issues[] = { 313 };
    char font_message[NK_FONT_TEXT_MAX] = "";
    NkFontStatus font_status = nk_font_check_cache(font_root, font_message, sizeof(font_message));
    if (font_status == NK_FONT_STATUS_INVALID) {
        player_preflight_add(preflight, "SYSTEM_FONTS", PREFLIGHT_INVALID,
                             font_message[0] ? font_message : "PSP font cache is invalid; run fonts import <folder>.",
                             font_issues, 1);
    } else {
        NkFontSlotState states[NK_FONT_SLOT_COUNT];
        NkFontLatinIndexState latin_states[NK_FONT_LATIN_INDEX_COUNT];
        char summary[2048] = "";
        char project_root[NK_MAX_PATH];
        char project_font_dir[NK_MAX_PATH * 2];
        bool every_slot;
        /* The project fonts the launch will name as SR_FONTDIR (#4012). */
        player_project_font_root(runtime_root, project_root, sizeof(project_root));
        nk_font_slot_states(font_root, project_root, states);
        snprintf(project_font_dir, sizeof(project_font_dir), "%s%c%s", project_root,
                 nk_platform_path_separator(), NK_FONT_PROJECT_SUBDIR);
        nk_font_latin_index_states(font_root, project_font_dir, latin_states);
        every_slot = states[NK_FONT_SLOT_JAPANESE].source != NK_FONT_SOURCE_NONE &&
                     states[NK_FONT_SLOT_KOREAN].source != NK_FONT_SOURCE_NONE;
        player_font_append(summary, sizeof(summary), states[NK_FONT_SLOT_JAPANESE].detail);
        player_font_append(summary, sizeof(summary), " ");
        for (int index = 0; index < NK_FONT_LATIN_INDEX_COUNT; index++) {
            if (latin_states[index].source == NK_FONT_SOURCE_NONE) every_slot = false;
            player_font_append(summary, sizeof(summary), latin_states[index].detail);
            player_font_append(summary, sizeof(summary), " ");
        }
        player_font_append(summary, sizeof(summary), states[NK_FONT_SLOT_KOREAN].detail);
        {
            /* Every font served but one not the user's own is Synthetic, not OK (#1300):
               the sentence names the fonts that are stand-ins. */
            char missing[sizeof(preflight->checks[0].plain)];
            PlayerPreflightStatus font_preflight;
            player_font_missing_sentence(missing, sizeof(missing), states, latin_states);
            font_preflight = !every_slot ? PREFLIGHT_MISSING
                : missing[0] ? PREFLIGHT_SYNTHETIC : PREFLIGHT_OK;
            player_preflight_add(preflight, "SYSTEM_FONTS", font_preflight, summary, font_issues,
                                 font_preflight == PREFLIGHT_OK ? 0 : 1);
            if (missing[0]) player_preflight_set_plain(preflight, "%s", missing);
        }
    }

    /* The public runtime drives the default device through SDL3 (#301). Whether a
       device exists is only known when the runtime starts; without one the game
       keeps running silently and says so once. */
    player_preflight_add(preflight, "AUDIO_OUTPUT", PREFLIGHT_OK,
                         "Sound plays through your default audio device. With no device, the game runs silently.",
                         NULL, 0);
}

void player_app_build_compatibility_preflight(
    PlayerApp *app, bool disc_readable, bool param_sfo_parsed,
    const NkIsoExecutableReport *executables) {
    if (!app) return;
    player_build_compatibility_preflight_for_game(
        app, &app->inspecting_game, &app->wizard.preflight,
        disc_readable, param_sfo_parsed, executables);
    player_dev_log_add(app, "disc", "%.16s program input: %s, %u of %u encrypted files have "
                       "a decrypted copy, %u still to supply",
                       app->inspecting_game.disc_id[0] ? app->inspecting_game.disc_id : "disc",
                       player_input_class_name(app->wizard.preflight.input.input_class),
                       (unsigned)app->wizard.preflight.input.encrypted_ready,
                       (unsigned)app->wizard.preflight.input.encrypted_total,
                       (unsigned)app->wizard.preflight.input.files_needed);
}

/* Each listed file's size in the input folder, -1 when it is absent. */
static void player_input_file_sizes(const PlayerInputReport *input,
                                    int64_t sizes[PLAYER_INPUT_FILES_MAX]) {
    for (size_t i = 0; i < PLAYER_INPUT_FILES_MAX; i++) sizes[i] = -1;
    if (!input || !input->folder[0]) return;
    for (size_t i = 0; i < input->file_count && i < PLAYER_INPUT_FILES_MAX; i++) {
        char path[NK_MAX_PATH * 2 + PLAYER_INPUT_FILE_NAME_MAX + 2];
        int written = snprintf(path, sizeof(path), "%s%c%s", input->folder,
                               nk_platform_path_separator(), input->files[i].name);
        if (written > 0 && (size_t)written < sizeof(path)) {
            sizes[i] = nk_platform_get_file_size(path);
        }
    }
}

bool player_app_recheck_inspected_disc(PlayerApp *app) {
    IsoInspectResult inspected;
    GameRecord *game;
    if (!app) return false;
    game = &app->inspecting_game;
    if (!game->iso_path[0] || !game->disc_id[0]) {
        player_dev_log_add(app, "disc", "check again: no disc image is being added");
        return false;
    }
    memset(&inspected, 0, sizeof(inspected));
    if (!iso_inspect_file(game->iso_path, &inspected) || !inspected.success ||
        !inspected.param_sfo_parsed ||
        nk_iso_library_key_match(inspected.disc_id, inspected.disc_key_version,
                                 inspected.legacy_disc_id, game->disc_id,
                                 game->disc_key_version) == NK_ISO_KEY_NO_MATCH) {
        /* The image moved, stopped reading, or is now another game: the card
           keeps the first disc's identity, so nothing from this file is used. */
        player_app_build_compatibility_preflight(app, false, false, NULL);
        for (size_t i = 0; i < app->wizard.preflight.count; i++) {
            PlayerPreflightCheck *check = &app->wizard.preflight.checks[i];
            if (strcmp(check->code, "DISC_SFO") != 0) continue;
            snprintf(check->message, sizeof(check->message),
                     "SOURCE_ISO_CHANGED: %.700s no longer reads as %.16s; check again refused.",
                     game->iso_path, game->disc_id);
            snprintf(check->plain, sizeof(check->plain),
                     "The disc image isn't where it was, or it is now a different game. "
                     "Choose the disc again.");
        }
        player_dev_log_add(app, "disc", "check again: %.16s refused, the disc image changed",
                           game->disc_id);
        return false;
    }
    game->iso_size_bytes = inspected.file_size;
    game->executable_eboot_kind = (uint32_t)inspected.executables.eboot.kind;
    game->executable_boot_kind = (uint32_t)inspected.executables.boot.kind;
    game->executable_selection = (uint32_t)inspected.executables.selected;
    game->executable_boot_fallback = inspected.executables.boot_fallback;
    snprintf(game->selected_executable, sizeof(game->selected_executable), "%s",
             inspected.executables.selected_path);
    player_app_build_compatibility_preflight(app, inspected.success,
                                             inspected.param_sfo_parsed,
                                             &inspected.executables);
    return player_preflight_blocking_check(&app->wizard.preflight) == NULL;
}

static void player_package_preflight_set_blocker(
    PlayerPackageBuildPreflight *preflight, const char *code,
    const char *message, const char *plain) {
    if (!preflight) return;
    memset(&preflight->blocker, 0, sizeof(preflight->blocker));
    snprintf(preflight->blocker.code, sizeof(preflight->blocker.code), "%s",
             code ? code : "DISC_SFO");
    preflight->blocker.status = PREFLIGHT_UNSUPPORTED;
    snprintf(preflight->blocker.message, sizeof(preflight->blocker.message), "%s",
             message ? message : "Package build preflight refused the current inputs.");
    snprintf(preflight->blocker.plain, sizeof(preflight->blocker.plain), "%s",
             plain ? plain : "Nakagawa can't build this game with the current inputs.");
    preflight->passed = false;
}

static void player_package_preflight_source_folder(
    const char *source_path, char *out, size_t out_size) {
    char *slash;
    char *backslash;
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!source_path || !source_path[0]) return;
    if (snprintf(out, out_size, "%s", source_path) < 0 ||
        strlen(source_path) >= out_size) {
        out[0] = '\0';
        return;
    }
    slash = strrchr(out, '/');
    backslash = strrchr(out, '\\');
    if (!slash || (backslash && backslash > slash)) slash = backslash;
    if (!slash) {
        out[0] = '\0';
    } else if (slash == out ||
               (slash == out + 2 && out[1] == ':')) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
}

static void player_package_preflight_action_folder(
    PlayerPackageBuildPreflight *preflight, const GameRecord *game,
    const char *runtime_root) {
    char decrypted_elf[NK_MAX_PATH * 2];
    int written;
    if (!preflight || !game || !runtime_root) return;
    if (strcmp(preflight->blocker.code, "EXECUTABLE") == 0 ||
        strcmp(preflight->blocker.code, "GUEST_MODULES") == 0) {
        if (player_decrypted_eboot_paths(runtime_root, game->disc_id,
                                         preflight->action_folder,
                                         sizeof(preflight->action_folder),
                                         decrypted_elf, sizeof(decrypted_elf))) {
            return;
        }
        preflight->action_folder[0] = '\0';
        return;
    }
    if (strcmp(preflight->blocker.code, "TITLE_PROFILE") == 0) {
        const char *subdir = game->is_experimental ? "experimental" : "manifests";
        if (game->is_experimental) {
            written = snprintf(preflight->action_folder,
                               sizeof(preflight->action_folder), "%s%c%s%c%s",
                               runtime_root, nk_platform_path_separator(), subdir,
                               nk_platform_path_separator(), game->disc_id);
        } else {
            written = snprintf(preflight->action_folder,
                               sizeof(preflight->action_folder), "%s%c%s",
                               runtime_root, nk_platform_path_separator(), subdir);
        }
        if (written < 0 || (size_t)written >= sizeof(preflight->action_folder)) {
            preflight->action_folder[0] = '\0';
        }
        return;
    }
    if (strcmp(preflight->blocker.code, "DISC_SFO") == 0) {
        player_package_preflight_source_folder(
            game->iso_path, preflight->action_folder,
            sizeof(preflight->action_folder));
    }
}

/* The files the last check asked for are as they were: none appeared, went
   away or changed size. */
static bool player_package_preflight_input_unchanged(
    const PlayerPackageBuildPreflight *preflight) {
    int64_t sizes[PLAYER_INPUT_FILES_MAX];
    player_input_file_sizes(&preflight->input, sizes);
    return memcmp(sizes, preflight->input_file_sizes, sizeof(sizes)) == 0;
}

/* Whether the preflight was made for this card: the same disc, title, image and
   executable, in the same experimental mode. One check for the cache and both getters, so
   they cannot drift apart (audit 2026-11-17). */
static bool player_package_preflight_is_for(const PlayerPackageBuildPreflight *preflight,
                                            const GameRecord *game) {
    return preflight && game && preflight->checked &&
           preflight->is_experimental == game->is_experimental &&
           strcmp(preflight->disc_id, game->disc_id) == 0 &&
           strcmp(preflight->title_id, game->title_id) == 0 &&
           strcmp(preflight->iso_path, game->iso_path) == 0 &&
           strcmp(preflight->selected_executable, game->selected_executable) == 0;
}

static bool player_package_preflight_cache_matches(
    const PlayerPackageBuildPreflight *preflight, const GameRecord *game,
    const char *runtime_root, int64_t source_size, int64_t profile_size,
    int64_t decrypted_size) {
    return player_package_preflight_is_for(preflight, game) &&
           strcmp(preflight->runtime_root, runtime_root ? runtime_root : "") == 0 &&
           preflight->source_size_bytes == source_size &&
           preflight->profile_size_bytes == profile_size &&
           preflight->decrypted_executable_size_bytes == decrypted_size &&
           player_package_preflight_input_unchanged(preflight);
}

static void player_package_preflight_remember_identity(
    PlayerPackageBuildPreflight *preflight, const GameRecord *game,
    const char *runtime_root, int64_t source_size, int64_t profile_size,
    int64_t decrypted_size) {
    if (!preflight || !game) return;
    preflight->checked = true;
    preflight->is_experimental = game->is_experimental;
    snprintf(preflight->disc_id, sizeof(preflight->disc_id), "%s", game->disc_id);
    snprintf(preflight->title_id, sizeof(preflight->title_id), "%s", game->title_id);
    snprintf(preflight->iso_path, sizeof(preflight->iso_path), "%s", game->iso_path);
    snprintf(preflight->runtime_root, sizeof(preflight->runtime_root), "%s",
             runtime_root ? runtime_root : "");
    snprintf(preflight->selected_executable, sizeof(preflight->selected_executable),
             "%s", game->selected_executable);
    preflight->source_size_bytes = source_size;
    preflight->profile_size_bytes = profile_size;
    preflight->decrypted_executable_size_bytes = decrypted_size;
}

bool player_app_build_package_preflight(PlayerApp *app, int game_index,
                                         bool force) {
    PlayerPackageBuildPreflight *preflight;
    const GameRecord *game;
    IsoInspectResult inspected;
    PlayerCompatibilityPreflight checks;
    char runtime_root[NK_MAX_PATH] = "";
    char profile_path[NK_MAX_PATH * 2] = "";
    char decrypted_dir[NK_MAX_PATH * 2] = "";
    char decrypted_elf[NK_MAX_PATH * 2] = "";
    char message[1024];
    int64_t source_size;
    int64_t profile_size = -1;
    int64_t decrypted_size = -1;
    bool have_runtime_root;
    const PlayerPreflightCheck *blocking;

    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    game = &app->games[game_index];
    preflight = &app->package_build_preflight;
    have_runtime_root = player_app_data_root(app, runtime_root, sizeof(runtime_root));
    source_size = game->iso_path[0]
        ? nk_platform_get_file_size(game->iso_path) : -1;
    if (have_runtime_root && game->is_experimental && game->disc_id[0]) {
        int written = snprintf(profile_path, sizeof(profile_path),
                               "%s%cexperimental%c%s%cprofile.json",
                               runtime_root, nk_platform_path_separator(),
                               nk_platform_path_separator(), game->disc_id,
                               nk_platform_path_separator());
        if (written >= 0 && (size_t)written < sizeof(profile_path)) {
            profile_size = nk_platform_get_file_size(profile_path);
        }
    }
    if (have_runtime_root && game->disc_id[0] &&
        player_decrypted_eboot_paths(runtime_root, game->disc_id,
                                     decrypted_dir, sizeof(decrypted_dir),
                                     decrypted_elf, sizeof(decrypted_elf))) {
        decrypted_size = nk_platform_get_file_size(decrypted_elf);
    }
    if (!force && player_package_preflight_cache_matches(
                      preflight, game, have_runtime_root ? runtime_root : "",
                      source_size, profile_size, decrypted_size)) {
        return preflight->passed;
    }

    memset(preflight, 0, sizeof(*preflight));
    for (size_t i = 0; i < PLAYER_INPUT_FILES_MAX; i++) preflight->input_file_sizes[i] = -1;
    player_package_preflight_remember_identity(
        preflight, game, have_runtime_root ? runtime_root : "",
        source_size, profile_size, decrypted_size);
    if (!have_runtime_root) {
        player_package_preflight_set_blocker(
            preflight, "TITLE_PROFILE",
            "TITLE_PROFILE_DATA_ROOT_UNAVAILABLE: per-user data folder could not be resolved.",
            "Nakagawa couldn't find a safe folder for this game's files. Check that your user folder is available.");
        return false;
    }
    if (!game->disc_id[0] || !game->title_id[0]) {
        player_package_preflight_set_blocker(
            preflight, "TITLE_PROFILE",
            "TITLE_PROFILE_IDENTITY_MISSING: the library entry has no title identity.",
            "The title settings for this disc are missing. Add the disc again.");
        player_package_preflight_action_folder(preflight, game, runtime_root);
        return false;
    }
    if (!game->iso_path[0] || source_size < 0 ||
        !nk_platform_file_exists(game->iso_path)) {
        snprintf(message, sizeof(message),
                 "SOURCE_ISO_MISSING: the library source ISO is unavailable at %.700s.",
                 game->iso_path[0] ? game->iso_path : "the saved library path");
        player_package_preflight_set_blocker(
            preflight, "DISC_SFO", message,
            "The original disc image is missing. Put it back or add the disc again.");
        player_package_preflight_action_folder(preflight, game, runtime_root);
        return false;
    }
    memset(&inspected, 0, sizeof(inspected));
    if (!iso_inspect_file(game->iso_path, &inspected) || !inspected.success) {
        snprintf(message, sizeof(message), "SOURCE_ISO_UNREADABLE: %.700s",
                 inspected.error_message[0] ? inspected.error_message
                                            : "the library source ISO could not be inspected");
        player_package_preflight_set_blocker(
            preflight, "DISC_SFO", message,
            "Nakagawa couldn't read the original disc image. Check it or add the disc again.");
        player_package_preflight_action_folder(preflight, game, runtime_root);
        return false;
    }
    if (!inspected.param_sfo_parsed) {
        player_package_preflight_set_blocker(
            preflight, "DISC_SFO",
            "SOURCE_ISO_SFO_MISSING: PARAM.SFO could not be read from the library source ISO.",
            "The disc's game information is missing. Add the correct disc image again.");
        player_package_preflight_action_folder(preflight, game, runtime_root);
        return false;
    }
    /* An entry made before the v2 key keeps its v1 key (nk_iso_library_key_match). */
    if (nk_iso_library_key_match(inspected.disc_id, inspected.disc_key_version,
                                 inspected.legacy_disc_id, game->disc_id,
                                 game->disc_key_version) == NK_ISO_KEY_NO_MATCH) {
        snprintf(message, sizeof(message),
                 "SOURCE_ISO_IDENTITY_MISMATCH: ISO has disc ID %.32s; library entry expects %.32s.",
                 inspected.disc_id, game->disc_id);
        player_package_preflight_set_blocker(
            preflight, "DISC_SFO", message,
            "The disc image at the saved location is a different game. Put back the original disc image or add the correct disc again.");
        player_package_preflight_action_folder(preflight, game, runtime_root);
        return false;
    }
    if (!game->is_experimental &&
        (!inspected.matched_title_id[0] ||
         strcmp(inspected.matched_title_id, game->title_id) != 0)) {
        snprintf(message, sizeof(message),
                 "TITLE_PROFILE_IDENTITY_MISMATCH: ISO title %.96s does not match library identity %.96s.",
                 inspected.matched_title_id, game->title_id);
        player_package_preflight_set_blocker(
            preflight, "TITLE_PROFILE", message,
            "The disc image no longer matches this game's title settings. Add the correct disc again.");
        player_package_preflight_action_folder(preflight, game, runtime_root);
        return false;
    }
    if (inspected.executables.selected != NK_ISO_EXEC_SELECTION_NONE) {
        const char *library_leaf = strrchr(game->selected_executable, '/');
        const char *library_backslash = strrchr(game->selected_executable, '\\');
        if (!library_leaf || (library_backslash && library_backslash > library_leaf)) {
            library_leaf = library_backslash;
        }
        if (library_leaf) library_leaf++;
        else library_leaf = game->selected_executable;
        if (!library_leaf[0] ||
            !player_name_equals_ignore_case(library_leaf,
                                            inspected.executables.selected_path)) {
            snprintf(message, sizeof(message),
                     "SELECTED_EXECUTABLE_CHANGED: ISO selects %.16s; library entry selects %.96s.",
                     inspected.executables.selected_path,
                     game->selected_executable[0] ? game->selected_executable : "none");
            player_package_preflight_set_blocker(
                preflight, "EXECUTABLE", message,
                "The game's program on this disc has changed. Add the disc again before building.");
            player_package_preflight_action_folder(preflight, game, runtime_root);
            return false;
        }
    } else if (inspected.executables.eboot.kind == NK_ISO_EXEC_MIPS_ELF32) {
        player_package_preflight_set_blocker(
            preflight, "EXECUTABLE",
            "SELECTED_EXECUTABLE_MISSING: the disc has a usable executable but the library did not bind it.",
            "The game's program changed after it was added. Add the disc again before building.");
        player_package_preflight_action_folder(preflight, game, runtime_root);
        return false;
    }

    player_build_compatibility_preflight_for_game(
        app, game, &checks, inspected.success, inspected.param_sfo_parsed,
        &inspected.executables);
    preflight->input = checks.input;
    player_input_file_sizes(&preflight->input, preflight->input_file_sizes);
    blocking = player_preflight_blocking_check(&checks);
    if (!blocking) {
        for (size_t i = 0; i < checks.count; ++i) {
            const PlayerPreflightCheck *check = &checks.checks[i];
            if ((strcmp(check->code, "GUEST_MODULES") == 0 ||
                 strcmp(check->code, "TITLE_PROFILE") == 0) &&
                check->status != PREFLIGHT_OK) {
                blocking = check;
                break;
            }
        }
    }
    if (blocking) {
        preflight->blocker = *blocking;
        preflight->passed = false;
        player_package_preflight_action_folder(preflight, game, runtime_root);
        player_dev_log_add(app, "build preflight", "refused %s: %.160s",
                           blocking->code, blocking->message);
        return false;
    }
    preflight->passed = true;
    player_dev_log_add(app, "build preflight", "%s: input checks passed",
                       game->disc_id);
    return true;
}

const PlayerInputReport *player_app_package_build_input(const PlayerApp *app,
                                                        int game_index) {
    const PlayerPackageBuildPreflight *preflight;
    const GameRecord *game;
    if (!app || game_index < 0 || game_index >= app->game_count) return NULL;
    preflight = &app->package_build_preflight;
    game = &app->games[game_index];
    if (!player_package_preflight_is_for(preflight, game)) return NULL;
    return &preflight->input;
}

const PlayerPreflightCheck *player_app_package_build_preflight_blocker(
    const PlayerApp *app, int game_index) {
    const PlayerPackageBuildPreflight *preflight;
    const GameRecord *game;
    if (!app || game_index < 0 || game_index >= app->game_count) return NULL;
    preflight = &app->package_build_preflight;
    game = &app->games[game_index];
    if (!player_package_preflight_is_for(preflight, game)) return NULL;
    return preflight->passed ? NULL : &preflight->blocker;
}

/* ---- Games built by an older Nakagawa ----------------------------------------
   The scan compares what each package records about the Nakagawa that built
   it (nk_title_manifest_aot_package_build_identity) with what a build from this
   player's own source tree would record (nk_title_manifest_source_build_identity).
   An outdated package is never refused: it validates, launches, and gets a
   suggestion to rebuild. Rebuild all runs a queue, one title at a time, through
   the package builder BUILD PACKAGE uses. */

static int player_outdated_compare(const void *left, const void *right) {
    return strcmp(((const PlayerOutdatedTitle *)left)->disc_id,
                  ((const PlayerOutdatedTitle *)right)->disc_id);
}

static const PlayerOutdatedTitle *player_outdated_find(const PlayerApp *app,
                                                       const char *disc_id) {
    if (!app || !disc_id || !disc_id[0] || app->outdated.count <= 0) return NULL;
    PlayerOutdatedTitle key;
    memset(&key, 0, sizeof(key));
    if (strlen(disc_id) >= sizeof(key.disc_id)) return NULL;
    snprintf(key.disc_id, sizeof(key.disc_id), "%s", disc_id);
    return (const PlayerOutdatedTitle *)bsearch(
        &key, app->outdated.titles, (size_t)app->outdated.count,
        sizeof(app->outdated.titles[0]), player_outdated_compare);
}

static const PlayerOutdatedTitle *player_outdated_find_package(const PlayerApp *app,
                                                               const GameRecord *game) {
    if (!game) return NULL;
    const PlayerOutdatedTitle *title = player_outdated_find(app, game->disc_id);
    return title && strcmp(title->variant, game->enhancement_package_id) == 0 ? title : NULL;
}

static void player_outdated_remove(PlayerApp *app, const char *disc_id) {
    const PlayerOutdatedTitle *found = player_outdated_find(app, disc_id);
    if (!found) return;
    size_t index = (size_t)(found - app->outdated.titles);
    size_t after = (size_t)app->outdated.count - index - 1u;
    memmove(&app->outdated.titles[index], &app->outdated.titles[index + 1u],
            after * sizeof(app->outdated.titles[0]));
    app->outdated.count--;
}

bool player_app_build_source_root(const PlayerApp *app, char *out, size_t out_size) {
    char cli[NK_MAX_PATH];
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!app || !package_builder_find_cli(app->install_root, cli, sizeof(cli))) return false;
    return player_source_root_from_cli(cli, out, out_size);
}

bool player_source_root_from_cli(const char *cli, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!cli || !cli[0]) return false;
    /* <root>/tools/nk_cli.py: the root is two names up. A bare relative
       "tools/nk_cli.py" is the working directory's. */
    size_t length = strlen(cli);
    for (int level = 0; level < 2; level++) {
        while (length > 0 && cli[length - 1] != '/' && cli[length - 1] != '\\') length--;
        if (length == 0) break;
        length--;
    }
    /* A tree at a filesystem or drive root keeps that root ("/", "C:\"), never the
       working directory or the drive's current folder (audit 2026-11-17). */
    if (length == 0 && (cli[0] == '/' || cli[0] == '\\')) {
        length = 1;
    } else if (length == 2 && cli[1] == ':' &&
               ((cli[0] >= 'A' && cli[0] <= 'Z') || (cli[0] >= 'a' && cli[0] <= 'z')) &&
               (cli[2] == '\\' || cli[2] == '/')) {
        length = 3;
    }
    if (length == 0) {
        if (out_size < 2) return false;
        snprintf(out, out_size, ".");
        return true;
    }
    if (length >= out_size) return false;
    memcpy(out, cli, length);
    out[length] = '\0';
    return true;
}

static bool player_outdated_package_root(const PlayerApp *app, char *out, size_t out_size) {
    if (!app->runtime_root[0]) return nk_platform_resolve_app_data_dir(out, out_size);
    int written = snprintf(out, out_size, "%s", app->runtime_root);
    return written >= 0 && (size_t)written < out_size;
}

static bool player_outdated_scan_game(const GameRecord *game) {
    /* The demos beside the player are rebuilt with the player itself. */
    return game->disc_id[0] && game->title_id[0] && !game->is_sample &&
           !game->is_showcase_package && !player_game_is_showcase(game) &&
           strlen(game->disc_id) < MAX_DISC_ID_LEN;
}

static bool player_package_built_by_older_version(const char *root, const char *disc_id,
                                                   const char *variant,
                                                   const NkPackageBuildIdentity *current) {
    NkPackageBuildIdentity built;
    return nk_title_manifest_aot_package_build_identity(root, disc_id, variant, &built) &&
           !nk_package_build_identity_equal(&built, current);
}

bool player_app_outdated_scan_begin(PlayerApp *app, PlayerOutdatedScan *scan) {
    if (!app || !scan) return false;
    memset(scan, 0, sizeof(*scan));
    app->outdated.scan_requested = false;
    if (!player_outdated_package_root(app, scan->user_data_root, sizeof(scan->user_data_root))) {
        return false;
    }
    scan->identity_known = app->outdated.identity_known;
    scan->identity = app->outdated.identity;
    if (!scan->identity_known &&
        !player_app_build_source_root(app, scan->source_root, sizeof(scan->source_root))) {
        /* No source tree, so nothing can be rebuilt here: nothing is called
           outdated, and no worker is needed to say so. */
        app->outdated.scanned = true;
        app->outdated.count = 0;
        app->outdated.prompt_visible = false;
        player_dev_log_add(app, "rebuild", "no build source tree found; package ages not checked");
        return false;
    }
    for (int i = 0; i < app->game_count && scan->count < MAX_LIBRARY_GAMES; i++) {
        const GameRecord *game = &app->games[i];
        if (!player_outdated_scan_game(game)) continue;
        snprintf(scan->disc_ids[scan->count], sizeof(scan->disc_ids[0]), "%s", game->disc_id);
        snprintf(scan->iso_paths[scan->count], sizeof(scan->iso_paths[0]), "%s",
                 game->iso_path);
        /* The package PLAY starts and a rebuild builds (#4325). */
        snprintf(scan->variants[scan->count], sizeof(scan->variants[0]), "%s",
                 game->enhancement_package_id);
        scan->count++;
    }
    app->outdated.scan_running = true;
    return true;
}

void player_outdated_scan_run(PlayerOutdatedScan *scan) {
    if (!scan) return;
    if (!scan->identity_known) {
        scan->identity_known = nk_title_manifest_source_build_identity(
            scan->source_root, &scan->identity);
    }
    if (!scan->identity_known) return;
    for (int i = 0; i < scan->count; i++) {
        if (!player_package_built_by_older_version(scan->user_data_root, scan->disc_ids[i],
                                                    scan->variants[i], &scan->identity)) {
            continue;
        }
        scan->outdated[i] = true;
        scan->disc_missing[i] = scan->iso_paths[i][0] == '\0' ||
                                !nk_platform_file_exists(scan->iso_paths[i]);
    }
}

bool player_app_selected_package_outdated(PlayerApp *app, const GameRecord *game) {
    char root[NK_MAX_PATH];
    if (!app || !game || !player_outdated_scan_game(game) ||
        !player_outdated_package_root(app, root, sizeof(root))) return false;
    if (!app->outdated.identity_known) {
        char source_root[NK_MAX_PATH];
        if (!player_app_build_source_root(app, source_root, sizeof(source_root)) ||
            !nk_title_manifest_source_build_identity(source_root, &app->outdated.identity)) {
            return false;
        }
        app->outdated.identity_known = true;
    }
    return player_package_built_by_older_version(root, game->disc_id,
                                                  game->enhancement_package_id,
                                                  &app->outdated.identity);
}

void player_app_outdated_scan_finish(PlayerApp *app, const PlayerOutdatedScan *scan,
                                     const char *player_version) {
    if (!app || !scan) return;
    app->outdated.scan_running = false;
    if (player_version) {
        snprintf(app->outdated.player_version, sizeof(app->outdated.player_version), "%s",
                 player_version);
    }
    app->outdated.scanned = true;
    if (scan->identity_known && !app->outdated.identity_known) {
        app->outdated.identity_known = true;
        app->outdated.identity = scan->identity;
    }
    app->outdated.count = 0;
    for (int i = 0; scan->identity_known && i < scan->count; i++) {
        /* The library may have changed while the worker read the packages. */
        if (!scan->outdated[i]) continue;
        int index = player_app_find_game_by_disc_id(app, scan->disc_ids[i]);
        if (index < 0 || strcmp(scan->variants[i], app->games[index].enhancement_package_id) != 0) {
            continue;
        }
        PlayerOutdatedTitle *title = &app->outdated.titles[app->outdated.count++];
        snprintf(title->disc_id, sizeof(title->disc_id), "%s", scan->disc_ids[i]);
        snprintf(title->variant, sizeof(title->variant), "%s", scan->variants[i]);
        title->disc_missing = scan->disc_missing[i];
    }
    if (app->outdated.count > 1) {
        qsort(app->outdated.titles, (size_t)app->outdated.count,
              sizeof(app->outdated.titles[0]), player_outdated_compare);
    }
    /* A title the queue skipped for its missing disc, whose disc is back: a
       running queue takes it again, a finished one forgets the skip. */
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    bool requeued = false;
    for (int i = queue->count - 1; i >= 0; i--) {
        const PlayerOutdatedTitle *title =
            player_outdated_find(app, queue->entries[i].disc_id);
        if (queue->entries[i].state != PLAYER_REBUILD_NO_DISC || !title ||
            title->disc_missing) continue;
        if (queue->active) {
            queue->entries[i].state = PLAYER_REBUILD_PENDING;
            requeued = true;
        } else {
            memmove(&queue->entries[i], &queue->entries[i + 1],
                    (size_t)(queue->count - i - 1) * sizeof(queue->entries[0]));
            queue->count--;
        }
    }
    if (requeued) (void)player_app_rebuild_queue_save(app);
    if (app->outdated.count == 0) {
        app->outdated.prompt_visible = false;
    } else if (!app->rebuild_queue.active && app->outdated.player_version[0] &&
               strcmp(app->settings.rebuild_prompt_version,
                      app->outdated.player_version) != 0) {
        app->outdated.prompt_visible = true;
    }
    player_dev_log_add(app, "rebuild", "%d of %d games built by an older Nakagawa",
                       app->outdated.count, scan->count);
}

bool player_app_game_is_outdated(const PlayerApp *app, const GameRecord *game) {
    return player_outdated_find_package(app, game) != NULL;
}

int player_app_outdated_count(const PlayerApp *app) {
    return app ? app->outdated.count : 0;
}

bool player_app_rebuild_prompt_visible(const PlayerApp *app) {
    return app && app->outdated.prompt_visible && app->outdated.count > 0;
}

static size_t player_written_length(int written, size_t out_size) {
    if (written < 0) return 0;
    return (size_t)written < out_size ? (size_t)written : out_size - 1u;
}

size_t player_app_rebuild_prompt_text(const PlayerApp *app, char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    int count = player_app_outdated_count(app);
    int written = count == 1
        ? snprintf(out, out_size, "1 game was built by an older Nakagawa. Rebuild it to "
                   "get this version's fixes and new features.")
        : snprintf(out, out_size, "%d games were built by an older Nakagawa. Rebuild them "
                   "to get this version's fixes and new features.", count);
    return player_written_length(written, out_size);
}

void player_app_rebuild_prompt_answer(PlayerApp *app, bool rebuild_all) {
    if (!app || !app->outdated.prompt_visible) return;
    app->outdated.prompt_visible = false;
    snprintf(app->settings.rebuild_prompt_version,
             sizeof(app->settings.rebuild_prompt_version), "%s",
             app->outdated.player_version);
    if (player_app_save_settings(app, NULL) != NK_OK) {
        player_dev_log_add(app, "rebuild", "the prompt's answer could not be saved");
    }
    player_dev_log_add(app, "rebuild", "prompt answered: %s",
                       rebuild_all ? "Rebuild all" : "Later");
    if (rebuild_all) (void)player_app_rebuild_all(app);
}

static int player_rebuild_find_count(const PlayerRebuildQueue *queue, int count,
                                     const char *disc_id) {
    for (int i = 0; queue && disc_id && i < count; i++) {
        if (strcmp(queue->entries[i].disc_id, disc_id) == 0) return i;
    }
    return -1;
}

static int player_rebuild_find(const PlayerRebuildQueue *queue, const char *disc_id) {
    return queue ? player_rebuild_find_count(queue, queue->count, disc_id) : -1;
}

static int player_rebuild_active_index(const PlayerRebuildQueue *queue) {
    for (int i = 0; i < queue->count; i++) {
        if (queue->entries[i].state == PLAYER_REBUILD_ACTIVE) return i;
    }
    return -1;
}

/* The queue goes on, or a paused one still finishes the build that runs. */
static bool player_rebuild_queue_running(const PlayerApp *app) {
    return app && app->rebuild_queue.active && !app->rebuild_queue.paused &&
           (!app->rebuild_queue.held || player_rebuild_active_index(&app->rebuild_queue) >= 0);
}

/* The games this run of the queue has finished with: built, failed, or skipped
   for a missing disc. */
static int player_rebuild_run_finished(const PlayerRebuildQueue *queue) {
    int finished = 0;
    for (int i = 0; i < queue->count; i++) {
        PlayerRebuildState state = queue->entries[i].state;
        if (state != PLAYER_REBUILD_PENDING && state != PLAYER_REBUILD_ACTIVE) finished++;
    }
    return finished;
}

/* A waiting or building game's place in this run of the queue, from 1, and the
   run's size in *out_total: the games the run has finished with come first.
   The library header and the cards both show these numbers, so they agree
   (#4311). 0 for a game that neither waits nor builds. */
static int player_rebuild_run_place(const PlayerApp *app, const char *disc_id, int *out_total) {
    int waiting = 0;
    int place = player_app_build_queue_place(app, disc_id, &waiting);
    int finished = app && app->rebuild_queue.active
        ? player_rebuild_run_finished(&app->rebuild_queue) : 0;
    if (out_total) *out_total = finished + waiting;
    return place > 0 ? finished + place : 0;
}

bool player_app_rebuild_banner_visible(const PlayerApp *app) {
    if (!app || player_app_rebuild_prompt_visible(app)) return false;
    /* A running queue shows its count whether or not the notice was hidden,
       and a paused one says it waits (its Queue button resumes it). */
    if (player_rebuild_queue_running(app) || player_app_build_queue_has_waiting(app)) {
        return true;
    }
    return app->outdated.count > 0 && !app->outdated.banner_dismissed;
}

size_t player_app_rebuild_banner_text(const PlayerApp *app, char *out, size_t out_size,
                                      bool *offers_rebuild_all) {
    if (offers_rebuild_all) *offers_rebuild_all = false;
    if (!out || out_size == 0) return 0;
    out[0] = '\0';
    if (!app) return 0;
    int written;
    if (player_rebuild_queue_running(app)) {
        bool first_builds = false;
        for (int i = 0; i < app->rebuild_queue.count; i++) {
            if (app->rebuild_queue.entries[i].kind == PLAYER_QUEUE_BUILD) first_builds = true;
        }
        /* The game that builds, or the next one: the first that waits. Its
           card shows the same two numbers (player_rebuild_run_place). */
        int total = 0;
        int finished = player_rebuild_run_finished(&app->rebuild_queue);
        (void)player_rebuild_run_place(app, "", &total);
        int current = finished < total ? finished + 1 : finished;
        written = snprintf(out, out_size, "%s %d of %d",
                           first_builds ? "Building" : "Rebuilding", current, total);
    } else if (player_app_build_queue_has_waiting(app) &&
               (app->outdated.count == 0 || app->outdated.banner_dismissed)) {
        /* Paused (the person's Pause, or a build could not start): nothing
           builds until Resume. */
        int total = 0;
        (void)player_app_build_queue_place(app, "", &total);
        written = total == 1
            ? snprintf(out, out_size, "The build queue is paused. 1 game is waiting.")
            : snprintf(out, out_size, "The build queue is paused. %d games are waiting.", total);
    } else {
        int count = app->outdated.count;
        written = count == 1
            ? snprintf(out, out_size, "1 game was built by an older Nakagawa.")
            : snprintf(out, out_size, "%d games were built by an older Nakagawa.", count);
        if (offers_rebuild_all) *offers_rebuild_all = count > 0;
    }
    return player_written_length(written, out_size);
}

void player_app_rebuild_banner_dismiss(PlayerApp *app) {
    if (app) app->outdated.banner_dismissed = true;
}

static bool player_played_anyway(const PlayerApp *app, const char *disc_id) {
    for (int i = 0; i < app->outdated.played_anyway_count; i++) {
        if (strcmp(app->outdated.played_anyway[i], disc_id) == 0) return true;
    }
    return false;
}

bool player_app_request_play(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    const GameRecord *game = &app->games[game_index];
    if (app->build_session.is_building &&
        strcmp(app->build_session.disc_id, game->disc_id) == 0) {
        player_app_discard_launch_request(app);
        player_dev_log_add(app, "launch", "%s: not started while its package rebuilds",
                           game->disc_id);
        return false;
    }
    const PlayerRebuildEntry *entry = player_app_rebuild_entry(app, game);
    bool queued = entry && app->rebuild_queue.active &&
                  (entry->state == PLAYER_REBUILD_PENDING ||
                   entry->state == PLAYER_REBUILD_ACTIVE);
    /* Ask only when a rebuild can follow: its disc is there and it is not
       already waiting its turn. */
    if (!queued && !player_played_anyway(app, game->disc_id) && game->iso_path[0] &&
        nk_platform_file_exists(game->iso_path) && player_app_selected_package_outdated(app, game)) {
        player_app_discard_launch_request(app);
        app->outdated.reminder_visible = true;
        snprintf(app->outdated.reminder_disc_id, sizeof(app->outdated.reminder_disc_id),
                 "%s", game->disc_id);
        return false;
    }
    player_app_request_launch(app, game_index);
    return app->request_launch && app->request_launch_index == game_index;
}

bool player_app_rebuild_reminder_visible(const PlayerApp *app) {
    return app && app->outdated.reminder_visible &&
           player_app_find_game_by_disc_id(app, app->outdated.reminder_disc_id) >= 0;
}

void player_app_rebuild_reminder_play_anyway(PlayerApp *app) {
    if (!app || !app->outdated.reminder_visible) return;
    app->outdated.reminder_visible = false;
    int index = player_app_find_game_by_disc_id(app, app->outdated.reminder_disc_id);
    if (index < 0) return;
    if (!player_played_anyway(app, app->outdated.reminder_disc_id)) {
        int slots = (int)(sizeof(app->outdated.played_anyway) /
                          sizeof(app->outdated.played_anyway[0]));
        if (app->outdated.played_anyway_count == slots) {
            memmove(&app->outdated.played_anyway[0], &app->outdated.played_anyway[1],
                    (size_t)(slots - 1) * sizeof(app->outdated.played_anyway[0]));
            app->outdated.played_anyway_count--;
        }
        snprintf(app->outdated.played_anyway[app->outdated.played_anyway_count++],
                 sizeof(app->outdated.played_anyway[0]), "%s",
                 app->outdated.reminder_disc_id);
    }
    player_app_request_launch(app, index);
}

void player_app_rebuild_reminder_rebuild_now(PlayerApp *app) {
    if (!app || !app->outdated.reminder_visible) return;
    app->outdated.reminder_visible = false;
    (void)player_app_rebuild_enqueue(app, app->outdated.reminder_disc_id);
}

const PlayerRebuildEntry *player_app_rebuild_entry(const PlayerApp *app,
                                                   const GameRecord *game) {
    if (!app || !game || !game->disc_id[0]) return NULL;
    int index = player_rebuild_find(&app->rebuild_queue, game->disc_id);
    return index >= 0 ? &app->rebuild_queue.entries[index] : NULL;
}

bool player_app_rebuild_queue_path(const PlayerApp *app, char *out, size_t out_size) {
    char folder[MAX_PATH_LEN];
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!app) return false;
    if (app->settings_path[0]) {
        if (!player_path_parent_folder(app->settings_path, folder, sizeof(folder))) return false;
    } else if (!nk_platform_get_path(NK_PATH_CONFIG, folder, sizeof(folder))) {
        return false;
    }
    size_t length = strlen(folder);
    bool has_separator = length > 0 && (folder[length - 1] == '/' || folder[length - 1] == '\\');
    int written = snprintf(out, out_size, "%s%s%s", folder,
                           has_separator ? "" : (nk_platform_path_separator() == '/' ? "/" : "\\"),
                           PLAYER_REBUILD_QUEUE_FILE);
    return written > 0 && (size_t)written < out_size;
}

static const char *player_rebuild_state_name(PlayerRebuildState state) {
    switch (state) {
        case PLAYER_REBUILD_DONE: return "done";
        case PLAYER_REBUILD_NO_DISC: return "missing_disc";
        case PLAYER_REBUILD_FAILED: return "failed";
        case PLAYER_REBUILD_ACTIVE:   /* starts again after a restart */
        case PLAYER_REBUILD_PENDING:
        default: return "pending";
    }
}

static bool player_rebuild_state_from_name(const char *name, PlayerRebuildState *out) {
    if (!name) return false;
    if (strcmp(name, "pending") == 0) *out = PLAYER_REBUILD_PENDING;
    else if (strcmp(name, "done") == 0) *out = PLAYER_REBUILD_DONE;
    else if (strcmp(name, "missing_disc") == 0) *out = PLAYER_REBUILD_NO_DISC;
    else if (strcmp(name, "failed") == 0) *out = PLAYER_REBUILD_FAILED;
    else return false;
    return true;
}

static const char *player_queue_kind_name(PlayerQueueKind kind) {
    return kind == PLAYER_QUEUE_BUILD ? "build" : "rebuild";
}

static bool player_queue_kind_from_name(const char *name, PlayerQueueKind *out) {
    if (!name) return false;
    if (strcmp(name, "build") == 0) *out = PLAYER_QUEUE_BUILD;
    else if (strcmp(name, "rebuild") == 0) *out = PLAYER_QUEUE_REBUILD;
    else return false;
    return true;
}

static bool player_rebuild_disc_id_valid(const char *disc_id) {
    return disc_id && player_disc_id_text_ok(disc_id, strlen(disc_id));
}

bool player_app_rebuild_queue_paused_path(const PlayerApp *app, char *out, size_t out_size) {
    char path[MAX_PATH_LEN];
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!player_app_rebuild_queue_path(app, path, sizeof(path))) return false;
    size_t length = strlen(path);
    size_t name = strlen(PLAYER_REBUILD_QUEUE_FILE);
    if (length < name) return false;
    path[length - name] = '\0';
    int written = snprintf(out, out_size, "%s%s", path, PLAYER_REBUILD_QUEUE_PAUSED_FILE);
    if (written <= 0 || (size_t)written >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* The pause marker follows the queue: there while a queue is paused, gone
   otherwise. Its presence is the whole record. */
static bool player_rebuild_queue_sync_paused(const PlayerApp *app) {
    char marker[MAX_PATH_LEN];
    if (!player_app_rebuild_queue_paused_path(app, marker, sizeof(marker))) return false;
    if (!(app->rebuild_queue.active && app->rebuild_queue.held)) {
        return !nk_platform_file_exists(marker) || nk_remove_utf8(marker) == 0;
    }
    if (nk_platform_file_exists(marker)) return true;
    FILE *f = nk_fopen_utf8(marker, "wb");
    if (!f) return false;
    bool ok = fputs("paused\n", f) >= 0;
    ok = fclose(f) == 0 && ok;
    if (!ok) nk_remove_utf8(marker);
    return ok;
}

bool player_app_rebuild_queue_save(const PlayerApp *app) {
    char path[MAX_PATH_LEN];
    char tmp_path[MAX_PATH_LEN + 8];
    if (!app || !player_app_rebuild_queue_path(app, path, sizeof(path))) return false;
    /* A newer Nakagawa's queue is neither replaced nor removed. */
    if (app->rebuild_queue.file_is_newer) return false;
    if (!app->rebuild_queue.active) {
        /* Nothing is pending: there is nothing to resume, nor to pause. */
        bool removed = !nk_platform_file_exists(path) || nk_remove_utf8(path) == 0;
        return player_rebuild_queue_sync_paused(app) && removed;
    }
    char folder[MAX_PATH_LEN];
    if (player_path_parent_folder(path, folder, sizeof(folder)) &&
        !nk_platform_dir_exists(folder)) {
        (void)nk_platform_mkdir_p(folder);
    }
    int written = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (written <= 0 || (size_t)written >= sizeof(tmp_path)) return false;
    FILE *f = nk_fopen_utf8(tmp_path, "wb");
    if (!f) return false;
    fprintf(f, "{\n  \"format\": \"%s\",\n  \"schema_version\": %d,\n  \"titles\": [",
            PLAYER_REBUILD_QUEUE_FORMAT, PLAYER_REBUILD_QUEUE_SCHEMA_VERSION);
    for (int i = 0; i < app->rebuild_queue.count; i++) {
        /* Disc IDs are checked to be plain letters, digits, - and _ when they
           are read back, so they need no escaping. */
        fprintf(f, "%s\n    {\"disc_id\": \"%s\", \"kind\": \"%s\", \"state\": \"%s\"}",
                i ? "," : "", app->rebuild_queue.entries[i].disc_id,
                player_queue_kind_name(app->rebuild_queue.entries[i].kind),
                player_rebuild_state_name(app->rebuild_queue.entries[i].state));
    }
    fprintf(f, "\n  ]\n}\n");
    bool ok = fflush(f) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || nk_rename_utf8(tmp_path, path) != 0) {
        nk_remove_utf8(tmp_path);
        return false;
    }
    return player_rebuild_queue_sync_paused(app);
}

bool player_app_rebuild_queue_load(PlayerApp *app) {
    char path[MAX_PATH_LEN];
    char marker[MAX_PATH_LEN];
    if (!app || !player_app_rebuild_queue_path(app, path, sizeof(path))) return false;
    bool marked = player_app_rebuild_queue_paused_path(app, marker, sizeof(marker)) &&
                  nk_platform_file_exists(marker);
    if (!nk_platform_file_exists(path)) {
        /* An older player finished the queue and left the pause behind. */
        if (marked && nk_remove_utf8(marker) == 0) {
            player_dev_log_add(app, "rebuild", "a pause marker with no queue was removed");
        }
        return false;
    }
    FILE *f = nk_fopen_utf8(path, "rb");
    if (!f) return false;
    char *text = NULL;
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
    if (size > 0 && size <= 1024L * 1024L && fseek(f, 0, SEEK_SET) == 0) {
        text = (char *)malloc((size_t)size + 1u);
        if (text && fread(text, 1, (size_t)size, f) == (size_t)size) {
            text[size] = '\0';
        } else {
            free(text);
            text = NULL;
        }
    }
    fclose(f);
    if (!text) {
        player_dev_log_add(app, "rebuild", "the rebuild queue file is unreadable; not resumed");
        return false;
    }
    char error[128] = "";
    NkJsonNode *root = nk_json_parse(text, (size_t)size, error, sizeof(error));
    free(text);
    const char *why = NULL;
    int64_t schema = 0;
    const NkJsonNode *titles = root ? nk_json_obj_get(root, "titles") : NULL;
    const char *format = root ? nk_json_get_string(nk_json_obj_get(root, "format")) : NULL;
    if (!root || root->type != NK_JSON_OBJECT || root->u.obj.count != 3) {
        why = "is not a rebuild queue";
    } else if (!format || strcmp(format, PLAYER_REBUILD_QUEUE_FORMAT) != 0) {
        why = "has another format";
    } else if (!nk_json_get_int64(nk_json_obj_get(root, "schema_version"), &schema) ||
               schema < 1) {
        why = "has no valid schema_version";
    } else if (schema > PLAYER_REBUILD_QUEUE_SCHEMA_VERSION) {
        why = "was written by a newer Nakagawa";
        app->rebuild_queue.file_is_newer = true;
    } else if (!titles || titles->type != NK_JSON_ARRAY ||
               nk_json_array_count(titles) > MAX_LIBRARY_GAMES) {
        why = "has no valid title list";
    }
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    int count = 0;
    for (size_t i = 0; !why && i < nk_json_array_count(titles); i++) {
        const NkJsonNode *item = nk_json_array_get(titles, i);
        const char *disc_id = nk_json_get_string(nk_json_obj_get(item, "disc_id"));
        PlayerRebuildState state;
        /* Schema 1 queued only rebuilds and had no kind. */
        PlayerQueueKind kind = PLAYER_QUEUE_REBUILD;
        size_t members = schema == 1 ? 2u : 3u;
        if (!item || item->type != NK_JSON_OBJECT || item->u.obj.count != members ||
            !player_rebuild_disc_id_valid(disc_id) ||
            !player_rebuild_state_from_name(
                nk_json_get_string(nk_json_obj_get(item, "state")), &state) ||
            (schema >= 2 && !player_queue_kind_from_name(
                nk_json_get_string(nk_json_obj_get(item, "kind")), &kind)) ||
            player_rebuild_find_count(queue, count, disc_id) >= 0) {
            why = "has an invalid title";
            break;
        }
        snprintf(queue->entries[count].disc_id, sizeof(queue->entries[count].disc_id), "%s",
                 disc_id);
        queue->entries[count].state = state;
        queue->entries[count].kind = kind;
        count++;
    }
    if (root) nk_json_free(root);
    if (why) {
        /* Left in place: a newer Nakagawa may still resume it. */
        queue->count = 0;
        queue->active = false;
        player_dev_log_add(app, "rebuild", "the rebuild queue file %s; not resumed", why);
        return false;
    }
    queue->count = count;
    queue->paused = false;
    queue->build_generation = 0;
    queue->active = false;
    for (int i = 0; i < count; i++) {
        if (queue->entries[i].state == PLAYER_REBUILD_PENDING) queue->active = true;
    }
    queue->held = queue->active && marked;
    player_dev_log_add(app, "rebuild", "build queue %s with %d titles%s",
                       queue->held ? "loaded, paused," : "resumed", count,
                       schema == 1 ? " (from a schema 1 rebuild queue)" : "");
    /* Schema 1 becomes schema 2 on disk at once: every title a rebuild. */
    if (schema == 1 && !player_app_rebuild_queue_save(app)) {
        player_dev_log_add(app, "rebuild", "the schema 1 queue file could not be rewritten");
    }
    return true;
}

static void player_rebuild_queue_drop(PlayerRebuildQueue *queue, int index) {
    memmove(&queue->entries[index], &queue->entries[index + 1],
            (size_t)(queue->count - index - 1) * sizeof(queue->entries[0]));
    queue->count--;
}

/* Adds (or re-queues) one title, last in the queue. */
static bool player_rebuild_queue_add(PlayerApp *app, const char *disc_id, PlayerQueueKind kind) {
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    if (!player_rebuild_disc_id_valid(disc_id) ||
        player_app_find_game_by_disc_id(app, disc_id) < 0) return false;
    int index = player_rebuild_find(queue, disc_id);
    if (index >= 0) {
        if (queue->entries[index].state == PLAYER_REBUILD_PENDING ||
            queue->entries[index].state == PLAYER_REBUILD_ACTIVE) return false;
        /* Finished (done, skipped or failed): it waits again, behind the rest. */
        player_rebuild_queue_drop(queue, index);
    }
    if (queue->count >= MAX_LIBRARY_GAMES) return false;
    snprintf(queue->entries[queue->count].disc_id,
             sizeof(queue->entries[queue->count].disc_id), "%s", disc_id);
    queue->entries[queue->count].state = PLAYER_REBUILD_PENDING;
    queue->entries[queue->count].kind = kind;
    queue->count++;
    return true;
}

static bool player_rebuild_queue_start(PlayerApp *app, int added) {
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    bool resumed = queue->active && queue->paused;
    if (added == 0 && !resumed) return false;
    queue->active = true;
    queue->paused = false;
    if (!player_app_rebuild_queue_save(app)) {
        player_dev_log_add(app, "rebuild", "the rebuild queue could not be saved; "
                           "it will not resume after a restart");
    }
    return true;
}

/* A queue that had finished starts a new run, so its count is this run's. */
static void player_rebuild_queue_begin_run(PlayerApp *app) {
    if (!app->rebuild_queue.active) {
        app->rebuild_queue.count = 0;
        app->rebuild_queue.build_generation = 0;
    }
}

bool player_app_rebuild_enqueue(PlayerApp *app, const char *disc_id) {
    if (!app) return false;
    player_rebuild_queue_begin_run(app);
    int added = player_rebuild_queue_add(app, disc_id, PLAYER_QUEUE_REBUILD) ? 1 : 0;
    if (added) player_dev_log_add(app, "rebuild", "%s queued for a rebuild", disc_id);
    return player_rebuild_queue_start(app, added);
}

bool player_app_build_queue_add(PlayerApp *app, int game_index) {
    if (!app || game_index < 0 || game_index >= app->game_count) return false;
    const GameRecord *game = &app->games[game_index];
    PlayerQueueKind kind = player_app_game_is_outdated(app, game) ? PLAYER_QUEUE_REBUILD
                                                                    : PLAYER_QUEUE_BUILD;
    player_rebuild_queue_begin_run(app);
    if (!player_rebuild_queue_add(app, game->disc_id, kind)) return false;
    int total = 0;
    int place = player_app_build_queue_place(app, game->disc_id, &total);
    player_dev_log_add(app, "rebuild", "%s added to the build queue (%d of %d)",
                       game->disc_id, place, total);
    return player_rebuild_queue_start(app, 1);
}

static bool player_rebuild_waiting(const PlayerRebuildEntry *entry) {
    return entry->state == PLAYER_REBUILD_PENDING || entry->state == PLAYER_REBUILD_ACTIVE;
}

bool player_app_build_queue_has_waiting(const PlayerApp *app) {
    if (!app || !app->rebuild_queue.active) return false;
    for (int i = 0; i < app->rebuild_queue.count; i++) {
        if (player_rebuild_waiting(&app->rebuild_queue.entries[i])) return true;
    }
    return false;
}

int player_app_build_queue_place(const PlayerApp *app, const char *disc_id, int *out_total) {
    int place = 0;
    int total = 0;
    if (app && app->rebuild_queue.active) {
        /* The one building was the first that waited when it started, and
           nothing moves past it, so it is always first. */
        int active = player_rebuild_active_index(&app->rebuild_queue);
        if (active >= 0) {
            total = 1;
            if (disc_id && strcmp(app->rebuild_queue.entries[active].disc_id, disc_id) == 0) {
                place = 1;
            }
        }
        for (int i = 0; i < app->rebuild_queue.count; i++) {
            const PlayerRebuildEntry *entry = &app->rebuild_queue.entries[i];
            if (entry->state != PLAYER_REBUILD_PENDING) continue;
            total++;
            if (disc_id && strcmp(entry->disc_id, disc_id) == 0) place = total;
        }
    }
    if (out_total) *out_total = total;
    return place;
}

bool player_app_build_queue_remove(PlayerApp *app, const char *disc_id) {
    if (!app || !app->rebuild_queue.active) return false;
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    int index = player_rebuild_find(queue, disc_id);
    if (index < 0 || queue->entries[index].state != PLAYER_REBUILD_PENDING) return false;
    player_rebuild_queue_drop(queue, index);
    player_dev_log_add(app, "rebuild", "%s removed from the build queue", disc_id);
    if (!player_app_build_queue_has_waiting(app)) {
        /* Nothing waits: the queue ends, and its file goes. */
        queue->active = false;
        queue->paused = false;
        queue->held = false;
        queue->build_generation = 0;
        player_dev_log_add(app, "rebuild", "build queue emptied");
    }
    (void)player_app_rebuild_queue_save(app);
    return true;
}

bool player_app_build_queue_move(PlayerApp *app, const char *disc_id, int direction) {
    if (!app || !app->rebuild_queue.active || direction == 0) return false;
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    int index = player_rebuild_find(queue, disc_id);
    if (index < 0 || queue->entries[index].state != PLAYER_REBUILD_PENDING) return false;
    int step = direction < 0 ? -1 : 1;
    int other = index + step;
    /* Past finished titles, and past waiting ones whose game left the library
       (the queue screen does not show them), to the next one the screen shows;
       never past the one building. */
    while (other >= 0 && other < queue->count) {
        const PlayerRebuildEntry *entry = &queue->entries[other];
        if (entry->state == PLAYER_REBUILD_ACTIVE) break;
        if (entry->state == PLAYER_REBUILD_PENDING &&
            player_app_find_game_by_disc_id(app, entry->disc_id) >= 0) {
            break;
        }
        other += step;
    }
    if (other < 0 || other >= queue->count ||
        queue->entries[other].state != PLAYER_REBUILD_PENDING) return false;
    PlayerRebuildEntry moved = queue->entries[index];
    queue->entries[index] = queue->entries[other];
    queue->entries[other] = moved;
    int total = 0;
    int place = player_app_build_queue_place(app, disc_id, &total);
    player_dev_log_add(app, "rebuild", "%s moved to %d of %d in the build queue", disc_id,
                       place, total);
    (void)player_app_rebuild_queue_save(app);
    return true;
}

bool player_app_build_queue_pause(PlayerApp *app) {
    if (!app || !app->rebuild_queue.active || app->rebuild_queue.held) return false;
    app->rebuild_queue.held = true;
    player_dev_log_add(app, "rebuild", player_rebuild_active_index(&app->rebuild_queue) >= 0
                       ? "build queue paused; the current build finishes, then it waits"
                       : "build queue paused");
    if (!player_app_rebuild_queue_save(app)) {
        player_dev_log_add(app, "rebuild", "the paused queue could not be saved; "
                           "it will not stay paused after a restart");
    }
    return true;
}

bool player_app_build_queue_held(const PlayerApp *app) {
    return app && app->rebuild_queue.active && app->rebuild_queue.held;
}

bool player_app_build_queue_resume(PlayerApp *app) {
    PlayerRebuildQueue *queue = app ? &app->rebuild_queue : NULL;
    if (!queue || !queue->active || (!queue->paused && !queue->held)) return false;
    queue->paused = false;
    queue->held = false;
    player_dev_log_add(app, "rebuild", "build queue resumed");
    if (!player_app_rebuild_queue_save(app)) {
        player_dev_log_add(app, "rebuild", "the rebuild queue could not be saved; "
                           "it will not resume after a restart");
    }
    return true;
}

bool player_app_rebuild_all(PlayerApp *app) {
    if (!app) return false;
    player_rebuild_queue_begin_run(app);
    int added = 0;
    for (int i = 0; i < app->outdated.count; i++) {
        if (player_rebuild_queue_add(app, app->outdated.titles[i].disc_id,
                                     PLAYER_QUEUE_REBUILD)) {
            added++;
        }
    }
    player_dev_log_add(app, "rebuild", "Rebuild all: %d titles queued", added);
    return player_rebuild_queue_start(app, added);
}

bool player_app_rebuild_queue_owns_build(const PlayerApp *app) {
    return app && app->rebuild_queue.active && app->rebuild_queue.build_generation != 0 &&
           app->rebuild_queue.build_generation == app->build_session.session_generation &&
           player_rebuild_active_index(&app->rebuild_queue) >= 0;
}

/* The queue is done once nothing is pending or building. Its entries stay in
   memory for the cards (a failed rebuild says so); its file goes. */
static void player_rebuild_queue_settle(PlayerApp *app) {
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    bool remaining = false;
    for (int i = 0; i < queue->count; i++) {
        if (queue->entries[i].state == PLAYER_REBUILD_PENDING ||
            queue->entries[i].state == PLAYER_REBUILD_ACTIVE) remaining = true;
    }
    if (!remaining && queue->active) {
        queue->active = false;
        queue->paused = false;
        queue->held = false;
        app->outdated.scan_requested = true;
        player_dev_log_add(app, "rebuild", "rebuild queue finished");
    }
    (void)player_app_rebuild_queue_save(app);
}

void player_app_rebuild_queue_build_checked(PlayerApp *app, bool ok) {
    if (!app) return;
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    int active = player_rebuild_active_index(queue);
    if (active < 0) return;
    PlayerRebuildEntry *entry = &queue->entries[active];
    entry->state = ok ? PLAYER_REBUILD_DONE : PLAYER_REBUILD_FAILED;
    queue->build_generation = 0;
    if (entry->kind == PLAYER_QUEUE_BUILD) {
        player_dev_log_add(app, "rebuild", ok ? "%s built" :
                           "%s: the build did not finish; the queue goes on", entry->disc_id);
    } else {
        if (ok) player_outdated_remove(app, entry->disc_id);
        player_dev_log_add(app, "rebuild", ok ? "%s rebuilt" :
                           "%s: the rebuild did not finish; its old package stays",
                           entry->disc_id);
    }
    player_rebuild_queue_settle(app);
}

/* Retry download on the card of the tools download the queue's own start opened, which
   paused the queue when it failed: its game is the queue's build again, so after the
   install it builds behind the library and the queue goes on by itself, as after a first
   install (#4470). A cancelled retry pauses the queue again in its next step. */
static void player_rebuild_queue_retry_tools(PlayerApp *app) {
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    int index = player_rebuild_find(queue, app->prerequisites.disc_id);
    if (!queue->active || index < 0 || player_rebuild_active_index(queue) >= 0 ||
        queue->entries[index].state != PLAYER_REBUILD_PENDING ||
        app->build_session.is_building) return;
    queue->entries[index].state = PLAYER_REBUILD_ACTIVE;
    queue->build_generation = 0;
    queue->paused = false;
    player_dev_log_add(app, "rebuild", "%s: the build tools download is retried; the queue "
                       "goes on", queue->entries[index].disc_id);
    (void)player_app_rebuild_queue_save(app);
}

static bool player_prerequisite_flow_active(const PlayerApp *app) {
    PlayerPrerequisitePhase phase = app->prerequisites.phase;
    return phase == PLAYER_PREREQ_CONSENT || phase == PLAYER_PREREQ_BOOTSTRAP ||
           phase == PLAYER_PREREQ_DOWNLOAD || app->prerequisites.resume_build_pending;
}

void player_app_rebuild_queue_step(PlayerApp *app) {
    if (!app || !app->rebuild_queue.active) return;
    PlayerRebuildQueue *queue = &app->rebuild_queue;
    int active = player_rebuild_active_index(queue);
    if (active >= 0) {
        PlayerRebuildEntry *entry = &queue->entries[active];
        if (app->build_session.is_building) {
            /* The build the queue asked for, possibly started again after the
               tool download: adopt its session. The download itself runs in
               the session the queue's start made, with the title's disc ID,
               and is not the build (#4309). */
            if (queue->build_generation == 0 &&
                !player_app_build_session_is_prerequisite_fetch(app) &&
                strcmp(app->build_session.disc_id, entry->disc_id) == 0) {
                queue->build_generation = app->build_session.session_generation;
            }
            return;
        }
        if (queue->build_generation != 0 &&
            queue->build_generation == app->build_session.session_generation) {
            /* Ended: a failure or cancel reaches the queue through
               player_app_apply_build_outcome, a finished build through the
               check after it (player_app_rebuild_queue_build_checked). */
            return;
        }
        if (queue->build_generation == 0 && player_prerequisite_flow_active(app)) return;
        /* Its build never ran: the tool download was cancelled, or a card
           says why it could not start. Wait for Rebuild all again. */
        entry->state = PLAYER_REBUILD_PENDING;
        queue->paused = true;
        queue->build_generation = 0;
        /* Its build tools download failed: that card's Retry download goes on with it. */
        app->prerequisites.queue_retry = app->prerequisites.phase == PLAYER_PREREQ_FAILED &&
                                         strcmp(app->prerequisites.disc_id, entry->disc_id) == 0;
        player_dev_log_add(app, "rebuild", "%s: its build did not start; the queue waits",
                           entry->disc_id);
        (void)player_app_rebuild_queue_save(app);
        return;
    }
    if (queue->deferred_start_error.error_code[0]) {
        if (queue->paused) {
            /* Setup can finish in either library view. Leave any intervening
               card alone, then show the original failure once, before Resume. */
            if (app->active_view != VIEW_LIBRARY && app->active_view != PLAYER_VIEW_READY_LIBRARY) {
                return;
            }
            app->last_error = queue->deferred_start_error;
            app->active_view = VIEW_ERROR;
        }
        queue->deferred_start_error.error_code[0] = '\0';
    }
    /* Paused: the person's Pause, or a build that could not start. A build
       that ran when Pause came was followed above; no next one starts. */
    if (queue->paused || queue->held || app->build_session.is_building ||
        app->launch_pending || player_prerequisite_flow_active(app)) return;
    /* First, every waiting game the queue has nothing to build for leaves the
       run, wherever it stands: gone from the library, or built some other way
       since (Rebuild all can take a game whose own rebuild still runs or is
       still being checked: it is outdated until that ends). Neither the
       header's numbers nor the cards' count such a game (#4311). */
    for (int i = queue->count - 1; i >= 0; i--) {
        const PlayerRebuildEntry *entry = &queue->entries[i];
        if (entry->state != PLAYER_REBUILD_PENDING) continue;
        int index = player_app_find_game_by_disc_id(app, entry->disc_id);
        bool rebuilt_since = entry->kind == PLAYER_QUEUE_REBUILD &&
            app->outdated.scanned && app->outdated.identity_known &&
            index >= 0 && !player_app_game_is_outdated(app, &app->games[index]) &&
            !player_app_selected_package_outdated(app, &app->games[index]);
        bool built_since = index >= 0 && entry->kind == PLAYER_QUEUE_BUILD &&
            player_app_cached_game_has_runtime(app, &app->games[index]);
        if (index < 0 || rebuilt_since || built_since) {
            player_dev_log_add(app, "rebuild", "%s: needs no build; left the queue",
                               entry->disc_id);
            player_rebuild_queue_drop(queue, i);
        }
    }
    for (int i = 0; i < queue->count; i++) {
        PlayerRebuildEntry *entry = &queue->entries[i];
        if (entry->state != PLAYER_REBUILD_PENDING) continue;
        int index = player_app_find_game_by_disc_id(app, entry->disc_id);
        if (index < 0) continue;                  /* dropped above */
        const GameRecord *game = &app->games[index];
        if ((app->is_game_running &&
             strcmp(app->launch_session.disc_id, game->disc_id) == 0)) {
            /* Its package is in use; it waits until the game ends. */
            return;
        }
        if (!game->iso_path[0] || !nk_platform_file_exists(game->iso_path)) {
            entry->state = PLAYER_REBUILD_NO_DISC;
            player_dev_log_add(app, "rebuild", "%s: its disc image is missing; skipped",
                               entry->disc_id);
            continue;
        }
        if (!player_app_build_package_preflight(app, index, true)) {
            /* This title's own inputs refuse the build (its card shows why);
               the rest of the queue goes on. */
            entry->state = PLAYER_REBUILD_FAILED;
            player_dev_log_add(app, "rebuild", "%s: its build inputs were refused; skipped",
                               entry->disc_id);
            continue;
        }
        entry->state = PLAYER_REBUILD_ACTIVE;
        queue->build_generation = 0;
        (void)player_app_rebuild_queue_save(app);
        player_dev_log_add(app, "rebuild", "%s: %s started", entry->disc_id,
                           entry->kind == PLAYER_QUEUE_BUILD ? "build" : "rebuild");
        bool in_setup = app->active_view == VIEW_SETUP_WIZARD;
        uint64_t previous_generation = app->build_session.session_generation;
        if (!player_app_start_package_build_view(app, index, false, NULL)) {
            if (in_setup && app->active_view == VIEW_ERROR) {
                queue->deferred_start_error = app->last_error;
                app->active_view = VIEW_SETUP_WIZARD;
                /* A failed spawn also marks the new session failed. Its card
                   is already saved; don't report it again next frame. A
                   refusal before session creation leaves the old outcome alone. */
                const PackageBuildSession *session = &app->build_session;
                if (session->is_failed && session->session_generation != previous_generation) {
                    app->build_outcome_handled_generation = session->session_generation;
                }
            }
            entry->state = PLAYER_REBUILD_PENDING;
            queue->paused = true;
            (void)player_app_rebuild_queue_save(app);
            return;
        }
        if (app->build_session.is_building) {
            queue->build_generation = app->build_session.session_generation;
        }
        return;
    }
    player_rebuild_queue_settle(app);
}

bool player_app_rebuild_card(const PlayerApp *app, const GameRecord *game,
                             PlayerRebuildCard *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->fraction = -1.0f;
    if (!app || !game) return false;
    const PlayerRebuildEntry *entry = player_app_rebuild_entry(app, game);
    if (entry) {
        out->kind = entry->kind;
        out->queue_place = player_rebuild_run_place(app, game->disc_id, &out->queue_total);
    }
    if (entry && entry->kind == PLAYER_QUEUE_BUILD) {
        /* A first build from the queue: it waits, builds, or says it did not. */
        if (entry->state == PLAYER_REBUILD_ACTIVE && app->rebuild_queue.active) {
            out->rebuilding = true;
            out->word = "Building";
            out->detail = "Building from the build queue. You can play it when the build "
                          "ends.";
            if (app->build_session.is_building &&
                strcmp(app->build_session.disc_id, game->disc_id) == 0) {
                out->fraction = package_builder_compile_fraction(&app->build_session);
            }
            return true;
        }
        if (entry->state == PLAYER_REBUILD_PENDING && app->rebuild_queue.active) {
            out->word = "Queued";
            out->detail = "Waiting in the build queue. It builds when its turn comes.";
            return true;
        }
        if (entry->state == PLAYER_REBUILD_NO_DISC) {
            out->word = "Disc missing";
            out->detail = "The build queue skipped it: its disc image is missing. Add the "
                          "disc again to build it.";
            return true;
        }
        if (entry->state == PLAYER_REBUILD_FAILED) {
            out->word = "Build failed";
            out->detail = "The queued build did not finish, and the queue went on. Build it "
                          "again to see what stopped it.";
            return true;
        }
        return false;
    }
    if (entry && entry->state == PLAYER_REBUILD_ACTIVE && app->rebuild_queue.active) {
        out->rebuilding = true;
        out->word = "Rebuilding";
        out->detail = "Rebuilding for this version of Nakagawa. You can play it when the "
                      "rebuild ends.";
        if (app->build_session.is_building &&
            strcmp(app->build_session.disc_id, game->disc_id) == 0) {
            out->fraction = package_builder_compile_fraction(&app->build_session);
        }
        return true;
    }
    const PlayerOutdatedTitle *outdated = player_outdated_find_package(app, game);
    if (!outdated) return false;
    if (outdated->disc_missing || (entry && entry->state == PLAYER_REBUILD_NO_DISC)) {
        out->word = "Disc missing";
        out->detail = "Built by an older Nakagawa, and its disc image is missing. Add the "
                      "disc again to rebuild it.";
    } else if (entry && entry->state == PLAYER_REBUILD_FAILED) {
        out->word = "Older build";
        out->detail = "The rebuild did not finish. The old build still works.";
        out->can_rebuild = true;
    } else if (entry && entry->state == PLAYER_REBUILD_PENDING && app->rebuild_queue.active) {
        out->word = "Queued";
        out->detail = "Built by an older Nakagawa. It rebuilds when its turn comes.";
    } else {
        out->word = "Older build";
        out->detail = PLAYER_OUTDATED_CARD_TEXT;
        out->can_rebuild = true;
    }
    return true;
}

bool player_app_nickname_prompt_visible(const PlayerApp *app) {
    return app && !app->settings.nickname_asked && !app->settings_newer_schema &&
           !app->nickname_prompt_held;
}

bool player_app_nickname_prompt_answer(PlayerApp *app, const char *nickname) {
    if (!app) return false;
    if (nickname && !nk_nickname_valid(nickname)) {
        player_dev_log_add(app, "settings", "the nickname was refused: it is not 1 to %u bytes "
                           "of UTF-8 without control characters, or is only spaces",
                           NK_NICKNAME_MAX_BYTES);
        return false;
    }
    if (nickname) snprintf(app->settings.nickname, sizeof(app->settings.nickname), "%s", nickname);
    app->settings.nickname_asked = true;
    player_dev_log_add(app, "settings", "nickname prompt answered: %s", nickname ? "Save" : "Skip");
    maybe_persist_settings(app);
    return true;
}

bool player_app_set_nickname(PlayerApp *app, const char *nickname) {
    if (!app) return false;
    if (!nk_nickname_valid(nickname)) {
        player_dev_log_add(app, "settings", "the nickname was refused: it is not 1 to %u bytes "
                           "of UTF-8 without control characters, or is only spaces",
                           NK_NICKNAME_MAX_BYTES);
        return false;
    }
    snprintf(app->settings.nickname, sizeof(app->settings.nickname), "%s", nickname);
    player_dev_log_add(app, "settings", "nickname changed");
    maybe_persist_settings(app);
    return true;
}

/* ---- --launch-title and Add to Steam (#2152) ---- */

/* A disc ID a command line can carry as it is: letters, digits, '-' and '_'. */
static bool launch_title_disc_ok(const char *disc_id, size_t length) {
    return player_disc_id_text_ok(disc_id, length);
}

static bool launch_title_sha1_ok(const char *text) {
    if (strlen(text) != 40u) return false;
    for (size_t i = 0u; i < 40u; ++i) {
        if (!isxdigit((unsigned char)text[i])) return false;
    }
    return true;
}

/* Hex digits compared without case (the library stores lowercase). */
static bool launch_title_same_sha1(const char *stored, const char *wanted) {
    if (strlen(stored) != 40u) return false;
    for (size_t i = 0u; i < 40u; ++i) {
        if (tolower((unsigned char)stored[i]) != tolower((unsigned char)wanted[i])) return false;
    }
    return true;
}

/* A record of the user's own library: not a bundled demo or a sample. */
static bool launch_title_users_game(const GameRecord *game) {
    return !game->is_sample && !game->is_showcase_package;
}

bool player_app_launch_title_value(const PlayerApp *app, int game_index, char *out,
                                   size_t out_size) {
    const GameRecord *game;
    int shared = 0;
    int n;
    if (out != NULL && out_size > 0u) out[0] = '\0';
    if (app == NULL || out == NULL || out_size == 0u || game_index < 0 ||
        game_index >= app->game_count) {
        return false;
    }
    game = &app->games[game_index];
    if (!launch_title_users_game(game) ||
        !launch_title_disc_ok(game->disc_id, strlen(game->disc_id))) {
        return false;
    }
    for (int i = 0; i < app->game_count; ++i) {
        if (launch_title_users_game(&app->games[i]) &&
            strcmp(app->games[i].disc_id, game->disc_id) == 0) {
            shared++;
        }
    }
    if (shared > 1) {
        /* Another image has this disc ID: name this one by its content too. */
        if (!launch_title_sha1_ok(game->content_sha1)) return false;
        n = snprintf(out, out_size, "%s:%s", game->disc_id, game->content_sha1);
    } else {
        n = snprintf(out, out_size, "%s", game->disc_id);
    }
    if (n <= 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

PlayerLaunchTitleResult player_app_find_launch_title(const PlayerApp *app, const char *value,
                                                     int *game_index, char *message,
                                                     size_t message_size) {
    char disc_id[NK_MAX_DISC_ID_LEN];
    const char *colon;
    const char *sha1 = NULL;
    size_t disc_length;
    int found = -1;
    int matches = 0;
    if (game_index != NULL) *game_index = -1;
    if (message != NULL && message_size > 0u) message[0] = '\0';
    if (app == NULL || value == NULL) return PLAYER_LAUNCH_TITLE_MALFORMED;
    colon = strchr(value, ':');
    disc_length = colon != NULL ? (size_t)(colon - value) : strlen(value);
    if (colon != NULL) sha1 = colon + 1;
    if (!launch_title_disc_ok(value, disc_length) || (sha1 != NULL && !launch_title_sha1_ok(sha1))) {
        if (message != NULL && message_size > 0u) {
            (void)snprintf(message, message_size,
                           "--launch-title needs a game's disc ID, such as ULUS10041, optionally "
                           "followed by a colon and the SHA-1 of its disc image.");
        }
        return PLAYER_LAUNCH_TITLE_MALFORMED;
    }
    memcpy(disc_id, value, disc_length);
    disc_id[disc_length] = '\0';
    for (int i = 0; i < app->game_count; ++i) {
        const GameRecord *game = &app->games[i];
        if (!launch_title_users_game(game) || strcmp(game->disc_id, disc_id) != 0) continue;
        if (sha1 != NULL && !launch_title_same_sha1(game->content_sha1, sha1)) continue;
        if (found < 0) found = i;
        matches++;
    }
    if (matches == 0) {
        if (message != NULL && message_size > 0u) {
            (void)snprintf(message, message_size,
                           "No game with disc ID %s%s is in this Nakagawa library. It may have "
                           "been removed, or the shortcut belongs to another data folder. Add "
                           "the game in Nakagawa, then choose Add to Steam on its page again.",
                           disc_id, sha1 != NULL ? " and this disc image" : "");
        }
        return PLAYER_LAUNCH_TITLE_MISSING;
    }
    if (matches > 1) {
        if (message != NULL && message_size > 0u) {
            (void)snprintf(message, message_size,
                           "Several disc images in this library have disc ID %s. Open Nakagawa "
                           "and choose Add to Steam on the game's page, so the shortcut names "
                           "its image.",
                           disc_id);
        }
        return PLAYER_LAUNCH_TITLE_AMBIGUOUS;
    }
    if (game_index != NULL) *game_index = found;
    return PLAYER_LAUNCH_TITLE_FOUND;
}

/* Copies text for a Steam field: control characters become spaces. */
static void steam_field_copy(char *out, size_t out_size, const char *in) {
    size_t n = 0u;
    for (; in != NULL && in[n] != '\0' && n + 1u < out_size; ++n) {
        unsigned char c = (unsigned char)in[n];
        out[n] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    out[n] = '\0';
}

PlayerSteamOutcome player_app_plan_steam_shortcut(const PlayerApp *app, int game_index,
                                                  const char *steam_root, const char *exe,
                                                  PlayerSteamPlan *plan) {
    char value[PLAYER_LAUNCH_TITLE_VALUE_MAX];
    const GameRecord *game;
    size_t length;
    NkSteamStatus status;
    if (plan == NULL) return PLAYER_STEAM_NOT_A_GAME;
    memset(plan, 0, sizeof(*plan));
    plan->outcome = PLAYER_STEAM_NOT_A_GAME;
    if (app == NULL || game_index < 0 || game_index >= app->game_count) return plan->outcome;
    game = &app->games[game_index];
    snprintf(plan->iso_path, sizeof(plan->iso_path), "%s", game->iso_path);
    snprintf(plan->prepared_root, sizeof(plan->prepared_root), "%s", game->prepared_root);
    (void)snprintf(plan->disc_id, sizeof(plan->disc_id), "%s", game->disc_id);
    steam_field_copy(plan->app_name, sizeof(plan->app_name),
                     game->title_name[0] != '\0' ? game->title_name : game->disc_id);
    if (!player_app_launch_title_value(app, game_index, value, sizeof(value)) ||
        plan->app_name[0] == '\0') {
        return plan->outcome;
    }

    /* This program, started in its own folder. */
    plan->outcome = PLAYER_STEAM_NO_PROGRAM;
    if (exe != NULL) {
        if (snprintf(plan->exe, sizeof(plan->exe), "%s", exe) >= (int)sizeof(plan->exe)) {
            return plan->outcome;
        }
    } else {
        if (!nk_platform_get_executable_path(plan->exe, sizeof(plan->exe))) return plan->outcome;
        plan->portable = nk_portable_in_use();
    }
    length = strlen(plan->exe);
    if (length == 0u || strchr(plan->exe, '"') != NULL) return plan->outcome;
    while (length > 0u && !nk_platform_is_path_separator(plan->exe[length - 1u])) length--;
    if (length <= 1u || length > sizeof(plan->start_dir)) return plan->outcome;
    memcpy(plan->start_dir, plan->exe, length - 1u);
    plan->start_dir[length - 1u] = '\0';

    /* The game, and the data folder when this process was given one. Quoted, with no
       separator before the closing quote: Windows reads a backslash before a quote as an
       escaped quote. */
    if (app->user_data_root[0] != '\0') {
        char root[MAX_PATH_LEN];
        size_t root_length;
        (void)snprintf(root, sizeof(root), "%s", app->user_data_root);
        root_length = strlen(root);
        while (root_length > 1u && nk_platform_is_path_separator(root[root_length - 1u])) {
            root[--root_length] = '\0';
        }
        /* A drive root keeps its separator: a bare "C:" means the current folder on drive C.
           A backslash before the closing quote is doubled, so Windows reads one backslash and
           then the quote. */
        if (root_length == 2u && root[1] == ':' && isalpha((unsigned char)root[0]) &&
            nk_platform_is_path_separator(app->user_data_root[2])) {
            if (app->user_data_root[2] == '\\') {
                (void)snprintf(root + 2, sizeof(root) - 2u, "\\\\");
            } else {
                (void)snprintf(root + 2, sizeof(root) - 2u, "/");
            }
        }
        if (strchr(root, '"') != NULL ||
            snprintf(plan->launch_options, sizeof(plan->launch_options),
                     PLAYER_LAUNCH_TITLE_ARG "%s \"--user-data-root=%s\"", value, root) >=
                (int)sizeof(plan->launch_options)) {
            plan->launch_options[0] = '\0';
            return plan->outcome;
        }
    } else {
        (void)snprintf(plan->launch_options, sizeof(plan->launch_options),
                       PLAYER_LAUNCH_TITLE_ARG "%s", value);
    }

    /* Steam's folder and its accounts, from this system only. */
    if (steam_root != NULL) {
        (void)snprintf(plan->root, sizeof(plan->root), "%s", steam_root);
        status = plan->root[0] != '\0' && nk_platform_dir_exists(plan->root)
                     ? NK_STEAM_OK : NK_STEAM_ERR_NOT_FOUND;
    } else {
        status = nk_steam_find_root(plan->root, sizeof(plan->root));
    }
    if (status == NK_STEAM_ERR_UNSUPPORTED) {
        plan->outcome = PLAYER_STEAM_UNSUPPORTED;
        return plan->outcome;
    }
    if (status != NK_STEAM_OK) {
        plan->outcome = PLAYER_STEAM_NOT_FOUND;
        return plan->outcome;
    }
    if (nk_steam_list_accounts(plan->root, plan->accounts, NK_STEAM_ACCOUNT_CAP,
                               &plan->account_count) != NK_STEAM_OK ||
        plan->account_count == 0u) {
        plan->account_count = 0u;
        plan->outcome = PLAYER_STEAM_NO_ACCOUNT;
        return plan->outcome;
    }
    for (size_t i = 0u; i < plan->account_count; ++i) {
        (void)nk_steam_account_name(plan->root, plan->accounts[i].id, plan->account_names[i],
                                    sizeof(plan->account_names[i]));
    }
    plan->ready = true;
    plan->outcome = PLAYER_STEAM_READY;
    return plan->outcome;
}

static bool player_steam_join_rel(char *out, size_t cap, const char *root, const char *rel) {
    size_t rlen, llen;
    char sep = nk_platform_path_separator();
    bool need_sep;
    if (out == NULL || cap == 0u || root == NULL || root[0] == '\0' || rel == NULL) return false;
    rlen = strlen(root);
    while (rlen > 1u && (root[rlen - 1u] == '/' || root[rlen - 1u] == '\\')) {
        rlen--;
    }
    llen = strlen(rel);
    need_sep = (root[rlen - 1u] != '/' && root[rlen - 1u] != '\\');
    if (rlen + (need_sep ? 1u : 0u) + llen >= cap) return false;
    memcpy(out, root, rlen);
    if (need_sep) out[rlen++] = sep;
    for (size_t i = 0u; i < llen; ++i) {
        out[rlen + i] = (rel[i] == '/') ? sep : rel[i];
    }
    out[rlen + llen] = '\0';
    return true;
}

/* Adds one plain-English reason to the note of the game's pictures that were left out. */
static void player_steam_note_skip(char *note, size_t cap, const char *label, const char *why) {
    size_t used = strlen(note);
    if (used >= cap) return;
    const char *parts[] = {used > 0u ? "; " : "", label, label[0] != '\0' ? " " : "", why};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]) && used + 1u < cap; ++i) {
        nk_shared_text_copy(note + used, cap - used, parts[i], NK_SHARED_TEXT_COPY_TRUNCATE);
        used += strlen(note + used);
    }
}

/* Reads up to NK_STEAM_GRID_MAX_BYTES from the first local PNG under `root` that exists. The
 * picture is optional: a folder in the way, a failed read, an empty file or one over the cap
 * leaves it out and adds the reason to `note`; it never stops the shortcut. */
static void player_steam_try_read_png_dir(const char *root, const char *const *rels,
                                          size_t rel_count, const char *label,
                                          uint8_t **out_data, size_t *out_size, char *note,
                                          size_t note_cap) {
    char path[NK_MAX_PATH];
    if (*out_data != NULL || root == NULL || root[0] == '\0') return;
    for (size_t i = 0u; i < rel_count; ++i) {
        FILE *f;
        uint8_t *buf;
        size_t len;
        bool read_error;
        if (!player_steam_join_rel(path, sizeof(path), root, rels[i])) continue;
        if (nk_platform_path_missing(path)) continue;
        if (nk_platform_dir_exists(path)) {
            player_steam_note_skip(note, note_cap, label, "is a folder, not a picture");
            return;
        }
        f = nk_fopen_utf8(path, "rb");
        if (f == NULL) {
            player_steam_note_skip(note, note_cap, label, "could not be read");
            return;
        }
        buf = (uint8_t *)malloc(NK_STEAM_GRID_MAX_BYTES + 1u);
        if (buf == NULL) {
            fclose(f);
            player_steam_note_skip(note, note_cap, label, "could not be read (out of memory)");
            return;
        }
        len = fread(buf, 1u, NK_STEAM_GRID_MAX_BYTES + 1u, f);
        read_error = ferror(f) != 0;
        fclose(f);
        if (read_error || len == 0u || len > NK_STEAM_GRID_MAX_BYTES) {
            free(buf);
            player_steam_note_skip(note, note_cap, label,
                                   read_error ? "could not be read"
                                   : len == 0u ? "is empty"
                                               : "is over 1 MiB");
            return;
        }
        *out_data = buf;
        *out_size = len;
        return;
    }
}

static void player_steam_collect_art(const PlayerSteamPlan *plan, NkIsoImageData *iso_icon,
                                     NkIsoImageData *iso_pic, uint8_t **local_icon,
                                     size_t *local_icon_size, uint8_t **local_pic,
                                     size_t *local_pic_size, char *note, size_t note_cap) {
    static const char *const k_icon_rels[] = {"PSP_GAME/ICON0.PNG", "ICON0.PNG",
                                              "disc/PSP_GAME/ICON0.PNG"};
    static const char *const k_pic_rels[] = {"PSP_GAME/PIC1.PNG", "PIC1.PNG",
                                             "disc/PSP_GAME/PIC1.PNG"};
    unsigned wanted = NK_ISO_ART_ICON | NK_ISO_ART_PICTURE;
    if (plan->iso_path[0] != '\0') {
        nk_iso_read_game_art(plan->iso_path, wanted, iso_icon, iso_pic);
        if (nk_platform_dir_exists(plan->iso_path)) {
            if (iso_icon->data == NULL) {
                player_steam_try_read_png_dir(plan->iso_path, k_icon_rels, 2u, "ICON0.PNG",
                                              local_icon, local_icon_size, note, note_cap);
            }
            if (iso_pic->data == NULL) {
                player_steam_try_read_png_dir(plan->iso_path, k_pic_rels, 2u, "PIC1.PNG",
                                              local_pic, local_pic_size, note, note_cap);
            }
        }
    }
    if (plan->prepared_root[0] != '\0') {
        if (iso_icon->data == NULL) {
            player_steam_try_read_png_dir(plan->prepared_root, k_icon_rels, 3u, "ICON0.PNG",
                                          local_icon, local_icon_size, note, note_cap);
        }
        if (iso_pic->data == NULL) {
            player_steam_try_read_png_dir(plan->prepared_root, k_pic_rels, 3u, "PIC1.PNG",
                                          local_pic, local_pic_size, note, note_cap);
        }
    }
}

PlayerSteamOutcome player_steam_add(PlayerSteamPlan *plan, size_t account,
                                    NkSteamRunningFn running, const char *stamp) {
    NkSteamShortcut shortcut;
    NkSteamChange change = NK_STEAM_CHANGE_NONE;
    NkSteamStatus status;
    if (plan == NULL) return PLAYER_STEAM_NOT_A_GAME;
    if (!plan->ready) return plan->outcome;
    if (account >= plan->account_count) {
        plan->outcome = PLAYER_STEAM_NO_ACCOUNT;
        return plan->outcome;
    }
    NkIsoImageData iso_icon, iso_pic;
    uint8_t *local_icon = NULL, *local_pic = NULL;
    size_t local_icon_size = 0u, local_pic_size = 0u;
    char read_note[sizeof(plan->grid.skipped)];
    memset(&iso_icon, 0, sizeof(iso_icon));
    memset(&iso_pic, 0, sizeof(iso_pic));
    memset(&plan->grid, 0, sizeof(plan->grid));
    read_note[0] = '\0';
    shortcut.app_name = plan->app_name;
    shortcut.exe = plan->exe;
    shortcut.start_dir = plan->start_dir;
    shortcut.launch_options = plan->launch_options;
    if (!(running != NULL ? running() : nk_steam_client_running())) {
        player_steam_collect_art(plan, &iso_icon, &iso_pic, &local_icon, &local_icon_size,
                                 &local_pic, &local_pic_size, read_note, sizeof(read_note));
    }
    NkSteamGridArt art;
    art.icon0_png = iso_icon.data != NULL ? iso_icon.data : local_icon;
    art.icon0_size = iso_icon.data != NULL ? iso_icon.size : local_icon_size;
    art.pic1_png = iso_pic.data != NULL ? iso_pic.data : local_pic;
    art.pic1_size = iso_pic.data != NULL ? iso_pic.size : local_pic_size;
    status = nk_steam_add_for_account_with_art(
        plan->root, plan->accounts[account].id, &shortcut, running, stamp,
        plan->backup_path, sizeof(plan->backup_path), &change,
        (art.icon0_size > 0u || art.pic1_size > 0u) ? &art : NULL,
        plan->overwrite_artwork ? NK_STEAM_GRID_OVERWRITE : NK_STEAM_GRID_KEEP_EXISTING,
        &plan->grid);
    free(iso_icon.data);
    free(iso_pic.data);
    free(local_icon);
    free(local_pic);
    if (read_note[0] != '\0') {
        /* The pictures that could not even be read come first, then any the check refused. */
        char merged[sizeof(plan->grid.skipped)];
        size_t used = strlen(read_note);
        memcpy(merged, read_note, used + 1u);
        if (plan->grid.skipped[0] != '\0') {
            player_steam_note_skip(merged, sizeof(merged), "", plan->grid.skipped);
            used = strlen(merged);
        }
        memcpy(plan->grid.skipped, merged, used + 1u);
    }
    switch (status) {
        case NK_STEAM_OK:
            plan->outcome = change == NK_STEAM_CHANGE_UPDATED ? PLAYER_STEAM_UPDATED
                                                              : PLAYER_STEAM_ADDED;
            break;
        case NK_STEAM_ERR_EXISTS: plan->outcome = PLAYER_STEAM_ALREADY; break;
        case NK_STEAM_ERR_STEAM_RUNNING: plan->outcome = PLAYER_STEAM_RUNNING; break;
        case NK_STEAM_ERR_CORRUPT:
        case NK_STEAM_ERR_TOO_LARGE: plan->outcome = PLAYER_STEAM_UNREADABLE; break;
        case NK_STEAM_ERR_BACKUP: plan->outcome = PLAYER_STEAM_BACKUP_FAILED; break;
        case NK_STEAM_ERR_WRITE: plan->outcome = PLAYER_STEAM_WRITE_FAILED; break;
        case NK_STEAM_ERR_NOT_FOUND: plan->outcome = PLAYER_STEAM_NO_ACCOUNT; break;
        case NK_STEAM_ERR_UNSUPPORTED: plan->outcome = PLAYER_STEAM_UNSUPPORTED; break;
        case NK_STEAM_ERR_ARGUMENT:
        default: plan->outcome = PLAYER_STEAM_NO_PROGRAM; break;
    }
    return plan->outcome;
}

bool player_steam_outcome_ok(PlayerSteamOutcome outcome) {
    return outcome == PLAYER_STEAM_ADDED || outcome == PLAYER_STEAM_UPDATED ||
           outcome == PLAYER_STEAM_ALREADY;
}

size_t player_steam_outcome_text(const PlayerSteamPlan *plan, char *out, size_t out_size) {
    char backup[MAX_PATH_LEN];
    char failed[MAX_PATH_LEN];
    char kept[MAX_PATH_LEN + 96];
    char art_note[512];
    char skip_note[384];
    const char *name;
    int n = 0;
    if (out == NULL || out_size == 0u) return 0u;
    out[0] = '\0';
    if (plan == NULL) return 0u;
    name = plan->app_name[0] != '\0' ? plan->app_name : "This game";
    backup[0] = '\0';
    failed[0] = '\0';
    kept[0] = '\0';
    art_note[0] = '\0';
    skip_note[0] = '\0';
    if (plan->grid.skipped[0] != '\0') {
        (void)snprintf(skip_note, sizeof(skip_note),
                       " Left out a picture of the game (%s); the shortcut works without it.",
                       plan->grid.skipped);
    }
    if (plan->backup_path[0] != '\0') {
        (void)player_display_text(plan->backup_path, backup, sizeof(backup));
        (void)snprintf(kept, sizeof(kept), " Steam's list from before is saved as %s.", backup);
    }
    if (plan->grid.failed_path[0] != '\0') {
        (void)player_display_text(plan->grid.failed_path, failed, sizeof(failed));
    }
    if (plan->grid.written_mask != 0u && plan->grid.detail[0] != '\0') {
        (void)snprintf(art_note, sizeof(art_note), " Wrote Steam artwork for this shortcut. %s.",
                       plan->grid.detail);
    } else if (plan->grid.written_mask != 0u) {
        (void)snprintf(art_note, sizeof(art_note), " Wrote Steam artwork for this shortcut.");
    } else if (plan->grid.detail[0] != '\0') {
        (void)snprintf(art_note, sizeof(art_note), " %s.", plan->grid.detail);
    }
    if (plan->grid.restore_failed && !player_steam_outcome_ok(plan->outcome)) {
        /* The artwork failed after Steam's list changed, and the list could not be put back:
         * say so, and name the copy from before, which was kept. */
        n = snprintf(out, out_size,
                     "Steam artwork could not be written (%s%s%s), and Nakagawa could not put "
                     "Steam's list of non-Steam games back as it was, so %s is in Steam without "
                     "this artwork.%s",
                     plan->grid.detail[0] != '\0' ? plan->grid.detail : "write failed",
                     failed[0] != '\0' ? ": " : "", failed, name,
                     kept[0] != '\0' ? kept
                                     : " Steam had no list of non-Steam games before, so there "
                                       "was nothing to back up.");
        return n > 0 ? strlen(out) : 0u;
    }
    switch (plan->outcome) {
        case PLAYER_STEAM_READY:
            n = snprintf(out, out_size, "%s", "");
            break;
        case PLAYER_STEAM_ADDED:
            n = snprintf(out, out_size,
                         "Added %s to Steam. Start Steam to find it in your library; no restart "
                         "is needed.%s%s%s",
                         name, kept[0] != '\0'
                                   ? kept
                                   : " Steam had no list of non-Steam games yet, so there was "
                                     "nothing to back up.",
                         art_note, skip_note);
            break;
        case PLAYER_STEAM_UPDATED:
            n = snprintf(out, out_size,
                         "Updated %s in Steam: its shortcut now starts this Nakagawa folder. Its "
                         "play time and collections stay. Start Steam to use it; no restart is "
                         "needed.%s%s%s",
                         name, kept, art_note, skip_note);
            break;
        case PLAYER_STEAM_ALREADY:
            if (plan->grid.written_mask != 0u) {
                n = snprintf(out, out_size,
                             "%s is already in this Steam library.%s%s", name, art_note,
                             skip_note);
            } else {
                n = snprintf(out, out_size,
                             "%s is already in this Steam library with this shortcut. Nothing was "
                             "changed.%s%s",
                             name, art_note, skip_note);
            }
            break;
        case PLAYER_STEAM_NOT_A_GAME:
            n = snprintf(out, out_size, "%s",
                         "Only games you added to the library can be added to Steam, and this "
                         "one's disc ID can't be named in a shortcut.");
            break;
        case PLAYER_STEAM_UNSUPPORTED:
            n = snprintf(out, out_size, "%s",
                         "Add to Steam is not available on this platform. Nothing was changed.");
            break;
        case PLAYER_STEAM_NOT_FOUND:
            n = snprintf(out, out_size, "%s",
                         "Steam wasn't found for this user, so nothing was added. "
                         "Install Steam and sign in once, then try again.");
            break;
        case PLAYER_STEAM_NO_ACCOUNT:
            n = snprintf(out, out_size, "%s",
                         "No Steam account has signed in on this system yet, so nothing was added. "
                         "Start Steam, sign in, exit Steam, then try again.");
            break;
        case PLAYER_STEAM_RUNNING:
            n = snprintf(out, out_size, "%s",
                         "Steam is running, so nothing was changed: Steam rewrites its list of "
                         "games when it exits. Exit Steam (Steam menu, Exit), then choose Add "
                         "to Steam again. Nakagawa never closes Steam. No restart is needed "
                         "after that: Steam reads the shortcut when it starts.");
            break;
        case PLAYER_STEAM_UNREADABLE:
            /* Only Steam's own list can be unreadable: the game's pictures are optional and
             * an unusable one is left out instead. */
            n = snprintf(out, out_size, "%s",
                         "Steam's list of non-Steam games could not be read, so it was left as "
                         "it was. Nothing was changed.");
            break;
        case PLAYER_STEAM_BACKUP_FAILED:
            if (failed[0] != '\0' || plan->grid.detail[0] != '\0') {
                n = snprintf(out, out_size,
                             "Nakagawa could not save a rollback copy of Steam artwork (%s%s%s), "
                             "so it changed nothing.",
                             plan->grid.detail[0] != '\0' ? plan->grid.detail : "backup failed",
                             failed[0] != '\0' ? ": " : "", failed);
            } else {
                n = snprintf(out, out_size, "%s",
                             "Nakagawa could not save and check a copy of Steam's list of "
                             "non-Steam games, so it changed nothing.");
            }
            break;
        case PLAYER_STEAM_WRITE_FAILED:
            if (failed[0] != '\0' || plan->grid.detail[0] != '\0') {
                n = snprintf(out, out_size,
                             "Steam artwork could not be written (%s%s%s), so Steam's files were "
                             "left as they were.",
                             plan->grid.detail[0] != '\0' ? plan->grid.detail : "write failed",
                             failed[0] != '\0' ? ": " : "", failed);
            } else {
                n = snprintf(out, out_size,
                             "Steam's new list could not be written or did not read back the "
                             "same, so %s may not be in Steam.%s",
                             name, kept);
            }
            break;
        case PLAYER_STEAM_NO_PROGRAM:
        default:
            n = snprintf(out, out_size, "%s",
                         "Nakagawa could not name its own program or folders in a Steam "
                         "shortcut. Nothing was changed.");
            break;
    }
    return n > 0 ? strlen(out) : 0u;
}
